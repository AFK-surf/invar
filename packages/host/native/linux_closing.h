// An app whose folder is the very one an update replaces (its `install.sh` moves the folder away and another in its
// place: no `releases/<build>/` slots) must not be opened meanwhile: the old build would run in a folder being deleted.
// So such an app, quit with an update ready, stays till the install is done, out of sight (linux_update.h
// update_on_quit), holding `updater/closing.lock`; opened again meanwhile, the new run waits, as it starts and before
// it is on the session bus, for that one to be gone, and then starts its program again: the one there now. The lock is
// let go by the system however the one that holds it ends. Included by linux_life.h, after its app_id.
#ifndef MB_LINUX_CLOSING_H
#define MB_LINUX_CLOSING_H

// (realpath, flock, getauxval: whoever includes this after a system header has defined it before that one)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/auxv.h>
#endif

// How long at most the app that closes stays for the install, and one opened again waits for it to be gone: an install
// that never ends keeps neither.
#ifndef CLOSING_WAIT_MS
#define CLOSING_WAIT_MS 120000
#endif

// Whether the program `exe` runs from a slot of its app's (`$XDG_DATA_HOME/<id>/releases/<build>/`), which no install
// replaces while it runs.
static int linux_in_slot(const char *exe) {
  if (!exe || !*app_id()) return 0;
  char *slot = g_path_get_dirname(exe), *in = g_path_get_dirname(slot);
  char *releases = g_build_filename(g_get_user_data_dir(), app_id(), "releases", NULL);
  char *a = realpath(in, NULL), *b = realpath(releases, NULL);
  int yes = !strcmp(a ? a : in, b ? b : releases);
  free(a), free(b);
  g_free(slot), g_free(in), g_free(releases);
  return yes;
}

static int closing_open(int flags) {
  char *path = g_build_filename(g_get_user_data_dir(), app_id(), "updater", "closing.lock", NULL);
  int fd = open(path, flags | O_CLOEXEC, 0600);
  g_free(path);
  return fd;
}

// This run is closing while its folder is replaced: said to one opened meanwhile, till this process is gone.
static void closing_hold(void) {
  int fd = closing_open(O_RDWR | O_CREAT), r = -1;
  // (another's look at it, closing_held, is over at once; one closing beside this one says it already)
  for (int i = 0; fd >= 0 && i < 50 && (r = flock(fd, LOCK_EX | LOCK_NB)) != 0; i++) g_usleep(10 * 1000);
  if (fd >= 0 && r != 0) close(fd);
}

// 1 while a run is closing so.
static int closing_held(void) {
  int fd = closing_open(O_RDONLY), r;
  if (fd < 0) return 0;
  while ((r = flock(fd, LOCK_SH | LOCK_NB)) != 0 && errno == EINTR) {}
  int held = r != 0 && errno == EWOULDBLOCK;
  close(fd);
  return held;
}

// As the program starts: a run closing so waited for, then the program started again in this process's place, with its
// own arguments and environment; so too where the program was replaced since this one started. Else nothing.
static void closing_wait(void) {
#ifdef __linux__
  // (once: where the program's path is never what runs, as under a loader, it is not started for ever)
  static int again = -1;
  if (again < 0) {
    again = getenv("INVAR_CLOSING_WAITED") != NULL;
    unsetenv("INVAR_CLOSING_WAITED");
  }
  const char *path = (const char *)getauxval(AT_EXECFN);
  char *self = g_file_read_link("/proc/self/exe", NULL);
  int in_slot = linux_in_slot(self);
  g_free(self);
  if (!path || in_slot) return;
  int waited = 0;
  for (; closing_held() && waited < CLOSING_WAIT_MS; waited += 50) {
    if (!waited) {
      fprintf(stdout, "linux: closing still, its update put in place: opened once it is\n");
      fflush(stdout);
    }
    g_usleep(50 * 1000);
  }
  struct stat there, here;
  if (again || stat(path, &there) != 0 || stat("/proc/self/exe", &here) != 0) return;
  if (!waited && there.st_dev == here.st_dev && there.st_ino == here.st_ino) return;
  gchar *all = NULL;
  gsize n = 0;
  if (!g_file_get_contents("/proc/self/cmdline", &all, &n, NULL)) return;
  GPtrArray *args = g_ptr_array_new();
  for (gsize i = 0; i < n; i += strlen(all + i) + 1) g_ptr_array_add(args, all + i);
  g_ptr_array_add(args, NULL);
  setenv("INVAR_CLOSING_WAITED", "1", 1);
  execv(path, (char **)args->pdata);
  unsetenv("INVAR_CLOSING_WAITED");
  g_ptr_array_free(args, TRUE);
  g_free(all);
#endif
}

#endif
