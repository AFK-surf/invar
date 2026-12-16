// Shared single-instance environment flag predicates used by win_life.h and linux_life.h.
// - INVAR_NO_SINGLE_INSTANCE: any non-empty value other than "0" / "false" / "no" / "off"
//   (ASCII case-insensitive) disables single-instance mutex/D-Bus handover while preserving
//   INVAR_APP_ID identity (tray, notifications, AppUserModelID / prgname, startup deep links).
// - INVAR_SINGLE_INSTANCE=gui (ASCII case-insensitive): defers single-instance handover (and on
//   Windows, AppUserModelID + log file startup, while keeping console attachment in .CRT$XCU)
//   from the pre-main constructor (.CRT$XCU / __attribute__((constructor))) to mb_host_run(), so
//   CLI subcommands (--probe, --smoke-test, --help) exit cleanly without env overrides while GUI
//   launches still enforce single-instance and deep-link handover. Apps using "gui" deferral must
//   not open exclusive single-writer databases/locks or rely on host logs/notifications before
//   calling ui::run() / mb_host_run().
#ifndef MB_SINGLE_INSTANCE_ENV_H
#define MB_SINGLE_INSTANCE_ENV_H
#include <stddef.h>
#ifdef _WIN32
#include <wchar.h>
#endif

static inline int mb_si_ascii_lower(int c) {
  return (c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c;
}

static inline int mb_si_ieq(const char *a, const char *b) {
  if (!a || !b) return 0;
  while (*a && *b) {
    if (mb_si_ascii_lower((unsigned char)*a) != mb_si_ascii_lower((unsigned char)*b)) return 0;
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

static inline int mb_single_instance_disabled_str(const char *v) {
  if (!v || !*v) return 0;
  if (v[0] == '0' && v[1] == '\0') return 0;
  if (mb_si_ieq(v, "false") || mb_si_ieq(v, "no") || mb_si_ieq(v, "off")) return 0;
  return 1;
}

static inline int mb_single_instance_deferred_str(const char *v) {
  return mb_si_ieq(v, "gui");
}

#ifdef _WIN32
static inline int mb_si_ieq_w(const wchar_t *a, const wchar_t *b) {
  if (!a || !b) return 0;
  while (*a && *b) {
    if (mb_si_ascii_lower((int)*a) != mb_si_ascii_lower((int)*b)) return 0;
    a++;
    b++;
  }
  return *a == L'\0' && *b == L'\0';
}

static inline int mb_single_instance_disabled_w(const wchar_t *v) {
  if (!v || !*v) return 0;
  if (v[0] == L'0' && v[1] == L'\0') return 0;
  if (mb_si_ieq_w(v, L"false") || mb_si_ieq_w(v, L"no") || mb_si_ieq_w(v, L"off")) return 0;
  return 1;
}

static inline int mb_single_instance_deferred_w(const wchar_t *v) {
  return mb_si_ieq_w(v, L"gui");
}
#endif

#endif // MB_SINGLE_INSTANCE_ENV_H
