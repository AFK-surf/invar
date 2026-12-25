// A page that said nothing in time: whether its process is there and at work, and once, where it stands (for the log of a
// run that is red now and then: gone, stopped, waiting and busy each ask for something else).
#pragma once
#import <WebKit/WebKit.h>
#include <signal.h>
#include <stdio.h>

static void page_silent(WKWebView *web, const char *what) {
  int pid = [[web valueForKey:@"_webProcessIdentifier"] intValue];
  fprintf(stderr, "page silent: %s: its process %d %s\n", what, pid, pid > 0 && !kill(pid, 0) ? "is there" : "is gone");
  fflush(stderr);
  static int looked;
  if (pid <= 0 || looked++) return;
  char c[240], l[400];
  snprintf(c, sizeof c, "ps -o stat,%%cpu,time -p %d; sample %d 1 -mayDie -file /dev/stdout 2>&1 | sed -n '/^Call graph/,$p' | head -60; ps axo %%cpu,stat,comm -r | head -8", pid, pid);
  FILE *f = popen(c, "r");
  while (f && fgets(l, sizeof l, f)) fprintf(stderr, "  %s", l);
  if (f) pclose(f);
  fflush(stderr);
}
