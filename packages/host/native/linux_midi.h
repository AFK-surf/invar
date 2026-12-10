// Linux MIDI 1.0 input (Web MIDI `requestMIDIAccess({sysex: false})` parity) via the ALSA sequencer,
// loaded at run time from libasound.so.2 (no build-time libasound dev dependency): without the
// library or /dev/snd/seq the state is UNAVAILABLE.
//
// One sequencer client with one input port of its own: opening an input subscribes that port to
// the source ("<client>:<port>", the ALSA address); hot-plug comes from the System Announce port
// 0:1, subscribed the same way, so nothing polls while idle. A detached worker thread sleeps in
// poll() on the sequencer's descriptors and a stop pipe; stop only writes that pipe (O(1), the
// render thread never joins) and the worker closes the sequencer and frees its session itself.
// Events are decoded (snd_midi_event_decode, running status off) and fed through the shared
// midi_buf.h parser, so SysEx is dropped exactly as everywhere else. Included from linux_stream.c.
#pragma once

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "midi_buf.h"

// The head of snd_seq_event_t (alsa/seq_event.h), the same on every Linux ABI: type at 0, the
// timestamp union at 4..11, source address (client, port) at 12..13, destination at 14..15, data at
// 16 (an announce's snd_seq_addr_t first). Only these fields are read; events are owned by ALSA.
typedef struct mb_seq_event {
  unsigned char type;
  unsigned char flags;
  unsigned char tag;
  unsigned char queue;
  unsigned int time[2];
  unsigned char source_client;
  unsigned char source_port;
  unsigned char dest_client;
  unsigned char dest_port;
  unsigned char data[12];
} mb_seq_event;

enum {
  MB_SEQ_OPEN_INPUT = 2,
  MB_SEQ_NONBLOCK = 1,
  MB_SEQ_PORT_CAP_READ = 1 << 0,
  MB_SEQ_PORT_CAP_WRITE = 1 << 1,
  MB_SEQ_PORT_CAP_SUBS_READ = 1 << 5,
  MB_SEQ_PORT_CAP_SUBS_WRITE = 1 << 6,
  MB_SEQ_PORT_CAP_NO_EXPORT = 1 << 7,
  MB_SEQ_PORT_TYPE_MIDI_GENERIC = 1 << 1,
  MB_SEQ_PORT_TYPE_APPLICATION = 1 << 20,
  MB_SEQ_CLIENT_SYSTEM = 0,
  MB_SEQ_PORT_SYSTEM_ANNOUNCE = 1,
  MB_SEQ_EVENT_CLIENT_START = 60,
  MB_SEQ_EVENT_CLIENT_EXIT = 61,
  MB_SEQ_EVENT_CLIENT_CHANGE = 62,
  MB_SEQ_EVENT_PORT_START = 63,
  MB_SEQ_EVENT_PORT_EXIT = 64,
  MB_SEQ_EVENT_PORT_CHANGE = 65,
  MB_SEQ_EVENT_SYSEX = 130,
};

typedef struct MBLinuxAlsa {
  int tried;
  int loaded;
  void *lib;
  int (*seq_open)(void **seq, const char *name, int streams, int mode);
  int (*seq_close)(void *seq);
  int (*seq_set_client_name)(void *seq, const char *name);
  int (*seq_client_id)(void *seq);
  int (*seq_create_simple_port)(void *seq, const char *name, unsigned int caps, unsigned int type);
  int (*seq_connect_from)(void *seq, int my_port, int src_client, int src_port);
  int (*seq_disconnect_from)(void *seq, int my_port, int src_client, int src_port);
  int (*seq_poll_descriptors_count)(void *seq, short events);
  int (*seq_poll_descriptors)(void *seq, struct pollfd *pfds, unsigned int space, short events);
  int (*seq_event_input)(void *seq, mb_seq_event **ev);
  size_t (*client_info_sizeof)(void);
  void (*client_info_set_client)(void *info, int client);
  int (*client_info_get_client)(const void *info);
  const char *(*client_info_get_name)(void *info);
  int (*seq_query_next_client)(void *seq, void *info);
  size_t (*port_info_sizeof)(void);
  void (*port_info_set_client)(void *info, int client);
  void (*port_info_set_port)(void *info, int port);
  int (*port_info_get_port)(const void *info);
  unsigned int (*port_info_get_capability)(const void *info);
  unsigned int (*port_info_get_type)(const void *info);
  const char *(*port_info_get_name)(const void *info);
  int (*seq_query_next_port)(void *seq, void *info);
  int (*midi_event_new)(size_t bufsize, void **dev);
  void (*midi_event_free)(void *dev);
  long (*midi_event_decode)(void *dev, unsigned char *buf, long count, const mb_seq_event *ev);
  void (*midi_event_no_status)(void *dev, int on);
  void (*midi_event_reset_decode)(void *dev);
} MBLinuxAlsa;

#define MB_LINUX_MIDI_MAX_OPEN 64

typedef struct LinuxMidiOpen {
  int32_t handle;  // 0: free slot
  int client;
  int port;
  MBMidiStreamParser parser;
} LinuxMidiOpen;

typedef struct LinuxMidiSession {
  void *seq;
  void *decoder;
  int my_client;
  int my_port;
  int stop_pipe[2];
  int stopped;  // under g_midi_lock
  uint64_t gen;
} LinuxMidiSession;

static MBLinuxAlsa g_alsa;
static pthread_mutex_t g_midi_lock = PTHREAD_MUTEX_INITIALIZER;
static MBMidiQueue g_midi_q;
static LinuxMidiSession *g_midi_sess = NULL;
static uint64_t g_midi_gen = 0;
static int32_t g_midi_next_handle = 0;
static LinuxMidiOpen g_midi_open[MB_LINUX_MIDI_MAX_OPEN];

static double mb_linux_midi_now_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);  // the clock of mb_host_now (linux_app.c mb_now_ms)
  return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
}

#define MB_ALSA_SYM(field, name)                                       \
  do {                                                                 \
    *(void **)(&g_alsa.field) = dlsym(g_alsa.lib, name);               \
    if (!g_alsa.field) ok = 0;                                         \
  } while (0)

static int mb_linux_alsa_load(void) {
  if (g_alsa.tried) return g_alsa.loaded;
  g_alsa.tried = 1;
  g_alsa.lib = dlopen("libasound.so.2", RTLD_NOW | RTLD_LOCAL);
  if (!g_alsa.lib) return 0;
  int ok = 1;
  MB_ALSA_SYM(seq_open, "snd_seq_open");
  MB_ALSA_SYM(seq_close, "snd_seq_close");
  MB_ALSA_SYM(seq_set_client_name, "snd_seq_set_client_name");
  MB_ALSA_SYM(seq_client_id, "snd_seq_client_id");
  MB_ALSA_SYM(seq_create_simple_port, "snd_seq_create_simple_port");
  MB_ALSA_SYM(seq_connect_from, "snd_seq_connect_from");
  MB_ALSA_SYM(seq_disconnect_from, "snd_seq_disconnect_from");
  MB_ALSA_SYM(seq_poll_descriptors_count, "snd_seq_poll_descriptors_count");
  MB_ALSA_SYM(seq_poll_descriptors, "snd_seq_poll_descriptors");
  MB_ALSA_SYM(seq_event_input, "snd_seq_event_input");
  MB_ALSA_SYM(client_info_sizeof, "snd_seq_client_info_sizeof");
  MB_ALSA_SYM(client_info_set_client, "snd_seq_client_info_set_client");
  MB_ALSA_SYM(client_info_get_client, "snd_seq_client_info_get_client");
  MB_ALSA_SYM(client_info_get_name, "snd_seq_client_info_get_name");
  MB_ALSA_SYM(seq_query_next_client, "snd_seq_query_next_client");
  MB_ALSA_SYM(port_info_sizeof, "snd_seq_port_info_sizeof");
  MB_ALSA_SYM(port_info_set_client, "snd_seq_port_info_set_client");
  MB_ALSA_SYM(port_info_set_port, "snd_seq_port_info_set_port");
  MB_ALSA_SYM(port_info_get_port, "snd_seq_port_info_get_port");
  MB_ALSA_SYM(port_info_get_capability, "snd_seq_port_info_get_capability");
  MB_ALSA_SYM(port_info_get_type, "snd_seq_port_info_get_type");
  MB_ALSA_SYM(port_info_get_name, "snd_seq_port_info_get_name");
  MB_ALSA_SYM(seq_query_next_port, "snd_seq_query_next_port");
  MB_ALSA_SYM(midi_event_new, "snd_midi_event_new");
  MB_ALSA_SYM(midi_event_free, "snd_midi_event_free");
  MB_ALSA_SYM(midi_event_decode, "snd_midi_event_decode");
  MB_ALSA_SYM(midi_event_no_status, "snd_midi_event_no_status");
  MB_ALSA_SYM(midi_event_reset_decode, "snd_midi_event_reset_decode");
  if (!ok) {
    dlclose(g_alsa.lib);
    g_alsa.lib = NULL;
    return 0;
  }
  g_alsa.loaded = 1;
  return 1;
}

#undef MB_ALSA_SYM

static void mb_linux_midi_session_free(LinuxMidiSession *s) {
  if (!s) return;
  if (s->decoder) g_alsa.midi_event_free(s->decoder);
  if (s->seq) g_alsa.seq_close(s->seq);
  if (s->stop_pipe[0] >= 0) close(s->stop_pipe[0]);
  if (s->stop_pipe[1] >= 0) close(s->stop_pipe[1]);
  free(s);
}

// Under g_midi_lock: hands every pending sequencer event to the queue. Returns the wake flag.
static int mb_linux_midi_drain_locked(LinuxMidiSession *s) {
  int wake = 0;
  for (;;) {
    mb_seq_event *ev = NULL;
    int r = g_alsa.seq_event_input(s->seq, &ev);
    if (r == -ENOSPC) continue;  // the kernel queue overran: events were lost, keep reading
    if (r < 0 || !ev) break;
    if (ev->source_client == MB_SEQ_CLIENT_SYSTEM && ev->source_port == MB_SEQ_PORT_SYSTEM_ANNOUNCE) {
      switch (ev->type) {
        case MB_SEQ_EVENT_CLIENT_START:
        case MB_SEQ_EVENT_CLIENT_EXIT:
        case MB_SEQ_EVENT_CLIENT_CHANGE:
        case MB_SEQ_EVENT_PORT_START:
        case MB_SEQ_EVENT_PORT_EXIT:
        case MB_SEQ_EVENT_PORT_CHANGE:
          if (ev->data[0] != (unsigned char)s->my_client) wake |= mb_midi_queue_bump_inputs(&g_midi_q);
          break;
        default:
          break;
      }
      continue;
    }
    if (ev->type == MB_SEQ_EVENT_SYSEX) continue;
    unsigned char bytes[16];
    g_alsa.midi_event_reset_decode(s->decoder);
    long n = g_alsa.midi_event_decode(s->decoder, bytes, (long)sizeof(bytes), ev);
    if (n <= 0) continue;
    double t = mb_linux_midi_now_ms();
    for (int i = 0; i < MB_LINUX_MIDI_MAX_OPEN; i++) {
      LinuxMidiOpen *o = &g_midi_open[i];
      if (o->handle <= 0 || o->client != ev->source_client || o->port != ev->source_port) continue;
      wake |= mb_midi_parser_feed(&o->parser, &g_midi_q, o->handle, bytes, (size_t)n, t);
    }
  }
  return wake;
}

static void *mb_linux_midi_worker(void *arg) {
  LinuxMidiSession *s = (LinuxMidiSession *)arg;
  struct pollfd fds[9];
  for (;;) {
    pthread_mutex_lock(&g_midi_lock);
    int stopped = s->stopped;
    int n = 0;
    if (!stopped) {
      n = g_alsa.seq_poll_descriptors(s->seq, fds, 8, POLLIN);
      if (n < 0) n = 0;
    }
    pthread_mutex_unlock(&g_midi_lock);
    if (stopped) break;
    fds[n].fd = s->stop_pipe[0];
    fds[n].events = POLLIN;
    fds[n].revents = 0;
    int r = poll(fds, (nfds_t)(n + 1), -1);
    int broken = r < 0 && errno != EINTR;
    for (int i = 0; i < n && r > 0; i++) {
      if (fds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) broken = 1;
    }
    pthread_mutex_lock(&g_midi_lock);
    int wake = 0;
    if (!s->stopped && broken) {
      wake = mb_midi_queue_set_state(&g_midi_q, MB_MIDI_STATE_ERROR);
    } else if (!s->stopped && g_midi_q.state == MB_MIDI_STATE_ACTIVE) {
      wake = mb_linux_midi_drain_locked(s);
    }
    pthread_mutex_unlock(&g_midi_lock);
    if (wake) mb_app_wake();
    if (broken) {
      // The sequencer went away: keep the session (the render thread may still name it) until stop.
      for (;;) {
        pthread_mutex_lock(&g_midi_lock);
        int done = s->stopped;
        pthread_mutex_unlock(&g_midi_lock);
        if (done) break;
        struct pollfd pf = {s->stop_pipe[0], POLLIN, 0};
        if (poll(&pf, 1, -1) < 0 && errno != EINTR) {
          struct timespec nap = {0, 100000000};
          nanosleep(&nap, NULL);
        }
      }
      break;
    }
  }
  // Nothing else reaches the session once stop cleared g_midi_sess under the lock.
  mb_linux_midi_session_free(s);
  return NULL;
}

// Under g_midi_lock: ports that may be opened (readable, subscribable, exported; not ours or the system's).
static void mb_linux_midi_each_source_locked(LinuxMidiSession *s, void (*f)(void *ctx, int client, int port,
                                                                               const char *name),
                                             void *ctx) {
  void *ci = calloc(1, g_alsa.client_info_sizeof());
  void *pi = calloc(1, g_alsa.port_info_sizeof());
  if (ci && pi) {
    g_alsa.client_info_set_client(ci, -1);
    while (g_alsa.seq_query_next_client(s->seq, ci) >= 0) {
      int client = g_alsa.client_info_get_client(ci);
      if (client == MB_SEQ_CLIENT_SYSTEM || client == s->my_client) continue;
      g_alsa.port_info_set_client(pi, client);
      g_alsa.port_info_set_port(pi, -1);
      while (g_alsa.seq_query_next_port(s->seq, pi) >= 0) {
        unsigned int caps = g_alsa.port_info_get_capability(pi);
        unsigned int want = MB_SEQ_PORT_CAP_READ | MB_SEQ_PORT_CAP_SUBS_READ;
        if ((caps & want) != want || (caps & MB_SEQ_PORT_CAP_NO_EXPORT)) continue;
        const char *name = g_alsa.port_info_get_name(pi);
        if (!name || !name[0]) name = g_alsa.client_info_get_name(ci);
        f(ctx, client, g_alsa.port_info_get_port(pi), name && name[0] ? name : "MIDI Input");
      }
    }
  }
  free(ci);
  free(pi);
}

static void mb_linux_midi_list_one(void *ctx, int client, int port, const char *name) {
  char id[32];
  snprintf(id, sizeof(id), "%d:%d", client, port);
  mb_midi_json_add((MBMidiJson *)ctx, id, name);
}

typedef struct MBLinuxMidiFind {
  int client;
  int port;
  int found;
} MBLinuxMidiFind;

static void mb_linux_midi_find_one(void *ctx, int client, int port, const char *name) {
  (void)name;
  MBLinuxMidiFind *f = (MBLinuxMidiFind *)ctx;
  if (client == f->client && port == f->port) f->found = 1;
}

int32_t mb_host_midi_start(void) {
  pthread_mutex_lock(&g_midi_lock);
  if (g_midi_sess) {
    pthread_mutex_unlock(&g_midi_lock);
    return 1;
  }
  g_midi_gen += 1;
  int32_t seq = g_midi_q.inputs_seq;
  mb_midi_queue_init(&g_midi_q);
  g_midi_q.inputs_seq = seq;
  pthread_mutex_unlock(&g_midi_lock);

  LinuxMidiSession *s = NULL;
  int ok = mb_linux_alsa_load();
  if (ok) {
    s = (LinuxMidiSession *)calloc(1, sizeof(LinuxMidiSession));
    ok = s != NULL;
  }
  if (ok) {
    s->stop_pipe[0] = s->stop_pipe[1] = -1;
    s->my_port = -1;
    ok = g_alsa.seq_open(&s->seq, "default", MB_SEQ_OPEN_INPUT, MB_SEQ_NONBLOCK) >= 0 && s->seq;
    if (!ok) s->seq = NULL;
  }
  if (ok) {
    g_alsa.seq_set_client_name(s->seq, "Invar MIDI");
    s->my_client = g_alsa.seq_client_id(s->seq);
    s->my_port = g_alsa.seq_create_simple_port(s->seq, "Invar MIDI In",
                                               MB_SEQ_PORT_CAP_WRITE | MB_SEQ_PORT_CAP_SUBS_WRITE,
                                               MB_SEQ_PORT_TYPE_MIDI_GENERIC | MB_SEQ_PORT_TYPE_APPLICATION);
    ok = s->my_client >= 0 && s->my_port >= 0;
  }
  if (ok) {
    ok = g_alsa.midi_event_new(16, &s->decoder) >= 0 && s->decoder;
    if (!ok) s->decoder = NULL;
  }
  if (ok) {
    g_alsa.midi_event_no_status(s->decoder, 1);
    // hot-plug notices; without them inputs still work, the list just is not told to move
    g_alsa.seq_connect_from(s->seq, s->my_port, MB_SEQ_CLIENT_SYSTEM, MB_SEQ_PORT_SYSTEM_ANNOUNCE);
    ok = pipe(s->stop_pipe) == 0;
    if (!ok) s->stop_pipe[0] = s->stop_pipe[1] = -1;
  }
  if (ok) {
    fcntl(s->stop_pipe[0], F_SETFD, FD_CLOEXEC);
    fcntl(s->stop_pipe[1], F_SETFD, FD_CLOEXEC);
    fcntl(s->stop_pipe[1], F_SETFL, O_NONBLOCK);
  }

  pthread_mutex_lock(&g_midi_lock);
  if (ok) {
    s->gen = g_midi_gen;
    pthread_t th;
    if (pthread_create(&th, NULL, mb_linux_midi_worker, s) == 0) {
      pthread_detach(th);  // the worker owns the session and frees it; zero render-thread join
      g_midi_sess = s;
      s = NULL;
      mb_midi_queue_set_state(&g_midi_q, MB_MIDI_STATE_ACTIVE);
      mb_midi_queue_bump_inputs(&g_midi_q);
    } else {
      mb_midi_queue_set_state(&g_midi_q, MB_MIDI_STATE_ERROR);
    }
  } else {
    mb_midi_queue_set_state(&g_midi_q, MB_MIDI_STATE_UNAVAILABLE);
  }
  g_midi_q.notify_dirty = 0;  // the caller polls right away
  int started = g_midi_sess != NULL;
  pthread_mutex_unlock(&g_midi_lock);
  if (s) mb_linux_midi_session_free(s);
  return started;
}

void mb_host_midi_stop(void) {
  pthread_mutex_lock(&g_midi_lock);
  g_midi_gen += 1;
  LinuxMidiSession *s = g_midi_sess;
  g_midi_sess = NULL;
  if (s) {
    s->stopped = 1;
    char b = 1;
    ssize_t w = write(s->stop_pipe[1], &b, 1);
    (void)w;
  }
  memset(g_midi_open, 0, sizeof(g_midi_open));
  mb_midi_queue_clear(&g_midi_q);
  mb_midi_queue_set_state(&g_midi_q, MB_MIDI_STATE_IDLE);
  g_midi_q.notify_dirty = 0;
  pthread_mutex_unlock(&g_midi_lock);
}

char *mb_host_midi_inputs(void) {
  MBMidiJson j;
  mb_midi_json_begin(&j);
  pthread_mutex_lock(&g_midi_lock);
  if (g_midi_sess) mb_linux_midi_each_source_locked(g_midi_sess, mb_linux_midi_list_one, &j);
  pthread_mutex_unlock(&g_midi_lock);
  return mb_midi_json_end(&j);
}

int32_t mb_host_midi_open(const char *id) {
  if (!id || !id[0]) return 0;
  int client = -1, port = -1, used = 0;
  if (sscanf(id, "%d:%d%n", &client, &port, &used) != 2 || id[used] != '\0' || client < 0 || port < 0) return 0;
  int32_t handle = 0;
  pthread_mutex_lock(&g_midi_lock);
  LinuxMidiSession *s = g_midi_sess;
  if (s) {
    MBLinuxMidiFind f = {client, port, 0};
    mb_linux_midi_each_source_locked(s, mb_linux_midi_find_one, &f);
    int slot = -1, shared = 0;
    for (int i = 0; i < MB_LINUX_MIDI_MAX_OPEN; i++) {
      if (g_midi_open[i].handle == 0 && slot < 0) slot = i;
      if (g_midi_open[i].handle > 0 && g_midi_open[i].client == client && g_midi_open[i].port == port) shared = 1;
    }
    // one subscription per source, however many handles read it
    if (f.found && slot >= 0 && (shared || g_alsa.seq_connect_from(s->seq, s->my_port, client, port) >= 0)) {
      g_midi_next_handle = g_midi_next_handle >= 0x7FFFFFFE ? 1 : g_midi_next_handle + 1;
      handle = g_midi_next_handle;
      g_midi_open[slot].handle = handle;
      g_midi_open[slot].client = client;
      g_midi_open[slot].port = port;
      mb_midi_parser_reset(&g_midi_open[slot].parser);
    }
  }
  pthread_mutex_unlock(&g_midi_lock);
  return handle;
}

void mb_host_midi_close(int32_t handle) {
  if (handle <= 0) return;
  pthread_mutex_lock(&g_midi_lock);
  for (int i = 0; i < MB_LINUX_MIDI_MAX_OPEN; i++) {
    LinuxMidiOpen *o = &g_midi_open[i];
    if (o->handle != handle) continue;
    int client = o->client, port = o->port;
    memset(o, 0, sizeof(*o));
    int shared = 0;
    for (int k = 0; k < MB_LINUX_MIDI_MAX_OPEN; k++) {
      if (g_midi_open[k].handle > 0 && g_midi_open[k].client == client && g_midi_open[k].port == port) shared = 1;
    }
    if (!shared && g_midi_sess) g_alsa.seq_disconnect_from(g_midi_sess->seq, g_midi_sess->my_port, client, port);
    break;
  }
  mb_midi_queue_forget(&g_midi_q, handle);
  pthread_mutex_unlock(&g_midi_lock);
}

int32_t mb_host_midi_poll(double *out, int32_t max_len) {
  pthread_mutex_lock(&g_midi_lock);
  int32_t n = mb_midi_queue_drain(&g_midi_q, out, max_len);
  pthread_mutex_unlock(&g_midi_lock);
  return n;
}

void mb_midi_tell(mb_outside_fn f) {
  int32_t st = 0, seq = 0;
  pthread_mutex_lock(&g_midi_lock);
  int has = mb_midi_queue_take_notify(&g_midi_q, &st, &seq);
  pthread_mutex_unlock(&g_midi_lock);
  if (has && f) f(MB_OUTSIDE_MIDI, st, seq);
}
