// packages/host/native/mac_life_single.h's tests: the lock's path (one per bundle identifier and path, symlinks
// resolved), the lock taken once (a second open, here or in another process, finds it busy; free again once the
// holder's descriptor is closed or its process ends), and its descriptor not handed to programs the app starts
// (close-on-exec).
//
//   cc -Wall -Werror -fobjc-arc -Ipackages/host/native packages/host/tests/mac_life_single_test.m -framework Cocoa \
//     -o target/mac_life_single_test && target/mac_life_single_test
#import <Cocoa/Cocoa.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include "mac_life_single.h"

static int failures;
#define CHECK(cond, what)                                   \
  do {                                                      \
    if (!(cond)) {                                          \
      fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, what); \
      failures++;                                           \
    }                                                       \
  } while (0)

// In a child process (a new open, as a second start's): what it finds (0 taken, 1 busy, 2 error).
static int take_in_child(NSString *path) {
  const char *p = path.fileSystemRepresentation;
  pid_t c = fork();
  if (c == 0) {
    int fd = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) _exit(2);
    if (flock(fd, LOCK_EX | LOCK_NB) == 0) _exit(0);
    _exit(errno == EWOULDBLOCK ? 1 : 2);
  }
  int st = 0;
  while (waitpid(c, &st, 0) < 0 && errno == EINTR) {}
  return WIFEXITED(st) ? WEXITSTATUS(st) : 2;
}

int main(void) {
  @autoreleasepool {
    NSString *root = [NSTemporaryDirectory() stringByAppendingPathComponent:
                                                 [NSString stringWithFormat:@"life-single-%d", (int)getpid()]];
    NSFileManager *fm = NSFileManager.defaultManager;
    [fm removeItemAtPath:root error:NULL];

    // its path
    NSString *apps = [root stringByAppendingPathComponent:@"Applications"];
    NSString *app = [apps stringByAppendingPathComponent:@"Sample.app"];
    NSString *other = [apps stringByAppendingPathComponent:@"Other/Sample.app"];
    [fm createDirectoryAtPath:app withIntermediateDirectories:YES attributes:nil error:NULL];
    [fm createDirectoryAtPath:other withIntermediateDirectories:YES attributes:nil error:NULL];
    NSString *link = [root stringByAppendingPathComponent:@"Linked.app"];
    [fm createSymbolicLinkAtPath:link withDestinationPath:app error:NULL];
    NSString *support = [root stringByAppendingPathComponent:@"Support"];
    NSString *a = mac_single_lock_path(support, @"dev.example.sample", app);
    CHECK(a != nil, "a path for a bundle");
    CHECK([a hasPrefix:[support stringByAppendingPathComponent:@"dev.example.sample/instance-"]], "under the bundle id");
    CHECK([a hasSuffix:@".lock"], "a .lock file");
    CHECK([a isEqualToString:mac_single_lock_path(support, @"dev.example.sample", app)], "the same each time");
    CHECK([a isEqualToString:mac_single_lock_path(support, @"dev.example.sample", [app stringByAppendingString:@"/"])],
          "the same for the path with a trailing slash");
    CHECK([a isEqualToString:mac_single_lock_path(support, @"dev.example.sample", link)],
          "the same through a symbolic link");
    CHECK(![a isEqualToString:mac_single_lock_path(support, @"dev.example.sample", other)],
          "a copy elsewhere has its own");
    CHECK(![a isEqualToString:mac_single_lock_path(support, @"dev.example.other", app)], "another id has its own");
    CHECK(mac_single_lock_path(support, @"", app) == nil, "none without an id");
    CHECK(mac_single_lock_path(support, @"../escape", app) == nil, "none for an id with a slash");
    CHECK(mac_single_lock_path(nil, @"dev.example.sample", app) == nil, "none without a root");

    // taken once
    int fd = mac_single_lock_take(a);
    CHECK(fd >= 0, "the first start takes it");
    CHECK(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC), "close-on-exec: no program the app starts holds it");
    CHECK(mac_single_lock_take(a) == MB_SINGLE_BUSY, "a second open in the same process finds it busy");
    CHECK(take_in_child(a) == 1, "a second start finds it busy");
    int other_fd = mac_single_lock_take(mac_single_lock_path(support, @"dev.example.sample", other));
    CHECK(other_fd >= 0, "a copy elsewhere takes its own");
    if (fd >= 0) close(fd);
    CHECK(take_in_child(a) == 0, "free once the holder lets go");
    if (other_fd >= 0) close(other_fd);

    // free once the process holding it ends, however it ends
    int ready[2];
    CHECK(pipe(ready) == 0, "pipe");
    pid_t holder = fork();
    if (holder == 0) {
      close(ready[0]);
      int h = open(a.fileSystemRepresentation, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
      if (h < 0 || flock(h, LOCK_EX | LOCK_NB) != 0) _exit(3);
      char one = 1;
      (void)write(ready[1], &one, 1);
      for (;;) pause();
    }
    close(ready[1]);
    char got = 0;
    CHECK(read(ready[0], &got, 1) == 1 && got == 1, "holder took it");
    close(ready[0]);
    CHECK(mac_single_lock_take(a) == MB_SINGLE_BUSY, "busy while the holder runs");
    kill(holder, SIGKILL);
    int st = 0;
    while (waitpid(holder, &st, 0) < 0 && errno == EINTR) {}
    int again = mac_single_lock_take(a);
    CHECK(again >= 0, "free once the holder was killed");
    if (again >= 0) close(again);

    // nothing of the system's taken for a peer
    CHECK(mac_single_peer(@"dev.example.sample", app, getpid()) == nil, "no peer for a bundle not running");

    [fm removeItemAtPath:root error:NULL];
  }
  if (failures) {
    fprintf(stderr, "mac_life_single_test: %d failure(s)\n", failures);
    return 1;
  }
  printf("mac_life_single_test: OK\n");
  return 0;
}
