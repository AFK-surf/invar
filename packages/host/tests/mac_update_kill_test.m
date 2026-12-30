// A macOS update killed at one of its steps, then the app opened (scripts/check-mac-update-kill.sh runs every step).
// This program is both the test and the app: in `Demo.app` it does what the host does at a start (mac_app.m's own
// update_startup_check and update_commit_health_once), with the real updater (packages/updater_cli) as its helper. Not
// the real thing: the bundles are not signed, and the updater opens the app by `--launch-cmd`, not LaunchServices.
//
// `--kill-at <n> <kind>`: 2042 is installed, 2043 staged as the host stages it and handed over at the next start, and
// the updater killed before its n-th change (mac_kill_step.c). 0: killed, and after it one start opened a usable build,
// the app was asked to quit once at most, the next update (2044) went in, and no other copy of the app was left;
// 3: the update was through before n. The kinds, by what is killed:
//   apply     `apply-mac`, and the app with it (the machine turned off)
//   helper    `apply-mac` alone, the app running on
//   legacy    as apply, to a build whose own updater knows only the `*.app` names
//   rollback  as apply, of a build that never says it is well: its undoing too
//   recover   `recover` of a trial cut off, and the app with it
//   health    `commit-health` alone, `apply-mac` watching
#import <Cocoa/Cocoa.h>
#include <libproc.h>
#include <spawn.h>
#include <sys/file.h>

static BOOL run_helper(NSString *exe, NSArray<NSString *> *args, BOOL detached, NSString *accept, NSString **why);
static void app_quits(void);
#define MB_MAC_UPDATER_STATE_DIR() [@(getenv("TEST_ROOT")) stringByAppendingPathComponent:@"updater"]
#define MB_MAC_UPDATER_SPAWN(exe, args, detached, why) run_helper((exe), (args), (detached), nil, (why))
#define MB_MAC_UPDATER_SPAWN_ACCEPT(exe, args, accept, why) run_helper((exe), (args), YES, (accept), (why))
#define MB_MAC_TERMINATE() app_quits()

#include "../native/mac_app.m"
#include "mac_app_stubs.h"

enum { OLD = 2042, NEW = 2043, NEXT = 2044 };

static NSString *in_root(NSString *name) { return [@(getenv("TEST_ROOT")) stringByAppendingPathComponent:name]; }

static BOOL wait_until(double seconds, BOOL (^done)(void)) {
  for (double end = mb_now_ms() + seconds * 1000; !done(); usleep(5000))
    if (mb_now_ms() > end) return NO;
  return YES;
}

// ---- the app ----

static void said(const char *what) {
  int fd = open(in_root(@"app.log").fileSystemRepresentation, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
  char line[64];
  int n = snprintf(line, sizeof line, "%s %d %d\n", what, mb_host_app_version(), getpid());
  if (fd < 0 || write(fd, line, (size_t)n) != n) abort();
  close(fd);
}

static void app_quits(void) {
  said("quit");
  _exit(0);
}

// The host's own way to run the updater, killed at its step (mac_kill_step.c).
static BOOL run_helper(NSString *exe, NSArray<NSString *> *args, BOOL detached, NSString *accept, NSString **why) {
  NSMutableArray<NSString *> *a = [args mutableCopy];
  NSUInteger i = [a indexOfObject:@"--require-signed"];
  if (i != NSNotFound) a[i + 1] = @"0";
  if (![a[0] isEqualToString:@"commit-health"]) [a addObjectsFromArray:@[ @"--launch-cmd", in_root(@"launch") ]];
  // (the older one of make_app is a script, and has its updater alone watched)
  if (![[NSData dataWithContentsOfFile:exe options:NSDataReadingMappedIfSafe error:NULL]
          rangeOfData:[NSData dataWithBytes:"#!" length:2] options:NSDataSearchAnchored range:NSMakeRange(0, 2)].length)
    setenv("DYLD_INSERT_LIBRARIES", getenv("TEST_KILL_LIB"), 1);
  BOOL ok = accept ? mac_default_spawn_accept(exe, a, accept, why) : mac_default_spawn_helper(exe, a, detached, why);
  unsetenv("DYLD_INSERT_LIBRARIES");
  return ok;
}

static int app_main(void) {
  unsetenv("DYLD_INSERT_LIBRARIES");
  said("start");
  if (update_startup_check()) return 0;
  said("opened");
  if (atoi(getenv("TEST_SICK") ?: "0") != mb_host_app_version()) {
    mb_host_update_mark_ready();
    if (getenv("TEST_HOLD")) wait_until(20, ^BOOL { return access(in_root(@"go").fileSystemRepresentation, F_OK) == 0; });
    // apply-mac releases the lock after saving the trial PID, before waiting for health. An earlier receipt
    // makes apply-mac write state.json and lkg.json in place of commit-health, adding four steps to its count.
    // (less than the test's own 20 s, so that app.log says what was waited for when the test gives up)
    if (!wait_until(15, ^BOOL { return !update_helper_lock_held(); })) {
      said("lock-timeout");
      return 1;
    }
    update_commit_health_once();
  }
  sleep(60);
  return 0;
}

// ---- the test ----

static const char *g_what = "";
#define FAIL(...)                                  \
  do {                                             \
    fprintf(stderr, "%s: ", g_what);               \
    fprintf(stderr, __VA_ARGS__);                  \
    fputc('\n', stderr);                           \
    stop_apps();                                   \
    exit(1);                                       \
  } while (0)

static NSArray<NSArray<NSString *> *> *lines_of(NSString *name) {
  NSString *text = [NSString stringWithContentsOfFile:in_root(name) encoding:NSUTF8StringEncoding error:NULL];
  NSMutableArray *out = [NSMutableArray array];
  for (NSString *l in [text componentsSeparatedByString:@"\n"])
    if (l.length) [out addObject:[l componentsSeparatedByString:@" "]];
  return out;
}

// Whether `pid` runs a program of this test's own (never another's that was given the number since). An updater whose
// file the next build's start has removed has no path any more, only its name.
static int path_is_ours(int pid) {  // -1: it has none
  char path[PROC_PIDPATHINFO_MAXSIZE];
  size_t n = strlen(getenv("TEST_ROOT"));
  if (proc_pidpath(pid, path, sizeof path) <= 0) return -1;
  return !strncmp(path, getenv("TEST_ROOT"), n) && path[n] == '/';
}
static BOOL ours(int pid) {
  char name[64] = "";
  if (pid <= 1) return NO;
  int at = path_is_ours(pid);
  if (at >= 0) return at;
  return proc_name(pid, name, sizeof name) > 0 && !strncmp(name, "updater-", 8);
}

static void stop_helpers(void) {
  for (NSArray<NSString *> *l in lines_of(@"helpers")) {
    int pid = l[0].intValue;
    if (ours(pid)) kill(pid, SIGKILL);
    wait_until(5, ^BOOL { return !ours(pid); });
  }
}
// Every program of this test ended, found by its path: one just opened has not said a word in app.log yet, and would
// come up beside the next start.
static void stop_apps(void) {
  if (!wait_until(5, ^BOOL {
        static pid_t pids[16384];
        int left = 0;
        for (int i = proc_listallpids(pids, sizeof pids) - 1; i >= 0; i--)
          if (pids[i] > 1 && pids[i] != getpid() && path_is_ours(pids[i]) == 1) kill(pids[i], SIGKILL), left++;
        return !left;
      }))
    fprintf(stderr, "%s: a program could not be ended\n", g_what);
}

static BOOL helpers_gone(void) {
  for (NSArray<NSString *> *l in lines_of(@"helpers"))
    if (ours(l[0].intValue)) return NO;
  return YES;
}

static NSString *phase_now(void) { return update_read_journal()[@"phase"] ?: @"idle"; }
static BOOL settled(void) { return [@[ @"idle", @"committed" ] containsObject:phase_now()]; }

static void copy(NSString *from, NSString *to) {
  NSError *e = nil;
  if (![NSFileManager.defaultManager copyItemAtPath:from toPath:to error:&e]) FAIL("copy: %s", e.description.UTF8String);
}

static void make_app(NSString *path, int build, BOOL legacy) {
  NSString *contents = [path stringByAppendingPathComponent:@"Contents"];
  for (NSString *d in @[ @"MacOS", @"Helpers" ])
    [NSFileManager.defaultManager createDirectoryAtPath:[contents stringByAppendingPathComponent:d]
                            withIntermediateDirectories:YES attributes:nil error:NULL];
  [@{
    // (of this run alone: others go on at the same time)
    @"CFBundleIdentifier" : [NSString stringWithFormat:@"dev.example.update-kill-%d", getpid()],
    @"CFBundleExecutable" : @"Demo",
    @"CFBundlePackageType" : @"APPL",
    @"CFBundleVersion" : @(build).stringValue,
    @"InvarUpdaterHelper" : @"Contents/Helpers/invar-updater",
  } writeToFile:[contents stringByAppendingPathComponent:@"Info.plist"] atomically:YES];
  copy(NSProcessInfo.processInfo.arguments[0], [contents stringByAppendingPathComponent:@"MacOS/Demo"]);
  NSString *helper = [contents stringByAppendingPathComponent:@"Helpers/invar-updater"];
  if (!legacy) return copy(@(getenv("TEST_UPDATER")), helper);
  // (an older one does not say that it reads the names that are no app's)
  copy(@(getenv("TEST_UPDATER")), in_root(@"older-updater"));
  [[NSString stringWithFormat:@"#!/bin/sh\n[ \"$1\" != --version ] || { echo 'invar-updater 0.1.0'; exit; }\n"
                              @"DYLD_INSERT_LIBRARIES='%s' exec '%@' \"$@\"\n", getenv("TEST_KILL_LIB"), in_root(@"older-updater")]
      writeToFile:helper atomically:YES encoding:NSUTF8StringEncoding error:NULL];
  chmod(helper.fileSystemRepresentation, 0755);
}

// `build` staged, and handed over at the next start, as the host leaves both as it quits.
static void stage(int build, BOOL legacy) {
  NSString *dir = in_root([NSString stringWithFormat:@"updater/staged/stage-%d-%d", INT32_MAX, build]);
  NSString *kept = [dir stringByAppendingPathComponent:MB_MAC_UPDATER_STAGED_NAME];
  make_app(kept, build, legacy);
  [[NSString stringWithFormat:@"%d 1\n", INT32_MAX] writeToFile:[dir stringByAppendingPathComponent:MB_MAC_UPDATER_STAGE_LEASE]
                                                     atomically:YES encoding:NSUTF8StringEncoding error:NULL];
  NSDictionary *pa = @{ @"stagedPath" : kept, @"targetPath" : in_root(@"Demo.app"), @"build" : @(build), @"prevBuild" : @0 };
  [[NSJSONSerialization dataWithJSONObject:pa options:0 error:NULL] writeToFile:update_pending_apply_path() atomically:YES];
}

static NSUInteger opened_from;  // the app's words before the last start
static void start(void) {
  opened_from = lines_of(@"app.log").count;
  pid_t p = fork();
  if (p == 0) {
    setsid();
    if (fork() == 0) execl(in_root(@"Demo.app/Contents/MacOS/Demo").fileSystemRepresentation, "Demo", NULL);
    _exit(0);
  }
  while (waitpid(p, NULL, 0) < 0 && errno == EINTR) {}
}

// The build open now, of those opened since the last start; 0: none.
static int open_now(void) {
  NSArray<NSArray<NSString *> *> *l = lines_of(@"app.log");
  for (NSUInteger i = l.count; i > opened_from; i--)
    if ([l[i - 1][0] isEqualToString:@"opened"] && ours(l[i - 1][2].intValue)) return l[i - 1][1].intValue;
  return 0;
}

// The app started once by its person, and what it then came to, the updater done: the build open.
static int open_app(int may_quit) {
  start();
  if (!wait_until(20, ^BOOL { return open_now() && helpers_gone(); })) return 0;
  int quits = 0;
  NSArray<NSArray<NSString *> *> *l = lines_of(@"app.log");
  for (NSUInteger i = opened_from; i < l.count; i++) quits += [l[i][0] isEqualToString:@"quit"];
  if (quits > may_quit) FAIL("asked to quit %d times", quits);
  return open_now();
}

static int kill_at(const char *at, const char *kind) {
  BOOL sick = !strcmp(kind, "rollback") || !strcmp(kind, "recover"), legacy = !strcmp(kind, "legacy");
  BOOL alone = !strcmp(kind, "helper") || !strcmp(kind, "health");
  setenv("HELPER_PIDS", in_root(@"helpers").fileSystemRepresentation, 1);
  // How long a build has to say it is well (the updater's own hook for tests, handed on to it): waited through only by a
  // sick one, and where that word is what is killed.
  const char *long_enough = "15000";
  setenv("INVAR_UPDATER_TEST_HEALTH_TIMEOUT_MS", sick ? "500" : !strcmp(kind, "health") ? "3000" : long_enough, 1);
  if (sick) setenv("TEST_SICK", "2043", 1);
  copy(NSProcessInfo.processInfo.arguments[0], in_root(@"launch"));
  make_app(in_root(@"Demo.app"), OLD, NO);
  stage(NEW, legacy);

  if (!strcmp(kind, "recover")) {
    setenv("INVAR_UPDATER_TEST_HEALTH_TIMEOUT_MS", "20000", 1);
    start();
    if (!wait_until(20, ^BOOL { return open_now() == NEW && [update_read_journal()[@"trialPid"] longLongValue] > 0; }))
      FAIL("no trial began");
    stop_helpers();
    stop_apps();
  }
  NSString *count = in_root(@"steps");
  setenv("KILL_COUNT", count.fileSystemRepresentation, 1);
  setenv("KILL_AT", at, 1);
  setenv("KILL_CMD", !strcmp(kind, "recover") ? "recover" : !strcmp(kind, "health") ? "commit-health" : "apply-mac", 1);
  NSUInteger before = lines_of(@"helpers").count;
  // `commit-health` and the `apply-mac` that watches for its word both settle the update, and which does what is chance:
  // here the second is held still till the first is over, so that every one of its steps is there to be killed at.
  BOOL hold = !strcmp(kind, "health");
  if (hold) setenv("TEST_HOLD", "1", 1);
  start();
  if (hold) {
    unsetenv("TEST_HOLD");
    if (!wait_until(20, ^BOOL { return open_now() == NEW && [update_read_journal()[@"trialPid"] longLongValue] > 0 && !update_helper_lock_held(); }))
      FAIL("no trial began");
    int watcher = lines_of(@"helpers")[before][0].intValue;
    if (!ours(watcher) || kill(watcher, SIGSTOP)) FAIL("no updater watches the trial");
    [NSData.data writeToFile:in_root(@"go") atomically:YES];
    BOOL over = wait_until(20, ^BOOL { return lines_of(@"helpers").count > before + 1 && !ours(lines_of(@"helpers")[before + 1][0].intValue); });
    kill(watcher, SIGCONT);
    if (!over) FAIL("commit-health did not end");
  }
  BOOL (^killed)(void) = ^BOOL { return [[NSFileManager.defaultManager attributesOfItemAtPath:count error:NULL] fileSize] >= (unsigned long long)atoll(at); };
  if (!wait_until(20, ^BOOL { return killed() || (lines_of(@"helpers").count > before && helpers_gone() && open_now() && settled()); }))
    FAIL("neither killed nor through: %s", phase_now().UTF8String);
  BOOL through = !killed();
  unsetenv("KILL_AT");
  if (!alone && !through) stop_apps();
  if (!wait_until(20, ^BOOL { return helpers_gone(); })) FAIL("an updater is still there");
  // (killed alone: what runs on has its say, and is then quit by its person)
  if (alone && !through) wait_until(1, ^BOOL { return settled(); });
  stop_apps();

  int opened = 0, starts = 0;
  // (a build that never says it is well is on trial till it is closed)
  do {
    opened = open_app(1);
    if (opened != OLD && opened != NEW) FAIL("build %d opened, phase %s", opened, phase_now().UTF8String);
    if (wait_until(sick ? 0.3 : 15, ^BOOL { return settled(); })) break;
    stop_apps();
  } while (++starts < (sick ? 3 : 1));
  if (!settled()) FAIL("build %d opened, the update never settled: %s", opened, phase_now().UTF8String);
  if (sick && opened != OLD) FAIL("the build that is not well stayed");
  if (through && !sick && opened != NEW) FAIL("the update went through, build %d opened", opened);
  stop_apps();

  setenv("INVAR_UPDATER_TEST_HEALTH_TIMEOUT_MS", long_enough, 1);
  stage(NEXT, NO);
  int next = open_app(1);
  if (next != NEXT || !wait_until(15, ^BOOL { return settled(); })) FAIL("%d opened, then the next update: %d", opened, next);
  stop_apps();
  if ((next = open_app(0)) != NEXT) FAIL("the next update at its second start: %d", next);
  stop_apps();
  for (NSString *p in [NSFileManager.defaultManager enumeratorAtPath:@(getenv("TEST_ROOT"))])
    if ([p hasSuffix:@"Contents/Info.plist"] && ![p isEqualToString:@"Demo.app/Contents/Info.plist"])
      FAIL("%d opened; another copy of the app is left: %s", opened, p.UTF8String);
  printf("step %s (%s): %s, opened %d\n", at, kind, through ? "through" : "killed", opened);
  return through ? 3 : 0;
}

int main(int argc, char **argv) {
  @autoreleasepool {
    if (argc == 4 && !strcmp(argv[1], "--kill-at")) {
      char what[64];
      snprintf(what, sizeof what, "step %s (%s)", argv[2], argv[3]);
      g_what = what;
      return kill_at(argv[2], argv[3]);
    }
    // (`launch <app> <build>`: from here on known by its path, as a script run by /bin/sh is not)
    if (!strcmp(getprogname(), "launch")) {
      execl([@(argv[1]) stringByAppendingPathComponent:@"Contents/MacOS/Demo"].fileSystemRepresentation, "Demo", NULL);
      return 1;
    }
    return app_main();
  }
}
