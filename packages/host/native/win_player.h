// Native Windows video and audio player (host_native.pion's view_*, kind 1): Microsoft Media Foundation
// (IMFMediaEngine in frame-server mode + IMFSourceReader for off-player frame grabs + native MP4/MOV sample-table
// parser for frame timestamps), with zero WebView2 dependency.
//
// Video frames are presented onto the view's DirectComposition visual (`v->content`) through a composition
// IDXGISwapChain1 stretched to the view's placed rectangle (matching win_stream.cpp). On hardware GPUs with D3D11
// video support, IMFMediaEngine uses IMFDXGIDeviceManager and transfers frames directly into the swap-chain backbuffer
// on the GPU; on WARP or GPUs without video support, it runs in software frame-server mode into a WIC BGRA bitmap and
// uploads to the swap chain. While paused or hidden, no video tick timer runs (zero idle GPU work).
//
// Bytes arrive solely through the app's view_read_next / view_read_answer protocol into a shared per-player
// WinMediaCache (byte-exact cached range tracking; the bytes are held in memory until a thread of its own has written them
// to a temporary FILE_FLAG_DELETE_ON_CLOSE file, and for good where that cannot be). The player's IMFMediaEngine stream, grab_frame's IMFSourceReader stream, and the MP4 sample-table parser
// all share this cache so bytes already delivered by the app are never fetched twice.
//
// Threads: each player has a thread, a Direct3D device and a swap chain of its own, and a View only that thread knows;
// every engine call and Present is made there (win_player_thread.h). The UI thread has the window's View, the visual
// the swap chain hangs in and the mb_host_view_* entry points: it hands over what is asked and reads what the player
// last said, and waits for neither. Media Foundation callbacks (IMFMediaEngineNotify) and background threadpool workers
// (grab_frame, MP4 frame-table scan) hand their results to the player's thread. An engine is made and given its source
// on one of a few threads for that, then handed over whole (WinEngineOpen): one thread has it at a time. One let go of
// is shut down on one of a few others (win_player_end_engine). No one waits for either. A player with no thread of its
// own (win_player_threaded off) runs on the UI thread. Included by win_views.cpp.
//
// With no sound output, Media Foundation opens clips with a sound track one after another, about 2.15 s each: as it
// makes the audio renderer, its thread sleeps and tries again (10 silent clips open in 0.1 s). Neither
// MF_MEDIA_ENGINE_FORCEMUTE nor deselecting the sound's stream once the metadata is loaded avoids it, and Shutdown of
// an engine still opening waits for it too. Not measured with a sound output.
#pragma once

#include <audioclient.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfmediaengine.h>
#include <mfreadwrite.h>
#include <mmdeviceapi.h>
#include <atomic>
#include <functional>
#include <memory>

#ifdef MB_WIN_PLAYER_TEST  // the test times the calls that can hold the UI thread and names a slow one
#define WIN_PLAYER_CALL(view, name, call) ([&] { WinPlayerTestCall timed(view, name); return call; }())
#define WIN_PLAYER_VSYNC(vid) (win_player_test_vsync(vid) ? S_OK : DwmFlush())
#define WIN_PLAYER_MAKE_DEVICE(call) (win_player_test_no_device() ? E_FAIL : call)
#else
#define WIN_PLAYER_CALL(view, name, call) (call)
#define WIN_PLAYER_VSYNC(vid) DwmFlush()
#define WIN_PLAYER_MAKE_DEVICE(call) (call)
#endif

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "dxgi.lib")

static inline size_t win_min_sz(size_t a, size_t b) { return a < b ? a : b; }
static inline uint64_t win_min_u64(uint64_t a, uint64_t b) { return a < b ? a : b; }

static DWORD win_player_ui_tid = 0;
struct WinPlayerThread;
static thread_local WinPlayerThread *win_player_here = NULL;  // the player whose own thread this is
// What a player on a thread of its own has of its own, and one on the UI thread has of the window's (win_player_thread.h).
static ID3D11Device *win_player_device(void);
static ID3D11DeviceContext *win_player_context(void);
static std::shared_ptr<WinPlayerThread> win_player_home(void);  // win_player_here, or none
static bool win_player_post(const std::shared_ptr<WinPlayerThread> &home, void (*fn)(void *), void *arg);
// Neither thread waits for bytes: not the UI's, nor a player's own.
static bool win_player_never_waits(void) {
  return win_player_here || (win_player_ui_tid && GetCurrentThreadId() == win_player_ui_tid);
}
static bool win_player_mf_started = false;
// Never destroyed: at the process's end or a DLL's, that would be a COM call under the loader lock.
struct WinPlayerDxgi {
  ComPtr<IMFDXGIDeviceManager> mgr;
  UINT token = 0;
  int state = 0;  // 0 unchecked, 1 available, -1 software-only
};
static WinPlayerDxgi &win_player_dxgi_ui = *new WinPlayerDxgi;  // of the window's device
static WinPlayerDxgi &win_player_dxgi(void);
static HANDLE win_player_pacer_stop = NULL;
static HANDLE win_player_pacer_thread = NULL;
static volatile LONG win_player_tick_pending = 0;

static bool win_player_ensure_mf(void) {
  if (!win_player_ui_tid) win_player_ui_tid = GetCurrentThreadId();
  if (win_player_mf_started) return true;
  if (SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET))) {
    win_player_mf_started = true;
    // Engines are made on threads that end: the apartment they are made in must not end with them.
    CO_MTA_USAGE_COOKIE cookie;
    CoIncrementMTAUsage(&cookie);
    return true;
  }
  return false;
}

// Detect whether the D3D11 device is a hardware GPU with video support (not WARP).
static IMFDXGIDeviceManager *win_player_get_dxgi_manager(void) {
  WinPlayerDxgi &x = win_player_dxgi();
  if (x.state != 0) return x.state > 0 ? x.mgr.Get() : NULL;
  ID3D11Device *dev = win_player_device();
  if (!dev) {
    x.state = -1;
    return NULL;
  }
  ComPtr<ID3D11VideoDevice> vdev;
  ComPtr<IDXGIDevice> xdev;
  ComPtr<IDXGIAdapter> adapter;
  DXGI_ADAPTER_DESC desc = {};
  if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&vdev))) || FAILED(dev->QueryInterface(IID_PPV_ARGS(&xdev))) ||
      FAILED(xdev->GetAdapter(&adapter)) || FAILED(adapter->GetDesc(&desc)) ||
      (desc.VendorId == 0x1414 && desc.DeviceId == 0x008c)) {
    x.state = -1;
    return NULL;
  }
  ComPtr<ID3D10Multithread> mt;
  if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&mt)))) mt->SetMultithreadProtected(TRUE);
  if (x.mgr) {
    // Reuse the existing IMFDXGIDeviceManager so already-created IMFMediaEngine instances receive ResetDevice()
    // onto the rebuilt D3D11 device instead of remaining bound to the lost device.
    if (FAILED(x.mgr->ResetDevice(dev, x.token))) {
      x.state = -1;
      return NULL;
    }
    x.state = 1;
    return x.mgr.Get();
  }
  UINT token = 0;
  ComPtr<IMFDXGIDeviceManager> mgr;
  if (FAILED(MFCreateDXGIDeviceManager(&token, &mgr)) || FAILED(mgr->ResetDevice(dev, token))) {
    x.state = -1;
    return NULL;
  }
  x.mgr = mgr;
  x.token = token;
  x.state = 1;
  return x.mgr.Get();
}

// Check at engine creation. A missing default endpoint may be back for the next player.
static bool win_player_has_audio_device(void) {
  ComPtr<IMMDeviceEnumerator> en;
  ComPtr<IMMDevice> dev;
  return SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_ALL, IID_PPV_ARGS(&en))) &&
         SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eMultimedia, &dev)) && dev;
}

static std::wstring win_player_url_for_mime(const std::wstring &mime) {
  auto eq = [&](const wchar_t *m) { return _wcsicmp(mime.c_str(), m) == 0; };
  if (eq(L"video/quicktime")) return L"file:///media.mov";
  if (eq(L"video/webm")) return L"file:///media.webm";
  if (eq(L"video/ogg")) return L"file:///media.ogv";
  if (eq(L"video/3gpp")) return L"file:///media.3gp";
  if (eq(L"video/3gpp2")) return L"file:///media.3g2";
  if (eq(L"audio/mpeg")) return L"file:///media.mp3";
  if (eq(L"audio/mp4")) return L"file:///media.m4a";
  if (eq(L"audio/aac")) return L"file:///media.aac";
  if (eq(L"audio/wav") || eq(L"audio/x-wav")) return L"file:///media.wav";
  if (eq(L"audio/ogg")) return L"file:///media.ogg";
  if (eq(L"audio/flac")) return L"file:///media.flac";
  return L"file:///media.mp4";
}

// ---------------------------------------------------------------------------
// Shared per-player byte cache (backs IMFByteStream, IMFSourceReader grab, and MP4 frame-table parser)

struct WinReadOp : IUnknown {
  volatile LONG ref = 1;
  ULONG cb_read = 0;
  HRESULT hr = S_OK;
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **ppv) override {
    if (!ppv) return E_POINTER;
    if (iid == __uuidof(IUnknown)) {
      *ppv = static_cast<IUnknown *>(this);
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
};

// A few threads for what can take long and no one waits for: the UI thread hands it over. Each ends after `linger` ms
// with nothing to do. Never destroyed (win_player_dxgi_ui).
struct WinPlayerThreads {
  const int most;
  const DWORD linger;
  SRWLOCK lock = SRWLOCK_INIT;  // the rest
  CONDITION_VARIABLE more = CONDITION_VARIABLE_INIT;
  std::deque<std::function<void()>> work;
  int threads = 0, idle = 0;

  WinPlayerThreads(int n, DWORD ms) : most(n), linger(ms) {}

  // False when there is no thread and none can be made: the work then waits for the next that is handed over (`keep`),
  // or is forgotten.
  bool run(std::function<void()> job, bool keep, bool first = false) {
    AcquireSRWLockExclusive(&lock);
    if (first) work.push_front(std::move(job));
    else work.push_back(std::move(job));
    HMODULE module = NULL;  // a host's DLL stays loaded until the thread is over
    if ((size_t)idle >= work.size()) {
      WakeConditionVariable(&more);
    } else if (threads < most && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)&proc, &module)) {
      auto *arg = new std::pair<WinPlayerThreads *, HMODULE>(this, module);
      HANDLE thread = CreateThread(NULL, 0, proc, arg, 0, NULL);
      if (thread) {
        ++threads;
        CloseHandle(thread);
      } else {
        delete arg;
        FreeLibrary(module);
      }
    }
    bool ok = threads > 0;
    std::function<void()> dropped;
    if (!ok && !keep) {
      dropped.swap(first ? work.front() : work.back());
      if (first) work.pop_front();
      else work.pop_back();
    }
    ReleaseSRWLockExclusive(&lock);
    return ok;
  }

  static DWORD WINAPI proc(LPVOID arg) {
    WinPlayerThreads *t = ((std::pair<WinPlayerThreads *, HMODULE> *)arg)->first;
    HMODULE module = ((std::pair<WinPlayerThreads *, HMODULE> *)arg)->second;
    delete (std::pair<WinPlayerThreads *, HMODULE> *)arg;
    HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    AcquireSRWLockExclusive(&t->lock);
    for (;;) {
      if (t->work.empty() && t->linger) {
        ++t->idle;
        SleepConditionVariableSRW(&t->more, &t->lock, t->linger, 0);
        --t->idle;
      }
      if (t->work.empty()) break;
      std::function<void()> job = std::move(t->work.front());
      t->work.pop_front();
      ReleaseSRWLockExclusive(&t->lock);
      job();
      job = nullptr;  // what it holds goes here, not under the lock
      AcquireSRWLockExclusive(&t->lock);
    }
    --t->threads;
    ReleaseSRWLockExclusive(&t->lock);
    if (SUCCEEDED(co)) CoUninitialize();
    FreeLibraryAndExitThread(module, 0);
  }
};

// Every player's reads and writes of its temporary file.
static WinPlayerThreads &win_player_disk = *new WinPlayerThreads(2, 2000);

typedef std::vector<std::pair<uint64_t, uint64_t>> WinRanges;  // sorted, disjoint [a, b)

static void win_ranges_add(WinRanges &ranges, uint64_t a, uint64_t b) {
  if (b <= a) return;
  WinRanges out;
  out.reserve(ranges.size() + 1);
  bool placed = false;
  for (auto &r : ranges) {
    if (r.second < a) {
      out.push_back(r);
    } else if (b < r.first) {
      if (!placed) {
        out.push_back({a, b});
        placed = true;
      }
      out.push_back(r);
    } else {
      if (r.first < a) a = r.first;
      if (r.second > b) b = r.second;
    }
  }
  if (!placed) out.push_back({a, b});
  ranges.swap(out);
}

// Where the range holding `off` ends, or, with none (false), where the next one starts (UINT64_MAX).
static bool win_ranges_at(const WinRanges &ranges, uint64_t off, uint64_t &stop) {
  stop = UINT64_MAX;
  for (auto &r : ranges) {
    if (r.second <= off) continue;
    stop = r.first <= off ? r.second : r.first;
    return r.first <= off;
  }
  return false;
}

// A player's temporary file, gone with its last user. Any thread but the UI's may read and write it, at the same time.
struct WinDiskFile {
  HANDLE h = INVALID_HANDLE_VALUE;

  WinDiskFile() {
    wchar_t dir[MAX_PATH + 1], path[MAX_PATH + 1];
    if (!GetTempPathW(MAX_PATH, dir) || !GetTempFileNameW(dir, L"mbv", 0, path)) return;
    h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, CREATE_ALWAYS,
                    FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE | FILE_FLAG_OVERLAPPED, NULL);
    if (h == INVALID_HANDLE_VALUE) DeleteFileW(path);
  }
  ~WinDiskFile() {
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
  }
  WinDiskFile(const WinDiskFile &) = delete;
  WinDiskFile &operator=(const WinDiskFile &) = delete;

  bool transfer(bool write, uint64_t off, uint8_t *bytes, size_t n) {
#ifdef MB_WIN_PLAYER_TEST
    if (!win_player_test_disk(write)) return false;
#endif
    HANDLE done = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!done) return false;
    while (n > 0) {
      DWORD ask = (DWORD)win_min_sz(n, 64u * 1024u * 1024u), got = 0;
      OVERLAPPED at = {};
      at.Offset = (DWORD)off;
      at.OffsetHigh = (DWORD)(off >> 32);
      at.hEvent = done;
      BOOL ok = write ? WriteFile(h, bytes, ask, NULL, &at) : ReadFile(h, bytes, ask, NULL, &at);
      if (!ok && GetLastError() != ERROR_IO_PENDING) break;
      if (!GetOverlappedResult(h, &at, &got, TRUE) || got == 0) break;
      off += got;
      bytes += got;
      n -= got;
    }
    CloseHandle(done);
    return n == 0;
  }
};

class WinByteStream;

struct WinMediaCache {
  static const uint64_t kChunk = 256 * 1024;
  // Playback streams pull large contiguous pieces, like the Apple hosts: a miss asks for kStreamChunk at once and
  // read-ahead keeps up to kMaxStreamInFlight of them over the next kReadAhead bytes of each window (the demuxer's
  // position, and each track's playhead), with one more slot when audio is stored apart from video.
  static const uint64_t kMaxChunk = 4 * 1024 * 1024;
  static const uint64_t kStreamChunk = 2 * 1024 * 1024;
  static const uint64_t kReadAhead = 8 * 1024 * 1024;
  static const int kMaxStreamInFlight = 2;
  static const int kMaxOwnerInFlight = 3;
  // The bytes come to memory, in pages, and are written to the file from there (win_player_disk). A page once written
  // is kept while it is among the last kKeepWritten. A disk slower than the app: no more is asked for than makes
  // kMaxUnwritten with what is not written yet. No file, or no more room on its disk: everything stays in memory, and
  // more than kMaxNoFile is a failure.
  static const uint64_t kPageBytes = 64 * 1024;
  static const uint64_t kKeepWritten = 4 * 1024 * 1024;
  static const uint64_t kMaxUnwritten = 32 * 1024 * 1024;
  static const uint64_t kMaxNoFile = 256 * 1024 * 1024;

  struct Page {
    std::unique_ptr<uint8_t[]> bytes{new uint8_t[kPageBytes]};
    WinRanges valid, dirty;  // held, and of those not written yet (offsets in the media)
    bool writing = false;
    uint64_t used = 0;
    bool written() const { return !writing && dirty.empty(); }
  };

  // Bytes of a read that only the file has.
  struct DiskPart {
    uint64_t off;
    uint8_t *to;
    size_t n;
  };
  struct DiskRead {
    std::shared_ptr<WinDiskFile> file;
    std::vector<DiskPart> parts;
    bool run() {
      for (DiskPart &d : parts)
        if (!file || !file->transfer(false, d.off, d.to, d.n)) return false;
      return true;
    }
  };

  struct AppRead {
    int rid = 0;
    uint64_t start = 0;
    uint64_t len = 0;
    uint64_t cursor = 0;
    bool asked = false;
    // The probe only needs the length. Streams own their read-ahead until a seek or close.
    bool probe = false;
    std::vector<WinByteStream *> readers;  // NULL is the MP4 parser

    void join(WinByteStream *owner, bool for_length) {
      if (for_length) probe = true;
      else if (std::find(readers.begin(), readers.end(), owner) == readers.end()) readers.push_back(owner);
    }
  };

  struct PendingAsync {
    WinByteStream *owner = NULL;  // non-owning; cleared when stream closes
    BYTE *pb = NULL;
    ULONG cb = 0;
    uint64_t off = 0;
    ComPtr<WinReadOp> op;
    ComPtr<IMFAsyncResult> result;
  };

  // A read to answer once mu is let go of, with what only the file has of it.
  struct ReadyRead {
    ComPtr<IMFAsyncResult> result;
    DiskRead rest;
  };

  volatile LONG ref = 1;
  int vid = 0;
  std::shared_ptr<WinPlayerThread> home;  // its player's thread (none: the UI's); set before anyone else has it
  CRITICAL_SECTION mu;
  CONDITION_VARIABLE cv;
  std::shared_ptr<WinDiskFile> file;  // made by the first write
  std::map<uint64_t, std::shared_ptr<Page>> pages;
  uint64_t page_clock = 0;
  WinRanges on_disk;
  WinRanges ranges;  // cached: in memory, on disk or both
  bool no_file = false;
  bool storing = false;  // store() is under way or on its way
  bool short_of_room = false;  // a read was not asked for: kMaxUnwritten
  bool ui_missed = false;  // a thread that never waits wanted bytes only the file has
  int64_t total = -1;  // -1 unknown
  double given = 0;
  bool failed = false;
  bool closed = false;
  bool notify_pending = false;
  bool io_check_pending = false;
  int next_rid = 0;
  std::map<int, AppRead> active_reads;
  std::deque<int> unread_rids;
  std::vector<PendingAsync> pending_async;

  explicit WinMediaCache(int view_id) : vid(view_id) {
    InitializeCriticalSection(&mu);
    InitializeConditionVariable(&cv);
  }

  ~WinMediaCache() {
    let_go_of_file();
    DeleteCriticalSection(&mu);
  }

  void add_ref() { InterlockedIncrement(&ref); }
  void release() {
    if (InterlockedDecrement(&ref) == 0) delete this;
  }

  // The file is closed, and so deleted, by the last to use it, never on the UI thread.
  void let_go_of_file() {
    if (file) win_player_disk.run([last = std::move(file)] {}, false);
    file.reset();
  }

  // (under mu) merge [a, b) into sorted disjoint ranges
  void add_range_locked(uint64_t a, uint64_t b) { win_ranges_add(ranges, a, b); }

  // (under mu) end of contiguous cached region starting at `off` (returns `off` if `off` is not cached)
  uint64_t cached_end_locked(uint64_t off) const {
    if (total >= 0 && (int64_t)off >= total) return off;
    for (auto &r : ranges) {
      if (r.first <= off && off < r.second) {
        uint64_t end = r.second;
        if (total >= 0 && (int64_t)end > total) end = (uint64_t)total;
        return end;
      }
      if (r.first > off) break;
    }
    return off;
  }

  // (under mu) whether a read of `cb` bytes at `off` can be answered now: all of it is cached, or what is cached
  // runs to the end of the media. Media Foundation's MP4 source takes a short read as the end of the stream, so a
  // read of bytes still arriving must wait for them. `end` is where the cached run from `off` stops.
  bool whole_locked(uint64_t off, ULONG cb, uint64_t &end) const {
    end = cached_end_locked(off);
    if (end <= off) return false;
    return end >= off + cb || (total >= 0 && (int64_t)end >= total);
  }

  // (under mu) take bytes at `off`: to memory, and on their way to the file. False: more than can be held.
  bool write_store_locked(uint64_t off, const uint8_t *data, size_t n) {
    while (n > 0) {
      uint64_t start = off / kPageBytes * kPageBytes;
      size_t take = win_min_sz(n, (size_t)(start + kPageBytes - off));
      std::shared_ptr<Page> &page = pages[start];
      if (!page) page = std::make_shared<Page>();
      memcpy(page->bytes.get() + (off - start), data, take);
      win_ranges_add(page->valid, off, off + take);
      win_ranges_add(page->dirty, off, off + take);
      page->used = ++page_clock;
      off += take;
      data += take;
      n -= take;
    }
    if (!no_file && !storing && !closed) {
      storing = true;
      add_ref();
      if (!win_player_disk.run([this] { store(); }, false)) {
        storing = false;
        no_file = true;
        InterlockedDecrement(&ref);  // the caller has one
      }
    }
    return !no_file || pages.size() * kPageBytes <= kMaxNoFile;
  }

  // (under mu) read bytes at `off` (caller verified [off, off+n) is cached): what memory has is copied, the rest is
  // for `rest` to read, not under mu and not on the UI thread.
  void read_store_locked(uint64_t off, uint8_t *dst, size_t n, DiskRead &rest) {
    while (n > 0) {
      uint64_t start = off / kPageBytes * kPageBytes, stop = start + kPageBytes;
      auto it = pages.find(start);
      bool held = false;
      if (it != pages.end()) {
        uint64_t to = 0;
        held = win_ranges_at(it->second->valid, off, to);
        stop = win_min_u64(stop, to);
      }
      size_t take = (size_t)win_min_u64(n, stop - off);
      if (held) {
        memcpy(dst, it->second->bytes.get() + (off - start), take);
        it->second->used = ++page_clock;
      } else if (!rest.parts.empty() && rest.parts.back().off + rest.parts.back().n == off) {
        rest.parts.back().n += take;
      } else {
        rest.parts.push_back({off, dst, take});
      }
      off += take;
      dst += take;
      n -= take;
    }
    if (!rest.parts.empty()) rest.file = file;
  }

  // (under mu) how much more may be asked for. Less than anyone needs only while something waits to be written: store()
  // asks again for what was refused.
  uint64_t room_locked() const {
    uint64_t held = 0;
    for (auto &kv : pages) held += kv.second->written() ? 0 : kPageBytes;
    if (no_file || !held) return UINT64_MAX;
    for (auto &kv : active_reads) {
      const AppRead &r = kv.second;
      if (r.cursor < r.start + r.len) held += r.start + r.len - r.cursor;
    }
    return held < kMaxUnwritten ? kMaxUnwritten - held : 0;
  }

  // (under mu) let go of written pages, the longest unused first, down to kKeepWritten.
  void forget_pages_locked() {
    size_t written = 0;
    for (auto &kv : pages) written += kv.second->written();
    for (; written * kPageBytes > kKeepWritten; --written) {
      auto oldest = pages.end();
      for (auto it = pages.begin(); it != pages.end(); ++it)
        if (it->second->written() && (oldest == pages.end() || it->second->used < oldest->second->used)) oldest = it;
      pages.erase(oldest);
    }
  }

  // On win_player_disk: writes what is not written yet, one page at a time and none of it under mu, then lets another
  // player's bytes go first.
  void store() {
    for (int i = 0; i < 32; ++i) {
      std::shared_ptr<Page> page;
      WinRanges parts;
      EnterCriticalSection(&mu);
      if (!closed && !no_file) {
        for (auto &kv : pages) {
          if (kv.second->dirty.empty()) continue;
          page = kv.second;
          break;
        }
      }
      if (!page) {
        storing = false;
        LeaveCriticalSection(&mu);
        release();
        return;
      }
      parts.swap(page->dirty);
      page->writing = true;
      std::shared_ptr<WinDiskFile> to = file;
      LeaveCriticalSection(&mu);
      if (!to) to = std::make_shared<WinDiskFile>();
      bool ok = to->h != INVALID_HANDLE_VALUE;
      for (auto &part : parts)
        ok = ok && to->transfer(true, part.first, page->bytes.get() + part.first % kPageBytes, (size_t)(part.second - part.first));
      bool notify = false, check = false;
      EnterCriticalSection(&mu);
      page->writing = false;
      if (ok) {
        if (!closed) file = to;
        for (auto &part : parts) win_ranges_add(on_disk, part.first, part.second);
        forget_pages_locked();
      } else {
        for (auto &part : parts) win_ranges_add(page->dirty, part.first, part.second);
        no_file = true;
        vlog("view %d: its temporary file cannot be written, its media stays in memory", vid);
      }
      if (short_of_room && !closed && room_locked() >= kMaxChunk) {
        short_of_room = false;
        notify = ask_waiting_locked();
        check = !io_check_pending;
        io_check_pending = true;
        WakeAllConditionVariable(&cv);
      }
      LeaveCriticalSection(&mu);
      if (notify) schedule_notify();
      if (check) schedule_io_check();
    }
    win_player_disk.run([this] { store(); }, true);
  }

  // (under mu) ask for what waiting reads still lack. True: the UI needs notification.
  bool ask_waiting_locked();
  // Answers a read whose bytes the file has some of.
  static void finish_read(ComPtr<IMFAsyncResult> result, DiskRead rest);

  static void notify_ui_cb(void *arg);
  static void io_check_ui_cb(void *arg);

  bool read_cached_only(uint64_t off, uint8_t *dst, size_t n) {
    if (n == 0) return true;
    if (!dst || (uint64_t)n > UINT64_MAX - off) return false;
    EnterCriticalSection(&mu);
    DiskRead rest;
    bool ok = !closed && !failed && cached_end_locked(off) >= off + (uint64_t)n;
    if (ok) read_store_locked(off, dst, n, rest);
    if (ok && !rest.parts.empty() && win_player_never_waits()) {
      ui_missed = true;
      ok = false;
    }
    LeaveCriticalSection(&mu);
    return ok && rest.run();
  }

  void schedule_io_check() {
    add_ref();
    if (win_player_post(home, io_check_ui_cb, this)) return;
    EnterCriticalSection(&mu);
    io_check_pending = false;
    LeaveCriticalSection(&mu);
    release();
  }

  // (under mu) ensure an active read covers `off`, and return true if UI needs notification
  bool ensure_read_locked(uint64_t off, uint64_t want_hint, WinByteStream *owner = NULL, bool for_length = false) {
    if (closed || failed || (total >= 0 && off >= (uint64_t)total)) return false;
    uint64_t len = win_min_u64(want_hint > kChunk ? want_hint : kChunk, kMaxChunk);
    if (total >= 0) len = win_min_u64(len, (uint64_t)total - off);
    for (auto &range : ranges) {
      if (range.second <= off) continue;
      if (range.first <= off) return false;
      len = win_min_u64(len, range.first - off);
      break;
    }
    for (auto &kv : active_reads) {
      AppRead &r = kv.second;
      if (r.start + r.len <= off) continue;
      // The request may span another reader's gap, even when it starts before that gap.
      if (r.start < off + want_hint && (!for_length || r.start == 0)) r.join(owner, for_length);
      len = r.start <= off ? 0 : win_min_u64(len, r.start - off);
    }
    if (len == 0) return false;
    if (!for_length && len > room_locked()) {
      short_of_room = true;
      return false;
    }
    AppRead r;
    r.rid = ++next_rid;
    r.start = off;
    r.len = len;
    r.cursor = off;
    r.join(owner, for_length);
    unread_rids.push_back(r.rid);
    active_reads[r.rid] = std::move(r);
    if (!notify_pending) {
      notify_pending = true;
      return true;
    }
    return false;
  }

  void schedule_notify() {
    add_ref();
    if (mb_app_call(notify_ui_cb, this)) return;
    if (GetCurrentThreadId() == win_player_ui_tid) {
      notify_ui_cb(this);  // already on the UI thread; this also releases the posted reference
      return;
    }
    // A worker cannot enter the view. Fail reads that would otherwise sleep forever, but a lost
    // cancellation alone must not poison other streams whose requests already reached the app.
    std::vector<ReadyRead> ready;
    EnterCriticalSection(&mu);
    notify_pending = false;
    bool stranded = std::any_of(active_reads.begin(), active_reads.end(),
                                [](const auto &kv) { return !kv.second.asked; });
    if (stranded) {
      failed = true;
      active_reads.clear();
      unread_rids.clear();
      collect_ready_async_locked(ready);
    }
    LeaveCriticalSection(&mu);
    WakeAllConditionVariable(&cv);
    invoke_ready(ready);
    release();
  }

  void start_probe() {
    bool notify = false;
    EnterCriticalSection(&mu);
    notify = ensure_read_locked(0, kChunk, NULL, true);
    LeaveCriticalSection(&mu);
    if (notify) schedule_notify();
  }

  // Pump pending async reads that can now be completed (returns list to invoke outside lock).
  void collect_ready_async_locked(std::vector<ReadyRead> &ready_results);
  void update_io_blocked_locked(WinByteStream *owner);
  bool stream_blocked_io(WinByteStream *owner, ULONGLONG *blocked_ms_out = NULL, uint64_t *blocked_off_out = NULL,
                         uint64_t *blocked_end_out = NULL, bool *recent_blocked_out = NULL);
  bool prefetch_ahead_locked(WinByteStream *owner, uint64_t from_off);
  bool prefetch_play_locked(WinByteStream *owner);
  bool prune_owner_locked(WinByteStream *owner, uint64_t from_off);

  void invoke_ready(std::vector<ReadyRead> &ready_results) {
    for (auto &ready : ready_results) finish_read(ready.result, std::move(ready.rest));
  }

  void close() {
    std::vector<ReadyRead> to_invoke;
    std::vector<WinByteStream *> affected;
    EnterCriticalSection(&mu);
    closed = true;
    for (auto &pa : pending_async) {
      if (pa.owner && std::find(affected.begin(), affected.end(), pa.owner) == affected.end())
        affected.push_back(pa.owner);
      pa.op->cb_read = 0;
      pa.op->hr = MF_E_OPERATION_CANCELLED;
      pa.result->SetStatus(pa.op->hr);
      to_invoke.push_back({pa.result, {}});
    }
    pending_async.clear();
    for (WinByteStream *o : affected) update_io_blocked_locked(o);
    active_reads.clear();
    unread_rids.clear();
    pages.clear();  // written or not
    let_go_of_file();
    LeaveCriticalSection(&mu);
    WakeAllConditionVariable(&cv);
    invoke_ready(to_invoke);
  }

  // Cancel the owner's pending reads, and leave the app reads it alone waits for. A seek of a streaming owner keeps
  // (`keep_covering`) the app reads that hold `keep_off` or start in the read-ahead after it: a short jump must not tear
  // down a 2 MB piece already arriving for the new position.
  bool cancel_owner_locked(WinByteStream *owner, std::vector<ReadyRead> &to_invoke,
                           bool keep_covering = false, uint64_t keep_off = 0) {
    for (auto it = pending_async.begin(); it != pending_async.end();) {
      if (it->owner == owner) {
        it->op->cb_read = 0;
        it->op->hr = MF_E_OPERATION_CANCELLED;
        it->result->SetStatus(it->op->hr);
        to_invoke.push_back({it->result, {}});
        it = pending_async.erase(it);
      } else {
        ++it;
      }
    }
    update_io_blocked_locked(owner);
    bool notify = false;
    for (auto it = active_reads.begin(); it != active_reads.end();) {
      AppRead &r = it->second;
      auto reader = std::find(r.readers.begin(), r.readers.end(), owner);
      if (reader == r.readers.end()) {
        ++it;
        continue;
      }
      if (keep_covering && r.start + r.len > keep_off && r.start < keep_off + kReadAhead) {
        ++it;
        continue;
      }
      if (drop_reader_locked(it, owner)) notify = true;
    }
    return notify;
  }

  // (under mu) take `owner` off the app read at `it` and advance `it`. A read nobody else waits for (and not the probe
  // still telling the length) is dropped, and if the app was already asked it is told to stop (-rid). Returns true if
  // the UI needs a notification.
  bool drop_reader_locked(std::map<int, AppRead>::iterator &it, WinByteStream *owner) {
    AppRead &r = it->second;
    auto reader = std::find(r.readers.begin(), r.readers.end(), owner);
    if (reader != r.readers.end()) r.readers.erase(reader);
    if (!r.readers.empty() || (r.probe && total < 0)) {
      ++it;
      return false;
    }
    bool notify = false;
    if (r.asked) {
      unread_rids.push_back(-r.rid);
      if (!notify_pending) {
        notify_pending = true;
        notify = true;
      }
    }
    it = active_reads.erase(it);  // read_next skips unasked ids, answers for this id no longer match
    return notify;
  }

  // Wait on a worker thread until `total` is known (or failed/closed). Returns total >= 0, or -1.
  int64_t wait_total() {
    EnterCriticalSection(&mu);
    if (total < 0 && !closed && !failed) {
      bool notify = ensure_read_locked(0, kChunk, NULL, true);
      LeaveCriticalSection(&mu);
      if (notify) schedule_notify();
      EnterCriticalSection(&mu);
    }
    while (total < 0 && !closed && !failed) SleepConditionVariableCS(&cv, &mu, 200);
    int64_t t = (closed || failed) ? -1 : total;
    LeaveCriticalSection(&mu);
    return t;
  }

  // Synchronous read for worker threads (IMFSourceReader, MP4 parser, or MF worker Read()).
  // The stream epoch is sampled with the starting position, so a seek to the same offset cancels too.
  static bool cancelled_locked(WinByteStream *owner, uint64_t epoch);
  static bool stream_prefetches(WinByteStream *owner);
  void sync_waiter_enter_locked(WinByteStream *owner);
  bool sync_waiter_leave_locked(WinByteStream *owner);
  HRESULT read_sync(uint64_t off, uint8_t *dst, ULONG want, ULONG *out_got, bool fill_all,
                    WinByteStream *owner = NULL, uint64_t epoch = 0) {
    *out_got = 0;
    if (want == 0) return S_OK;
    bool on_ui = win_player_never_waits();
    ULONG total_got = 0;
    bool waiting = false;
    auto finish_wait_locked = [&]() -> bool {
      if (!waiting || !owner) return false;
      waiting = false;
      if (sync_waiter_leave_locked(owner) && !closed && !failed && !io_check_pending) {
        io_check_pending = true;
        return true;
      }
      return false;
    };
    while (total_got < want) {
      uint64_t cur = off + total_got;
      bool notify = false;
      bool io_check = false;
      EnterCriticalSection(&mu);
      if (closed || cancelled_locked(owner, epoch)) {
        io_check = finish_wait_locked();
        LeaveCriticalSection(&mu);
        if (io_check) schedule_io_check();
        return MF_E_OPERATION_CANCELLED;
      }
      if (failed) {
        io_check = finish_wait_locked();
        LeaveCriticalSection(&mu);
        if (io_check) schedule_io_check();
        return E_FAIL;
      }
      if (total >= 0 && (int64_t)cur >= total) {
        io_check = finish_wait_locked();
        LeaveCriticalSection(&mu);
        if (io_check) schedule_io_check();
        break;
      }
      uint64_t end = cached_end_locked(cur);
      if (end > cur) {
        size_t take = (size_t)win_min_u64((uint64_t)(want - total_got), end - cur);
        DiskRead rest;
        read_store_locked(cur, dst + total_got, take, rest);
        io_check = finish_wait_locked();
        LeaveCriticalSection(&mu);
        if (io_check) schedule_io_check();
        if (!rest.parts.empty() && on_ui) {
          if (total_got > 0) break;
          return E_PENDING;
        }
        if (!rest.run()) return E_FAIL;
        total_got += (ULONG)take;
        if (!fill_all) break;
        continue;
      }
      uint64_t hint = (uint64_t)(want - total_got);
      bool stream = stream_prefetches(owner);
      if (stream && hint < kStreamChunk) hint = kStreamChunk;
      notify = ensure_read_locked(cur, hint, owner);
      if (stream && prefetch_ahead_locked(owner, cur)) notify = true;
      if (on_ui) {
        io_check = finish_wait_locked();
        LeaveCriticalSection(&mu);
        if (io_check) schedule_io_check();
        if (notify) schedule_notify();
        if (total_got > 0) break;
        return E_PENDING;
      }
      if (!notify) {
        if (owner && !waiting) {
          sync_waiter_enter_locked(owner);
          waiting = true;
        }
        SleepConditionVariableCS(&cv, &mu, INFINITE);
      }
      LeaveCriticalSection(&mu);
      if (notify) schedule_notify();
    }
    *out_got = total_got;
    return S_OK;
  }
};

// ---------------------------------------------------------------------------
// Custom IMFByteStream + IMFAttributes backed by WinMediaCache

class WinByteStream : public IMFByteStream, public IMFAttributes {
 public:
  WinMediaCache *cache = NULL;
  ComPtr<IMFAttributes> attrs;
  volatile LONG ref = 1;
  uint64_t pos = 0;
  bool stream_closed = false;
  uint64_t epoch = 0;
  int sync_waiters = 0;
  ULONGLONG io_blocked_since = 0;
  ULONGLONG last_io_blocked_ms = 0;  // when a read last waited (or stopped waiting)
  bool allow_prefetch = false;
  // Where the samples at the playhead start (video, audio) once the player knows the sample table: read-ahead keeps a
  // window there too, and a read outside every window is stale. UINT64_MAX: not known.
  uint64_t play_off[2] = {UINT64_MAX, UINT64_MAX};

  WinByteStream(WinMediaCache *c, const std::wstring &mime, const std::wstring &url) : cache(c) {
    cache->add_ref();
    if (SUCCEEDED(MFCreateAttributes(&attrs, 2))) {
      if (!mime.empty()) attrs->SetString(MF_BYTESTREAM_CONTENT_TYPE, mime.c_str());
      if (!url.empty()) attrs->SetString(MF_BYTESTREAM_ORIGIN_NAME, url.c_str());
    }
  }

  // Only the playback stream inherits the probe. Its first read can be fully cached or it
  // can seek straight to the tail, in which case it never joins through ensure_read_locked.
  void take_probe() {
    EnterCriticalSection(&cache->mu);
    for (auto &kv : cache->active_reads) {
      if (kv.second.probe) kv.second.join(this, false);
    }
    LeaveCriticalSection(&cache->mu);
  }

  ~WinByteStream() {
    if (cache) {
      Close();
      cache->release();
      cache = NULL;
    }
  }

  // IUnknown
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **ppv) override {
    if (!ppv) return E_POINTER;
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IMFByteStream)) {
      *ppv = static_cast<IMFByteStream *>(this);
      AddRef();
      return S_OK;
    }
    if (iid == __uuidof(IMFAttributes)) {
      *ppv = static_cast<IMFAttributes *>(this);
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

  // IMFByteStream
  // Never IS_REMOTE: without IMFByteStreamBuffering the engine then throttles the source as a network stream and drops
  // to HAVE_CURRENT_DATA on every read that waits. Bytes still arriving only make seeks slow.
  HRESULT STDMETHODCALLTYPE GetCapabilities(DWORD *pdwCapabilities) override {
    if (!pdwCapabilities) return E_POINTER;
    EnterCriticalSection(&cache->mu);
    bool partial = !(cache->total > 0 && cache->cached_end_locked(0) >= (uint64_t)cache->total);
    LeaveCriticalSection(&cache->mu);
    if (partial) {
      *pdwCapabilities = MFBYTESTREAM_IS_READABLE | MFBYTESTREAM_IS_SEEKABLE | MFBYTESTREAM_HAS_SLOW_SEEK;
    } else {
      *pdwCapabilities = MFBYTESTREAM_IS_READABLE | MFBYTESTREAM_IS_SEEKABLE;
    }
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetLength(QWORD *pqwLength) override {
    if (!pqwLength) return E_POINTER;
    EnterCriticalSection(&cache->mu);
    int64_t t = cache->total;
    LeaveCriticalSection(&cache->mu);
    if (t < 0) return MF_E_BYTESTREAM_UNKNOWN_LENGTH;
    *pqwLength = (QWORD)t;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetLength(QWORD) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetCurrentPosition(QWORD *pqwPosition) override {
    if (!pqwPosition) return E_POINTER;
    EnterCriticalSection(&cache->mu);
    *pqwPosition = pos;
    LeaveCriticalSection(&cache->mu);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetCurrentPosition(QWORD qwPosition) override {
    EnterCriticalSection(&cache->mu);
    if (cache->total >= 0 && qwPosition > (QWORD)cache->total) pos = (uint64_t)cache->total;
    else pos = (uint64_t)qwPosition;
    LeaveCriticalSection(&cache->mu);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE IsEndOfStream(BOOL *pfEndOfStream) override {
    if (!pfEndOfStream) return E_POINTER;
    EnterCriticalSection(&cache->mu);
    *pfEndOfStream = (cache->total >= 0 && (int64_t)pos >= cache->total) ? TRUE : FALSE;
    LeaveCriticalSection(&cache->mu);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Read(BYTE *pb, ULONG cb, ULONG *pcbRead) override {
    if (!pb || !pcbRead) return E_POINTER;
    *pcbRead = 0;
    EnterCriticalSection(&cache->mu);
    if (stream_closed || cache->closed) {
      LeaveCriticalSection(&cache->mu);
      return MF_E_OPERATION_CANCELLED;
    }
    uint64_t cur = pos, started = epoch;
    LeaveCriticalSection(&cache->mu);
    ULONG got = 0;
    HRESULT hr = cache->read_sync(cur, pb, cb, &got, true, this, started);
    bool notify_pf = false;
    EnterCriticalSection(&cache->mu);
    if (cache->closed || epoch != started) hr = MF_E_OPERATION_CANCELLED;
    if (SUCCEEDED(hr)) {
      if (pos == cur) pos = cur + got;
      *pcbRead = got;
      if (allow_prefetch && cache->total > 0 &&
          cache->cached_end_locked(pos) < win_min_u64((uint64_t)cache->total, pos + WinMediaCache::kReadAhead / 2)) {
        notify_pf = cache->prefetch_ahead_locked(this, pos);
      }
    }
    LeaveCriticalSection(&cache->mu);
    if (notify_pf) cache->schedule_notify();
    return hr;
  }
  HRESULT STDMETHODCALLTYPE BeginRead(BYTE *pb, ULONG cb, IMFAsyncCallback *pCallback, IUnknown *punkState) override {
    if (!pb || !pCallback) return E_POINTER;
    ComPtr<WinReadOp> op;
    op.Attach(new WinReadOp());
    ComPtr<IMFAsyncResult> result;
    HRESULT hr = MFCreateAsyncResult(op.Get(), pCallback, punkState, &result);
    if (FAILED(hr)) return hr;

    bool complete_now = false;
    bool notify = false;
    WinMediaCache::DiskRead rest;
    EnterCriticalSection(&cache->mu);
    if (stream_closed || cache->closed) {
      op->cb_read = 0;
      op->hr = MF_E_OPERATION_CANCELLED;
      complete_now = true;
    } else if (cache->failed) {
      op->cb_read = 0;
      op->hr = E_FAIL;
      complete_now = true;
    } else if (cb == 0 || (cache->total >= 0 && (int64_t)pos >= cache->total)) {
      op->cb_read = 0;
      op->hr = S_OK;
      complete_now = true;
    } else {
      uint64_t cur = pos;
      uint64_t end = cache->cached_end_locked(cur);
      if (cache->whole_locked(cur, cb, end)) {
        size_t take = (size_t)win_min_u64((uint64_t)cb, end - cur);
        cache->read_store_locked(cur, pb, take, rest);
        pos = cur + take;
        op->cb_read = (ULONG)take;
        op->hr = S_OK;
        complete_now = true;
        if (allow_prefetch && cache->total > 0 &&
            cache->cached_end_locked(pos) < win_min_u64((uint64_t)cache->total, pos + WinMediaCache::kReadAhead / 2)) {
          notify = cache->prefetch_ahead_locked(this, pos);
        }
      } else {
        // A playback stream's miss asks for a whole stream piece at once and spreads read-ahead behind it.
        uint64_t hint = cur + cb - end;
        if (allow_prefetch && hint < WinMediaCache::kStreamChunk) hint = WinMediaCache::kStreamChunk;
        notify = cache->ensure_read_locked(end, hint, this);
        if (allow_prefetch && cache->prefetch_ahead_locked(this, cur)) notify = true;
        WinMediaCache::PendingAsync pa;
        pa.owner = this;
        pa.pb = pb;
        pa.cb = cb;
        pa.off = cur;
        pa.op = op;
        pa.result = result;
        cache->pending_async.push_back(std::move(pa));
        cache->update_io_blocked_locked(this);
      }
    }
    LeaveCriticalSection(&cache->mu);
    if (notify) cache->schedule_notify();
    if (complete_now) {
      result->SetStatus(op->hr);
      WinMediaCache::finish_read(result, std::move(rest));
    }
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE EndRead(IMFAsyncResult *pResult, ULONG *pcbRead) override {
    if (!pResult || !pcbRead) return E_POINTER;
    *pcbRead = 0;
    ComPtr<IUnknown> unk;
    if (FAILED(pResult->GetObject(&unk)) || !unk) return E_INVALIDARG;
    WinReadOp *op = static_cast<WinReadOp *>(unk.Get());
    *pcbRead = op->cb_read;
    return op->hr;
  }
  HRESULT STDMETHODCALLTYPE Write(const BYTE *, ULONG, ULONG *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE BeginWrite(const BYTE *, ULONG, IMFAsyncCallback *, IUnknown *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE EndWrite(IMFAsyncResult *, ULONG *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE Seek(MFBYTESTREAM_SEEK_ORIGIN SeekOrigin, LONGLONG llSeekOffset, DWORD dwSeekFlags,
                                 QWORD *pqwCurrentPosition) override {
    if (SeekOrigin != msoBegin && SeekOrigin != msoCurrent) return E_INVALIDARG;
    EnterCriticalSection(&cache->mu);
    if (stream_closed || cache->closed) {
      LeaveCriticalSection(&cache->mu);
      return MF_E_OPERATION_CANCELLED;
    }
    uint64_t base = SeekOrigin == msoCurrent ? pos : 0;
    if (base > (uint64_t)INT64_MAX || llSeekOffset < -(int64_t)base || llSeekOffset > INT64_MAX - (int64_t)base) {
      LeaveCriticalSection(&cache->mu);
      return E_INVALIDARG;
    }
    int64_t target = (int64_t)base + llSeekOffset;
    if (cache->total >= 0 && target > cache->total) target = cache->total;
    pos = (uint64_t)target;
    if (pqwCurrentPosition) *pqwCurrentPosition = pos;
    if (dwSeekFlags & MFBYTESTREAM_SEEK_FLAG_CANCEL_PENDING_IO) cancel_and_unlock(allow_prefetch, pos);
    else LeaveCriticalSection(&cache->mu);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Flush() override { return S_OK; }
  HRESULT STDMETHODCALLTYPE Close() override {
    EnterCriticalSection(&cache->mu);
    stream_closed = true;
    cancel_and_unlock();
    return S_OK;
  }

  void cancel_and_unlock(bool keep_covering = false, uint64_t keep_off = 0) {
    std::vector<WinMediaCache::ReadyRead> ready;
    ++epoch;
    bool notify = cache->cancel_owner_locked(this, ready, keep_covering, keep_off);
    LeaveCriticalSection(&cache->mu);
    WakeAllConditionVariable(&cache->cv);
    if (notify) cache->schedule_notify();
    cache->invoke_ready(ready);
  }

  // IMFAttributes (delegated to attrs)
  HRESULT STDMETHODCALLTYPE GetItem(REFGUID k, PROPVARIANT *v) override { return attrs ? attrs->GetItem(k, v) : E_FAIL; }
  HRESULT STDMETHODCALLTYPE GetItemType(REFGUID k, MF_ATTRIBUTE_TYPE *t) override { return attrs ? attrs->GetItemType(k, t) : E_FAIL; }
  HRESULT STDMETHODCALLTYPE CompareItem(REFGUID k, REFPROPVARIANT v, BOOL *r) override { return attrs ? attrs->CompareItem(k, v, r) : E_FAIL; }
  HRESULT STDMETHODCALLTYPE Compare(IMFAttributes *o, MF_ATTRIBUTES_MATCH_TYPE t, BOOL *r) override { return attrs ? attrs->Compare(o, t, r) : E_FAIL; }
  HRESULT STDMETHODCALLTYPE GetUINT32(REFGUID k, UINT32 *v) override { return attrs ? attrs->GetUINT32(k, v) : E_FAIL; }
  HRESULT STDMETHODCALLTYPE GetUINT64(REFGUID k, UINT64 *v) override { return attrs ? attrs->GetUINT64(k, v) : E_FAIL; }
  HRESULT STDMETHODCALLTYPE GetDouble(REFGUID k, double *v) override { return attrs ? attrs->GetDouble(k, v) : E_FAIL; }
  HRESULT STDMETHODCALLTYPE GetGUID(REFGUID k, GUID *v) override { return attrs ? attrs->GetGUID(k, v) : E_FAIL; }
  HRESULT STDMETHODCALLTYPE GetStringLength(REFGUID k, UINT32 *v) override { return attrs ? attrs->GetStringLength(k, v) : E_FAIL; }
  HRESULT STDMETHODCALLTYPE GetString(REFGUID k, LPWSTR v, UINT32 c, UINT32 *n) override { return attrs ? attrs->GetString(k, v, c, n) : E_FAIL; }
  HRESULT STDMETHODCALLTYPE GetAllocatedString(REFGUID k, LPWSTR *v, UINT32 *n) override { return attrs ? attrs->GetAllocatedString(k, v, n) : E_FAIL; }
  HRESULT STDMETHODCALLTYPE GetBlobSize(REFGUID k, UINT32 *v) override { return attrs ? attrs->GetBlobSize(k, v) : E_FAIL; }
  HRESULT STDMETHODCALLTYPE GetBlob(REFGUID k, UINT8 *v, UINT32 c, UINT32 *n) override { return attrs ? attrs->GetBlob(k, v, c, n) : E_FAIL; }
  HRESULT STDMETHODCALLTYPE GetAllocatedBlob(REFGUID k, UINT8 **v, UINT32 *n) override { return attrs ? attrs->GetAllocatedBlob(k, v, n) : E_FAIL; }
  HRESULT STDMETHODCALLTYPE GetUnknown(REFGUID k, REFIID i, LPVOID *v) override { return attrs ? attrs->GetUnknown(k, i, v) : E_FAIL; }
  HRESULT STDMETHODCALLTYPE SetItem(REFGUID k, REFPROPVARIANT v) override { return attrs ? attrs->SetItem(k, v) : E_FAIL; }
  HRESULT STDMETHODCALLTYPE DeleteItem(REFGUID k) override { return attrs ? attrs->DeleteItem(k) : E_FAIL; }
  HRESULT STDMETHODCALLTYPE DeleteAllItems() override { return attrs ? attrs->DeleteAllItems() : E_FAIL; }
  HRESULT STDMETHODCALLTYPE SetUINT32(REFGUID k, UINT32 v) override { return attrs ? attrs->SetUINT32(k, v) : E_FAIL; }
  HRESULT STDMETHODCALLTYPE SetUINT64(REFGUID k, UINT64 v) override { return attrs ? attrs->SetUINT64(k, v) : E_FAIL; }
  HRESULT STDMETHODCALLTYPE SetDouble(REFGUID k, double v) override { return attrs ? attrs->SetDouble(k, v) : E_FAIL; }
  HRESULT STDMETHODCALLTYPE SetGUID(REFGUID k, REFGUID v) override { return attrs ? attrs->SetGUID(k, v) : E_FAIL; }
  HRESULT STDMETHODCALLTYPE SetString(REFGUID k, LPCWSTR v) override { return attrs ? attrs->SetString(k, v) : E_FAIL; }
  HRESULT STDMETHODCALLTYPE SetBlob(REFGUID k, const UINT8 *v, UINT32 c) override { return attrs ? attrs->SetBlob(k, v, c) : E_FAIL; }
  HRESULT STDMETHODCALLTYPE SetUnknown(REFGUID k, IUnknown *v) override { return attrs ? attrs->SetUnknown(k, v) : E_FAIL; }
  HRESULT STDMETHODCALLTYPE LockStore() override { return attrs ? attrs->LockStore() : E_FAIL; }
  HRESULT STDMETHODCALLTYPE UnlockStore() override { return attrs ? attrs->UnlockStore() : E_FAIL; }
  HRESULT STDMETHODCALLTYPE GetCount(UINT32 *c) override { return attrs ? attrs->GetCount(c) : E_FAIL; }
  HRESULT STDMETHODCALLTYPE GetItemByIndex(UINT32 i, GUID *k, PROPVARIANT *v) override { return attrs ? attrs->GetItemByIndex(i, k, v) : E_FAIL; }
  HRESULT STDMETHODCALLTYPE CopyAllItems(IMFAttributes *d) override { return attrs ? attrs->CopyAllItems(d) : E_FAIL; }
};

inline bool WinMediaCache::cancelled_locked(WinByteStream *owner, uint64_t epoch) {
  return owner && owner->epoch != epoch;
}

inline bool WinMediaCache::stream_prefetches(WinByteStream *owner) { return owner && owner->allow_prefetch; }

inline void WinMediaCache::update_io_blocked_locked(WinByteStream *owner) {
  if (!owner) return;
  bool blocked = owner->sync_waiters > 0;
  if (!blocked) {
    for (const auto &pa : pending_async) {
      if (pa.owner == owner) {
        blocked = true;
        break;
      }
    }
  }
  ULONGLONG now = GetTickCount64();
  if (blocked || owner->io_blocked_since != 0) owner->last_io_blocked_ms = now ? now : 1;
  if (blocked) {
    if (owner->io_blocked_since == 0) owner->io_blocked_since = now ? now : 1;
  } else {
    owner->io_blocked_since = 0;
  }
}

inline void WinMediaCache::sync_waiter_enter_locked(WinByteStream *owner) {
  if (!owner) return;
  ++owner->sync_waiters;
  update_io_blocked_locked(owner);
}

inline bool WinMediaCache::sync_waiter_leave_locked(WinByteStream *owner) {
  if (!owner) return false;
  bool was_blocked = owner->io_blocked_since != 0;
  if (owner->sync_waiters > 0) --owner->sync_waiters;
  update_io_blocked_locked(owner);
  return was_blocked && owner->io_blocked_since == 0;
}

// `blocked_end_out`: where the earliest waiting read ends (a synchronous one: kChunk after it). `recent_blocked_out`:
// a read waits now or waited within the last 500 ms (short waits at a slightly slow download, each too short to see).
inline bool WinMediaCache::stream_blocked_io(WinByteStream *owner, ULONGLONG *blocked_ms_out,
                                             uint64_t *blocked_off_out, uint64_t *blocked_end_out,
                                             bool *recent_blocked_out) {
  if (blocked_ms_out) *blocked_ms_out = 0;
  if (blocked_off_out) *blocked_off_out = 0;
  if (blocked_end_out) *blocked_end_out = 0;
  if (recent_blocked_out) *recent_blocked_out = false;
  if (!owner) return false;
  EnterCriticalSection(&mu);
  ULONGLONG last_blocked = owner->last_io_blocked_ms;
  bool blocked = owner->sync_waiters > 0;
  bool has_off = false;
  uint64_t min_off = 0, min_end = 0;
  if (owner->sync_waiters > 0) {
    min_off = owner->pos;
    min_end = owner->pos + kChunk;
    has_off = true;
  }
  for (const auto &pa : pending_async) {
    if (pa.owner == owner) {
      blocked = true;
      if (!has_off || pa.off < min_off) {
        min_off = pa.off;
        min_end = pa.off + pa.cb;
        has_off = true;
      }
    }
  }
  if (total >= 0 && min_end > (uint64_t)total) min_end = (uint64_t)total;
  ULONGLONG since = blocked ? owner->io_blocked_since : 0;
  LeaveCriticalSection(&mu);
  if (recent_blocked_out) {
    ULONGLONG now = GetTickCount64();
    *recent_blocked_out = blocked || (last_blocked != 0 && now >= last_blocked && now - last_blocked <= 500);
  }
  if (!blocked) return false;
  if (blocked_ms_out) {
    ULONGLONG now = GetTickCount64();
    *blocked_ms_out = (since != 0 && now >= since) ? (now - since) : 0;
  }
  if (blocked_off_out) *blocked_off_out = min_off;
  if (blocked_end_out) *blocked_end_out = min_end;
  return true;
}

// (under mu) drop the owner's read-ahead that no window needs any more, so an old position never holds the bandwidth or
// the slots a new one needs. Only once the playhead's sample offsets are known (a sample table): before that the
// demuxer's position alone cannot tell an old window from audio stored apart. A read is kept while anything waits on
// it or it touches a window: twice kReadAhead from `from_off`, the demuxer's position or either playhead offset.
inline bool WinMediaCache::prune_owner_locked(WinByteStream *owner, uint64_t from_off) {
  if (owner->play_off[0] == UINT64_MAX && owner->play_off[1] == UINT64_MAX) return false;
  const uint64_t anchors[4] = {from_off, owner->pos, owner->play_off[0], owner->play_off[1]};
  bool notify = false;
  for (auto it = active_reads.begin(); it != active_reads.end();) {
    const AppRead &r = it->second;
    bool sole = r.readers.size() == 1 && r.readers[0] == owner && !(r.probe && total < 0);
    uint64_t r_end = r.start + r.len;
    bool needed = !sole || (owner->sync_waiters > 0 && owner->pos >= r.start && owner->pos < r_end);
    for (size_t i = 0; !needed && i < pending_async.size(); ++i) {
      const PendingAsync &pa = pending_async[i];
      uint64_t off = cached_end_locked(pa.off);
      needed = off >= r.start && off < r_end;
      // The owner's waiting read and the read-ahead after it (what a restart waits for).
      if (!needed && pa.owner == owner) needed = r.start < pa.off + pa.cb + kReadAhead && r_end > pa.off;
    }
    for (uint64_t a : anchors) {
      if (needed) break;
      needed = a != UINT64_MAX && r.start < a + 2 * kReadAhead && r_end > a;
    }
    if (needed) {
      ++it;
      continue;
    }
    if (drop_reader_locked(it, owner)) notify = true;
  }
  return notify;
}

// (under mu) keep up to kMaxStreamInFlight stream pieces in flight over [from_off, from_off + kReadAhead), joining reads
// already there. Only the owner's reads that touch this window count against it, so one window never starves another
// (the demuxer's position against a playhead, video against audio stored apart); kMaxOwnerInFlight bounds them all.
inline bool WinMediaCache::prefetch_ahead_locked(WinByteStream *owner, uint64_t from_off) {
  if (!owner || !owner->allow_prefetch || closed || failed || total <= 0 || from_off >= (uint64_t)total)
    return false;
  bool need_notify = prune_owner_locked(owner, from_off);
  uint64_t target = win_min_u64((uint64_t)total, from_off + kReadAhead);
  if (cached_end_locked(from_off) >= target) return need_notify;
  int in_window = 0, owned = 0;
  for (const auto &kv : active_reads) {
    const AppRead &r = kv.second;
    if (std::find(r.readers.begin(), r.readers.end(), owner) == r.readers.end()) continue;
    ++owned;
    if (r.start < target && r.start + r.len > from_off) ++in_window;
  }
  uint64_t cur = from_off;
  while (cur < target && in_window < kMaxStreamInFlight && owned < kMaxOwnerInFlight) {
    uint64_t cend = cached_end_locked(cur);
    if (cend > cur) {
      cur = cend;
      continue;
    }
    bool covered = false;
    uint64_t next_stop = target;
    for (auto &kv : active_reads) {
      AppRead &r = kv.second;
      if (r.start <= cur && r.start + r.len > cur) {
        bool already_owner = std::find(r.readers.begin(), r.readers.end(), owner) != r.readers.end();
        r.join(owner, false);
        if (!already_owner) {
          ++in_window;
          ++owned;
        }
        cur = r.start + r.len;
        covered = true;
        break;
      }
      if (r.start > cur && r.start < next_stop) next_stop = r.start;
    }
    if (covered) continue;
    if (in_window >= kMaxStreamInFlight || owned >= kMaxOwnerInFlight) break;
    for (const auto &rg : ranges) {
      if (rg.first > cur) {
        if (rg.first < next_stop) next_stop = rg.first;
        break;
      }
    }
    if (next_stop <= cur) break;
    uint64_t ask = win_min_u64(next_stop - cur, kStreamChunk);
    if (ask == 0) break;
    size_t before = active_reads.size();
    if (ensure_read_locked(cur, ask, owner)) need_notify = true;
    if (active_reads.size() > before) {
      ++in_window;
      ++owned;
      cur += ask;
    } else {
      break;
    }
  }
  return need_notify;
}

// (under mu) read ahead of everything playback will need next: the demuxer's position and, once known, the samples at
// the video and audio playheads (a file that stores audio apart from video needs both, and a moov at the end leaves
// the demuxer's position there until it asks for the first sample). Each playhead gets its own whole window, even
// just after the demuxer's position: a restart waits for kReadAhead cached from the playhead itself (the window
// read on from the position alone stops short of that), and reads already cached or in flight are only joined.
inline bool WinMediaCache::prefetch_play_locked(WinByteStream *owner) {
  if (!owner) return false;
  bool notify = prefetch_ahead_locked(owner, owner->pos);
  for (uint64_t off : owner->play_off) {
    if (off == UINT64_MAX || off == owner->pos) continue;
    if (prefetch_ahead_locked(owner, off)) notify = true;
  }
  return notify;
}

inline bool WinMediaCache::ask_waiting_locked() {
  bool notify = false;
  for (auto &pa : pending_async) {
    uint64_t from = cached_end_locked(pa.off);
    uint64_t want = pa.off + pa.cb - from;
    if (stream_prefetches(pa.owner) && want < kStreamChunk) want = kStreamChunk;
    if (ensure_read_locked(from, want, pa.owner)) notify = true;
  }
  return notify;
}

inline void WinMediaCache::finish_read(ComPtr<IMFAsyncResult> result, DiskRead rest) {
  if (rest.parts.empty()) {
    MFInvokeCallback(result.Get());
    return;
  }
  auto failed = [](const ComPtr<IMFAsyncResult> &res) {
    ComPtr<IUnknown> op;
    if (SUCCEEDED(res->GetObject(&op)) && op) {
      static_cast<WinReadOp *>(op.Get())->cb_read = 0;
      static_cast<WinReadOp *>(op.Get())->hr = E_FAIL;
    }
    res->SetStatus(E_FAIL);
  };
  auto read = [result, failed, rest = std::move(rest)]() mutable {
    if (!rest.run()) failed(result);
    MFInvokeCallback(result.Get());
  };
  if (win_player_disk.run(std::move(read), false, true)) return;
  failed(result);
  MFInvokeCallback(result.Get());
}

inline void WinMediaCache::collect_ready_async_locked(std::vector<ReadyRead> &ready_results) {
  std::vector<WinByteStream *> affected;
  auto note_owner = [&](WinByteStream *o) {
    if (o && std::find(affected.begin(), affected.end(), o) == affected.end()) affected.push_back(o);
  };
  for (auto it = pending_async.begin(); it != pending_async.end();) {
    if (closed) {
      note_owner(it->owner);
      it->op->cb_read = 0;
      it->op->hr = MF_E_OPERATION_CANCELLED;
      it->result->SetStatus(it->op->hr);
      ready_results.push_back({it->result, {}});
      it = pending_async.erase(it);
      continue;
    }
    if (failed) {
      note_owner(it->owner);
      it->op->cb_read = 0;
      it->op->hr = E_FAIL;
      it->result->SetStatus(it->op->hr);
      ready_results.push_back({it->result, {}});
      it = pending_async.erase(it);
      continue;
    }
    if (total >= 0 && (int64_t)it->off >= total) {
      note_owner(it->owner);
      it->op->cb_read = 0;
      it->op->hr = S_OK;
      it->result->SetStatus(S_OK);
      ready_results.push_back({it->result, {}});
      it = pending_async.erase(it);
      continue;
    }
    uint64_t end = 0;
    if (whole_locked(it->off, it->cb, end)) {
      note_owner(it->owner);
      size_t take = (size_t)win_min_u64((uint64_t)it->cb, end - it->off);
      DiskRead rest;
      read_store_locked(it->off, it->pb, take, rest);
      if (it->owner && it->owner->pos == it->off) it->owner->pos = it->off + take;
      it->op->cb_read = (ULONG)take;
      it->op->hr = S_OK;
      it->result->SetStatus(S_OK);
      ready_results.push_back({it->result, std::move(rest)});
      it = pending_async.erase(it);
      continue;
    }
    ++it;
  }
  for (WinByteStream *o : affected) update_io_blocked_locked(o);
}

// ---------------------------------------------------------------------------
// Native WIC BGR24 encoder (PNG / JPEG) with optional crop, rotation, and downscale

static bool win_encode_bgr24(const uint8_t *bgr24, int w, int h, bool jpeg, std::vector<uint8_t> &out) {
  out.clear();
  if (!bgr24 || w <= 0 || h <= 0) return false;
  ComPtr<IWICImagingFactory> wic;
  ComPtr<IStream> st;
  ComPtr<IWICBitmapEncoder> enc;
  ComPtr<IWICBitmapFrameEncode> frame;
  ComPtr<IPropertyBag2> props;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ||
      FAILED(CreateStreamOnHGlobal(NULL, TRUE, &st)) ||
      FAILED(wic->CreateEncoder(jpeg ? GUID_ContainerFormatJpeg : GUID_ContainerFormatPng, NULL, &enc)) ||
      FAILED(enc->Initialize(st.Get(), WICBitmapEncoderNoCache)) ||
      FAILED(enc->CreateNewFrame(&frame, &props)))
    return false;
  if (jpeg && props) {
    PROPBAG2 opt = {};
    opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
    VARIANT var;
    VariantInit(&var);
    var.vt = VT_R4;
    var.fltVal = 0.90f;
    props->Write(1, &opt, &var);
  }
  WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
  UINT stride = (UINT)w * 3u;
  if (FAILED(frame->Initialize(props.Get())) || FAILED(frame->SetSize((UINT)w, (UINT)h)) ||
      FAILED(frame->SetPixelFormat(&fmt)) ||
      FAILED(frame->WritePixels((UINT)h, stride, stride * (UINT)h, const_cast<BYTE *>(bgr24))) ||
      FAILED(frame->Commit()) || FAILED(enc->Commit()))
    return false;
  STATSTG info = {};
  if (FAILED(st->Stat(&info, STATFLAG_NONAME)) || info.cbSize.QuadPart <= 0) return false;
  out.resize((size_t)info.cbSize.QuadPart);
  LARGE_INTEGER zero = {};
  st->Seek(zero, STREAM_SEEK_SET, NULL);
  ULONG got = 0;
  if (FAILED(st->Read(out.data(), (ULONG)out.size(), &got)) || got == 0) {
    out.clear();
    return false;
  }
  out.resize(got);
  return true;
}

// Extract a cropped, rotated (0/90/180/270 CW) 24-bit BGR image from a 32-bit BGRA/RGB32 buffer (positive or negative pitch).
static bool win_bgra_to_bgr24(const uint8_t *scan0, int pitch, int crop_x, int crop_y, int cw, int ch, int rot,
                              std::vector<uint8_t> &bgr, int &out_w, int &out_h) {
  if (!scan0 || cw <= 0 || ch <= 0) return false;
  rot = ((rot % 360) + 360) % 360;
  out_w = (rot == 90 || rot == 270) ? ch : cw;
  out_h = (rot == 90 || rot == 270) ? cw : ch;
  bgr.resize((size_t)out_w * (size_t)out_h * 3u);
  for (int y = 0; y < ch; y++) {
    const uint8_t *row = scan0 + (ptrdiff_t)(crop_y + y) * (ptrdiff_t)pitch + (ptrdiff_t)crop_x * 4;
    for (int x = 0; x < cw; x++) {
      int dx = x, dy = y;
      if (rot == 90) { dx = ch - 1 - y; dy = x; }
      else if (rot == 180) { dx = cw - 1 - x; dy = ch - 1 - y; }
      else if (rot == 270) { dx = y; dy = cw - 1 - x; }
      uint8_t *d = bgr.data() + ((size_t)dy * (size_t)out_w + (size_t)dx) * 3u;
      const uint8_t *s = row + (ptrdiff_t)x * 4;
      d[0] = s[0];
      d[1] = s[1];
      d[2] = s[2];
    }
  }
  return true;
}

// ---------------------------------------------------------------------------
// Native MP4/MOV sample-table parser (op 20: frames() -> "0.000,100.000,...")

static uint32_t mp4_u32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static int32_t mp4_i32(const uint8_t *p) { return (int32_t)mp4_u32(p); }
static uint64_t mp4_u64(const uint8_t *p) { return ((uint64_t)mp4_u32(p) << 32) | (uint64_t)mp4_u32(p + 4); }
static int64_t mp4_i64(const uint8_t *p) { return (int64_t)mp4_u64(p); }

struct Mp4Box {
  char tag[4];
  size_t s, e;
};

static bool mp4_next_box(const uint8_t *buf, size_t &pos, size_t end, Mp4Box &out) {
  if (pos + 8 > end) return false;
  uint64_t n = mp4_u32(buf + pos);
  size_t h = 8;
  memcpy(out.tag, buf + pos + 4, 4);
  if (n == 1) {
    if (pos + 16 > end) return false;
    n = mp4_u64(buf + pos + 8);
    h = 16;
  } else if (n == 0) {
    n = (uint64_t)(end - pos);
  }
  if (n < h || pos + n > end) return false;
  out.s = pos + h;
  out.e = pos + (size_t)n;
  pos = out.e;
  return true;
}

static bool mp4_find_box(const uint8_t *buf, size_t s, size_t e, const char tag[4], Mp4Box &out) {
  size_t pos = s;
  while (mp4_next_box(buf, pos, e, out)) {
    if (memcmp(out.tag, tag, 4) == 0) return true;
  }
  return false;
}

// frames() is best effort. Only a complete, unambiguous video timeline
// can also tell us how long the same picture may legitimately remain.
struct WinChunkSpan {
  uint64_t start_byte = 0, end_byte = 0;
  double start_ms = 0.0, end_ms = 0.0;
};

struct WinFrameTiming {
  double first_ms = 0, last_ms = 0, max_gap_ms = 0;
  static constexpr double min_stall_ms = 1000.0, gap_count = 8.0;
  std::vector<double> pts_ms = {};
  std::vector<WinChunkSpan> chunks = {};  // the video track's chunks, sorted by byte
  std::vector<WinChunkSpan> audio_chunks = {};  // the first audio track's, sorted by byte
  double each_ms = 0;  // between any two frames, where it is the same (but for times rounded to a millisecond)

  // Whether the frame shown at `shown` ms is one before that of `asked`. MF may tell a time between two frames.
  bool before(double shown, double asked) const {
    double next;
    if (!pts_ms.empty()) {
      auto it = std::upper_bound(pts_ms.begin(), pts_ms.end(), shown + 1.0);
      if (it == pts_ms.end()) return false;
      next = *it;
    } else {
      if (each_ms <= 0 || shown + 1.0 >= last_ms) return false;
      next = shown + 1.0 < first_ms ? first_ms
                                    : first_ms + (floor((shown + 1.0 - first_ms) / each_ms) + 1.0) * each_ms;
    }
    return next <= asked + 0.01;
  }

  static WinFrameTiming from_sorted(std::vector<double> ms) {
    if (ms.empty()) return {};
    WinFrameTiming span{ms.front(), ms.back(), 0};
    double min_gap_ms = span.last_ms - span.first_ms;
    for (size_t i = 1; i < ms.size(); ++i) {
      double gap = ms[i] - ms[i - 1];
      min_gap_ms = (std::min)(min_gap_ms, gap);
      span.max_gap_ms = (std::max)(span.max_gap_ms, gap);
    }
    // Only variable spacing with long frames needs the schedule. Ignore
    // rounding differences smaller than one Media Foundation tick (100 ns).
    if (span.max_gap_ms > min_stall_ms / gap_count && span.max_gap_ms - min_gap_ms > 0.0001)
      span.pts_ms = std::move(ms);
    else if (ms.size() > 1 && span.max_gap_ms - min_gap_ms <= 1.01)
      span.each_ms = (span.last_ms - span.first_ms) / (double)(ms.size() - 1);
    return span;
  }
};

// Make the time spans of a track's chunks (sorted by byte) grow with the byte order, as the binary searches of
// win_player_track_buffered_locked need: chunk i's end becomes the latest time all of whose samples lie in chunks
// 0..i (B-frames reorder a few samples across neighbouring chunks), and its start no earlier than the end before it.
// Chunks stored far out of time order (2 s back or more) leave the table empty: the estimate by bytes then applies.
static void win_chunks_monotonic(std::vector<WinChunkSpan> &out) {
  if (out.empty()) return;
  double seen_end = -INFINITY;
  for (const auto &ch : out) {
    if (ch.start_ms < seen_end - 2000.0) {
      out.clear();
      return;
    }
    seen_end = (std::max)(seen_end, ch.end_ms);
  }
  size_t n = out.size();
  std::vector<double> min_after(n);
  min_after[n - 1] = seen_end;
  for (size_t i = n - 1; i > 0; --i) min_after[i - 1] = (std::min)(out[i].start_ms, min_after[i]);
  double prefix_end = -INFINITY;
  for (size_t i = 0; i < n; ++i) {
    prefix_end = (std::max)(prefix_end, out[i].end_ms);
    double safe_end = (std::min)(prefix_end, min_after[i]);
    out[i].end_ms = safe_end;
    out[i].start_ms = (std::min)(out[i].start_ms, safe_end);
    if (i > 0 && out[i].start_ms < out[i - 1].end_ms) out[i].start_ms = out[i - 1].end_ms;
  }
}

// The byte span and time span of each chunk of one track (sorted by byte), from its stsc / stco (co64) / stsz and the
// presentation time of each sample (`ms`, in sample order). Best effort: a broken table leaves `out` empty or short.
static void win_mp4_track_chunks(const uint8_t *d, const Mp4Box &stbl, const Mp4Box &stsz, uint32_t count,
                                 const std::vector<double> &ms, int64_t total, std::vector<WinChunkSpan> &out) {
  out.clear();
  if (count == 0 || ms.size() < count) return;
  Mp4Box stsc = {}, co = {};
  bool is_co64 = false;
  bool has_co = mp4_find_box(d, stbl.s, stbl.e, "stco", co);
  if (!has_co) {
    has_co = mp4_find_box(d, stbl.s, stbl.e, "co64", co);
    is_co64 = has_co;
  }
  uint32_t uniform_sz = mp4_u32(d + stsz.s + 4);
  bool stsz_ok = uniform_sz != 0 || (stsz.e - stsz.s >= 12u && (stsz.e - stsz.s - 12u) / 4u >= (size_t)count);
  if (stsz_ok && has_co && mp4_find_box(d, stbl.s, stbl.e, "stsc", stsc) &&
      stsc.e - stsc.s >= 8u && co.e - co.s >= 8u) {
    uint32_t stsc_entries = mp4_u32(d + stsc.s + 4);
    uint32_t chunk_count = mp4_u32(d + co.s + 4);
    size_t co_stride = is_co64 ? 8u : 4u;
    if (stsc_entries > 0 && chunk_count > 0 && chunk_count <= 5000000u &&
        (stsc.e - stsc.s - 8u) / 12u >= (size_t)stsc_entries &&
        (co.e - co.s - 8u) / co_stride >= (size_t)chunk_count) {
      out.reserve(chunk_count);
      uint32_t stsc_idx = 0;
      uint32_t sample_idx = 0;
      for (uint32_t c = 0; c < chunk_count && sample_idx < count; ++c) {
        uint32_t c1 = c + 1;
        while (stsc_idx + 1 < stsc_entries &&
               mp4_u32(d + stsc.s + 8 + (size_t)(stsc_idx + 1) * 12u) <= c1) {
          ++stsc_idx;
        }
        uint32_t first_chunk = mp4_u32(d + stsc.s + 8 + (size_t)stsc_idx * 12u);
        uint32_t spc = mp4_u32(d + stsc.s + 12 + (size_t)stsc_idx * 12u);
        if (first_chunk > c1 || spc == 0) break;
        uint64_t ch_start = is_co64 ? mp4_u64(d + co.s + 8 + (size_t)c * 8u)
                                    : (uint64_t)mp4_u32(d + co.s + 8 + (size_t)c * 4u);
        uint64_t ch_bytes = 0;
        double lo_ms = ms[sample_idx];
        double hi_ms = ms[sample_idx];
        for (uint32_t k = 0; k < spc && sample_idx < count; ++k, ++sample_idx) {
          uint32_t ssz = uniform_sz != 0 ? uniform_sz : mp4_u32(d + stsz.s + 12 + (size_t)sample_idx * 4u);
          if ((uint64_t)ssz > UINT64_MAX - ch_bytes) ch_bytes = UINT64_MAX;
          else ch_bytes += (uint64_t)ssz;
          double t = ms[sample_idx];
          if (t < lo_ms) lo_ms = t;
          if (t > hi_ms) hi_ms = t;
        }
        if (ch_bytes > 0 && ch_start < (uint64_t)total && ch_bytes <= UINT64_MAX - ch_start) {
          uint64_t ch_end = ch_start + ch_bytes;
          if (ch_end > (uint64_t)total) ch_end = (uint64_t)total;
          if (ch_end > ch_start) {
            out.push_back(WinChunkSpan{ch_start, ch_end, lo_ms, hi_ms});
          }
        }
      }
      std::sort(out.begin(), out.end(),
                [](const WinChunkSpan &a, const WinChunkSpan &b) { return a.start_byte < b.start_byte; });
      win_chunks_monotonic(out);
    }
  }
}

// The chunks of an audio track: sample times from its mdhd / stts and the edit list's start, nothing else trusted.
static void win_mp4_audio_chunks(const uint8_t *d, const Mp4Box &tr, const Mp4Box &mdia, uint32_t mts, int64_t total,
                                 std::vector<WinChunkSpan> &out) {
  out.clear();
  Mp4Box mdhd = {}, minf = {}, stbl = {}, stsz = {}, stts = {};
  if (!mp4_find_box(d, mdia.s, mdia.e, "mdhd", mdhd) || mdhd.s + 16 > mdhd.e) return;
  size_t moff = d[mdhd.s] ? 20 : 12;
  if (mdhd.s + moff + 4 > mdhd.e) return;
  uint32_t ts = mp4_u32(d + mdhd.s + moff);
  if (ts == 0 || !mp4_find_box(d, mdia.s, mdia.e, "minf", minf) || !mp4_find_box(d, minf.s, minf.e, "stbl", stbl) ||
      !mp4_find_box(d, stbl.s, stbl.e, "stsz", stsz) || !mp4_find_box(d, stbl.s, stbl.e, "stts", stts) ||
      stsz.s + 12 > stsz.e || stts.s + 8 > stts.e)
    return;
  uint32_t count = mp4_u32(d + stsz.s + 8);
  if (count == 0 || count > 5000000u) return;
  int64_t shift = 0;
  double empty = 0.0;
  Mp4Box edts = {}, elst = {};
  if (mp4_find_box(d, tr.s, tr.e, "edts", edts) && mp4_find_box(d, edts.s, edts.e, "elst", elst) &&
      elst.s + 8 <= elst.e) {
    uint8_t ev = d[elst.s];
    uint32_t cnt = mp4_u32(d + elst.s + 4);
    size_t stride = ev ? 20 : 12;
    size_t o = elst.s + 8;
    for (uint32_t i = 0; i < cnt && o + stride <= elst.e; i++, o += stride) {
      uint64_t dur = ev ? mp4_u64(d + o) : (uint64_t)mp4_u32(d + o);
      int64_t mt = ev ? mp4_i64(d + o + 8) : (int64_t)mp4_i32(d + o + 4);
      if (mt == -1) {
        empty += (double)dur / (double)mts;
        continue;
      }
      shift = mt;
      break;
    }
  }
  std::vector<double> ms(count, 0.0);
  uint32_t entries = mp4_u32(d + stts.s + 4);
  uint32_t idx = 0;
  int64_t acc = 0;
  for (uint32_t e = 0; e < entries && stts.s + 8 + (size_t)(e + 1) * 8 <= stts.e && idx < count; e++) {
    uint32_t c = mp4_u32(d + stts.s + 8 + (size_t)e * 8);
    uint32_t dl = mp4_u32(d + stts.s + 12 + (size_t)e * 8);
    for (uint32_t j = 0; j < c && idx < count; j++, idx++) {
      ms[idx] = (((double)acc - (double)shift) / (double)ts + empty) * 1000.0;
      acc += (int64_t)dl;
    }
  }
  for (; idx < count; idx++) ms[idx] = (((double)acc - (double)shift) / (double)ts + empty) * 1000.0;
  win_mp4_track_chunks(d, stbl, stsz, count, ms, total, out);
}

static std::wstring win_mp4_parse_frames(WinMediaCache *cache, WinFrameTiming *timing = nullptr,
                                         bool cached_only = false) {
  if (timing) *timing = {};
  int64_t total = -1;
  if (cached_only) {
    EnterCriticalSection(&cache->mu);
    total = (!cache->closed && !cache->failed) ? cache->total : -1;
    LeaveCriticalSection(&cache->mu);
  } else {
    total = cache->wait_total();
  }
  if (total <= 8) return L"";
  uint64_t off = 0;
  std::vector<uint8_t> moov;
  for (int i = 0; i < 64 && off + 8 <= (uint64_t)total; i++) {
    uint8_t hdr[16] = {};
    ULONG got = 0;
    ULONG ask = (ULONG)win_min_u64(16, (uint64_t)total - off);
    if (cached_only) {
      if (!cache->read_cached_only(off, hdr, (size_t)ask)) break;
      got = ask;
    } else {
      if (FAILED(cache->read_sync(off, hdr, ask, &got, true)) || got < 8) break;
    }
    uint64_t n = mp4_u32(hdr);
    uint64_t hd = 8;
    if (n == 1 && got >= 16) {
      n = mp4_u64(hdr + 8);
      hd = 16;
    } else if (n == 0) {
      n = (uint64_t)total - off;
    }
    if (n < hd || off + n > (uint64_t)total) break;
    if (memcmp(hdr + 4, "moov", 4) == 0) {
      uint64_t body = n - hd;
      if (body == 0 || body > (64u << 20)) break;
      moov.resize((size_t)body);
      if (cached_only) {
        if (!cache->read_cached_only(off + hd, moov.data(), (size_t)body)) moov.clear();
      } else {
        ULONG mgot = 0;
        if (FAILED(cache->read_sync(off + hd, moov.data(), (ULONG)body, &mgot, true)) || mgot < body) {
          moov.clear();
        }
      }
      break;
    }
    off += n;
  }
  if (moov.empty()) return L"";
  const uint8_t *d = moov.data();
  size_t len = moov.size();
  Mp4Box tmp = {};
  // Fragmented MP4 has no complete moov sample table.
  if (mp4_find_box(d, 0, len, "mvex", tmp)) return L"";
  uint32_t mts = 1000;
  bool trusted = false;
  if (mp4_find_box(d, 0, len, "mvhd", tmp) && tmp.e - tmp.s >= 16) {
    uint8_t ver = d[tmp.s];
    size_t toff = ver ? 20 : 12;
    if (tmp.s + toff + 4 <= tmp.e) {
      uint32_t v = mp4_u32(d + tmp.s + toff);
      trusted = ver <= 1 && v > 0;
      if (v > 0) mts = v;
    }
  }
  size_t tpos = 0;
  std::wstring out;
  WinFrameTiming span;
  bool video_untrusted = false, audio_seen = false;
  std::vector<WinChunkSpan> audio_chunks;
  Mp4Box tr = {};
  while (mp4_next_box(d, tpos, len, tr)) {
    if (memcmp(tr.tag, "trak", 4) != 0) continue;
    Mp4Box mdia = {}, hdlr = {}, mdhd = {}, minf = {}, stbl = {};
    if (!mp4_find_box(d, tr.s, tr.e, "mdia", mdia) ||
        !mp4_find_box(d, mdia.s, mdia.e, "hdlr", hdlr) || hdlr.s + 12 > hdlr.e) {
      trusted = false;
      continue;
    }
    if (timing && !audio_seen && memcmp(d + hdlr.s + 8, "soun", 4) == 0) {
      audio_seen = true;  // the first audio track is the one played
      win_mp4_audio_chunks(d, tr, mdia, mts, total, audio_chunks);
      continue;
    }
    if (memcmp(d + hdlr.s + 8, "vide", 4) != 0) continue;
    if (!out.empty()) {  // More than one video track, selection unknown.
      return out;  // timing stays empty: the estimate by bytes applies
    }
    if (!mp4_find_box(d, mdia.s, mdia.e, "mdhd", mdhd) || mdhd.s + 16 > mdhd.e) return L"";
    uint8_t mver = d[mdhd.s];
    size_t moff = mver ? 20 : 12;
    if (mdhd.s + moff + 4 > mdhd.e) return L"";
    uint32_t ts = mp4_u32(d + mdhd.s + moff);
    if (ts == 0) return L"";
    if (!mp4_find_box(d, mdia.s, mdia.e, "minf", minf) || !mp4_find_box(d, minf.s, minf.e, "stbl", stbl)) return L"";

    // Edit list: initial empty edit delays presentation; first non-empty edit shifts media start.
    int64_t shift = 0;
    double empty = 0.0;
    double edit_ms = 0;
    Mp4Box edts = {}, elst = {};
    bool edited = mp4_find_box(d, tr.s, tr.e, "edts", edts);
    if (edited && mp4_find_box(d, edts.s, edts.e, "elst", elst) &&
        elst.s + 8 <= elst.e) {
      uint8_t ev = d[elst.s];
      uint32_t cnt = mp4_u32(d + elst.s + 4);
      size_t o = elst.s + 8;
      size_t stride = ev ? 20 : 12;
      for (uint32_t i = 0; i < cnt && o + stride <= elst.e; i++, o += stride) {
        uint64_t dur = ev ? mp4_u64(d + o) : (uint64_t)mp4_u32(d + o);
        int64_t mt = ev ? mp4_i64(d + o + 8) : (int64_t)mp4_i32(d + o + 4);
        if (ev <= 1 && cnt == 1 && mt >= 0 && o + stride == elst.e &&
            mp4_u32(d + o + stride - 4) == 0x00010000)
          edit_ms = (double)dur * 1000.0 / mts;
        if (mt == -1) {
          empty += (double)dur / (double)mts;
          continue;
        }
        shift = mt;
        break;
      }
    }

    Mp4Box stsz = {}, stts = {}, ctts = {};
    if (!mp4_find_box(d, stbl.s, stbl.e, "stsz", stsz) || !mp4_find_box(d, stbl.s, stbl.e, "stts", stts)) return L"";
    if (stsz.s + 12 > stsz.e || stts.s + 8 > stts.e) return L"";
    uint32_t count = mp4_u32(d + stsz.s + 8);
    if (count == 0 || count > 5000000u) return L"";

    std::vector<int64_t> dts(count, 0);
    std::vector<int64_t> cto(count, 0);
    uint32_t stts_entries = mp4_u32(d + stts.s + 4);
    if (mver > 1 || d[stsz.s] || d[stts.s] ||
        (!mp4_u32(d + stsz.s + 4) && stsz.e - stsz.s != 12 + 4 * count) ||
        stts.e - stts.s != 8 + 8ull * stts_entries) trusted = false;
    uint32_t idx = 0;
    int64_t acc = 0;
    for (uint32_t e = 0; e < stts_entries && stts.s + 8 + (size_t)(e + 1) * 8 <= stts.e && idx < count; e++) {
      uint32_t c = mp4_u32(d + stts.s + 8 + (size_t)e * 8);
      uint32_t dl = mp4_u32(d + stts.s + 12 + (size_t)e * 8);
      if (!dl || !c || c > count - idx || (idx + c == count && e + 1 != stts_entries)) trusted = false;
      for (uint32_t j = 0; j < c && idx < count; j++, idx++) {
        dts[idx] = acc;
        acc += (int64_t)dl;
      }
    }
    if (idx != count) trusted = false;  // Padded timestamps are not evidence.
    for (; idx < count; idx++) dts[idx] = acc;

    bool offsets = mp4_find_box(d, stbl.s, stbl.e, "ctts", ctts);
    if (offsets && ctts.s + 8 <= ctts.e) {
      uint32_t ctts_entries = mp4_u32(d + ctts.s + 4);
      if (d[ctts.s] > 1 || ctts.e - ctts.s != 8 + 8ull * ctts_entries) trusted = false;
      idx = 0;
      for (uint32_t e = 0; e < ctts_entries && ctts.s + 8 + (size_t)(e + 1) * 8 <= ctts.e && idx < count; e++) {
        uint32_t c = mp4_u32(d + ctts.s + 8 + (size_t)e * 8);
        int32_t co = mp4_i32(d + ctts.s + 12 + (size_t)e * 8);
        if (!c || c > count - idx || (idx + c == count && e + 1 != ctts_entries) ||
            (!d[ctts.s] && co < 0)) trusted = false;
        for (uint32_t j = 0; j < c && idx < count; j++, idx++) cto[idx] = (int64_t)co;
      }
      if (idx != count) trusted = false;
    } else if (offsets) trusted = false;

    std::vector<double> ms(count);
    for (uint32_t i = 0; i < count; i++) {
      ms[i] = ((double)(dts[i] + cto[i] - shift) / (double)ts + empty) * 1000.0;
    }

    std::vector<WinChunkSpan> parsed_chunks;
    if (timing) win_mp4_track_chunks(d, stbl, stsz, count, ms, total, parsed_chunks);

    std::sort(ms.begin(), ms.end());
    if (ms.front() < 0 || (edited && ms.back() >= edit_ms)) trusted = false;
    out.reserve((size_t)count * 9u);
    wchar_t num[32];
    for (uint32_t i = 0; i < count; i++) {
      if (i > 0) out += L',';
      swprintf(num, 32, L"%.3f", ms[i]);
      out += num;
    }
    if (!timing) return out;
    if (trusted) span = WinFrameTiming::from_sorted(std::move(ms));
    span.chunks = std::move(parsed_chunks);
    // An untrusted timeline still has its chunks. Keep looking for the audio track.
    if (!trusted) video_untrusted = true;
  }
  if (timing) {
    if (video_untrusted) {
      timing->chunks = std::move(span.chunks);
    } else if (tpos == len) {
      if (trusted) {
        *timing = std::move(span);
      } else if (!span.chunks.empty()) {
        timing->chunks = std::move(span.chunks);
      }
    }
    timing->audio_chunks = std::move(audio_chunks);
  }
  return out;
}

// ---------------------------------------------------------------------------
// Native off-player frame grab via IMFSourceReader (op 21: grab_frame)

static bool win_mf_grab_frame_png(WinMediaCache *cache, const std::wstring &mime, double ms, std::vector<uint8_t> &png) {
  png.clear();
  if (cache->wait_total() <= 0) return false;
  HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  bool co_init = SUCCEEDED(co);

  bool ok = false;
  {
    std::wstring url = win_player_url_for_mime(mime);
    ComPtr<WinByteStream> stream;
    stream.Attach(new WinByteStream(cache, mime, url));
    ComPtr<IMFAttributes> attrs;
    ComPtr<IMFSourceReader> reader;
    if (SUCCEEDED(MFCreateAttributes(&attrs, 2))) {
      attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
      attrs->SetUINT32(MF_READWRITE_DISABLE_CONVERTERS, FALSE);
    }
    if (SUCCEEDED(MFCreateSourceReaderFromByteStream(stream.Get(), attrs.Get(), &reader))) {
      reader->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
      reader->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
      ComPtr<IMFMediaType> want;
      if (SUCCEEDED(MFCreateMediaType(&want)) && SUCCEEDED(want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)) &&
          SUCCEEDED(want->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32)) &&
          SUCCEEDED(reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, want.Get()))) {
        LONGLONG target_hns = ms > 0.0 ? (LONGLONG)(ms * 10000.0) : 0;
        if (target_hns > 0) {
          PROPVARIANT var;
          PropVariantInit(&var);
          var.vt = VT_I8;
          var.hVal.QuadPart = target_hns;
          reader->SetCurrentPosition(GUID_NULL, var);
          PropVariantClear(&var);
        }
        ComPtr<IMFSample> chosen;
        for (int tries = 0; tries < 600; tries++) {
          DWORD flags = 0;
          LONGLONG ts = 0;
          ComPtr<IMFSample> sample;
          HRESULT r = reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, NULL, &flags, &ts, &sample);
          if (FAILED(r)) break;
          if (sample) {
            chosen = sample;
            LONGLONG dur = 0;
            sample->GetSampleDuration(&dur);
            if (target_hns <= 0 || ts + dur / 2 >= target_hns) break;
          }
          if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
        }
        if (chosen) {
          ComPtr<IMFMediaType> cur;
          UINT32 fw = 0, fh = 0;
          if (SUCCEEDED(reader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur)) &&
              SUCCEEDED(MFGetAttributeSize(cur.Get(), MF_MT_FRAME_SIZE, &fw, &fh)) && fw > 0 && fh > 0) {
            INT32 def_stride = (INT32)(fw * 4u);
            UINT32 raw_stride = 0;
            if (SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &raw_stride))) def_stride = (INT32)raw_stride;
            int crop_x = 0, crop_y = 0, cw = (int)fw, ch = (int)fh;
            MFVideoArea area = {};
            if (SUCCEEDED(cur->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8 *)&area, sizeof area, NULL)) &&
                area.Area.cx > 0 && area.Area.cy > 0 && area.OffsetX.value >= 0 && area.OffsetY.value >= 0 &&
                area.OffsetX.value + area.Area.cx <= (LONG)fw && area.OffsetY.value + area.Area.cy <= (LONG)fh) {
              crop_x = area.OffsetX.value;
              crop_y = area.OffsetY.value;
              cw = area.Area.cx;
              ch = area.Area.cy;
            }
            UINT32 rot = 0;
            cur->GetUINT32(MF_MT_VIDEO_ROTATION, &rot);

            ComPtr<IMFMediaBuffer> buf;
            if (SUCCEEDED(chosen->ConvertToContiguousBuffer(&buf)) && buf) {
              ComPtr<IMF2DBuffer> buf2d;
              std::vector<uint8_t> bgr;
              int out_w = 0, out_h = 0;
              if (SUCCEEDED(buf.As(&buf2d))) {
                BYTE *scan0 = NULL;
                LONG pitch = 0;
                if (SUCCEEDED(buf2d->Lock2D(&scan0, &pitch))) {
                  if (win_bgra_to_bgr24(scan0, (int)pitch, crop_x, crop_y, cw, ch, (int)rot, bgr, out_w, out_h)) {
                    ok = win_encode_bgr24(bgr.data(), out_w, out_h, false, png);
                  }
                  buf2d->Unlock2D();
                }
              } else {
                BYTE *data = NULL;
                DWORD max_len = 0, cur_len = 0;
                if (SUCCEEDED(buf->Lock(&data, &max_len, &cur_len))) {
                  const uint8_t *scan0 = def_stride >= 0 ? data : data + (ptrdiff_t)(fh - 1) * (ptrdiff_t)(-def_stride);
                  if (win_bgra_to_bgr24(scan0, (int)def_stride, crop_x, crop_y, cw, ch, (int)rot, bgr, out_w, out_h)) {
                    ok = win_encode_bgr24(bgr.data(), out_w, out_h, false, png);
                  }
                  buf->Unlock();
                }
              }
            }
          }
        }
      }
    }
    stream->Close();
  }

  if (co_init) CoUninitialize();
  return ok;
}

// ---------------------------------------------------------------------------
// Per-view native Media Foundation player state (owned by UI thread)

struct WinMfEventMsg {
  int vid;
  int gen;
  DWORD event;
  DWORD_PTR p1;
  DWORD p2;
  LONG seek_id = 0;
};

// An engine is used by one thread at a time, never by the UI's where the player has a thread of its own.
#ifdef MB_WIN_PLAYER_TEST
template <class T>
struct WinEnginePtr : ComPtr<T> {
  T *operator->() const {
    win_player_test_engine_used();
    return ComPtr<T>::operator->();
  }
  T *Get() const {
    if (ComPtr<T>::Get()) win_player_test_engine_used();
    return ComPtr<T>::Get();
  }
};
#else
template <class T>
using WinEnginePtr = ComPtr<T>;
#endif

class WinEngineNotify;
struct WinEngineOpen;
struct WinScrubCancel;
struct WinScrubFrames;

struct WinPlayer {
  int vid = 0;
  // Set: this is the UI thread's side of a player on a thread of its own. Of what follows it only has the cache, the
  // layer and what the UI thread alone needs; the player itself is the thread's.
  std::shared_ptr<WinPlayerThread> link;
  int gen = 0;  // monotonic per-player token for async callbacks
  WinMediaCache *cache = NULL;
  ComPtr<WinByteStream> stream;
  ComPtr<WinEngineNotify> notify;
  WinEnginePtr<IMFMediaEngine> engine;
  WinEnginePtr<IMFMediaEngineEx> engine_ex;
  std::shared_ptr<WinEngineOpen> opening;  // the engine being made on its own thread; `engine` is NULL until it comes
  std::vector<WinMfEventMsg> opening_events;  // what it said before it came
  bool engine_started = false;
  bool engine_ready = false;  // this engine was ready, so it may have been played; not before
  // When each stage of opening was reached (GetTickCount64), told with "player ready": a slow open names its stage.
  ULONGLONG t_init = 0, t_start = 0, t_mf = 0, t_engine = 0, t_audio = 0, t_source = 0;
  bool use_dxgi = false;
  bool software_only = false, recovering = false;
  bool check_streams = false, device_removed = false;
  bool layer_failed = false, layer_waiting = false;
  bool muted_headless = false;
  bool retried_muted = false;
  bool visible = false;
  bool want_play = false;
  bool scrubbing = false;
  bool scrub_served = false;
  bool scrub_landing = false;
  bool scrub_decoding = false;
  bool scrub_unavailable = false;
  double scrub_last_ms = -1.0;
  double scrub_shown_ms = -1.0;
  double scrub_want_ms = -1.0;
  int scrub_want_dir = 0;  // -1 backward, 0 centered, +1 forward
  // A scrub target only the scrub window was asked for: the engine is not taken there while the window decodes (its
  // own seek would read the same bytes at the same time), but it is once the window cannot show it, on release or play.
  double scrub_owed_ms = -1.0;
  std::shared_ptr<WinScrubCancel> scrub_cancel;
  std::shared_ptr<WinScrubFrames> scrub_frames;
  bool seeking = false;
  bool seek_drive = false;  // MF decoding a paused seek, independent of the user's mute/rate
  bool seek_drive_running = false;  // zero-rate Play/Pause started for the active paused seek
  enum class Picture { Normal, Preroll, Candidate, Latched, Landed, AwaitingAck, AwaitingAckWithFrame, Held };
  Picture picture = Picture::Normal;
  ULONGLONG seek_deadline = 0;  // one monotonic budget, including the wait for SEEKED
  bool seek_near = false;
  double seek_seconds = 0.0;  // accepted target; pending_seek_ms may already be the next one
  // A paused seek with no picture this long after it was asked (or acknowledged) is asked again on a restarted
  // drive, each wait twice the last, at most kSeekRetries times and always within seek_deadline.
  static constexpr ULONGLONG kSeekRetryMs = 250;
  static constexpr int kSeekRetries = 3;
  ULONGLONG seek_asked_ms = 0;  // when the first tick saw this ask still without a sample
  ULONGLONG seek_landed_ms = 0;  // when the first tick saw this request landed
  int seek_retries = 0;
  // A sample new to this seek, but of a frame before the one asked for. MF lands an exact seek on it now and then, a
  // long one most of all, at a time inside that frame (CI: 0.2 s -> 1.7 s, the picture of 1.6 s at 1.67 s), and
  // brings no other by itself; asked again it does. So it is asked again as soon as it lands so, then as when nothing
  // came: later retries, a rebuilt engine. The early frame is shown only once all that is spent.
  bool seek_early = false;  // the last sample is one
  LONGLONG seek_early_pts = INT64_MIN;
  // MF may count from the first frame where the file's own times start later: every sample then looks early. Not
  // judged once a sample came from before the file's first frame, nor after a rebuilt engine brought nothing else.
  LONGLONG lowest_pts = INT64_MAX;
  bool seek_early_off = false;
  bool judges_early() const {
    return !seek_early_off && !seek_near && (double)lowest_pts / 10000.0 >= timing.first_ms - 2.0;
  }
  // A paused seek MF is still busy with when its budget runs out, every retry spent, has wedged the engine: it is
  // built again at the target, at most kSeekRebuilds times until a paused seek lands with its picture.
  static constexpr int kSeekRebuilds = 1;
  int seek_rebuilds = 0;
  // Rebuffering. Playback stops as soon as a read has waited kIoPauseDelayMs and pictures stopped for the local frame
  // gap (or, before the first picture and for audio, the engine lacks data): the engine's clock runs on without
  // pictures and drops every late frame. It starts again only once the read it stopped for is cached and there are
  // kIoResumePlayMs of media after the clock in every track (or, with no sample table, kIoResumeBytesFallback after
  // where it stopped): a short margin would stop again at once.
  static constexpr ULONGLONG kIoPauseDelayMs = 150;
  static constexpr ULONGLONG kIoFrameStarveMs = 250;
  static constexpr ULONGLONG kIoLongFrameMs = 2000;  // most a frame gap from max_gap_ms alone may excuse
  static constexpr double kIoResumePlayMs = 2000.0;
  static constexpr uint64_t kIoResumeBytesFallback = 1536 * 1024;
  static constexpr ULONGLONG kIoResumeIdleMs = 2000;  // unknown length, nothing waits: resume after this long
  bool all_bytes = false;
  bool io_paused = false;
  uint64_t io_pause_anchor = 0, io_pause_need_end = 0;  // the read playback waited for when it stopped
  double io_pause_given = 0.0;  // bytes the app had given then
  ULONGLONG io_pause_since = 0;
  int io_pause_count = 0, io_resume_count = 0, io_start_waits = 0;
  ULONGLONG last_present_ms = 0;
  ULONGLONG last_read_ui_ms = 0;  // win_player_read_answer last told the view
  ULONGLONG last_io_check_ms = 0;  // win_player_check_io_buffering last ran
  bool io_pause_skipped = false;  // deferred at most one pause check after a slow check interval
  bool video = false;
  bool frame_ready = false;  // first decode on this engine, even offscreen
  bool frame_current = false;  // reusable since the last accepted seek
  bool last_in_time = false;   // sample_pts is the timeline's last picture, taken before the media's end
  static constexpr double kEndAskMs = 250;
  bool presented = false;  // the current sample reached Present, so grab may copy it
  LONGLONG presented_pts = INT64_MIN;  // last successful delivery since opening or seeking
  LONGLONG sample_pts = INT64_MIN, seek_from_pts = INT64_MIN;
  double volume = 1.0;
  double rate = 1.0;
  bool has_pending_seek = false;
  double pending_seek_ms = 0.0;
  bool pending_seek_near = false;
  int grab_gen = 0;
  bool frames_running = false;
  WinFrameTiming timing;
  double watch_start_ms = 0, watch_last_ms = 0;
  int observations = 0;
  // DirectComposition video layer inside View::content
  ComPtr<IDCompositionVisual> pic;
  bool layer_there = false;  // on a thread of its own: the UI thread has a `pic` for this player
  bool chain_hung = false;   // and `chain` is in it
  bool has_layer() const { return pic || layer_there; }
  ComPtr<IDXGISwapChain1> chain;
  int chain_w = 0, chain_h = 0;
  double place_w = 0.0, place_h = 0.0;
  ComPtr<IWICImagingFactory> wic_factory;  // made once per player, on the UI thread that uses it
  ComPtr<IWICBitmap> wic_frame;
  int wic_w = 0, wic_h = 0;

  void did_present() {
    if (presented_pts != sample_pts) observations = 0;
    presented_pts = sample_pts;
    presented = true;
  }

  // Observe only actual TIMEUPDATE ticks. Require both an unchanged picture
  // and a lag behind the media clock over several source frame intervals.
  bool video_stalled(double ms) {
    if (!use_dxgi || software_only || recovering || !visible || !video || !want_play || io_paused ||
        seeking || has_pending_seek || seek_drive || scrubbing || device_removed || layer_waiting ||
        layer_failed || (frame_current && !presented) || timing.max_gap_ms <= 0 ||
        !isfinite(ms) || ms < timing.first_ms || ms > timing.last_ms) {
      observations = 0;
      return false;
    }
    if (!observations || ms < watch_last_ms) {
      watch_start_ms = watch_last_ms = ms;
      observations = 1;
      return false;
    }
    if (ms == watch_last_ms) return false;
    watch_last_ms = ms;
    if (observations < 3) ++observations;
    if (observations < 3) return false;
    double picture = presented_pts >= 0 ? presented_pts / 10000.0 : timing.first_ms;
    double lag = (std::min)(ms - watch_start_ms, ms - picture);
    if (lag < timing.min_stall_ms) return false;
    if (lag >= timing.gap_count * timing.max_gap_ms) return true;
    if (timing.pts_ms.empty()) return false;
    if (presented_pts < 0) return true;  // the first frame is already overdue
    // A later hold cannot excuse missing the next frame after the one shown.
    // Allow for sub-millisecond rounding between MF and the MP4 timestamps.
    auto next = std::upper_bound(timing.pts_ms.begin(), timing.pts_ms.end(), picture + 1.0);
    return next != timing.pts_ms.end() && ms >= *next + timing.min_stall_ms;
  }

  static LONGLONG clock_pts(double seconds) {
    double ticks = seconds * 10000000.0;
    return ticks >= 0 && ticks < (double)INT64_MAX ? llround(ticks) : INT64_MIN;
  }

  bool awaiting_ack() const {
    return picture == Picture::AwaitingAck || picture == Picture::AwaitingAckWithFrame;
  }

  // The scrub owns the picture and position: a frame it showed, or a target it owes the engine (no engine seek yet).
  bool scrub_holding() const { return scrub_served || scrub_owed_ms >= 0.0; }

  bool holding_seek_frame() const { return !want_play && (picture == Picture::Held || awaiting_ack()); }

  bool has_seek_sample() const {
    return frame_current || picture == Picture::Latched || picture == Picture::Candidate;
  }

  void accept_seek(double seconds, bool asynchronous) {
    observations = 0;
    // Preserve both the last successful presentation and the most recent
    // tick (possibly drained). The clock alone is not evidence of a picture.
    if (presented_pts >= 0) seek_from_pts = presented_pts;
    presented_pts = INT64_MIN;
    presented = frame_current = false;
    picture = Picture::Normal;
    seek_seconds = seconds;
    seek_near = pending_seek_near;
    seeking = asynchronous;
    seek_asked_ms = seek_landed_ms = 0;
    seek_retries = 0;
    seek_early = false;
    seek_early_pts = INT64_MIN;
  }

  double seek_position(double landed) const { return seek_near ? landed : seek_seconds; }

  void land_seek(double landed) {
    // An old PTS can legitimately be the landing frame, but only if MF
    // actually offered it during this request.
    if (seek_early && picture != Picture::AwaitingAckWithFrame)
      frame_current = false;
    else if (has_seek_sample() || picture == Picture::AwaitingAckWithFrame ||
             (picture == Picture::Preroll && sample_pts >= 0 && sample_pts == clock_pts(seek_position(landed))))
      frame_current = true;
    picture = Picture::Landed;
  }
};

static int win_player_linked_state(const WinPlayer *p);

static int win_player_state(View *v) {
  if (v->failed) return v->player_failure;
  WinPlayer *p = v->player;
  if (p && p->link) return win_player_linked_state(p);
  if (p && p->recovering) return 0;
  if (p && p->all_bytes && p->video && !p->frame_ready) return 2;
  return v->ready ? 1 : 0;
}

static void win_player_on_mf_event_ui(void *arg);

class WinEngineNotify : public IMFMediaEngineNotify {
 public:
  volatile LONG ref = 1;
  volatile LONG alive = 1;
  volatile LONG seek_id = 0;
  volatile LONG started_seek = 0;
  int vid = 0;
  int gen = 0;
  std::shared_ptr<WinPlayerThread> home;

  WinEngineNotify(int v, int g, const std::shared_ptr<WinPlayerThread> &h = nullptr)
      : vid(v), gen(g), home(h) {}
  void detach() { InterlockedExchange(&alive, 0); }

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **ppv) override {
    if (!ppv) return E_POINTER;
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IMFMediaEngineNotify)) {
      *ppv = static_cast<IMFMediaEngineNotify *>(this);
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
  HRESULT STDMETHODCALLTYPE EventNotify(DWORD event, DWORD_PTR param1, DWORD param2) override {
    if (!InterlockedCompareExchange(&alive, 0, 0)) return S_OK;
    // Pair SEEKED with its SEEKING, even if TIMEUPDATE settled the seek before SEEKED reached the UI.
    LONG id = InterlockedCompareExchange(&seek_id, 0, 0);
    if (event == MF_MEDIA_ENGINE_EVENT_SEEKING) InterlockedExchange(&started_seek, id);
    if (event == MF_MEDIA_ENGINE_EVENT_SEEKED) {
      LONG started = InterlockedExchange(&started_seek, 0);
      if (started) id = started;
    }
    WinMfEventMsg *m = new WinMfEventMsg{vid, gen, event, param1, param2, id};
    if (!win_player_post(home, win_player_on_mf_event_ui, m)) delete m;
    return S_OK;
  }
};

// Forward hooks into win_views.cpp (defined right above `#include "win_player.h"` or declared here)
static View *find(int vid);
static void outside(View *v, int state);
static void stood(View *v);
static void tell(View *v, int state);
static void fail(View *v, const char *why, HRESULT hr);

// The same for a player wherever it runs: on a thread of its own, `v` is its own View, which only it knows, and what is
// said of it goes to the UI thread's (win_player_thread.h).
static View *win_player_view(int vid);
static void win_player_stood(View *v);
static void win_player_ask_frame(void);
static void win_player_say_ready(View *v);
static void win_player_say_failed(View *v, const char *why, HRESULT hr);
static void win_player_say_grab(View *v);    // still_state and still
static void win_player_say_frames(View *v);  // frames
static void win_player_shown(View *v);       // a picture was presented

static std::atomic<int> win_player_next_gen{0};
static std::atomic<int> win_player_ends{0};  // engines being shut down away from the UI thread

// An engine and what it calls back into, held by one thread at a time.
struct WinEngineRefs {
  int vid = 0;
  bool mf = false;  // Media Foundation stays started until this engine is gone, whatever its host does
  ComPtr<WinByteStream> stream;
  ComPtr<WinEngineNotify> notify;
  WinEnginePtr<IMFMediaEngine> engine;
  WinEnginePtr<IMFMediaEngineEx> engine_ex;

  void hold_mf() { mf = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET)); }
  void let_go_of_mf() {
    if (mf) MFShutdown();
    mf = false;
  }

  // The last of an engine its player let go of.
  void finish() {
    if (engine) {
#ifdef MB_WIN_PLAYER_TEST
      win_player_test_before_end(engine.Get());
#endif
      ULONGLONG began = GetTickCount64();
      engine->Shutdown();
      ULONGLONG took = GetTickCount64() - began;
      if (took >= 1000) vlog("view %d: its player's engine took %llu ms to shut down", vid, (unsigned long long)took);
    }
    engine_ex.Reset();
    engine.Reset();
    notify.Reset();
    stream.Reset();
    let_go_of_mf();
    --win_player_ends;
  }
};

// An engine on its way to its player. The thread that makes it is the only one to touch it until `state` is Opened;
// from then on only the UI thread is. A player that lets go of it before that leaves it to its thread (Dropped).
struct WinEngineOpen : WinEngineRefs {
  std::wstring url;
  std::shared_ptr<WinPlayerThread> home;
  ComPtr<IMFDXGIDeviceManager> mgr;  // NULL: software
  double volume = 1.0, rate = 1.0;
  bool scrubbing = false, muted = false;
  bool use_dxgi = false;
  HRESULT hr = S_OK;
  const char *why = NULL;  // it failed
  std::atomic<ULONGLONG> t_engine{0}, t_audio{0}, t_source{0};  // WinPlayer's stages, told while it is under way
  enum State { Opening, Opened, Dropped };
  std::atomic<int> state{Opening};

  void open();
  HRESULT make(IMFMediaEngineClassFactory *factory, IMFDXGIDeviceManager *manager);
};

// Says how long after win_player_init each stage of opening was reached (0: not reached in this engine's start), so
// an open that is slow, or never ends, names the stage it waits in. `what`: where it is told (ready, failed, ...).
static void win_player_tell_stages(View *v, const char *what) {
  WinPlayer *p = v ? v->player : NULL;
  if (!p || !p->t_init) return;
  ULONGLONG now = GetTickCount64();
  auto at = [&](ULONGLONG t) -> unsigned long long { return t ? (unsigned long long)(t - p->t_init) : 0ull; };
  WinEngineOpen *o = p->opening.get();
  vlog("view %d: player open stages (%s): engine start +%llu, Media Foundation +%llu, engine +%llu, audio device +%llu, "
       "source set +%llu, now +%llu ms",
       v->vid, what, at(p->t_start), at(p->t_mf), at(o ? o->t_engine.load() : p->t_engine),
       at(o ? o->t_audio.load() : p->t_audio), at(o ? o->t_source.load() : p->t_source), at(now));
}

inline void WinMediaCache::notify_ui_cb(void *arg) {
  WinMediaCache *c = (WinMediaCache *)arg;
  EnterCriticalSection(&c->mu);
  c->notify_pending = false;
  bool has_unread = !c->unread_rids.empty() && !c->closed;
  int vid = c->vid;
  LeaveCriticalSection(&c->mu);
  if (has_unread) {
    View *v = find(vid);
    if (v && !v->closed && v->kind == 1) outside(v, 0);
  }
  c->release();
}

static void win_player_layer_transform(WinPlayer *p) {
  if (!p || !p->pic || p->chain_w <= 0 || p->chain_h <= 0 || p->place_w <= 0.0 || p->place_h <= 0.0) return;
  D2D_MATRIX_3X2_F m = {};
  m._11 = (FLOAT)(p->place_w / (double)p->chain_w);
  m._22 = (FLOAT)(p->place_h / (double)p->chain_h);
  p->pic->SetTransform(m);
}

static bool win_player_chain_ready(View *v, int w, int h) {
  WinPlayer *p = v->player;
  if (!p || !p->has_layer() || w <= 0 || h <= 0) return false;
  if (p->chain && p->chain_w == w && p->chain_h == h) return true;
  if (p->chain && win_player_here) {
    p->chain.Reset();  // the UI thread shows the old one, at its size, until this has a picture
  } else if (p->chain) {
    if (FAILED(p->chain->ResizeBuffers(2, (UINT)w, (UINT)h, DXGI_FORMAT_B8G8R8A8_UNORM, 0))) {
      p->pic->SetContent(NULL);
      p->chain.Reset();
    }
  }
  if (!p->chain) {
    ID3D11Device *dev = win_player_device();
    if (!dev) return false;
    ComPtr<IDXGIDevice> xdev;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    DXGI_SWAP_CHAIN_DESC1 sd = {};
    sd.Width = (UINT)w;
    sd.Height = (UINT)h;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.Scaling = DXGI_SCALING_STRETCH;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    HRESULT hr = dev->QueryInterface(IID_PPV_ARGS(&xdev));
    if (SUCCEEDED(hr)) hr = xdev->GetAdapter(&adapter);
    if (SUCCEEDED(hr)) hr = adapter->GetParent(IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr)) {
      hr = factory->CreateSwapChainForComposition(dev, &sd, NULL, &p->chain);
      if (FAILED(hr)) {
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        hr = factory->CreateSwapChainForComposition(dev, &sd, NULL, &p->chain);
      }
    }
    if (SUCCEEDED(hr) && p->pic) hr = p->pic->SetContent(p->chain.Get());
    p->chain_hung = false;
    if (FAILED(hr)) {
      p->chain.Reset();
      return false;
    }
  }
  p->chain_w = w;
  p->chain_h = h;
  win_player_layer_transform(p);
  return true;
}

static bool win_player_transfer_to_wic(WinPlayer *p, int w, int h, ComPtr<IWICBitmap> &out_bmp) {
  if (!p || !p->engine || w <= 0 || h <= 0) return false;
  if (!out_bmp) {  // COM activation once per player, not for every new bitmap (a resize, each grab)
    if (!p->wic_factory && FAILED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER,
                                                   IID_PPV_ARGS(&p->wic_factory))))
      return false;
    if (FAILED(p->wic_factory->CreateBitmap((UINT)w, (UINT)h, GUID_WICPixelFormat32bppBGRA, WICBitmapCacheOnLoad,
                                            &out_bmp)))
      return false;
  }
  MFVideoNormalizedRect src = {0.0f, 0.0f, 1.0f, 1.0f};
  RECT dst = {0, 0, w, h};
  MFARGB border = {0, 0, 0, 255};
  return SUCCEEDED(p->engine->TransferVideoFrame(out_bmp.Get(), &src, &dst, &border));
}

static bool win_player_transfer_to_bgra(WinPlayer *p, int w, int h, std::vector<uint8_t> &bgra_out) {
  bgra_out.clear();
  if (!p || !p->engine || w <= 0 || h <= 0) return false;
  MFVideoNormalizedRect src = {0.0f, 0.0f, 1.0f, 1.0f};
  RECT dst = {0, 0, w, h};
  MFARGB border = {0, 0, 0, 255};
  if (p->use_dxgi) {
    ID3D11Device *dev = win_player_device();
    ID3D11DeviceContext *ctx = win_player_context();
    if (!dev || !ctx) return false;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> rt, staging;
    if (FAILED(dev->CreateTexture2D(&td, NULL, &rt))) return false;
    if (FAILED(p->engine->TransferVideoFrame(rt.Get(), &src, &dst, &border))) return false;
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(dev->CreateTexture2D(&td, NULL, &staging))) return false;
    ctx->CopyResource(staging.Get(), rt.Get());
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
    bgra_out.resize((size_t)w * (size_t)h * 4u);
    for (int y = 0; y < h; y++) {
      memcpy(bgra_out.data() + (size_t)y * (size_t)w * 4u,
             (const uint8_t *)mapped.pData + (size_t)y * (size_t)mapped.RowPitch, (size_t)w * 4u);
    }
    ctx->Unmap(staging.Get(), 0);
    return true;
  }
  ComPtr<IWICBitmap> bmp;
  if (!win_player_transfer_to_wic(p, w, h, bmp)) return false;
  WICRect rect = {0, 0, w, h};
  ComPtr<IWICBitmapLock> lk;
  if (FAILED(bmp->Lock(&rect, WICBitmapLockRead, &lk))) return false;
  UINT stride = 0, buf_size = 0;
  BYTE *ptr = NULL;
  if (FAILED(lk->GetStride(&stride)) || FAILED(lk->GetDataPointer(&buf_size, &ptr)) || !ptr) return false;
  bgra_out.resize((size_t)w * (size_t)h * 4u);
  for (int y = 0; y < h; y++) {
    memcpy(bgra_out.data() + (size_t)y * (size_t)w * 4u, ptr + (size_t)y * (size_t)stride, (size_t)w * 4u);
  }
  return true;
}

static void win_player_fail(View *v, const char *why, HRESULT hr);
static void win_player_video_error(View *v, const char *why, HRESULT hr);

// Probe only on failure. Device removal belongs to the host's shared
// teardown/rebuild path, not a new decoder or a new chain on this device.
static bool win_player_device_removed(WinPlayer *p) {
  if (p->device_removed) return true;
  ID3D11Device *dev = win_player_device();
  if (!dev) return true;
  if (SUCCEEDED(dev->GetDeviceRemovedReason())) return false;
  p->device_removed = true;
  p->presented = false;
  win_player_ask_frame();
  return true;
}

static void win_player_tell_layer(View *v);

static bool win_player_layer_ok(View *v) {
  WinPlayer *p = v->player;
  if (p->link) {
    win_player_tell_layer(v);
    return true;
  }
  if (!p->layer_failed || !p->visible || !v->ready || !p->video || !win_player_device()) return true;
  if (win_player_device_removed(p)) return true;
  if (!v->failed) win_player_fail(v, "the player cannot attach the video layer", E_FAIL);
  return false;
}

static double win_player_next_frame_ms(const WinFrameTiming &timing, double shown_ms);

// A shown video's last picture was taken with some of the media still to play: the engine ends by itself, and there is no
// other picture to ask for until a seek (which drops frame_current). Asking as it is about to end has kept the UI thread
// 812 and 969 ms in OnVideoStreamTick. It is asked again once its clock is back well before that picture (an ended
// engine told to play starts over) or kEndAskMs past the media's end with no end told. A hidden video, its pictures
// asked for rarely, one taken past the end, or with no known timeline or duration, can end only when asked: it always is.
template <class Engine>
static bool win_player_ends_unasked(View *v, Engine *engine) {
  WinPlayer *p = v->player;
  if (!p->visible || !p->frame_current || !p->last_in_time || v->dur <= 0.0) return false;
  double ms = engine->GetCurrentTime() * 1000.0;
  return ms >= p->sample_pts / 20000.0 && ms < v->dur + WinPlayer::kEndAskMs;
}

// MF may need the old frame drained to finish seeking. Classify it before
// ticking: consuming that frame can itself clear IsSeeking.
template <class Engine>
static bool win_player_sample(View *v, Engine *engine, bool force, bool discard = false) {
  WinPlayer *p = v->player;
  bool landed = p->picture == WinPlayer::Picture::Landed;
  bool drain = discard || (!v->ready && p->has_pending_seek) ||
               (p->seeking && !landed && engine->IsSeeking());
  if (!drain && !p->seeking && win_player_ends_unasked(v, engine)) return force;  // drawn again only when asked
  LONGLONG pts = 0;
  HRESULT tick = WIN_PLAYER_CALL(v, "OnVideoStreamTick", engine->OnVideoStreamTick(&pts));
  if (FAILED(tick) && !drain && (!p->seeking || landed) && v->ready && p->visible && p->has_layer() &&
      !p->layer_waiting && !win_player_device_removed(p) && !engine->IsSeeking() && !engine->IsEnded() &&
      engine->GetReadyState() >= MF_MEDIA_ENGINE_READY_HAVE_CURRENT_DATA)
    win_player_video_error(v, "the player cannot decode a video frame", tick);
  if (tick == S_OK) {
    p->frame_ready = true;  // even preroll proves that this engine can decode
    if (pts >= 0) p->lowest_pts = (std::min)(p->lowest_pts, pts);
    p->presented = false;
    p->frame_current = !drain;
    if (p->seeking && !discard) {
      using Picture = WinPlayer::Picture;
      bool candidate = p->picture == Picture::Candidate;
      bool reference = p->seek_from_pts >= 0 || p->picture == Picture::Preroll || candidate;
      if (!landed) p->picture = Picture::Preroll;
      if (!p->want_play) {
        // A first busy tick needs a real reference. A changed sample can
        // repeat while MF is draining, up to the tick that clears IsSeeking.
        bool fresh = pts != p->seek_from_pts && pts != p->sample_pts;
        bool match = (!p->seek_near || landed) &&
                     pts == WinPlayer::clock_pts(p->seek_position(engine->GetCurrentTime()));
        bool usable = pts >= 0 && (match || (candidate && pts == p->sample_pts) ||
                                   (fresh && (!drain || reference)));
        p->seek_early = (usable || pts == p->seek_early_pts) && p->judges_early() &&
                        p->timing.before(pts / 10000.0, p->seek_seconds * 1000.0);
        if (p->seek_early) p->seek_early_pts = pts;
        if (p->seek_early && landed) usable = false;
        if (usable && drain) p->picture = engine->IsSeeking() ? Picture::Candidate : Picture::Latched;
        p->frame_current = usable && !drain;
        if (!p->frame_current) drain = true;
      }
    }
    p->sample_pts = pts;
    p->last_in_time = (!p->timing.pts_ms.empty() || p->timing.max_gap_ms > 0.0) && pts >= 0 &&
                      win_player_next_frame_ms(p->timing, pts / 10000.0) < 0.0 &&
                      engine->GetCurrentTime() * 1000.0 < v->dur;
  }
#ifdef MB_WIN_PLAYER_TEST
  win_player_test_tick(v, tick, pts, force, drain);
#endif
  // A paused seek's sole sample can arrive while SEEKED is still queued.
  // Remember it for the forced redraw, but wait for completion to present.
  return !drain && !p->seeking && p->frame_current && (tick == S_OK || (tick == S_FALSE && force));
}

// Keep the back buffer and the WIC lock local to one attempt. A retry must
// release both before replacing the swap chain, without consuming another tick.
static HRESULT win_player_present(View *v, bool &decoder_error) {
  WinPlayer *p = v->player;
  if (!win_player_chain_ready(v, v->vw, v->vh)) return E_FAIL;
  ComPtr<ID3D11Texture2D> back;
  HRESULT hr = p->chain->GetBuffer(0, IID_PPV_ARGS(&back));
  if (FAILED(hr)) return hr;
  if (p->use_dxgi) {
    MFVideoNormalizedRect src = {0.0f, 0.0f, 1.0f, 1.0f};
    RECT dst = {0, 0, v->vw, v->vh};
    MFARGB border = {0, 0, 0, 255};
#ifdef MB_WIN_PLAYER_TEST
    if (v->reject_transfer) {
      decoder_error = true;
      return E_FAIL;
    }
#endif
    hr = WIN_PLAYER_CALL(v, "TransferVideoFrame", p->engine->TransferVideoFrame(back.Get(), &src, &dst, &border));
    if (FAILED(hr)) {
      decoder_error = true;
      return hr;
    }
  } else {
    if (!p->wic_frame || p->wic_w != v->vw || p->wic_h != v->vh) {
      p->wic_frame.Reset();
      p->wic_w = v->vw;
      p->wic_h = v->vh;
    }
    if (!win_player_transfer_to_wic(p, v->vw, v->vh, p->wic_frame)) return E_FAIL;
    WICRect rect = {0, 0, v->vw, v->vh};
    ComPtr<IWICBitmapLock> lk;
    if (FAILED(p->wic_frame->Lock(&rect, WICBitmapLockRead, &lk))) return E_FAIL;
    UINT stride = 0, buf_size = 0;
    BYTE *ptr = NULL;
    if (FAILED(lk->GetStride(&stride)) || FAILED(lk->GetDataPointer(&buf_size, &ptr)) || !ptr) return E_FAIL;
    ID3D11DeviceContext *ctx = win_player_context();
    if (!ctx) return E_FAIL;
    ctx->UpdateSubresource(back.Get(), 0, NULL, ptr, stride, 0);
  }
#ifdef MB_WIN_PLAYER_TEST
  hr = win_player_test_before_present(v, back.Get());
  if (hr != S_OK) return hr;
#endif
  return WIN_PLAYER_CALL(v, "Present", p->chain->Present(0, 0));
}

static void win_player_deliver(View *v) {
  WinPlayer *p = v->player;
  if (p->scrub_holding()) return;
  if (!win_player_layer_ok(v) || p->device_removed || p->layer_waiting ||
      !p->visible || !p->has_layer() || !win_player_device()) return;
  if (v->vw <= 0 || v->vh <= 0) {
    DWORD nw = 0, nh = 0;
    if (SUCCEEDED(p->engine->GetNativeVideoSize(&nw, &nh)) && nw > 0 && nh > 0) {
      v->vw = (int)nw;
      v->vh = (int)nh;
    }
  }
  if (v->vw <= 0 || v->vh <= 0) return;
  bool decoder_error = false;
  HRESULT hr = win_player_present(v, decoder_error);
  if (FAILED(hr) && !decoder_error) {
    if (win_player_device_removed(p)) return;
    if (p->pic) p->pic->SetContent(NULL);
    p->chain.Reset();
    p->wic_frame.Reset();
    p->chain_w = p->chain_h = 0;
    hr = win_player_present(v, decoder_error);
  }
  if (hr != S_OK) {
    p->presented = false;
    p->observations = 0;
    if (FAILED(hr) && !win_player_device_removed(p)) {
      if (decoder_error) win_player_video_error(v, "the player cannot transfer a video frame", hr);
      else win_player_fail(v, "the player cannot present a video frame", hr);
    }
    return;  // DXGI_STATUS_OCCLUDED is transient
  }
  p->did_present();
  p->last_present_ms = GetTickCount64();
  if (p->scrub_landing && !p->seeking) p->scrub_landing = false;
#ifdef MB_WIN_PLAYER_TEST
  win_player_test_presented(v);
#endif
  win_player_shown(v);
  if (!v->drawn) {
    v->drawn = 1;
    win_player_stood(v);
  }
}

// The MF clock can run past the duration even before IsEnded becomes true.
static double win_player_position_ms(double seconds, double duration_ms) {
  double ms = seconds * 1000.0;
  return duration_ms > 0.0 && ms > duration_ms ? duration_ms : ms;
}

static bool win_player_known_video(View *v) {
  return (v->ready && v->player->video) || (v->vw > 0 && v->vh > 0);
}

static bool win_player_end_seek_wait(View *v);
static bool win_player_rebuild_wedged(View *v);

template <class Engine>
static void win_player_discard_seek_sample(View *v, Engine *engine) {
  if (!v->player->has_seek_sample() && engine->HasVideo())
    win_player_sample(v, engine, false, true);
}

template <class Engine>
static HRESULT win_player_drive_on(WinPlayer *p, Engine *engine);

// MF can lose a paused seek whose time reached a pipeline the zero-rate drive was not yet
// running (Play right after the previous seek's Pause, or the drive of an ended engine,
// which starts only after its new time). Either it acknowledges the seek with its video
// queue emptied and returns S_FALSE for every tick after, or it never finishes: IsSeeking
// stays set on the old sample and no SEEKED comes. Waiting brings neither picture, and
// asking for the same time on the drive left running did not either. Start the drive over,
// as the first ask did from a stopped engine, and ask again under a new token, so a late
// SEEKED of the lost ask cannot land this one. Each wait is twice the last, all within the
// request's one deadline. Never while bytes are awaited: the seek is then only slow. Never
// with less than the first wait (kSeekRetryMs) left before the deadline either: MF has had
// no faster answer, so that ask could not land, and the deadline's Pause would follow its
// Play at once, the very order that loses a seek.
// Whether a new ask still has the first wait before the request's deadline.
static bool win_player_seek_budget_left(const WinPlayer *p, ULONGLONG now) {
  return p->seek_deadline > now && p->seek_deadline - now >= WinPlayer::kSeekRetryMs;
}

template <class Engine>
static bool win_player_retry_seek(View *v, Engine *engine, ULONGLONG now, bool io_blocked) {
  WinPlayer *p = v->player;
  if (io_blocked || !p->seek_drive || !p->seek_drive_running) {
    p->seek_asked_ms = p->seek_landed_ms = 0;  // the wait starts once bytes and the drive are there
    return false;
  }
  bool landed = p->picture == WinPlayer::Picture::Landed;
  if (!p->seek_asked_ms) p->seek_asked_ms = now;
  if (landed && !p->seek_landed_ms) p->seek_landed_ms = now;
  ULONGLONG since = landed ? p->seek_landed_ms : p->seek_asked_ms;
  ULONGLONG wait = landed && p->seek_early && !p->seek_retries ? 0 : WinPlayer::kSeekRetryMs << p->seek_retries;
  if (p->seek_retries >= WinPlayer::kSeekRetries || p->want_play || p->has_pending_seek || p->frame_current ||
      p->has_seek_sample() || engine->IsEnded() || now - since < wait ||
      !win_player_seek_budget_left(p, now))
    return false;
  ++p->seek_retries;
  p->seek_early = false;
  double seconds = landed ? p->seek_position(engine->GetCurrentTime()) : p->seek_seconds;
  HRESULT hr = engine->Pause();
  p->seek_drive_running = false;
  if (SUCCEEDED(hr)) hr = win_player_drive_on(p, engine);
  if (SUCCEEDED(hr)) {
    if (p->notify) InterlockedIncrement(&p->notify->seek_id);
    hr = engine->SetCurrentTime(seconds);
  }
#ifdef MB_WIN_PLAYER_TEST
  vlog("view %d gen %d seek retry %d %.3f sec landed=%d seeking=%d hr=0x%08lx", v->vid, p->gen, p->seek_retries,
       seconds, (int)landed, (int)!!engine->IsSeeking(), (unsigned long)hr);
#endif
  if (FAILED(hr)) return false;  // the deadline still ends this request
  if (landed) p->picture = WinPlayer::Picture::Normal;  // an unlanded ask keeps its preroll reference
  p->seek_asked_ms = p->seek_landed_ms = 0;
  return true;
}

// Never turn a missing ACK, an empty tick or a repeated preroll into a
// successful seek. On timeout leave the screen alone and allow a new request.
template <class Engine>
static bool win_player_seek_frame(View *v, Engine *engine, ULONGLONG now, bool force, bool last = false,
                                  bool io_blocked = false) {
  WinPlayer *p = v->player;
  bool landed = p->picture == WinPlayer::Picture::Landed;
  bool ended = landed && engine->IsEnded();
  if (!ended && !p->frame_current && p->picture != WinPlayer::Picture::Latched && engine->HasVideo())
    win_player_sample(v, engine, force || landed);
  if (v->failed || p->recovering) return false;
  if (!ended && !last && !p->frame_current && win_player_retry_seek(v, engine, now, io_blocked)) return false;
  bool fell_back = false;  // to an early frame: no picture that gives the rebuild back
  if (!ended && !last && (!landed || !p->frame_current)) {
    if (io_blocked && !p->has_pending_seek) {
      p->seek_deadline = now + 2000;
      return false;
    }
    if (now < p->seek_deadline) return false;
    // MF can stay seeking forever or acknowledge repeated asks without ever supplying a frame.
    // In either case pause the old engine and rebuild at the target outside this tick.
    const bool wedged_seeking = !landed && engine->IsSeeking();
    const bool wedged_empty = landed && !engine->IsSeeking() && engine->HasVideo() && p->seek_retries > 0;
    if ((wedged_seeking || wedged_empty) && !p->has_pending_seek && p->seek_drive && !p->frame_current &&
        !p->has_seek_sample() && p->seek_rebuilds < WinPlayer::kSeekRebuilds && win_player_rebuild_wedged(v)) {
      engine->Pause();
      return false;
    }
    if (landed && p->seek_early) {
      p->frame_current = fell_back = true;
      if (p->seek_rebuilds >= WinPlayer::kSeekRebuilds) p->seek_early_off = true;
    }
  }
  // An expired drive never restarts. A first matching ACK may still
  // settle this request once, using the cached sample or a single tick.
  using Picture = WinPlayer::Picture;
  if (!landed && !p->has_pending_seek)
    p->picture = p->has_seek_sample() ? Picture::AwaitingAckWithFrame : Picture::AwaitingAck;
  else
    p->picture = Picture::Held;
  p->frame_current = landed && p->frame_current && !p->has_pending_seek;
  if (p->frame_current && !fell_back) p->seek_rebuilds = 0;
  p->seeking = false;
  p->seek_deadline = 0;
  if (!p->has_pending_seek) {
    v->ended = ended;
    if (ended && v->dur > 0) v->pos = v->dur;
    else if (p->frame_current)
      v->pos = win_player_position_ms(p->seek_position(engine->GetCurrentTime()), v->dur);
    else if (win_player_known_video(v) || engine->HasVideo())
      v->pos = win_player_position_ms(p->seek_from_pts >= 0 ? p->seek_from_pts / 10000000.0 : 0.0, v->dur);
  }
  return true;
}

template <class Engine>
static void win_player_finish_seek_frame(View *v, Engine *engine, bool force, bool last = false) {
  WinPlayer *p = v->player;
  bool io_blocked = !last && p->cache && p->stream && p->cache->stream_blocked_io(p->stream.Get(), NULL, NULL);
  if (win_player_seek_frame(v, engine, GetTickCount64(), force, last, io_blocked) && win_player_end_seek_wait(v) &&
      v->player->frame_current && engine->HasVideo())
    win_player_deliver(v);
}

template <class Engine>
static void win_player_tick_frame(View *v, Engine *engine, bool force, bool time_update) {
  WinPlayer *p = v->player;
  // Play interrupted a paused seek. Once MF is idle, resume even if its
  // SEEKED was lost. Drain A before issuing a queued B, never as B's picture.
  if (p->seek_deadline && p->want_play && !engine->IsSeeking()) {
    if (p->has_pending_seek) win_player_discard_seek_sample(v, engine);
    p->seeking = false;
    if (!win_player_end_seek_wait(v)) return;
    force = true;
  }
  if (p->seek_deadline && !p->want_play) {
    win_player_finish_seek_frame(v, engine, force);
    return;
  }
  if (p->holding_seek_frame()) {
    if (force && p->frame_current && engine->HasVideo()) win_player_deliver(v);
    return;
  }
  if (!engine->HasVideo()) {
    p->observations = 0;
    return;
  }
  if (win_player_sample(v, engine, force)) win_player_deliver(v);
  if (!time_update || !p->use_dxgi || !p->timing.max_gap_ms) return;
  bool io_blocked = p->cache && p->stream && p->cache->stream_blocked_io(p->stream.Get(), NULL, NULL);
  if (v->failed || p->recovering || !v->ready || !v->playing || v->ended || v->buffering ||
      p->io_paused || io_blocked || !p->has_layer() || !win_player_device() ||
      engine->GetReadyState() < MF_MEDIA_ENGINE_READY_HAVE_FUTURE_DATA ||
      engine->IsPaused() || engine->IsSeeking() || engine->IsEnded()) {
    p->observations = 0;
    return;
  }
  if (p->video_stalled(engine->GetCurrentTime() * 1000.0) && !win_player_device_removed(p))
    win_player_video_error(v, "the video stopped advancing", E_FAIL);
}

static void win_player_render_frame(View *v, bool force, bool time_update = false) {
  WinPlayer *p = v ? v->player : NULL;
  if (!p || !p->engine || p->recovering || v->closed || v->failed) return;
  win_player_tick_frame(v, p->engine.Get(), force, time_update);
}

// (under cache->mu) how far one track can play from `pos` on bytes already cached: the end time of the last of its
// chunks reached by the contiguous bytes from the chunk at `pos` (interpolated inside a partial one, the whole
// duration once its last chunk is in). `play_off`: where the chunk at `pos` starts. O(log N) in the chunk count.
static double win_player_track_buffered_locked(WinMediaCache *c, const std::vector<WinChunkSpan> &chunks, double pos,
                                               double dur, uint64_t *play_off) {
  auto first = std::lower_bound(chunks.begin(), chunks.end(), pos - 1.0,
                                [](const WinChunkSpan &ch, double t) { return ch.end_ms < t; });
  if (first == chunks.end()) {  // past its last chunk: whatever is left plays from the cache
    if (play_off) *play_off = UINT64_MAX;
    return dur;
  }
  if (play_off) *play_off = first->start_byte;
  uint64_t avail = c->cached_end_locked(first->start_byte);
  if (avail <= first->start_byte) return pos;
  // The last chunk starting before `avail`. Time grows with the byte order of one track's chunks.
  auto past = std::lower_bound(first, chunks.end(), avail,
                               [](const WinChunkSpan &ch, uint64_t b) { return ch.start_byte < b; });
  auto last = past - 1;
  if (last->end_byte <= avail) return past == chunks.end() ? dur : (std::max)(pos, last->end_ms);
  double span_bytes = (double)(last->end_byte - last->start_byte);
  double frac = span_bytes > 0.0 ? (double)(avail - last->start_byte) / span_bytes : 0.0;
  double buf = last->start_ms + frac * (last->end_ms - last->start_ms);
  if (last != first) buf = (std::max)(buf, (last - 1)->end_ms);
  return (std::max)(pos, buf);
}

// How far playback can go from the playhead on cached bytes, in ms. With a sample table, the least of the video and
// audio tracks (and the playhead offsets are left on the stream for read-ahead); otherwise an estimate by bytes.
static double win_player_buffered_at(View *v, double pos) {
  WinPlayer *p = v ? v->player : NULL;
  if (!p || !v->ready || v->dur <= 0.0 || !p->cache) return 0.0;
  if (p->all_bytes) return v->dur;
  if (!isfinite(pos) || pos < 0.0) pos = 0.0;
  if (pos > v->dur) pos = v->dur;
  double result = pos;
  EnterCriticalSection(&p->cache->mu);
  const auto &video = p->timing.chunks;
  const auto &audio = p->timing.audio_chunks;
  if (!video.empty() || !audio.empty()) {
    uint64_t offs[2] = {UINT64_MAX, UINT64_MAX};
    result = v->dur;
    if (!video.empty()) result = win_player_track_buffered_locked(p->cache, video, pos, v->dur, &offs[0]);
    if (!audio.empty())
      result = (std::min)(result, win_player_track_buffered_locked(p->cache, audio, pos, v->dur, &offs[1]));
    if (p->stream) {
      p->stream->play_off[0] = offs[0];
      p->stream->play_off[1] = offs[1];
    }
  } else if (p->cache->total > 0) {
    double frac = pos / v->dur;
    if (frac < 0.0) frac = 0.0;
    if (frac > 1.0) frac = 1.0;
    uint64_t total = (uint64_t)p->cache->total;
    uint64_t est = (uint64_t)(frac * (double)total);
    if (est > total) est = total;
    uint64_t avail = p->cache->cached_end_locked(est);
    if (avail > est) {
      result = ((double)avail / (double)total) * v->dur;
    } else if (v->drawn && p->stream && p->stream->pos < total) {
      uint64_t spos = p->stream->pos;
      uint64_t savail = p->cache->cached_end_locked(spos);
      if (savail > spos) {
        result = pos + ((double)(savail - spos) / (double)total) * v->dur;
      } else {
        result = pos;
      }
    } else {
      result = pos;
    }
  }
  LeaveCriticalSection(&p->cache->mu);
  if (result < pos) result = pos;
  if (result > v->dur) result = v->dur;
  return result;
}

static double win_player_buffered_ms(View *v) { return win_player_buffered_at(v, v ? v->pos : 0.0); }

// The time of the frame after the one shown at `shown_ms`: from the timeline, or one uniform interval on (up to the
// last frame). -1: the last frame is shown, or there is no timeline to tell.
static double win_player_next_frame_ms(const WinFrameTiming &timing, double shown_ms) {
  if (shown_ms < 0.0) return -1.0;
  if (!timing.pts_ms.empty()) {
    auto next = std::upper_bound(timing.pts_ms.begin(), timing.pts_ms.end(), shown_ms + 1.0);
    return next == timing.pts_ms.end() ? -1.0 : *next;
  }
  if (timing.max_gap_ms > 0.0 && shown_ms + 1.0 < timing.last_ms)
    return (std::min)(timing.last_ms, shown_ms + timing.max_gap_ms);
  return -1.0;
}

// The furthest the progress may stand while playing, given the picture shown: never past a frame not presented. With
// a timeline, up to the next frame's time (any time on the last one: nothing is missing); with none, kIoFrameStarveMs
// on, or the picture itself once no picture came for that long.
static double win_player_pos_limit(double presented_ms, const WinFrameTiming &timing, ULONGLONG last_present_ms,
                                   ULONGLONG now) {
  double next = win_player_next_frame_ms(timing, presented_ms);
  if (next >= 0.0) return next;
  if (!timing.pts_ms.empty() || timing.max_gap_ms > 0.0) return INFINITY;
  if (last_present_ms != 0 && now >= last_present_ms && now - last_present_ms >= WinPlayer::kIoFrameStarveMs)
    return presented_ms;
  return presented_ms + (double)WinPlayer::kIoFrameStarveMs;
}

static void win_player_refresh_state(View *v, bool seek_landed = false) {
  WinPlayer *p = v ? v->player : NULL;
  if (!p || !p->engine || v->failed || p->recovering) return;
  double d = p->engine->GetDuration();
  v->dur = (isfinite(d) && d >= 0.0) ? d * 1000.0 : -1.0;
  double r = p->engine->GetPlaybackRate();
  if (!p->seek_drive && isfinite(r) && r > 0.0) v->rate = r;
  // MF notifications may have been queued before the last control. Read the engine now, and
  // never turn a pause back into a play (or take an old end for the end of a replay).
  v->ended = !p->scrub_holding() && !p->seeking && !p->has_pending_seek && !p->awaiting_ack() && p->engine->IsEnded();
  v->playing = p->want_play && !v->ended && !p->io_paused && (p->seeking || !p->engine->IsPaused());
  if (v->vw <= 0 || v->vh <= 0) {
    DWORD nw = 0, nh = 0;
    if (SUCCEEDED(p->engine->GetNativeVideoSize(&nw, &nh)) && nw > 0 && nh > 0) {
      v->vw = (int)nw;
      v->vh = (int)nh;
      if (p->holding_seek_frame() && p->frame_current && !p->presented && p->engine->HasVideo())
        win_player_deliver(v);
    }
  }
  USHORT rs = p->engine->GetReadyState();
  int was_buf = v->buffering;
  bool io_blocked = p->cache && p->stream && p->cache->stream_blocked_io(p->stream.Get(), NULL, NULL);
  bool stream_has_active_read = false;
  if (p->cache) {
    EnterCriticalSection(&p->cache->mu);
    v->given = p->cache->given;
    if (p->cache->total >= 0) v->total = (double)p->cache->total;
    if (p->want_play && !p->all_bytes && rs < MF_MEDIA_ENGINE_READY_HAVE_FUTURE_DATA && p->stream) {
      for (auto &kv : p->cache->active_reads) {
        auto &readers = kv.second.readers;
        if (std::find(readers.begin(), readers.end(), p->stream.Get()) != readers.end()) {
          stream_has_active_read = true;
          break;
        }
      }
    }
    LeaveCriticalSection(&p->cache->mu);
  }
  v->buffering = !v->ended && p->want_play && !p->all_bytes &&
                 (p->io_paused || (!v->drawn && io_blocked) ||
                  (rs < MF_MEDIA_ENGINE_READY_HAVE_FUTURE_DATA && (io_blocked || stream_has_active_read)));
  double t = p->engine->GetCurrentTime();
  // Between successful presentations a long frame can span many normal S_FALSE ticks.
  bool waiting = p->visible && !p->presented && (p->video || p->engine->HasVideo());
  if (!p->scrub_holding() && !p->holding_seek_frame() && (!waiting || seek_landed) && !p->seeking && !p->has_pending_seek && isfinite(t) && t >= 0.0)
    v->pos = win_player_position_ms(t, v->dur);
  if (p->video && p->presented_pts >= 0 && !p->seeking && !p->has_pending_seek && !p->scrub_holding() &&
      !p->holding_seek_frame()) {
    double presented_ms = win_player_position_ms(p->presented_pts / 10000000.0, v->dur);
    if (v->buffering || p->io_paused) {
      if (v->pos > presented_ms) v->pos = presented_ms;
    } else if (p->visible && v->drawn && !v->ended) {
      // No false playback: the progress never runs ahead of the pictures.
      double limit = win_player_pos_limit(presented_ms, p->timing, p->last_present_ms, GetTickCount64());
      if (v->pos > limit) v->pos = limit;
    }
  }
  v->ahead = win_player_buffered_ms(v);
  if (!v->playing || v->buffering || rs < MF_MEDIA_ENGINE_READY_HAVE_FUTURE_DATA) p->observations = 0;
  if (!was_buf && v->buffering) {
    v->buf_since = GetTickCount64();
  } else if (was_buf && !v->buffering && v->buf_since) {
    ULONGLONG dt = GetTickCount64() - v->buf_since;
    v->buf_since = 0;
    if (dt >= 2000)
      vlog("view %d: player buffered for %llu ms (pos=%.0f ms, drawn=%d, playing=%d, ended=%d)", v->vid,
           (unsigned long long)dt, v->pos, v->drawn, v->playing, v->ended);
  }
}

static bool win_player_needs_tick(View *v) {
  WinPlayer *p = v->kind == 1 ? v->player : NULL;
  if (!p || v->closed || v->failed || p->recovering || p->device_removed || !v->ready || !p->engine) return false;
  bool playback = !p->layer_waiting && !v->ended && p->want_play && !p->io_paused && p->visible && p->video && p->has_layer();
  return (playback || (p->seek_deadline && !p->want_play)) && win_player_device();
}

static void win_player_update_timer(void);
static void win_player_check_io_buffering(View *v);

static void win_player_stop_pacer(void) {
  if (win_player_pacer_stop) {
    SetEvent(win_player_pacer_stop);
  }
  if (win_player_pacer_thread) {
    WaitForSingleObject(win_player_pacer_thread, 200);
    CloseHandle(win_player_pacer_thread);
    win_player_pacer_thread = NULL;
  }
  if (win_player_pacer_stop) {
    CloseHandle(win_player_pacer_stop);
    win_player_pacer_stop = NULL;
  }
}

static void win_player_tick(View *v) {
  win_player_render_frame(v, false);
  win_player_check_io_buffering(v);
  if (!v->failed && !v->closed && v->player) {
    win_player_refresh_state(v);
    win_player_stood(v);
  }
}

static void win_player_tick_ui(void *) {
  InterlockedExchange(&win_player_tick_pending, 0);
  bool any_active = false;
  for (auto &kv : views) {
    View *v = kv.second;
    if (!win_player_needs_tick(v)) continue;
    any_active = true;
    win_player_tick(v);
  }
  if (!any_active && win_player_pacer_thread) {
    win_player_stop_pacer();
  }
}

static void win_player_post_tick() {
  if (InterlockedCompareExchange(&win_player_tick_pending, 1, 0) == 0 && !mb_app_call(win_player_tick_ui, NULL))
    InterlockedExchange(&win_player_tick_pending, 0);
}

// Vsync-aligned pacer for visible playback or a bounded paused seek awaiting
// its picture. Headless sessions without DWM composition use the same fallback.
static DWORD WINAPI win_player_pacer_proc(LPVOID arg) {
  HANDLE stop_ev = (HANDLE)arg;
  while (WaitForSingleObject(stop_ev, 0) == WAIT_TIMEOUT) {
    ULONGLONG t0 = GetTickCount64();
    HRESULT hr = DwmFlush();
    if (FAILED(hr) || GetTickCount64() - t0 < 2) {
      if (WaitForSingleObject(stop_ev, 16) != WAIT_TIMEOUT) break;
    }
    if (WaitForSingleObject(stop_ev, 0) != WAIT_TIMEOUT) break;
    win_player_post_tick();
  }
  return 0;
}

static void win_player_update_timer(void) {
  if (win_player_here) return;  // its thread looks after each thing it does
  bool need = false;
  for (auto &kv : views) {
    View *v = kv.second;
    if (win_player_needs_tick(v)) {
      need = true;
      break;
    }
  }
  if (need && !win_player_pacer_thread) {
    win_player_pacer_stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (win_player_pacer_stop) {
      win_player_pacer_thread = CreateThread(NULL, 0, win_player_pacer_proc, win_player_pacer_stop, 0, NULL);
      if (!win_player_pacer_thread) {
        CloseHandle(win_player_pacer_stop);
        win_player_pacer_stop = NULL;
      }
    }
  } else if (!need && win_player_pacer_thread) {
    win_player_stop_pacer();
  }
}

// A paused engine can acknowledge the new time without ever decoding it. Play at zero until
// completion. Set both rates because Play can pick up the default while loading the topology.
template <class Engine>
static HRESULT win_player_rate(Engine *engine, double rate) {
  HRESULT def = engine->SetDefaultPlaybackRate(rate);
  HRESULT hr = engine->SetPlaybackRate(rate);
  return FAILED(def) ? def : hr;
}

static HRESULT win_player_set_rate(WinPlayer *p, double rate) { return win_player_rate(p->engine.Get(), rate); }

template <class Engine>
static HRESULT win_player_restore_on(WinPlayer *p, Engine *engine) {
  if (!p->seek_drive) return S_OK;
  if (p->picture == WinPlayer::Picture::Landed) {
    p->picture = WinPlayer::Picture::Normal;
    p->seeking = false;
  }
  if (!p->want_play || !p->seeking) p->seek_deadline = 0;
  // Stop before restoring a positive rate unless the user has explicitly resumed.
  HRESULT hr = p->want_play ? S_OK : engine->Pause();
  if (SUCCEEDED(hr)) {
    hr = win_player_rate(engine, p->rate);
    if (FAILED(hr) && p->rate != 1.0) hr = win_player_rate(engine, 1.0);
  }
  if (SUCCEEDED(hr)) hr = engine->SetMuted(p->scrubbing || p->muted_headless);
  p->seek_drive = false;
  p->seek_drive_running = false;
#ifdef MB_WIN_PLAYER_TEST
  vlog("gen %d seek restore resume=%d hr=0x%08lx", p->gen, (int)p->want_play, (unsigned long)hr);
#endif
  return hr;
}

static HRESULT win_player_restore_seek(WinPlayer *p) { return win_player_restore_on(p, p->engine.Get()); }

static void win_player_hold_position(View *v) {
  WinPlayer *p = v->player;
  if (p->visible && !p->seeking && !p->has_pending_seek && p->presented_pts >= 0)
    v->pos = win_player_position_ms(p->presented_pts / 10000000.0, v->dur);
  p->presented = false;
}

static void win_player_fail(View *v, const char *why, HRESULT hr) {
  win_player_hold_position(v);
  WinPlayer *p = v->player;
  p->want_play = p->seeking = p->has_pending_seek = p->scrub_landing = p->io_paused = false;
  if (p->seek_drive) win_player_restore_seek(p);
  else if (p->engine) p->engine->Pause();
  v->playing = v->buffering = 0;
  v->buf_since = 0;
  win_player_say_failed(v, why, hr);
  win_player_update_timer();
}

static bool win_player_start_waits(View *v);
static void win_player_enter_start_wait(View *v);

static void win_player_resume_if_paused(View *v) {
  WinPlayer *p = v ? v->player : NULL;
  if (!p || !p->engine || !v->ready || v->failed || v->closed || p->recovering || !p->want_play || p->io_paused ||
      p->scrubbing || p->seeking || p->has_pending_seek || p->engine->IsEnded() || !p->engine->IsPaused()) {
    return;
  }
  if (win_player_start_waits(v)) {  // a seek landed short of 2 s of media: wait for it like the first play
    win_player_enter_start_wait(v);
    return;
  }
  if (!p->seek_drive) p->engine->SetPlaybackRate(p->rate);
  HRESULT hr = p->engine->Play();
  if (FAILED(hr)) {
    win_player_fail(v, "the player cannot resume", hr);
    return;
  }
  p->last_present_ms = GetTickCount64();
  win_player_refresh_state(v);
  win_player_update_timer();
  win_player_stood(v);
}

// How long a visible video may go without a new picture before a waiting read counts as starving it: the gap from the
// picture shown to the next one in the timeline (a long frame elsewhere in a variable-rate video changes nothing
// here), plus a margin; with no timeline, the longest gap of a uniform one.
static ULONGLONG win_player_starve_ms(const WinPlayer *p) {
  double gap = -1.0;
  bool timeline = false;
  if (!p->timing.pts_ms.empty() && p->presented_pts >= 0) {
    double shown = p->presented_pts / 10000.0;
    auto next = std::upper_bound(p->timing.pts_ms.begin(), p->timing.pts_ms.end(), shown + 1.0);
    if (next != p->timing.pts_ms.end()) {
      gap = *next - shown;
      timeline = true;
    }
  }
  if (gap < 0.0) gap = p->timing.max_gap_ms;
  gap /= (std::max)(p->rate, 0.1);  // wall time: a slow rate shows each frame longer
  ULONGLONG ms = (ULONGLONG)(gap > 0.0 ? gap : 0.0) + 150;
  if (!timeline && ms > WinPlayer::kIoLongFrameMs) ms = WinPlayer::kIoLongFrameMs;
  return ms < WinPlayer::kIoFrameStarveMs ? WinPlayer::kIoFrameStarveMs : ms;
}

// How far the bytes from `reader_off` must be cached before the demuxer may read on from `reader_end`: 2 s of bytes
// at the average rate, kChunk..kReadAhead / 2 (never more than read-ahead brings in, or a high bitrate would wait
// forever), within the file and kReadAhead of `reader_off`.
static uint64_t win_player_reader_need(uint64_t reader_off, uint64_t reader_end, int64_t total, double dur_ms) {
  if (total <= 0) return reader_end;
  double rate_bytes = dur_ms > 0.0 ? (double)total * WinPlayer::kIoResumePlayMs / dur_ms : 0.0;
  uint64_t headroom = rate_bytes >= (double)(WinMediaCache::kReadAhead / 2) ? WinMediaCache::kReadAhead / 2
                      : rate_bytes <= (double)WinMediaCache::kChunk     ? WinMediaCache::kChunk
                                                                         : (uint64_t)rate_bytes;
  uint64_t need = ((uint64_t)total <= headroom || reader_end > (uint64_t)total - headroom) ? (uint64_t)total
                                                                                          : reader_end + headroom;
  uint64_t cap = reader_off <= UINT64_MAX - WinMediaCache::kReadAhead ? reader_off + WinMediaCache::kReadAhead
                                                                       : UINT64_MAX;
  return win_min_u64(need, cap);
}

// Whether the bytes already cached let playback that stopped for them start again (under cache->mu). With a sample
// table: kIoResumePlayMs of media (or a whole read-ahead window) after the engine's clock (not the picture: the clock
// ran on while pictures were late, and the engine drops every frame before it) in every track, or the rest of the
// file; and as many bytes again (at the average rate, kChunk..kReadAhead / 2) cached after the demuxer's next read,
// which is never the case while a read waits. Media Foundation's MP4 source reads ahead in 256 KB blocks and gives out no sample, cached or not, while one
// of them waits: started with less, it stops again within a frame or two. Without a table: kIoResumeBytesFallback
// after the byte it stopped at. Keeps read-ahead going while it says no.
// `running` (asked before a stop): while no read waits, the demuxer is giving samples out, so the media after the clock
// is enough. Its bytes ahead do not count: stopping for them would hold back pictures already on their way.
static bool win_player_resume_ready_locked(View *v, double clock_ms, bool io_blocked, uint64_t blocked_off,
                                           uint64_t blocked_end, ULONGLONG now, bool &notify, bool running = false) {
  WinPlayer *p = v->player;
  WinMediaCache *c = p->cache;
  WinByteStream *s = p->stream.Get();
  int64_t total = c->total;
  bool ready = false;
  if (p->all_bytes) return true;
  if ((!p->timing.chunks.empty() || !p->timing.audio_chunks.empty()) && v->dur > 0.0) {
    double pos = (std::max)(isfinite(v->pos) ? v->pos : 0.0, isfinite(clock_ms) ? clock_ms : 0.0);
    pos = (std::min)((std::max)(pos, 0.0), v->dur);
    uint64_t offs[2] = {UINT64_MAX, UINT64_MAX};
    double target = (std::min)(v->dur - 50.0, pos + WinPlayer::kIoResumePlayMs);
    bool to_end = true, tracks_ready = true;
    const std::vector<WinChunkSpan> *tracks[2] = {&p->timing.chunks, &p->timing.audio_chunks};
    for (int i = 0; i < 2; ++i) {
      if (tracks[i]->empty()) continue;
      double t = win_player_track_buffered_locked(c, *tracks[i], pos, v->dur, &offs[i]);
      if (t < v->dur) to_end = false;
      // A track is ready with the margin, or with a whole read-ahead window from its playhead cached: at a high
      // bitrate the margin can be more than read-ahead ever brings in.
      bool window_full = total > 0 && offs[i] != UINT64_MAX &&
                         c->cached_end_locked(offs[i]) >=
                             win_min_u64((uint64_t)total, offs[i] > UINT64_MAX - WinMediaCache::kReadAhead
                                                              ? UINT64_MAX
                                                              : offs[i] + WinMediaCache::kReadAhead);
      if (!(t >= target || t >= v->dur || window_full)) tracks_ready = false;
    }
    s->play_off[0] = offs[0];
    s->play_off[1] = offs[1];
    // The demuxer's own read-ahead: after a start it reads on at once, and gives out nothing while that read waits.
    // Give it kIoResumePlayMs of bytes (at the average rate) after the read it waits on, or where it reads next.
    uint64_t reader_off = io_blocked ? blocked_off : s->pos;
    uint64_t reader_end = io_blocked ? blocked_end : s->pos;
    // Nothing waits, and the demuxer last read away from the first samples (a moov at the end, a box after it):
    // its next read is where the playhead's samples are (video's, or audio's alone).
    uint64_t play = s->play_off[0] != UINT64_MAX ? s->play_off[0] : s->play_off[1];
    if (!io_blocked && play != UINT64_MAX && (reader_off < play || reader_off - play >= WinMediaCache::kReadAhead))
      reader_off = reader_end = play;
    bool reader_free = total <= 0 || reader_off >= (uint64_t)total ||
                       c->cached_end_locked(reader_off) >= win_player_reader_need(reader_off, reader_end, total, v->dur);
    if (to_end)
      ready = !io_blocked || (total > 0 && c->cached_end_locked(blocked_off) >= win_min_u64((uint64_t)total, blocked_end));
    else if (pos >= v->dur - 50.0) ready = !io_blocked;  // the very end: no margin left to ask for
    else ready = tracks_ready && (reader_free || (running && !io_blocked));
    if (!ready && s->allow_prefetch) {
      if (c->prefetch_play_locked(s)) notify = true;
      if (io_blocked && blocked_off < (uint64_t)total && blocked_off != s->pos && c->prefetch_ahead_locked(s, blocked_off))
        notify = true;
    }
    return ready;
  }
  if (total > 0) {
    uint64_t anchor = p->io_pause_anchor;
    if (anchor >= (uint64_t)total) return true;
    uint64_t target = win_min_u64((uint64_t)total, anchor + WinPlayer::kIoResumeBytesFallback);
    ready = c->cached_end_locked(anchor) >= target && (!io_blocked || blocked_off >= target);
    if (!ready && s->allow_prefetch) {
      if (c->prefetch_ahead_locked(s, anchor)) notify = true;
      if (io_blocked && blocked_off != anchor && c->prefetch_ahead_locked(s, blocked_off)) notify = true;
    }
    return ready;
  }
  // Unknown length: enough new bytes with nothing waiting, or nothing waiting and nothing in flight (only playing
  // makes the demuxer ask for more, and no answer is coming to look again).
  if (io_blocked) return false;
  bool in_flight = false;
  for (const auto &kv : c->active_reads) {
    const auto &readers = kv.second.readers;
    if (std::find(readers.begin(), readers.end(), s) != readers.end()) in_flight = true;
  }
  return !in_flight || c->given - p->io_pause_given >= (double)WinPlayer::kIoResumeBytesFallback ||
         now - p->io_pause_since >= WinPlayer::kIoResumeIdleMs;
}

// Stop playback while it waits for bytes and start it again once enough of them came (see WinPlayer's kIo* constants).
template <class Engine>
static void win_player_io_buffering_on(View *v, Engine *engine) {
  WinPlayer *p = v ? v->player : NULL;
  if (!p || !engine || !p->cache || !p->stream || !v->ready || v->failed || v->closed || p->recovering ||
      p->scrubbing) {
    return;
  }
  if (!p->want_play || v->ended || engine->IsEnded() || p->seeking || p->has_pending_seek) {
    p->io_paused = false;
    p->io_pause_skipped = false;
    return;
  }
  ULONGLONG now = GetTickCount64();
  ULONGLONG prev_check = p->last_io_check_ms;
  p->last_io_check_ms = now;
  ULONGLONG blocked_ms = 0;
  uint64_t blocked_off = 0, blocked_end = 0;
  bool recent_blocked = false;
  bool io_blocked =
      p->cache->stream_blocked_io(p->stream.Get(), &blocked_ms, &blocked_off, &blocked_end, &recent_blocked);
  double clock_ms = win_player_position_ms(engine->GetCurrentTime(), v->dur);
  if (!isfinite(clock_ms) || clock_ms < 0.0) clock_ms = v->pos;
  if (!p->io_paused) {
    if (p->all_bytes) {
      p->io_pause_skipped = false;
      return;
    }
    bool starved;
    double skip_gap = 0.0;
    if (p->video && p->visible && v->drawn) {
      // Pictures, not the engine's ready state: the demuxer reading far ahead must never stop a picture that moves,
      // and a picture that is late while reads wait (now or within 500 ms: many short waits at a slightly slow
      // download) must stop the clock at once, before it runs on past frames never shown.
      if (!io_blocked && !recent_blocked) {
        p->io_pause_skipped = false;
        return;
      }
      ULONGLONG idle = p->last_present_ms != 0 && now >= p->last_present_ms ? now - p->last_present_ms : 0;
      double shown = p->presented_pts >= 0 ? p->presented_pts / 10000.0 : -1.0;
      double next = win_player_next_frame_ms(p->timing, shown);
      // The last frame is shown: no frame is missing, however long it stays (only a read waiting now counts).
      if (next < 0.0 && shown >= 0.0 && (!p->timing.pts_ms.empty() || p->timing.max_gap_ms > 0.0) && !io_blocked) {
        p->io_pause_skipped = false;
        return;
      }
      if (next >= 0.0) {
        double late_idle = (std::max)(100.0, (next - shown) / (std::max)(p->rate, 0.1) + 50.0);
        skip_gap = late_idle;
        starved = p->last_present_ms != 0 && clock_ms >= next + 50.0 && (double)idle >= late_idle;
      } else {
        ULONGLONG starve_ms = win_player_starve_ms(p);
        skip_gap = (double)starve_ms;
        starved = p->last_present_ms != 0 && idle >= starve_ms;
      }
    } else {
      starved = io_blocked && blocked_ms >= WinPlayer::kIoPauseDelayMs &&
                engine->GetReadyState() < MF_MEDIA_ENGINE_READY_HAVE_FUTURE_DATA;
    }
    if (!starved) {
      p->io_pause_skipped = false;
      return;
    }
    // After a single slow check interval (>= late_idle / starve threshold), let one frame tick run before pausing;
    // consecutive slow checks must still pause on the next check.
    bool slow_check =
        skip_gap > 0.0 && prev_check != 0 && now >= prev_check && (double)(now - prev_check) >= skip_gap;
    if (slow_check && !p->io_pause_skipped) {
      p->io_pause_skipped = true;
      return;
    }
    p->io_pause_skipped = false;
    // Stopped, only an answer to a read in flight looks again: never stop where a restart would already go ahead
    // (the check also starts read-ahead, so there is a read to answer).
    // The check reads where this stop would wait from (the fallback without a sample table counts from it).
    bool notify_pf = false;
    EnterCriticalSection(&p->cache->mu);
    p->io_pause_since = now;
    p->io_pause_anchor = io_blocked ? blocked_off : p->stream->pos;
    // Stopped for many short waits rather than one: no read to wait for, the demuxer's headroom decides.
    p->io_pause_need_end = !io_blocked ? p->io_pause_anchor : blocked_end > blocked_off ? blocked_end : blocked_off + 1;
    p->io_pause_given = p->cache->given;
    bool would_resume =
        win_player_resume_ready_locked(v, clock_ms, io_blocked, blocked_off, blocked_end, now, notify_pf, true);
    ULONGLONG waited_at = p->stream->last_io_blocked_ms;
    LeaveCriticalSection(&p->cache->mu);
    if (notify_pf) p->cache->schedule_notify();
    if (would_resume) return;
    p->io_paused = true;
    ++p->io_pause_count;
    p->observations = 0;
    vlog("view %d: io pause #%d at %.0f ms, picture %.0f ms (blocked %llu ms at bytes %llu..%llu, last wait %llu ms ago, "
         "ahead %.0f ms)", v->vid, p->io_pause_count, clock_ms,
         p->presented_pts >= 0 ? p->presented_pts / 10000.0 : -1.0, (unsigned long long)blocked_ms,
         (unsigned long long)p->io_pause_anchor, (unsigned long long)p->io_pause_need_end,
         (unsigned long long)(waited_at && now > waited_at ? now - waited_at : 0), win_player_buffered_at(v, clock_ms));
    if (!engine->IsPaused()) engine->Pause();
    win_player_refresh_state(v);
    win_player_update_timer();
    win_player_stood(v);
    return;
  }
  bool notify = false;
  EnterCriticalSection(&p->cache->mu);
  bool ready_to_resume =
      win_player_resume_ready_locked(v, clock_ms, io_blocked, blocked_off, blocked_end, now, notify);
  LeaveCriticalSection(&p->cache->mu);
  if (notify) p->cache->schedule_notify();
  if (!ready_to_resume) return;
  EnterCriticalSection(&p->cache->mu);
  p->stream->last_io_blocked_ms = 0;  // waits before the restart say nothing about playback after it
  LeaveCriticalSection(&p->cache->mu);
  p->io_paused = false;
  p->io_pause_skipped = false;
  ++p->io_resume_count;
  p->observations = 0;
  vlog("view %d: io resume #%d at %.0f ms after %llu ms (ahead %.0f ms)", v->vid, p->io_resume_count, clock_ms,
       (unsigned long long)(now - p->io_pause_since), win_player_buffered_at(v, clock_ms));
  if (!p->seek_drive) engine->SetPlaybackRate(p->rate);
  HRESULT hr = engine->Play();
  if (FAILED(hr)) {
    win_player_fail(v, "the player cannot resume", hr);
    return;
  }
  p->last_present_ms = GetTickCount64();
  win_player_refresh_state(v);
  win_player_update_timer();
  win_player_stood(v);
}

static void win_player_check_io_buffering(View *v) {
  WinPlayer *p = v ? v->player : NULL;
  if (p && p->engine) win_player_io_buffering_on(v, p->engine.Get());
}

inline void WinMediaCache::io_check_ui_cb(void *arg) {
  WinMediaCache *c = (WinMediaCache *)arg;
  EnterCriticalSection(&c->mu);
  c->io_check_pending = false;
  bool alive = !c->closed && !c->failed;
  int vid = c->vid;
  LeaveCriticalSection(&c->mu);
  if (alive) {
    View *v = win_player_view(vid);
    if (v && !v->closed && !v->failed && v->kind == 1) {
      WinPlayer *p = v->player;
      bool notify = false;
      if (p && p->engine && v->ready && !p->recovering && !p->scrubbing && p->stream) {
        EnterCriticalSection(&c->mu);
        notify = c->prefetch_play_locked(p->stream.Get());  // held back while there was no room
        LeaveCriticalSection(&c->mu);
      }
      if (notify) c->schedule_notify();
      win_player_check_io_buffering(v);
    }
  }
  c->release();
}

static void win_player_do_seek(View *v, bool successor = false);

static bool win_player_end_seek_wait(View *v) {
  HRESULT hr = win_player_restore_seek(v->player);
  if (FAILED(hr)) {
    win_player_fail(v, "the player cannot finish seeking", hr);
    return false;
  }
  if (v->player->has_pending_seek) {
    win_player_do_seek(v, true);
    if (!v->player->seeking) v->player->seek_deadline = 0;
    return false;
  }
  v->player->seek_deadline = 0;
  if (!v->player->seeking) v->player->scrub_landing = false;
  win_player_update_timer();
  return true;
}

static void win_player_arm_seek(View *v) {
  win_player_update_timer();
  WinPlayer *p = v->player;
  bool ticks = win_player_here ? win_player_needs_tick(v) : win_player_pacer_thread != NULL;
  if (p->seek_deadline && !p->want_play && !ticks && !p->recovering && !v->failed) {
    // There will be no next tick. Close the wait without claiming a picture.
    win_player_finish_seek_frame(v, p->engine.Get(), true, true);
  }
}

template <class Engine>
static HRESULT win_player_begin_drive(Engine *source, HRESULT zero) {
  // Play may pick up either rate. Never chase the target at positive speed.
  if (FAILED(zero) || source->GetPlaybackRate() != 0 || source->GetDefaultPlaybackRate() != 0)
    return source->Pause();
  return source->Play();
}

template <class Engine>
static void win_player_log_drive(WinPlayer *p, Engine *engine, const char *stage, HRESULT zero, HRESULT drive) {
#ifdef MB_WIN_PLAYER_TEST
  vlog("gen %d seek %s zero_hr=0x%08lx drive_hr=0x%08lx rate=%.3f default=%.3f paused=%d seeking=%d ended=%d",
       p->gen, stage, (unsigned long)zero, (unsigned long)drive, engine->GetPlaybackRate(),
       engine->GetDefaultPlaybackRate(), (int)!!engine->IsPaused(), (int)!!engine->IsSeeking(),
       (int)!!engine->IsEnded());
#else
  (void)p;
  (void)engine;
  (void)stage;
  (void)zero;
  (void)drive;
#endif
}

// Mute for the drive and start its budget. Never restore here: a failure is the caller's.
template <class Engine>
static HRESULT win_player_quiet_on(WinPlayer *p, Engine *engine) {
  p->seek_drive = true;
  if (!p->seek_deadline) p->seek_deadline = GetTickCount64() + 2000;
  return engine->SetMuted(TRUE);
}

template <class Engine>
static HRESULT win_player_drive_on(WinPlayer *p, Engine *engine) {
  if (!p->seek_drive) {
    HRESULT hr = win_player_quiet_on(p, engine);
    if (FAILED(hr)) return hr;
  }
  HRESULT zero = win_player_rate(engine, 0.0);
  HRESULT hr = win_player_begin_drive(engine, zero);
  if (SUCCEEDED(hr)) p->seek_drive_running = true;
  win_player_log_drive(p, engine, "drive", zero, hr);
  return hr;
}

static void win_player_drive_seek(View *v) {
  WinPlayer *p = v->player;
  if (p->want_play || p->seek_drive_running) return;
  HRESULT hr = win_player_drive_on(p, p->engine.Get());
  if (FAILED(hr)) win_player_fail(v, "the player cannot seek while paused", hr);
}

struct WinSeekOrder {
  HRESULT drive = S_OK;  // the drive failed, before or after the new time
  HRESULT seek = E_ABORT;
  bool seeked = false;
};

// Scrub a paused video as Media Foundation expects: zero rate and a running drive first,
// then the new time. A paused engine told the time first can land with its video queue
// emptied and then return S_FALSE for every tick. An ended engine is not played first,
// since Play at the end starts over from zero: it is muted at zero rate, and played
// once the new time has taken it off the end. A drive that does not start leaves the
// time alone; a time that is refused puts back the mute and rate at once.
template <class Engine, class Seek>
static WinSeekOrder win_player_ordered_seek(WinPlayer *p, Engine *engine, bool drive, Seek seek) {
  WinSeekOrder out;
  drive = drive && !p->want_play && !p->seek_drive;
  bool was_ended = drive && engine->IsEnded() != FALSE;
  if (drive && !was_ended) {
    out.drive = win_player_drive_on(p, engine);
    if (FAILED(out.drive)) return out;
  } else if (was_ended) {
    out.drive = win_player_quiet_on(p, engine);
    if (FAILED(out.drive)) return out;
    HRESULT zero = win_player_rate(engine, 0.0);
    if (FAILED(zero) && !engine->IsPaused()) {
      out.drive = engine->Pause();
      if (FAILED(out.drive)) {
        win_player_restore_on(p, engine);
        return out;
      }
    }
  }
  out.seek = seek();
  if (FAILED(out.seek)) {
    if (drive) out.drive = win_player_restore_on(p, engine);
    return out;
  }
  out.seeked = true;
  if (was_ended && !engine->IsEnded()) {
    HRESULT zero = win_player_rate(engine, 0.0);
    out.drive = win_player_begin_drive(engine, zero);
    if (SUCCEEDED(out.drive)) p->seek_drive_running = true;
    win_player_log_drive(p, engine, "drive after end", zero, out.drive);
  }
  return out;
}

// Keep one accepted request and coalesce all later targets, including the release of a scrub.
static void win_player_land_seek(View *v) {
  WinPlayer *p = v->player;
  if (p->has_pending_seek) win_player_discard_seek_sample(v, p->engine.Get());
  else if (!p->want_play && (win_player_known_video(v) || p->engine->HasVideo())) {
    bool late = p->awaiting_ack();
    p->seeking = true;
    p->land_seek(p->engine->GetCurrentTime());
    if (late) {
      win_player_finish_seek_frame(v, p->engine.Get(), true, true);
      return;
    }
    if (p->engine->IsEnded()) {
      if (!p->seek_deadline) p->seek_deadline = GetTickCount64();
      return;
    }
    win_player_drive_seek(v);
    if (!v->failed && (p->engine->GetPlaybackRate() != 0 || p->engine->GetDefaultPlaybackRate() != 0)) {
      HRESULT hr = p->engine->Pause();
      if (FAILED(hr)) win_player_fail(v, "the player cannot pause at the seek target", hr);
    }
    return;
  }
  p->seeking = false;
  p->picture = WinPlayer::Picture::Normal;
  if (win_player_end_seek_wait(v)) {
    win_player_resume_if_paused(v);
    if (!v->failed && !p->recovering) win_player_render_frame(v, true);
  }
}

static void win_player_do_seek(View *v, bool successor) {
  WinPlayer *p = v->player;
  if (v->failed || p->recovering || p->seeking || !p->has_pending_seek || !p->engine || !v->ready) return;
  p->has_pending_seek = false;
  if (v->dur > 0.0 && p->pending_seek_ms > v->dur) p->pending_seek_ms = v->dur;
  double sec = p->pending_seek_ms / 1000.0;
  double before = p->engine->GetCurrentTime();
  bool picture = !p->want_play && (p->sample_pts >= 0 || p->holding_seek_frame());
  if (!successor && (!picture || (!p->presented && p->frame_current)) && !p->engine->IsSeeking() &&
      !p->engine->IsEnded() && before == sec) {
    p->scrub_landing = false;
    v->pos = p->pending_seek_ms;
    win_player_stood(v);
    if (!p->presented && p->frame_current) win_player_render_frame(v, true);
    win_player_resume_if_paused(v);
    return;
  }
  if (p->awaiting_ack()) p->picture = WinPlayer::Picture::Held;
  if (p->notify) InterlockedIncrement(&p->notify->seek_id);
  if (p->stream && p->cache) {  // the old playhead's samples are no window to read ahead of any more
    EnterCriticalSection(&p->cache->mu);
    p->stream->play_off[0] = p->stream->play_off[1] = UINT64_MAX;
    LeaveCriticalSection(&p->cache->mu);
  }
  bool drive = !p->want_play && (win_player_known_video(v) || p->engine->HasVideo());
  WinSeekOrder order = win_player_ordered_seek(p, p->engine.Get(), drive, [&]() -> HRESULT {
    return p->pending_seek_near && p->engine_ex
        ? p->engine_ex->SetCurrentTimeEx(sec, MF_MEDIA_ENGINE_SEEK_MODE_APPROXIMATE)
        : p->engine->SetCurrentTime(sec);
  });
  HRESULT hr = order.seek;
#ifdef MB_WIN_PLAYER_TEST
  vlog("view %d gen %d seek %.3f sec hr=0x%08lx drive_hr=0x%08lx seeked=%d before=%.3f", v->vid, p->gen, sec,
       (unsigned long)hr, (unsigned long)order.drive, (int)order.seeked, before);
#endif
  if (FAILED(order.drive)) {
    win_player_fail(v, "the player cannot seek while paused", order.drive);
    win_player_stood(v);
    win_player_arm_seek(v);
    return;
  }
  if (SUCCEEDED(hr)) {
    p->accept_seek(sec, p->engine->IsSeeking() != FALSE);
    if (p->seeking) {
      v->ended = 0;
      v->pos = p->pending_seek_ms;
      if (!p->engine->IsEnded()) win_player_drive_seek(v);
    } else {
      // A synchronous seek need not send SEEKED and can land on a nearby key frame.
      win_player_land_seek(v);
      win_player_refresh_state(v, true);
      if (p->seek_deadline) win_player_render_frame(v, true);
    }
  } else {
    // A rejected seek sends no SEEKED and the engine may already be shut down.
    p->scrub_landing = false;
    if (isfinite(before) && before >= 0.0) v->pos = win_player_position_ms(before, v->dur);
    win_player_resume_if_paused(v);
  }
  win_player_stood(v);
  win_player_arm_seek(v);
}

static void win_player_seek_to(View *v, double ms, bool approximate);

#include "win_scrub.h"

// Shutdown can take seconds, or for ever: so many threads that a stuck one leaves others, so few that closing many
// players in a row piles up no threads. Each ends once the queue is empty.
static WinPlayerThreads &win_player_ending = *new WinPlayerThreads(3, 0);
// The same for making engines. What an engine does once it has its source is not on these.
static WinPlayerThreads &win_player_opening = *new WinPlayerThreads(3, 0);

// Let go of the player's engine, or of the one being made for it. Shutdown waits for what the engine is in the middle
// of (seconds, when it is still opening), so it is never called here: with no thread to be had, the engine waits,
// silent, for the next one let go of.
static void win_player_end_engine(View *v, WinPlayer *p) {
  if (p->notify) p->notify->detach();
  if (p->stream) p->stream->Close();  // wake a blocking Read: Shutdown waits for it
  if (p->opening) {
    std::shared_ptr<WinEngineOpen> open = std::move(p->opening);
    p->opening_events.clear();
    ++win_player_ends;
    int was = WinEngineOpen::Opening;
    if (!open->state.compare_exchange_strong(was, WinEngineOpen::Dropped))
      win_player_ending.run([open] { open->finish(); }, true);
  } else if (p->engine) {
    // Its sound goes with its picture, however long the rest takes: paused or ended, some may still be on its way out.
    // One that was never ready has made none, and may be busy opening, which this call would wait for.
    if (p->engine_ready) WIN_PLAYER_CALL(v, "SetMuted", p->engine->SetMuted(TRUE));
    auto end = std::make_shared<WinEngineRefs>();
    end->vid = v->vid;
    end->hold_mf();
    end->stream.Swap(p->stream);
    end->notify.Swap(p->notify);
    end->engine.Swap(p->engine);
    end->engine_ex.Swap(p->engine_ex);
    ++win_player_ends;
    win_player_ending.run([end] { end->finish(); }, true);
  }
  p->engine_ready = false;
  p->engine_ex.Reset();
  p->notify.Reset();
  p->stream.Reset();
}

HRESULT WinEngineOpen::make(IMFMediaEngineClassFactory *factory, IMFDXGIDeviceManager *manager) {
  ComPtr<IMFAttributes> attrs;
  HRESULT ok = MFCreateAttributes(&attrs, 4);
  if (FAILED(ok)) return ok;
  attrs->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, notify.Get());
  attrs->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM);
  attrs->SetUINT32(MF_MEDIA_ENGINE_AUDIO_CATEGORY, AudioCategory_Media);
  if (manager) ok = attrs->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, manager);
  if (SUCCEEDED(ok)) ok = factory->CreateInstance(0, attrs.Get(), &engine);
  return SUCCEEDED(ok) && !engine ? E_FAIL : ok;
}

void WinEngineOpen::open() {
#ifdef MB_WIN_PLAYER_TEST
  win_player_test_before_open();
#endif
  ComPtr<IMFMediaEngineClassFactory> factory;
  hr = CoCreateInstance(CLSID_MFMediaEngineClassFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
  if (FAILED(hr)) {
    why = "Media Foundation Media Engine unavailable";
    return;
  }
  use_dxgi = mgr && SUCCEEDED(make(factory.Get(), mgr.Get()));
  if (!use_dxgi) {
    engine.Reset();
    hr = make(factory.Get(), NULL);
  }
  if (SUCCEEDED(hr)) hr = engine.As(&engine_ex);
  if (FAILED(hr)) {
    why = "Media Foundation Media Engine could not be created";
    return;
  }
  t_engine = GetTickCount64();
  muted = muted || !win_player_has_audio_device();
  t_audio = GetTickCount64();
  engine->SetVolume(volume);
  engine->SetMuted((scrubbing || muted) ? TRUE : FALSE);
  win_player_rate(engine.Get(), rate);
  engine->SetPreload(MF_MEDIA_ENGINE_PRELOAD_AUTOMATIC);
  BSTR bstr = SysAllocString(url.c_str());
  // SetSourceFromByteStream starts loading the byte stream directly; calling Load() afterwards
  // discards the byte stream and attempts to reload `bstr` via IMFSourceResolver::CreateObjectFromURL.
  hr = engine_ex->SetSourceFromByteStream(stream.Get(), bstr);
  SysFreeString(bstr);
  t_source = GetTickCount64();
  if (FAILED(hr)) why = "Media Foundation could not load media stream";
}

static void win_player_on_mf_event(const WinMfEventMsg &m);

// The engine is made: the player takes it, with what was asked of the player and what the engine said meanwhile.
static void win_player_opened_ui(void *arg) {
  std::shared_ptr<WinEngineOpen> o = std::move(*(std::shared_ptr<WinEngineOpen> *)arg);
  delete (std::shared_ptr<WinEngineOpen> *)arg;
  View *v = win_player_view(o->vid);
  if (!v || !v->player || v->player->opening != o) return;  // let go of since: win_player_end_engine saw to it
  WinPlayer *p = v->player;
  p->opening.reset();
  p->t_engine = o->t_engine;
  p->t_audio = o->t_audio;
  p->t_source = o->t_source;
  p->engine.Swap(o->engine);
  p->engine_ex.Swap(o->engine_ex);
  p->use_dxgi = o->use_dxgi;
  p->muted_headless = o->muted;
  o->let_go_of_mf();  // the player's now
  std::vector<WinMfEventMsg> events = std::move(p->opening_events);
  p->opening_events.clear();
  if (o->why) {
    win_player_tell_stages(v, "failed");
    win_player_fail(v, o->why, o->hr);
    return;
  }
  if (p->volume != o->volume) p->engine->SetVolume(p->volume);
  if (p->rate != o->rate) win_player_set_rate(p, p->rate);
  if (p->scrubbing != o->scrubbing) p->engine->SetMuted((p->scrubbing || p->muted_headless) ? TRUE : FALSE);
  for (const WinMfEventMsg &m : events) win_player_on_mf_event(m);
}

static void win_player_start_engine(View *v, bool force_muted = false) {
  WinPlayer *p = v->player;
  if (!p || v->closed || v->failed) return;
  if (p->engine || p->opening) {
    win_scrub_reset(p);
    if (!p->has_pending_seek && !p->seeking && !p->recovering) {
      double t = p->engine ? p->engine->GetCurrentTime() : 0.0;
      p->pending_seek_ms = isfinite(t) && t > 0.0 ? win_player_position_ms(t, v->dur) : v->pos;
      p->pending_seek_near = false;
    }
    p->has_pending_seek = p->has_pending_seek || p->seeking || p->pending_seek_ms > 0.0;
    p->engine_started = p->seeking = p->seek_drive = p->seek_drive_running = p->io_paused = false;
    p->last_present_ms = 0;
    p->seek_deadline = 0;
    p->picture = WinPlayer::Picture::Normal;
    p->observations = 0;
    p->frame_ready = p->frame_current = p->presented = false;
    p->sample_pts = p->seek_from_pts = p->presented_pts = INT64_MIN;
    p->check_streams = p->check_streams || p->software_only;
    v->ready = v->playing = v->ended = v->buffering = v->drawn = 0;
    v->buf_since = 0;
    v->loaded = false;
    v->loading = true;
    win_player_end_engine(v, p);
    win_player_update_timer();
    win_player_stood(v);
  }
  p->io_paused = false;
  p->last_present_ms = 0;
  p->t_start = GetTickCount64();
  if (!win_player_ensure_mf()) {
    win_player_tell_stages(v, "failed");
    win_player_fail(v, "Media Foundation could not be started", E_FAIL);
    return;
  }
  p->t_mf = GetTickCount64();
  p->gen = ++win_player_next_gen;
  p->notify.Attach(new WinEngineNotify(v->vid, p->gen, win_player_home()));
  std::wstring url = win_player_url_for_mime(v->mime);
  p->stream.Attach(new WinByteStream(p->cache, v->mime, url));
  p->stream->take_probe();
  p->use_dxgi = false;
  p->muted_headless = force_muted;
  p->t_engine = p->t_audio = p->t_source = 0;

  auto o = std::make_shared<WinEngineOpen>();
  o->vid = v->vid;
  o->url = url;
  o->stream = p->stream;
  o->home = win_player_home();
  o->notify = p->notify;
  if (!p->software_only) o->mgr = win_player_get_dxgi_manager();
  o->volume = p->volume;
  o->rate = p->rate;
  o->scrubbing = p->scrubbing;
  o->muted = force_muted;
  o->hold_mf();
  p->opening = o;
  p->engine_started = true;
  auto open = [o] {
    if (o->state == WinEngineOpen::Opening) o->open();  // else let go of before its turn came
    int was = WinEngineOpen::Opening;
    if (!o->state.compare_exchange_strong(was, WinEngineOpen::Opened)) return o->finish();
    auto *msg = new std::shared_ptr<WinEngineOpen>(o);
    if (!win_player_post(o->home, win_player_opened_ui, msg)) delete msg;
  };
  if (!win_player_opening.run(open, false)) {
    win_player_end_engine(v, p);
    open();
    win_player_fail(v, "no thread to open the video on", E_OUTOFMEMORY);
  }
}

// Restart outside the event/render stack. The queued callback owns no View,
// engine or cache, and a later seek can supersede the saved position.
struct WinVideoRetry { int vid, gen; };

static void win_player_retry_ui(void *arg) {
  WinVideoRetry retry = *(WinVideoRetry *)arg;
  delete (WinVideoRetry *)arg;
  View *v = win_player_view(retry.vid);
  if (!v || v->closed || v->failed || !v->player || v->player->gen != retry.gen) return;
  WinPlayer *p = v->player;
  if (!p->recovering) return;
  win_player_start_engine(v, p->muted_headless);
  p->recovering = false;
}

static void win_player_video_error(View *v, const char *why, HRESULT hr) {
  WinPlayer *p = v->player;
  if (p->recovering || v->failed || p->device_removed) return;
  // A failed frame or surface alone does not establish a damaged source.
  if (!p->use_dxgi || p->software_only) return win_player_fail(v, why, hr);
  vlog("view %d: %s (0x%08lx), retrying in software", v->vid, why, (unsigned long)hr);
  win_player_hold_position(v);
  if (!p->has_pending_seek && !p->seeking) {
    // At the beginning the replacement can use its own first frame. A
    // redundant pending seek could drain the only paused sample before metadata.
    p->has_pending_seek = v->pos > 0.0;
    p->pending_seek_ms = v->pos;
    p->pending_seek_near = false;
  }
  p->software_only = p->recovering = true;
  p->io_paused = false;
  p->engine->Pause();
  v->playing = v->buffering = 0;
  win_player_update_timer();
  win_player_stood(v);
  auto *retry = new WinVideoRetry{v->vid, p->gen};
  if (!win_player_post(win_player_home(), win_player_retry_ui, retry)) {
    delete retry;
    p->recovering = false;
    win_player_fail(v, why, hr);
  }
}

// An old manager on a new software device can keep ticking S_FALSE forever: the engine is made again in software. Asked
// as a device is restored, and again once the engine says it has video: before that (still being made, or its
// metadata not read) nothing could be told.
static bool win_player_lost_decoder(View *v) {
  WinPlayer *p = v->player;
  if (!p->use_dxgi || win_player_dxgi().state >= 0 || !p->engine || !p->engine->HasVideo()) return false;
  win_player_video_error(v, "the restored device cannot decode video", E_FAIL);
  return p->recovering || v->failed;
}

// At the paused seek deadline, MF may still be seeking or have returned SEEKED with an empty video queue
// even after retries. Queue a rebuild at the target without giving up the hardware path.
static bool win_player_rebuild_wedged(View *v) {
  WinPlayer *p = v->player;
  if (p->recovering || v->failed || p->device_removed) return false;
  bool io_blocked = false;
  ULONGLONG blocked_ms = 0;
  size_t reads = 0, waits = 0;
  if (p->cache) {
    EnterCriticalSection(&p->cache->mu);
    reads = p->cache->active_reads.size();
    waits = p->cache->pending_async.size();
    LeaveCriticalSection(&p->cache->mu);
    if (p->stream) io_blocked = p->cache->stream_blocked_io(p->stream.Get(), &blocked_ms);
  }
  vlog("view %d gen %d seek %.3f sec wedged, rebuilding the engine: io_blocked=%d (%llu ms) app_reads=%u "
       "async_reads=%u scrub_decoding=%d scrub_served=%d retries=%d landed=%d", v->vid, p->gen, p->seek_seconds,
       (int)io_blocked, (unsigned long long)blocked_ms, (unsigned)reads, (unsigned)waits, (int)p->scrub_decoding,
       (int)p->scrub_served, p->seek_retries, (int)(p->picture == WinPlayer::Picture::Landed));
  auto *retry = new WinVideoRetry{v->vid, p->gen};
  if (!win_player_post(win_player_home(), win_player_retry_ui, retry)) {
    delete retry;
    return false;
  }
  ++p->seek_rebuilds;
  p->has_pending_seek = true;
  p->pending_seek_ms = win_player_position_ms(p->seek_seconds, v->dur);
  p->pending_seek_near = p->seek_near;
  p->seeking = false;
  p->seek_deadline = 0;
  p->picture = WinPlayer::Picture::Normal;
  p->recovering = true;
  p->io_paused = false;
  v->pos = p->pending_seek_ms;
  win_player_update_timer();
  win_player_stood(v);
  return true;
}

// STREAMRENDERINGERROR can mean only audio was lost. Never infer a video
// track from the MIME hint, or a missing selection from a failed query.
template <class Engine>
static bool win_player_lost_video(Engine *engine, bool known_video) {
  bool has_video = engine->HasVideo() != FALSE;
  if (known_video && !has_video) return true;
  DWORD count = 0;
  if (FAILED(engine->GetNumberOfStreams(&count))) return false;
  bool video = false, unknown = false;
  for (DWORD i = 0; i < count; ++i) {
    PROPVARIANT type = {};
    HRESULT hr = engine->GetStreamAttribute(i, MF_MT_MAJOR_TYPE, &type);
    bool known = SUCCEEDED(hr) && type.vt == VT_CLSID && type.puuid;
    bool picture = known && *type.puuid == MFMediaType_Video;
    PropVariantClear(&type);
    if (!known) unknown = true;
    if (!picture) continue;
    if (!has_video) return true;
    video = true;
    BOOL selected = FALSE;
    if (FAILED(engine->GetStreamSelection(i, &selected))) unknown = true;
    else if (selected) return false;
  }
  return (video || (known_video && count > 0)) && !unknown;
}

// SEEKED can precede IsSeeking clearing. Conversely, an idle clock at the target
// can precede the video sample, so only audio or an actual end can settle early.
template <class Engine>
static bool win_player_seek_complete(View *v, Engine *engine, DWORD ev) {
  WinPlayer *p = v->player;
  if (ev == MF_MEDIA_ENGINE_EVENT_SEEKED) return true;
  // Wait for the paired SEEKED before starting a queued successor.
  if (p->has_pending_seek) return false;
  if (ev != MF_MEDIA_ENGINE_EVENT_TIMEUPDATE && ev != MF_MEDIA_ENGINE_EVENT_CANPLAY &&
      ev != MF_MEDIA_ENGINE_EVENT_ENDED) return false;
  if (engine->IsSeeking()) return false;
  return engine->IsEnded() || (!engine->HasVideo() && !win_player_known_video(v) &&
                               fabs(engine->GetCurrentTime() - p->seek_seconds) <= 1e-7);
}

// Whether playback about to start from a stop (the first play, a play pressed while paused, a seek landing while
// playing) should first wait for bytes: progressive bytes with a sample table, nothing to seek, and
// win_player_resume_ready_locked (the test of any restart) saying not yet. Saying so, it has read-ahead going.
static bool win_player_start_waits(View *v) {
  WinPlayer *p = v->player;
  if (p->all_bytes || !p->cache || !p->stream || p->scrubbing || p->seeking || p->has_pending_seek || v->dur <= 0.0 ||
      (p->timing.chunks.empty() && p->timing.audio_chunks.empty()))
    return false;
  double pos = (std::max)(isfinite(v->pos) ? v->pos : 0.0,
                          p->engine ? win_player_position_ms(p->engine->GetCurrentTime(), v->dur) : 0.0);
  if (!isfinite(pos)) pos = 0.0;
  if (pos >= v->dur - 50.0) return false;
  ULONGLONG blocked_ms = 0;
  uint64_t blocked_off = 0, blocked_end = 0;
  bool io_blocked = p->cache->stream_blocked_io(p->stream.Get(), &blocked_ms, &blocked_off, &blocked_end);
  bool notify = false;
  EnterCriticalSection(&p->cache->mu);
  p->stream->allow_prefetch = true;  // not scrubbing: ready while a scrub ran left it off
  bool ready = win_player_resume_ready_locked(v, pos, io_blocked, blocked_off, blocked_end, GetTickCount64(), notify);
  LeaveCriticalSection(&p->cache->mu);
  if (notify) p->cache->schedule_notify();
  return !ready;  // the same test as any restart
}

// Hold playback that win_player_start_waits stopped like any stop for bytes: the check plays once they are cached.
static void win_player_enter_start_wait(View *v) {
  WinPlayer *p = v->player;
  ULONGLONG now = GetTickCount64();
  p->io_paused = true;
  ++p->io_start_waits;
  p->io_pause_since = now;
  EnterCriticalSection(&p->cache->mu);
  p->io_pause_anchor = p->io_pause_need_end = p->stream ? p->stream->pos : 0;
  p->io_pause_given = p->cache->given;
  LeaveCriticalSection(&p->cache->mu);
  vlog("view %d: waits for %.0f ms of media before playing (%.0f ms cached)", v->vid, WinPlayer::kIoResumePlayMs,
       v->ahead);
  win_player_refresh_state(v);
  win_player_update_timer();
  win_player_stood(v);
}

static void win_player_read_timing(View *v);

static void win_player_take_timing(WinPlayer *p, WinFrameTiming &tmp) {
  if (p->timing.chunks.empty() && !tmp.chunks.empty()) p->timing.chunks = std::move(tmp.chunks);
  if (p->timing.audio_chunks.empty() && !tmp.audio_chunks.empty()) p->timing.audio_chunks = std::move(tmp.audio_chunks);
  if (p->timing.max_gap_ms <= 0.0 && tmp.max_gap_ms > 0.0) {  // a uniform timeline has no pts_ms
    p->timing.each_ms = tmp.each_ms;
    p->timing.first_ms = tmp.first_ms;
    p->timing.last_ms = tmp.last_ms;
    p->timing.max_gap_ms = tmp.max_gap_ms;
  }
  if (p->timing.pts_ms.empty() && !tmp.pts_ms.empty()) p->timing.pts_ms = std::move(tmp.pts_ms);
}

static void win_player_on_mf_event_ui(void *arg) {
  WinMfEventMsg m = *(WinMfEventMsg *)arg;
  delete (WinMfEventMsg *)arg;
  win_player_on_mf_event(m);
}

static void win_player_on_mf_event(const WinMfEventMsg &m) {
  DWORD ev = m.event;
  DWORD_PTR p1 = m.p1;
  DWORD p2 = m.p2;
  LONG seek_id = m.seek_id;
  View *v = win_player_view(m.vid);
  if (!v || v->closed || v->failed || v->kind != 1 || !v->player || v->player->gen != m.gen) return;
  WinPlayer *p = v->player;
  if (p->opening) {
    p->opening_events.push_back(m);
    return;
  }
  if (!p->engine) return;

  if (p->recovering) return;
  if (ev == MF_MEDIA_ENGINE_EVENT_STREAMRENDERINGERROR) p->check_streams = true;
  bool current = !p->notify || seek_id == p->notify->seek_id;
  if (ev == MF_MEDIA_ENGINE_EVENT_SEEKED && !current) {
    // Never acknowledge B with A's token. While B is still busy the
    // notification can release a queued sample left behind by A.
    if (p->seeking && p->picture != WinPlayer::Picture::Landed && p->engine->IsSeeking())
      win_player_discard_seek_sample(v, p->engine.Get());
    return;
  }
  bool landed = current && ((p->awaiting_ack() && ev == MF_MEDIA_ENGINE_EVENT_SEEKED) ||
                            (p->seeking && p->picture != WinPlayer::Picture::Landed &&
                             win_player_seek_complete(v, p->engine.Get(), ev)));
  if (landed) {
    bool successor = p->has_pending_seek;
    win_player_land_seek(v);
    if (successor || v->failed || p->recovering) return;
  }

  switch (ev) {
    case MF_MEDIA_ENGINE_EVENT_LOADEDMETADATA:
    case MF_MEDIA_ENGINE_EVENT_LOADEDDATA:
    case MF_MEDIA_ENGINE_EVENT_FIRSTFRAMEREADY:
    case MF_MEDIA_ENGINE_EVENT_CANPLAY:
    case MF_MEDIA_ENGINE_EVENT_CANPLAYTHROUGH: {
      p->video = p->engine->HasVideo() != FALSE;
      if (!v->ready && win_player_lost_decoder(v)) return;
      win_player_refresh_state(v);
      if (v->ready && !win_player_layer_ok(v)) return;
      if (!v->ready && (ev != MF_MEDIA_ENGINE_EVENT_LOADEDMETADATA || !p->video || (v->vw > 0 && v->vh > 0))) {
        v->ready = 1;
        p->engine_ready = true;
        if (!win_player_layer_ok(v)) return;
        v->loaded = true;
        v->loading = false;
        vlog("view %d: player ready (%.0f ms, %dx%d)", v->vid, v->dur, v->vw, v->vh);
        win_player_tell_stages(v, "ready");
        if (!v->told) win_player_say_ready(v);
        if (p->cache && ((p->timing.chunks.empty() && p->timing.audio_chunks.empty()) || p->timing.pts_ms.empty())) {
          // What frames() would find, from the moov already cached: the chunks and the frame timeline (for the
          // progress limit and the starve period), before (or without) the app asking for frames(). From memory; a moov
          // only the file has is read by a worker.
          WinFrameTiming tmp;
          p->cache->ui_missed = false;
          win_mp4_parse_frames(p->cache, &tmp, true);
          win_player_take_timing(p, tmp);
          if (p->cache->ui_missed) win_player_read_timing(v);
        }
        win_player_do_seek(v);
        if (v->failed || p->recovering) return;
        // Also leaves the playhead's sample offsets on the stream: read-ahead starts at the first samples of each
        // track, not where the demuxer last read (the end of the file, when the moov trails).
        v->ahead = win_player_buffered_ms(v);
        if (p->stream && p->cache) {
          bool notify_pf = false;
          EnterCriticalSection(&p->cache->mu);
          p->stream->allow_prefetch = !p->scrubbing;
          if (p->stream->allow_prefetch) notify_pf = p->cache->prefetch_play_locked(p->stream.Get());
          LeaveCriticalSection(&p->cache->mu);
          if (notify_pf) p->cache->schedule_notify();
        }
        if (p->want_play && win_player_start_waits(v)) {
          // Not enough of the start yet: wait for it like any restart, instead of playing two frames and stopping.
          win_player_enter_start_wait(v);
        } else if (p->want_play) {
          p->engine->SetPlaybackRate(p->rate);
          HRESULT hr = p->engine->Play();
          if (FAILED(hr)) return win_player_fail(v, "the player cannot resume", hr);
          p->last_present_ms = GetTickCount64();
        }
      }
      if (ev != MF_MEDIA_ENGINE_EVENT_LOADEDMETADATA && (!p->holding_seek_frame() || !p->presented))
        win_player_render_frame(v, true);
      win_player_stood(v);
      win_player_update_timer();
      break;
    }
    case MF_MEDIA_ENGINE_EVENT_SEEKED:
    case MF_MEDIA_ENGINE_EVENT_PLAY:
    case MF_MEDIA_ENGINE_EVENT_PLAYING:
    case MF_MEDIA_ENGINE_EVENT_PAUSE:
    case MF_MEDIA_ENGINE_EVENT_ENDED:
    case MF_MEDIA_ENGINE_EVENT_WAITING:
    case MF_MEDIA_ENGINE_EVENT_TIMEUPDATE:
    case MF_MEDIA_ENGINE_EVENT_PROGRESS:
    case MF_MEDIA_ENGINE_EVENT_DURATIONCHANGE:
    case MF_MEDIA_ENGINE_EVENT_RATECHANGE:
      if (ev == MF_MEDIA_ENGINE_EVENT_WAITING || ev == MF_MEDIA_ENGINE_EVENT_PAUSE) p->observations = 0;
      if (ev == MF_MEDIA_ENGINE_EVENT_ENDED) p->io_paused = false;
      win_player_refresh_state(v, landed);
      if (v->ended && !p->scrub_holding()) {
        p->want_play = false;
        p->io_paused = false;
        if (v->dur >= 0.0) {
          v->pos = v->dur;
          if (v->ahead < v->pos) v->ahead = v->pos;
        }
      } else if (!p->scrub_holding() && (win_player_needs_tick(v) || (ev == MF_MEDIA_ENGINE_EVENT_SEEKED && (landed || p->want_play)) ||
                 ev == MF_MEDIA_ENGINE_EVENT_TIMEUPDATE)) {
        win_player_render_frame(v, false, current && ev == MF_MEDIA_ENGINE_EVENT_TIMEUPDATE);
      }
      if (ev == MF_MEDIA_ENGINE_EVENT_TIMEUPDATE || ev == MF_MEDIA_ENGINE_EVENT_WAITING ||
          ev == MF_MEDIA_ENGINE_EVENT_PROGRESS) {
        win_player_check_io_buffering(v);
      }
      win_player_stood(v);
      win_player_arm_seek(v);
      break;
    case MF_MEDIA_ENGINE_EVENT_ERROR: {
      USHORT err_code = (USHORT)p1;
      HRESULT ext_hr = (HRESULT)p2;
      ComPtr<IMFMediaError> merr;
      if (SUCCEEDED(p->engine->GetError(&merr)) && merr && merr->GetErrorCode() != MF_MEDIA_ENGINE_ERR_NOERROR) {
        err_code = merr->GetErrorCode();
        ext_hr = merr->GetExtendedErrorCode();
      }
      // On machines without an active audio playback device, retry muted once before failing.
      if (ext_hr == MF_E_NO_AUDIO_PLAYBACK_DEVICE && !p->retried_muted) {
        p->retried_muted = true;
        win_player_start_engine(v, true);
        break;
      }
      if (err_code == MF_MEDIA_ENGINE_ERR_DECODE && p->use_dxgi)
        return win_player_video_error(v, "the player cannot decode the stream", ext_hr != S_OK ? ext_hr : E_FAIL);
      if (!v->failed) {
        v->player_failure = (err_code == MF_MEDIA_ENGINE_ERR_DECODE || err_code == MF_MEDIA_ENGINE_ERR_SRC_NOT_SUPPORTED) ? -4 : -1;
        win_player_tell_stages(v, "failed");
        win_player_fail(v, "the player cannot play it", ext_hr != S_OK ? ext_hr : E_FAIL);
      }
      break;
    }
    default:
      break;
  }
  if (p->check_streams && v->ready && !v->failed && !p->recovering && p->engine_ex) {
    p->check_streams = false;
    if (win_player_lost_video(p->engine_ex.Get(), v->vw > 0 && v->vh > 0))
      win_player_video_error(v, "the player lost the video stream", E_FAIL);
  }
}

// ---------------------------------------------------------------------------
// Threadpool workers for grab_frame (op 21) and frames() (op 20)

struct WinGrabJob {
  int vid;
  int grab_gen;
  double ms;
  std::wstring mime;
  WinMediaCache *cache;
};

struct WinGrabDone {
  int vid;
  int grab_gen;
  std::vector<uint8_t> png;
};

static void win_player_grab_done_ui(void *arg) {
  WinGrabDone *d = (WinGrabDone *)arg;
  View *v = win_player_view(d->vid);
  if (v && !v->closed && v->kind == 1 && v->player && v->player->grab_gen == d->grab_gen) {
    v->still.swap(d->png);
    v->still_state = v->still.empty() ? -1 : 2;
    vlog("view %d: frame %s", v->vid, v->still_state == 2 ? "grabbed" : "not grabbed");
    win_player_say_grab(v);
  }
  delete d;
}

static void CALLBACK win_player_grab_worker(PTP_CALLBACK_INSTANCE, void *arg) {
  WinGrabJob *j = (WinGrabJob *)arg;
  std::vector<uint8_t> png;
  win_mf_grab_frame_png(j->cache, j->mime, j->ms, png);
  std::shared_ptr<WinPlayerThread> home = j->cache->home;
  j->cache->release();
  WinGrabDone *done = new WinGrabDone{j->vid, j->grab_gen, std::move(png)};
  delete j;
  if (!win_player_post(home, win_player_grab_done_ui, done)) delete done;
}

struct WinFramesJob {
  int vid;
  WinMediaCache *cache;
  bool timing_only = false;  // from what is cached, for the player: frames() was not asked
};

struct WinFramesDone {
  int vid;
  std::wstring frames;
  WinFrameTiming timing;
  bool timing_only = false;
};

static void win_player_frames_done_ui(void *arg) {
  WinFramesDone *d = (WinFramesDone *)arg;
  View *v = win_player_view(d->vid);
  if (v && !v->closed && v->kind == 1 && v->player && d->timing_only) {
    win_player_take_timing(v->player, d->timing);
    if (v->ready && !v->failed && !v->player->recovering) {
      v->ahead = win_player_buffered_ms(v);
      win_player_stood(v);
    }
  } else if (v && !v->closed && v->kind == 1 && v->player) {
    v->player->frames_running = false;
    std::vector<WinChunkSpan> prev_chunks = std::move(v->player->timing.chunks);
    std::vector<WinChunkSpan> prev_audio = std::move(v->player->timing.audio_chunks);
    v->player->timing = std::move(d->timing);
    if (v->player->timing.chunks.empty() && !prev_chunks.empty()) {
      v->player->timing.chunks = std::move(prev_chunks);
    }
    if (v->player->timing.audio_chunks.empty() && !prev_audio.empty()) {
      v->player->timing.audio_chunks = std::move(prev_audio);
    }
    v->frames.swap(d->frames);
    v->frames_said = true;
    vlog("view %d: frames read (%d characters)", v->vid, (int)v->frames.size());
    if (v->ready && !v->failed && !v->player->recovering) {
      v->ahead = win_player_buffered_ms(v);
      win_player_stood(v);
    }
    win_player_say_frames(v);
  }
  delete d;
}

static void CALLBACK win_player_frames_worker(PTP_CALLBACK_INSTANCE, void *arg) {
  WinFramesJob *j = (WinFramesJob *)arg;
  WinFrameTiming timing;
  std::wstring out = win_mp4_parse_frames(j->cache, &timing, j->timing_only);
  std::shared_ptr<WinPlayerThread> home = j->cache->home;
  j->cache->release();
  WinFramesDone *done = new WinFramesDone{j->vid, std::move(out), std::move(timing), j->timing_only};
  delete j;
  if (!win_player_post(home, win_player_frames_done_ui, done)) delete done;
}

static void win_player_read_timing(View *v) {
  WinMediaCache *cache = v->player->cache;
  cache->add_ref();
  WinFramesJob *job = new WinFramesJob{v->vid, cache, true};
  if (TrySubmitThreadpoolCallback(win_player_frames_worker, job, NULL)) return;
  cache->release();
  delete job;
}

struct WinBytesNews {
  bool read_failed = false, empty_media = false, start_now = false;
  bool changed = false;  // an end, a failure, the engine to start, a read it waited for, the last byte
};

// What the app's bytes, now in the cache, mean for the player. The app hands them over in small pieces (4 KB) many
// times a frame: the view is told, and buffering looked at, when something changed, otherwise at most every 100 ms
// (50 ms for buffering while stopped for bytes).
static void win_player_bytes_came(View *v, const WinBytesNews &news) {
  WinPlayer *p = v->player;
  ULONGLONG now = GetTickCount64();
  if (news.changed || now - p->last_read_ui_ms >= 100) {
    p->last_read_ui_ms = now;
    if (!news.read_failed && !news.empty_media && v->ready && !v->failed && !p->recovering) v->ahead = win_player_buffered_ms(v);
    win_player_stood(v);
  }
  if (news.read_failed) {
    win_player_fail(v, "its file could not be read", E_FAIL);
  } else if (news.empty_media) {
    v->player_failure = -4;
    win_player_fail(v, "empty media", E_FAIL);
  } else if (news.start_now) {
    win_player_start_engine(v);
  } else if (v->ready && !v->failed && !p->recovering &&
             (news.changed || now - p->last_io_check_ms >= (p->io_paused ? 50u : 100u))) {
    win_player_check_io_buffering(v);
  }
}

static void win_player_close(View *v);
static void win_player_set_visible(View *v, bool vis);
static void win_player_device_lost(View *v);
static void win_player_device_restored(View *v);
static void win_player_control(View *v, int op, double value);
static bool win_player_can_copy_frame(View *v);

#include "win_player_thread.h"

// ---------------------------------------------------------------------------
// Public hooks called from win_views.cpp

static void win_player_create_layer(View *v) {
  WinPlayer *p = v->player;
  IDCompositionDevice *dc = (IDCompositionDevice *)mb_render_dcomp();
  if (!dc || !create_view_visuals(v) || FAILED(dc->CreateVisual(&p->pic)) ||
      FAILED(v->content->AddVisual(p->pic.Get(), FALSE, NULL))) {
    p->layer_failed = true;
    release_view_visuals(v);
    p->pic.Reset();
  }
  win_player_hang(v);
}

static bool win_player_init(View *v, const std::wstring &mime) {
  if (!win_player_ensure_mf()) return false;
  v->mime = mime;
  v->touch = "through";
  WinPlayer *p = new WinPlayer();
  p->t_init = GetTickCount64();
  p->vid = v->vid;
  p->video = _wcsnicmp(mime.c_str(), L"video/", 6) == 0;  // until MF identifies the tracks
  p->scrub_cancel = std::make_shared<WinScrubCancel>();
  p->cache = new WinMediaCache(v->vid);
  v->player = p;
  win_player_create_layer(v);
  if (win_player_threaded && !win_player_link(v)) {
    if (v->content && p->pic) v->content->RemoveVisual(p->pic.Get());
    release_view_visuals(v);
    v->player = NULL;
    p->cache->release();
    delete p;
    return false;
  }
  return true;
}

static void win_player_close(View *v) {
  WinPlayer *p = v ? v->player : NULL;
  if (!p) return;
  v->player = NULL;
  std::shared_ptr<WinPlayerThread> link = std::move(p->link);
  win_scrub_reset(p);
  p->grab_gen++;
  if (p->cache) p->cache->close();
  win_player_end_engine(v, p);
  if (p->pic) {
    p->pic->SetContent(NULL);
    if (v->content) v->content->RemoveVisual(p->pic.Get());
    p->pic.Reset();
  }
  p->chain.Reset();
  p->wic_frame.Reset();
  p->wic_factory.Reset();
  if (p->cache) {
    p->cache->release();
    p->cache = NULL;
  }
  delete p;
  if (link) link->close();
  win_player_update_timer();
}

static void win_player_placed(View *v, double pw, double ph) {
  WinPlayer *p = v ? v->player : NULL;
  if (!p) return;
  p->place_w = pw;
  p->place_h = ph;
  win_player_layer_transform(p);
  if (p->link) win_player_tell_layer(v);
}

// Keeps the manager alive across TDR so live IMFMediaEngine instances switch seamlessly when
// win_player_device_restored_global() calls IMFDXGIDeviceManager::ResetDevice() on the new D3D11 device.
static void win_player_device_lost_global(void) {
  win_player_dxgi_ui.state = 0;
}

static void win_player_device_restored_global(void) {
  win_player_dxgi_ui.state = 0;
  if (win_player_dxgi_ui.mgr) win_player_get_dxgi_manager();
}

static void win_player_device_lost(View *v) {
  WinPlayer *p = v ? v->player : NULL;
  if (!p) return;
  if (p->pic) {
    p->pic->SetContent(NULL);
    if (v->content) v->content->RemoveVisual(p->pic.Get());
    p->pic.Reset();
  }
  p->chain.Reset();
  p->chain_w = 0;
  p->chain_h = 0;
  p->presented = p->layer_failed = p->layer_waiting = false;
  p->observations = 0;
  v->drawn = 0;
  win_player_stood(v);
  if (p->link) {
    win_player_tell_layer(v);
    int gen = ++p->link->layer_gen;
    p->link->send([gen](View *own) {
      win_player_here->own_layer_gen = gen;
      win_player_device_lost(own);
    });
  }
  win_player_update_timer();
}

static void win_player_device_restored(View *v) {
  WinPlayer *p = v ? v->player : NULL;
  if (!p || v->failed || !win_player_device()) return;
  p->device_removed = false;
  p->observations = 0;
  if (p->layer_waiting) {
    if (p->link) win_player_tell_layer(v);
    return;
  }
  IDCompositionDevice *dc = win_player_here ? NULL : (IDCompositionDevice *)mb_render_dcomp();
  if (!win_player_here && !p->pic) {
    if (!dc || !v->content || FAILED(dc->CreateVisual(&p->pic)) || !p->pic ||
        FAILED(v->content->AddVisual(p->pic.Get(), FALSE, NULL))) {
      p->pic.Reset();
      p->layer_failed = true;
    }
    win_player_hang(v);
  }
  if (!win_player_layer_ok(v) || p->layer_failed) return;
  if (p->link) {
    p->link->restored();
    return;
  }
  if (win_player_lost_decoder(v)) return;
  win_player_layer_transform(p);
  if (p->scrub_served && p->scrub_frames && p->scrub_shown_ms >= 0.0) {
    win_scrub_show(v, p->scrub_shown_ms);
  } else {
    win_player_render_frame(v, true);
  }
  win_player_update_timer();
}

static void win_player_set_visible(View *v, bool vis) {
  WinPlayer *p = v ? v->player : NULL;
  if (!p) return;
  bool was = p->visible;
  p->visible = vis;
  if (p->link) {
    win_player_tell_layer(v);
    return;
  }
  if (!vis) {
    p->observations = 0;
    // Hidden playback advances without Present. Never rewind to the last
    // visible frame if the first upload after showing fails.
    if (!p->want_play && p->presented_pts >= 0) p->seek_from_pts = p->presented_pts;
    p->presented = false;
    p->presented_pts = INT64_MIN;
  }
  if (vis && !win_player_layer_ok(v)) return;
  if (vis && !was && p->engine) {
    win_player_render_frame(v, true);
  }
  win_player_update_timer();
}

static bool win_player_can_copy_frame(View *v) {
  WinPlayer *p = v ? v->player : NULL;
  return p && p->engine && p->visible && !v->closed && !v->failed && v->drawn && p->frame_current && p->presented &&
         !p->scrub_holding() && !p->scrub_landing && !p->seeking && !p->has_pending_seek &&
         v->vw > 0 && v->vh > 0;
}

static void win_player_grab_shown(View *v, double side) {
  WinPlayer *p = v->player;
  v->still_state = 1;
  v->still.clear();
  if (!win_player_can_copy_frame(v)) {
    v->still_state = -1;
    win_player_say_grab(v);
    return;
  }
  double longest = (double)(v->vw > v->vh ? v->vw : v->vh);
  double q = (side > 0.0 && longest > side) ? side / longest : 1.0;
  int out_w = (int)lround((double)v->vw * q);
  int out_h = (int)lround((double)v->vh * q);
  if (out_w < 1) out_w = 1;
  if (out_h < 1) out_h = 1;
  std::vector<uint8_t> bgra, bgr, jpg;
  int bw = 0, bh = 0;
  if (win_player_transfer_to_bgra(p, out_w, out_h, bgra) &&
      win_bgra_to_bgr24(bgra.data(), out_w * 4, 0, 0, out_w, out_h, 0, bgr, bw, bh) &&
      win_encode_bgr24(bgr.data(), bw, bh, true, jpg)) {
    v->still.swap(jpg);
  }
  v->still_state = v->still.empty() ? -1 : 2;
  vlog("view %d: frame %s", v->vid, v->still_state == 2 ? "grabbed" : "not grabbed");
  win_player_say_grab(v);
}

static void win_player_snap(View *v) {
  if (v->player && v->player->link) {
    win_player_ask_snap(v);
    return;
  }
  if (!win_player_can_copy_frame(v) || !v->shown || !v->placed) return;
  WinPlayer *p = v->player;
  std::vector<uint8_t> bgra;
  if (win_player_transfer_to_bgra(p, v->vw, v->vh, bgra)) {
    // Set opaque alpha for premultiplied BGRA snapshot composition.
    for (size_t i = 3; i < bgra.size(); i += 4) bgra[i] = 255;
    v->snap.swap(bgra);
    v->snap_w = v->vw;
    v->snap_h = v->vh;
  }
}

// Take the engine to `ms` (an exact or approximate seek): coalesced with the request in flight, queued while one is.
static void win_player_seek_to(View *v, double ms, bool approximate) {
  WinPlayer *p = v->player;
  p->scrub_owed_ms = -1.0;  // the engine is asked now
  if (!p->recovering && (p->seeking || (p->holding_seek_frame() && p->frame_current)) &&
      p->seek_seconds == ms / 1000.0 && p->seek_near == approximate) {
    if (p->has_pending_seek) {
      p->has_pending_seek = false;
      p->pending_seek_ms = v->pos = ms;
      p->pending_seek_near = approximate;
      win_player_stood(v);
    } else if (!p->seeking && !p->presented && p->frame_current) {
      p->scrub_landing = false;
      v->pos = ms;
      win_player_stood(v);
      win_player_render_frame(v, true);
    }
    win_player_resume_if_paused(v);
    return;
  }
  p->observations = 0;
  bool replacing = p->picture == WinPlayer::Picture::Landed;
  if (replacing && !p->recovering && !win_player_end_seek_wait(v)) return;
  p->has_pending_seek = true;
  p->pending_seek_ms = ms;
  p->pending_seek_near = approximate;
  if (!v->ready || p->seeking || p->recovering) {
    v->pos = ms;
    win_player_stood(v);
  } else {
    win_player_do_seek(v, replacing);
  }
}

static void win_player_control(View *v, int op, double value) {
  WinPlayer *p = v ? v->player : NULL;
  if (!p || (v->failed && op <= 11)) return;
  if (p->link) return win_player_ask(v, op, value);
  switch (op) {
    case 1: {  // play
      double resume_ms = -1.0;
      if (p->scrubbing || p->scrub_served || p->scrub_landing) {
        if (p->scrub_served) resume_ms = p->scrub_shown_ms;
        else if (p->scrub_owed_ms >= 0.0) resume_ms = p->scrub_owed_ms;
        win_scrub_on(v, false, false);
        p->scrub_landing = false;
      }
      if (p->holding_seek_frame()) p->picture = WinPlayer::Picture::Normal;
      p->io_paused = false;
      p->want_play = true;
      if (p->engine && v->ready && !p->recovering) {
        HRESULT hr = S_OK;
        if (p->seek_drive) {
          hr = win_player_restore_seek(p);
          if (FAILED(hr)) return win_player_fail(v, "the player cannot resume", hr);
        }
        if (resume_ms >= 0.0) {
          v->ended = 0;
          p->has_pending_seek = true;
          p->pending_seek_ms = resume_ms;
          p->pending_seek_near = false;
        } else if (!p->has_pending_seek && v->ended) {
          p->has_pending_seek = true;
          p->pending_seek_ms = 0.0;
          p->pending_seek_near = false;
        }
        if (p->has_pending_seek && !p->seeking) {
          win_player_do_seek(v);
          if (v->failed || p->recovering) return;
        }
        // Paused short of 2 s of media: wait for it like the first play, instead of playing and stopping again (a
        // seek just made that landed at once waits already).
        if (!p->io_paused && !p->seeking && !p->has_pending_seek && p->engine->IsPaused() && win_player_start_waits(v))
          win_player_enter_start_wait(v);
        if (p->io_paused) break;
        if (!p->seek_drive) p->engine->SetPlaybackRate(p->rate);
        hr = p->engine->Play();
        if (FAILED(hr)) return win_player_fail(v, "the player cannot resume", hr);
        p->last_present_ms = GetTickCount64();
      }
      win_player_update_timer();
      break;
    }
    case 2:  // pause
      p->observations = 0;
      p->io_paused = false;
      p->want_play = false;
      if (p->seeking && !p->recovering) win_player_drive_seek(v);
      else if (p->engine) p->engine->Pause();
      v->playing = v->buffering = 0;
      v->buf_since = 0;
      win_player_stood(v);
      win_player_arm_seek(v);
      break;
    case 3:   // exact seek
    case 11: {  // approximate/keyframe seek
      p->io_paused = false;
      double ms = value > 0.0 ? value : 0.0;
      if (v->dur > 0 && ms > v->dur) ms = v->dur;
      bool approximate = op == 11;
      if (op == 3 && p->scrubbing && !p->recovering && v->ready && !p->scrub_unavailable &&
          (win_player_known_video(v) || (p->engine && p->engine->HasVideo()))) {
        bool shown = win_scrub_to(v, ms);
        if (shown || p->scrub_decoding) {  // a miss waits for its window: the engine is not asked meanwhile
          if (!shown) {
            p->scrub_owed_ms = ms;
            p->has_pending_seek = false;  // an older target queued for the engine is superseded, as by a hit
          }
          v->pos = ms;
          v->ended = 0;
          win_player_stood(v);
          return;
        }
      }
      if (op == 11 && p->scrub_served) p->scrub_served = false;
      win_player_seek_to(v, ms, approximate);
      break;
    }
    case 9:  // scrub on/off
      p->observations = 0;
      win_scrub_on(v, value > 0.0, true);
      break;
    case 4:  // playback rate
      if (value > 0.0) {
        p->rate = value;
        v->rate = value;
        if (p->engine && !p->recovering && !p->seek_drive) win_player_set_rate(p, value);
        win_player_stood(v);
      }
      break;
    case 10:  // volume
      p->volume = value < 0.0 ? 0.0 : value > 1.0 ? 1.0 : value;
      if (p->engine && !p->recovering) p->engine->SetVolume(p->volume);
      break;
    case 20:  // frames()
      if (!v->frames_said && !p->frames_running) {
        p->frames_running = true;
        p->cache->add_ref();
        WinFramesJob *job = new WinFramesJob{v->vid, p->cache};
        if (!TrySubmitThreadpoolCallback(win_player_frames_worker, job, NULL)) {
          p->frames_running = false;
          p->cache->release();
          delete job;
          v->frames.clear();
          v->frames_said = true;
          win_player_say_frames(v);
        }
      }
      break;
    case 21: {  // grab_frame(ms)
      v->still_state = 1;
      v->still.clear();
      int g = ++p->grab_gen;
      p->cache->add_ref();
      WinGrabJob *job = new WinGrabJob{v->vid, g, value, v->mime, p->cache};
      if (!TrySubmitThreadpoolCallback(win_player_grab_worker, job, NULL)) {
        p->cache->release();
        delete job;
        v->still_state = -1;
        win_player_say_grab(v);
      }
      break;
    }
    case 22:  // grab_shown(side)
      p->grab_gen++;
      win_player_grab_shown(v, value);
      break;
    case 23:  // give_up_grab
      p->grab_gen++;
      if (v->still_state == 1) v->still_state = 0;
      break;
  }
}

static int32_t win_player_read_next(View *v, double *out) {
  WinPlayer *p = v ? v->player : NULL;
  if (!p || !p->cache) return 0;
  int32_t res = 0;
  EnterCriticalSection(&p->cache->mu);
  while (!p->cache->unread_rids.empty()) {
    int rid = p->cache->unread_rids.front();
    p->cache->unread_rids.pop_front();
    if (rid < 0) {
      res = rid;
      break;
    }
    auto it = p->cache->active_reads.find(rid);
    if (it == p->cache->active_reads.end()) continue;
    it->second.asked = true;
    out[0] = (double)it->second.start;
    out[1] = (double)it->second.len;
    res = rid;
    break;
  }
  LeaveCriticalSection(&p->cache->mu);
  return res;
}

// The app's bytes go into the cache on the UI thread, whatever the player is doing: its engine may be waiting for them.
static void win_player_read_answer(View *v, int32_t req, const uint8_t *data, int32_t n, double total_arg, int32_t more) {
  WinPlayer *p = v ? v->player : NULL;
  if (!p || !p->cache) return;
  WinMediaCache *c = p->cache;
  std::vector<WinMediaCache::ReadyRead> to_invoke;
  WinBytesNews news;
  bool &read_failed = news.read_failed, &empty_media = news.empty_media, &start_now = news.start_now;
  bool need_notify = false;
  bool had_all = p->all_bytes;

  EnterCriticalSection(&c->mu);
  auto it = c->active_reads.find(req);
  if (it != c->active_reads.end()) {
    if (total_arg == -2.0) {
      c->active_reads.erase(it);
      c->failed = true;
      read_failed = true;
    } else {
      if (total_arg >= 0.0) c->total = (int64_t)total_arg;
      if (n > 0 && data) {
        if (c->write_store_locked(it->second.cursor, data, (size_t)n)) {
          c->add_range_locked(it->second.cursor, it->second.cursor + (uint64_t)n);
          it->second.cursor += (uint64_t)n;
          c->given += (double)n;
        } else {
          c->failed = true;
          read_failed = true;
        }
      }
      if (!more) {
        if (it->second.cursor == it->second.start) {
          if (c->total < 0) c->total = (int64_t)it->second.start;
          else if ((int64_t)it->second.start < c->total) {
            c->failed = true;
            read_failed = true;
          }
        } else if (c->total < 0 && it->second.cursor < it->second.start + it->second.len) {
          c->total = (int64_t)it->second.cursor;
        }
        c->active_reads.erase(it);
      }
      if (!c->failed && !p->engine_started) {
        if (c->total == 0) empty_media = true;
        else if (c->total > 0 || (!more && c->given > 0)) start_now = true;
      }
    }
    c->collect_ready_async_locked(to_invoke);
    if (!c->closed && !c->failed) {
      if (c->ask_waiting_locked()) need_notify = true;
      if (p->engine && v->ready && !p->recovering && !p->scrubbing && p->stream) {
        if (c->prefetch_play_locked(p->stream.Get())) need_notify = true;
      }
    }
  }
  p->all_bytes = c->total > 0 && c->cached_end_locked(0) == (uint64_t)c->total;
  v->given = c->given;
  if (c->total >= 0) v->total = (double)c->total;
  LeaveCriticalSection(&c->mu);

  WakeAllConditionVariable(&c->cv);
  if (need_notify) c->schedule_notify();
  bool woke = !to_invoke.empty();
  c->invoke_ready(to_invoke);
  news.changed = read_failed || empty_media || start_now || !more || woke || (p->all_bytes && !had_all);
  if (p->link) win_player_tell_bytes(v, news);
  else win_player_bytes_came(v, news);
}
