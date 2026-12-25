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
  int same_site = 2;  // 0: unspecified (do not call put_SameSite), 1: none, 2: lax, 3: strict
  // A partitioned cookie's (CHIPS) partition key (UTF-8): the cookie manager has no word for it, DevTools has.
  bool parted = false, part_cross = false;
  std::string part_site{};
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

// (a partitioned cookie's: another than one's of the same three in no partition key, or in another)
inline std::wstring mb_win_cookie_part_slot_key(std::wstring slot_key, bool parted, const std::string &site, bool cross) {
  if (!parted) return slot_key;
  slot_key.push_back(L'\n');
  for (unsigned char c : site) slot_key.push_back((wchar_t)c);
  slot_key += cross ? L"\n1" : L"\n0";
  return slot_key;
}

inline std::wstring mb_win_cookie_key(const MbWinCookie &c) {
  return mb_win_cookie_part_slot_key(mb_win_cookie_slot_key(c.domain, c.path, c.name), c.parted, c.part_site, c.part_cross);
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

// A partition key as DevTools has it.
inline std::string mb_win_cookie_devtools_partition(const std::string &site, bool cross) {
  std::string o = "\"partitionKey\":{\"topLevelSite\":";
  mb_win_json_append_quoted(o, site);
  return o + ",\"hasCrossSiteAncestor\":" + (cross ? "true" : "false") + "}";
}

// What `Network.setCookie` is given for a cookie the cookie manager has no word for (all UTF-8), one whose SameSite is
// left unsaid or one partitioned: every field as the cookie manager would be given it, no "sameSite" for one unsaid, no
// "partitionKey" for one in none. No "url": a domain without a leading dot is then a host-only cookie's, and Secure is
// as said. No "expires": a session's.
inline std::string mb_win_cookie_devtools_params(const std::string &name, const std::string &value,
                                                 const std::string &domain, const std::string &path, bool secure,
                                                 bool http_only, double expires, int same_site = 0, bool parted = false,
                                                 const std::string &part_site = std::string(),
                                                 bool part_cross = false) {
  std::string o = "{\"name\":";
  mb_win_json_append_quoted(o, name);
  o += ",\"value\":";
  mb_win_json_append_quoted(o, value);
  o += ",\"domain\":";
  mb_win_json_append_quoted(o, domain);
  o += ",\"path\":";
  mb_win_json_append_quoted(o, path.empty() ? "/" : path);
  o += std::string(",\"secure\":") + (secure ? "true" : "false") + ",\"httpOnly\":" + (http_only ? "true" : "false");
  if (expires > 0.0) {
    char b[64];
    std::snprintf(b, sizeof b, "%.6f", expires);
    o += std::string(",\"expires\":") + b;
  }
  if (same_site) o += std::string(",\"sameSite\":\"") + (same_site == 1 ? "None" : same_site == 3 ? "Strict" : "Lax") + "\"";
  if (parted) o += "," + mb_win_cookie_devtools_partition(part_site, part_cross);
  o += "}";
  return o;
}

// A cookie as the store has it, told by the cookie manager or by DevTools.
struct MbWinCookieObserved {
  std::string name_utf8, domain_utf8, path_utf8;
  std::wstring slot_key;  // (mb_win_cookie_key's)
  std::wstring value;     // (where it is asked)
  bool secure = false;
  bool http_only = false;
  bool is_session = true;
  double expires = 0.0;
  int same_site = 2;  // 0: unsaid (DevTools' word alone), 1: none, 2: lax, 3: strict
  bool parted = false, part_cross = false;
  std::string part_site{};
};

// The cookies the cookie manager told, each as DevTools tells it: it calls an unsaid SameSite Lax, and says nothing of a
// partition key, so a site's cookie in two of them is there twice alike. By name, domain and path; one DevTools has
// nothing of (gone meanwhile, or come) as the cookie manager told it. `whole`: the store's all, what DevTools alone has
// of it too.
inline std::vector<MbWinCookieObserved> mb_win_cookie_as_told(const std::vector<MbWinCookieObserved> &recs,
                                                              const std::vector<MbWinCookieObserved> &told, bool whole) {
  auto base = [](const MbWinCookieObserved &c) {
    return c.parted ? c.slot_key.substr(0, c.slot_key.rfind(L'\n', c.slot_key.rfind(L'\n') - 1)) : c.slot_key;
  };
  std::map<std::wstring, std::vector<const MbWinCookieObserved *>> by, had;
  for (const auto &c : told) by[base(c)].push_back(&c);
  for (const auto &c : recs) had[c.slot_key].push_back(&c);
  std::vector<MbWinCookieObserved> out;
  std::set<std::wstring> done;
  for (const auto &c : recs) {
    auto it = by.find(c.slot_key);
    if (it == by.end()) {
      out.push_back(c);
      continue;
    }
    if (!done.insert(c.slot_key).second) continue;
    const auto &same = had[c.slot_key];
    for (const auto *t : it->second) {
      // (a query of an address may leave out one that is Secure, of two alike)
      bool in = it->second.size() <= same.size();
      for (const auto *h : same) in = in || h->secure == t->secure;
      if (in) out.push_back(*t);
    }
  }
  for (const auto &c : told)
    if (whole && !had.count(base(c))) out.push_back(c);
  return out;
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
  if (c.same_site != 0 && !ops.set_same_site(c.same_site)) {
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
  int same_site = 2;  // 1: none, 2: lax (or unsaid, the cookie manager's word for both), 3: strict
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
  std::wstring key = mb_win_cookie_key(want);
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
  bool same_site_ok =
      (want.same_site == 0) ? (got.same_site == 0 || got.same_site == 2) : (got.same_site == want.same_site);
  if (got.secure != want.secure || got.http_only != want.http_only || !same_site_ok) {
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

struct MbWinCookieStore {
  // Reopen seed / pre-open legacy buffer for ephemeral close-all/reopen (and mirrored uncommitted items
  // for persistent partitions).
  std::map<std::string, std::vector<MbWinCookie>> pending;
  // Strictly uncommitted legacy sync writes (recorded when no live WebView2 existed, or kept on
  // setter failure) that have not yet been successfully applied to any live CookieManager.
  std::map<std::string, std::vector<MbWinCookie>> uncommitted;

  static std::string key_of(bool persistent, const std::string &partition) {
    return std::string(persistent ? "p:" : "e:") + partition;
  }

  static void upsert_into(std::map<std::string, std::vector<MbWinCookie>> &m, const std::string &key,
                          const std::vector<MbWinCookie> &cookies) {
    if (cookies.empty()) return;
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

  bool has_pending(bool persistent, const std::string &partition) const {
    auto it = pending.find(key_of(persistent, partition));
    return it != pending.end() && !it->second.empty();
  }

  bool has_uncommitted(bool persistent, const std::string &partition) const {
    auto it = uncommitted.find(key_of(persistent, partition));
    return it != uncommitted.end() && !it->second.empty();
  }

  // Cookies deleted (their slot keys): none of them kept to be written later, a reopened browser's seed included.
  void forget(bool persistent, const std::string &partition, const std::set<std::wstring> &keys) {
    for (auto *m : {&pending, &uncommitted}) {
      auto it = m->find(key_of(persistent, partition));
      if (it == m->end()) continue;
      std::vector<MbWinCookie> rem;
      for (const auto &c : it->second)
        if (!keys.count(mb_win_cookie_key(c))) rem.push_back(c);
      if (rem.empty()) m->erase(it);
      else it->second = std::move(rem);
    }
  }

  void drop_partition(const std::string &partition) {
    pending.erase(key_of(false, partition));
    pending.erase(key_of(true, partition));
    uncommitted.erase(key_of(false, partition));
    uncommitted.erase(key_of(true, partition));
  }

  // Records a legacy synchronous browser_set_cookies write:
  // - `has_live_view == true`: the caller already committed these cookies directly to a live
  //   CookieManager. Never blindly wipe unrelated/failed `uncommitted` entries (an empty batch
  //   must be a no-op on `uncommitted`); only drop `uncommitted` entries superseded by keys just
  //   written live, keep persistent `pending` synced with remaining `uncommitted`, and upsert
  //   non-empty ephemeral writes into `pending` as the close-all/reopen seed.
  // - `has_live_view == false`: buffer non-empty writes in both `pending` and `uncommitted`.
  void record_set(bool persistent, const std::string &partition, bool has_live_view,
                  const std::vector<MbWinCookie> &cookies) {
    std::string key = key_of(persistent, partition);
    if (has_live_view) {
      if (!cookies.empty()) {
        auto uit = uncommitted.find(key);
        if (uit != uncommitted.end()) {
          std::set<std::wstring> written_keys;
          for (const auto &c : cookies) written_keys.insert(mb_win_cookie_slot_key(c.domain, c.path, c.name));
          std::vector<MbWinCookie> rem;
          for (const auto &c : uit->second) {
            if (!written_keys.count(mb_win_cookie_slot_key(c.domain, c.path, c.name))) rem.push_back(c);
          }
          if (rem.empty()) uncommitted.erase(uit);
          else uit->second = std::move(rem);
        }
      }
      if (persistent) {
        auto u2 = uncommitted.find(key);
        if (u2 == uncommitted.end() || u2->second.empty()) pending.erase(key);
        else pending[key] = u2->second;
      } else if (!cookies.empty()) {
        upsert_into(pending, key, cookies);
      }
    } else if (!cookies.empty()) {
      upsert_into(pending, key, cookies);
      upsert_into(uncommitted, key, cookies);
    }
  }

  // Single unified commit pipeline shared by visible-view open, legacy sync write, and async ops:
  // - If `!persistent && is_new_ephemeral_profile`: seeds the freshly created empty InPrivate profile
  //   from `pending[key]` overlaid with `uncommitted[key]` (latest uncommitted overrides same slot key),
  //   consumes ONLY succeeded items from `uncommitted[key]`, keeps `pending[key]` as reopen seed, and
  //   records any failed seed items into `uncommitted[key]` so subsequent ops retry them.
  // - Otherwise (persistent, or ephemeral whose InPrivate profile is already alive):
  //   applies ONLY `uncommitted[key]` (never replaying already-committed reopen seeds over live state),
  //   consumes ONLY succeeded items from `uncommitted[key]`, and keeps persistent `pending[key]` synced
  //   with any remaining failed items.
  template <typename ApplyFn>
  bool commit_into(bool persistent, const std::string &partition, bool is_new_ephemeral_profile,
                   ApplyFn &&apply_fn, std::string &err_out,
                   const std::set<std::wstring> *skip_keys = nullptr) {
    std::string key = key_of(persistent, partition);
    std::vector<MbWinCookie> to_apply;
    auto uit = uncommitted.find(key);
    if (!persistent && is_new_ephemeral_profile) {
      auto pit = pending.find(key);
      if (pit != pending.end()) to_apply = pit->second;
      if (uit != uncommitted.end()) {
        for (const auto &c : uit->second) {
          std::wstring ck = mb_win_cookie_slot_key(c.domain, c.path, c.name);
          bool replaced = false;
          for (auto &ex : to_apply) {
            if (mb_win_cookie_slot_key(ex.domain, ex.path, ex.name) == ck) {
              ex = c;
              replaced = true;
              break;
            }
          }
          if (!replaced) to_apply.push_back(c);
        }
      }
    } else if (uit != uncommitted.end()) {
      to_apply = uit->second;
    }

    if (to_apply.empty()) {
      if (uit != uncommitted.end()) uncommitted.erase(uit);
      if (persistent) pending.erase(key);
      err_out.clear();
      return true;
    }

    std::set<std::wstring> succeeded_keys;
    std::vector<MbWinCookie> failed_items;
    std::vector<MbWinCookie> skipped_items;
    std::string first_err;
    for (const auto &c : to_apply) {
      if (skip_keys && skip_keys->count(mb_win_cookie_slot_key(c.domain, c.path, c.name))) {
        skipped_items.push_back(c);
        continue;
      }
      std::string cerr;
      if (apply_fn(c, cerr)) {
        succeeded_keys.insert(mb_win_cookie_slot_key(c.domain, c.path, c.name));
      } else {
        if (first_err.empty()) first_err = cerr.empty() ? "cookie flush failed" : cerr;
        failed_items.push_back(c);
      }
    }

    if (!persistent && is_new_ephemeral_profile) {
      std::vector<MbWinCookie> rem;
      if (uit != uncommitted.end()) {
        for (const auto &c : uit->second) {
          if (!succeeded_keys.count(mb_win_cookie_slot_key(c.domain, c.path, c.name))) {
            rem.push_back(c);
          }
        }
      }
      for (const auto &c : failed_items) {
        std::wstring ck = mb_win_cookie_slot_key(c.domain, c.path, c.name);
        bool exists = false;
        for (auto &ex : rem) {
          if (mb_win_cookie_slot_key(ex.domain, ex.path, ex.name) == ck) {
            ex = c;
            exists = true;
            break;
          }
        }
        if (!exists) rem.push_back(c);
      }
      if (rem.empty()) uncommitted.erase(key);
      else uncommitted[key] = std::move(rem);
    } else {
      std::vector<MbWinCookie> rem = std::move(skipped_items);
      rem.insert(rem.end(), failed_items.begin(), failed_items.end());
      if (rem.empty()) {
        uncommitted.erase(key);
        if (persistent) pending.erase(key);
      } else {
        uncommitted[key] = rem;
        if (persistent) pending[key] = rem;
      }
    }

    if (failed_items.empty()) {
      err_out.clear();
      return true;
    }
    err_out = "legacy queued browser cookie flush failed: " + first_err;
    return false;
  }

  // Commits queued/reopen cookies for a newly ready view `v` given currently ready sibling views
  // (including any live hidden InPrivate anchor for ephemeral partitions):
  // - Stale ephemeral view (`!v.persistent && v.gen != cur_gen`): no-op (never touch post-drop bucket).
  // - Computes `is_new_ephemeral_profile = !v.persistent && !sibling_alive` and delegates directly to
  //   `commit_into()`, so failed items are ALWAYS preserved for retry and uncommitted writes are
  //   ALWAYS committed before initial navigation even when a sibling/anchor is already alive.
  template <typename ApplyFn>
  bool commit_for_view(const MbWinCookieView &v, unsigned cur_gen,
                       const std::vector<MbWinCookieView> &siblings, ApplyFn &&apply_fn, std::string &err_out) {
    if (!v.ready || (!v.persistent && v.gen != cur_gen)) {
      err_out.clear();
      return true;
    }
    bool sibling_alive = false;
    for (const auto &o : siblings) {
      if (!o.ready) continue;
      if (o.partition == v.partition && o.persistent == v.persistent && (v.persistent || o.gen == v.gen)) {
        sibling_alive = true;
        break;
      }
    }
    bool is_new_ephemeral_profile = !v.persistent && !sibling_alive;
    return commit_into(v.persistent, v.partition, is_new_ephemeral_profile, apply_fn, err_out);
  }
};

#endif
