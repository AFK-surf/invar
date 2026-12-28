// The folder a Windows program keeps the app's data in (win_life.h's data_root: its logs, its shaders, its updates and
// updater state, its notification icon, its browsers' partitions kept on the device), worked out here without the
// system so it is the same everywhere it is tested (hotkey_and_single_instance_test.c, on every host's CI):
// - INVAR_DATA_DIR where the program says one (its environment or its own INVAR_ENV, %NAMES% in it already read of the
//   environment): that folder itself, nothing added to it; it must be absolute (a drive's, X:\..., or a share's,
//   \\server\share\...) and at most MB_DATA_ROOT_MOST characters, for the folders made in it (the updates folder is kept
//   in MAX_PATH, and WebView2 makes deep ones in a partition's);
// - unless INVAR_DATA_DIR_ONLY disables it, <local app data>\<the app's id>, or <local app data>\invar-<this program's tag>
//   for a program that is no app (its browsers' partitions alone are kept then); and the WebView2 data of its own pages
//   in the temporary folder (mb_webview2_dir), which the system may empty: only INVAR_DATA_DIR keeps it in the app's.
// Windows alone: an installer there often puts the program itself in %LOCALAPPDATA%\<its id>, the folder the host's
// data would be in, and uninstalling it deletes that folder with everything the host kept in it. A Mac's
// ~/Library/Application Support and Linux's XDG folders are not where programs are installed.
#ifndef MB_DATA_ROOT_H
#define MB_DATA_ROOT_H

#include <stddef.h>
#include <stdint.h>
#include <wchar.h>
#include <wctype.h>

#include "single_instance_env.h"  // mb_si_ieq

#define MB_DATA_ROOT_MOST 160

static inline int mb_data_dir_only_flag(const char *s) {
  return mb_si_ieq(s, "1") || mb_si_ieq(s, "true") || mb_si_ieq(s, "yes") || mb_si_ieq(s, "on");
}

// "said" is empty until the explicit path passes validation and directory creation.
static inline int mb_data_root_use_default(const wchar_t *said, int only) {
  return !only && (!said || !*said);
}

// What became of INVAR_DATA_DIR: used, or why not (each said on the log in a sentence of its own: win_life.h
// data_said_note).
enum {
  MB_DATA_ROOT_USED = 0,
  MB_DATA_ROOT_NOT_SAID = 1,
  MB_DATA_ROOT_NOT_EXPANDED = 2,  // its %NAMES% could not all be read
  MB_DATA_ROOT_NOT_ABSOLUTE = 3,
  MB_DATA_ROOT_TOO_LONG = 4,
  MB_DATA_ROOT_NOT_MADE = 5,   // the folder could not be made (data_root, on the system)
  MB_DATA_ROOT_NOT_PLAIN = 6,  // a . or .. in it, a separator twice, or a \\.\ or \\?\ device path
};

static inline int mb_data_root_sep(wchar_t c) { return c == L'\\' || c == L'/'; }

static inline wchar_t mb_data_root_ascii_lower(wchar_t c) {
  return (c >= L'A' && c <= L'Z') ? (wchar_t)(c + (L'a' - L'A')) : c;
}

static inline int mb_data_root_ascii_prefix(const wchar_t *p, const wchar_t *lit, size_t n) {
  for (size_t i = 0; i < n; i++)
    if (!p[i] || mb_data_root_ascii_lower(p[i]) != lit[i]) return 0;
  return 1;
}

// Whether `p` is an absolute path with a folder in it: X:\name..., \\server\share..., or an extended-length / device
// namespace path (\\?\ or \\.\) with X:\name..., UNC\server\share..., or Volume{...}\name... (forward slashes
// accepted as separators; ASCII case-insensitive for UNC and Volume).
static inline int mb_data_root_absolute(const wchar_t *p) {
  if (!p) return 0;
  int extended = 0;
  if (mb_data_root_sep(p[0]) && mb_data_root_sep(p[1]) && (p[2] == L'?' || p[2] == L'.') && mb_data_root_sep(p[3])) {
    extended = 1;
    p += 4;
  }
  if (((p[0] >= L'A' && p[0] <= L'Z') || (p[0] >= L'a' && p[0] <= L'z')) && p[1] == L':' && mb_data_root_sep(p[2])) {
    for (const wchar_t *q = p + 3; *q; q++)
      if (!mb_data_root_sep(*q)) return 1;
    return 0;  // a drive's root alone is no folder of the app's
  }
  const wchar_t *q = NULL;
  if (extended) {
    if (mb_data_root_ascii_prefix(p, L"unc", 3) && mb_data_root_sep(p[3])) {
      q = p + 4;
    } else if (mb_data_root_ascii_prefix(p, L"volume{", 7)) {
      const wchar_t *v = p + 7;
      size_t id = 0;
      while (*v && *v != L'}' && !mb_data_root_sep(*v)) v++, id++;
      if (!id || *v != L'}' || !mb_data_root_sep(v[1])) return 0;
      for (const wchar_t *r = v + 2; *r; r++)
        if (!mb_data_root_sep(*r)) return 1;
      return 0;  // a volume root alone is no folder of the app's
    }
  } else if (mb_data_root_sep(p[0]) && mb_data_root_sep(p[1])) {
    q = p + 2;
  }
  if (q) {
    // \\server\share: a server's name, then a share's
    size_t server = 0, share = 0;
    while (*q && !mb_data_root_sep(*q)) q++, server++;
    if (!server || !*q) return 0;
    q++;
    while (*q && !mb_data_root_sep(*q)) q++, share++;
    return share > 0;
  }
  return 0;
}

// With no temp path the generated name is relative. An empty name lets WebView2 choose a folder beside the program.
static inline int mb_webview2_dir_allowed(int only, const wchar_t *said, const wchar_t *temp, const wchar_t *dir) {
  return !only || (dir && *dir && mb_data_root_absolute(dir) && ((said && *said) || (temp && *temp)));
}

// Whether the first `n` characters of the absolute path `p` are plain: each of its folders named (no empty one between
// two separators, none of them . or .., none ending in a dot or a space, which the system drops, none with a colon),
// and a share's server no device's (\\.\, \\?\). A folder said otherwise is one the system reads as another (C:\x\..
// is C:\) or gives back in another form than it was given (WebView2 says its data folder as the system made it plain:
// win_views.cpp's kept partitions then match none).
static inline int mb_data_root_plain(const wchar_t *p, size_t n) {
  size_t i = 3;
  if (mb_data_root_sep(p[0])) {
    if (n > 2 && (p[2] == L'.' || p[2] == L'?') && (n == 3 || mb_data_root_sep(p[3]))) return 0;
    i = 2;
  }
  while (i <= n) {
    size_t j = i;
    while (j < n && !mb_data_root_sep(p[j])) j++;
    size_t len = j - i;
    if (len == 0) return 0;
    if (p[i] == L'.' && (len == 1 || (len == 2 && p[i + 1] == L'.'))) return 0;
    if (p[j - 1] == L'.' || p[j - 1] == L' ') return 0;
    for (size_t k = i; k < j; k++)
      if (p[k] == L':') return 0;
    i = j + 1;
  }
  return 1;
}

// INVAR_DATA_DIR's value `said` (its %NAMES% read already: `expanded` 0 where they could not all be) as the folder, in
// `out` (`cap` characters): its trailing separators taken off, each separator a backslash (the shell's folder making,
// SHCreateDirectoryExW, takes no other). MB_DATA_ROOT_USED, or why it cannot be.
static inline int mb_data_root_said(const wchar_t *said, int expanded, wchar_t *out, size_t cap) {
  if (out && cap) out[0] = 0;
  if (!said || !*said) return MB_DATA_ROOT_NOT_SAID;
  if (!expanded) return MB_DATA_ROOT_NOT_EXPANDED;
  for (const wchar_t *q = said; *q; q++)
    if (*q == L'%') return MB_DATA_ROOT_NOT_EXPANDED;  // a %NAME% the environment has none of, left as it was
  if (!mb_data_root_absolute(said)) return MB_DATA_ROOT_NOT_ABSOLUTE;
  size_t n = wcslen(said);
  while (n > 3 && mb_data_root_sep(said[n - 1])) n--;
  if (!mb_data_root_plain(said, n)) return MB_DATA_ROOT_NOT_PLAIN;
  if (n > MB_DATA_ROOT_MOST || !out || n + 1 > cap) return MB_DATA_ROOT_TOO_LONG;
  for (size_t i = 0; i < n; i++) out[i] = mb_data_root_sep(said[i]) ? L'\\' : said[i];
  out[n] = 0;
  return MB_DATA_ROOT_USED;
}

// The folder as it was before it could be said, in `out`: <local>\<id>, or <local>\invar-<tag> for no id. 0 (out "")
// where there is none: no local app data, no id and no tag, or more than `cap` characters. (The id as it is, as each
// folder in it was made before; a browser's partitions are kept only where it is a single folder's name: win_views.cpp.)
static inline int mb_data_root_default(const wchar_t *local, const wchar_t *id, const wchar_t *tag, wchar_t *out,
                                       size_t cap) {
  if (!out || !cap) return 0;
  out[0] = 0;
  if (!local || !*local) return 0;
  const wchar_t *pre = L"";
  const wchar_t *name = id;
  if (!name || !*name) {
    if (!tag || !*tag) return 0;
    pre = L"invar-";
    name = tag;
  }
  size_t ln = wcslen(local), pn = wcslen(pre), nn = wcslen(name);
  if (ln + 1 + pn + nn + 1 > cap) return 0;
  size_t o = 0;
  for (size_t i = 0; i < ln; i++) out[o++] = local[i];
  out[o++] = L'\\';
  for (size_t i = 0; i < pn; i++) out[o++] = pre[i];
  for (size_t i = 0; i < nn; i++) out[o++] = name[i];
  out[o] = 0;
  return 1;
}

// The WebView2 user data folder of the app's own pages, its sites and its browsers kept for a run alone (win_views.cpp
// make_env), in `out`: <said>\webview2 where INVAR_DATA_DIR says the app's data folder (`said`, "" none); else, as before
// it could be said, mbui-webview2-<tag> (mbui-webview2 with no tag) in the temporary folder `temp` (GetTempPathW's, its
// separator at its end). The tag kept apart the folders of the programs of one person in the one temporary folder they
// share; a folder INVAR_DATA_DIR says is the app's alone. 0 (out "") where it does not fit in `cap` characters.
static inline int mb_webview2_dir(const wchar_t *said, const wchar_t *temp, const wchar_t *tag, wchar_t *out,
                                  size_t cap) {
  if (!out || !cap) return 0;
  out[0] = 0;
  const wchar_t *base = said && *said ? said : (temp ? temp : L"");
  const wchar_t *sep = said && *said ? L"\\" : L"";
  const wchar_t *name = said && *said ? L"webview2" : L"mbui-webview2";
  const wchar_t *dash = !(said && *said) && tag && *tag ? L"-" : L"";
  const wchar_t *tail = !(said && *said) && tag ? tag : L"";
  size_t bn = wcslen(base), sn = wcslen(sep), nn = wcslen(name), dn = wcslen(dash), tn = wcslen(tail);
  if (bn + sn + nn + dn + tn + 1 > cap) return 0;
  size_t o = 0;
  for (size_t i = 0; i < bn; i++) out[o++] = base[i];
  for (size_t i = 0; i < sn; i++) out[o++] = sep[i];
  for (size_t i = 0; i < nn; i++) out[o++] = name[i];
  for (size_t i = 0; i < dn; i++) out[o++] = dash[i];
  for (size_t i = 0; i < tn; i++) out[o++] = tail[i];
  out[o] = 0;
  return 1;
}

// Where the path component of `dir` that ends at `end` begins, and in `is` whether it is `name` (lower case; letters'
// case alike).
static inline size_t mb_data_root_leaf(const wchar_t *dir, size_t end, const wchar_t *name, int *is) {
  size_t b = end, k = 0;
  while (b > 0 && !mb_data_root_sep(dir[b - 1])) b--;
  while (b + k < end && name[k] && (wchar_t)towlower((wint_t)dir[b + k]) == name[k]) k++;
  *is = b + k == end && !name[k];
  return b;
}

// The folder a program at `dir` (its own folder, no separator at its end) was installed in, in `out`: the updater's
// fixed layout (<install root>\current, beside it \lkg and \staged) gives its install root, `fixed` (NULL: not asked)
// then 1; so does a slot of an install from before that layout (<install root>\releases\<build>); any other folder is
// its own. 0 (out "") where it does not fit in `cap` characters, or the folder it comes to is no absolute one with a
// folder in it (C:\current, or a slot right in a drive's root or a share's, would give C:, in which any folder of that
// drive lies).
static inline int mb_install_root_of(const wchar_t *dir, wchar_t *out, size_t cap, int *fixed) {
  if (fixed) *fixed = 0;
  if (!out || !cap) return 0;
  out[0] = 0;
  if (!dir) return 0;
  size_t end = wcslen(dir);
  int current = 0, releases = 0;
  size_t b = mb_data_root_leaf(dir, end, L"current", &current);
  if (current && b > 0) {
    end = b - 1;
  } else if (b > 0 && b < end) {
    size_t r = mb_data_root_leaf(dir, b - 1, L"releases", &releases);
    if (releases && r > 0) end = r - 1;
  }
  if (end + 1 > cap) return 0;
  for (size_t i = 0; i < end; i++) out[i] = dir[i];
  out[end] = 0;
  if (!mb_data_root_absolute(out)) {
    out[0] = 0;
    return 0;
  }
  if (fixed) *fixed = current;
  return 1;
}

// Whether the folder `root` is `dir` or lies in it (letters' case and either separator alike): a root in the
// program's own folder goes as the program is uninstalled.
static inline int mb_data_root_inside(const wchar_t *root, const wchar_t *dir) {
  if (!root || !dir || !*dir) return 0;
  size_t n = wcslen(dir);
  while (n > 0 && mb_data_root_sep(dir[n - 1])) n--;
  if (!n) return 0;
  for (size_t i = 0; i < n; i++) {
    wchar_t a = root[i], b = dir[i];
    if (!a) return 0;
    if (mb_data_root_sep(a) && mb_data_root_sep(b)) continue;
    if (towlower(a) != towlower(b)) return 0;
  }
  return root[n] == 0 || mb_data_root_sep(root[n]);
}

// This program's tag from its path (`n` characters): FNV-1a of it, letters made lower case, as 8 hex digits in `out`
// (its WebView2 folder, its browsers' profile and a program that is no app's data folder kept apart from another
// app's of the same person).
static inline void mb_program_tag(const wchar_t *path, size_t n, wchar_t out[9]) {
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < n; i++) {
    h ^= (uint32_t)towlower(path[i]);
    h *= 16777619u;
  }
  static const wchar_t hex[] = L"0123456789abcdef";
  for (int i = 0; i < 8; i++) out[i] = hex[(h >> (28 - 4 * i)) & 15];
  out[8] = 0;
}

#endif
