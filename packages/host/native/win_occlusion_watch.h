#ifndef MB_WIN_OCCLUSION_WATCH_H
#define MB_WIN_OCCLUSION_WATCH_H

// When a run's ordinary windows are looked at again for being fully covered (win_occlusion.h): win_app.c, after
// <windows.h> and win_occlusion.h with MB_WIN_OCCLUSION_WIN32.
//
// EVENT_OBJECT_LOCATIONCHANGE is told of every window's every move and of the pointer's too, and cannot be asked for
// windows alone: heard all the time it costs about 1 % of a core while the mouse moves. So:
// - what is told seldom (another window in front, a drag over, minimized, shown, hidden, cloaked as a virtual desktop
//   changes) is heard while an ordinary window is open;
// - moves are heard only while a window is covered, for it to be back at once;
// - once a second a thread of the pool looks whether an answer has changed, and only then the app's thread is woken.
//   Not while there is no window to look at (each minimized, hidden or in front) or the display is off.

#define MB_WIN_OCC_WATCH_WINS 64
#ifndef MB_WIN_OCC_WATCH_MS
#define MB_WIN_OCC_WATCH_MS 1000
#endif
#define MB_WIN_OCC_EVENTS 5

#ifndef EVENT_OBJECT_CLOAKED
#define EVENT_OBJECT_CLOAKED 0x8017
#endif
#ifndef EVENT_OBJECT_UNCLOAKED
#define EVENT_OBJECT_UNCLOAKED 0x8018
#endif

typedef struct {
  HWND h;
  int occluded;
} MbWinOccSeen;

// What was last seen, and what sees it: the pool's thread takes a copy.
typedef struct {
  HWND target;  // the window `msg` is posted to
  UINT msg;
  MbWinOccSeen wins[MB_WIN_OCC_WATCH_WINS];
  int n;
  HWND skip[MB_WIN_OCC_WATCH_WINS];
  int skip_n;
} MbWinOccSeenAll;

typedef struct {
  SRWLOCK mu;  // `seen`
  MbWinOccSeenAll seen;
  volatile LONG asked;  // a look posted and not yet taken
  volatile LONG looks;  // the pool's, counted (tests)
  // the app's thread's alone
  int listening;
  HWINEVENTHOOK events[MB_WIN_OCC_EVENTS];
  HWINEVENTHOOK moves;
  void (*on_event)(void);
  PTP_TIMER timer;
  int ticking;
} MbWinOccWatch;

static MbWinOccWatch mb_win_occ_watch = {SRWLOCK_INIT};

// A look asked for on the app's thread, one at a time: `msg` posted to `target`, mb_win_occ_taken as it comes. Any thread.
static void mb_win_occ_ask(HWND target, UINT msg) {
  if (!target || InterlockedExchange(&mb_win_occ_watch.asked, 1)) return;
  if (!PostMessageW(target, msg, 0, 0)) InterlockedExchange(&mb_win_occ_watch.asked, 0);
}

static void mb_win_occ_taken(void) { InterlockedExchange(&mb_win_occ_watch.asked, 0); }

static void CALLBACK mb_win_occ_event(HWINEVENTHOOK hook, DWORD event, HWND h, LONG id_obj, LONG id_child, DWORD thread,
                                      DWORD at) {
  (void)hook;
  (void)event;
  (void)thread;
  (void)at;
  if (id_obj != OBJID_WINDOW || id_child != CHILDID_SELF || !h) return;
  if (GetWindowLongW(h, GWL_STYLE) & WS_CHILD) return;
  if (mb_win_occ_watch.on_event) mb_win_occ_watch.on_event();
}

// The pool's look: nothing of the app's touched, its thread woken only by an answer that is another.
static void CALLBACK mb_win_occ_tick(PTP_CALLBACK_INSTANCE inst, PVOID ctx, PTP_TIMER timer) {
  (void)inst;
  (void)ctx;
  (void)timer;
  MbWinOccWatch *w = &mb_win_occ_watch;
  AcquireSRWLockShared(&w->mu);
  MbWinOccSeenAll seen = w->seen;
  ReleaseSRWLockShared(&w->mu);
  InterlockedIncrement(&w->looks);
  for (int i = 0; i < seen.n; i++) {
    if (mb_win_probe_hwnd_occluded_ex(seen.wins[i].h, seen.skip, seen.skip_n) != seen.wins[i].occluded) {
      mb_win_occ_ask(seen.target, seen.msg);
      return;
    }
  }
}

// After each look, and as the display goes off or on: `now` the windows that may be covered and what each was seen as,
// `away` nothing is drawn (the display off). Whether moves are heard from here on and were not: what moved just before
// was not told, so the caller looks once more.
static int mb_win_occ_follow(const MbWinOccSeenAll *now, int away) {
  MbWinOccWatch *w = &mb_win_occ_watch;
  AcquireSRWLockExclusive(&w->mu);
  w->seen = *now;
  if (away || !w->listening) w->seen.n = 0;
  ReleaseSRWLockExclusive(&w->mu);
  int tick = !away && w->listening && now->n > 0, covered = 0, began = 0;
  for (int i = 0; tick && i < now->n; i++) covered |= now->wins[i].occluded;
  if (covered && !w->moves) {
    w->moves = SetWinEventHook(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE, NULL, mb_win_occ_event, 0, 0,
                               WINEVENT_OUTOFCONTEXT);
    began = w->moves != NULL;
  } else if (!covered && w->moves) {
    UnhookWinEvent(w->moves);
    w->moves = NULL;
  }
  if (tick == w->ticking) return began;
  if (!w->timer) w->timer = CreateThreadpoolTimer(mb_win_occ_tick, NULL, NULL);
  if (!w->timer) return began;
  w->ticking = tick;
  if (tick) {
    LARGE_INTEGER due;
    due.QuadPart = MB_WIN_OCC_WATCH_MS * -10000LL;  // (from now, in 100 ns)
    FILETIME at = {due.LowPart, (DWORD)due.HighPart};
    SetThreadpoolTimer(w->timer, &at, MB_WIN_OCC_WATCH_MS, MB_WIN_OCC_WATCH_MS / 10);
  } else {
    SetThreadpoolTimer(w->timer, NULL, 0, 0);
  }
  return began;
}

// The first ordinary window open: what is told seldom heard, `on_event` called on this thread.
static void mb_win_occ_listen(void (*on_event)(void)) {
  static const DWORD ranges[MB_WIN_OCC_EVENTS][2] = {
      {EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND},
      {EVENT_SYSTEM_MOVESIZEEND, EVENT_SYSTEM_MOVESIZEEND},
      {EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND},
      {EVENT_OBJECT_SHOW, EVENT_OBJECT_HIDE},
      {EVENT_OBJECT_CLOAKED, EVENT_OBJECT_UNCLOAKED},
  };
  MbWinOccWatch *w = &mb_win_occ_watch;
  w->on_event = on_event;
  w->listening = 1;
  for (int i = 0; i < MB_WIN_OCC_EVENTS; i++) {
    if (!w->events[i])
      w->events[i] = SetWinEventHook(ranges[i][0], ranges[i][1], NULL, mb_win_occ_event, 0, 0, WINEVENT_OUTOFCONTEXT);
  }
}

// The last one closed, or the run over: nothing heard, nothing looked at.
static void mb_win_occ_stop(void) {
  MbWinOccWatch *w = &mb_win_occ_watch;
  static const MbWinOccSeenAll none = {0};
  w->listening = 0;
  (void)mb_win_occ_follow(&none, 1);
  for (int i = 0; i < MB_WIN_OCC_EVENTS; i++) {
    if (w->events[i]) UnhookWinEvent(w->events[i]);
    w->events[i] = NULL;
  }
  mb_win_occ_taken();
}

#endif
