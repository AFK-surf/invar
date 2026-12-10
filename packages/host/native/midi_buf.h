// Shared pure C99 MIDI 1.0 input core for every native host (apple_midi.h, win_midi.h,
// linux_midi.h): the `sysex: false` status-byte length table, a bounded zero-allocation event
// ring drained by `mb_host_midi_poll`, a byte-stream parser (running status, interleaved
// real-time bytes, SysEx dropped), a UMP 32-bit MIDI 1.0 decoder and a JSON device-list builder.
//
// Nothing here locks: each host guards its one `MBMidiQueue` with its own mutex. Pushing never
// allocates, so it is safe on real-time MIDI driver threads.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define MB_MIDI_RING_CAP 512

enum {
  MB_MIDI_STATE_IDLE = 0,
  MB_MIDI_STATE_ACTIVE = 1,
  MB_MIDI_STATE_UNAVAILABLE = 2,
  MB_MIDI_STATE_ERROR = 3,
};

// Byte length of a complete MIDI 1.0 message starting with `status`, or 0 when the byte is not
// delivered with `sysex: false` (SysEx 0xF0 / 0xF7, undefined 0xF4 0xF5 0xF9 0xFD, data bytes).
static inline int mb_midi_msg_len(uint8_t status) {
  if (status < 0x80) return 0;
  if (status < 0xC0) return 3;  // note off/on, poly pressure, control change
  if (status < 0xE0) return 2;  // program change, channel pressure
  if (status < 0xF0) return 3;  // pitch bend
  switch (status) {
    case 0xF1: return 2;  // MTC quarter frame
    case 0xF2: return 3;  // song position
    case 0xF3: return 2;  // song select
    case 0xF6: return 1;  // tune request
    case 0xF8: case 0xFA: case 0xFB: case 0xFC: case 0xFE: case 0xFF: return 1;  // real-time
    default: return 0;
  }
}

// `len` in bits 24..31, the three bytes below: at most 26 significant bits, exact in a double.
static inline uint32_t mb_midi_pack(uint8_t len, uint8_t b0, uint8_t b1, uint8_t b2) {
  return ((uint32_t)len << 24) | ((uint32_t)b0 << 16) | ((uint32_t)b1 << 8) | (uint32_t)b2;
}

typedef struct MBMidiEvent {
  int32_t handle;
  uint8_t len;
  uint8_t b0, b1, b2;
  double time_ms;
} MBMidiEvent;

typedef struct MBMidiQueue {
  MBMidiEvent ring[MB_MIDI_RING_CAP];
  int32_t head;          // index of the oldest event
  int32_t count;         // events held
  int32_t state;         // MB_MIDI_STATE_*
  int32_t inputs_seq;    // moves on each time the set of inputs may have changed
  int32_t dropped;       // events refused while full since the last drain
  int32_t notify_dirty;  // something to tell the app since the last mb_midi_queue_take_notify
} MBMidiQueue;

static inline void mb_midi_queue_init(MBMidiQueue *q) {
  memset(q, 0, sizeof(*q));
  q->state = MB_MIDI_STATE_IDLE;
}

// Marks the queue as having news; returns 1 when it had none (the caller wakes the app once).
static inline int mb_midi_queue_mark(MBMidiQueue *q) {
  int was = q->notify_dirty;
  q->notify_dirty = 1;
  return was ? 0 : 1;
}

static inline int mb_midi_queue_set_state(MBMidiQueue *q, int32_t state) {
  if (q->state == state) return 0;
  q->state = state;
  return mb_midi_queue_mark(q);
}

static inline int mb_midi_queue_bump_inputs(MBMidiQueue *q) {
  q->inputs_seq = q->inputs_seq >= 0x7FFFFFFE ? 1 : q->inputs_seq + 1;
  return mb_midi_queue_mark(q);
}

// Drops held events (stop / close all); the state and inputs sequence stay.
static inline void mb_midi_queue_clear(MBMidiQueue *q) {
  q->head = 0;
  q->count = 0;
  q->dropped = 0;
}

// Drops held events of one closed input handle, keeping the others in order.
static inline void mb_midi_queue_forget(MBMidiQueue *q, int32_t handle) {
  int32_t kept = 0;
  for (int32_t i = 0; i < q->count; i++) {
    MBMidiEvent e = q->ring[(q->head + i) % MB_MIDI_RING_CAP];
    if (e.handle == handle) continue;
    q->ring[(q->head + kept) % MB_MIDI_RING_CAP] = e;
    kept++;
  }
  q->count = kept;
}

// Queues one complete message; returns 1 when the app must be woken. Full: counted in `dropped`.
static inline int mb_midi_queue_push(MBMidiQueue *q, int32_t handle, uint8_t len, uint8_t b0, uint8_t b1,
                                     uint8_t b2, double time_ms) {
  if (len < 1 || len > 3) return 0;
  if (q->count >= MB_MIDI_RING_CAP) {
    if (q->dropped < 0x7FFFFFFF) q->dropped++;
    return mb_midi_queue_mark(q);
  }
  MBMidiEvent *e = &q->ring[(q->head + q->count) % MB_MIDI_RING_CAP];
  e->handle = handle;
  e->len = len;
  e->b0 = b0;
  e->b1 = (uint8_t)(len > 1 ? b1 : 0);
  e->b2 = (uint8_t)(len > 2 ? b2 : 0);
  e->time_ms = time_ms;
  q->count++;
  return mb_midi_queue_mark(q);
}

// Takes the pending notice (state, inputs sequence) for the host's outside event.
static inline int mb_midi_queue_take_notify(MBMidiQueue *q, int32_t *state, int32_t *seq) {
  if (!q->notify_dirty) return 0;
  q->notify_dirty = 0;
  if (state) *state = q->state;
  if (seq) *seq = q->inputs_seq;
  return 1;
}

// out = [state, inputs_seq, dropped, n, (handle, packed, time_ms) * n]; returns 4 + 3n (0 when
// max_len < 4). Takes the oldest events that fit; `dropped` restarts from 0.
static inline int32_t mb_midi_queue_drain(MBMidiQueue *q, double *out, int32_t max_len) {
  if (!out || max_len < 4) return 0;
  int32_t room = (max_len - 4) / 3;
  int32_t n = q->count < room ? q->count : room;
  out[0] = (double)q->state;
  out[1] = (double)q->inputs_seq;
  out[2] = (double)q->dropped;
  out[3] = (double)n;
  q->dropped = 0;
  for (int32_t i = 0; i < n; i++) {
    const MBMidiEvent *e = &q->ring[q->head];
    out[4 + i * 3] = (double)e->handle;
    out[5 + i * 3] = (double)mb_midi_pack(e->len, e->b0, e->b1, e->b2);
    out[6 + i * 3] = e->time_ms;
    q->head = (q->head + 1) % MB_MIDI_RING_CAP;
    q->count--;
  }
  if (q->count == 0) q->head = 0;
  return 4 + n * 3;
}

// ---- Byte stream parser (raw MIDI 1.0 wire bytes, one per input) ----

typedef struct MBMidiStreamParser {
  uint8_t running;   // channel voice running status, 0 none
  uint8_t in_sysex;  // inside 0xF0 .. 0xF7 (dropped)
  uint8_t need;      // bytes of the message being gathered, 0 none
  uint8_t have;
  uint8_t msg[3];
} MBMidiStreamParser;

static inline void mb_midi_parser_reset(MBMidiStreamParser *p) { memset(p, 0, sizeof(*p)); }

static inline int mb_midi_parser_byte(MBMidiStreamParser *p, MBMidiQueue *q, int32_t handle, uint8_t b,
                                      double time_ms) {
  if (b >= 0xF8) {
    // Real-time bytes may appear anywhere (even inside SysEx or a message) and change nothing.
    return mb_midi_msg_len(b) == 1 ? mb_midi_queue_push(q, handle, 1, b, 0, 0, time_ms) : 0;
  }
  if (b >= 0x80) {
    p->in_sysex = (uint8_t)(b == 0xF0);
    p->need = 0;
    p->have = 0;
    if (b >= 0xF0) {
      p->running = 0;  // system common and SysEx bounds cancel running status
      int len = mb_midi_msg_len(b);
      if (len == 1) return mb_midi_queue_push(q, handle, 1, b, 0, 0, time_ms);
      if (len > 1) {
        p->msg[0] = b;
        p->have = 1;
        p->need = (uint8_t)len;
      }
      return 0;
    }
    p->running = b;
    p->msg[0] = b;
    p->have = 1;
    p->need = (uint8_t)mb_midi_msg_len(b);
    return 0;
  }
  if (p->in_sysex) return 0;
  if (p->need == 0) {
    if (!p->running) return 0;  // stray data byte
    p->msg[0] = p->running;
    p->have = 1;
    p->need = (uint8_t)mb_midi_msg_len(p->running);
  }
  p->msg[p->have++] = b;
  if (p->have < p->need) return 0;
  uint8_t len = p->need;
  p->need = 0;
  p->have = 0;
  return mb_midi_queue_push(q, handle, len, p->msg[0], p->msg[1], (uint8_t)(len > 2 ? p->msg[2] : 0), time_ms);
}

// Feeds wire bytes; returns 1 when the app must be woken.
static inline int mb_midi_parser_feed(MBMidiStreamParser *p, MBMidiQueue *q, int32_t handle, const uint8_t *data,
                                      size_t n, double time_ms) {
  int wake = 0;
  for (size_t i = 0; i < n; i++) wake |= mb_midi_parser_byte(p, q, handle, data[i], time_ms);
  return wake;
}

// ---- Universal MIDI Packet (CoreMIDI kMIDIProtocol_1_0 MIDIEventList) ----

// 32-bit words of one UMP by its message type (top nibble of its first word).
static inline int mb_midi_ump_words(uint32_t mt) {
  static const uint8_t words[16] = {1, 1, 1, 2, 2, 4, 1, 1, 2, 2, 2, 3, 3, 4, 4, 4};
  return words[mt & 0xF];
}

// One UMP word of type 0x1 (system common / real-time) or 0x2 (MIDI 1.0 channel voice); every
// other type (utility, SysEx7 0x3, SysEx8 0x5, MIDI 2.0 ...) is dropped. Returns the wake flag.
static inline int mb_midi_push_ump32(MBMidiQueue *q, int32_t handle, uint32_t word, double time_ms) {
  uint32_t mt = word >> 28;
  uint8_t b0 = (uint8_t)(word >> 16), b1 = (uint8_t)(word >> 8), b2 = (uint8_t)word;
  if (mt == 0x2) {
    if (b0 < 0x80 || b0 >= 0xF0) return 0;
  } else if (mt == 0x1) {
    if (b0 < 0xF0) return 0;
  } else {
    return 0;
  }
  int len = mb_midi_msg_len(b0);
  if (len == 0) return 0;
  if (len > 1 && b1 >= 0x80) return 0;
  if (len > 2 && b2 >= 0x80) return 0;
  return mb_midi_queue_push(q, handle, (uint8_t)len, b0, b1, b2, time_ms);
}

// A packet of `n` words holding whole UMPs back to back.
static inline int mb_midi_push_ump_words(MBMidiQueue *q, int32_t handle, const uint32_t *words, uint32_t n,
                                         double time_ms) {
  int wake = 0;
  uint32_t i = 0;
  while (i < n) {
    uint32_t size = (uint32_t)mb_midi_ump_words(words[i] >> 28);
    if (i + size > n) break;
    if (size == 1) wake |= mb_midi_push_ump32(q, handle, words[i], time_ms);
    i += size;
  }
  return wake;
}

// ---- JSON device list: [{"id":"...","name":"..."}, ...] (malloc'd, the caller frees) ----

typedef struct MBMidiJson {
  char *buf;
  size_t len;
  size_t cap;
  int count;
  int failed;
} MBMidiJson;

static inline void mb_midi_json_put(MBMidiJson *j, const char *s, size_t n) {
  if (j->failed) return;
  if (j->len + n + 1 > j->cap) {
    size_t cap = j->cap ? j->cap : 64;
    while (j->len + n + 1 > cap) cap *= 2;
    char *nb = (char *)realloc(j->buf, cap);
    if (!nb) {
      j->failed = 1;
      return;
    }
    j->buf = nb;
    j->cap = cap;
  }
  memcpy(j->buf + j->len, s, n);
  j->len += n;
  j->buf[j->len] = '\0';
}

// Length of the valid UTF-8 sequence at s[0..n), 0 when it is not one.
static inline size_t mb_midi_utf8_seq(const unsigned char *s, size_t n) {
  unsigned char c = s[0];
  size_t len;
  uint32_t cp;
  if (c < 0x80) return 1;
  if (c >= 0xC2 && c <= 0xDF) { len = 2; cp = c & 0x1F; }
  else if (c >= 0xE0 && c <= 0xEF) { len = 3; cp = c & 0x0F; }
  else if (c >= 0xF0 && c <= 0xF4) { len = 4; cp = c & 0x07; }
  else return 0;
  if (len > n) return 0;
  for (size_t i = 1; i < len; i++) {
    if ((s[i] & 0xC0) != 0x80) return 0;
    cp = (cp << 6) | (s[i] & 0x3F);
  }
  if ((len == 3 && cp < 0x800) || (len == 4 && (cp < 0x10000 || cp > 0x10FFFF))) return 0;
  if (cp >= 0xD800 && cp <= 0xDFFF) return 0;
  return len;
}

// Appends `s` as a JSON string: quotes, backslashes and control bytes escaped, bytes that are not
// UTF-8 replaced by U+FFFD, so any name a driver reports gives valid JSON.
static inline void mb_midi_json_str(MBMidiJson *j, const char *s) {
  static const char hex[] = "0123456789abcdef";
  mb_midi_json_put(j, "\"", 1);
  const unsigned char *u = (const unsigned char *)(s ? s : "");
  size_t n = strlen((const char *)u);
  size_t i = 0;
  while (i < n) {
    unsigned char c = u[i];
    if (c == '"' || c == '\\') {
      char e[2] = {'\\', (char)c};
      mb_midi_json_put(j, e, 2);
      i++;
    } else if (c < 0x20) {
      char e[6] = {'\\', 'u', '0', '0', hex[c >> 4], hex[c & 0xF]};
      mb_midi_json_put(j, e, 6);
      i++;
    } else {
      size_t len = mb_midi_utf8_seq(u + i, n - i);
      if (len == 0) {
        mb_midi_json_put(j, "\\ufffd", 6);
        i++;
      } else {
        mb_midi_json_put(j, (const char *)u + i, len);
        i += len;
      }
    }
  }
  mb_midi_json_put(j, "\"", 1);
}

static inline void mb_midi_json_begin(MBMidiJson *j) {
  memset(j, 0, sizeof(*j));
  mb_midi_json_put(j, "[", 1);
}

static inline void mb_midi_json_add(MBMidiJson *j, const char *id, const char *name) {
  mb_midi_json_put(j, j->count ? ",{\"id\":" : "{\"id\":", j->count ? 7 : 6);
  mb_midi_json_str(j, id);
  mb_midi_json_put(j, ",\"name\":", 8);
  mb_midi_json_str(j, name);
  mb_midi_json_put(j, "}", 1);
  j->count++;
}

// The finished list (never NULL unless out of memory even for "[]").
static inline char *mb_midi_json_end(MBMidiJson *j) {
  mb_midi_json_put(j, "]", 1);
  if (j->failed) {
    free(j->buf);
    char *empty = (char *)malloc(3);
    if (empty) memcpy(empty, "[]", 3);
    return empty;
  }
  return j->buf;
}

// Simple 64-bit FNV-1a over a device list, to tell whether hot-plugging changed it.
static inline uint64_t mb_midi_fnv1a(uint64_t h, const char *s) {
  if (h == 0) h = 1469598103934665603ULL;
  for (const unsigned char *u = (const unsigned char *)(s ? s : ""); *u; u++) {
    h ^= *u;
    h *= 1099511628211ULL;
  }
  h ^= 0xFF;
  h *= 1099511628211ULL;
  return h;
}
