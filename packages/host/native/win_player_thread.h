// A player on a thread of its own. Any call into Media Foundation or Direct3D can take seconds (a cold disk, a driver,
// the sound output); here it holds up that one player's picture, never the window nor another player.
//
// The player's code (win_player.h, win_scrub.h) runs as it is, on the thread, over a View and a WinPlayer only the
// thread knows. The window's View has a WinPlayer too, of which only the layer and the byte cache are used, and `link`:
//
//   UI thread  -> player: what is asked (win_player_ask), the layer (win_player_tell_layer), news of the app's bytes.
//                 A queue, never waited for. Engine callbacks and workers' results come by the same queue, so there is
//                 one place that changes the player.
//   player -> UI thread:  how it stands (WinPlayerSaid, only the last one counts) and, in order, what is to be done
//                 there (`gifts`: the swap chain to hang, ready, failed, a grabbed frame), by one mb_app_call at a time.
//
// The app may read right after it asked: the UI thread writes down what was asked (a seek's place, paused), and what
// the player said before it had done that is not taken for the answer (`seq`).
//
// The app's bytes go into the cache on the UI thread, as an engine that holds the player's thread may wait for them.
//
// The device is the player's own, on the window's adapter, so no frame of the window waits for a lock an engine holds.
// The thread presents; the UI thread hangs a swap chain in the visual once, when it has its first picture, with its
// size in the same commit. A size change is a new chain: the old one, at its size, is shown until then. A device that
// is lost is noticed and made again by the thread.
//
// A close hands the player over and is done: the thread lets go of it once it is through with what it is in. The
// process's end does not wait for it either. Included by win_player.h.
#pragma once

static bool win_player_threaded = true;  // off: players run on the UI thread
static std::atomic<int> win_player_threads{0};

// How a player stands, for the window's View. Zeroed before it is filled: compared as bytes.
struct WinPlayerSaid {
  double dur, pos, rate, ahead;
  uint64_t seq;
  ULONGLONG buf_since;
  int playing, vw, vh, drawn, buffering, ended, ready, loaded, loading, state, failure, layer_gen;
};

struct WinLayerSaid {
  double w, h;
  int there, failed, waiting, visible;
};

struct WinPlayerThread : std::enable_shared_from_this<WinPlayerThread> {
  struct Call {
    std::function<void(View *)> run;
    bool must = false;  // run even with the player gone (NULL): it holds something
    int op = 0;         // win_player_control's
    double value = 0;
    uint64_t seq = 0;
  };

  int vid = 0;
  SRWLOCK lock = SRWLOCK_INIT;  // to `said_posted`
  CONDITION_VARIABLE more = CONDITION_VARIABLE_INIT;
  std::deque<Call> calls;
  bool closing = false, over = false;
  ULONGLONG closing_since = 0;
  WinBytesNews news;
  bool news_waits = false;
  WinPlayerSaid said = {};
  std::vector<std::function<void(View *)>> gifts;
  bool said_posted = false;

  // The UI thread's.
  uint64_t asked = 0;  // the last op that sets what WinPlayerSaid tells
  int state = 0;
  WinLayerSaid layer = {};
  int layer_gen = 0;  // one more each time the visual is lost: an older picture is not shown in the new one
  bool adapter_told = false;

  // The player's thread's.
  View *own = NULL;
  uint64_t done = 0;
  int own_layer_gen = 0;
  WinPlayerDxgi dxgi;
  ComPtr<IDXGIAdapter> adapter;
  ComPtr<ID3D11Device> dev;
  ComPtr<ID3D11DeviceContext> ctx;
  double device_tried = -1e9, ticked = -1e9;

  static double now_ms() {
    LARGE_INTEGER t, f;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
  }

  // ---- to the player, from any thread

  bool put(Call call) {
    AcquireSRWLockExclusive(&lock);
    bool ok = !over;
    if (ok) {
      // Only the last of these in a row counts: a player that is held up does not go through each place of a scrub.
      Call *last = calls.empty() ? NULL : &calls.back();
      bool latest = call.op == 3 || call.op == 4 || call.op == 10 || call.op == 11;
      if (last && latest && last->op == call.op) *last = std::move(call);
      else calls.push_back(std::move(call));
      WakeConditionVariable(&more);
    }
    ReleaseSRWLockExclusive(&lock);
    return ok;
  }

  bool send(std::function<void(View *)> run) {
    Call call;
    call.run = std::move(run);
    return put(std::move(call));
  }

  bool post(void (*fn)(void *), void *arg) {
    Call call;
    call.run = [fn, arg](View *) { fn(arg); };
    call.must = true;
    return put(std::move(call));
  }

  void tell_news(const WinBytesNews &n) {
    AcquireSRWLockExclusive(&lock);
    news.read_failed |= n.read_failed;
    news.empty_media |= n.empty_media;
    news.start_now |= n.start_now;
    news.changed |= n.changed;
    bool first = !news_waits;
    news_waits = true;
    ReleaseSRWLockExclusive(&lock);
    if (first) send([this](View *v) { take_news(v); });
  }

  void close() {
    AcquireSRWLockExclusive(&lock);
    closing = true;
    closing_since = GetTickCount64();
    WakeConditionVariable(&more);
    ReleaseSRWLockExclusive(&lock);
  }

  // The window's device is there again: with another adapter, or the player's own gone too, that is made anew.
  void restored();

  // ---- the player's thread

  static DWORD WINAPI proc(LPVOID arg) {
    auto *start = (std::pair<std::shared_ptr<WinPlayerThread>, HMODULE> *)arg;
    std::shared_ptr<WinPlayerThread> t = std::move(start->first);
    HMODULE dll = start->second;  // a host's DLL stays loaded until the thread is over
    delete start;
    HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    win_player_here = t.get();
    t->loop();
    t->end();
    win_player_here = NULL;
    t.reset();
    --win_player_threads;
    if (SUCCEEDED(co)) CoUninitialize();
    FreeLibraryAndExitThread(dll, 0);
  }

  void loop() {
    for (;;) {
      DWORD wait = win_player_needs_tick(own) ? 0 : lost_device() ? 500 : INFINITE;
      if (!run_calls(wait)) return;
      if (lost_device()) make_device_again();
      if (!win_player_needs_tick(own) || !pace()) continue;
      if (!run_calls(0)) return;  // what came while it waited goes first
      if (!win_player_needs_tick(own)) continue;
      ticked = now_ms();
      win_player_tick(own);
      publish();
    }
  }

  // Does what was asked by now, or by `wait` ms. False: closed.
  bool run_calls(DWORD wait) {
    AcquireSRWLockExclusive(&lock);
    if (calls.empty() && !closing && wait) SleepConditionVariableSRW(&more, &lock, wait, 0);
    for (size_t n = calls.size(); n && !closing; --n) {
      Call call = std::move(calls.front());
      calls.pop_front();
      ReleaseSRWLockExclusive(&lock);
      if (call.seq) done = call.seq;
      call.run(own);
      publish();
      AcquireSRWLockExclusive(&lock);
    }
    bool open = !closing;
    ReleaseSRWLockExclusive(&lock);
    return open;
  }

  // Waits for the next vsync. False: it waited by the clock (DWM does not compose, as on a machine with no display) and
  // something came before the time was up.
  bool pace() {
    double t0 = now_ms();
    if (SUCCEEDED(WIN_PLAYER_VSYNC(vid)) && now_ms() - t0 >= 2) return true;
    AcquireSRWLockExclusive(&lock);
    double left = ticked + 16.0 - now_ms();
    if (left >= 1 && calls.empty() && !closing) {
      SleepConditionVariableSRW(&more, &lock, (DWORD)left, 0);
      left = ticked + 16.0 - now_ms();
    }
    bool go = !closing && (left < 1 || calls.empty());
    ReleaseSRWLockExclusive(&lock);
    return go;
  }

  void end() {
    own->closed = true;
    win_player_close(own);
    delete own;
    own = NULL;
    std::deque<Call> rest;
    std::vector<std::function<void(View *)>> not_given;  // let go of below, not under the lock: one may hold a swap chain
    AcquireSRWLockExclusive(&lock);
    over = true;
    rest.swap(calls);
    not_given.swap(gifts);
    ULONGLONG took = GetTickCount64() - closing_since;
    ReleaseSRWLockExclusive(&lock);
    for (Call &call : rest)
      if (call.must) call.run(NULL);
    not_given.clear();
    ctx.Reset();
    dev.Reset();
    dxgi.mgr.Reset();
    adapter.Reset();
    if (took >= 5000) vlog("view %d: its player was held up for %llu ms as it closed", vid, (unsigned long long)took);
  }

  void take_news(View *v) {
    AcquireSRWLockExclusive(&lock);
    WinBytesNews n = news;
    news = WinBytesNews();
    news_waits = false;
    ReleaseSRWLockExclusive(&lock);
    WinPlayer *p = v->player;
    WinMediaCache *c = p->cache;
    bool notify = false;
    EnterCriticalSection(&c->mu);
    p->all_bytes = c->total > 0 && c->cached_end_locked(0) == (uint64_t)c->total;
    v->given = c->given;
    if (c->total >= 0) v->total = (double)c->total;
    if (!c->closed && !c->failed && p->engine && v->ready && !p->recovering && !p->scrubbing && p->stream)
      notify = c->prefetch_play_locked(p->stream.Get());
    LeaveCriticalSection(&c->mu);
    if (notify) c->schedule_notify();
    win_player_bytes_came(v, n);
  }

  // ---- to the UI thread

  // How it stands, told where it changed.
  void publish() {
    if (own->closed) return;
    WinPlayer *p = own->player;
    WinPlayerSaid now;
    memset(&now, 0, sizeof now);
    now.dur = own->dur;
    now.pos = own->pos;
    now.rate = own->rate;
    now.ahead = own->ahead;
    now.seq = done;
    now.buf_since = own->buf_since;
    now.playing = own->playing;
    now.vw = own->vw;
    now.vh = own->vh;
    now.drawn = own->drawn;
    now.buffering = own->buffering;
    now.ended = own->ended;
    now.ready = own->ready;
    now.loaded = own->loaded;
    now.loading = own->loading;
    now.state = p ? win_player_state(own) : 0;
    now.failure = own->player_failure;
    now.layer_gen = own_layer_gen;
    AcquireSRWLockExclusive(&lock);
    bool tell = (memcmp(&now, &said, sizeof now) || !gifts.empty()) && !said_posted && !closing;
    said = now;
    if (tell) said_posted = true;
    ReleaseSRWLockExclusive(&lock);
    if (!tell) return;
    auto *self = new std::shared_ptr<WinPlayerThread>(shared_from_this());
    if (mb_app_call(heard_ui, self)) return;
    delete self;
    AcquireSRWLockExclusive(&lock);
    said_posted = false;
    ReleaseSRWLockExclusive(&lock);
  }

  // Done on the UI thread, after it has what publish says now.
  void give(std::function<void(View *)> gift) {
    AcquireSRWLockExclusive(&lock);
    gifts.push_back(std::move(gift));
    ReleaseSRWLockExclusive(&lock);
    publish();
  }

  static void heard_ui(void *arg) {
    std::shared_ptr<WinPlayerThread> t = std::move(*(std::shared_ptr<WinPlayerThread> *)arg);
    delete (std::shared_ptr<WinPlayerThread> *)arg;
    std::vector<std::function<void(View *)>> todo;
    AcquireSRWLockExclusive(&t->lock);
    WinPlayerSaid now = t->said;
    todo.swap(t->gifts);
    t->said_posted = false;
    ReleaseSRWLockExclusive(&t->lock);
    View *v = find(t->vid);
    if (!v || v->closed || !v->player || v->player->link != t) return;
    v->dur = now.dur;
    v->ahead = now.ahead;
    v->vw = now.vw;
    v->vh = now.vh;
    if (now.layer_gen == t->layer_gen) v->drawn = now.drawn;
    v->ready = now.ready;
    v->loaded = now.loaded != 0;
    v->loading = now.loading != 0;
    v->player_failure = now.failure;
    t->state = now.state;
    if (now.seq >= t->asked) {
      v->pos = now.pos;
      v->rate = now.rate;
      v->playing = now.playing;
      v->buffering = now.buffering;
      v->buf_since = now.buf_since;
      v->ended = now.ended;
    }
    for (auto &gift : todo) gift(v);
    stood(v);
  }

  // ---- its device

  // Made as it is first asked for. One that could not be is lost_device's: made again by the loop alone, so that what
  // goes with a new device is always done.
  ID3D11Device *device() {
    if (dev || !adapter || device_tried > 0) return dev.Get();
    device_tried = now_ms();
    HRESULT hr = E_FAIL;
    for (UINT video : {(UINT)D3D11_CREATE_DEVICE_VIDEO_SUPPORT, 0u}) {
      hr = WIN_PLAYER_MAKE_DEVICE(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, NULL,
                                                    D3D11_CREATE_DEVICE_BGRA_SUPPORT | video, NULL, 0,
                                                    D3D11_SDK_VERSION, &dev, NULL, &ctx));
      if (SUCCEEDED(hr)) break;
      dev.Reset();
      ctx.Reset();
    }
    if (!dev) {
      vlog("view %d: its player has no device (0x%08lx)", vid, (unsigned long)hr);
      return NULL;
    }
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(dev.As(&mt))) mt->SetMultithreadProtected(TRUE);  // the engine's threads use it too
    dxgi.state = 0;
    if (dxgi.mgr) win_player_get_dxgi_manager();
    return dev.Get();
  }

  void let_go_of_device() {
    dev.Reset();
    ctx.Reset();
    dxgi.state = 0;
    device_tried = -1e9;
  }

  bool lost_device() const {
    return !own->failed && (own->player->device_removed || (adapter && !dev && device_tried > 0));
  }

  void make_device_again() {
    if (now_ms() - device_tried < 500) return;
    if (!dev || FAILED(dev->GetDeviceRemovedReason())) let_go_of_device();
    if (!device()) return;
    win_player_device_lost(own);
    win_player_device_restored(own);
    publish();
  }
};

static ID3D11Device *win_player_device(void) {
  return win_player_here ? win_player_here->device() : (ID3D11Device *)mb_render_device();
}
static ID3D11DeviceContext *win_player_context(void) {
  if (!win_player_here) return (ID3D11DeviceContext *)mb_render_context();
  return win_player_here->device() ? win_player_here->ctx.Get() : NULL;
}
static WinPlayerDxgi &win_player_dxgi(void) { return win_player_here ? win_player_here->dxgi : win_player_dxgi_ui; }

static std::shared_ptr<WinPlayerThread> win_player_home(void) {
  return win_player_here ? win_player_here->shared_from_this() : nullptr;
}
static bool win_player_post(const std::shared_ptr<WinPlayerThread> &home, void (*fn)(void *), void *arg) {
  return home ? home->post(fn, arg) : mb_app_call(fn, arg) != 0;
}

static View *win_player_view(int vid) {
  if (!win_player_here) return find(vid);
  View *own = win_player_here->own;
  return own && !own->closed && own->vid == vid ? own : NULL;
}

static void win_player_stood(View *v) {
  if (win_player_here) win_player_here->publish();
  else stood(v);
}

static void win_player_ask_frame(void) {
  if (win_player_here) win_player_here->give([](View *) { mb_host_request_frame(); });
  else mb_host_request_frame();
}

static void win_player_say_ready(View *v) {
  if (!win_player_here) return tell(v, 1);
  v->told = true;
  win_player_here->give([](View *shown) { tell(shown, 1); });
}

static void win_player_say_failed(View *v, const char *why, HRESULT hr) {
  if (!win_player_here) return fail(v, why, hr);
  if (v->closed || v->failed) return;
  v->failed = true;
  win_player_here->give([why, hr](View *shown) { fail(shown, why, hr); });
}

static void win_player_say_grab(View *v) {
  if (!win_player_here) {
    grabs.push_back({v->vid, v->still_state == 2 ? 1 : -1});
    mb_host_request_frame();
    return;
  }
  auto still = std::make_shared<std::vector<uint8_t>>(std::move(v->still));
  v->still.clear();
  int gen = v->player->grab_gen, state = v->still_state;
  win_player_here->give([still, gen, state](View *shown) {
    if (shown->player->grab_gen != gen) return;
    shown->still.swap(*still);
    shown->still_state = state;
    grabs.push_back({shown->vid, state == 2 ? 1 : -1});
    mb_host_request_frame();
  });
}

static void win_player_say_frames(View *v) {
  if (!win_player_here) return mb_host_request_frame();
  std::wstring frames = v->frames;
  win_player_here->give([frames](View *shown) {
    shown->frames = frames;
    shown->frames_said = true;
    mb_host_request_frame();
  });
}

// The UI thread's: the player's swap chain put in the visual, one made again too.
static void win_player_hang(View *v) {
  WinPlayer *p = v->player;
  if (!p->link || !p->pic || !p->chain) return;
  HRESULT hr = p->pic->SetContent(p->chain.Get());
  if (FAILED(hr)) vlog("view %d: its player's pictures cannot be shown (0x%08lx)", v->vid, (unsigned long)hr);
  win_player_layer_transform(p);
  mb_render_commit_soon();
}

static void win_player_shown(View *v) {
  if (!win_player_here) return mb_render_commit_soon();
  WinPlayer *p = v->player;
  if (p->chain_hung) return;
  p->chain_hung = true;
  ComPtr<IDXGISwapChain1> chain = p->chain;
  int w = p->chain_w, h = p->chain_h, gen = win_player_here->own_layer_gen;
  win_player_here->give([chain, w, h, gen](View *shown) {
    WinPlayer *side = shown->player;
    if (side->link->layer_gen != gen) return;
    side->chain = chain;
    side->chain_w = w;
    side->chain_h = h;
    win_player_hang(shown);
  });
}

// ---- the UI thread's side

static int win_player_linked_state(const WinPlayer *p) { return p->link->state; }

static ComPtr<IDXGIAdapter> win_player_window_adapter(void) {
  ComPtr<IDXGIDevice> xdev;
  ComPtr<IDXGIAdapter> adapter;
  ID3D11Device *dev = (ID3D11Device *)mb_render_device();
  if (dev && SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&xdev)))) xdev->GetAdapter(&adapter);
  return adapter;
}

static bool win_player_same_adapter(IDXGIAdapter *a, IDXGIAdapter *b) {
  DXGI_ADAPTER_DESC da = {}, db = {};
  return a && b && SUCCEEDED(a->GetDesc(&da)) && SUCCEEDED(b->GetDesc(&db)) &&
         !memcmp(&da.AdapterLuid, &db.AdapterLuid, sizeof da.AdapterLuid);
}

inline void WinPlayerThread::restored() {
  ComPtr<IDXGIAdapter> now = win_player_window_adapter();
  adapter_told = now != NULL;
  send([this, now](View *v) {
    bool same = win_player_same_adapter(adapter.Get(), now.Get());
    adapter = now;
    if (!same || (dev && FAILED(dev->GetDeviceRemovedReason()))) {
      let_go_of_device();
      win_player_device_lost(v);  // its swap chain is the old one's
    }
    win_player_device_restored(v);
  });
}

// Where the player shows, told where it changed.
static void win_player_tell_layer(View *v) {
  WinPlayer *p = v->player;
  WinPlayerThread *t = p->link.get();
  if (!t->adapter_told) {
    ComPtr<IDXGIAdapter> now = win_player_window_adapter();
    if (now) {
      t->adapter_told = true;
      t->send([t, now](View *) { t->adapter = now; });
    }
  }
  WinLayerSaid now;
  memset(&now, 0, sizeof now);
  now.w = p->place_w;
  now.h = p->place_h;
  now.there = p->pic != NULL;
  now.failed = p->layer_failed;
  now.waiting = p->layer_waiting;
  now.visible = p->visible;
  if (!memcmp(&now, &t->layer, sizeof now)) return;
  t->layer = now;
  t->send([now](View *own) {
    WinPlayer *p = own->player;
    p->place_w = now.w;
    p->place_h = now.h;
    p->layer_there = now.there != 0;
    p->layer_failed = now.failed != 0;
    p->layer_waiting = now.waiting != 0;
    if (p->layer_waiting) p->presented = false;
    if (p->visible != (now.visible != 0)) win_player_set_visible(own, now.visible != 0);
    else win_player_layer_ok(own);
  });
}

// What the app asks, on its way; what it may read back at once is written down here.
static void win_player_ask(View *v, int op, double value) {
  WinPlayer *p = v->player;
  bool sets = op == 1 || op == 2 || op == 3 || op == 4 || op == 9 || op == 11;
  switch (op) {
    case 2:
      v->playing = v->buffering = 0;
      v->buf_since = 0;
      break;
    case 3:
    case 11:
      v->pos = value > 0.0 ? value : 0.0;
      if (v->dur > 0 && v->pos > v->dur) v->pos = v->dur;
      v->ended = 0;
      break;
    case 4:
      if (value > 0.0) v->rate = value;
      break;
    case 20:
      if (v->frames_said || p->frames_running) return;
      p->frames_running = true;
      break;
    case 21:
    case 22:
      p->grab_gen++;
      v->still_state = 1;
      v->still.clear();
      break;
    case 23:
      p->grab_gen++;
      if (v->still_state == 1) v->still_state = 0;
      break;
  }
  WinPlayerThread::Call call;
  call.run = [op, value](View *own) { win_player_control(own, op, value); };
  call.op = op;
  call.value = value;
  if (sets) call.seq = ++p->link->asked;
  p->link->put(std::move(call));
  if (sets) stood(v);
}

static void win_player_tell_bytes(View *v, const WinBytesNews &news) {
  WinPlayer *p = v->player;
  if (news.start_now) p->engine_started = true;  // asked once
  ULONGLONG now = GetTickCount64();
  if (!news.changed && now - p->last_read_ui_ms < 50) return;
  p->last_read_ui_ms = now;
  p->link->tell_news(news);
  stood(v);
}

// The picture for a snapshot (mb_views_snap_all), which waits while `snapping`.
static void win_player_ask_snap(View *v) {
  if (!v->shown || !v->placed || v->failed || !v->drawn || v->snapping) return;
  v->snapping = true;
  v->player->link->send([](View *own) {
    auto px = std::make_shared<std::vector<uint8_t>>();
    if (win_player_can_copy_frame(own)) win_player_transfer_to_bgra(own->player, own->vw, own->vh, *px);
    for (size_t i = 3; i < px->size(); i += 4) (*px)[i] = 255;  // opaque, premultiplied
    int w = own->vw, h = own->vh;
    win_player_here->give([px, w, h](View *shown) {
      shown->snapping = false;
      if (!px->empty()) {
        shown->snap.swap(*px);
        shown->snap_w = w;
        shown->snap_h = h;
      }
      mb_host_request_frame();
    });
  });
}

// Gives the player of a view just opened its thread.
static bool win_player_link(View *v) {
  WinPlayer *side = v->player;
  auto t = std::make_shared<WinPlayerThread>();
  t->vid = v->vid;
  View *own = new View;
  own->vid = v->vid;
  own->kind = 1;
  own->mime = v->mime;
  own->loading = v->loading;
  WinPlayer *p = own->player = new WinPlayer;
  p->vid = v->vid;
  p->t_init = side->t_init;
  p->video = side->video;
  p->scrub_cancel = side->scrub_cancel;  // the UI thread's close stops a scrub's worker at once
  p->cache = side->cache;
  p->cache->add_ref();
  p->cache->home = t;
  t->own = own;
  HMODULE dll = NULL;
  HANDLE thread = NULL;
  if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)&WinPlayerThread::proc, &dll)) {
    auto *start = new std::pair<std::shared_ptr<WinPlayerThread>, HMODULE>(t, dll);
    ++win_player_threads;
    thread = CreateThread(NULL, 0, WinPlayerThread::proc, start, 0, NULL);
    if (!thread) {
      --win_player_threads;
      delete start;
      FreeLibrary(dll);
    }
  }
  if (!thread) {
    p->cache->home.reset();
    p->cache->release();
    delete p;
    delete own;
    return false;
  }
  CloseHandle(thread);
  side->link = t;
  win_player_tell_layer(v);
  return true;
}
