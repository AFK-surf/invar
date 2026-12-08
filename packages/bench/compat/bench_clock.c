// Monotonic wall-clock timer (ms), peak RSS (KB) and zero-privilege hardware
// instruction / cycle counters for Invar CPU/GPU benchmarks.
// Zero GPU dependencies; portable across macOS, Linux, and Windows.
//
// Hardware counters (user-space only, no root):
//   macOS  - proc_pid_rusage(RUSAGE_INFO_V4): ri_instructions / ri_cycles.
//   Linux  - perf_event_open(PERF_TYPE_HARDWARE) on this process, exclude_kernel/hv.
//   other  - unavailable.
// Unavailable counters read as -1; failures never print or change the exit code.

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include <stdint.h>
#include "linux_vmhwm.h"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>

double invar_bench_now_ms(void) {
  static LARGE_INTEGER freq = {0};
  if (freq.QuadPart == 0) {
    QueryPerformanceFrequency(&freq);
  }
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  return (double)now.QuadPart * 1000.0 / (double)freq.QuadPart;
}

int64_t invar_bench_rss_kb(void) {
  PROCESS_MEMORY_COUNTERS pmc;
  if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
    return (int64_t)(pmc.PeakWorkingSetSize / 1024);
  }
  return 0;
}

#else
#include <sys/resource.h>
#include <time.h>

#if defined(__APPLE__)
#include <mach/mach.h>
#endif

double invar_bench_now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1.0e-6;
}

int64_t invar_bench_rss_kb(void) {
#if defined(__linux__)
  int64_t hwm_kb = invar_read_linux_vmhwm_kb();
  if (hwm_kb > 0) {
    return hwm_kb;
  }
#endif
  int64_t peak_kb = 0;
  struct rusage ru;
  if (getrusage(RUSAGE_SELF, &ru) == 0) {
#if defined(__APPLE__)
    peak_kb = (int64_t)(ru.ru_maxrss / 1024);
#else
    peak_kb = (int64_t)ru.ru_maxrss;
#endif
  }
#if defined(__APPLE__)
  mach_task_basic_info_data_t info;
  mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
  if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &count) == KERN_SUCCESS) {
    int64_t cur_kb = (int64_t)(info.resident_size / 1024);
    if (cur_kb > peak_kb) {
      peak_kb = cur_kb;
    }
  }
#endif
  return peak_kb;
}
#endif

int64_t invar_bench_parse_vmhwm_kb(const char *buf, int64_t len) {
  if (!buf || len <= 0) {
    return 0;
  }
  return invar_parse_proc_status_vmhwm_kb(buf, (size_t)len);
}

// ── Hardware instruction / cycle counters ──────────────────────────────

#if defined(__APPLE__)
#include <libproc.h>
#include <sys/resource.h>
#include <unistd.h>
#elif defined(__linux__)
#include <errno.h>
#include <linux/perf_event.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

// 0 = not probed yet, 1 = available, -1 = unavailable.
static int g_hw_state = 0;
static int64_t g_hw_last_inst = -1;
static int64_t g_hw_last_cyc = -1;

#if defined(__APPLE__)

static int hw_raw_read(int64_t *inst, int64_t *cyc) {
  struct rusage_info_v4 ri;
  if (proc_pid_rusage(getpid(), RUSAGE_INFO_V4, (rusage_info_t *)&ri) != 0) {
    return 0;
  }
  *inst = (int64_t)ri.ri_instructions;
  *cyc = (int64_t)ri.ri_cycles;
  return 1;
}

static int hw_open(void) {
  return 1;
}

static void hw_close(void) {}

#elif defined(__linux__)

static int g_fd_inst = -1;
static int g_fd_cyc = -1;

static int hw_perf_open(uint64_t config, int group_fd) {
  struct perf_event_attr attr;
  memset(&attr, 0, sizeof(attr));
  attr.type = PERF_TYPE_HARDWARE;
  attr.size = sizeof(attr);
  attr.config = config;
  attr.disabled = 0;
  attr.inherit = 1;
  attr.exclude_kernel = 1;
  attr.exclude_hv = 1;
  long fd = syscall(__NR_perf_event_open, &attr, 0, -1, group_fd, PERF_FLAG_FD_CLOEXEC);
  return fd < 0 ? -1 : (int)fd;
}

static int hw_fd_read(int fd, int64_t *out) {
  uint64_t v = 0;
  for (;;) {
    ssize_t n = read(fd, &v, sizeof(v));
    if (n == (ssize_t)sizeof(v)) {
      *out = (int64_t)v;
      return 1;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    return 0;
  }
}

static void hw_close(void) {
  if (g_fd_cyc >= 0) {
    close(g_fd_cyc);
    g_fd_cyc = -1;
  }
  if (g_fd_inst >= 0) {
    close(g_fd_inst);
    g_fd_inst = -1;
  }
}

static int hw_open(void) {
  // EACCES / EPERM (perf_event_paranoid), ENOENT / EOPNOTSUPP (no PMU, e.g. most VMs),
  // ENOSYS (seccomp / old kernel): all degrade silently to "unavailable".
  int saved = errno;
  g_fd_inst = hw_perf_open(PERF_COUNT_HW_INSTRUCTIONS, -1);
  if (g_fd_inst >= 0) {
    g_fd_cyc = hw_perf_open(PERF_COUNT_HW_CPU_CYCLES, g_fd_inst);
  }
  errno = saved;
  if (g_fd_inst < 0 || g_fd_cyc < 0) {
    hw_close();
    return 0;
  }
  return 1;
}

static int hw_raw_read(int64_t *inst, int64_t *cyc) {
  int saved = errno;
  int ok = hw_fd_read(g_fd_inst, inst) && hw_fd_read(g_fd_cyc, cyc);
  errno = saved;
  return ok;
}

#else

static int hw_open(void) {
  return 0;
}

static void hw_close(void) {}

static int hw_raw_read(int64_t *inst, int64_t *cyc) {
  (void)inst;
  (void)cyc;
  return 0;
}

#endif

// Probes the counters once per process; 1 if both instructions and cycles count.
int invar_bench_hw_init(void) {
  if (g_hw_state != 0) {
    return g_hw_state == 1;
  }
  g_hw_state = -1;
  if (!hw_open()) {
    return 0;
  }
  int64_t i0 = -1, c0 = -1, i1 = -1, c1 = -1;
  volatile uint64_t spin = 0;
  int ok = hw_raw_read(&i0, &c0);
  for (uint64_t k = 0; ok && k < 20000; k++) {
    spin += k;
  }
  ok = ok && hw_raw_read(&i1, &c1);
  // A VM without a PMU can open the counters (or report rusage) yet count nothing:
  // require both counters to advance before trusting them.
  if (!ok || i1 <= i0 || c1 <= c0 || i1 <= 0 || c1 <= 0) {
    hw_close();
    return 0;
  }
  g_hw_state = 1;
  return 1;
}

int invar_bench_hw_ok(void) {
  return invar_bench_hw_init();
}

// Reads both counters (cumulative for this process); 1 on success. On failure both
// outputs are -1 and the counters are switched off for the rest of the process.
int invar_bench_hw_read(int64_t *inst_out, int64_t *cyc_out) {
  int64_t inst = -1, cyc = -1;
  int ok = invar_bench_hw_init() && hw_raw_read(&inst, &cyc) && inst >= 0 && cyc >= 0;
  if (!ok) {
    if (g_hw_state == 1) {
      hw_close();
      g_hw_state = -1;
    }
    inst = -1;
    cyc = -1;
  }
  if (inst_out) {
    *inst_out = inst;
  }
  if (cyc_out) {
    *cyc_out = cyc;
  }
  return ok;
}

// Pointer-free variant for FFI: one read, then fetch both values from the snapshot.
int invar_bench_hw_sample(void) {
  return invar_bench_hw_read(&g_hw_last_inst, &g_hw_last_cyc);
}

int64_t invar_bench_hw_last_instructions(void) {
  return g_hw_last_inst;
}

int64_t invar_bench_hw_last_cycles(void) {
  return g_hw_last_cyc;
}

int64_t invar_bench_hw_instructions(void) {
  int64_t inst = -1;
  (void)invar_bench_hw_read(&inst, 0);
  return inst;
}

int64_t invar_bench_hw_cycles(void) {
  int64_t cyc = -1;
  (void)invar_bench_hw_read(0, &cyc);
  return cyc;
}
