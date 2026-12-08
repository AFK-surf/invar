// Pure C++ cookie buffering and flush-policy state machine for Windows WebView2 partitions
// (shared by win_views.cpp and host unit tests with zero Win32/COM dependencies).
#ifndef INVAR_WIN_COOKIE_BUF_H
#define INVAR_WIN_COOKIE_BUF_H

#include <cmath>
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <vector>

struct MbWinCookie {
  std::wstring name, value, domain, path;
  bool secure = false, http_only = false;
  double expires = 0.0;
  int same_site = 2;  // 1: none, 2: lax, 3: strict
};

inline std::wstring mb_win_cookie_ascii_lower(const std::wstring &s) {
  std::wstring out = s;
  for (wchar_t &c : out) {
    if (c >= L'A' && c <= L'Z') c = (wchar_t)(c + 32);
  }
  return out;
}

inline std::wstring mb_win_cookie_slot_key(const std::wstring &domain, const std::wstring &path,
                                           const std::wstring &name) {
  std::wstring out = mb_win_cookie_ascii_lower(domain);
  out.push_back(L'\n');
  out += path.empty() ? L"/" : path;
  out.push_back(L'\n');
  out += name;
  return out;
}

inline void mb_win_json_append_quoted(std::string &out, const std::string &s) {
  out.push_back('"');
  for (unsigned char c : s) {
    if (c == '"' || c == '\\') {
      out.push_back('\\');
      out.push_back((char)c);
    } else if (c == '\b') {
      out += "\\b";
    } else if (c == '\f') {
      out += "\\f";
    } else if (c == '\n') {
      out += "\\n";
    } else if (c == '\r') {
      out += "\\r";
    } else if (c == '\t') {
      out += "\\t";
    } else if (c < 0x20) {
      char buf[8];
      std::snprintf(buf, sizeof buf, "\\u%04x", (unsigned)c);
      out += buf;
    } else {
      out.push_back((char)c);
    }
  }
  out.push_back('"');
}

// Strict fail-closed single-cookie setter pipeline shared by win_views.cpp and unit tests:
// if creation or ANY security/expiry/SameSite attribute setter fails, commit() is NEVER called.
template <typename Ops>
inline bool mb_win_apply_one_cookie_fail_closed(const MbWinCookie &c, Ops &ops, std::string &err_out) {
  if (!ops.create(c.name, c.value, c.domain, c.path)) {
    err_out = "CreateCookie failed";
    return false;
  }
  if (!ops.set_secure(c.secure)) {
    err_out = "put_IsSecure failed";
    return false;
  }
  if (!ops.set_http_only(c.http_only)) {
    err_out = "put_IsHttpOnly failed";
    return false;
  }
  if (c.expires > 0.0 && !ops.set_expires(c.expires)) {
    err_out = "put_Expires failed";
    return false;
  }
  if (!ops.set_same_site(c.same_site)) {
    err_out = "put_SameSite failed";
    return false;
  }
  if (!ops.commit()) {
    err_out = "AddOrUpdateCookie failed";
    return false;
  }
  err_out.clear();
  return true;
}

struct MbWinCookieReadback {
  std::wstring slot_key;
  std::wstring value;  // internal post-write verification only; never serialized to get_cookies or logs
  bool secure = false;
  bool http_only = false;
  bool is_session = true;
  double expires = 0.0;
  int same_site = 2;  // 1: none, 2: lax, 3: strict
};

// Verifies the final observed state in post-write GetCookies readback across all three modes:
//   - Past-expiry deletion (`0 < expires <= now`): cookie MUST be absent from `observed`.
//   - Session cookie (`expires <= 0`): MUST be present with `is_session == true`, matching value & security flags.
//   - Persistent cookie (`expires > now`): MUST be present with `is_session == false`, matching value,
//     security flags, and expiry (accounting for RFC 6265bis / Chromium's 400-day maximum lifetime clamp).
inline bool mb_win_cookie_matches_readback(const MbWinCookie &want,
                                           const std::map<std::wstring, MbWinCookieReadback> &observed,
                                           double now_unix_sec,
                                           std::string &err_out) {
  std::wstring key = mb_win_cookie_slot_key(want.domain, want.path, want.name);
  auto it = observed.find(key);
  if (want.expires > 0.0 && want.expires <= now_unix_sec) {
    if (it != observed.end()) {
      err_out = "expired cookie still present in post-write readback";
      return false;
    }
    err_out.clear();
    return true;
  }
  if (it == observed.end()) {
    err_out = "cookie missing from post-write readback";
    return false;
  }
  const MbWinCookieReadback &got = it->second;
  if (got.value != want.value) {
    err_out = "cookie value mismatched in post-write readback";
    return false;
  }
  if (got.secure != want.secure || got.http_only != want.http_only || got.same_site != want.same_site) {
    err_out = "cookie attributes mismatched in post-write readback";
    return false;
  }
  if (want.expires <= 0.0) {
    if (!got.is_session || got.expires > 0.0) {
      err_out = "session cookie read back with expiration";
      return false;
    }
  } else {
    constexpr double kMaxLifetimeSec = 400.0 * 86400.0;
    double capped = (now_unix_sec > 0.0 && want.expires > now_unix_sec + kMaxLifetimeSec)
                        ? (now_unix_sec + kMaxLifetimeSec)
                        : want.expires;
    if (got.is_session || got.expires <= 0.0 || std::fabs(got.expires - capped) > 60.0) {
      err_out = "cookie expires mismatched in post-write readback";
      return false;
    }
  }
  err_out.clear();
  return true;
}

struct MbWinCookieView {
  bool persistent = false;
  std::string partition;
  unsigned gen = 0;
  bool ready = false;
};

enum MbWinCookieFlushAction {
  MB_WIN_COOKIE_FLUSH_NONE = 0,
  MB_WIN_COOKIE_FLUSH_APPLY_KEEP = 1,
  MB_WIN_COOKIE_FLUSH_APPLY_ERASE = 2,
  MB_WIN_COOKIE_FLUSH_DROP_BUCKET = 3,
};

struct MbWinCookieStore {
  // Reopen seed / pre-open legacy buffer used by flush_pending_cookies() when a view opens.
  std::map<std::string, std::vector<MbWinCookie>> pending;
  // Strictly uncommitted legacy sync writes (recorded only when has_live_view == false) that
  // have not yet been applied to any live CookieManager.
  std::map<std::string, std::vector<MbWinCookie>> uncommitted;

  static std::string key_of(bool persistent, const std::string &partition) {
    return std::string(persistent ? "p:" : "e:") + partition;
  }

  static void upsert_into(std::map<std::string, std::vector<MbWinCookie>> &m, const std::string &key,
                          const std::vector<MbWinCookie> &cookies) {
    auto &bucket = m[key];
    for (const auto &c : cookies) {
      std::wstring ck = mb_win_cookie_slot_key(c.domain, c.path, c.name);
      bool replaced = false;
      for (auto &ex : bucket) {
        if (mb_win_cookie_slot_key(ex.domain, ex.path, ex.name) == ck) {
          ex = c;
          replaced = true;
          break;
        }
      }
      if (!replaced) bucket.push_back(c);
    }
  }

  void upsert(const std::string &key, const std::vector<MbWinCookie> &cookies) { upsert_into(pending, key, cookies); }

  bool has_uncommitted(bool persistent, const std::string &partition) const {
    auto it = uncommitted.find(key_of(persistent, partition));
    return it != uncommitted.end() && !it->second.empty();
  }

  void drop_partition(const std::string &partition) {
    pending.erase(key_of(false, partition));
    pending.erase(key_of(true, partition));
    uncommitted.erase(key_of(false, partition));
    uncommitted.erase(key_of(true, partition));
  }

  // Persistent + live view: disk profile owns state, drop any pending/uncommitted buffer.
  // Persistent + no live view: buffer in both pending & uncommitted until first view or async op commits it.
  // Ephemeral + live view: already applied live (clear uncommitted), keep pending as reopen seed only.
  // Ephemeral + no live view: buffer in both pending & uncommitted until first view or async op commits it.
  void record_set(bool persistent, const std::string &partition, bool has_live_view,
                  const std::vector<MbWinCookie> &cookies) {
    std::string key = key_of(persistent, partition);
    if (has_live_view) {
      uncommitted.erase(key);
      if (persistent) {
        pending.erase(key);
      } else {
        upsert_into(pending, key, cookies);
      }
    } else {
      upsert_into(pending, key, cookies);
      upsert_into(uncommitted, key, cookies);
    }
  }

  // Plans what flush_pending_cookies() should do for newly ready view `v` given currently ready sibling views:
  // - Stale ephemeral view (`!v.persistent && v.gen != cur_gen`): NONE (never touch post-drop bucket).
  // - Persistent: DROP_BUCKET if a sibling is already alive in that persistent partition, else APPLY_ERASE.
  // - Ephemeral: NONE if a sibling of the same (partition, gen) is alive (live InPrivate profile owns state),
  //   else APPLY_KEEP (recreated empty InPrivate profile; keep bucket for future close-all/reopen).
  MbWinCookieFlushAction plan_flush(const MbWinCookieView &v, unsigned cur_gen,
                                    const std::vector<MbWinCookieView> &siblings) const {
    if (!v.ready) return MB_WIN_COOKIE_FLUSH_NONE;
    if (!v.persistent && v.gen != cur_gen) return MB_WIN_COOKIE_FLUSH_NONE;
    std::string key = key_of(v.persistent, v.partition);
    if (pending.find(key) == pending.end()) return MB_WIN_COOKIE_FLUSH_NONE;
    bool sibling_alive = false;
    for (const auto &o : siblings) {
      if (!o.ready) continue;
      if (o.partition == v.partition && o.persistent == v.persistent && (v.persistent || o.gen == v.gen)) {
        sibling_alive = true;
        break;
      }
    }
    if (v.persistent) return sibling_alive ? MB_WIN_COOKIE_FLUSH_DROP_BUCKET : MB_WIN_COOKIE_FLUSH_APPLY_ERASE;
    return sibling_alive ? MB_WIN_COOKIE_FLUSH_NONE : MB_WIN_COOKIE_FLUSH_APPLY_KEEP;
  }

  void finish_flush(bool persistent, const std::string &partition, MbWinCookieFlushAction action) {
    std::string key = key_of(persistent, partition);
    if (action != MB_WIN_COOKIE_FLUSH_NONE) {
      uncommitted.erase(key);
    }
    if (action == MB_WIN_COOKIE_FLUSH_APPLY_ERASE || action == MB_WIN_COOKIE_FLUSH_DROP_BUCKET) {
      pending.erase(key);
    }
  }
};

#endif
