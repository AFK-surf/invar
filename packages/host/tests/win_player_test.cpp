// Standalone Windows Media Foundation unit test for packages/host/native/win_player.h (zero WebView2 dependency):
//   cl.exe -nologo -EHsc -W3 -WX -D_CRT_SECURE_NO_WARNINGS -Ipackages/host/native packages/host/tests/win_player_test.cpp \
//     -Foout/win_player/ -Feout/win_player/win_player_test.exe \
//     -link mfplat.lib mfreadwrite.lib mfuuid.lib d3d11.lib dxgi.lib windowscodecs.lib ole32.lib oleaut32.lib user32.lib
//   out/win_player/win_player_test.exe
//
// Verifies:
// 1. Native MP4 sample-table parser (win_mp4_parse_frames) extracts the exact 10 frame timestamps of packages/host/tests/fixtures/playcheck.mp4.
// 2. WinMediaCache merges out-of-order ranges, serves multi-chunk reads, deduces EOF on short read, and handles read errors (-2).
// 3. IMFMediaEngine loads packages/host/tests/fixtures/playcheck.mp4 from WinByteStream without WebView2, reports ready (1000 ms, 64x48),
//    plays to ended (even without an audio device or hardware GPU), and IMFSourceReader grab_frame(500 ms) produces a
//    valid PNG whose decoded center pixel is red (R > 200, G < 60, B < 60).
// 4. Empty media (total == 0, as the view check feeds it) fails cleanly with player_failure == -4.
// 5. Seeks cancel only the departing reader. A muted engine restart resumes playback, and WARP shows the
//    requested frames after a scrub, a hidden seek and a device rebuild.
// 6. WARP presents both scenes of the B-frame fixture, recovers the same sample after a surface failure,
//    and restarts in software on a rejected GPU transfer.
// 7. Progressive streaming: playback stops only when pictures starve and restarts with 2 s of media after the playhead
//    in every track; read-ahead keeps 2 MB pieces in flight per window and a short seek keeps them; 4 KB answers
//    tell the view at most every 100 ms; real Media Foundation plays multi-MB MP4s fed at 2x, 0.75x, 0.45x and
//    (moov at the end) 2x their bitrate to the end, logging the measured gaps, stops and restarts.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <dcomp.h>
#include <d3d11.h>
#pragma comment(lib, "dcomp.lib")
#include <wincodec.h>
#include <wrl.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <deque>
#include <map>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

// Minimal host shims matching win_views.cpp / win.h (no WebView2 headers or libraries linked).
struct WinPlayer;

struct DeliveryProbe {
  bool watch = false, first = false, second = false;
  bool hold = false;
  bool reject_next_playing_frame = false;
  LONGLONG anchor = -1;
  double resume_ms = -1;
  int r = 0, g = 0, b = 0;
  int ticks = 0, attempts = 0, failures = 0, successes = 0;
  // Between successful presents; play: no wait for bytes (a first-play wait or a stop) in between.
  ULONGLONG last_ok_ms = 0, max_gap_ms = 0, max_play_gap_ms = 0;
  ULONGLONG max_play_gap_end_ms = 0;  // when the longest play gap ended
  int gap_starts = 0;
  HRESULT fault = E_FAIL;
  UINT first_count = 0;
  double first_ms = 0;
};

struct View {
  DeliveryProbe probe;
  bool reject_transfer = false;
  int vid = 0, kind = 1;
  WinPlayer *player = NULL;
  bool shown = false, placed = false;
  bool loaded = false, failed = false, closed = false, told = false, loading = true;
  ComPtr<IDCompositionVisual> box;
  ComPtr<IDCompositionVisual> content;
  std::vector<uint8_t> snap;
  int snap_w = 0, snap_h = 0;
  std::string touch = "through";
  std::vector<uint8_t> still;
  int still_state = 0;
  std::wstring frames;
  bool frames_said = false;
  std::wstring mime;
  double total = -1, given = 0;
  double dur = -1, pos = 0, rate = 1, ahead = 0;
  int playing = 0, vw = 0, vh = 0, drawn = 0, buffering = 0, ended = 0, ready = 0;
  int player_failure = -1;
  int said_drawn = 0, tells = 0, logged_ticks = 0, stood_calls = 0;
  LONGLONG sample_pts = -1, first_present_pts = -1;
  ULONGLONG buf_since = 0;
};

static std::map<int, View *> views;
static std::deque<std::pair<int, int>> grabs;

static void vlog(const char *fmt, ...) {
  va_list a;
  va_start(a, fmt);
  vprintf(fmt, a);
  va_end(a);
  fputc('\n', stdout);
  fflush(stdout);
}

static View *find(int vid) {
  auto it = views.find(vid);
  return it == views.end() ? NULL : it->second;
}

static int g_outside;
static void outside(View *, int) { ++g_outside; }
static void stood(View *v) {
  ++v->stood_calls;
  if (v->drawn && !v->said_drawn) v->first_present_pts = v->sample_pts;
  v->said_drawn = v->drawn;
}
static void tell(View *v, int state) {
  if (state > 0) {
    v->told = true;
    ++v->tells;
  }
}
static void fail(View *v, const char *why, HRESULT hr) {
  if (v->closed || v->failed) return;
  v->failed = true;
  vlog("view %d: failed: %s (0x%08lx)", v->vid, why, (unsigned long)hr);
}

struct PendingCall {
  void (*fn)(void *);
  void *arg;
};
static CRITICAL_SECTION g_call_mu;
static std::deque<PendingCall> g_calls;

static HANDLE g_read_requested;
static bool g_reject_call;
static ComPtr<ID3D11Device> g_dev;
static ComPtr<ID3D11DeviceContext> g_ctx;
static ComPtr<IDCompositionDevice> g_dc;
static int g_commits;

extern "C" {
void mb_host_request_frame(void) {}
void *mb_render_device(void) { return g_dev.Get(); }
void *mb_render_context(void) { return g_ctx.Get(); }
void *mb_render_dcomp(void) { return g_dc.Get(); }
void mb_render_commit_soon(void) { if (g_dc && SUCCEEDED(g_dc->Commit())) ++g_commits; }
int mb_app_call(void (*fn)(void *), void *arg) {
  if (g_reject_call) return 0;
  EnterCriticalSection(&g_call_mu);
  g_calls.push_back({fn, arg});
  if (g_read_requested) SetEvent(g_read_requested);
  LeaveCriticalSection(&g_call_mu);
  return 1;
}
}

#include "win_stack.h"

// Standalone player host. The backing itself is exercised by win_views_cookie_test.
static bool create_view_visuals(View *v) {
  return g_dc && SUCCEEDED(g_dc->CreateVisual(&v->box)) && SUCCEEDED(g_dc->CreateVisual(&v->content)) &&
         SUCCEEDED(v->box->AddVisual(v->content.Get(), FALSE, NULL)) &&
         SUCCEEDED(v->box->SetClip(D2D_RECT_F{0, 0, 0, 0}));
}
static void release_view_visuals(View *v) {
  v->content.Reset();
  v->box.Reset();
}

#define MB_WIN_PLAYER_TEST
static void win_player_test_tick(View *, HRESULT, LONGLONG, bool, bool);
static HRESULT win_player_test_before_present(View *, ID3D11Texture2D *);
static void win_player_test_presented(View *);
// One engine or swap chain call of a view's tick: 100 ms or more is logged with its name and where the view's play stood.
struct WinPlayerTestCall {
  View *v;
  const char *name;
  ULONGLONG t0;
  WinPlayerTestCall(View *view, const char *what) : v(view), name(what), t0(GetTickCount64()) {}
  ~WinPlayerTestCall();
};
#include "win_player.h"

WinPlayerTestCall::~WinPlayerTestCall() {
  ULONGLONG took = GetTickCount64() - t0;
  if (took < 100) return;
  WinPlayer *p = v->player;
  vlog("player call %s took %llu ms (view %d, shown %.3f of %.3f sec, ended=%d)", name, (unsigned long long)took, v->vid,
       p ? p->presented_pts / 10000000.0 : -1.0, v->dur / 1000.0, (int)v->ended);
}

static void win_player_test_tick(View *v, HRESULT hr, LONGLONG pts, bool force, bool drain) {
  ++v->probe.ticks;
  WinPlayer *p = v->player;
  if (v->probe.reject_next_playing_frame && hr == S_OK && !drain && !p->seeking &&
      p->want_play && p->presented_pts >= 0 && pts > p->presented_pts) {
    v->probe.reject_next_playing_frame = false;
    v->probe.anchor = p->presented_pts;
    p->use_dxgi = v->reject_transfer = true;
    vlog("inject transfer gen=%d last present=%lld rejected=%lld", p->gen,
         (long long)p->presented_pts, (long long)pts);
  }
  if (hr == S_OK) v->sample_pts = pts;
  if (v->logged_ticks < 24 || ((force || hr == S_OK) && v->logged_ticks < 100)) {
    ++v->logged_ticks;
    vlog("view %d gen %d video tick=0x%08lx pts=%lld force=%d drain=%d seeking=%d sample=%d visible=%d "
         "now_ms=%llu seek_deadline=%llu presented_pts=%lld",
         v->vid, v->player->gen, (unsigned long)hr, (long long)pts, (int)force, (int)drain,
         (int)v->player->seeking, (int)v->player->frame_current, (int)v->player->visible,
         (unsigned long long)GetTickCount64(), (unsigned long long)p->seek_deadline, (long long)p->presented_pts);
  }
}

static void trace_player(View *v, const char *stage, DWORD ev = 0, LONG id = 0) {
  WinPlayer *p = v->player;
  if (!p || !p->engine) return;
  UINT count = 0;
  if (p->chain) p->chain->GetLastPresentCount(&count);
  vlog("view %d gen %d %s ev=%lu id=%ld/%ld MF seeking=%d paused=%d ended=%d t=%.4f rate=%.2f default=%.2f "
       "muted=%d host seeking=%d drive=%d pending=%d target=%.0f pos=%.0f drawn=%d pts=%lld presents=%u commits=%d "
       "now_ms=%llu seek_deadline=%llu presented_pts=%lld",
       v->vid, p->gen, stage, (unsigned long)ev, (long)id, (long)p->notify->seek_id, (int)p->engine->IsSeeking(),
       (int)p->engine->IsPaused(), (int)p->engine->IsEnded(), p->engine->GetCurrentTime(),
       p->engine->GetPlaybackRate(), p->engine->GetDefaultPlaybackRate(), (int)p->engine->GetMuted(),
       (int)p->seeking, (int)p->seek_drive, (int)p->has_pending_seek, p->pending_seek_ms, v->pos, v->drawn,
       (long long)v->sample_pts, count, g_commits,
       (unsigned long long)GetTickCount64(), (unsigned long long)p->seek_deadline, (long long)p->presented_pts);
}

static int g_failed = 0;
#define CHECK(c)                                                         \
  do {                                                                   \
    if (!(c)) {                                                          \
      printf("%s:%d: FAILED: %s\n", __FILE__, __LINE__, #c);             \
      fflush(stdout);                                                    \
      g_failed = 1;                                                      \
    }                                                                    \
  } while (0)

// Sample the actual buffer about to be flipped. Only pair these pixels with a
// timestamp and count after Present succeeds. No readback in the player build.
static HRESULT win_player_test_before_present(View *v, ID3D11Texture2D *back) {
  DeliveryProbe &d = v->probe;
  ++d.attempts;
  if (d.failures > 0) {
    --d.failures;
    return d.fault;
  }
  if (!d.watch) return S_OK;
  D3D11_TEXTURE2D_DESC desc = {};
  back->GetDesc(&desc);
  desc.Width = desc.Height = 3;
  desc.Usage = D3D11_USAGE_STAGING;
  desc.BindFlags = desc.MiscFlags = 0;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  ComPtr<ID3D11Texture2D> pixels;
  d.r = d.g = d.b = -1;
  HRESULT hr = g_dev->CreateTexture2D(&desc, NULL, &pixels);
  CHECK(SUCCEEDED(hr));
  if (FAILED(hr)) return S_OK;
  D3D11_BOX box = {59, 11, 0, 62, 14, 1};
  g_ctx->CopySubresourceRegion(pixels.Get(), 0, 0, 0, 0, back, 0, &box);
  D3D11_MAPPED_SUBRESOURCE map = {};
  hr = g_ctx->Map(pixels.Get(), 0, D3D11_MAP_READ, 0, &map);
  CHECK(SUCCEEDED(hr));
  if (FAILED(hr)) return S_OK;
  int r = 0, g = 0, b = 0;
  for (int y = 0; y < 3; ++y) {
    const BYTE *row = (const BYTE *)map.pData + y * map.RowPitch;
    for (int x = 0; x < 3; ++x) {
      b += row[4 * x];
      g += row[4 * x + 1];
      r += row[4 * x + 2];
    }
  }
  g_ctx->Unmap(pixels.Get(), 0);
  d.r = r / 9;
  d.g = g / 9;
  d.b = b / 9;
  return S_OK;
}

static void win_player_test_presented(View *v) {
  DeliveryProbe &d = v->probe;
  ++d.successes;
  ULONGLONG now = GetTickCount64();
  if (d.last_ok_ms) {
    ULONGLONG gap = now - d.last_ok_ms;
    d.max_gap_ms = (std::max)(d.max_gap_ms, gap);
    if (v->player->io_resume_count == d.gap_starts && !v->player->io_paused && gap > d.max_play_gap_ms) {
      d.max_play_gap_ms = gap;
      d.max_play_gap_end_ms = now;
    }
  }
  d.last_ok_ms = now;
  d.gap_starts = v->player->io_resume_count;
  if (!d.watch) return;
  WinPlayer *p = v->player;
  UINT count = 0;
  CHECK(SUCCEEDED(p->chain->GetLastPresentCount(&count)) && count > 0);
  vlog("visible gen=%d pts=%lld pos=%.1f presents=%u back(60,12) RGB=%d,%d,%d", p->gen,
       (long long)p->presented_pts, v->pos, count, d.r, d.g, d.b);
  if (d.hold) {
    double ms = p->presented_pts / 10000.0;
    double nearest = 1e9;
    for (double t : p->timing.pts_ms) nearest = (std::min)(nearest, fabs(t - ms));
    vlog("hold presented gen=%d pts=%lld nearest_delta_ms=%.4f", p->gen, (long long)p->presented_pts, nearest);
    CHECK(nearest <= 1.0);
  }
  if (!d.first && p->presented_pts >= 0 && p->presented_pts < 10000000 && v->pos < 1000 &&
      d.r > 185 && d.g > 95 && d.g < 155 && d.b < 30) {
    d.first = true;
    d.first_count = count;
    d.first_ms = v->pos;
  }
  if (d.first && count > d.first_count && p->presented_pts >= (d.hold ? 25000000 : 10000000) && v->pos > d.first_ms &&
      d.r > 50 && d.r < 125 && d.g > 50 && d.g < 125 && d.b > 15 && d.b < 70)
    d.second = true;
}

// What the test's UI thread is doing: a single step of 250 ms or more is logged with its name, whatever the test
// (a Media Foundation call that holds the UI thread starves every player at once).
static const char *volatile g_ui_step = "";
static volatile LONG g_ui_step_vid = 0, g_ui_step_arg = 0;
static volatile LONG64 g_ui_step_since = 0;  // GetTickCount64() when the running step began, 0 between steps
static volatile LONG g_ui_step_serial = 0;
static bool g_pass_track = false;
static ULONGLONG g_pass_step_ms = 0;
static const char *g_pass_step = "";
static int g_pass_step_vid = 0, g_pass_step_arg = 0;

static void ui_step(const char *step, int vid = 0, int arg = 0) {
  g_ui_step = step;
  g_ui_step_vid = vid;
  g_ui_step_arg = arg;
  InterlockedIncrement(&g_ui_step_serial);
  InterlockedExchange64(&g_ui_step_since, (LONG64)GetTickCount64());
}

static void ui_step_done(ULONGLONG started) {
  InterlockedExchange64(&g_ui_step_since, 0);
  ULONGLONG took = GetTickCount64() - started;
  if (g_pass_track && took >= g_pass_step_ms) {
    g_pass_step_ms = took;
    g_pass_step = g_ui_step;
    g_pass_step_vid = (int)g_ui_step_vid;
    g_pass_step_arg = (int)g_ui_step_arg;
  }
  if (took >= 250)
    vlog("ui step %s (view %d, arg %d) took %llu ms", g_ui_step, (int)g_ui_step_vid, (int)g_ui_step_arg,
         (unsigned long long)took);
}

static ULONGLONG thread_cpu_ms(HANDLE thread) {
  FILETIME created, exited, kernel, user;
  if (!GetThreadTimes(thread, &created, &exited, &kernel, &user)) return 0;
  ULARGE_INTEGER k, u;
  k.LowPart = kernel.dwLowDateTime;
  k.HighPart = kernel.dwHighDateTime;
  u.LowPart = user.dwLowDateTime;
  u.HighPart = user.dwHighDateTime;
  return (k.QuadPart + u.QuadPart) / 10000;
}

// A step that holds the UI thread for a second or more is sampled from this thread, at 1, 4 and 10 s: its stack (a
// wait inside Media Foundation, or code that runs) and the CPU the UI thread used meanwhile (none: it waited for a
// lock or for a core). This thread runs at the UI thread's priority, so it is starved when the UI thread is.
struct UiHangWatch {
  HANDLE thread = NULL, stop = NULL, ui = NULL;
  DWORD ui_tid = 0;
  static DWORD WINAPI run(LPVOID arg) {
    UiHangWatch *w = (UiHangWatch *)arg;
    static const ULONGLONG marks[] = {1000, 4000, 10000};
    LONG serial = 0;
    int taken = 0, sample = 0;
    ULONGLONG cpu_at_start = 0;
    static char line[4096];
    while (WaitForSingleObject(w->stop, 100) == WAIT_TIMEOUT) {
      LONG64 since = InterlockedCompareExchange64(&g_ui_step_since, 0, 0);
      LONG now_serial = InterlockedCompareExchange(&g_ui_step_serial, 0, 0);
      if (!since) continue;
      if (now_serial != serial) {
        serial = now_serial;
        taken = 0;
        cpu_at_start = thread_cpu_ms(w->ui);
      }
      ULONGLONG held = GetTickCount64() - (ULONGLONG)since;
      if (taken >= 3 || held < marks[taken]) continue;
      // The step's name before the stack, both checked against the serial: the UI thread is resumed before the
      // stack is unwound, and may have gone on to the next step by then.
      const char *step = g_ui_step;
      int vid = (int)g_ui_step_vid, step_arg = (int)g_ui_step_arg;
      if (InterlockedCompareExchange(&g_ui_step_serial, 0, 0) != serial) continue;
      ++taken;
      ULONGLONG cpu = thread_cpu_ms(w->ui) - cpu_at_start;
      int n = win_stack_sample(w->ui_tid, ++sample, line, sizeof line);
      bool moved = InterlockedCompareExchange(&g_ui_step_serial, 0, 0) != serial ||
                   InterlockedCompareExchange64(&g_ui_step_since, 0, 0) != since;
      printf("ui step %s (view %d, arg %d) still running after %llu ms, UI thread CPU %llu ms since the watch saw "
             "it%s: %s\n",
             step, vid, step_arg, (unsigned long long)held, (unsigned long long)cpu,
             moved ? " (step advanced during unwind: the stack may be the next step's)" : "",
             n > 0 ? line : "(no stack)");
      fflush(stdout);
    }
    return 0;
  }
  void start() {
    ui_tid = GetCurrentThreadId();
    ui = OpenThread(THREAD_QUERY_INFORMATION, FALSE, ui_tid);
    char header[512];
    if (win_stack_header(ui_tid, header, sizeof header) > 0) vlog("%s", header);
    stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    thread = stop ? CreateThread(NULL, 0, run, this, 0, NULL) : NULL;
  }
  ~UiHangWatch() {
    if (stop) SetEvent(stop);
    if (thread) {
      WaitForSingleObject(thread, INFINITE);
      CloseHandle(thread);
    }
    if (stop) CloseHandle(stop);
    if (ui) CloseHandle(ui);
  }
};

// Sleep on the test's UI thread, saying when it overslept by 250 ms or more: the thread was not scheduled (with no
// UI step running, the hang watch has nothing to sample).
static void ui_sleep(DWORD ms) {
  ULONGLONG before = GetTickCount64();
  Sleep(ms);
  ULONGLONG slept = GetTickCount64() - before;
  if (slept >= ms + 250ull)
    vlog("test thread overslept: Sleep(%lu) took %llu ms", (unsigned long)ms, (unsigned long long)slept);
}

static void pump_ui(View *v, const std::vector<uint8_t> *file_bytes, double total_override, int max_chunk) {
  for (;;) {
    PendingCall pc = {NULL, NULL};
    EnterCriticalSection(&g_call_mu);
    if (!g_calls.empty()) {
      pc = g_calls.front();
      g_calls.pop_front();
    }
    LeaveCriticalSection(&g_call_mu);
    if (!pc.fn) break;
    if (pc.fn == win_player_on_mf_event_ui) {
      WinMfEventMsg *m = (WinMfEventMsg *)pc.arg;
      View *target = find(m->vid);
      static int logged;
      if (target && target->player && target->player->gen == m->gen && logged++ < 100)
        trace_player(target, "notify", m->event, m->seek_id);
    }
    if (pc.fn == win_player_retry_ui) {
      auto *retry = (WinVideoRetry *)pc.arg;
      View *target = find(retry->vid);
      if (target && target->player && target->player->gen == retry->gen) {
        WinPlayer *p = target->player;
        target->probe.resume_ms = p->pending_seek_ms;
        vlog("software retry gen=%d pending=%.3f play=%d pos=%.3f", p->gen, p->pending_seek_ms,
             (int)p->want_play, target->pos);
      }
    }
    if (pc.fn == win_player_on_mf_event_ui)
      ui_step("mf event", ((WinMfEventMsg *)pc.arg)->vid, (int)((WinMfEventMsg *)pc.arg)->event);
    else if (pc.fn == win_player_tick_ui)
      ui_step("player tick");
    else if (pc.fn == WinMediaCache::io_check_ui_cb)
      ui_step("io check", ((WinMediaCache *)pc.arg)->vid);
    else
      ui_step("app call");
    ULONGLONG started = GetTickCount64();
    pc.fn(pc.arg);
    ui_step_done(started);
  }
  ui_step("window messages");
  ULONGLONG started = GetTickCount64();
  MSG msg = {};
  while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  ui_step_done(started);
  if (v && file_bytes) {
    ui_step("read answers", v->vid);
    started = GetTickCount64();
    double req_out[2] = {};
    for (int rid = win_player_read_next(v, req_out); rid != 0; rid = win_player_read_next(v, req_out)) {
      if (rid < 0) continue;
      size_t off = req_out[0] > 0.0 ? (size_t)req_out[0] : 0;
      size_t want = req_out[1] > 0.0 ? (size_t)req_out[1] : 0;
      if (off >= file_bytes->size()) {
        win_player_read_answer(v, rid, NULL, 0, total_override, 0);
        continue;
      }
      size_t avail = file_bytes->size() - off;
      size_t take = want < avail ? want : avail;
      size_t sent = 0;
      while (sent < take) {
        size_t piece = take - sent;
        if (max_chunk > 0 && piece > (size_t)max_chunk) piece = (size_t)max_chunk;
        int more = (sent + piece < take) ? 1 : 0;
        win_player_read_answer(v, rid, file_bytes->data() + off + sent, (int32_t)piece, total_override, more);
        sent += piece;
      }
    }
    ui_step_done(started);
  }
}

struct CountingCallback : IMFAsyncCallback {
  volatile LONG ref = 1;
  int calls = 0;
  ULONG got = 0;
  HRESULT hr = E_FAIL;
  ComPtr<IMFByteStream> stream;
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **ppv) override {
    if (!ppv) return E_POINTER;
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IMFAsyncCallback)) {
      *ppv = static_cast<IMFAsyncCallback *>(this);
      AddRef();
      return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref); }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG n = (ULONG)InterlockedDecrement(&ref);
    if (n == 0) delete this;
    return n;
  }
  HRESULT STDMETHODCALLTYPE GetParameters(DWORD *, DWORD *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE Invoke(IMFAsyncResult *res) override {
    hr = stream->EndRead(res, &got);
    InterlockedIncrement((volatile LONG *)&calls);
    SetEvent(done);
    return S_OK;
  }
  HANDLE done = CreateEventW(NULL, FALSE, FALSE, NULL);
  ~CountingCallback() { CloseHandle(done); }
};

// Answers each read one piece per pump, the way the core's file parts arrive: a read's bytes come over several pumps.
struct PieceRead {
  int rid;
  size_t off, end;
};

static void pump_pieces(View *v, const std::vector<uint8_t> &file_bytes, std::vector<PieceRead> &open, size_t piece) {
  pump_ui(v, NULL, 0.0, 0);
  double req_out[2] = {};
  for (int rid = win_player_read_next(v, req_out); rid != 0; rid = win_player_read_next(v, req_out)) {
    if (rid < 0) {
      open.erase(std::remove_if(open.begin(), open.end(), [rid](const PieceRead &r) { return r.rid == -rid; }), open.end());
      continue;
    }
    size_t off = req_out[0] > 0.0 ? (size_t)req_out[0] : 0;
    size_t want = req_out[1] > 0.0 ? (size_t)req_out[1] : 0;
    size_t end = off + want < file_bytes.size() ? off + want : file_bytes.size();
    open.push_back({rid, off, end < off ? off : end});
  }
  for (size_t i = 0; i < open.size();) {
    PieceRead &r = open[i];
    size_t n = r.end - r.off < piece ? r.end - r.off : piece;
    int more = r.off + n < r.end ? 1 : 0;
    win_player_read_answer(v, r.rid, n ? file_bytes.data() + r.off : NULL, (int32_t)n, (double)file_bytes.size(), more);
    r.off += n;
    if (more) {
      ++i;
    } else {
      open.erase(open.begin() + i);
    }
  }
}

static bool load_file(const char *path, std::vector<uint8_t> &out) {
  FILE *f = fopen(path, "rb");
  if (!f) return false;
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (sz <= 0) {
    fclose(f);
    return false;
  }
  out.resize((size_t)sz);
  size_t got = fread(out.data(), 1, (size_t)sz, f);
  fclose(f);
  out.resize(got);
  return got == (size_t)sz;
}

static bool decode_center_rgb(const std::vector<uint8_t> &bytes, int &w_out, int &h_out, uint8_t &r, uint8_t &g,
                              uint8_t &b) {
  ComPtr<IWICImagingFactory> wic;
  ComPtr<IWICStream> st;
  ComPtr<IWICBitmapDecoder> dec;
  ComPtr<IWICBitmapFrameDecode> frame;
  ComPtr<IWICBitmapSource> conv;
  UINT w = 0, h = 0;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ||
      FAILED(wic->CreateStream(&st)) ||
      FAILED(st->InitializeFromMemory(const_cast<BYTE *>(bytes.data()), (DWORD)bytes.size())) ||
      FAILED(wic->CreateDecoderFromStream(st.Get(), NULL, WICDecodeMetadataCacheOnDemand, &dec)) ||
      FAILED(dec->GetFrame(0, &frame)) ||
      FAILED(WICConvertBitmapSource(GUID_WICPixelFormat32bppBGRA, frame.Get(), &conv)) ||
      FAILED(conv->GetSize(&w, &h)) || !w || !h)
    return false;
  std::vector<uint8_t> px((size_t)w * (size_t)h * 4u);
  if (FAILED(conv->CopyPixels(NULL, w * 4u, (UINT)px.size(), px.data()))) return false;
  size_t idx = ((size_t)(h / 2) * (size_t)w + (size_t)(w / 2)) * 4u;
  b = px[idx + 0];
  g = px[idx + 1];
  r = px[idx + 2];
  w_out = (int)w;
  h_out = (int)h;
  return true;
}

static const DWORD cancel_io = MFBYTESTREAM_SEEK_FLAG_CANCEL_PENDING_IO;

struct ReadTest {
  View v;
  WinPlayer player;
  WinMediaCache *cache = new WinMediaCache(105);
  double request[2] = {};

  ReadTest() {
    v.player = &player;
    player.cache = cache;
    player.engine_started = true;  // feed the byte stream without opening a decoder
    player.stream.Attach(new WinByteStream(cache, L"video/mp4", L""));
  }
  ~ReadTest() {
    cache->close();
    cache->release();
    pump_ui(NULL, NULL, 0, 0);
  }
  int next() { return win_player_read_next(&v, request); }
};

static void check_reads(const std::vector<uint8_t> &data) {
  {
    ReadTest t;
    WinByteStream *s = t.player.stream.Get();
    ComPtr<CountingCallback> cb;
    cb.Attach(new CountingCallback);
    cb->stream = s;
    BYTE bytes[32] = {};
    QWORD at = 0;
    CHECK(s->SetCurrentPosition(5) == S_OK);
    CHECK(s->BeginRead(bytes, sizeof bytes, cb.Get(), NULL) == S_OK);
    int rid = t.next();
    CHECK(rid > 0 && t.request[0] == 5);
    CHECK(s->Seek(msoCurrent, -6, cancel_io, NULL) == E_INVALIDARG);
    CHECK(s->Seek(msoCurrent, INT64_MAX, cancel_io, NULL) == E_INVALIDARG);
    CHECK(s->GetCurrentPosition(&at) == S_OK && at == 5);
    CHECK(s->Seek(msoBegin, 10, 0, NULL) == S_OK);
    CHECK(t.cache->pending_async.size() == 1 && t.next() == 0);
    CHECK(s->Seek(msoBegin, 100, cancel_io, &at) == S_OK && at == 100);
    CHECK(WaitForSingleObject(cb->done, 5000) == WAIT_OBJECT_0);
    CHECK(cb->calls == 1 && cb->hr == MF_E_OPERATION_CANCELLED && !cb->got);
    CHECK(t.next() == -rid && t.next() == 0);
    CHECK(s->BeginRead(bytes, sizeof bytes, cb.Get(), NULL) == S_OK);
    int fresh = t.next();
    CHECK(fresh > rid && t.request[0] == 100);
    win_player_read_answer(&t.v, rid, NULL, 0, -2, 0);
    CHECK(!t.v.failed && !t.cache->failed);
    win_player_read_answer(&t.v, fresh, data.data() + 100, 32, 500, 1);
    win_player_read_answer(&t.v, fresh, NULL, 0, 500, 0);
    CHECK(WaitForSingleObject(cb->done, 5000) == WAIT_OBJECT_0);
    CHECK(cb->calls == 2 && cb->hr == S_OK && cb->got == 32 && !memcmp(bytes, data.data() + 100, 32));
    CHECK(s->GetCurrentPosition(&at) == S_OK && at == 132);
    CHECK(s->BeginRead(bytes, sizeof bytes, cb.Get(), NULL) == S_OK);
    CHECK(s->Close() == S_OK && t.next() == 0);  // never handed to the app
    CHECK(WaitForSingleObject(cb->done, 5000) == WAIT_OBJECT_0);
    CHECK(cb->calls == 3 && cb->hr == MF_E_OPERATION_CANCELLED);
  }
  {
    ReadTest t;
    WinByteStream *s = t.player.stream.Get();
    ComPtr<WinByteStream> other;
    other.Attach(new WinByteStream(t.cache, L"video/mp4", L""));
    ComPtr<CountingCallback> a, b;
    a.Attach(new CountingCallback);
    b.Attach(new CountingCallback);
    a->stream = s;
    b->stream = other.Get();
    BYTE first[16], second[16];
    CHECK(s->BeginRead(first, 16, a.Get(), NULL) == S_OK);
    int rid = t.next();
    CHECK(rid > 0 && other->BeginRead(second, 16, b.Get(), NULL) == S_OK);
    CHECK(s->Seek(msoBegin, 400, cancel_io, NULL) == S_OK && t.next() == 0);
    CHECK(WaitForSingleObject(a->done, 5000) == WAIT_OBJECT_0 && a->hr == MF_E_OPERATION_CANCELLED);
    win_player_read_answer(&t.v, rid, data.data(), 16, 500, 0);
    CHECK(WaitForSingleObject(b->done, 5000) == WAIT_OBJECT_0);
    CHECK(b->calls == 1 && b->hr == S_OK && b->got == 16 && !memcmp(second, data.data(), 16));
    CHECK(s->Seek(msoBegin, 100, 0, NULL) == S_OK && s->BeginRead(first, 16, a.Get(), NULL) == S_OK);
    rid = t.next();
    CHECK(rid > 0 && t.request[0] == 100);
    CHECK(other->BeginRead(second, 16, b.Get(), NULL) == S_OK);
    int gap = t.next();
    CHECK(gap > 0 && t.request[0] == 16 && t.request[1] == 84);  // next in-flight range
    win_player_read_answer(&t.v, rid, data.data() + 100, 16, 500, 0);
    win_player_read_answer(&t.v, gap, data.data() + 16, 16, 500, 0);
    CHECK(WaitForSingleObject(a->done, 5000) == WAIT_OBJECT_0 && a->hr == S_OK);
    CHECK(WaitForSingleObject(b->done, 5000) == WAIT_OBJECT_0 && b->hr == S_OK);
    CHECK(s->SetCurrentPosition(32) == S_OK && s->BeginRead(first, 16, a.Get(), NULL) == S_OK);
    CHECK(t.next() > 0 && t.request[0] == 32 && t.request[1] == 68);  // next cached range
    CHECK(s->Close() == S_OK && WaitForSingleObject(a->done, 5000) == WAIT_OBJECT_0);
  }
  // Neither an entirely cached first read nor a direct seek to the tail asks for the probe's bytes.
  for (int mode = 0; mode < 3; ++mode) {
    ReadTest t;
    t.cache->start_probe();
    int rid = t.next();
    CHECK(rid > 0);
    BYTE head[4096], bytes[4096];
    memset(head, 0x5a, sizeof head);
    win_player_read_answer(&t.v, rid, head, 4096, 1048576, 1);
    WinByteStream grab(t.cache, L"video/mp4", L"");  // an unrelated open stream must not pin the probe
    WinByteStream *s = t.player.stream.Get();
    s->take_probe();
    ULONG got = 0;
    if (mode == 0) {
      CHECK(s->Read(bytes, 4096, &got) == S_OK && got == 4096 && !memcmp(bytes, head, 4096));
    }
    CHECK(!t.next());
    if (mode == 2) CHECK(s->Close() == S_OK);
    else CHECK(s->Seek(msoBegin, 1048560, cancel_io, NULL) == S_OK);
    CHECK(t.next() == -rid && !t.next());
    win_player_read_answer(&t.v, rid, NULL, 0, -2, 0);
    CHECK(!t.v.failed && !t.cache->failed);
    if (mode != 2) {
      CHECK(s->Read(bytes, 16, &got) == E_PENDING);
      int tail = t.next();
      CHECK(tail > rid && t.request[0] == 1048560 && t.request[1] == 16);
      win_player_read_answer(&t.v, tail, data.data(), 16, 1048576, 0);
      CHECK(s->Read(bytes, 16, &got) == S_OK && got == 16 && !memcmp(bytes, data.data(), 16));
    }
  }
  {
    ReadTest t;
    t.cache->start_probe();
    int rid = t.next();
    win_player_read_answer(&t.v, rid, data.data(), 1024, 1048576, 1);
    WinByteStream unrelated(t.cache, L"video/mp4", L"");
    CHECK(unrelated.Close() == S_OK && !t.next());
    BYTE bytes[4096];
    ComPtr<CountingCallback> cb;
    cb.Attach(new CountingCallback);
    cb->stream = t.player.stream.Get();
    CHECK(cb->stream->BeginRead(bytes, 4096, cb.Get(), NULL) == S_OK && !t.next());
    CHECK(cb->stream->Seek(msoBegin, 500000, cancel_io, NULL) == S_OK);
    CHECK(WaitForSingleObject(cb->done, 5000) == WAIT_OBJECT_0 && cb->hr == MF_E_OPERATION_CANCELLED);
    CHECK(t.next() == -rid && !t.next());  // the probe already has its length
    win_player_read_answer(&t.v, rid, NULL, 0, -2, 0);
    CHECK(!t.v.failed);
  }
  {
    ReadTest t;
    BYTE bytes[8];
    ULONG got;
    CHECK(t.player.stream->Read(bytes, 8, &got) == E_PENDING);
    int rid = t.next();
    CHECK(rid > 0 && t.cache->read_sync(0, bytes, 8, &got, true) == E_PENDING);  // sample table reader
    CHECK(t.player.stream->Close() == S_OK && !t.next());
    win_player_read_answer(&t.v, rid, data.data(), 8, 16, 0);
    CHECK(t.cache->read_sync(0, bytes, 8, &got, true) == S_OK && got == 8 && !memcmp(bytes, data.data(), 8));
  }
  {
    ReadTest t;
    t.player.video = true;
    t.cache->start_probe();
    int rid = t.next();
    BYTE bytes[8];
    ULONG got;
    CHECK(t.player.stream->Read(bytes, 8, &got) == E_PENDING);
    CHECK(t.player.stream->Close() == S_OK && t.next() == 0);
    t.cache->given = 8;  // repeated traffic cannot fill a hole in the file
    win_player_read_answer(&t.v, rid, data.data(), 8, 16, 1);
    CHECK(t.v.given == 16 && win_player_state(&t.v) == 0);
    win_player_read_answer(&t.v, rid, data.data() + 8, 8, 16, 0);
    CHECK(win_player_state(&t.v) == 2);
    t.v.ready = 1;  // metadata lets playback start before the decoder has a frame
    CHECK(win_player_state(&t.v) == 2);
    t.player.video = false;
    CHECK(win_player_state(&t.v) == 1);
  }
}

// A worker's synchronous read is registered when it asks the UI for its first missing byte.
struct SyncRead {
  WinByteStream *stream;
  IMFAsyncCallback *callback = NULL;
  BYTE bytes[16] = {};
  ULONG got = 0;
  HRESULT hr = E_FAIL;
  static DWORD WINAPI run(void *arg) {
    SyncRead *r = (SyncRead *)arg;
    r->hr = r->callback ? r->stream->BeginRead(r->bytes, 16, r->callback, NULL)
                        : r->stream->Read(r->bytes, 16, &r->got);
    return 0;
  }
};

static void check_sync_reads(const std::vector<uint8_t> &data) {
  for (int mode = 0; mode < 3; mode++) {
    ReadTest t;
    SyncRead r = {t.player.stream.Get(), NULL};
    g_read_requested = CreateEventW(NULL, FALSE, FALSE, NULL);
    HANDLE thread = CreateThread(NULL, 0, SyncRead::run, &r, 0, NULL);
    CHECK(WaitForSingleObject(g_read_requested, 5000) == WAIT_OBJECT_0);
    int rid = t.next();
    CHECK(rid > 0);
    if (mode == 0) {
      WinByteStream other(t.cache, L"video/mp4", L"");
      BYTE bytes[8];
      ULONG got;
      CHECK(other.Read(bytes, 8, &got) == E_PENDING && other.Close() == S_OK && !t.next());
      win_player_read_answer(&t.v, rid, data.data(), 8, 100, 1);
      win_player_read_answer(&t.v, rid, data.data() + 8, 8, 100, 0);
    } else {
      if (mode == 1) CHECK(r.stream->Seek(msoBegin, 0, cancel_io, NULL) == S_OK);
      else CHECK(r.stream->Close() == S_OK);
      CHECK(t.next() == -rid && !t.next());
    }
    if (WaitForSingleObject(thread, 5000) != WAIT_OBJECT_0) {
      CHECK(false);
      t.cache->close();
      WaitForSingleObject(thread, INFINITE);
    }
    if (mode == 0) CHECK(r.hr == S_OK && r.got == 16 && !memcmp(r.bytes, data.data(), 16));
    else CHECK(r.hr == MF_E_OPERATION_CANCELLED && !r.got);
    CloseHandle(thread);
    CloseHandle(g_read_requested);
    g_read_requested = NULL;
  }
}

static void check_notify_rejection() {
  g_reject_call = true;
  {
    ReadTest t;
    t.v.vid = t.cache->vid;
    views[t.v.vid] = &t.v;
    LONG refs = t.cache->ref;
    int calls = g_outside;
    t.cache->start_probe();
    CHECK(g_outside == calls + 1 && !t.cache->notify_pending && t.cache->ref == refs && t.next() > 0);
    views.erase(t.v.vid);
  }
  for (int async = 0; async < 2; ++async) {
    ReadTest t;
    ComPtr<CountingCallback> cb;
    cb.Attach(new CountingCallback);
    cb->stream = t.player.stream.Get();
    SyncRead r = {t.player.stream.Get(), async ? cb.Get() : NULL};
    LONG refs = t.cache->ref;
    int calls = g_outside;
    HANDLE thread = CreateThread(NULL, 0, SyncRead::run, &r, 0, NULL);
    if (WaitForSingleObject(thread, 5000) != WAIT_OBJECT_0) {
      CHECK(false);
      t.cache->close();
      WaitForSingleObject(thread, INFINITE);
    }
    CloseHandle(thread);
    CHECK(t.cache->failed && !t.cache->notify_pending && t.cache->ref == refs && g_outside == calls);
    CHECK(t.cache->pending_async.empty() && !t.next());
    if (async) {
      CHECK(r.hr == S_OK && WaitForSingleObject(cb->done, 5000) == WAIT_OBJECT_0);
      CHECK(cb->calls == 1 && cb->hr == E_FAIL && !cb->got);
    } else {
      CHECK(r.hr == E_FAIL && !r.got);
    }
  }
  g_reject_call = false;
}

static bool start_warp() {
  ComPtr<IDXGIDevice> dxgi;
  return SUCCEEDED(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0,
                                     D3D11_SDK_VERSION, &g_dev, NULL, &g_ctx)) &&
         SUCCEEDED(g_dev.As(&dxgi)) && SUCCEEDED(DCompositionCreateDevice(dxgi.Get(), IID_PPV_ARGS(&g_dc)));
}

// The WIC bitmap is the exact BGRA source of the WARP back-buffer upload. A successful Present and a
// composition commit are checked separately; a grab from a second decoder could pass with a blank player.
static bool rgb_at(View *v, int x, int y, int &r_out, int &g_out, int &b_out) {
  WinPlayer *p = v->player;
  WICRect box = {x - 1, y - 1, 3, 3};
  BYTE pixels[36] = {};
  if (!p->wic_frame || FAILED(p->wic_frame->CopyPixels(&box, 12, sizeof pixels, pixels))) return false;
  int r = 0, g = 0, b = 0;
  for (int i = 0; i < 36; i += 4) {
    b += pixels[i];
    g += pixels[i + 1];
    r += pixels[i + 2];
  }
  r_out = r / 9;
  g_out = g / 9;
  b_out = b / 9;
  vlog("view %d gen %d WIC (%d,%d) RGB=%d,%d,%d", v->vid, p->gen, x, y, r_out, g_out, b_out);
  return true;
}

static int red_at(View *v, int x, int y) {
  int r = 0, g = 0, b = 0;
  return rgb_at(v, x, y, r, g, b) ? r : -1;
}

static int red_px(View *v, int x, int y) {
  WinPlayer *p = v->player;
  WICRect box = {x, y, 1, 1};
  BYTE px[4] = {};
  if (!p->wic_frame || FAILED(p->wic_frame->CopyPixels(&box, 4, sizeof px, px))) return -1;
  vlog("view %d gen %d WIC px(%d,%d) RGB=%d,%d,%d", v->vid, p->gen, x, y, (int)px[2], (int)px[1], (int)px[0]);
  return (int)px[2];
}

template<class Done>
static bool await_player(View *v, const std::vector<uint8_t> &bytes, const char *stage, Done done) {
  ULONGLONG start = GetTickCount64();
  while (!done() && !v->failed) {
    bool last = GetTickCount64() - start >= 15000;
    pump_ui(v, &bytes, (double)bytes.size(), 512);  // the last one takes what came during the last sleep
    if (last) break;
    ui_sleep(5);
  }
  trace_player(v, stage);
  bool ok = !v->failed && done();
  if (!ok) vlog("failed waiting for %s", stage);
  CHECK(ok);
  return ok;
}

static void event_ui(View *v, DWORD event, DWORD error = 0) {
  win_player_on_mf_event_ui(new WinMfEventMsg{v->vid, v->player->gen, event, 0, error, v->player->notify->seek_id});
}

// Stop only this case on its first failure. Its caller still closes the player and runs the other fixtures.
#define REQUIRE(c) do { if (!(c)) { vlog("line %d: FAILED: %s", __LINE__, #c); g_failed = 1; return; } } while (0)

// The drive controls a fake engine must have to compile the seek retry, for fakes no paused seek ever drives.
struct NoSeekDrive {
  HRESULT Pause() { return E_NOTIMPL; }
  HRESULT Play() { return E_NOTIMPL; }
  BOOL IsPaused() { return TRUE; }
  HRESULT SetMuted(BOOL) { return E_NOTIMPL; }
  double GetPlaybackRate() { return 1.0; }
  double GetDefaultPlaybackRate() { return 1.0; }
  HRESULT SetPlaybackRate(double) { return E_NOTIMPL; }
  HRESULT SetDefaultPlaybackRate(double) { return E_NOTIMPL; }
};

static void check_seek_samples() {
  struct Engine {
    bool seeking = false, video = true, ended = false;
    bool IsSeeking() { return seeking; }
    bool HasVideo() { return video; }
    bool IsEnded() { return ended; }
    USHORT GetReadyState() { return MF_MEDIA_ENGINE_READY_HAVE_ENOUGH_DATA; }
    double rate = 1, def = 1;
    int plays = 0, pauses = 0;
    bool paused = true;
    HRESULT Play() { ++plays; paused = false; return S_OK; }
    HRESULT Pause() { ++pauses; paused = true; return S_OK; }
    BOOL IsPaused() { return paused; }
    double GetDefaultPlaybackRate() { return def; }
    double GetPlaybackRate() { return rate; }
    HRESULT SetDefaultPlaybackRate(double r) { def = r; return S_OK; }
    HRESULT SetPlaybackRate(double r) { rate = r; return S_OK; }
    HRESULT SetMuted(BOOL) { return S_OK; }
    double target = 0;
    double GetCurrentTime() { return target; }
    int seeks = 0;
    HRESULT SetCurrentTime(double seconds) {
      ++seeks;
      target = seconds;
      seeking = true;
      return S_OK;
    }
    int ticks = 0, samples_until_idle = 0;
    LONGLONG sample = 0;
    HRESULT OnVideoStreamTick(LONGLONG *pts) {
      ++ticks;
      if (sample < 0) return S_FALSE;
      *pts = sample;
      sample = -1;  // a paused sample is offered only once
      if (samples_until_idle > 0 && --samples_until_idle == 0) seeking = false;
      return S_OK;
    }
  } engine;
  for (HRESULT zero : {S_OK, E_FAIL}) {
    for (double rate : {0.0, 1.0}) {
      for (double def : {0.0, 1.0}) {
        Engine drive;
        drive.rate = rate;
        drive.def = def;
        CHECK(SUCCEEDED(win_player_begin_drive(&drive, zero)));
        CHECK(drive.plays == (SUCCEEDED(zero) && rate == 0 && def == 0 ? 1 : 0));
      }
    }
  }
  View v;
  WinPlayer p;
  v.player = &p;
  auto sample = [&](bool force) { return win_player_sample(&v, &engine, force); };
  auto complete = [&](DWORD ev) { return win_player_seek_complete(&v, &engine, ev); };
  auto seek = [&](double seconds, LONGLONG old_pts, int samples_until_idle = 1) {
    p.accept_seek(seconds, true);
    engine.target = seconds;
    engine.seeking = true;
    engine.samples_until_idle = samples_until_idle;
    engine.sample = old_pts;
    CHECK(!sample(true) && engine.seeking == (samples_until_idle > 1) && !p.frame_current);
  };
  auto seeked = [&] {
    CHECK(complete(MF_MEDIA_ENGINE_EVENT_SEEKED));
    if (!p.seek_drive) {
      p.seeking = false;
      return sample(true);
    }
    p.land_seek(engine.target);
    p.seek_deadline = 2100;
    return win_player_seek_frame(&v, &engine, 100, true) && p.frame_current;
  };

  // Drain frame zero even before metadata allows the queued restart seek.
  p.visible = true;
  p.pending_seek_ms = 400;
  p.has_pending_seek = true;
  CHECK(!sample(false) && !sample(true) && engine.ticks == 2 && !p.frame_current);
  v.ready = 1;
  p.has_pending_seek = false;

  // The first drain can clear IsSeeking without delivering the target.
  // Keep sampling, but never promote that zero just because the ACK arrives.
  for (bool arrives : {false, true}) {
    View view;
    WinPlayer player;
    Engine source;
    view.player = &player;
    view.ready = 1;
    player.accept_seek(0.1, true);
    player.seek_deadline = 2100;
    source.seeking = true;
    source.samples_until_idle = 1;
    CHECK(!win_player_seek_frame(&view, &source, 100, false) && !source.seeking);
    CHECK(player.frame_ready && !player.frame_current && player.sample_pts == 0);
    if (arrives) source.sample = 1000000;
    CHECK(!win_player_seek_frame(&view, &source, 101, false) && source.ticks == 2);
    player.land_seek(0.1);
    CHECK(win_player_seek_frame(&view, &source, 102, true) == arrives);
    if (!arrives) {
      CHECK(!win_player_seek_frame(&view, &source, 2099, false));
      CHECK(win_player_seek_frame(&view, &source, 2100, false));
    }
    CHECK(!player.seeking && !player.seek_deadline && player.frame_current == arrives);
    CHECK(player.sample_pts == (arrives ? 1000000 : 0) && view.pos == (arrives ? 100 : 0));
  }

  // A changed frame may span the requested time, and may be offered
  // repeatedly during preroll. The previous end is stale until landing.
  for (int drains : {1, 2}) {
    View view;
    WinPlayer player;
    Engine source;
    view.player = &player;
    view.ready = 1;
    view.dur = 2000;
    source.sample = 15000000;
    CHECK(win_player_sample(&view, &source, false));
    player.did_present();
    player.accept_seek(0.235, true);
    player.seek_deadline = 2100;
    source.seeking = source.ended = true;
    source.samples_until_idle = drains;
    for (int i = 0; i < drains; ++i) {
      source.sample = 2000000;
      CHECK(!win_player_seek_frame(&view, &source, 101, false));
      CHECK(player.seeking && !player.frame_current && !view.ended);
    }
    source.ended = false;
    CHECK(!source.seeking && win_player_seek_frame(&view, &source, 2100, false));
    CHECK(player.awaiting_ack() && !player.frame_current && view.pos == 1500);
    int ticks = source.ticks;
    player.seeking = true;
    player.land_seek(0.235);
    CHECK(win_player_seek_frame(&view, &source, 2200, true, true));
    CHECK(source.ticks == ticks && player.frame_current && player.sample_pts == 2000000);
    CHECK(view.pos == 235 && !player.awaiting_ack() && !player.seek_deadline);

    player.accept_seek(2, true);
    player.land_seek(2);
    source.ended = true;
    CHECK(win_player_seek_frame(&view, &source, 2300, false));
    CHECK(view.ended && view.pos == view.dur && !player.seeking && !player.frame_current);
  }

  // A paused decoder can drain multiple copies of frame zero before its only
  // target sample clears IsSeeking. The target need not be on a frame boundary.
  for (double seconds : {0.1, 0.135}) {
    p.seek_drive = true;
    seek(seconds, 0, 3);
    engine.sample = 0;
    CHECK(!sample(false) && engine.seeking);
    engine.sample = 1000000;
    CHECK(!sample(false) && !engine.seeking && !p.frame_current);
    CHECK(!sample(false) && seeked() && v.sample_pts == 1000000);
    // A backward approximate seek can legitimately return to frame zero.
    p.pending_seek_near = true;
    seek(0.05, 1000000, 2);
    engine.sample = 0;
    CHECK(!sample(false) && !engine.seeking && seeked() && v.sample_pts == 0);
    p.pending_seek_near = false;
  }
  seek(0.3, 0);
  CHECK(!seeked() && !p.frame_current);  // old sample alone, no target
  p.pending_seek_near = true;
  seek(0.4, 0);
  engine.target = 0;  // explicitly landed on the same keyframe
  CHECK(seeked() && v.sample_pts == 0);
  p.pending_seek_near = p.seek_drive = false;

  // FIRSTFRAMEREADY clears IsSeeking inside the tick. Neither TIMEUPDATE nor
  // SEEKED with S_FALSE may promote that old frame to the first presentation.
  seek(0.4, 0);
  CHECK(!complete(MF_MEDIA_ENGINE_EVENT_TIMEUPDATE) && !complete(MF_MEDIA_ENGINE_EVENT_CANPLAY));
  CHECK(!sample(false) && !seeked());
  engine.sample = 4000000;
  CHECK(sample(false) && v.sample_pts == 4000000);
  CHECK(sample(true) && !sample(false));

  // A hidden, paused seek gets exactly one target sample before its queued SEEKED.
  p.visible = false;
  p.seek_drive = true;
  seek(0.1, 4000000);
  engine.sample = 1000000;
  CHECK(!complete(MF_MEDIA_ENGINE_EVENT_TIMEUPDATE));
  CHECK(!sample(false) && p.frame_current && engine.sample < 0);
  CHECK(!sample(true) && seeked() && v.sample_pts == 1000000);
  p.visible = true;
  CHECK(sample(true));  // a device rebuild can still reuse this frame

  engine.sample = 15000000;
  CHECK(sample(false));
  engine.target = 1.535;  // the previous frame PTS is more precise than the clock
  p.visible = false;
  seek(0.2, 15000000, 2);
  engine.sample = 2000000;
  CHECK(!sample(false) && !engine.seeking && seeked());
  p.visible = true;
  CHECK(sample(true) && v.sample_pts == 2000000);
  seek(0.1, 2000000);
  CHECK(!seeked() && !p.frame_current);
  engine.sample = 1000000;
  CHECK(win_player_seek_frame(&v, &engine, 101, false) && p.frame_current);

  // A queued successor must invalidate the previous target again. A matching
  // SEEKED is authoritative even when IsSeeking lags, and zero is a valid keyframe.
  seek(0.2, 1000000);
  p.has_pending_seek = true;
  engine.sample = 2000000;
  CHECK(!sample(false) && p.frame_current && !complete(MF_MEDIA_ENGINE_EVENT_TIMEUPDATE));
  CHECK(!seeked() && !p.frame_current);
  p.has_pending_seek = false;
  p.accept_seek(0.4, true);
  CHECK(!p.frame_current && p.frame_ready);
  engine.seeking = true;
  engine.sample = 0;
  CHECK(seeked() && v.sample_pts == 0 && sample(true));
  p.accept_seek(0.4, false);
  CHECK(!sample(true));
  engine.sample = 3900000;
  CHECK(sample(true) && v.sample_pts == 3900000 && sample(true));

  seek(0.4, 3900000);
  engine.ended = true;
  CHECK(complete(MF_MEDIA_ENGINE_EVENT_ENDED));
  engine.ended = engine.video = false;
  CHECK(complete(MF_MEDIA_ENGINE_EVENT_TIMEUPDATE));

  CHECK(win_player_position_ms(1.9163, 1000) == 1000);
  CHECK(win_player_position_ms(2.725, 1000) == 1000);
  CHECK(win_player_position_ms(0.4, 1000) == 400);
  CHECK(win_player_position_ms(2.725, -1) == 2725 && win_player_position_ms(2.725, 0) == 2725);

  // SEEKED can come before the paused decoder has any picture to give us.
  // The hidden player must stay in the drive through both empty ticks.
  engine.video = true;
  engine.seeking = engine.ended = false;
  engine.rate = 0;
  p.seek_drive = true;
  auto hidden_seek = [&] {
    p.accept_seek(1.5, false);
    engine.sample = 15000000;
    CHECK(sample(false));
    p.did_present();
    p.visible = false;
    p.accept_seek(0.2, true);
    engine.target = 0.2;
    p.land_seek(engine.target);
    p.seek_deadline = 2100;
  };
  hidden_seek();
  int before = engine.ticks;
  CHECK(p.seeking && p.seek_deadline > 0 && !p.presented);
  CHECK(!win_player_seek_frame(&v, &engine, 101, false) && !win_player_seek_frame(&v, &engine, 101, false));
  CHECK(p.seeking && p.seek_drive && !p.frame_current && !p.presented);
  engine.sample = 2000000;
  CHECK(win_player_seek_frame(&v, &engine, 101, false) && engine.ticks == before + 3);
  CHECK(!p.seeking && !p.seek_deadline && p.frame_current && !p.presented && p.sample_pts == 2000000);
  p.visible = true;
  CHECK(sample(true) && v.sample_pts == 2000000 && !sample(false));

  hidden_seek();
  engine.sample = 15000000;
  CHECK(!win_player_seek_frame(&v, &engine, 101, false) && !p.frame_current);
  for (int i = 0; i < 600; ++i) CHECK(!win_player_seek_frame(&v, &engine, 2099, false));
  CHECK(win_player_seek_frame(&v, &engine, 2100, false) && v.pos == 1500);
  CHECK(!p.seeking && !p.seek_deadline && !p.frame_current && !sample(true));

  // MF can also lose a paused seek. Either it acknowledges it with the video queue emptied, every tick S_FALSE
  // after (CI: hidden 1.5 s -> 0.2 s, its SEEKED before any tick), or it never finishes it, IsSeeking stuck on the
  // old sample with no SEEKED (CI: 0.2 s -> 0.4 s right after the previous seek's Pause). Asking for the same time
  // on the running drive brought neither picture (CI). Once the drive runs, restart it and ask again after
  // kSeekRetryMs, then after twice as long each time, at most kSeekRetries times, all within the one deadline.
  const ULONGLONG retry = WinPlayer::kSeekRetryMs;
  // Each ask goes under a new token, so a late SEEKED of the lost one cannot land it.
  p.notify.Attach(new WinEngineNotify(0, 0));
  int seeks = 0, plays = 0, pauses = 0;
  LONG ids = 0;
  auto count = [&] {
    seeks = engine.seeks;
    plays = engine.plays;
    pauses = engine.pauses;
    ids = p.notify->seek_id;
  };
  auto restarted = [&](int n) {
    return engine.seeks == seeks + n && engine.plays == plays + n && engine.pauses == pauses + n &&
           p.notify->seek_id == ids + n && !engine.paused && engine.rate == 0 && engine.def == 0 && p.seek_drive &&
           p.seek_drive_running && p.seek_retries == n && engine.target == 0.2 && p.seeking && !p.frame_current;
  };
  auto landed_again = [&](int n) {  // asked again after its SEEKED: waiting for the next one
    return restarted(n) && p.seek_deadline == 2100 && p.picture == WinPlayer::Picture::Normal;
  };
  for (bool answers : {true, false}) {
    hidden_seek();
    p.seek_drive_running = true;
    count();
    CHECK(engine.sample < 0 && !engine.seeking);
    CHECK(!win_player_seek_frame(&v, &engine, 101, false) && p.seeking && !p.frame_current);
    CHECK(!win_player_seek_frame(&v, &engine, 101 + retry - 1, false) && engine.seeks == seeks);
    CHECK(!win_player_seek_frame(&v, &engine, 101 + retry, false) && landed_again(1));
    if (answers) {
      engine.sample = 2000000;  // decoded while the repeated seek is still busy
      engine.samples_until_idle = 1;
      CHECK(!win_player_seek_frame(&v, &engine, 400, false) && !engine.seeking && p.has_seek_sample());
      for (int i = 0; i < 60; ++i) CHECK(!win_player_seek_frame(&v, &engine, 2000, false));
      CHECK(engine.seeks == seeks + 1);  // a sample in hand is never asked for again
      p.land_seek(engine.target);  // its SEEKED
      CHECK(win_player_seek_frame(&v, &engine, 2001, true) && p.frame_current && v.pos == 200);
      CHECK(!p.seeking && !p.seek_deadline && engine.seeks == seeks + 1);
      p.visible = true;
      CHECK(sample(true) && v.sample_pts == 2000000);
    } else {
      p.seek_rebuilds = WinPlayer::kSeekRebuilds;  // isolate retry timing from deadline recovery
      // Every SEEKED lands an empty queue again: one retry more 500 ms after its landing. The next one would come
      // 1000 ms after the second landing, with 100 ms of the deadline left: less than any ask has ever needed, and
      // the deadline's Pause would follow its Play at once, so it is never made.
      engine.seeking = false;
      p.land_seek(engine.target);
      CHECK(!win_player_seek_frame(&v, &engine, 400, false) && engine.seeks == seeks + 1);
      CHECK(!win_player_seek_frame(&v, &engine, 400 + 2 * retry - 1, false) && engine.seeks == seeks + 1);
      CHECK(!win_player_seek_frame(&v, &engine, 400 + 2 * retry, false) && landed_again(2));
      engine.seeking = false;
      p.land_seek(engine.target);
      CHECK(!win_player_seek_frame(&v, &engine, 1000, false) && engine.seeks == seeks + 2);
      CHECK(!win_player_seek_frame(&v, &engine, 1000 + 4 * retry, false));
      CHECK(engine.seeks == seeks + 2 && engine.plays == plays + 2 && engine.pauses == pauses + 2 &&
            p.seek_retries == 2 && p.seek_drive_running && !engine.paused);
      for (int i = 0; i < 60; ++i) CHECK(!win_player_seek_frame(&v, &engine, 2099, false));
      CHECK(engine.seeks == seeks + 2 && engine.pauses == pauses + 2 && p.seek_retries == 2);
      CHECK(win_player_seek_frame(&v, &engine, 2100, false) && v.pos == 1500 && !p.frame_current);
    }
    p.seek_drive_running = false;
  }
  p.seek_rebuilds = 0;

  // A seek MF never finishes is asked again the same way, unacknowledged, keeping its preroll reference. Not while
  // bytes are awaited (the seek is then only slow): its wait starts again with the first tick that has them. Never
  // once a sample came.
  for (bool io_blocked : {false, true}) {
    hidden_seek();
    p.picture = WinPlayer::Picture::Normal;  // no SEEKED
    p.seek_drive_running = engine.seeking = true;
    engine.sample = 15000000;  // the old picture, drained
    count();
    CHECK(!win_player_seek_frame(&v, &engine, 101, false, false, io_blocked) && !p.frame_current);
    CHECK(!p.has_seek_sample() && engine.seeking && p.picture == WinPlayer::Picture::Preroll);
    CHECK(!win_player_seek_frame(&v, &engine, 101 + retry - 1, false, false, io_blocked) && engine.seeks == seeks);
    CHECK(!win_player_seek_frame(&v, &engine, 101 + retry, false, false, io_blocked));
    ULONGLONG asked = 101;
    if (io_blocked) {
      CHECK(engine.seeks == seeks && p.seek_retries == 0 && !p.seek_asked_ms);
      CHECK(p.seek_deadline == 101 + retry + 2000);
      asked = 101 + 2 * retry;  // bytes are there again
      CHECK(!win_player_seek_frame(&v, &engine, asked, false) && engine.seeks == seeks);
      CHECK(!win_player_seek_frame(&v, &engine, asked + 1, false) && engine.seeks == seeks);
      CHECK(!win_player_seek_frame(&v, &engine, asked + retry - 1, false) && engine.seeks == seeks);
      CHECK(!win_player_seek_frame(&v, &engine, asked + retry, false));
    }
    CHECK(restarted(1) && p.picture == WinPlayer::Picture::Preroll);
    CHECK(p.seek_deadline == (io_blocked ? 101 + retry + 2000 : 2100));
    engine.sample = 2000000;
    engine.samples_until_idle = 1;
    CHECK(!win_player_seek_frame(&v, &engine, asked + retry + 50, false) && !engine.seeking && p.has_seek_sample());
    CHECK(!win_player_seek_frame(&v, &engine, 2000, false) && engine.seeks == seeks + 1);
    p.land_seek(engine.target);
    CHECK(win_player_seek_frame(&v, &engine, 2001, true) && p.frame_current && v.pos == 200);
  }
  // CI ("scrub before landed play", 0.2 s -> 0.4 s with a scrub window decoding): the third ask, never answered,
  // went out some 220 ms before the 2 s deadline, whose Pause then came right after its Play. A retry is made only
  // with at least the first wait (kSeekRetryMs) left before the deadline; with exactly that much it still is. (The
  // engine rebuild for a seek still busy at the deadline is spent here, so the request settles as before: below.)
  p.seek_rebuilds = WinPlayer::kSeekRebuilds;
  for (ULONGLONG left : {retry - 1, retry}) {
    hidden_seek();
    p.picture = WinPlayer::Picture::Normal;  // no SEEKED
    p.seek_drive_running = engine.seeking = true;
    engine.sample = 15000000;
    count();
    ULONGLONG asked = 2100 - left - retry;
    CHECK(!win_player_seek_frame(&v, &engine, asked, false) && p.seek_asked_ms == asked);
    CHECK(!win_player_seek_frame(&v, &engine, asked + retry, false));
    if (left < retry) {
      CHECK(engine.seeks == seeks && engine.plays == plays && engine.pauses == pauses && p.notify->seek_id == ids);
      CHECK(p.seek_retries == 0 && p.seek_drive_running && !p.has_seek_sample());
    } else {
      CHECK(restarted(1) && p.picture == WinPlayer::Picture::Preroll && p.seek_deadline == 2100);
    }
    for (ULONGLONG now = asked + retry + 1; now < 2100; ++now) CHECK(!win_player_seek_frame(&v, &engine, now, false));
    CHECK(engine.seeks == seeks + (left < retry ? 0 : 1));
    CHECK(win_player_seek_frame(&v, &engine, 2100, false) && !p.seeking && !p.seek_deadline && !p.frame_current);
  }

  // With room in the budget the cap still holds: kSeekRetries asks, each wait twice the last, then none.
  hidden_seek();
  p.picture = WinPlayer::Picture::Normal;
  p.seek_drive_running = engine.seeking = true;
  engine.sample = 15000000;
  p.seek_deadline = 100000;
  count();
  ULONGLONG at = 101;
  for (int n = 1; n <= WinPlayer::kSeekRetries + 1; ++n) {
    CHECK(!win_player_seek_frame(&v, &engine, at, false) && p.seek_asked_ms == at);
    ULONGLONG wait = retry << (n - 1);
    CHECK(!win_player_seek_frame(&v, &engine, at + wait - 1, false) && engine.seeks == seeks + n - 1);
    CHECK(!win_player_seek_frame(&v, &engine, at + wait, false));
    if (n <= WinPlayer::kSeekRetries) CHECK(restarted(n) && p.seek_deadline == 100000);
    else CHECK(engine.seeks == seeks + WinPlayer::kSeekRetries && p.seek_retries == WinPlayer::kSeekRetries);
    at += wait + 1;
  }
  CHECK(win_player_seek_frame(&v, &engine, 100000, false) && !p.seeking && !p.seek_deadline);

  // CI ("scrub before landed play", 13 s more after its deadline): the deadline's Pause leaves an engine MF never
  // finished the ask on seeking for good. Still busy then, every retry spent, it is built again at the target by a
  // queued call (never inside the tick) and only paused meanwhile; at most kSeekRebuilds times until a paused seek
  // lands with its picture.
  auto queued_rebuild = [&]() -> bool {  // take this player's queued rebuild out (nothing here runs it)
    bool found = false;
    EnterCriticalSection(&g_call_mu);
    for (auto it = g_calls.begin(); it != g_calls.end(); ++it) {
      auto *r = (WinVideoRetry *)it->arg;
      if (it->fn != win_player_retry_ui || r->vid != v.vid || r->gen != p.gen) continue;
      delete r;
      g_calls.erase(it);
      found = true;
      break;
    }
    LeaveCriticalSection(&g_call_mu);
    return found;
  };
  auto calls = [&] {
    EnterCriticalSection(&g_call_mu);
    size_t n = g_calls.size();
    LeaveCriticalSection(&g_call_mu);
    return n;
  };
  auto wedge = [&] {
    hidden_seek();
    p.picture = WinPlayer::Picture::Normal;  // no SEEKED
    p.seek_drive_running = engine.seeking = true;
    engine.sample = 15000000;
    for (ULONGLONG now = 101; now < 2100; now += 7) CHECK(!win_player_seek_frame(&v, &engine, now, false));
    CHECK(engine.seeking && p.seeking && !p.has_seek_sample() && p.seek_retries > 0);
  };
  p.seek_rebuilds = 0;
  size_t queued = calls();
  wedge();
  pauses = engine.pauses;
  CHECK(!win_player_seek_frame(&v, &engine, 2100, false));
  CHECK(p.recovering && p.seek_rebuilds == 1 && engine.paused && engine.pauses == pauses + 1);
  CHECK(p.has_pending_seek && p.pending_seek_ms == 200 && !p.pending_seek_near && v.pos == 200);
  CHECK(!p.seeking && !p.seek_deadline && p.picture == WinPlayer::Picture::Normal);
  CHECK(calls() == queued + 1 && queued_rebuild() && calls() == queued);
  CHECK(!win_player_seek_frame(&v, &engine, 2200, false) && calls() == queued);  // nothing more while it rebuilds
  // The new engine's ask is lost too: spent, the request settles as before, the old picture kept.
  p.recovering = p.has_pending_seek = false;
  wedge();
  CHECK(win_player_seek_frame(&v, &engine, 2100, false) && !p.recovering && !p.has_pending_seek);
  CHECK(calls() == queued && p.seek_rebuilds == 1 && v.pos == 1500 && !p.frame_current);
  // Not for a seek with a picture in hand, nor without the paused drive: those are slow, not wedged.
  p.seek_rebuilds = 0;
  wedge();
  p.seek_drive = false;
  CHECK(win_player_seek_frame(&v, &engine, 2100, false) && !p.recovering && calls() == queued);
  p.seek_drive = true;
  // A paused seek landing with its picture gives the rebuild back.
  p.seek_rebuilds = WinPlayer::kSeekRebuilds;
  hidden_seek();
  engine.seeking = false;
  engine.sample = 2000000;
  CHECK(win_player_seek_frame(&v, &engine, 200, true) && p.frame_current && p.seek_rebuilds == 0);

  // Hidden 1.5 s -> 0.2 s: each ask gets SEEKED immediately, but every video tick returns S_FALSE.
  auto wedge_empty = [&] {
    hidden_seek();
    p.seek_drive_running = true;
    count();
    for (ULONGLONG now = 101; now < 2100; now += 7) {
      CHECK(engine.sample < 0 && !engine.seeking && p.picture == WinPlayer::Picture::Landed);
      CHECK(!win_player_seek_frame(&v, &engine, now, false));
      if (engine.seeking) {
        CHECK(landed_again(p.seek_retries));
        engine.seeking = false;
        p.land_seek(engine.target);
      }
    }
    CHECK(restarted(2) && !p.has_seek_sample() && engine.video && !engine.seeking);
  };
  wedge_empty();
  pauses = engine.pauses;
  CHECK(!win_player_seek_frame(&v, &engine, 2100, false));
  CHECK(p.recovering && p.seek_rebuilds == 1 && engine.paused && engine.pauses == pauses + 1);
  CHECK(p.has_pending_seek && p.pending_seek_ms == 200 && !p.pending_seek_near && v.pos == 200);
  CHECK(calls() == queued + 1 && queued_rebuild() && calls() == queued);
  p.recovering = p.has_pending_seek = false;
  wedge_empty();
  CHECK(win_player_seek_frame(&v, &engine, 2100, false) && !p.recovering && !p.has_pending_seek);
  CHECK(calls() == queued && p.seek_rebuilds == WinPlayer::kSeekRebuilds && v.pos == 1500 && !p.frame_current);

  // An empty queue alone cannot justify rebuilding without a paused drive, video or a prior retry.
  p.seek_rebuilds = 0;
  auto settles_empty = [&] {
    CHECK(win_player_seek_frame(&v, &engine, 2100, false) && !p.seeking && !p.frame_current);
    CHECK(!p.recovering && !p.has_pending_seek && !p.seek_rebuilds && calls() == queued);
  };
  wedge_empty();
  p.seek_drive = false;
  settles_empty();
  p.seek_drive = true;
  wedge_empty();
  engine.video = false;
  settles_empty();
  engine.video = true;
  hidden_seek();
  CHECK(!p.seek_retries);
  settles_empty();

  p.seek_drive_running = false;
  engine.seeking = false;
  p.notify.Reset();

  // The decoder worked even if all six samples were preroll. Neither
  // the seventh zero nor a burst of empty callbacks is a new picture.
  for (bool ack : {false, true}) {
    WinPlayer w;
    v.player = &w;
    w.video = w.all_bytes = w.seek_drive = true;
    w.accept_seek(0.2, true);
    w.seek_deadline = 2100;
    CHECK(win_player_state(&v) == 2);
    engine.seeking = true;
    engine.samples_until_idle = 6;
    for (int i = 0; i < 6; ++i) {
      engine.sample = 0;
      CHECK(!win_player_seek_frame(&v, &engine, 100, false));
    }
    CHECK(win_player_state(&v) == 1 && !w.frame_current && !w.presented);
    if (ack) w.land_seek(0.2);
    engine.sample = 0;
    CHECK(!win_player_seek_frame(&v, &engine, 101, false) && !w.frame_current);
    for (int i = 0; i < 60; ++i) CHECK(!win_player_seek_frame(&v, &engine, 2099, false));
    engine.sample = 2000000;
    CHECK(win_player_seek_frame(&v, &engine, 2100, false));
    CHECK(!w.seeking && !w.seek_deadline && !w.presented && !v.failed);
    CHECK(w.frame_current == ack && v.pos == (ack ? 200 : 0));
  }
  v.player = &p;
}

// The order of a paused seek, as calls on the engine. A paused video is driven
// (muted, zero rate, playing) before its new time; an ended one is only played after.
static void check_seek_order() {
  struct Engine {
    std::string calls;
    bool ended = false, stays_ended = false, paused = true, refuses_zero = false;
    BOOL muted = FALSE;
    double rate = 1, def = 1;
    HRESULT mute_hr = S_OK, play_hr = S_OK, pause_hr = S_OK, seek_hr = S_OK;
    int pause_failures = 0;
    int restarts = 0;
    HRESULT SetMuted(BOOL m) {
      calls += m ? "mute " : "unmute ";
      if (m && FAILED(mute_hr)) return mute_hr;
      muted = m;
      return S_OK;
    }
    HRESULT SetDefaultPlaybackRate(double r) {
      if (r == 0 && refuses_zero) return E_INVALIDARG;
      def = r;
      return S_OK;
    }
    HRESULT SetPlaybackRate(double r) {
      calls += r == 0 ? "zero " : "rate ";
      if (r == 0 && refuses_zero) return E_INVALIDARG;
      rate = r;
      return S_OK;
    }
    double GetPlaybackRate() { return rate; }
    double GetDefaultPlaybackRate() { return def; }
    HRESULT Play() {
      calls += "play ";
      if (FAILED(play_hr)) return play_hr;
      if (ended) ++restarts;  // playing at the end starts over from zero
      paused = false;
      return S_OK;
    }
    HRESULT Pause() {
      calls += "pause ";
      if (pause_failures > 0) {
        --pause_failures;
        return E_FAIL;
      }
      if (FAILED(pause_hr)) return pause_hr;
      paused = true;
      return S_OK;
    }
    BOOL IsPaused() { return paused; }
    BOOL IsSeeking() { return FALSE; }
    BOOL IsEnded() { return ended; }
    HRESULT Seek() {
      calls += "seek ";
      if (SUCCEEDED(seek_hr) && !stays_ended) ended = false;
      return seek_hr;
    }
  };
  struct Run {
    WinPlayer p;
    Engine e;
    WinSeekOrder out;
    void seek(bool drive) {
      out = win_player_ordered_seek(&p, &e, drive, [&] { return e.Seek(); });
    }
  };

  // (a) Drive a paused video before its new time.
  {
    Run r;
    r.seek(true);
    CHECK(r.e.calls == "mute zero play seek ");
    CHECK(SUCCEEDED(r.out.drive) && SUCCEEDED(r.out.seek) && r.out.seeked);
    CHECK(r.p.seek_drive && r.p.seek_drive_running && r.p.seek_deadline > 0 && r.e.muted && r.e.rate == 0 &&
          r.e.def == 0 && !r.e.paused);
  }
  // A source without zero rate stays paused through its seek, as before.
  {
    Run r;
    r.e.refuses_zero = true;
    r.seek(true);
    CHECK(r.e.calls == "mute zero pause seek " && SUCCEEDED(r.out.drive) && r.out.seeked && r.p.seek_drive &&
          r.p.seek_drive_running && r.e.paused);
  }
  // (b) Never play an ended engine before its new time.
  for (bool refuses_zero : {false, true}) {
    Run r;
    r.e.ended = true;
    r.e.refuses_zero = refuses_zero;
    r.seek(true);
    CHECK(r.e.calls == (refuses_zero ? "mute zero seek zero pause " : "mute zero seek zero play "));
    CHECK(SUCCEEDED(r.out.drive) && r.out.seeked && r.p.seek_drive && r.p.seek_drive_running && r.e.muted &&
          r.e.restarts == 0);
    CHECK(r.e.paused == refuses_zero);
  }
  // When IsEnded() clears asynchronously at SEEKED, win_player_drive_on finishes the zero-rate Play() without re-muting.
  {
    Run r;
    r.e.ended = r.e.stays_ended = true;
    r.seek(true);
    CHECK(SUCCEEDED(r.out.drive) && r.out.seeked && r.p.seek_drive && !r.p.seek_drive_running &&
          r.e.calls == "mute zero seek " && r.e.paused && r.e.restarts == 0);
    r.e.ended = false;
    r.e.calls.clear();
    CHECK(SUCCEEDED(win_player_drive_on(&r.p, &r.e)));
    CHECK(r.p.seek_drive && r.p.seek_drive_running && r.e.calls == "zero play " && !r.e.paused && r.e.restarts == 0);
  }
  // An ended unpaused source that refuses zero rate pauses before Seek(), and restores cleanly if Pause() fails.
  {
    Run r;
    r.e.ended = true;
    r.e.paused = false;
    r.e.refuses_zero = true;
    r.seek(true);
    CHECK(r.e.calls == "mute zero pause seek zero pause " && SUCCEEDED(r.out.drive) && r.out.seeked &&
          r.p.seek_drive && r.p.seek_drive_running && r.e.paused && r.e.restarts == 0);
  }
  {
    Run r;
    r.e.ended = true;
    r.e.paused = false;
    r.e.refuses_zero = true;
    r.e.pause_failures = 1;
    r.seek(true);
    CHECK(FAILED(r.out.drive) && !r.out.seeked && !r.p.seek_drive && !r.p.seek_drive_running && !r.e.muted &&
          r.e.paused);
  }
  // (c) A drive that does not start leaves the time alone.
  for (int fault = 0; fault < 3; ++fault) {
    Run r;
    r.e.ended = fault == 2;
    if (fault == 1) r.e.play_hr = E_FAIL;
    else r.e.mute_hr = E_FAIL;
    r.p.rate = 0.5;
    r.seek(true);
    CHECK(r.e.calls == (fault == 1 ? "mute zero play " : "mute "));
    CHECK(FAILED(r.out.drive) && !r.out.seeked && r.p.seek_drive && !r.p.seek_drive_running);
    // The failure is the caller's: win_player_fail restores the engine.
    r.e.calls.clear();
    CHECK(SUCCEEDED(win_player_restore_on(&r.p, &r.e)));
    CHECK(r.e.calls == "pause rate unmute " && !r.p.seek_drive && !r.p.seek_drive_running && !r.e.muted &&
          r.e.rate == 0.5 && r.e.def == 0.5);
  }
  // (d) A refused time puts back the mute and rate at once.
  for (bool ended : {false, true}) {
    Run r;
    r.e.ended = ended;
    r.e.seek_hr = E_FAIL;
    r.p.rate = 0.5;
    r.seek(true);
    CHECK(r.e.calls == (ended ? "mute zero seek pause rate unmute " : "mute zero play seek pause rate unmute "));
    CHECK(SUCCEEDED(r.out.drive) && FAILED(r.out.seek) && !r.out.seeked);
    CHECK(!r.p.seek_drive && !r.p.seek_drive_running && !r.p.seek_deadline && !r.e.muted && r.e.paused);
    CHECK(r.e.rate == 0.5 && r.e.def == 0.5 && r.e.restarts == 0);
  }
  // When both Seek() and restore fail, surface the restore failure through out.drive.
  {
    Run r;
    r.e.seek_hr = E_FAIL;
    r.e.pause_hr = E_FAIL;
    r.seek(true);
    CHECK(FAILED(r.out.seek) && FAILED(r.out.drive) && !r.out.seeked && !r.p.seek_drive && !r.p.seek_drive_running);
  }
  // Without a drive, a refused Seek() leaves mute, rate and pause untouched.
  {
    Run r;
    r.e.seek_hr = E_FAIL;
    r.seek(false);
    CHECK(FAILED(r.out.seek) && SUCCEEDED(r.out.drive) && !r.out.seeked && r.e.calls == "seek " &&
          !r.p.seek_drive && !r.p.seek_drive_running && !r.e.muted && r.e.rate == 1 && r.e.def == 1 && r.e.paused);
  }
  // (e) Paused audio, a playing engine and a running drive go straight to the time.
  for (int c = 0; c < 3; ++c) {
    Run r;
    r.p.want_play = c == 1;
    r.p.seek_drive = r.p.seek_drive_running = c == 2;
    r.seek(c != 0);
    CHECK(r.e.calls == "seek " && r.out.seeked && r.p.seek_drive == (c == 2) &&
          r.p.seek_drive_running == (c == 2) && !r.e.muted && r.e.rate == 1);
  }
}

static void check_delivery_timing() {
  WinPlayer p;
  p.use_dxgi = p.visible = p.video = p.want_play = true;
  auto show = [&](int ms) {
    p.frame_current = true;
    p.sample_pts = ms * 10000LL;
    p.did_present();
  };
  auto stalled = [&](int ms) { return p.video_stalled(ms); };
  CHECK(!stalled(0) && !stalled(500) && !stalled(1500));  // unknown
  p.timing = {0, 0, 0};
  CHECK(!stalled(0) && !stalled(500) && !stalled(1500));  // still
  p.timing = {0, 1900, 100};
  CHECK(!stalled(0) && !stalled(250) && !stalled(999) && stalled(1000));  // no first frame
  show(300);
  CHECK(!stalled(500) && !stalled(750) && !stalled(1250));
  show(300);  // forced redraw does not advance presentation time
  CHECK(stalled(1500));
  show(0);
  CHECK(!stalled(0) && !stalled(1500) && !stalled(1500));  // only two distinct clocks
  show(100);
  CHECK(!stalled(100) && !stalled(500));
  show(1100);  // the tick at the deadline caught up
  CHECK(!stalled(1100) && !stalled(1500) && !stalled(1900));
  for (int ms = 0; ms <= 1800; ms += 300) {
    show(ms);
    CHECK(!stalled(ms) && !stalled(ms + 50));  // ordinary S_FALSE between samples
  }
  p.timing = {0, 8100, 8000};
  show(0);
  CHECK(!stalled(0) && !stalled(2000) && !stalled(7800));
  p.timing = {0, 200, 100};
  show(200);
  CHECK(!stalled(200) && !stalled(700) && !stalled(1500));  // audio tail
  p.timing = {0, 4000, 200};
  show(0);
  CHECK(!stalled(0) && !stalled(500) && !stalled(1599) && stalled(1600));
  for (bool *flag : {&p.seeking, &p.has_pending_seek, &p.scrubbing, &p.device_removed, &p.layer_waiting,
                     &p.layer_failed, &p.software_only, &p.recovering, &p.visible, &p.presented, &p.want_play,
                     &p.video, &p.use_dxgi}) {
    CHECK(!stalled(0) && !stalled(500));
    *flag = !*flag;  // including a decoded but occluded sample
    CHECK(!stalled(1700) && !stalled(2100) && !stalled(3400));
    *flag = !*flag;
    CHECK(!stalled(3500));
  }

  // Ten frames per second, except for a three-second hold on frame ten.
  std::vector<double> ms;
  for (int i = 0; i < 60; ++i) ms.push_back(i * 100 + (i < 10 ? 0 : 2900));
  p.timing = WinFrameTiming::from_sorted(ms);
  CHECK(p.timing.max_gap_ms == 3000 && p.timing.pts_ms == ms);
  p.accept_seek(0, false);
  CHECK(!stalled(0) && !stalled(500) && !stalled(999) && stalled(1000));  // missing first frame
  show(900);
  for (int t = 900; t < 3900; t += 250) CHECK(!stalled(t));
  CHECK(!stalled(3900) && !stalled(4899) && stalled(4900));  // exclude the hold itself
  show(4100);
  CHECK(!stalled(4100) && !stalled(4350) && !stalled(4600) && !stalled(5100) && !stalled(5199) && stalled(5200));
  show(4200);
  CHECK(!stalled(4100) && !stalled(4600) && !stalled(5100) && stalled(5300));  // picture ahead of clock
  for (double t : ms) {
    show((int)t);
    CHECK(!stalled((int)t));
  }
  CHECK(!stalled(9000) && !stalled(9500) && !stalled(10500));  // audio tail

  // Five fps with a hold. Observe for a full second even if a frame was
  // already overdue when observation began.
  ms.clear();
  for (int i = 0; i < 30; ++i) ms.push_back(i * 200 + (i < 10 ? 0 : 2800));
  p.timing = WinFrameTiming::from_sorted(std::move(ms));
  show(4800);
  CHECK(!stalled(4800) && !stalled(5200) && !stalled(5999) && stalled(6000));
  show(5000);
  CHECK(!stalled(6300) && !stalled(6800) && !stalled(7299) && stalled(7300));

  // Notifications miss the exact end of a run. The missing frame at 4100
  // remains overdue during the next hold.
  p.timing = WinFrameTiming::from_sorted({0, 1000, 4000, 4100, 4200, 4300, 4400, 4500, 4600, 4700,
                                         4800, 4900, 5000, 8000});
  show(4000);
  for (int t = 4050; t <= 5050; t += 250) CHECK(!stalled(t));
  CHECK(stalled(5300));
  p.timing = WinFrameTiming::from_sorted({5500, 5600, 5700, 5800, 5900, 6000, 9000, 9100, 9200, 9300, 9400});
  show(5500);
  CHECK(!stalled(5500) && !stalled(6000) && !stalled(6599) && stalled(6600));
  p.sample_pts = 59992500;  // MF reports the 6000 ms frame slightly early
  p.did_present();
  CHECK(!stalled(6000) && !stalled(7000) && !stalled(8999) && !stalled(9000));
  show(9000);
  CHECK(!stalled(9000) && !stalled(9150) && !stalled(9400) && !stalled(10500));

  CHECK(WinFrameTiming::from_sorted({0, 100, 225, 325}).pts_ms.empty());
  CHECK(WinFrameTiming::from_sorted({0, 200, 400.00001, 600}).pts_ms.empty());
  p.timing = WinFrameTiming::from_sorted({0, 250, 500, 750, 1000, 1250, 1500, 1750, 2000});
  CHECK(p.timing.pts_ms.empty());
  show(0);
  CHECK(!stalled(0) && !stalled(500) && !stalled(1999) && stalled(2000));
}

static void check_playback(View *v, const std::vector<uint8_t> &mp4) {
  WinPlayer *p = v->player;
  if (!await_player(v, mp4, "hidden first sample", [&] { return p->frame_ready; })) return;
  REQUIRE(win_player_state(v) == 1 && !v->drawn && !p->chain && !win_player_pacer_thread);
  grabs.clear();
  win_player_control(v, 22, 64);
  REQUIRE(v->still_state == -1 && v->still.empty() && grabs.size() == 1 && grabs.front() == std::make_pair(v->vid, -1));
  grabs.clear();
  win_player_placed(v, 64, 48);
  ComPtr<ID3D11Device> saved = g_dev;
  g_dev.Reset();
  win_player_set_visible(v, true);
  g_dev = saved;
  REQUIRE(!v->drawn && !p->chain);
  win_player_set_visible(v, false);
  int commits = g_commits;
  win_player_set_visible(v, true);
  if (!await_player(v, mp4, "first present", [&] { return v->drawn != 0; })) return;
  REQUIRE(p->chain && !p->use_dxgi && g_commits > commits && v->said_drawn && red_at(v, 32, 24) > 200);
  UINT presented = 0;
  REQUIRE(p->chain && SUCCEEDED(p->chain->GetLastPresentCount(&presented)) && presented > 0);
  win_player_control(v, 22, 64);
  REQUIRE(v->still_state == 2 && grabs.size() == 1 && grabs.front() == std::make_pair(v->vid, 1));
  REQUIRE(v->still.size() > 2 && v->still[0] == 0xff && v->still[1] == 0xd8);
  int gw = 0, gh = 0;
  uint8_t r = 0, g = 0, b = 0;
  REQUIRE(decode_center_rgb(v->still, gw, gh, r, g, b) && gw == 64 && gh == 48 && r > 200 && g < 60 && b < 60);
  grabs.clear();
  win_player_device_lost(v);
  REQUIRE(!v->drawn && !v->said_drawn && !p->chain && win_player_state(v) == 1);
  win_player_device_restored(v);
  REQUIRE(v->drawn && v->said_drawn && p->chain && red_at(v, 32, 24) > 200);

  win_player_control(v, 1, 0);
  REQUIRE(win_player_pacer_thread != NULL);
  p->video = false;
  REQUIRE(!win_player_needs_tick(v));
  p->video = true;
  win_player_set_visible(v, false);
  REQUIRE(!win_player_pacer_thread);
  win_player_set_visible(v, true);
  REQUIRE(win_player_pacer_thread != NULL);
  v->buffering = 1;
  v->buf_since = 1;
  win_player_control(v, 2, 0);
  REQUIRE(!v->playing && !v->buffering && !v->buf_since && !win_player_pacer_thread);
  event_ui(v, MF_MEDIA_ENGINE_EVENT_PLAYING);
  event_ui(v, MF_MEDIA_ENGINE_EVENT_WAITING);
  REQUIRE(!v->playing && !v->buffering && !p->want_play && !win_player_pacer_thread);

  // Simulate loss of the endpoint during playback, with a seek pending. The old engine's queued
  // messages must not finish the new engine or prevent it from resuming at the requested time.
  win_player_control(v, 4, 0.5);
  win_player_control(v, 10, 0.25);
  win_player_control(v, 1, 0);
  ULONGLONG before_seek = GetTickCount64();
  win_player_control(v, 3, 400);
  int gen = p->gen;
  ComPtr<IMFMediaEngineEx> old = p->engine_ex;
  v->sample_pts = v->first_present_pts = -1;
  // MF may finish the seek at once (no SEEKED), and the old engine then plays on from it until it fails: the new one
  // resumes where the old one stood then, never before it nor past what it could play since. The seek is exact
  // (SetCurrentTime: the clock reads 0.4 at once, as the paused 0.3 seek below reads 0.3), so the clock stood at
  // 400 ms or after it by what the elapsed time allows. The player holds the old clock to the clip's length, which
  // MF's clock may pass a little at the end: the resume bounds are held to it too. A seek still running has no
  // position yet: the new engine goes to its target. The tick count moves in ~15.6 ms steps: each span counts one more.
  bool seek_running = p->seeking;
  ULONGLONG stood_at = GetTickCount64();
  double stood_ms = p->engine->GetCurrentTime() * 1000.0;
  double stood_rate = p->engine->GetPlaybackRate();
  ULONGLONG read_at = GetTickCount64();
  event_ui(v, MF_MEDIA_ENGINE_EVENT_ERROR, (DWORD)MF_E_NO_AUDIO_PLAYBACK_DEVICE);
  ULONGLONG failed_at = GetTickCount64();
  double dur_ms = v->dur;
  double stood_hi = 400.0 + stood_rate * (double)(read_at - before_seek + 16) + 1.0;
  double resume_lo = (std::min)(stood_ms, dur_ms);
  double resume_hi = (std::min)(dur_ms, stood_ms + stood_rate * (double)(failed_at - stood_at + 16) + 1.0);
  vlog("muted resume from %s seek: stood %.3f ms (399..%.3f) at rate %.2f, resumes at %.3f ms (%.3f..%.3f)",
       seek_running ? "a running" : "a finished", stood_ms, stood_hi, stood_rate, p->pending_seek_ms, resume_lo,
       resume_hi);
  REQUIRE(p->gen != gen && p->muted_headless && p->want_play && !p->seeking && !v->ready);
  REQUIRE(p->has_pending_seek && !win_player_pacer_thread);
  if (seek_running) REQUIRE(p->pending_seek_ms == 400);
  else REQUIRE(dur_ms > 400 && stood_rate > 0 && stood_rate <= 1 && isfinite(stood_ms) && stood_ms >= 399.0 &&
               stood_ms <= stood_hi && p->pending_seek_ms >= resume_lo && p->pending_seek_ms <= resume_hi);
  win_player_on_mf_event_ui(new WinMfEventMsg{v->vid, gen, MF_MEDIA_ENGINE_EVENT_ERROR, 0, 0, 0});
  if (!await_player(v, mp4, "muted resume", [&] {
        return v->ready && v->drawn && !p->seeking && !p->has_pending_seek && !p->engine->IsSeeking() &&
               (v->playing || v->ended);
      })) return;
  vlog("muted resume first presented pts=%lld", (long long)v->first_present_pts);
  REQUIRE(v->first_present_pts >= 3500000);  // never reveal the old frame at zero during the seek
  REQUIRE(p->engine->GetCurrentTime() >= 0.35 && red_at(v, 32, 24) > 200);
  REQUIRE(v->pos >= 350 && v->pos <= v->dur && v->tells == 1 && p->engine->GetMuted());
  REQUIRE(p->engine->GetVolume() == 0.25 && p->engine->GetPlaybackRate() == 0.5);

  // Reject one approximate seek on an old IMFMediaEngineEx after shutdown, keeping the active engine live.
  // The next exact drag target must go through without a SEEKED from the rejected one.
  win_player_control(v, 2, 0);
  double paused_ms = p->engine->GetCurrentTime() * 1000.0;
  REQUIRE(isfinite(paused_ms) && paused_ms >= 0 && v->dur > 900);
  double before = (std::min)(paused_ms, v->dur);
  double rejected = before < 500 ? 900 : 100;
  win_player_control(v, 9, 1);
  p->engine_ex.Swap(old);
  win_player_control(v, 11, rejected);
  p->engine_ex.Swap(old);
  REQUIRE(!p->seeking && !p->has_pending_seek && v->pos >= 0 && v->pos <= v->dur && v->pos < 1100);
  REQUIRE(fabs(v->pos - before) < 100);
  REQUIRE(!p->seek_drive && p->engine->IsPaused() && p->engine->GetPlaybackRate() == 0.5);
  win_player_control(v, 3, 300);
  win_player_control(v, 9, 0);
  trace_player(v, "paused seek after rejection");
  if (!await_player(v, mp4, "seek after rejection", [&] {
        return !p->seeking && !p->has_pending_seek && !p->engine->IsSeeking();
      })) return;
  REQUIRE(fabs(p->engine->GetCurrentTime() - 0.3) < 0.1 && red_at(v, 32, 24) > 200);
  REQUIRE(fabs(v->pos - 300) < 100 && !v->playing);
  REQUIRE(!p->seek_drive && p->engine->IsPaused() && p->engine->GetMuted() && p->engine->GetVolume() == 0.25);
  REQUIRE(p->engine->GetDefaultPlaybackRate() == 0.5 && p->engine->GetPlaybackRate() == 0.5);
  win_player_control(v, 4, 1);
  win_player_set_visible(v, false);  // the original play-to-end case runs without any frame timer

  // Play to end (op 1)
  win_player_control(v, 1, 0.0);
  ULONGLONG t0 = GetTickCount64();
  while (!v->ended && !v->failed) {
    bool last = GetTickCount64() - t0 >= 15000;
    pump_ui(v, &mp4, (double)mp4.size(), 512);  // the last one takes what came during the last sleep
    if (last) break;
    ui_sleep(10);
  }
  trace_player(v, "play to end");
  REQUIRE(v->ended == 1 && !v->failed);

  REQUIRE(!win_player_pacer_thread);
  if (v->ended) {
    win_player_control(v, 1, 0);
    event_ui(v, MF_MEDIA_ENGINE_EVENT_ENDED);
    event_ui(v, MF_MEDIA_ENGINE_EVENT_PAUSE);
    REQUIRE(v->player->want_play && !v->ended);
    if (!await_player(v, mp4, "replay to end", [&] { return v->ended != 0; })) return;
    REQUIRE(!v->playing && !win_player_pacer_thread);
  }

  // Grab frame at 500 ms (op 21) and verify decoded PNG is 64x48 red
  grabs.clear();
  win_player_control(v, 21, 500.0);
  t0 = GetTickCount64();
  while (v->still_state == 1 && GetTickCount64() - t0 < 15000) {
    pump_ui(v, &mp4, (double)mp4.size(), 512);
    Sleep(5);
  }
  REQUIRE(v->still_state == 2 && v->still.size() > 8);
  REQUIRE(v->still[1] == 'P' && v->still[2] == 'N' && v->still[3] == 'G');
  REQUIRE(decode_center_rgb(v->still, gw, gh, r, g, b));
  REQUIRE(gw == 64 && gh == 48);
  REQUIRE(r > 200 && g < 60 && b < 60);
}

static void check_scrub(View *v, const std::vector<uint8_t> &bytes) {
  WinPlayer *p = v->player;
  win_player_placed(v, 64, 36);
  win_player_set_visible(v, true);
  if (!await_player(v, bytes, "seek queued while loading", [&] {
        return v->drawn && !p->seeking && !p->has_pending_seek && !p->engine->IsSeeking();
      })) return;
  REQUIRE(fabs(p->engine->GetCurrentTime() - 0.1) < 0.1);
  REQUIRE(red_at(v, 60, 12) > 185);
  REQUIRE(!p->seek_drive && p->engine->IsPaused() && !v->playing && !v->buffering && !win_player_pacer_thread);
  int commits = g_commits;
  win_player_control(v, 2, 0);
  win_player_control(v, 9, 1);
  win_player_control(v, 3, 200);
  bool seeking = p->seeking;
  win_player_on_mf_event_ui(new WinMfEventMsg{v->vid, p->gen, MF_MEDIA_ENGINE_EVENT_SEEKED, 0, 0,
                                              p->notify->seek_id - 1});
  REQUIRE(p->seeking == seeking);
  win_player_control(v, 3, 700);
  win_player_control(v, 3, 1500);
  win_player_control(v, 9, 0);
  // Before dispatching completion, another Pause must leave the one-frame decode running.
  win_player_control(v, 2, 0);
  win_player_control(v, 4, 0.5);
  trace_player(v, "pending scrub release");
  REQUIRE(!p->want_play && !v->playing && !v->buffering && !!win_player_pacer_thread == !!p->seek_deadline);
  REQUIRE(!p->seeking || (p->seek_drive && p->engine->GetMuted() &&
          p->engine->GetPlaybackRate() == 0 && p->engine->GetDefaultPlaybackRate() == 0));
  if (!await_player(v, bytes, "scrub to 1.5s", [&] {
        return !p->seeking && !p->has_pending_seek && !p->engine->IsSeeking();
      })) return;
  REQUIRE(fabs(p->engine->GetCurrentTime() - 1.5) < 0.1);
  int red = red_at(v, 60, 12);
  REQUIRE(red >= 0 && red < 150 && fabs(v->pos - 1500) < 100 && g_commits > commits);
  REQUIRE(!v->buffering && !v->playing && !win_player_pacer_thread);
  REQUIRE(!p->seek_drive && p->engine->IsPaused() && !!p->engine->GetMuted() == p->muted_headless);
  REQUIRE(p->engine->GetDefaultPlaybackRate() == 0.5 && p->engine->GetPlaybackRate() == 0.5);
  win_player_control(v, 4, 1);
  win_player_set_visible(v, false);
  commits = g_commits;
  win_player_control(v, 3, 200);
  if (!await_player(v, bytes, "hidden seek to 0.2s", [&] {
        return !p->seeking && !p->has_pending_seek && !p->engine->IsSeeking();
      })) return;
  REQUIRE(fabs(p->engine->GetCurrentTime() - 0.2) < 0.1);
  REQUIRE(!p->seek_drive && p->engine->IsPaused() && p->engine->GetPlaybackRate() == 1);
  REQUIRE(g_commits == commits);
  win_player_set_visible(v, true);
  REQUIRE(red_at(v, 60, 12) > 185 && g_commits > commits && !win_player_pacer_thread);

  // Back and forth while paused, shown or not, at either rate: every seek must decode its own frame.
  for (int i = 0; i < 20; ++i) {
    int target = i % 2 ? 200 : 1500;
    double rate = i % 3 == 1 ? 0.5 : 1.0;
    bool shown = i % 4 < 2;
    win_player_control(v, 4, rate);
    win_player_set_visible(v, shown);
    win_player_control(v, 3, target);
    char stage[48];
    snprintf(stage, sizeof stage, "paused round trip %d to %d ms", i, target);
    if (!await_player(v, bytes, stage, [&] {
          return !p->seeking && !p->has_pending_seek && !p->engine->IsSeeking();
        })) return;
    REQUIRE(fabs(p->engine->GetCurrentTime() - target / 1000.0) < 0.1);
    REQUIRE(!p->seek_drive && p->engine->IsPaused() && !v->playing && !v->buffering);
    REQUIRE(p->engine->GetPlaybackRate() == rate && p->engine->GetDefaultPlaybackRate() == rate);
    REQUIRE(!!p->engine->GetMuted() == p->muted_headless);
    if (!shown) win_player_set_visible(v, true);
    red = red_at(v, 60, 12);
    REQUIRE(target == 1500 ? red >= 0 && red < 150 : red > 185);
    REQUIRE(!win_player_pacer_thread);
  }
  win_player_control(v, 4, 1);

  // Natural play-to-end followed by a paused backward seek must decode the target frame.
  win_player_set_visible(v, true);
  win_player_control(v, 3, 1700);
  if (!await_player(v, bytes, "seek to 1.7s before end", [&] {
        return !p->seeking && !p->has_pending_seek && !p->engine->IsSeeking();
      })) return;
  red = red_at(v, 60, 12);
  REQUIRE(red >= 0 && red < 150);
  win_player_control(v, 1, 0);
  if (!await_player(v, bytes, "play to end before paused seek", [&] {
        return v->ended == 1 && !v->playing && !win_player_pacer_thread;
      })) return;
  REQUIRE(!p->want_play);
  win_player_control(v, 3, 200);
  if (!await_player(v, bytes, "paused seek after end", [&] {
        return !p->seeking && !p->has_pending_seek && !p->engine->IsSeeking();
      })) return;
  REQUIRE(fabs(p->engine->GetCurrentTime() - 0.2) < 0.1);
  REQUIRE(fabs(v->pos - 200) < 100);
  REQUIRE(!v->ended && !v->playing && !v->buffering);
  REQUIRE(!p->seek_drive && !p->seek_drive_running && p->engine->IsPaused());
  REQUIRE(p->engine->GetPlaybackRate() == 1 && p->engine->GetDefaultPlaybackRate() == 1 &&
          !!p->engine->GetMuted() == p->muted_headless);
  REQUIRE(red_at(v, 60, 12) > 185);
  REQUIRE(!win_player_pacer_thread);

  win_player_control(v, 1, 0);
  REQUIRE(win_player_pacer_thread != NULL);
  event_ui(v, MF_MEDIA_ENGINE_EVENT_ERROR, (DWORD)E_FAIL);
  event_ui(v, MF_MEDIA_ENGINE_EVENT_PLAY);
  REQUIRE(v->failed && !v->playing && !v->buffering && !p->want_play && !win_player_pacer_thread);
}

static void check_scrub_cache() {
  // 1. WinScrubFrames::find_frame & total_bytes
  WinScrubFrames empty_f;
  CHECK(empty_f.find_frame(0.0) == -1);
  CHECK(empty_f.total_bytes() == 0);

  WinScrubFrames f;
  f.width = 4;
  f.height = 2;
  f.from_ms = 100.0;
  f.to_ms = 400.0;
  f.times = {100.0, 200.0, 300.0};
  f.frames.assign(3, std::vector<uint8_t>(32, 0x7F));
  CHECK(f.total_bytes() == 96);
  CHECK(f.find_frame(99.4) == -1);
  CHECK(f.find_frame(99.6) == 0);
  CHECK(f.find_frame(100.0) == 0);
  CHECK(f.find_frame(199.4) == 0);
  CHECK(f.find_frame(199.6) == 1);
  CHECK(f.find_frame(200.0) == 1);
  CHECK(f.find_frame(250.0) == 1);
  CHECK(f.find_frame(299.6) == 2);
  CHECK(f.find_frame(399.9) == 2);
  CHECK(f.find_frame(400.0) == -1);
  CHECK(f.find_frame(500.0) == -1);

  // 2. win_scrub_target_size
  int tw = 0, th = 0;
  win_scrub_target_size(64, 36, 400.0, 300.0, tw, th);
  CHECK(tw == 64 && th == 36);  // never upscale
  win_scrub_target_size(1920, 1080, 480.0, 270.0, tw, th);
  CHECK(tw == 480 && th == 270);
  win_scrub_target_size(1920, 1080, 480.0, 540.0, tw, th);
  CHECK(tw == 960 && th == 540);
  win_scrub_target_size(64, 36, 0.0, 0.0, tw, th);
  CHECK(tw == 64 && th == 36);
  win_scrub_target_size(1000, 1000, 1.0, 1.0, tw, th);
  CHECK(tw == 2 && th == 2);

  // 3. win_scrub_extract_bgra: positive/negative stride, crop, rotation 0/90/180/270, alpha forced 0xFF
  // Build a 6x5 BGRA source with a 4x3 crop at (1, 1) where each pixel encodes (B=x, G=y, R=x*10+y, A=0).
  const int src_w = 6, src_h = 5;
  const int crop_x = 1, crop_y = 1, cw = 4, ch = 3;
  std::vector<uint8_t> top_down((size_t)src_w * (size_t)src_h * 4u, 0);
  std::vector<uint8_t> bottom_up((size_t)src_w * (size_t)src_h * 4u, 0);
  for (int y = 0; y < src_h; ++y) {
    for (int x = 0; x < src_w; ++x) {
      uint8_t b = (uint8_t)(x * 20);
      uint8_t g = (uint8_t)(y * 30);
      uint8_t r = (uint8_t)(x * 10 + y);
      size_t td = ((size_t)y * (size_t)src_w + (size_t)x) * 4u;
      top_down[td + 0] = b;
      top_down[td + 1] = g;
      top_down[td + 2] = r;
      top_down[td + 3] = 0x00;  // intentionally zero alpha
      size_t bu = ((size_t)(src_h - 1 - y) * (size_t)src_w + (size_t)x) * 4u;
      bottom_up[bu + 0] = b;
      bottom_up[bu + 1] = g;
      bottom_up[bu + 2] = r;
      bottom_up[bu + 3] = 0x00;
    }
  }
  const int pitch = src_w * 4;
  const uint8_t *bu_scan0 = bottom_up.data() + (ptrdiff_t)(src_h - 1) * (ptrdiff_t)pitch;

  for (int rot : {0, 90, 180, 270}) {
    std::vector<uint8_t> ref_bgr;
    int rw = 0, rh = 0;
    CHECK(win_bgra_to_bgr24(top_down.data(), pitch, crop_x, crop_y, cw, ch, rot, ref_bgr, rw, rh));

    std::vector<uint8_t> td_out, bu_out;
    CHECK(win_scrub_extract_bgra(top_down.data(), pitch, crop_x, crop_y, cw, ch, rot, rw, rh, td_out));
    CHECK(win_scrub_extract_bgra(bu_scan0, -pitch, crop_x, crop_y, cw, ch, rot, rw, rh, bu_out));
    CHECK(td_out == bu_out);
    CHECK(td_out.size() == (size_t)rw * (size_t)rh * 4u);
    for (int i = 0; i < rw * rh; ++i) {
      CHECK(td_out[(size_t)i * 4u + 0u] == ref_bgr[(size_t)i * 3u + 0u]);
      CHECK(td_out[(size_t)i * 4u + 1u] == ref_bgr[(size_t)i * 3u + 1u]);
      CHECK(td_out[(size_t)i * 4u + 2u] == ref_bgr[(size_t)i * 3u + 2u]);
      CHECK(td_out[(size_t)i * 4u + 3u] == 0xFF);
    }
  }

  // 4. Bilinear downscale (4x4 uniform quadrants -> 2x2) with alpha forced 0xFF
  std::vector<uint8_t> quad(4u * 4u * 4u, 0);
  for (int y = 0; y < 4; ++y) {
    for (int x = 0; x < 4; ++x) {
      size_t idx = ((size_t)y * 4u + (size_t)x) * 4u;
      quad[idx + 0] = (uint8_t)(x < 2 ? 40 : 200);
      quad[idx + 1] = (uint8_t)(y < 2 ? 60 : 180);
      quad[idx + 2] = (uint8_t)((x < 2 && y < 2) ? 240 : 20);
      quad[idx + 3] = 0x10;
    }
  }
  std::vector<uint8_t> scaled;
  CHECK(win_scrub_extract_bgra(quad.data(), 16, 0, 0, 4, 4, 0, 2, 2, scaled));
  CHECK(scaled.size() == 16u);
  CHECK(scaled[0] == 40 && scaled[1] == 60 && scaled[2] == 240 && scaled[3] == 0xFF);
  CHECK(scaled[4] == 200 && scaled[5] == 60 && scaled[6] == 20 && scaled[7] == 0xFF);
  CHECK(scaled[8] == 40 && scaled[9] == 180 && scaled[10] == 20 && scaled[11] == 0xFF);
  CHECK(scaled[12] == 200 && scaled[13] == 180 && scaled[14] == 20 && scaled[15] == 0xFF);

  // 5. win_scrub_extract_bgra invalid stride / bounds protection
  std::vector<uint8_t> bad;
  CHECK(!win_scrub_extract_bgra(NULL, 16, 0, 0, 4, 4, 0, 2, 2, bad));
  CHECK(!win_scrub_extract_bgra(quad.data(), 0, 0, 0, 4, 4, 0, 2, 2, bad));
  CHECK(!win_scrub_extract_bgra(quad.data(), INT_MIN, 0, 0, 4, 4, 0, 2, 2, bad));
  CHECK(!win_scrub_extract_bgra(quad.data(), 12, 0, 0, 4, 4, 0, 2, 2, bad));   // pitch < (crop_x + cw) * 4
  CHECK(!win_scrub_extract_bgra(quad.data(), -12, 0, 0, 4, 4, 0, 2, 2, bad));  // negative pitch too small
  CHECK(!win_scrub_extract_bgra(quad.data(), 16, 1, 0, 4, 4, 0, 2, 2, bad));   // (crop_x + cw) * 4 > pitch
  CHECK(!win_scrub_extract_bgra(quad.data(), 16, -1, 0, 2, 2, 0, 2, 2, bad));
  CHECK(!win_scrub_extract_bgra(quad.data(), 16, 0, -1, 2, 2, 0, 2, 2, bad));
  CHECK(!win_scrub_extract_bgra(quad.data(), 16, 0, 0, 0, 2, 0, 2, 2, bad));
  CHECK(!win_scrub_extract_bgra(quad.data(), 16, 0, 0, 2, 2, 0, 0, 2, bad));

  // 6. WinScrubCancel::bump() increments generation and closes the attached WinByteStream
  {
    WinMediaCache *c = new WinMediaCache(108);
    ComPtr<WinByteStream> s;
    s.Attach(new WinByteStream(c, L"video/mp4", L""));
    auto cancel = std::make_shared<WinScrubCancel>();
    int g0 = cancel->gen.load();
    CHECK(!cancel->attach(s.Get(), g0 + 1));
    CHECK(cancel->attach(s.Get(), g0));
    CHECK(!s->stream_closed);
    int g1 = cancel->bump();
    CHECK(g1 == g0 + 1 && cancel->gen.load() == g1);
    CHECK(s->stream_closed);
    CHECK(!cancel->attach(s.Get(), g0));
    c->close();
    c->release();
  }
}

static void check_realtime_scrub(View *v, const std::vector<uint8_t> &bytes) {
  WinPlayer *p = v->player;
  // Place at half-resolution (32x18) for the 64x36 video to verify downscaled scrub cache & swap-chain resize.
  win_player_placed(v, 32, 18);
  win_player_set_visible(v, true);
  p->cache->start_probe();
  if (!await_player(v, bytes, "realtime scrub ready", [&] {
        return v->ready && v->drawn && !p->seeking && !p->has_pending_seek && !p->engine->IsSeeking();
      })) return;

  // Enter scrub mode and request initial target at 200 ms; wait for the scrub window cache to populate. The miss
  // waits for its window: the engine, which would read the same bytes at the same time, is not asked for it.
  LONG sid_miss = p->notify->seek_id;
  win_player_control(v, 9, 1.0);
  win_player_control(v, 3, 200.0);
  REQUIRE(!p->seeking && p->scrub_decoding && p->scrub_owed_ms == 200.0 && fabs(v->pos - 200.0) < 1.0);
  // While owed, the engine (still at its old time) neither moves the position back nor ends it nor draws: every
  // event that reads it waits for the scrub.
  int owed_commits = g_commits;
  for (DWORD ev : {MF_MEDIA_ENGINE_EVENT_TIMEUPDATE, MF_MEDIA_ENGINE_EVENT_PROGRESS, MF_MEDIA_ENGINE_EVENT_ENDED}) {
    event_ui(v, ev);
    REQUIRE(fabs(v->pos - 200.0) < 1.0 && !v->ended && p->scrub_owed_ms == 200.0 && !p->scrub_served);
  }
  REQUIRE(g_commits == owed_commits);
  if (!await_player(v, bytes, "realtime scrub window", [&] {
        return p->scrub_frames != nullptr && p->scrub_served && !p->seeking && !p->has_pending_seek &&
               !p->engine->IsSeeking();
      })) return;
  REQUIRE(p->notify->seek_id == sid_miss && p->scrub_owed_ms < 0.0);

  REQUIRE(p->scrub_frames->width == 32 && p->scrub_frames->height == 18);
  REQUIRE(p->chain_w == 32 && p->chain_h == 18);
  LONG sid_before = p->notify->seek_id;

  // Forward frame-by-frame scrub: 8 steps, zero IMFMediaEngine seeks.
  const double fwd[] = {250.0, 400.0, 600.0, 800.0, 1000.0, 1200.0, 1400.0, 1500.0};
  for (double ms : fwd) {
    int c_before = g_commits;
    win_player_control(v, 3, ms);
    REQUIRE(p->scrub_served);
    REQUIRE(p->notify->seek_id == sid_before);
    REQUIRE(g_commits > c_before);
    REQUIRE(fabs(v->pos - ms) < 1.0);
    if (ms == 250.0) {
      REQUIRE(red_px(v, 30, 6) > 185);
    } else if (ms == 1500.0) {
      int r1500 = red_px(v, 30, 6);
      REQUIRE(r1500 >= 0 && r1500 < 60);
    }
  }

  // Backward frame-by-frame scrub: 6 steps, zero IMFMediaEngine seeks.
  const double bwd[] = {1400.0, 1200.0, 900.0, 600.0, 400.0, 200.0};
  for (double ms : bwd) {
    int c_before = g_commits;
    win_player_control(v, 3, ms);
    REQUIRE(p->scrub_served);
    REQUIRE(p->notify->seek_id == sid_before);
    REQUIRE(g_commits > c_before);
    REQUIRE(fabs(v->pos - ms) < 1.0);
  }
  REQUIRE(red_px(v, 30, 6) > 185);

  // Release scrubber: cache freed immediately, single landing seek hands back to IMFMediaEngine at native 64x36.
  win_player_control(v, 9, 0.0);
  REQUIRE(p->scrub_frames == nullptr);
  REQUIRE(!p->scrubbing);
  REQUIRE(!p->scrub_served);
  if (!await_player(v, bytes, "realtime scrub landing", [&] {
        return !p->seeking && !p->has_pending_seek && !p->engine->IsSeeking() && !p->scrub_landing;
      })) return;
  REQUIRE(p->chain_w == 64 && p->chain_h == 36);
  REQUIRE(fabs(p->engine->GetCurrentTime() - 0.2) < 0.1);
  int lr = 0, lg = 0, lb = 0;
  REQUIRE(rgb_at(v, 60, 12, lr, lg, lb));
  REQUIRE(lr > 185);

  // Native 1:1 (64x36) pixel/color consistency check against IMFMediaEngine's landed frame, followed by
  // regression: after scrub overwrites the swap chain with 1500 ms (green) while IMFMediaEngine stays
  // parked at 0.2s, a cache-miss jump back to 200 ms must not be swallowed by seek deduplication.
  win_player_placed(v, 64, 36);
  win_player_control(v, 9, 1.0);
  win_player_control(v, 3, 200.0);
  if (!await_player(v, bytes, "scrub native 1:1 window", [&] {
        return p->scrub_frames != nullptr && p->scrub_frames->width == 64 && p->scrub_served && !p->seeking &&
               !p->has_pending_seek && !p->engine->IsSeeking();
      })) return;
  int sr = 0, sg = 0, sb = 0;
  REQUIRE(rgb_at(v, 60, 12, sr, sg, sb));
  REQUIRE(sr > 185 && abs(sr - lr) < 40 && abs(sg - lg) < 40 && abs(sb - lb) < 40);
  win_player_control(v, 3, 1500.0);
  REQUIRE(p->scrub_served && red_at(v, 60, 12) < 150);
  REQUIRE(fabs(p->seek_seconds - 0.2) < 0.01);
  p->scrub_frames.reset();
  win_player_control(v, 3, 200.0);
  win_player_control(v, 9, 0.0);
  if (!await_player(v, bytes, "miss return to prior seek_seconds", [&] {
        return !p->seeking && !p->has_pending_seek && !p->engine->IsSeeking() && !p->scrub_landing;
      })) return;
  REQUIRE(fabs(v->pos - 200.0) < 100.0);
  REQUIRE(red_at(v, 60, 12) > 185);

  // Regression: op 9 (0) + op 1 (play) colliding with Picture::Landed must not leave has_pending_seek stuck.
  // CI: the engine's own seek to 400 ms beside the window's decode never finished. The miss no longer asks it.
  LONG sid_before_play = p->notify->seek_id;
  win_player_control(v, 9, 1.0);
  win_player_control(v, 3, 400.0);
  if (!await_player(v, bytes, "scrub before landed play", [&] {
        return p->scrub_frames != nullptr && p->scrub_served && !p->seeking && !p->has_pending_seek &&
               !p->engine->IsSeeking();
      })) return;
  REQUIRE(p->notify->seek_id == sid_before_play);
  win_player_control(v, 3, 600.0);
  REQUIRE(p->scrub_served);
  // Simulate an active Picture::Landed seek drive before op 9 (0) so op 9 leaves has_pending_seek=true
  // and op 1 (play) must clear Landed and dispatch the queued 600 ms seek rather than leaving it stuck.
  p->picture = WinPlayer::Picture::Landed;
  p->seeking = true;
  p->seek_drive = true;
  win_player_control(v, 9, 0.0);
  REQUIRE(p->has_pending_seek && fabs(p->pending_seek_ms - 600.0) < 1.0);
  win_player_control(v, 1, 0.0);
  REQUIRE(p->want_play && !p->has_pending_seek && !v->failed);
  if (!await_player(v, bytes, "resume after landed scrub", [&] {
        return !p->seeking && !p->has_pending_seek && v->pos >= 700.0;
      })) return;
  REQUIRE(!p->has_pending_seek && !v->failed);
  win_player_control(v, 2, 0.0);
  REQUIRE(!p->want_play && !win_player_pacer_thread);

  // Rapid close-cancel stress test (anti-UAF): start scrub decode and close immediately 5 times.
  for (int i = 0; i < 5; ++i) {
    View *sv = new View;
    sv->vid = 30 + i;
    sv->kind = 1;
    CHECK(win_player_init(sv, L"video/mp4"));
    views[sv->vid] = sv;
    win_player_placed(sv, 64, 36);
    win_player_set_visible(sv, true);
    sv->player->cache->start_probe();
    if (await_player(sv, bytes, "scrub cancel ready", [&] { return sv->ready != 0; })) {
      win_player_control(sv, 9, 1.0);
      win_player_control(sv, 3, 500.0);
    }
    views.erase(sv->vid);
    sv->closed = true;
    win_player_close(sv);
    delete sv;
    for (int k = 0; k < 5; ++k) {
      pump_ui(NULL, NULL, 0, 0);
      Sleep(10);
    }
    CHECK(!win_player_pacer_thread);
  }
}

static void check_stream_loss() {
  struct Streams {
    bool has_video = true, video = true, unknown = false, selected = false;
    BOOL HasVideo() { return has_video; }
    HRESULT GetNumberOfStreams(DWORD *n) { *n = 2; return S_OK; }
    HRESULT GetStreamAttribute(DWORD i, REFGUID, PROPVARIANT *v) {
      if (unknown && i == 1) return E_FAIL;
      v->puuid = (GUID *)CoTaskMemAlloc(sizeof(GUID));
      if (!v->puuid) return E_OUTOFMEMORY;
      v->vt = VT_CLSID;
      *v->puuid = video && i == 0 ? MFMediaType_Video : MFMediaType_Audio;
      return S_OK;
    }
    HRESULT GetStreamSelection(DWORD, BOOL *value) { *value = selected; return S_OK; }
  } streams;
  CHECK(win_player_lost_video(&streams, false));  // no selected picture
  streams.unknown = true;
  CHECK(!win_player_lost_video(&streams, true));
  streams.unknown = false;
  streams.selected = true;
  CHECK(!win_player_lost_video(&streams, true));  // audio alone could have failed
  streams.has_video = false;
  CHECK(win_player_lost_video(&streams, false));  // identified by the track
  streams.video = false;
  CHECK(!win_player_lost_video(&streams, false));  // audio only
  CHECK(win_player_lost_video(&streams, true));  // previously known picture size
}

enum class DeliveryCase { Continuous, Resume, Close, Stall, Hold };

static void check_delivery(View *v, const std::vector<uint8_t> &bytes, DeliveryCase test) {
  WinPlayer *p = v->player;
  DeliveryProbe &d = v->probe;
  d.hold = test == DeliveryCase::Hold;
  bool stall = test == DeliveryCase::Stall || d.hold;
  if (test == DeliveryCase::Resume || stall) win_player_control(v, 3, d.hold ? 600 : 200);
  p->cache->start_probe();
  if (!await_player(v, bytes, "delivery preroll", [&] {
        return v->ready && !p->seeking && !p->has_pending_seek && p->frame_current;
      })) return;
  if (stall) {
    win_player_control(v, 20, 0);
    if (!await_player(v, bytes, "stall frame table", [&] { return v->frames_said; })) return;
    if (d.hold) {
      const auto &pts = p->timing.pts_ms;
      REQUIRE(pts.size() == 20 && p->timing.first_ms == 0 && fabs(p->timing.last_ms - 3400) < 0.001);
      REQUIRE(fabs(p->timing.max_gap_ms - 1600) < 0.001 && fabs(pts[6] - 600) < 0.001 && fabs(pts[7] - 2200) < 0.001);
      REQUIRE(fabs(p->engine->GetCurrentTime() - 0.6) < 0.1);
    } else {
      REQUIRE(p->timing.first_ms == 0 && p->timing.last_ms == 1900 && fabs(p->timing.max_gap_ms - 100) < 0.001);
      REQUIRE(fabs(p->engine->GetCurrentTime() - 0.2) < 0.1);
    }
  }
  REQUIRE(!v->drawn && !p->presented && !win_player_can_copy_frame(v));
  win_player_placed(v, 64, 36);
  d.watch = true;
  d.failures = 1;
  int ticks = d.ticks;
  bool held = p->holding_seek_frame();
  win_player_set_visible(v, true);
  REQUIRE(d.attempts == 2 && d.ticks == ticks + !held && d.successes == 1 && d.first);
  REQUIRE(win_player_can_copy_frame(v) && red_at(v, 60, 12) > 185 && !win_player_pacer_thread);
  if (test == DeliveryCase::Resume) {
    int before = d.ticks, attempts = d.attempts;
    win_player_set_visible(v, false);
    v->vw = v->vh = 0;
    win_player_set_visible(v, true);
    event_ui(v, MF_MEDIA_ENGINE_EVENT_TIMEUPDATE);
    event_ui(v, MF_MEDIA_ENGINE_EVENT_CANPLAY);
    REQUIRE(d.ticks == before && d.attempts == attempts + 1 && win_player_can_copy_frame(v));
  }
  event_ui(v, MF_MEDIA_ENGINE_EVENT_STREAMRENDERINGERROR);
  REQUIRE(!p->recovering && !v->failed);
  if (test == DeliveryCase::Resume || stall) {
    int original = p->gen;
    if (stall) {
      // WARP has no DXGI decoder. Substitute only its ticks and clock;
      // the real MF engine stays installed for Pause and the queued restart.
      struct StalledVideo : NoSeekDrive {
        double seconds = 0;
        BOOL HasVideo() { return TRUE; }
        BOOL IsSeeking() { return FALSE; }
        BOOL IsPaused() { return FALSE; }
        BOOL IsEnded() { return FALSE; }
        USHORT GetReadyState() { return MF_MEDIA_ENGINE_READY_HAVE_FUTURE_DATA; }
        double GetCurrentTime() { return seconds; }
        HRESULT SetCurrentTime(double) { return E_NOTIMPL; }
        HRESULT OnVideoStreamTick(LONGLONG *) { return S_FALSE; }
      } video;
      d.anchor = p->presented_pts;
      REQUIRE(d.anchor > 0 && p->engine->IsPaused() && !p->software_only);
      if (d.hold) {
        double delta = d.anchor / 10000.0 - p->timing.pts_ms[6];
        vlog("hold preroll pts=%lld table_ms=%.3f delta_ms=%.4f", (long long)d.anchor, p->timing.pts_ms[6], delta);
        REQUIRE(fabs(delta) <= 1.0);
      }
      p->use_dxgi = p->want_play = true;
      v->playing = 1;
      // Hold uses absolute media times. The next picture is due at 2200 ms.
      const std::vector<int> clocks = d.hold ? std::vector<int>{600, 850, 1100, 1500, 1700, 2199, 2200, 2950, 3199, 3200}
                                             : std::vector<int>{0, 250, 500, 900, 1100};
      for (int ms : clocks) {
        video.seconds = d.hold ? ms / 1000.0 : d.anchor / 10000000.0 + ms / 1000.0;
        v->pos = video.seconds * 1000.0;
        int before = d.ticks;
        win_player_tick_frame(v, &video, false, true);
        int queued = 0;
        EnterCriticalSection(&g_call_mu);
        for (const auto &call : g_calls) {
          if (call.fn != win_player_retry_ui) continue;
          auto *retry = (WinVideoRetry *)call.arg;
          if (retry->vid == v->vid && retry->gen == original) ++queued;
        }
        LeaveCriticalSection(&g_call_mu);
        vlog("inject %s gen=%d last present=%lld clock=%.3f tick=S_FALSE queued=%d pos=%.3f",
             d.hold ? "hold" : "stall", original, (long long)d.anchor, video.seconds, queued, v->pos);
        bool expected = ms == (d.hold ? 3200 : 1100);
        REQUIRE(!v->failed && p->gen == original && d.ticks == before + 1 && d.successes == 1);
        REQUIRE(p->presented_pts == d.anchor && p->recovering == expected);
        REQUIRE(queued == (expected ? 1 : 0));
      }
      REQUIRE(p->want_play && p->has_pending_seek && !win_player_can_copy_frame(v));
      REQUIRE(fabs(v->pos - d.anchor / 10000.0) < 0.001);
    } else {
      d.reject_next_playing_frame = true;
      win_player_control(v, 1, 0);
    }
    // No further control. A new engine must resume playback and reach scene two.
    if (!await_player(v, bytes, "automatic resume", [&] {
          return p->gen != original && d.second && v->pos >= (d.hold ? 2500 : 1000) && (v->playing || v->ended);
        })) return;
    vlog("resumed %s gen=%d->%d anchor=%lld resume=%.3f pts=%lld pos=%.3f RGB=%d,%d,%d",
         d.hold ? "hold" : stall ? "stall" : "transfer", original, p->gen, (long long)d.anchor, d.resume_ms,
         (long long)p->presented_pts, v->pos, d.r, d.g, d.b);
    REQUIRE(d.anchor > 0 && fabs(d.resume_ms - d.anchor / 10000.0) < 0.001);
    REQUIRE(p->software_only && !p->use_dxgi && p->presented_pts > d.anchor && p->presented_pts >= 10000000);
    if (d.hold) REQUIRE(p->presented_pts >= 25000000);
    REQUIRE(win_player_can_copy_frame(v) && (v->ended || (p->want_play && !p->engine->IsPaused())));
    int red = red_at(v, 60, 12);
    REQUIRE(red >= 0 && red < 150);
    return;
  }
  if (test == DeliveryCase::Continuous) {
    win_player_control(v, 1, 0);
    if (!await_player(v, bytes, "visible scene change", [&] { return d.second && v->pos >= 1000; })) return;
    win_player_control(v, 2, 0);
    int red = red_at(v, 60, 12);
    REQUIRE(p->presented && p->presented_pts >= 10000000 && red >= 0 && red < 150);
  }
  d.watch = false;
  d.failures = 1;
  d.fault = DXGI_STATUS_OCCLUDED;
  int attempts = d.attempts;
  win_player_render_frame(v, true);
  REQUIRE(!v->failed && !p->recovering && !win_player_can_copy_frame(v) && d.attempts == attempts + 1);
  win_player_render_frame(v, true);
  REQUIRE(win_player_can_copy_frame(v));

  // WARP has no hardware decoder. Inject its transfer rejection at the GPU
  // call site, then run the real queued engine replacement and cached reads.
  win_player_control(v, 4, 0.5);
  win_player_control(v, 10, 0.25);
  int gen = p->gen;
  WinMediaCache *cache = p->cache;
  p->use_dxgi = v->reject_transfer = true;
  win_player_render_frame(v, true);
  REQUIRE(p->recovering && !win_player_can_copy_frame(v) && p->gen == gen && !win_player_pacer_thread);
  if (test == DeliveryCase::Close) return;
  win_player_control(v, 3, 200);
  REQUIRE(p->has_pending_seek && p->pending_seek_ms == 200);
  vlog("software recovery wait start now_ms=%llu", (unsigned long long)GetTickCount64());
  if (!await_player(v, bytes, "software recovery", [&] {
        return p->gen != gen && !p->seeking && !p->has_pending_seek && p->presented;
      })) return;
  REQUIRE(!p->recovering && !p->use_dxgi && p->software_only && p->cache == cache && v->tells == 1);
  REQUIRE(!p->want_play && !v->playing && !win_player_pacer_thread && p->engine->IsPaused());
  REQUIRE(fabs(v->pos - 200) < 100 && red_at(v, 60, 12) > 185 && win_player_can_copy_frame(v));
  REQUIRE(red_at(v, 1, 1) >= 0);
  REQUIRE(fabs(p->presented_pts / 10000.0 - 200.0) <= 1.0);
  REQUIRE(p->engine->GetPlaybackRate() == 0.5 && p->engine->GetVolume() == 0.25);
  REQUIRE(!!p->engine->GetMuted() == p->muted_headless);
  win_player_on_mf_event_ui(new WinMfEventMsg{v->vid, gen, MF_MEDIA_ENGINE_EVENT_ERROR, 0, 0, 0});
  REQUIRE(!v->failed);
  attempts = d.attempts;
  ticks = d.ticks;
  REQUIRE(p->holding_seek_frame());
  d.fault = E_FAIL;
  d.failures = 2;
  win_player_render_frame(v, true);
  REQUIRE(v->failed && !v->playing && !p->want_play && !win_player_can_copy_frame(v));
  REQUIRE(win_player_state(v) == -1);  // a presentation failure permits retry
  REQUIRE(d.attempts == attempts + 2 && d.ticks == ticks && !win_player_pacer_thread);
}

static std::vector<uint8_t> make_streaming_mp4(const std::vector<uint8_t> &src, size_t pad1_bytes, size_t pad2_bytes,
                                               size_t &chunk3_off_out, size_t &moov_off_out) {
  auto put_u32 = [](uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v & 0xFF);
  };
  auto push_u32 = [](std::vector<uint8_t> &dst, uint32_t v) {
    dst.push_back((uint8_t)(v >> 24));
    dst.push_back((uint8_t)(v >> 16));
    dst.push_back((uint8_t)(v >> 8));
    dst.push_back((uint8_t)(v & 0xFF));
  };
  auto push_box_hdr = [&](std::vector<uint8_t> &dst, uint32_t sz, const char tag[4]) {
    push_u32(dst, sz);
    dst.insert(dst.end(), tag, tag + 4);
  };
  // playcheck-bframes.mp4 layout: ftyp[0..32) free[32..40) mdat[40..3343) moov[3343..4337).
  // Samples 0..9 ([48..1931), 1883 B, red IDR GOP) and 10..19 ([1931..3343), 1412 B, green IDR GOP).
  // Build a 4.0s 40-frame MP4: 3x red GOP [0..2.9s] + pad1 + 1x green GOP [3.0..3.9s] + pad2 + moov.
  const size_t split = 1931;
  const size_t mdat_off = 40;
  const size_t moov_off = 3343;
  const size_t gop0_len = split - 48;         // 1883
  const size_t gop1_len = moov_off - split;   // 1412
  if (src.size() != 4337 || memcmp(src.data() + mdat_off + 4, "mdat", 4) != 0 ||
      memcmp(src.data() + moov_off + 4, "moov", 4) != 0) {
    return {};
  }

  std::vector<uint8_t> out;
  out.reserve(src.size() + 2u * gop0_len + pad1_bytes + pad2_bytes + 512u);
  out.insert(out.end(), src.begin(), src.begin() + 48);  // ftyp + free + mdat header
  for (int rep = 0; rep < 3; ++rep) {
    out.insert(out.end(), src.begin() + 48, src.begin() + (ptrdiff_t)split);
  }
  out.insert(out.end(), pad1_bytes, 0);
  chunk3_off_out = out.size();  // 48 + 3*1883 + pad1_bytes = 5697 + pad1_bytes
  out.insert(out.end(), src.begin() + (ptrdiff_t)split, src.begin() + (ptrdiff_t)moov_off);
  out.insert(out.end(), pad2_bytes, 0);
  put_u32(out.data() + mdat_off, (uint32_t)(8u + 3u * gop0_len + pad1_bytes + gop1_len + pad2_bytes));

  moov_off_out = out.size();
  const uint8_t *moov = src.data() + moov_off;
  const size_t moov_len = src.size() - moov_off;  // 994
  const size_t stbl_rel = 401;
  const size_t stbl_end = 933;
  const size_t stsd_rel = 409, stts_rel = 601, ctts_rel = 649, stsc_rel = 785, stsz_rel = 813, stco_rel = 913;
  if (moov_len != 994 || memcmp(moov + stbl_rel + 4, "stbl", 4) != 0 ||
      memcmp(moov + stts_rel + 4, "stts", 4) != 0 || memcmp(moov + ctts_rel + 4, "ctts", 4) != 0 ||
      memcmp(moov + stsc_rel + 4, "stsc", 4) != 0 || memcmp(moov + stsz_rel + 4, "stsz", 4) != 0 ||
      memcmp(moov + stco_rel + 4, "stco", 4) != 0) {
    return {};
  }

  // Expand original 20 per-sample ctts offsets and stsz sizes.
  std::vector<uint32_t> cto;
  cto.reserve(20);
  uint32_t ctts_entries = mp4_u32(moov + ctts_rel + 12);
  for (uint32_t e = 0; e < ctts_entries; ++e) {
    uint32_t cnt = mp4_u32(moov + ctts_rel + 16 + (size_t)e * 8u);
    uint32_t off_val = mp4_u32(moov + ctts_rel + 20 + (size_t)e * 8u);
    for (uint32_t k = 0; k < cnt && cto.size() < 20; ++k) cto.push_back(off_val);
  }
  std::vector<uint32_t> ssz(20);
  for (size_t i = 0; i < 20; ++i) ssz[i] = mp4_u32(moov + stsz_rel + 20 + i * 4u);
  if (cto.size() != 20) return {};

  // Rebuild stbl child boxes dynamically.
  std::vector<uint8_t> stbl_body;
  stbl_body.reserve(864);
  // stsd (unchanged)
  stbl_body.insert(stbl_body.end(), moov + stsd_rel, moov + stts_rel);
  // stts: 40 samples, delta 1024
  push_box_hdr(stbl_body, 24u, "stts");
  push_u32(stbl_body, 0u);     // version + flags
  push_u32(stbl_body, 1u);     // entry_count
  push_u32(stbl_body, 40u);    // sample_count
  push_u32(stbl_body, 1024u);  // sample_delta
  // stss: 4 sync samples {1, 11, 21, 31}
  push_box_hdr(stbl_body, 32u, "stss");
  push_u32(stbl_body, 0u);
  push_u32(stbl_body, 4u);
  for (uint32_t ss : {1u, 11u, 21u, 31u}) push_u32(stbl_body, ss);
  // ctts: 40 entries (count=1, offset) = cto[0..9] x3 + cto[10..19]
  push_box_hdr(stbl_body, 16u + 40u * 8u, "ctts");
  push_u32(stbl_body, 0u);
  push_u32(stbl_body, 40u);
  for (int rep = 0; rep < 3; ++rep) {
    for (size_t i = 0; i < 10; ++i) {
      push_u32(stbl_body, 1u);
      push_u32(stbl_body, cto[i]);
    }
  }
  for (size_t i = 10; i < 20; ++i) {
    push_u32(stbl_body, 1u);
    push_u32(stbl_body, cto[i]);
  }
  // stsc: 1 entry (first_chunk=1, samples_per_chunk=10, sdi=1)
  push_box_hdr(stbl_body, 28u, "stsc");
  push_u32(stbl_body, 0u);
  push_u32(stbl_body, 1u);
  push_u32(stbl_body, 1u);
  push_u32(stbl_body, 10u);
  push_u32(stbl_body, 1u);
  // stsz: 40 sample sizes = ssz[0..9] x3 + ssz[10..19]
  push_box_hdr(stbl_body, 20u + 40u * 4u, "stsz");
  push_u32(stbl_body, 0u);
  push_u32(stbl_body, 0u);
  push_u32(stbl_body, 40u);
  for (int rep = 0; rep < 3; ++rep) {
    for (size_t i = 0; i < 10; ++i) push_u32(stbl_body, ssz[i]);
  }
  for (size_t i = 10; i < 20; ++i) push_u32(stbl_body, ssz[i]);
  // stco: 4 chunks {48, 1931, 3814, chunk3_off_out}
  push_box_hdr(stbl_body, 16u + 4u * 4u, "stco");
  push_u32(stbl_body, 0u);
  push_u32(stbl_body, 4u);
  push_u32(stbl_body, 48u);
  push_u32(stbl_body, (uint32_t)(48u + gop0_len));
  push_u32(stbl_body, (uint32_t)(48u + 2u * gop0_len));
  push_u32(stbl_body, (uint32_t)chunk3_off_out);

  const uint32_t old_stbl_sz = (uint32_t)(stbl_end - stbl_rel);
  const uint32_t new_stbl_sz = (uint32_t)(8u + stbl_body.size());
  const uint32_t delta = new_stbl_sz - old_stbl_sz;

  std::vector<uint8_t> new_moov;
  new_moov.reserve(moov_len + delta);
  new_moov.insert(new_moov.end(), moov, moov + stbl_rel);
  push_box_hdr(new_moov, new_stbl_sz, "stbl");
  new_moov.insert(new_moov.end(), stbl_body.begin(), stbl_body.end());
  new_moov.insert(new_moov.end(), moov + stbl_end, moov + moov_len);

  // Update durations (2.0s -> 4.0s) and ancestor container sizes (+delta).
  put_u32(new_moov.data() + 8 + 24, 4000u);     // mvhd duration
  put_u32(new_moov.data() + 124 + 28, 4000u);   // tkhd duration
  put_u32(new_moov.data() + 224 + 16, 4000u);   // elst segment duration
  put_u32(new_moov.data() + 260 + 24, 40960u);  // mdhd duration (4.0s * 10240)
  for (size_t rel : {size_t(0), size_t(116), size_t(252), size_t(337)}) {
    put_u32(new_moov.data() + rel, mp4_u32(new_moov.data() + rel) + delta);
  }
  out.insert(out.end(), new_moov.begin(), new_moov.end());
  return out;
}

static void check_streaming(const std::vector<uint8_t> &bframes_mp4) {
  // 1. Unit test: WinByteStream capabilities, 8 MB read-ahead of 2 MB pieces, gap skipping, total clamp, seek cancel.
  {
    ReadTest t;
    WinByteStream *s = t.player.stream.Get();
    const uint64_t SC = WinMediaCache::kStreamChunk;
    const uint64_t total = 20u * SC;
    CHECK(WinMediaCache::kReadAhead == 4u * SC && SC == 2u * 1024u * 1024u);
    EnterCriticalSection(&t.cache->mu);
    t.cache->total = (int64_t)total;
    s->allow_prefetch = true;
    LeaveCriticalSection(&t.cache->mu);

    DWORD caps = 0;
    CHECK(SUCCEEDED(s->GetCapabilities(&caps)));
    CHECK(caps == (MFBYTESTREAM_IS_READABLE | MFBYTESTREAM_IS_SEEKABLE | MFBYTESTREAM_HAS_SLOW_SEEK));
    CHECK((caps & MFBYTESTREAM_IS_REMOTE) == 0 && (caps & MFBYTESTREAM_IS_PARTIALLY_DOWNLOADED) == 0);

    EnterCriticalSection(&t.cache->mu);
    CHECK(t.cache->prefetch_ahead_locked(s, 0));
    LeaveCriticalSection(&t.cache->mu);

    int r1 = t.next();
    CHECK(r1 > 0 && t.request[0] == 0.0 && t.request[1] == (double)SC);
    int r2 = t.next();
    CHECK(r2 > r1 && t.request[0] == (double)SC && t.request[1] == (double)SC);
    CHECK(t.next() == 0);  // capped at kMaxStreamInFlight == 2

    // Complete r1, prefetch should issue r3 [2 SC, 3 SC) without overlapping in-flight r2.
    EnterCriticalSection(&t.cache->mu);
    t.cache->add_range_locked(0, SC);
    t.cache->active_reads.erase(r1);
    t.cache->notify_pending = false;
    CHECK(t.cache->prefetch_ahead_locked(s, 0));
    LeaveCriticalSection(&t.cache->mu);
    int r3 = t.next();
    CHECK(r3 > r2 && t.request[0] == (double)(2u * SC) && t.request[1] == (double)SC);
    CHECK(t.next() == 0);

    // Complete r2 and r3, prefetch should issue r4 [3 SC, 4 SC) and stop at the 8 MB window.
    EnterCriticalSection(&t.cache->mu);
    t.cache->add_range_locked(SC, 3u * SC);
    t.cache->active_reads.erase(r2);
    t.cache->active_reads.erase(r3);
    t.cache->notify_pending = false;
    CHECK(t.cache->prefetch_ahead_locked(s, 0));
    LeaveCriticalSection(&t.cache->mu);
    int r4 = t.next();
    CHECK(r4 > r3 && t.request[0] == (double)(3u * SC) && t.request[1] == (double)SC);
    CHECK(t.next() == 0);

    // Pre-cached island [5 SC, 6 SC) must not be re-requested.
    EnterCriticalSection(&t.cache->mu);
    t.cache->add_range_locked(3u * SC, 4u * SC);
    t.cache->add_range_locked(5u * SC, 6u * SC);
    t.cache->active_reads.erase(r4);
    t.cache->notify_pending = false;
    CHECK(t.cache->prefetch_ahead_locked(s, 4u * SC));
    LeaveCriticalSection(&t.cache->mu);
    int r5 = t.next();
    CHECK(r5 > r4 && t.request[0] == (double)(4u * SC) && t.request[1] == (double)SC);
    int r6 = t.next();
    CHECK(r6 > r5 && t.request[0] == (double)(6u * SC) && t.request[1] == (double)SC);
    CHECK(t.next() == 0);

    // A short seek with CANCEL_PENDING_IO into an arriving piece keeps it and the read-ahead after it.
    CHECK(SUCCEEDED(s->Seek(msoBegin, (LONGLONG)(4 * SC + SC / 2), cancel_io, NULL)));
    CHECK(t.next() == 0);
    EnterCriticalSection(&t.cache->mu);
    CHECK(t.cache->active_reads.count(r5) == 1 && t.cache->active_reads.count(r6) == 1);
    LeaveCriticalSection(&t.cache->mu);

    // A far seek cancels both, and the new position gets both slots at once.
    CHECK(SUCCEEDED(s->Seek(msoBegin, (LONGLONG)(15 * SC), cancel_io, NULL)));
    int c1 = t.next();
    int c2 = t.next();
    CHECK((c1 == -r5 && c2 == -r6) || (c1 == -r6 && c2 == -r5));
    CHECK(t.next() == 0);
    EnterCriticalSection(&t.cache->mu);
    t.cache->notify_pending = false;
    CHECK(t.cache->prefetch_ahead_locked(s, 15u * SC));
    LeaveCriticalSection(&t.cache->mu);
    int n1 = t.next();
    CHECK(n1 > r6 && t.request[0] == (double)(15u * SC) && t.request[1] == (double)SC);
    int n2 = t.next();
    CHECK(n2 > n1 && t.request[0] == (double)(16u * SC));
    CHECK(t.next() == 0);

    // Near EOF, prefetch clamps strictly to total.
    CHECK(SUCCEEDED(s->Seek(msoBegin, (LONGLONG)(total - SC / 4), cancel_io, NULL)));
    c1 = t.next();
    c2 = t.next();
    CHECK((c1 == -n1 && c2 == -n2) || (c1 == -n2 && c2 == -n1));
    EnterCriticalSection(&t.cache->mu);
    t.cache->notify_pending = false;
    CHECK(t.cache->prefetch_ahead_locked(s, total - SC / 4));
    LeaveCriticalSection(&t.cache->mu);
    int r7 = t.next();
    CHECK(r7 > n2 && t.request[0] == (double)(total - SC / 4) && t.request[1] == (double)(SC / 4));
    CHECK(t.next() == 0);

    // Once fully cached, GetCapabilities drops HAS_SLOW_SEEK.
    EnterCriticalSection(&t.cache->mu);
    t.cache->add_range_locked(0, total);
    LeaveCriticalSection(&t.cache->mu);
    caps = 0;
    CHECK(SUCCEEDED(s->GetCapabilities(&caps)));
    CHECK(caps == (MFBYTESTREAM_IS_READABLE | MFBYTESTREAM_IS_SEEKABLE));
  }

  // 2. Unit test: MP4 stco/stsc byte-time mapping and win_player_buffered_ms (including hole handling).
  size_t chunk3_off = 0, moov_off = 0;
  std::vector<uint8_t> streaming_mp4 =
      make_streaming_mp4(bframes_mp4, 1024u * 1024u, 1024u * 1024u, chunk3_off, moov_off);
  REQUIRE(!streaming_mp4.empty() && chunk3_off > 1000000 && moov_off > 2000000);
  {
    WinMediaCache *c = new WinMediaCache(110);
    EnterCriticalSection(&c->mu);
    CHECK(c->write_store_locked(0, bframes_mp4.data(), bframes_mp4.size()));
    c->add_range_locked(0, bframes_mp4.size());
    c->total = (int64_t)bframes_mp4.size();
    LeaveCriticalSection(&c->mu);

    WinFrameTiming timing;
    std::wstring f = win_mp4_parse_frames(c, &timing);
    CHECK(!f.empty() && timing.chunks.size() == 1);
    CHECK(timing.chunks[0].start_byte == 48 && timing.chunks[0].end_byte == 3343);
    CHECK(fabs(timing.chunks[0].start_ms - 0.0) < 0.001 && fabs(timing.chunks[0].end_ms - 1900.0) < 0.001);

    View v;
    WinPlayer p;
    v.player = &p;
    v.ready = 1;
    v.dur = 2000.0;
    v.pos = 0.0;
    p.cache = c;
    p.timing = timing;

    EnterCriticalSection(&c->mu);
    c->ranges.clear();
    c->add_range_locked(0, 1695);  // ~half of chunk 0
    LeaveCriticalSection(&c->mu);
    double b1 = win_player_buffered_ms(&v);
    CHECK(b1 > 0.0 && b1 < v.dur);

    EnterCriticalSection(&c->mu);
    c->add_range_locked(1695, 2600);
    LeaveCriticalSection(&c->mu);
    double b2 = win_player_buffered_ms(&v);
    CHECK(b2 > b1 && b2 < v.dur);

    p.all_bytes = true;
    CHECK(win_player_buffered_ms(&v) == v.dur);
    c->close();
    c->release();
  }
  {
    WinMediaCache *c = new WinMediaCache(111);
    EnterCriticalSection(&c->mu);
    CHECK(c->write_store_locked(0, streaming_mp4.data(), streaming_mp4.size()));
    c->add_range_locked(0, streaming_mp4.size());
    c->total = (int64_t)streaming_mp4.size();
    LeaveCriticalSection(&c->mu);

    WinFrameTiming timing;
    std::wstring f = win_mp4_parse_frames(c, &timing);
    CHECK(!f.empty() && timing.chunks.size() == 4);
    CHECK(timing.chunks[0].start_byte == 48 && timing.chunks[0].end_byte == 1931);
    CHECK(fabs(timing.chunks[0].start_ms - 0.0) < 0.001 && fabs(timing.chunks[0].end_ms - 900.0) < 0.001);
    CHECK(timing.chunks[2].start_byte == 3814 && timing.chunks[2].end_byte == 5697);
    CHECK(fabs(timing.chunks[2].start_ms - 2000.0) < 0.001 && fabs(timing.chunks[2].end_ms - 2900.0) < 0.001);
    CHECK(timing.chunks[3].start_byte == chunk3_off && timing.chunks[3].end_byte == chunk3_off + 1412);
    CHECK(fabs(timing.chunks[3].start_ms - 3000.0) < 0.001 && fabs(timing.chunks[3].end_ms - 3900.0) < 0.001);

    View v;
    WinPlayer p;
    v.player = &p;
    v.ready = 1;
    v.dur = 4000.0;
    v.pos = 0.0;
    p.cache = c;
    p.timing = timing;

    // Cache chunks 0..2 AND chunk 3 with an uncached hole between them: must stop at chunk 2's end (2900 ms).
    EnterCriticalSection(&c->mu);
    c->ranges.clear();
    c->add_range_locked(0, 5697);
    c->add_range_locked(chunk3_off, streaming_mp4.size());
    LeaveCriticalSection(&c->mu);
    double b_hole = win_player_buffered_ms(&v);
    CHECK(fabs(b_hole - 2900.0) < 1.0 && b_hole < 3000.0);

    // Fill the hole: buffered_ms advances across chunk 3 to >= 3900 ms.
    EnterCriticalSection(&c->mu);
    c->add_range_locked(5697, chunk3_off);
    LeaveCriticalSection(&c->mu);
    double b_full = win_player_buffered_ms(&v);
    CHECK(b_full >= 3900.0 && b_full <= v.dur);
    c->close();
    c->release();
  }

  // 3. Unit test: win_player_seek_frame postpones seek_deadline while io_blocked == true.
  {
    struct MockEngine : NoSeekDrive {
      BOOL HasVideo() { return TRUE; }
      BOOL IsSeeking() { return TRUE; }
      BOOL IsEnded() { return FALSE; }
      USHORT GetReadyState() { return MF_MEDIA_ENGINE_READY_HAVE_CURRENT_DATA; }
      double GetCurrentTime() { return 0.0; }
      HRESULT SetCurrentTime(double) { return E_NOTIMPL; }
      HRESULT OnVideoStreamTick(LONGLONG *) { return S_FALSE; }
    } engine;
    View v;
    WinPlayer p;
    v.player = &p;
    v.ready = 1;
    v.dur = 2000.0;
    v.pos = 1500.0;
    p.video = true;
    p.accept_seek(1.5, true);
    p.seek_deadline = 2100;
    CHECK(!win_player_seek_frame(&v, &engine, 5000, false, false, true));
    CHECK(p.seeking && p.seek_deadline == 7000 && v.pos == 1500.0);
    CHECK(!win_player_seek_frame(&v, &engine, 6999, false, false, false));
    CHECK(p.seeking && v.pos == 1500.0);
    CHECK(win_player_seek_frame(&v, &engine, 7000, false, false, false));
    CHECK(!p.seeking && p.seek_deadline == 0 && v.pos == 0.0);

    // When a newer seek is queued (has_pending_seek), io_blocked must not postpone the old seek's deadline.
    p.accept_seek(1.5, true);
    p.seek_deadline = 2100;
    p.has_pending_seek = true;
    CHECK(win_player_seek_frame(&v, &engine, 5000, false, false, true));
    CHECK(!p.seeking && p.seek_deadline == 0);
  }

  // 3b. Unit test: sync_waiters preserves io_blocked_since across spurious cv wakes and posts io_check_ui_cb on unblock.
  {
    ReadTest t;
    WinByteStream *s = t.player.stream.Get();
    SyncRead r = {s, NULL};
    g_read_requested = CreateEventW(NULL, FALSE, FALSE, NULL);
    HANDLE thread = CreateThread(NULL, 0, SyncRead::run, &r, 0, NULL);
    CHECK(WaitForSingleObject(g_read_requested, 5000) == WAIT_OBJECT_0);
    int rid = t.next();
    CHECK(rid > 0);
    // Wait until the worker enters SleepConditionVariableCS with sync_waiters == 1.
    ULONGLONG wait_t0 = GetTickCount64();
    ULONGLONG since0 = 0;
    while (GetTickCount64() - wait_t0 < 5000) {
      EnterCriticalSection(&t.cache->mu);
      if (s->sync_waiters == 1 && s->io_blocked_since != 0) since0 = s->io_blocked_since;
      LeaveCriticalSection(&t.cache->mu);
      if (since0 != 0) break;
      Sleep(5);
    }
    CHECK(since0 != 0);
    Sleep(30);
    // Spurious wake without delivering bytes must keep sync_waiters == 1 and unchanged io_blocked_since.
    WakeAllConditionVariable(&t.cache->cv);
    Sleep(20);
    EnterCriticalSection(&t.cache->mu);
    CHECK(s->sync_waiters == 1 && s->io_blocked_since == since0);
    LeaveCriticalSection(&t.cache->mu);
    // Deliver bytes: worker unblocks and posts WinMediaCache::io_check_ui_cb into g_calls.
    win_player_read_answer(&t.v, rid, bframes_mp4.data(), 16, 100, 0);
    CHECK(WaitForSingleObject(thread, 5000) == WAIT_OBJECT_0);
    CHECK(r.hr == S_OK && r.got == 16);
    bool saw_io_check = false;
    EnterCriticalSection(&g_call_mu);
    for (const auto &pc : g_calls) {
      if (pc.fn == WinMediaCache::io_check_ui_cb && pc.arg == t.cache) saw_io_check = true;
    }
    LeaveCriticalSection(&g_call_mu);
    CHECK(saw_io_check);
    pump_ui(NULL, NULL, 0, 0);
    EnterCriticalSection(&t.cache->mu);
    CHECK(s->sync_waiters == 0 && s->io_blocked_since == 0 && !t.cache->io_check_pending);
    LeaveCriticalSection(&t.cache->mu);
    CloseHandle(thread);
    CloseHandle(g_read_requested);
    g_read_requested = NULL;
  }

  if (!g_dc) return;

  // Helper: gated progressive feeder that serves [0, gate_lo) and [gate_hi, end) immediately,
  // holding any bytes in [gate_lo, gate_hi) until `gate_open` is set to true.
  auto pump_gated = [](View *v, const std::vector<uint8_t> &bytes, std::vector<PieceRead> &open, size_t gate_lo,
                       size_t gate_hi, bool gate_open, size_t piece, int &req_logged) {
    pump_ui(v, NULL, 0.0, 0);
    double req_out[2] = {};
    for (int rid = win_player_read_next(v, req_out); rid != 0; rid = win_player_read_next(v, req_out)) {
      if (rid < 0) {
        open.erase(std::remove_if(open.begin(), open.end(), [rid](const PieceRead &r) { return r.rid == -rid; }),
                   open.end());
        continue;
      }
      size_t off = req_out[0] > 0.0 ? (size_t)req_out[0] : 0;
      size_t want = req_out[1] > 0.0 ? (size_t)req_out[1] : 0;
      if (req_logged < 24) {
        ++req_logged;
        vlog("view %d gated req rid=%d off=%zu want=%zu", v->vid, rid, off, want);
      }
      size_t end = off + want < bytes.size() ? off + want : bytes.size();
      open.push_back({rid, off, end < off ? off : end});
    }
    for (size_t i = 0; i < open.size();) {
      PieceRead &r = open[i];
      if (!gate_open && r.off >= gate_lo && r.off < gate_hi) {
        ++i;
        continue;
      }
      size_t limit = (!gate_open && r.off < gate_lo && r.end > gate_lo) ? gate_lo : r.end;
      size_t avail = limit > r.off ? limit - r.off : 0;
      if (avail == 0 && r.off < r.end) {
        ++i;
        continue;
      }
      size_t n = avail < piece ? avail : piece;
      int more = (r.off + n < r.end) ? 1 : 0;
      win_player_read_answer(v, r.rid, n ? bytes.data() + r.off : NULL, (int32_t)n, (double)bytes.size(), more);
      r.off += n;
      if (more) {
        ++i;
      } else {
        open.erase(open.begin() + (ptrdiff_t)i);
      }
    }
  };

  auto log_stream_diag = [](View *v, const char *stage, size_t open_count) {
    WinPlayer *p = v->player;
    uint64_t stream_pos = 0;
    bool io_blocked = false;
    if (p && p->cache && p->stream) {
      EnterCriticalSection(&p->cache->mu);
      stream_pos = p->stream->pos;
      LeaveCriticalSection(&p->cache->mu);
      io_blocked = p->cache->stream_blocked_io(p->stream.Get(), NULL, NULL);
    }
    vlog("view %d streaming diag (%s): ready=%d drawn=%d failed=%d pos=%.1f ahead=%.1f buffering=%d io_paused=%d "
         "stream_pos=%llu io_blocked=%d open_count=%zu",
         v->vid, stage, v->ready, v->drawn, (int)v->failed, v->pos, v->ahead, v->buffering,
         p ? (int)p->io_paused : 0, (unsigned long long)stream_pos, (int)io_blocked, open_count);
  };

  const size_t gate_lo = 600000;
  const size_t gate_hi = 1600000;

  // 4 & 5. Real MF + WARP E2E: run progressive streaming stall/auto-resume (view 40) concurrently with
  //        the paused unbuffered seek's 2.3 s network-delay hold (view 41), then land view 41's seek
  //        after view 40 closes so the !win_player_pacer_thread invariant stays isolated.
  {
    View *v = new View;
    v->vid = 40;
    v->kind = 1;
    CHECK(win_player_init(v, L"video/mp4"));
    views[v->vid] = v;
    win_player_placed(v, 64, 36);
    win_player_set_visible(v, true);
    v->player->cache->start_probe();

    View *v41 = new View;
    v41->vid = 41;
    v41->kind = 1;
    CHECK(win_player_init(v41, L"video/mp4"));
    views[v41->vid] = v41;
    win_player_placed(v41, 64, 36);
    win_player_set_visible(v41, true);
    v41->player->cache->start_probe();

    std::vector<PieceRead> open;
    bool gate_open = false;
    int req_logged = 0;

    std::vector<PieceRead> open41;
    bool gate41_open = false;
    int req41_logged = 0;
    int stage41 = 0;  // 0: wait ready, 1: wait drawn, 2: holding paused seek across 2.3 s delay
    ULONGLONG wait41_start = 0;

    auto step_v41 = [&]() {
      if (v41->failed) return;
      pump_gated(v41, streaming_mp4, open41, gate_lo, gate_hi, gate41_open, 32768, req41_logged);
      if (stage41 == 0 && v41->ready) {
        CHECK(v41->ready == 1 && !v41->failed);
        CHECK(!v41->player->all_bytes && !v41->player->timing.chunks.empty());
        CHECK(v41->ahead >= 2899.0 && v41->ahead < 3000.0 && v41->ahead < v41->dur);
        win_player_control(v41, 1, 0.0);
        stage41 = 1;
      } else if (stage41 == 1 && v41->drawn) {
        win_player_control(v41, 2, 0.0);
        pump_gated(v41, streaming_mp4, open41, gate_lo, gate_hi, gate41_open, 32768, req41_logged);
        CHECK(v41->ready == 1 && v41->drawn == 1 && !v41->playing && !v41->failed && red_at(v41, 60, 12) > 185);
        win_player_control(v41, 3, 3500.0);
        wait41_start = GetTickCount64();
        stage41 = 2;
      }
    };

    ULONGLONG t0 = GetTickCount64();
    while (!v->ready && !v->failed && GetTickCount64() - t0 < 15000) {
      pump_gated(v, streaming_mp4, open, gate_lo, gate_hi, gate_open, 32768, req_logged);
      step_v41();
      Sleep(5);
    }
    if (!v->ready || v->failed) log_stream_diag(v, "wait ready", open.size());
    CHECK(v->ready == 1 && !v->failed);
    CHECK(!v->player->all_bytes && !v->player->timing.chunks.empty());
    CHECK(v->ahead >= 2899.0 && v->ahead < 3000.0 && v->ahead < v->dur);

    win_player_control(v, 1, 0.0);
    t0 = GetTickCount64();
    while (!v->drawn && !v->failed && GetTickCount64() - t0 < 15000) {
      pump_gated(v, streaming_mp4, open, gate_lo, gate_hi, gate_open, 32768, req_logged);
      step_v41();
      Sleep(5);
    }
    if (!v->drawn || v->failed) log_stream_diag(v, "wait drawn", open.size());
    CHECK(v->drawn == 1 && !v->failed && v->player->presented_pts >= 0);

    // Keep chunk 1 gated until real IO blocking triggers io_paused, then hold > 250 ms more.
    t0 = GetTickCount64();
    while (!v->player->io_paused && !v->failed && !v->ended && GetTickCount64() - t0 < 10000) {
      pump_gated(v, streaming_mp4, open, gate_lo, gate_hi, gate_open, 32768, req_logged);
      step_v41();
      Sleep(10);
    }
    if (!v->player->io_paused || v->failed) log_stream_diag(v, "wait io_paused", open.size());
    CHECK(v->player->io_paused && v->buffering == 1 && !v->player->software_only && !v->failed);
    ULONGLONG stall_hold = GetTickCount64();
    while (!v->failed && GetTickCount64() - stall_hold < 250) {
      pump_gated(v, streaming_mp4, open, gate_lo, gate_hi, gate_open, 32768, req_logged);
      step_v41();
      Sleep(10);
    }
    CHECK(v->player->io_paused && v->buffering == 1 && !v->player->software_only && !v->failed);
    if (v->player->presented_pts >= 0) {
      double pres_ms = win_player_position_ms(v->player->presented_pts / 10000000.0, v->dur);
      CHECK(v->pos <= pres_ms + 1.0);
    }

    // Release remaining bytes: must auto-resume, clear buffering, play to ended, reach ahead == dur, green frame.
    gate_open = true;
    t0 = GetTickCount64();
    while (!v->ended && !v->failed && GetTickCount64() - t0 < 15000) {
      pump_gated(v, streaming_mp4, open, gate_lo, gate_hi, gate_open, 65536, req_logged);
      step_v41();
      Sleep(5);
    }
    if (!v->ended || v->failed) log_stream_diag(v, "wait ended", open.size());
    CHECK(!v->failed && v->ended == 1 && !v->player->io_paused && v->buffering == 0);
    CHECK(fabs(v->ahead - v->dur) < 1.0);
    int end_red = red_at(v, 60, 12);
    CHECK(end_red >= 0 && end_red < 150);

    views.erase(v->vid);
    v->closed = true;
    win_player_close(v);
    delete v;

    // Ensure view 41 has reached paused stage 2 (seeking to unbuffered 3.5 s).
    // The pacer thread remains active while view 41 is seeking; !win_player_pacer_thread is
    // asserted below once view 41's seek lands and again after view 41 closes.
    t0 = GetTickCount64();
    while (stage41 < 2 && !v41->failed && GetTickCount64() - t0 < 15000) {
      step_v41();
      Sleep(5);
    }
    if (stage41 < 2 || v41->failed) log_stream_diag(v41, stage41 == 0 ? "wait ready" : "wait drawn", open41.size());
    CHECK(stage41 == 2 && !v41->failed);

    // Finish view 41's paused seek to unbuffered 3.5 s across > 2.3 s network delay.
    while (!v41->failed && GetTickCount64() - wait41_start < 2300) {
      pump_gated(v41, streaming_mp4, open41, gate_lo, gate_hi, gate41_open, 32768, req41_logged);
      Sleep(10);
    }
    if (v41->failed || !v41->player->seeking) log_stream_diag(v41, "wait seek delay", open41.size());
    CHECK(!v41->failed && v41->player->seeking && fabs(v41->pos - 3500.0) < 1.0);

    gate41_open = true;
    t0 = GetTickCount64();
    while ((v41->player->seeking || v41->player->has_pending_seek || v41->player->engine->IsSeeking()) && !v41->failed &&
           GetTickCount64() - t0 < 15000) {
      pump_gated(v41, streaming_mp4, open41, gate_lo, gate_hi, gate41_open, 65536, req41_logged);
      Sleep(5);
    }
    if (v41->failed || v41->player->seeking) log_stream_diag(v41, "wait seek land", open41.size());
    CHECK(!v41->failed && !v41->player->seeking && fabs(v41->pos - 3500.0) < 100.0);
    int seek_red = red_at(v41, 60, 12);
    CHECK(seek_red >= 0 && seek_red < 150);
    CHECK(!win_player_pacer_thread);

    views.erase(v41->vid);
    v41->closed = true;
    win_player_close(v41);
    delete v41;
    pump_ui(NULL, NULL, 0, 0);
    CHECK(!win_player_pacer_thread);
  }
}

// ---------------------------------------------------------------------------
// Progressive streaming: rebuffer hysteresis, two-track sample tables, read-ahead windows, 4 KB answers, and real
// Media Foundation playback fed at a fixed bandwidth.

struct RebufferEngine {
  USHORT rs = MF_MEDIA_ENGINE_READY_HAVE_ENOUGH_DATA;
  bool paused = false;
  int plays = 0, pauses = 0;
  double now_s = 0.0;
  double GetCurrentTime() { return now_s; }
  USHORT GetReadyState() { return rs; }
  BOOL IsEnded() { return FALSE; }
  BOOL IsPaused() { return paused ? TRUE : FALSE; }
  HRESULT Pause() {
    paused = true;
    ++pauses;
    return S_OK;
  }
  HRESULT Play() {
    paused = false;
    ++plays;
    return S_OK;
  }
  HRESULT SetPlaybackRate(double) { return S_OK; }
};

static std::vector<WinChunkSpan> one_second_chunks(uint64_t first_byte, uint64_t bytes, int count, double tail_ms) {
  std::vector<WinChunkSpan> out;
  for (int i = 0; i < count; ++i)
    out.push_back({first_byte + (uint64_t)i * bytes, first_byte + (uint64_t)(i + 1) * bytes, i * 1000.0,
                   i * 1000.0 + tail_ms});
  return out;
}

static void set_cached(WinMediaCache *c, uint64_t a, uint64_t b) {
  EnterCriticalSection(&c->mu);
  c->ranges.clear();
  c->add_range_locked(a, b);
  LeaveCriticalSection(&c->mu);
}

static void check_rebuffer() {
  const uint64_t MB = 1024u * 1024u;
  // Video only: ten 1 MB chunks of one second each. The demuxer waits for a read at 3 MB.
  {
    ReadTest t;
    WinByteStream *s = t.player.stream.Get();
    WinPlayer &p = t.player;
    View &v = t.v;
    RebufferEngine engine;
    v.ready = v.drawn = 1;
    v.dur = 10000.0;
    v.pos = 0.0;
    p.video = p.visible = p.want_play = true;
    p.timing.chunks = one_second_chunks(0, MB, 10, 900.0);
    EnterCriticalSection(&t.cache->mu);
    t.cache->total = (int64_t)(10 * MB);
    s->allow_prefetch = true;
    LeaveCriticalSection(&t.cache->mu);
    set_cached(t.cache, 0, 256 * 1024);
    ComPtr<CountingCallback> cb;
    cb.Attach(new CountingCallback);
    cb->stream = s;
    BYTE bytes[64];
    CHECK(s->Seek(msoBegin, (LONGLONG)(3 * MB), 0, NULL) == S_OK && s->BeginRead(bytes, 64, cb.Get(), NULL) == S_OK);
    EnterCriticalSection(&t.cache->mu);
    s->io_blocked_since = GetTickCount64() - 1000;
    LeaveCriticalSection(&t.cache->mu);

    // Pictures still move: a waiting read ahead and an engine short of future data never stop playback.
    engine.rs = MF_MEDIA_ENGINE_READY_HAVE_METADATA;
    p.last_present_ms = GetTickCount64();
    win_player_io_buffering_on(&v, &engine);
    CHECK(!p.io_paused && engine.pauses == 0);
    // No new picture for the local frame gap (100 ms + 150 ms): stop at once, so the clock does not run on.
    p.last_present_ms = GetTickCount64() - 300;
    win_player_io_buffering_on(&v, &engine);
    CHECK(p.io_paused && p.io_pause_count == 1 && engine.pauses == 1 && engine.paused);
    CHECK(p.io_pause_anchor == 3 * MB && p.io_pause_need_end == 3 * MB + 64);
    // 256 KB, then 1.81 s of media after the playhead, is not enough to start again.
    win_player_io_buffering_on(&v, &engine);
    CHECK(p.io_paused && engine.plays == 0);
    set_cached(t.cache, 0, MB * 19 / 10);
    EnterCriticalSection(&t.cache->mu);
    t.cache->add_range_locked(3 * MB, 3 * MB + 64);
    LeaveCriticalSection(&t.cache->mu);
    win_player_io_buffering_on(&v, &engine);
    CHECK(p.io_paused && engine.plays == 0);
    // 2.45 s after the playhead, but the read the demuxer waits on is still missing: it gives nothing out yet.
    set_cached(t.cache, 0, MB * 5 / 2);
    win_player_io_buffering_on(&v, &engine);
    CHECK(p.io_paused && engine.plays == 0);
    // That read cached, but nothing after it: the demuxer reads on at once and stops again. Wait for 2 s of bytes
    // (at the average rate, 2 MB here) after the read it waits on.
    EnterCriticalSection(&t.cache->mu);
    t.cache->add_range_locked(3 * MB, 3 * MB + 64);
    LeaveCriticalSection(&t.cache->mu);
    win_player_io_buffering_on(&v, &engine);
    CHECK(p.io_paused && engine.plays == 0);
    EnterCriticalSection(&t.cache->mu);
    t.cache->add_range_locked(3 * MB, 5 * MB + 64);
    LeaveCriticalSection(&t.cache->mu);
    CHECK(t.cache->stream_blocked_io(s, NULL, NULL));
    win_player_io_buffering_on(&v, &engine);
    CHECK(!p.io_paused && engine.plays == 1 && p.io_resume_count == 1 && !engine.paused);
    // Before the first picture (and for audio) the engine's ready state decides.
    set_cached(t.cache, 0, 256 * 1024);  // nothing a restart could go on with
    v.drawn = 0;
    p.last_present_ms = GetTickCount64() - 5000;
    engine.rs = MF_MEDIA_ENGINE_READY_HAVE_FUTURE_DATA;
    win_player_io_buffering_on(&v, &engine);
    CHECK(!p.io_paused);
    engine.rs = MF_MEDIA_ENGINE_READY_HAVE_CURRENT_DATA;
    win_player_io_buffering_on(&v, &engine);
    CHECK(p.io_paused && p.io_pause_count == 2);
    CHECK(s->Close() == S_OK && WaitForSingleObject(cb->done, 5000) == WAIT_OBJECT_0);
  }
  // The picture was held at 2000 ms while the engine's clock ran on to 3400 ms: the margin counts from the clock, or
  // playback starts again into frames the engine then drops as late.
  {
    ReadTest t;
    WinPlayer &p = t.player;
    View &v = t.v;
    RebufferEngine engine;
    v.ready = v.drawn = 1;
    v.dur = 10000.0;
    v.pos = 2000.0;
    engine.now_s = 3.4;
    engine.paused = true;
    p.video = p.visible = p.want_play = p.io_paused = true;
    p.io_pause_anchor = 2 * MB;
    p.io_pause_need_end = 2 * MB + 256 * 1024;
    p.timing.chunks = one_second_chunks(0, MB, 10, 900.0);
    EnterCriticalSection(&t.cache->mu);
    t.cache->total = (int64_t)(10 * MB);
    LeaveCriticalSection(&t.cache->mu);
    set_cached(t.cache, 0, 5 * MB);  // 4.9 s: enough from the picture, not from the clock
    win_player_io_buffering_on(&v, &engine);
    CHECK(p.io_paused && engine.plays == 0);
    EnterCriticalSection(&t.cache->mu);
    p.stream->last_io_blocked_ms = GetTickCount64();
    LeaveCriticalSection(&t.cache->mu);
    set_cached(t.cache, 0, MB * 56 / 10);  // 5.54 s
    win_player_io_buffering_on(&v, &engine);
    CHECK(!p.io_paused && engine.plays == 1 && p.stream->last_io_blocked_ms == 0);
  }
  // 80 Mbit/s: 2 s of media (20 MB) is more than read-ahead ever brings in. Starting from nothing cached, answering
  // every read it asks for, playback must start once the read-ahead window stops growing.
  {
    ReadTest t;
    WinByteStream *s = t.player.stream.Get();
    WinPlayer &p = t.player;
    View &v = t.v;
    RebufferEngine engine;
    const uint64_t big = 10 * MB;
    v.ready = v.drawn = 1;
    v.dur = 10000.0;
    engine.paused = true;
    p.video = p.visible = p.want_play = p.io_paused = true;
    p.timing.chunks = one_second_chunks(0, big, 10, 900.0);
    EnterCriticalSection(&t.cache->mu);
    t.cache->total = (int64_t)(10 * big);
    s->allow_prefetch = true;
    LeaveCriticalSection(&t.cache->mu);
    std::vector<uint8_t> zeros(WinMediaCache::kMaxChunk, 0);
    int rounds = 0;
    uint64_t fed = 0;
    for (; rounds < 20 && p.io_paused; ++rounds) {
      win_player_io_buffering_on(&v, &engine);
      int asked = 0;
      for (int rid = t.next(); rid != 0; rid = t.next()) {
        if (rid < 0) continue;
        size_t n = (size_t)t.request[1];
        REQUIRE(n <= zeros.size());
        win_player_read_answer(&t.v, rid, zeros.data(), (int32_t)n, (double)(10 * big), 0);
        fed += n;
        ++asked;
      }
      if (!asked && p.io_paused) break;
    }
    vlog("80 Mbit/s restart: %d rounds, %llu bytes fed, paused %d", rounds, (unsigned long long)fed, (int)p.io_paused);
    CHECK(!p.io_paused && engine.plays == 1 && fed <= WinMediaCache::kReadAhead + WinMediaCache::kStreamChunk);
  }
  // The first play asks the restart's own question: at 80 Mbit/s a full read-ahead window lets it play.
  {
    ReadTest t;
    WinPlayer &p = t.player;
    View &v = t.v;
    v.ready = 1;
    v.dur = 10000.0;
    p.video = true;
    p.timing.chunks = one_second_chunks(0, 10 * MB, 10, 900.0);
    EnterCriticalSection(&t.cache->mu);
    t.cache->total = (int64_t)(100 * MB);
    LeaveCriticalSection(&t.cache->mu);
    set_cached(t.cache, 0, MB);
    CHECK(win_player_start_waits(&v));
    set_cached(t.cache, 0, WinMediaCache::kReadAhead);
    CHECK(!win_player_start_waits(&v));
  }
  // No sample table (WebM, fragmented MP4, MP3): a stop 3 MB in waits for 1.5 MB after where it stopped, not after
  // where an earlier stop did.
  {
    ReadTest t;
    WinByteStream *s = t.player.stream.Get();
    WinPlayer &p = t.player;
    View &v = t.v;
    RebufferEngine engine;
    v.ready = v.drawn = 1;
    v.dur = 10000.0;
    p.video = p.visible = p.want_play = true;
    EnterCriticalSection(&t.cache->mu);
    t.cache->total = (int64_t)(10 * MB);
    LeaveCriticalSection(&t.cache->mu);
    set_cached(t.cache, 0, 3 * MB);
    ComPtr<CountingCallback> cb;
    cb.Attach(new CountingCallback);
    cb->stream = s;
    BYTE bytes[64];
    CHECK(s->Seek(msoBegin, (LONGLONG)(3 * MB), 0, NULL) == S_OK && s->BeginRead(bytes, 64, cb.Get(), NULL) == S_OK);
    p.last_present_ms = GetTickCount64() - 1000;
    win_player_io_buffering_on(&v, &engine);
    CHECK(p.io_paused && p.io_pause_count == 1 && p.io_pause_anchor == 3 * MB);
    int rid = t.next();
    REQUIRE(rid > 0 && t.request[0] == (double)(3 * MB));
    std::vector<uint8_t> zeros((size_t)t.request[1], 0);
    win_player_read_answer(&t.v, rid, zeros.data(), (int32_t)zeros.size(), (double)(10 * MB), 0);
    CHECK(WaitForSingleObject(cb->done, 5000) == WAIT_OBJECT_0 && !t.cache->stream_blocked_io(s, NULL, NULL));
    win_player_io_buffering_on(&v, &engine);
    CHECK(p.io_paused && engine.plays == 0);  // 256 KB after the stop
    set_cached(t.cache, 0, 4 * MB + MB / 2);
    win_player_io_buffering_on(&v, &engine);
    CHECK(!p.io_paused && engine.plays == 1);
  }
  // The read playback stopped for was cancelled (a seek): it no longer holds the restart back.
  {
    ReadTest t;
    WinByteStream *s = t.player.stream.Get();
    WinPlayer &p = t.player;
    View &v = t.v;
    RebufferEngine engine;
    v.ready = v.drawn = 1;
    v.dur = 10000.0;
    engine.paused = true;
    p.video = p.visible = p.want_play = p.io_paused = true;
    p.timing.chunks = one_second_chunks(0, MB, 10, 900.0);
    p.io_pause_anchor = 7 * MB;
    p.io_pause_need_end = 7 * MB + 64;
    EnterCriticalSection(&t.cache->mu);
    t.cache->total = (int64_t)(10 * MB);
    s->pos = MB;
    LeaveCriticalSection(&t.cache->mu);
    set_cached(t.cache, 0, 4 * MB);
    win_player_io_buffering_on(&v, &engine);
    CHECK(!p.io_paused && engine.plays == 1);
  }
  // Unknown length, nothing waiting and nothing in flight: only playing makes the demuxer ask for more.
  {
    ReadTest t;
    WinPlayer &p = t.player;
    View &v = t.v;
    RebufferEngine engine;
    v.ready = v.drawn = 1;
    engine.paused = true;
    p.video = p.visible = p.want_play = p.io_paused = true;
    p.io_pause_since = GetTickCount64();
    EnterCriticalSection(&t.cache->mu);
    t.cache->given = 256.0 * 1024.0;
    LeaveCriticalSection(&t.cache->mu);
    set_cached(t.cache, 0, 256 * 1024);
    win_player_io_buffering_on(&v, &engine);
    CHECK(!p.io_paused && engine.plays == 1);
  }
  // B-frames stored one sample per chunk: chunk times out of byte order become non-decreasing, and the buffered time
  // only grows as chunks arrive and never claims a frame not cached.
  {
    const double t_ms[] = {0, 100, 33, 67, 200, 133, 167};
    std::vector<WinChunkSpan> chunks;
    for (int i = 0; i < 7; ++i) chunks.push_back({(uint64_t)i * 1000, (uint64_t)(i + 1) * 1000, t_ms[i], t_ms[i]});
    win_chunks_monotonic(chunks);
    const double safe[] = {0, 33, 67, 100, 133, 167, 200};
    REQUIRE(chunks.size() == 7);
    for (int i = 0; i < 7; ++i) {
      CHECK(chunks[i].end_ms == safe[i] && chunks[i].start_ms <= chunks[i].end_ms);
      if (i > 0) CHECK(chunks[i].start_ms >= chunks[i - 1].end_ms);
    }
    WinMediaCache *c = new WinMediaCache(115);
    EnterCriticalSection(&c->mu);
    c->total = 7000;
    double last = -1;
    for (int k = 1; k <= 7; ++k) {
      c->add_range_locked(0, (uint64_t)k * 1000);
      double at = win_player_track_buffered_locked(c, chunks, 0.0, 300.0, NULL);
      double truth = 1e9;  // the earliest frame not cached yet
      for (int i = k; i < 7; ++i) truth = (std::min)(truth, t_ms[i]);
      CHECK(at >= last && (k == 7 || at <= truth));
      last = at;
    }
    LeaveCriticalSection(&c->mu);
    c->close();
    c->release();
    std::vector<WinChunkSpan> wild = {{0, 10, 3000, 3900}, {10, 20, 0, 900}};  // 3 s back: no table
    win_chunks_monotonic(wild);
    CHECK(wild.empty());
  }
  // The demuxer's headroom stays inside the file (a file smaller than the least headroom included) and read-ahead.
  {
    const uint64_t KB = 1024;
    CHECK(win_player_reader_need(0, 0, (int64_t)(128 * KB), 5000.0) == 128 * KB);  // smaller than kChunk
    CHECK(win_player_reader_need(64 * KB, 96 * KB, (int64_t)(128 * KB), 5000.0) == 128 * KB);
    CHECK(win_player_reader_need(MB, MB + 64, (int64_t)(10 * MB), 10000.0) == MB + 64 + 2 * MB);
    CHECK(win_player_reader_need(MB, MB + 64, (int64_t)(10 * MB), 1e9) == MB + 64 + WinMediaCache::kChunk);
    CHECK(win_player_reader_need(MB, MB + 64, (int64_t)(100 * MB), 10000.0) == MB + 64 + WinMediaCache::kReadAhead / 2);
    CHECK(win_player_reader_need(9 * MB, 10 * MB - 1, (int64_t)(10 * MB), 10000.0) == 10 * MB);
  }
  // No false playback: the progress stops at the next frame not yet presented.
  {
    ULONGLONG now = GetTickCount64();
    WinFrameTiming vfr;
    vfr.pts_ms = {0, 100, 200, 2200, 2300};
    vfr.max_gap_ms = 2000;
    vfr.last_ms = 2300;
    CHECK(win_player_pos_limit(100, vfr, now, now) == 200);
    CHECK(win_player_pos_limit(200, vfr, now, now) == 2200);  // a 2 s still frame plays out
    CHECK(isinf(win_player_pos_limit(2300, vfr, now, now)));  // the last frame: nothing is missing
    WinFrameTiming uniform;  // a uniform timeline keeps no pts_ms
    uniform.max_gap_ms = 100;
    uniform.last_ms = 4900;
    CHECK(win_player_pos_limit(500, uniform, now, now) == 600);
    CHECK(win_player_pos_limit(4850, uniform, now, now) == 4900);
    CHECK(isinf(win_player_pos_limit(4900, uniform, now, now)));
    WinFrameTiming none;
    CHECK(win_player_pos_limit(500, none, now - 100, now) == 500 + WinPlayer::kIoFrameStarveMs);
    CHECK(win_player_pos_limit(500, none, now - 300, now) == 500);
  }
  // Short waits each too short to see (a slightly slow download): a frame 50 ms late stops playback at once.
  {
    ReadTest t;
    WinByteStream *s = t.player.stream.Get();
    WinPlayer &p = t.player;
    View &v = t.v;
    RebufferEngine engine;
    v.ready = v.drawn = 1;
    v.dur = 10000.0;
    p.video = p.visible = p.want_play = true;
    p.timing.chunks = one_second_chunks(0, MB, 10, 900.0);
    for (int i = 0; i < 100; ++i) p.timing.pts_ms.push_back(i * 100.0);
    p.presented_pts = 1000000;  // 100 ms, the next frame at 200 ms
    EnterCriticalSection(&t.cache->mu);
    t.cache->total = (int64_t)(10 * MB);
    s->pos = 600 * 1024;
    s->last_io_blocked_ms = GetTickCount64() - 100;
    LeaveCriticalSection(&t.cache->mu);
    set_cached(t.cache, 0, 600 * 1024);
    p.last_present_ms = GetTickCount64() - 200;
    engine.now_s = 0.24;  // 40 ms late: not yet
    win_player_io_buffering_on(&v, &engine);
    CHECK(!p.io_paused);
    engine.now_s = 0.26;
    win_player_io_buffering_on(&v, &engine);
    CHECK(p.io_paused && p.io_pause_count == 1 && p.io_pause_anchor == 600 * 1024 && p.io_pause_need_end == 600 * 1024);
    // Without any recent wait a late frame is the decoder's, not the network's: no stop.
    p.io_paused = false;
    EnterCriticalSection(&t.cache->mu);
    s->last_io_blocked_ms = GetTickCount64() - 2000;
    LeaveCriticalSection(&t.cache->mu);
    win_player_io_buffering_on(&v, &engine);
    CHECK(!p.io_paused && p.io_pause_count == 1);
    // Late and recent waits, but a restart would already go ahead (2 s after the clock, room after the demuxer):
    // stopping now would wait for an answer that never comes.
    EnterCriticalSection(&t.cache->mu);
    s->last_io_blocked_ms = GetTickCount64() - 100;
    LeaveCriticalSection(&t.cache->mu);
    set_cached(t.cache, 0, 4 * MB);
    win_player_io_buffering_on(&v, &engine);
    CHECK(!p.io_paused && p.io_pause_count == 1);
    // The last frame shown, long after its time: nothing is missing.
    set_cached(t.cache, 0, 600 * 1024);
    p.presented_pts = 99000000;  // 9900 ms, the last frame
    p.last_present_ms = GetTickCount64() - 1000;
    engine.now_s = 9.99;
    win_player_io_buffering_on(&v, &engine);
    CHECK(!p.io_paused && p.io_pause_count == 1);
  }
  // A single slow check interval (>= late_idle) defers pausing once so a frame tick can run;
  // a fast follow-up or consecutive slow checks must still pause.
  {
    ReadTest t;
    WinByteStream *s = t.player.stream.Get();
    WinPlayer &p = t.player;
    View &v = t.v;
    RebufferEngine engine;
    v.ready = v.drawn = 1;
    v.dur = 10000.0;
    p.video = p.visible = p.want_play = true;
    p.timing.chunks = one_second_chunks(0, MB, 10, 900.0);
    for (int i = 0; i < 100; ++i) p.timing.pts_ms.push_back(i * 100.0);
    p.presented_pts = 1000000;  // 100 ms, next frame 200 ms -> late_idle = 150 ms
    EnterCriticalSection(&t.cache->mu);
    t.cache->total = (int64_t)(10 * MB);
    s->pos = 600 * 1024;
    s->last_io_blocked_ms = GetTickCount64() - 100;
    LeaveCriticalSection(&t.cache->mu);
    set_cached(t.cache, 0, 600 * 1024);
    engine.now_s = 0.26;

    // 1. First pass after a 200 ms check gap does not pause yet; fast next pass with no new frame pauses.
    ULONGLONG now = GetTickCount64();
    p.last_io_check_ms = now - 200;
    p.last_present_ms = now - 250;
    win_player_io_buffering_on(&v, &engine);
    CHECK(!p.io_paused && p.io_pause_skipped && p.io_pause_count == 0);
    win_player_io_buffering_on(&v, &engine);
    CHECK(p.io_paused && !p.io_pause_skipped && p.io_pause_count == 1);

    // 2. Consecutive slow check intervals (>= 150 ms each) skip at most once and pause on the second.
    p.io_paused = false;
    p.io_pause_skipped = false;
    p.io_pause_count = 0;
    engine.paused = false;
    engine.pauses = 0;
    now = GetTickCount64();
    p.last_io_check_ms = now - 200;
    p.last_present_ms = now - 250;
    EnterCriticalSection(&t.cache->mu);
    s->last_io_blocked_ms = now - 100;
    LeaveCriticalSection(&t.cache->mu);
    win_player_io_buffering_on(&v, &engine);
    CHECK(!p.io_paused && p.io_pause_skipped && p.io_pause_count == 0);
    now = GetTickCount64();
    p.last_io_check_ms = now - 200;
    p.last_present_ms = now - 450;
    win_player_io_buffering_on(&v, &engine);
    CHECK(p.io_paused && !p.io_pause_skipped && p.io_pause_count == 1 && engine.pauses == 1);

    // 3. A non-starved pass resets the skip flag so a later isolated slow interval skips once again.
    p.io_paused = false;
    p.io_pause_skipped = false;
    p.io_pause_count = 0;
    engine.paused = false;
    engine.pauses = 0;
    now = GetTickCount64();
    p.last_io_check_ms = now - 200;
    p.last_present_ms = now - 250;
    EnterCriticalSection(&t.cache->mu);
    s->last_io_blocked_ms = now - 100;
    LeaveCriticalSection(&t.cache->mu);
    win_player_io_buffering_on(&v, &engine);
    CHECK(!p.io_paused && p.io_pause_skipped && p.io_pause_count == 0);
    p.last_present_ms = GetTickCount64();
    win_player_io_buffering_on(&v, &engine);
    CHECK(!p.io_paused && !p.io_pause_skipped && p.io_pause_count == 0);
    now = GetTickCount64();
    p.last_io_check_ms = now - 200;
    p.last_present_ms = now - 250;
    win_player_io_buffering_on(&v, &engine);
    CHECK(!p.io_paused && p.io_pause_skipped && p.io_pause_count == 0);
    vlog("io pause single-stall guard: ok");
  }
  // The local frame gap, not the longest one anywhere in the video, sets the starve period.
  {
    WinPlayer p;
    p.timing.pts_ms = {0, 100, 200, 300, 2300, 2400};
    p.timing.max_gap_ms = 2000;
    p.presented_pts = 1000000;  // 100 ms
    CHECK(win_player_starve_ms(&p) == WinPlayer::kIoFrameStarveMs);
    p.presented_pts = 3000000;  // 300 ms, the next picture 2 s later
    CHECK(win_player_starve_ms(&p) == 2150);
    p.timing.pts_ms.clear();
    p.timing.max_gap_ms = 100;
    CHECK(win_player_starve_ms(&p) == WinPlayer::kIoFrameStarveMs);
  }
  // Audio stored apart from video: buffered time is the least of both tracks, and audio holds the restart back.
  {
    ReadTest t;
    WinByteStream *s = t.player.stream.Get();
    WinPlayer &p = t.player;
    View &v = t.v;
    RebufferEngine engine;
    v.ready = v.drawn = 1;
    v.dur = 5000.0;
    p.video = p.visible = p.want_play = p.io_paused = true;
    p.timing.chunks = one_second_chunks(0, MB, 5, 900.0);
    p.timing.audio_chunks = one_second_chunks(5 * MB, 100 * 1024, 5, 980.0);
    EnterCriticalSection(&t.cache->mu);
    t.cache->total = (int64_t)(5 * MB + 500 * 1024);
    LeaveCriticalSection(&t.cache->mu);
    set_cached(t.cache, 0, 5 * MB);
    CHECK(win_player_buffered_ms(&v) == 0.0);
    CHECK(s->play_off[0] == 0 && s->play_off[1] == 5 * MB);
    win_player_io_buffering_on(&v, &engine);
    CHECK(p.io_paused && engine.plays == 0);
    EnterCriticalSection(&t.cache->mu);
    t.cache->add_range_locked(5 * MB, 5 * MB + 250 * 1024);
    LeaveCriticalSection(&t.cache->mu);
    double both = win_player_buffered_ms(&v);
    CHECK(fabs(both - 2490.0) < 1.0);
    win_player_io_buffering_on(&v, &engine);
    CHECK(!p.io_paused && engine.plays == 1);
    // The video track alone, fully cached through its last chunk, has the whole duration.
    p.timing.audio_chunks.clear();
    CHECK(win_player_buffered_ms(&v) == v.dur);
  }
  // Chunk lookups use binary search on byte and time order and stop at the first hole.
  {
    WinMediaCache *c = new WinMediaCache(112);
    std::vector<WinChunkSpan> chunks = one_second_chunks(1000, 1000, 2000, 900.0);
    EnterCriticalSection(&c->mu);
    c->total = 3000000;
    c->add_range_locked(1000, 1500500);  // through 1499 full chunks and half of the next
    uint64_t off = 0;
    double at = win_player_track_buffered_locked(c, chunks, 0.0, 2000000.0, &off);
    CHECK(off == 1000 && fabs(at - (1499000.0 + 450.0)) < 0.01);
    at = win_player_track_buffered_locked(c, chunks, 1700000.0, 2000000.0, &off);
    CHECK(off == 1701000 && at == 1700000.0);
    LeaveCriticalSection(&c->mu);
    c->close();
    c->release();
  }
}

// Answers every read asked for with zeros, then checks again, until playback restarts or nothing more is asked.
static int feed_until_resumed(ReadTest &t, RebufferEngine &engine, uint64_t total, uint64_t &fed) {
  std::vector<uint8_t> zeros(WinMediaCache::kMaxChunk, 0);
  int rounds = 0;
  for (; rounds < 40 && t.player.io_paused; ++rounds) {
    win_player_io_buffering_on(&t.v, &engine);
    int asked = 0;
    for (int rid = t.next(); rid != 0; rid = t.next()) {
      if (rid < 0) continue;
      size_t n = (size_t)t.request[1];
      if (n > zeros.size()) return -1;
      win_player_read_answer(&t.v, rid, zeros.data(), (int32_t)n, (double)total, 0);
      fed += n;
      ++asked;
    }
    if (!asked && t.player.io_paused) break;
  }
  return rounds;
}

static uint64_t cached_end_at(WinMediaCache *c, uint64_t off) {
  EnterCriticalSection(&c->mu);
  uint64_t end = c->cached_end_locked(off);
  LeaveCriticalSection(&c->mu);
  return end;
}

// A restart waits for a whole read-ahead window cached from each playhead: read-ahead must bring in exactly that, even
// when the playhead is just after the demuxer's position.
static void check_play_windows() {
  const uint64_t MB = 1024u * 1024u;
  // 80 Mbit/s faststart: the demuxer stopped at the end of a 16 KB moov, the first sample 8 bytes later. 2 s of media
  // (20 MB) is more than read-ahead brings in, so only a full window from the first sample lets it play.
  {
    ReadTest t;
    WinByteStream *s = t.player.stream.Get();
    WinPlayer &p = t.player;
    View &v = t.v;
    RebufferEngine engine;
    const uint64_t first = 16392, big = 10 * MB, total = first + 10 * big;
    v.ready = v.drawn = 1;
    v.dur = 10000.0;
    engine.paused = true;
    p.video = p.visible = p.want_play = p.io_paused = true;
    p.timing.chunks = one_second_chunks(first, big, 10, 900.0);
    EnterCriticalSection(&t.cache->mu);
    t.cache->total = (int64_t)total;
    s->pos = 16384;
    s->allow_prefetch = true;
    LeaveCriticalSection(&t.cache->mu);
    uint64_t fed = 0;
    int rounds = feed_until_resumed(t, engine, total, fed);
    uint64_t end = cached_end_at(t.cache, first);
    vlog("80 Mbit/s faststart start: %d rounds, %llu bytes fed, cached to %llu, paused %d", rounds,
         (unsigned long long)fed, (unsigned long long)end, (int)p.io_paused);
    CHECK(rounds >= 0 && end >= first + WinMediaCache::kReadAhead);
    CHECK(!p.io_paused && engine.plays == 1);
  }
  // 20 Mbit/s with a 3.8 MB moov first: the first sample is under half a window past the demuxer's position, and the
  // window from the position alone leaves 4.2 MB (1.7 s) after it.
  {
    ReadTest t;
    WinByteStream *s = t.player.stream.Get();
    WinPlayer &p = t.player;
    View &v = t.v;
    RebufferEngine engine;
    const uint64_t first = 3984588, sec = 5 * MB / 2, total = first + 10 * sec;
    v.ready = v.drawn = 1;
    v.dur = 10000.0;
    engine.paused = true;
    p.video = p.visible = p.want_play = p.io_paused = true;
    p.timing.chunks = one_second_chunks(first, sec, 10, 900.0);
    EnterCriticalSection(&t.cache->mu);
    t.cache->total = (int64_t)total;
    s->pos = 0;
    s->allow_prefetch = true;
    LeaveCriticalSection(&t.cache->mu);
    uint64_t fed = 0;
    int rounds = feed_until_resumed(t, engine, total, fed);
    uint64_t end = cached_end_at(t.cache, first);
    vlog("20 Mbit/s 3.8 MB moov start: %d rounds, %llu bytes fed, cached to %llu, paused %d", rounds,
         (unsigned long long)fed, (unsigned long long)end, (int)p.io_paused);
    CHECK(rounds >= 0 && end >= first + 2 * sec);
    CHECK(!p.io_paused && engine.plays == 1);
  }
  // Play pressed while paused (or a seek landing while playing) at 3 s with 256 KB after it cached: it waits for
  // 2 s of media like the first play, with read-ahead going even where a scrub left it off, then plays.
  {
    ReadTest t;
    WinByteStream *s = t.player.stream.Get();
    WinPlayer &p = t.player;
    View &v = t.v;
    RebufferEngine engine;
    const uint64_t total = 10 * MB;
    v.ready = v.drawn = 1;
    v.dur = 10000.0;
    v.pos = 3000.0;
    engine.paused = true;
    engine.now_s = 3.0;
    p.video = p.visible = p.want_play = true;
    p.timing.chunks = one_second_chunks(0, MB, 10, 900.0);
    EnterCriticalSection(&t.cache->mu);
    t.cache->total = (int64_t)total;
    s->pos = 3 * MB;
    s->allow_prefetch = false;
    LeaveCriticalSection(&t.cache->mu);
    set_cached(t.cache, 0, 3 * MB + 256 * 1024);
    CHECK(win_player_start_waits(&v));
    CHECK(s->allow_prefetch);
    EnterCriticalSection(&t.cache->mu);
    bool asked = !t.cache->active_reads.empty();
    LeaveCriticalSection(&t.cache->mu);
    CHECK(asked);
    win_player_enter_start_wait(&v);
    CHECK(p.io_paused && p.io_start_waits == 1 && p.io_pause_anchor == 3 * MB && engine.plays == 0);
    uint64_t fed = 0;
    int rounds = feed_until_resumed(t, engine, total, fed);
    vlog("paused play at 3 s: %d rounds, %llu bytes fed, paused %d", rounds, (unsigned long long)fed, (int)p.io_paused);
    CHECK(rounds >= 0 && !p.io_paused && engine.plays == 1 && cached_end_at(t.cache, 3 * MB) >= 5 * MB);
    // 3 s cached after the playhead, or the very end: no wait.
    set_cached(t.cache, 0, 6 * MB);
    CHECK(!win_player_start_waits(&v));
    set_cached(t.cache, 0, 3 * MB);
    v.pos = 9980.0;
    CHECK(!win_player_start_waits(&v));
  }
}

static void check_stream_windows() {
  const uint64_t SC = WinMediaCache::kStreamChunk;
  // Read-ahead left behind by a demuxer that moved without cancelling (old windows) is dropped once the playhead's
  // offsets are known, so the new window gets both slots.
  {
    ReadTest t;
    WinByteStream *s = t.player.stream.Get();
    EnterCriticalSection(&t.cache->mu);
    t.cache->total = (int64_t)(20 * SC);
    s->allow_prefetch = true;
    CHECK(t.cache->prefetch_ahead_locked(s, 0));
    LeaveCriticalSection(&t.cache->mu);
    int a = t.next(), b = t.next();
    CHECK(a > 0 && b > a && t.next() == 0);
    CHECK(s->Seek(msoBegin, (LONGLONG)(12 * SC), 0, NULL) == S_OK);
    EnterCriticalSection(&t.cache->mu);
    t.cache->notify_pending = false;
    // Without playhead offsets nothing is pruned: the old reads only no longer count against the new window.
    CHECK(t.cache->prefetch_ahead_locked(s, 12 * SC));
    CHECK(t.cache->active_reads.count(a) == 1 && t.cache->active_reads.size() == 3);
    LeaveCriticalSection(&t.cache->mu);
    int c = t.next();
    CHECK(c > b && t.request[0] == (double)(12 * SC) && t.next() == 0);  // kMaxOwnerInFlight
    EnterCriticalSection(&t.cache->mu);
    s->play_off[0] = 12 * SC;
    t.cache->notify_pending = false;
    CHECK(t.cache->prefetch_ahead_locked(s, 12 * SC));
    LeaveCriticalSection(&t.cache->mu);
    int x = t.next(), y = t.next();
    CHECK((x == -a && y == -b) || (x == -b && y == -a));
    int d = t.next();
    CHECK(d > c && t.request[0] == (double)(13 * SC) && t.next() == 0);
  }
  // A miss on a playback stream asks for a whole stream piece and the read-ahead behind it.
  {
    ReadTest t;
    WinByteStream *s = t.player.stream.Get();
    EnterCriticalSection(&t.cache->mu);
    t.cache->total = (int64_t)(20 * SC);
    s->allow_prefetch = true;
    LeaveCriticalSection(&t.cache->mu);
    ComPtr<CountingCallback> cb;
    cb.Attach(new CountingCallback);
    cb->stream = s;
    BYTE bytes[4096];
    CHECK(s->BeginRead(bytes, sizeof bytes, cb.Get(), NULL) == S_OK);
    int a = t.next();
    CHECK(a > 0 && t.request[0] == 0 && t.request[1] == (double)SC);
    int b = t.next();
    CHECK(b > a && t.request[0] == (double)SC && t.request[1] == (double)SC && t.next() == 0);
    CHECK(s->Close() == S_OK && WaitForSingleObject(cb->done, 5000) == WAIT_OBJECT_0);
  }
  // The app answers in 4 KB pieces: the view is told at most every 100 ms, not 256 times.
  {
    ReadTest t;
    WinByteStream *s = t.player.stream.Get();
    t.v.ready = 1;
    t.v.dur = 10000.0;
    EnterCriticalSection(&t.cache->mu);
    t.cache->total = (int64_t)(20 * SC);
    s->allow_prefetch = true;
    CHECK(t.cache->prefetch_ahead_locked(s, 0));
    LeaveCriticalSection(&t.cache->mu);
    int rid = t.next();
    CHECK(rid > 0);
    std::vector<uint8_t> piece(4096, 0x5a);
    int before = t.v.stood_calls;
    ULONGLONG t0 = GetTickCount64();
    for (int i = 0; i < 256; ++i) win_player_read_answer(&t.v, rid, piece.data(), 4096, (double)(20 * SC), 1);
    ULONGLONG spent = GetTickCount64() - t0;
    int told = t.v.stood_calls - before;
    vlog("4 KB answers: 256 pieces in %llu ms told the view %d times", (unsigned long long)spent, told);
    CHECK(told >= 1 && (told <= 8 || spent >= 50));
    CHECK(t.v.given == 256.0 * 4096.0);
    win_player_read_answer(&t.v, rid, NULL, 0, (double)(20 * SC), 0);  // the end of a read is always told
    CHECK(t.v.stood_calls == before + told + 1);
  }
}

// Media of `gops` seconds from playcheck-bframes.mp4's two 1 s GOPs (red, green, red, ...), each sample grown by an
// H.264 filler-data NAL unit to `gop_bytes` per GOP, one chunk per GOP. faststart puts the moov before the mdat.
static std::vector<uint8_t> make_long_mp4(const std::vector<uint8_t> &src, int gops, size_t gop_bytes, bool faststart,
                                          size_t &first_chunk_out, size_t &moov_off_out) {
  auto put_u32 = [](uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v & 0xFF);
  };
  auto push_u32 = [](std::vector<uint8_t> &dst, uint32_t v) {
    dst.push_back((uint8_t)(v >> 24));
    dst.push_back((uint8_t)(v >> 16));
    dst.push_back((uint8_t)(v >> 8));
    dst.push_back((uint8_t)(v & 0xFF));
  };
  auto push_box_hdr = [&](std::vector<uint8_t> &dst, uint32_t sz, const char tag[4]) {
    push_u32(dst, sz);
    dst.insert(dst.end(), tag, tag + 4);
  };
  const size_t moov_off = 3343, moov_len = 994;
  const size_t stbl_rel = 401, stbl_end = 933;
  const size_t stsd_rel = 409, stts_rel = 601, ctts_rel = 649, stsz_rel = 813;
  if (src.size() != 4337 || memcmp(src.data() + moov_off + 4, "moov", 4) != 0) return {};
  const uint8_t *moov = src.data() + moov_off;
  std::vector<uint32_t> cto, ssz(20);
  for (uint32_t e = 0, n = mp4_u32(moov + ctts_rel + 12); e < n; ++e)
    for (uint32_t k = 0; k < mp4_u32(moov + ctts_rel + 16 + (size_t)e * 8u) && cto.size() < 20; ++k)
      cto.push_back(mp4_u32(moov + ctts_rel + 20 + (size_t)e * 8u));
  std::vector<size_t> sample_off(20);
  size_t at = 48;
  for (size_t i = 0; i < 20; ++i) {
    ssz[i] = mp4_u32(moov + stsz_rel + 20 + i * 4u);
    sample_off[i] = at;
    at += ssz[i];
  }
  if (cto.size() != 20 || at != moov_off) return {};

  // Samples: the original bytes, then one filler NAL (length, type 12, 0xFF..., rbsp trailing bits).
  std::vector<std::vector<uint8_t>> gop_data(2);
  std::vector<uint32_t> big(20);
  for (int g = 0; g < 2; ++g) {
    size_t orig = 0;
    for (int i = 0; i < 10; ++i) orig += ssz[g * 10 + i];
    size_t filler = gop_bytes > orig ? (gop_bytes - orig) / 10 : 0;
    if (filler < 6) filler = 6;
    for (int i = 0; i < 10; ++i) {
      size_t k = (size_t)g * 10 + (size_t)i;
      auto &d = gop_data[g];
      d.insert(d.end(), src.begin() + (ptrdiff_t)sample_off[k], src.begin() + (ptrdiff_t)(sample_off[k] + ssz[k]));
      push_u32(d, (uint32_t)(filler - 4));
      d.push_back(0x0C);
      d.insert(d.end(), filler - 6, 0xFF);
      d.push_back(0x80);
      big[k] = ssz[k] + (uint32_t)filler;
    }
  }
  const uint32_t count = (uint32_t)gops * 10u;
  auto build_moov = [&](size_t data_start) {
    std::vector<uint8_t> body;
    body.insert(body.end(), moov + stsd_rel, moov + stts_rel);
    push_box_hdr(body, 24u, "stts");
    push_u32(body, 0u);
    push_u32(body, 1u);
    push_u32(body, count);
    push_u32(body, 1024u);
    push_box_hdr(body, 16u + 4u * (uint32_t)gops, "stss");
    push_u32(body, 0u);
    push_u32(body, (uint32_t)gops);
    for (int g = 0; g < gops; ++g) push_u32(body, (uint32_t)g * 10u + 1u);
    push_box_hdr(body, 16u + 8u * count, "ctts");
    push_u32(body, 0u);
    push_u32(body, count);
    for (int g = 0; g < gops; ++g)
      for (int i = 0; i < 10; ++i) {
        push_u32(body, 1u);
        push_u32(body, cto[(size_t)(g % 2) * 10 + (size_t)i]);
      }
    push_box_hdr(body, 28u, "stsc");
    push_u32(body, 0u);
    push_u32(body, 1u);
    push_u32(body, 1u);
    push_u32(body, 10u);
    push_u32(body, 1u);
    push_box_hdr(body, 20u + 4u * count, "stsz");
    push_u32(body, 0u);
    push_u32(body, 0u);
    push_u32(body, count);
    for (int g = 0; g < gops; ++g)
      for (int i = 0; i < 10; ++i) push_u32(body, big[(size_t)(g % 2) * 10 + (size_t)i]);
    push_box_hdr(body, 16u + 4u * (uint32_t)gops, "stco");
    push_u32(body, 0u);
    push_u32(body, (uint32_t)gops);
    size_t off = data_start;
    for (int g = 0; g < gops; ++g) {
      push_u32(body, (uint32_t)off);
      off += gop_data[(size_t)(g % 2)].size();
    }
    uint32_t delta = (uint32_t)(8u + body.size()) - (uint32_t)(stbl_end - stbl_rel);
    std::vector<uint8_t> m(moov, moov + stbl_rel);
    push_box_hdr(m, (uint32_t)(8u + body.size()), "stbl");
    m.insert(m.end(), body.begin(), body.end());
    m.insert(m.end(), moov + stbl_end, moov + moov_len);
    uint32_t ms = (uint32_t)gops * 1000u;
    put_u32(m.data() + 8 + 24, ms);     // mvhd duration
    put_u32(m.data() + 124 + 28, ms);   // tkhd duration
    put_u32(m.data() + 224 + 16, ms);   // elst segment duration
    put_u32(m.data() + 260 + 24, (uint32_t)gops * 10240u);  // mdhd duration
    for (size_t rel : {size_t(0), size_t(116), size_t(252), size_t(337)}) put_u32(m.data() + rel, mp4_u32(m.data() + rel) + delta);
    return m;
  };
  size_t mdat_body = 0;
  for (int g = 0; g < gops; ++g) mdat_body += gop_data[(size_t)(g % 2)].size();
  std::vector<uint8_t> out(src.begin(), src.begin() + 32);  // ftyp
  size_t moov_size = build_moov(0).size();
  size_t data_start = faststart ? 32 + moov_size + 8 : 40;
  std::vector<uint8_t> m = build_moov(data_start);
  if (faststart) {
    moov_off_out = out.size();
    out.insert(out.end(), m.begin(), m.end());
  }
  push_u32(out, (uint32_t)(8u + mdat_body));
  out.insert(out.end(), {'m', 'd', 'a', 't'});
  first_chunk_out = out.size();
  for (int g = 0; g < gops; ++g) out.insert(out.end(), gop_data[(size_t)(g % 2)].begin(), gop_data[(size_t)(g % 2)].end());
  if (!faststart) {
    moov_off_out = out.size();
    out.insert(out.end(), m.begin(), m.end());
  }
  return out;
}

// The bframes fixture with a copy of its track relabelled as audio, its one chunk at byte 100.
static void check_two_track_parse(const std::vector<uint8_t> &src) {
  const size_t moov_off = 3343, trak_rel = 116, trak_len = 817;
  REQUIRE(src.size() == 4337 && mp4_u32(src.data() + moov_off + trak_rel) == trak_len);
  std::vector<uint8_t> file(src.begin(), src.end());
  std::vector<uint8_t> trak(src.begin() + (ptrdiff_t)(moov_off + trak_rel),
                            src.begin() + (ptrdiff_t)(moov_off + trak_rel + trak_len));
  REQUIRE(!memcmp(trak.data() + 192, "vide", 4) && !memcmp(trak.data() + 913 - trak_rel + 4, "stco", 4));
  memcpy(trak.data() + 192, "soun", 4);
  uint8_t at100[4] = {0, 0, 0, 100};
  memcpy(trak.data() + 913 - trak_rel + 16, at100, 4);
  file.insert(file.end(), trak.begin(), trak.end());
  uint32_t moov_size = mp4_u32(file.data() + moov_off) + (uint32_t)trak_len;
  uint8_t be[4] = {(uint8_t)(moov_size >> 24), (uint8_t)(moov_size >> 16), (uint8_t)(moov_size >> 8), (uint8_t)moov_size};
  memcpy(file.data() + moov_off, be, 4);
  WinMediaCache *c = new WinMediaCache(113);
  EnterCriticalSection(&c->mu);
  CHECK(c->write_store_locked(0, file.data(), file.size()));
  c->add_range_locked(0, file.size());
  c->total = (int64_t)file.size();
  LeaveCriticalSection(&c->mu);
  WinFrameTiming timing;
  std::wstring frames = win_mp4_parse_frames(c, &timing);
  CHECK(frames.find(L"0.000,100.000,200.000") == 0 && timing.chunks.size() == 1 && timing.audio_chunks.size() == 1);
  CHECK(timing.chunks.size() == 1 && timing.chunks[0].start_byte == 48 && timing.chunks[0].end_byte == 3343);
  if (timing.audio_chunks.size() == 1) {
    const WinChunkSpan &a = timing.audio_chunks[0];
    vlog("audio chunk %llu..%llu %.1f..%.1f ms", (unsigned long long)a.start_byte, (unsigned long long)a.end_byte,
         a.start_ms, a.end_ms);
    CHECK(a.start_byte == 100 && a.end_byte == 100 + 3295 && fabs(a.end_ms - 1700.0) < 0.01);
  }
  CHECK(timing.max_gap_ms == 100);  // the video timeline is still trusted
  c->close();
  c->release();
}

// One view fed in 4 KB pieces at a fixed bandwidth, oldest read first (one connection), as an app downloads.
struct ThrottledFeed {
  const char *name = "";
  View *v = NULL;
  std::vector<uint8_t> bytes;
  double media_ms = 0, bytes_per_ms = 0;
  size_t first_chunk = 0, moov_off = 0;
  bool faststart = true;
  ULONGLONG t0 = 0, last = 0, ready_ms = 0, drawn_ms = 0, ended_ms = 0;
  double credit = 0;
  std::vector<PieceRead> open;
  int pieces = 0, answer_stood = 0;
  bool was_ready = false, prefetch_at_mdat = false, pos_ok = true;
  double max_pos_lead_ms = -1e9;  // the progress ahead of the picture shown, while playing
  int last_pauses = 0, last_resumes = 0, presents_at_resume = -1, min_run = 1 << 30, runs = 0;

  bool done() const { return v->failed || v->ended; }

  void step() {
    WinPlayer *p = v->player;
    ULONGLONG now = GetTickCount64();
    if (!t0) t0 = last = now;
    credit = (std::min)(credit + (double)(now - last) * bytes_per_ms, 65536.0);
    last = now;
    if (v->ready && !was_ready) {
      was_ready = true;
      ready_ms = now - t0;
      // Read-ahead must start at the first samples, not at the moov the demuxer read last.
      EnterCriticalSection(&p->cache->mu);
      uint64_t from = p->cache->cached_end_locked(first_chunk);
      for (auto &kv : p->cache->active_reads) {
        const auto &r = kv.second;
        bool mine = std::find(r.readers.begin(), r.readers.end(), p->stream.Get()) != r.readers.end();
        if (mine && r.start <= from && from < r.start + r.len && r.start < moov_off + (faststart ? bytes.size() : 0))
          prefetch_at_mdat = true;
      }
      if (from >= (std::min)((uint64_t)bytes.size(), (uint64_t)first_chunk + WinMediaCache::kStreamChunk))
        prefetch_at_mdat = true;
      LeaveCriticalSection(&p->cache->mu);
    }
    if (v->buffering && p->presented_pts >= 0 && !p->seeking && !p->has_pending_seek &&
        v->pos > win_player_position_ms(p->presented_pts / 10000000.0, v->dur) + 1.0)
      pos_ok = false;
    double req[2] = {};
    for (int rid = win_player_read_next(v, req); rid != 0; rid = win_player_read_next(v, req)) {
      if (rid < 0) {
        open.erase(std::remove_if(open.begin(), open.end(), [rid](const PieceRead &r) { return r.rid == -rid; }),
                   open.end());
        continue;
      }
      size_t off = req[0] > 0.0 ? (size_t)req[0] : 0;
      size_t end = (std::min)(off + (size_t)req[1], bytes.size());
      open.push_back({rid, off, end < off ? off : end});
    }
    while (!open.empty() && !v->failed) {
      PieceRead &r = open.front();
      size_t n = (std::min)((size_t)4096, r.end - r.off);
      if (n > 0 && credit < (double)n) break;
      credit -= (double)n;
      int more = r.off + n < r.end ? 1 : 0;
      int rid = r.rid;
      const uint8_t *data = n ? bytes.data() + r.off : NULL;
      r.off += n;
      if (!more) open.erase(open.begin());
      int told = v->stood_calls;
      win_player_read_answer(v, rid, data, (int32_t)n, (double)bytes.size(), more);
      answer_stood += v->stood_calls - told;
      ++pieces;
      // Answers can cancel reads or ask for more: pick those up before spending more bandwidth.
      for (int id = win_player_read_next(v, req); id != 0; id = win_player_read_next(v, req)) {
        if (id < 0) {
          open.erase(std::remove_if(open.begin(), open.end(), [id](const PieceRead &x) { return x.rid == -id; }),
                     open.end());
          continue;
        }
        size_t off = req[0] > 0.0 ? (size_t)req[0] : 0;
        size_t end = (std::min)(off + (size_t)req[1], bytes.size());
        open.push_back({id, off, end < off ? off : end});
      }
    }
  }

  // After every pump, done or not: when pictures, stops and restarts happened, and how many pictures each run showed.
  void note() {
    WinPlayer *p = v->player;
    ULONGLONG now = GetTickCount64();
    if (!t0 || ended_ms) return;
    if (v->drawn && !drawn_ms) drawn_ms = now - t0;
    if (v->drawn && !v->ended && p->presented_pts >= 0 && !p->seeking && !p->has_pending_seek)
      max_pos_lead_ms =
          (std::max)(max_pos_lead_ms, v->pos - win_player_position_ms(p->presented_pts / 10000000.0, v->dur));
    if (p->io_resume_count != last_resumes) {
      last_resumes = p->io_resume_count;
      presents_at_resume = v->probe.successes;
    }
    if (p->io_pause_count != last_pauses) {
      last_pauses = p->io_pause_count;
      if (presents_at_resume >= 0) {
        min_run = (std::min)(min_run, v->probe.successes - presents_at_resume);
        ++runs;
        presents_at_resume = -1;
      }
    }
    if (v->ended) {
      ended_ms = now - t0;
      if (presents_at_resume >= 0) {
        min_run = (std::min)(min_run, v->probe.successes - presents_at_resume);
        ++runs;
      }
    }
  }

  void report() const {
    WinPlayer *p = v->player;
    double kbps = bytes.size() * 8.0 / media_ms;  // kbit/s
    vlog("streaming %s: %.2f MB, %.0f ms media, bitrate %.0f kbit/s, bandwidth %.0f kbit/s (%.2fx), ready +%llu ms, "
         "first picture +%llu ms, ended +%llu ms, presents %d, max gap %llu ms (playing %llu ms), start waits %d, "
         "io pauses %d, resumes %d, shortest run after a resume %d, view told %d times (%d by %d answers), software %d, "
         "progress ahead of the picture at most %.1f ms",
         name, bytes.size() / 1048576.0, media_ms, kbps, bytes_per_ms * 8.0, bytes_per_ms * media_ms / bytes.size(),
         (unsigned long long)ready_ms, (unsigned long long)drawn_ms, (unsigned long long)ended_ms,
         v->probe.successes, (unsigned long long)v->probe.max_gap_ms, (unsigned long long)v->probe.max_play_gap_ms,
         p->io_start_waits, p->io_pause_count, p->io_resume_count, runs ? min_run : -1, v->stood_calls, answer_stood, pieces,
         (int)p->software_only, max_pos_lead_ms);
  }
};

// While the players play, a thread of its own asks for 2 ms sleeps and keeps its longest oversleep: a picture gap
// this thread saw too was the host's scheduling (no core for the process's threads); one it did not see was the
// process's own (see the ui step lines and their hang stacks). It runs at the UI thread's priority: above it, it is
// scheduled while threads at that priority wait for a core, and a starved gap looks like the process's own.
// Read the result only after finish().
struct StallWatch {
  HANDLE thread = NULL, stop = NULL;
  ULONGLONG t0 = 0;
  LONG64 worst_ms = 0, worst_at_ms = 0;
  static DWORD WINAPI run(LPVOID arg) {
    StallWatch *w = (StallWatch *)arg;
    ULONGLONG last = GetTickCount64();
    while (WaitForSingleObject(w->stop, 2) == WAIT_TIMEOUT) {
      ULONGLONG now = GetTickCount64();
      LONG64 late = (LONG64)(now - last) - 2;
      if (late > w->worst_ms) {
        w->worst_ms = late;
        w->worst_at_ms = (LONG64)(now - w->t0);
      }
      last = now;
    }
    return 0;
  }
  void start(ULONGLONG origin) {
    t0 = origin;
    stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    thread = stop ? CreateThread(NULL, 0, run, this, 0, NULL) : NULL;
  }
  ~StallWatch() { finish(); }
  void finish() {
    if (stop) SetEvent(stop);
    if (thread) {
      WaitForSingleObject(thread, INFINITE);
      CloseHandle(thread);
    }
    if (stop) CloseHandle(stop);
    thread = stop = NULL;
  }
};

static void check_throttled_playback(const std::vector<uint8_t> &bframes) {
  const size_t gop_bytes = 420 * 1024;
  struct Case {
    const char *name;
    bool faststart;
    double speed;  // bandwidth / bitrate
    int gops;  // seconds
  } cases[] = {{"A fast network", true, 2.0, 5}, {"B slow network", true, 0.45, 6}, {"C moov at the end", false, 2.0, 5},
               {"D slightly slow network", true, 0.75, 5}};
  ThrottledFeed feeds[4];
  for (int i = 0; i < 4; ++i) {
    ThrottledFeed &f = feeds[i];
    f.name = cases[i].name;
    f.faststart = cases[i].faststart;
    const int gops = cases[i].gops;
    f.bytes = make_long_mp4(bframes, gops, gop_bytes, f.faststart, f.first_chunk, f.moov_off);
    REQUIRE(f.bytes.size() > 2u * 1024u * 1024u);
    f.media_ms = gops * 1000.0;
    f.bytes_per_ms = cases[i].speed * (double)f.bytes.size() / f.media_ms;
    if (i == 0) {
      WinMediaCache *c = new WinMediaCache(114);
      EnterCriticalSection(&c->mu);
      CHECK(c->write_store_locked(0, f.bytes.data(), f.bytes.size()));
      c->add_range_locked(0, f.bytes.size());
      c->total = (int64_t)f.bytes.size();
      LeaveCriticalSection(&c->mu);
      WinFrameTiming timing;
      win_mp4_parse_frames(c, &timing);
      CHECK(timing.chunks.size() == (size_t)gops && timing.chunks[0].start_byte == f.first_chunk);
      c->close();
      c->release();
    }
    View *v = new View;
    v->vid = 50 + i;
    v->kind = 1;
    f.v = v;
    CHECK(win_player_init(v, L"video/mp4"));
    views[v->vid] = v;
    win_player_placed(v, 64, 36);
    win_player_set_visible(v, true);
    win_player_control(v, 1, 0.0);  // play as soon as it is ready
    v->player->cache->start_probe();
  }
  ULONGLONG t0 = GetTickCount64();
  StallWatch watch;
  watch.start(t0);
  ULONGLONG pass_at = t0, worst_pass = 0, worst_pass_at = 0;
  const char *worst_step = "";
  int worst_step_vid = 0, worst_step_arg = 0;
  ULONGLONG worst_step_ms = 0;
  for (;;) {
    bool all = true;
    for (auto &f : feeds) all = all && f.done();
    if (all || GetTickCount64() - t0 > 40000) break;
    g_pass_track = true;
    g_pass_step_ms = 0;
    g_pass_step = "";
    g_pass_step_vid = 0;
    g_pass_step_arg = 0;
    pump_ui(NULL, NULL, 0.0, 0);
    for (auto &f : feeds) {
      ui_step("feed note", f.v->vid);
      ULONGLONG started = GetTickCount64();
      f.note();
      ui_step_done(started);
    }
    for (auto &f : feeds) {
      if (f.done()) continue;
      ui_step("feed step", f.v->vid);
      ULONGLONG started = GetTickCount64();
      f.step();
      ui_step_done(started);
    }
    Sleep(2);
    ULONGLONG now = GetTickCount64();
    if (now - pass_at > worst_pass) {
      worst_pass = now - pass_at;
      worst_pass_at = now - t0;
      worst_step = g_pass_step;
      worst_step_vid = g_pass_step_vid;
      worst_step_arg = g_pass_step_arg;
      worst_step_ms = g_pass_step_ms;
    }
    pass_at = now;
  }
  g_pass_track = false;
  watch.finish();
  vlog("streaming stalls: the watch thread overslept at most %lld ms (at +%lld ms), the longest test loop pass took "
       "%llu ms (at +%llu ms; slowest step: %s, view %d, arg %d, %llu ms)",
       (long long)watch.worst_ms, (long long)watch.worst_at_ms,
       (unsigned long long)worst_pass, (unsigned long long)worst_pass_at,
       worst_step[0] ? worst_step : "none", worst_step_vid, worst_step_arg,
       (unsigned long long)worst_step_ms);
  for (auto &f : feeds) {
    if (f.v->probe.max_play_gap_end_ms)
      vlog("streaming %s: longest play gap %llu ms, ended at +%llu ms", f.name,
           (unsigned long long)f.v->probe.max_play_gap_ms,
           (unsigned long long)(f.v->probe.max_play_gap_end_ms - t0));
    f.report();
    WinPlayer *p = f.v->player;
    CHECK(!f.v->failed && f.v->ended == 1 && !p->software_only && !p->io_paused);
    CHECK(f.pos_ok);
    CHECK(f.answer_stood * 4 <= f.pieces);
  }
  ThrottledFeed &a = feeds[0], &b = feeds[1], &c = feeds[2];
  ThrottledFeed &d = feeds[3];
  for (auto &f : feeds) CHECK(f.max_pos_lead_ms <= 105.0);  // the progress never ran ahead of the pictures
  for (ThrottledFeed *f : {&a, &c})  // 50 pictures in 5 s, at most a wait before the first play
    CHECK(f->v->player->io_pause_count == 0 && f->v->probe.max_play_gap_ms < 1000 && f->v->probe.successes >= 48);
  // It must wait for bytes (before the first play or on the way), never play on without them.
  CHECK(d.v->player->io_start_waits + d.v->player->io_pause_count >= 1 && d.v->player->io_pause_count <= 3);
  CHECK(d.v->probe.successes >= 46 && d.v->probe.max_play_gap_ms < 1000);
  CHECK(c.prefetch_at_mdat);
  // 60 pictures in 6 s, waiting on start and mid-stream and playing on after each start (2 s is 20 pictures).
  CHECK(b.v->player->io_start_waits + b.v->player->io_pause_count >= 2 && b.v->player->io_pause_count >= 1 &&
        b.v->player->io_pause_count <= 4);
  CHECK(b.runs >= 2 && b.min_run >= 10);
  CHECK(b.v->probe.successes >= 56 && b.v->probe.max_play_gap_ms < 1000);
  for (auto &f : feeds) {
    views.erase(f.v->vid);
    f.v->closed = true;
    win_player_close(f.v);
    delete f.v;
  }
  pump_ui(NULL, NULL, 0, 0);
  CHECK(!win_player_pacer_thread);
}

// Diagnostic only: who asks the engine for its pictures, and how long an ask can take.
static void diag_close(View *v) {
  ULONGLONG t = GetTickCount64();
  while (win_diag_pulls[v->vid].state == 1 && GetTickCount64() - t < 5000) Sleep(1);
  win_diag_pulls[v->vid].state = 0;
  views.erase(v->vid);
  v->closed = true;
  win_player_close(v);
  delete v;
}

static void diag_calls(const char *what) {
  for (int i = 0; i < win_diag_n; ++i)
    if (win_diag_calls[i].max >= 20.0 || !strcmp(win_diag_calls[i].name, "OnVideoStreamTick"))
      vlog("diag %s mode %d UI call %s: %d calls, longest %.1f ms, %d of 50 ms or more", what, win_diag_mode,
           win_diag_calls[i].name, win_diag_calls[i].n, win_diag_calls[i].max, win_diag_calls[i].slow);
  double longest[3] = {};
  int n = 0;
  for (auto &u : win_diag_pulls) {
    for (int k = 0; k < 3; ++k) {
      longest[k] = (std::max)(longest[k], u.longest[k].load());
      u.longest[k] = 0;
    }
    n += u.n;
    u.n = 0;
  }
  vlog("diag %s mode %d thread asks: %d, longest %.1f ms playing, %.1f ms waiting for bytes, %.1f ms last picture shown",
       what, win_diag_mode, n, longest[0], longest[1], longest[2]);
  win_diag_n = 0;
}

// Eight fast clips ending together and two short of bytes, all new.
// Every page of the process and of the file cache dropped, as on a machine that has not played a video for long.
#pragma comment(lib, "advapi32.lib")
static LONG diag_cold() {
  HANDLE token = NULL;
  if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES, &token)) {
    TOKEN_PRIVILEGES tp = {1, {{{0, 0}, SE_PRIVILEGE_ENABLED}}};
    LookupPrivilegeValueW(NULL, L"SeProfileSingleProcessPrivilege", &tp.Privileges[0].Luid);
    AdjustTokenPrivileges(token, FALSE, &tp, 0, NULL, NULL);
    CloseHandle(token);
  }
  SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
  using Fn = LONG(WINAPI *)(int, void *, ULONG);
  Fn set = (Fn)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetSystemInformation");
  int purge = 4;  // SystemMemoryListInformation, MemoryPurgeStandbyList
  return set ? set(80, &purge, sizeof purge) : -1;
}

static void diag_round(const std::vector<uint8_t> &bframes, int round) {
  enum { N = 10 };
  ThrottledFeed feeds[N];
  ULONGLONG last_at[N] = {}, end_wait = 0;
  for (int i = 0; i < N; ++i) {
    ThrottledFeed &f = feeds[i];
    bool slow = i >= 8;
    f.bytes = make_long_mp4(bframes, slow ? 5 : 3, 420 * 1024, true, f.first_chunk, f.moov_off);
    f.media_ms = slow ? 5000 : 3000;
    f.bytes_per_ms = (slow ? 0.6 + 0.2 * (i - 8) : 3.0) * (double)f.bytes.size() / f.media_ms;
    View *v = new View;
    v->vid = 60 + i;
    v->kind = 1;
    f.v = v;
    CHECK(win_player_init(v, L"video/mp4"));
    views[v->vid] = v;
    win_player_placed(v, 64, 36);
    win_player_set_visible(v, true);
    win_player_control(v, 1, 0.0);
    v->player->cache->start_probe();
  }
  ULONGLONG t0 = GetTickCount64(), pass = t0, worst = 0, cold_at = 0, slow_total = 0;
  const LONGLONG cold_pts = round < 6 ? 28000000 : 10000000;  // just before the end, or on the way
  for (;;) {
    bool all = true;
    for (auto &f : feeds) all = all && f.done();
    if (all || GetTickCount64() - t0 > 14000) break;
    if (!cold_at && feeds[0].v->player->presented_pts >= cold_pts) {
      LONG status = diag_cold();
      win_diag_n = 0;
      pass = cold_at = GetTickCount64();
      vlog("diag round %d mode %d: cold at picture %lld (0x%08lx)", round, win_diag_mode, (long long)cold_pts / 10000, status);
    }
    pump_ui(NULL, NULL, 0.0, 0);
    ULONGLONG now = GetTickCount64();
    for (int i = 0; i < N; ++i) {
      ThrottledFeed &f = feeds[i];
      f.note();
      if (!last_at[i] && f.v->player->presented_pts >= (LONGLONG)(f.media_ms - 100) * 10000) last_at[i] = now;
      if (f.v->ended && last_at[i] && last_at[i] != 1) {
        end_wait = (std::max)(end_wait, now - last_at[i]);
        last_at[i] = 1;
      }
      if (!f.done()) f.step();
    }
    Sleep(2);
    now = GetTickCount64();
    worst = (std::max)(worst, now - pass);
    if (cold_at && now - pass >= 50) slow_total += now - pass;
    pass = now;
  }
  int ended = 0, least = 1000, pauses = 0;
  ULONGLONG gap = 0;
  for (int i = 0; i < N; ++i) {
    View *v = feeds[i].v;
    ended += v->ended;
    if (i < 8) {
      least = (std::min)(least, v->probe.successes);
      gap = (std::max)(gap, v->probe.max_play_gap_ms);
    } else {
      pauses += v->player->io_pause_count;
    }
  }
  vlog("diag round %d mode %d: %d of 10 ended, longest pass %llu ms, longest from last picture to ended %llu ms, fast "
       "ones: fewest pictures %d of 30, longest gap %llu ms; slow ones: pauses %d, pictures %d %d of 50; passes of 50 ms or "
       "more once cold %llu ms in all", round, win_diag_mode,
       ended, (unsigned long long)worst, (unsigned long long)end_wait, least, (unsigned long long)gap, pauses,
       feeds[8].v->probe.successes, feeds[9].v->probe.successes, (unsigned long long)slow_total);
  for (auto &f : feeds) diag_close(f.v);
  pump_ui(NULL, NULL, 0, 0);
}

// Diagnostic only: what an opening of ten waits for, what a player costs, and an engine that lives on a thread of its own.
#include <psapi.h>
#include <tlhelp32.h>
#include <map>
#pragma comment(lib, "psapi.lib")
static ULONGLONG diag_began = 0;

static std::vector<DWORD> diag_threads() {
  std::vector<DWORD> out;
  HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  if (s == INVALID_HANDLE_VALUE) return out;
  THREADENTRY32 e = {sizeof e};
  for (BOOL ok = Thread32First(s, &e); ok; ok = Thread32Next(s, &e))
    if (e.th32OwnerProcessID == GetCurrentProcessId()) out.push_back(e.th32ThreadID);
  CloseHandle(s);
  return out;
}

static void diag_cost(const char *what, const char *when) {
  PROCESS_MEMORY_COUNTERS_EX m = {};
  GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&m, sizeof m);
  DWORD handles = 0;
  GetProcessHandleCount(GetCurrentProcess(), &handles);
  vlog("open %s: %s: %d threads, %.1f MB private, %lu handles", what, when, (int)diag_threads().size(),
       m.PrivateUsage / 1048576.0, (unsigned long)handles);
}

// Every thread's stack, the same ones told once.
static void diag_stacks(const char *what) {
  std::map<std::string, int> seen;
  static char line[4096];
  for (DWORD tid : diag_threads()) {
    if (tid == GetCurrentThreadId()) continue;
    if (win_stack_sample(tid, 1, line, sizeof line) <= 0) continue;
    ++seen[line];
  }
  for (auto &s : seen) vlog("open %s: stack x%d: %s", what, s.second, s.first.c_str());
}

static void diag_open(const char *what, const char *file, int n, bool play = false, bool cold = false) {
  if (GetTickCount64() - diag_began > 75000) return vlog("open %s: left out, no time", what);
  std::vector<uint8_t> bytes;
  CHECK(load_file((std::string("packages/host/tests/fixtures/") + file).c_str(), bytes));
  diag_cost(what, "before");
  View *vs[10] = {};
  ULONGLONG t0 = GetTickCount64(), ready[10] = {};
  for (int i = 0; i < n; ++i) {
    View *v = vs[i] = new View;
    v->vid = 80 + i;
    v->kind = 1;
    CHECK(win_player_init(v, L"video/mp4"));
    views[v->vid] = v;
    win_player_placed(v, 64, 36);
    win_player_set_visible(v, true);
    v->player->cache->start_probe();
  }
  bool told = false;
  int left = n;
  while (left > 0 && GetTickCount64() - t0 < 16000) {
    left = 0;
    for (int i = 0; i < n; ++i) {
      pump_ui(vs[i], &bytes, (double)bytes.size(), 0);
      if (vs[i]->ready && !ready[i]) ready[i] = GetTickCount64() - t0;
      left += !vs[i]->ready && !vs[i]->failed;
    }
    if (left > 0 && !told && GetTickCount64() - t0 > 3000) {
      told = true;
      for (int i = 0; i < n; ++i) {
        WinPlayer *p = vs[i]->player;
        EnterCriticalSection(&p->cache->mu);
        vlog("open %s: view %d ready %d at 3 s, app reads %d, async reads %d, all bytes %d", what, vs[i]->vid,
             vs[i]->ready, (int)p->cache->active_reads.size(), (int)p->cache->pending_async.size(), (int)p->all_bytes);
        LeaveCriticalSection(&p->cache->mu);
      }
      diag_stacks(what);
    }
    Sleep(2);
  }
  std::string s;
  for (int i = 0; i < n; ++i) s += " " + std::to_string(ready[i]);
  vlog("open %s: %d of %d ready, ms:%s", what, n - left, n, s.c_str());
  diag_cost(what, "open");
  if (play) {
    diag_calls(what);  // the calls of the opening
    t0 = GetTickCount64();
    ULONGLONG before = t0, worst = 0;
    for (int i = 0; i < n; ++i) win_player_control(vs[i], 1, 0.0);
    bool cooled = false, told_cost = false;
    int over = 0;
    while (over < n && GetTickCount64() - t0 < 8000) {
      pump_ui(NULL, NULL, 0, 0);
      over = 0;
      for (int i = 0; i < n; ++i) over += vs[i]->ended || vs[i]->failed;
      ULONGLONG now = GetTickCount64();
      worst = (std::max)(worst, now - before);
      if (cold && !cooled && now - t0 > 700) cooled = true, diag_cold();
      if (!told_cost && now - t0 > 1500) told_cost = true, diag_cost(what, "playing");
      Sleep(2);
      before = now;
    }
    int fewest = 1 << 30;
    for (int i = 0; i < n; ++i) fewest = (std::min)(fewest, vs[i]->probe.successes);
    vlog("open %s: played over after %llu ms, %d ended, fewest pictures %d, this thread held at most %llu ms", what,
         GetTickCount64() - t0, over, fewest, worst);
  }
  t0 = GetTickCount64();
  for (int i = 0; i < n; ++i) diag_close(vs[i]);
  pump_ui(NULL, NULL, 0, 0);
  vlog("open %s: closing all took %llu ms", what, GetTickCount64() - t0);
  if (play) diag_calls(what);
}

struct OwnNotify : IMFMediaEngineNotify {
  volatile LONG ref = 1;
  std::atomic<int> meta{0}, ready{0}, ended{0}, failed{0};
  HANDLE wake = CreateEventW(NULL, FALSE, FALSE, NULL);
  ~OwnNotify() { CloseHandle(wake); }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **ppv) override {
    if (iid != __uuidof(IUnknown) && iid != __uuidof(IMFMediaEngineNotify)) return *ppv = NULL, E_NOINTERFACE;
    *ppv = static_cast<IMFMediaEngineNotify *>(this);
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref); }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG n = (ULONG)InterlockedDecrement(&ref);
    if (!n) delete this;
    return n;
  }
  HRESULT STDMETHODCALLTYPE EventNotify(DWORD event, DWORD_PTR, DWORD) override {
    if (event == MF_MEDIA_ENGINE_EVENT_LOADEDMETADATA) meta = 1;
    if (event == MF_MEDIA_ENGINE_EVENT_CANPLAY) ready = 1;
    if (event == MF_MEDIA_ENGINE_EVENT_ENDED) ended = 1;
    if (event == MF_MEDIA_ENGINE_EVENT_ERROR) failed = 1;
    SetEvent(wake);
    return S_OK;
  }
};

// One player thread: it makes the engine, plays it, draws each picture into its swap chain, presents and shuts down.
struct OwnPlayer {
  std::wstring file;
  bool drop = false;  // shut down as soon as the source is set
  int quiet = 0;  // 1 made with FORCEMUTE, 2 its sound left out once the streams are known
  ComPtr<IDXGISwapChain1> chain;
  double made = 0, source = 0, tick = 0, transfer = 0, present = 0, shut = 0;
  ULONGLONG ready_ms = 0, ended_ms = 0;
  int pictures = 0;
  HRESULT hr = S_OK;
  HANDLE thread = NULL;
  static double ms_since(LARGE_INTEGER t0) {
    LARGE_INTEGER t, f;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    return (double)(t.QuadPart - t0.QuadPart) * 1000.0 / (double)f.QuadPart;
  }
  static DWORD WINAPI run(LPVOID arg) {
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    ((OwnPlayer *)arg)->play();
    CoUninitialize();
    return 0;
  }
  void play() {
    ULONGLONG began = GetTickCount64();
    LARGE_INTEGER t;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<IMFMediaEngineClassFactory> factory;
    ComPtr<IMFAttributes> attrs;
    ComPtr<IMFMediaEngine> engine;
    ComPtr<IMFMediaEngineEx> ex;
    ComPtr<IMFByteStream> stream;
    ComPtr<OwnNotify> notify;
    notify.Attach(new OwnNotify);
    QueryPerformanceCounter(&t);
    hr = CoCreateInstance(CLSID_MFMediaEngineClassFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr)) hr = MFCreateAttributes(&attrs, 3);
    if (FAILED(hr)) return;
    attrs->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, notify.Get());
    attrs->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM);
    hr = factory->CreateInstance(quiet == 1 ? MF_MEDIA_ENGINE_FORCEMUTE : 0, attrs.Get(), &engine);
    if (SUCCEEDED(hr)) hr = engine.As(&ex);
    made = ms_since(t);
    if (FAILED(hr)) return;
    engine->SetMuted(TRUE);
    QueryPerformanceCounter(&t);
    hr = MFCreateFile(MF_ACCESSMODE_READ, MF_OPENMODE_FAIL_IF_NOT_EXIST, MF_FILEFLAGS_NONE, file.c_str(), &stream);
    BSTR url = SysAllocString(L"file:///media.mp4");
    if (SUCCEEDED(hr)) hr = ex->SetSourceFromByteStream(stream.Get(), url);
    SysFreeString(url);
    source = ms_since(t);
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICBitmap> bmp;
    CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    bool playing = false, left_out = false;
    while (!drop && SUCCEEDED(hr) && !notify->ended && !notify->failed && GetTickCount64() - began < 14000) {
      WaitForSingleObject(notify->wake, 8);
      if (quiet == 2 && notify->meta && !left_out) {
        left_out = true;
        DWORD streams = 0;
        ex->GetNumberOfStreams(&streams);
        for (DWORD i = 0; i < streams; ++i) {
          PROPVARIANT v;
          PropVariantInit(&v);
          if (SUCCEEDED(ex->GetStreamAttribute(i, MF_MT_MAJOR_TYPE, &v)) && v.vt == VT_CLSID && v.puuid && *v.puuid == MFMediaType_Audio)
            vlog("own: stream %lu of %lu left out 0x%08lx", i, streams, (unsigned long)ex->SetStreamSelection(i, FALSE));
          PropVariantClear(&v);
        }
        vlog("own: applied 0x%08lx", (unsigned long)ex->ApplyStreamSelections());
      }
      if (!notify->ready) continue;
      if (!playing) {
        playing = true;
        ready_ms = GetTickCount64() - began;
        DWORD w = 0, h = 0;
        engine->GetNativeVideoSize(&w, &h);
        ComPtr<IDXGIDevice> xdev;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory2> f2;
        DXGI_SWAP_CHAIN_DESC1 sd = {};
        sd.Width = w;
        sd.Height = h;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0,
                               D3D11_SDK_VERSION, &dev, NULL, &ctx);
        if (SUCCEEDED(hr)) hr = dev.As(&xdev);
        if (SUCCEEDED(hr)) hr = xdev->GetAdapter(&adapter);
        if (SUCCEEDED(hr)) hr = adapter->GetParent(IID_PPV_ARGS(&f2));
        if (SUCCEEDED(hr)) hr = f2->CreateSwapChainForComposition(dev.Get(), &sd, NULL, &chain);
        if (SUCCEEDED(hr)) hr = wic->CreateBitmap(w, h, GUID_WICPixelFormat32bppBGR, WICBitmapCacheOnLoad, &bmp);
        if (SUCCEEDED(hr)) hr = engine->Play();
        if (FAILED(hr)) break;
      }
      LONGLONG pts = 0;
      QueryPerformanceCounter(&t);
      HRESULT got = engine->OnVideoStreamTick(&pts);
      tick = (std::max)(tick, ms_since(t));
      if (got != S_OK) continue;
      UINT w = 0, h = 0;
      bmp->GetSize(&w, &h);
      MFVideoNormalizedRect src = {0, 0, 1, 1};
      RECT dst = {0, 0, (LONG)w, (LONG)h};
      MFARGB border = {0, 0, 0, 255};
      QueryPerformanceCounter(&t);
      hr = engine->TransferVideoFrame(bmp.Get(), &src, &dst, &border);
      transfer = (std::max)(transfer, ms_since(t));
      if (FAILED(hr)) break;
      ++pictures;
      QueryPerformanceCounter(&t);
      {
        ComPtr<IWICBitmapLock> lk;
        ComPtr<ID3D11Texture2D> back;
        WICRect r = {0, 0, (INT)w, (INT)h};
        UINT stride = 0, size = 0;
        BYTE *px = NULL;
        if (SUCCEEDED(bmp->Lock(&r, WICBitmapLockRead, &lk)) && SUCCEEDED(lk->GetStride(&stride)) &&
            SUCCEEDED(lk->GetDataPointer(&size, &px)) && SUCCEEDED(chain->GetBuffer(0, IID_PPV_ARGS(&back))))
          ctx->UpdateSubresource(back.Get(), 0, NULL, px, stride, 0);
      }
      hr = chain->Present(0, 0);
      present = (std::max)(present, ms_since(t));
    }
    if (notify->ended) ended_ms = GetTickCount64() - began;
    QueryPerformanceCounter(&t);
    engine->Shutdown();
    shut = ms_since(t);
  }
};

static void diag_own(const char *what, const wchar_t *file, int n, bool drop, bool cold, int quiet = 0) {
  if (GetTickCount64() - diag_began > 85000) return vlog("own %s: left out, no time", what);
  diag_cost(what, "before");
  static OwnPlayer ps[10];
  HANDLE hs[10];
  std::vector<ComPtr<IDCompositionVisual>> pics(n);
  ULONGLONG t0 = GetTickCount64(), worst = 0, before = t0;
  for (int i = 0; i < n; ++i) {
    ps[i] = OwnPlayer();
    ps[i].file = std::wstring(L"packages/host/tests/fixtures/") + file;
    ps[i].drop = drop;
    ps[i].quiet = quiet;
    hs[i] = ps[i].thread = CreateThread(NULL, 0, OwnPlayer::run, &ps[i], 0, NULL);
  }
  bool told = false, cooled = false;
  while (WaitForMultipleObjects(n, hs, TRUE, 0) == WAIT_TIMEOUT && GetTickCount64() - t0 < 20000) {
    Sleep(2);
    ULONGLONG now = GetTickCount64();
    worst = (std::max)(worst, now - before);
    if (cold && !cooled && now - t0 > 700) cooled = true, diag_cold();
    if (!told && now - t0 > 1500) told = true, diag_cost(what, "playing");
    before = GetTickCount64();
  }
  WaitForMultipleObjects(n, hs, TRUE, INFINITE);
  vlog("own %s: all over after %llu ms, this thread held at most %llu ms", what, GetTickCount64() - t0, worst);
  for (int i = 0; i < n; ++i) {
    OwnPlayer &p = ps[i];
    HRESULT shown = !p.chain ? S_FALSE : g_dc->CreateVisual(&pics[i]);
    if (shown == S_OK) shown = pics[i]->SetContent(p.chain.Get());
    if (shown == S_OK) shown = g_dc->Commit();
    vlog("own %s %d: hr 0x%08lx, made %.0f, source %.0f, ready at %llu, ended at %llu, pictures %d, longest tick %.1f, "
         "transfer %.1f, present %.1f, shutdown %.0f ms, chain of its own device in the window's tree 0x%08lx", what, i,
         (unsigned long)p.hr, p.made, p.source, p.ready_ms, p.ended_ms, p.pictures, p.tick, p.transfer, p.present, p.shut,
         (unsigned long)shown);
    CloseHandle(p.thread);
    pics[i].Reset();
    p.chain.Reset();
  }
  diag_cost(what, "after");
}

// Whether a thread that draws and presents is held by an engine's opening and closing on another thread: the engine on
// the drawing thread's device (as on a GPU with video) and on one of its own.
struct LockRun {
  ComPtr<ID3D11Device> dev;  // the engine's
  const char *file = "";
  bool hold = false;  // no engine: the device's lock itself held for a second
  std::atomic<int> phase{0};  // 1 made and its source set, 2 opening, 3 playing, 4 closing, 5 over
  double took[6] = {};
  HRESULT made = S_OK, set = S_OK;
  int ready = 0, pictures = 0, play_ms = 0, open_ms = 300;
  static DWORD WINAPI run(LPVOID arg) {
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    ((LockRun *)arg)->go();
    ((LockRun *)arg)->phase = 5;
    CoUninitialize();
    return 0;
  }
  void go() {
    LARGE_INTEGER t;
    ComPtr<ID3D10Multithread> mt;
    if (hold) {
      if (FAILED(made = dev.As(&mt))) return;
      phase = 4;
      QueryPerformanceCounter(&t);
      mt->Enter();
      Sleep(1000);
      mt->Leave();
      took[4] = OwnPlayer::ms_since(t);
      return;
    }
    ComPtr<IMFMediaEngineClassFactory> factory;
    ComPtr<IMFAttributes> attrs;
    ComPtr<IMFDXGIDeviceManager> mgr;
    ComPtr<IMFMediaEngine> engine;
    ComPtr<IMFMediaEngineEx> ex;
    ComPtr<IMFByteStream> stream;
    ComPtr<OwnNotify> notify;
    notify.Attach(new OwnNotify);
    UINT token = 0;
    made = CoCreateInstance(CLSID_MFMediaEngineClassFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (SUCCEEDED(made)) made = MFCreateAttributes(&attrs, 3);
    if (SUCCEEDED(made)) made = MFCreateDXGIDeviceManager(&token, &mgr);
    if (SUCCEEDED(made)) made = mgr->ResetDevice(dev.Get(), token);
    if (FAILED(made)) return;
    attrs->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, notify.Get());
    attrs->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM);
    attrs->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, mgr.Get());
    phase = 1;
    QueryPerformanceCounter(&t);
    made = factory->CreateInstance(0, attrs.Get(), &engine);
    if (SUCCEEDED(made)) made = engine.As(&ex);
    if (FAILED(made)) return;
    set = MFCreateFile(MF_ACCESSMODE_READ, MF_OPENMODE_FAIL_IF_NOT_EXIST, MF_FILEFLAGS_NONE,
                       (L"packages/host/tests/fixtures/" + std::wstring(file, file + strlen(file))).c_str(), &stream);
    BSTR url = SysAllocString(L"file:///media.mp4");
    if (SUCCEEDED(set)) set = ex->SetSourceFromByteStream(stream.Get(), url);
    SysFreeString(url);
    took[1] = OwnPlayer::ms_since(t);
    phase = 2;
    QueryPerformanceCounter(&t);
    while (!notify->ready && !notify->failed && OwnPlayer::ms_since(t) < open_ms) WaitForSingleObject(notify->wake, 5);
    took[2] = OwnPlayer::ms_since(t);
    ready = notify->failed ? -1 : notify->ready.load();
    if (ready == 1 && play_ms) {
      phase = 3;
      D3D11_TEXTURE2D_DESC td = {64, 36, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
      ComPtr<ID3D11Texture2D> tex;
      dev->CreateTexture2D(&td, NULL, &tex);
      engine->Play();
      QueryPerformanceCounter(&t);
      while (!notify->ended && OwnPlayer::ms_since(t) < play_ms) {
        LONGLONG pts = 0;
        MFVideoNormalizedRect src = {0, 0, 1, 1};
        RECT dst = {0, 0, 64, 36};
        MFARGB border = {0, 0, 0, 255};
        if (engine->OnVideoStreamTick(&pts) == S_OK && tex && SUCCEEDED(engine->TransferVideoFrame(tex.Get(), &src, &dst, &border)))
          ++pictures;
        Sleep(8);
      }
      took[3] = OwnPlayer::ms_since(t);
    }
    phase = 4;
    QueryPerformanceCounter(&t);
    engine->Shutdown();
    took[4] = OwnPlayer::ms_since(t);
  }
};

static HRESULT lock_device(ComPtr<ID3D11Device> &dev, ComPtr<ID3D11DeviceContext> &ctx) {
  HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                                 NULL, 0, D3D11_SDK_VERSION, &dev, NULL, &ctx);
  if (FAILED(hr))
    hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0, D3D11_SDK_VERSION,
                           &dev, NULL, &ctx);
  ComPtr<ID3D10Multithread> mt;
  if (SUCCEEDED(hr) && SUCCEEDED(hr = dev.As(&mt))) mt->SetMultithreadProtected(TRUE);
  return hr;
}

static void diag_lock(const char *what, const char *file, bool shared, bool hold, int open_ms, int play_ms) {
  if (GetTickCount64() - diag_began > 85000) return vlog("lock %s: left out, no time", what);
  ComPtr<ID3D11Device> ui, own;
  ComPtr<ID3D11DeviceContext> ctx, own_ctx;
  ComPtr<IDXGIDevice> xdev;
  ComPtr<IDXGIAdapter> adapter;
  ComPtr<IDXGIFactory2> f2;
  ComPtr<IDXGISwapChain1> chain;
  ComPtr<IDCompositionVisual> pic;
  ComPtr<ID3D11Texture2D> from;
  HRESULT hr = lock_device(ui, ctx);
  if (SUCCEEDED(hr) && !shared) hr = lock_device(own, own_ctx);
  DXGI_SWAP_CHAIN_DESC1 sd = {};
  sd.Width = 640;
  sd.Height = 360;
  sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  sd.SampleDesc.Count = 1;
  sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  sd.BufferCount = 2;
  sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
  if (SUCCEEDED(hr)) hr = ui.As(&xdev);
  if (SUCCEEDED(hr)) hr = xdev->GetAdapter(&adapter);
  if (SUCCEEDED(hr)) hr = adapter->GetParent(IID_PPV_ARGS(&f2));
  if (SUCCEEDED(hr)) hr = f2->CreateSwapChainForComposition(ui.Get(), &sd, NULL, &chain);
  if (SUCCEEDED(hr)) hr = g_dc->CreateVisual(&pic);
  if (SUCCEEDED(hr)) hr = pic->SetContent(chain.Get());
  if (SUCCEEDED(hr)) hr = g_dc->Commit();
  D3D11_TEXTURE2D_DESC td = {640, 360, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
  if (SUCCEEDED(hr)) hr = ui->CreateTexture2D(&td, NULL, &from);
  if (FAILED(hr)) return vlog("lock %s: no device or chain 0x%08lx", what, (unsigned long)hr);
  LockRun r;
  r.dev = shared ? ui : own;
  r.file = file;
  r.hold = hold;
  r.open_ms = open_ms;
  r.play_ms = play_ms;
  double draw[6] = {}, present[6] = {};
  int frames[6] = {}, failed = 0;
  HANDLE h = NULL;
  ULONGLONG t0 = GetTickCount64();
  while (GetTickCount64() - t0 < 20000) {
    if (!h && GetTickCount64() - t0 > 300) h = CreateThread(NULL, 0, LockRun::run, &r, 0, NULL);
    if (h && WaitForSingleObject(h, 0) == WAIT_OBJECT_0) break;
    int before = r.phase;
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    ComPtr<ID3D11Texture2D> back;
    ComPtr<ID3D11RenderTargetView> rtv, from_rtv;
    float color[4] = {(float)(frames[before] % 60) / 60.0f, 0.5f, 0.2f, 1.0f};
    HRESULT ok = chain->GetBuffer(0, IID_PPV_ARGS(&back));
    if (SUCCEEDED(ok)) ok = ui->CreateRenderTargetView(from.Get(), NULL, &from_rtv);
    if (SUCCEEDED(ok)) ok = ui->CreateRenderTargetView(back.Get(), NULL, &rtv);
    if (SUCCEEDED(ok)) {
      ctx->ClearRenderTargetView(from_rtv.Get(), color);
      ctx->CopyResource(back.Get(), from.Get());
    }
    double drew = OwnPlayer::ms_since(t);
    QueryPerformanceCounter(&t);
    if (SUCCEEDED(ok)) ok = chain->Present(0, 0);
    double shown = OwnPlayer::ms_since(t);
    failed += FAILED(ok);
    for (int ph : {before, r.phase.load()}) {  // one that spans two phases counts in both
      draw[ph] = (std::max)(draw[ph], drew);
      present[ph] = (std::max)(present[ph], shown);
    }
    ++frames[before];
    Sleep(1);
  }
  WaitForSingleObject(h, INFINITE);
  CloseHandle(h);
  vlog("lock %s: made 0x%08lx, source 0x%08lx, ready %d, pictures %d, frames failed %d", what, (unsigned long)r.made,
       (unsigned long)r.set, r.ready, r.pictures, failed);
  const char *names[5] = {"alone", "made", "opening", "playing", "closing"};
  for (int i = 0; i < 5; ++i)
    vlog("lock %s: %s took %.1f ms; meanwhile %d frames, longest draw %.1f, longest present %.1f ms", what, names[i],
         r.took[i], frames[i], draw[i], present[i]);
}

static void diag_plan() {
  diag_began = GetTickCount64();
  (void)&diag_open;
  (void)&diag_own;
  diag_lock("held, one device", "", true, true, 0, 0);
  diag_lock("held, own device", "", false, true, 0, 0);
  const char *sound = "playcheck-audio.mp4", *silent = "playcheck-bframes.mp4";
  for (int round = 0; round < 3; ++round) {
    for (int one = 1; one >= 0; --one) {
      std::string w = one ? "one device" : "own device";
      diag_lock((w + ", sound, closed at once").c_str(), sound, one, false, 0, 0);
      diag_lock((w + ", sound, closed opening").c_str(), sound, one, false, 300, 0);
      diag_lock((w + ", sound, played").c_str(), sound, one, false, 5000, 600);
      diag_lock((w + ", silent, played").c_str(), silent, one, false, 5000, 600);
    }
  }
}

// Each kind of clip played to its end three times, on the screen and hidden: when the engine says it ended.
static void diag_kinds() {
  const char *files[] = {"playcheck", "playcheck-bframes", "playcheck-audio", "playcheck-audio-longer", "playcheck-audio-shorter"};
  const double durs[] = {1000, 2000, 2000, 3000, 3000};
  enum { N = 10 };
  View *vs[N];
  std::vector<uint8_t> bytes[N];
  ULONGLONG from[N] = {};
  int plays[N] = {}, lost[N] = {};
  double said[N][3] = {}, clock[N][3] = {}, last[N][3] = {};
  for (int i = 0; i < N; ++i) {
    CHECK(load_file((std::string("packages/host/tests/fixtures/") + files[i / 2] + ".mp4").c_str(), bytes[i]));
    View *v = vs[i] = new View;
    v->vid = 80 + i;
    v->kind = 1;
    CHECK(win_player_init(v, L"video/mp4"));
    views[v->vid] = v;
    win_player_placed(v, 64, 36);
    win_player_set_visible(v, i % 2 == 0);
    v->player->cache->start_probe();
  }
  ULONGLONG t0 = GetTickCount64();
  while (GetTickCount64() - t0 < 20000) {
    bool all = true;
    for (int i = 0; i < N; ++i) {
      View *v = vs[i];
      pump_ui(v, &bytes[i], (double)bytes[i].size(), 0);
      if (v->failed || plays[i] == 2) continue;
      all = false;
      if (!v->ready) continue;
      ULONGLONG now = GetTickCount64();
      if (!from[i]) {
        from[i] = now;
        win_player_control(v, 1, 0.0);
        continue;
      }
      double t = v->player->engine->GetCurrentTime() * 1000.0;
      if (t > clock[i][plays[i]]) clock[i][plays[i]] = t;
      bool ended = v->ended != 0, given_up = now - from[i] > durs[i / 2] + 2500;
      if (!ended && !given_up) continue;
      said[i][plays[i]] = (double)(now - from[i]);
      last[i][plays[i]] = v->player->sample_pts / 10000.0;
      if (!ended) {
        ++lost[i];
        plays[i] = 2;
        continue;
      }
      ++plays[i];
      from[i] = 0;
    }
    if (all && GetTickCount64() - t0 > 1000) break;
    Sleep(2);
  }
  for (int i = 0; i < N; ++i)
    vlog("diag kind mode %d %s %s: %.0f ms long, said ended after %.0f %.0f %.0f ms, clock at most %.0f %.0f %.0f, last "
         "picture taken %.0f %.0f %.0f, never ended %d, failed %d", win_diag_mode, files[i / 2], i % 2 ? "hidden" : "shown",
         durs[i / 2], said[i][0], said[i][1], said[i][2], clock[i][0], clock[i][1], clock[i][2], last[i][0], last[i][1],
         last[i][2], lost[i], (int)vs[i]->failed);
  for (View *v : vs) diag_close(v);
  pump_ui(NULL, NULL, 0, 0);
}

static void diag_asks(const std::vector<uint8_t> &bframes) {
  for (win_diag_mode = 0; win_diag_mode < 3; ++win_diag_mode) {
    diag_kinds();
    diag_calls("kinds");
  }
  for (int round : {0, 1, 6, 7}) {  // cold before the end, then on the way; the UI thread asking, then the pool
    win_diag_mode = round % 3;
    diag_round(bframes, round);
    diag_calls("round");
  }
  win_diag_mode = 0;
}

// Shift just the B-frame fixture's 300 ms presentation to 350 ms. The
// second ctts run covers one sample, with a timescale of 10240 ticks/s.
static void check_variable_frames(WinMediaCache *cache, const std::vector<uint8_t> &bytes) {
  const uint8_t tag[] = {'c', 't', 't', 's'};
  auto run = std::search(bytes.begin(), bytes.end(), tag, tag + 4);
  REQUIRE(bytes.end() - run >= 28);
  REQUIRE(mp4_u32(&run[20]) == 1 && mp4_u32(&run[24]) == 4096);
  uint8_t offset[] = {0, 0, 0x12, 0};  // 4608 ticks
  EnterCriticalSection(&cache->mu);
  CHECK(cache->write_store_locked((size_t)(run - bytes.begin()) + 24, offset, sizeof(offset)));
  LeaveCriticalSection(&cache->mu);
  WinPlayer p;
  p.use_dxgi = p.visible = p.video = p.want_play = true;
  auto frames = win_mp4_parse_frames(cache, &p.timing);
  CHECK(frames.find(L"200.000,350.000,400.000") != std::wstring::npos);
  CHECK(p.timing.max_gap_ms == 150 && p.timing.pts_ms.size() == 20);
  p.sample_pts = 2000000;
  p.did_present();
  CHECK(!p.video_stalled(200) && !p.video_stalled(700) && !p.video_stalled(1349) && p.video_stalled(1350));
}

int main(void) {
  InitializeCriticalSection(&g_call_mu);
  HRESULT co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
  CHECK(SUCCEEDED(co));
  UiHangWatch hang_watch;
  hang_watch.start();

  std::vector<uint8_t> mp4;
  CHECK(load_file("packages/host/tests/fixtures/playcheck.mp4", mp4));
  if (mp4.empty()) return 1;

  // Test 1: WinMediaCache range merging + MP4 sample-table parser
  {
    WinMediaCache *cache = new WinMediaCache(99);
    EnterCriticalSection(&cache->mu);
    // Write second half first, then first half, to verify out-of-order interval merging.
    size_t mid = mp4.size() / 2;
    CHECK(cache->write_store_locked(mid, mp4.data() + mid, mp4.size() - mid));
    cache->add_range_locked(mid, mp4.size());
    CHECK(cache->ranges.size() == 1);
    CHECK(cache->write_store_locked(0, mp4.data(), mid));
    cache->add_range_locked(0, mid);
    cache->total = (int64_t)mp4.size();
    CHECK(cache->ranges.size() == 1 && cache->ranges[0].first == 0 && cache->ranges[0].second == mp4.size());
    LeaveCriticalSection(&cache->mu);

    WinFrameTiming timing;
    std::wstring frames = win_mp4_parse_frames(cache, &timing);
    CHECK(timing.first_ms == 0 && timing.last_ms == 900 && timing.max_gap_ms == 100);
    CHECK(timing.pts_ms.empty());
    CHECK(frames == L"0.000,100.000,200.000,300.000,400.000,500.000,600.000,700.000,800.000,900.000");
    // Reduce this fixture's single stts run from ten samples to nine.
    // The padded last timestamp still looks right to frames().
    const uint8_t tag[] = {'s', 't', 't', 's'};
    auto run = std::search(mp4.begin(), mp4.end(), tag, tag + 4);
    CHECK(mp4.end() - run >= 16);
    if (mp4.end() - run >= 16) {
      uint8_t nine = 9;
      EnterCriticalSection(&cache->mu);
      CHECK(cache->write_store_locked((size_t)(run - mp4.begin()) + 15, &nine, 1));
      LeaveCriticalSection(&cache->mu);
      timing.pts_ms = {0, 1000, 1100};
      CHECK(win_mp4_parse_frames(cache, &timing) == frames && !timing.max_gap_ms);
      CHECK(timing.pts_ms.empty());
    }
    cache->close();
    cache->release();
  }

  // Test 1c: a BeginRead over bytes only partly cached stays pending until all of them are cached, then completes
  // once with all of them (a short read before the end would read as the end of the stream).
  {
    CHECK(win_player_ensure_mf());
    WinMediaCache *cache = new WinMediaCache(101);
    EnterCriticalSection(&cache->mu);
    cache->total = (int64_t)mp4.size();
    CHECK(cache->write_store_locked(0, mp4.data(), 512));
    cache->add_range_locked(0, 512);
    LeaveCriticalSection(&cache->mu);
    WinByteStream *stream = new WinByteStream(cache, L"video/mp4", L"");
    CountingCallback *cb = new CountingCallback;
    cb->stream = stream;
    std::vector<uint8_t> buf(1024);
    CHECK(SUCCEEDED(stream->BeginRead(buf.data(), 1024, cb, NULL)));
    EnterCriticalSection(&cache->mu);
    CHECK(cache->pending_async.size() == 1);
    LeaveCriticalSection(&cache->mu);
    std::vector<ComPtr<IMFAsyncResult>> ready;
    EnterCriticalSection(&cache->mu);
    CHECK(cache->write_store_locked(512, mp4.data() + 512, 512));
    cache->add_range_locked(512, 1024);
    cache->collect_ready_async_locked(ready);
    LeaveCriticalSection(&cache->mu);
    CHECK(ready.size() == 1);
    cache->invoke_ready(ready);
    CHECK(WaitForSingleObject(cb->done, 5000) == WAIT_OBJECT_0);
    CHECK(cb->calls == 1 && cb->hr == S_OK && cb->got == 1024);
    CHECK(memcmp(buf.data(), mp4.data(), 1024) == 0);
    QWORD at = 0;
    CHECK(SUCCEEDED(stream->GetCurrentPosition(&at)) && at == 1024);
    pump_ui(NULL, NULL, 0.0, 0);
    cb->stream.Reset();
    cb->Release();
    stream->Close();
    stream->Release();
    cache->close();
    cache->release();
  }

  // Test 1b: MP4 sample-table parser on AV1 (50 frames), B-frames + edit list + trailing moov (20 frames), and WebM (empty)
  {
    auto check_frames_file = [](const char *path, int expected_count) {
      std::vector<uint8_t> bytes;
      CHECK(load_file(path, bytes));
      if (bytes.empty()) return;
      WinMediaCache *c = new WinMediaCache(100);
      EnterCriticalSection(&c->mu);
      CHECK(c->write_store_locked(0, bytes.data(), bytes.size()));
      c->add_range_locked(0, bytes.size());
      c->total = (int64_t)bytes.size();
      LeaveCriticalSection(&c->mu);
      WinFrameTiming timing;
      std::wstring f = win_mp4_parse_frames(c, &timing);
      if (expected_count == 20) check_variable_frames(c, bytes);
      c->close();
      c->release();
      if (expected_count == 0) {
        CHECK(f.empty());
        CHECK(timing.max_gap_ms == 0);
        return;
      }
      std::wstring want;
      wchar_t buf[32];
      for (int i = 0; i < expected_count; i++) {
        if (i > 0) want += L',';
        swprintf(buf, 32, L"%.3f", (double)i * 100.0);
        want += buf;
      }
      CHECK(f == want);
      CHECK(timing.first_ms == 0 && timing.last_ms == (expected_count - 1) * 100 &&
            fabs(timing.max_gap_ms - 100) < 0.001);
    };
    check_frames_file("packages/host/tests/fixtures/playcheck-av1.mp4", 50);
    check_frames_file("packages/host/tests/fixtures/playcheck-bframes.mp4", 20);
    check_frames_file("packages/host/tests/fixtures/playcheck.webm", 0);
  }

  g_reject_call = true;
  win_player_post_tick();
  CHECK(!win_player_tick_pending);
  g_reject_call = false;
  win_player_post_tick();
  CHECK(win_player_tick_pending);
  pump_ui(NULL, NULL, 0, 0);
  CHECK(!win_player_tick_pending);

  check_reads(mp4);
  check_sync_reads(mp4);
  check_notify_rejection();
  {
    std::vector<uint8_t> clip;
    CHECK(load_file("packages/host/tests/fixtures/playcheck-bframes.mp4", clip));
    CHECK(start_warp());
    win_diag_ui = GetCurrentThreadId();
    (void)&diag_asks;
    if (g_dc) diag_plan();
    win_diag_ui = 0;
    fflush(NULL);
    if (GetCurrentThreadId()) return g_failed ? 1 : 0;  // the other tests are left out here
  }
  CHECK(start_warp());

  // Test 2: End-to-end native IMFMediaEngine playback + frames() + grab_frame(500) on playcheck.mp4
  // Feed bytes in small 512-byte chunks to exercise multi-chunk WinMediaCache streaming.
  {
    View *v = new View;
    v->vid = 1;
    v->kind = 1;
    CHECK(win_player_init(v, L"video/mp4"));
    views[v->vid] = v;
    v->player->cache->start_probe();

    ULONGLONG t0 = GetTickCount64();
    while (!v->ready && !v->failed && GetTickCount64() - t0 < 45000) {
      pump_ui(v, &mp4, (double)mp4.size(), 512);
      Sleep(5);
    }
    ULONGLONG ready_ms = GetTickCount64() - t0;
    if (v->ready && ready_ms > 15000) {
      fprintf(stderr, "win_player_test: cold IMFMediaEngine ready took %llu ms (> 15000 ms)\n",
              (unsigned long long)ready_ms);
    }
    if (!v->ready && !v->failed) win_player_tell_stages(v, "not ready after 45 s");
    CHECK(v->ready == 1 && !v->failed);
    CHECK(v->dur >= 900.0 && v->dur <= 1100.0);
    CHECK(v->vw == 64 && v->vh == 48);

    // Request frames (op 20)
    win_player_control(v, 20, 0.0);
    t0 = GetTickCount64();
    while (!v->frames_said && GetTickCount64() - t0 < 5000) {
      pump_ui(v, &mp4, (double)mp4.size(), 512);
      Sleep(5);
    }
    CHECK(v->frames_said);
    CHECK(v->player->timing.max_gap_ms == 100 && v->player->timing.last_ms == 900);
    CHECK(v->frames == L"0.000,100.000,200.000,300.000,400.000,500.000,600.000,700.000,800.000,900.000");

    if (v->ready && g_dc) check_playback(v, mp4);

    views.erase(v->vid);
    v->closed = true;
    win_player_close(v);
    delete v;
  }

  // Test 2b: an MP4 whose moov trails its mdat, its reads answered one 512-byte piece per pump. The engine starts
  // once the first piece says the length, and Media Foundation's MP4 source takes a short read as the stream's end,
  // so a read must wait for all its bytes rather than answer with the first piece cached.
  {
    std::vector<uint8_t> trailing;
    CHECK(load_file("packages/host/tests/fixtures/playcheck-bframes.mp4", trailing));
    View *v = new View;
    v->vid = 4;
    v->kind = 1;
    CHECK(win_player_init(v, L"video/mp4"));
    views[v->vid] = v;
    win_player_control(v, 11, 800);
    CHECK(!v->ready && v->pos == 800 && v->player->has_pending_seek);
    win_player_control(v, 3, 100);
    CHECK(!v->ready && v->pos == 100 && v->player->has_pending_seek);
    v->player->cache->start_probe();
    std::vector<PieceRead> open;
    ULONGLONG t0 = GetTickCount64();
    while ((!v->ready || !open.empty()) && !v->failed && GetTickCount64() - t0 < 15000) {
      pump_pieces(v, trailing, open, 512);
      Sleep(5);
    }
    CHECK(v->ready == 1 && !v->failed);
    CHECK(v->vw == 64 && v->vh == 36);
    if (v->ready && g_dc) check_scrub(v, trailing);
    views.erase(v->vid);
    v->closed = true;
    win_player_close(v);
    delete v;
  }

  check_stream_loss();
  check_scrub_cache();
  if (g_dc) {
    std::vector<uint8_t> bytes;
    CHECK(load_file("packages/host/tests/fixtures/playcheck-bframes.mp4", bytes));
    // Real-time frame-accurate scrubbing E2E on WARP + MF
    {
      View *v = new View;
      v->vid = 20;
      v->kind = 1;
      CHECK(win_player_init(v, L"video/mp4"));
      views[v->vid] = v;
      check_realtime_scrub(v, bytes);
      views.erase(v->vid);
      v->closed = true;
      win_player_close(v);
      delete v;
      pump_ui(NULL, NULL, 0, 0);
      CHECK(!win_player_pacer_thread);
    }
    // Same packets as playcheck-bframes.mp4, remuxed at 600 ticks/s with
    // PTS and DTS from 700 ms shifted by 1500 ms. Frame seven lasts 1600 ms.
    std::vector<uint8_t> hold_bytes;
    CHECK(load_file("packages/host/tests/fixtures/playcheck-hold.mp4", hold_bytes));
    int vid = 5;
    for (DeliveryCase test : {DeliveryCase::Continuous, DeliveryCase::Resume, DeliveryCase::Close, DeliveryCase::Stall,
                              DeliveryCase::Hold}) {
      View v;
      v.vid = vid++;
      if (!win_player_init(&v, L"video/mp4")) { CHECK(false); continue; }
      views[v.vid] = &v;
      check_delivery(&v, test == DeliveryCase::Hold ? hold_bytes : bytes, test);
      int gen = win_player_next_gen;
      views.erase(v.vid);
      v.closed = true;
      win_player_close(&v);
      pump_ui(NULL, NULL, 0, 0);
      CHECK(win_player_next_gen == gen && !win_player_pacer_thread);
    }
  }

  // Test 3: Empty media (view check pattern: b"", total=-1, more=0) fails cleanly with player_failure == -4
  {
    View *v = new View;
    v->vid = 2;
    v->kind = 1;
    CHECK(win_player_init(v, L"video/mp4"));
    views[v->vid] = v;
    v->player->cache->start_probe();
    std::vector<uint8_t> empty;
    ULONGLONG t0 = GetTickCount64();
    while (!v->failed && GetTickCount64() - t0 < 5000) {
      pump_ui(v, &empty, -1.0, 0);
      Sleep(5);
    }
    CHECK(v->failed && v->player_failure == -4);
    views.erase(v->vid);
    v->closed = true;
    win_player_close(v);
    delete v;
  }

  // Test 4: Read error (total == -2) fails cleanly with player_failure == -1
  {
    View *v = new View;
    v->vid = 3;
    v->kind = 1;
    CHECK(win_player_init(v, L"video/mp4"));
    views[v->vid] = v;
    v->player->cache->start_probe();
    double req_out[2] = {};
    int rid = win_player_read_next(v, req_out);
    CHECK(rid > 0);
    win_player_read_answer(v, rid, NULL, 0, -2.0, 0);
    CHECK(v->failed && v->player_failure == -1);
    grabs.clear();
    win_player_control(v, 22, 64);
    CHECK(v->still_state == -1 && grabs.size() == 1 && grabs.front().second == -1);
    views.erase(v->vid);
    v->closed = true;
    win_player_close(v);
    delete v;
  }

  check_seek_samples();
  check_seek_order();
  check_delivery_timing();
  {
    std::vector<uint8_t> bframes_mp4;
    CHECK(load_file("packages/host/tests/fixtures/playcheck-bframes.mp4", bframes_mp4));
    if (!bframes_mp4.empty()) check_streaming(bframes_mp4);
    check_rebuffer();
    check_play_windows();
    check_stream_windows();
    if (!bframes_mp4.empty()) check_two_track_parse(bframes_mp4);
    win_diag_ui = GetCurrentThreadId();
    void (*left_out)(const std::vector<uint8_t> &) = check_throttled_playback; (void)left_out;  // (left out here: this run is for the loop)
    if (!bframes_mp4.empty() && g_dc) diag_asks(bframes_mp4);
    win_diag_ui = 0;
  }
  pump_ui(NULL, NULL, 0, 0);
  g_dc.Reset();
  g_ctx.Reset();
  g_dev.Reset();
  if (win_player_mf_started) MFShutdown();
  if (SUCCEEDED(co)) CoUninitialize();
  DeleteCriticalSection(&g_call_mu);

  if (g_failed) return 1;
  printf("win_player_test: OK\n");
  return 0;
}
