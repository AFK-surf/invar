// Standalone C11 unit & OS fault-injection test for `updater_sys`.
// Exercises exclusive locks, atomic durable writes, streaming SHA-256, rotating logs,
// process spawn/wait, and (on macOS) APFS RENAME_SWAP + bundle verification + quarantine strip.
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include "updater_sys.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <signal.h>
#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <sys/xattr.h>
#endif
#include <sys/stat.h>
#include <unistd.h>

static volatile sig_atomic_t g_test_usr2_seen = 0;

static void test_usr2_handler(int sig) {
  if (sig == SIGUSR2) g_test_usr2_seen = 1;
}
#else
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef struct {
  const char *lock_path;
  const char *mutex_prefix;
  int64_t result;
} WinTryLockArg;

static DWORD WINAPI win_try_lock_thread(LPVOID p) {
  WinTryLockArg *a = (WinTryLockArg *)p;
  a->result = up_lock_try(a->lock_path, a->mutex_prefix);
  if (a->result > 0) up_lock_release(a->result);
  return 0;
}

typedef struct {
  wchar_t dir[MAX_PATH];
  HANDLE ready;
  DWORD hold_ms;
} WinHoldDirArg;

static DWORD WINAPI win_hold_dir_thread(LPVOID p) {
  WinHoldDirArg *a = (WinHoldDirArg *)p;
  HANDLE h = CreateFileW(a->dir, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                         NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  SetEvent(a->ready);
  Sleep(a->hold_ms);
  if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
  return 0;
}

// One file written by several threads at once: how many of the writes failed.
typedef struct {
  const char *path;
  volatile LONG failed;
} WinWritesArg;

static DWORD WINAPI win_writes_thread(LPVOID p) {
  WinWritesArg *a = (WinWritesArg *)p;
  for (int i = 0; i < 25; i++)
    if (up_write_file_atomic(a->path, "same", 4, 10000) != 0) InterlockedIncrement(&a->failed);
  return 0;
}

static int64_t win_try_lock_elsewhere(const char *lock_path, const char *mutex_prefix) {
  WinTryLockArg a = { lock_path, mutex_prefix, -1 };
  HANDLE th = CreateThread(NULL, 0, win_try_lock_thread, &a, 0, NULL);
  if (!th) return -1;
  WaitForSingleObject(th, 5000);
  CloseHandle(th);
  return a.result;
}

typedef struct {
  wchar_t pipe_name[128];
  HANDLE ready;
  HANDLE done;
  DWORD buf_size;
  DWORD conn_ok;
  DWORD conn_err;
  DWORD read_err;
  char received[256];
  DWORD got_len;
} WinPipeServerArg;

static DWORD WINAPI win_pipe_server_thread(LPVOID p) {
  WinPipeServerArg *a = (WinPipeServerArg *)p;
  DWORD bufsz = a->buf_size > 0 ? a->buf_size : 4096;
  HANDLE h = CreateNamedPipeW(
      a->pipe_name,
      PIPE_ACCESS_INBOUND,
      PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
      1,
      bufsz,
      bufsz,
      0,
      NULL);
  if (h == INVALID_HANDLE_VALUE) {
    a->conn_err = GetLastError();
    SetEvent(a->ready);
    return 1;
  }
  SetEvent(a->ready);
  BOOL conn = ConnectNamedPipe(h, NULL);
  DWORD cg = conn ? 0 : GetLastError();
  a->conn_err = cg;
  // Without FlushFileBuffers on the client, a fast write+CloseHandle can finish before
  // ConnectNamedPipe runs, returning ERROR_NO_DATA while queued bytes remain readable.
  if (conn || cg == ERROR_PIPE_CONNECTED || cg == ERROR_NO_DATA) {
    a->conn_ok = 1;
    if (a->done) {
      WaitForSingleObject(a->done, 5000);
    } else {
      DWORD total = 0;
      while (total < (DWORD)sizeof(a->received)) {
        DWORD rd = 0;
        if (!ReadFile(h, a->received + total, (DWORD)(sizeof(a->received) - total), &rd, NULL)) {
          a->read_err = GetLastError();
          break;
        }
        if (rd == 0) break;
        total += rd;
      }
      a->got_len = total;
    }
  }
  DisconnectNamedPipe(h);
  CloseHandle(h);
  return 0;
}
#endif

static void check(int cond, const char *msg) {
  if (!cond) {
    fprintf(stderr, "FAIL: %s\n", msg);
    exit(1);
  }
}

#ifdef __APPLE__
static void check_err(int cond, const char *msg, const char *err) {
  if (!cond) {
    fprintf(stderr, "FAIL: %s (err=%s)\n", msg, (err && err[0]) ? err : "<empty>");
    exit(1);
  }
}
#endif

#ifdef __APPLE__
// Opens an app of the program `source` (its page `open-case-mark` altered after it was signed where `broken`, which the
// kernel kills as it starts): it does not run, and `want_end` is how it was seen to end.
static void mac_open_case(const char *root, const char *name, const char *source, int broken, int64_t want_end) {
  char app[1024], cmd[4096], src[1100], plist[1100], text[1024];
  snprintf(app, sizeof app, "%s/%s.app", root, name);
  snprintf(cmd, sizeof cmd, "mkdir -p '%s/Contents/MacOS'", app);
  check(system(cmd) == 0, "open case: bundle made");
  snprintf(src, sizeof src, "%s/%s.c", root, name);
  check(up_write_file_atomic(src, source, (int64_t)strlen(source), 0) == 0, "open case: source written");
  snprintf(plist, sizeof plist, "%s/Contents/Info.plist", app);
  snprintf(text, sizeof text,
           "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
           "<key>CFBundleIdentifier</key><string>dev.invar.opencase.%s</string>"
           "<key>CFBundleExecutable</key><string>x</string>"
           "<key>CFBundlePackageType</key><string>APPL</string></dict></plist>\n", name);
  check(up_write_file_atomic(plist, text, (int64_t)strlen(text), 0) == 0, "open case: plist written");
  snprintf(cmd, sizeof cmd,
           "cc '%s' -o '%s/Contents/MacOS/x' && codesign -f -s - '%s' 2>/dev/null%s", src, app, app,
           broken ? " && perl -pi -e 's/open-case-mark/open-case-mork/' \"$BIN\"" : "");
  char bin[1200];
  snprintf(bin, sizeof bin, "%s/Contents/MacOS/x", app);
  setenv("BIN", bin, 1);
  check(system(cmd) == 0, "open case: program built and signed");
  char err[256] = "";
  int64_t end = -2;
  int64_t pid = up_mac_open_app(app, "", 0, "", NULL, 20000, &end, err, sizeof err);
  if (end > 0) end &= ~(int64_t)0x80;  // (set where the machine keeps core dumps)
  if (pid >= 0 || end != want_end) {
    fprintf(stderr, "open case %s: pid=%lld end=%lld (wanted %lld) err=%s\n", name, (long long)pid, (long long)end,
            (long long)want_end, err);
  }
  check(pid < 0 && end == want_end, "open case: how the app ended is told");
  up_mac_ls_unregister(app);
}

static void mac_set_mtime_sec(const char *path, time_t sec) {
  struct timespec ts[2] = {{sec, 0}, {sec, 0}};
  check(utimensat(AT_FDCWD, path, ts, AT_SYMLINK_NOFOLLOW) == 0, "set mtime on test path");
}

static void mac_build_receipt_bundle(const char *bundle_path, const char *root, const char *tag, const char *receipt_path) {
  char cmd[4096], src[1100], plist[1100], code[1024], text[1024];
  snprintf(cmd, sizeof cmd, "mkdir -p '%s/Contents/MacOS'", bundle_path);
  check(system(cmd) == 0, "swap-mtime: mkdir bundle");
  snprintf(src, sizeof src, "%s/swap_mtime_%s.c", root, tag);
  snprintf(code, sizeof code,
           "#include <stdio.h>\n"
           "int main(void) {\n"
           "  FILE *f = fopen(\"%s\", \"w\");\n"
           "  if (f) { fputs(\"%s\", f); fclose(f); }\n"
           "  return 0;\n"
           "}\n",
           receipt_path, tag);
  check(up_write_file_atomic(src, code, (int64_t)strlen(code), 0) == 0, "swap-mtime: write source");
  snprintf(plist, sizeof plist, "%s/Contents/Info.plist", bundle_path);
  snprintf(text, sizeof text,
           "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
           "<key>CFBundleIdentifier</key><string>dev.invar.opencase.swapmtime</string>"
           "<key>CFBundleVersion</key><string>%s</string>"
           "<key>CFBundleExecutable</key><string>x</string>"
           "<key>CFBundlePackageType</key><string>APPL</string></dict></plist>\n",
           tag);
  check(up_write_file_atomic(plist, text, (int64_t)strlen(text), 0) == 0, "swap-mtime: write plist");
  snprintf(cmd, sizeof cmd, "cc '%s' -o '%s/Contents/MacOS/x' && codesign -f -s - '%s' 2>/dev/null",
           src, bundle_path, bundle_path);
  check(system(cmd) == 0, "swap-mtime: build and sign bundle");
}

static void mac_launch_and_check_receipt(const char *app, const char *receipt_path, const char *want_tag) {
  (void)unlink(receipt_path);
  char err[256] = "";
  int64_t end = -2;
  int64_t pid = up_mac_open_app(app, "", 0, "", NULL, 15000, &end, err, sizeof err);
  if (pid > 0) (void)up_wait_pid_gone(pid, 5000);
  if (end > 0) end &= ~(int64_t)0x80;
  int64_t rlen = 0;
  char *got = NULL;
  for (int i = 0; i < 40; i++) {
    got = up_read_file(receipt_path, &rlen);
    if (got && rlen > 0) break;
    up_free(got);
    got = NULL;
    up_sleep_ms(25);
  }
  int ok = (end != 9) && got != NULL && strcmp(got, want_tag) == 0;
  if (!ok) {
    fprintf(stderr, "swap-mtime launch want=%s got=%s pid=%lld end=%lld err=%s\n",
            want_tag, got ? got : "<none>", (long long)pid, (long long)end, err);
  }
  up_free(got);
  check(ok, "swap-mtime: replaced app launches cleanly without Launch Constraint Violation");
}

// Reproduces LaunchServices stale AppRecord / Launch Constraint Violation when consecutive builds share
// an identical deterministic archive timestamp (DOS epoch 1980-01-01 = 315561600) or swap within the same second.
static void mac_swap_same_mtime_case(const char *root) {
  const time_t dos_epoch = 315561600;
  char target[1024], staged[1024], receipt[1024], non_app[1024], err[256] = "";
  snprintf(target, sizeof target, "%s/SwapMtime.app", root);
  snprintf(staged, sizeof staged, "%s/next.bundle", root);
  snprintf(receipt, sizeof receipt, "%s/swap_mtime.receipt", root);
  snprintf(non_app, sizeof non_app, "%s/plain.bundle", root);

  mac_build_receipt_bundle(target, root, "100", receipt);
  mac_build_receipt_bundle(staged, root, "101", receipt);
  mac_set_mtime_sec(target, dos_epoch);
  mac_set_mtime_sec(staged, dos_epoch);

  // 1. Launch build 100 so LaunchServices caches SwapMtime.app with mtime=1980-01-01.
  mac_launch_and_check_receipt(target, receipt, "100");

  // 2. Forward swap build 101 into target: target mtime must advance while displaced `next.bundle` stays untouched.
  check_err(up_atomic_swap(target, staged, err, sizeof err) == 0, "swap-mtime: forward atomic_swap", err);
  struct stat st_t, st_s;
  check(lstat(target, &st_t) == 0 && st_t.st_mtime != dos_epoch,
        "swap-mtime: target mtime advanced past 1980 epoch");
  check(lstat(staged, &st_s) == 0 && st_s.st_mtime == dos_epoch,
        "swap-mtime: displaced staged bundle mtime left untouched");
  time_t mtime_after_forward = st_t.st_mtime;
  mac_launch_and_check_receipt(target, receipt, "101");

  // 3. Immediate same-second rollback back to build 100: target mtime must change strictly again.
  err[0] = '\0';
  check_err(up_atomic_swap(target, staged, err, sizeof err) == 0, "swap-mtime: rollback atomic_swap", err);
  check(lstat(target, &st_t) == 0 && st_t.st_mtime != mtime_after_forward &&
            st_t.st_mtime != dos_epoch,
        "swap-mtime: rollback advances target mtime strictly past forward swap");
  mac_launch_and_check_receipt(target, receipt, "100");

  // 4. Missing-target rename restore + explicit up_mac_refresh_bundle.
  check(up_rm_rf(target) == 0, "swap-mtime: remove target to simulate missing-target recovery");
  mac_set_mtime_sec(staged, dos_epoch);
  check(up_rename(staged, target) == 0, "swap-mtime: rename staged into missing target");
  check(up_mac_refresh_bundle(target) == 1, "swap-mtime: up_mac_refresh_bundle refreshes restored .app");
  check(lstat(target, &st_t) == 0 && st_t.st_mtime != dos_epoch,
        "swap-mtime: restored target mtime advanced past 1980 epoch");
  mac_launch_and_check_receipt(target, receipt, "101");

  // 5. Non-.app directory is never touched or registered.
  check(up_mkdir_p(non_app) == 0, "swap-mtime: mkdir non-app dir");
  mac_set_mtime_sec(non_app, dos_epoch);
  check(up_mac_refresh_bundle(non_app) == 0, "swap-mtime: non-.app dir ignored by up_mac_refresh_bundle");
  check(lstat(non_app, &st_s) == 0 && st_s.st_mtime == dos_epoch,
        "swap-mtime: non-.app dir mtime unchanged");

  up_mac_ls_unregister(target);
}

// LaunchServices as `up_mac_open_app` meets it, played: it lists one process of the app until it was asked for that
// process `g_ls_left` times, and answers an open with "no error, no process", the first `g_ls_answers` with that process.
static int g_ls_pid, g_ls_left, g_ls_looks, g_ls_opens, g_ls_open_while_listed, g_ls_prompts, g_ls_new_instance;
static int g_ls_asked_for, g_ls_answers;
static id g_ls_app;

static int ls_app_pid(id self, SEL sel) {
  (void)self, (void)sel;
  return g_ls_pid;
}

static id ls_apps_of(id self, SEL sel, id bundle_id) {
  (void)self, (void)sel;
  g_ls_asked_for++;
  check(CFEqual((CFStringRef)bundle_id, CFSTR("dev.invar.opencase.ended")), "played open: asked by the app's own bundle id");
  const void *all[] = {(const void *)g_ls_app};
  CFArrayRef list = CFArrayCreate(NULL, all, g_ls_left > 0 ? 1 : 0, NULL);
  return ((id(*)(id, SEL))objc_msgSend)((id)list, sel_registerName("autorelease"));
}

static id ls_app_of_pid(id self, SEL sel, int pid) {
  (void)self, (void)sel;
  g_ls_looks++;
  if (pid != g_ls_pid || g_ls_left <= 0) return NULL;
  g_ls_left--;
  return g_ls_app;
}

static void ls_open(id self, SEL sel, id url, id cfg, void (^done)(id, id)) {
  (void)self, (void)sel, (void)url;
  g_ls_opens++;
  g_ls_open_while_listed = g_ls_left > 0;
  g_ls_prompts = ((BOOL(*)(id, SEL))objc_msgSend)(cfg, sel_registerName("promptsUserIfNeeded"));
  g_ls_new_instance = ((BOOL(*)(id, SEL))objc_msgSend)(cfg, sel_registerName("createsNewApplicationInstance"));
  done(g_ls_answers-- > 0 ? g_ls_app : NULL, NULL);
}

static void ls_ask(const char *app, int pid, int left, int answers, int64_t timeout_ms) {
  g_ls_pid = pid;
  g_ls_left = left;
  g_ls_answers = answers;
  g_ls_looks = g_ls_opens = g_ls_asked_for = 0;
  g_ls_open_while_listed = g_ls_prompts = g_ls_new_instance = -1;
  char err[256] = "";
  int64_t end = -2;
  check(up_mac_open_app(app, "", 0, "", NULL, timeout_ms, &end, err, sizeof err) < 0, "played open: told as failed");
  check(g_ls_opens == 1 + answers, "played open: asked for once, and once more after another copy's answer");
}

static void mac_open_after_end_case(const char *root) {
  char app[1024], plist[1100];
  snprintf(app, sizeof app, "%s/Ended.app", root);
  snprintf(plist, sizeof plist, "%s/Contents/Info.plist", app);
  const char *text = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
                     "<key>CFBundleIdentifier</key><string>dev.invar.opencase.ended</string></dict></plist>\n";
  check(up_write_file_atomic(plist, text, (int64_t)strlen(text), 0) == 0, "played open: plist written");

  Class fake = objc_allocateClassPair(objc_getClass("NSObject"), "UpdaterSysTestApp", 0);
  class_addMethod(fake, sel_registerName("processIdentifier"), (IMP)ls_app_pid, "i@:");
  objc_registerClassPair(fake);
  g_ls_app = class_createInstance(fake, 0);
  Class running = objc_getClass("NSRunningApplication");
  Method of_bundle = class_getClassMethod(running, sel_registerName("runningApplicationsWithBundleIdentifier:"));
  Method of_pid = class_getClassMethod(running, sel_registerName("runningApplicationWithProcessIdentifier:"));
  Method open = class_getInstanceMethod(
      objc_getClass("NSWorkspace"), sel_registerName("openApplicationAtURL:configuration:completionHandler:"));
  check(of_bundle && of_pid && open, "played open: the system's methods found");
  IMP was_bundle = method_setImplementation(of_bundle, (IMP)ls_apps_of);
  IMP was_pid = method_setImplementation(of_pid, (IMP)ls_app_of_pid);
  IMP was_open = method_setImplementation(open, (IMP)ls_open);

  pid_t ended = fork();
  if (ended == 0) _exit(0);
  check(ended > 0 && up_wait_pid_gone(ended, 20000) == 1, "played open: a process that ended");
  ls_ask(app, (int)ended, 3, 0, 20000);
  check(g_ls_open_while_listed == 0, "an app is not asked for while LaunchServices lists its process that ended");
  check(g_ls_prompts == 0, "an open that fails shows the person no dialog");
  check(g_ls_new_instance == 0, "an app is asked for as its one run");

  ls_ask(app, (int)getpid(), 3, 0, 20000);
  check(g_ls_open_while_listed == 1 && g_ls_looks == 0, "an app that runs is asked for at once");

  int64_t began = up_mono_ms();
  ls_ask(app, (int)ended, 1 << 30, 0, 400);
  check(g_ls_looks > 1, "a record LaunchServices keeps is looked at again");
  check(g_ls_open_while_listed == 1, "a record LaunchServices never drops does not keep the app from being asked for");
  int64_t took = up_mono_ms() - began;
  check(took >= 200 && took < 2000, "the wait for it is at most half of the caller's time");

  ls_ask(app, (int)ended, 1 << 30, 1, 400);
  check(g_ls_asked_for == 1 && g_ls_new_instance == 1, "a new instance is started with no second wait");

  char bare[1024];
  snprintf(bare, sizeof bare, "%s/Bare.app", root);
  check(up_mkdir_p(bare) == 0, "played open: an app with no Info.plist");
  ls_ask(bare, (int)ended, 3, 0, 20000);
  check(g_ls_asked_for == 0 && g_ls_looks == 0, "an app whose bundle id cannot be read is asked for at once");

  method_setImplementation(of_bundle, was_bundle);
  method_setImplementation(of_pid, was_pid);
  method_setImplementation(open, was_open);
}
#endif

#ifdef __APPLE__
static int marked(const char *path) { return getxattr(path, "com.apple.quarantine", NULL, 0, 0, XATTR_NOFOLLOW) >= 0; }

// An update's archive that some other program marked, unpacked as the host does (`ditto -x -k` marks each file it
// makes), with a file and a folder its owner may not write.
static void mac_strip_quarantine_case(const char *root) {
  char dir[900], cmd[6000], path[1100];
  snprintf(dir, sizeof dir, "%s/quarantine case", root);
  snprintf(cmd, sizeof cmd,
           "set -e; mkdir -p '%s/in/New.app/Contents/ro' '%s/out'; cd '%s'; echo x > in/New.app/Contents/f; "
           "echo x > in/New.app/Contents/ro/f; ln -s f in/New.app/Contents/ro/l; chmod 444 in/New.app/Contents/ro/f; "
           "chmod 555 in/New.app/Contents/ro; ditto -c -k --keepParent in/New.app a.zip; "
           "xattr -w com.apple.quarantine '0081;00000000;Test;' a.zip; ditto -x -k a.zip out",
           dir, dir, dir);
  check(system(cmd) == 0, "quarantine: a marked archive unpacked");
  static const char *const items[] = {"", "/Contents", "/Contents/f", "/Contents/ro", "/Contents/ro/f"};
  static const mode_t modes[] = {0, 0, 0, 0555, 0444};
  char app[1000];
  snprintf(app, sizeof app, "%s/out/New.app", dir);
  for (int i = 0; i < 5; i++) {
    snprintf(path, sizeof path, "%s%s", app, items[i]);
    check(marked(path), "quarantine: the archive's mark is on each file unpacked from it");
  }
  check(up_strip_quarantine(app) == 0, "quarantine: taken off, files their owner may not write too");
  for (int i = 0; i < 5; i++) {
    snprintf(path, sizeof path, "%s%s", app, items[i]);
    check(!marked(path), "quarantine: no file keeps the mark");
    struct stat st;
    check(modes[i] == 0 || (lstat(path, &st) == 0 && (st.st_mode & 07777) == modes[i]), "quarantine: a file's mode is put back");
  }

  // a file locked in the Finder keeps its mark: said, and the others are cleared all the same
  snprintf(cmd, sizeof cmd, "cd '%s' && rm -rf out/New.app 2>/dev/null; chmod -R u+w out && rm -rf out && mkdir out && "
           "ditto -x -k a.zip out && chflags uchg out/New.app/Contents/f", dir);
  check(system(cmd) == 0, "quarantine: unpacked again, one file locked");
  check(up_strip_quarantine(app) == -EPERM, "quarantine: a mark that stays is told");
  snprintf(path, sizeof path, "%s/Contents/f", app);
  check(marked(path), "quarantine: the locked file is the one that keeps it");
  snprintf(path, sizeof path, "%s/Contents/ro/f", app);
  check(!marked(path), "quarantine: the others are cleared all the same");
  snprintf(cmd, sizeof cmd, "cd '%s' && chflags nouchg out/New.app/Contents/f && chmod 0 out/New.app/Contents/ro", dir);
  check(system(cmd) == 0, "quarantine: unlocked, a folder nobody may look into");
  check(up_strip_quarantine(app) == -EACCES, "quarantine: a file that cannot be looked at is not taken for a clean one");
  // a file its owner may write but not read, marked or not: told right, and its mode put back
  snprintf(cmd, sizeof cmd, "cd '%s/out/New.app/Contents' && chmod 755 ro && xattr -w com.apple.quarantine '0081;00000000;Test;' f "
           "&& chmod 200 f ro/f && ! xattr ro/f 2>/dev/null", dir);
  check(system(cmd) == 0, "quarantine: files that may be written and not read, one marked");
  check(up_strip_quarantine(app) == 0, "quarantine: taken off a file that cannot be read, a clean one not refused");
  static const char *const unread[] = {"f", "ro/f"};
  for (int i = 0; i < 2; i++) {
    struct stat st;
    snprintf(path, sizeof path, "%s/Contents/%s", app, unread[i]);
    check(lstat(path, &st) == 0 && (st.st_mode & 07777) == 0200, "quarantine: its mode is put back too");
    check(chmod(path, 0600) == 0 && !marked(path), "quarantine: and it has no mark");
  }
  // one that can be neither read nor opened for it (locked): why is what the file says, never that there is no mark
  snprintf(cmd, sizeof cmd, "chmod 200 '%s/Contents/f' && chflags uchg '%s/Contents/f'", app, app);
  check(system(cmd) == 0, "quarantine: a file that can be neither looked at nor opened for it");
  int32_t shut = up_strip_quarantine(app);
  check(shut == -EPERM || shut == -EACCES, "quarantine: it is not taken for a clean one, nor said to have no mark");
  snprintf(cmd, sizeof cmd, "chflags nouchg '%s/Contents/f'", app);
  check(system(cmd) == 0, "quarantine: unlocked again");
  snprintf(cmd, sizeof cmd, "chmod -R u+rwx '%s'", dir);
  check(system(cmd) == 0, "quarantine: left so that it can be removed");
  check(up_strip_quarantine(app) == 0 && up_strip_quarantine(app) == 0, "quarantine: none left, none to take off");
}
#endif

int main(int argc, char **argv) {
#ifdef _WIN32
  if (argc == 2 && strcmp(argv[1], "--test-exit0") == 0) {
    return 0;
  }
  if (argc == 2 && strcmp(argv[1], "--test-breakaway-child") == 0) {
    // Force !inherit path in up_spawn_detached (DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP
    // plus CREATE_BREAKAWAY_FROM_JOB fallback on ERROR_ACCESS_DENIED).
    SetStdHandle(STD_OUTPUT_HANDLE, INVALID_HANDLE_VALUE);
    int64_t self_len = 0;
    char *self_exe = up_pid_exe_path(up_pid(), &self_len);
    if (!self_exe || self_len <= 0) return 10;
    size_t argv_cap = (size_t)self_len + 1 + 13;
    char *argv_buf = (char *)malloc(argv_cap);
    if (!argv_buf) {
      up_free(self_exe);
      return 13;
    }
    memcpy(argv_buf, self_exe, (size_t)self_len + 1);
    memcpy(argv_buf + self_len + 1, "--test-exit0", 13);
    char err[256] = "";
    int64_t cpid = up_spawn_detached(self_exe, argv_buf, (int64_t)argv_cap, NULL, err, sizeof err);
    free(argv_buf);
    up_free(self_exe);
    if (cpid <= 0) return 11;
    return up_wait_pid_gone(cpid, 5000) == 1 ? 0 : 12;
  }
  if (argc == 3 && strcmp(argv[1], "--win-sleep-event") == 0) {
    HANDLE ev = CreateEventA(NULL, TRUE, FALSE, argv[2]);
    if (ev) {
      WaitForSingleObject(ev, 20000);
      CloseHandle(ev);
    }
    return 0;
  }
  char tmp_base[MAX_PATH];
  GetTempPathA(MAX_PATH, tmp_base);
  char root[512];
  snprintf(root, sizeof root, "%supdater-sys-test-%lld", tmp_base, (long long)up_pid());
#else
  if (argc == 3 && strcmp(argv[1], "--test-sleep") == 0) {
    if (up_write_file_atomic(argv[2], "ok", 2, 0) != 0) return 10;
    for (int i = 0; i < 600; i++) up_sleep_ms(100);
    return 0;
  }
  (void)argc;
  (void)argv;
  char root[512];
  snprintf(root, sizeof root, "/tmp/updater-sys-test-%lld", (long long)up_pid());
#endif
  check(up_rm_rf(root) == 0, "clean initial root");
  check(up_mkdir_p(root) == 0, "mkdir_p root");
  check(up_is_dir(root) == 1, "root is dir");

  // 1. Atomic write + read + streaming SHA-256
  char fpath[600];
  snprintf(fpath, sizeof fpath, "%s/sub/state.json", root);
  const char *payload = "{\"build\":12646}";
  check(up_write_file_atomic(fpath, payload, (int64_t)strlen(payload), 0) == 0, "write_file_atomic");
  int64_t rlen = 0;
  char *got = up_read_file(fpath, &rlen);
  check(got != NULL && rlen == (int64_t)strlen(payload) && strcmp(got, payload) == 0, "read_file matches");
  up_free(got);
  check(up_path_kind(root) == 2, "path_kind dir");
  check(up_path_kind(fpath) == 1, "path_kind file");
  {
    char missing[640];
    snprintf(missing, sizeof missing, "%s/no-such-entry", root);
    check(up_path_kind(missing) == 0, "path_kind missing");
  }

  // Known SHA-256 of "abc"
  char abc_path[600];
  snprintf(abc_path, sizeof abc_path, "%s/abc.txt", root);
  check(up_write_file_atomic(abc_path, "abc", 3, 0) == 0, "write abc");
  int64_t hlen = 0;
  char *hex = up_file_sha256(abc_path, &hlen);
  check(hex != NULL && hlen == 64 &&
            strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0,
        "streaming sha256 matches FIPS 180-4");
  up_free(hex);

  // 2. Cross-process / same-process exclusive lock contention
  char lpath[600];
  snprintf(lpath, sizeof lpath, "%s/updater.lock", root);
  int64_t lk1 = up_lock_try(lpath, NULL);
  check(lk1 > 0, "first lock acquired");
#ifdef _WIN32
  // Win32 named mutexes are reentrant on the owning thread; test contention from a second thread.
  check(win_try_lock_elsewhere(lpath, NULL) == 0, "second concurrent lock reports busy");
  check(win_try_lock_elsewhere(lpath, "") == 0, "an empty prefix is the default mutex");
  check(win_try_lock_elsewhere(lpath, UP_DEFAULT_MUTEX_PREFIX) == 0, "the default prefix spelled out is the same mutex");
  check(win_try_lock_elsewhere(lpath, "example-updater") > 0, "another prefix is another mutex");
  {
    // The name the desktop host opens (win_update.h `update_helper_lock_held`): unchanged for the default prefix.
    uint64_t h1 = 14695981039346656037ULL, h2 = 1099511628211ULL;
    for (const unsigned char *p = (const unsigned char *)lpath; *p; p++) {
      unsigned char c = (*p >= 'A' && *p <= 'Z') ? (unsigned char)(*p + 32) : *p;
      if (c == '/') c = '\\';
      h1 = (h1 ^ c) * 1099511628211ULL;
      h2 = (h2 ^ (uint64_t)(c + 17)) * 14695981039346656037ULL;
    }
    char mname[128];
    snprintf(mname, sizeof mname, "Local\\invar-updater-%016llx%016llx", (unsigned long long)h1, (unsigned long long)h2);
    HANDLE mh = OpenMutexA(SYNCHRONIZE, FALSE, mname);
    check(mh != NULL, "the default lock is the mutex the desktop host looks for");
    CloseHandle(mh);
  }
#else
  int64_t lk2 = up_lock_try(lpath, NULL);
  check(lk2 == 0, "second concurrent lock reports busy");
#endif
  check(up_lock_release(lk1) == 0, "first lock released");
  int64_t lk3 = up_lock_try(lpath, NULL);
  check(lk3 > 0, "lock re-acquired after release");
  check(up_lock_release(lk3) == 0, "third lock released");
  int64_t lk4 = up_lock_try(lpath, "example-updater");
  check(lk4 > 0, "lock acquired with a prefix of its own");
  check(up_lock_release(lk4) == 0, "fourth lock released");
  {
    char longest[65], too_long[66];
    memset(longest, 'a', 64);
    longest[64] = '\0';
    memset(too_long, 'a', 65);
    too_long[65] = '\0';
    int64_t lk5 = up_lock_try(lpath, longest);
    check(lk5 > 0 && up_lock_release(lk5) == 0, "a 64-byte prefix is taken");
    check(up_lock_try(lpath, too_long) < 0, "a longer prefix is an error, not a name cut short");
    check(up_lock_try(lpath, "a\\b") < 0 && up_lock_try(lpath, "a b") < 0, "a malformed mutex prefix is an error");
  }
  check(strcmp(up_env_prefix_or_default(NULL), "INVAR_UPDATER") == 0, "default env prefix");
  check(strcmp(up_mutex_prefix_or_default(""), "invar-updater") == 0, "default mutex prefix");
  check(!up_env_prefix_or_default("A-B") && !up_env_prefix_or_default("1A") && !up_env_prefix_or_default("A=B"),
        "malformed env prefixes refused");

  // 3. Persistent log append
  char logp[600];
  snprintf(logp, sizeof logp, "%s/logs/updater.log", root);
  check(up_log_append(logp, "test line 1", 11) == 0, "log_append 1");
  check(up_log_append(logp, "test line 2", 11) == 0, "log_append 2");
  check(up_file_size(logp) > 20, "log file non-empty");

  // 4. Random hex + OS version
  int64_t rhex_len = 0;
  char *rhex = up_random_hex(16, &rhex_len);
  check(rhex != NULL && rhex_len == 32, "random_hex 16 bytes -> 32 hex chars");
  up_free(rhex);
  int64_t vlen = 0;
  char *osv = up_os_version(&vlen);
  check(osv != NULL && vlen > 0, "os_version non-empty");
  up_free(osv);

#ifndef _WIN32
  // 5. Spawn + wait + exec-failure reporting + zombie reap + terminate_pid + setenv
  const char av[] = "/bin/sh\0-c\0exit 0\0";
  int32_t ec = -1;
  char err[256] = "";
  check(up_spawn_wait("/bin/sh", av, (int64_t)sizeof(av) - 1, root, 5000, &ec, err, sizeof err) == 0 && ec == 0,
        "spawn_wait exit 0");

  // setenv / getenv round-trip
  check(up_setenv("INVAR_TEST_VAR", "ok-42") == 0, "setenv succeeds");
  int64_t elen = 0;
  char *eval = up_getenv("INVAR_TEST_VAR", &elen);
  check(eval != NULL && elen == 5 && strcmp(eval, "ok-42") == 0, "getenv sees setenv value");
  up_free(eval);

  // Non-existent executable must fail immediately via CLOEXEC exec-error pipe
  const char bad_av[] = "/no/such/updater-bin-xyz\0";
  err[0] = '\0';
  check(up_spawn_detached("/no/such/updater-bin-xyz", bad_av, (int64_t)sizeof(bad_av) - 1, root, err, sizeof err) < 0,
        "spawn_detached reports exec failure immediately");

  // Zombie child must be reaped by up_pid_alive so immediate crash returns dead quickly
  const char fast_av[] = "/bin/sh\0-c\0exit 7\0";
  int64_t fast_pid = up_spawn_detached("/bin/sh", fast_av, (int64_t)sizeof(fast_av) - 1, root, err, sizeof err);
  check(fast_pid > 0, "spawn fast-exiting child");
  int reaped = 0;
  for (int i = 0; i < 40; i++) {
    if (up_pid_alive(fast_pid) == 0) { reaped = 1; break; }
    up_sleep_ms(25);
  }
  check(reaped == 1, "up_pid_alive reaps zombie child and reports dead");

  // Hung child terminated cleanly by up_terminate_pid
  const char hang_av[] = "/bin/sh\0-c\0sleep 30\0";
  int64_t hang_pid = up_spawn_detached("/bin/sh", hang_av, (int64_t)sizeof(hang_av) - 1, root, err, sizeof err);
  check(hang_pid > 0 && up_pid_alive(hang_pid) == 1, "spawn hung child");
  check(up_terminate_pid(hang_pid, 1000) == 1, "up_terminate_pid terminates hung child");
  check(up_pid_alive(hang_pid) == 0, "terminated child is no longer alive");

  // 6. Atomic directory exchange (APFS RENAME_SWAP on macOS; renameat2 RENAME_EXCHANGE on Linux)
  char dirA[600], dirB[600], fileA[650], fileB[650];
  snprintf(dirA, sizeof dirA, "%s/appA", root);
  snprintf(dirB, sizeof dirB, "%s/appB", root);
  snprintf(fileA, sizeof fileA, "%s/marker", dirA);
  snprintf(fileB, sizeof fileB, "%s/marker", dirB);
  check(up_write_file_atomic(fileA, "OLD", 3, 0) == 0, "write OLD marker");
  check(up_write_file_atomic(fileB, "NEW", 3, 0) == 0, "write NEW marker");
  check(up_same_volume(dirA, dirB) == 1, "same_volume true");
  err[0] = '\0';
  int32_t sw = up_atomic_swap(dirA, dirB, err, sizeof err);
  check(sw == 0, "atomic_swap succeeded");
  char *afterA = up_read_file(fileA, &rlen);
  char *afterB = up_read_file(fileB, &rlen);
  check(afterA && strcmp(afterA, "NEW") == 0, "dirA now contains NEW");
  check(afterB && strcmp(afterB, "OLD") == 0, "dirB now contains OLD");
  up_free(afterA);
  up_free(afterB);
#endif

  // 6b. Hardlink-or-copy, rename_retry, and exe_in_use primitives
  char link_src[650], link_dst[650], ren_src[650], ren_dst[650];
  snprintf(link_src, sizeof link_src, "%s/link_src.bin", root);
  snprintf(link_dst, sizeof link_dst, "%s/link_dst.bin", root);
  check(up_write_file_atomic(link_src, "hello-link", 10, 0) == 0, "write link_src");
  check(up_link_or_copy(link_src, link_dst) == 0, "up_link_or_copy succeeds");
  char *lread = up_read_file(link_dst, &rlen);
  check(lread != NULL && rlen == 10 && strcmp(lread, "hello-link") == 0, "linked file matches contents");
  up_free(lread);
#ifndef _WIN32
  {
    struct stat st_s, st_d;
    check(stat(link_src, &st_s) == 0 && stat(link_dst, &st_d) == 0 && st_s.st_ino == st_d.st_ino,
          "up_link_or_copy creates same-inode hardlink on POSIX");
  }
#endif
  snprintf(ren_src, sizeof ren_src, "%s/ren_dir_a", root);
  snprintf(ren_dst, sizeof ren_dst, "%s/ren_dir_b", root);
  check(up_mkdir_p(ren_src) == 0, "mkdir ren_dir_a");
  check(up_rename_retry(ren_src, ren_dst, 500) == 0, "up_rename_retry moves directory");
  check(!up_exists(ren_src) && up_is_dir(ren_dst), "ren_dir_b exists after rename_retry");
  check(up_exe_in_use(link_dst, NULL) == 0, "idle file reports exe_in_use == 0");
#ifndef _WIN32
  check(up_setenv("INVAR_UPDATER_TEST_IN_USE_PATH", link_dst) == 0, "setenv test busy path");
  check(up_exe_in_use(link_dst, NULL) == 1, "test busy path reports exe_in_use == 1");
  check(up_setenv("INVAR_UPDATER_TEST_IN_USE_PATH", "") == 0, "clear test busy path");
  check(up_exe_in_use(link_dst, NULL) == 0, "cleared test busy path reports exe_in_use == 0");
  check(up_setenv("EXAMPLE_TEST_IN_USE_PATH", link_dst) == 0, "setenv test busy path of another prefix");
  check(up_exe_in_use(link_dst, "EXAMPLE") == 1, "another env prefix reads its own variable");
  check(up_exe_in_use(link_dst, NULL) == 0, "the default env prefix does not read it");
  check(up_setenv("EXAMPLE_TEST_IN_USE_PATH", "") == 0, "clear test busy path of another prefix");
#else
  {
    // Verify real NTFS hardlink (same file index, link count == 2)
    HANDLE h1 = CreateFileA(link_src, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, 0, NULL);
    HANDLE h2 = CreateFileA(link_dst, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, 0, NULL);
    check(h1 != INVALID_HANDLE_VALUE && h2 != INVALID_HANDLE_VALUE, "open hardlinked files");
    BY_HANDLE_FILE_INFORMATION i1, i2;
    check(GetFileInformationByHandle(h1, &i1) && GetFileInformationByHandle(h2, &i2), "GetFileInformationByHandle");
    CloseHandle(h1);
    CloseHandle(h2);
    check(i1.dwVolumeSerialNumber == i2.dwVolumeSerialNumber &&
              i1.nFileIndexHigh == i2.nFileIndexHigh &&
              i1.nFileIndexLow == i2.nFileIndexLow &&
              i1.nNumberOfLinks == 2,
          "up_link_or_copy creates real NTFS hardlink (links=2)");

    // Verify up_rename_retry succeeds across a transient 150ms directory handle lock
    char lock_src[650], lock_dst[650];
    snprintf(lock_src, sizeof lock_src, "%s\\lock_dir_a", root);
    snprintf(lock_dst, sizeof lock_dst, "%s\\lock_dir_b", root);
    check(up_mkdir_p(lock_src) == 0, "mkdir lock_dir_a");
    WinHoldDirArg ha;
    ha.hold_ms = 150;
    MultiByteToWideChar(CP_UTF8, 0, lock_src, -1, ha.dir, MAX_PATH);
    ha.ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    HANDLE th = CreateThread(NULL, 0, win_hold_dir_thread, &ha, 0, NULL);
    WaitForSingleObject(ha.ready, 2000);
    check(up_rename_retry(lock_src, lock_dst, 1500) == 0, "up_rename_retry waits out transient dir lock");
    WaitForSingleObject(th, 2000);
    CloseHandle(th);
    CloseHandle(ha.ready);
    check(!up_exists(lock_src) && up_is_dir(lock_dst), "lock_dir_b exists after retry rename");

    // up_write_file_atomic over a file another has open and shares for deleting, as the app reads the journal: replaced
    // at the first try, the reader going on with the old one
    char journal[650], was[8] = "";
    snprintf(journal, sizeof journal, "%s\\journal.json", root);
    check(up_write_file_atomic(journal, "old", 3, 0) == 0, "write journal.json");
    HANDLE reader = CreateFileA(journal, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                OPEN_EXISTING, 0, NULL);
    check(reader != INVALID_HANDLE_VALUE, "journal.json opened by a reader");
    check(up_write_file_atomic(journal, "newer", 5, 0) == 0, "a file being read is replaced at the first try");
    DWORD was_n = 0;
    check(ReadFile(reader, was, 7, &was_n, NULL) && was_n == 3 && memcmp(was, "old", 3) == 0, "its reader reads the old one");
    CloseHandle(reader);
    char *jread = up_read_file(journal, &rlen);
    check(jread != NULL && rlen == 5 && memcmp(jread, "newer", 5) == 0, "journal.json has the new contents");
    up_free(jread);

    // One file written by four threads at once: each write has a file of its own to begin with
    WinWritesArg wa = {journal, 0};
    HANDLE wth[4];
    for (int i = 0; i < 4; i++) wth[i] = CreateThread(NULL, 0, win_writes_thread, &wa, 0, NULL);
    check(WaitForMultipleObjects(4, wth, TRUE, 60000) == WAIT_OBJECT_0, "the four writers end");
    for (int i = 0; i < 4; i++) CloseHandle(wth[i]);
    check(wa.failed == 0, "no write fails beside another of the same file");

    // up_write_file_atomic over a file held open for 1 s: fails at once by default, waits it out with retry_ms
    char held[650];
    snprintf(held, sizeof held, "%s\\held.json", root);
    check(up_write_file_atomic(held, "old", 3, 0) == 0, "write held.json");
    WinHoldDirArg hf;
    hf.hold_ms = 1000;
    MultiByteToWideChar(CP_UTF8, 0, held, -1, hf.dir, MAX_PATH);
    hf.ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    HANDLE hth = CreateThread(NULL, 0, win_hold_dir_thread, &hf, 0, NULL);
    WaitForSingleObject(hf.ready, 2000);
    check(up_write_file_atomic(held, "new", 3, 0) != 0, "a held target fails the default single try");
    check(up_write_file_atomic(held, "new", 3, INT64_MAX) == 0, "retry_ms, however long, waits out the held target");
    WaitForSingleObject(hth, 5000);
    CloseHandle(hth);
    CloseHandle(hf.ready);
    char *hread = up_read_file(held, &rlen);
    check(hread != NULL && rlen == 3 && memcmp(hread, "new", 3) == 0, "held.json has the new contents");
    up_free(hread);

    // Verify up_exe_in_use: missing=0, idle=0, running=1, readonly+running=1 (Toolhelp32), exited=0
    char missing[650], exe_copy[650], self[MAX_PATH];
    snprintf(missing, sizeof missing, "%s\\does_not_exist.exe", root);
    snprintf(exe_copy, sizeof exe_copy, "%s\\probe_in_use.exe", root);
    check(up_exe_in_use(missing, NULL) == 0, "missing exe reports 0");
    GetModuleFileNameA(NULL, self, MAX_PATH);
    check(CopyFileA(self, exe_copy, FALSE), "copy self as probe_in_use.exe");
    check(up_exe_in_use(exe_copy, NULL) == 0, "idle exe reports 0");
    char evname[128], cmdline[MAX_PATH * 2];
    snprintf(evname, sizeof evname, "Local\\updater-sys-test-ev-%lu", (unsigned long)GetCurrentProcessId());
    HANDLE ev = CreateEventA(NULL, TRUE, FALSE, evname);
    snprintf(cmdline, sizeof cmdline, "\"%s\" --win-sleep-event %s", exe_copy, evname);
    STARTUPINFOA si;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof pi);
    check(CreateProcessA(exe_copy, cmdline, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, root, &si, &pi),
          "spawn running probe_in_use.exe");
    Sleep(100);
    check(up_exe_in_use(exe_copy, NULL) == 1, "running exe reports 1");
    check(SetFileAttributesA(exe_copy, FILE_ATTRIBUTE_READONLY), "mark running exe read-only");
    check(up_exe_in_use(exe_copy, NULL) == 1, "read-only running exe reports 1 via Toolhelp32");
    SetEvent(ev);
    WaitForSingleObject(pi.hProcess, 5000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(ev);
    check(up_exe_in_use(exe_copy, NULL) == 0, "exited read-only exe reports 0 via Toolhelp32");
    SetFileAttributesA(exe_copy, FILE_ATTRIBUTE_NORMAL);
    check(up_exe_in_use(exe_copy, NULL) == 0, "exited normal exe reports 0");
  }
#endif

  // 6c. Prefix/range reads, streaming writes, list_entries, pid_exe_path, symlink, SIGUSR2, and named pipes
  {
    char range_path[650];
    snprintf(range_path, sizeof range_path, "%s/range.bin", root);
    const char *sample = "0123456789abcdef";
    check(up_write_file_atomic(range_path, sample, 16, 0) == 0, "write range.bin");

    int64_t n = 0;
    char *p = up_read_file_prefix(range_path, 5, &n);
    check(p != NULL && n == 5 && memcmp(p, "01234", 5) == 0, "read_file_prefix 5");
    up_free(p);
    p = up_read_file_prefix(range_path, 0, &n);
    check(p != NULL && n == 0, "read_file_prefix 0 returns empty non-NULL");
    up_free(p);
    p = up_read_file_prefix(range_path, 100, &n);
    check(p != NULL && n == 16 && memcmp(p, sample, 16) == 0, "read_file_prefix past EOF clamps to size");
    up_free(p);
    check(up_read_file_prefix(range_path, -1, &n) == NULL, "read_file_prefix negative fails");

    p = up_read_file_range(range_path, 0, 4, &n);
    check(p != NULL && n == 4 && memcmp(p, "0123", 4) == 0, "read_file_range offset 0");
    up_free(p);
    p = up_read_file_range(range_path, 4, 6, &n);
    check(p != NULL && n == 6 && memcmp(p, "456789", 6) == 0, "read_file_range middle slice");
    up_free(p);
    p = up_read_file_range(range_path, 12, 10, &n);
    check(p != NULL && n == 4 && memcmp(p, "cdef", 4) == 0, "read_file_range across EOF");
    up_free(p);
    p = up_read_file_range(range_path, 16, 4, &n);
    check(p != NULL && n == 0, "read_file_range at EOF returns empty non-NULL");
    up_free(p);
    p = up_read_file_range(range_path, 100, 4, &n);
    check(p != NULL && n == 0, "read_file_range past EOF returns empty non-NULL");
    up_free(p);
    char missing_range[660];
    snprintf(missing_range, sizeof missing_range, "%s/no-such-range.bin", root);
    check(up_read_file_range(missing_range, 0, 4, &n) == NULL, "read_file_range missing file returns NULL");
    check(up_read_file_range(range_path, -1, 4, &n) == NULL, "read_file_range negative offset fails");
    check(up_read_file_range(range_path, 0, -1, &n) == NULL, "read_file_range negative len fails");

    // Streaming file write handle
    char stream_path[650];
    snprintf(stream_path, sizeof stream_path, "%s/stream.bin", root);
    check(up_file_write_chunk(0, "x", 1) == -1 && up_file_write_chunk(-1, "x", 1) == -1,
          "file_write_chunk rejects invalid handles");
    check(up_file_write_close(0) == -1 && up_file_write_close(-1) == -1,
          "file_write_close rejects invalid handles");
    int64_t wh = up_file_write_open(stream_path, 1);
    check(wh > 0, "file_write_open succeeds");
    check(up_file_write_chunk(wh, "hello-", 6) == 0, "file_write_chunk 1");
    check(up_file_write_chunk(wh, "", 0) == 0, "file_write_chunk empty");
    check(up_file_write_chunk(wh, "stream", 6) == 0, "file_write_chunk 2");
    check(up_file_write_close(wh) == 0, "file_write_close succeeds");
    p = up_read_file(stream_path, &n);
    check(p != NULL && n == 12 && memcmp(p, "hello-stream", 12) == 0, "streamed file content matches");
    up_free(p);
#ifndef _WIN32
    struct stat st_stream;
    check(stat(stream_path, &st_stream) == 0 && (st_stream.st_mode & 0111) != 0,
          "file_write_open exec_mode=1 sets execute bits on POSIX");
    // Reopening an existing 0644 file with exec_mode=1 must apply fchmod(0755)
    char ow_path[650];
    snprintf(ow_path, sizeof ow_path, "%s/overwrite_exec.bin", root);
    int64_t ow1 = up_file_write_open(ow_path, 0);
    check(ow1 > 0 && up_file_write_chunk(ow1, "v1", 2) == 0 && up_file_write_close(ow1) == 0,
          "write initial non-exec file");
    check(chmod(ow_path, 0644) == 0, "ensure initial mode is 0644");
    struct stat st_ow;
    check(stat(ow_path, &st_ow) == 0 && (st_ow.st_mode & 0111) == 0, "initial file is non-exec");
    int64_t ow2 = up_file_write_open(ow_path, 1);
    check(ow2 > 0 && up_file_write_chunk(ow2, "v2", 2) == 0 && up_file_write_close(ow2) == 0,
          "overwrite existing file with exec_mode=1");
    check(stat(ow_path, &st_ow) == 0 && (st_ow.st_mode & 0777) == 0755,
          "overwriting existing 0644 file with exec_mode=1 sets 0755");
    check(up_file_write_chunk((int64_t)INT32_MAX + 2, "x", 1) == -1 &&
              up_file_write_close((int64_t)INT32_MAX + 2) == -1,
          "file_write rejects handle exceeding INT32_MAX + 1");
#endif

    // list_entries includes non-numeric files and dirs and omits "." and ".."
    char entries_dir[650], ef1[700], ef2[700], ed1[700];
    snprintf(entries_dir, sizeof entries_dir, "%s/entries", root);
    snprintf(ef1, sizeof ef1, "%s/alpha.txt", entries_dir);
    snprintf(ef2, sizeof ef2, "%s/123", entries_dir);
    snprintf(ed1, sizeof ed1, "%s/beta", entries_dir);
    check(up_mkdir_p(ed1) == 0, "mkdir entries/beta");
    check(up_write_file_atomic(ef1, "a", 1, 0) == 0, "write entries/alpha.txt");
    check(up_write_file_atomic(ef2, "b", 1, 0) == 0, "write entries/123");
    int64_t el = 0;
    char *ebuf = up_list_entries(entries_dir, &el);
    check(ebuf != NULL && el > 0, "list_entries non-empty");
    int saw_alpha = 0, saw_num = 0, saw_beta = 0, saw_dot = 0;
    for (int64_t pos = 0; pos < el; ) {
      const char *name = ebuf + pos;
      if (strcmp(name, "alpha.txt") == 0) saw_alpha = 1;
      else if (strcmp(name, "123") == 0) saw_num = 1;
      else if (strcmp(name, "beta") == 0) saw_beta = 1;
      else if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) saw_dot = 1;
      pos += (int64_t)strlen(name) + 1;
    }
    up_free(ebuf);
    check(saw_alpha && saw_num && saw_beta && !saw_dot, "list_entries returns all direct children without dots");

    // pid_exe_path
    int64_t xlen = 0;
    char *xp = up_pid_exe_path(up_pid(), &xlen);
    check(xp != NULL && xlen > 0 && xp[0] != '\0', "pid_exe_path(self) non-empty");
    up_free(xp);
    check(up_pid_exe_path(0, &xlen) == NULL, "pid_exe_path(0) returns NULL");
    check(up_pid_exe_path(-1, &xlen) == NULL, "pid_exe_path(-1) returns NULL");

#ifndef _WIN32
    // up_symlink + up_path_kind == 3
    char sym_path[650];
    snprintf(sym_path, sizeof sym_path, "%s/range.link", root);
    check(up_symlink(range_path, sym_path) == 0, "up_symlink succeeds on POSIX");
    check(up_path_kind(sym_path) == 3, "up_path_kind sees symlink == 3");
    check(up_symlink("", sym_path) == -1, "up_symlink rejects empty target");

    // up_signal_usr2 guards + self-signal delivery
    check(up_signal_usr2(0) == -1, "up_signal_usr2(0) refused");
    check(up_signal_usr2(-1) == -1, "up_signal_usr2(-1) refused");
    check(up_signal_usr2(((int64_t)1 << 32) + up_pid()) == -1, "up_signal_usr2 rejects int32 overflow");
    struct sigaction sa, old_sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = test_usr2_handler;
    sigemptyset(&sa.sa_mask);
    g_test_usr2_seen = 0;
    check(sigaction(SIGUSR2, &sa, &old_sa) == 0, "install SIGUSR2 handler");
    check(up_signal_usr2(up_pid()) == 0, "up_signal_usr2(self) succeeds");
    for (int i = 0; i < 50 && !g_test_usr2_seen; i++) up_sleep_ms(10);
    check(g_test_usr2_seen == 1, "SIGUSR2 delivered to self");
    check(sigaction(SIGUSR2, &old_sa, NULL) == 0, "restore SIGUSR2 handler");

    // Named pipe write stub on POSIX
    char perr[256] = "";
    check(up_win_named_pipe_write("\\\\.\\pipe\\unused", "x", 1, 100, perr, sizeof perr) == -1,
          "named pipe write fails on POSIX");
    check(perr[0] != '\0', "named pipe write fills err_buf on POSIX");

#ifdef __linux__
    // Linux up_pid_exe_path must strip trailing " (deleted)" when the running binary is unlinked
    {
      int64_t self_len = 0;
      char *self_exe = up_pid_exe_path(up_pid(), &self_len);
      check(self_exe != NULL && self_len > 0, "pid_exe_path(self) for unlinked helper copy");
      int64_t self_bytes_len = 0;
      char *self_bytes = up_read_file(self_exe, &self_bytes_len);
      up_free(self_exe);
      check(self_bytes != NULL && self_bytes_len > 0, "read self binary for unlinked helper test");
      char helper_path[650], ready_path[650];
      snprintf(helper_path, sizeof helper_path, "%s/unlinked_helper", root);
      snprintf(ready_path, sizeof ready_path, "%s/unlinked_helper.ready", root);
      int64_t hh = up_file_write_open(helper_path, 1);
      check(hh > 0 && up_file_write_chunk(hh, self_bytes, self_bytes_len) == 0 && up_file_write_close(hh) == 0,
            "write executable unlinked_helper copy");
      up_free(self_bytes);
      size_t h_len = strlen(helper_path), r_len = strlen(ready_path);
      char h_argv[1400];
      memcpy(h_argv, helper_path, h_len + 1);
      memcpy(h_argv + h_len + 1, "--test-sleep", 13);
      memcpy(h_argv + h_len + 1 + 13, ready_path, r_len + 1);
      char herr[256] = "";
      int64_t hpid = up_spawn_detached(helper_path, h_argv, (int64_t)(h_len + 1 + 13 + r_len + 1), root, herr, sizeof herr);
      check(hpid > 0, "spawn unlinked_helper child");
      int ready_ok = 0;
      for (int i = 0; i < 60; i++) {
        if (up_exists(ready_path)) {
          ready_ok = 1;
          break;
        }
        up_sleep_ms(50);
      }
      int unlinked_ok = ready_ok && unlink(helper_path) == 0;
      int64_t ulen = 0;
      char *uexe = unlinked_ok ? up_pid_exe_path(hpid, &ulen) : NULL;
      int path_ok = (uexe != NULL && ulen == (int64_t)h_len && strcmp(uexe, helper_path) == 0);
      up_free(uexe);
      int term_ok = up_terminate_pid(hpid, 1000) == 1;
      check(ready_ok, "unlinked_helper became ready");
      check(unlinked_ok, "unlink running unlinked_helper succeeded");
      check(path_ok, "Linux up_pid_exe_path strips trailing \" (deleted)\"");
      check(term_ok, "terminate unlinked_helper child cleanly");
    }
#endif
#else
    // Windows stubs for POSIX-only primitives
    check(up_symlink(range_path, range_path) == -1, "up_symlink returns -1 on Windows");
    check(up_signal_usr2(up_pid()) == -1, "up_signal_usr2 returns -1 on Windows");

    // Real Windows named pipe write test
    char perr[256] = "";
    check(up_win_named_pipe_write("not-a-pipe", "x", 1, 100, perr, sizeof perr) == -1 && perr[0] != '\0',
          "named pipe write rejects invalid pipe name");
    perr[0] = '\0';
    check(up_win_named_pipe_write("\\\\.\\pipe\\", "x", 1, 100, perr, sizeof perr) == -1 && perr[0] != '\0',
          "named pipe write rejects empty pipe suffix");

    char pname[128];
    snprintf(pname, sizeof pname, "\\\\.\\pipe\\invar-up-test-%lu-%llu",
             (unsigned long)GetCurrentProcessId(), (unsigned long long)GetTickCount64());
    const char *pmsg = "hello-named-pipe";
    WinPipeServerArg pa;
    memset(&pa, 0, sizeof pa);
    MultiByteToWideChar(CP_UTF8, 0, pname, -1, pa.pipe_name, 128);
    pa.ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    HANDLE pth = CreateThread(NULL, 0, win_pipe_server_thread, &pa, 0, NULL);
    WaitForSingleObject(pa.ready, 2000);
    perr[0] = '\0';
    check(up_win_named_pipe_write(pname, pmsg, (int64_t)strlen(pmsg), 5000, perr, sizeof perr) == 0,
          "win_named_pipe_write delivers payload");
    WaitForSingleObject(pth, 5000);
    CloseHandle(pth);
    CloseHandle(pa.ready);
    if (pa.got_len != (DWORD)strlen(pmsg) || memcmp(pa.received, pmsg, pa.got_len) != 0) {
      fprintf(stderr, "pipe server mismatch: conn_ok=%lu conn_err=%lu read_err=%lu got_len=%lu want=%lu\n",
              (unsigned long)pa.conn_ok, (unsigned long)pa.conn_err, (unsigned long)pa.read_err,
              (unsigned long)pa.got_len, (unsigned long)strlen(pmsg));
    }
    check(pa.got_len == (DWORD)strlen(pmsg) && memcmp(pa.received, pmsg, pa.got_len) == 0,
          "named pipe server received complete payload");

    // Busy-pipe timeout test (single instance held open by dummy client)
    char bpname[128];
    snprintf(bpname, sizeof bpname, "\\\\.\\pipe\\invar-up-busy-%lu-%llu",
             (unsigned long)GetCurrentProcessId(), (unsigned long long)GetTickCount64());
    WinPipeServerArg bpa;
    memset(&bpa, 0, sizeof bpa);
    MultiByteToWideChar(CP_UTF8, 0, bpname, -1, bpa.pipe_name, 128);
    bpa.ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    bpa.done = CreateEventW(NULL, TRUE, FALSE, NULL);
    HANDLE bth = CreateThread(NULL, 0, win_pipe_server_thread, &bpa, 0, NULL);
    WaitForSingleObject(bpa.ready, 2000);
    HANDLE holder = CreateFileW(bpa.pipe_name, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    check(holder != INVALID_HANDLE_VALUE, "dummy client holds single pipe instance");
    perr[0] = '\0';
    check(up_win_named_pipe_write(bpname, "busy", 4, 150, perr, sizeof perr) == -1 && perr[0] != '\0',
          "win_named_pipe_write times out on busy pipe");
    CloseHandle(holder);
    SetEvent(bpa.done);
    WaitForSingleObject(bth, 5000);
    CloseHandle(bth);
    CloseHandle(bpa.done);
    CloseHandle(bpa.ready);

    // Connected-but-never-reading server timeout test (overlapped write must cancel and return)
    char hpname[128];
    snprintf(hpname, sizeof hpname, "\\\\.\\pipe\\invar-up-hung-%lu-%llu",
             (unsigned long)GetCurrentProcessId(), (unsigned long long)GetTickCount64());
    WinPipeServerArg hpa;
    memset(&hpa, 0, sizeof hpa);
    MultiByteToWideChar(CP_UTF8, 0, hpname, -1, hpa.pipe_name, 128);
    hpa.ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    hpa.done = CreateEventW(NULL, TRUE, FALSE, NULL);
    hpa.buf_size = 1024;
    HANDLE hth = CreateThread(NULL, 0, win_pipe_server_thread, &hpa, 0, NULL);
    WaitForSingleObject(hpa.ready, 2000);
    int64_t big_len = 131072;
    char *big_msg = (char *)malloc((size_t)big_len);
    check(big_msg != NULL, "allocate oversized pipe payload");
    memset(big_msg, 'Z', (size_t)big_len);
    perr[0] = '\0';
    int64_t t0 = up_mono_ms();
    int32_t hrc = up_win_named_pipe_write(hpname, big_msg, big_len, 200, perr, sizeof perr);
    int64_t elapsed = up_mono_ms() - t0;
    free(big_msg);
    SetEvent(hpa.done);
    WaitForSingleObject(hth, 5000);
    CloseHandle(hth);
    CloseHandle(hpa.done);
    CloseHandle(hpa.ready);
    check(hrc == -1 && perr[0] != '\0', "win_named_pipe_write times out when server never reads");
    check(elapsed < 2000, "win_named_pipe_write hung-server timeout returns promptly (<2000ms)");

    // Zero-length payload test
    char zpname[128];
    snprintf(zpname, sizeof zpname, "\\\\.\\pipe\\invar-up-zero-%lu-%llu",
             (unsigned long)GetCurrentProcessId(), (unsigned long long)GetTickCount64());
    WinPipeServerArg zpa;
    memset(&zpa, 0, sizeof zpa);
    MultiByteToWideChar(CP_UTF8, 0, zpname, -1, zpa.pipe_name, 128);
    zpa.ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    HANDLE zth = CreateThread(NULL, 0, win_pipe_server_thread, &zpa, 0, NULL);
    WaitForSingleObject(zpa.ready, 2000);
    perr[0] = '\0';
    check(up_win_named_pipe_write(zpname, "", 0, 5000, perr, sizeof perr) == 0,
          "win_named_pipe_write supports zero-length payload");
    WaitForSingleObject(zth, 5000);
    CloseHandle(zth);
    CloseHandle(zpa.ready);
    check(zpa.got_len == 0, "named pipe zero-length payload received 0 bytes");

    // Job Object without JOB_OBJECT_LIMIT_BREAKAWAY_OK verifies !inherit + breakaway fallback
    {
      HANDLE job = CreateJobObjectW(NULL, NULL);
      check(job != NULL, "CreateJobObjectW succeeded");
      JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli;
      memset(&jeli, 0, sizeof jeli);
      check(SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof jeli),
            "SetInformationJobObject without breakaway limit");
      int64_t self_len = 0;
      char *self_u8 = up_pid_exe_path(up_pid(), &self_len);
      check(self_u8 != NULL && self_len > 0, "self exe path for job test");
      int wn = MultiByteToWideChar(CP_UTF8, 0, self_u8, -1, NULL, 0);
      if (wn <= 0) up_free(self_u8);
      check(wn > 0, "self exe path UTF-16 length");
      wchar_t *wself = (wchar_t *)malloc((size_t)wn * sizeof(wchar_t));
      wchar_t *wcmd = (wchar_t *)malloc(((size_t)wn + 32) * sizeof(wchar_t));
      if (!wself || !wcmd) {
        free(wself);
        free(wcmd);
        up_free(self_u8);
      }
      check(wself != NULL && wcmd != NULL, "allocate job test command strings");
      MultiByteToWideChar(CP_UTF8, 0, self_u8, -1, wself, wn);
      up_free(self_u8);
      _snwprintf(wcmd, (size_t)wn + 32, L"\"%ls\" --test-breakaway-child", wself);
      STARTUPINFOW si;
      memset(&si, 0, sizeof si);
      si.cb = sizeof si;
      PROCESS_INFORMATION pi;
      memset(&pi, 0, sizeof pi);
      BOOL ok = CreateProcessW(wself, wcmd, NULL, NULL, FALSE, CREATE_SUSPENDED, NULL, NULL, &si, &pi);
      free(wself);
      free(wcmd);
      check(ok, "spawn suspended --test-breakaway-child");
      check(AssignProcessToJobObject(job, pi.hProcess), "assign child to non-breakaway Job Object");
      check(ResumeThread(pi.hThread) != (DWORD)-1, "resume --test-breakaway-child");
      check(WaitForSingleObject(pi.hProcess, 10000) == WAIT_OBJECT_0, "--test-breakaway-child exited");
      DWORD jcode = 99;
      int got_jcode = GetExitCodeProcess(pi.hProcess, &jcode) ? 1 : 0;
      CloseHandle(pi.hThread);
      CloseHandle(pi.hProcess);
      CloseHandle(job);
      if (!got_jcode || jcode != 0) {
        fprintf(stderr, "breakaway child failed: got=%d exit_code=%lu\n", got_jcode, (unsigned long)jcode);
      }
      check(got_jcode && jcode == 0, "up_spawn_detached falls back when Job Object forbids breakaway");
    }
#endif
  }

#ifdef __APPLE__
  // 7. macOS bundle verification tests (LSMinimumSystemVersion, missing exec, valid unsigned bundle)
  char appOld[600], appNew[600], plistOld[660], plistNew[660], exeOld[660], exeNew[660];
  snprintf(appOld, sizeof appOld, "%s/Old.app", root);
  snprintf(appNew, sizeof appNew, "%s/New.app", root);
  snprintf(plistOld, sizeof plistOld, "%s/Contents/Info.plist", appOld);
  snprintf(plistNew, sizeof plistNew, "%s/Contents/Info.plist", appNew);
  snprintf(exeOld, sizeof exeOld, "%s/Contents/MacOS/invar-app", appOld);
  snprintf(exeNew, sizeof exeNew, "%s/Contents/MacOS/invar-app", appNew);

  const char *p_old =
      "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
      "<plist version=\"1.0\"><dict>"
      "<key>CFBundleIdentifier</key><string>dev.invar.test</string>"
      "<key>CFBundleVersion</key><string>100</string>"
      "<key>CFBundleExecutable</key><string>invar-app</string>"
      "<key>LSMinimumSystemVersion</key><string>13.0</string>"
      "</dict></plist>\n";
  const char *p_bad_os =
      "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
      "<plist version=\"1.0\"><dict>"
      "<key>CFBundleIdentifier</key><string>dev.invar.test</string>"
      "<key>CFBundleVersion</key><string>101</string>"
      "<key>CFBundleExecutable</key><string>invar-app</string>"
      "<key>LSMinimumSystemVersion</key><string>99.0</string>"
      "</dict></plist>\n";
  const char *p_good =
      "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
      "<plist version=\"1.0\"><dict>"
      "<key>CFBundleIdentifier</key><string>dev.invar.test</string>"
      "<key>CFBundleVersion</key><string>101</string>"
      "<key>CFBundleExecutable</key><string>invar-app</string>"
      "<key>LSMinimumSystemVersion</key><string>13.0</string>"
      "</dict></plist>\n";

  check(up_write_file_atomic(plistOld, p_old, (int64_t)strlen(p_old), 0) == 0, "write old plist");
  check(up_write_file_atomic(exeOld, "#!/bin/sh\nexit 0\n", 17, 0) == 0, "write old exe");
  chmod(exeOld, 0755);

  // Reject LSMinimumSystemVersion > current macOS
  check(up_write_file_atomic(plistNew, p_bad_os, (int64_t)strlen(p_bad_os), 0) == 0, "write bad-os plist");
  check(up_write_file_atomic(exeNew, "#!/bin/sh\nexit 0\n", 17, 0) == 0, "write new exe");
  chmod(exeNew, 0755);
  check(up_mac_verify_bundle(appNew, appOld, 101, 100, 0, err, sizeof err) < 0,
        "LSMinimumSystemVersion 99.0 rejected");

  // Reject missing executable (+x deleted, simulating TemporaryItems partial purge!)
  check(up_write_file_atomic(plistNew, p_good, (int64_t)strlen(p_good), 0) == 0, "write good plist");
  unlink(exeNew);
  check(up_mac_verify_bundle(appNew, appOld, 101, 100, 0, err, sizeof err) < 0,
        "deleted CFBundleExecutable rejected before swap");

  // Restore +x -> passes unsigned verification and mac_bundle_build reads CFBundleVersion
  check(up_write_file_atomic(exeNew, "#!/bin/sh\nexit 0\n", 17, 0) == 0, "restore new exe");
  chmod(exeNew, 0755);
  check(up_mac_bundle_build(appOld) == 100, "mac_bundle_build reads CFBundleVersion 100");
  check(up_mac_bundle_build(appNew) == 101, "mac_bundle_build reads CFBundleVersion 101");
  err[0] = '\0';
  check(up_mac_verify_bundle(appNew, appOld, 101, 100, 0, err, sizeof err) == 0,
        "valid staged bundle passes verification");
  check(up_strip_quarantine(appNew) == 0, "strip_quarantine succeeds");
  mac_strip_quarantine_case(root);

  // Real Security.framework codesign tests (require_signed=1) — never silently skipped!
  char sign_cmd[1600];
  snprintf(sign_cmd, sizeof sign_cmd, "codesign --force --deep -s - '%s' >/dev/null 2>&1 && codesign --force --deep -s - '%s' >/dev/null 2>&1", appOld, appNew);
  check(system(sign_cmd) == 0, "codesign ad-hoc test fixtures succeeded");
  // 1. Ad-hoc signed New.app passes strict + nested SecStaticCodeCheckValidity against its own signature
  err[0] = '\0';
  check_err(up_mac_verify_bundle(appNew, NULL, 101, 100, 1, err, sizeof err) == 0,
            "ad-hoc signed bundle passes SecStaticCodeCheckValidity (require_signed=1)", err);
  // 2. Different ad-hoc cdhash between Old.app and New.app MUST be rejected by target Designated Requirement check
  err[0] = '\0';
  check_err(up_mac_verify_bundle(appNew, appOld, 101, 100, 1, err, sizeof err) < 0,
            "mismatched target designated requirement rejects different ad-hoc signer", err);
  // 3. Tamper executable after signing -> Security.framework MUST reject!
  check(up_write_file_atomic(exeNew, "#!/bin/sh\n# tampered\nexit 0\n", 28, 0) == 0, "tamper signed exe");
  chmod(exeNew, 0755);
  err[0] = '\0';
  check_err(up_mac_verify_bundle(appNew, NULL, 101, 100, 1, err, sizeof err) < 0,
            "tampered signed bundle rejected by SecStaticCodeCheckValidity", err);

  mac_open_after_end_case(root);

  // What became of an app asked for: LaunchServices says "no error, no process" alike of one that crashed as it started
  // and of one the kernel would not run, the wait status which.
  mac_open_case(root, "Abort", "#include <stdlib.h>\nint main(void){abort();}", 0, 6);
  mac_open_case(root, "Exit", "int main(void){return 3;}", 0, 3 << 8);
  mac_open_case(root, "Unsigned", "int main(void){return 0;}\nconst char mark[] = \"open-case-mark\";", 1, 9);
  mac_swap_same_mtime_case(root);
#endif

  check(up_rm_rf(root) == 0, "cleanup root");
  printf("updater_sys_test: ALL PASS\n");
  return 0;
}
