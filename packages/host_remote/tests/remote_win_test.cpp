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
#include <string>
#include <vector>

#include "moonbit.h"
#include "iv_remote.h"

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
void ivr_window_drag(void);
void ivr_wake_after(double ms);
void ivr_request_surface(int wid);
void *ivr_wake_ptr(void);
void ivr_cursor(int kind);
void ivr_ime(int on, double x, double y, double w, double h, const char *p, int n, int a, int b);
int ivr_clipboard_set(const char *p, int n);
int ivr_ax_enabled(void);
void ivr_ax_tree(const char *p, int n);
int ivr_ax_count(void);
const char *ivr_ax_next(void);
int ivr_image_load(const uint8_t *data, int n, int limit);
int ivr_image_info(int id, double *out);
int ivr_image_pixels(int id, uint8_t *out, int n);
void ivr_image_free(int id);
int ivr_shader_lang(void);
int ivr_shader_supported(void);
int ivr_layer_supported(void);
int ivr_layer_render_supported(void);
int ivr_mesh_supported(void);
int ivr_gpu3d_enabled(void);
int ivr_gpu3d_caps(void);
int ivr_shader_create(int wid, int id, const char *hlsl, int hlsl_len);
void ivr_shader_destroy(int id);
int ivr_shader_run(int wid, int prog_id, int layer_id, int w, int h, const double *uniforms, int n_uniforms,
                   const int *tex_ids, int n_tex, int flags);
int ivr_layer_render(int wid, int layer_id, int pw, int ph, double scale, const float *inst, int count);
int ivr_mesh_draw_batch(int wid, int target_layer_id, int phys_w, int phys_h, int clear,
                        const float *verts, int n_verts, const int32_t *indices, int n_indices,
                        const float *cmds, int n_cmds);
void ivr_layer_destroy(int wid, int layer_id);
int ivr_gpu3d_buffer_create(int wid, int id, int usage, const uint8_t *data, int len);
int ivr_gpu3d_buffer_update(int wid, int id, int offset, const uint8_t *data, int len);
void ivr_gpu3d_buffer_destroy(int wid, int id);
int ivr_gpu3d_sampler_create(int wid, int id, int wrap_s, int wrap_t, int mag_f, int min_f, int cmp_f);
void ivr_gpu3d_sampler_destroy(int wid, int id);
int ivr_gpu3d_pipeline_create(int wid, int id, const uint8_t *desc, int desc_len);
void ivr_gpu3d_pipeline_destroy(int wid, int id);
int ivr_gpu3d_pass_run(int wid, int target_layer_id, int phys_w, int phys_h, int flags,
                       const uint8_t *pass_bytes, int pass_len);
void ivr_gpu3d_reset(int wid);
int mb_app_call(void (*fn)(void *), void *arg);
// win_text.cpp's.
int32_t mb_host_text_key(moonbit_string_t text, double size, int32_t weight, int32_t style);
void mb_host_glyph(int32_t key, double *out);
void mb_host_glyph_put(int32_t key, int32_t x, int32_t y);
int32_t mb_host_atlas_generation(void);
}

static int failed;
static int extra_main_insts = 0;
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

static int frames, put_gen = -1, draw_image, outputs, ax_seen, flood_id, animate_id, animate_left, detach_on_cancel,
    reattached;
static int frames_of[8];
static double frame_w, frame_h, frame_scale;
static std::string ax_message;
static int image_state[8];

extern "C" void ivr_frame(int id, double w, double h, double s, double t) {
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
  if (id == animate_id && animate_left > 0) {  // (a surface that asks for its next frame in each)
    animate_left--;
    ivr_request_surface(id);
  }
  if (outputs) {
    ivr_cursor(3);
    ivr_ime(1, 1, 2, 3, 4, "ab", 2, 1, 2);
    CHECK(ivr_clipboard_set("hey", 3) == 1);
    CHECK(ivr_ax_enabled() == 1);
    ivr_ax_tree("T\x1f" "1\x1f" "0", 5);
    ax_seen = ivr_ax_count();
    if (ax_seen) ax_message = ivr_ax_next();
    CHECK(ivr_ax_count() == 0 && ivr_ax_next() == NULL);
  }
  if (extra_main_insts > 0) {
    std::vector<float> big((size_t)extra_main_insts * IV_INSTANCE_FLOATS, 0.0f);
    for (int i = 0; i < extra_main_insts; ++i) {
      big[(size_t)i * IV_INSTANCE_FLOATS + 2] = 8.0f;
      big[(size_t)i * IV_INSTANCE_FLOATS + 3] = 8.0f;
      big[(size_t)i * IV_INSTANCE_FLOATS + 11] = 1.0f;
    }
    ivr_present(big.data(), extra_main_insts, 1, 1, 1);
    return;
  }
  float inst[2][64] = {};
  inst[0][2] = inst[0][3] = 8;
  inst[1][2] = inst[1][3] = 4;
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
  if (kind == 1 && id > 0 && id < 8) image_state[id] = state;
}
extern "C" void ivr_state(int state) { hear("state %d", state); }
static int sync_shader, sync_mesh, sync_gpu3d, sync_import;
extern "C" void ivr_shader_sync(int on) { sync_shader = on; }
extern "C" void ivr_mesh_sync(int on) { sync_mesh = on; }
extern "C" void ivr_gpu3d_sync(int on) { sync_gpu3d = on; }
extern "C" void ivr_import_sync(int on) { sync_import = on; }

// ---- The embedder's side ----

static volatile LONG wakes;
static int accept = 1, hit_answer = 1, hits;
struct Packet {
  iv_gpu_lease lease;
  std::vector<uint8_t> bytes;
};
static std::vector<Packet> packets;
static DWORD main_tid;
static HANDLE wake_entered, wake_release;
static volatile LONG wake_blocks;
static volatile double released_at;
// Every wake counted, and in the sink's own count (its context); a wake from another thread can be held.
static void on_wake(void *context) {
  InterlockedIncrement(&wakes);
  if (context) InterlockedIncrement((volatile LONG *)context);
  if (GetCurrentThreadId() != main_tid && wake_blocks) {
    SetEvent(wake_entered);
    WaitForSingleObject(wake_release, INFINITE);
  }
}
static int on_packet(void *, const iv_gpu_lease *lease, const uint8_t *p, size_t n) {
  if (!accept) return 0;
  packets.push_back({*lease, std::vector<uint8_t>(p, p + n)});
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
static void out_ax_tree(void *, int id, const uint8_t *p, size_t n) { hear("ax_tree %d %zu %c", id, n, n ? p[0] : '-'); }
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

  // 1. a logical surface: no view, sized, asked for, ticked: text and an instance on the wire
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
  outputs = 1;
  iv_remote_input_ax_action(id, action, strlen(action));
  heard.clear();
  CHECK(tick() == 1);
  outputs = 0;
  CHECK(ax_seen == 1 && ax_message == action);
  CHECK(HEARD("cursor %d 3", id) && HEARD("ime %d 1 1 2 3 4 ab 1 1", id) && HEARD("clipboard hey") &&
        HEARD("ax_tree %d 5 T", id));
  iv_remote_retire(&packets.back().lease, IV_RELEASED);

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

  // 9. Wire v2 producer: HLSL shaders, layer_render, mesh_draw_batch, gpu3d ops, and Report v3 feedback
  {
    iv_remote_sink sink2 = sink;
    sink2.context = NULL;
    sink2.abi_version = IV_WIRE_V2;
    sink2.capabilities = IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_GPU3D;
    sink2.gpu3d_caps = IV_G3D_CAP_SUPPORTED | IV_G3D_CAP_BGRA8_TARGETS;
    // M9: Windows rejects IV_CAP_IMPORT consistently with iv_d3d11.
    iv_remote_sink bad_imp = sink2;
    bad_imp.capabilities = IV_CAP_SHADER | IV_CAP_IMPORT;
    CHECK(iv_remote_configure(&bad_imp, 5) == IV_UNSUPPORTED);

    CHECK(iv_remote_configure(&sink2, 5) == IV_OK);
    CHECK(sync_shader == 1 && sync_mesh == 1 && sync_gpu3d == 1 && sync_import == 0);
    CHECK(ivr_shader_lang() == IV_SHADER_LANG_HLSL);
    CHECK(ivr_shader_supported() && ivr_layer_supported() && ivr_layer_render_supported() && ivr_mesh_supported());
    CHECK(ivr_gpu3d_enabled() && ivr_gpu3d_caps() == (IV_G3D_CAP_SUPPORTED | IV_G3D_CAP_BGRA8_TARGETS));

    id = ivr_attach(NULL, 0, 0);
    CHECK(id > 0 && iv_remote_resize(id, 64, 64, 1) == IV_OK);
    packets.clear();
    // Run one initial frame so the surface establishes the epoch's atlas generation for out-of-frame layer_render.
    CHECK(tick() == 1);
    iv_remote_retire(&packets.back().lease, IV_RELEASED);
    packets.clear();

    const char *hlsl = "float4 invar_frag(float2 uv){return float4(uv,1,1);}";
    const char bad_utf8[3] = {(char)0xff, (char)0xfe, 'a'};
    CHECK(!ivr_shader_create(id, 1, bad_utf8, 3));
    CHECK(ivr_shader_create(id, 1, hlsl, (int)strlen(hlsl)));
    double uni[2] = {0.5, 1.0};
    CHECK(ivr_shader_run(id, 1, 10, 32, 32, uni, 2, NULL, 0, 0));

    float linst[64] = {};
    linst[2] = linst[3] = 16;
    linst[8] = linst[11] = 1.0f;
    linst[16] = linst[17] = -1e9f;
    linst[18] = linst[19] = 1e9f;
    CHECK(ivr_layer_render(id, 11, 32, 32, 1.0, linst, 1));

    const float mverts[3 * 4] = {0, 0, 0, 0, 32, 0, 1, 0, 0, 32, 0, 1};
    const int32_t midx[3] = {0, 1, 2};
    float mcmd[24] = {};
    mcmd[1] = 3;
    mcmd[7] = 1.0f;
    mcmd[8] = 16.0f;
    mcmd[9] = 16.0f;
    mcmd[10] = 2.0f / 32.0f;
    mcmd[11] = 2.0f / 32.0f;
    mcmd[20] = 0.95f;
    mcmd[21] = 0.90f;
    mcmd[22] = 0.05f;
    CHECK(ivr_mesh_draw_batch(id, 12, 32, 32, 1, mverts, 3, midx, 3, mcmd, 1));

    const uint8_t vbuf[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    CHECK(ivr_gpu3d_buffer_create(id, 1, 0, vbuf, 16));
    CHECK(ivr_gpu3d_buffer_update(id, 1, 4, vbuf, 4));
    CHECK(ivr_gpu3d_sampler_create(id, 1, 0, 0, 1, 1, 0));
    const uint8_t pipe_blob[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    CHECK(ivr_gpu3d_pipeline_create(id, 1, pipe_blob, 8));

    CHECK(tick() == 1);
    iv_base b2 = {5, packets.back().lease.generation, 1, (uint32_t)id, (uint32_t)mb_host_atlas_generation(),
                  IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_GPU3D, IV_WIRE_V2};
    iv_frame f2 = {};
    f2.struct_size = sizeof(f2);
    CHECK(iv_wire_decode(packets.back().bytes.data(), packets.back().bytes.size(), &b2, &f2, inst.data(),
                         inst.size()) == IV_OK);
    CHECK(f2.abi_version == IV_WIRE_V2 && f2.op_count == 8 && f2.ops_first_seq == 1);
    size_t off = 0;
    iv_op op = {};
    CHECK(iv_wire_op_read(f2.ops_wire, f2.ops_bytes, &off, &op) == 1 && op.kind == IV_OP_PROGRAM &&
          op.u.program.lang == IV_SHADER_LANG_HLSL);
    CHECK(iv_wire_op_read(f2.ops_wire, f2.ops_bytes, &off, &op) == 1 && op.kind == IV_OP_SHADER_RUN);
    CHECK(iv_wire_op_read(f2.ops_wire, f2.ops_bytes, &off, &op) == 1 && op.kind == IV_OP_LAYER_RENDER);
    CHECK(iv_wire_op_read(f2.ops_wire, f2.ops_bytes, &off, &op) == 1 && op.kind == IV_OP_MESH_DRAW);
    CHECK(iv_wire_op_read(f2.ops_wire, f2.ops_bytes, &off, &op) == 1 && op.kind == IV_OP_G3D_BUFFER);
    CHECK(iv_wire_op_read(f2.ops_wire, f2.ops_bytes, &off, &op) == 1 && op.kind == IV_OP_G3D_BUFFER);
    CHECK(iv_wire_op_read(f2.ops_wire, f2.ops_bytes, &off, &op) == 1 && op.kind == IV_OP_G3D_SAMPLER);
    CHECK(iv_wire_op_read(f2.ops_wire, f2.ops_bytes, &off, &op) == 1 && op.kind == IV_OP_G3D_PIPELINE);
    iv_remote_retire(&packets.back().lease, IV_RELEASED);

    // Report v3: updates runtime gpu3d_caps (emits outside 22 0 0) and marks program 1 compile-failed.
    auto put32 = [](uint8_t *p, uint32_t v) {
      p[0] = (uint8_t)v;
      p[1] = (uint8_t)(v >> 8);
      p[2] = (uint8_t)(v >> 16);
      p[3] = (uint8_t)(v >> 24);
    };
    auto put64 = [&](uint8_t *p, uint64_t v) {
      put32(p, (uint32_t)v);
      put32(p + 4, (uint32_t)(v >> 32));
    };
    uint8_t rep[IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES] = {};
    uint32_t new_caps = IV_G3D_CAP_SUPPORTED | IV_G3D_CAP_MSAA_4X | IV_G3D_CAP_FLOAT_TARGETS |
                        IV_G3D_CAP_BGRA8_TARGETS;
    put32(rep + 0, IV_REPORT_V3);
    put32(rep + 4, 1);
    put32(rep + 8, 0);
    put32(rep + 12, new_caps);
    put64(rep + 16, 5);
    put64(rep + 24, 99);
    put64(rep + 32, 8);
    put64(rep + 40, 0);
    put64(rep + 48, 1);
    put32(rep + 56, (uint32_t)IV_OP_FAIL_COMPILE);
    put32(rep + 60, 1);
    put32(rep + 64, 0);
    put32(rep + 68, 1);
    heard.clear();
    iv_remote_ops_report(rep, sizeof(rep));
    CHECK(ivr_gpu3d_caps() == (int)new_caps);
    CHECK(HEARD("outside 22 0 0"));
    CHECK(!ivr_shader_run(id, 1, 10, 32, 32, uni, 2, NULL, 0, 0));

    // M6: D3D11 uniform buffer > 64 KiB rejected at guest boundary.
    std::vector<uint8_t> huge_ub(65540, 1);
    CHECK(!ivr_gpu3d_buffer_create(id, 99, 3, huge_ub.data(), (int)huge_ub.size()));

    // M8: Superseded compile failure for an older definition must not poison the newer definition.
    const char *hlsl_v1 = "float4 invar_main(float2 uv) { return float4(1,0,0,1); }";
    const char *hlsl_v2 = "float4 invar_main(float2 uv) { return float4(0,1,0,1); }";
    CHECK(ivr_shader_create(id, 2, hlsl_v1, (int)strlen(hlsl_v1)));  // seq 9
    CHECK(ivr_shader_create(id, 2, hlsl_v2, (int)strlen(hlsl_v2)));  // seq 10
    CHECK(tick() == 1);
    iv_remote_retire(&packets.back().lease, IV_RELEASED);
    uint8_t rep2[IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES] = {};
    put32(rep2 + 0, IV_REPORT_V3);
    put32(rep2 + 4, 1);
    put32(rep2 + 8, 0);
    put32(rep2 + 12, new_caps);
    put64(rep2 + 16, 5);
    put64(rep2 + 24, 99);
    put64(rep2 + 32, 10);
    put64(rep2 + 40, 0);
    put64(rep2 + 48, 2);
    put32(rep2 + 56, (uint32_t)IV_OP_FAIL_COMPILE);
    put32(rep2 + 60, 9);  // older definition seq 9, superseded by seq 10
    put32(rep2 + 64, 0);
    put32(rep2 + 68, 2);
    iv_remote_ops_report(rep2, sizeof(rep2));
    CHECK(ivr_shader_run(id, 2, 10, 32, 32, uni, 2, NULL, 0, 0));

    // M17: Delayed compile failure for a destroyed program must NOT poison recreating it.
    CHECK(ivr_shader_create(id, 3, hlsl_v1, (int)strlen(hlsl_v1)));
    CHECK(tick() == 1);
    uint64_t p3_seq = 0;
    {
      uint64_t pkt_serial = packets.back().lease.serial;
      iv_base bx = {5, packets.back().lease.generation, pkt_serial > 0 ? pkt_serial - 1 : 0, (uint32_t)id,
                    (uint32_t)mb_host_atlas_generation(),
                    IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_GPU3D, IV_WIRE_V2};
      iv_frame fx = {};
      fx.struct_size = sizeof(fx);
      CHECK(iv_wire_decode(packets.back().bytes.data(), packets.back().bytes.size(), &bx, &fx, inst.data(),
                           inst.size()) == IV_OK);
      CHECK(fx.op_count >= 1);
      p3_seq = fx.ops_first_seq + fx.op_count - 1;
      iv_remote_retire(&packets.back().lease, IV_RELEASED);
    }
    ivr_shader_destroy(3);
    {
      uint8_t rep_dead[IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES] = {};
      put32(rep_dead + 0, IV_REPORT_V3);
      put32(rep_dead + 4, 1);
      put32(rep_dead + 12, new_caps);
      put64(rep_dead + 16, 5);
      put64(rep_dead + 24, 99);
      put64(rep_dead + 32, p3_seq);
      put64(rep_dead + 48, 3);
      put32(rep_dead + 56, (uint32_t)IV_OP_FAIL_COMPILE);
      put32(rep_dead + 60, (uint32_t)p3_seq);
      put32(rep_dead + 68, 3);
      iv_remote_ops_report(rep_dead, sizeof(rep_dead));
    }
    CHECK(ivr_shader_create(id, 3, hlsl_v2, (int)strlen(hlsl_v2)));
    CHECK(ivr_shader_run(id, 3, 13, 32, 32, uni, 2, NULL, 0, 0));

    // M16: IV_OP_FAIL_PROGRAM_MISSING on a later SHADER_RUN must NOT cover an earlier LAYER_BUDGET failure.
    CHECK(ivr_shader_run(id, 3, 14, 32, 32, uni, 2, NULL, 0, 0));
    CHECK(ivr_shader_run(id, 3, 14, 32, 32, uni, 2, NULL, 0, 0));
    CHECK(tick() == 1);
    uint64_t m16_s1 = 0, m16_s2 = 0;
    {
      uint64_t pkt_serial = packets.back().lease.serial;
      iv_base bx = {5, packets.back().lease.generation, pkt_serial > 0 ? pkt_serial - 1 : 0, (uint32_t)id,
                    (uint32_t)mb_host_atlas_generation(),
                    IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_GPU3D, IV_WIRE_V2};
      iv_frame fx = {};
      fx.struct_size = sizeof(fx);
      CHECK(iv_wire_decode(packets.back().bytes.data(), packets.back().bytes.size(), &bx, &fx, inst.data(),
                           inst.size()) == IV_OK);
      CHECK(fx.op_count >= 2);
      m16_s2 = fx.ops_first_seq + fx.op_count - 1;
      m16_s1 = m16_s2 - 1;
      iv_remote_retire(&packets.back().lease, IV_RELEASED);
    }
    {
      uint8_t rep_m16[IV_REPORT_HEADER_BYTES + 2 * IV_REPORT_RECORD_BYTES] = {};
      put32(rep_m16 + 0, IV_REPORT_V3);
      put32(rep_m16 + 4, 2);
      put32(rep_m16 + 12, new_caps);
      put64(rep_m16 + 16, 5);
      put64(rep_m16 + 24, 99);
      put64(rep_m16 + 32, m16_s2);
      put64(rep_m16 + 48, 5);
      put32(rep_m16 + 56, (uint32_t)IV_OP_FAIL_LAYER_BUDGET);
      put32(rep_m16 + 60, (uint32_t)m16_s1);
      put32(rep_m16 + 64, 14);
      put32(rep_m16 + 72, (uint32_t)IV_OP_FAIL_PROGRAM_MISSING);
      put32(rep_m16 + 76, (uint32_t)m16_s2);
      put32(rep_m16 + 80, 14);
      put32(rep_m16 + 84, 3);
      iv_remote_ops_report(rep_m16, sizeof(rep_m16));
      // Layer 14 must now be persistently blocked (NOT covered by the failed SHADER_RUN).
      CHECK(!ivr_shader_run(id, 2, 14, 32, 32, uni, 2, NULL, 0, 0));
    }
    ivr_layer_destroy(id, 13);
    ivr_layer_destroy(id, 14);
    ivr_shader_destroy(3);

    // M13: Same-size non-3D overwrite must clear guest GPU3D RT attachment budget mirror.
    // 4096x4096 BGRA8 + depth + 4x MSAA charges > 512 MiB against IV_GPU3D_RT_LIVE_BYTES (1 GiB),
    // so two simultaneous targets fail, but overwriting layer 20 with same-size SHADER_RUN frees its RT charge.
    {
      uint8_t p4k[48] = {};
      put32(p4k + 0, 1);     // has_cc = 1
      put32(p4k + 20, 1);    // has_cd = 1
      put32(p4k + 36, 4096); // w
      put32(p4k + 40, 4096); // h
      put32(p4k + 44, 0);    // 0 draws
      int f_m13 = IV_G3D_TARGET_DEPTH | IV_G3D_TARGET_MSAA_4X;
      CHECK(ivr_gpu3d_pass_run(id, 20, 4096, 4096, f_m13, p4k, (int)sizeof(p4k)));
      CHECK(!ivr_gpu3d_pass_run(id, 21, 4096, 4096, f_m13, p4k, (int)sizeof(p4k)));
      CHECK(ivr_shader_run(id, 2, 20, 4096, 4096, uni, 2, NULL, 0, 0));
      CHECK(ivr_gpu3d_pass_run(id, 21, 4096, 4096, f_m13, p4k, (int)sizeof(p4k)));
      ivr_layer_destroy(id, 20);
      ivr_layer_destroy(id, 21);
    }

    // H10: Op-only image whose combined [scene + image + layer_render] > IV_MAX_BYTES while [scene + image] fits
    // must stage the image on packet 1 (op_count == 0) and deliver the layer_render op on packet 2 (op_count == 1).
    {
      // Drain existing ops first so the H10 layer_render is at the head of unacked_ops.
      for (int r = 0; r < 4; ++r) {
        if (tick() == 0) break;
        uint64_t ps = packets.back().lease.serial;
        iv_base bx = {5, packets.back().lease.generation, ps > 0 ? ps - 1 : 0, (uint32_t)id,
                      (uint32_t)mb_host_atlas_generation(),
                      IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_GPU3D, IV_WIRE_V2};
        iv_frame fx = {};
        fx.struct_size = sizeof(fx);
        CHECK(iv_wire_decode(packets.back().bytes.data(), packets.back().bytes.size(), &bx, &fx, inst.data(),
                             inst.size()) == IV_OK);
        iv_remote_retire(&packets.back().lease, IV_RELEASED);
        if (fx.op_count) {
          uint64_t aseq = fx.ops_first_seq + fx.op_count - 1;
          uint8_t ra[IV_REPORT_HEADER_BYTES] = {};
          put32(ra + 0, IV_REPORT_V3);
          put32(ra + 12, new_caps);
          put64(ra + 16, 5);
          put64(ra + 24, 99);
          put64(ra + 32, aseq);
          put64(ra + 48, 5);
          iv_remote_ops_report(ra, sizeof(ra));
        }
      }
      // Build a 1536x1024 BGRA8 PNG (6.00 MiB decoded) + 4096 main-scene instances (1.00 MiB) +
      // 7500 offscreen layer_render instances (1.83 MiB): scene+img fits (7.00 MiB < 8 MiB),
      // scene+img+op exceeds 8 MiB.
      std::vector<uint8_t> zeros(1536U * 1024U * 4U, 0x80);
      std::vector<uint8_t> big_png = png_of(zeros.data(), 1536, 1024);
      CHECK(!big_png.empty());
      int h10_img = ivr_image_load(big_png.data(), (int)big_png.size(), 2048);
      double info4[4] = {};
      CHECK(wait_for([&]() { return ivr_image_info(h10_img, info4) == 1; }));
      std::vector<float> big_op_inst(7500 * IV_INSTANCE_FLOATS, 0.0f);
      big_op_inst[2] = big_op_inst[3] = 16.0f;
      big_op_inst[5] = 4.0f;
      big_op_inst[8] = big_op_inst[9] = big_op_inst[10] = big_op_inst[11] = 1.0f;
      big_op_inst[14] = big_op_inst[15] = 1.0f;
      big_op_inst[18] = big_op_inst[19] = 1e6f;
      big_op_inst[20] = (float)h10_img;
      CHECK(ivr_layer_render(id, 22, 64, 64, 1.0, big_op_inst.data(), 7500));
      extra_main_insts = 4096;
      std::vector<float> dec_inst(4096 * IV_INSTANCE_FLOATS, 0.0f);
      // Packet 1: stages h10_img with op_count == 0
      CHECK(tick() == 1);
      {
        uint64_t ps = packets.back().lease.serial;
        iv_base bx = {5, packets.back().lease.generation, ps > 0 ? ps - 1 : 0, (uint32_t)id,
                      (uint32_t)mb_host_atlas_generation(),
                      IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_GPU3D, IV_WIRE_V2};
        iv_frame fx = {};
        fx.struct_size = sizeof(fx);
        CHECK(iv_wire_decode(packets.back().bytes.data(), packets.back().bytes.size(), &bx, &fx, dec_inst.data(),
                             dec_inst.size()) == IV_OK);
        CHECK(fx.op_count == 0);
        iv_remote_retire(&packets.back().lease, IV_RELEASED);
      }
      // Packet 2: image is now resident, so the queued layer_render op fits and ships (op_count == 1)!
      size_t before_p2 = packets.size();
      CHECK(wait_for([&]() { return packets.size() > before_p2; }));
      {
        uint64_t ps = packets.back().lease.serial;
        iv_base bx = {5, packets.back().lease.generation, ps > 0 ? ps - 1 : 0, (uint32_t)id,
                      (uint32_t)mb_host_atlas_generation(),
                      IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_GPU3D, IV_WIRE_V2};
        iv_frame fx = {};
        fx.struct_size = sizeof(fx);
        CHECK(iv_wire_decode(packets.back().bytes.data(), packets.back().bytes.size(), &bx, &fx, dec_inst.data(),
                             dec_inst.size()) == IV_OK);
        CHECK(fx.op_count == 1);
        iv_remote_retire(&packets.back().lease, IV_RELEASED);
        uint8_t ra[IV_REPORT_HEADER_BYTES] = {};
        put32(ra + 0, IV_REPORT_V3);
        put32(ra + 12, new_caps);
        put64(ra + 16, 5);
        put64(ra + 24, 99);
        put64(ra + 32, fx.ops_first_seq);
        put64(ra + 48, 5);
        iv_remote_ops_report(ra, sizeof(ra));
      }
      extra_main_insts = 0;
      ivr_image_free(h10_img);
      ivr_layer_destroy(id, 22);
    }

    // H2: Queue saturation must NOT drop destroy or reset operations.
    int queued_extra = 0;
    while (ivr_shader_run(id, 2, 10, 32, 32, uni, 2, NULL, 0, 0)) ++queued_extra;
    CHECK(queued_extra > 0);
    CHECK(!ivr_shader_run(id, 2, 10, 32, 32, uni, 2, NULL, 0, 0));  // queue full
    ivr_gpu3d_buffer_destroy(id, 1);
    ivr_gpu3d_sampler_destroy(id, 1);
    ivr_gpu3d_pipeline_destroy(id, 1);
    ivr_gpu3d_reset(id);
    ivr_layer_destroy(id, 10);
    ivr_layer_destroy(id, 11);
    ivr_layer_destroy(id, 12);
    ivr_shader_destroy(1);
    ivr_shader_destroy(2);
    // Drain packets and verify the final ops include the exempt drops/reset.
    bool saw_g3d_reset = false, saw_layer_drop = false, saw_prog_drop = false;
    uint64_t ack_seq = 10;
    for (int round = 0; round < 32; ++round) {
      if (tick() == 0) break;
      uint64_t pkt_serial = packets.back().lease.serial;
      iv_base bx = {5, packets.back().lease.generation, pkt_serial > 0 ? pkt_serial - 1 : 0, (uint32_t)id,
                    (uint32_t)mb_host_atlas_generation(),
                    IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_GPU3D, IV_WIRE_V2};
      iv_frame fx = {};
      fx.struct_size = sizeof(fx);
      CHECK(iv_wire_decode(packets.back().bytes.data(), packets.back().bytes.size(), &bx, &fx, inst.data(),
                           inst.size()) == IV_OK);
      size_t o = 0;
      iv_op opi = {};
      while (iv_wire_op_read(fx.ops_wire, fx.ops_bytes, &o, &opi) == 1) {
        if (opi.kind == IV_OP_G3D_RESET) saw_g3d_reset = true;
        if (opi.kind == IV_OP_LAYER_DROP && opi.u.layer_drop.layer == 10) saw_layer_drop = true;
        if (opi.kind == IV_OP_PROGRAM_DROP && opi.u.program_drop.id == 2) saw_prog_drop = true;
      }
      if (fx.op_count) ack_seq = fx.ops_first_seq + fx.op_count - 1;
      iv_remote_retire(&packets.back().lease, IV_RELEASED);
      uint8_t rep_ack[IV_REPORT_HEADER_BYTES] = {};
      put32(rep_ack + 0, IV_REPORT_V3);
      put32(rep_ack + 12, new_caps);
      put64(rep_ack + 16, 5);
      put64(rep_ack + 24, 99);
      put64(rep_ack + 32, ack_seq);
      put64(rep_ack + 48, 2);
      iv_remote_ops_report(rep_ack, sizeof(rep_ack));
    }
    CHECK(saw_g3d_reset && saw_layer_drop && saw_prog_drop);

    ivr_detach(id);

    // H8: Same-epoch reconfigure after ops sent on IV_CAP_SHADER must fail with IV_STALE; epoch+1 succeeds.
    CHECK(iv_remote_configure(&sink2, 5) == IV_STALE);

    // Reconfiguring back to v1 on a new epoch disables sync hooks.
    sink.context = NULL;
    CHECK(iv_remote_configure(&sink, 6) == IV_OK);
    CHECK(sync_shader == 0 && sync_mesh == 0 && sync_gpu3d == 0);
  }

  if (failed) {
    printf("remote_win_test: FAILED\n");
    return 1;
  }
  printf("remote_win_test: ok (%d frames, %ld wakes)\n", frames, (long)wakes);
  return 0;
}
