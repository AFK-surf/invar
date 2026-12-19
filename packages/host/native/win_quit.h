#ifndef MB_WIN_QUIT_H
#define MB_WIN_QUIT_H

#ifdef _WIN32
#include <windows.h>
#endif
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <wchar.h>

typedef struct {
  int embed_mode;
  int is_embedded_dll;
  void (*arm_failsafe)(uint32_t exit_code);
  void (*place_keep)(void);
  void (*hide_windows)(void);
  void (*tray_gone)(void);
  void (*hotkeys_clear_all)(void);
  void (*life_suspend_stop)(void);
  void (*secret_off)(void);
  void (*update_on_quit)(void);
  void (*logs_end)(void);
  void (*flush_stdio)(void);
  void (*terminate_process)(uint32_t exit_code);
} MbWinQuitHooks;

// Standalone-EXE clean quit path for Windows:
// - Never tears down or terminates the host process when running in embed mode or loaded as an embedded DLL.
// - Re-entrancy guarded via `*quitting_flag` so nested WM_DESTROY / WM_MB_QUIT / WM_ENDSESSION run once.
// - Executes explicit host cleanup in order (`place_keep` before hiding windows so GetWindowPlacement records
//   the true showCmd, then hide, tray, hotkeys, power/WTS/route notifications, clipboard secret wipe,
//   quit-time update staging for clean code==0 exits only, bounded log flush, stdio flush) and ends directly
//   via TerminateProcess, bypassing CRT static destructors and LdrShutdownProcess / DllMain(DLL_PROCESS_DETACH)
//   which race live background threads and Windows threadpool objects (0xC000000D under WER).
// Returns 1 if teardown ran, 0 if skipped (embedded/DLL or already quitting).
static inline int mb_win_quit_run(volatile long *quitting_flag, int32_t code, const MbWinQuitHooks *hooks) {
  if (!hooks || hooks->embed_mode || hooks->is_embedded_dll) return 0;
#ifdef _WIN32
  if (quitting_flag && InterlockedExchange(quitting_flag, 1) != 0) return 0;
#else
  if (quitting_flag) {
    if (*quitting_flag) return 0;
    *quitting_flag = 1;
  }
#endif
  uint32_t exit_code = (uint32_t)code;
  if (hooks->arm_failsafe) hooks->arm_failsafe(exit_code);
  if (hooks->place_keep) hooks->place_keep();
  if (hooks->hide_windows) hooks->hide_windows();
  if (hooks->tray_gone) hooks->tray_gone();
  if (hooks->hotkeys_clear_all) hooks->hotkeys_clear_all();
  if (hooks->life_suspend_stop) hooks->life_suspend_stop();
  if (hooks->secret_off) hooks->secret_off();
  if (code == 0 && hooks->update_on_quit) hooks->update_on_quit();
  if (hooks->logs_end) hooks->logs_end();
  if (hooks->flush_stdio) hooks->flush_stdio();
  if (hooks->terminate_process) hooks->terminate_process(exit_code);
  return 1;
}

typedef struct {
  int deferred;
  int in_callback;
} MbWinBeforeQuitState;

typedef struct {
  int32_t (*before_quit_cb)(void);
  void (*arm_fallback_timer)(uint32_t timeout_ms);
  void (*cancel_fallback_timer)(void);
} MbWinBeforeQuitHooks;

// Evaluates whether a host-initiated quit should proceed immediately (1) or be deferred (0).
// - Already quitting (`*quitting_flag != 0`) or no callback registered: returns 1 (immediate quit).
// - Already deferred or re-entering callback: returns 0 (stay deferred, no re-entry).
// - Invokes `before_quit_cb()`: returning non-zero or synchronously starting quit returns 1;
//   returning 0 marks deferred, arms the bounded fallback timer (default 30s), and returns 0.
static inline int mb_win_before_quit_request(
    MbWinBeforeQuitState *state,
    volatile long *quitting_flag,
    uint32_t timeout_ms,
    const MbWinBeforeQuitHooks *hooks) {
  if (!state || !hooks || !hooks->before_quit_cb) return 1;
#ifdef _WIN32
  if (quitting_flag && InterlockedCompareExchange(quitting_flag, 0, 0) != 0) return 1;
#else
  if (quitting_flag && *quitting_flag != 0) return 1;
#endif
  if (state->deferred || state->in_callback) return 0;
  state->in_callback = 1;
  int32_t allow = hooks->before_quit_cb();
  state->in_callback = 0;
#ifdef _WIN32
  int already_quitting = (quitting_flag && InterlockedCompareExchange(quitting_flag, 0, 0) != 0);
#else
  int already_quitting = (quitting_flag && *quitting_flag != 0);
#endif
  if (allow != 0 || already_quitting) return 1;
  state->deferred = 1;
  if (hooks->arm_fallback_timer) {
    hooks->arm_fallback_timer(timeout_ms > 0 ? timeout_ms : 30000u);
  }
  return 0;
}

static inline void mb_win_before_quit_cancel(
    MbWinBeforeQuitState *state,
    const MbWinBeforeQuitHooks *hooks) {
  if (state) state->deferred = 0;
  if (hooks && hooks->cancel_fallback_timer) hooks->cancel_fallback_timer();
}

// Command line `cmd` with its argument number `drop` (as CommandLineToArgvW numbers them: 0 the program, which is never
// dropped) left out, with the blanks before it, into `out` (`cap` characters, its terminator too); the rest of it as it
// was, character for character (0 or past the last: all of it). Its length, or (size_t)-1 where `out` is too small.
// Where an argument ends is as CommandLineToArgvW has it: the program's at the first blank, or its closing quote; each
// one after at a blank outside quotes, a quote counted where an even number of backslashes is before it (none
// included), and two quotes inside quotes one quote.
static inline size_t mb_win_cmdline_drop(const wchar_t *cmd, int drop, wchar_t *out, size_t cap) {
  size_t n = cmd ? wcslen(cmd) : 0, i = 0, from = n, to = n;
  int k = 0;
  if (n && cmd[0] == L'"') {
    for (i = 1; i < n && cmd[i] != L'"'; i++) {
    }
    if (i < n) i++;
  }
  while (i < n && cmd[i] != L' ' && cmd[i] != L'\t') i++;
  while (i < n) {
    size_t blank = i;
    while (i < n && (cmd[i] == L' ' || cmd[i] == L'\t')) i++;
    if (i >= n) break;
    int quoted = 0;
    k++;
    while (i < n) {
      if (cmd[i] == L'\\') {
        size_t b = 0;
        while (i < n && cmd[i] == L'\\') b++, i++;
        if (i < n && cmd[i] == L'"') {
          if (b % 2 == 0) {
            if (quoted && i + 1 < n && cmd[i + 1] == L'"') i++;
            else quoted = !quoted;
          }
          i++;
        }
        continue;
      }
      if (cmd[i] == L'"') {
        if (quoted && i + 1 < n && cmd[i + 1] == L'"') i++;
        else quoted = !quoted;
        i++;
        continue;
      }
      if (!quoted && (cmd[i] == L' ' || cmd[i] == L'\t')) break;
      i++;
    }
    if (k == drop) {
      from = blank;
      to = i;
    }
  }
  size_t len = from + (n - to);
  if (!out || len + 1 > cap) return (size_t)-1;
  if (from) memcpy(out, cmd, from * sizeof(wchar_t));
  if (n > to) memcpy(out + from, cmd + to, (n - to) * sizeof(wchar_t));
  out[len] = 0;
  return len;
}

#endif
