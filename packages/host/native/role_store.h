// Included by the desktop hosts after role_write. Window callbacks only copy the new table.
// A single writer coalesces closes and finishes before clean exit.
#ifndef MB_ROLE_STORE_H
#define MB_ROLE_STORE_H
#include "role_size.h"

#define MB_ROLE_QUIT_WAIT_MS 1500

static MbRoleSizes roles_kept, role_pending;
static int role_writing, role_dirty, roles_changed;

static const WinSlot *role_same(const WinSlot *slot) {
  const WinSlot *same = NULL;
  for (int k = 1; k < MB_WINS; k++) {
    const WinSlot *other = &win_slots[k];
#ifdef _WIN32
    if (!other->h) continue;
#else
    if (!other->win) continue;
#endif
    if (other != slot && !other->closing && mb_role_same(&slot->size_role, &other->size_role) &&
        (!same || other->opened > same->opened))
      same = other;
  }
  return same;
}

#ifdef _WIN32
static SRWLOCK role_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE role_done = CONDITION_VARIABLE_INIT;
#define ROLE_LOCK() AcquireSRWLockExclusive(&role_lock)
#define ROLE_UNLOCK() ReleaseSRWLockExclusive(&role_lock)
static DWORD WINAPI role_writer(void *arg) {
#else
static GMutex role_lock;
static GCond role_done;
#define ROLE_LOCK() g_mutex_lock(&role_lock)
#define ROLE_UNLOCK() g_mutex_unlock(&role_lock)
static gpointer role_writer(gpointer arg) {
#endif
  (void)arg;
  ROLE_LOCK();
  while (role_dirty) {
    MbRoleSizes next = role_pending;
    role_dirty = 0;
    ROLE_UNLOCK();
    mb_role_seal(&next);
    role_write(&next);
    ROLE_LOCK();
  }
  role_writing = 0;
#ifdef _WIN32
  WakeConditionVariable(&role_done);
#else
  g_cond_signal(&role_done);
#endif
  ROLE_UNLOCK();
  return 0;
}

static void role_save(int quitting) {
  if (!role_path[0]) return;
  ROLE_LOCK();
  if (roles_changed) {
    role_pending = roles_kept;
    role_dirty = 1;
    roles_changed = 0;
  }
  if (role_dirty && !role_writing) {
#ifdef _WIN32
    role_writing = QueueUserWorkItem(role_writer, NULL, WT_EXECUTEDEFAULT) != 0;
#else
    GThread *thread = g_thread_try_new("window-sizes", role_writer, NULL, NULL);
    role_writing = thread != NULL;
    if (thread) g_thread_unref(thread);
#endif
  }
  // A stalled filesystem must not hold up quit. The previous file stays intact.
  if (quitting && role_writing) {
#ifdef _WIN32
    ULONGLONG until = GetTickCount64() + MB_ROLE_QUIT_WAIT_MS;
    while (role_writing) {
      ULONGLONG now = GetTickCount64();
      if (now >= until || !SleepConditionVariableSRW(&role_done, &role_lock, (DWORD)(until - now), 0)) break;
    }
#else
    gint64 until = g_get_monotonic_time() + MB_ROLE_QUIT_WAIT_MS * G_TIME_SPAN_MILLISECOND;
    while (role_writing && g_cond_wait_until(&role_done, &role_lock, until)) {}
#endif
  }
  ROLE_UNLOCK();
}
#undef ROLE_LOCK
#undef ROLE_UNLOCK
#endif
