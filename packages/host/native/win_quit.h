#ifndef MB_WIN_QUIT_H
#define MB_WIN_QUIT_H

#ifdef _WIN32
#include <windows.h>
#endif
#include <stdint.h>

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

#endif
