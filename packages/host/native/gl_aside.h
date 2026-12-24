// Threads the GLES 3 renderer compiles on beside the one that draws (Linux, Android): the programs made ahead, and the
// 3D pipelines (gles_gpu3d.h). A process that exits while one of them is in the driver's compiler crashes (Mesa takes
// itself down in an exit handler), so none is ever let go of: `gl_aside_end` tells each to stop and waits for it.
#ifndef MB_GL_ASIDE_H
#define MB_GL_ASIDE_H

#include <pthread.h>
#include <stdlib.h>
#include <time.h>

typedef struct gl_aside {
  struct gl_aside *next;
  pthread_t thread;
  void (*run)(void *arg);
  void (*stop)(void *arg);  // from any thread, while `run` runs: has it return as soon as the driver lets it
  void *arg;                // malloc'd, freed once `run` has returned
  int over;
} gl_aside;

static pthread_mutex_t gl_aside_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gl_aside_cv = PTHREAD_COND_INITIALIZER;
// (all under gl_aside_mu)
static gl_aside *gl_asides;
static int gl_aside_ending, gl_aside_told;

static void *gl_aside_main(void *p) {
  gl_aside *a = (gl_aside *)p;
  a->run(a->arg);
  pthread_mutex_lock(&gl_aside_mu);
  a->over = 1;
  pthread_cond_broadcast(&gl_aside_cv);
  pthread_mutex_unlock(&gl_aside_mu);
  return NULL;
}

// Ends every one of them, however long the driver takes over the step it is in, and starts none after. Before `exit`,
// and by `exit` itself where nobody did.
static void gl_aside_end(void) {
  pthread_mutex_lock(&gl_aside_mu);
  gl_aside_ending = 1;
  for (gl_aside *a = gl_asides; a; a = a->next) {
    if (!a->over) a->stop(a->arg);
  }
  struct timespec late;
  clock_gettime(CLOCK_REALTIME, &late);
  late.tv_nsec += 100000000;
  if (late.tv_nsec >= 1000000000) late.tv_sec++, late.tv_nsec -= 1000000000;
  int said = 0;
  for (gl_aside *a = gl_asides; a;) {
    if (a->over) {
      a = a->next;
    } else if (said) {
      pthread_cond_wait(&gl_aside_cv, &gl_aside_mu);
    } else if (pthread_cond_timedwait(&gl_aside_cv, &gl_aside_mu, &late) != 0) {
      said = 1;
      if (!a->over) LOG("exit waits for a shader still being compiled");
    }
  }
  gl_aside *all = gl_asides;
  gl_asides = NULL;
  pthread_mutex_unlock(&gl_aside_mu);
  while (all) {
    gl_aside *next = all->next;
    pthread_join(all->thread, NULL);
    // (`arg` stays: the thread that draws may live on for as long as the process, and know it)
    free(all);
    all = next;
  }
}

// Runs `run(arg)` on a thread of its own. 0: it did not, and `arg` is the caller's still.
static int gl_aside_start(void (*run)(void *), void (*stop)(void *), void *arg) {
  gl_aside *a = (gl_aside *)calloc(1, sizeof *a);
  if (!a) return 0;
  a->run = run, a->stop = stop, a->arg = arg;
  gl_aside *done = NULL;
  pthread_mutex_lock(&gl_aside_mu);
  for (gl_aside **at = &gl_asides; *at;) {
    gl_aside *o = *at;
    if (!o->over) {
      at = &o->next;
      continue;
    }
    *at = o->next;
    o->next = done, done = o;
  }
  // (after the driver's own exit handlers, set as it was loaded: called before them)
  if (!gl_aside_told) gl_aside_told = atexit(gl_aside_end) == 0;
  int ok = !gl_aside_ending && gl_aside_told && pthread_create(&a->thread, NULL, gl_aside_main, a) == 0;
  if (ok) a->next = gl_asides, gl_asides = a;
  pthread_mutex_unlock(&gl_aside_mu);
  if (!ok) free(a);
  while (done) {
    gl_aside *next = done->next;
    pthread_join(done->thread, NULL);
    free(done->arg);
    free(done);
    done = next;
  }
  return ok;
}

#endif
