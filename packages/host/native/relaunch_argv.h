#ifndef MB_RELAUNCH_ARGV_H
#define MB_RELAUNCH_ARGV_H

// The app run again (@hostapi.relaunch): what a run does asked (every desktop host's), and, where a shell starts the
// new run (Linux, the Mac), its arguments and the shell's words that wait for this process to be gone. Pure, so tested
// alone.

#include <stddef.h>
#include <stdio.h>

// What a run does asked to run again, the same on every host that can (win_life.h, linux_update.h, mac_app.m): each
// gives its facts, this says. MB_RELAUNCH_NOT: nothing, the app told so: a process not the app's own (embedded in
// another program's, a DLL in one), a window of the app's own beside the first (window_open's: the first's to ask),
// one quitting already, one asked already (true or not, once), or no program to run. MB_RELAUNCH_BY_UPDATE: an
// update's installer or helper started to run the app again as this one quits does it (not one that only puts the new
// version in place). MB_RELAUNCH_SPAWN: the new process started now, waiting for this one to be gone, then this one
// quits.
enum { MB_RELAUNCH_NOT = 0, MB_RELAUNCH_SPAWN = 1, MB_RELAUNCH_BY_UPDATE = 2 };
static inline int mb_relaunch_plan(int embedded, int window_process, int quitting, int asked_before,
                                   int update_runs_again, int have_program) {
  if (embedded || window_process || quitting || asked_before) return MB_RELAUNCH_NOT;
  if (update_runs_again) return MB_RELAUNCH_BY_UPDATE;
  return have_program ? MB_RELAUNCH_SPAWN : MB_RELAUNCH_NOT;
}

// `argv` (`argc` of them, the program first) without argument `drop` (the link the program was started with; 0 or
// past the last: none left out), into `out` (room for `argc` + 1, NULL-ended). How many there are in it.
static inline int mb_relaunch_argv(char *const *argv, int argc, int drop, const char **out) {
  int k = 0;
  for (int i = 0; i < argc; i++)
    if (i == 0 || i != drop) out[k++] = argv[i];
  out[k] = NULL;
  return k;
}

// The shell's words (`/bin/sh -c <them> <program> <its arguments>`) that wait for process `pid` to be gone, a zombie
// counted gone (its parent yet to take its end: all it held let go), at most `tries` times 50 ms, then start "$0"
// with "$@": run as it is (`bundle` 0), or the Mac's app bundle "$0" opened (`bundle` 1: LaunchServices', so it is the
// app's one run). Past the wait it starts all the same: where the one before is still there a single-instance app
// hands it what it was started with and ends (never two running the app's code), one that is not single-instance runs
// beside it. 1 where it fits in `out` (`cap` bytes).
static inline int mb_relaunch_wait_script(char *out, size_t cap, long pid, int tries, int bundle) {
  int n = snprintf(out, cap,
                   "i=0; while [ $i -lt %d ] && kill -0 %ld 2>/dev/null && "
                   "[ \"$(ps -o stat= -p %ld 2>/dev/null | cut -c1)\" != Z ]; do sleep 0.05; i=$((i+1)); done; %s",
                   tries, pid, pid, bundle ? "exec /usr/bin/open \"$0\" --args \"$@\"" : "exec \"$0\" \"$@\"");
  return n > 0 && (size_t)n < cap;
}

#endif
