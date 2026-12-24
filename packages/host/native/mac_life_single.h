// The app's one run on the Mac, a lock of its own beside LaunchServices' (win_life.h's mutex, linux_life.h's session-bus
// name). LaunchServices runs a bundle once only for the opens it is asked to make as usual: a second instance of the
// same bundle still starts where an opener asks for one (`open -n`, `NSWorkspaceOpenConfiguration`'s
// `createsNewApplicationInstance`), or where the bundle's executable is run directly; two of the app then run on its
// files, each with its own Dock tile and menu bar icon. The lock is a `flock` on a file of the bundle's (its identifier,
// and a hash of the path it runs from: a copy elsewhere is another app to LaunchServices too), taken as the program
// starts, before anything of the app's runs, and held by the kernel as long as the process lives (gone with it, however
// it ends; opened close-on-exec, so no program it starts holds it). A start that finds it taken brings the run that
// holds it to the front and ends. Included by mac_app.m; its test is packages/host/tests/mac_life_single_test.m.
#ifndef MB_MAC_LIFE_SINGLE_H
#define MB_MAC_LIFE_SINGLE_H
#import <Cocoa/Cocoa.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <sys/file.h>
#include <unistd.h>

// The path of the lock for the bundle `bundle_id` at `bundle_path`, under `root` (the person's Application Support):
// `<root>/<bundle_id>/instance-<FNV-1a 64 of the path, symlinks resolved>.lock`. nil where any is missing.
static NSString *mac_single_lock_path(NSString *root, NSString *bundle_id, NSString *bundle_path) {
  if (!root.length || !bundle_id.length || !bundle_path.length || [bundle_id containsString:@"/"]) return nil;
  const char *p = bundle_path.stringByStandardizingPath.stringByResolvingSymlinksInPath.fileSystemRepresentation;
  uint64_t h = 0xcbf29ce484222325ULL;
  for (; p && *p; p++) h = (h ^ (uint8_t)*p) * 0x100000001b3ULL;
  NSString *dir = [root stringByAppendingPathComponent:bundle_id];
  return [dir stringByAppendingPathComponent:[NSString stringWithFormat:@"instance-%016llx.lock", (unsigned long long)h]];
}

enum { MB_SINGLE_BUSY = -1, MB_SINGLE_ERROR = -2 };

// The lock at `path` taken: its descriptor (kept open for the process's life), MB_SINGLE_BUSY where another open of it
// holds it, MB_SINGLE_ERROR where it cannot be had (the app then runs, as on Linux without a session bus).
static int mac_single_lock_take(NSString *path) {
  if (!path.length) return MB_SINGLE_ERROR;
  [NSFileManager.defaultManager createDirectoryAtPath:path.stringByDeletingLastPathComponent
                          withIntermediateDirectories:YES
                                           attributes:nil
                                                error:NULL];
  int fd = open(path.fileSystemRepresentation, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (fd < 0) return MB_SINGLE_ERROR;
  int rc;
  while ((rc = flock(fd, LOCK_EX | LOCK_NB)) != 0 && errno == EINTR) {}
  if (rc == 0) return fd;
  int e = errno;
  close(fd);
  return e == EWOULDBLOCK ? MB_SINGLE_BUSY : MB_SINGLE_ERROR;
}

// The run of the bundle `bundle_id` at `bundle_path` other than `me` that LaunchServices knows, else nil.
static NSRunningApplication *mac_single_peer(NSString *bundle_id, NSString *bundle_path, pid_t me) {
  NSString *want = bundle_path.stringByStandardizingPath.stringByResolvingSymlinksInPath;
  for (NSRunningApplication *a in [NSRunningApplication runningApplicationsWithBundleIdentifier:bundle_id]) {
    if (a.processIdentifier == me || a.terminated || !a.bundleURL.path) continue;
    if ([a.bundleURL.path.stringByStandardizingPath.stringByResolvingSymlinksInPath isEqualToString:want]) return a;
  }
  return nil;
}

#endif
