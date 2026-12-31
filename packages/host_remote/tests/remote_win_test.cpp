// The remote host on Windows (packages/host_remote/native/remote_win.cpp) run for real with DirectWrite text, WIC and
// the wire, no window and no Direct3D 11. scripts/ci-win-build.ps1 builds it (remote_win_test: the C core and
// pion_mb_compat.c as C11, then this file, remote_win.cpp and win_text.cpp with MSVC).
// Plays the app's side (the ivr_* callbacks remote.pion gives) and the embedder's (the sink, the input callbacks):
// 1. a logical surface (NULL parent, no view) sized, asked for and ticked draws DirectWrite text and an instance,
//    decoded from the packet with the glyph's IV_ATLAS_MASK tile in IV_BGRA8_PREMUL;
// 2. three slots of back pressure, cancel, presented, retire, a refused packet, stale receipts ignored, and a new
//    epoch (iv_remote_restart) replaying the frame and its tile;
// 3. the nine windowless input calls and the six outputs (cursor, IME, clipboard, hit rects, AX tree, drag);
// 4. WIC (PNG) and MBRAWPRE images decoded off the main thread, bound into an IV_WIRE_V1 packet, and freed;
// 5. mb_app_call from another thread, ivr_wake_after and ivr_wake_ptr waking the sink.
// Then, with a wire v2 sink (run_v2_tests): configuration, capabilities, sync hooks, HLSL shader validation, and
// off-thread report guard; op truncation, real threadpool timer wakes and backoff, sink rejection retry, restart
// replay, and report re-entrancy; dedicated op timer edges (full general deadline table, replacement vs stale expiry,
// pause/resume, last-detach and reattach wake); scene vs op-only vs layer-reference image binding and non-empty mesh
// draw with negative-index rejection; head-of-queue drop replacement notifying outside(22) with re-entrant present
// (invalid/valid with cached-image preservation), op queueing, and noop; queue-saturation destroy/reset
// exemptions, same-epoch reconfigure rejection after ops, and superseded program compile failure.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <wincodec.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <map>
#include <string>
#include <vector>

#include "moonbit.h"
#include "iv_remote.h"
#include "remote_ops.h"

extern "C" {
// remote_win.cpp's side of remote.pion.
int ivr_attach(void *parent, int clear, int flags);
void ivr_detach(int id);
void ivr_present(const float *data, int count, double r, double g, double b);
double ivr_now(void);
double ivr_wall(void);
double ivr_event_time(void);
int ivr_mods(void);
int ivr_current(void);
int ivr_window_state(int id);
int ivr_platform(void);
void ivr_window_drag(void);
void ivr_wake_after(double ms);
void ivr_wake_after_for(int wid, double ms);
void ivr_wake_after_shared(int wid, double ms);
void iv_remote_win_fail_next_encode_for_test(void);
void iv_remote_win_fail_next_image_bind_for_test(void);
void ivr_request_surface(int wid);
void *ivr_wake_ptr(void);
void ivr_cursor(int kind);
void ivr_ime(int on, double x, double y, double w, double h, const char *p, int n, int a, int b);
int ivr_clipboard_set(const char *p, int n);
void ivr_haptic(int kind);
int ivr_ax_enabled(void);
void ivr_ax_tree(const char *p, int n);
int ivr_ax_count(void);
const char *ivr_ax_next(void);
int ivr_image_load(const uint8_t *data, int n, int limit);
void ivr_dirty(double x, double y, double w, double h);
int ivr_image_info(int id, double *out);
int ivr_image_pixels(int id, uint8_t *out, int n);
void ivr_image_free(int id);
int ivr_shader_supported(void);
int ivr_layer_supported(void);
int ivr_layer_render_supported(void);
int ivr_mesh_supported(void);
int ivr_import_supported(void);
int ivr_gpu3d_enabled(void);
int ivr_gpu3d_caps(void);
int ivr_shader_create(int wid, int id, const char *src, int len);
void ivr_shader_destroy(int id);
int ivr_shader_run(int wid, int prog_id, int layer_id, int w, int h, const double *uniforms, int n_uniforms,
                   const int *tex_ids, int n_tex, int flags);
int ivr_layer_render(int wid, int layer_id, int pw, int ph, double scale, const float *inst, int count);
void ivr_layer_destroy(int wid, int layer_id);
int ivr_layer_import(int wid, int frame, int layer_id, int w, int h, int flags);
int ivr_mesh_draw_batch(int wid, int target_layer_id, int phys_w, int phys_h, int clear, const float *verts,
                        int n_verts, const int32_t *indices, int n_indices, const float *cmds, int n_cmds);
int ivr_gpu3d_buffer_create(int wid, int id, int usage, const uint8_t *data, int len);
void ivr_gpu3d_buffer_destroy(int wid, int id);
int ivr_gpu3d_sampler_create(int wid, int id, int wrap_s, int wrap_t, int mag_f, int min_f, int cmp_f);
void ivr_gpu3d_sampler_destroy(int wid, int id);
int ivr_gpu3d_pipeline_create(int wid, int id, const uint8_t *desc, int desc_len);
void ivr_gpu3d_pipeline_destroy(int wid, int id);
void ivr_gpu3d_reset(int wid);
void iv_remote_win_set_fail_timer_create_for_test(int fail);
void iv_remote_win_drop_timer_for_test(void);
void iv_remote_win_set_layer_cooldown_for_test(double base_ms, double max_ms, double now_ms);
int mb_app_call(void (*fn)(void *), void *arg);
// win_text.cpp's.
int32_t mb_host_text_key(moonbit_string_t text, double size, int32_t weight, int32_t style);
void mb_host_glyph(int32_t key, double *out);
void mb_host_glyph_put(int32_t key, int32_t x, int32_t y);
int32_t mb_host_atlas_generation(void);
}

static int failed;
#define CHECK(c)                                             \
  do {                                                       \
    if (!(c)) {                                              \
      printf("%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                            \
    }                                                        \
  } while (0)

// ---- The app's side: what remote.pion's callbacks would hand the ui ----

static std::vector<std::string> heard;  // every callback, as text
static void hear(const char *fmt, ...) {
  char line[256];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  heard.push_back(line);
}
static int heard_has(const std::string &line) {
  for (const std::string &h : heard)
    if (h == line) return 1;
  return 0;
}

static const iv_remote_input_v1 *ax_register;  // set from within the next frame
static int frames, put_gen = -1, draw_image, outputs, ax_hook, ax_on, ax_seen, flood_id, animate_id, animate_left, detach_on_cancel,
    reattached;
static int single_tile_id, single_tile_want, single_tile_seen = -1, single_tile_placed_n;
static uint8_t single_tile_placed[256];
static int frames_of[8];
static double frame_w, frame_h, frame_scale;
static std::string ax_message;
static int image_state[32];
static int sync_shader_val = -1, sync_mesh_val = -1, sync_gpu3d_val = -1, sync_import_val = -1;
static void (*v2_frame_hook)(int id, double w, double h, double s, double t);
static void (*v2_outside_hook)(int kind, int id, int state);

extern "C" void ivr_frame(int id, double w, double h, double s, double t) {
  if (v2_frame_hook) {
    v2_frame_hook(id, w, h, s, t);
    return;
  }
  (void)t;
  frames++;
  if (id > 0 && id < 8) frames_of[id]++;
  frame_w = w;
  frame_h = h;
  frame_scale = s;
  CHECK(ivr_current() == id);
  if (put_gen != mb_host_atlas_generation()) {  // (a new atlas: the glyph put again)
    moonbit_string_t g = moonbit_make_string_raw(1);
    g[0] = L'g';
    int32_t key = mb_host_text_key(g, 15, 400, 0);
    moonbit_decref(g);
    double m[7];
    mb_host_glyph(key, m);
    mb_host_glyph_put(key, 0, 0);
    put_gen = mb_host_atlas_generation();
  }
  if (id == flood_id) {  // every frame floods the atlas: 128 tiles of 128 x 128, past what a packet holds
    moonbit_string_t g = moonbit_make_string_raw(1);
    g[0] = L'W';
    int32_t key = mb_host_text_key(g, 15, 400, 0);
    moonbit_decref(g);
    double m[7];
    for (int i = 0; i < 128; i++) {  // (a put takes the glyph drawn last: drawn again for each)
      mb_host_glyph(key, m);
      mb_host_glyph_put(key, (i % 32) * 128, (i / 32) * 128);
    }
  }
  if (id == single_tile_id && single_tile_want > 0) {
    int32_t gen = mb_host_atlas_generation();
    if (gen != single_tile_seen) {
      single_tile_seen = gen;
      memset(single_tile_placed, 0, sizeof(single_tile_placed));
      single_tile_placed_n = 0;
    }
    moonbit_string_t g = moonbit_make_string_raw(1);
    g[0] = L'W';
    int32_t key = mb_host_text_key(g, 15, 400, 0);
    moonbit_decref(g);
    double m[7];
    for (int i = 0; i < single_tile_want; i++) {
      if (single_tile_placed[i]) continue;
      mb_host_glyph(key, m);
      mb_host_glyph_put(key, (i % 32) * 128, (i / 32) * 128);
      single_tile_placed[i] = 1;
      single_tile_placed_n++;
    }
  }
  if (id == animate_id && animate_left > 0) {  // (a surface that asks for its next frame in each)
    animate_left--;
    ivr_request_surface(id);
  }
  if (ax_hook) {
    ax_on = ivr_ax_enabled();
    ax_seen += ivr_ax_count();
    while (const char *asked = ivr_ax_next()) ax_message = asked;
    if (ax_register) CHECK(iv_remote_set_input_callbacks(ax_register) == IV_OK);
    ax_register = NULL;
  }
  if (outputs) {
    ivr_cursor(3);
    ivr_ime(1, 1, 2, 3, 4, "ab", 2, 1, 2);
    CHECK(ivr_clipboard_set("hey", 3) == 1);
    ivr_haptic(2);
    ivr_haptic(-1);
    CHECK(ivr_ax_enabled() == 1);
    ivr_ax_tree("T\x1f" "1\x1f" "0", 5);
    ax_seen = ivr_ax_count();
    if (ax_seen) ax_message = ivr_ax_next();
    CHECK(ivr_ax_count() == 0 && ivr_ax_next() == NULL);
  }
  float inst[2][64] = {};
  inst[0][2] = inst[0][3] = 8;
  inst[1][2] = inst[1][3] = 4;
  inst[1][5] = 4;
  inst[1][20] = (float)draw_image;
  ivr_present(&inst[0][0], draw_image ? 2 : 1, 1, 1, 1);
}
extern "C" void ivr_pointer(int id, int kind, double x, double y, int button) {
  hear("pointer %d %d %g %g %d", id, kind, x, y, button);
  if (kind == 3 && id == detach_on_cancel) {  // (the app closes the surface as its press is canceled, and opens one)
    detach_on_cancel = 0;
    ivr_detach(id);
    reattached = ivr_attach(NULL, 0, 0);
  }
  if (kind == 0 && button == 0 && ivr_event_time() == 100) {  // (the press that moves the window)
    CHECK(ivr_current() == id && ivr_mods() == 1 && ivr_event_time() == 100);
    ivr_window_drag();
  }
}
extern "C" void ivr_wheel(int id, double x, double y, double dx, double dy, int phase) {
  hear("wheel %d %g %g %g %g %d", id, x, y, dx, dy, phase);
}
extern "C" void ivr_key(int id, int code, int mods) { hear("key %d %d %d", id, code, mods); }
extern "C" void ivr_text(int id, int kind, const char *p, int n, int a, int b) {
  hear("text %d %d %s %d %d", id, kind, std::string(p, (size_t)n).c_str(), a, b);
}
extern "C" void ivr_outside(int kind, int id, int state) {
  hear("outside %d %d %d", kind, id, state);
  if (kind == 1 && id > 0 && id < 32) image_state[id] = state;
  if (v2_outside_hook) v2_outside_hook(kind, id, state);
}
// The ui told of a reader between frames: it asks whether there is one, and tells all or lets go of what it kept. What
// it told and still keeps, it does not tell again.
static int ax_now_refused, ax_kept;
static iv_result ax_within = IV_OK;
extern "C" int ivr_ax_now(int id) {
  hear("ax_now %d %d", id, ivr_ax_enabled());
  CHECK(ivr_current() == id);
  if (ax_now_refused) return 0;
  if (!ivr_ax_enabled()) return ax_kept = 0;
  if (ax_kept) return 0;
  ax_kept = 1;
  ivr_ax_tree("T\x1f" "1\x1f" "0\n", 6);
  return 1;
}
extern "C" void ivr_state(int state) { hear("state %d", state); }
extern "C" void ivr_shader_sync(int enabled) { sync_shader_val = enabled; }
extern "C" void ivr_mesh_sync(int enabled) { sync_mesh_val = enabled; }
extern "C" void ivr_gpu3d_sync(int enabled) { sync_gpu3d_val = enabled; }
extern "C" void ivr_import_sync(int enabled) { sync_import_val = enabled; }

// ---- The embedder's side ----

static volatile LONG wakes;
static volatile LONG async_wakes;
static int accept = 1, hit_answer = 1, hits;
struct Packet {
  iv_gpu_lease lease;
  std::vector<uint8_t> bytes;
  bool decoded;
};
static std::vector<Packet> packets;
static DWORD main_tid;
static HANDLE wake_entered, wake_release;
static volatile LONG wake_blocks;
static volatile double released_at;
// Every wake counted, and in the sink's own count (its context); a wake from another thread can be held.
static void on_wake(void *context) {
  InterlockedIncrement(&wakes);
  if (GetCurrentThreadId() != main_tid) InterlockedIncrement(&async_wakes);
  if (context) InterlockedIncrement((volatile LONG *)context);
  if (GetCurrentThreadId() != main_tid && wake_blocks) {
    SetEvent(wake_entered);
    WaitForSingleObject(wake_release, INFINITE);
  }
}
static int on_packet(void *, const iv_gpu_lease *lease, const uint8_t *p, size_t n) {
  if (!accept) return 0;
  packets.push_back({*lease, std::vector<uint8_t>(p, p + n), false});
  return 1;
}
static int on_hit(void *, int, double, double) {
  hits++;
  return hit_answer;
}

static void out_cursor(void *, int id, int cursor) { hear("cursor %d %d", id, cursor); }
static void out_ime(void *, int id, int active, double x, double y, double w, double h, const char *p, size_t n,
                    int start, int count) {
  hear("ime %d %d %g %g %g %g %s %d %d", id, active, x, y, w, h, std::string(p, n).c_str(), start, count);
}
static int out_clipboard(void *, const char *p, size_t n) {
  hear("clipboard %s", std::string(p, n).c_str());
  return 1;
}
static void out_hit_rects(void *, int id, const double *rects, int count) {
  hear("hit_rects %d %d %g", id, count, count ? rects[2] : 0.0);
}
static void out_ax_tree(void *, int id, const uint8_t *p, size_t n) {
  hear("ax_tree %d %zu %c", id, n, n ? p[0] : '-');
  ax_within = iv_remote_set_ax_active(0);
}
static void out_drag(void *, int id) { hear("drag %d", id); }

static iv_base base;
// The packet decoded as a consumer would, the base moved on.
static iv_frame decode(const Packet &p, std::vector<float> &instances) {
  iv_frame f = {};
  f.struct_size = sizeof(f);
  instances.assign(4 * 64, 0);
  if (p.lease.epoch != base.epoch || p.lease.generation != base.generation)
    base = {p.lease.epoch, p.lease.generation, 0, p.lease.surface, 0, 0, IV_WIRE_V1};
  CHECK(iv_wire_decode(p.bytes.data(), p.bytes.size(), &base, &f, instances.data(), instances.size()) == IV_OK);
  base.serial = f.serial;
  base.atlas_generation = f.atlas_generation;
  return f;
}
static const iv_update *update_of(const iv_frame &f, uint32_t id, uint32_t x, uint32_t y) {
  for (uint32_t i = 0; i < f.update_count; i++)
    if (f.updates[i].id == id && f.updates[i].rect.x == x && f.updates[i].rect.y == y) return &f.updates[i];
  return NULL;
}
static int tick(void) {
  size_t had = packets.size();
  CHECK(iv_remote_tick(ivr_now()) == IV_OK);
  return (int)(packets.size() - had);
}
// Ticks (taking in the inbox) until `done` or five seconds pass.
template <class F> static int wait_for(F done) {
  for (int i = 0; i < 2500 && !done(); i++) {
    Sleep(2);
    iv_remote_tick(ivr_now());
  }
  return done();
}

static std::vector<uint8_t> png_of(const uint8_t *bgra, UINT w, UINT h) {
  std::vector<uint8_t> out;
  IWICImagingFactory *wic = NULL;
  IStream *stream = NULL;
  IWICBitmapEncoder *enc = NULL;
  IWICBitmapFrameEncode *fr = NULL;
  WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
  if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
      SUCCEEDED(CreateStreamOnHGlobal(NULL, TRUE, &stream)) &&
      SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, NULL, &enc)) &&
      SUCCEEDED(enc->Initialize(stream, WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&fr, NULL)) &&
      SUCCEEDED(fr->Initialize(NULL)) && SUCCEEDED(fr->SetSize(w, h)) && SUCCEEDED(fr->SetPixelFormat(&fmt)) &&
      IsEqualGUID(fmt, GUID_WICPixelFormat32bppBGRA) &&
      SUCCEEDED(fr->WritePixels(h, w * 4, w * h * 4, (BYTE *)bgra)) && SUCCEEDED(fr->Commit()) &&
      SUCCEEDED(enc->Commit())) {
    STATSTG st;
    LARGE_INTEGER zero = {};
    if (SUCCEEDED(stream->Stat(&st, STATFLAG_NONAME)) && SUCCEEDED(stream->Seek(zero, STREAM_SEEK_SET, NULL))) {
      out.resize((size_t)st.cbSize.QuadPart);
      ULONG got = 0;
      stream->Read(out.data(), (ULONG)out.size(), &got);
      out.resize(got);
    }
  }
  if (fr) fr->Release();
  if (enc) enc->Release();
  if (stream) stream->Release();
  if (wic) wic->Release();
  return out;
}

static DWORD called_on;
static void note_thread(void *arg) {
  called_on = GetCurrentThreadId();
  *(int *)arg += 1;
}
static int calls_ran, nested_rc = -1, inner_ran;
static void count_call(void *) { calls_ran++; }
static DWORD WINAPI post_many(LPVOID) {
  for (int i = 0; i < 2000; i++) CHECK(mb_app_call(count_call, NULL) == 1);
  return 0;
}
static void inner_call(void *) { inner_ran++; }
static void outer_call(void *) {
  nested_rc = iv_remote_tick(ivr_now());  // refused: a tick is under way
  CHECK(mb_app_call(inner_call, NULL) == 1 && inner_ran == 0);  // queued for the next tick, never run inside this one
}
static DWORD WINAPI post_outer(LPVOID) { return mb_app_call(outer_call, NULL) == 1 ? 0 : 1; }
static DWORD WINAPI wake_from_thread(LPVOID) {
  ((void (*)(void))ivr_wake_ptr())();
  return 0;
}
static DWORD WINAPI release_later(LPVOID) {
  Sleep(100);
  released_at = ivr_now();
  SetEvent(wake_release);
  return 0;
}
static void run_thread(LPTHREAD_START_ROUTINE fn, int pump) {
  HANDLE th = CreateThread(NULL, 0, fn, NULL, 0, NULL);
  CHECK(th != NULL);
  if (!th) return;
  while (WaitForSingleObject(th, pump ? 0 : INFINITE) == WAIT_TIMEOUT) iv_remote_tick(ivr_now());
  CloseHandle(th);
}
static DWORD WINAPI post_from_thread(LPVOID arg) {
  CHECK(mb_app_call(note_thread, arg) == 1);
  ((void (*)(void))ivr_wake_ptr())();
  return 0;
}

// ---- V2 helpers: per-surface/binding decode, report builder, wake-only wait ----

struct V2BaseKey {
  uint32_t surface;
  uint64_t epoch;
  uint64_t generation;
  bool operator<(const V2BaseKey &o) const {
    if (surface != o.surface) return surface < o.surface;
    if (epoch != o.epoch) return epoch < o.epoch;
    return generation < o.generation;
  }
};
static std::map<V2BaseKey, iv_base> v2_bases;

static void v2_dump_state(void) {
  printf("  [v2 state] next=%llu acked=%llu sent=%llu unacked=%zu fires=%llu stale=%llu delay=%u inflight=%llu\n",
         (unsigned long long)ivo_g.next_op_seq, (unsigned long long)ivo_g.acked_op_seq,
         (unsigned long long)ivo_g.sent_op_seq, ivo_g.unacked_ops.count,
         (unsigned long long)iv_remote_owed_timer_fires_for_test(),
         (unsigned long long)iv_remote_owed_timer_stale_fires_for_test(),
         iv_remote_owed_timer_delay_ms_for_test(),
         (unsigned long long)iv_remote_owed_timer_inflight_for_test());
}
#define CHECK_V2(c)                                          \
  do {                                                       \
    if (!(c)) {                                              \
      printf("%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      v2_dump_state();                                       \
      failed = 1;                                            \
    }                                                        \
  } while (0)

static iv_frame decode_v2(Packet &p, uint32_t caps, std::vector<float> &instances, std::vector<iv_op> &ops,
                          size_t min_inst_cap = 4) {
  iv_frame f = {};
  f.struct_size = sizeof(f);
  instances.assign(min_inst_cap * IV_INSTANCE_FLOATS, 0.0f);
  V2BaseKey key = {p.lease.surface, p.lease.epoch, p.lease.generation};
  auto it = v2_bases.find(key);
  if (it == v2_bases.end()) {
    iv_base b = {p.lease.epoch, p.lease.generation, 0, p.lease.surface, 0, caps, IV_WIRE_V2};
    it = v2_bases.emplace(key, b).first;
  } else {
    it->second.capabilities = caps;
    it->second.abi_version = IV_WIRE_V2;
  }
  iv_result rc = iv_wire_decode(p.bytes.data(), p.bytes.size(), &it->second, &f, instances.data(), instances.size());
  if (rc != IV_OK) {
    printf("%s:%d: failed: iv_wire_decode rc=%d surf=%u ep=%llu gen=%llu ser=%llu base_ser=%llu base_atlas=%u len=%zu\n",
           __FILE__, __LINE__, (int)rc, p.lease.surface, (unsigned long long)p.lease.epoch,
           (unsigned long long)p.lease.generation, (unsigned long long)p.lease.serial,
           (unsigned long long)it->second.serial, it->second.atlas_generation, p.bytes.size());
    v2_dump_state();
    failed = 1;
  } else {
    it->second.serial = f.serial;
    it->second.atlas_generation = f.atlas_generation;
  }
  p.decoded = true;
  ops.clear();
  if (f.ops_wire && f.ops_bytes) {
    size_t off = 0;
    iv_op op = {};
    while (iv_wire_op_read(f.ops_wire, f.ops_bytes, &off, &op)) ops.push_back(op);
  }
  CHECK_V2(ops.size() == f.op_count);
  return f;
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

static std::vector<uint8_t> make_v3_report(uint64_t ep, uint64_t dev_inst, uint64_t applied, uint64_t lost,
                                           uint32_t flags, uint64_t fail_total, uint32_t g3d_caps,
                                           const std::vector<uint32_t> &reasons, const std::vector<uint32_t> &seqs,
                                           const std::vector<uint32_t> &layers) {
  size_t count = reasons.size();
  std::vector<uint8_t> buf(IV_REPORT_HEADER_BYTES + count * IV_REPORT_RECORD_BYTES, 0);
  wr32_le(&buf[0], IV_REPORT_V3);
  wr32_le(&buf[4], (uint32_t)count);
  wr32_le(&buf[8], flags);
  wr32_le(&buf[12], g3d_caps);
  wr64_le(&buf[16], ep);
  wr64_le(&buf[24], dev_inst);
  wr64_le(&buf[32], applied);
  wr64_le(&buf[40], lost);
  wr64_le(&buf[48], fail_total);
  for (size_t i = 0; i < count; i++) {
    uint8_t *r = &buf[IV_REPORT_HEADER_BYTES + i * IV_REPORT_RECORD_BYTES];
    wr32_le(r + 0, reasons[i]);
    wr32_le(r + 4, seqs[i]);
    wr32_le(r + 8, layers[i]);
    wr32_le(r + 12, 0);
  }
  return buf;
}

static int v2_diag_count;
static void v2_diag_cb(void *, int, int, int, double) { v2_diag_count++; }

struct OffThreadReportArg {
  const uint8_t *bytes;
  size_t len;
};
static DWORD WINAPI off_thread_report(LPVOID arg) {
  OffThreadReportArg *a = (OffThreadReportArg *)arg;
  iv_remote_ops_report(a->bytes, a->len);
  return 0;
}

// State for V2 custom frame & outside hooks
static std::vector<float> v2_custom_inst;
static int v2_custom_count = 1;
static int v2_dirty4_once = 0;
static void v2_simple_frame(int, double, double, double, double) {
  if (v2_dirty4_once) {
    v2_dirty4_once = 0;
    ivr_dirty(0, 0, 10, 10);
    ivr_dirty(20, 0, 10, 10);
    ivr_dirty(40, 0, 10, 10);
    ivr_dirty(60, 0, 10, 10);
  }
  if (v2_custom_inst.size() >= (size_t)v2_custom_count * IV_INSTANCE_FLOATS && v2_custom_count > 0) {
    ivr_present(v2_custom_inst.data(), v2_custom_count, 0.1, 0.2, 0.3);
  } else {
    float q[IV_INSTANCE_FLOATS] = {};
    q[2] = q[3] = 8.0f;
    ivr_present(q, 1, 0.1, 0.2, 0.3);
  }
}

static int reent_27_seen;
static std::vector<uint8_t> reent_inner_report;
static int reent_inner_op_ok;
static void v2_reent_outside(int kind, int a, int b) {
  (void)b;
  if (kind == 27 && !reent_27_seen) {
    reent_27_seen = a;
    if (!reent_inner_report.empty()) {
      iv_remote_ops_report(reent_inner_report.data(), reent_inner_report.size());
    }
    const char *s = "float4 inner_ps() : SV_Target { return float4(1,0,0,1); }";
    reent_inner_op_ok = ivr_shader_create(1, 50, s, (int)strlen(s));
  }
}

static int detach_in_22_wid;
static int detach_in_22_fired;
static uint64_t detach_in_22_ep;
static const iv_remote_sink *detach_in_22_sink;
static iv_result detach_in_22_restart_rc = IV_OK;
static iv_result detach_in_22_resize_rc = IV_OK;
static iv_result detach_in_22_config_rc = IV_OK;
static void v2_detach_in_22(int kind, int, int) {
  if (kind == 22 && !detach_in_22_fired && detach_in_22_wid > 0) {
    detach_in_22_fired = 1;
    detach_in_22_restart_rc = iv_remote_restart(detach_in_22_ep + 1);
    detach_in_22_resize_rc = iv_remote_resize(detach_in_22_wid, 80, 40, 1);
    ivr_detach(detach_in_22_wid);
    detach_in_22_config_rc = iv_remote_configure(detach_in_22_sink, detach_in_22_ep + 2);
  }
}

static int hol_subcase;
static int hol_fired;
static int hol_nested_ok_count;
static void v2_hol_outside(int kind, int, int) {
  if (kind != 22 || hol_fired) return;
  hol_fired = 1;
  float q[IV_INSTANCE_FLOATS] = {};
  q[2] = q[3] = 8.0f;
  if (hol_subcase == 0) {
    // Re-entrant ivr_present with NaN position -> encode fails with IV_INVALID and clears global frame op fields
    float bad[IV_INSTANCE_FLOATS] = {};
    bad[0] = (float)nan("");
    bad[2] = bad[3] = 8.0f;
    size_t before = packets.size();
    ivr_present(bad, 1, 0.1, 0.2, 0.3);
    hol_nested_ok_count = (int)(packets.size() - before);
  } else if (hol_subcase == 1) {
    // Re-entrant ivr_present with valid 1-instance frame -> inner succeeds and sends DROP
    size_t before = packets.size();
    ivr_present(q, 1, 0.1, 0.2, 0.3);
    hol_nested_ok_count = (int)(packets.size() - before);
  } else if (hol_subcase == 2) {
    // Re-entrant callback queues two ops without re-entering present
    int ok1 = ivr_shader_run(1, 1, 210, 16, 16, NULL, 0, NULL, 0, 0);
    int ok2 = ivr_layer_render(1, 211, 16, 16, 1.0, q, 1);
    hol_nested_ok_count = (ok1 ? 1 : 0) + (ok2 ? 2 : 0);
  } else {
    // Re-entrant callback does nothing
    hol_nested_ok_count = 0;
  }
}

static void retire_all_packets(void) {
  for (const Packet &p : packets) iv_remote_retire(&p.lease, IV_RELEASED);
  packets.clear();
}

static iv_frame decode_v2_all_latest(uint32_t caps, std::vector<float> &instances, std::vector<iv_op> &ops) {
  iv_frame f = {};
  CHECK_V2(!packets.empty());
  if (packets.empty()) return f;
  for (size_t i = 0; i < packets.size(); ++i) {
    if (!packets[i].decoded) {
      f = decode_v2(packets[i], caps, instances, ops, (size_t)IV_MAX_INSTANCES);
    }
  }
  return f;
}

static void v2_retire(uint32_t caps) {
  std::vector<float> tmp_inst;
  std::vector<iv_op> tmp_ops;
  bool any_undecoded = false;
  for (const Packet &p : packets) {
    if (!p.decoded) {
      any_undecoded = true;
      break;
    }
  }
  if (any_undecoded) decode_v2_all_latest(caps, tmp_inst, tmp_ops);
  for (const Packet &p : packets) iv_remote_retire(&p.lease, IV_RELEASED);
  packets.clear();
}

static LONG snap_async_wakes(void) { return InterlockedCompareExchange(&async_wakes, 0, 0); }

static bool wait_for_async_wake(LONG since, int timeout_ms) {
  double deadline = ivr_now() + (double)timeout_ms;
  while (ivr_now() < deadline) {
    if (snap_async_wakes() > since) return true;
    Sleep(2);
  }
  return snap_async_wakes() > since;
}

template <typename Fn>
static bool wait_for_async_wake_then_tick(LONG &async_base, int timeout_ms, Fn cond) {
  double deadline = ivr_now() + (double)timeout_ms;
  while (ivr_now() < deadline) {
    LONG cur = snap_async_wakes();
    if (cur <= async_base) {
      int rem = (int)(deadline - ivr_now());
      if (rem <= 0) break;
      if (!wait_for_async_wake(async_base, rem)) return cond();
      cur = snap_async_wakes();
    }
    async_base = cur;
    iv_remote_tick(ivr_now());
    if (cond()) return true;
  }
  return cond();
}

static void v2_reset_section(const iv_remote_sink &v2, uint64_t &ep, int &s1, int &s2, uint32_t caps) {
  if (s2 > 0) {
    ivr_detach(s2);
    s2 = 0;
  }
  if (s1 > 0) {
    ivr_detach(s1);
    s1 = 0;
  }
  v2_retire(caps);
  v2_bases.clear();
  v2_outside_hook = NULL;
  v2_custom_inst.clear();
  v2_custom_count = 1;
  accept = 1;
  ep += 1;
  CHECK_V2(iv_remote_configure(&v2, ep) == IV_OK);
  iv_remote_win_set_layer_cooldown_for_test(2000.0, 30000.0, 0.0);
  s1 = ivr_attach(NULL, 0, 0);
  CHECK_V2(s1 == 1 && iv_remote_resize(s1, 64, 32, 1) == IV_OK);
}

static void run_v2_tests(const std::vector<uint8_t> &png) {
  int failed_before_v2 = failed;
  v2_frame_hook = v2_simple_frame;
  v2_outside_hook = NULL;
  v2_custom_inst.clear();
  v2_custom_count = 1;
  retire_all_packets();
  v2_bases.clear();

  const uint32_t full_caps = IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_GPU3D | IV_CAP_IMPORT;
  const uint32_t g3d_caps = IV_G3D_CAP_SUPPORTED | IV_G3D_CAP_BGRA8_TARGETS;

  iv_remote_sink v2 = {};
  v2.struct_size = sizeof(v2);
  v2.abi_version = IV_WIRE_V2;
  v2.wake = on_wake;
  v2.packet = on_packet;
  v2.hit = on_hit;
  v2.capabilities = full_caps;
  v2.gpu3d_caps = g3d_caps;

  uint64_t ep = 9;
  int s1 = 0, s2 = 0;
  std::vector<float> inst;
  std::vector<iv_op> ops;
  iv_frame f = {};

  // 9. V2 configure, capabilities, sync hooks, HLSL program + UTF-8 validation, off-thread report guard
  v2_reset_section(v2, ep, s1, s2, full_caps);
  CHECK_V2(ivr_shader_supported() == 1 && ivr_layer_supported() == 1 && ivr_layer_render_supported() == 1);
  CHECK_V2(ivr_mesh_supported() == 1 && ivr_import_supported() == 1 && ivr_gpu3d_enabled() == 1);
  CHECK_V2((uint32_t)ivr_gpu3d_caps() == g3d_caps);
  CHECK_V2(sync_shader_val == 1 && sync_mesh_val == 1 && sync_gpu3d_val == 1 && sync_import_val == 1);

  const char *hlsl1 = "float4 ps1() : SV_Target { return float4(1,0,0,1); }";
  const char with_nul[6] = {'a', 'b', '\0', 'c', 'd', 'e'};
  const unsigned char bad_a9[2] = {'a', 0xA9U};
  const unsigned char bad_surr[3] = {0xEDU, 0xA0U, 0x80U};
  CHECK_V2(ivr_shader_create(s1, 1, "", 0) == 0);
  CHECK_V2(ivr_shader_create(s1, 1, with_nul, 6) == 0);
  CHECK_V2(ivr_shader_create(s1, 1, reinterpret_cast<const char *>(bad_a9), 2) == 0);
  CHECK_V2(ivr_shader_create(s1, 1, reinterpret_cast<const char *>(bad_surr), 3) == 0);
  CHECK_V2(ivr_shader_create(s1, 1, hlsl1, (int)strlen(hlsl1)) == 1);

  v2_diag_count = 0;
  iv_remote_set_diagnostic(v2_diag_cb, NULL);
  std::vector<uint8_t> off_rep = make_v3_report(ep, 1, 1, 0, 0, 0, g3d_caps, {}, {}, {});
  OffThreadReportArg off_arg = {off_rep.data(), off_rep.size()};
  HANDLE rth = CreateThread(NULL, 0, off_thread_report, &off_arg, 0, NULL);
  CHECK_V2(rth != NULL);
  if (rth) {
    WaitForSingleObject(rth, INFINITE);
    CloseHandle(rth);
  }
  CHECK_V2(v2_diag_count == 0 && ivo_g.acked_op_seq == 0);
  iv_remote_set_diagnostic(NULL, NULL);

  CHECK_V2(tick() == 1);
  f = decode_v2_all_latest(full_caps, inst, ops);
  CHECK_V2(f.op_count == 1 && f.ops_first_seq == 1 && ops[0].kind == IV_OP_PROGRAM);
  CHECK_V2(ops[0].u.program.id == 1 && ops[0].u.program.lang == IV_SHADER_LANG_HLSL);
  CHECK_V2(ops[0].u.program.length == (uint32_t)strlen(hlsl1) &&
           memcmp(ops[0].u.program.source, hlsl1, strlen(hlsl1)) == 0);
  v2_retire(full_caps);
  iv_remote_ops_report(off_rep.data(), off_rep.size());
  CHECK_V2(ivo_g.acked_op_seq == 1 && ivo_g.unacked_ops.count == 0);

  // 10. Op truncation (>4 compiles/packet), real timer wake (no tick polling), backoff, ack/prune
  v2_reset_section(v2, ep, s1, s2, full_caps);
  for (int i = 1; i <= 5; i++) {
    char src[96];
    snprintf(src, sizeof(src), "float4 ps%d() : SV_Target { return float4(0,%d,0,1); }", i, i);
    CHECK_V2(ivr_shader_create(s1, i, src, (int)strlen(src)) == 1);
  }
  uint64_t fires_before = iv_remote_owed_timer_fires_for_test();
  LONG async_base = snap_async_wakes();
  CHECK_V2(tick() == 1);
  f = decode_v2_all_latest(full_caps, inst, ops);
  CHECK_V2(f.op_count == 4 && f.ops_first_seq == 1);  // truncated at IV_MAX_COMPILE_PER_PACKET
  CHECK_V2(ivo_owed(s1) && iv_remote_owed_timer_inflight_for_test() == 1);
  v2_retire(full_caps);
  CHECK_V2(wait_for_async_wake_then_tick(async_base, 1500, [&] {
    return iv_remote_owed_timer_fires_for_test() > fires_before;
  }));
  CHECK_V2(!packets.empty());
  f = decode_v2_all_latest(full_caps, inst, ops);
  CHECK_V2(f.op_count == 4 && f.ops_first_seq == 1);
  CHECK_V2(iv_remote_owed_timer_delay_ms_for_test() >= 200);  // backed off with no report
  v2_retire(full_caps);
  std::vector<uint8_t> ack4 = make_v3_report(ep, 1, 4, 0, 0, 0, g3d_caps, {}, {}, {});
  iv_remote_ops_report(ack4.data(), ack4.size());
  CHECK_V2(tick() == 1);
  f = decode_v2_all_latest(full_caps, inst, ops);
  CHECK_V2(f.op_count == 1 && f.ops_first_seq == 5 && ops[0].u.program.id == 5);
  v2_retire(full_caps);
  std::vector<uint8_t> ack5 = make_v3_report(ep, 1, 5, 0, 0, 0, g3d_caps, {}, {}, {});
  iv_remote_ops_report(ack5.data(), ack5.size());
  CHECK_V2(ivo_g.unacked_ops.count == 0);

  // 11. Sink rejection retry & iv_remote_restart replay
  v2_reset_section(v2, ep, s1, s2, full_caps);
  for (int i = 1; i <= 4; i++) {
    char src[96];
    snprintf(src, sizeof(src), "float4 pr%d() : SV_Target { return float4(%d,0,1,1); }", i, i);
    CHECK_V2(ivr_shader_create(s1, i, src, (int)strlen(src)) == 1);
  }
  accept = 0;
  CHECK_V2(iv_remote_tick(ivr_now()) == IV_NO_SPACE && packets.empty());
  accept = 1;
  CHECK_V2(tick() == 1);
  f = decode_v2_all_latest(full_caps, inst, ops);
  CHECK_V2(f.op_count == 4 && f.ops_first_seq == 1 && ops[0].u.program.id == 1);
  v2_retire(full_caps);
  std::vector<uint8_t> ack_pre = make_v3_report(ep, 1, 4, 0, 0, 0, g3d_caps, {}, {}, {});
  iv_remote_ops_report(ack_pre.data(), ack_pre.size());
  CHECK_V2(ivo_g.unacked_ops.count == 0);

  ep += 1;
  CHECK_V2(iv_remote_restart(ep) == IV_OK);
  CHECK_V2(tick() == 1);
  f = decode_v2_all_latest(full_caps, inst, ops);
  CHECK_V2(packets.back().lease.epoch == ep && f.op_count == 4 && f.ops_first_seq == 1);
  CHECK_V2(ops[0].kind == IV_OP_PROGRAM && ops[0].u.program.lang == IV_SHADER_LANG_HLSL);
  v2_retire(full_caps);
  std::vector<uint8_t> ack_r = make_v3_report(ep, 2, ivo_g.next_op_seq, 0, 0, 0, g3d_caps, {}, {}, {});
  iv_remote_ops_report(ack_r.data(), ack_r.size());
  CHECK_V2(ivo_g.unacked_ops.count == 0);

  // 12. Cross-surface & report re-entrancy (IV_OP_FAIL_LAYER_PENDING -> outside(27) -> nested report acking later op + op)
  v2_reset_section(v2, ep, s1, s2, full_caps);
  CHECK_V2(ivr_shader_create(s1, 1, hlsl1, (int)strlen(hlsl1)) == 1);
  CHECK_V2(tick() == 1);
  v2_retire(full_caps);
  std::vector<uint8_t> ack12 = make_v3_report(ep, 1, 1, 0, 0, 0, g3d_caps, {}, {}, {});
  iv_remote_ops_report(ack12.data(), ack12.size());
  s2 = ivr_attach(NULL, 0, 0);
  CHECK_V2(s2 == 2 && iv_remote_resize(s2, 32, 32, 1) == IV_OK);
  CHECK_V2(tick() == 1);
  v2_retire(full_caps);
  CHECK_V2(ivr_shader_run(s1, 1, 10, 16, 16, NULL, 0, NULL, 0, 0) == 1);
  uint64_t run_seq = ivo_g.next_op_seq;
  const char *hlsl_later = "float4 p_later() : SV_Target { return float4(0,0,1,1); }";
  CHECK_V2(ivr_shader_create(s1, 51, hlsl_later, (int)strlen(hlsl_later)) == 1);
  uint64_t later_seq = ivo_g.next_op_seq;
  CHECK_V2(later_seq == run_seq + 1);
  iv_remote_set_paused(s1, 1);
  iv_remote_invalidate(s2);
  CHECK_V2(tick() == 1);
  CHECK_V2(packets.back().lease.surface == (uint32_t)s2);
  f = decode_v2_all_latest(full_caps, inst, ops);
  CHECK_V2(f.op_count == 2 && ops[0].kind == IV_OP_SHADER_RUN && ops[0].u.shader_run.layer == 10 &&
           ops[1].kind == IV_OP_PROGRAM);
  v2_retire(full_caps);
  iv_remote_set_paused(s1, 0);

  reent_27_seen = 0;
  reent_inner_op_ok = 0;
  reent_inner_report = make_v3_report(ep, 1, later_seq, 0, 0, 1, g3d_caps, {}, {}, {});
  v2_outside_hook = v2_reent_outside;
  std::vector<uint8_t> fail_rep =
      make_v3_report(ep, 1, run_seq, 0, 0, 1, g3d_caps, {IV_OP_FAIL_LAYER_PENDING}, {(uint32_t)run_seq}, {10});
  iv_remote_ops_report(fail_rep.data(), fail_rep.size());
  v2_outside_hook = NULL;
  CHECK_V2(reent_27_seen == 10 && reent_inner_op_ok == 1);
  CHECK_V2(ivo_g.acked_op_seq == later_seq && ivo_g.unacked_ops.count == 1);
  CHECK_V2(tick() >= 1);
  v2_retire(full_caps);
  std::vector<uint8_t> ack_reent = make_v3_report(ep, 1, ivo_g.next_op_seq, 0, 0, 1, g3d_caps, {}, {}, {});
  iv_remote_ops_report(ack_reent.data(), ack_reent.size());
  CHECK_V2(ivo_g.unacked_ops.count == 0);

  // 13a. General deadline table full (256 far-future deadlines) still fires dedicated owed slot
  v2_reset_section(v2, ep, s1, s2, full_caps);
  for (int i = 0; i < 256; i++) ivr_wake_after(60000.0 + (double)i * 2.0);
  for (int i = 100; i < 105; i++) {
    char src[96];
    snprintf(src, sizeof(src), "float4 pg%d() : SV_Target { return float4(1,%d,0,1); }", i, i);
    CHECK_V2(ivr_shader_create(s1, i, src, (int)strlen(src)) == 1);
  }
  fires_before = iv_remote_owed_timer_fires_for_test();
  async_base = snap_async_wakes();
  CHECK_V2(tick() >= 1);
  v2_retire(full_caps);
  CHECK_V2(wait_for_async_wake_then_tick(async_base, 1500, [&] {
    return iv_remote_owed_timer_fires_for_test() > fires_before;
  }));
  CHECK_V2(!packets.empty());
  v2_retire(full_caps);

  // 13b. Old gen replaced before expiry (inflight stays 1, stale unchanged) & old gen retained to expiry (stale++)
  v2_reset_section(v2, ep, s1, s2, full_caps);
  CHECK_V2(iv_remote_owed_timer_inflight_for_test() == 0);
  s2 = ivr_attach(NULL, 0, 0);
  CHECK_V2(s2 == 2 && iv_remote_resize(s2, 32, 32, 1) == IV_OK);
  CHECK_V2(tick() >= 1);
  v2_retire(full_caps);
  for (int i = 100; i < 105; i++) {
    char src[96];
    snprintf(src, sizeof(src), "float4 pb%d() : SV_Target { return float4(1,%d,1,1); }", i, i);
    CHECK_V2(ivr_shader_create(s1, i, src, (int)strlen(src)) == 1);
  }
  CHECK_V2(tick() >= 1);
  v2_retire(full_caps);
  uint64_t stale_before = iv_remote_owed_timer_stale_fires_for_test();
  CHECK_V2(iv_remote_owed_timer_inflight_for_test() == 1);
  uint64_t gen_before = ivo_g.owed_timer_gen;
  iv_remote_invalidate(s2);
  async_base = snap_async_wakes();
  CHECK_V2(tick() >= 1);  // s2 also truncated -> new owed surface bumps gen and replaces armed slot via ivo_timer_cancelled
  v2_retire(full_caps);
  CHECK_V2(ivo_g.owed_timer_gen == gen_before + 1);
  CHECK_V2(iv_remote_owed_timer_inflight_for_test() == 1);
  CHECK_V2(iv_remote_owed_timer_stale_fires_for_test() == stale_before);
  // iv_remote_restart bumps owed_timer_gen without cancelling the armed slot -> fires stale.
  // Pause both surfaces while waiting so a stale or early async wake (before op_timers.owed.at_ms)
  // cannot draw s1 and replace the retained old-gen slot before it expires.
  ep += 1;
  CHECK_V2(iv_remote_restart(ep) == IV_OK);
  iv_remote_set_paused(s1, 1);
  iv_remote_set_paused(s2, 1);
  run_thread(wake_from_thread, 0);
  CHECK_V2(wait_for_async_wake_then_tick(async_base, 2000, [&] {
    return iv_remote_owed_timer_stale_fires_for_test() == stale_before + 1;
  }));
  CHECK_V2(iv_remote_owed_timer_inflight_for_test() == 0);
  CHECK_V2(ivo_g.sent_op_seq == 0);
  v2_retire(full_caps);

  // 13c. All paused while owed timer armed -> expires without scheduling or re-arming; resume wakes & restores
  v2_reset_section(v2, ep, s1, s2, full_caps);
  s2 = ivr_attach(NULL, 0, 0);
  CHECK_V2(s2 == 2 && iv_remote_resize(s2, 32, 32, 1) == IV_OK);
  CHECK_V2(tick() >= 1);
  v2_retire(full_caps);
  for (int i = 110; i < 115; i++) {
    char src[96];
    snprintf(src, sizeof(src), "float4 pp%d() : SV_Target { return float4(0,0,%d,1); }", i, i);
    CHECK_V2(ivr_shader_create(s1, i, src, (int)strlen(src)) == 1);
  }
  async_base = snap_async_wakes();
  CHECK_V2(tick() >= 1);
  v2_retire(full_caps);
  CHECK_V2(ivo_owed(s1) && ivo_g.owed_timer_armed);
  iv_remote_set_paused(s1, 1);
  iv_remote_set_paused(s2, 1);
  CHECK_V2(wait_for_async_wake_then_tick(async_base, 1500, [&] { return !ivo_g.owed_timer_armed; }));
  CHECK_V2(packets.empty());
  LONG wakes_before_resume = InterlockedCompareExchange(&wakes, 0, 0);
  iv_remote_set_paused(s1, 0);
  CHECK_V2(InterlockedCompareExchange(&wakes, 0, 0) > wakes_before_resume && ivo_g.owed_timer_armed);
  iv_remote_set_paused(s2, 0);

  // 13d. Last detach suppresses background wake; reattach re-arms wake; detach & re-entrant guards inside outside(22)
  v2_reset_section(v2, ep, s1, s2, full_caps);
  iv_remote_win_set_layer_cooldown_for_test(30.0, 60.0, 0.0);
  CHECK_V2(ivr_shader_create(s1, 1, hlsl1, (int)strlen(hlsl1)) == 1);
  CHECK_V2(ivr_shader_run(s1, 1, 20, 16, 16, NULL, 0, NULL, 0, 0) == 1);
  uint64_t l20_seq = ivo_g.next_op_seq;
  CHECK_V2(tick() == 1);
  v2_retire(full_caps);
  std::vector<uint8_t> fail20 =
      make_v3_report(ep, 1, l20_seq, 0, 0, 1, g3d_caps, {IV_OP_FAIL_LAYER_PENDING}, {(uint32_t)l20_seq}, {20});
  iv_remote_ops_report(fail20.data(), fail20.size());
  ivr_detach(s1);
  s1 = 0;
  LONG detached_async = snap_async_wakes();
  Sleep(140);
  CHECK_V2(snap_async_wakes() == detached_async);
  LONG reattach_async = snap_async_wakes();
  detach_in_22_wid = ivr_attach(NULL, 0, 0);
  CHECK_V2(detach_in_22_wid > 0 && iv_remote_resize(detach_in_22_wid, 64, 32, 1) == IV_OK);
  detach_in_22_fired = 0;
  detach_in_22_ep = ep;
  detach_in_22_sink = &v2;
  detach_in_22_restart_rc = IV_OK;
  detach_in_22_resize_rc = IV_OK;
  detach_in_22_config_rc = IV_OK;
  v2_outside_hook = v2_detach_in_22;
  CHECK_V2(wait_for_async_wake_then_tick(reattach_async, 1500, [&] { return detach_in_22_fired == 1; }));
  v2_outside_hook = NULL;
  CHECK_V2(detach_in_22_fired == 1);
  CHECK_V2(detach_in_22_restart_rc == IV_NO_SPACE);
  CHECK_V2(detach_in_22_resize_rc == IV_NO_SPACE);
  CHECK_V2(detach_in_22_config_rc == IV_NO_SPACE);
  v2_retire(full_caps);
  LONG post_detach_async = snap_async_wakes();
  Sleep(120);
  CHECK_V2(snap_async_wakes() == post_detach_async);
  ep += 1;
  CHECK_V2(iv_remote_restart(ep) == IV_OK);
  int s_post = ivr_attach(NULL, 0, 0);
  CHECK_V2(s_post > 0 && iv_remote_resize(s_post, 80, 40, 1) == IV_OK);
  ivr_detach(s_post);
  ep += 1;
  CHECK_V2(iv_remote_configure(&v2, ep) == IV_OK);

  // 13e. Timer creation failure in iv_remote_configure leaves old config intact; re-enabling works
  v2_reset_section(v2, ep, s1, s2, full_caps);
  ivr_detach(s1);
  s1 = 0;
  iv_remote_win_drop_timer_for_test();
  iv_remote_win_set_fail_timer_create_for_test(1);
  CHECK_V2(iv_remote_configure(&v2, ep + 1) == IV_NO_SPACE);
  s1 = ivr_attach(NULL, 0, 0);
  CHECK_V2(s1 > 0 && iv_remote_resize(s1, 64, 32, 1) == IV_OK);
  CHECK_V2(tick() == 1 && packets.back().lease.epoch == ep);
  v2_retire(full_caps);
  ivr_detach(s1);
  s1 = 0;
  iv_remote_win_set_fail_timer_create_for_test(0);
  v2_reset_section(v2, ep, s1, s2, full_caps);
  for (int i = 1; i <= 5; i++) {
    char src[96];
    snprintf(src, sizeof(src), "float4 pt%d() : SV_Target { return float4(%d,0,0,1); }", i, i);
    CHECK_V2(ivr_shader_create(s1, i, src, (int)strlen(src)) == 1);
  }
  fires_before = iv_remote_owed_timer_fires_for_test();
  async_base = snap_async_wakes();
  CHECK_V2(tick() == 1);
  v2_retire(full_caps);
  CHECK_V2(wait_for_async_wake_then_tick(async_base, 1500, [&] {
    return iv_remote_owed_timer_fires_for_test() > fires_before;
  }));
  CHECK_V2(!packets.empty());
  v2_retire(full_caps);

  // 14. Images (5 cases: scene, op-only, layer ref, missing scene, missing op-only)
  v2_reset_section(v2, ep, s1, s2, full_caps);
  int img_ready = ivr_image_load(png.data(), (int)png.size(), 0);
  CHECK_V2(img_ready > 0 && img_ready < 32);
  CHECK_V2(wait_for([&] { return image_state[img_ready] == 1; }));
  // 14a. Scene image ready -> bound & sent
  v2_custom_inst.assign(IV_INSTANCE_FLOATS, 0.0f);
  v2_custom_inst[2] = v2_custom_inst[3] = 8.0f;
  v2_custom_inst[5] = 4;
  v2_custom_inst[20] = (float)img_ready;
  v2_custom_count = 1;
  iv_remote_invalidate(s1);
  CHECK_V2(tick() == 1);
  f = decode_v2_all_latest(full_caps, inst, ops);
  CHECK_V2(update_of(f, (uint32_t)img_ready, 0, 0) != NULL);
  v2_retire(full_caps);
  // 14b. Scene image missing/unready -> whole frame fails (IV_INVALID)
  v2_custom_inst[20] = 999.0f;
  iv_remote_invalidate(s1);
  CHECK_V2(iv_remote_tick(ivr_now()) == IV_INVALID && packets.empty());
  // 14c. Op-only image ready -> best-effort bound & sent with LAYER_RENDER
  int img_op = ivr_image_load(png.data(), (int)png.size(), 0);
  CHECK_V2(img_op > 0 && img_op < 32);
  CHECK_V2(wait_for([&] { return image_state[img_op] == 1; }));
  float lr_inst[IV_INSTANCE_FLOATS] = {};
  lr_inst[2] = lr_inst[3] = 8.0f;
  lr_inst[5] = 4;
  lr_inst[20] = (float)img_op;
  CHECK_V2(ivr_layer_render(s1, 30, 16, 16, 1.0, lr_inst, 1) == 1);
  v2_custom_inst[20] = 0.0f;
  iv_remote_invalidate(s1);
  CHECK_V2(tick() == 1);
  f = decode_v2_all_latest(full_caps, inst, ops);
  CHECK_V2(update_of(f, (uint32_t)img_op, 0, 0) != NULL);
  CHECK_V2(f.op_count == 1 && ops[0].kind == IV_OP_LAYER_RENDER);
  v2_retire(full_caps);
  // 14d. Op-only image missing/freed -> frame STILL succeeds and carries LAYER_RENDER
  lr_inst[20] = 998.0f;
  CHECK_V2(ivr_layer_render(s1, 31, 16, 16, 1.0, lr_inst, 1) == 1);
  iv_remote_invalidate(s1);
  CHECK_V2(tick() == 1);
  f = decode_v2_all_latest(full_caps, inst, ops);
  CHECK_V2(f.op_count == 2 && ops[1].kind == IV_OP_LAYER_RENDER && ops[1].u.layer_render.layer == 31);
  v2_retire(full_caps);
  // 14e. tid > IV_LAYER_TEX_BASE under IV_CAP_SHADER is a layer (not an image) -> succeeds
  v2_custom_inst[20] = (float)(IV_LAYER_TEX_BASE + 1U);
  iv_remote_invalidate(s1);
  CHECK_V2(tick() == 1);
  v2_retire(full_caps);
  v2_custom_inst[20] = 0.0f;
  ivr_image_free(img_ready);
  ivr_image_free(img_op);

  // 15. Real non-empty mesh + negative index rejection
  v2_reset_section(v2, ep, s1, s2, full_caps);
  float verts[3 * IV_MESH_VERT_FLOATS] = {0, 0, 0, 0, 10, 0, 1, 0, 0, 10, 0, 1};
  int32_t good_idx[3] = {0, 1, 2};
  int32_t bad_idx[3] = {0, -1, 2};
  float cmd[IV_MESH_CMD_FLOATS] = {};
  cmd[1] = 3.0f;
  cmd[7] = cmd[8] = 1.0f;
  CHECK_V2(ivr_mesh_draw_batch(s1, 40, 32, 32, 1, verts, 3, bad_idx, 3, cmd, 1) == 0);
  CHECK_V2(ivr_mesh_draw_batch(s1, 40, 32, 32, 1, verts, 3, good_idx, 3, cmd, 1) == 1);
  CHECK_V2(tick() == 1);
  f = decode_v2_all_latest(full_caps, inst, ops);
  CHECK_V2(f.op_count == 1 && ops[0].kind == IV_OP_MESH_DRAW && ops[0].u.mesh_draw.vertex_count == 3 &&
           ops[0].u.mesh_draw.index_count == 3 && ops[0].u.mesh_draw.command_count == 1);
  v2_retire(full_caps);

  // 16. Head-of-queue drop replacement notifying outside(22) with re-entrant present/ops/noop
  {
    const int n_verts = 131060;
    std::vector<float> mverts((size_t)n_verts * IV_MESH_VERT_FLOATS, 0.0f);
    std::vector<float> big_quads((size_t)IV_MAX_INSTANCES * IV_INSTANCE_FLOATS, 0.0f);
    for (int i = 0; i < IV_MAX_INSTANCES; i++) {
      big_quads[(size_t)i * IV_INSTANCE_FLOATS + 2] = 10.0f;
      big_quads[(size_t)i * IV_INSTANCE_FLOATS + 3] = 10.0f;
    }
    for (int sub = 0; sub < 4; sub++) {
      v2_reset_section(v2, ep, s1, s2, full_caps);
      CHECK_V2(iv_remote_resize(s1, 320, 240, 1) == IV_OK);
      // Negative base_ms with fixed clock_override_ms makes settle_at_ms <= now so request_reset fires outside(22) synchronously
      iv_remote_win_set_layer_cooldown_for_test(-100.0, -100.0, 10000.0);
      int img_cached = 0;
      if (sub == 1) {
        // Bind a cached image before the nested-present case so outer IV_STALE must not evict it.
        img_cached = ivr_image_load(png.data(), (int)png.size(), 0);
        CHECK_V2(img_cached > 0 && img_cached < 32);
        CHECK_V2(wait_for([&] { return image_state[img_cached] == 1; }));
        v2_custom_inst.assign(IV_INSTANCE_FLOATS, 0.0f);
        v2_custom_inst[2] = v2_custom_inst[3] = 8.0f;
        v2_custom_inst[5] = 4;
        v2_custom_inst[20] = (float)img_cached;
        v2_custom_count = 1;
        iv_remote_invalidate(s1);
        CHECK_V2(tick() == 1);
        f = decode_v2_all_latest(full_caps, inst, ops);
        CHECK_V2(update_of(f, (uint32_t)img_cached, 0, 0) != NULL);
        v2_retire(full_caps);
        v2_custom_inst.clear();
        v2_custom_count = 1;
      } else {
        CHECK_V2(tick() == 1);
        v2_retire(full_caps);
      }
      const char *ps = "float4 fhol() : SV_Target { return float4(1,1,1,1); }";
      CHECK_V2(ivr_shader_create(s1, 1, ps, (int)strlen(ps)) == 1);
      std::vector<uint8_t> ack1 = make_v3_report(ep, 600 + (uint64_t)sub, 1, 0, 0, 0, g3d_caps, {}, {}, {});
      iv_remote_ops_report(ack1.data(), ack1.size());
      CHECK_V2(ivr_mesh_draw_batch(s1, 200 + sub, 64, 64, 1, mverts.data(), n_verts, good_idx, 3, cmd, 1) == 1);

      hol_subcase = sub;
      hol_fired = 0;
      hol_nested_ok_count = -1;
      v2_outside_hook = v2_hol_outside;
      v2_custom_inst = big_quads;
      v2_custom_count = IV_MAX_INSTANCES;
      iv_result outer_rc = iv_remote_tick(ivr_now());
      v2_outside_hook = NULL;
      v2_custom_inst.clear();
      v2_custom_count = 1;
      CHECK_V2(hol_fired == 1);

      if (sub == 0) {
        // Re-entrant invalid present cleared frame.op_count -> outer sends 0 ops, sent_op_seq=0, owed=1
        CHECK_V2(outer_rc == IV_OK && hol_nested_ok_count == 0 && packets.size() == 1);
        f = decode_v2_all_latest(full_caps, inst, ops);
        CHECK_V2(f.op_count == 0 && ivo_g.sent_op_seq == 0 && ivo_owed(s1));
      } else if (sub == 1) {
        // Re-entrant valid present sent DROP -> outer fails IV_LIMIT, sent_op_seq=2, owed=0
        CHECK_V2(outer_rc == IV_LIMIT && hol_nested_ok_count == 1 && packets.size() == 1);
        f = decode_v2_all_latest(full_caps, inst, ops);
        CHECK_V2(f.op_count == 1 && f.ops_first_seq == 2 && ops[0].kind == IV_OP_LAYER_DROP);
        CHECK_V2(ivo_g.sent_op_seq == 2 && !ivo_owed(s1));
      } else if (sub == 2) {
        // Re-entrant callback queued 2 ops -> outer sends DROP (seq 2), owed=1
        CHECK_V2(outer_rc == IV_OK && hol_nested_ok_count == 3 && packets.size() == 1);
        f = decode_v2_all_latest(full_caps, inst, ops);
        CHECK_V2(f.op_count == 1 && f.ops_first_seq == 2 && ops[0].kind == IV_OP_LAYER_DROP);
        CHECK_V2(ivo_g.sent_op_seq == 2 && ivo_owed(s1));
      } else {
        // Re-entrant callback did nothing -> outer sends DROP (seq 2), sent_op_seq=2, owed=0
        CHECK_V2(outer_rc == IV_OK && packets.size() == 1);
        f = decode_v2_all_latest(full_caps, inst, ops);
        CHECK_V2(f.op_count == 1 && f.ops_first_seq == 2 && ops[0].kind == IV_OP_LAYER_DROP);
        CHECK_V2(ivo_g.sent_op_seq == 2 && !ivo_owed(s1));
      }
      v2_retire(full_caps);
      // Follow-up 1-instance frame
      iv_remote_invalidate(s1);
      CHECK_V2(tick() == 1);
      f = decode_v2_all_latest(full_caps, inst, ops);
      if (sub == 0) {
        CHECK_V2(f.op_count == 1 && f.ops_first_seq == 2 && ops[0].kind == IV_OP_LAYER_DROP && ivo_g.sent_op_seq == 2 &&
                 !ivo_owed(s1));
      } else if (sub == 1) {
        CHECK_V2(f.op_count == 1 && f.ops_first_seq == 2 && ivo_g.sent_op_seq == 2 && !ivo_owed(s1));
        // Cached image was neither dropped nor re-uploaded by the outer IV_STALE retry.
        CHECK_V2(update_of(f, (uint32_t)img_cached, 0, 0) == NULL);
      } else if (sub == 2) {
        CHECK_V2(f.op_count == 3 && f.ops_first_seq == 2 && ivo_g.sent_op_seq == 4 && !ivo_owed(s1));
      } else {
        CHECK_V2(f.op_count == 1 && f.ops_first_seq == 2 && ivo_g.sent_op_seq == 2 && !ivo_owed(s1));
      }
      v2_retire(full_caps);
      if (sub == 1 && img_cached > 0) {
        // Referencing the cached image again must not trigger a re-upload.
        v2_custom_inst.assign(IV_INSTANCE_FLOATS, 0.0f);
        v2_custom_inst[2] = v2_custom_inst[3] = 8.0f;
        v2_custom_inst[5] = 4;
        v2_custom_inst[20] = (float)img_cached;
        v2_custom_count = 1;
        iv_remote_invalidate(s1);
        CHECK_V2(tick() == 1);
        f = decode_v2_all_latest(full_caps, inst, ops);
        CHECK_V2(update_of(f, (uint32_t)img_cached, 0, 0) == NULL);
        v2_retire(full_caps);
        v2_custom_inst.clear();
        v2_custom_count = 1;
        ivr_image_free(img_cached);
      }
    }
  }

  // 17. Queue-saturation destroy/reset exemptions, same-epoch reconfigure after ops, and superseded compile failure
  {
    // 17a. Saturate the unacked op queue, then issue all 6 destroy/reset kinds; every one must reach the wire.
    v2_reset_section(v2, ep, s1, s2, full_caps);
    const char *hlsl_sat = "float4 ps_sat() : SV_Target { return float4(1,0,0,1); }";
    CHECK_V2(ivr_shader_create(s1, 10, hlsl_sat, (int)strlen(hlsl_sat)) == 1);
    const uint8_t buf_data[16] = {1, 2, 3, 4};
    CHECK_V2(ivr_gpu3d_buffer_create(s1, 10, 0, buf_data, (int)sizeof(buf_data)) == 1);
    CHECK_V2(ivr_gpu3d_sampler_create(s1, 10, 0, 0, 1, 1, 0) == 1);
    const uint8_t pipe_desc[4] = {1, 0, 0, 0};
    CHECK_V2(ivr_gpu3d_pipeline_create(s1, 10, pipe_desc, (int)sizeof(pipe_desc)) == 1);
    CHECK_V2(ivr_shader_run(s1, 10, 100, 16, 16, NULL, 0, NULL, 0, 0) == 1);
    CHECK_V2(ivr_shader_run(s1, 10, 101, 16, 16, NULL, 0, NULL, 0, 0) == 1);

    int sat_runs = 0;
    while (sat_runs < (int)IVO_MAX_UNACKED_OPS + 16 &&
           ivr_shader_run(s1, 10, 100, 16, 16, NULL, 0, NULL, 0, 0) == 1) {
      sat_runs++;
    }
    CHECK_V2(sat_runs > 0 && ivo_g.unacked_ops.count == (size_t)IVO_MAX_UNACKED_OPS &&
             ivr_shader_run(s1, 10, 100, 16, 16, NULL, 0, NULL, 0, 0) == 0);

    ivr_gpu3d_buffer_destroy(s1, 10);
    ivr_gpu3d_sampler_destroy(s1, 10);
    ivr_gpu3d_pipeline_destroy(s1, 10);
    ivr_gpu3d_reset(s1);
    ivr_layer_destroy(s1, 100);
    ivr_layer_destroy(s1, 101);
    ivr_shader_destroy(10);

    bool seen_buf_drop = false, seen_samp_drop = false, seen_pipe_drop = false;
    bool seen_g3d_reset = false, seen_prog_drop = false;
    int seen_layer_100_drops = 0, seen_layer_101_drops = 0;
    for (int step = 0; step < 16 && ivo_g.unacked_ops.count > 0; step++) {
      iv_remote_invalidate(s1);
      CHECK_V2(tick() == 1);
      f = decode_v2_all_latest(full_caps, inst, ops);
      for (const iv_op &op : ops) {
        if (op.kind == IV_OP_G3D_BUFFER_DROP && op.u.g3d_buffer_drop.id == 10) seen_buf_drop = true;
        else if (op.kind == IV_OP_G3D_SAMPLER_DROP && op.u.g3d_sampler_drop.id == 10) seen_samp_drop = true;
        else if (op.kind == IV_OP_G3D_PIPELINE_DROP && op.u.g3d_pipeline_drop.id == 10) seen_pipe_drop = true;
        else if (op.kind == IV_OP_G3D_RESET) seen_g3d_reset = true;
        else if (op.kind == IV_OP_LAYER_DROP && op.u.layer_drop.layer == 100) seen_layer_100_drops++;
        else if (op.kind == IV_OP_LAYER_DROP && op.u.layer_drop.layer == 101) seen_layer_101_drops++;
        else if (op.kind == IV_OP_PROGRAM_DROP && op.u.program_drop.id == 10) seen_prog_drop = true;
      }
      v2_retire(full_caps);
      if (f.op_count > 0) {
        uint64_t last_seq = f.ops_first_seq + f.op_count - 1;
        std::vector<uint8_t> rep = make_v3_report(ep, 1, last_seq, 0, 0, 0, g3d_caps, {}, {}, {});
        iv_remote_ops_report(rep.data(), rep.size());
      }
    }
    CHECK_V2(ivo_g.unacked_ops.count == 0);
    CHECK_V2(seen_buf_drop && seen_samp_drop && seen_pipe_drop && seen_g3d_reset);
    CHECK_V2(seen_layer_100_drops == 1 && seen_layer_101_drops == 1 && seen_prog_drop);

    // 17b. Same-epoch reconfigure after ops were sent is rejected with IV_STALE for IV_CAP_SHADER (with or
    // without IV_CAP_IMPORT), while V1 and V2 without IV_CAP_SHADER still succeed; ep + 1 succeeds and allows
    // same-epoch reconfigure before any op is sent in the new epoch.
    ivr_detach(s1);
    s1 = 0;
    iv_remote_sink v2_shader = v2;
    v2_shader.capabilities = IV_CAP_SHADER;
    v2_shader.gpu3d_caps = 0;
    iv_remote_sink v2_noshader = v2;
    v2_noshader.capabilities = 0;
    v2_noshader.gpu3d_caps = 0;
    iv_remote_sink v1_sink = v2;
    v1_sink.abi_version = IV_WIRE_V1;
    v1_sink.capabilities = IV_CAP_BACKDROP;
    v1_sink.gpu3d_caps = 0;
    CHECK_V2(iv_remote_configure(&v2, ep) == IV_STALE);
    CHECK_V2(iv_remote_configure(&v2_shader, ep) == IV_STALE);
    CHECK_V2(iv_remote_configure(&v2_noshader, ep) == IV_OK);
    CHECK_V2(iv_remote_configure(&v1_sink, ep) == IV_OK);
    CHECK_V2(iv_remote_configure(&v2_shader, ep) == IV_STALE);
    CHECK_V2(iv_remote_configure(&v2, ep) == IV_STALE);
    ep += 1;
    CHECK_V2(iv_remote_configure(&v2_shader, ep) == IV_OK);
    CHECK_V2(iv_remote_configure(&v2, ep) == IV_OK);  // no op sent in new epoch yet -> OK
    s1 = ivr_attach(NULL, 0, 0);
    CHECK_V2(s1 == 1 && iv_remote_resize(s1, 64, 32, 1) == IV_OK);

    // 17c. Compile failure on a superseded program definition does not poison the newer definition.
    const char *hlsl_old = "float4 ps_old() : SV_Target { return float4(1,0,0,1); }";
    const char *hlsl_new = "float4 ps_new() : SV_Target { return float4(0,1,0,1); }";
    CHECK_V2(ivr_shader_create(s1, 2, hlsl_old, (int)strlen(hlsl_old)) == 1);
    uint64_t old_seq = ivo_g.next_op_seq;
    CHECK_V2(ivr_shader_create(s1, 2, hlsl_new, (int)strlen(hlsl_new)) == 1);
    uint64_t new_seq = ivo_g.next_op_seq;
    CHECK_V2(new_seq == old_seq + 1);
    CHECK_V2(tick() == 1);
    f = decode_v2_all_latest(full_caps, inst, ops);
    CHECK_V2(f.op_count == 2 && ops[0].kind == IV_OP_PROGRAM && ops[1].kind == IV_OP_PROGRAM);
    v2_retire(full_caps);
    std::vector<uint8_t> rep_sup = make_v3_report(ep, 1, new_seq, 0, 0, 1, g3d_caps,
                                                  {(uint32_t)IV_OP_FAIL_COMPILE}, {(uint32_t)old_seq}, {0});
    iv_remote_ops_report(rep_sup.data(), rep_sup.size());
    CHECK_V2(ivr_shader_run(s1, 2, 200, 16, 16, NULL, 0, NULL, 0, 0) == 1);
    iv_remote_invalidate(s1);
    CHECK_V2(tick() == 1);
    f = decode_v2_all_latest(full_caps, inst, ops);
    CHECK_V2(f.op_count == 1 && ops[0].kind == IV_OP_SHADER_RUN && ops[0].u.shader_run.program == 2 &&
             ops[0].u.shader_run.layer == 200);
    v2_retire(full_caps);
  }

  // 19. Op-image backoff: scene priority, zero lossy LAYER_RENDER, 1-tick Invariant 3, 4-tick stall, largest-first pre-upload, v28 Case 1a
  {
    auto make_raw = [](int w, int h) {
      std::vector<uint8_t> b(16 + (size_t)w * (size_t)h * 4, 0);
      memcpy(b.data(), "MBRAWPRE", 8);
      b[8] = (uint8_t)(w & 255);
      b[9] = (uint8_t)((w >> 8) & 255);
      b[12] = (uint8_t)(h & 255);
      b[13] = (uint8_t)((h >> 8) & 255);
      int id = ivr_image_load(b.data(), (int)b.size(), 0);
      CHECK_V2(id > 0);
      CHECK_V2(wait_for([&] {
        double info[4] = {};
        return ivr_image_info(id, info) == 1;
      }));
      return id;
    };
    auto set_img_row = [](float *r, int id) {
      memset(r, 0, IV_INSTANCE_FLOATS * sizeof(float));
      r[2] = 10.0f;
      r[3] = 10.0f;
      r[5] = 4.0f;
      r[20] = (float)id;
    };
    auto has_img_upload = [](const iv_frame &fr, int id) {
      for (uint32_t u = 0; u < fr.update_count; ++u)
        if (fr.updates[u].id == (uint32_t)id && fr.updates[u].format == IV_BGRA8_PREMUL) return 1;
      return 0;
    };

    // 19a. Defect 1: 256 op-only images must not block a new scene image.
    v2_reset_section(v2, ep, s1, s2, full_caps);
    CHECK_V2(iv_remote_resize(s1, 100, 100, 1) == IV_OK);
    std::vector<int> ids(IV_MAX_UPDATES + 1);
    std::vector<float> rows((size_t)IV_MAX_UPDATES * IV_INSTANCE_FLOATS, 0.0f);
    for (int i = 0; i <= IV_MAX_UPDATES; ++i) ids[i] = make_raw(1, 1);
    v2_retire(full_caps);
    for (int i = 0; i < IV_MAX_UPDATES; ++i) set_img_row(&rows[(size_t)i * IV_INSTANCE_FLOATS], ids[i]);
    v2_custom_inst = rows;
    v2_custom_count = IV_MAX_UPDATES;
    iv_remote_invalidate(s1);
    CHECK_V2(tick() == 1);
    f = decode_v2_all_latest(full_caps, inst, ops);
    CHECK_V2(f.update_count == IV_MAX_UPDATES);
    v2_retire(full_caps);
    CHECK_V2(ivr_layer_render(s1, 301, 16, 16, 1.0, rows.data(), IV_MAX_UPDATES) == 1);
    v2_custom_inst.assign(IV_INSTANCE_FLOATS, 0.0f);
    set_img_row(v2_custom_inst.data(), ids[IV_MAX_UPDATES]);
    v2_custom_count = 1;
    iv_remote_invalidate(s1);
    CHECK_V2(tick() == 1);
    f = decode_v2_all_latest(full_caps, inst, ops);
    CHECK_V2(f.op_count == 0 && has_img_upload(f, ids[IV_MAX_UPDATES]) == 1);
    v2_retire(full_caps);
    v2_custom_inst.clear();
    v2_custom_count = 1;
    for (int id : ids) ivr_image_free(id);

    // 19b. Defect 2 + 4-tick bounded settlement: zero lossy LAYER_RENDER, settles on tick 4.
    v2_reset_section(v2, ep, s1, s2, full_caps);
    CHECK_V2(iv_remote_resize(s1, 100, 100, 1) == IV_OK);
    iv_remote_win_set_layer_cooldown_for_test(2000.0, 64000.0, 50000.0);
    int bigA = make_raw(1088, 1088);
    int bigB = make_raw(1088, 1088);
    v2_retire(full_caps);
    std::vector<float> rowA(IV_INSTANCE_FLOATS, 0.0f), rowB(IV_INSTANCE_FLOATS, 0.0f);
    set_img_row(rowA.data(), bigA);
    set_img_row(rowB.data(), bigB);
    v2_custom_inst = rowA;
    v2_custom_count = 1;
    iv_remote_invalidate(s1);
    CHECK_V2(tick() == 1);
    f = decode_v2_all_latest(full_caps, inst, ops);
    CHECK_V2(has_img_upload(f, bigA) == 1);
    v2_retire(full_caps);
    CHECK_V2(ivr_layer_render(s1, 302, 64, 64, 1.0, rowB.data(), 1) == 1);
    for (int t = 1; t <= 3; ++t) {
      iv_remote_invalidate(s1);
      CHECK_V2(tick() == 1);
      f = decode_v2_all_latest(full_caps, inst, ops);
      CHECK_V2(f.op_count == 0 && ivo_g.unacked_ops.items[0].op.kind == IV_OP_LAYER_RENDER &&
               ivo_g.head_stall_ticks == (uint32_t)t);
      v2_retire(full_caps);
    }
    iv_remote_invalidate(s1);
    CHECK_V2(tick() == 1);
    f = decode_v2_all_latest(full_caps, inst, ops);
    CHECK_V2(f.op_count == 0 && ivo_g.unacked_ops.items[0].op.kind == IV_OP_LAYER_DROP &&
             ivo_g.unacked_ops.items[0].op.u.layer_drop.layer == 302U);
    v2_retire(full_caps);
    v2_custom_inst.clear();
    v2_custom_count = 1;
    ivr_image_free(bigA);
    ivr_image_free(bigB);

    // 19c. Defect 4: Invariant 3 1-tick immediate settlement for >8 MiB head image set.
    v2_reset_section(v2, ep, s1, s2, full_caps);
    CHECK_V2(iv_remote_resize(s1, 100, 100, 1) == IV_OK);
    iv_remote_win_set_layer_cooldown_for_test(2000.0, 64000.0, 60000.0);
    int b1 = make_raw(1088, 1088);
    int b2 = make_raw(1088, 1088);
    v2_retire(full_caps);
    iv_remote_invalidate(s1);
    CHECK_V2(tick() == 1);
    v2_retire(full_caps);
    std::vector<float> two(2 * IV_INSTANCE_FLOATS, 0.0f);
    set_img_row(two.data(), b1);
    set_img_row(two.data() + IV_INSTANCE_FLOATS, b2);
    CHECK_V2(ivr_layer_render(s1, 303, 64, 64, 1.0, two.data(), 2) == 1);
    iv_remote_invalidate(s1);
    CHECK_V2(tick() == 1);
    f = decode_v2_all_latest(full_caps, inst, ops);
    CHECK_V2(f.op_count == 0 && ivo_g.unacked_ops.items[0].op.kind == IV_OP_LAYER_DROP &&
             ivo_g.unacked_ops.items[0].op.u.layer_drop.layer == 303U);
    v2_retire(full_caps);
    ivr_image_free(b1);
    ivr_image_free(b2);

    // 19d. L3 largest-first pre-upload: 24,576 imageless quads (~6.29 MiB) leave ~2.09 MiB per delta packet;
    // 2 small (400x400, 640 KiB) + 1 large (512x512, 1.05 MiB, highest ID):
    // tick 1 fits lg + sm1 (~1.69 MiB) only (not sm2), tick 2 uploads sm2 and emits the op.
    v2_reset_section(v2, ep, s1, s2, full_caps);
    CHECK_V2(iv_remote_resize(s1, 100, 100, 1) == IV_OK);
    iv_remote_win_set_layer_cooldown_for_test(2000.0, 64000.0, 70000.0);
    int sm1 = make_raw(400, 400);
    int sm2 = make_raw(400, 400);
    int lg = make_raw(512, 512);
    CHECK_V2(sm1 < sm2 && sm2 < lg);
    v2_retire(full_caps);
    iv_remote_invalidate(s1);
    CHECK_V2(tick() == 1);
    v2_retire(full_caps);
    std::vector<float> op3(3 * IV_INSTANCE_FLOATS, 0.0f);
    set_img_row(op3.data(), sm1);
    set_img_row(op3.data() + IV_INSTANCE_FLOATS, sm2);
    set_img_row(op3.data() + 2 * IV_INSTANCE_FLOATS, lg);
    CHECK_V2(ivr_layer_render(s1, 304, 64, 64, 1.0, op3.data(), 3) == 1);
    v2_custom_inst.assign((size_t)IV_MAX_INSTANCES * IV_INSTANCE_FLOATS, 0.0f);
    for (int i = 0; i < IV_MAX_INSTANCES; ++i) {
      v2_custom_inst[(size_t)i * IV_INSTANCE_FLOATS + 2] = 4.0f;
      v2_custom_inst[(size_t)i * IV_INSTANCE_FLOATS + 3] = 4.0f;
      v2_custom_inst[(size_t)i * IV_INSTANCE_FLOATS + 11] = 1.0f;
    }
    v2_custom_count = IV_MAX_INSTANCES;
    iv_remote_invalidate(s1);
    CHECK_V2(tick() == 1);
    f = decode_v2_all_latest(full_caps, inst, ops);
    CHECK_V2(f.op_count == 0 && ivo_g.head_stall_ticks == 0);
    CHECK_V2(has_img_upload(f, lg) == 1 && has_img_upload(f, sm1) == 1 && has_img_upload(f, sm2) == 0);
    v2_retire(full_caps);
    iv_remote_invalidate(s1);
    CHECK_V2(tick() == 1);
    f = decode_v2_all_latest(full_caps, inst, ops);
    CHECK_V2(has_img_upload(f, sm2) == 1 && f.op_count == 1 && ivo_g.sent_op_seq >= 1);
    v2_retire(full_caps);
    v2_custom_inst.clear();
    v2_custom_count = 1;
    ivr_image_free(sm1);
    ivr_image_free(sm2);
    ivr_image_free(lg);

    // 19e. v28 three-frame complete loop (prep-eviction -> Case 1a pre-upload -> head emit):
    // A=1025x1024, X=B=611x858, ID(X) < ID(B). Frame 1: scene {A, X} resident.
    // Enqueue head render(B) + suffix render(X).
    // Frame 2: 6,291,656 B delta, IV_DROP(X) only, B unbound, op_count == 0.
    // Frame 3: 8,388,608 B delta, uploads B (Case 1a -> Path F), X unbound, op_count == 0.
    // Frame 4: 6,291,912 B delta, emits 1-instance render(B) (seq=1).
    v2_reset_section(v2, ep, s1, s2, full_caps);
    CHECK_V2(iv_remote_resize(s1, 100, 100, 1) == IV_OK);
    iv_remote_win_set_layer_cooldown_for_test(2000.0, 64000.0, 80000.0);
    int imgA = make_raw(1025, 1024);
    int imgX = make_raw(611, 858);
    int imgB = make_raw(611, 858);
    CHECK_V2(imgX < imgB);
    v2_retire(full_caps);
    std::vector<float> f1(2 * IV_INSTANCE_FLOATS, 0.0f), rX(IV_INSTANCE_FLOATS, 0.0f), rB(IV_INSTANCE_FLOATS, 0.0f);
    set_img_row(f1.data(), imgA);
    set_img_row(f1.data() + IV_INSTANCE_FLOATS, imgX);
    set_img_row(rX.data(), imgX);
    set_img_row(rB.data(), imgB);
    v2_custom_inst = f1;
    v2_custom_count = 2;
    iv_remote_invalidate(s1);
    CHECK_V2(tick() == 1);
    f = decode_v2_all_latest(full_caps, inst, ops);
    CHECK_V2(has_img_upload(f, imgA) == 1 && has_img_upload(f, imgX) == 1);
    v2_retire(full_caps);
    CHECK_V2(ivr_layer_render(s1, 305, 64, 64, 1.0, rB.data(), 1) == 1);
    CHECK_V2(ivr_layer_render(s1, 306, 64, 64, 1.0, rX.data(), 1) == 1);
    v2_custom_inst.assign((size_t)IV_MAX_INSTANCES * IV_INSTANCE_FLOATS, 0.0f);
    set_img_row(v2_custom_inst.data(), imgA);
    for (int i = 1; i < IV_MAX_INSTANCES; ++i) {
      v2_custom_inst[(size_t)i * IV_INSTANCE_FLOATS + 2] = 4.0f;
      v2_custom_inst[(size_t)i * IV_INSTANCE_FLOATS + 3] = 4.0f;
      v2_custom_inst[(size_t)i * IV_INSTANCE_FLOATS + 11] = 1.0f;
    }
    v2_custom_count = IV_MAX_INSTANCES;
    // Frame 2: prep-eviction 6,291,656 B, IV_DROP(X) only.
    iv_remote_invalidate(s1);
    CHECK_V2(tick() == 1);
    f = decode_v2_all_latest(full_caps, inst, ops);
    CHECK_V2((f.flags & IV_FULL_RESOURCES) == 0 && packets.back().bytes.size() == 6291656U && f.op_count == 0 &&
             f.update_count == 1 && f.updates[0].id == (uint32_t)imgX && f.updates[0].format == IV_DROP &&
             has_img_upload(f, imgB) == 0);
    v2_retire(full_caps);
    // Frame 3: Case 1a pre-upload 8,388,608 B, uploads B only.
    iv_remote_invalidate(s1);
    CHECK_V2(tick() == 1);
    f = decode_v2_all_latest(full_caps, inst, ops);
    CHECK_V2((f.flags & IV_FULL_RESOURCES) == 0 && packets.back().bytes.size() == 8388608U && f.op_count == 0 &&
             has_img_upload(f, imgB) == 1 && has_img_upload(f, imgX) == 0);
    v2_retire(full_caps);
    // Frame 4: head emit 6,291,912 B, seq=1.
    iv_remote_invalidate(s1);
    CHECK_V2(tick() == 1);
    f = decode_v2_all_latest(full_caps, inst, ops);
    CHECK_V2((f.flags & IV_FULL_RESOURCES) == 0 && packets.back().bytes.size() == 6291912U && f.op_count == 1 &&
             f.ops_first_seq == 1);
    v2_retire(full_caps);
    v2_custom_inst.clear();
    v2_custom_count = 1;
    ivr_image_free(imgA);
    ivr_image_free(imgX);
    ivr_image_free(imgB);

    // 19f. P2-1 force_sync_replace real trigger:
    // B=1024x1024 sent; 24,576 scene insts referencing B + 4 damage rects + unsent render(new A=1280x1024, 8,191 insts):
    // fires synchronous outside(22) and emits DROP in 6,291,700 B packet without encoding missing-image LAYER_RENDER.
    v2_reset_section(v2, ep, s1, s2, full_caps);
    CHECK_V2(iv_remote_resize(s1, 100, 100, 1) == IV_OK);
    iv_remote_win_set_layer_cooldown_for_test(-100.0, -100.0, 90000.0);
    int fB = make_raw(1024, 1024);
    int fA = make_raw(1280, 1024);
    v2_retire(full_caps);
    std::vector<float> rfB(IV_INSTANCE_FLOATS, 0.0f);
    set_img_row(rfB.data(), fB);
    v2_custom_inst = rfB;
    v2_custom_count = 1;
    iv_remote_invalidate(s1);
    CHECK_V2(tick() == 1);
    f = decode_v2_all_latest(full_caps, inst, ops);
    CHECK_V2(has_img_upload(f, fB) == 1);
    v2_retire(full_caps);
    std::vector<float> opA(8191 * IV_INSTANCE_FLOATS, 0.0f);
    for (int i = 0; i < 8191; ++i) set_img_row(&opA[(size_t)i * IV_INSTANCE_FLOATS], fA);
    CHECK_V2(ivr_layer_render(s1, 307, 64, 64, 1.0, opA.data(), 8191) == 1);
    v2_custom_inst.assign((size_t)IV_MAX_INSTANCES * IV_INSTANCE_FLOATS, 0.0f);
    set_img_row(v2_custom_inst.data(), fB);
    for (int i = 1; i < IV_MAX_INSTANCES; ++i) {
      v2_custom_inst[(size_t)i * IV_INSTANCE_FLOATS + 2] = 4.0f;
      v2_custom_inst[(size_t)i * IV_INSTANCE_FLOATS + 3] = 4.0f;
      v2_custom_inst[(size_t)i * IV_INSTANCE_FLOATS + 11] = 1.0f;
    }
    v2_custom_count = IV_MAX_INSTANCES;
    heard.clear();
    v2_dirty4_once = 1;
    ivr_request_surface(s1);
    CHECK_V2(tick() == 1);
    f = decode_v2_all_latest(full_caps, inst, ops);
    CHECK_V2(heard_has("outside 22 0 0"));
    CHECK_V2(packets.back().bytes.size() == 6291700U && f.op_count == 1 && ops[0].kind == IV_OP_LAYER_DROP &&
             ops[0].u.layer_drop.layer == 307U);
    v2_retire(full_caps);
    v2_custom_inst.clear();
    v2_custom_count = 1;
    ivr_image_free(fB);
    ivr_image_free(fA);
  }

  if (s2 > 0) ivr_detach(s2);
  if (s1 > 0) ivr_detach(s1);
  v2_frame_hook = NULL;
  if (failed == failed_before_v2) printf("remote_win_test: v2 ok\n");
}

int main(void) {
  CoInitializeEx(NULL, COINIT_MULTITHREADED);
  setvbuf(stdout, NULL, _IONBF, 0);
  main_tid = GetCurrentThreadId();
  wake_entered = CreateEventW(NULL, FALSE, FALSE, NULL);
  wake_release = CreateEventW(NULL, TRUE, FALSE, NULL);
  iv_remote_sink sink = {};
  sink.struct_size = sizeof(sink);
  sink.abi_version = IV_WIRE_V1;
  sink.wake = on_wake;
  sink.packet = on_packet;
  sink.hit = on_hit;

  // Whether anything reads the widgets may be said before all else, and is kept.
  iv_remote_ax_counts at_first = {};
  iv_remote_get_ax_counts(&at_first);
  CHECK(at_first.active == 1 && at_first.passes == 0 && at_first.updates == 0 && at_first.bytes == 0);
  CHECK(iv_remote_set_ax_active(0) == IV_OK);

  // 1. a logical surface: no view, sized, asked for, ticked: text and an instance on the wire
  CHECK(ivr_platform() == 3);
  CHECK(ivr_attach(NULL, 0, 0) == -1);  // not configured yet
  CHECK(iv_remote_configure(&sink, 1) == IV_OK);
  CHECK(!ivr_shader_supported() && !ivr_layer_render_supported() && !ivr_gpu3d_enabled());
  int id = ivr_attach(NULL, 0, 0);
  CHECK(id > 0 && iv_remote_view(id) == NULL && ivr_window_state(id) == 1);
  CHECK(iv_remote_configure(&sink, 1) == IV_NO_SPACE);  // not while a surface is attached
  CHECK(tick() == 0);                                  // not sized yet
  CHECK(iv_remote_resize(id, 64, 32, 2) == IV_OK);
  CHECK(iv_remote_resize(id + 1, 64, 32, 2) == IV_STALE && iv_remote_resize(id, 0, 32, 2) == IV_INVALID);
  uint64_t ticket = iv_remote_request(id);
  CHECK(ticket != 0);
  CHECK(tick() == 1);
  CHECK(frames == 1 && frame_w == 64 && frame_h == 32 && frame_scale == 2);
  std::vector<float> inst;
  iv_frame f = decode(packets.back(), inst);
  CHECK(f.flags == (IV_FULL_FRAME | IV_FULL_RESOURCES) && f.width == 128 && f.height == 64);
  CHECK(f.instance_count == 1 && inst[2] == 8 && inst[3] == 8 && f.clear[3] == 1);
  const iv_update *tile = update_of(f, IV_ATLAS_MASK, 0, 0);
  CHECK(tile && tile->format == IV_BGRA8_PREMUL && tile->rect.width == 128);
  int lit = 0;
  for (uint32_t i = 0; tile && i < tile->length; i++) lit += tile->pixels[i] != 0;
  CHECK(lit > 0);
  printf("text tile: %ux%u, %d bytes lit\n", tile ? tile->rect.width : 0, tile ? tile->rect.height : 0, lit);
  iv_gpu_lease first = packets.back().lease;
  iv_remote_presented(&first);
  CHECK(iv_remote_take(id) == ticket && iv_remote_take(id) == 0);
  iv_remote_retire(&first, IV_RELEASED);

  // 2. back pressure: three slots held, the fourth frame waits for one back
  packets.clear();
  for (int i = 0; i < 3; i++) {
    iv_remote_invalidate(id);
    CHECK(tick() == 1);
  }
  iv_remote_invalidate(id);
  CHECK(tick() == 0);
  iv_remote_retire(&first, IV_RELEASED);  // stale: already retired
  CHECK(tick() == 0);
  LONG woke = wakes;
  iv_remote_retire(&packets[0].lease, IV_RELEASED);
  CHECK(wakes > woke);  // the waiting frame asks for a tick
  CHECK(tick() == 1);
  // a ticket canceled earns nothing; a stale presentation earns nothing
  uint64_t t2 = iv_remote_request(id);
  iv_remote_cancel(id, t2);
  iv_remote_retire(&packets[1].lease, IV_RELEASED);
  CHECK(tick() == 1);
  iv_remote_presented(&packets.back().lease);
  iv_remote_presented(&packets[0].lease);
  CHECK(iv_remote_take(id) == 0);
  // a refused packet gives its slot back and the frame is asked for again
  iv_remote_retire(&packets[2].lease, IV_RELEASED);
  iv_remote_retire(&packets[3].lease, IV_RELEASED);
  accept = 0;
  iv_remote_invalidate(id);
  CHECK(iv_remote_tick(ivr_now()) == IV_NO_SPACE && packets.size() == 5);
  accept = 1;
  CHECK(tick() == 1);
  iv_remote_retire(&packets.back().lease, IV_RELEASED);
  iv_remote_retire(&packets[4].lease, IV_RELEASED);
  // a new epoch: everything replayed, the glyph put again in the new atlas
  CHECK(iv_remote_restart(1) == IV_STALE);
  CHECK(iv_remote_restart(2) == IV_OK);
  packets.clear();
  CHECK(tick() == 1);
  f = decode(packets.back(), inst);
  CHECK(packets.back().lease.epoch == 2 && f.flags == (IV_FULL_FRAME | IV_FULL_RESOURCES));
  CHECK(update_of(f, IV_ATLAS_MASK, 0, 0) != NULL);
  iv_remote_retire(&packets.back().lease, IV_RELEASED);

  // 3. windowless input: the nine calls in, the six outputs out
  iv_remote_input_v1 in = {};
  in.struct_size = sizeof(in);
  in.abi_version = 2;
  CHECK(iv_remote_set_input_callbacks(&in) == IV_UNSUPPORTED);
  in.abi_version = IV_REMOTE_INPUT_ABI_V1;
  in.set_cursor = out_cursor;
  in.set_ime = out_ime;
  in.set_clipboard = out_clipboard;
  in.set_hit_rects = out_hit_rects;
  in.set_ax_tree = out_ax_tree;
  in.request_drag = out_drag;
  CHECK(iv_remote_set_input_callbacks(&in) == IV_OK);
  char line[64];
#define HEARD(...) (snprintf(line, sizeof(line), __VA_ARGS__), heard_has(line))
  heard.clear();
  iv_remote_input_pointer(id, IV_REMOTE_POINTER_DOWN, 10, 12, 0, 1, 100);
  CHECK(HEARD("pointer %d 0 10 12 0", id) && HEARD("drag %d", id));
  iv_remote_input_pointer(id, IV_REMOTE_POINTER_MOVE, 11, 13, 0, 0, 101);
  iv_remote_input_pointer(id, IV_REMOTE_POINTER_UP, 11, 13, 0, 0, 102);
  iv_remote_input_pointer(id, IV_REMOTE_POINTER_UP, 11, 13, 0, 0, 103);  // no press: no up
  CHECK(HEARD("pointer %d 1 11 13 0", id) && HEARD("pointer %d 2 11 13 0", id) && heard.size() == 4);
  iv_remote_input_pointer(id, IV_REMOTE_POINTER_DOWN, 5, 5, 2, 0, 104);
  iv_remote_input_pointer(id, IV_REMOTE_POINTER_CANCEL, 5, 5, 2, 0, 105);
  iv_remote_input_pointer(id, IV_REMOTE_POINTER_UP, 5, 5, 2, 0, 106);  // canceled: no up
  iv_remote_input_pointer(id, IV_REMOTE_POINTER_LEAVE, 5, 5, 0, 0, 107);
  CHECK(HEARD("pointer %d 3 -1 -1 2", id) && !HEARD("pointer %d 2 5 5 2", id) && HEARD("pointer %d 7 -1 -1 0", id));
  CHECK(heard.size() == 7 && !HEARD("drag %d", id + 1));
  heard.clear();
  iv_remote_input_pointer(id, IV_REMOTE_POINTER_DOWN, 1, 1, 0, 0, 108);
  iv_remote_input_pointer(id, IV_REMOTE_POINTER_DOWN, 1, 1, 3, 0, 108);
  iv_remote_input_capture_lost(id);
  CHECK(HEARD("pointer %d 3 -1 -1 0", id) && HEARD("pointer %d 3 -1 -1 3", id) && heard.size() == 4);
  iv_remote_input_capture_lost(id);
  CHECK(heard.size() == 4);
  iv_remote_input_wheel(id, 5, 6, 1.5, -2, 5, 2, 110);
  CHECK(HEARD("wheel %d 5 6 1.5 -2 %d", id, 5 | (2 << 4)));
  // keys: the space's down and up told outside, a repeat once, the modifiers alone
  heard.clear();
  CHECK(iv_remote_input_key(id, 1, 1032, 0, 120) == 1);
  CHECK(iv_remote_input_key(id, 1, 1032, 0, 121) == 1);
  CHECK(iv_remote_input_key(id, 0, 1032, 0, 122) == 1 && iv_remote_input_key(id, 0, 1032, 0, 123) == 0);
  CHECK(heard.size() == 5 && HEARD("outside 18 0 1") && HEARD("key %d 1032 0", id) && HEARD("outside 18 0 0") &&
        HEARD("outside 19 1032 0"));
  CHECK(iv_remote_input_key(id, 1, 0, 1, 124) == 0 && HEARD("key %d 0 1", id));
  // a shortcut: the handler consumes one (the app never hears it) and passes another on
  struct Handled {
    static int handler(int, int code, int mods, void *context) {
      *(int *)context += 1;
      return code == 1000 + 'k' && mods == 2;
    }
    static void observer(int, int code, int) { hear("observed %d", code); }
  };
  int asked = 0;
  iv_remote_set_unhandled_key_handler(id, Handled::handler, &asked);
  heard.clear();
  CHECK(iv_remote_input_key(id, 1, 1000 + 'k', 2, 130) == 1 && asked == 1 && heard.empty());
  CHECK(iv_remote_input_key(id, 1, 1000 + 'j', 2, 131) == 1 && asked == 2 && HEARD("key %d %d 2", id, 1000 + 'j'));
  CHECK(iv_remote_input_key(id, 1, 7, 2, 132) == 1 && asked == 2);  // a named key is no shortcut
  iv_remote_set_unhandled_key(id, Handled::observer);
  CHECK(iv_remote_input_key(id, 1, 1000 + 'k', 8, 133) == 1 && HEARD("observed %d", 1000 + 'k') && asked == 2 &&
        HEARD("key %d %d 8", id, 1000 + 'k'));
  // focus: lost, the keys held let go and the state told; back
  iv_remote_input_focus(id, 1);
  CHECK(ivr_window_state(id) == 3 && HEARD("state 3"));
  heard.clear();
  iv_remote_input_focus(id, 0);
  CHECK(HEARD("outside 19 %d 0", 1000 + 'j') && HEARD("outside 19 7 0") && HEARD("state 1"));
  CHECK(ivr_window_state(id) == 1 && iv_remote_input_key(id, 0, 7, 0, 140) == 0);
  // UTF-16 text: a surrogate pair, a composition and its commit
  const uint16_t composing[] = {0xD83D, 0xDE00, 'a', 0x4E2D};
  iv_remote_input_text_utf16(id, 1, composing, 4, 1, 2);
  iv_remote_input_text_utf16(id, 2, composing + 3, 1, 0, 0);
  CHECK(HEARD("text %d 1 \xF0\x9F\x98\x80" "a\xE4\xB8\xAD 1 2", id) && HEARD("text %d 2 \xE4\xB8\xAD 0 0", id));
  // hit testing: the sink alone, then the hit rects first
  CHECK(iv_remote_hit_test(id, 50, 20) == 1 && hits == 1);
  const double rects[4] = {0, 0, 20, 20};
  iv_remote_set_hit_rects(id, rects, 1);
  CHECK(HEARD("hit_rects %d 1 20", id));
  CHECK(iv_remote_hit_test(id, 50, 20) == 0 && hits == 1);
  hit_answer = 0;
  CHECK(iv_remote_hit_test(id, 5, 5) == 0 && hits == 2);
  hit_answer = 1;
  CHECK(iv_remote_hit_test(id, 5, 5) == 1 && iv_remote_hit_test(id + 1, 5, 5) == 0);
  // an AX action asks for a frame; in it the app reads the action and gives its outputs
  const char *action = "{\"id\":4,\"action\":\"activate\"}";
  iv_remote_get_ax_counts(&at_first);
  CHECK(at_first.active == 0 && at_first.passes == 0 && at_first.updates == 0);
  CHECK(iv_remote_set_ax_active(1) == IV_OK && heard_has("ax_tree " + std::to_string(id) + " 6 T"));
  outputs = 1;
  iv_remote_input_ax_action(id, action, strlen(action));
  heard.clear();
  CHECK(tick() == 1);
  outputs = 0;
  CHECK(ax_seen == 1 && ax_message == action);
  CHECK(HEARD("cursor %d 3", id) && HEARD("ime %d 1 1 2 3 4 ab 1 1", id) && HEARD("clipboard hey") &&
        HEARD("ax_tree %d 5 T", id));
  CHECK(ax_within == IV_BUSY);  // (not from a callback)
  iv_remote_retire(&packets.back().lease, IV_RELEASED);

  // Nothing reads it any more: what was kept let go of at once, nothing told, an action still the app's.
  iv_remote_ax_counts had = {}, has = {};
  iv_remote_get_ax_counts(&had);
  CHECK(had.updates == 2 && had.bytes == 6 + 5 && had.passes >= 1 && had.active == 1);
  heard.clear();
  CHECK(iv_remote_set_ax_active(1) == IV_OK && heard.empty());  // (as it was)
  CHECK(iv_remote_set_ax_active(0) == IV_OK && heard.size() == 1 && HEARD("ax_now %d 0", id));
  CHECK(iv_remote_set_ax_active(0) == IV_OK && heard.size() == 1);
  ax_hook = 1;
  ax_seen = 0;
  iv_remote_input_ax_action(id, action, strlen(action));
  heard.clear();
  CHECK(tick() == 1);
  CHECK(ax_seen == 1 && ax_on == 0 && heard.empty());
  iv_remote_retire(&packets.back().lease, IV_RELEASED);
  iv_remote_get_ax_counts(&has);
  CHECK(has.active == 0 && has.passes == had.passes && has.updates == had.updates && has.bytes == had.bytes);
  // Something does again: told whole before the call returns.
  CHECK(iv_remote_set_ax_active(1) == IV_OK && HEARD("ax_tree %d 6 T", id));
  iv_remote_get_ax_counts(&has);
  CHECK(has.updates == had.updates + 1 && has.bytes == had.bytes + 6 && has.passes > had.passes);
  // Where the app cannot yet, its next frame does.
  CHECK(iv_remote_set_ax_active(0) == IV_OK);
  ax_now_refused = 1;
  CHECK(iv_remote_set_ax_active(1) == IV_OK);
  ax_now_refused = 0;
  CHECK(tick() == 1 && ax_on == 1);
  iv_remote_retire(&packets.back().lease, IV_RELEASED);

  // What takes the tree gone first, then said to be inactive: let go of all the same, so the next is told whole.
  CHECK(iv_remote_set_ax_active(0) == IV_OK && iv_remote_set_ax_active(1) == IV_OK && ax_kept);
  CHECK(iv_remote_set_input_callbacks(NULL) == IV_OK && iv_remote_set_ax_active(0) == IV_OK && !ax_kept);
  heard.clear();
  CHECK(iv_remote_set_input_callbacks(&in) == IV_OK && heard.empty());
  CHECK(iv_remote_set_ax_active(1) == IV_OK && HEARD("ax_tree %d 6 T", id));
  // Said to be active first, what takes the tree given after: told whole as it is.
  CHECK(iv_remote_set_input_callbacks(NULL) == IV_OK && iv_remote_set_ax_active(0) == IV_OK);
  heard.clear();
  CHECK(iv_remote_set_ax_active(1) == IV_OK && heard.empty());
  CHECK(iv_remote_set_input_callbacks(&in) == IV_OK && HEARD("ax_tree %d 6 T", id));
  // Active all along: another is told whole, the same one nothing.
  heard.clear();
  CHECK(iv_remote_set_input_callbacks(&in) == IV_OK && heard.empty());
  CHECK(iv_remote_set_input_callbacks(NULL) == IV_OK && heard.empty());
  CHECK(iv_remote_set_input_callbacks(&in) == IV_OK && HEARD("ax_tree %d 6 T", id));
  iv_remote_input_v1 another = in;
  another.context = &another;
  heard.clear();
  CHECK(iv_remote_set_input_callbacks(&another) == IV_OK && HEARD("ax_tree %d 6 T", id));
  // Given from within a frame: the app is asked for all of it, and tells it with the next.
  ax_register = &in;
  ax_message.clear();
  iv_remote_input_ax_action(id, action, strlen(action));
  heard.clear();
  CHECK(tick() == 1 && ax_message == action && !HEARD("ax_tree %d 6 T", id));
  iv_remote_retire(&packets.back().lease, IV_RELEASED);
  CHECK(tick() == 1 && ax_message == "{\"action\":\"resend\",\"wid\":" + std::to_string(id) + "}");
  iv_remote_retire(&packets.back().lease, IV_RELEASED);
  ax_hook = 0;

  // 4. images decoded off the main thread: WIC's PNG, MBRAWPRE and a picture of nothing
  const uint8_t bgra[3 * 2 * 4] = {0, 0, 255, 255, 0, 255, 0, 255, 255, 0, 0, 255,
                                   10, 20, 30, 255, 40, 50, 60, 255, 70, 80, 90, 255};
  std::vector<uint8_t> png = png_of(bgra, 3, 2);
  CHECK(!png.empty());
  uint8_t raw[16 + 2 * 2 * 4] = {'M', 'B', 'R', 'A', 'W', 'P', 'R', 'E', 2, 0, 0, 0, 2, 0, 0, 0,
                                 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
                                 0x10, 0x20, 0x30, 0x40, 0x80, 0x70, 0x60, 0xFF};
  const uint8_t junk[5] = {1, 2, 3, 4, 5};
  LONG before = wakes;
  int png_id = ivr_image_load(png.data(), (int)png.size(), 0);
  int raw_id = ivr_image_load(raw, (int)sizeof(raw), 0);
  int junk_id = ivr_image_load(junk, 5, 0);
  CHECK(png_id > 0 && png_id < 8 && raw_id > 0 && raw_id < 8 && junk_id > 0 && junk_id < 8);
  double info[4] = {};
  CHECK(ivr_image_info(png_id, info) == 0 || ivr_image_info(png_id, info) == 1);
  CHECK(wait_for([&] { return image_state[png_id] && image_state[raw_id] && image_state[junk_id]; }));
  CHECK(wakes > before);  // each decode woke the sink from its thread
  CHECK(image_state[png_id] == 1 && image_state[raw_id] == 1 && image_state[junk_id] == -1);
  CHECK(ivr_image_info(png_id, info) == 1 && info[0] == 3 && info[1] == 2 && info[2] == 3 && info[3] == 2);
  uint8_t rgba[24];
  CHECK(ivr_image_pixels(png_id, rgba, 23) == 0 && ivr_image_pixels(png_id, rgba, 24) == 1);
  for (int i = 0; i < 6; i++)
    CHECK(rgba[4 * i] == bgra[4 * i + 2] && rgba[4 * i + 1] == bgra[4 * i + 1] && rgba[4 * i + 2] == bgra[4 * i] &&
          rgba[4 * i + 3] == bgra[4 * i + 3]);
  CHECK(ivr_image_pixels(raw_id, rgba, 16) == 1 && memcmp(rgba, raw + 16, 16) == 0);
  // bound to the frame that draws it: the packet carries its BGRA pixels
  draw_image = png_id;
  iv_remote_invalidate(id);
  CHECK(tick() == 1);
  f = decode(packets.back(), inst);
  const iv_update *pic = update_of(f, (uint32_t)png_id, 0, 0);
  CHECK(pic && pic->format == IV_BGRA8_PREMUL && pic->rect.width == 3 && pic->rect.height == 2 &&
        pic->length == 24 && memcmp(pic->pixels, bgra, 24) == 0);
  CHECK(f.instance_count == 2 && inst[64 + 20] == (float)png_id);
  iv_remote_retire(&packets.back().lease, IV_RELEASED);
  draw_image = raw_id;
  iv_remote_invalidate(id);
  CHECK(tick() == 1);
  f = decode(packets.back(), inst);
  pic = update_of(f, (uint32_t)raw_id, 0, 0);
  CHECK(pic && pic->format == IV_BGRA8_PREMUL && pic->rect.width == 2 && pic->pixels[0] == 0x33 &&
        pic->pixels[2] == 0x11 && pic->pixels[3] == 0x44);
  iv_remote_retire(&packets.back().lease, IV_RELEASED);
  // freed: dropped from the surface, a frame asked for
  draw_image = 0;
  ivr_image_free(png_id);
  ivr_image_free(raw_id);
  ivr_image_free(junk_id);
  CHECK(ivr_image_info(png_id, info) == -1 && ivr_image_pixels(raw_id, rgba, 24) == 0);
  CHECK(tick() == 1);
  f = decode(packets.back(), inst);
  CHECK(!update_of(f, (uint32_t)png_id, 0, 0) || update_of(f, (uint32_t)png_id, 0, 0)->format == IV_DROP);
  iv_remote_retire(&packets.back().lease, IV_RELEASED);

  // 5. calls and wakes from elsewhere: mb_app_call from a thread runs on the main thread at the next tick
  int ran = 0;
  CHECK(mb_app_call(note_thread, &ran) == 1 && ran == 1 && called_on == GetCurrentThreadId());
  before = wakes;
  HANDLE th = CreateThread(NULL, 0, post_from_thread, &ran, 0, NULL);
  CHECK(th != NULL);
  if (th) {
    WaitForSingleObject(th, INFINITE);
    CloseHandle(th);
  }
  CHECK(ran == 1 && wakes >= before + 2);
  CHECK(tick() == 1);  // (ivr_wake_ptr: every surface asked for a frame)
  CHECK(ran == 2 && called_on == GetCurrentThreadId());
  iv_remote_retire(&packets.back().lease, IV_RELEASED);
  // a timer: the sink woken from the pool's thread, every surface asked for a frame
  before = wakes;
  int drawn = frames;
  ivr_wake_after(15);
  CHECK(tick() == 0);
  CHECK(wait_for([&] { return frames > drawn; }) && wakes > before);
  iv_remote_retire(&packets.back().lease, IV_RELEASED);
  double wall = ivr_wall(), now = (double)time(NULL) * 1000;
  CHECK(wall > now - 5000 && wall < now + 5000);

  // mb_app_call from a thread over and over while the main thread ticks: every call runs, on the main thread
  run_thread(post_many, 1);
  iv_remote_tick(ivr_now());
  CHECK(calls_ran == 2000);
  // a call run as a tick takes in the inbox: a nested tick refused, a call it posts left for the next tick
  run_thread(post_outer, 0);
  iv_remote_tick(ivr_now());
  CHECK(nested_rc == IV_NO_SPACE && inner_ran == 0);
  iv_remote_tick(ivr_now());
  CHECK(inner_ran == 1);
  for (const Packet &p : packets) iv_remote_retire(&p.lease, IV_RELEASED);

  // 6. embed flags: click-through cancels the presses and takes no pointer; non-activating lets focus go
  heard.clear();
  iv_remote_input_pointer(id, IV_REMOTE_POINTER_DOWN, 2, 2, 0, 0, 200);
  iv_remote_flags(id, MB_EMBED_CLICK_THROUGH | 64);  // (unknown bits dropped)
  CHECK(HEARD("pointer %d 3 -1 -1 0", id) && iv_remote_hit_test(id, 5, 5) == 0);
  size_t told = heard.size();
  iv_remote_input_pointer(id, IV_REMOTE_POINTER_DOWN, 2, 2, 0, 0, 201);
  iv_remote_input_wheel(id, 2, 2, 0, 1, 1, 0, 202);
  CHECK(heard.size() == told);
  iv_remote_flags(id, 0);
  CHECK(iv_remote_hit_test(id, 5, 5) == 1);
  iv_remote_input_focus(id, 1);
  CHECK(iv_remote_input_key(id, 1, 1000 + 'q', 0, 210) == 1 && ivr_window_state(id) == 3);
  heard.clear();
  iv_remote_flags(id, MB_EMBED_NON_ACTIVATING);
  CHECK(HEARD("outside 19 %d 0", 1000 + 'q') && HEARD("state 1") && ivr_window_state(id) == 1);
  iv_remote_input_focus(id, 1);
  CHECK(ivr_window_state(id) == 1);  // never taken
  iv_remote_flags(id, 0);
  iv_remote_input_focus(id, 1);
  CHECK(ivr_window_state(id) == 3);
  // both turned on while pressed and focused, the app detaching the surface as its press is canceled and attaching
  // another (the same id): the new surface is neither unfocused nor told the old one's keys
  iv_remote_input_pointer(id, IV_REMOTE_POINTER_DOWN, 2, 2, 0, 0, 220);
  CHECK(iv_remote_input_key(id, 1, 1000 + 'r', 0, 221) == 1);
  detach_on_cancel = id;
  heard.clear();
  iv_remote_flags(id, MB_EMBED_CLICK_THROUGH | MB_EMBED_NON_ACTIVATING);
  CHECK(reattached == id && HEARD("pointer %d 3 -1 -1 0", id) && heard.size() == 1);
  CHECK(ivr_window_state(id) == 1 && iv_remote_hit_test(id, 5, 5) == 1 && iv_remote_resize(id, 64, 32, 2) == IV_OK);
  iv_remote_input_focus(id, 1);
  CHECK(ivr_window_state(id) == 3 && heard.size() == 2 && HEARD("state 3"));

  // 7. one surface's refused glyphs ask for one frame: another surface's frames never ask again for them
  int other = ivr_attach(NULL, 0, 0);
  CHECK(other > 0 && iv_remote_resize(other, 32, 32, 1) == IV_OK);
  // (the other draws 8 frames in a row: each drawn whole would end a shared refusal and A would ask again each tick)
  CHECK(other > id && other < 8);
  flood_id = id;
  animate_id = other;
  animate_left = 8;
  frames_of[id] = frames_of[other] = 0;
  iv_remote_invalidate(id);
  int quiet = 0, ticks = 0, limited = 0;
  for (; ticks < 60 && quiet < 5; ticks++) {
    size_t had = packets.size();
    int drawn_before = frames;
    LONG woke_before = wakes;
    limited += iv_remote_tick(ivr_now()) == IV_LIMIT;
    for (size_t i = had; i < packets.size(); i++) {
      CHECK(packets[i].lease.surface == (uint32_t)other);  // A's refused frames send nothing
      iv_remote_retire(&packets[i].lease, IV_RELEASED);
    }
    quiet = frames == drawn_before && wakes == woke_before ? quiet + 1 : 0;
  }
  printf("refused atlas: %d refused ticks, A %d frames, B %d frames, quiet after %d ticks\n", limited,
         frames_of[id], frames_of[other], ticks);
  CHECK(limited >= 1 && frames_of[id] >= 2 && frames_of[id] <= 3 && frames_of[other] >= 9 && quiet == 5);
  animate_id = 0;
  flood_id = 0;
  ivr_detach(other);

  // 7b. a single surface exceeding the atlas budget stops within <= 3 frames, and completes all glyphs when shrunk
  int single_s = ivr_attach(NULL, 0, 0);
  CHECK(single_s > 0 && single_s < 8 && iv_remote_resize(single_s, 64, 32, 2) == IV_OK);
  single_tile_id = single_s;
  single_tile_want = 129;
  single_tile_seen = -1;
  frames_of[single_s] = 0;
  iv_remote_invalidate(single_s);
  int sq = 0, st = 0, slimited = 0;
  for (; st < 20 && sq < 5; st++) {
    size_t had = packets.size();
    int drawn_before = frames;
    LONG woke_before = wakes;
    slimited += iv_remote_tick(ivr_now()) == IV_LIMIT;
    for (size_t i = had; i < packets.size(); i++) iv_remote_retire(&packets[i].lease, IV_RELEASED);
    sq = frames == drawn_before && wakes == woke_before ? sq + 1 : 0;
  }
  printf("single oversized: %d refused ticks, %d frames, quiet after %d ticks\n", slimited, frames_of[single_s], sq);
  CHECK(slimited >= 1 && frames_of[single_s] >= 2 && frames_of[single_s] <= 3 && sq == 5);
  single_tile_want = 10;
  frames_of[single_s] = 0;
  iv_remote_invalidate(single_s);
  size_t had_fit = packets.size();
  CHECK(iv_remote_tick(ivr_now()) == IV_OK && frames_of[single_s] == 1 && single_tile_placed_n == 10);
  for (size_t i = had_fit; i < packets.size(); i++) iv_remote_retire(&packets[i].lease, IV_RELEASED);
  single_tile_id = 0;
  single_tile_want = 0;
  ivr_detach(single_s);

  // 8. the last surface detached: no wake from another thread reaches the old sink, whose context may be gone
  LONG first_sink = 0, second_sink = 0;
  ivr_wake_after(20);
  ivr_detach(id);
  CHECK(iv_remote_hit_test(id, 5, 5) == 0 && ivr_window_state(id) == 0 && iv_remote_take(id) == 0);
  before = wakes;
  Sleep(80);
  CHECK(wakes == before);  // the timer stopped
  sink.context = &first_sink;
  CHECK(iv_remote_configure(&sink, 3) == IV_OK);
  id = ivr_attach(NULL, 0, 0);
  CHECK(id > 0 && iv_remote_resize(id, 16, 16, 1) == IV_OK);
  int late = ivr_image_load(png.data(), (int)png.size(), 0);
  CHECK(late > 0);
  ivr_detach(id);  // (its decode still running, or done and waiting in the inbox)
  before = wakes;
  Sleep(300);
  CHECK(wakes == before);
  id = ivr_attach(NULL, 0, 0);  // attached again: woken again, from the thread
  before = wakes;
  LONG first_before = first_sink;
  run_thread(wake_from_thread, 0);
  CHECK(wakes > before && first_sink > first_before);
  CHECK(wait_for([&] { return image_state[late] == 1; }));
  ivr_image_free(late);
  // a wake under way on another thread as the last surface detaches: the detach waits for it to return, and the
  // next sink's wakes never reach the old context
  wake_blocks = 1;
  HANDLE waker = CreateThread(NULL, 0, wake_from_thread, NULL, 0, NULL);
  CHECK(waker && WaitForSingleObject(wake_entered, 5000) == WAIT_OBJECT_0);
  HANDLE releaser = CreateThread(NULL, 0, release_later, NULL, 0, NULL);
  ivr_detach(id);
  double detached_at = ivr_now();
  CHECK(released_at > 0 && detached_at >= released_at);
  wake_blocks = 0;
  if (waker) WaitForSingleObject(waker, INFINITE), CloseHandle(waker);
  if (releaser) WaitForSingleObject(releaser, INFINITE), CloseHandle(releaser);
  LONG old_count = first_sink;
  sink.context = &second_sink;
  CHECK(iv_remote_configure(&sink, 4) == IV_OK);
  id = ivr_attach(NULL, 0, 0);
  LONG second_before = second_sink;
  run_thread(wake_from_thread, 0);
  CHECK(first_sink == old_count && second_sink > second_before);
  ivr_detach(id);

  run_v2_tests(png);

  // 9. Surface-scoped ivr_wake_after / ivr_wake_after_for, deadline isolation, failed-encode recovery,
  //    and zero-damage unchanged-frame skip parity with macOS.
  {
    iv_remote_sink scfg = {};
    scfg.struct_size = sizeof(scfg);
    scfg.abi_version = IV_WIRE_V2;
    scfg.wake = on_wake;
    scfg.packet = on_packet;
    scfg.hit = on_hit;
    scfg.capabilities = IV_CAP_SHADER | IV_CAP_LAYER;
    uint64_t sep = 900;
    CHECK(iv_remote_configure(&scfg, sep) == IV_OK);
    int s1 = ivr_attach(NULL, 0, 0), s2 = ivr_attach(NULL, 0, 0);
    CHECK(s1 == 1 && s2 == 2);
    CHECK(iv_remote_resize(s1, 64, 64, 1) == IV_OK && iv_remote_resize(s2, 64, 64, 1) == IV_OK);

    static int sc_frames[4] = {};
    static int sc_wake_wid = 0;
    static int sc_wake_target = 0;  // 0: ivr_wake_after; >0: ivr_wake_after_for(target, ms)
    static double sc_wake_ms = 0;
    static int sc_dirty_mode = 0;  // 0=none, 1=(0,0,0,0), 2=oob, 3=neg-h, 4=rect
    static double sc_clear_r = 0.0;
    static int sc_count = 1;
    static int sc_img_id = 0;
    static int sc_bad_expand = 0;
    static int sc_abort_mode = 0;  // 0=none, 1=explicit abort before present, 2=return without present
    static float sc_box_r = 1.0f, sc_box_b = 0.0f;
    v2_frame_hook = [](int wid, double, double, double, double) {
      if (wid > 0 && wid < 4) sc_frames[wid]++;
      if (sc_wake_wid == wid) {
        int target = sc_wake_target;
        sc_wake_wid = 0;
        sc_wake_target = 0;
        if (target > 0) ivr_wake_after_for(target, sc_wake_ms);
        else ivr_wake_after(sc_wake_ms);
      }
      if (wid == 1) {
        if (sc_dirty_mode == 1) ivr_dirty(0, 0, 0, 0);
        else if (sc_dirty_mode == 2) ivr_dirty(500, 500, 10, 10);
        else if (sc_dirty_mode == 3) ivr_dirty(0, 0, 10, -1);
        else if (sc_dirty_mode == 4) ivr_dirty(2, 2, 10, 10);
        if (sc_abort_mode == 1) {
          sc_abort_mode = 0;
          iv_remote_abort(wid);
        } else if (sc_abort_mode == 2) {
          sc_abort_mode = 0;
          return;
        }
      }
      float rows[2][64] = {};
      rows[0][2] = rows[0][3] = 8;
      if (wid == 1) {
        rows[0][8] = sc_box_r;
        rows[0][10] = sc_box_b;
      }
      if (sc_img_id > 0 && wid == 1) {
        rows[0][5] = 4;
        rows[0][20] = (float)sc_img_id;
      }
      rows[1][2] = rows[1][3] = 4;
      int cnt = (wid == 1 && sc_bad_expand) ? -1 : (wid == 1 ? sc_count : 1);
      ivr_present(&rows[0][0], cnt, sc_clear_r, 0, 0);
    };
    iv_base s1_base = {};
    iv_frame last_s1_frame = {};
    float last_s1_rgb[3] = {};
    auto retire_all_new = [&](size_t from) {
      for (size_t i = from; i < packets.size(); ++i) {
        if (packets[i].lease.surface == (uint32_t)s1) {
          if (packets[i].lease.epoch != s1_base.epoch || packets[i].lease.generation != s1_base.generation)
            s1_base = {packets[i].lease.epoch, packets[i].lease.generation, 0, (uint32_t)s1, 0, scfg.capabilities, IV_WIRE_V2};
          std::vector<float> tmp(8 * 64, 0);
          iv_frame f = {};
          f.struct_size = sizeof(f);
          CHECK(iv_wire_decode(packets[i].bytes.data(), packets[i].bytes.size(), &s1_base, &f, tmp.data(), tmp.size()) == IV_OK);
          s1_base.serial = f.serial;
          s1_base.atlas_generation = f.atlas_generation;
          last_s1_frame = f;
          if (f.instance_count > 0) {
            last_s1_rgb[0] = tmp[8];
            last_s1_rgb[1] = tmp[9];
            last_s1_rgb[2] = tmp[10];
          }
        }
        iv_remote_retire(&packets[i].lease, IV_RELEASED);
      }
    };

    size_t p0 = packets.size();
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() == p0 + 2);
    retire_all_new(p0);

    // (a) ivr_wake_after during surface 2's frame wakes ONLY surface 2 via real threadpool timer.
    sc_wake_wid = s2;
    sc_wake_target = 0;
    sc_wake_ms = 25;
    ivr_request_surface(s2);
    p0 = packets.size();
    LONG async_base = async_wakes;
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() == p0 + 1);
    retire_all_new(p0);
    int f1_before = sc_frames[s1], f2_before = sc_frames[s2];
    p0 = packets.size();
    CHECK(wait_for_async_wake_then_tick(async_base, 1500, [&] { return sc_frames[s2] > f2_before; }));
    CHECK(sc_frames[s1] == f1_before && sc_frames[s2] == f2_before + 1);
    retire_all_new(p0);

    // (a2) Logical window switch: ivr_wake_after_for(s2, 25) during s1's frame wakes ONLY s2.
    sc_wake_wid = s1;
    sc_wake_target = s2;
    sc_wake_ms = 25;
    ivr_request_surface(s1);
    p0 = packets.size();
    async_base = async_wakes;
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() == p0 + 1);
    retire_all_new(p0);
    f1_before = sc_frames[s1];
    f2_before = sc_frames[s2];
    p0 = packets.size();
    CHECK(wait_for_async_wake_then_tick(async_base, 1500, [&] { return sc_frames[s2] > f2_before; }));
    CHECK(sc_frames[s1] == f1_before && sc_frames[s2] == f2_before + 1);
    retire_all_new(p0);

    // (a3) Unknown positive wid in ivr_wake_after_for(999, 15) must not broadcast.
    f1_before = sc_frames[s1];
    f2_before = sc_frames[s2];
    ivr_wake_after_for(999, 15);
    Sleep(50);
    CHECK(iv_remote_tick(ivr_now()) == IV_OK);
    CHECK(sc_frames[s1] == f1_before && sc_frames[s2] == f2_before);

    // (a3b) Background-thread ivr_wake_after_for(s2, 30): wakes live s2 (never s1), and after detach + reuse
    //       of wid=2 must NOT wake the new surface.
    {
      struct BgArg { int wid; double ms; };
      auto spawn_bg = [](int wid, double ms) {
        BgArg bg = {wid, ms};
        HANDLE th = CreateThread(NULL, 0, [](LPVOID p) -> DWORD {
          BgArg *a = (BgArg *)p;
          ivr_wake_after_for(a->wid, a->ms);
          return 0;
        }, &bg, 0, NULL);
        CHECK(th != NULL && WaitForSingleObject(th, 2000) == WAIT_OBJECT_0);
        if (th) CloseHandle(th);
      };
      f1_before = sc_frames[s1];
      f2_before = sc_frames[s2];
      p0 = packets.size();
      async_base = async_wakes;
      spawn_bg(s2, 30.0);
      CHECK(wait_for_async_wake_then_tick(async_base, 1500, [&] { return sc_frames[s2] > f2_before; }));
      CHECK(sc_frames[s1] == f1_before && sc_frames[s2] == f2_before + 1);
      retire_all_new(p0);
      spawn_bg(s2, 30.0);
      ivr_detach(s2);
      s2 = ivr_attach(NULL, 0, 0);
      CHECK(s2 == 2 && iv_remote_resize(s2, 64, 64, 1) == IV_OK);
      p0 = packets.size();
      CHECK(iv_remote_tick(ivr_now()) == IV_OK);
      retire_all_new(p0);
      f1_before = sc_frames[s1];
      f2_before = sc_frames[s2];
      Sleep(80);
      CHECK(iv_remote_tick(ivr_now()) == IV_OK);
      CHECK(sc_frames[s1] == f1_before && sc_frames[s2] == f2_before);
    }

    // (a3c) Same-surface >64 independent deadlines: #65 (later tail deadline) must survive and fire.
    {
      double t_tail0 = ivr_now();
      for (int k = 0; k < 64; ++k) ivr_wake_after_for(s1, 5.0 + (double)k * 1.2);
      ivr_wake_after_for(s1, 260.0);
      while (ivr_now() - t_tail0 < 120.0) {
        Sleep(10);
        p0 = packets.size();
        CHECK(iv_remote_tick(ivr_now()) == IV_OK);
        retire_all_new(p0);
      }
      f1_before = sc_frames[s1];
      async_base = async_wakes;
      p0 = packets.size();
      CHECK(wait_for_async_wake_then_tick(async_base, 1500, [&] { return sc_frames[s1] > f1_before; }));
      retire_all_new(p0);
    }

    // (a4) Deadline table saturation isolation: 300 distinct future wakes on s1 must NOT starve s2,
    //      even after detaching s1.
    for (int k = 1; k <= 300; ++k) ivr_wake_after_for(s1, 200.0 + (double)k * 3.0);
    async_base = async_wakes;
    ivr_wake_after_for(s2, 30.0);
    ivr_detach(s1);
    s1_base = {};
    f2_before = sc_frames[s2];
    p0 = packets.size();
    CHECK(wait_for_async_wake_then_tick(async_base, 1500, [&] { return sc_frames[s2] > f2_before; }));
    retire_all_new(p0);
    s1 = ivr_attach(NULL, 0, 0);
    CHECK(s1 == 1 && iv_remote_resize(s1, 64, 64, 1) == IV_OK);
    p0 = packets.size();
    CHECK(iv_remote_tick(ivr_now()) == IV_OK);
    retire_all_new(p0);

    // (b) Detaching surface 2 while its scoped wake is armed and reusing wid=2 must not wake the new surface.
    sc_wake_wid = s2;
    sc_wake_target = 0;
    sc_wake_ms = 25;
    ivr_request_surface(s2);
    p0 = packets.size();
    CHECK(iv_remote_tick(ivr_now()) == IV_OK);
    retire_all_new(p0);
    ivr_detach(s2);
    s2 = ivr_attach(NULL, 0, 0);
    CHECK(s2 == 2 && iv_remote_resize(s2, 64, 64, 1) == IV_OK);
    p0 = packets.size();
    CHECK(iv_remote_tick(ivr_now()) == IV_OK);
    retire_all_new(p0);
    f1_before = sc_frames[s1];
    f2_before = sc_frames[s2];
    Sleep(70);
    CHECK(iv_remote_tick(ivr_now()) == IV_OK);
    CHECK(sc_frames[s1] == f1_before && sc_frames[s2] == f2_before);

    // (b2) Process-shared wake (ivr_wake_after_shared):
    //      - when target surface stays alive, wakes ONLY target surface (not idle sibling);
    //      - when target surface detaches (or unknown wid), falls back to waking surviving surface;
    //      - off-main-thread shared wake also falls back on detach + slot reuse.
    f1_before = sc_frames[s1];
    f2_before = sc_frames[s2];
    p0 = packets.size();
    async_base = async_wakes;
    ivr_wake_after_shared(s2, 25);
    CHECK(wait_for_async_wake_then_tick(async_base, 1500, [&] { return sc_frames[s2] > f2_before; }));
    CHECK(sc_frames[s1] == f1_before && sc_frames[s2] == f2_before + 1);
    retire_all_new(p0);

    f1_before = sc_frames[s1];
    p0 = packets.size();
    async_base = async_wakes;
    ivr_wake_after_shared(s2, 25);
    ivr_detach(s2);
    CHECK(wait_for_async_wake_then_tick(async_base, 1500, [&] { return sc_frames[s1] > f1_before; }));
    CHECK(sc_frames[s1] == f1_before + 1);
    retire_all_new(p0);

    f1_before = sc_frames[s1];
    p0 = packets.size();
    async_base = async_wakes;
    ivr_wake_after_shared(999, 25);
    CHECK(wait_for_async_wake_then_tick(async_base, 1500, [&] { return sc_frames[s1] > f1_before; }));
    CHECK(sc_frames[s1] == f1_before + 1);
    retire_all_new(p0);

    s2 = ivr_attach(NULL, 0, 0);
    CHECK(s2 == 2 && iv_remote_resize(s2, 64, 64, 1) == IV_OK);
    p0 = packets.size();
    CHECK(iv_remote_tick(ivr_now()) == IV_OK);
    retire_all_new(p0);
    {
      struct BgSharedArg { int wid; double ms; };
      BgSharedArg bg = {s2, 30.0};
      HANDLE th = CreateThread(NULL, 0, [](LPVOID p) -> DWORD {
        BgSharedArg *a = (BgSharedArg *)p;
        ivr_wake_after_shared(a->wid, a->ms);
        return 0;
      }, &bg, 0, NULL);
      CHECK(th != NULL && WaitForSingleObject(th, 2000) == WAIT_OBJECT_0);
      if (th) CloseHandle(th);
      ivr_detach(s2);
      s2 = ivr_attach(NULL, 0, 0);
      CHECK(s2 == 2 && iv_remote_resize(s2, 64, 64, 1) == IV_OK);
      p0 = packets.size();
      CHECK(iv_remote_tick(ivr_now()) == IV_OK);
      retire_all_new(p0);
      f1_before = sc_frames[s1];
      p0 = packets.size();
      async_base = async_wakes;
      CHECK(wait_for_async_wake_then_tick(async_base, 1500, [&] { return sc_frames[s1] > f1_before; }));
      retire_all_new(p0);
    }

    // (c) ivr_wake_after outside any surface dispatch (current == NULL) still wakes all surfaces via timer.
    f1_before = sc_frames[s1];
    f2_before = sc_frames[s2];
    p0 = packets.size();
    async_base = async_wakes;
    ivr_wake_after(25);
    CHECK(wait_for_async_wake_then_tick(async_base, 1500, [&] { return sc_frames[s1] > f1_before && sc_frames[s2] > f2_before; }));
    retire_all_new(p0);

    // (d) Zero-damage unchanged skip vs every real-change guard.
    sc_dirty_mode = 1;
    p0 = packets.size();
    ivr_request_surface(s1);
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() == p0);
    sc_dirty_mode = 2;
    ivr_request_surface(s1);
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() == p0);
    // dirty_told == 0 -> submits
    sc_dirty_mode = 0;
    ivr_request_surface(s1);
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() == p0 + 1);
    retire_all_new(p0);
    // negative height -> submits IV_FULL_FRAME
    sc_dirty_mode = 3;
    p0 = packets.size();
    ivr_request_surface(s1);
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() == p0 + 1);
    retire_all_new(p0);
    CHECK((last_s1_frame.flags & IV_FULL_FRAME) != 0);
    // real dirty rect -> submits partial delta
    sc_dirty_mode = 4;
    p0 = packets.size();
    ivr_request_surface(s1);
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() == p0 + 1);
    retire_all_new(p0);
    CHECK(last_s1_frame.damage_count == 1 && last_s1_frame.flags == 0);
    // Failed outer encode (IV_NO_SPACE) -> zero-damage retry AND partial-damage retry both emit IV_FULL_FRAME
    iv_remote_win_fail_next_encode_for_test();
    sc_dirty_mode = 4;
    p0 = packets.size();
    ivr_request_surface(s1);
    CHECK(iv_remote_tick(ivr_now()) == IV_NO_SPACE && packets.size() == p0);
    sc_dirty_mode = 1;
    ivr_request_surface(s1);
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() == p0 + 1);
    retire_all_new(p0);
    CHECK((last_s1_frame.flags & IV_FULL_FRAME) != 0);
    iv_remote_win_fail_next_encode_for_test();
    sc_dirty_mode = 4;
    p0 = packets.size();
    ivr_request_surface(s1);
    CHECK(iv_remote_tick(ivr_now()) == IV_NO_SPACE && packets.size() == p0);
    sc_dirty_mode = 4;
    ivr_request_surface(s1);
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() == p0 + 1);
    retire_all_new(p0);
    CHECK((last_s1_frame.flags & IV_FULL_FRAME) != 0 && last_s1_frame.damage_count == 0);
    // Failed expand_rows (count = -1) -> zero-damage retry emits IV_FULL_FRAME
    sc_bad_expand = 1;
    sc_dirty_mode = 4;
    p0 = packets.size();
    ivr_request_surface(s1);
    CHECK(iv_remote_tick(ivr_now()) == IV_LIMIT && packets.size() == p0);
    sc_bad_expand = 0;
    sc_dirty_mode = 1;
    ivr_request_surface(s1);
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() == p0 + 1);
    retire_all_new(p0);
    CHECK((last_s1_frame.flags & IV_FULL_FRAME) != 0);
    // Explicit iv_remote_abort after changing content -> zero-damage retry must emit IV_FULL_FRAME with new color
    sc_box_r = 0.0f;
    sc_box_b = 1.0f;
    sc_abort_mode = 1;
    sc_dirty_mode = 4;
    p0 = packets.size();
    ivr_request_surface(s1);
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() == p0);
    sc_dirty_mode = 1;
    ivr_request_surface(s1);
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() == p0 + 1);
    retire_all_new(p0);
    CHECK((last_s1_frame.flags & IV_FULL_FRAME) != 0 && last_s1_rgb[0] == 0.0f && last_s1_rgb[2] == 1.0f);
    // Next unchanged zero-damage tick skips cleanly again
    p0 = packets.size();
    ivr_request_surface(s1);
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() == p0);
    // Frame returning without ivr_present (tick's trailing iv_remote_abort) -> partial-damage retry emits IV_FULL_FRAME
    sc_box_r = 1.0f;
    sc_box_b = 0.0f;
    sc_abort_mode = 2;
    sc_dirty_mode = 4;
    p0 = packets.size();
    ivr_request_surface(s1);
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() == p0);
    sc_dirty_mode = 4;
    ivr_request_surface(s1);
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() == p0 + 1);
    retire_all_new(p0);
    CHECK((last_s1_frame.flags & IV_FULL_FRAME) != 0 && last_s1_frame.damage_count == 0 &&
          last_s1_rgb[0] == 1.0f && last_s1_rgb[2] == 0.0f);
    // iv_remote_invalidate overrides zero-damage skip once
    sc_dirty_mode = 1;
    p0 = packets.size();
    iv_remote_invalidate(s1);
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() == p0 + 1);
    retire_all_new(p0);
    p0 = packets.size();
    ivr_request_surface(s1);
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() == p0);
    // iv_remote_request overrides zero-damage skip
    uint64_t rt = iv_remote_request(s1);
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() == p0 + 1);
    iv_remote_cancel(s1, rt);
    retire_all_new(p0);
    // clear change and count change override skip
    sc_clear_r = 0.5;
    p0 = packets.size();
    ivr_request_surface(s1);
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() == p0 + 1);
    retire_all_new(p0);
    sc_clear_r = 0.0;
    sc_count = 2;
    p0 = packets.size();
    ivr_request_surface(s1);
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() == p0 + 1);
    retire_all_new(p0);
    sc_count = 1;
    p0 = packets.size();
    ivr_request_surface(s1);
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() == p0 + 1);
    retire_all_new(p0);
    // resize and IV_CANCELED override skip
    p0 = packets.size();
    CHECK(iv_remote_resize(s1, 64, 64, 1) == IV_OK);
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() == p0 + 1);
    iv_remote_retire(&packets.back().lease, IV_CANCELED);
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() == p0 + 2);
    retire_all_new(p0 + 1);
    // image bind failure recovery + clean skip + free (IV_DROP) override
    int img = ivr_image_load(png.data(), (int)png.size(), 0);
    CHECK(img > 0 && wait_for([&] { double info[4] = {}; return ivr_image_info(img, info) == 1; }));
    // Transient image bind failure (IV_NO_SPACE) -> removing image with out-of-bounds damage must NOT skip
    // and must emit IV_FULL_FRAME; same for unrelated partial damage.
    sc_img_id = img;
    iv_remote_win_fail_next_image_bind_for_test();
    sc_dirty_mode = 4;
    p0 = packets.size();
    ivr_request_surface(s1);
    CHECK(iv_remote_tick(ivr_now()) == IV_NO_SPACE && packets.size() == p0);
    sc_img_id = 0;
    sc_dirty_mode = 2;
    ivr_request_surface(s1);
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() == p0 + 1);
    retire_all_new(p0);
    CHECK((last_s1_frame.flags & IV_FULL_FRAME) != 0);
    sc_img_id = img;
    iv_remote_win_fail_next_image_bind_for_test();
    sc_dirty_mode = 4;
    p0 = packets.size();
    ivr_request_surface(s1);
    CHECK(iv_remote_tick(ivr_now()) == IV_NO_SPACE && packets.size() == p0);
    sc_img_id = 0;
    sc_dirty_mode = 4;
    ivr_request_surface(s1);
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() == p0 + 1);
    retire_all_new(p0);
    CHECK((last_s1_frame.flags & IV_FULL_FRAME) != 0 && last_s1_frame.damage_count == 0);
    sc_dirty_mode = 1;
    sc_img_id = img;
    p0 = packets.size();
    ivr_request_surface(s1);
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() == p0 + 1);
    retire_all_new(p0);
    p0 = packets.size();
    ivr_request_surface(s1);
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() == p0);
    sc_img_id = 0;
    ivr_image_free(img);
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() == p0 + 1);
    retire_all_new(p0);
    // Wire v2 op queued overrides zero-damage skip specifically for s1
    float lrect[64] = {};
    lrect[2] = lrect[3] = 16; lrect[11] = 1; lrect[18] = lrect[19] = 16;
    CHECK(ivr_layer_render(s2, 61, 16, 16, 1.0, lrect, 1) == 1);
    p0 = packets.size();
    ivr_request_surface(s1);
    CHECK(iv_remote_tick(ivr_now()) == IV_OK && packets.size() >= p0 + 1);
    bool saw_s1 = false;
    for (size_t i = p0; i < packets.size(); ++i)
      if (packets[i].lease.surface == (uint32_t)s1) saw_s1 = true;
    CHECK(saw_s1);
    retire_all_new(p0);
    ivr_layer_destroy(s2, 61);

    v2_frame_hook = NULL;
    ivr_detach(s2);
    ivr_detach(s1);
  }

  if (failed) {
    printf("remote_win_test: FAILED\n");
    return 1;
  }
  printf("remote_win_test: ok (%d frames, %ld wakes)\n", frames, (long)wakes);
  return 0;
}
