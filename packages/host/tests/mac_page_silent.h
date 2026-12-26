// A page that said nothing in time: whether its process is there and at work, and once, where it stands (for the log of a
// run that is red now and then: gone, stopped, waiting and busy each ask for something else).
#pragma once
#import <WebKit/WebKit.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

// What a command says, into the log: 1; or 0, it took 12 s and was ended with all it started (they are a group of
// processes of their own). Where a Mac's developer mode is off, `sample` asks for a password and waits for it.
static int look(const char *command) {
  int said[2], ended = 0, begun = 0;  // (begun: a line, not yet its end)
  if (pipe(said)) return 0;
  pid_t child = fork();
  if (!child) {
    setpgid(0, 0);
    dup2(said[1], 1);
    close(said[0]);
    close(said[1]);
    execl("/bin/sh", "sh", "-c", command, NULL);
    _exit(127);
  }
  if (child > 1) setpgid(child, child);  // (whichever of the two comes first)
  close(said[1]);
  uint64_t now, end = clock_gettime_nsec_np(CLOCK_MONOTONIC) + 12000000000ull;  // (ns)
  while (!ended && (now = clock_gettime_nsec_np(CLOCK_MONOTONIC)) < end) {
    struct pollfd p = {said[0], POLLIN, 0};
    if (poll(&p, 1, (int)((end - now) / 1000000 + 1)) <= 0) continue;
    char b[4096];
    ssize_t n = read(said[0], b, sizeof b);
    if (n < 0 && errno == EINTR) continue;
    ended = n <= 0;
    for (char *s = b, *next; !ended && s < b + n; s = next) {
      char *nl = memchr(s, '\n', (size_t)(b + n - s));
      next = nl ? nl + 1 : b + n;
      if (!begun) fputs("  ", stderr);
      fwrite(s, 1, (size_t)(next - s), stderr);
      begun = !nl;
    }
  }
  close(said[0]);
  if (child > 1) {
    kill(-child, SIGKILL);  // (what of them is left)
    while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
    // (one being started meanwhile is missed: again, till the group is no more)
    for (int i = 0; i < 1000 && !kill(-child, SIGKILL); i++) usleep(1000);
  }
  if (begun) fputc('\n', stderr);
  if (!ended) fputs("  (ended after 12 s)\n", stderr);
  fflush(stderr);
  return ended;
}
// What a process is at for a second, each of its threads (its main one may be waiting for any other), and who has the
// CPUs: as look. (`sample` last: were it ended, the rest is said.)
static int process_look(int pid) {
  char c[240];
  snprintf(c, sizeof c,
           "ps -o pri,stat,%%cpu,time,etime -p %d; ps axo %%cpu,stat,comm -r | head -8;"
           " sample %d 1 -mayDie -file /dev/stdout 2>&1 | sed -n '/^Call graph/,/^Total number/p' | head -400",
           pid, pid);
  return look(c);
}

// First in the main of a program with pages. On macOS 15 a page that draws may open the file Metal keeps compiled
// shaders in, and waits for its lock with no limit, for as long as another has that file open. With a size of 0 Metal
// opens none. (launchd hands this on to WebKit's processes, without the __XPC_, as the program had it when it began: so
// it begins again, once.)
static void pages_keep_no_shaders(char **argv) {
  if (getenv("__XPC_MTL_SHADER_CACHE_SIZE")) return;
  setenv("__XPC_MTL_SHADER_CACHE_SIZE", "0", 1);
  execv(argv[0], argv);
  abort();
}

static void page_silent(WKWebView *web, const char *what) {
  int pid = [[web valueForKey:@"_webProcessIdentifier"] intValue];
  fprintf(stderr, "page silent: %s: its process %d %s\n", what, pid, pid > 0 && !kill(pid, 0) ? "is there" : "is gone");
  fflush(stderr);
  static int looked;
  if (pid > 0 && !looked++) process_look(pid);
}
