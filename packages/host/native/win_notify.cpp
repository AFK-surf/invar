// Notifications on Windows (packages/hostapi/src/notify.pion), as mac_app.m has them: the system's toasts (ToastNotificationManager,
// WinRT through its ABI and WRL, nothing packaged) where the program is an app (its identity, INVAR_APP_ID: win_life.h),
// one per tag (a newer one with the same tag takes its place in the system's list too), tapped it brings the app to
// the front with what it was shown with (its Activated, on a thread of the system's: what it opens kept for the app's
// next frame, the window brought back on its own thread: WM_MB_TAPPED). A program without one keeps them only. Either
// way each is kept (one per tag) and said on the log: its tag and how long its title and body are (NOTICE <tag>\t
// title=<n>\tbody=<n>, in UTF-16 code units), never its words, which are the person's (whoever started the program
// keeps its stdout); a run someone stands for (win_app.c looked_at_run: scripted, driven…) says them (NOTICE <tag>\t
// <title>\t<body>), as a scripted run taps one by its words (mb_notice_drive: drive 6), which gives the app what it
// opens as a tap would, or looks for one (7).
//
// An app outside a package shows toasts under its AppUserModelID (the process's: win_life.h life_identity) once the
// system knows that id's name and icon: HKCU\Software\Classes\AppUserModelId\<id> (DisplayName, IconUri), written on
// the dedicated WinRT worker thread, the icon the program's own (its resource 1's largest picture, a PNG: written beside
// its data). What the system allows: its settings for the app (the notifier's Setting), queried asynchronously on the
// worker thread (5 pending until the first refresh lands, then 1/2/0); nothing to ask (Windows asks no app).
//
// The number on the app's taskbar buttons (@hostapi.set_badge, what waits for the person: a Mac's Dock tile's badge):
// Windows draws none of an app's own, so it is an overlay icon over each taskbar button (ITaskbarList3::SetOverlayIcon),
// rendered and applied on a dedicated STA thread (GDI+ + Shell COM) so the UI thread never blocks on Shell IPC. Put on
// again each time the taskbar makes a button anew (TaskbarButtonCreated) and rescaled on WM_DPICHANGED.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <objidl.h>
#include <gdiplus.h>
#include <roapi.h>
#include <wrl.h>
#include <wrl/wrappers/corewrappers.h>
#include <windows.applicationmodel.h>
#include <windows.ui.notifications.h>
#include <windows.data.xml.dom.h>
#if defined(__has_include)
#if __has_include(<notificationactivationcallback.h>)
#include <notificationactivationcallback.h>
#define MB_HAS_WINSDK_NOTIFICATION_ACTIVATION_CALLBACK 1
#endif
#endif
#include <stdio.h>
#include <stdlib.h>
#include <new>
#include <string>
#include <vector>
#include "win.h"
#include "invar_env.h"
#include "tray_hide.h"
#include "win_badge_sched.h"
#include "win_launch_queue.h"
#include "win_notify_activator.h"
#include "win_notify_queue.h"

#ifndef MB_HAS_WINSDK_NOTIFICATION_ACTIVATION_CALLBACK
struct NOTIFICATION_USER_INPUT_DATA {
  LPCWSTR Key;
  LPCWSTR Value;
};

MIDL_INTERFACE("53E31837-6600-4A81-9395-75CFFE746F94")
INotificationActivationCallback : public IUnknown {
 public:
  virtual HRESULT STDMETHODCALLTYPE Activate(LPCWSTR appUserModelId, LPCWSTR invokedArgs,
                                             const NOTIFICATION_USER_INPUT_DATA *data, ULONG count) = 0;
};
#endif

#pragma comment(lib, "runtimeobject.lib")
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

using namespace Microsoft::WRL;
using namespace Microsoft::WRL::Wrappers;
using namespace ABI::Windows::Data::Xml::Dom;
using namespace ABI::Windows::Foundation;
using namespace ABI::Windows::UI::Notifications;

namespace {

// UI-thread-only in-memory notification list (no WinRT/COM objects held here).
struct Notice {
  std::wstring tag, title, body, opens;
};

std::vector<Notice> notices;
SRWLOCK opened_lock = SRWLOCK_INIT;
// Heap-allocated and intentionally never destroyed so exit(0) never races Activated callbacks on static teardown.
std::wstring *opened_str = NULL;  // what the last one tapped opens, till the app takes it
const wchar_t *const group = L"mbui";

std::wstring wide(moonbit_string_t s) { return std::wstring((const wchar_t *)s, (size_t)Moonbit_array_length(s)); }

moonbit_string_t of(const std::wstring &s) {
  moonbit_string_t out = moonbit_make_string_raw((int32_t)s.size());
  if (!s.empty()) memcpy(out, s.data(), s.size() * sizeof(wchar_t));
  return out;
}

std::string utf8(const std::wstring &w) {
  int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), NULL, 0, NULL, NULL);
  std::string s((size_t)n, '\0');
  if (n) WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, NULL, NULL);
  return s;
}

// a tag as the system takes it (at most 64 characters): its FNV-1a 64's hex
std::wstring system_tag(const std::wstring &tag) {
  unsigned long long h = 1469598103934665603ull;
  for (wchar_t c : tag) {
    h ^= (unsigned long long)c;
    h *= 1099511628211ull;
  }
  wchar_t b[17];
  _snwprintf(b, 17, L"%016llx", h);
  b[16] = 0;
  return b;
}

// IID_INotificationActivationCallback = {53E31837-6600-4A81-9395-75CFFE746F94}
const IID kIidNotificationActivationCallback = {
    0x53e31837, 0x6600, 0x4a81, {0x93, 0x95, 0x75, 0xcf, 0xfe, 0x74, 0x6f, 0x94}};

GUID to_win_guid(const mb::ToastGuid &g) {
  GUID out{};
  out.Data1 = (unsigned long)g.data1;
  out.Data2 = (unsigned short)g.data2;
  out.Data3 = (unsigned short)g.data3;
  memcpy(out.Data4, g.data4, sizeof(out.Data4));
  return out;
}

// Resolves this executable's path for HKCU LocalServer32 registration. When running from an immutable release slot
// (`<install_dir>\releases\<build>\<exe>.exe`) and the root stub `<install_dir>\<exe>.exe` exists, prefers the root
// stub so Action Center clicks survive app upgrades and old-slot cleanup.
std::wstring own_activator_exe_path() {
  DWORD cap = MAX_PATH;
  std::wstring self;
  for (;;) {
    std::vector<wchar_t> buf(cap);
    DWORD n = GetModuleFileNameW(NULL, buf.data(), cap);
    if (n == 0) return L"";
    if (n < cap) {
      self.assign(buf.data(), (size_t)n);
      break;
    }
    if (cap >= 32768) return L"";
    cap *= 2;
  }
  size_t leaf = self.find_last_of(L'\\');
  if (leaf != std::wstring::npos && leaf > 0) {
    size_t s1 = self.find_last_of(L'\\', leaf - 1);
    if (s1 != std::wstring::npos && s1 > 0) {
      size_t s2 = self.find_last_of(L'\\', s1 - 1);
      if (s2 != std::wstring::npos && _wcsicmp(self.substr(s2 + 1, s1 - s2 - 1).c_str(), L"releases") == 0) {
        std::wstring cand = self.substr(0, s2) + self.substr(leaf);
        if (GetFileAttributesW(cand.c_str()) != INVALID_FILE_ATTRIBUTES) return cand;
      }
    }
  }
  return self;
}

// the program's own icon's largest picture (its group 1's entries: PNGs, the Windows packaging script), as a file in
// the app's data folder (win_life.h data_root) the system can read: its path, "" none. Written again, and the system
// told of it again (register_id), as each run's notifications first get ready: a run with another data folder points
// the system at the file in it.
std::wstring own_icon_file(const std::wstring &id) {
  (void)id;
  HMODULE m = GetModuleHandleW(NULL);
  HRSRC g = FindResourceW(m, MAKEINTRESOURCEW(1), MAKEINTRESOURCEW(14));  // RT_GROUP_ICON
  const BYTE *dir = g ? (const BYTE *)LockResource(LoadResource(m, g)) : NULL;
  if (!dir) return L"";
  // GRPICONDIR: reserved, type, count; then 14-byte entries (width, height, colours, reserved, planes, bits, size, id)
  int count = dir[4] | dir[5] << 8, best = -1, best_w = -1;
  for (int i = 0; i < count; i++) {
    const BYTE *e = dir + 6 + 14 * i;
    int w = e[0] ? e[0] : 256;
    if (w > best_w) best_w = w, best = e[12] | e[13] << 8;
  }
  HRSRC r = best >= 0 ? FindResourceW(m, MAKEINTRESOURCEW(best), MAKEINTRESOURCEW(3))  /* RT_ICON */ : NULL;
  const BYTE *png = r ? (const BYTE *)LockResource(LoadResource(m, r)) : NULL;
  DWORD n = r ? SizeofResource(m, r) : 0;
  if (!png || n < 8 || memcmp(png, "\x89PNG", 4) != 0) return L"";
  const wchar_t *root = mb_win_data_root();
  if (!root || !*root) return L"";
  std::wstring dirpath = root;
  SHCreateDirectoryExW(NULL, dirpath.c_str(), NULL);
  std::wstring path = dirpath + L"\\notice-icon.png";
  HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
  if (f == INVALID_HANDLE_VALUE) return L"";
  DWORD put = 0;
  BOOL ok = WriteFile(f, png, n, &put, NULL) && put == n;
  CloseHandle(f);
  return ok ? path : L"";
}

// the system told the app's name, icon, and (when allowed) COM CustomActivator CLSID for its id (what an app outside
// a package shows toasts with). Returns true when HKCU CustomActivator + LocalServer32 were registered.
bool register_id(const std::wstring &id, const std::wstring &name, bool allow_com_activator,
                 const std::wstring &clsid_str) {
  std::wstring key = L"Software\\Classes\\AppUserModelId\\" + id;
  HKEY k = NULL;
  if (RegCreateKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, NULL, 0, KEY_SET_VALUE, NULL, &k, NULL) != ERROR_SUCCESS)
    return false;
  std::wstring shown = name.empty() ? id : name;
  RegSetValueExW(k, L"DisplayName", 0, REG_SZ, (const BYTE *)shown.c_str(), (DWORD)((shown.size() + 1) * sizeof(wchar_t)));
  std::wstring icon = own_icon_file(id);
  if (!icon.empty())
    RegSetValueExW(k, L"IconUri", 0, REG_SZ, (const BYTE *)icon.c_str(), (DWORD)((icon.size() + 1) * sizeof(wchar_t)));

  bool com_registered = false;
  if (allow_com_activator && !clsid_str.empty()) {
    std::wstring exe = own_activator_exe_path();
    std::wstring cmd = mb::build_local_server_command(exe, L"--mb-toast-activated");
    if (!cmd.empty()) {
      std::wstring ls_key = L"Software\\Classes\\CLSID\\" + clsid_str + L"\\LocalServer32";
      HKEY lk = NULL;
      if (RegCreateKeyExW(HKEY_CURRENT_USER, ls_key.c_str(), 0, NULL, 0, KEY_SET_VALUE, NULL, &lk, NULL) ==
          ERROR_SUCCESS) {
        LONG lr = RegSetValueExW(lk, NULL, 0, REG_SZ, (const BYTE *)cmd.c_str(),
                                 (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(lk);
        if (lr == ERROR_SUCCESS &&
            RegSetValueExW(k, L"CustomActivator", 0, REG_SZ, (const BYTE *)clsid_str.c_str(),
                           (DWORD)((clsid_str.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS) {
          com_registered = true;
        }
      }
    }
  }
  RegCloseKey(k);
  return com_registered;
}

// a tap: what it opens kept for the app, the window brought back on its own thread
void tapped(const std::wstring &tag, const std::wstring &opens) {
  AcquireSRWLockExclusive(&opened_lock);
  if (!opened_str) opened_str = new std::wstring();
  *opened_str = opens;
  ReleaseSRWLockExclusive(&opened_lock);
  fprintf(stdout, "NOTICE TAP %s\n", utf8(tag).c_str());
  fflush(stdout);
  PostMessageW((HWND)mb_app_hwnd(), WM_MB_TAPPED, 0, 0);
  mb_app_wake();
}

void forget(const std::wstring &tag) {
  for (size_t i = 0; i < notices.size(); i++)
    if (notices[i].tag == tag) {
      notices.erase(notices.begin() + (long)i);
      return;
    }
}

class ToastActivationCallback final : public INotificationActivationCallback {
 public:
  explicit ToastActivationCallback(mb::ToastActivationDedup *dedup) : ref_count_(1), dedup_(dedup) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
    if (!ppv) return E_POINTER;
    *ppv = NULL;
    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, kIidNotificationActivationCallback)) {
      *ppv = static_cast<INotificationActivationCallback *>(this);
      AddRef();
      return S_OK;
    }
    return E_NOINTERFACE;
  }

  ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_count_); }

  ULONG STDMETHODCALLTYPE Release() override {
    ULONG next = (ULONG)InterlockedDecrement(&ref_count_);
    if (next == 0) delete this;
    return next;
  }

  HRESULT STDMETHODCALLTYPE Activate(LPCWSTR appUserModelId, LPCWSTR invokedArgs,
                                     const NOTIFICATION_USER_INPUT_DATA *data, ULONG count) override {
    (void)appUserModelId;
    (void)data;
    (void)count;
    std::wstring args = invokedArgs ? std::wstring(invokedArgs) : std::wstring();
    std::wstring tag;
    std::wstring opens;
    uint64_t pid_token = 0;
    uint64_t seq = 0;
    mb::parse_toast_launch(args, tag, opens, pid_token, seq);
    if (!dedup_ || dedup_->should_dispatch(pid_token, seq)) {
      tapped(tag, opens);
    }
    return S_OK;
  }

 private:
  ~ToastActivationCallback() = default;
  volatile LONG ref_count_;
  mb::ToastActivationDedup *dedup_;
};

class ToastActivationClassFactory final : public IClassFactory {
 public:
  explicit ToastActivationClassFactory(mb::ToastActivationDedup *dedup) : ref_count_(1), dedup_(dedup) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
    if (!ppv) return E_POINTER;
    *ppv = NULL;
    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IClassFactory)) {
      *ppv = static_cast<IClassFactory *>(this);
      AddRef();
      return S_OK;
    }
    return E_NOINTERFACE;
  }

  ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_count_); }

  ULONG STDMETHODCALLTYPE Release() override {
    ULONG next = (ULONG)InterlockedDecrement(&ref_count_);
    if (next == 0) delete this;
    return next;
  }

  HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown *outer, REFIID riid, void **ppv) override {
    if (!ppv) return E_POINTER;
    *ppv = NULL;
    if (outer) return CLASS_E_NOAGGREGATION;
    ToastActivationCallback *cb = new (std::nothrow) ToastActivationCallback(dedup_);
    if (!cb) return E_OUTOFMEMORY;
    HRESULT hr = cb->QueryInterface(riid, ppv);
    cb->Release();
    return hr;
  }

  HRESULT STDMETHODCALLTYPE LockServer(BOOL lock) override {
    (void)lock;
    return S_OK;
  }

 private:
  ~ToastActivationClassFactory() = default;
  volatile LONG ref_count_;
  mb::ToastActivationDedup *dedup_;
};

struct WinNoticeOps {
  using ToastHandle = ComPtr<IToastNotification>;
  using Token = EventRegistrationToken;

  int toasts = -1;  // -1 not tried yet, 0 unavailable, 1 ready
  ComPtr<IToastNotifier> notifier;
  ComPtr<IToastNotificationHistory> history;
  // Populated on the UI thread in mb_win_notify_start() before spawning the worker thread.
  std::wstring aumid;
  std::wstring app_name;
  bool allow_com_activator = false;
  // Worker-thread-initialized COM CustomActivator state (lifetime tied to intentionally leaked NoticeWorker).
  bool com_activator_ready = false;
  DWORD com_reg_cookie = 0;
  ComPtr<IClassFactory> com_factory;
  mb::ToastActivationDedup dedup;
  uint64_t pid_token = 0;
  uint64_t next_seq = 0;

  bool ensure_ready() {
    if (toasts >= 0) return toasts == 1;
    toasts = 0;
    if (aumid.empty()) return false;
    if (pid_token == 0) {
      pid_token = ((uint64_t)GetCurrentProcessId() << 32) | ((uint64_t)GetTickCount64() & 0xFFFFFFFFull);
      if (pid_token == 0) pid_token = 1;
      dedup.set_current_pid_token(pid_token);
    }
    mb::ToastGuid tguid = mb::clsid_for_aumid(aumid);
    std::wstring clsid_str = mb::format_toast_guid(tguid);
    bool co_ok = com_activator_ready;
    if (allow_com_activator && !co_ok) {
      ToastActivationClassFactory *raw_factory = new (std::nothrow) ToastActivationClassFactory(&dedup);
      if (raw_factory) {
        com_factory.Attach(raw_factory);
        GUID clsid = to_win_guid(tguid);
        HRESULT reg_hr = CoRegisterClassObject(clsid, com_factory.Get(), CLSCTX_LOCAL_SERVER, REGCLS_MULTIPLEUSE,
                                               &com_reg_cookie);
        if (SUCCEEDED(reg_hr)) {
          co_ok = true;
        } else {
          com_factory.Reset();
          com_reg_cookie = 0;
          fprintf(stderr, "NOTICE CustomActivator CoRegisterClassObject failed (%08lx), using in-process fallback\n",
                  (unsigned long)reg_hr);
          fflush(stderr);
        }
      }
    }
    bool reg_ok = register_id(aumid, app_name, co_ok, clsid_str);
    if (co_ok) {
      if (reg_ok) {
        com_activator_ready = true;
      } else {
        CoRevokeClassObject(com_reg_cookie);
        com_reg_cookie = 0;
        com_factory.Reset();
        com_activator_ready = false;
        fprintf(stderr, "NOTICE CustomActivator HKCU registration failed, using in-process fallback\n");
        fflush(stderr);
      }
    }
    ComPtr<IToastNotificationManagerStatics> mgr;
    if (FAILED(::Windows::Foundation::GetActivationFactory(
            HStringReference(RuntimeClass_Windows_UI_Notifications_ToastNotificationManager).Get(), &mgr)))
      return false;
    if (FAILED(mgr->CreateToastNotifierWithId(HStringReference(aumid.c_str()).Get(), &notifier))) return false;
    ComPtr<IToastNotificationManagerStatics2> mgr2;
    if (SUCCEEDED(mgr.As(&mgr2))) mgr2->get_History(&history);
    toasts = 1;
    return true;
  }

  int32_t query_setting() {
    if (!notifier) return 0;
    NotificationSetting s = NotificationSetting_Enabled;
    if (FAILED(notifier->get_Setting(&s))) return 0;
    return s == NotificationSetting_Enabled ? 1 : 2;
  }

  ComPtr<IToastNotification> toast_of(const std::wstring &tag, const std::wstring &title, const std::wstring &body,
                                      const std::wstring &launch, bool silent) {
    std::wstring xml = mb::build_toast_xml(title, body, launch, silent);
    ComPtr<IInspectable> made;
    ComPtr<IXmlDocument> doc;
    ComPtr<IXmlDocumentIO> io;
    if (FAILED(RoActivateInstance(HStringReference(RuntimeClass_Windows_Data_Xml_Dom_XmlDocument).Get(), &made)) ||
        FAILED(made.As(&doc)) || FAILED(made.As(&io)) || FAILED(io->LoadXml(HStringReference(xml.c_str()).Get())))
      return nullptr;
    ComPtr<IToastNotificationFactory> factory;
    ComPtr<IToastNotification> toast;
    if (FAILED(::Windows::Foundation::GetActivationFactory(
            HStringReference(RuntimeClass_Windows_UI_Notifications_ToastNotification).Get(), &factory)) ||
        FAILED(factory->CreateToastNotification(doc.Get(), &toast)))
      return nullptr;
    ComPtr<IToastNotification2> tagged;
    if (SUCCEEDED(toast.As(&tagged))) {
      tagged->put_Tag(HStringReference(system_tag(tag).c_str()).Get());
      tagged->put_Group(HStringReference(group).Get());
    }
    return toast;
  }

  bool show_toast(const std::wstring &tag, const std::wstring &title, const std::wstring &body,
                  const std::wstring &opens, bool silent, ToastHandle &out_toast, Token &out_token, bool &out_subscribed) {
    uint64_t seq = ++next_seq;
    std::wstring launch = mb::encode_toast_launch(pid_token, seq, tag, opens);
    ComPtr<IToastNotification> toast = toast_of(tag, title, body, launch, silent);
    if (!toast) return false;
    out_token = {};
    out_subscribed = false;
    if (!com_activator_ready) {
      // Graceful fallback when COM CustomActivator is unavailable (e.g. restricted sandbox or scripted run).
      std::wstring t = tag, o = opens;
      mb::ToastActivationDedup *dedup_ptr = &dedup;
      uint64_t pt = pid_token;
      HRESULT sub = toast->add_Activated(Callback<ITypedEventHandler<ToastNotification *, IInspectable *>>(
                                             [t, o, dedup_ptr, pt, seq](IToastNotification *, IInspectable *) -> HRESULT {
                                               if (!dedup_ptr || dedup_ptr->should_dispatch(pt, seq)) {
                                                 tapped(t, o);
                                               }
                                               return S_OK;
                                             })
                                             .Get(),
                                         &out_token);
      out_subscribed = SUCCEEDED(sub);
    }
    HRESULT shown = notifier->Show(toast.Get());
    fprintf(stdout, SUCCEEDED(shown) ? "NOTICE shown by the system\n" : "NOTICE not shown by the system (%08lx)\n",
            (unsigned long)shown);
    fflush(stdout);
    if (FAILED(shown)) {
      if (out_subscribed) toast->remove_Activated(out_token);
      out_subscribed = false;
      return false;
    }
    out_toast = toast;
    return true;
  }

  void revoke_activated(ToastHandle &toast, Token token) {
    if (toast) toast->remove_Activated(token);
  }

  void remove_history(const std::wstring &tag) {
    if (toasts == 1 && history) {
      history->RemoveGroupedTagWithId(HStringReference(system_tag(tag).c_str()).Get(), HStringReference(group).Get(),
                                      HStringReference(aumid.c_str()).Get());
    }
  }

  void wake() { mb_app_wake(); }
};

// Heap-allocated and intentionally never destroyed so exit(0) never tears down worker state mid-flight.
struct NoticeWorker {
  mb::WinNoticeQueue<WinNoticeOps> queue{5};
  WinNoticeOps ops;
  HANDLE wake_ev = NULL;
  HANDLE thread = NULL;
  bool started = false;
};

NoticeWorker *notice_worker = NULL;

DWORD WINAPI notice_worker_proc(LPVOID arg) {
  NoticeWorker *w = static_cast<NoticeWorker *>(arg);
  HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
  if (FAILED(hr)) {
    fprintf(stderr, "NOTICE worker RoInitialize failed (%08lx)\n", (unsigned long)hr);
    fflush(stderr);
    w->queue.on_init_failed(w->ops);
    return 0;
  }
  for (;;) {
    w->queue.drain(w->ops);
    WaitForSingleObject(w->wake_ev, INFINITE);
  }
}

NoticeWorker *get_notice_worker() {
  if (!notice_worker) notice_worker = new NoticeWorker();
  return notice_worker;
}

bool has_app_id() {
  const wchar_t *id = mb_win_app_id();
  return id && *id;
}

}  // namespace

extern "C" {

void mb_win_notify_start(void) {
  NoticeWorker *w = get_notice_worker();
  if (w->started) return;
  w->started = true;
  const wchar_t *id = mb_win_app_id();
  if (!id || !*id) {
    w->queue.set_initial_setting(0);
    return;
  }
  const wchar_t *name = mb_win_app_name();
  w->ops.aumid = id;
  w->ops.app_name = name ? name : L"";
  bool is_scripted =
      mb_win_looked_at_run() || invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_DRIVE") || invar_getenv("INVAR_DRIVE_B64");
  const wchar_t *aux_win = invar_wgetenv(L"INVAR_WINDOW");
  w->ops.allow_com_activator = !is_scripted && !(aux_win && *aux_win);
  w->queue.set_initial_setting(5);
  w->queue.request_refresh();
  w->wake_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
  if (!w->wake_ev) {
    fprintf(stderr, "NOTICE worker CreateEventW failed (%lu)\n", (unsigned long)GetLastError());
    fflush(stderr);
    w->queue.on_init_failed(w->ops);
    return;
  }
  w->thread = CreateThread(NULL, 0, notice_worker_proc, w, 0, NULL);
  if (!w->thread) {
    fprintf(stderr, "NOTICE worker CreateThread failed (%lu)\n", (unsigned long)GetLastError());
    fflush(stderr);
    CloseHandle(w->wake_ev);
    w->wake_ev = NULL;
    w->queue.on_init_failed(w->ops);
    return;
  }
  SetEvent(w->wake_ev);
}

void mb_win_notify_refresh(void) {
  if (!has_app_id()) return;
  NoticeWorker *w = get_notice_worker();
  if (!w->started) {
    mb_win_notify_start();
    return;
  }
  w->queue.request_refresh();
  if (w->wake_ev) SetEvent(w->wake_ev);
}

void mb_host_notice_show(moonbit_string_t channel, moonbit_string_t tag, moonbit_string_t title, moonbit_string_t body,
                         moonbit_string_t opens, int32_t silent) {
  (void)channel;  // (one list per app: Windows has no channels of an app's)
  Notice n{wide(tag), wide(title), wide(body), wide(opens)};
  forget(n.tag);
  if (mb_win_looked_at_run())
    fprintf(stdout, "NOTICE %s\t%s\t%s\n", utf8(n.tag).c_str(), utf8(n.title).c_str(), utf8(n.body).c_str());
  else
    fprintf(stdout, "NOTICE %s\ttitle=%lu\tbody=%lu\n", utf8(n.tag).c_str(), (unsigned long)n.title.size(),
            (unsigned long)n.body.size());
  fflush(stdout);
  if (has_app_id()) {
    mb_win_notify_start();
    NoticeWorker *w = get_notice_worker();
    w->queue.enqueue_show(n.tag, n.title, n.body, n.opens, silent != 0);
    if (w->wake_ev) SetEvent(w->wake_ev);
  }
  notices.push_back(std::move(n));
}

// The system's own bars (@hostapi.nav_bar): none here, the app draws its own.
int32_t mb_host_nav_bar(moonbit_string_t spec) {
  (void)spec;
  return 0;
}

int32_t mb_host_nav_able(void) { return 0; }

void mb_host_notice_cancel(moonbit_string_t tag_s) {
  std::wstring tag = wide(tag_s);
  forget(tag);
  if (has_app_id()) {
    mb_win_notify_start();
    NoticeWorker *w = get_notice_worker();
    w->queue.enqueue_cancel(tag);
    if (w->wake_ev) SetEvent(w->wake_ev);
  }
}

int32_t mb_host_notice_state(int32_t what) {
  switch (what) {
    // what the system allows: 6 no way to post (no app id: a toast cannot be raised), else 5 pending until the first
    // async refresh completes, then 1 granted / 2 denied / 0 unknown (the setting not read)
    case 0: {
      if (!has_app_id()) return 6;
      if (!notice_worker || !notice_worker->started) return 5;
      return notice_worker->queue.setting();
    }
    // (nothing to ask on Windows: no answer)
    case 1: return 0;
    case 2: return -1;
    // the system's settings of notifications opened
    case 3:
      if (invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_DRIVE") || invar_getenv("INVAR_DRIVE_B64")) return 1;
      return mb_win_launch_url(L"ms-settings:notifications");
    case 5: return mb_win_notice_claim();
    // the number on the app's icon: not shown here (the taskbar's overlay is not drawn)
    default: return 0;
  }
}

moonbit_string_t mb_host_notice_text(int32_t what) {
  if (what != 0) return moonbit_make_string_raw(0);  // (no push service here)
  AcquireSRWLockExclusive(&opened_lock);
  std::wstring o;
  if (opened_str) {
    o = *opened_str;
    opened_str->clear();
  }
  ReleaseSRWLockExclusive(&opened_lock);
  return of(o);
}

// A scripted run's: the one whose title or words hold `text` tapped (1 when there is one), or only looked for.
int32_t mb_notice_drive(int32_t tap, const wchar_t *text) {
  for (size_t i = 0; i < notices.size(); i++) {
    const Notice &n = notices[i];
    if (n.title.find(text) == std::wstring::npos && n.body.find(text) == std::wstring::npos) continue;
    if (tap) {
      std::wstring tag = n.tag, opens = n.opens;
      if (has_app_id()) {
        mb_win_notify_start();
        NoticeWorker *w = get_notice_worker();
        w->queue.enqueue_cancel(tag);
        if (w->wake_ev) SetEvent(w->wake_ev);
      }
      forget(tag);
      tapped(tag, opens);
    }
    return 1;
  }
  return 0;
}

}  // extern "C"

// ---- the number on the taskbar button ----

namespace {

struct WinBadgeOps {
  using IconHandle = HICON;

  ComPtr<ITaskbarList3> taskbar;
  ULONG_PTR gdiplus_token = 0;

  bool is_window(uintptr_t hwnd) { return hwnd != 0 && IsWindow((HWND)hwnd) != FALSE; }

  // the number drawn `px` square: round, red, its figures white and bold, as large as they fit
  HICON render_icon(int n, int px) {
    if (!gdiplus_token) {
      Gdiplus::GdiplusStartupInput in;
      if (Gdiplus::GdiplusStartup(&gdiplus_token, &in, NULL) != Gdiplus::Ok) return NULL;
    }
    HICON icon = NULL;
    {
      Gdiplus::Bitmap bmp(px, px, PixelFormat32bppARGB);
      Gdiplus::Graphics g(&bmp);
      g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
      g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
      g.Clear(Gdiplus::Color(0, 0, 0, 0));
      Gdiplus::SolidBrush red(Gdiplus::Color(255, 0xE5, 0x48, 0x4D));
      g.FillEllipse(&red, 0.0f, 0.0f, (Gdiplus::REAL)px, (Gdiplus::REAL)px);
      std::wstring figures = n > 99 ? L"99+" : std::to_wstring(n);
      Gdiplus::REAL size = px * (figures.size() == 1 ? 0.66f : figures.size() == 2 ? 0.52f : 0.4f);
      Gdiplus::FontFamily face(L"Segoe UI");
      Gdiplus::Font font(&face, size, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
      Gdiplus::StringFormat at;
      at.SetAlignment(Gdiplus::StringAlignmentCenter);
      at.SetLineAlignment(Gdiplus::StringAlignmentCenter);
      Gdiplus::SolidBrush white(Gdiplus::Color(255, 255, 255, 255));
      g.DrawString(figures.c_str(), -1, &font, Gdiplus::RectF(0.0f, 0.0f, (Gdiplus::REAL)px, (Gdiplus::REAL)px), &at,
                   &white);
      bmp.GetHICON(&icon);
    }
    return icon;
  }

  void destroy_icon(HICON icon) {
    if (icon) DestroyIcon(icon);
  }

  bool set_overlay(uintptr_t hwnd, HICON icon, const wchar_t *desc) {
    if (!taskbar) {
      if (FAILED(CoCreateInstance(CLSID_TaskbarList, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&taskbar))) ||
          FAILED(taskbar->HrInit())) {
        taskbar.Reset();
        return false;
      }
    }
    return SUCCEEDED(taskbar->SetOverlayIcon((HWND)hwnd, icon, desc));
  }

  void reset_taskbar() { taskbar.Reset(); }
};

// Heap-allocated and intentionally never destroyed so exit(0) never tears down STA COM state mid-flight.
struct BadgeWorker {
  mb::WinBadgeScheduler<WinBadgeOps> sched;
  WinBadgeOps ops;
  HANDLE wake_ev = NULL;
  HANDLE thread = NULL;
  bool thread_started = false;
};

BadgeWorker *badge_worker = NULL;

DWORD WINAPI badge_worker_proc(LPVOID arg) {
  BadgeWorker *w = static_cast<BadgeWorker *>(arg);
  HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
  if (FAILED(hr)) {
    fprintf(stderr, "BADGE worker CoInitializeEx failed (%08lx)\n", (unsigned long)hr);
    fflush(stderr);
    w->sched.on_init_failed();
    return 0;
  }
  for (;;) {
    uint32_t wait_ms = w->sched.drain(w->ops, GetTickCount64());
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
    DWORD timeout = wait_ms == UINT32_MAX ? INFINITE : (DWORD)wait_ms;
    DWORD r = MsgWaitForMultipleObjectsEx(1, &w->wake_ev, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    if (r == WAIT_OBJECT_0 + 1) {
      while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
      }
    }
  }
}

BadgeWorker *get_badge_worker() {
  if (!badge_worker) badge_worker = new BadgeWorker();
  return badge_worker;
}

void wake_badge_worker(BadgeWorker *w) {
  if (!w->thread_started) {
    w->thread_started = true;
    w->wake_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!w->wake_ev) {
      fprintf(stderr, "BADGE worker CreateEventW failed (%lu)\n", (unsigned long)GetLastError());
      fflush(stderr);
      w->sched.on_init_failed();
      return;
    }
    w->thread = CreateThread(NULL, 0, badge_worker_proc, w, 0, NULL);
    if (!w->thread) {
      fprintf(stderr, "BADGE worker CreateThread failed (%lu)\n", (unsigned long)GetLastError());
      fflush(stderr);
      CloseHandle(w->wake_ev);
      w->wake_ev = NULL;
      w->sched.on_init_failed();
      return;
    }
  }
  if (w->wake_ev) SetEvent(w->wake_ev);
}

int badge_px_for_hwnd(HWND h, unsigned dpi_override) {
  UINT dpi = dpi_override ? (UINT)dpi_override : GetDpiForWindow(h);
  return GetSystemMetricsForDpi(SM_CXSMICON, dpi ? dpi : 96);
}

}  // namespace

extern "C" {

void mb_win_badge(void *hwnd, int n) {
  if (!hwnd) return;
  BadgeWorker *w = get_badge_worker();
  int px = n > 0 ? badge_px_for_hwnd((HWND)hwnd, 0) : 0;
  if (w->sched.on_set_badge((uintptr_t)hwnd, n, px)) wake_badge_worker(w);
}

void mb_win_badge_ready(void *hwnd, int n) {
  if (!hwnd) return;
  BadgeWorker *w = get_badge_worker();
  int px = n > 0 ? badge_px_for_hwnd((HWND)hwnd, 0) : 0;
  if (w->sched.on_taskbar_ready((uintptr_t)hwnd, n, px)) wake_badge_worker(w);
}

void mb_win_badge_dpi(void *hwnd, int n, unsigned dpi) {
  if (!hwnd || n <= 0) return;
  BadgeWorker *w = get_badge_worker();
  int px = badge_px_for_hwnd((HWND)hwnd, dpi);
  if (w->sched.on_dpi_changed((uintptr_t)hwnd, n, px)) wake_badge_worker(w);
}

void mb_win_badge_closed(void *hwnd) {
  if (!hwnd || !badge_worker) return;
  if (badge_worker->sched.on_window_closed((uintptr_t)hwnd) && badge_worker->thread_started && badge_worker->wake_ev) {
    SetEvent(badge_worker->wake_ev);
  }
}

}  // extern "C"

// ---- background shell launch queue (URLs and file reveals on a dedicated STA thread) ----

namespace {

struct WinLaunchOps {
  void open_url(const std::wstring &url) {
    SHELLEXECUTEINFOW sei = {};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOASYNC;
    sei.lpVerb = L"open";
    sei.lpFile = url.c_str();
    sei.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&sei)) {
      DWORD err = GetLastError();
      fprintf(stderr, "launch url failed (%lu)\n", (unsigned long)err);
      fflush(stderr);
    }
  }

  void reveal_file(const std::wstring &path) {
    PIDLIST_ABSOLUTE item = ILCreateFromPathW(path.c_str());
    if (!item) {
      DWORD err = GetLastError();
      fprintf(stderr, "reveal file failed (%lu)\n", (unsigned long)err);
      fflush(stderr);
      return;
    }
    HRESULT hr = SHOpenFolderAndSelectItems(item, 0, NULL, 0);
    ILFree(item);
    if (FAILED(hr)) {
      fprintf(stderr, "reveal file failed (%08lx)\n", (unsigned long)hr);
      fflush(stderr);
    }
  }

  void pump_messages() {
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
  }

  void on_failed(const mb::WinLaunchOp &op) {
    fprintf(stderr, "launch %s failed (worker stopped)\n",
            op.kind == mb::WinLaunchOpKind::OpenUrl ? "url" : "reveal");
    fflush(stderr);
  }
};

// Heap-allocated and intentionally never destroyed so exit(0) never tears down STA COM state mid-flight.
struct LaunchWorker {
  mb::WinLaunchQueue<WinLaunchOps> queue;
  WinLaunchOps ops;
  HANDLE wake_ev = NULL;
  HANDLE thread = NULL;
  bool ready = false;
};

INIT_ONCE launch_init_once = INIT_ONCE_STATIC_INIT;
LaunchWorker *launch_worker = NULL;

DWORD WINAPI launch_worker_proc(LPVOID arg) {
  LaunchWorker *w = static_cast<LaunchWorker *>(arg);
  HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  if (FAILED(hr)) {
    fprintf(stderr, "LAUNCH worker CoInitializeEx failed (%08lx)\n", (unsigned long)hr);
    fflush(stderr);
    w->queue.on_init_failed(w->ops);
    return 0;
  }
  for (;;) {
    w->queue.drain(w->ops);
    w->ops.pump_messages();
    DWORD r = MsgWaitForMultipleObjectsEx(1, &w->wake_ev, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    if (r == WAIT_FAILED) {
      DWORD err = GetLastError();
      fprintf(stderr, "LAUNCH worker MsgWaitForMultipleObjectsEx failed (%lu)\n", (unsigned long)err);
      fflush(stderr);
      w->queue.on_init_failed(w->ops);
      break;
    }
    if (r == WAIT_OBJECT_0 + 1) {
      w->ops.pump_messages();
    }
  }
  CoUninitialize();
  return 0;
}

BOOL CALLBACK launch_init_cb(PINIT_ONCE, PVOID, PVOID *) {
  LaunchWorker *w = new (std::nothrow) LaunchWorker();
  if (!w) {
    fprintf(stderr, "LAUNCH worker allocation failed\n");
    fflush(stderr);
    return TRUE;
  }
  w->wake_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
  if (!w->wake_ev) {
    fprintf(stderr, "LAUNCH worker CreateEventW failed (%lu)\n", (unsigned long)GetLastError());
    fflush(stderr);
    w->queue.on_init_failed(w->ops);
    launch_worker = w;
    return TRUE;
  }
  w->thread = CreateThread(NULL, 0, launch_worker_proc, w, 0, NULL);
  if (!w->thread) {
    fprintf(stderr, "LAUNCH worker CreateThread failed (%lu)\n", (unsigned long)GetLastError());
    fflush(stderr);
    CloseHandle(w->wake_ev);
    w->wake_ev = NULL;
    w->queue.on_init_failed(w->ops);
    launch_worker = w;
    return TRUE;
  }
  w->ready = true;
  launch_worker = w;
  return TRUE;
}

LaunchWorker *ensure_launch_worker() {
  InitOnceExecuteOnce(&launch_init_once, launch_init_cb, NULL, NULL);
  return (launch_worker && launch_worker->ready) ? launch_worker : NULL;
}

}  // namespace

extern "C" {

// Note: Windows C++ host stubs compile under clang-cl without C++ exceptions (/EHsc is not enabled),
// matching mb_host_notice_show and mb_win_badge above.
int32_t mb_win_launch_url(const wchar_t *url) {
  if (!url || !*url) return 0;
  LaunchWorker *w = ensure_launch_worker();
  if (!w) return 0;
  if (!w->queue.enqueue(mb::WinLaunchOpKind::OpenUrl, std::wstring(url))) return 0;
  SetEvent(w->wake_ev);
  return 1;
}

int32_t mb_win_reveal_file(const wchar_t *path) {
  if (!path || !*path) return 0;
  LaunchWorker *w = ensure_launch_worker();
  if (!w) return 0;
  if (!w->queue.enqueue(mb::WinLaunchOpKind::RevealFile, std::wstring(path))) return 0;
  SetEvent(w->wake_ev);
  return 1;
}

}  // extern "C"

// ---- MSIX packaged-app login auto-launch (Windows.ApplicationModel.StartupTask) ----

namespace {

using ABI::Windows::ApplicationModel::IStartupTask;
using ABI::Windows::ApplicationModel::IStartupTaskStatics;
using ABI::Windows::ApplicationModel::StartupTask;
using ABI::Windows::ApplicationModel::StartupTaskState;
using ABI::Windows::Foundation::AsyncStatus;
using ABI::Windows::Foundation::IAsyncOperation;
using ABI::Windows::Foundation::IAsyncOperationCompletedHandler;
using ABI::Windows::Foundation::Collections::IVectorView;

struct StartupTaskCall {
  std::wstring task_id;
  bool do_set = false;
  bool enable = false;
  int32_t result = 0;
  HANDLE done_ev = NULL;
  volatile LONG refs = 2;

  void release() {
    if (InterlockedDecrement(&refs) == 0) {
      if (done_ev) CloseHandle(done_ev);
      delete this;
    }
  }
};

struct WinRtWaitState {
  HANDLE ev = NULL;
  volatile LONG status = (LONG)AsyncStatus::Started;
  volatile LONG refs = 2;

  void release() {
    if (InterlockedDecrement(&refs) == 0) {
      if (ev) CloseHandle(ev);
      delete this;
    }
  }
};

template <typename TResult>
bool wait_winrt_op(IAsyncOperation<TResult> *op, DWORD timeout_ms) {
  if (!op) return false;
  WinRtWaitState *ws = new (std::nothrow) WinRtWaitState();
  if (!ws) return false;
  ws->ev = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (!ws->ev) {
    delete ws;
    return false;
  }
  auto handler = Callback<IAsyncOperationCompletedHandler<TResult>>(
      [ws](IAsyncOperation<TResult> *, AsyncStatus status) -> HRESULT {
        InterlockedExchange(&ws->status, (LONG)status);
        SetEvent(ws->ev);
        ws->release();
        return S_OK;
      });
  if (!handler || FAILED(op->put_Completed(handler.Get()))) {
    ws->release();
    ws->release();
    return false;
  }
  DWORD wr = WaitForSingleObject(ws->ev, timeout_ms);
  bool ok = wr == WAIT_OBJECT_0 &&
            (AsyncStatus)InterlockedCompareExchange(&ws->status, 0, 0) == AsyncStatus::Completed;
  ws->release();
  return ok;
}

int32_t run_startup_task_mta(const std::wstring &task_id, bool do_set, bool enable) {
  HRESULT ro_hr = RoInitialize(RO_INIT_MULTITHREADED);
  bool need_uninit = SUCCEEDED(ro_hr);
  if (FAILED(ro_hr) && ro_hr != RPC_E_CHANGED_MODE) return 0;

  int32_t result = 0;
  {
    HSTRING_HEADER cls_hdr;
    HSTRING cls_str = NULL;
    const wchar_t kClass[] = L"Windows.ApplicationModel.StartupTask";
    ComPtr<IStartupTaskStatics> statics;
    if (SUCCEEDED(WindowsCreateStringReference(kClass, (UINT32)(sizeof(kClass) / sizeof(kClass[0]) - 1), &cls_hdr,
                                               &cls_str)) &&
        SUCCEEDED(::Windows::Foundation::GetActivationFactory(cls_str, &statics)) && statics) {
      ComPtr<IStartupTask> task;
      if (!task_id.empty()) {
        HSTRING_HEADER id_hdr;
        HSTRING id_str = NULL;
        ComPtr<IAsyncOperation<StartupTask *>> get_op;
        if (SUCCEEDED(WindowsCreateStringReference(task_id.c_str(), (UINT32)task_id.size(), &id_hdr, &id_str)) &&
            SUCCEEDED(statics->GetAsync(id_str, &get_op)) && wait_winrt_op(get_op.Get(), 4000)) {
          (void)get_op->GetResults(&task);
        }
      } else {
        ComPtr<IAsyncOperation<IVectorView<StartupTask *> *>> list_op;
        if (SUCCEEDED(statics->GetForCurrentPackageAsync(&list_op)) && wait_winrt_op(list_op.Get(), 4000)) {
          ComPtr<IVectorView<StartupTask *>> list;
          UINT32 count = 0;
          if (SUCCEEDED(list_op->GetResults(&list)) && list && SUCCEEDED(list->get_Size(&count)) && count > 0) {
            (void)list->GetAt(0, &task);
          }
        }
      }

      if (task) {
        StartupTaskState st = ABI::Windows::ApplicationModel::StartupTaskState_Disabled;
        if (do_set) {
          if (enable) {
            ComPtr<IAsyncOperation<StartupTaskState>> req_op;
            if (SUCCEEDED(task->RequestEnableAsync(&req_op)) && wait_winrt_op(req_op.Get(), 4000) &&
                SUCCEEDED(req_op->GetResults(&st))) {
              result = mb_win_startup_task_set_ok(1, (int)st);
            }
          } else {
            if (SUCCEEDED(task->Disable()) && SUCCEEDED(task->get_State(&st))) {
              result = mb_win_startup_task_set_ok(0, (int)st);
            }
          }
        } else {
          if (SUCCEEDED(task->get_State(&st))) {
            result = mb_win_startup_task_state_enabled((int)st);
          }
        }
      }
    }
  }

  if (need_uninit) RoUninitialize();
  return result;
}

DWORD WINAPI startup_task_thread_proc(LPVOID param) {
  StartupTaskCall *call = static_cast<StartupTaskCall *>(param);
  call->result = run_startup_task_mta(call->task_id, call->do_set, call->enable);
  if (call->done_ev) SetEvent(call->done_ev);
  call->release();
  return 0;
}

int32_t dispatch_startup_task(const wchar_t *task_id, bool do_set, bool enable) {
  StartupTaskCall *call = new (std::nothrow) StartupTaskCall();
  if (!call) return 0;
  if (task_id && *task_id) call->task_id.assign(task_id);
  call->do_set = do_set;
  call->enable = enable;
  call->done_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (!call->done_ev) {
    delete call;
    return 0;
  }
  HANDLE th = CreateThread(NULL, 0, startup_task_thread_proc, call, 0, NULL);
  if (!th) {
    CloseHandle(call->done_ev);
    delete call;
    return 0;
  }
  CloseHandle(th);
  int32_t res = 0;
  if (WaitForSingleObject(call->done_ev, 5000) == WAIT_OBJECT_0) {
    res = call->result;
  }
  call->release();
  return res;
}

}  // namespace

extern "C" {

int32_t mb_win_has_package_identity(void) {
  static volatile LONG cached = -1;
  LONG prev = InterlockedCompareExchange(&cached, -1, -1);
  if (prev >= 0) return (int32_t)prev;
  int32_t has = 0;
  HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
  if (k32) {
    typedef LONG(WINAPI * GetCurrentPackageFullNameFn)(UINT32 *, PWSTR);
    GetCurrentPackageFullNameFn fn =
        reinterpret_cast<GetCurrentPackageFullNameFn>(GetProcAddress(k32, "GetCurrentPackageFullName"));
    if (fn) {
      UINT32 len = 0;
      LONG rc = fn(&len, NULL);
      has = mb_win_package_identity_from_query((long)rc, (uint32_t)len);
    }
  }
  InterlockedExchange(&cached, (LONG)has);
  return has;
}

int32_t mb_win_startup_task_get(const wchar_t *task_id) {
  return dispatch_startup_task(task_id, false, false);
}

int32_t mb_win_startup_task_set(const wchar_t *task_id, int32_t enabled) {
  return dispatch_startup_task(task_id, true, enabled != 0);
}

}  // extern "C"
