// Windows MIDI 1.0 input (Web MIDI `requestMIDIAccess({sysex: false})` parity) via WinMM
// (midiIn*) and the shared midi_buf.h queue. Included from win_stream.cpp (outside extern "C").
//
// - Inputs carry stable ids "winmm:<mid>:<pid>:<occurrence>:<name>", so unplugging another device
//   (which renumbers WinMM indices) never makes an id name a different device.
// - MidiInProc (a driver thread) only locks, queues short messages (SysEx never reaches it: no long
//   buffers are given) and wakes the app; it never calls midiIn* itself.
// - Hot-plug: while started, a worker thread owns a hidden message-only window registered for
//   device-interface notifications (no idle polling); on WM_DEVICECHANGE it compares a fingerprint of
//   the WinMM input list and moves `inputs_seq` on when it changed. Stop posts WM_CLOSE and returns at
//   once; the worker tears its window down and frees its own session (refcounted).
#pragma once

#include <dbt.h>
#include <mmsystem.h>
#include <stdio.h>

#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "user32.lib")

#include "midi_buf.h"

namespace {

#define MB_WIN_MIDI_MAX_OPEN 64

struct WinMidiOpen {
  int32_t handle;  // 0: free slot
  HMIDIIN hin;
};

struct WinMidiWatch {
  uint64_t gen;
  uint64_t last_fp;
  volatile LONG refs;
  volatile LONG stopped;
  HWND volatile hwnd;
};

static INIT_ONCE g_win_midi_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_win_midi_cs;
static MBMidiQueue g_win_midi_q;
static uint64_t g_win_midi_gen = 0;
static int32_t g_win_midi_next_handle = 0;
static WinMidiOpen g_win_midi_open[MB_WIN_MIDI_MAX_OPEN];
static WinMidiWatch *g_win_midi_watch = NULL;
static const wchar_t kWinMidiWatchClass[] = L"InvarMidiWatch";

static BOOL CALLBACK win_midi_init_cs(PINIT_ONCE, PVOID, PVOID *) {
  InitializeCriticalSection(&g_win_midi_cs);
  return TRUE;
}

static void win_midi_ensure_lock(void) { InitOnceExecuteOnce(&g_win_midi_once, win_midi_init_cs, NULL, NULL); }

// The performance counter in ms: the clock of mb_host_now on Windows.
static double win_midi_now_ms(void) {
  static LARGE_INTEGER freq = {};
  if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
  LARGE_INTEGER now = {};
  QueryPerformanceCounter(&now);
  return freq.QuadPart > 0 ? ((double)now.QuadPart * 1000.0 / (double)freq.QuadPart) : 0.0;
}

static bool win_midi_open_locked(int32_t handle) {
  for (int i = 0; i < MB_WIN_MIDI_MAX_OPEN; i++) {
    if (g_win_midi_open[i].handle == handle) return true;
  }
  return false;
}

static void CALLBACK win_midi_in_proc(HMIDIIN, UINT msg, DWORD_PTR instance, DWORD_PTR p1, DWORD_PTR) {
  const int32_t handle = (int32_t)instance;
  if (msg == MIM_DATA) {
    const uint8_t b0 = (uint8_t)(p1 & 0xFF), b1 = (uint8_t)((p1 >> 8) & 0xFF), b2 = (uint8_t)((p1 >> 16) & 0xFF);
    const int len = mb_midi_msg_len(b0);
    if (len == 0 || (len > 1 && b1 >= 0x80) || (len > 2 && b2 >= 0x80)) return;
    const double t = win_midi_now_ms();
    int wake = 0;
    EnterCriticalSection(&g_win_midi_cs);
    if (g_win_midi_q.state == MB_MIDI_STATE_ACTIVE && win_midi_open_locked(handle)) {
      wake = mb_midi_queue_push(&g_win_midi_q, handle, (uint8_t)len, b0, b1, b2, t);
    }
    LeaveCriticalSection(&g_win_midi_cs);
    if (wake) mb_app_wake();
  } else if (msg == MIM_CLOSE) {
    // Closed under us (the driver went away) while still open here: the list may have changed.
    int wake = 0;
    EnterCriticalSection(&g_win_midi_cs);
    if (g_win_midi_q.state == MB_MIDI_STATE_ACTIVE && win_midi_open_locked(handle)) {
      wake = mb_midi_queue_bump_inputs(&g_win_midi_q);
    }
    LeaveCriticalSection(&g_win_midi_cs);
    if (wake) mb_app_wake();
  }
  // MIM_LONGDATA / MIM_LONGERROR (SysEx) never come: no buffers are added. MIM_ERROR: dropped.
}

static void win_midi_utf8(const wchar_t *w, char *out, int cap) {
  int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, out, cap, NULL, NULL);
  if (n <= 0) out[0] = '\0';
  out[cap - 1] = '\0';
}

// Calls f(index, id, name) for each WinMM input.
template <typename F>
static void win_midi_each_input(F f) {
  UINT n = midiInGetNumDevs();
  for (UINT i = 0; i < n; i++) {
    MIDIINCAPSW caps;
    ZeroMemory(&caps, sizeof(caps));
    if (midiInGetDevCapsW((UINT_PTR)i, &caps, sizeof(caps)) != MMSYSERR_NOERROR) continue;
    char name[160];
    win_midi_utf8(caps.szPname, name, (int)sizeof(name));
    if (!name[0]) snprintf(name, sizeof(name), "%s", "MIDI Input");
    // occurrence among earlier inputs of the same maker, product and name
    int occ = 0;
    for (UINT k = 0; k < i; k++) {
      MIDIINCAPSW other;
      ZeroMemory(&other, sizeof(other));
      if (midiInGetDevCapsW((UINT_PTR)k, &other, sizeof(other)) != MMSYSERR_NOERROR) continue;
      if (other.wMid == caps.wMid && other.wPid == caps.wPid && wcscmp(other.szPname, caps.szPname) == 0) occ++;
    }
    char id[224];
    snprintf(id, sizeof(id), "winmm:%u:%u:%d:%s", (unsigned)caps.wMid, (unsigned)caps.wPid, occ, name);
    f(i, id, name);
  }
}

static uint64_t win_midi_fingerprint(void) {
  uint64_t h = mb_midi_fnv1a(0, "winmm");
  win_midi_each_input([&](UINT, const char *id, const char *) { h = mb_midi_fnv1a(h, id); });
  return h;
}

static void win_midi_watch_release(WinMidiWatch *w) {
  if (InterlockedDecrement(&w->refs) == 0) free(w);
}

static void win_midi_watch_check(WinMidiWatch *w) {
  uint64_t fp = win_midi_fingerprint();
  if (fp == w->last_fp) return;
  w->last_fp = fp;
  int wake = 0;
  EnterCriticalSection(&g_win_midi_cs);
  if (w->gen == g_win_midi_gen && g_win_midi_q.state == MB_MIDI_STATE_ACTIVE) {
    wake = mb_midi_queue_bump_inputs(&g_win_midi_q);
  }
  LeaveCriticalSection(&g_win_midi_cs);
  if (wake) mb_app_wake();
}

static LRESULT CALLBACK win_midi_watch_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  WinMidiWatch *w = (WinMidiWatch *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
  switch (msg) {
    case WM_DEVICECHANGE:
      if (w && (wp == DBT_DEVICEARRIVAL || wp == DBT_DEVICEREMOVECOMPLETE || wp == DBT_DEVNODES_CHANGED)) {
        win_midi_watch_check(w);
        // WinMM may list the device a moment after the interface arrives: look once more shortly.
        SetTimer(hwnd, 1, 500, NULL);
      }
      return TRUE;
    case WM_TIMER:
      KillTimer(hwnd, 1);
      if (w) win_midi_watch_check(w);
      return 0;
    case WM_CLOSE:
      PostQuitMessage(0);
      return 0;
    default:
      return DefWindowProcW(hwnd, msg, wp, lp);
  }
}

static BOOL CALLBACK win_midi_register_class(PINIT_ONCE, PVOID, PVOID *) {
  WNDCLASSEXW wc;
  ZeroMemory(&wc, sizeof(wc));
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = win_midi_watch_proc;
  wc.hInstance = GetModuleHandleW(NULL);
  wc.lpszClassName = kWinMidiWatchClass;
  RegisterClassExW(&wc);
  return TRUE;
}

static DWORD WINAPI win_midi_watch_main(LPVOID param) {
  WinMidiWatch *w = (WinMidiWatch *)param;
  static INIT_ONCE class_once = INIT_ONCE_STATIC_INIT;
  InitOnceExecuteOnce(&class_once, win_midi_register_class, NULL, NULL);
  w->last_fp = win_midi_fingerprint();
  HWND hwnd = CreateWindowExW(0, kWinMidiWatchClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL,
                              GetModuleHandleW(NULL), NULL);
  if (hwnd) {
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)w);
    DEV_BROADCAST_DEVICEINTERFACE_W filter;
    ZeroMemory(&filter, sizeof(filter));
    filter.dbcc_size = sizeof(filter);
    filter.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
    HDEVNOTIFY dn = RegisterDeviceNotificationW(hwnd, &filter,
                                                DEVICE_NOTIFY_WINDOW_HANDLE | DEVICE_NOTIFY_ALL_INTERFACE_CLASSES);
    InterlockedExchangePointer((PVOID volatile *)&w->hwnd, hwnd);
    if (InterlockedCompareExchange(&w->stopped, 0, 0) == 0) {
      MSG m;
      while (GetMessageW(&m, NULL, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
      }
    }
    if (dn) UnregisterDeviceNotification(dn);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    DestroyWindow(hwnd);
  }
  win_midi_watch_release(w);
  return 0;
}

// Asks the watcher to end without waiting for it (holding g_win_midi_cs).
static void win_midi_watch_stop_locked(void) {
  WinMidiWatch *w = g_win_midi_watch;
  if (!w) return;
  g_win_midi_watch = NULL;
  InterlockedExchange(&w->stopped, 1);
  HWND hwnd = (HWND)InterlockedCompareExchangePointer((PVOID volatile *)&w->hwnd, NULL, NULL);
  if (hwnd) PostMessageW(hwnd, WM_CLOSE, 0, 0);
  win_midi_watch_release(w);
}

static void win_midi_close_hin(HMIDIIN hin) {
  midiInStop(hin);
  midiInReset(hin);
  midiInClose(hin);
}

}  // namespace

extern "C" int32_t mb_host_midi_start(void) {
  win_midi_ensure_lock();
  EnterCriticalSection(&g_win_midi_cs);
  if (g_win_midi_q.state == MB_MIDI_STATE_ACTIVE) {
    LeaveCriticalSection(&g_win_midi_cs);
    return 1;
  }
  g_win_midi_gen += 1;
  int32_t seq = g_win_midi_q.inputs_seq;
  mb_midi_queue_init(&g_win_midi_q);
  g_win_midi_q.inputs_seq = seq;
  mb_midi_queue_set_state(&g_win_midi_q, MB_MIDI_STATE_ACTIVE);
  mb_midi_queue_bump_inputs(&g_win_midi_q);
  g_win_midi_q.notify_dirty = 0;  // the caller polls right away
  WinMidiWatch *w = (WinMidiWatch *)calloc(1, sizeof(WinMidiWatch));
  if (w) {
    w->gen = g_win_midi_gen;
    w->refs = 2;  // this side and the worker's
    HANDLE th = CreateThread(NULL, 0, win_midi_watch_main, w, 0, NULL);
    if (th) {
      CloseHandle(th);
      g_win_midi_watch = w;
    } else {
      free(w);  // no hot-plug notices, inputs still work
    }
  }
  LeaveCriticalSection(&g_win_midi_cs);
  return 1;
}

extern "C" void mb_host_midi_stop(void) {
  win_midi_ensure_lock();
  HMIDIIN hins[MB_WIN_MIDI_MAX_OPEN];
  int n = 0;
  EnterCriticalSection(&g_win_midi_cs);
  g_win_midi_gen += 1;
  win_midi_watch_stop_locked();
  for (int i = 0; i < MB_WIN_MIDI_MAX_OPEN; i++) {
    if (g_win_midi_open[i].handle != 0) {
      /* A -1 slot is still opening (no HMIDIIN yet): cleared, nothing to close. */
      if (g_win_midi_open[i].handle > 0 && g_win_midi_open[i].hin) hins[n++] = g_win_midi_open[i].hin;
      g_win_midi_open[i].handle = 0;
      g_win_midi_open[i].hin = NULL;
    }
  }
  mb_midi_queue_clear(&g_win_midi_q);
  mb_midi_queue_set_state(&g_win_midi_q, MB_MIDI_STATE_IDLE);
  g_win_midi_q.notify_dirty = 0;
  LeaveCriticalSection(&g_win_midi_cs);
  for (int i = 0; i < n; i++) win_midi_close_hin(hins[i]);
}

extern "C" char *mb_host_midi_inputs(void) {
  win_midi_ensure_lock();
  MBMidiJson j;
  mb_midi_json_begin(&j);
  EnterCriticalSection(&g_win_midi_cs);
  bool active = g_win_midi_q.state == MB_MIDI_STATE_ACTIVE;
  LeaveCriticalSection(&g_win_midi_cs);
  if (active) win_midi_each_input([&](UINT, const char *id, const char *name) { mb_midi_json_add(&j, id, name); });
  return mb_midi_json_end(&j);
}

extern "C" int32_t mb_host_midi_open(const char *id) {
  win_midi_ensure_lock();
  if (!id || !id[0]) return 0;
  EnterCriticalSection(&g_win_midi_cs);
  bool active = g_win_midi_q.state == MB_MIDI_STATE_ACTIVE;
  LeaveCriticalSection(&g_win_midi_cs);
  if (!active) return 0;
  int dev = -1;
  win_midi_each_input([&](UINT i, const char *sid, const char *) {
    if (dev < 0 && strcmp(sid, id) == 0) dev = (int)i;
  });
  if (dev < 0) return 0;

  int slot = -1;
  int32_t handle = 0;
  EnterCriticalSection(&g_win_midi_cs);
  for (int i = 0; i < MB_WIN_MIDI_MAX_OPEN; i++) {
    if (g_win_midi_open[i].handle == 0) {
      slot = i;
      break;
    }
  }
  if (slot >= 0) {
    g_win_midi_next_handle = g_win_midi_next_handle >= 0x7FFFFFFE ? 1 : g_win_midi_next_handle + 1;
    handle = g_win_midi_next_handle;
    g_win_midi_open[slot].handle = -1;  // reserved while opening
  }
  LeaveCriticalSection(&g_win_midi_cs);
  if (slot < 0) return 0;

  HMIDIIN hin = NULL;
  MMRESULT r = midiInOpen(&hin, (UINT)dev, (DWORD_PTR)win_midi_in_proc, (DWORD_PTR)handle, CALLBACK_FUNCTION);
  EnterCriticalSection(&g_win_midi_cs);
  bool keep = r == MMSYSERR_NOERROR && hin && g_win_midi_open[slot].handle == -1 &&
              g_win_midi_q.state == MB_MIDI_STATE_ACTIVE;
  if (keep) {
    g_win_midi_open[slot].handle = handle;
    g_win_midi_open[slot].hin = hin;
  } else if (g_win_midi_open[slot].handle == -1) {
    g_win_midi_open[slot].handle = 0;
  }
  LeaveCriticalSection(&g_win_midi_cs);
  if (!keep) {
    if (r == MMSYSERR_NOERROR && hin) midiInClose(hin);
    return 0;
  }
  if (midiInStart(hin) != MMSYSERR_NOERROR) {
    EnterCriticalSection(&g_win_midi_cs);
    g_win_midi_open[slot].handle = 0;
    g_win_midi_open[slot].hin = NULL;
    LeaveCriticalSection(&g_win_midi_cs);
    win_midi_close_hin(hin);
    return 0;
  }
  return handle;
}

extern "C" void mb_host_midi_close(int32_t handle) {
  win_midi_ensure_lock();
  if (handle <= 0) return;
  HMIDIIN hin = NULL;
  EnterCriticalSection(&g_win_midi_cs);
  for (int i = 0; i < MB_WIN_MIDI_MAX_OPEN; i++) {
    if (g_win_midi_open[i].handle == handle) {
      hin = g_win_midi_open[i].hin;
      g_win_midi_open[i].handle = 0;
      g_win_midi_open[i].hin = NULL;
      break;
    }
  }
  mb_midi_queue_forget(&g_win_midi_q, handle);
  LeaveCriticalSection(&g_win_midi_cs);
  if (hin) win_midi_close_hin(hin);
}

extern "C" int32_t mb_host_midi_poll(double *out, int32_t max_len) {
  win_midi_ensure_lock();
  EnterCriticalSection(&g_win_midi_cs);
  int32_t n = mb_midi_queue_drain(&g_win_midi_q, out, max_len);
  LeaveCriticalSection(&g_win_midi_cs);
  return n;
}

extern "C" void mb_midi_tell(mb_outside_fn f) {
  win_midi_ensure_lock();
  int32_t st = 0, seq = 0;
  EnterCriticalSection(&g_win_midi_cs);
  int has = mb_midi_queue_take_notify(&g_win_midi_q, &st, &seq);
  LeaveCriticalSection(&g_win_midi_cs);
  if (has && f) f(MB_OUTSIDE_MIDI, st, seq);
}
