// A clipboard request owns two references, the host thread's and the metadata worker's.
// Whichever finishes second frees it. Only the host thread can publish, and only the most
// recent request can still occupy the slot. A slow earlier stat cannot win a later copy.
#ifndef MB_CLIPBOARD_FILES_H
#define MB_CLIPBOARD_FILES_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif

extern void mb_host_wake_now(void);
extern void *mb_host_clipboard_files_prepare(const char *paths);
extern int32_t mb_host_clipboard_files_publish(void *prepared, int64_t expected);
extern void mb_host_clipboard_files_free(void *prepared);

typedef struct {
  int64_t expected;
  void *prepared;
#ifdef _WIN32
  volatile LONG finished;
#else
  int finished;
#endif
  char paths[1];
} mb_file_copy;

static mb_file_copy *file_copy_pending;

static void file_copy_release(mb_file_copy *job) {
#ifdef _WIN32
  int second = InterlockedExchange(&job->finished, 1);
#else
  int second = __atomic_exchange_n(&job->finished, 1, __ATOMIC_ACQ_REL);
#endif
  if (second) {
    if (job->prepared) mb_host_clipboard_files_free(job->prepared);
    free(job);
  }
}

#ifdef _WIN32
static DWORD WINAPI file_copy_prepare(void *arg) {
#else
static void *file_copy_prepare(void *arg) {
#endif
  mb_file_copy *job = (mb_file_copy *)arg;
  job->prepared = mb_host_clipboard_files_prepare(job->paths);
  file_copy_release(job);
  mb_host_wake_now();
  return 0;
}

// NUL-separated UTF-8 paths, no terminator on input. The count protects the boundary
// against an embedded NUL being mistaken for two distinct paths.
static int file_copy_start(const char *paths, int64_t len, int32_t count, int64_t expected) {
  if (file_copy_pending) {
    file_copy_release(file_copy_pending);
    file_copy_pending = NULL;
  }
  if (!paths || len <= 0 || len > INT32_MAX || count <= 0 || !paths[0] || !paths[len - 1]) return 0;
  for (int64_t i = 1; i < len; ++i)
    if (!paths[i] && (!paths[i - 1] || --count == 0)) return 0;
  if (count != 1) return 0;
  mb_file_copy *job = (mb_file_copy *)calloc(1, sizeof(*job) + (size_t)len + 1);
  if (!job) return 0;
  memcpy(job->paths, paths, (size_t)len);
  job->expected = expected;
#ifdef _WIN32
  if (!QueueUserWorkItem(file_copy_prepare, job, WT_EXECUTEDEFAULT)) {
#else
  pthread_t worker;
  if (pthread_create(&worker, NULL, file_copy_prepare, job) != 0) {
#endif
    free(job);
    return 0;
  }
#ifndef _WIN32
  pthread_detach(worker);
#endif
  file_copy_pending = job;
  return 1;
}

// Called at frame entry only while a callback is pending. -1 means still preparing.
static int file_copy_take(void) {
  mb_file_copy *job = file_copy_pending;
  if (!job) return 0;
#ifdef _WIN32
  if (!InterlockedCompareExchange(&job->finished, 0, 0)) return -1;
#else
  if (!__atomic_load_n(&job->finished, __ATOMIC_ACQUIRE)) return -1;
#endif
  file_copy_pending = NULL;
  int ok = job->prepared && mb_host_clipboard_files_publish(job->prepared, job->expected);
  file_copy_release(job);
  return ok;
}
#endif
