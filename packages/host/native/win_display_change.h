// Windows display topology / work area change event filter (`{"display_changed":true}` on
// hostapi::system_channel). Pure C logic with zero OS headers so native unit tests can verify
// exact primary-window deduplication and SPI_SETWORKAREA filtering.
#ifndef MB_WIN_DISPLAY_CHANGE_H
#define MB_WIN_DISPLAY_CHANGE_H

#include <stdint.h>

#define MB_DISPLAY_CHANGED_JSON "{\"display_changed\":true}"
#define MB_DISPLAY_CHANGED_JSON_LEN (sizeof(MB_DISPLAY_CHANGED_JSON) - 1)

// Returns 1 if a Windows message should emit {"display_changed":true} on hostapi::system_channel.
// Windows broadcasts WM_DISPLAYCHANGE and WM_SETTINGCHANGE to every top-level window in the
// process; only the primary window (is_primary != 0) emits the event so multi-window apps do not
// receive duplicate notifications.
static inline int mb_win_should_emit_display_changed(
    unsigned int msg, uintptr_t wp, int is_primary, unsigned int wm_displaychange,
    unsigned int wm_settingchange, uintptr_t spi_setworkarea) {
  if (!is_primary) return 0;
  if (msg == wm_displaychange) return 1;
  if (msg == wm_settingchange && wp == spi_setworkarea) return 1;
  return 0;
}

#endif
