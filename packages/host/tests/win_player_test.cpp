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
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <dcomp.h>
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

struct View {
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

static void outside(View *, int) {}
static void stood(View *) {}
static void tell(View *v, int state) {
  if (state > 0) v->told = true;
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

extern "C" {
void mb_host_request_frame(void) {}
void *mb_render_device(void) { return NULL; }
void *mb_render_context(void) { return NULL; }
void *mb_render_dcomp(void) { return NULL; }
void mb_render_commit_soon(void) {}
void mb_app_call(void (*fn)(void *), void *arg) {
  EnterCriticalSection(&g_call_mu);
  g_calls.push_back({fn, arg});
  LeaveCriticalSection(&g_call_mu);
}
}

#include "win_player.h"

static int g_failed = 0;
#define CHECK(c)                                                         \
  do {                                                                   \
    if (!(c)) {                                                          \
      printf("%s:%d: FAILED: %s\n", __FILE__, __LINE__, #c);             \
      fflush(stdout);                                                    \
      g_failed = 1;                                                      \
    }                                                                    \
  } while (0)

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
    pc.fn(pc.arg);
  }
  MSG msg = {};
  while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  if (v && file_bytes) {
    double req_out[2] = {};
    for (int rid = win_player_read_next(v, req_out); rid > 0; rid = win_player_read_next(v, req_out)) {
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
  for (int rid = win_player_read_next(v, req_out); rid > 0; rid = win_player_read_next(v, req_out)) {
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

static bool decode_png_center_rgb(const std::vector<uint8_t> &png, int &w_out, int &h_out, uint8_t &r, uint8_t &g,
                                  uint8_t &b) {
  ComPtr<IWICImagingFactory> wic;
  ComPtr<IWICStream> st;
  ComPtr<IWICBitmapDecoder> dec;
  ComPtr<IWICBitmapFrameDecode> frame;
  ComPtr<IWICBitmapSource> conv;
  UINT w = 0, h = 0;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ||
      FAILED(wic->CreateStream(&st)) ||
      FAILED(st->InitializeFromMemory(const_cast<BYTE *>(png.data()), (DWORD)png.size())) ||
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

    std::wstring frames = win_mp4_parse_frames(cache);
    CHECK(frames == L"0.000,100.000,200.000,300.000,400.000,500.000,600.000,700.000,800.000,900.000");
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
      std::wstring f = win_mp4_parse_frames(c);
      c->close();
      c->release();
      if (expected_count == 0) {
        CHECK(f.empty());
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
    };
    check_frames_file("packages/host/tests/fixtures/playcheck-av1.mp4", 50);
    check_frames_file("packages/host/tests/fixtures/playcheck-bframes.mp4", 20);
    check_frames_file("packages/host/tests/fixtures/playcheck.webm", 0);
  }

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
    CHECK(v->frames == L"0.000,100.000,200.000,300.000,400.000,500.000,600.000,700.000,800.000,900.000");

    // Play to end (op 1)
    win_player_control(v, 1, 0.0);
    t0 = GetTickCount64();
    while (!v->ended && !v->failed && GetTickCount64() - t0 < 15000) {
      pump_ui(v, &mp4, (double)mp4.size(), 512);
      Sleep(10);
    }
    CHECK(v->ended == 1 && !v->failed);

    // Grab frame at 500 ms (op 21) and verify decoded PNG is 64x48 red
    grabs.clear();
    win_player_control(v, 21, 500.0);
    t0 = GetTickCount64();
    while (v->still_state == 1 && GetTickCount64() - t0 < 15000) {
      pump_ui(v, &mp4, (double)mp4.size(), 512);
      Sleep(5);
    }
    CHECK(v->still_state == 2 && v->still.size() > 8);
    CHECK(v->still[1] == 'P' && v->still[2] == 'N' && v->still[3] == 'G');
    int gw = 0, gh = 0;
    uint8_t r = 0, g = 0, b = 0;
    CHECK(decode_png_center_rgb(v->still, gw, gh, r, g, b));
    CHECK(gw == 64 && gh == 48);
    CHECK(r > 200 && g < 60 && b < 60);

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
    v->player->cache->start_probe();
    std::vector<PieceRead> open;
    ULONGLONG t0 = GetTickCount64();
    while (!v->ready && !v->failed && GetTickCount64() - t0 < 15000) {
      pump_pieces(v, trailing, open, 512);
      Sleep(5);
    }
    CHECK(v->ready == 1 && !v->failed);
    CHECK(v->vw == 64 && v->vh == 36);
    views.erase(v->vid);
    v->closed = true;
    win_player_close(v);
    delete v;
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
    views.erase(v->vid);
    v->closed = true;
    win_player_close(v);
    delete v;
  }

  if (win_player_mf_started) MFShutdown();
  if (SUCCEEDED(co)) CoUninitialize();
  DeleteCriticalSection(&g_call_mu);

  if (g_failed) return 1;
  printf("win_player_test: OK\n");
  return 0;
}
