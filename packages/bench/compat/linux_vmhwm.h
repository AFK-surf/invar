// Linux `/proc/self/status` `VmHWM:` parser for peak process RSS (KiB).
//
// Linux `getrusage(RUSAGE_SELF).ru_maxrss` inherits the parent process's
// `hiwater_rss` across `fork`/`execve`, clamping small child processes to the
// launcher's RSS. The kernel resets `VmHWM` on `execve`, so reading `VmHWM:`
// from `/proc/self/status` gives the child process's true peak RSS.
#ifndef INVAR_BENCH_LINUX_VMHWM_H
#define INVAR_BENCH_LINUX_VMHWM_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static inline int64_t invar_parse_vmhwm_line(const char *line, size_t len) {
  if (!line || len < 6 || line[0] != 'V' || line[1] != 'm' ||
      line[2] != 'H' || line[3] != 'W' || line[4] != 'M' || line[5] != ':') {
    return 0;
  }
  size_t i = 6;
  while (i < len && (line[i] == ' ' || line[i] == '\t')) {
    i++;
  }
  if (i >= len || line[i] < '0' || line[i] > '9') {
    return 0;
  }
  int64_t val = 0;
  while (i < len && line[i] >= '0' && line[i] <= '9') {
    int64_t d = (int64_t)(line[i] - '0');
    if (val > (INT64_MAX - d) / 10) {
      return 0;
    }
    val = val * 10 + d;
    i++;
  }
  if (i < len && line[i] != ' ' && line[i] != '\t' && line[i] != '\r' &&
      line[i] != '\n') {
    return 0;
  }
  while (i < len && (line[i] == ' ' || line[i] == '\t')) {
    i++;
  }
  if (i < len && line[i] != '\r' && line[i] != '\n') {
    if (i + 2 > len || line[i] != 'k' || line[i + 1] != 'B') {
      return 0;
    }
    i += 2;
    while (i < len && (line[i] == ' ' || line[i] == '\t')) {
      i++;
    }
    if (i < len && line[i] != '\r' && line[i] != '\n') {
      return 0;
    }
  }
  return val > 0 ? val : 0;
}

static inline int64_t invar_parse_proc_status_vmhwm_kb(const char *buf,
                                                       size_t len) {
  if (!buf || len == 0) {
    return 0;
  }
  size_t i = 0;
  while (i < len) {
    size_t start = i;
    while (i < len && buf[i] != '\n') {
      i++;
    }
    int64_t kb = invar_parse_vmhwm_line(buf + start, i - start);
    if (kb > 0) {
      return kb;
    }
    if (i < len && buf[i] == '\n') {
      i++;
    }
  }
  return 0;
}

static inline int64_t invar_read_vmhwm_stream_kb(FILE *f) {
  if (!f) {
    return 0;
  }
  char line[256];
  int at_line_start = 1;
  while (fgets(line, sizeof(line), f) != NULL) {
    size_t n = strlen(line);
    int has_nl = (n > 0 && line[n - 1] == '\n');
    if (at_line_start) {
      int64_t v = invar_parse_vmhwm_line(line, n);
      if (v > 0) {
        return v;
      }
    }
    at_line_start = has_nl;
  }
  return 0;
}

#if defined(__linux__)
static inline int64_t invar_read_linux_vmhwm_kb(void) {
  FILE *f = fopen("/proc/self/status", "r");
  if (!f) {
    return 0;
  }
  int64_t kb = invar_read_vmhwm_stream_kb(f);
  fclose(f);
  return kb;
}
#endif

#endif // INVAR_BENCH_LINUX_VMHWM_H
