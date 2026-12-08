// Pure C++ cookie buffering and flush-policy state machine for Windows WebView2 partitions
// (shared by win_views.cpp and host unit tests with zero Win32/COM dependencies).
#ifndef INVAR_WIN_COOKIE_BUF_H
#define INVAR_WIN_COOKIE_BUF_H

#include <map>
#include <string>
#include <vector>

struct MbWinCookie {
  std::wstring name, value, domain, path;
  bool secure = false, http_only = false;
  double expires = 0.0;
  int same_site = 2;  // 1: none, 2: lax, 3: strict
};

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
  std::map<std::string, std::vector<MbWinCookie>> pending;

  static std::string key_of(bool persistent, const std::string &partition) {
    return std::string(persistent ? "p:" : "e:") + partition;
  }

  void upsert(const std::string &key, const std::vector<MbWinCookie> &cookies) {
    auto &bucket = pending[key];
    for (const auto &c : cookies) {
      bool replaced = false;
      for (auto &ex : bucket) {
        if (ex.name == c.name && ex.domain == c.domain && ex.path == c.path) {
          ex = c;
          replaced = true;
          break;
        }
      }
      if (!replaced) bucket.push_back(c);
    }
  }

  void drop_partition(const std::string &partition) {
    pending.erase(key_of(false, partition));
    pending.erase(key_of(true, partition));
  }

  // Persistent + live view: disk profile now owns state, drop any pending buffer.
  // Persistent + no live view: buffer in "p:" until the first view of that partition opens.
  // Ephemeral (live or pre-open): upsert into "e:" so closing all views of an InPrivate profile
  // and reopening later still seeds the recreated InPrivate profile until drop_partition().
  void record_set(bool persistent, const std::string &partition, bool has_live_view,
                  const std::vector<MbWinCookie> &cookies) {
    std::string key = key_of(persistent, partition);
    if (persistent && has_live_view) {
      pending.erase(key);
    } else {
      upsert(key, cookies);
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
    if (action == MB_WIN_COOKIE_FLUSH_APPLY_ERASE || action == MB_WIN_COOKIE_FLUSH_DROP_BUCKET) {
      pending.erase(key_of(persistent, partition));
    }
  }
};

#endif
