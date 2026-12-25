// Updates (@hostapi.app_version, update_fetch, update_apply, update_state) on Linux: the app keeping itself current, as the Mac's
// does (mac_app.m's Updates), where it is installed as an app: an identity (INVAR_APP_ID) and its version in a VERSION
// file beside its program (0.1.<n>, which the Linux install script puts there with it). A newer build the core
// found (`app.update`: the release's .tar.gz of the app's folder, the Linux release archive) downloaded into
// the durable updater folder ($XDG_DATA_HOME/<id>/updater/updates), picking up where a cut connection left off (the bytes so far kept in
// `<name>.part`, the rest asked for as a range, a few times over with a growing pause while each try gets further),
// checked against its size and SHA-256 (update_fetch: ready); asked to (update_apply), unpacked there, and taken only
// when it is for this machine (its name says its
// architecture: -x64-linux, -arm64-linux), this app (its folder holds this program, by its name, and its installer,
// install.sh) and newer (its VERSION). It is put in place as a person puts it: its own installer run (the folder copied
// where the app lives, its desktop entry written again), by a process of its own (update_install_start) that goes on
// where the app has gone, and the program opened again as this one quits (the slot launcher waits for this process to
// end first: two cores never share the data, nor the bus's name); the app quit with one ready, that process is started
// and the app is gone at once (update_on_quit), not opened again; one whose own folder is replaced (no slots) is out of
// sight at once and gone once that is done (linux_closing.h). One such process at a time, and none while what it
// reads is cleared away: update_lock. Ended at any step it leaves an app that opens, the old build or the new
// (DESKTOP.md: what install.sh has to keep to). How it goes the app reads
// (`update_state`: the phase, how far, what went wrong, the build), told each time it changes (MB_OUTSIDE_UPDATE, id 1:
// 0 while the host works at it, 1 once it is ready, -1 failed). Included by linux_app.c after linux_life.h (app_id, quit_now).
// Where the core says a delta from this build (update_fetch's `delta`), that is tried first: downloaded as the archive
// would be (`<name>.delta`), applied to the installed folder's files (update_delta.h) into the release's tar as it was
// before it was gzipped (`<name>.raw`; tar reads either), checked against the size and SHA-256 the feed says for it, and
// ready in the archive's place. Anything wrong with it is said on the update's log and the archive downloaded whole as
// ever. The made tar, kept until it is in place or another build is asked for, is taken again by a later start.
#include <fcntl.h>
#include <glib/gstdio.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include "linux_soup.h"
#include "invar_env.h"
#include "linux_spawn_env.h"
#include "update_delta.h"
#include "relaunch_argv.h"  // the app run again (relaunch)

static char *own_exe;  // the program's path as it started (inside `$XDG_DATA_HOME/<id>/releases/<build>/`)
static const char *update_phase = "idle";  // idle | downloading | retrying | ready | installing | failed
// the build asked for (its file's name), and once ready, its archive and expected SHA-256 (main thread's)
static char *update_file, *update_ready, *update_ready_sha256;
static int update_percent = -1;
static char *update_error;
static int update_working, update_told = 1;
static gint update_app_ready;
static int update_health_sent, update_applying_now;
static gint update_install_over;  // the install update_apply began has ended
static int update_in_place;  // the one ready is installed already: only the app opened again is left (main thread's)

// Contract: every Linux app bundling an updater helper MUST call `mb_host_update_mark_ready()` once its
// core/app initialization completes so the first healthy frame commits update health; otherwise the slot
// launcher watchdog rolls back and quarantines the new build after its 20s health timeout.
void mb_host_update_mark_ready(void) {
  g_atomic_int_set(&update_app_ready, 1);
  mb_app_wake();
}

static int update_is_child_window(void) {
  const char *w = invar_getenv("INVAR_WINDOW");
  const char *wo = invar_getenv("INVAR_WINDOW_OF");
  return (w && *w) || (wo && *wo);
}

// (read before anything can take the program's place: /proc/self/exe says "(deleted)" after)
__attribute__((constructor)) static void update_begin(void) { own_exe = g_file_read_link("/proc/self/exe", NULL); }

// The build of the app installed (VERSION's last number), 0 where the program is no installed app.
int32_t mb_host_app_version(void) {
  static int v = -1;
  if (v >= 0) return v;
  v = 0;
  if (!*app_id() || !own_exe) return v;
  char *dir = g_path_get_dirname(own_exe), *path = g_build_filename(dir, "VERSION", NULL), *text = NULL;
  if (g_file_get_contents(path, &text, NULL, NULL)) {
    const char *dot = strrchr(g_strstrip(text), '.');
    v = dot ? atoi(dot + 1) : 0;
  }
  g_free(text), g_free(path), g_free(dir);
  return v;
}

// Durable updater state & downloads directory: `$XDG_DATA_HOME/<id>/updater/` (never cache or /tmp).
static char *update_root_dir(void) { return g_build_filename(g_get_user_data_dir(), app_id(), NULL); }
static char *update_state_dir(void) { return g_build_filename(g_get_user_data_dir(), app_id(), "updater", NULL); }
static char *update_dir(const char *name) { return g_build_filename(g_get_user_data_dir(), app_id(), "updater", name, NULL); }

// Parse numeric build from standard Linux release filenames (`*-<N>-<x64|arm64>-linux.tar.gz`).
static long long update_build_from_filename(const char *name) {
  if (!name || !*name) return 0;
  const char *tag = strstr(name, "-x64-linux.");
  if (!tag) tag = strstr(name, "-arm64-linux.");
  if (!tag || tag <= name) return 0;
  const char *p = tag;
  while (p > name && p[-1] >= '0' && p[-1] <= '9') p--;
  if (p == tag || (tag - p) < 2) return 0;
  if (p > name && p[-1] != '.' && p[-1] != '-') return 0;
  long long v = 0;
  for (const char *c = p; c < tag; c++) v = v * 10 + (*c - '0');
  return v;
}

// The builds quarantined after a failed update (`state.json["badBuilds"]`): ",2040,2099,", "," none.
static char *update_bad_builds(void) {
  char *jpath = update_dir("state.json"), *text = NULL;
  GString *bad = g_string_new(",");
  if (g_file_get_contents(jpath, &text, NULL, NULL) && text) {
    const char *p = text;
    jv root;
    memset(&root, 0, sizeof root);
    if (jparse(&p, &root, 0) && root.kind == 'o') {
      const jv *arr = jget(&root, "badBuilds");
      for (int i = 0; arr && arr->kind == 'a' && i < arr->n; i++)
        if (arr->at[i].kind == 'n' && arr->at[i].s)
          g_string_append_printf(bad, "%lld,", (long long)strtoll(arr->at[i].s, NULL, 10));
    }
    jv_free(&root);
  }
  g_free(text), g_free(jpath);
  return g_string_free(bad, FALSE);
}

static int update_is_bad_build(long long build) {
  if (build <= 0) return 0;
  char *bad = update_bad_builds(), *one = g_strdup_printf(",%lld,", build);
  int is = strstr(bad, one) != NULL;
  g_free(bad), g_free(one);
  return is;
}

// The one lock (`updater/apply.lock`) an install holds from its check to its end, and a download while it clears away
// and writes what an install reads. flock's belongs to the open file, not to a process: given to the install's process
// (update_install_start) it is held until that one lets it go at its end, or, killed, until it and all it started are
// gone, whatever became of this one. Its descriptor (close it to let go); -1 another has it; -2 none to be had here, and why on the log.
static void update_log(const char *s);
static int update_lock_take(void) {
  char *path = update_dir("apply.lock"), *dir = g_path_get_dirname(path);
  g_mkdir_with_parents(dir, 0700);
  int low = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600), fd = -1, e = errno;
  // (never one of the three standard ones, which the process it is given to has for others)
  if (low >= 0) fd = fcntl(low, F_DUPFD_CLOEXEC, 3), e = errno, close(low);
  int got = -2;
  if (fd >= 0) {
    int r;
    while ((r = flock(fd, LOCK_EX | LOCK_NB)) != 0 && errno == EINTR) {}
    e = errno;
    got = r == 0 ? fd : e == EWOULDBLOCK ? -1 : -2;
    if (r != 0) close(fd);
  }
  if (got == -2) {
    char *said = g_strdup_printf("%s: no lock: %s", path, g_strerror(e));
    update_log(said);
    g_free(said);
  }
  g_free(path), g_free(dir);
  return got;
}

// Discover bundled `*-updater` helper in `dir` (zero app-specific names in shared host code).
static char *update_find_helper_in_dir(const char *dir) {
  if (!dir || !*dir) return NULL;
  GDir *d = g_dir_open(dir, 0, NULL);
  if (!d) return NULL;
  char *found = NULL;
  for (const char *name; (name = g_dir_read_name(d));) {
    if (!g_str_has_suffix(name, "-updater")) continue;
    char *full = g_build_filename(dir, name, NULL);
    if (g_file_test(full, G_FILE_TEST_IS_EXECUTABLE) && !g_file_test(full, G_FILE_TEST_IS_DIR)) {
      found = full;
      break;
    }
    g_free(full);
  }
  g_dir_close(d);
  return found;
}

static char *update_find_helper(void) {
  const char *env_bin = invar_getenv("INVAR_UPDATER_BIN");
  if (env_bin && *env_bin && g_file_test(env_bin, G_FILE_TEST_IS_EXECUTABLE)) return g_strdup(env_bin);
  char *root = update_root_dir();
  char *h = update_find_helper_in_dir(root);
  g_free(root);
  if (h) return h;
  if (own_exe) {
    char *slot = g_path_get_dirname(own_exe);
    h = update_find_helper_in_dir(slot);
    g_free(slot);
  }
  return h;
}

static gpointer update_commit_health_work(gpointer data) {
  (void)data;
  int32_t cur = mb_host_app_version();
  char *helper = update_find_helper();
  char *sdir = update_state_dir();
  if (cur > 0 && helper && sdir) {
    char bbuf[32], pbuf[32];
    snprintf(bbuf, sizeof bbuf, "%d", (int)cur);
    snprintf(pbuf, sizeof pbuf, "%d", (int)getpid());
    char *argv[] = {helper, "commit-health", "--state-dir", sdir, "--build", bbuf, "--pid", pbuf, NULL};
    int status = -1;
    if (g_spawn_sync(sdir, argv, NULL, G_SPAWN_DEFAULT, NULL, NULL, NULL, NULL, &status, NULL) &&
        g_spawn_check_wait_status(status, NULL)) {
      char *msg = g_strdup_printf("committed health for build %d (pid %s)", (int)cur, pbuf);
      update_log(msg);
      g_free(msg);
    } else {
      update_log("commit-health failed");
    }
  }
  g_free(helper), g_free(sdir);
  return NULL;
}

// First-frame Boot Commit: confirms health ONLY after the app confirmed core readiness via
// `mb_host_update_mark_ready()` and the first real frame rendered cleanly (or main-loop wake for `window_hidden`).
// Zero helper spawns during scripted runs (`INVAR_SCRIPT`) or when `state.json` has no active matching trial.
static void update_commit_health_once(void) {
  const char *sc = invar_getenv("INVAR_SCRIPT");
  if (update_health_sent || !g_atomic_int_get(&update_app_ready) || update_is_child_window() || (sc && *sc)) return;
  int32_t cur = mb_host_app_version();
  if (cur <= 0) return;
  update_health_sent = 1;
  char *jpath = update_dir("state.json"), *text = NULL;
  int match = 0;
  if (g_file_get_contents(jpath, &text, NULL, NULL) && text) {
    const char *p = text;
    jv root;
    memset(&root, 0, sizeof root);
    if (jparse(&p, &root, 0) && root.kind == 'o') {
      const char *phase = jtext(&root, "phase");
      const jv *tb = jget(&root, "trialBuild");
      long long trial_build = (tb && tb->kind == 'n' && tb->s) ? strtoll(tb->s, NULL, 10) : 0;
      if (!strcmp(phase, "trial") && trial_build == (long long)cur) match = 1;
    }
    jv_free(&root);
  }
  g_free(text), g_free(jpath);
  if (!match) return;
  g_thread_unref(g_thread_new("update-health", update_commit_health_work, NULL));
}

// What an update did, on the log and in `$XDG_DATA_HOME/<id>/updater/update.log` (a program the desktop starts writes
// to nowhere else), where the shell that opens the new build adds its own line.
static void update_log(const char *s) {
  fprintf(stdout, "update: %s\n", s);
  fflush(stdout);
  char *path = update_dir("update.log"), *dir = g_path_get_dirname(path);
  g_mkdir_with_parents(dir, 0700);
  FILE *f = fopen(path, "a");
  if (f) {
    GDateTime *now = g_date_time_new_now_local();
    char *at = g_date_time_format_iso8601(now);
    fprintf(f, "%s %s\n", at, s);
    g_free(at);
    g_date_time_unref(now);
    fclose(f);
  }
  g_free(dir), g_free(path);
}

// How it goes, from the worker: kept and told on the main thread (where the frames read it).
typedef struct {
  const char *phase;
  int percent;
  char *error;
} update_word;

static gboolean update_said(gpointer p) {
  update_word *w = p;
  int changed = strcmp(w->phase, update_phase) != 0 || w->percent != update_percent;
  update_phase = w->phase;
  update_percent = w->percent;
  g_free(update_error);
  update_error = w->error;
  if (!strcmp(w->phase, "failed") || !strcmp(w->phase, "ready") || !strcmp(w->phase, "idle")) update_working = 0;
  g_free(w);
  if (changed) {
    update_told = 0;
    schedule();
    away_frame_soon();  // (built while no window is on the screen too: away_frame)
  }
  return G_SOURCE_REMOVE;
}

// (tests see each phase said: linux_updater_test.c)
#ifndef UPDATE_SAID
#define UPDATE_SAID(phase)
#endif
static void update_say(const char *phase, int percent, const char *error) {
  UPDATE_SAID(phase);
  update_word *w = g_new0(update_word, 1);
  w->phase = phase, w->percent = percent, w->error = g_strdup(error ? error : "");
  g_main_context_invoke(NULL, update_said, w);
}

// told as each frame begins (on_render): how it goes changed since
static void update_tell(mb_outside_fn tell) {
  if (update_told) return;
  update_told = 1;
  if (tell) tell(MB_OUTSIDE_UPDATE, 1, !strcmp(update_phase, "failed") ? -1 : !strcmp(update_phase, "ready") ? 1 : 0);
}

// One try of the download (its bytes appended to the part as they come): whether the file is whole, or why not
// (`retry`: 1 a cut connection or the server's trouble, tried again; 2 more bytes than the feed's size came, not the
// feed's file, which no try again of the same request mends; else given up at once).
static int update_fetch_with_soup(const MbSoupApi *soup, const char *url, const char *part, gint64 size, int *retry,
                                  char **why) {
  *retry = 0;
  if (!soup) {
    *why = g_strdup("libsoup-3.0 not available");
    return 0;
  }
  FILE *out = fopen(part, "ab");
  if (!out) {
    *why = g_strdup_printf("can't write %s", part);
    return 0;
  }
  fseeko(out, 0, SEEK_END);
  gint64 done = ftello(out);
  SoupSession *s = soup->soup_session_new();
  if (!s) {
    *why = g_strdup("soup_session_new failed");
    fclose(out);
    return 0;
  }
  soup->soup_session_set_timeout(s, 30);
  SoupMessage *m = soup->soup_message_new("GET", url);
  int ok = 0;
  if (!m) {
    *why = g_strdup_printf("no such address: %s", url);
    goto end;
  }
  SoupMessageHeaders *h = soup->soup_message_get_request_headers(m);
  soup->soup_message_headers_append(h, "Cache-Control", "no-cache");
  if (done > 0) soup->soup_message_headers_set_range(h, done, -1);
  GError *e = NULL;
  GInputStream *in = soup->soup_session_send(s, m, NULL, &e);
  guint status = soup->soup_message_get_status(m);
  // asked from its end: it is all here
  if (status == 416) {
    ok = 1;
  } else if (!in || (status != 200 && status != 206)) {
    *why = status ? g_strdup_printf("status %u", status) : g_strdup(e ? e->message : "failed");
    *retry = status == 0 || status >= 500;
  } else {
    // the whole file again (the server took no range): from its start
    if (status == 200 && done > 0) {
      fclose(out);
      out = fopen(part, "wb");
      done = 0;
    }
    char buf[1 << 16];
    gssize n;
    int said = -1;
    int longer = 0;
    while (out && (n = g_input_stream_read(in, buf, sizeof buf, NULL, &e)) > 0) {
      if (size > 0 && done + n > size) {
        longer = 1;
        break;
      }
      if (fwrite(buf, 1, (size_t)n, out) != (size_t)n) break;
      done += n;
      int now = size > 0 ? (int)(done * 100 / size) : -1;
      if (now != said) update_say("downloading", said = now, NULL);
    }
    if (longer) {
      *why = g_strdup_printf("more than the feed's %" G_GINT64_FORMAT " bytes came", size);
      *retry = 2;
    } else if (e) {
      *why = g_strdup(e->message);
      *retry = 1;
    } else if (!out || (size > 0 && done < size)) {
      *why = g_strdup_printf("connection closed at %" G_GINT64_FORMAT " of %" G_GINT64_FORMAT, done, size);
      *retry = 1;
    } else {
      ok = 1;
    }
  }
  g_clear_error(&e);
  if (in) g_object_unref(in);
end:
  if (m) g_object_unref(m);
  g_object_unref(s);
  if (out) fclose(out);
  return ok;
}

static int update_fetch(const char *url, const char *part, gint64 size, int *retry, char **why) {
  return update_fetch_with_soup(mb_soup_load(), url, part, size, retry, why);
}

static char *update_sha256(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) return g_strdup("");
  GChecksum *c = g_checksum_new(G_CHECKSUM_SHA256);
  guchar buf[1 << 16];
  size_t n;
  while ((n = fread(buf, 1, sizeof buf, f)) > 0) g_checksum_update(c, buf, (gssize)n);
  fclose(f);
  char *s = g_strdup(g_checksum_get_string(c));
  g_checksum_free(c);
  return s;
}

static gint64 file_size(const char *path) {
  GStatBuf st;
  return g_stat(path, &st) == 0 ? (gint64)st.st_size : 0;
}

// What is in `dir` taken away but the files named (a NULL-ended list), and `dir` made where it is not.
static void update_leave_only(const char *dir, const char *const *keep) {
  g_mkdir_with_parents(dir, 0700);
  GDir *d = g_dir_open(dir, 0, NULL);
  for (const char *f; d && (f = g_dir_read_name(d));) {
    int kept = 0;
    for (const char *const *k = keep; *k && !kept; k++) kept = !strcmp(f, *k);
    if (kept) continue;
    char *p = g_build_filename(dir, f, NULL);
    char *argv[] = {"rm", "-rf", p, NULL};
    g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL, NULL, NULL);
    g_free(p);
  }
  if (d) g_dir_close(d);
}

static char *update_get(const char *dir, const char *url, const char *sha256, gint64 size, const char *name, char **why);

// The release downloaded whole into `dir` (what is there from before kept only if it is the part of this one), checked
// against its SHA-256: its path, or NULL and why not.
static char *update_download(const char *dir, const char *url, const char *sha256, gint64 size, const char *name,
                             char **why) {
  char *part = g_strconcat(name, ".part", NULL);
  const char *keep[] = {name, part, NULL};
  update_leave_only(dir, keep);
  g_free(part);
  return update_get(dir, url, sha256, size, name, why);
}

// `name` downloaded into `dir` (its bytes so far in `<name>.part`; the file there already taken where its SHA-256 is
// the one asked for), checked against its SHA-256: its path, or NULL and why not.
static char *update_get(const char *dir, const char *url, const char *sha256, gint64 size, const char *name, char **why) {
  char *tgz = g_build_filename(dir, name, NULL), *part = g_strconcat(tgz, ".part", NULL);
  if (g_file_test(tgz, G_FILE_TEST_EXISTS)) {
    char *got = update_sha256(tgz);
    int same = !g_ascii_strcasecmp(got, sha256);
    g_free(got);
    if (same) {
      g_free(part);
      return tgz;
    }
    g_unlink(tgz);
  }
  if (size > 0 && file_size(part) > size) g_unlink(part);
  // how far from the first: what an earlier try kept (0 none), not "not known" till the first bytes come
  if (size > 0) update_say("downloading", (int)(file_size(part) * 100 / size), NULL);
  // tries in a row that got no further before it gives up (pauses of 1, 2, 4, 8, 16 s between them)
  // Bytes that are not the feed's (more than its size, another SHA-256) are never a cut connection: never "retrying".
  // They are asked once more whole (every ask says no-cache: past a copy a cache kept of a file put again under its
  // name, FB-138), then given up as "mismatch", what the app tells as such.
  const int retries = 6;
  int failures = 0, fresh = 0;
  char *got = NULL;
  for (;;) {
    gint64 before = file_size(part);
    int retry = 0;
    g_clear_pointer(why, g_free);
    if (update_fetch(url, part, size, &retry, why)) {
      got = update_sha256(part);
      if (!g_ascii_strcasecmp(got, sha256)) break;
      g_clear_pointer(&got, g_free);
      g_free(*why);
      *why = g_strdup("its SHA-256 is not the feed's");
      retry = 2;
    }
    if (retry == 2) {
      char *said = g_strdup_printf("%s: not the feed's file: %s%s", url, *why, fresh ? "" : "; asked again whole");
      update_log(said);
      g_free(said);
      g_unlink(part);
      if (fresh) {
        g_free(*why);
        *why = g_strdup("mismatch");
        goto fail;
      }
      fresh = 1;
      update_say("downloading", 0, NULL);
      continue;
    }
    if (!retry) goto fail;
    if (file_size(part) > before) failures = 0;
    if (++failures >= retries) goto fail;
    update_say("retrying", update_percent, NULL);
    g_usleep((gulong)(1 << (failures - 1)) * G_USEC_PER_SEC);
    update_say("downloading", update_percent, NULL);
  }
  if (g_rename(part, tgz) != 0) {
    g_unlink(part);
    g_free(got);
    g_free(*why);
    *why = g_strdup("incomplete");
    goto fail;
  }
  char *said = g_strdup_printf("%s downloaded, sha256 %s as the feed says", name, got);
  update_log(said);
  g_free(said), g_free(got), g_free(part);
  return tgz;
fail:
  g_free(part), g_free(tgz);
  return NULL;
}

// One of the installed folder's files for the delta (update_delta.h's ud_read_fn): its bytes (malloc's), or NULL.
static unsigned char *update_old_file(void *root, const char *rel, size_t *size) {
  char *path = g_build_filename((const char *)root, rel, NULL);
  FILE *f = fopen(path, "rb");
  g_free(path);
  if (!f) return NULL;
  unsigned char *b = NULL;
  off_t n = fseeko(f, 0, SEEK_END) == 0 ? ftello(f) : -1;
  if (n >= 0 && fseeko(f, 0, SEEK_SET) == 0 && (b = malloc(n ? (size_t)n : 1)) && fread(b, 1, (size_t)n, f) != (size_t)n) {
    free(b);
    b = NULL;
  }
  fclose(f);
  if (b) *size = (size_t)n;
  return b;
}

static int update_made_bytes(void *out, const unsigned char *b, size_t n) { return fwrite(b, 1, n, (FILE *)out) == n; }

// The release's raw tar made from the delta the core says (`json`: url, sha256, size, makes_sha256, makes_size) and the
// installed folder, in `dir` beside what update_download keeps: its path, or NULL and why not (NULL and no why: the
// archive is here already, the delta not wanted).
static char *update_by_delta(const char *dir, const char *json, const char *name, char **out_sha, char **why) {
  *out_sha = NULL;
  const char *p = json;
  jv d;
  char *out = NULL;
  if (!jparse(&p, &d, 0) || d.kind != 'o') {
    jv_free(&d);
    *why = g_strdup("not a delta this host takes (JSON)");
    return NULL;
  }
  const char *url = jtext(&d, "url"), *sha256 = jtext(&d, "sha256"), *makes = jtext(&d, "makes_sha256");
  gint64 size = (gint64)jnum(&d, "size", 0), made_size = (gint64)jnum(&d, "makes_size", 0);
  char *delta = g_strconcat(name, ".delta", NULL), *delta_part = g_strconcat(name, ".delta.part", NULL);
  char *made = g_strconcat(name, ".raw", NULL), *part = g_strconcat(name, ".part", NULL);
  char *tgz = g_build_filename(dir, name, NULL), *path = g_build_filename(dir, made, NULL), *got = NULL;
  char *made_part = g_strconcat(path, ".part", NULL), *root = g_path_get_dirname(own_exe);
  const char *keep[] = {name, part, delta, delta_part, made, NULL};
  if (!*url || strlen(sha256) != 64 || strlen(makes) != 64 || size <= 0 || made_size <= 0) {
    *why = g_strdup("not a delta this host takes");
    goto end;
  }
  update_leave_only(dir, keep);
  if (g_file_test(tgz, G_FILE_TEST_EXISTS)) goto end;
  if (g_file_test(path, G_FILE_TEST_EXISTS)) {
    char *sum = update_sha256(path);
    int same = !g_ascii_strcasecmp(sum, makes);
    g_free(sum);
    if (same) {
      char *said = g_strdup_printf("%s made before, sha256 %s as the feed says", made, makes);
      update_log(said);
      g_free(said);
      *out_sha = g_strdup(makes);
      out = g_strdup(path);
      goto end;
    }
    g_unlink(path);
  }
  got = update_get(dir, url, sha256, size, delta, why);
  if (!got) {
    char *dp = g_build_filename(dir, delta_part, NULL), *w = *why;
    g_unlink(dp);
    g_free(dp);
    *why = g_strdup_printf("not downloaded (%s)", w ? w : "failed");
    g_free(w);
    goto end;
  }
  gchar *bytes = NULL;
  gsize n = 0;
  const char *e = NULL;
  FILE *f = NULL;
  if (!g_file_get_contents(got, &bytes, &n, NULL)) e = "not read";
  else if (!(f = fopen(made_part, "wb"))) e = "can't write the made tar";
  else e = ud_apply((const unsigned char *)bytes, n, update_old_file, root, update_made_bytes, f, (uint64_t)made_size);
  if (f && fclose(f) != 0 && !e) e = "the made package could not be written";
  g_free(bytes);
  g_unlink(got);
  char *sum = e ? NULL : update_sha256(made_part);
  if (!e && file_size(made_part) != made_size) e = "the made tar is not the size the feed says";
  else if (!e && g_ascii_strcasecmp(sum, makes) != 0) e = "the made tar is not the one the feed says (SHA-256)";
  if (!e && g_rename(made_part, path) != 0) e = "the made tar not kept";
  if (e) {
    g_unlink(made_part);
    *why = g_strdup(e);
  } else {
    char *said = g_strdup_printf("%s made from a delta of %" G_GINT64_FORMAT " bytes, sha256 %s as the feed says", made, size, sum);
    update_log(said);
    g_free(said);
    *out_sha = g_strdup(makes);
    out = g_strdup(path);
  }
  g_free(sum);
end:
  jv_free(&d);
  g_free(delta), g_free(delta_part), g_free(made), g_free(part), g_free(tgz), g_free(path), g_free(got);
  g_free(made_part), g_free(root);
  return out;
}

// this machine's architecture as a release names it
static const char *own_arch(void) {
  struct utsname u;
  if (uname(&u) != 0) return "";
  if (!strcmp(u.machine, "x86_64")) return "x64";
  if (!strcmp(u.machine, "aarch64")) return "arm64";
  return "";
}

// whether a release by its name is for this machine (invar-app-<n>-<x64|arm64>-linux.tar.gz)
static int update_for_here(const char *name) {
  char *arch = g_strdup_printf("-%s-linux.", own_arch());
  int here = *own_arch() && strstr(name, arch) != NULL;
  g_free(arch);
  return here;
}

// The install, by a process of its own that needs nothing of the app's: the archive (gzipped as released, or the tar a
// delta made) checked against its SHA-256, unpacked into a folder of this run's own, checked to be this app's newer
// build and none quarantined, and its installer run. The archive is taken away once it is in place, or where it is not
// the one checked before. What it does goes to update.log; how it ended is its status (update_install_why).
// $1 the archive, $2 its SHA-256 (lower case), $3 the program's name, $4 the build installed, $5 update_bad_builds,
// $6 the lock's descriptor, let go of at the end for whatever the installer left running too (flock, util-linux's; where
// there is none it goes with the last that has it).
static const char update_install_script[] =
    "say() { echo \"$(date -Iseconds) $1\"; }\n"
    "end() { say \"not installed: $2\"; exit \"$1\"; }\n"
    "dir=${1%/*} stage=\n"
    "trap '[ -z \"$stage\" ] || rm -rf \"$stage\"; flock -u \"$6\" 2>/dev/null' EXIT\n"
    // (what a run ended before its end left: the lock says no other is under way)
    "rm -rf \"$dir/stage\" \"$dir\"/stage.*\n"
    "sum=$(sha256sum < \"$1\") || end 16 'the archive could not be read'\n"
    "[ \"${sum%% *}\" = \"$2\" ] || { rm -f \"$1\"; end 10 'archive changed before apply (SHA-256)'; }\n"
    "stage=$(mktemp -d \"$dir/stage.XXXXXX\") || end 16 'no folder to unpack into'\n"
    // (-xf: GNU tar and bsdtar both find a gzipped archive gzipped as they read it)
    "tar -xf \"$1\" -C \"$stage\" || end 11 'incomplete'\n"
    // its one folder (invar-app/)
    "for folder in \"$stage\"/*; do break; done\n"
    "[ -f \"$folder/$3\" ] && [ -x \"$folder/$3\" ] && [ -f \"$folder/install.sh\" ] ||\n"
    "  end 12 \"not this app (no $3 and install.sh in it)\"\n"
    "version=$(cat \"$folder/VERSION\") build=\n"
    "case $version in *.*) build=${version##*.} build=${build%%[!0-9]*};; esac\n"
    "[ \"${build:-0}\" -gt \"$4\" ] || end 13 \"$version is not newer than build $4\"\n"
    "case $5 in *\",$build,\"*) end 14 \"build $build was quarantined after a previous failed update\";; esac\n"
    "(cd \"$folder\" && exec sh \"$folder/install.sh\") || end 15 \"its installer failed ($?)\"\n"
    "rm -f \"$1\"\n"
    "say \"build $build is in place\"\n";

// Why an install did not come to its end, by the status it ended with: NULL, it did.
static const char *update_install_why(int status) {
  if (!WIFEXITED(status)) return "the install was ended";
  switch (WEXITSTATUS(status)) {
    case 0: return NULL;
    case 10: return "archive changed before apply (SHA-256)";
    case 11: return "incomplete";
    case 12: return "not this app";
    case 13: return "not newer";
    case 14: return "quarantined after a previous failed update";
    case 15: return "its installer failed";
    default: return "the install failed";
  }
}

typedef struct {
  int lock, log;
} update_install_fds;

// (between fork and exec: only what is safe there. A session of its own: no signal to the app's group or terminal
// reaches it. GLib marked every descriptor but the standard ones to be closed; the lock alone is kept)
static void update_install_setup(gpointer p) {
  const update_install_fds *f = p;
  setsid();
  if (f->log >= 0) dup2(f->log, 1), dup2(f->log, 2);
  fcntl(f->lock, F_SETFD, 0);
}

// The install started, with the lock taken for it (update_lock_take), which is let go here either way: its process, 0
// where it could not be started.
static GPid update_install_start(const char *tgz, const char *want_sha256, int lock) {
  char current[16], held[16], *want = g_ascii_strdown(want_sha256 ? want_sha256 : "", -1), *bad = update_bad_builds();
  char *exe = g_path_get_basename(own_exe), *log = update_dir("update.log");
  snprintf(current, sizeof current, "%d", (int)mb_host_app_version());
  update_install_fds f = {lock, open(log, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600)};
  snprintf(held, sizeof held, "%d", lock);
  char *argv[] = {"/bin/sh", "-c",    (char *)update_install_script, "update", (char *)tgz, want, exe,
                  current,   bad,     held, NULL};
  GPid pid = 0;
  GError *e = NULL;
  if (!g_spawn_async("/", argv, NULL,
                     G_SPAWN_DO_NOT_REAP_CHILD | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
                     update_install_setup, &f, &pid, &e)) {
    pid = 0;
    update_log(e ? e->message : "the install was not started");
  }
  g_clear_error(&e);
  if (f.log >= 0) close(f.log);
  close(lock);
  g_free(want), g_free(bad), g_free(exe), g_free(log);
  return pid;
}

typedef struct {
  char *url, *sha256, *name, *delta;  // delta: the JSON the core gave, "" none
  gint64 size;
} update_ask;

// New immutable slot staged: delegate relaunch to `<root>/*-updater launch-slot --wait-pid <pid>` so it waits
// for this process to exit cleanly, activates the new slot under 20s health-gate, and auto-rolls back on failure.
// The app or the machine on its way out meanwhile: not opened again; ready still, in place already, for the person
// where the quit or the shutdown is called off.
static gboolean update_again(gpointer data) {
  (void)data;
  update_in_place = 1;
  if (life_leaving() || life_shutting_down) {
    update_log("in place; not opened again: the app or the system is on its way out");
    update_say("ready", -1, NULL);
    return G_SOURCE_REMOVE;
  }
  update_log("in place; opened again as this one quits");
  update_applying_now = 1;
  char *helper = update_find_helper();
  char *root = update_root_dir();
  char *sdir = update_state_dir();
  char *exe = own_exe ? g_path_get_basename(own_exe) : g_strdup("app");
  char pidbuf[32];
  snprintf(pidbuf, sizeof pidbuf, "%d", (int)getpid());
  int spawned = 0;
  char **clean_env = mb_linux_clean_spawn_env();
  if (helper && root && sdir) {
    char *argv[] = {
      helper, "launch-slot", "--root", root, "--state-dir", sdir, "--exe", exe, "--wait-pid", pidbuf, NULL,
    };
    spawned = g_spawn_async(root, argv, clean_env, G_SPAWN_DEFAULT, NULL, NULL, NULL, NULL) ? 1 : 0;
    update_log(spawned ? "handed off relaunch to slot updater" : "failed to spawn slot updater");
  } else {
    char *log = update_dir("update.log");
    char *script = g_strdup_printf("while kill -0 %s 2>/dev/null; do sleep 0.2; done; "
                                   "echo \"$(date -Iseconds) opened $0\" >> \"$1\"; exec \"$0\"",
                                   pidbuf);
    char *argv[] = {"/bin/sh", "-c", script, own_exe, log, NULL};
    spawned = g_spawn_async(NULL, argv, clean_env, G_SPAWN_DEFAULT, NULL, NULL, NULL, NULL) ? 1 : 0;
    g_free(script), g_free(log);
  }
  g_strfreev(clean_env);
  g_free(helper), g_free(root), g_free(sdir), g_free(exe);
  if (!spawned) {
    update_applying_now = 0;
    update_say("failed", -1, "could not launch updater");
    return G_SOURCE_REMOVE;
  }
  quit_now();
  return G_SOURCE_REMOVE;
}

// The app run again (@hostapi.relaunch: window op 14). What it does as relaunch_argv.h's mb_relaunch_plan says for
// this run (a window of the app's own beside the first, quitting (life_quitting), asked already, the slot updater
// started to run the app again (update_again's update_applying_now), its program and arguments had): a shell started
// now that waits for this process to be gone (up to 5 s, as Windows' waits; the GApplication's name on the session
// bus, the app's one run, let go with it) and then runs this program with its arguments but for the link it was started
// with (the first of the app's schemes among them: started_with's), and its environment but, in a run the host started
// again on software GL (INVAR_SW_FALLBACK=1), for the three it set for that (INVAR_SW_FALLBACK, LIBGL_ALWAYS_SOFTWARE,
// LP_NUM_THREADS: mb_linux_clean_spawn_env), so the run again tries the hardware first; then this one quits, after the
// handler or frame that asked. The shell inherits no descriptor but the three standard ones (GLib's spawn closes the
// rest), so nothing of this run's is held past it. 1: under way (or the slot updater does it); 0: nothing done.
static int relaunch_asked;
static gboolean relaunch_quit(gpointer data) {
  (void)data;
  quit_now();
  return G_SOURCE_REMOVE;
}
static int relaunch(void) {
  gchar *all = NULL;
  gsize n = 0;
  int have = own_exe && g_file_get_contents("/proc/self/cmdline", &all, &n, NULL) && n > 0;
  int plan = mb_relaunch_plan(0, window_run(), life_quitting, relaunch_asked, update_applying_now, have);
  if (plan != MB_RELAUNCH_SPAWN) {
    g_free(all);
    if (plan == MB_RELAUNCH_BY_UPDATE) relaunch_asked = 1;
    return plan == MB_RELAUNCH_BY_UPDATE;
  }
  GPtrArray *args = g_ptr_array_new();
  for (gsize i = 0; i < n; i += strnlen(all + i, n - i) + 1) g_ptr_array_add(args, all + i);
  int argc = (int)args->len, drop = 0;
  for (int i = 1; i < argc && !drop; i++)
    if (app_link(g_ptr_array_index(args, i))) drop = i;
  const char **kept = g_new0(const char *, argc + 1);
  int kn = mb_relaunch_argv((char *const *)args->pdata, argc, drop, kept);
  char script[512];
  int ok = kn > 0 && mb_relaunch_wait_script(script, sizeof script, (long)getpid(), 100, 0);
  // (the shell, its words, the program, the program's arguments after its own name, and the end)
  const char **sh = g_new0(const char *, (kn > 0 ? kn : 1) + 4);
  sh[0] = "/bin/sh", sh[1] = "-c", sh[2] = script, sh[3] = own_exe;
  for (int i = 1; i < kn; i++) sh[3 + i] = kept[i];
  char **clean_env = mb_linux_clean_spawn_env();
  GError *e = NULL;
  ok = ok && g_spawn_async(NULL, (char **)sh, clean_env, G_SPAWN_DEFAULT, NULL, NULL, NULL, &e);
  fprintf(stdout, "linux: relaunch: %s%s\n", ok ? "started, this one quits" : "not started: ",
          ok ? "" : (e ? e->message : "?"));
  fflush(stdout);
  g_clear_error(&e);
  g_strfreev(clean_env);
  g_free(sh);
  g_free(kept);
  g_ptr_array_free(args, TRUE);
  g_free(all);
  if (!ok) return 0;
  relaunch_asked = 1;
  g_idle_add(relaunch_quit, NULL);
  return 1;
}

typedef struct {
  char *tgz;
  char *sha256;
} update_ready_item;

// An app with no slots begins to wait for its install. Its loop runs no more: whatever took SIGTERM on it would hold up a
// log out or a shutdown, so that ends it at once again (the install, a session of its own, goes on).
static void update_stay_begin(void) {
  signal(SIGTERM, SIG_DFL);
  closing_hold();
  life_out_of_sight();
}

// The install waited for, CLOSING_WAIT_MS at most: `pid`, or 0 the one update_install_wait waits for.
static void update_stay(GPid pid) {
  gint64 until = g_get_monotonic_time() + (gint64)CLOSING_WAIT_MS * 1000;
  while (pid ? waitpid(pid, NULL, WNOHANG) == 0 : !g_atomic_int_get(&update_install_over)) {
    if (g_get_monotonic_time() >= until) {
      update_log("the install has not ended: not waited for any longer, it goes on by itself");
      return;
    }
    g_usleep(20 * 1000);
  }
}

// The app quits (called explicitly on a clean quit, NEVER from `atexit()`) with an update ready: its install is started
// and goes on by itself (update_install_start), nothing waited for; it registers the new immutable slot via `install.sh`
// without touching the running slot, and the next launch via the slot launcher activates it under full watchdog +
// auto-rollback. One under way already (`installing`) goes on the same, and the app is not opened again: update_again
// is this thread's, which does not come back from here. An app with no slots has its very folder replaced: it is out of
// sight at once, but gone only once the install has ended (or CLOSING_WAIT_MS have passed), and one opened again meanwhile waits for that
// (linux_closing.h). None is started as the machine goes down (it would be ended
// midway), nor beside another's: the archive is kept, and found again by the next run.
static void update_on_quit(void) {
  if (update_applying_now || update_is_child_window()) return;
  int stay = !linux_in_slot(own_exe);
  if (!strcmp(update_phase, "installing")) {
    update_log("the install goes on as this one quits");
    if (stay) {
      life_quitting = 1;
      update_stay_begin();
      update_stay(0);
    }
    return;
  }
  if (!update_ready || update_in_place || strcmp(update_phase, "ready")) return;
  if (life_shutting_down) {
    update_log("not installed as this one quits: the system is on its way down");
    return;
  }
  int lock = update_lock_take();
  if (lock < 0) {
    update_log("not installed as this one quits: another install is under way");
    return;
  }
  if (stay) update_stay_begin();
  GPid pid = update_install_start(update_ready, update_ready_sha256, lock);
  if (!pid) return;
  update_log(stay ? "the install is started, waited for out of sight: it replaces this one's folder"
                  : "the install is started as this one quits");
  g_clear_pointer(&update_ready, g_free);
  g_clear_pointer(&update_ready_sha256, g_free);
  if (stay) update_stay(pid);
}

// the archive downloaded and checked: kept as ready (on the main thread, where it is read)
static gboolean update_readied(gpointer p) {
  update_ready_item *it = p;
  g_free(update_ready);
  g_free(update_ready_sha256);
  update_ready = it->tgz;
  update_ready_sha256 = it->sha256;
  g_free(it);
  return G_SOURCE_REMOVE;
}

// The lock for a download: waited for while an install the run before this one left is under way (seconds).
#ifndef UPDATE_LOCK_WAIT_MS
#define UPDATE_LOCK_WAIT_MS 60000
#endif
static int update_lock_wait(void) {
  gint64 until = g_get_monotonic_time() + (gint64)UPDATE_LOCK_WAIT_MS * 1000;
  int lock;
  while ((lock = update_lock_take()) == -1 && g_get_monotonic_time() < until) g_usleep(200 * 1000);
  return lock;
}

static gpointer update_work(gpointer data) {
  update_ask *a = data;
  char *dir = update_dir("updates"), *why = NULL, *tgz = NULL, *ready_sha = NULL;
  int lock = -1;
  // (another machine's not downloaded at all)
  if (!update_for_here(a->name)) {
    why = g_strdup_printf("another machine's (%s)", a->name);
  } else if ((lock = update_lock_wait()) == -1) {
    // (no failure: there is none yet, and the app's next look asks again)
    update_log("another install is under way: not downloaded yet");
    update_say("idle", -1, NULL);
    goto end;
  } else if (lock < 0) {
    why = g_strdup("the updater's folder can't be locked");
  } else {
    // the delta first, where there is one: on any trouble, said and left for the archive downloaded whole
    if (*a->delta) {
      tgz = update_by_delta(dir, a->delta, a->name, &ready_sha, &why);
      if (why) {
        char *said = g_strdup_printf("delta not used: %s", why);
        update_log(said);
        g_free(said);
        g_clear_pointer(&why, g_free);
      }
    }
    if (!tgz) {
      g_clear_pointer(&ready_sha, g_free);
      tgz = update_download(dir, a->url, a->sha256, a->size, a->name, &why);
      if (tgz) ready_sha = g_strdup(a->sha256);
    }
  }
  // (let go before it is said ready: installing it takes the lock)
  if (lock >= 0) close(lock);
  if (why) {
    char *said = g_strdup_printf("failed: %s", why);
    update_log(said);
    g_free(said);
    update_say("failed", -1, why);
    g_free(tgz), g_free(ready_sha);
  } else {
    char *said = g_strdup_printf("%s ready", tgz);
    update_log(said);
    g_free(said);
    update_ready_item *it = g_new0(update_ready_item, 1);
    it->tgz = tgz;
    it->sha256 = ready_sha;
    g_main_context_invoke(NULL, update_readied, it);
    update_say("ready", -1, NULL);
  }
end:
  g_free(why), g_free(dir);
  g_free(a->url), g_free(a->sha256), g_free(a->name), g_free(a->delta), g_free(a);
  return NULL;
}

void mb_host_update_fetch(moonbit_string_t url, moonbit_string_t sha256, double size, moonbit_string_t name, int32_t now,
                          moonbit_string_t delta) {
  // (no network here is told apart as costing more: `now` only says the person asked)
  if (update_working || mb_host_app_version() <= 0) return;
  update_ask *a = g_new0(update_ask, 1);
  char *n = utf8(name);
  a->url = utf8(url), a->sha256 = utf8(sha256), a->name = g_path_get_basename(n), a->size = (gint64)size;
  a->delta = utf8(delta);
  g_free(n);
  // Skip builds quarantined in `state.json["badBuilds"]` before downloading to prevent crash loops.
  long long hinted = update_build_from_filename(a->name);
  if (hinted > 0 && update_is_bad_build(hinted)) {
    char *msg = g_strdup_printf("skipping fetch of %s: build %lld was quarantined after a previous failed update",
                                a->name, hinted);
    update_log(msg);
    g_free(msg);
    // (a check of its own stays quiet; the person's press is told why, never a key that does nothing)
    if (now) {
      g_free(update_file);
      update_file = g_strdup(a->name);
      update_say("failed", -1, "quarantined");
    }
    g_free(a->url), g_free(a->sha256), g_free(a->name), g_free(a->delta), g_free(a);
    return;
  }
  // (ready already, or being put in place)
  if (update_file && !strcmp(update_file, a->name) && (!strcmp(update_phase, "ready") || !strcmp(update_phase, "installing"))) {
    g_free(a->url), g_free(a->sha256), g_free(a->name), g_free(a->delta), g_free(a);
    return;
  }
  g_free(update_file);
  update_file = g_strdup(a->name);
  g_free(update_ready);
  update_ready = NULL;
  g_free(update_ready_sha256);
  update_ready_sha256 = NULL;
  update_in_place = 0;
  update_working = 1;
  update_phase = "downloading";
  update_percent = -1;
  g_free(update_error);
  update_error = g_strdup("");
  update_told = 0;
  schedule();
  away_frame_soon();  // (built while no window is on the screen too: away_frame)
  g_thread_unref(g_thread_new("update", update_work, a));
}

// (main thread: what was ready is no more)
static gboolean update_unready(gpointer p) {
  (void)p;
  g_clear_pointer(&update_ready, g_free);
  g_clear_pointer(&update_ready_sha256, g_free);
  return G_SOURCE_REMOVE;
}

// the install's process waited for: in place, the app opened again as this one quits
static gpointer update_install_wait(gpointer p) {
  GPid pid = (GPid)GPOINTER_TO_INT(p);
  int status = -1, r;
  while ((r = waitpid(pid, &status, 0)) < 0 && errno == EINTR) {}
  g_atomic_int_set(&update_install_over, 1);
  const char *why = r == pid ? update_install_why(status) : "the install failed";
  if (why) {
    char *said = g_strdup_printf("failed: %s", why);
    update_log(said);
    g_free(said);
    g_main_context_invoke(NULL, update_unready, NULL);
    update_say("failed", -1, why);
  } else {
    g_main_context_invoke(NULL, update_again, NULL);
  }
  return NULL;
}

// The update put in place now and the app opened again. Its install is the very one a quit starts: the app closed
// meanwhile, it goes on, and the app stays closed (update_on_quit).
void mb_host_update_apply(moonbit_string_t said) {
  (void)said;  // (opened again here: nothing to say)
  if (!update_ready || strcmp(update_phase, "ready") || life_leaving() || life_shutting_down) return;
  // (installed already, the quit or the shutdown it was left for called off)
  if (update_in_place) {
    update_again(NULL);
    return;
  }
  int lock = update_lock_take();
  if (lock == -1) {
    update_log("another install is under way: still ready, not applied");
    return;
  }
  GPid pid = lock >= 0 ? update_install_start(update_ready, update_ready_sha256, lock) : 0;
  if (!pid) {
    update_say("failed", -1, "the install was not started");
    return;
  }
  g_atomic_int_set(&update_install_over, 0);
  update_working = 1;
  update_phase = "installing";
  update_percent = -1;
  update_told = 0;
  schedule();
  away_frame_soon();  // (built while no window is on the screen too: away_frame)
  g_thread_unref(g_thread_new("update", update_install_wait, GINT_TO_POINTER((int)pid)));
}

moonbit_string_t mb_host_update_state(void) {
  if (mb_host_app_version() <= 0) return moonbit_make_string_raw(0);
  GString *b = g_string_new(NULL);
  g_string_printf(b, "{\"phase\":\"%s\",\"percent\":%d,\"error\":\"", update_phase, update_percent);
  json_put(b, update_error ? update_error : "");
  g_string_append(b, "\",\"file\":\"");
  json_put(b, update_file ? update_file : "");
  g_string_append(b, "\"}");
  moonbit_string_t s = mstr(b->str);
  g_string_free(b, TRUE);
  return s;
}
