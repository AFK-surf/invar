// Native unit test for Windows pre-startup log buffering (`packages/host/native/win_logs.h`).
// Compiled & run on Windows CI (`win-shaders.yml`, merged into `small_tests_a`).
// Each scenario runs in a fresh child process of the same executable so static `LOGS_PRE`
// initialization, `logs_writer` thread startup, and `logs_disable()` are exercised cleanly.

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "win_logs.h"

static int g_failed = 0;

#define CHECK(cond, msg)                                                           \
  do {                                                                             \
    if (!(cond)) {                                                                 \
      fprintf(stderr, "FAIL win_logs_test (%s:%d): %s\n", __FILE__, __LINE__, msg); \
      g_failed = 1;                                                                \
    }                                                                              \
  } while (0)

static char *read_stream_logs(const WCHAR *dir, const char *prefix, int *file_count_out) {
  WCHAR pat[MAX_PATH * 2];
  _snwprintf(pat, MAX_PATH * 2, L"%ls\\%hs-*.log", dir, prefix);
  pat[MAX_PATH * 2 - 1] = 0;

  size_t cap = 4096;
  size_t len = 0;
  char *buf = (char *)malloc(cap);
  if (!buf) return NULL;
  buf[0] = '\0';

  int count = 0;
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(pat, &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      WCHAR full[MAX_PATH * 2];
      _snwprintf(full, MAX_PATH * 2, L"%ls\\%ls", dir, fd.cFileName);
      full[MAX_PATH * 2 - 1] = 0;
      HANDLE f = CreateFileW(full, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
      if (f == INVALID_HANDLE_VALUE) continue;
      count++;
      LARGE_INTEGER sz;
      if (GetFileSizeEx(f, &sz) && sz.QuadPart > 0) {
        size_t need = (size_t)sz.QuadPart;
        if (len + need + 1 > cap) {
          size_t next_cap = cap;
          while (next_cap < len + need + 1) next_cap *= 2;
          char *grown = (char *)realloc(buf, next_cap);
          if (!grown) {
            CloseHandle(f);
            FindClose(h);
            free(buf);
            return NULL;
          }
          buf = grown;
          cap = next_cap;
        }
        DWORD got = 0;
        if (ReadFile(f, buf + len, (DWORD)need, &got, NULL)) {
          len += got;
          buf[len] = '\0';
        }
      }
      CloseHandle(f);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  if (file_count_out) *file_count_out = count;
  return buf;
}

static int parse_line_timestamp(const char *buf, const char *needle, uint64_t *ts_out, const char **pos_out) {
  const char *hit = strstr(buf, needle);
  if (!hit) return 0;
  const char *line_start = hit;
  while (line_start > buf && line_start[-1] != '\n') line_start--;
  int yr = 0, mo = 0, dy = 0, hr = 0, mn = 0, sc = 0, ms = 0;
  if (sscanf(line_start, "%d-%d-%d %d:%d:%d.%d ", &yr, &mo, &dy, &hr, &mn, &sc, &ms) != 7) return 0;
  SYSTEMTIME st;
  memset(&st, 0, sizeof st);
  st.wYear = (WORD)yr;
  st.wMonth = (WORD)mo;
  st.wDay = (WORD)dy;
  st.wHour = (WORD)hr;
  st.wMinute = (WORD)mn;
  st.wSecond = (WORD)sc;
  st.wMilliseconds = (WORD)ms;
  FILETIME ft;
  if (!SystemTimeToFileTime(&st, &ft)) return 0;
  if (ts_out) *ts_out = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
  if (pos_out) *pos_out = hit;
  return 1;
}

static void delete_tree(const WCHAR *dir) {
  WCHAR pat[MAX_PATH * 2];
  _snwprintf(pat, MAX_PATH * 2, L"%ls\\*", dir);
  pat[MAX_PATH * 2 - 1] = 0;
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(pat, &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
      WCHAR child[MAX_PATH * 2];
      _snwprintf(child, MAX_PATH * 2, L"%ls\\%ls", dir, fd.cFileName);
      child[MAX_PATH * 2 - 1] = 0;
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        delete_tree(child);
      } else {
        DeleteFileW(child);
      }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  RemoveDirectoryW(dir);
}

// Case 1: Pre-begin LOGS_LOG lines preserve order, original timestamps, and redaction, ahead of "logs: begun".
static int case_pre_begin_order_and_redact(const WCHAR *dir) {
  const char *m1 = "pre-1 user=alice@example.com token=secret123";
  const WCHAR *m2 = L"pre-2 https://example.com/private?key=abc";
  const char *m3 = "pre-3 bearer topsecretvalue999";
  const char *m4 = "post-1 after begin";

  logs_line(LOGS_LOG, m1, strlen(m1));
  Sleep(35);
  logs_line_wide(LOGS_LOG, m2, (int)wcslen(m2));
  Sleep(35);
  logs_line(LOGS_LOG, m3, strlen(m3));
  Sleep(35);

  logs_begin(dir, NULL, NULL);
  logs_line(LOGS_LOG, m4, strlen(m4));
  CHECK(logs_settled(5000) == 1, "logs_settled timed out in case 1");

  int files = 0;
  char *buf = read_stream_logs(dir, "log", &files);
  CHECK(buf != NULL && files >= 1, "expected log-*.log file");
  if (buf) {
    uint64_t ts1 = 0, ts2 = 0, ts3 = 0, tsb = 0, ts4 = 0;
    const char *p1 = NULL, *p2 = NULL, *p3 = NULL, *pb = NULL, *p4 = NULL;
    CHECK(parse_line_timestamp(buf, "pre-1 ", &ts1, &p1), "missing pre-1 line");
    CHECK(parse_line_timestamp(buf, "pre-2 ", &ts2, &p2), "missing pre-2 line");
    CHECK(parse_line_timestamp(buf, "pre-3 ", &ts3, &p3), "missing pre-3 line");
    CHECK(parse_line_timestamp(buf, "logs: begun, pid=", &tsb, &pb), "missing logs: begun line");
    CHECK(parse_line_timestamp(buf, "post-1 after begin", &ts4, &p4), "missing post-1 line");
    if (p1 && p2 && p3 && pb && p4) {
      CHECK(p1 < p2 && p2 < p3 && p3 < pb && pb < p4, "lines not in FIFO pre-begin -> begun -> post-begin order");
      CHECK(ts1 < ts2 && ts2 < ts3, "pre-begin timestamps did not preserve distinct original times");
      CHECK(ts3 <= tsb && tsb <= ts4, "begun/post timestamps out of order");
    }
    CHECK(strstr(buf, "alice@example.com") == NULL, "email was not redacted");
    CHECK(strstr(buf, "<email>") != NULL, "missing <email> redaction marker");
    CHECK(strstr(buf, "secret123") == NULL, "token value was not redacted");
    CHECK(strstr(buf, "token=<cut>") != NULL, "missing token=<cut> redaction marker");
    CHECK(strstr(buf, "private?key=abc") == NULL, "URL path/query was not redacted");
    CHECK(strstr(buf, "https://example.com/<cut>") != NULL, "missing redacted URL");
    CHECK(strstr(buf, "topsecretvalue999") == NULL, "bearer secret was not redacted");
    CHECK(strstr(buf, "bearer <cut>") != NULL, "missing bearer <cut> redaction marker");
    free(buf);
  }
  return g_failed ? 1 : 0;
}

// Case 2: LOGS_PERF lines in LOGS_PRE are ignored and produce no perf-*.log file.
static int case_pre_begin_perf_ignored(const WCHAR *dir) {
  logs_line(LOGS_PERF, "perf: pre-begin drop", 20);
  logs_line_wide(LOGS_PERF, L"perf: wide pre-begin drop", 25);

  logs_begin(dir, NULL, NULL);
  CHECK(logs_settled(5000) == 1, "logs_settled timed out in case 2");

  int perf_files = 0, log_files = 0;
  char *perf_buf = read_stream_logs(dir, "perf", &perf_files);
  char *log_buf = read_stream_logs(dir, "log", &log_files);
  CHECK(perf_files == 0, "perf-*.log must not be created for pre-begin LOGS_PERF");
  CHECK(log_files >= 1 && log_buf != NULL, "expected log-*.log in case 2");
  if (log_buf) {
    CHECK(strstr(log_buf, "logs: begun, pid=") != NULL, "missing logs: begun in case 2");
    CHECK(strstr(log_buf, "pre-begin drop") == NULL, "LOGS_PERF leaked into log-*.log");
  }
  free(perf_buf);
  free(log_buf);
  return g_failed ? 1 : 0;
}

// Case 3: Filling LOGS_QUEUE_BYTES in LOGS_PRE preserves queued lines and emits exact pre-begin drop count.
static int case_pre_begin_overflow(const WCHAR *dir) {
  const size_t line_len = 2000u;
  const size_t rec_len = 11u + line_len;
  const unsigned fit = (unsigned)(LOGS_QUEUE_BYTES / rec_len);
  const unsigned want_dropped = 25u;
  char msg[2001];
  memset(msg, 'x', line_len);
  msg[line_len] = '\0';

  for (unsigned i = 0; i < fit + want_dropped; i++) {
    char hdr[16];
    int hn = snprintf(hdr, sizeof hdr, "ovf-%05u ", i);
    if (hn > 0) memcpy(msg, hdr, (size_t)hn);
    logs_line(LOGS_LOG, msg, line_len);
  }
  CHECK(logs_q.dropped == (uint64_t)want_dropped, "pre-begin dropped count mismatch before logs_begin");

  logs_begin(dir, NULL, NULL);
  CHECK(logs_settled(5000) == 1, "logs_settled timed out in case 3");

  int files = 0;
  char *buf = read_stream_logs(dir, "log", &files);
  CHECK(buf != NULL && files >= 1, "expected log-*.log in case 3");
  if (buf) {
    char last_kept[24], first_lost[24];
    snprintf(last_kept, sizeof last_kept, "ovf-%05u ", fit - 1u);
    snprintf(first_lost, sizeof first_lost, "ovf-%05u ", fit);
    const char *p_first = strstr(buf, "ovf-00000 ");
    const char *p_last = strstr(buf, last_kept);
    const char *p_dropped_msg = strstr(buf, "logs: 25 lines lost before logs began");
    const char *p_begun = strstr(buf, "logs: begun, pid=");
    CHECK(p_first != NULL, "missing first buffered line ovf-00000");
    CHECK(p_last != NULL, "missing last buffered line");
    CHECK(strstr(buf, first_lost) == NULL, "dropped line unexpectedly appeared in log");
    CHECK(p_dropped_msg != NULL, "missing pre-begin lost-lines message");
    CHECK(p_begun != NULL, "missing logs: begun after overflow");
    if (p_first && p_last && p_dropped_msg && p_begun) {
      CHECK(p_first < p_last && p_last < p_dropped_msg && p_dropped_msg < p_begun,
            "overflow ordering mismatch (first < last < lost_msg < begun)");
    }
    CHECK(strstr(buf, "the disk was behind") == NULL, "unexpected disk-behind message on pre-begin overflow");
    free(buf);
  }
  return g_failed ? 1 : 0;
}

// Case 4: logs_disable() clears buffered lines and drops all subsequent writes.
static int case_disable_clears_and_drops(const WCHAR *dir) {
  logs_line(LOGS_LOG, "buffered-before-disable", 23);
  CHECK(logs_q.used > 0, "expected buffered bytes before logs_disable");

  logs_disable();
  CHECK(InterlockedCompareExchange(&logs_state, LOGS_OFF, LOGS_OFF) == LOGS_OFF, "expected LOGS_OFF");
  CHECK(logs_q.used == 0 && logs_q.head == 0 && logs_q.dropped == 0, "logs_disable did not clear queue");

  logs_line(LOGS_LOG, "dropped-after-disable", 21);
  logs_line_wide(LOGS_LOG, L"wide-dropped-after-disable", 26);
  CHECK(logs_q.used == 0 && logs_q.dropped == 0, "lines still enqueued after logs_disable");
  CHECK(logs_perf_state() == -1, "logs_perf_state != -1 after logs_disable");
  CHECK(logs_open() == 0, "logs_open != 0 after logs_disable");
  logs_set_perf(1);
  CHECK(logs_perf_state() == -1 && logs_perf_on == 0 && logs_marker_to == 0, "logs_set_perf had side effect in LOGS_OFF");
  CHECK(logs_settled(300) == 1, "logs_settled should return 1 immediately in LOGS_OFF");

  logs_begin(dir, NULL, NULL);
  CHECK(InterlockedCompareExchange(&logs_state, LOGS_OFF, LOGS_OFF) == LOGS_OFF, "logs_begin overrode LOGS_OFF");
  int files = 0;
  char *buf = read_stream_logs(dir, "log", &files);
  CHECK(files == 0, "logs_begin created files after logs_disable");
  free(buf);
  return g_failed ? 1 : 0;
}

// Case 5: Query/control semantics while in LOGS_PRE.
static int case_pre_begin_queries(void) {
  logs_line(LOGS_LOG, "pre-query-line", 14);
  CHECK(logs_q.used > 0, "expected pre-buffered line in LOGS_PRE");
  CHECK(logs_perf_state() == -1, "logs_perf_state != -1 in LOGS_PRE");
  CHECK(logs_open() == 0, "logs_open != 0 in LOGS_PRE");
  logs_set_perf(1);
  CHECK(logs_perf_state() == -1 && logs_perf_on == 0 && logs_marker_to == 0 && logs_perf_opening == 0,
        "logs_set_perf(1) had side effect in LOGS_PRE");
  ULONGLONG t0 = GetTickCount64();
  int settled = logs_settled(300);
  ULONGLONG dt = GetTickCount64() - t0;
  CHECK(settled == 1 && dt < 100, "logs_settled blocked in LOGS_PRE");
  return g_failed ? 1 : 0;
}

// Case 6: Concurrent logs_line(LOGS_LOG, ...) across threads during LOGS_PRE -> LOGS_ON transition.
enum { CONC_THREADS = 4, CONC_PER_THREAD = 200 };
static volatile LONG g_conc_ready = 0;

static DWORD WINAPI conc_worker(LPVOID arg) {
  unsigned tid = (unsigned)(uintptr_t)arg;
  for (unsigned seq = 0; seq < CONC_PER_THREAD; seq++) {
    char msg[64];
    int n = snprintf(msg, sizeof msg, "thr-%u-seq-%03u", tid, seq);
    if (n > 0) logs_line(LOGS_LOG, msg, (size_t)n);
    if (seq == 20) InterlockedIncrement(&g_conc_ready);
  }
  return 0;
}

static int case_concurrent_pre_to_on(const WCHAR *dir) {
  HANDLE th[CONC_THREADS];
  for (unsigned i = 0; i < CONC_THREADS; i++) {
    th[i] = CreateThread(NULL, 0, conc_worker, (LPVOID)(uintptr_t)i, 0, NULL);
    CHECK(th[i] != NULL, "CreateThread failed in case 6");
  }
  ULONGLONG wait_until = GetTickCount64() + 2000;
  while (InterlockedCompareExchange(&g_conc_ready, 0, 0) == 0 && GetTickCount64() < wait_until) {
    Sleep(1);
  }
  logs_begin(dir, NULL, NULL);
  for (unsigned i = 0; i < CONC_THREADS; i++) {
    if (th[i]) {
      WaitForSingleObject(th[i], 5000);
      CloseHandle(th[i]);
    }
  }
  CHECK(logs_settled(5000) == 1, "logs_settled timed out in case 6");

  int files = 0;
  char *buf = read_stream_logs(dir, "log", &files);
  CHECK(buf != NULL && files >= 1, "expected log-*.log in case 6");
  if (buf) {
    CHECK(strstr(buf, "logs: begun, pid=") != NULL, "missing logs: begun in case 6");
    CHECK(strstr(buf, "lines lost") == NULL, "unexpected lost lines in concurrent case");
    unsigned missing = 0;
    for (unsigned t = 0; t < CONC_THREADS; t++) {
      for (unsigned seq = 0; seq < CONC_PER_THREAD; seq++) {
        char needle[32];
        snprintf(needle, sizeof needle, "thr-%u-seq-%03u", t, seq);
        if (!strstr(buf, needle)) missing++;
      }
    }
    if (missing > 0) {
      fprintf(stderr, "FAIL win_logs_test: %u of %u concurrent lines missing\n",
              missing, (unsigned)(CONC_THREADS * CONC_PER_THREAD));
      g_failed = 1;
    }
    free(buf);
  }
  return g_failed ? 1 : 0;
}

static int run_child_case(const WCHAR *exe, const WCHAR *root_dir, const char *case_name) {
  WCHAR case_dir[MAX_PATH * 2];
  _snwprintf(case_dir, MAX_PATH * 2, L"%ls\\%hs", root_dir, case_name);
  case_dir[MAX_PATH * 2 - 1] = 0;
  CreateDirectoryW(case_dir, NULL);

  SetEnvironmentVariableA("INVAR_WIN_LOGS_TEST_CASE", case_name);
  SetEnvironmentVariableW(L"INVAR_WIN_LOGS_TEST_DIR", case_dir);

  WCHAR cmd[MAX_PATH * 2 + 32];
  _snwprintf(cmd, MAX_PATH * 2 + 32, L"\"%ls\" win_logs_test", exe);
  cmd[MAX_PATH * 2 + 31] = 0;

  STARTUPINFOW si;
  PROCESS_INFORMATION pi;
  memset(&si, 0, sizeof si);
  memset(&pi, 0, sizeof pi);
  si.cb = sizeof si;
  if (!CreateProcessW(exe, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
    fprintf(stderr, "FAIL win_logs_test: CreateProcessW failed for %s (err=%lu)\n",
            case_name, (unsigned long)GetLastError());
    return 1;
  }
  DWORD w = WaitForSingleObject(pi.hProcess, 15000);
  DWORD code = 1;
  if (w == WAIT_OBJECT_0) {
    GetExitCodeProcess(pi.hProcess, &code);
  } else {
    fprintf(stderr, "FAIL win_logs_test: child timed out for %s\n", case_name);
    TerminateProcess(pi.hProcess, 1);
  }
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  SetEnvironmentVariableA("INVAR_WIN_LOGS_TEST_CASE", NULL);
  SetEnvironmentVariableW(L"INVAR_WIN_LOGS_TEST_DIR", NULL);
  if (code != 0) {
    fprintf(stderr, "FAIL win_logs_test: case %s exited with %lu\n", case_name, (unsigned long)code);
    return 1;
  }
  return 0;
}

int main(void) {
  char case_name[64];
  DWORD cn = GetEnvironmentVariableA("INVAR_WIN_LOGS_TEST_CASE", case_name, (DWORD)sizeof case_name);
  if (cn > 0 && cn < sizeof case_name) {
    WCHAR dir[MAX_PATH * 2];
    DWORD dn = GetEnvironmentVariableW(L"INVAR_WIN_LOGS_TEST_DIR", dir, MAX_PATH * 2);
    if (dn == 0 || dn >= MAX_PATH * 2) {
      fprintf(stderr, "FAIL win_logs_test: missing INVAR_WIN_LOGS_TEST_DIR\n");
      return 1;
    }
    if (strcmp(case_name, "1_order_redact") == 0) return case_pre_begin_order_and_redact(dir);
    if (strcmp(case_name, "2_perf_ignored") == 0) return case_pre_begin_perf_ignored(dir);
    if (strcmp(case_name, "3_overflow") == 0) return case_pre_begin_overflow(dir);
    if (strcmp(case_name, "4_disable") == 0) return case_disable_clears_and_drops(dir);
    if (strcmp(case_name, "5_queries") == 0) return case_pre_begin_queries();
    if (strcmp(case_name, "6_concurrent") == 0) return case_concurrent_pre_to_on(dir);
    fprintf(stderr, "FAIL win_logs_test: unknown case %s\n", case_name);
    return 1;
  }

  WCHAR exe[MAX_PATH * 2];
  DWORD en = GetModuleFileNameW(NULL, exe, MAX_PATH * 2);
  if (en == 0 || en >= MAX_PATH * 2) {
    fprintf(stderr, "FAIL win_logs_test: GetModuleFileNameW failed\n");
    return 1;
  }
  WCHAR tmp[MAX_PATH];
  DWORD tn = GetTempPathW(MAX_PATH, tmp);
  if (tn == 0 || tn >= MAX_PATH) {
    fprintf(stderr, "FAIL win_logs_test: GetTempPathW failed\n");
    return 1;
  }
  WCHAR root_dir[MAX_PATH * 2];
  _snwprintf(root_dir, MAX_PATH * 2, L"%lsinvar_win_logs_test_%lu_%llu",
             tmp, (unsigned long)GetCurrentProcessId(), (unsigned long long)GetTickCount64());
  root_dir[MAX_PATH * 2 - 1] = 0;
  if (!CreateDirectoryW(root_dir, NULL)) {
    fprintf(stderr, "FAIL win_logs_test: CreateDirectoryW failed (err=%lu)\n", (unsigned long)GetLastError());
    return 1;
  }

  static const char *const cases[] = {
      "1_order_redact",
      "2_perf_ignored",
      "3_overflow",
      "4_disable",
      "5_queries",
      "6_concurrent",
  };
  int any_fail = 0;
  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
    if (run_child_case(exe, root_dir, cases[i]) != 0) any_fail = 1;
  }
  delete_tree(root_dir);
  if (any_fail) return 1;
  printf("win_logs_test: ok (6/6 cases)\n");
  return 0;
}
