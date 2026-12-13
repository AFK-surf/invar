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
  int said_drawn = 0, tells = 0, logged_ticks = 0;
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

#define MB_WIN_PLAYER_TEST
static void win_player_test_tick(View *, HRESULT, LONGLONG, bool, bool);
static HRESULT win_player_test_before_present(View *, ID3D11Texture2D *);
static void win_player_test_presented(View *);
#include "win_player.h"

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
    pc.fn(pc.arg);
  }
  MSG msg = {};
  while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  if (v && file_bytes) {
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
  while (!done() && !v->failed && GetTickCount64() - start < 15000) {
    pump_ui(v, &bytes, (double)bytes.size(), 512);
    Sleep(5);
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

static void check_seek_samples() {
  struct Engine {
    bool seeking = false, video = true, ended = false;
    bool IsSeeking() { return seeking; }
    bool HasVideo() { return video; }
    bool IsEnded() { return ended; }
    USHORT GetReadyState() { return MF_MEDIA_ENGINE_READY_HAVE_ENOUGH_DATA; }
    double rate = 1, def = 1;
    int plays = 0;
    HRESULT Play() { ++plays; return S_OK; }
    HRESULT Pause() { return S_OK; }
    double GetDefaultPlaybackRate() { return def; }
    double GetPlaybackRate() { return rate; }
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

  // MF can also acknowledge a seek it ran with the video queue emptied: every tick
  // is then S_FALSE (CI: hidden 1.5 s -> 0.2 s, its SEEKED before any tick). Once the
  // drive runs, ask once more for the same time after kSeekRetryMs, never before or twice.
  const ULONGLONG retry = WinPlayer::kSeekRetryMs;
  for (bool answers : {true, false}) {
    hidden_seek();
    p.seek_drive_running = true;
    int seeks = engine.seeks;
    CHECK(engine.sample < 0 && !engine.seeking);
    CHECK(!win_player_seek_frame(&v, &engine, 101, false) && p.seeking && !p.frame_current);
    CHECK(!win_player_seek_frame(&v, &engine, 101 + retry - 1, false) && engine.seeks == seeks);
    CHECK(!win_player_seek_frame(&v, &engine, 101 + retry, false) && engine.seeks == seeks + 1);
    CHECK(engine.seeking && engine.target == 0.2 && p.seeking && p.seek_deadline == 2100);
    CHECK(p.picture == WinPlayer::Picture::Normal && !p.frame_current);
    if (answers) {
      engine.sample = 2000000;  // decoded while the repeated seek is still busy
      engine.samples_until_idle = 1;
      CHECK(!win_player_seek_frame(&v, &engine, 400, false) && !engine.seeking && p.has_seek_sample());
      p.land_seek(engine.target);  // its SEEKED
      CHECK(win_player_seek_frame(&v, &engine, 401, true) && p.frame_current && v.pos == 200);
      CHECK(!p.seeking && !p.seek_deadline && engine.seeks == seeks + 1);
      p.visible = true;
      CHECK(sample(true) && v.sample_pts == 2000000);
    } else {
      engine.seeking = false;
      p.land_seek(engine.target);
      for (int i = 0; i < 60; ++i) CHECK(!win_player_seek_frame(&v, &engine, 2099, false));
      CHECK(engine.seeks == seeks + 1);
      CHECK(win_player_seek_frame(&v, &engine, 2100, false) && v.pos == 1500 && !p.frame_current);
    }
    p.seek_drive_running = false;
  }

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
  win_player_control(v, 3, 400);
  int gen = p->gen;
  ComPtr<IMFMediaEngineEx> old = p->engine_ex;
  v->sample_pts = v->first_present_pts = -1;
  event_ui(v, MF_MEDIA_ENGINE_EVENT_ERROR, (DWORD)MF_E_NO_AUDIO_PLAYBACK_DEVICE);
  REQUIRE(p->gen != gen && p->muted_headless && p->want_play && !p->seeking && !v->ready);
  REQUIRE(p->has_pending_seek && p->pending_seek_ms == 400 && !win_player_pacer_thread);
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
  while (!v->ended && !v->failed && GetTickCount64() - t0 < 15000) {
    pump_ui(v, &mp4, (double)mp4.size(), 512);
    Sleep(10);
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

  // Enter scrub mode and request initial target at 200 ms; wait for the scrub window cache to populate.
  win_player_control(v, 9, 1.0);
  win_player_control(v, 3, 200.0);
  if (!await_player(v, bytes, "realtime scrub window", [&] {
        return p->scrub_frames != nullptr && p->scrub_served && !p->seeking && !p->has_pending_seek &&
               !p->engine->IsSeeking();
      })) return;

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
  win_player_control(v, 9, 1.0);
  win_player_control(v, 3, 400.0);
  if (!await_player(v, bytes, "scrub before landed play", [&] {
        return p->scrub_frames != nullptr && p->scrub_served && !p->seeking && !p->has_pending_seek &&
               !p->engine->IsSeeking();
      })) return;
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
      struct StalledVideo {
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
  // 1. Unit test: WinByteStream capabilities, 4 MB prefetch window, gap skipping, total clamp, Seek cancel.
  {
    ReadTest t;
    WinByteStream *s = t.player.stream.Get();
    const uint64_t total = 10u * 1024u * 1024u;
    EnterCriticalSection(&t.cache->mu);
    t.cache->total = (int64_t)total;
    s->allow_prefetch = true;
    LeaveCriticalSection(&t.cache->mu);

    DWORD caps = 0;
    CHECK(SUCCEEDED(s->GetCapabilities(&caps)));
    CHECK((caps & MFBYTESTREAM_IS_READABLE) != 0 && (caps & MFBYTESTREAM_IS_SEEKABLE) != 0);
    CHECK((caps & MFBYTESTREAM_IS_REMOTE) != 0 && (caps & MFBYTESTREAM_IS_PARTIALLY_DOWNLOADED) == 0 &&
          (caps & MFBYTESTREAM_HAS_SLOW_SEEK) == 0);

    EnterCriticalSection(&t.cache->mu);
    CHECK(t.cache->prefetch_ahead_locked(s, 0));
    LeaveCriticalSection(&t.cache->mu);

    int r1 = t.next();
    CHECK(r1 > 0 && t.request[0] == 0.0 && t.request[1] == (double)WinMediaCache::kStreamChunk);
    int r2 = t.next();
    CHECK(r2 > r1 && t.request[0] == (double)WinMediaCache::kStreamChunk &&
          t.request[1] == (double)WinMediaCache::kStreamChunk);
    CHECK(t.next() == 0);  // capped at kMaxStreamInFlight == 2

    // Complete r1 [0, 1 MB), prefetch should issue r3 [2 MB, 3 MB) without overlapping in-flight r2.
    EnterCriticalSection(&t.cache->mu);
    t.cache->add_range_locked(0, WinMediaCache::kStreamChunk);
    t.cache->active_reads.erase(r1);
    t.cache->notify_pending = false;
    CHECK(t.cache->prefetch_ahead_locked(s, 0));
    LeaveCriticalSection(&t.cache->mu);
    int r3 = t.next();
    CHECK(r3 > r2 && t.request[0] == (double)(2u * WinMediaCache::kStreamChunk) &&
          t.request[1] == (double)WinMediaCache::kStreamChunk);
    CHECK(t.next() == 0);

    // Complete r2 and r3, prefetch should issue r4 [3 MB, 4 MB) and stop at 4 MB window.
    EnterCriticalSection(&t.cache->mu);
    t.cache->add_range_locked(WinMediaCache::kStreamChunk, 3u * WinMediaCache::kStreamChunk);
    t.cache->active_reads.erase(r2);
    t.cache->active_reads.erase(r3);
    t.cache->notify_pending = false;
    CHECK(t.cache->prefetch_ahead_locked(s, 0));
    LeaveCriticalSection(&t.cache->mu);
    int r4 = t.next();
    CHECK(r4 > r3 && t.request[0] == (double)(3u * WinMediaCache::kStreamChunk) &&
          t.request[1] == (double)WinMediaCache::kStreamChunk);
    CHECK(t.next() == 0);

    // Pre-cached island [5 MB, 6 MB) must not be re-requested.
    EnterCriticalSection(&t.cache->mu);
    t.cache->add_range_locked(3u * WinMediaCache::kStreamChunk, 4u * WinMediaCache::kStreamChunk);
    t.cache->add_range_locked(5u * WinMediaCache::kStreamChunk, 6u * WinMediaCache::kStreamChunk);
    t.cache->active_reads.erase(r4);
    t.cache->notify_pending = false;
    CHECK(t.cache->prefetch_ahead_locked(s, 4u * WinMediaCache::kStreamChunk));
    LeaveCriticalSection(&t.cache->mu);
    int r5 = t.next();
    CHECK(r5 > r4 && t.request[0] == (double)(4u * WinMediaCache::kStreamChunk) &&
          t.request[1] == (double)WinMediaCache::kStreamChunk);
    int r6 = t.next();
    CHECK(r6 > r5 && t.request[0] == (double)(6u * WinMediaCache::kStreamChunk) &&
          t.request[1] == (double)WinMediaCache::kStreamChunk);
    CHECK(t.next() == 0);

    // Seek with CANCEL_PENDING_IO must emit -rid cancellations for both in-flight prefetches.
    CHECK(SUCCEEDED(s->Seek(msoBegin, 9 * 1024 * 1024 + 512 * 1024, cancel_io, NULL)));
    int c1 = t.next();
    int c2 = t.next();
    CHECK((c1 == -r5 && c2 == -r6) || (c1 == -r6 && c2 == -r5));
    CHECK(t.next() == 0);

    // Near EOF, prefetch clamps strictly to total.
    EnterCriticalSection(&t.cache->mu);
    t.cache->notify_pending = false;
    CHECK(t.cache->prefetch_ahead_locked(s, 9u * 1024u * 1024u + 512u * 1024u));
    LeaveCriticalSection(&t.cache->mu);
    int r7 = t.next();
    CHECK(r7 > r6 && t.request[0] == (double)(9u * 1024u * 1024u + 512u * 1024u) &&
          t.request[1] == (double)(512u * 1024u));
    CHECK(t.next() == 0);

    // Once fully cached, GetCapabilities drops REMOTE and PARTIALLY_DOWNLOADED.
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
    struct MockEngine {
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

  // 4. Real MF + WARP E2E: throttled progressive streaming + mid-stream IO stall pause & auto-resume.
  {
    View *v = new View;
    v->vid = 40;
    v->kind = 1;
    CHECK(win_player_init(v, L"video/mp4"));
    views[v->vid] = v;
    win_player_placed(v, 64, 36);
    win_player_set_visible(v, true);
    v->player->cache->start_probe();

    std::vector<PieceRead> open;
    bool gate_open = false;
    int req_logged = 0;
    ULONGLONG t0 = GetTickCount64();
    while (!v->ready && !v->failed && GetTickCount64() - t0 < 15000) {
      pump_gated(v, streaming_mp4, open, gate_lo, gate_hi, gate_open, 32768, req_logged);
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
      Sleep(5);
    }
    if (!v->drawn || v->failed) log_stream_diag(v, "wait drawn", open.size());
    CHECK(v->drawn == 1 && !v->failed && v->player->presented_pts >= 0);

    // Keep chunk 1 gated until real IO blocking triggers io_paused, then hold > 250 ms more.
    t0 = GetTickCount64();
    while (!v->player->io_paused && !v->failed && !v->ended && GetTickCount64() - t0 < 10000) {
      pump_gated(v, streaming_mp4, open, gate_lo, gate_hi, gate_open, 32768, req_logged);
      Sleep(10);
    }
    if (!v->player->io_paused || v->failed) log_stream_diag(v, "wait io_paused", open.size());
    CHECK(v->player->io_paused && v->buffering == 1 && !v->player->software_only && !v->failed);
    ULONGLONG stall_hold = GetTickCount64();
    while (!v->failed && GetTickCount64() - stall_hold < 250) {
      pump_gated(v, streaming_mp4, open, gate_lo, gate_hi, gate_open, 32768, req_logged);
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
    pump_ui(NULL, NULL, 0, 0);
    CHECK(!win_player_pacer_thread);
  }

  // 5. Real MF + WARP E2E: paused seek to unbuffered 3.5s across > 2.3s network delay.
  {
    View *v = new View;
    v->vid = 41;
    v->kind = 1;
    CHECK(win_player_init(v, L"video/mp4"));
    views[v->vid] = v;
    win_player_placed(v, 64, 36);
    win_player_set_visible(v, true);
    v->player->cache->start_probe();

    std::vector<PieceRead> open;
    bool gate_open = false;
    int req_logged = 0;
    ULONGLONG t0 = GetTickCount64();
    while (!v->ready && !v->failed && GetTickCount64() - t0 < 15000) {
      pump_gated(v, streaming_mp4, open, gate_lo, gate_hi, gate_open, 32768, req_logged);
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
      Sleep(5);
    }
    if (!v->drawn || v->failed) log_stream_diag(v, "wait drawn", open.size());
    win_player_control(v, 2, 0.0);
    pump_gated(v, streaming_mp4, open, gate_lo, gate_hi, gate_open, 32768, req_logged);
    CHECK(v->ready == 1 && v->drawn == 1 && !v->playing && !v->failed && red_at(v, 60, 12) > 185);

    win_player_control(v, 3, 3500.0);
    ULONGLONG wait_start = GetTickCount64();
    while (!v->failed && GetTickCount64() - wait_start < 2300) {
      pump_gated(v, streaming_mp4, open, gate_lo, gate_hi, gate_open, 32768, req_logged);
      Sleep(10);
    }
    if (v->failed || !v->player->seeking) log_stream_diag(v, "wait seek delay", open.size());
    CHECK(!v->failed && v->player->seeking && fabs(v->pos - 3500.0) < 1.0);

    gate_open = true;
    t0 = GetTickCount64();
    while ((v->player->seeking || v->player->has_pending_seek || v->player->engine->IsSeeking()) && !v->failed &&
           GetTickCount64() - t0 < 15000) {
      pump_gated(v, streaming_mp4, open, gate_lo, gate_hi, gate_open, 65536, req_logged);
      Sleep(5);
    }
    if (v->failed || v->player->seeking) log_stream_diag(v, "wait seek land", open.size());
    CHECK(!v->failed && !v->player->seeking && fabs(v->pos - 3500.0) < 100.0);
    int seek_red = red_at(v, 60, 12);
    CHECK(seek_red >= 0 && seek_red < 150);
    CHECK(!win_player_pacer_thread);

    views.erase(v->vid);
    v->closed = true;
    win_player_close(v);
    delete v;
    pump_ui(NULL, NULL, 0, 0);
    CHECK(!win_player_pacer_thread);
  }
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
