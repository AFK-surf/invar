// Run command parsing and registry repair shared with win_updater_test.
#pragma once
#include <windows.h>
#include <wchar.h>
#include <stdlib.h>
#include <stdio.h>

static int contains_releases_segment_w(const WCHAR *s) {
  if (!s) return 0;
  for (; *s; s++) {
    if ((*s == L'\\' || *s == L'/') && !_wcsnicmp(s + 1, L"releases", 8) &&
        (s[9] == L'\\' || s[9] == L'/')) return 1;
  }
  return 0;
}

static const WCHAR mb_run_space[] = L" \t\r\n";

static int mb_win_auto_launch_parse_cmd_w(const WCHAR *cmd, WCHAR *exe_out, size_t exe_cap, const WCHAR **args_out) {
  if (exe_out && exe_cap) exe_out[0] = 0;
  if (args_out) *args_out = NULL;
  if (!cmd || !exe_out || !exe_cap || !args_out) return 0;
  cmd += wcsspn(cmd, mb_run_space);
  const WCHAR *end, *tail;
  if (*cmd == L'"') {
    end = wcschr(++cmd, L'"');
    if (!end) return 0;
    tail = end + 1;
    if (*tail && !wcschr(mb_run_space, *tail)) return 0;
  } else {
    // A later .exe may be an argument to a different program. Only accept a single unquoted token.
    end = cmd + wcscspn(cmd, mb_run_space);
    tail = end;
    if (*tail && tail[wcsspn(tail, mb_run_space)]) return 0;
    if (wmemchr(cmd, L'"', (size_t)(end - cmd))) return 0;
  }
  size_t len = (size_t)(end - cmd);
  if (!len || len >= exe_cap) return 0;
  wmemcpy(exe_out, cmd, len);
  exe_out[len] = 0;
  *args_out = tail;
  return 1;
}

static int mb_win_is_drive_abs_path_w(const WCHAR *path) {
  return path && ((path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z')) &&
         path[1] == L':' && (path[2] == L'\\' || path[2] == L'/');
}

static int mb_win_path_prefix_eq_w(const WCHAR *a, const WCHAR *b, size_t len) {
  for (size_t i = 0; i < len; i++) {
    if (!*a || !*b) return 0;
    if ((*a == L'/' || *a == L'\\') ? (*b != L'/' && *b != L'\\') : _wcsnicmp(a, b, 1)) return 0;
    a++;
    b++;
  }
  return 1;
}

static int mb_win_path_eq_norm_w(const WCHAR *a, const WCHAR *b) {
  size_t len = wcslen(a);
  return len == wcslen(b) && mb_win_path_prefix_eq_w(a, b, len);
}

static const WCHAR *mb_win_run_basename(const WCHAR *path) {
  const WCHAR *base = path;
  for (; *path; path++) if (*path == L'/' || *path == L'\\') base = path + 1;
  return base;
}

static int mb_win_is_same_exe_identity_w(const WCHAR *old_exe, const WCHAR *resolved) {
  const WCHAR *base = mb_win_run_basename(old_exe);
  return *base && !_wcsicmp(base, mb_win_run_basename(resolved));
}

// Only a direct slot of this launcher can be redirected while its executable still exists.
static int mb_win_is_release_slot_of_resolved_w(const WCHAR *old_exe, const WCHAR *resolved) {
  const WCHAR *res_base = mb_win_run_basename(resolved);
  size_t dir_len = (size_t)(res_base - resolved);
  if (!mb_win_path_prefix_eq_w(old_exe, resolved, dir_len)) return 0;
  const WCHAR *p = old_exe + dir_len;
  if (_wcsnicmp(p, L"releases", 8) || (p[8] != L'\\' && p[8] != L'/')) return 0;
  p += 9;
  size_t build_len = wcscspn(p, L"\\/");
  if (!build_len || !p[build_len] || (build_len == 1 && p[0] == L'.') ||
      (build_len == 2 && p[0] == L'.' && p[1] == L'.')) return 0;
  p += build_len + 1;
  return *p && !wcspbrk(p, L"\\/") && !_wcsicmp(p, res_base);
}

static int mb_win_run_exe_ok(const WCHAR *exe, const WCHAR *resolved) {
  return mb_win_is_drive_abs_path_w(resolved) && !contains_releases_segment_w(resolved) &&
         mb_win_is_drive_abs_path_w(exe) && !mb_win_path_eq_norm_w(exe, resolved) &&
         mb_win_is_same_exe_identity_w(exe, resolved);
}

static int mb_win_run_candidate(const WCHAR *val, const WCHAR *resolved, WCHAR *exe, size_t cap, const WCHAR **args) {
  return mb_win_auto_launch_parse_cmd_w(val, exe, cap, args) && mb_win_run_exe_ok(exe, resolved);
}

static inline int mb_win_auto_launch_should_heal_w(const WCHAR *val, const WCHAR *resolved, int old_missing) {
  WCHAR exe[2048];
  const WCHAR *args;
  return mb_win_run_candidate(val, resolved, exe, _countof(exe), &args) &&
         (mb_win_is_release_slot_of_resolved_w(exe, resolved) || old_missing);
}

static int mb_win_auto_launch_build_cmd_w(const WCHAR *resolved, const WCHAR *args, WCHAR *out, size_t cap) {
  if (!out || !cap || !resolved || !*resolved) return 0;
  if (!args || !args[wcsspn(args, mb_run_space)]) args = L"";
  int n = _snwprintf(out, cap, L"\"%ls\"%ls", resolved, args);
  if (n > 0 && (size_t)n < cap) return 1;
  out[0] = 0;
  return 0;
}

// Only repair this Run value. Explicit enable also resets StartupApproved, which must survive repair.
static int mb_win_auto_launch_heal_key(HKEY run_key, const WCHAR *name, const WCHAR *resolved) {
  if (!run_key || !name || !*name || !mb_win_is_drive_abs_path_w(resolved) || contains_releases_segment_w(resolved))
    return 0;
  WCHAR raw[2048], raw_exe[2048], exe[2048], cmd[2048];
  DWORD sz = sizeof raw, type = 0;
  // Read REG_EXPAND_SZ unexpanded: only the program is expanded, so %VAR% in its arguments survives repair.
  if (RegGetValueW(run_key, NULL, name, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND, &type, raw, &sz) !=
      ERROR_SUCCESS) return 0;
  const WCHAR *args;
  if (!mb_win_auto_launch_parse_cmd_w(raw, raw_exe, _countof(raw_exe), &args)) return 0;
  if (type == REG_EXPAND_SZ) {
    // An unquoted program that expands to several words was a whole command: leave it to its owner.
    int quoted = raw[wcsspn(raw, mb_run_space)] == L'"';
    DWORD n = ExpandEnvironmentStringsW(raw_exe, exe, _countof(exe));
    if (!n || n > _countof(exe) || wcschr(exe, L'"') || (!quoted && wcspbrk(exe, mb_run_space))) return 0;
  } else {
    wcscpy_s(exe, _countof(exe), raw_exe);
  }
  if (!mb_win_run_exe_ok(exe, resolved)) return 0;
  // Keep REG_EXPAND_SZ only where an argument refers to a variable; the new program path is already expanded.
  DWORD out_type = type == REG_EXPAND_SZ && wcschr(args, L'%') ? REG_EXPAND_SZ : REG_SZ;
  if (out_type == REG_EXPAND_SZ && wcschr(resolved, L'%')) return 0;
  if (!mb_win_is_release_slot_of_resolved_w(exe, resolved)) {
    WCHAR root[4] = {exe[0], L':', L'\\', 0};
    if (GetDriveTypeW(root) != DRIVE_FIXED || GetFileAttributesW(exe) != INVALID_FILE_ATTRIBUTES) return 0;
    DWORD err = GetLastError();
    if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) return 0;
  }
  if (!mb_win_auto_launch_build_cmd_w(resolved, args, cmd, _countof(cmd))) return 0;
  LSTATUS st = RegSetValueExW(run_key, name, 0, out_type, (const BYTE *)cmd, (DWORD)((wcslen(cmd) + 1) * sizeof(WCHAR)));
  if (st != ERROR_SUCCESS) fprintf(stderr, "invar: auto_launch repair failed (err=%ld)\n", (long)st);
  return st == ERROR_SUCCESS;
}
