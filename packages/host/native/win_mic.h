// Windows live microphone amplitude & multi-band capture via WASAPI (mmdeviceapi.h + audioclient.h)
// and shared mic_dsp.h. Included from win_stream.cpp (outside extern "C").
#pragma once

#include <audioclient.h>
#include <ksmedia.h>

#include "mic_dsp.h"

namespace {

static INIT_ONCE g_win_mic_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_win_mic_cs;
static MBMicDSP g_win_mic_dsp;
static HANDLE g_win_mic_thread = NULL;
static HANDLE g_win_mic_stop_ev = NULL;
static uint64_t g_win_mic_gen = 0;

static BOOL CALLBACK win_mic_init_cs(PINIT_ONCE, PVOID, PVOID *) {
  InitializeCriticalSection(&g_win_mic_cs);
  return TRUE;
}

static void win_mic_ensure_lock(void) {
  InitOnceExecuteOnce(&g_win_mic_once, win_mic_init_cs, NULL, NULL);
}

static double win_mic_now_ms(void) {
  static LARGE_INTEGER freq = {};
  if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
  LARGE_INTEGER now = {};
  QueryPerformanceCounter(&now);
  return freq.QuadPart > 0 ? ((double)now.QuadPart * 1000.0 / (double)freq.QuadPart) : 0.0;
}

static void win_mic_set_state_notify(uint64_t gen, int32_t st) {
  int changed = 0;
  EnterCriticalSection(&g_win_mic_cs);
  if (gen == g_win_mic_gen) {
    mb_mic_dsp_set_state(&g_win_mic_dsp, st);
    changed = 1;
  }
  LeaveCriticalSection(&g_win_mic_cs);
  if (changed) mb_app_wake();
}

static DWORD WINAPI win_mic_worker(LPVOID param) {
  uint64_t gen = (uint64_t)(uintptr_t)param;
  HRESULT hr_com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  bool com_ok = SUCCEEDED(hr_com);

  IMMDeviceEnumerator *enumerator = NULL;
  IMMDevice *device = NULL;
  IAudioClient *client = NULL;
  IAudioCaptureClient *capture = NULL;
  WAVEFORMATEX *pwfx = NULL;
  HANDLE audio_ev = NULL;
  bool started = false;

  HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_ALL,
                                __uuidof(IMMDeviceEnumerator), (void **)&enumerator);
  if (FAILED(hr) || !enumerator) {
    win_mic_set_state_notify(gen, MB_MIC_STATE_UNAVAILABLE);
    goto done;
  }

  hr = enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &device);
  if (FAILED(hr) || !device) {
    int32_t st = (hr == E_ACCESSDENIED) ? MB_MIC_STATE_DENIED : MB_MIC_STATE_UNAVAILABLE;
    win_mic_set_state_notify(gen, st);
    goto done;
  }

  hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, NULL, (void **)&client);
  if (FAILED(hr) || !client) {
    int32_t st = (hr == E_ACCESSDENIED) ? MB_MIC_STATE_DENIED : MB_MIC_STATE_ERROR;
    win_mic_set_state_notify(gen, st);
    goto done;
  }

  hr = client->GetMixFormat(&pwfx);
  if (FAILED(hr) || !pwfx) {
    win_mic_set_state_notify(gen, MB_MIC_STATE_ERROR);
    goto done;
  }

  bool is_float = false;
  bool is_i16 = false;
  if (pwfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && pwfx->wBitsPerSample == 32) {
    is_float = true;
  } else if (pwfx->wFormatTag == WAVE_FORMAT_PCM && pwfx->wBitsPerSample == 16) {
    is_i16 = true;
  } else if (pwfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
             pwfx->cbSize >= (sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))) {
    const WAVEFORMATEXTENSIBLE *ext = (const WAVEFORMATEXTENSIBLE *)pwfx;
    if (IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) && pwfx->wBitsPerSample == 32) {
      is_float = true;
    } else if (IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_PCM) && pwfx->wBitsPerSample == 16) {
      is_i16 = true;
    }
  }
  if (!is_float && !is_i16) {
    win_mic_set_state_notify(gen, MB_MIC_STATE_ERROR);
    goto done;
  }

  audio_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
  const REFERENCE_TIME buf_dur = 1000000;  // 100 ms in 100 ns units
  DWORD flags = audio_ev ? AUDCLNT_STREAMFLAGS_EVENTCALLBACK : 0;
  hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, buf_dur, 0, pwfx, NULL);
  if (FAILED(hr)) {
    int32_t st = (hr == E_ACCESSDENIED) ? MB_MIC_STATE_DENIED : MB_MIC_STATE_ERROR;
    win_mic_set_state_notify(gen, st);
    goto done;
  }
  if (audio_ev) {
    hr = client->SetEventHandle(audio_ev);
    if (FAILED(hr)) {
      CloseHandle(audio_ev);
      audio_ev = NULL;
    }
  }

  hr = client->GetService(__uuidof(IAudioCaptureClient), (void **)&capture);
  if (FAILED(hr) || !capture) {
    win_mic_set_state_notify(gen, MB_MIC_STATE_ERROR);
    goto done;
  }

  hr = client->Start();
  if (FAILED(hr)) {
    int32_t st = (hr == E_ACCESSDENIED) ? MB_MIC_STATE_DENIED : MB_MIC_STATE_ERROR;
    win_mic_set_state_notify(gen, st);
    goto done;
  }
  started = true;
  win_mic_set_state_notify(gen, MB_MIC_STATE_ACTIVE);

  {
    const double sr = (double)pwfx->nSamplesPerSec;
    const int32_t ch = pwfx->nChannels > 0 ? (int32_t)pwfx->nChannels : 1;
    float silence_f32[512];
    memset(silence_f32, 0, sizeof(silence_f32));

    HANDLE waits[2];
    waits[0] = g_win_mic_stop_ev;
    waits[1] = audio_ev;
    DWORD n_waits = audio_ev ? 2 : 1;

    for (;;) {
      DWORD w = WaitForMultipleObjects(n_waits, waits, FALSE, audio_ev ? 50 : 10);
      if (w == WAIT_OBJECT_0) break;

      UINT32 pkt = 0;
      hr = capture->GetNextPacketSize(&pkt);
      if (FAILED(hr)) {
        win_mic_set_state_notify(gen, MB_MIC_STATE_ERROR);
        break;
      }
      while (pkt > 0) {
        BYTE *data = NULL;
        UINT32 n_frames = 0;
        DWORD buf_flags = 0;
        hr = capture->GetBuffer(&data, &n_frames, &buf_flags, NULL, NULL);
        if (FAILED(hr)) break;
        double now = win_mic_now_ms();
        int woke = 0;
        EnterCriticalSection(&g_win_mic_cs);
        if (gen == g_win_mic_gen && g_win_mic_dsp.state == MB_MIC_STATE_ACTIVE) {
          if ((buf_flags & AUDCLNT_BUFFERFLAGS_SILENT) || !data) {
            int32_t rem = (int32_t)n_frames;
            while (rem > 0) {
              int32_t c = rem > 512 ? 512 : rem;
              if (mb_mic_dsp_push_f32(&g_win_mic_dsp, silence_f32, c, 1, sr, now)) woke = 1;
              rem -= c;
            }
          } else if (is_float) {
            woke = mb_mic_dsp_push_f32(&g_win_mic_dsp, (const float *)data, (int32_t)n_frames, ch, sr, now);
          } else if (is_i16) {
            woke = mb_mic_dsp_push_i16(&g_win_mic_dsp, (const int16_t *)data, (int32_t)n_frames, ch, sr, now);
          }
        }
        LeaveCriticalSection(&g_win_mic_cs);
        capture->ReleaseBuffer(n_frames);
        if (woke) mb_app_wake();
        hr = capture->GetNextPacketSize(&pkt);
        if (FAILED(hr)) break;
      }
    }
  }

done:
  if (started && client) client->Stop();
  if (audio_ev) CloseHandle(audio_ev);
  if (pwfx) CoTaskMemFree(pwfx);
  if (capture) capture->Release();
  if (client) client->Release();
  if (device) device->Release();
  if (enumerator) enumerator->Release();
  if (com_ok) CoUninitialize();
  return 0;
}

static void win_mic_stop_worker(void) {
  win_mic_ensure_lock();
  HANDLE th = NULL;
  HANDLE ev = NULL;
  EnterCriticalSection(&g_win_mic_cs);
  if (g_win_mic_stop_ev) SetEvent(g_win_mic_stop_ev);
  th = g_win_mic_thread;
  ev = g_win_mic_stop_ev;
  g_win_mic_thread = NULL;
  g_win_mic_stop_ev = NULL;
  LeaveCriticalSection(&g_win_mic_cs);
  if (th) {
    WaitForSingleObject(th, 2000);
    CloseHandle(th);
  }
  if (ev) CloseHandle(ev);
}

}  // namespace

extern "C" int32_t mb_host_mic_start(int32_t bands) {
  win_mic_stop_worker();
  win_mic_ensure_lock();
  int32_t nb = mb_mic_clamp_bands(bands);
  HANDLE ev = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (!ev) return 0;

  EnterCriticalSection(&g_win_mic_cs);
  g_win_mic_gen += 1;
  uint64_t gen = g_win_mic_gen;
  g_win_mic_stop_ev = ev;
  mb_mic_dsp_init(&g_win_mic_dsp, nb, 48000.0);
  mb_mic_dsp_set_state(&g_win_mic_dsp, MB_MIC_STATE_STARTING);
  HANDLE th = CreateThread(NULL, 0, win_mic_worker, (LPVOID)(uintptr_t)gen, 0, NULL);
  if (th) {
    g_win_mic_thread = th;
  } else {
    g_win_mic_stop_ev = NULL;
    mb_mic_dsp_set_state(&g_win_mic_dsp, MB_MIC_STATE_ERROR);
  }
  LeaveCriticalSection(&g_win_mic_cs);
  if (!th) {
    CloseHandle(ev);
    mb_app_wake();
    return 0;
  }
  mb_app_wake();
  return 1;
}

extern "C" void mb_host_mic_stop(void) {
  win_mic_stop_worker();
  win_mic_ensure_lock();
  EnterCriticalSection(&g_win_mic_cs);
  g_win_mic_gen += 1;
  mb_mic_dsp_set_state(&g_win_mic_dsp, MB_MIC_STATE_IDLE);
  g_win_mic_dsp.wake_pending = 0;
  LeaveCriticalSection(&g_win_mic_cs);
}

extern "C" int32_t mb_host_mic_poll(double *out, int32_t max_len) {
  win_mic_ensure_lock();
  EnterCriticalSection(&g_win_mic_cs);
  int32_t n = mb_mic_dsp_read(&g_win_mic_dsp, out, max_len);
  LeaveCriticalSection(&g_win_mic_cs);
  return n;
}

extern "C" void mb_mic_tell(mb_outside_fn f) {
  win_mic_ensure_lock();
  int32_t st = 0, seq = 0;
  EnterCriticalSection(&g_win_mic_cs);
  int has = mb_mic_dsp_take_notify(&g_win_mic_dsp, &st, &seq);
  LeaveCriticalSection(&g_win_mic_cs);
  if (has && f) f(MB_OUTSIDE_MIC, st, seq);
}
