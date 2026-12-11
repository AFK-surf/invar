// Whether the first window was closed by its person and put away, the app going on (hostapi::window_state_id's | 4),
// on Windows: to its icon in the notification area, or minimized where there is none (win_life.h put_away). Set as it
// is closed; let go of as it is brought back (bring_back: its icon clicked, the app started again) or, put away
// minimized, as its person restores it from the taskbar (its WM_SIZE, shown and not minimized). Kept apart from
// put_away_at, whose time is for say_shown alone. Tested on its own in packages/host/tests/win_put_away_test.c.

#ifndef MB_WIN_PUT_AWAY_H
#define MB_WIN_PUT_AWAY_H

// (the window's WM_SIZE: shown and not minimized, it is out; 1 when that changed it)
static int mb_win_put_away_sized(int *put_away, int minimized, int visible) {
  if (!*put_away || minimized || !visible) return 0;
  *put_away = 0;
  return 1;
}

// (op 8's bit: put away and not shown since)
static int mb_win_put_away_bit(int put_away, int shown) { return put_away && !shown ? 4 : 0; }

#endif
