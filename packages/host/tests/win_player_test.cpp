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
// 8. A player on its thread: the window's pixels are those of its pictures shown by the window's own device, no engine
//    call is made on the UI thread, and none that takes long holds up the UI thread, another player, a close or the
//    process's end. The tests before drive a player step by step: the test's thread is its thread too ("stepped").
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <dcomp.h>
#include <d3d11.h>
#include <mfapi.h>
#include <mfmediaengine.h>
#pragma comment(lib, "dcomp.lib")
#pragma comment(lib, "gdi32.lib")
#include <wincodec.h>
#include <wrl.h>
#include <tlhelp32.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <atomic>
#include <deque>
#include <functional>
#include <map>
#include <memory>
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
  bool snapping = false;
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
// While g_hold_ends is not signalled, no engine let go of gets to its Shutdown: one that would take for ever.
static HANDLE g_hold_ends;
static std::atomic<int> g_ended_loud{0};  // ends whose engine was not muted
static void win_player_test_before_end(IMFMediaEngine *engine) {
  g_ended_loud += !engine->GetMuted();
  if (g_hold_ends) WaitForSingleObject(g_hold_ends, INFINITE);
}
// While g_hold_disk is not signalled, no write to a temporary file gets anywhere: a disk that hangs. g_fail_disk: a full
// one. No read or write is ever on the UI thread.
static HANDLE g_hold_disk;
static std::atomic<bool> g_fail_disk{false};
static std::atomic<int> g_disk_ui{0}, g_disk_reads{0};
static DWORD g_ui_thread = GetCurrentThreadId();
static bool win_player_test_disk(bool write) {
  g_disk_ui += GetCurrentThreadId() == g_ui_thread;
  g_disk_reads += !write;
  if (write && g_hold_disk) WaitForSingleObject(g_hold_disk, INFINITE);
  return !write || !g_fail_disk;
}
// While g_hold_opens is not signalled, no engine is made. Each one made, or about to be, on the UI thread is counted.
static HANDLE g_hold_opens;
static std::atomic<int> g_opens{0}, g_opens_ui{0};
static void win_player_test_before_open() {
  ++g_opens;
  g_opens_ui += GetCurrentThreadId() == g_ui_thread;
  if (g_hold_opens) WaitForSingleObject(g_hold_opens, INFINITE);
}
// No player's engine call is on the UI thread (one stepped by the test: while the test acts as the UI thread). Each one of
// view g_slow_vid's takes a second, or waits for g_hold_player.
static std::atomic<int> g_engine_ui{0}, g_slow_vid{0}, g_slow_calls{0};
static HANDLE g_hold_player;
static void win_player_test_engine_used();
// View g_vsync_vid's thread waits for g_vsync as for a display's next frame (g_at_vsync: how often it has). While
// g_no_device, no device can be made.
static std::atomic<int> g_vsync_vid{0}, g_at_vsync{0};
static HANDLE g_vsync;
static bool win_player_test_vsync(int vid) {
  if (vid != g_vsync_vid) return false;
  ++g_at_vsync;
  WaitForSingleObject(g_vsync, 10000);
  Sleep(20);  // (as long as a frame, whatever the clock's step)
  return true;
}
static std::atomic<bool> g_no_device{false};
static bool win_player_test_no_device() { return g_no_device; }
static HANDLE win_player_test_start_thread(LPTHREAD_START_ROUTINE proc, LPVOID arg);
#include "win_player.h"

static void win_player_test_engine_used() {
  g_engine_ui += !win_player_here && GetCurrentThreadId() == g_ui_thread;
  if (!win_player_here || win_player_here->vid != g_slow_vid) return;
  ++g_slow_calls;
  if (g_hold_player) WaitForSingleObject(g_hold_player, INFINITE);
  else Sleep(1000);
}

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
  win_player_test_engine_used();  // a Present may take as long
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
  ComPtr<ID3D11Device> dev;
  ComPtr<ID3D11DeviceContext> ctx;
  back->GetDevice(&dev);
  dev->GetImmediateContext(&ctx);
  d.r = d.g = d.b = -1;
  HRESULT hr = dev->CreateTexture2D(&desc, NULL, &pixels);
  CHECK(SUCCEEDED(hr));
  if (FAILED(hr)) return S_OK;
  D3D11_BOX box = {59, 11, 0, 62, 14, 1};
  ctx->CopySubresourceRegion(pixels.Get(), 0, 0, 0, 0, back, 0, &box);
  D3D11_MAPPED_SUBRESOURCE map = {};
  hr = ctx->Map(pixels.Get(), 0, D3D11_MAP_READ, 0, &map);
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
  ctx->Unmap(pixels.Get(), 0);
  d.r = r / 9;
  d.g = g / 9;
  d.b = b / 9;
  return S_OK;
}

static void win_player_test_presented(View *v) {
  DeliveryProbe &d = v->probe;
  ++d.successes;
  if (v->first_present_pts < 0) v->first_present_pts = v->sample_pts;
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

// ---- players stepped by the test
//
// A player opened while g_step has the state of its thread (WinPlayerThread) as ever, but no thread runs it: the test's
// does, as the UI thread and as the player's, one at a time (win_player_here says which). What each asks of the other
// goes the way it always goes. `v` in these tests is the View only the player knows; window_of(v) is the window's.
static bool g_step = true;
static std::vector<std::shared_ptr<WinPlayerThread>> g_stepped;
static std::shared_ptr<WinPlayerThread> g_idle;  // the thread of the tests with a WinPlayer alone, or a fake engine

static HANDLE win_player_test_start_thread(LPTHREAD_START_ROUTINE proc, LPVOID arg) {
  if (!g_step) return CreateThread(NULL, 0, proc, arg, 0, NULL);
  auto *start = (std::pair<std::shared_ptr<WinPlayerThread>, HMODULE> *)arg;
  g_stepped.push_back(start->first);
  --win_player_threads;  // none was started
  FreeLibrary(start->second);
  delete start;
  return CreateEventW(NULL, TRUE, FALSE, NULL);  // a handle for the caller to close
}

struct ActAs {  // NULL: the UI thread
  WinPlayerThread *was = win_player_here;
  explicit ActAs(WinPlayerThread *t) { win_player_here = t; }
  ~ActAs() { win_player_here = was; }
};

static void make_idle_player() {
  g_idle = std::make_shared<WinPlayerThread>();
  g_idle->own = new View;
  g_idle->vid = g_idle->own->vid = -1;
  g_idle->own->player = new WinPlayer;
  win_player_here = g_idle.get();
}

static void end_idle_player() {
  win_player_here = NULL;
  delete g_idle->own->player;
  delete g_idle->own;
  g_idle.reset();
}

static void start_threads() {
  g_step = false;
  win_player_here = NULL;
}

static WinPlayerThread *step_of(const View *v) {
  for (auto &t : g_stepped)
    if (t->own == v) return t.get();
  return NULL;
}

static View *window_of(View *v) { return step_of(v) ? find(v->vid) : v; }

// The next call for the UI thread (`from`: only what that player says of itself).
static bool next_app_call(PendingCall &call, const WinPlayerThread *from = NULL) {
  EnterCriticalSection(&g_call_mu);
  auto it = std::find_if(g_calls.begin(), g_calls.end(), [&](const PendingCall &c) {
    return !from ||
           (c.fn == WinPlayerThread::heard_ui && ((std::shared_ptr<WinPlayerThread> *)c.arg)->get() == from);
  });
  bool found = it != g_calls.end();
  if (found) {
    call = *it;
    g_calls.erase(it);
  }
  LeaveCriticalSection(&g_call_mu);
  return found;
}

// The next call for a player (`asked`: only what the UI thread asks of it, not its engine's events nor a worker's).
static bool next_player_call(WinPlayerThread *t, WinPlayerThread::Call &call, bool asked) {
  AcquireSRWLockExclusive(&t->lock);
  auto it = std::find_if(t->calls.begin(), t->calls.end(),
                         [&](const WinPlayerThread::Call &c) { return !asked || !c.fn; });
  bool found = it != t->calls.end();
  if (found) {
    call = std::move(*it);
    t->calls.erase(it);
  }
  ReleaseSRWLockExclusive(&t->lock);
  return found;
}

static bool run_app_calls(const WinPlayerThread *from = NULL) {
  ActAs ui(NULL);
  PendingCall call;
  bool any = false;
  while (next_app_call(call, from)) {
    any = true;
    ui_step("app call");
    ULONGLONG started = GetTickCount64();
    call.fn(call.arg);
    ui_step_done(started);
  }
  return any;
}

static bool run_player_calls(WinPlayerThread *t, bool asked) {
  ActAs player(t);
  WinPlayerThread::Call call;
  bool any = false;
  while (next_player_call(t, call, asked)) {
    any = true;
    View *v = t->own;
    if (call.fn == win_player_on_mf_event_ui) {
      WinMfEventMsg *m = (WinMfEventMsg *)call.arg;
      static int logged;
      if (v->player->gen == m->gen && logged++ < 100) trace_player(v, "notify", m->event, m->seek_id);
      ui_step("mf event", m->vid, (int)m->event);
    } else if (call.fn == WinMediaCache::io_check_ui_cb) {
      ui_step("io check", t->vid);
    } else {
      ui_step("player call", t->vid, call.op);
    }
    if (call.fn == win_player_retry_ui && v->player->gen == ((WinVideoRetry *)call.arg)->gen) {
      WinPlayer *p = v->player;
      v->probe.resume_ms = p->pending_seek_ms;
      vlog("software retry gen=%d pending=%.3f play=%d pos=%.3f", p->gen, p->pending_seek_ms, (int)p->want_play, v->pos);
    }
    ULONGLONG started = GetTickCount64();
    t->do_call(call);
    ui_step_done(started);
  }
  return any;
}

static bool ticking() {  // some stepped player has a frame to look for at each vsync
  for (auto &t : g_stepped) {
    ActAs player(t.get());
    if (win_player_needs_tick(t->own)) return true;
  }
  return false;
}

// Does `fn` as the UI thread, to the window's View. A stepped player then does at once what that asked of it, before any
// event of its engine that waits, and the window has what it says to that. The test goes on as that player.
template <class Fn>
static void ui_ask(View *v, Fn fn, bool settle = true) {
  WinPlayerThread *t = step_of(v);
  {
    ActAs ui(NULL);
    fn(window_of(v));
  }
  if (!t) return;
  win_player_here = t;
  while (settle && (run_player_calls(t, true) || run_app_calls(t))) {}
}

static void ui_control(View *v, int op, double value) {
  ui_ask(v, [&](View *win) { win_player_control(win, op, value); });
}
static void ui_placed(View *v, double w, double h) {
  ui_ask(v, [&](View *win) { win_player_placed(win, w, h); });
}
static void ui_visible(View *v, bool visible) {
  ui_ask(v, [&](View *win) { win_player_set_visible(win, visible); });
}
static void ui_lost(View *v) { ui_ask(v, win_player_device_lost); }
static void ui_restored(View *v) { ui_ask(v, win_player_device_restored); }
static int ui_next(View *v, double *request) {
  ActAs ui(NULL);
  return win_player_read_next(window_of(v), request);
}
static void ui_answer(View *v, int rid, const uint8_t *data, int32_t n, double total, int more, bool settle = true) {
  ui_ask(v, [&](View *win) { win_player_read_answer(win, rid, data, n, total, more); }, settle);
}

static View *open_player(int vid) {
  View *v = new View;
  v->vid = vid;
  v->kind = 1;
  {
    ActAs ui(NULL);
    CHECK(win_player_init(v, L"video/mp4"));
  }
  views[vid] = v;
  if (!g_step) return v;
  View *own = g_stepped.back()->own;
  ui_ask(own, [](View *) {});  // where it shows
  return own;
}

static View *open_view(int vid) {
  View *v = open_player(vid);
  ui_placed(v, 64, 36);
  ui_visible(v, true);
  ui_ask(v, [](View *win) { win->player->cache->start_probe(); });
  return v;
}

static void close_view(View *v) {
  WinPlayerThread *t = step_of(v);
  View *win = window_of(v);
  views.erase(v->vid);
  win->closed = true;
  {
    ActAs ui(NULL);
    win_player_close(win);
  }
  delete win;
  if (!t) return;
  win_player_here = t;
  t->end();
  win_player_here = g_idle.get();
  g_stepped.erase(std::find_if(g_stepped.begin(), g_stepped.end(), [&](const auto &s) { return s.get() == t; }));
}

static void pump_ui(View *v, const std::vector<uint8_t> *file_bytes, double total_override, int max_chunk) {
  for (bool any = true; any;) {
    any = run_app_calls();
    for (auto &t : g_stepped) any = run_player_calls(t.get(), false) || any;
    if (g_idle) any = run_player_calls(g_idle.get(), false) || any;
  }
  for (auto &t : g_stepped) {  // as WinPlayerThread::loop, by the clock
    ActAs player(t.get());
    ui_step("player tick", t->vid);
    ULONGLONG started = GetTickCount64();
    if (t->lost_device()) t->make_device_again();
    if (win_player_needs_tick(t->own) && WinPlayerThread::now_ms() - t->ticked >= 16) t->tick();
    ui_step_done(started);
  }
  run_app_calls();
  if (v && step_of(v)) win_player_here = step_of(v);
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
    for (int rid = ui_next(v, req_out); rid != 0; rid = ui_next(v, req_out)) {
      if (rid < 0) continue;
      size_t off = req_out[0] > 0.0 ? (size_t)req_out[0] : 0;
      size_t want = req_out[1] > 0.0 ? (size_t)req_out[1] : 0;
      if (off >= file_bytes->size()) {
        ui_answer(v, rid, NULL, 0, total_override, 0);
        continue;
      }
      size_t avail = file_bytes->size() - off;
      size_t take = want < avail ? want : avail;
      size_t sent = 0;
      while (sent < take) {
        size_t piece = take - sent;
        if (max_chunk > 0 && piece > (size_t)max_chunk) piece = (size_t)max_chunk;
        int more = (sent + piece < take) ? 1 : 0;
        ui_answer(v, rid, file_bytes->data() + off + sent, (int32_t)piece, total_override, more);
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
  for (int rid = ui_next(v, req_out); rid != 0; rid = ui_next(v, req_out)) {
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
    ui_answer(v, r.rid, n ? file_bytes.data() + r.off : NULL, (int32_t)n, (double)file_bytes.size(), more);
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
  View &v;
  WinPlayer &player;
  WinMediaCache *cache;
  double request[2] = {};

  ReadTest() : v(*open_player(105)), player(*v.player), cache(player.cache) {
    // Feed the byte stream without opening a decoder; the layer is not looked at.
    player.engine_started = window_of(&v)->player->engine_started = true;
    player.video = player.layer_there = player.layer_failed = false;
    player.stream.Attach(new WinByteStream(cache, L"video/mp4", L""));
  }
  ~ReadTest() {
    cache->close();
    player.stream.Reset();
    close_view(&v);
    pump_ui(NULL, NULL, 0, 0);
  }
  int next() { return ui_next(&v, request); }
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
    ui_answer(&t.v, rid, NULL, 0, -2, 0);
    CHECK(!t.v.failed && !t.cache->failed);
    ui_answer(&t.v, fresh, data.data() + 100, 32, 500, 1);
    ui_answer(&t.v, fresh, NULL, 0, 500, 0);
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
    ui_answer(&t.v, rid, data.data(), 16, 500, 0);
    CHECK(WaitForSingleObject(b->done, 5000) == WAIT_OBJECT_0);
    CHECK(b->calls == 1 && b->hr == S_OK && b->got == 16 && !memcmp(second, data.data(), 16));
    CHECK(s->Seek(msoBegin, 100, 0, NULL) == S_OK && s->BeginRead(first, 16, a.Get(), NULL) == S_OK);
    rid = t.next();
    CHECK(rid > 0 && t.request[0] == 100);
    CHECK(other->BeginRead(second, 16, b.Get(), NULL) == S_OK);
    int gap = t.next();
    CHECK(gap > 0 && t.request[0] == 16 && t.request[1] == 84);  // next in-flight range
    ui_answer(&t.v, rid, data.data() + 100, 16, 500, 0);
    ui_answer(&t.v, gap, data.data() + 16, 16, 500, 0);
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
    ui_answer(&t.v, rid, head, 4096, 1048576, 1);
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
    ui_answer(&t.v, rid, NULL, 0, -2, 0);
    CHECK(!t.v.failed && !t.cache->failed);
    if (mode != 2) {
      CHECK(s->Read(bytes, 16, &got) == E_PENDING);
      int tail = t.next();
      CHECK(tail > rid && t.request[0] == 1048560 && t.request[1] == 16);
      ui_answer(&t.v, tail, data.data(), 16, 1048576, 0);
      CHECK(s->Read(bytes, 16, &got) == S_OK && got == 16 && !memcmp(bytes, data.data(), 16));
    }
  }
  {
    ReadTest t;
    t.cache->start_probe();
    int rid = t.next();
    ui_answer(&t.v, rid, data.data(), 1024, 1048576, 1);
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
    ui_answer(&t.v, rid, NULL, 0, -2, 0);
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
    ui_answer(&t.v, rid, data.data(), 8, 16, 0);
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
    ui_answer(&t.v, rid, data.data(), 8, 16, 1);
    CHECK(window_of(&t.v)->given == 16 && win_player_state(&t.v) == 0);
    ui_answer(&t.v, rid, data.data() + 8, 8, 16, 0);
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
      ui_answer(&t.v, rid, data.data(), 8, 100, 1);
      ui_answer(&t.v, rid, data.data() + 8, 8, 100, 0);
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
    LONG refs = t.cache->ref;
    int calls = g_outside;
    t.cache->start_probe();
    CHECK(g_outside == calls + 1 && !t.cache->notify_pending && t.cache->ref == refs && t.next() > 0);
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

static void check_ended_refresh() {
  struct Engine {
    bool ended = true;
    double duration = 2.0;
    double GetDuration() { return duration; }
    double GetCurrentTime() { return 1.9; }
    double GetPlaybackRate() { return 1.0; }
    bool IsEnded() { return ended; }
    bool IsPaused() { return false; }
    bool HasVideo() { return true; }
    HRESULT GetNativeVideoSize(DWORD *, DWORD *) { return E_NOTIMPL; }
    USHORT GetReadyState() { return MF_MEDIA_ENGINE_READY_HAVE_ENOUGH_DATA; }
  } engine;
  View v;
  WinPlayer p;
  v.player = &p;
  auto refresh = [&] { win_player_refresh_state_on(&v, &engine); };

  // A tick sees the end before ENDED. A backward seek right then must be a paused seek.
  for (bool buffering : {false, true}) {
    p.want_play = true;
    p.io_paused = buffering;
    v.ended = 0;
    v.playing = !buffering;
    v.buffering = buffering;
    v.pos = 1900;
    for (int i = 0; i < 2; ++i) {  // the later notification sees the same end
      refresh();
      CHECK(v.ended && !v.playing && !v.buffering);
      CHECK(!p.want_play && !p.io_paused);
      CHECK(v.pos == 2000 && v.ahead == 2000);
    }
  }
  p.want_play = true;
  engine.duration = -1;
  refresh();
  CHECK(v.ended && !p.want_play && v.pos == 1900);
  engine.duration = 2;

  // The previous end may still be reported while replay seeks or the scrub owns the picture.
  p.want_play = true;
  auto pending = [&] {
    v.pos = 200;
    refresh();
    CHECK(!v.ended && p.want_play && v.pos == 200);
  };
  for (bool *flag : {&p.has_pending_seek, &p.seeking, &p.scrub_served}) {
    *flag = true;
    pending();
    *flag = false;
  }
  p.scrub_owed_ms = 200;
  pending();
  p.scrub_owed_ms = -1;
  p.picture = WinPlayer::Picture::AwaitingAck;
  refresh();
  CHECK(!v.ended && p.want_play);
  p.picture = WinPlayer::Picture::Normal;
  engine.ended = false;
  p.io_paused = true;
  refresh();
  CHECK(!v.ended && p.want_play && p.io_paused && v.buffering);
  p.io_paused = false;
  refresh();
  CHECK(!v.ended && v.playing && p.want_play);
}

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

  // MF landed on the frame before the one asked for, at a time inside it (CI: 0.2 s -> 1.7 s, the picture of 1.6 s at
  // 1.67 s). It is asked again at once. The right one may come then, or after MF has landed on the early one again;
  // only at the deadline is that shown.
  std::vector<double> tenths;
  for (int i = 0; i < 20; ++i) tenths.push_back(i * 100.0);
  p.timing = WinFrameTiming::from_sorted(tenths);
  CHECK(p.timing.pts_ms.empty() && p.timing.each_ms == 100);
  CHECK(p.timing.before(1764, 1800) && p.timing.before(1700, 1800) && !p.timing.before(1800, 1800));
  CHECK(!p.timing.before(1764, 1799) && !p.timing.before(1800, 1850) && !p.timing.before(1900, 2000));
  CHECK(!WinFrameTiming::from_sorted({0, 16, 100, 116}).before(0, 100));  // not known: spacing varies, no list is kept
  WinFrameTiming later = WinFrameTiming::from_sorted({500, 600, 700, 800});  // none is before the first
  CHECK(later.each_ms == 100 && !later.before(0, 200) && !later.before(0, 499) && later.before(0, 500));
  CHECK(!later.before(500, 599) && later.before(564, 600));
  WinFrameTiming held = WinFrameTiming::from_sorted({0, 100, 3000, 3100});
  CHECK(held.before(164, 3000) && !held.before(164, 2900) && !held.before(3100, 3200));
  enum class Then { Comes, Unlanded, LandsEarlyAgain, NeverComes };
  for (Then then : {Then::Comes, Then::Unlanded, Then::LandsEarlyAgain, Then::NeverComes}) {
    hidden_seek();
    p.seek_rebuilds = WinPlayer::kSeekRebuilds;  // isolate it from deadline recovery
    p.seek_drive_running = true;
    count();
    auto tick = [&](ULONGLONG now, LONGLONG pts) {
      engine.sample = pts;
      if (engine.seeking) engine.samples_until_idle = 1;
      return win_player_seek_frame(&v, &engine, now, true);
    };
    if (then == Then::Unlanded) {  // offered once, before its SEEKED
      p.picture = WinPlayer::Picture::Normal;
      engine.seeking = true;
      CHECK(!tick(101, 1640000) && !engine.seeking && engine.seeks == seeks);
      p.land_seek(engine.target);
    }
    CHECK(!tick(101, then == Then::Unlanded ? -1 : 1640000) && landed_again(1));
    bool again = then == Then::LandsEarlyAgain || then == Then::NeverComes;
    CHECK(!tick(102, again ? 1640000 : 2000000) && !engine.seeking);  // its SEEKED is still to come
    p.land_seek(engine.target);
    ULONGLONG now = 103;
    if (again) CHECK(!tick(now++, 1640000) && !p.frame_current && engine.seeks == seeks + 1);
    if (then == Then::NeverComes) {
      for (; now < 2100; ++now) {
        CHECK(!tick(now, 1640000));
        if (!engine.seeking && p.picture != WinPlayer::Picture::Landed) p.land_seek(engine.target);
      }
      CHECK(!p.frame_current);
    }
    LONGLONG shown = then == Then::NeverComes ? 1640000 : 2000000;
    CHECK(tick(now, shown) && p.frame_current && v.pos == 200 && !p.seeking && !p.seek_deadline);
    CHECK(p.sample_pts == shown && engine.seeks == seeks + (then == Then::NeverComes ? 3 : 1));
    p.seek_drive_running = false;
  }
  p.seek_rebuilds = 0;
  p.seek_early_off = false;
  p.timing = {};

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
    std::deque<WinPlayerThread::Call> &queue = win_player_here->calls;
    for (auto it = queue.begin(); it != queue.end(); ++it) {
      auto *r = (WinVideoRetry *)it->arg;
      if (it->fn != win_player_retry_ui || r->vid != v.vid || r->gen != p.gen) continue;
      delete r;
      queue.erase(it);
      found = true;
      break;
    }
    return found;
  };
  auto calls = [&] { return win_player_here->calls.size(); };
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

  // Nothing but early frames, to the deadline: the engine is built again, once. The early frame shown after that does
  // not give the rebuild back, and no later seek waits for a better one.
  auto early_until_deadline = [&] {
    hidden_seek();
    p.seek_drive_running = true;
    for (ULONGLONG now = 101; now <= 2100; ++now) {
      engine.sample = 1640000;
      if (engine.seeking) engine.samples_until_idle = 1;
      if (now == 2100) return win_player_seek_frame(&v, &engine, now, true);
      CHECK(!win_player_seek_frame(&v, &engine, now, true));
      if (!engine.seeking && p.picture != WinPlayer::Picture::Landed) p.land_seek(engine.target);
    }
    return false;
  };
  auto early_at_once = [&] {
    engine.seeking = false;
    hidden_seek();
    p.seek_drive_running = true;
    count();
    engine.sample = 1640000;
    return win_player_seek_frame(&v, &engine, 101, true) && p.frame_current && engine.seeks == seeks && v.pos == 200;
  };
  p.timing = WinFrameTiming::from_sorted(tenths);
  CHECK(!early_until_deadline() && p.recovering && p.seek_rebuilds == 1 && queued_rebuild() && !p.seek_early_off);
  p.recovering = p.has_pending_seek = false;
  CHECK(early_until_deadline() && p.frame_current && !p.recovering && p.seek_rebuilds == 1 && calls() == queued);
  CHECK(p.seek_early_off && early_at_once() && calls() == queued);
  p.seek_early_off = false;
  CHECK(!early_at_once());
  // MF counts from the first frame, the file's own times start 100 ms later: no sample is early for that.
  std::vector<double> shifted;
  for (int i = 0; i < 100; ++i) shifted.push_back(100 + i * 20.0);
  p.timing = WinFrameTiming::from_sorted(shifted);
  p.lowest_pts = 1000000;
  CHECK(p.timing.before(164, 200) && !early_at_once());
  p.lowest_pts = 0;
  CHECK(early_at_once());
  p.timing = {};
  p.seek_rebuilds = 0;
  engine.seeking = false;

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
  View *win = window_of(v);
  if (!await_player(v, mp4, "hidden first sample", [&] { return p->frame_ready; })) return;
  REQUIRE(win_player_state(v) == 1 && !v->drawn && !p->chain && !ticking());
  grabs.clear();
  ui_control(v, 22, 64);
  REQUIRE(win->still_state == -1 && win->still.empty() && grabs.size() == 1 && grabs.front() == std::make_pair(v->vid, -1));
  grabs.clear();
  ui_placed(v, 64, 48);
  g_no_device = true;
  step_of(v)->let_go_of_device();
  ui_visible(v, true);
  g_no_device = false;
  REQUIRE(!v->drawn && !p->chain);
  ui_visible(v, false);
  int commits = g_commits;
  ui_visible(v, true);
  if (!await_player(v, mp4, "first present", [&] { return v->drawn != 0; })) return;
  REQUIRE(p->chain && !p->use_dxgi && g_commits > commits && win->said_drawn && red_at(v, 32, 24) > 200);
  UINT presented = 0;
  REQUIRE(p->chain && SUCCEEDED(p->chain->GetLastPresentCount(&presented)) && presented > 0);
  ui_control(v, 22, 64);
  REQUIRE(win->still_state == 2 && grabs.size() == 1 && grabs.front() == std::make_pair(v->vid, 1));
  REQUIRE(win->still.size() > 2 && win->still[0] == 0xff && win->still[1] == 0xd8);
  int gw = 0, gh = 0;
  uint8_t r = 0, g = 0, b = 0;
  REQUIRE(decode_center_rgb(win->still, gw, gh, r, g, b) && gw == 64 && gh == 48 && r > 200 && g < 60 && b < 60);
  grabs.clear();
  ui_lost(v);
  REQUIRE(!v->drawn && !win->said_drawn && !p->chain && win_player_state(v) == 1);
  ui_restored(v);
  REQUIRE(v->drawn && win->said_drawn && p->chain && red_at(v, 32, 24) > 200);

  ui_control(v, 1, 0);
  REQUIRE(ticking());
  p->video = false;
  REQUIRE(!win_player_needs_tick(v));
  p->video = true;
  ui_visible(v, false);
  REQUIRE(!ticking());
  ui_visible(v, true);
  REQUIRE(ticking());
  v->buffering = 1;
  v->buf_since = 1;
  ui_control(v, 2, 0);
  REQUIRE(!v->playing && !v->buffering && !v->buf_since && !ticking());
  event_ui(v, MF_MEDIA_ENGINE_EVENT_PLAYING);
  event_ui(v, MF_MEDIA_ENGINE_EVENT_WAITING);
  REQUIRE(!v->playing && !v->buffering && !p->want_play && !ticking());

  // Simulate loss of the endpoint during playback, with a seek pending. The old engine's queued
  // messages must not finish the new engine or prevent it from resuming at the requested time.
  ui_control(v, 4, 0.5);
  ui_control(v, 10, 0.25);
  ui_control(v, 1, 0);
  ULONGLONG before_seek = GetTickCount64();
  ui_control(v, 3, 400);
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
  REQUIRE(p->has_pending_seek && !ticking());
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
  REQUIRE(v->pos >= 350 && v->pos <= v->dur && win->tells == 1 && p->engine->GetMuted());
  REQUIRE(p->engine->GetVolume() == 0.25 && p->engine->GetPlaybackRate() == 0.5);

  // Reject one approximate seek on an old IMFMediaEngineEx after shutdown, keeping the active engine live.
  // The next exact drag target must go through without a SEEKED from the rejected one.
  ui_control(v, 2, 0);
  double paused_ms = p->engine->GetCurrentTime() * 1000.0;
  REQUIRE(isfinite(paused_ms) && paused_ms >= 0 && v->dur > 900);
  double before = (std::min)(paused_ms, v->dur);
  double rejected = before < 500 ? 900 : 100;
  ui_control(v, 9, 1);
  p->engine_ex.Swap(old);
  ui_control(v, 11, rejected);
  p->engine_ex.Swap(old);
  REQUIRE(!p->seeking && !p->has_pending_seek && v->pos >= 0 && v->pos <= v->dur && v->pos < 1100);
  REQUIRE(fabs(v->pos - before) < 100);
  REQUIRE(!p->seek_drive && p->engine->IsPaused() && p->engine->GetPlaybackRate() == 0.5);
  ui_control(v, 3, 300);
  ui_control(v, 9, 0);
  trace_player(v, "paused seek after rejection");
  if (!await_player(v, mp4, "seek after rejection", [&] {
        return !p->seeking && !p->has_pending_seek && !p->engine->IsSeeking();
      })) return;
  REQUIRE(fabs(p->engine->GetCurrentTime() - 0.3) < 0.1 && red_at(v, 32, 24) > 200);
  REQUIRE(fabs(v->pos - 300) < 100 && !v->playing);
  REQUIRE(!p->seek_drive && p->engine->IsPaused() && p->engine->GetMuted() && p->engine->GetVolume() == 0.25);
  REQUIRE(p->engine->GetDefaultPlaybackRate() == 0.5 && p->engine->GetPlaybackRate() == 0.5);
  ui_control(v, 4, 1);
  ui_visible(v, false);  // the original play-to-end case runs without any frame timer

  // Play to end (op 1)
  ui_control(v, 1, 0.0);
  ULONGLONG t0 = GetTickCount64();
  while (!v->ended && !v->failed) {
    bool last = GetTickCount64() - t0 >= 15000;
    pump_ui(v, &mp4, (double)mp4.size(), 512);  // the last one takes what came during the last sleep
    if (last) break;
    ui_sleep(10);
  }
  trace_player(v, "play to end");
  REQUIRE(v->ended == 1 && !v->failed);

  REQUIRE(!ticking());
  if (v->ended) {
    ui_control(v, 1, 0);
    event_ui(v, MF_MEDIA_ENGINE_EVENT_ENDED);
    event_ui(v, MF_MEDIA_ENGINE_EVENT_PAUSE);
    REQUIRE(v->player->want_play && !v->ended);
    if (!await_player(v, mp4, "replay to end", [&] { return v->ended != 0; })) return;
    REQUIRE(!v->playing && !ticking());
  }

  // Grab frame at 500 ms (op 21) and verify decoded PNG is 64x48 red
  grabs.clear();
  ui_control(v, 21, 500.0);
  t0 = GetTickCount64();
  while (win->still_state == 1 && GetTickCount64() - t0 < 15000) {
    pump_ui(v, &mp4, (double)mp4.size(), 512);
    Sleep(5);
  }
  REQUIRE(win->still_state == 2 && win->still.size() > 8);
  REQUIRE(win->still[1] == 'P' && win->still[2] == 'N' && win->still[3] == 'G');
  REQUIRE(decode_center_rgb(win->still, gw, gh, r, g, b));
  REQUIRE(gw == 64 && gh == 48);
  REQUIRE(r > 200 && g < 60 && b < 60);
}

static void check_scrub(View *v, const std::vector<uint8_t> &bytes) {
  WinPlayer *p = v->player;
  ui_placed(v, 64, 36);
  ui_visible(v, true);
  if (!await_player(v, bytes, "seek queued while loading", [&] {
        return v->drawn && !p->seeking && !p->has_pending_seek && !p->engine->IsSeeking();
      })) return;
  REQUIRE(fabs(p->engine->GetCurrentTime() - 0.1) < 0.1);
  REQUIRE(red_at(v, 60, 12) > 185);
  REQUIRE(!p->seek_drive && p->engine->IsPaused() && !v->playing && !v->buffering && !ticking());
  int presents = v->probe.successes;
  ui_control(v, 2, 0);
  ui_control(v, 9, 1);
  ui_control(v, 3, 200);
  bool seeking = p->seeking;
  win_player_on_mf_event_ui(new WinMfEventMsg{v->vid, p->gen, MF_MEDIA_ENGINE_EVENT_SEEKED, 0, 0,
                                              p->notify->seek_id - 1});
  REQUIRE(p->seeking == seeking);
  ui_control(v, 3, 700);
  ui_control(v, 3, 1500);
  ui_control(v, 9, 0);
  // Before dispatching completion, another Pause must leave the one-frame decode running.
  ui_control(v, 2, 0);
  ui_control(v, 4, 0.5);
  trace_player(v, "pending scrub release");
  REQUIRE(!p->want_play && !v->playing && !v->buffering && ticking() == !!p->seek_deadline);
  REQUIRE(!p->seeking || (p->seek_drive && p->engine->GetMuted() &&
          p->engine->GetPlaybackRate() == 0 && p->engine->GetDefaultPlaybackRate() == 0));
  if (!await_player(v, bytes, "scrub to 1.5s", [&] {
        return !p->seeking && !p->has_pending_seek && !p->engine->IsSeeking();
      })) return;
  REQUIRE(fabs(p->engine->GetCurrentTime() - 1.5) < 0.1);
  int red = red_at(v, 60, 12);
  REQUIRE(red >= 0 && red < 150 && fabs(v->pos - 1500) < 100 && v->probe.successes > presents);
  REQUIRE(!v->buffering && !v->playing && !ticking());
  REQUIRE(!p->seek_drive && p->engine->IsPaused() && !!p->engine->GetMuted() == p->muted_headless);
  REQUIRE(p->engine->GetDefaultPlaybackRate() == 0.5 && p->engine->GetPlaybackRate() == 0.5);
  ui_control(v, 4, 1);
  ui_visible(v, false);
  presents = v->probe.successes;
  ui_control(v, 3, 200);
  if (!await_player(v, bytes, "hidden seek to 0.2s", [&] {
        return !p->seeking && !p->has_pending_seek && !p->engine->IsSeeking();
      })) return;
  REQUIRE(fabs(p->engine->GetCurrentTime() - 0.2) < 0.1);
  REQUIRE(!p->seek_drive && p->engine->IsPaused() && p->engine->GetPlaybackRate() == 1);
  REQUIRE(v->probe.successes == presents);
  ui_visible(v, true);
  REQUIRE(red_at(v, 60, 12) > 185 && v->probe.successes > presents && !ticking());

  // Back and forth while paused, shown or not, at either rate: every seek must decode its own frame.
  for (int i = 0; i < 20; ++i) {
    int target = i % 2 ? 200 : 1500;
    double rate = i % 3 == 1 ? 0.5 : 1.0;
    bool shown = i % 4 < 2;
    ui_control(v, 4, rate);
    ui_visible(v, shown);
    ui_control(v, 3, target);
    char stage[48];
    snprintf(stage, sizeof stage, "paused round trip %d to %d ms", i, target);
    if (!await_player(v, bytes, stage, [&] {
          return !p->seeking && !p->has_pending_seek && !p->engine->IsSeeking();
        })) return;
    REQUIRE(fabs(p->engine->GetCurrentTime() - target / 1000.0) < 0.1);
    REQUIRE(!p->seek_drive && p->engine->IsPaused() && !v->playing && !v->buffering);
    REQUIRE(p->engine->GetPlaybackRate() == rate && p->engine->GetDefaultPlaybackRate() == rate);
    REQUIRE(!!p->engine->GetMuted() == p->muted_headless);
    if (!shown) ui_visible(v, true);
    red = red_at(v, 60, 12);
    if (p->presented_pts != target * 10000LL)
      vlog("%s: shown=%d retries=%d rebuilds=%d awaiting_ack=%d current=%d sample_pts=%lld early=%d early_pts=%lld",
           stage, (int)shown, p->seek_retries, p->seek_rebuilds, (int)p->awaiting_ack(), (int)p->frame_current,
           (long long)p->sample_pts, (int)p->seek_early, (long long)p->seek_early_pts);
    REQUIRE(target == 1500 ? red >= 0 && red < 150 : red > 185);
    REQUIRE(p->presented_pts == target * 10000LL);  // neighbours look alike: the frame asked for, not the one before
    REQUIRE(!ticking());
  }
  ui_control(v, 4, 1);

  // Natural play-to-end followed by a paused backward seek must decode the target frame.
  ui_visible(v, true);
  ui_control(v, 3, 1700);
  if (!await_player(v, bytes, "seek to 1.7s before end", [&] {
        return !p->seeking && !p->has_pending_seek && !p->engine->IsSeeking();
      })) return;
  red = red_at(v, 60, 12);
  REQUIRE(red >= 0 && red < 150 && p->presented_pts == 1700 * 10000LL);
  ui_control(v, 1, 0);
  if (!await_player(v, bytes, "play to end before paused seek", [&] {
        return v->ended == 1 && !v->playing && !ticking();
      })) return;
  REQUIRE(!p->want_play);
  ui_control(v, 3, 200);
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
  REQUIRE(!ticking());

  ui_control(v, 1, 0);
  REQUIRE(ticking());
  event_ui(v, MF_MEDIA_ENGINE_EVENT_ERROR, (DWORD)E_FAIL);
  event_ui(v, MF_MEDIA_ENGINE_EVENT_PLAY);
  REQUIRE(v->failed && !v->playing && !v->buffering && !p->want_play && !ticking());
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
  // Longest side capped at kWinScrubMaxSide (1280 px) so 1080p/4K windows keep a multi-second scrub cache.
  win_scrub_target_size(1920, 1080, 1920.0, 1080.0, tw, th);
  CHECK(tw == 1280 && th == 720);
  win_scrub_target_size(3840, 2160, 3840.0, 2160.0, tw, th);
  CHECK(tw == 1280 && th == 720);
  win_scrub_target_size(2160, 3840, 2160.0, 3840.0, tw, th);
  CHECK(tw == 720 && th == 1280);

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

  // 7. Double-buffered WinScrubFrames coverage + device-lost cleanup
  {
    auto older = std::make_shared<WinScrubFrames>();
    older->width = 4;
    older->height = 2;
    older->from_ms = 500.0;
    older->to_ms = 900.0;
    older->times = {500.0, 700.0};
    older->frames.assign(2, std::vector<uint8_t>(32, 0x55));

    auto newer = std::make_shared<WinScrubFrames>();
    newer->width = 4;
    newer->height = 2;
    newer->from_ms = 100.0;
    newer->to_ms = 500.0;
    newer->times = {100.0, 300.0};
    newer->frames.assign(2, std::vector<uint8_t>(32, 0xAA));
    newer->prev = older;

    CHECK(win_scrub_covers(newer, 200.0));
    CHECK(win_scrub_covers(newer, 650.0));
    CHECK(!win_scrub_covers(newer, 50.0));
    CHECK(!win_scrub_covers(newer, 950.0));

    WinPlayer dummy;
    dummy.scrub_cancel = std::make_shared<WinScrubCancel>();
    int gen0 = dummy.scrub_cancel->gen.load();
    dummy.scrubbing = true;
    dummy.scrub_served = true;
    dummy.scrub_last_ms = 1234.0;
    dummy.scrub_frames = newer;
    dummy.scrub_decoding = true;
    win_scrub_on_device_lost(&dummy);
    CHECK(dummy.scrub_frames == nullptr);
    CHECK(!dummy.scrub_decoding);
    CHECK(!dummy.scrub_served);
    CHECK(dummy.scrub_owed_ms == 1234.0);
    CHECK(dummy.scrub_cancel->gen.load() == gen0 + 1);
  }

  // 8. Sparse WinScrubFrames exact-interval contract (half-open [pts, end_pts))
  {
    WinScrubFrames sp;
    sp.width = 4;
    sp.height = 2;
    sp.sparse = true;
    sp.from_ms = 1280.0;
    sp.to_ms = 1400.0;
    sp.times = {1280.0, 1360.0};
    sp.end_times = {1320.0, 1400.0};
    sp.frames.assign(2, std::vector<uint8_t>(32, 0x33));
    int i0 = sp.find_frame(1280.0);
    CHECK(i0 == 0 && sp.is_exact_at(i0, 1280.0));
    CHECK(sp.is_exact_at(i0, 1300.0));
    CHECK(!sp.is_exact_at(i0, 1320.0));  // 1320 ms is NOT covered by 1280..1320 (skipped frame!)
    int i1 = sp.find_frame(1360.0);
    CHECK(i1 == 1 && sp.is_exact_at(i1, 1360.0));
  }

  // 9. Player-thread monotonicity adjudication for progressive previews
  {
    WinPlayer p;
    p.scrub_frame_ms = 1600.0;
    p.scrub_last_dir = 1;
    p.scrub_last_ms = 5000.0;
    CHECK(!win_scrub_preview_monotonic(&p, 1200.0));  // backward flash during forward drag blocked
    CHECK(win_scrub_preview_monotonic(&p, 2000.0));
    CHECK(!win_scrub_preview_monotonic(&p, 5200.0));  // overshoot past cursor blocked
    p.scrub_last_dir = -1;
    p.scrub_last_ms = 500.0;
    CHECK(!win_scrub_preview_monotonic(&p, 1800.0));  // forward flash during backward drag blocked
    CHECK(win_scrub_preview_monotonic(&p, 1000.0));
  }

  // 10. Prefetch failure must not set scrub_unavailable or clear served state; user-target failure clears served
  //     and queues a pending seek to the user's current target.
  {
    auto t = std::make_shared<WinPlayerThread>();
    View v;
    v.vid = 199;
    v.kind = 1;
    v.ready = 1;
    WinPlayer p;
    v.player = &p;
    p.vid = 199;
    p.gen = 7;
    p.scrubbing = true;
    p.scrub_served = true;
    p.scrub_shown_ms = 1000.0;
    p.scrub_last_ms = 1000.0;
    p.scrub_cancel = std::make_shared<WinScrubCancel>();
    p.scrub_frames = std::make_shared<WinScrubFrames>();
    p.scrub_frames->times = {1000.0};
    t->vid = 199;
    t->own = &v;
    ActAs act(t.get());
    CHECK(win_player_view(199) == &v);

    // Prefetch failure leaves scrub available and served intact.
    auto *pf_fail = new WinScrubWindowMsg();
    pf_fail->vid = v.vid;
    pf_fail->player_gen = p.gen;
    pf_fail->scrub_gen = p.scrub_cancel->gen.load();
    pf_fail->is_prefetch = true;
    pf_fail->reader_failed = true;
    pf_fail->done_idle = true;
    win_scrub_window_ui(pf_fail);
    CHECK(!p.scrub_unavailable && p.scrub_served && p.scrub_shown_ms == 1000.0 && p.scrub_frames != nullptr);

    // User-target failure marks unavailable, clears scrub_served, and hands off 2000 ms to the engine seek path.
    p.scrub_last_ms = 2000.0;
    p.scrub_owed_ms = 2000.0;
    auto *user_fail = new WinScrubWindowMsg();
    user_fail->vid = v.vid;
    user_fail->player_gen = p.gen;
    user_fail->scrub_gen = p.scrub_cancel->gen.load();
    user_fail->is_prefetch = false;
    user_fail->reader_failed = true;
    user_fail->done_idle = true;
    win_scrub_window_ui(user_fail);
    CHECK(p.scrub_unavailable && !p.scrub_served && p.scrub_shown_ms < 0.0 && p.scrub_frames == nullptr);
    CHECK(p.has_pending_seek && fabs(p.pending_seek_ms - 2000.0) < 1.0);
    t->own = NULL;
    v.player = NULL;
  }

  // 11. VFR dense window must not extrapolate last frame past its known end_time (even if to_ms > end_times.back()).
  {
    WinScrubFrames vfr;
    vfr.width = 4;
    vfr.height = 2;
    vfr.sparse = false;
    vfr.from_ms = 200.0;
    vfr.to_ms = 500.0;  // intentionally > end_times.back() so range check alone cannot pass
    vfr.times = {200.0, 350.0};
    vfr.end_times = {350.0, 400.0};
    vfr.frames.assign(2, std::vector<uint8_t>(32, 0x44));
    CHECK(vfr.find_frame(200.0) == 0);
    CHECK(vfr.find_frame(349.0) == 0);
    CHECK(vfr.find_frame(350.0) == 1);
    CHECK(vfr.find_frame(399.0) == 1);
    CHECK(vfr.find_frame(400.0) == -1);
  }

  // 12. Sparse window micro-move after exact settle must not flash backward (positive & negative controls).
  {
    WinPlayer p;
    p.scrubbing = true;
    p.scrub_last_dir = 1;
    p.scrub_last_ms = 210.0;
    auto sp = std::make_shared<WinScrubFrames>();
    sp->width = 4;
    sp->height = 2;
    sp->sparse = true;
    sp->from_ms = 160.0;
    sp->to_ms = 280.0;
    sp->times = {160.0, 240.0};
    sp->end_times = {200.0, 280.0};
    sp->frames.assign(2, std::vector<uint8_t>(32, 0x66));

    bool exact = false;
    // Positive control: previously at 120 ms, dragging forward to 210 ms -> sparse 160 ms is monotonic and allowed.
    p.scrub_frame_ms = 120.0;
    CHECK(win_scrub_pick_frame(&p, sp, 210.0, false, exact) == 0 && !exact);
    // Negative control: previously settled at 200 ms, dragging forward to 210 ms -> 160 < 200 MUST be rejected!
    p.scrub_frame_ms = 200.0;
    CHECK(win_scrub_pick_frame(&p, sp, 210.0, false, exact) == -1);
    // Exact control: require_exact=true accepts 240 ms and rejects 210 ms.
    CHECK(win_scrub_pick_frame(&p, sp, 240.0, true, exact) == 1 && exact);
    CHECK(win_scrub_pick_frame(&p, sp, 210.0, true, exact) == -1);
  }

  // 13. Internal gap (e.g. full-window EOS replacement) must not claim exact even when sparse == false.
  {
    WinPlayer p;
    p.scrubbing = true;
    p.scrub_last_dir = -1;
    p.scrub_last_ms = 600.0;
    p.scrub_frame_ms = 780.0;
    auto w = std::make_shared<WinScrubFrames>();
    w->width = 4;
    w->height = 2;
    w->sparse = false;
    w->from_ms = 460.0;
    w->to_ms = 2000.5;
    w->times = {460.0, 780.0};
    w->end_times = {480.0, 2000.5};
    w->frames.assign(2, std::vector<uint8_t>(32, 0x77));

    bool exact = false;
    CHECK(win_scrub_pick_frame(&p, w, 600.0, true, exact) == -1);
    CHECK(win_scrub_pick_frame(&p, w, 600.0, false, exact) == 0 && !exact);
    CHECK(win_scrub_pick_frame(&p, w, 470.0, true, exact) == 0 && exact);
    CHECK(win_scrub_pick_frame(&p, w, 1500.0, true, exact) == 1 && exact);
  }

  // 14. Same-direction sparse hit blocks stale queued exact callback, AND prefetch eviction still triggers settle.
  {
    auto t = std::make_shared<WinPlayerThread>();
    View v;
    v.vid = 201;
    v.kind = 1;
    v.ready = 1;
    WinPlayer p;
    v.player = &p;
    p.vid = 201;
    p.gen = 1;
    p.scrubbing = true;
    p.scrub_last_ms = 1200.0;
    p.scrub_owed_ms = 1200.0;
    p.scrub_last_dir = -1;
    p.scrub_dir_seq = 2;
    p.scrub_frame_ms = 1160.0;
    p.scrub_served = false;  // matches win_scrub_show_from on sparse preview
    p.scrub_decoding = false;
    p.scrub_target_seq = 5;
    p.scrub_presented_seq = 5;  // advanced on sparse preview hit at 1200 ms
    p.scrub_prefetch_ms = 960.0;
    p.scrub_cancel = std::make_shared<WinScrubCancel>();
    int sgen = p.scrub_cancel->gen.load();
    auto sess = std::make_shared<WinScrubSession>();
    p.scrub_session = sess;
    WinMediaCache *dummy_cache = new WinMediaCache(201);
    p.cache = dummy_cache;

    auto cur = std::make_shared<WinScrubFrames>();
    cur->width = 4; cur->height = 2; cur->from_ms = 3000.0; cur->to_ms = 4000.0;
    cur->times = {3000.0}; cur->end_times = {4000.0};
    cur->frames.assign(1, std::vector<uint8_t>(32, 0x11));
    auto prev = std::make_shared<WinScrubFrames>();
    prev->width = 4; prev->height = 2; prev->sparse = true; prev->from_ms = 1000.0; prev->to_ms = 2000.0;
    prev->times = {1160.0, 1240.0}; prev->end_times = {1200.0, 1280.0};
    prev->frames.assign(2, std::vector<uint8_t>(32, 0x22));
    cur->prev = prev;
    p.scrub_frames = cur;

    t->vid = 201;
    t->own = &v;
    ActAs act(t.get());

    // First, verify a stale queued exact callback from earlier miss at 2160 ms (seq=4 < presented=5) is
    // rejected by win_scrub_accept_frame BEFORE Present, with a positive control for the current target (seq=5).
    WinScrubFrameMsg *stale_fm = new WinScrubFrameMsg();
    stale_fm->vid = 201;
    stale_fm->player_gen = 1;
    stale_fm->scrub_gen = sgen;
    stale_fm->target_seq = 4;
    stale_fm->target_ms = 2160.0;
    stale_fm->frame_ms = 2160.0;
    stale_fm->exact = true;
    stale_fm->width = 4;
    stale_fm->height = 2;
    stale_fm->bgra.assign(32, 0x99);
    CHECK(!win_scrub_accept_frame(&p, stale_fm));
    WinScrubFrameMsg current_fm;
    current_fm.vid = 201;
    current_fm.player_gen = 1;
    current_fm.scrub_gen = sgen;
    current_fm.target_seq = 5;
    current_fm.target_ms = 1200.0;
    current_fm.frame_ms = 1200.0;
    current_fm.exact = true;
    current_fm.width = 4;
    current_fm.height = 2;
    CHECK(win_scrub_accept_frame(&p, &current_fm));
    win_scrub_frame_ui(stale_fm);
    CHECK(fabs(p.scrub_frame_ms - 1160.0) < 0.1);
    CHECK(fabs(p.scrub_owed_ms - 1200.0) < 0.1);

    // Next, deliver prefetch window [0, 1000) which evicts prev [1000, 2000); 1200 is now uncovered yet still owed.
    auto pf_win = std::make_shared<WinScrubFrames>();
    pf_win->width = 4; pf_win->height = 2; pf_win->from_ms = 0.0; pf_win->to_ms = 1000.0;
    pf_win->times = {0.0, 960.0}; pf_win->end_times = {960.0, 1000.0};
    pf_win->frames.assign(2, std::vector<uint8_t>(32, 0x33));
    WinScrubWindowMsg *wm = new WinScrubWindowMsg();
    wm->vid = 201;
    wm->player_gen = 1;
    wm->scrub_gen = sgen;
    wm->target_seq = 5;
    wm->is_prefetch = true;
    wm->done_idle = true;
    wm->frames = pf_win;
    win_scrub_window_ui(wm);

    CHECK(p.scrub_decoding);
    CHECK(p.scrub_target_seq == 6);
    double sm = 0.0, sv = 0.0, spw = 0.0, sph = 0.0, ssh = 0.0;
    int sdir = 0;
    uint64_t sseq = 0, swseq = 0;
    bool spf = true, sstop = true, ssettle = false;
    sess->snapshot_target(sm, sdir, sseq, swseq, sv, spf, sstop, spw, sph, ssh, ssettle);
    CHECK(fabs(sm - 1200.0) < 0.1 && !spf && ssettle && sseq == 6);

    p.cache = NULL;
    dummy_cache->release();
    p.scrub_session.reset();
    t->own = NULL;
    v.player = NULL;
  }

  // 15. Crossed-past target: failed prev extraction or sealed non-covering cache must not claim exact.
  {
    // Uncached prev_sample fails extraction -> must return ERROR, never USE_CURRENT.
    CHECK(win_scrub_resolve_crossed_past(true, 960.0, false, true, 480.0, 520.0, 980.0) == WIN_SCRUB_CROSS_ERROR);
    CHECK(win_scrub_resolve_crossed_past(true, 960.0, false, false, -1.0, -1.0, 980.0) == WIN_SCRUB_CROSS_ERROR);
    // Prev already past target (e.g. 1020) while cached last 960 was already sealed at 1000 -> MUST NOT reuse 960!
    CHECK(win_scrub_resolve_crossed_past(true, 1020.0, false, true, 960.0, 1000.0, 1010.0) == WIN_SCRUB_CROSS_ERROR);
    // Prev at 1000 extracted on 1020 crossing (even if 1020 itself fails extraction later) -> USE_PREV!
    CHECK(win_scrub_resolve_crossed_past(true, 1000.0, true, true, 960.0, 1000.0, 1010.0) == WIN_SCRUB_CROSS_USE_PREV);
    // Prev already cached -> may reuse cached prev.
    CHECK(win_scrub_resolve_crossed_past(true, 960.0, false, true, 960.0, 1000.0, 980.0) ==
          WIN_SCRUB_CROSS_USE_CACHED_PREV);
    // Prev extracted -> use prev.
    CHECK(win_scrub_resolve_crossed_past(true, 960.0, true, false, -1.0, -1.0, 980.0) == WIN_SCRUB_CROSS_USE_PREV);
    // No preceding frame <= target (stream starts after target) -> current is earliest valid frame.
    CHECK(win_scrub_resolve_crossed_past(false, -1.0, false, false, -1.0, -1.0, 100.0) == WIN_SCRUB_CROSS_USE_CURRENT);
  }

  // 16. In-progress raw window in-place adoption must reject gaps caused by skipped/failed frames.
  {
    std::vector<double> rt = {1000.0, 1080.0};
    std::vector<double> re = {1040.0, 1120.0};
    CHECK(win_scrub_find_raw_exact(rt, re, 1020.0) == 0);
    CHECK(win_scrub_find_raw_exact(rt, re, 1040.0) == -1);  // gap where 1040 failed extraction
    CHECK(win_scrub_find_raw_exact(rt, re, 1060.0) == -1);
    CHECK(win_scrub_find_raw_exact(rt, re, 1080.0) == 1);
  }

  // 17. Missing per-sample duration on VFR must not guess coverage with estimated frame duration.
  {
    // Frame at 1000 ms has missing duration (fdur=0) and no peek yet; next real frame will be 1020 ms.
    CHECK(win_scrub_sample_covers_exact(1000.0, 0.0, false, -1.0, 1000.0, false));
    CHECK(!win_scrub_sample_covers_exact(1000.0, 0.0, false, -1.0, 1030.0, false));  // must read ahead!
    CHECK(!win_scrub_sample_covers_exact(1000.0, 0.0, false, -1.0, 1010.0, false));  // must read ahead!
    // Once peek arrives at 1020 ms, [1000, 1020) is known exact and 1030 is excluded.
    CHECK(win_scrub_sample_covers_exact(1000.0, 0.0, true, 1020.0, 1010.0, false));
    CHECK(!win_scrub_sample_covers_exact(1000.0, 0.0, true, 1020.0, 1030.0, false));
    // Known EOS covers past last frame.
    CHECK(win_scrub_sample_covers_exact(1000.0, 0.0, false, -1.0, 1030.0, true));
  }
}

static void check_realtime_scrub(View *v, const std::vector<uint8_t> &bytes) {
  WinPlayer *p = v->player;
  // Place at half-resolution (32x18) for the 64x36 video to verify downscaled scrub cache & swap-chain resize.
  ui_placed(v, 32, 18);
  ui_visible(v, true);
  p->cache->start_probe();
  if (!await_player(v, bytes, "realtime scrub ready", [&] {
        return v->ready && v->drawn && !p->seeking && !p->has_pending_seek && !p->engine->IsSeeking();
      })) return;

  // Enter scrub mode and request initial target at 200 ms; wait for the scrub window cache to populate. The miss
  // waits for its window: the engine, which would read the same bytes at the same time, is not asked for it.
  LONG sid_miss = p->notify->seek_id;
  ui_control(v, 9, 1.0);
  ui_control(v, 3, 200.0);
  REQUIRE(!p->seeking && p->scrub_decoding && p->scrub_owed_ms == 200.0 && fabs(v->pos - 200.0) < 1.0);
  // While owed, the engine (still at its old time) neither moves the position back nor ends it nor draws: every
  // event that reads it waits for the scrub.
  int owed_presents = v->probe.successes;
  for (DWORD ev : {MF_MEDIA_ENGINE_EVENT_TIMEUPDATE, MF_MEDIA_ENGINE_EVENT_PROGRESS, MF_MEDIA_ENGINE_EVENT_ENDED}) {
    event_ui(v, ev);
    REQUIRE(fabs(v->pos - 200.0) < 1.0 && !v->ended && p->scrub_owed_ms == 200.0 && !p->scrub_served);
  }
  REQUIRE(v->probe.successes == owed_presents);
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
    int shown_before = v->probe.successes;
    ui_control(v, 3, ms);
    REQUIRE(p->scrub_served);
    REQUIRE(p->notify->seek_id == sid_before);
    REQUIRE(v->probe.successes > shown_before);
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
    int shown_before = v->probe.successes;
    ui_control(v, 3, ms);
    REQUIRE(p->scrub_served);
    REQUIRE(p->notify->seek_id == sid_before);
    REQUIRE(v->probe.successes > shown_before);
    REQUIRE(fabs(v->pos - ms) < 1.0);
  }
  REQUIRE(red_px(v, 30, 6) > 185);

  // Release scrubber: cache freed immediately, single landing seek hands back to IMFMediaEngine at native 64x36.
  ui_control(v, 9, 0.0);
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
  ui_placed(v, 64, 36);
  ui_control(v, 9, 1.0);
  ui_control(v, 3, 200.0);
  if (!await_player(v, bytes, "scrub native 1:1 window", [&] {
        return p->scrub_frames != nullptr && p->scrub_frames->width == 64 && p->scrub_served && !p->seeking &&
               !p->has_pending_seek && !p->engine->IsSeeking();
      })) return;
  int sr = 0, sg = 0, sb = 0;
  REQUIRE(rgb_at(v, 60, 12, sr, sg, sb));
  REQUIRE(sr > 185 && abs(sr - lr) < 40 && abs(sg - lg) < 40 && abs(sb - lb) < 40);
  ui_control(v, 3, 1500.0);
  REQUIRE(p->scrub_served && red_at(v, 60, 12) < 150);
  REQUIRE(fabs(p->seek_seconds - 0.2) < 0.01);
  p->scrub_frames.reset();
  ui_control(v, 3, 200.0);
  ui_control(v, 9, 0.0);
  if (!await_player(v, bytes, "miss return to prior seek_seconds", [&] {
        return !p->seeking && !p->has_pending_seek && !p->engine->IsSeeking() && !p->scrub_landing;
      })) return;
  REQUIRE(fabs(v->pos - 200.0) < 100.0);
  REQUIRE(red_at(v, 60, 12) > 185);

  // Regression: op 9 (0) + op 1 (play) colliding with Picture::Landed must not leave has_pending_seek stuck.
  // CI: the engine's own seek to 400 ms beside the window's decode never finished. The miss no longer asks it.
  LONG sid_before_play = p->notify->seek_id;
  ui_control(v, 9, 1.0);
  ui_control(v, 3, 400.0);
  if (!await_player(v, bytes, "scrub before landed play", [&] {
        return p->scrub_frames != nullptr && p->scrub_served && !p->seeking && !p->has_pending_seek &&
               !p->engine->IsSeeking();
      })) return;
  REQUIRE(p->notify->seek_id == sid_before_play);
  ui_control(v, 3, 600.0);
  REQUIRE(p->scrub_served);
  // Simulate an active Picture::Landed seek drive before op 9 (0) so op 9 leaves has_pending_seek=true
  // and op 1 (play) must clear Landed and dispatch the queued 600 ms seek rather than leaving it stuck.
  p->picture = WinPlayer::Picture::Landed;
  p->seeking = true;
  p->seek_drive = true;
  ui_control(v, 9, 0.0);
  REQUIRE(p->has_pending_seek && fabs(p->pending_seek_ms - 600.0) < 1.0);
  ui_control(v, 1, 0.0);
  REQUIRE(p->want_play && !p->has_pending_seek && !v->failed);
  if (!await_player(v, bytes, "resume after landed scrub", [&] {
        return !p->seeking && !p->has_pending_seek && v->pos >= 700.0;
      })) return;
  REQUIRE(!p->has_pending_seek && !v->failed);
  ui_control(v, 2, 0.0);
  REQUIRE(!p->want_play && !ticking());

  // Rapid close-cancel stress test (anti-UAF): start scrub decode and close immediately 5 times.
  for (int i = 0; i < 5; ++i) {
    View *sv = open_player(30 + i);
    ui_placed(sv, 64, 36);
    ui_visible(sv, true);
    sv->player->cache->start_probe();
    if (await_player(sv, bytes, "scrub cancel ready", [&] { return sv->ready != 0; })) {
      ui_control(sv, 9, 1.0);
      ui_control(sv, 3, 500.0);
      ui_control(sv, 3, 1500.0);
      ui_control(sv, 3, 900.0);
    }
    close_view(sv);
    for (int k = 0; k < 5; ++k) {
      pump_ui(NULL, NULL, 0, 0);
      Sleep(10);
    }
    CHECK(!ticking());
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

// The clip played out twice, its last picture on the screen: the last one is still there to draw again, and a seek
// back, a pause on it, a loop and a seek after the end go on from there.
static void check_last_picture(View *v, const std::vector<uint8_t> &bytes) {
  WinPlayer *p = v->player;
  DeliveryProbe &d = v->probe;
  const LONGLONG last = 19000000;
  auto at_last = [&] { return p->presented && p->presented_pts >= last - 10000 && !p->seeking; };
  auto scene_two = [&] { int red = red_at(v, 60, 12); return red >= 0 && red < 150; };
  ui_control(v, 3, 1500);
  p->cache->start_probe();
  ui_placed(v, 64, 36);
  ui_visible(v, true);
  if (!await_player(v, bytes, "last picture: start", [&] {
        return v->ready && !p->seeking && !p->has_pending_seek && p->presented;
      })) return;
  REQUIRE(fabs(p->timing.last_ms - 1900) < 0.001);
  for (int round = 0; round < 2; ++round) {
    ui_control(v, 1, 0);
    if (round) {
      if (!await_player(v, bytes, "last picture: replayed", [&] {
            return !v->ended && p->presented && p->presented_pts >= 0 && p->presented_pts < 10000000;
          })) return;
      REQUIRE(red_at(v, 60, 12) > 185);
      ui_control(v, 3, 1500);
    }
    ui_control(v, 4, 0.25);  // the last picture stays 400 ms: time to act on it before the end
    if (!await_player(v, bytes, "last picture: on the screen", at_last)) return;
    if (round) {  // back from it, not ended yet: asked again up to the last one
      REQUIRE(!v->ended);
      int before = d.ticks;
      ui_control(v, 3, 300);
      if (!await_player(v, bytes, "last picture: back from it", [&] {
            return !p->seeking && !p->has_pending_seek && p->presented && p->presented_pts >= 0 &&
                   p->presented_pts < 10000000;
          })) return;
      REQUIRE(d.ticks > before && !v->ended && red_at(v, 60, 12) > 185);
      ui_control(v, 4, 1);
      if (!await_player(v, bytes, "last picture: on the screen again", at_last)) return;
    }
    if (!round) {  // paused on it and played on: it still ends
      REQUIRE(!v->ended);
      ui_control(v, 2, 0);
      pump_ui(v, &bytes, (double)bytes.size(), 0);
      REQUIRE(!v->ended && !v->playing && at_last());
      ui_control(v, 1, 0);
    }
    ui_control(v, 4, 1);
    if (!await_player(v, bytes, "last picture: ended", [&] { return v->ended != 0; })) return;
    REQUIRE(at_last() && scene_two());
    int drawn = d.successes;
    win_player_render_frame(v, true);  // drawn again
    REQUIRE(d.successes == drawn + 1 && at_last() && scene_two());
    ui_visible(v, false);  // and as it is shown again at another size
    ui_placed(v, 128, 72);
    ui_visible(v, true);
    REQUIRE(d.successes == drawn + 2 && at_last() && scene_two());
    ui_lost(v);  // and by a new chain
    ui_restored(v);
    REQUIRE(d.successes == drawn + 3 && at_last() && scene_two());
  }
  // An app that loops plays it again as it ends, time after time.
  for (int loop = 0; loop < 2; ++loop) {
    int before = d.ticks;
    ui_control(v, 1, 0);
    if (!await_player(v, bytes, "last picture: looped", [&] {
          return !v->ended && p->presented && p->presented_pts >= 0 && p->presented_pts < 10000000;
        })) return;
    REQUIRE(d.ticks > before);
    ui_control(v, 3, 1500);
    if (!await_player(v, bytes, "last picture: loop over", [&] { return v->ended != 0; })) return;
    REQUIRE(at_last() && scene_two());
  }
  ui_control(v, 2, 0);
  ui_control(v, 3, 300);
  if (!await_player(v, bytes, "last picture: seek after the end", [&] {
        return !p->seeking && !p->has_pending_seek && p->presented && !v->ended;
      })) return;
  REQUIRE(fabs(p->presented_pts / 10000.0 - 300.0) < 100.0 && red_at(v, 60, 12) > 185);
}

enum class DeliveryCase { Continuous, Resume, Close, Stall, Hold };

static void check_delivery(View *v, const std::vector<uint8_t> &bytes, DeliveryCase test) {
  WinPlayer *p = v->player;
  DeliveryProbe &d = v->probe;
  d.hold = test == DeliveryCase::Hold;
  bool stall = test == DeliveryCase::Stall || d.hold;
  if (test == DeliveryCase::Resume || stall) ui_control(v, 3, d.hold ? 600 : 200);
  p->cache->start_probe();
  if (!await_player(v, bytes, "delivery preroll", [&] {
        return v->ready && !p->seeking && !p->has_pending_seek && p->frame_current;
      })) return;
  if (stall) {
    ui_control(v, 20, 0);
    if (!await_player(v, bytes, "stall frame table", [&] { return window_of(v)->frames_said; })) return;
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
  ui_placed(v, 64, 36);
  d.watch = true;
  d.failures = 1;
  int ticks = d.ticks;
  bool held = p->holding_seek_frame();
  ui_visible(v, true);
  REQUIRE(d.attempts == 2 && d.ticks == ticks + !held && d.successes == 1 && d.first);
  REQUIRE(win_player_can_copy_frame(v) && red_at(v, 60, 12) > 185 && !ticking());
  if (test == DeliveryCase::Resume) {
    int before = d.ticks, attempts = d.attempts;
    ui_visible(v, false);
    v->vw = v->vh = 0;
    ui_visible(v, true);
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
        WinPlayerThread *t = step_of(v);
        AcquireSRWLockExclusive(&t->lock);
        for (const auto &call : t->calls) {
          if (call.fn != win_player_retry_ui) continue;
          auto *retry = (WinVideoRetry *)call.arg;
          if (retry->vid == v->vid && retry->gen == original) ++queued;
        }
        ReleaseSRWLockExclusive(&t->lock);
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
      ui_control(v, 1, 0);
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
    ui_control(v, 1, 0);
    if (!await_player(v, bytes, "visible scene change", [&] { return d.second && v->pos >= 1000; })) return;
    ui_control(v, 2, 0);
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
  ui_control(v, 4, 0.5);
  ui_control(v, 10, 0.25);
  int gen = p->gen;
  WinMediaCache *cache = p->cache;
  p->use_dxgi = v->reject_transfer = true;
  win_player_render_frame(v, true);
  REQUIRE(p->recovering && !win_player_can_copy_frame(v) && p->gen == gen && !ticking());
  if (test == DeliveryCase::Close) return;
  ui_control(v, 3, 200);
  REQUIRE(p->has_pending_seek && p->pending_seek_ms == 200);
  vlog("software recovery wait start now_ms=%llu", (unsigned long long)GetTickCount64());
  if (!await_player(v, bytes, "software recovery", [&] {
        return p->gen != gen && !p->seeking && !p->has_pending_seek && p->presented;
      })) return;
  REQUIRE(!p->recovering && !p->use_dxgi && p->software_only && p->cache == cache && window_of(v)->tells == 1);
  REQUIRE(!p->want_play && !v->playing && !ticking() && p->engine->IsPaused());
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
  REQUIRE(d.attempts == attempts + 2 && d.ticks == ticks && !ticking());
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
    // Deliver bytes: worker unblocks and posts WinMediaCache::io_check_ui_cb to the player.
    ui_answer(&t.v, rid, bframes_mp4.data(), 16, 100, 0);
    CHECK(WaitForSingleObject(thread, 5000) == WAIT_OBJECT_0);
    CHECK(r.hr == S_OK && r.got == 16);
    bool saw_io_check = false;
    WinPlayerThread *thread_of = step_of(&t.v);
    AcquireSRWLockExclusive(&thread_of->lock);
    for (const auto &call : thread_of->calls) {
      if (call.fn == WinMediaCache::io_check_ui_cb && call.arg == t.cache) saw_io_check = true;
    }
    ReleaseSRWLockExclusive(&thread_of->lock);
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
    for (int rid = ui_next(v, req_out); rid != 0; rid = ui_next(v, req_out)) {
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
      ui_answer(v, r.rid, n ? bytes.data() + r.off : NULL, (int32_t)n, (double)bytes.size(), more);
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
  //        after view 40 closes so the !ticking() invariant stays isolated.
  {
    View *v = open_view(40);

    View *v41 = open_view(41);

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
        ui_control(v41, 1, 0.0);
        stage41 = 1;
      } else if (stage41 == 1 && v41->drawn) {
        ui_control(v41, 2, 0.0);
        pump_gated(v41, streaming_mp4, open41, gate_lo, gate_hi, gate41_open, 32768, req41_logged);
        CHECK(v41->ready == 1 && v41->drawn == 1 && !v41->playing && !v41->failed && red_at(v41, 60, 12) > 185);
        ui_control(v41, 3, 3500.0);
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

    ui_control(v, 1, 0.0);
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

    close_view(v);

    // Ensure view 41 has reached paused stage 2 (seeking to unbuffered 3.5 s).
    // View 41 is ticked while it is seeking; !ticking() is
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
    CHECK(!ticking());

    close_view(v41);
    pump_ui(NULL, NULL, 0, 0);
    CHECK(!ticking());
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
        ui_answer(&t.v, rid, zeros.data(), (int32_t)n, (double)(10 * big), 0);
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
    ui_answer(&t.v, rid, zeros.data(), (int32_t)zeros.size(), (double)(10 * MB), 0);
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
    // Late and recent waits, all over, on a fast link: the demuxer read 2.5 s ahead to the last byte there is. The late
    // picture is on its way, and a stop would hold it back until much more came. No stop.
    EnterCriticalSection(&t.cache->mu);
    s->pos = 5 * MB / 2;
    LeaveCriticalSection(&t.cache->mu);
    set_cached(t.cache, 0, 5 * MB / 2);
    win_player_io_buffering_on(&v, &engine);
    CHECK(!p.io_paused && p.io_pause_count == 1);
    // The same with a read waiting now (nothing comes out of the demuxer): stop.
    {
      ComPtr<CountingCallback> cb;
      cb.Attach(new CountingCallback);
      cb->stream = s;
      BYTE bytes[64];
      CHECK(s->BeginRead(bytes, 64, cb.Get(), NULL) == S_OK);
      win_player_io_buffering_on(&v, &engine);
      CHECK(p.io_paused && p.io_pause_count == 2);
      s->Seek(msoBegin, (LONGLONG)(3 * MB / 2), MFBYTESTREAM_SEEK_FLAG_CANCEL_PENDING_IO, NULL);
    }
    p.io_paused = false;
    // The same with less than 2 s after the clock and none waiting: the download is too slow, stop.
    EnterCriticalSection(&t.cache->mu);
    s->pos = 3 * MB / 2;
    s->last_io_blocked_ms = GetTickCount64() - 100;
    LeaveCriticalSection(&t.cache->mu);
    set_cached(t.cache, 0, 3 * MB / 2);
    win_player_io_buffering_on(&v, &engine);
    CHECK(p.io_paused && p.io_pause_count == 3);
    p.io_paused = false;
    // The last frame shown, long after its time: nothing is missing.
    set_cached(t.cache, 0, 600 * 1024);
    p.presented_pts = 99000000;  // 9900 ms, the last frame
    p.last_present_ms = GetTickCount64() - 1000;
    engine.now_s = 9.99;
    win_player_io_buffering_on(&v, &engine);
    CHECK(!p.io_paused && p.io_pause_count == 3);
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
      ui_answer(&t.v, rid, zeros.data(), (int32_t)n, (double)total, 0);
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
    View *win = window_of(&t.v);
    int before = win->stood_calls;
    ULONGLONG t0 = GetTickCount64();
    for (int i = 0; i < 256; ++i) ui_answer(&t.v, rid, piece.data(), 4096, (double)(20 * SC), 1, false);
    ULONGLONG spent = GetTickCount64() - t0;
    int told = win->stood_calls - before;
    vlog("4 KB answers: 256 pieces in %llu ms told the view %d times", (unsigned long long)spent, told);
    CHECK(told >= 1 && (told <= 8 || spent >= 50));
    CHECK(win->given == 256.0 * 4096.0);
    ui_answer(&t.v, rid, NULL, 0, (double)(20 * SC), 0, false);  // the end of a read is always told
    CHECK(win->stood_calls == before + told + 1);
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
    for (int rid = ui_next(v, req); rid != 0; rid = ui_next(v, req)) {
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
      View *win = window_of(v);
      int told = win->stood_calls;
      ui_answer(v, rid, data, (int32_t)n, (double)bytes.size(), more, false);  // (the player hears of it at the next pump)
      answer_stood += win->stood_calls - told;
      ++pieces;
      // Answers can cancel reads or ask for more: pick those up before spending more bandwidth.
      for (int id = ui_next(v, req); id != 0; id = ui_next(v, req)) {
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
         p->io_start_waits, p->io_pause_count, p->io_resume_count, runs ? min_run : -1, window_of(v)->stood_calls, answer_stood, pieces,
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
    View *v = f.v = open_player(50 + i);
    ui_placed(v, 64, 36);
    ui_visible(v, true);
    ui_control(v, 1, 0.0);  // play as soon as it is ready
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
    close_view(f.v);
  }
  pump_ui(NULL, NULL, 0, 0);
  CHECK(!ticking());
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

static bool ends_over(int left = 0) {
  ULONGLONG t0 = GetTickCount64();
  while ((win_player_threads || win_player_ends > left || win_scrub_workers.load() > 0) &&
         GetTickCount64() - t0 < 20000) {
    pump_ui(NULL, NULL, 0, 0);
    Sleep(2);
  }
  return !win_player_threads && win_player_ends == left && win_scrub_workers.load() == 0;
}

static void process_cost(int *threads, DWORD *handles) {
  *threads = 0;
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  THREADENTRY32 e = {sizeof e};
  for (BOOL more = Thread32First(snap, &e); more; more = Thread32Next(snap, &e))
    *threads += e.th32OwnerProcessID == GetCurrentProcessId();
  CloseHandle(snap);
  GetProcessHandleCount(GetCurrentProcess(), handles);
}

// A closed player's engine that never gets to shut down holds nothing up: not the close, nor another player's pictures
// drawn and presented, a lost device, or a player whose own engine is made again.
static void check_close_held(const std::vector<uint8_t> &bytes) {
  CHECK(ends_over());
  View *other = open_view(70), *v = open_view(71);
  auto shown = [](View *w) { return w->ready && w->player->presented && w->drawn; };
  bool ok = await_player(v, bytes, "close held: shown", [&] { return shown(v); }) &&
            await_player(other, bytes, "close held: the other shown", [&] { return shown(other); });
  g_hold_ends = CreateEventW(NULL, TRUE, FALSE, NULL);
  close_view(v);
  CHECK(win_player_ends == 1);
  if (ok) {
    int drawn = other->probe.successes;
    ui_control(other, 1, 0);
    await_player(other, bytes, "close held: the other plays on", [&] { return other->probe.successes >= drawn + 5; });
    ui_lost(other);
    ui_restored(other);
    CHECK(shown(other));
    int gen = other->player->gen;
    win_player_start_engine(other);  // made again: its old engine is held too
    CHECK(win_player_ends == 2 && other->player->gen != gen && !other->ready);
    await_player(other, bytes, "close held: made again", [&] { return shown(other) && !other->player->seeking; });
    v = open_view(71);  // the same view id: nothing of the closed one comes to it
    await_player(v, bytes, "close held: opened again", [&] { return shown(v); });
    CHECK(!v->ended && v->pos < 100);
    close_view(v);
  }
  close_view(other);
  CHECK(win_player_ends == (ok ? 4 : 2));
  SetEvent(g_hold_ends);
  CHECK(ends_over());
  CloseHandle(g_hold_ends);
  g_hold_ends = NULL;
}

static uint8_t store_byte(uint64_t off) { return (uint8_t)(off * 31 + (off >> 16)); }

static bool store_put(WinMediaCache *c, uint64_t from, uint64_t to) {
  std::vector<uint8_t> bytes((size_t)(to - from));
  for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = store_byte(from + i);
  EnterCriticalSection(&c->mu);
  bool ok = c->write_store_locked(from, bytes.data(), bytes.size());
  c->add_range_locked(from, to);
  LeaveCriticalSection(&c->mu);
  return ok;
}

static bool store_same(const std::vector<uint8_t> &bytes, uint64_t from) {
  for (size_t i = 0; i < bytes.size(); ++i)
    if (bytes[i] != store_byte(from + i)) return false;
  return true;
}

template <class Done>
static bool store_wait(WinMediaCache *c, Done done) {
  ULONGLONG t0 = GetTickCount64();
  for (;;) {
    EnterCriticalSection(&c->mu);
    bool ok = done();
    LeaveCriticalSection(&c->mu);
    if (ok || GetTickCount64() - t0 > 20000) return ok;
    pump_ui(NULL, NULL, 0, 0);
    Sleep(2);
  }
}

static int temp_files() {
  wchar_t dir[MAX_PATH + 1];
  WIN32_FIND_DATAW found;
  GetTempPathW(MAX_PATH, dir);
  HANDLE h = FindFirstFileW((std::wstring(dir) + L"mbv*").c_str(), &found);
  if (h == INVALID_HANDLE_VALUE) return 0;
  int n = 0;
  do ++n;
  while (FindNextFileW(h, &found));
  FindClose(h);
  return n;
}

// A clip whose edit list is gone: its first frame is not at 0, in the file's times and in Media Foundation's alike. Its
// paused seeks are judged like any other's, and as quick.
static void check_seek_offset(std::vector<uint8_t> bytes) {
  int lists = 0;
  for (size_t i = 0; i + 4 <= bytes.size(); ++i)
    if (!memcmp(bytes.data() + i, "edts", 4)) memcpy(bytes.data() + i, "free", 4), ++lists;
  View *v = open_view(75);
  WinPlayer *p = v->player;
  await_player(v, bytes, "seek offset: shown", [&] { return v->ready && p->presented && v->drawn; });
  int gen = p->gen;
  ULONGLONG longest = 0;
  for (double ms : {1000.0, 400.0, 1600.0}) {
    ULONGLONG t0 = GetTickCount64();
    ui_control(v, 3, ms);
    await_player(v, bytes, "seek offset: a picture", [&] { return p->presented && !p->seeking && !p->has_pending_seek; });
    longest = (std::max)(longest, GetTickCount64() - t0);
    vlog("seek offset: asked %.0f ms, got %.1f, retries %d", ms, p->presented_pts / 10000.0, p->seek_retries);
  }
  vlog("seek offset: %d edit lists gone, the file's first frame at %.1f ms, the engine's lowest %.1f, off %d, %llu ms at most",
       lists, p->timing.first_ms, p->lowest_pts / 10000.0, (int)p->seek_early_off, longest);
  CHECK(lists > 0 && p->timing.first_ms > 50 && p->gen == gen && !p->seek_early_off && longest < 1500);
  close_view(v);
}

// The app's bytes while the disk hangs: they are read from memory, no more than a bounded amount is asked for, a
// player plays, a close lets go of everything. Once it works again what was refused is asked for, and what memory no
// longer has comes from the file, on another thread. With no room on the disk they stay in memory, up to a limit.
static void check_store(const std::vector<uint8_t> &clip) {
  const uint64_t MB = 1024 * 1024;
  typedef WinMediaCache C;
  int files = temp_files();
  g_hold_disk = CreateEventW(NULL, TRUE, FALSE, NULL);
  View *v = open_view(76);
  await_player(v, clip, "store: shown with the disk hanging", [&] { return v->ready && v->player->presented && v->drawn; });
  // The chunks and the frame times, read by a worker for a player the app did not ask for frames().
  v->player->timing = {};
  win_player_read_timing(v);
  await_player(v, clip, "store: timing read by a worker", [&] { return !v->player->timing.chunks.empty(); });
  CHECK(!window_of(v)->frames_said && !v->player->frames_running && window_of(v)->frames.empty());
  close_view(v);

  C *c = new C(103);
  c->total = 64 * MB;
  ULONGLONG t0 = GetTickCount64();
  CHECK(store_put(c, 0, 20 * MB + 5000) && store_put(c, 20 * MB + 5000, C::kMaxUnwritten));  // meets within a page
  std::vector<uint8_t> got(3 * MB);
  CHECK(c->read_cached_only(19 * MB + 7, got.data(), got.size()) && store_same(got, 19 * MB + 7));
  ULONGLONG took = GetTickCount64() - t0;
  WinByteStream *stream = new WinByteStream(c, L"video/mp4", L"");
  auto begin = [&](CountingCallback *cb, uint64_t off, std::vector<uint8_t> &to) {
    cb->stream = stream;
    CHECK(SUCCEEDED(stream->SetCurrentPosition(off)));
    CHECK(SUCCEEDED(stream->BeginRead(to.data(), (ULONG)to.size(), cb, NULL)));
  };
  CountingCallback *late = new CountingCallback, *old = new CountingCallback;
  std::vector<uint8_t> late_bytes(1000), old_bytes(200000);
  begin(late, 40 * MB, late_bytes);
  EnterCriticalSection(&c->mu);
  CHECK(c->active_reads.empty() && c->short_of_room && c->pending_async.size() == 1 && c->storing);
  LeaveCriticalSection(&c->mu);
  SetEvent(g_hold_disk);
  CHECK(store_wait(c, [&] { return !c->active_reads.empty(); }));  // asked for, now that there is room
  CHECK(store_wait(c, [&] { return !c->storing; }));
  EnterCriticalSection(&c->mu);
  CHECK(!c->no_file && !c->short_of_room && c->pages.size() * C::kPageBytes <= C::kKeepWritten);
  CHECK(c->on_disk.size() == 1 && c->on_disk[0].first == 0 && c->on_disk[0].second == C::kMaxUnwritten);
  LeaveCriticalSection(&c->mu);
  CHECK(!c->read_cached_only(MB, got.data(), got.size()) && c->ui_missed);  // the UI thread does not read the file
  int reads = g_disk_reads;
  begin(old, 9 * MB - 100, old_bytes);  // not of what was just read, which memory keeps
  CHECK(WaitForSingleObject(old->done, 15000) == WAIT_OBJECT_0);
  CHECK(old->hr == S_OK && old->got == old_bytes.size() && store_same(old_bytes, 9 * MB - 100));
  CHECK(g_disk_reads > reads);
  struct Sync {
    C *c;
    std::vector<uint8_t> *to;
    HRESULT hr;
    ULONG got;
    static DWORD WINAPI run(LPVOID arg) {
      Sync *s = (Sync *)arg;
      s->hr = s->c->read_sync(27 * 1024 * 1024, s->to->data(), (ULONG)s->to->size(), &s->got, true);  // from the file into memory's
      return 0;
    }
  } sync = {c, &got, E_FAIL, 0};
  HANDLE thread = CreateThread(NULL, 0, Sync::run, &sync, 0, NULL);
  CHECK(WaitForSingleObject(thread, 15000) == WAIT_OBJECT_0);
  CloseHandle(thread);
  CHECK(sync.hr == S_OK && sync.got == got.size() && store_same(got, 27 * MB));
  // Longer than what memory keeps, so partly from the file: answered with the others, never under mu.
  CountingCallback *both = new CountingCallback;
  std::vector<uint8_t> both_bytes(C::kKeepWritten + MB);
  uint64_t both_at = C::kMaxUnwritten + 1000 - both_bytes.size();
  begin(both, both_at, both_bytes);
  CHECK(store_put(c, C::kMaxUnwritten, C::kMaxUnwritten + 1000) && store_put(c, 40 * MB, 40 * MB + 1000));
  std::vector<C::ReadyRead> ready;
  EnterCriticalSection(&c->mu);
  c->collect_ready_async_locked(ready);
  LeaveCriticalSection(&c->mu);
  CHECK(ready.size() == 2 && WaitForSingleObject(both->done, 0) == WAIT_TIMEOUT);
  CHECK(std::count_if(ready.begin(), ready.end(), [](const C::ReadyRead &r) { return !r.rest.parts.empty(); }) == 1);
  c->invoke_ready(ready);
  CHECK(WaitForSingleObject(both->done, 15000) == WAIT_OBJECT_0);
  CHECK(both->hr == S_OK && both->got == both_bytes.size() && store_same(both_bytes, both_at));
  CHECK(WaitForSingleObject(late->done, 15000) == WAIT_OBJECT_0);
  CHECK(late->hr == S_OK && late->got == 1000 && store_same(late_bytes, 40 * MB));

  // Closed with bytes not written: they are let go of at once, and the file with the write that hangs.
  ResetEvent(g_hold_disk);
  CHECK(store_put(c, 41 * MB, 43 * MB));
  c->close();
  CHECK(c->pages.empty() && !c->file);
  for (CountingCallback *cb : {late, old, both}) {
    cb->stream.Reset();
    cb->Release();
  }
  stream->Close();
  stream->Release();
  c->release();
  SetEvent(g_hold_disk);

  // A full disk.
  g_fail_disk = true;
  c = new C(104);
  c->total = 512 * MB;
  CHECK(store_put(c, 0, MB));
  CHECK(store_wait(c, [&] { return c->no_file && !c->storing; }));
  CHECK(c->read_cached_only(0, got.data(), MB) && got[12345] == store_byte(12345));
  bool ok = true;
  for (uint64_t at = MB; ok && at < 300 * MB; at += MB) {
    ok = store_put(c, at, at + MB);
    CHECK(ok == (at + MB <= C::kMaxNoFile));
  }
  CHECK(!ok);
  c->close();
  c->release();
  g_fail_disk = false;
  t0 = GetTickCount64();
  int left = temp_files();
  while (left > files && GetTickCount64() - t0 < 10000) {
    pump_ui(NULL, NULL, 0, 0);
    Sleep(10);
    left = temp_files();
  }
  vlog("store: 32 MB taken and 3 MB read back in %llu ms with the disk hanging; %d temporary files, %d before", took, left,
       files);
  CHECK(left <= files && took < 1000);
  CloseHandle(g_hold_disk);
  g_hold_disk = NULL;
}

// An engine that is never made holds nothing up, and one that comes late comes to its own player only: closed, made
// again or opened again with another clip under the same view id before that. What was asked of a player and what its
// engine said before it came are not lost.
static void check_open_held(const std::vector<uint8_t> &bytes, const std::vector<uint8_t> &clip) {
  CHECK(ends_over());
  auto shown = [](View *w) { return w->ready && w->player->presented && w->drawn; };
  View *other = open_view(76);
  bool ok = await_player(other, bytes, "open held: the other shown", [&] { return shown(other); });
  g_hold_opens = CreateEventW(NULL, TRUE, FALSE, NULL);
  int opens = g_opens;
  ULONGLONG longest = 0;
  auto start = [&](View *v, const std::vector<uint8_t> &from) {
    ULONGLONG t0 = GetTickCount64();
    pump_ui(v, &from, (double)from.size(), 0);
    longest = (std::max)(longest, GetTickCount64() - t0);
    CHECK(v->player->opening && !v->player->engine && !v->ready);
  };
  auto asked = [&](int n) {
    ULONGLONG t0 = GetTickCount64();
    while (g_opens - opens < n && GetTickCount64() - t0 < 15000) Sleep(1);
    return g_opens - opens == n;
  };
  View *closed = open_view(77);
  start(closed, bytes);
  CHECK(asked(1));
  close_view(closed);
  View *v = open_view(77);  // another clip under its id
  start(v, clip);
  CHECK(asked(2));
  int gen = v->player->gen;
  win_player_start_engine(v);  // made again before it was made
  CHECK(v->player->gen != gen && v->player->opening && win_player_ends == 2);
  CHECK(asked(3));
  View *gone = open_view(79), *late = open_view(80);  // no more than three are at it: these wait
  start(gone, bytes);
  start(late, bytes);
  close_view(gone);  // before its turn: its engine is never made
  AcquireSRWLockExclusive(&win_player_opening.lock);
  CHECK(win_player_opening.threads == 3 && win_player_opening.work.size() == 2 && win_player_ends == 3);
  ReleaseSRWLockExclusive(&win_player_opening.lock);
  ui_control(v, 10, 0.25);
  ui_control(v, 4, 0.5);
  ui_control(v, 3, 500);
  if (ok) {
    int drawn = other->probe.successes;
    ui_control(other, 1, 0);
    await_player(other, bytes, "open held: the other plays on", [&] { return other->probe.successes >= drawn + 5; });
    ui_lost(other);
    ui_restored(other);
    CHECK(shown(other));
  }
  ui_lost(v);
  ui_restored(v);
  CHECK(!v->ready && !v->failed && v->pos == 500);
  gen = v->player->gen;
  SetEvent(g_hold_opens);
  await_player(v, clip, "open held: shown", [&] { return shown(v) && !v->player->seeking; });
  int rebuilt = v->player->gen != gen;  // MF can lose its paused seek; the player then makes the engine again, once
  await_player(late, bytes, "open held: the one that waited", [&] { return shown(late); });
  close_view(late);
  CHECK(ends_over());
  CHECK(v->vh == 48 && v->dur < 1500 && window_of(v)->tells == 1);  // the second clip, told once
  if (v->player->engine) {
    CHECK(v->player->engine->GetVolume() == 0.25 && v->player->engine->GetPlaybackRate() == 0.5);
    CHECK(fabs(v->player->engine->GetCurrentTime() - 0.5) < 0.1);
  }
  close_view(v);

  // Made, but its engine made again, or the player closed, before its thread took it.
  v = open_view(78);
  start(v, bytes);
  auto made = [&] {
    std::shared_ptr<WinEngineOpen> open = v->player->opening;
    ULONGLONG t0 = GetTickCount64();
    while (open && open->state == WinEngineOpen::Opening && GetTickCount64() - t0 < 15000) Sleep(1);
    CHECK(open && open->state == WinEngineOpen::Opened && open->engine);
    return open;
  };
  std::shared_ptr<WinEngineOpen> open = made();
  win_player_start_engine(v);
  CHECK(v->player->opening && v->player->opening != open);
  await_player(v, bytes, "open held: made again", [&] { return shown(v); });
  CHECK(ends_over() && !(open && open->engine));
  win_player_start_engine(v);
  open = made();
  close_view(v);
  CHECK(ends_over() && !(open && open->engine));

  // Made for a GPU that is gone before its thread took it: the new device cannot decode, and the player goes on in
  // software before it asks that engine for a frame.
  v = open_view(81);
  start(v, bytes);
  open = made();
  win_player_get_dxgi_manager();
  CHECK(win_player_dxgi().state < 0);
  if (open) open->use_dxgi = true;
  gen = v->player->gen;
  ui_lost(v);
  ui_restored(v);
  CHECK(v->player->opening == open && !v->player->recovering);
  await_player(v, bytes, "open held: not in software yet", [&] { return v->player->software_only; });
  CHECK(!v->probe.ticks);  // (the other engine may be asked for in the same pass)
  await_player(v, bytes, "open held: shown in software", [&] { return shown(v); });
  CHECK(v->player->gen != gen && !v->player->use_dxgi && !v->failed && window_of(v)->tells == 1);
  close_view(v);
  close_view(other);
  CHECK(ends_over());
  vlog("open held: %d engines asked for, %d of them for a lost seek, the UI thread at most %llu ms to ask",
       g_opens - opens, rebuilt, longest);
  CHECK(g_opens - opens == 9 + rebuilt && !g_opens_ui && longest < 500);
  CloseHandle(g_hold_opens);
  g_hold_opens = NULL;
}

// Twenty players opened and closed one right after another, at every stage of opening, leave no thread and no handle.
// Media Foundation keeps threads of its own a while: the first twenty make them, and what comes after
// counts.
static void check_close_quickly(const std::vector<uint8_t> &bytes) {
  int threads = 0, now_threads = 0;
  DWORD handles = 0, now_handles = 0;
  for (int batch = 0; batch < 3; ++batch) {
    for (int i = 0; i < 20; ++i) {
      View *v = open_view(72);
      if (i % 4 == 1) pump_ui(v, &bytes, (double)bytes.size(), 0);  // its engine being made
      if (i % 4 >= 2) {
        await_player(v, bytes, "close quickly: ready", [&] { return v->ready != 0; });
        if (i % 4 == 3) ui_control(v, 1, 0);
      }
      close_view(v);
    }
    CHECK(ends_over());
    if (!batch) {
      process_cost(&threads, &handles);
      continue;
    }
    ULONGLONG t0 = GetTickCount64();
    do {
      pump_ui(NULL, NULL, 0, 0);
      Sleep(20);
      process_cost(&now_threads, &now_handles);
    } while ((now_threads >= threads + 10 || now_handles >= handles + 20) && GetTickCount64() - t0 < 10000);
    vlog("close quickly: batch %d, threads %d -> %d, handles %lu -> %lu", batch, threads, now_threads, handles,
         now_handles);
    CHECK(now_threads < threads + 10 && now_handles < handles + 20);
  }
}

// Clips with sound closed one after another as they open, all but the first asked to play: with no sound output each
// Shutdown waits seconds, and here none gets to it before all are closed. No close waits, nor mutes an engine that was
// never ready (it could wait for the opening), and no more than three threads are at it.
static void check_close_opening(const std::vector<uint8_t> &bytes) {
  CHECK(ends_over());
  g_hold_ends = CreateEventW(NULL, TRUE, FALSE, NULL);
  ULONGLONG longest = 0;
  int most = 0, loud = g_ended_loud, left_loud = 0;
  for (int i = 0; i < 5; ++i) {
    View *v = open_view(73);
    if (i) ui_control(v, 1, 0);
    ULONGLONG opened = GetTickCount64();
    while (GetTickCount64() - opened < (v->player->engine ? 300 : 15000)) {
      pump_ui(v, &bytes, (double)bytes.size(), 0);
      Sleep(5);
    }
    if (!v->ready) left_loud += SUCCEEDED(v->player->engine->SetMuted(FALSE));  // with no sound output it starts muted
    ULONGLONG closing = GetTickCount64();
    close_view(v);
    longest = (std::max)(longest, GetTickCount64() - closing);
    AcquireSRWLockExclusive(&win_player_ending.lock);
    most = (std::max)(most, win_player_ending.threads);
    ReleaseSRWLockExclusive(&win_player_ending.lock);
  }
  CHECK(win_player_ends == 5 && most == 3);
  ULONGLONG t0 = GetTickCount64();
  SetEvent(g_hold_ends);
  CHECK(ends_over());
  vlog("close opening: the close %llu ms at most, on %d threads, all shut down after %llu ms; %d of %d not ready were muted",
       longest, most, GetTickCount64() - t0, left_loud - (g_ended_loud - loud), left_loud);
  CHECK(longest < 500);
  CHECK(g_ended_loud - loud == left_loud);
  CloseHandle(g_hold_ends);
  g_hold_ends = NULL;
}

// A clip with sound closed, its engine made again, and closed right after a pause, as it plays: the old engine is muted
// before anyone shuts it down.
static void check_close_playing(const std::vector<uint8_t> &bytes) {
  ULONGLONG longest_close = 0, longest_end = 0;
  for (int i = 0; i < 3; ++i) {
    View *v = open_view(75);
    bool ready = await_player(v, bytes, "close playing: ready", [&] { return v->ready != 0; });
    if (ready) {
      ui_control(v, 1, 0);
      await_player(v, bytes, "close playing: playing", [&] { return v->player->presented_pts >= 3000000; });
      CHECK(SUCCEEDED(v->player->engine->SetMuted(FALSE)));  // with no sound output it is muted from the start
    }
    if (i == 2) ui_control(v, 2, 0);
    int loud = g_ended_loud;
    ULONGLONG t0 = GetTickCount64();
    if (i == 1) win_player_end_engine(v, v->player);
    else close_view(v);
    ULONGLONG closed = GetTickCount64() - t0;
    CHECK(ends_over());
    ULONGLONG over = GetTickCount64() - t0;
    if (g_ended_loud != loud) vlog("close playing: case %d handed over a loud engine", i);
    CHECK(g_ended_loud == loud);
    if (i == 1) close_view(v);
    longest_close = (std::max)(longest_close, closed);
    longest_end = (std::max)(longest_end, over);
  }
  vlog("close playing: with sound, the close %llu ms at most, its engine shut down after %llu ms at most",
       longest_close, longest_end);
  CHECK(longest_close < 500);
}

// ---- players on a thread of their own

// Runs `fn` on the player's thread and waits for it.
static bool on_player(View *v, std::function<void(View *)> fn) {
  std::shared_ptr<void> done(CreateEventW(NULL, TRUE, FALSE, NULL), CloseHandle);
  bool sent = v->player->link->send([fn, done](View *own) {
    fn(own);
    SetEvent(done.get());
  });
  bool ran = sent && WaitForSingleObject(done.get(), 10000) == WAIT_OBJECT_0;
  if (!ran) {
    vlog("view %d: its player's thread did not answer", v->vid);
    ExitProcess(1);  // `fn` has this stack
  }
  return ran;
}

// A player's picture as the window shows it: a real window, its composition read back.
struct PlayerWindow {
  static const int kW = 240, kH = 160;
  HWND hwnd = NULL;
  ComPtr<IDCompositionTarget> target;
  ComPtr<IDCompositionVisual> root;

  bool make() {
    WNDCLASSW wc = {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"win_player_test";
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RegisterClassW(&wc);
    hwnd = CreateWindowExW(WS_EX_NOACTIVATE, wc.lpszClassName, L"", WS_POPUP, 0, 0, kW, kH, NULL, NULL,
                           wc.hInstance, NULL);
    if (!hwnd) return false;
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    return SUCCEEDED(g_dc->CreateTargetForHwnd(hwnd, TRUE, &target)) && SUCCEEDED(g_dc->CreateVisual(&root)) &&
           SUCCEEDED(target->SetRoot(root.Get()));
  }
  ~PlayerWindow() {
    target.Reset();
    if (hwnd) DestroyWindow(hwnd);
  }

  // As a view is placed: its box at (x, y), cut to a rounded rect, its content moved by what is scrolled under it.
  void place(View *v, double x, double y, double w, double h, double radius, double scrolled) {
    ComPtr<IDCompositionRectangleClip> clip;
    CHECK(SUCCEEDED(g_dc->CreateRectangleClip(&clip)));
    clip->SetLeft(0.0f);
    clip->SetTop(0.0f);
    clip->SetRight((float)w);
    clip->SetBottom((float)(h - scrolled));
    clip->SetTopLeftRadiusX((float)radius);
    clip->SetTopLeftRadiusY((float)radius);
    clip->SetTopRightRadiusX((float)radius);
    clip->SetTopRightRadiusY((float)radius);
    clip->SetBottomLeftRadiusX((float)radius);
    clip->SetBottomLeftRadiusY((float)radius);
    clip->SetBottomRightRadiusX((float)radius);
    clip->SetBottomRightRadiusY((float)radius);
    v->box->SetOffsetX((float)x);
    v->box->SetOffsetY((float)y);
    v->box->SetClip(clip.Get());
    v->content->SetOffsetY((float)-scrolled);
    win_player_placed(v, w, h);
    g_dc->Commit();
  }

  std::vector<uint8_t> shot() {
    g_dc->Commit();
    g_dc->WaitForCommitCompletion();
    for (int i = 0; i < 2; ++i) DwmFlush();
    std::vector<uint8_t> px(kW * kH * 4);
    HDC screen = GetDC(NULL), dc = CreateCompatibleDC(screen);
    BITMAPINFO bi = {};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), kW, -kH, 1, 32, BI_RGB};
    void *bits = NULL;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    HGDIOBJ was = SelectObject(dc, bmp);
    CHECK(PrintWindow(hwnd, dc, 2 /* PW_RENDERFULLCONTENT */));
    GdiFlush();
    memcpy(px.data(), bits, px.size());
    SelectObject(dc, was);
    DeleteObject(bmp);
    DeleteDC(dc);
    ReleaseDC(NULL, screen);
    return px;
  }
};

// A player's picture as the window's own device shows it: put there by the test, on the UI thread, with no player.
struct PlainPicture {
  View v;
  ComPtr<IDCompositionVisual> pic;

  bool show(IWICBitmap *bitmap, double place_w, double place_h) {
    UINT w = 0, h = 0;
    if (!bitmap || FAILED(bitmap->GetSize(&w, &h)) || !w || !h) return false;
    std::vector<uint8_t> px((size_t)w * h * 4);
    ComPtr<IDXGIDevice> xdev;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    ComPtr<IDXGISwapChain1> chain;
    ComPtr<ID3D11Texture2D> back;
    DXGI_SWAP_CHAIN_DESC1 sd = {};
    sd.Width = w;
    sd.Height = h;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    if (FAILED(bitmap->CopyPixels(NULL, w * 4, (UINT)px.size(), px.data())) || FAILED(g_dev.As(&xdev)) ||
        FAILED(xdev->GetAdapter(&adapter)) || FAILED(adapter->GetParent(IID_PPV_ARGS(&factory))) ||
        FAILED(factory->CreateSwapChainForComposition(g_dev.Get(), &sd, NULL, &chain)) ||
        FAILED(chain->GetBuffer(0, IID_PPV_ARGS(&back))))
      return false;
    g_ctx->UpdateSubresource(back.Get(), 0, NULL, px.data(), w * 4, 0);
    if (FAILED(chain->Present(0, 0))) return false;
    if (!pic && (!create_view_visuals(&v) || FAILED(g_dc->CreateVisual(&pic)) ||
                 FAILED(v.content->AddVisual(pic.Get(), FALSE, NULL))))
      return false;
    D2D_MATRIX_3X2_F m = {};
    m._11 = (FLOAT)(place_w / w);
    m._22 = (FLOAT)(place_h / h);
    return SUCCEEDED(pic->SetTransform(m)) && SUCCEEDED(pic->SetContent(chain.Get()));
  }
};

// The window's pixels with a player are those of its pictures with none: each picture of a clip, by a seek and by a
// scrub, scaled up and down, cut round, moved and scrolled.
static void check_thread_pixels(const std::vector<uint8_t> &bytes) {
  struct Layout { double x, y, w, h, radius, scrolled; };
  const Layout layouts[] = {{16, 12, 64, 36, 0, 0}, {21, 17, 201, 113, 18, 0}, {40.5, 9.25, 151, 85, 11, 23}, {3, 30, 47, 27, 6, 0}};
  std::vector<std::vector<uint8_t>> shots[2];  // plain, the player's
  PlayerWindow win;
  REQUIRE(win.make());
  PlainPicture plain;
  View *v = open_view(90);
  auto at = [&](double ms) {
    bool there = false;
    on_player(v, [&](View *own) {
      WinPlayer *p = own->player;
      there = own->ready && (p->scrub_served ? fabs(p->scrub_shown_ms - ms) <= 1
                                             : p->presented && !p->seeking && !p->has_pending_seek &&
                                                   fabs(p->presented_pts / 10000.0 - ms) <= 1);
    });
    return there && v->drawn;
  };
  bool ok = await_player(v, bytes, "thread pixels: shown", [&] { return at(0); });
  for (int pass = 0; ok && pass < 2; ++pass) {
    win_player_control(v, 9, pass);
    for (int i = 0; ok && i < 20; ++i) {
      const Layout &l = layouts[i % 4];
      win.root->RemoveAllVisuals();
      CHECK(SUCCEEDED(win.root->AddVisual(v->box.Get(), FALSE, NULL)));
      win.place(v, l.x, l.y, l.w, l.h, l.radius, l.scrolled);
      win_player_control(v, 3, i * 100.0);
      CHECK(v->pos == i * 100.0);
      ok = await_player(v, bytes, "thread pixels: a picture", [&] { return at(i * 100.0); });
      shots[1].push_back(win.shot());
      ComPtr<IWICBitmap> picture;
      on_player(v, [&](View *own) { picture = own->player->wic_frame; });
      ok = plain.show(picture.Get(), l.w, l.h) && ok;
      win.root->RemoveAllVisuals();
      CHECK(ok && SUCCEEDED(win.root->AddVisual(plain.v.box.Get(), FALSE, NULL)));
      win.place(&plain.v, l.x, l.y, l.w, l.h, l.radius, l.scrolled);
      shots[0].push_back(win.shot());
    }
  }
  win.root->RemoveAllVisuals();
  close_view(v);
  CHECK(ends_over());
  REQUIRE(shots[0].size() == 40 && shots[1].size() == 40);
  int lit = 0, changed = 0;
  for (int i = 0; i < 40; ++i) {
    int off = 0, worst = 0, bright = 0;
    for (size_t k = 0; k < shots[0][i].size(); ++k) {
      if (k % 4 == 3) continue;
      int d = abs((int)shots[0][i][k] - (int)shots[1][i][k]);
      off += d != 0;
      worst = (std::max)(worst, d);
      bright += shots[0][i][k] > 40;
    }
    lit += bright > 500;
    changed += i >= 4 && shots[0][i] != shots[0][i - 4];
    if (off) vlog("thread pixels: picture %d: %d bytes differ, by %d at most", i, off, worst);
    CHECK(!off);
  }
  vlog("thread pixels: 40 pictures compared, %d lit, %d unlike the one before in their place", lit, changed);
  CHECK(lit == 40 && changed >= 30);
}

// Plays to its end, answers frames, grabs and a snapshot, and says at once what was asked of it.
static void check_thread_plays(const std::vector<uint8_t> &bytes) {
  View *v = open_view(91);
  CHECK(await_player(v, bytes, "thread plays: shown", [&] { return v->ready && v->drawn; }));
  CHECK(v->tells == 1 && v->vw == 64 && v->vh == 36 && v->player->chain && win_player_state(v) == 1);
  // A seek's place is there at once, and no older one comes back.
  bool steady = true;
  for (double ms : {1500.0, 300.0, 1200.0}) {
    win_player_control(v, 3, ms);
    CHECK(v->pos == ms);
    ULONGLONG t0 = GetTickCount64();
    while (GetTickCount64() - t0 < 200) {
      pump_ui(v, &bytes, (double)bytes.size(), 0);
      steady = steady && fabs(v->pos - ms) <= 100;
      Sleep(1);
    }
  }
  CHECK(steady);
  // Held up as it is asked, with something older still to say: that is heard, and is not where it stands.
  std::shared_ptr<void> go(CreateEventW(NULL, TRUE, FALSE, NULL), CloseHandle);
  std::shared_ptr<void> on(CreateEventW(NULL, TRUE, FALSE, NULL), CloseHandle);
  v->player->link->send([go, on](View *own) {
    WaitForSingleObject(go.get(), 10000);
    own->pos = 1;
    own->ahead = 1234;
    win_player_here->publish();
    WaitForSingleObject(on.get(), 10000);
  });
  win_player_control(v, 3, 700);
  SetEvent(go.get());
  CHECK(await_player(v, bytes, "thread plays: something older said", [&] { return v->ahead == 1234; }));
  CHECK(v->pos == 700);
  SetEvent(on.get());
  auto shown_at = [v](double ms) {
    bool there = false;
    on_player(v, [&](View *own) {
      WinPlayer *p = own->player;
      there = p->presented && !p->seeking && !p->has_pending_seek && fabs(p->presented_pts / 10000.0 - ms) <= 1;
    });
    return there;
  };
  CHECK(await_player(v, bytes, "thread plays: the seek's picture", [&] { return shown_at(700); }));
  grabs.clear();
  win_player_control(v, 22, 64);
  CHECK(v->still_state == 1);
  CHECK(await_player(v, bytes, "thread plays: the shown frame", [&] { return v->still_state == 2; }));
  CHECK(grabs.size() == 1 && v->still.size() > 2 && v->still[0] == 0xff);
  win_player_control(v, 21, 500);
  win_player_control(v, 23, 0);  // given up: never told
  win_player_control(v, 21, 500);
  CHECK(await_player(v, bytes, "thread plays: a frame", [&] { return v->still_state == 2; }));
  CHECK(grabs.size() == 2 && v->still.size() > 2 && v->still[0] == 0x89);
  win_player_control(v, 20, 0);
  CHECK(await_player(v, bytes, "thread plays: frames", [&] { return v->frames_said; }));
  CHECK(v->frames.size() > 100);
  v->shown = v->placed = true;
  win_player_snap(v);
  CHECK(await_player(v, bytes, "thread plays: a snapshot", [&] { return !v->snapping; }));
  CHECK(v->snap_w == 64 && v->snap_h == 36 && v->snap.size() == 64 * 36 * 4);
  win_player_control(v, 3, 0);
  win_player_control(v, 1, 0);
  CHECK(await_player(v, bytes, "thread plays: playing", [&] { return v->playing && v->pos > 300; }));
  win_player_control(v, 2, 0);
  CHECK(!v->playing);
  win_player_control(v, 1, 0);
  CHECK(await_player(v, bytes, "thread plays: the end", [&] { return v->ended != 0; }));
  CHECK(!v->playing && fabs(v->pos - v->dur) < 100);
  // Told to play again it is at its start at once, whatever it still had to say.
  v->player->link->send([](View *) { Sleep(50); });
  win_player_control(v, 1, 0);
  CHECK(!v->ended && v->pos == 0);
  bool over = false;
  CHECK(await_player(v, bytes, "thread plays: started over", [&] {
    over = over || v->ended;
    return v->playing && v->pos > 100;
  }));
  CHECK(!over && v->pos < 1000);
  win_player_control(v, 3, 1800);
  CHECK(await_player(v, bytes, "thread plays: the end again", [&] { return v->ended != 0; }));

  // The window's device lost and there again, then the player's own.
  win_player_device_lost(v);
  CHECK(!v->drawn && !v->player->pic);
  release_view_visuals(v);
  g_dc.Reset();
  g_ctx.Reset();
  g_dev.Reset();
  CHECK(start_warp());
  win_player_create_layer(v);
  win_player_device_restored(v);
  CHECK(await_player(v, bytes, "thread plays: the window's device again", [&] { return v->drawn && v->player->chain; }));
  ComPtr<IDXGISwapChain1> chain = v->player->chain;
  on_player(v, [](View *own) {
    win_player_here->let_go_of_device();
    own->player->device_removed = true;
  });
  CHECK(await_player(v, bytes, "thread plays: its own device again", [&] { return v->drawn && v->player->chain != chain; }));
  win_player_control(v, 3, 700);
  CHECK(await_player(v, bytes, "thread plays: a seek after", [&] { return shown_at(700); }));
  close_view(v);
  CHECK(ends_over());

  // Not a video, and an answer that says the file cannot be read.
  for (int bad = 0; bad < 2; ++bad) {
    v = open_view(92);
    double request[2] = {};
    int rid = win_player_read_next(v, request);
    win_player_read_answer(v, rid, NULL, 0, bad ? -2.0 : -1.0, 0);
    ULONGLONG t0 = GetTickCount64();
    while (!v->failed && GetTickCount64() - t0 < 5000) {
      pump_ui(NULL, NULL, 0, 0);
      Sleep(1);
    }
    CHECK(v->failed && win_player_state(v) == (bad ? -1 : -4));
    close_view(v);
  }
  CHECK(ends_over());
}

// Every engine call and Present of one player takes a second while it is asked all there is: the UI thread waits for
// none, and another player shows each of its pictures. Closed while in a call that does not end, it holds up neither
// the close nor one opened under its id.
static void check_thread_held(const std::vector<uint8_t> &bytes) {
  size_t first_chunk = 0, moov = 0;
  std::vector<uint8_t> clip = make_long_mp4(bytes, 6, 100 * 1024, true, first_chunk, moov);
  View *slow = open_view(93), *other = open_view(94);
  CHECK(await_player(slow, clip, "thread held: shown", [&] { return slow->drawn != 0; }));
  CHECK(await_player(other, clip, "thread held: the other shown", [&] { return other->drawn != 0; }));
  int before = 0, after = 0;
  on_player(other, [&](View *own) { before = own->probe.successes; });
  g_slow_calls = 0;
  g_slow_vid = slow->vid;
  win_player_control(other, 1, 0);
  const int ops[] = {1, 3, 2, 10, 4, 11, 9, 3, 9, 20, 21, 22, 23};
  int asked = 0, passes = 0;
  ULONGLONG longest = 0, t0 = GetTickCount64();
  while (!other->ended && !other->failed && GetTickCount64() - t0 < 20000) {
    ULONGLONG pass = GetTickCount64();
    pump_ui(slow, &clip, (double)clip.size(), 0);
    pump_ui(other, &clip, (double)clip.size(), 0);
    if (passes++ % 20 == 0) {
      int op = ops[asked++ % 13];
      double value = op == 3 || op == 11 ? asked * 137 % 5000 : op == 9 ? asked % 2 : 1;
      win_player_control(slow, op, value);
      if (op == 3 || op == 11) CHECK(slow->pos == value);
      win_player_placed(slow, 64 + asked % 9, 36);
      win_player_set_visible(slow, asked % 11 != 0);
    }
    longest = (std::max)(longest, GetTickCount64() - pass);
    Sleep(5);
  }
  on_player(other, [&](View *own) { after = own->probe.successes; });
  vlog("thread held: %d calls of a second each, %d things asked meanwhile; a pass of the UI thread %llu ms at most, the "
       "other player showed %d of 60 pictures", (int)g_slow_calls, asked, longest, after - before);
  CHECK(other->ended && after - before >= 58 && g_slow_calls >= 3 && longest < 500);

  g_hold_player = CreateEventW(NULL, TRUE, FALSE, NULL);
  int calls = g_slow_calls;
  win_player_control(slow, 1, 0);
  win_player_control(slow, 3, 100);
  t0 = GetTickCount64();
  while (g_slow_calls < calls + 2 && GetTickCount64() - t0 < 5000) Sleep(1);  // (one may have begun its second before)
  t0 = GetTickCount64();
  int vid = slow->vid;
  close_view(slow);
  ULONGLONG closed = GetTickCount64() - t0;
  g_slow_vid = 0;
  slow = open_view(vid);
  CHECK(await_player(slow, bytes, "thread held: opened again under its id", [&] { return slow->drawn != 0; }));
  CHECK(win_player_threads == 3 && slow->tells == 1 && fabs(slow->dur - 2000) < 200);
  SetEvent(g_hold_player);
  t0 = GetTickCount64();
  while (win_player_threads > 2 && GetTickCount64() - t0 < 10000) {
    pump_ui(slow, &bytes, (double)bytes.size(), 0);
    Sleep(1);
  }
  vlog("thread held: closed in %llu ms in a call that did not end", closed);
  CHECK(closed < 500 && win_player_threads == 2 && !slow->failed && slow->drawn);
  close_view(slow);
  close_view(other);
  CHECK(ends_over());
  CloseHandle(g_hold_player);
  g_hold_player = NULL;
}

// A device that cannot be made at first, or again: the paused picture comes once it can.
static void check_thread_device(const std::vector<uint8_t> &bytes) {
  g_no_device = true;
  View *v = open_view(95);
  CHECK(await_player(v, bytes, "thread device: ready without one", [&] { return v->ready != 0; }));
  auto black = [&](DWORD ms) {
    ULONGLONG t0 = GetTickCount64();
    while (GetTickCount64() - t0 < ms) {
      pump_ui(v, &bytes, (double)bytes.size(), 0);
      Sleep(5);
    }
    return !v->drawn && !v->failed;
  };
  CHECK(black(700));
  g_no_device = false;
  CHECK(await_player(v, bytes, "thread device: shown with one", [&] { return v->drawn && v->player->chain; }));
  g_no_device = true;
  on_player(v, [](View *) { win_player_here->let_go_of_device(); });
  win_player_device_lost(v);
  win_player_device_restored(v);
  CHECK(black(700));
  g_no_device = false;
  CHECK(await_player(v, bytes, "thread device: shown again", [&] { return v->drawn && v->player->chain; }));

  // A picture of before the visual was lost, heard after: not shown.
  ComPtr<IDXGISwapChain1> old = v->player->chain;
  on_player(v, [](View *own) {
    own->player->chain_hung = false;
    win_player_shown(own);
  });
  win_player_device_lost(v);
  pump_ui(NULL, NULL, 0, 0);
  CHECK(!v->player->chain && !v->drawn);
  win_player_device_restored(v);
  CHECK(await_player(v, bytes, "thread device: a new chain", [&] { return v->drawn && v->player->chain; }));
  CHECK(v->player->chain != old);
  close_view(v);
  CHECK(ends_over());
}

// What comes while the thread waits for the display's next frame goes before the picture: a pause, and a close.
static void check_thread_vsync(const std::vector<uint8_t> &bytes) {
  View *v = open_view(96);
  CHECK(await_player(v, bytes, "thread vsync: shown", [&] { return v->drawn != 0; }));
  g_vsync = CreateEventW(NULL, FALSE, FALSE, NULL);
  g_vsync_vid = v->vid;
  for (int closing = 0; closing < 2; ++closing) {
    int at = g_at_vsync;
    win_player_control(v, 1, 0);
    ULONGLONG t0 = GetTickCount64();
    while (g_at_vsync == at && GetTickCount64() - t0 < 5000) {
      pump_ui(v, &bytes, (double)bytes.size(), 0);
      Sleep(1);
    }
    CHECK(g_at_vsync == at + 1);
    std::shared_ptr<WinPlayerThread> t = v->player->link;
    double ticked = t->ticked;  // (it waits)
    if (closing) close_view(v);
    else win_player_control(v, 2, 0);
    SetEvent(g_vsync);
    if (closing) CHECK(ends_over());
    else on_player(v, [](View *) {});
    CHECK(t->ticked == ticked);
  }
  g_vsync_vid = 0;
  CloseHandle(g_vsync);
}

// Run by itself (--part=threads), beside the rest.
static int check_threads() {
  std::vector<uint8_t> bytes;
  CHECK(load_file("packages/host/tests/fixtures/playcheck-bframes.mp4", bytes) && start_warp() && win_player_ensure_mf());
  if (g_failed) return 1;
  start_threads();
  check_thread_pixels(bytes);
  check_thread_plays(bytes);
  check_thread_device(bytes);
  check_thread_vsync(bytes);
  check_thread_held(bytes);
  check_close_quickly(bytes);
  vlog("threads: %d engine calls on the UI thread", (int)g_engine_ui);
  CHECK(!g_engine_ui && !win_player_threads && !g_disk_ui);
  if (!g_failed) printf("win_player_test: OK (threads)\n");
  return g_failed;
}

static int quit_closing(const char *how) {
  std::vector<uint8_t> bytes;
  if (!load_file("packages/host/tests/fixtures/playcheck-audio.mp4", bytes) || !start_warp()) return 3;
  if (!strcmp(how, "return-held")) {  // its thread in a call that never ends
    start_threads();
    g_hold_player = CreateEventW(NULL, TRUE, FALSE, NULL);
    View *v = open_view(74);
    ULONGLONG t0 = GetTickCount64();
    g_slow_vid = v->vid;
    while (!g_slow_calls && GetTickCount64() - t0 < 15000) {
      pump_ui(v, &bytes, (double)bytes.size(), 0);
      Sleep(1);
    }
    close_view(v);
    vlog("quit closing: %s, held %d", how, (int)g_slow_calls);
    return g_slow_calls && win_player_threads == 1 ? 7 : 4;
  }
  View *v = open_view(74);
  bool opening = !strcmp(how, "return-opening");  // its engine still being made; else made and still opening
  ULONGLONG t0 = GetTickCount64();
  do {
    pump_ui(v, &bytes, (double)bytes.size(), 0);
    Sleep(1);
  } while (!opening && !v->player->engine && GetTickCount64() - t0 < 15000);
  bool made = opening ? v->player->opening != nullptr : v->player->engine != NULL;
  close_view(v);
  vlog("quit closing: %s, as it should be %d, still shutting down %d", how, made, (int)win_player_ends);
  if (!strcmp(how, "terminate")) TerminateProcess(GetCurrentProcess(), made ? 7 : 4);
  return made ? 7 : 4;
}

static void check_quit_closing() {
  for (const wchar_t *how : {L"--quit-closing=terminate", L"--quit-closing=return", L"--quit-closing=return-opening",
                             L"--quit-closing=return-held"}) {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    std::wstring line = std::wstring(L"\"") + exe + L"\" " + how;
    STARTUPINFOW si = {sizeof si};
    PROCESS_INFORMATION pi = {};
    ULONGLONG t0 = GetTickCount64();
    CHECK(CreateProcessW(NULL, &line[0], NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi));
    if (!pi.hProcess) continue;
    DWORD code = 0;
    bool over = WaitForSingleObject(pi.hProcess, 20000) == WAIT_OBJECT_0;
    GetExitCodeProcess(pi.hProcess, &code);
    if (!over) TerminateProcess(pi.hProcess, 1);
    vlog("quit closing: %ls over %d after %llu ms, code %lu", how, (int)over, GetTickCount64() - t0, code);
    CHECK(over && code == 7);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
  }
}

int main(int argc, char **argv) {
  InitializeCriticalSection(&g_call_mu);
  HRESULT co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
  CHECK(SUCCEEDED(co));
  make_idle_player();
  if (argc > 1 && !strncmp(argv[1], "--quit-closing=", 15)) return quit_closing(argv[1] + 15);
  UiHangWatch hang_watch;
  hang_watch.start();
  if (argc > 1 && !strcmp(argv[1], "--part=threads")) return check_threads();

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
    std::vector<WinMediaCache::ReadyRead> ready;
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

  // What a player says while the UI thread takes no calls is not lost: it goes with the next.
  {
    View *v = open_player(82);
    WinPlayerThread *t = step_of(v);
    bool came = false;
    g_reject_call = true;
    t->give([&](View *) { came = true; });
    CHECK(!t->said_posted && t->gifts.size() == 1);
    g_reject_call = false;
    t->publish();
    CHECK(t->said_posted && !came);
    pump_ui(NULL, NULL, 0, 0);
    CHECK(!t->said_posted && t->gifts.empty() && came);
    close_view(v);
  }

  check_reads(mp4);
  check_sync_reads(mp4);
  check_notify_rejection();
  CHECK(start_warp());
  g_idle->adapter = win_player_window_adapter();

  // Test 2: End-to-end native IMFMediaEngine playback + frames() + grab_frame(500) on playcheck.mp4
  // Feed bytes in small 512-byte chunks to exercise multi-chunk WinMediaCache streaming.
  {
    View *v = open_player(1);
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
    if (v->ready == 1 && !v->failed) {
      printf("win_player_test: first media engine ready\n");
      fflush(stdout);
    }
    CHECK(v->dur >= 900.0 && v->dur <= 1100.0);
    CHECK(v->vw == 64 && v->vh == 48);

    // Request frames (op 20)
    ui_control(v, 20, 0.0);
    t0 = GetTickCount64();
    View *win = window_of(v);
    while (!win->frames_said && GetTickCount64() - t0 < 5000) {
      pump_ui(v, &mp4, (double)mp4.size(), 512);
      Sleep(5);
    }
    CHECK(win->frames_said);
    CHECK(v->player->timing.max_gap_ms == 100 && v->player->timing.last_ms == 900);
    CHECK(win->frames == L"0.000,100.000,200.000,300.000,400.000,500.000,600.000,700.000,800.000,900.000");

    if (v->ready && g_dc) check_playback(v, mp4);

    close_view(v);
  }

  // Test 2b: an MP4 whose moov trails its mdat, its reads answered one 512-byte piece per pump. The engine starts
  // once the first piece says the length, and Media Foundation's MP4 source takes a short read as the stream's end,
  // so a read must wait for all its bytes rather than answer with the first piece cached.
  {
    std::vector<uint8_t> trailing;
    CHECK(load_file("packages/host/tests/fixtures/playcheck-bframes.mp4", trailing));
    View *v = open_player(4);
    ui_control(v, 11, 800);
    CHECK(!v->ready && v->pos == 800 && v->player->has_pending_seek);
    ui_control(v, 3, 100);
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
    close_view(v);
  }

  check_stream_loss();
  check_scrub_cache();
  if (g_dc) {
    std::vector<uint8_t> bytes;
    CHECK(load_file("packages/host/tests/fixtures/playcheck-bframes.mp4", bytes));
    // Real-time frame-accurate scrubbing E2E on WARP + MF
    {
      View *v = open_player(20);
      check_realtime_scrub(v, bytes);
      close_view(v);
      pump_ui(NULL, NULL, 0, 0);
      CHECK(!ticking());
    }
    {
      View *v = open_player(21);
      check_last_picture(v, bytes);
      close_view(v);
      pump_ui(NULL, NULL, 0, 0);
      CHECK(!ticking());
    }
    // Same packets as playcheck-bframes.mp4, remuxed at 600 ticks/s with
    // PTS and DTS from 700 ms shifted by 1500 ms. Frame seven lasts 1600 ms.
    std::vector<uint8_t> hold_bytes;
    CHECK(load_file("packages/host/tests/fixtures/playcheck-hold.mp4", hold_bytes));
    int vid = 5;
    for (DeliveryCase test : {DeliveryCase::Continuous, DeliveryCase::Resume, DeliveryCase::Close, DeliveryCase::Stall,
                              DeliveryCase::Hold}) {
      View *v = open_player(vid++);
      check_delivery(v, test == DeliveryCase::Hold ? hold_bytes : bytes, test);
      int gen = win_player_next_gen;
      close_view(v);
      pump_ui(NULL, NULL, 0, 0);
      CHECK(win_player_next_gen == gen && !ticking());
    }
  }

  // Test 3: Empty media (view check pattern: b"", total=-1, more=0) fails cleanly with player_failure == -4
  {
    View *v = open_player(2);
    v->player->cache->start_probe();
    std::vector<uint8_t> empty;
    ULONGLONG t0 = GetTickCount64();
    while (!v->failed && GetTickCount64() - t0 < 5000) {
      pump_ui(v, &empty, -1.0, 0);
      Sleep(5);
    }
    CHECK(v->failed && window_of(v)->failed && window_of(v)->player_failure == -4);
    close_view(v);
  }

  // Test 4: Read error (total == -2) fails cleanly with player_failure == -1
  {
    View *v = open_player(3);
    v->player->cache->start_probe();
    double req_out[2] = {};
    int rid = ui_next(v, req_out);
    CHECK(rid > 0);
    ui_answer(v, rid, NULL, 0, -2.0, 0);
    CHECK(v->failed && window_of(v)->failed && window_of(v)->player_failure == -1);
    grabs.clear();
    ui_control(v, 22, 64);
    CHECK(window_of(v)->still_state == -1 && grabs.size() == 1 && grabs.front().second == -1);
    close_view(v);
  }

  check_ended_refresh();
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
    if (!bframes_mp4.empty() && g_dc) check_throttled_playback(bframes_mp4);
    std::vector<uint8_t> audio_mp4;
    CHECK(load_file("packages/host/tests/fixtures/playcheck-audio.mp4", audio_mp4));
    if (!bframes_mp4.empty() && g_dc) {
      check_close_held(bframes_mp4);
      check_seek_offset(bframes_mp4);
      check_store(bframes_mp4);
      check_open_held(bframes_mp4, mp4);
      check_close_quickly(bframes_mp4);
      check_close_opening(audio_mp4);
      check_close_playing(audio_mp4);
      check_quit_closing();
    }
  }
  pump_ui(NULL, NULL, 0, 0);
  end_idle_player();
  g_dc.Reset();
  g_ctx.Reset();
  g_dev.Reset();
  CHECK(ends_over());
  CHECK(!g_disk_ui && !g_engine_ui);
  if (win_player_mf_started) MFShutdown();
  if (SUCCEEDED(co)) CoUninitialize();
  DeleteCriticalSection(&g_call_mu);

  if (g_failed) return 1;
  printf("win_player_test: OK\n");
  return 0;
}
