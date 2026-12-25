// Does Media Foundation hold up the thread that draws, on this machine's GPU? One thread draws and presents without a
// pause while another opens, plays and shuts down an IMFMediaEngine: once with the engine on the drawing thread's own
// Direct3D device, as the player has it on a GPU with video, and once with it on a second device. CI has no GPU, so it
// only compiles this. To run it, on Windows with a GPU, from the repository's root, after building win_player_test.exe
// as win_player_test.cpp says:
//
//   out\win_player\win_player_test.exe --device-lock [clip.mp4]
//
// A clip of one's own, 1080p or larger with sound, says more than the small fixture it takes otherwise. It runs for
// about a minute and prints, for each stage of the engine, how long the stage took and the longest that drawing and
// presenting one frame took meanwhile. Compare a stage with "alone", the same drawing with no engine:
//   - "held" is the control: the device's lock is held for a second on purpose. Its "one device" run must show a frame
//     of about 1000 ms and its "own device" run must not; the program fails otherwise.
//   - A long frame in "one device" and none in "own device": the driver holds the window's device, and the player needs
//     a device of its own.
// --device-lock=warp runs the same with software rendering. Exit code: 0 measured, 1 failed, 2 no GPU.
#pragma once

struct LockNotify : IMFMediaEngineNotify {
  volatile LONG ref = 1;
  std::atomic<int> ready{0}, ended{0}, failed{0};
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
    if (event == MF_MEDIA_ENGINE_EVENT_CANPLAY) ready = 1;
    if (event == MF_MEDIA_ENGINE_EVENT_ENDED) ended = 1;
    if (event == MF_MEDIA_ENGINE_EVENT_ERROR) failed = 1;
    return S_OK;
  }
};

static double lock_ms_since(LARGE_INTEGER t0) {
  LARGE_INTEGER t, f;
  QueryPerformanceCounter(&t);
  QueryPerformanceFrequency(&f);
  return (double)(t.QuadPart - t0.QuadPart) * 1000.0 / (double)f.QuadPart;
}

enum LockStage { LOCK_ALONE, LOCK_MAKING, LOCK_OPENING, LOCK_PLAYING, LOCK_CLOSING, LOCK_STAGES };

// The other thread: one engine from its making to its Shutdown, or the lock held on purpose.
struct LockRun {
  ComPtr<ID3D11Device> dev;
  std::wstring clip;
  bool hold = false;
  int open_ms = 0, play_ms = 0;
  std::atomic<int> stage{LOCK_ALONE};
  double took[LOCK_STAGES] = {};
  HRESULT hr = S_OK;
  bool ready = false, failed = false;
  int pictures = 0;

  static DWORD WINAPI run(LPVOID arg) {
    LockRun *r = (LockRun *)arg;
    HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    r->hr = r->hold ? r->hold_lock() : r->use_engine();
    if (SUCCEEDED(co)) CoUninitialize();
    return 0;
  }

  HRESULT hold_lock() {
    ComPtr<ID3D10Multithread> mt;
    HRESULT ok = dev.As(&mt);
    if (FAILED(ok)) return ok;
    LARGE_INTEGER t;
    stage = LOCK_CLOSING;
    QueryPerformanceCounter(&t);
    mt->Enter();
    Sleep(1000);
    mt->Leave();
    took[LOCK_CLOSING] = lock_ms_since(t);
    return S_OK;
  }

  HRESULT use_engine() {
    ComPtr<IMFMediaEngineClassFactory> factory;
    ComPtr<IMFAttributes> attrs;
    ComPtr<IMFDXGIDeviceManager> mgr;
    ComPtr<IMFMediaEngine> engine;
    ComPtr<IMFMediaEngineEx> ex;
    ComPtr<IMFByteStream> stream;
    ComPtr<LockNotify> notify;
    notify.Attach(new LockNotify);
    UINT token = 0;
    LARGE_INTEGER t;
    HRESULT ok = CoCreateInstance(CLSID_MFMediaEngineClassFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (SUCCEEDED(ok)) ok = MFCreateAttributes(&attrs, 3);
    if (SUCCEEDED(ok)) ok = MFCreateDXGIDeviceManager(&token, &mgr);
    if (SUCCEEDED(ok)) ok = mgr->ResetDevice(dev.Get(), token);
    if (FAILED(ok)) return ok;
    attrs->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, notify.Get());
    attrs->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM);
    attrs->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, mgr.Get());

    stage = LOCK_MAKING;
    QueryPerformanceCounter(&t);
    ok = factory->CreateInstance(0, attrs.Get(), &engine);
    if (FAILED(ok)) return ok;
    ok = engine.As(&ex);
    if (SUCCEEDED(ok))
      ok = MFCreateFile(MF_ACCESSMODE_READ, MF_OPENMODE_FAIL_IF_NOT_EXIST, MF_FILEFLAGS_NONE, clip.c_str(), &stream);
    if (SUCCEEDED(ok)) {
      BSTR url = SysAllocString(L"file:///media.mp4");
      ok = ex->SetSourceFromByteStream(stream.Get(), url);
      SysFreeString(url);
    }
    took[LOCK_MAKING] = lock_ms_since(t);

    if (SUCCEEDED(ok)) {
      stage = LOCK_OPENING;
      QueryPerformanceCounter(&t);
      while (!notify->ready && !notify->failed && lock_ms_since(t) < open_ms) Sleep(1);
      took[LOCK_OPENING] = lock_ms_since(t);
      ready = notify->ready != 0;
      if (play_ms) ok = ready ? play(engine.Get(), notify.Get()) : HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    }
    failed = notify->failed != 0;

    stage = LOCK_CLOSING;
    QueryPerformanceCounter(&t);
    engine->Shutdown();
    took[LOCK_CLOSING] = lock_ms_since(t);
    return ok;
  }

  HRESULT play(IMFMediaEngine *engine, LockNotify *notify) {
    DWORD w = 0, h = 0;
    engine->GetNativeVideoSize(&w, &h);
    D3D11_TEXTURE2D_DESC td = {w, h, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
    ComPtr<ID3D11Texture2D> tex;
    HRESULT ok = dev->CreateTexture2D(&td, NULL, &tex);
    if (FAILED(ok)) return ok;
    LARGE_INTEGER t;
    stage = LOCK_PLAYING;
    QueryPerformanceCounter(&t);
    ok = engine->Play();
    while (SUCCEEDED(ok) && !notify->ended && !notify->failed && lock_ms_since(t) < play_ms) {
      LONGLONG pts = 0;
      MFVideoNormalizedRect src = {0, 0, 1, 1};
      RECT dst = {0, 0, (LONG)w, (LONG)h};
      MFARGB border = {0, 0, 0, 255};
      if (engine->OnVideoStreamTick(&pts) == S_OK) {
        ok = engine->TransferVideoFrame(tex.Get(), &src, &dst, &border);
        if (SUCCEEDED(ok)) ++pictures;
      }
      Sleep(4);
    }
    took[LOCK_PLAYING] = lock_ms_since(t);
    return ok;
  }
};

static HRESULT lock_device(D3D_DRIVER_TYPE type, ComPtr<ID3D11Device> &dev, ComPtr<ID3D11DeviceContext> &ctx) {
  UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
  HRESULT hr = D3D11CreateDevice(NULL, type, NULL, flags | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, NULL, 0, D3D11_SDK_VERSION,
                                 &dev, NULL, &ctx);
  if (FAILED(hr) && type == D3D_DRIVER_TYPE_WARP)
    hr = D3D11CreateDevice(NULL, type, NULL, flags, NULL, 0, D3D11_SDK_VERSION, &dev, NULL, &ctx);
  ComPtr<ID3D10Multithread> mt;
  if (SUCCEEDED(hr) && SUCCEEDED(hr = dev.As(&mt))) mt->SetMultithreadProtected(TRUE);
  return hr;
}

// Draws and presents on this thread until the other one is over.
static HRESULT lock_case(D3D_DRIVER_TYPE type, const char *what, bool shared, LockRun &r) {
  ComPtr<ID3D11Device> ui, own;
  ComPtr<ID3D11DeviceContext> ctx, own_ctx;
  ComPtr<IDXGIDevice> dxgi;
  ComPtr<IDXGIAdapter> adapter;
  ComPtr<IDXGIFactory2> factory;
  ComPtr<IDXGISwapChain1> chain;
  HRESULT hr = lock_device(type, ui, ctx);
  if (SUCCEEDED(hr) && !shared) hr = lock_device(type, own, own_ctx);
  DXGI_SWAP_CHAIN_DESC1 sd = {};
  sd.Width = 640;
  sd.Height = 360;
  sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  sd.SampleDesc.Count = 1;
  sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  sd.BufferCount = 2;
  sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
  if (SUCCEEDED(hr)) hr = ui.As(&dxgi);
  if (SUCCEEDED(hr)) hr = dxgi->GetAdapter(&adapter);
  if (SUCCEEDED(hr)) hr = adapter->GetParent(IID_PPV_ARGS(&factory));
  if (SUCCEEDED(hr)) hr = factory->CreateSwapChainForComposition(ui.Get(), &sd, NULL, &chain);
  if (FAILED(hr)) return hr;

  r.dev = shared ? ui : own;
  double longest[LOCK_STAGES] = {};
  int frames[LOCK_STAGES] = {};
  HANDLE thread = NULL;
  LARGE_INTEGER began, t;
  QueryPerformanceCounter(&began);
  while (!thread || WaitForSingleObject(thread, 0) == WAIT_TIMEOUT) {
    if (!thread && lock_ms_since(began) > 300) {
      thread = CreateThread(NULL, 0, LockRun::run, &r, 0, NULL);
      if (!thread) return HRESULT_FROM_WIN32(GetLastError());
    }
    int before = r.stage;
    QueryPerformanceCounter(&t);
    HRESULT ok;
    {  // letting go of the back buffer waits for the device's lock too, so it is timed with the rest
      ComPtr<ID3D11Texture2D> back;
      ComPtr<ID3D11RenderTargetView> rtv;
      ok = chain->GetBuffer(0, IID_PPV_ARGS(&back));
      if (SUCCEEDED(ok)) ok = ui->CreateRenderTargetView(back.Get(), NULL, &rtv);
      if (SUCCEEDED(ok)) {
        float color[4] = {(float)(frames[before] % 60) / 60.0f, 0.5f, 0.2f, 1.0f};
        ctx->ClearRenderTargetView(rtv.Get(), color);
        ok = chain->Present(0, 0);
      }
    }
    double took = lock_ms_since(t);
    if (FAILED(ok)) hr = ok;
    int after = r.stage;
    longest[before] = (std::max)(longest[before], took);
    if (after != before) longest[after] = (std::max)(longest[after], took);  // one that spans two counts in both
    ++frames[before];
    Sleep(1);
  }
  CloseHandle(thread);
  if (SUCCEEDED(hr)) hr = r.hr;
  if (SUCCEEDED(hr) && r.failed) hr = E_FAIL;
  static const char *names[LOCK_STAGES] = {"alone", "making", "opening", "playing", "closing"};
  printf("%s, %s: ready %d, %d pictures, 0x%08lx\n", shared ? "one device" : "own device", what, r.ready, r.pictures,
         (unsigned long)hr);
  for (int i = 0; i < LOCK_STAGES; ++i)
    if (frames[i] || r.took[i] > 0)
      printf("  %-8s took %7.1f ms, %5d frames, longest %7.1f ms\n", r.hold && i == LOCK_CLOSING ? "held" : names[i],
             r.took[i], frames[i], longest[i]);
  if (r.hold && SUCCEEDED(hr) && (longest[LOCK_CLOSING] >= 900) != shared) {
    printf("  the control failed: these numbers say nothing\n");
    hr = E_FAIL;
  }
  fflush(stdout);
  return hr;
}

static int device_lock(bool warp, const char *clip) {
  D3D_DRIVER_TYPE type = warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE;
  ComPtr<ID3D11Device> dev;
  ComPtr<ID3D11DeviceContext> ctx;
  ComPtr<IDXGIDevice> dxgi;
  ComPtr<IDXGIAdapter> adapter;
  DXGI_ADAPTER_DESC desc = {};
  HRESULT hr = lock_device(type, dev, ctx);
  if (SUCCEEDED(hr)) hr = dev.As(&dxgi);
  if (SUCCEEDED(hr)) hr = dxgi->GetAdapter(&adapter);
  if (SUCCEEDED(hr)) hr = adapter->GetDesc(&desc);
  if (FAILED(hr) || (!warp && desc.VendorId == 0x1414)) {  // Microsoft's software adapter
    printf("no GPU with video here (0x%08lx, %ls)\n", (unsigned long)hr, desc.Description);
    return 2;
  }
  if (!win_player_ensure_mf()) return 1;
  wchar_t path[MAX_PATH] = {};
  if (!MultiByteToWideChar(CP_ACP, 0, clip, -1, path, MAX_PATH)) return 1;
  printf("%ls, %s\n", desc.Description, clip);
  bool ok = true;
  auto one = [&](const char *what, bool shared, bool hold, int open_ms, int play_ms) {
    LockRun r;
    r.clip = path;
    r.hold = hold;
    r.open_ms = open_ms;
    r.play_ms = play_ms;
    hr = lock_case(type, what, shared, r);
    if (FAILED(hr)) printf("%s: failed 0x%08lx\n", what, (unsigned long)hr);
    ok = ok && SUCCEEDED(hr);
  };
  for (bool shared : {true, false}) one("held", shared, true, 0, 0);
  for (int round = 0; round < 3; ++round)
    for (bool shared : {true, false}) {
      one("closed at once", shared, false, 0, 0);
      one("closed as it opens", shared, false, 100, 0);
      one("played for 2 s", shared, false, 15000, 2000);
    }
  MFShutdown();
  return ok ? 0 : 1;
}
