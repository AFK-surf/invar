// The threads on which 3D pipelines are compiled on Windows (`mb_gpu3d_ways.spawn`).
#ifndef WIN_GPU3D_JOBS_H
#define WIN_GPU3D_JOBS_H

#include <windows.h>
#include <stdlib.h>

typedef struct {
  void (*fn)(void *arg);
  void *arg;
} WinGpu3dWork;

static VOID CALLBACK win_gpu3d_work(PTP_CALLBACK_INSTANCE, void *p) {
  WinGpu3dWork w = *(WinGpu3dWork *)p;
  free(p);
  w.fn(w.arg);
}

// As many pipeline jobs at once as there are cores, on threads of their own: the process's pool is other work's too.
static int win_gpu3d_spawn(void (*fn)(void *arg), void *arg) {
  static PTP_POOL pool;
  static TP_CALLBACK_ENVIRON env;
  if (!pool) {
    pool = CreateThreadpool(NULL);
    if (!pool) return 0;
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    SetThreadpoolThreadMaximum(pool, si.dwNumberOfProcessors > 2 ? si.dwNumberOfProcessors : 2);
    InitializeThreadpoolEnvironment(&env);
    SetThreadpoolCallbackPool(&env, pool);
    // (a DLL's host may let go of it while a job runs: loaded till the last one has returned)
    HMODULE self = NULL;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR)&win_gpu3d_work, &self))
      SetThreadpoolCallbackLibrary(&env, self);
  }
  WinGpu3dWork *w = (WinGpu3dWork *)malloc(sizeof *w);
  if (!w) return 0;
  w->fn = fn;
  w->arg = arg;
  if (TrySubmitThreadpoolCallback(win_gpu3d_work, w, &env)) return 1;
  free(w);
  return 0;
}

#endif
