#ifndef INVAR_LINUX_PAGE_KEYS_H
#define INVAR_LINUX_PAGE_KEYS_H

#include <stdint.h>
#include <string.h>

// ---- WebKitGTK re-injected event deduplication ----
// When a WebKitGTK page does not consume a GDK_KEY_PRESS, WebKitGTK re-injects the same GdkEvent* via
// gdk_display_put_event so GTK delivers it again through capture-phase on_event. Track offered events in a small
// ring keyed by (event pointer, time, keycode, keyval, state) and consume (clear) the slot on match so a re-injected
// press is neither asked of the app twice nor misclassified as auto-repeat.

#define MB_LINUX_OFFERED_CAP 8

typedef struct {
  int used;
  const void *ev;
  uint32_t time;
  uint32_t keycode;
  uint32_t keyval;
  uint32_t state;
} MBLinuxOfferedEvent;

typedef struct {
  MBLinuxOfferedEvent slots[MB_LINUX_OFFERED_CAP];
  int next;
} MBLinuxOfferedEvents;

static inline int mb_linux_offered_consume(MBLinuxOfferedEvents *o, const void *ev, uint32_t time,
                                           uint32_t keycode, uint32_t keyval, uint32_t state) {
  if (!o || !ev) return 0;
  for (int i = 0; i < MB_LINUX_OFFERED_CAP; i++) {
    MBLinuxOfferedEvent *s = &o->slots[i];
    if (s->used && s->ev == ev && s->time == time && s->keycode == keycode && s->keyval == keyval &&
        s->state == state) {
      memset(s, 0, sizeof *s);
      return 1;
    }
  }
  return 0;
}

static inline void mb_linux_offered_mark(MBLinuxOfferedEvents *o, const void *ev, uint32_t time,
                                         uint32_t keycode, uint32_t keyval, uint32_t state) {
  if (!o || !ev) return;
  for (int i = 0; i < MB_LINUX_OFFERED_CAP; i++) {
    MBLinuxOfferedEvent *s = &o->slots[i];
    if (s->used && s->ev == ev && s->time == time && s->keycode == keycode && s->keyval == keyval &&
        s->state == state) {
      return;
    }
  }
  MBLinuxOfferedEvent *slot = &o->slots[o->next];
  o->next = (o->next + 1) % MB_LINUX_OFFERED_CAP;
  slot->used = 1;
  slot->ev = ev;
  slot->time = time;
  slot->keycode = keycode;
  slot->keyval = keyval;
  slot->state = state;
}

// ---- Held key & repeat tracking ----
// Tracks hardware keycodes currently down so Linux auto-repeat can be detected even when the app rejects a key.
// Once a press is marked `taken = 1`, subsequent rejected repeats for the same held keycode never clear `taken`
// back to 0, otherwise key release would drop MB_OUTSIDE_KEY_UP.

#define MB_LINUX_HELD_CAP 32

typedef struct {
  uint32_t keycode;
  int32_t code;
  int taken;
} MBLinuxHeldKey;

typedef struct {
  MBLinuxHeldKey keys[MB_LINUX_HELD_CAP];
  int count;
} MBLinuxHeldKeys;

static inline int mb_linux_held_has(const MBLinuxHeldKeys *h, uint32_t keycode) {
  if (!h || !keycode) return 0;
  for (int i = 0; i < h->count; i++) {
    if (h->keys[i].keycode == keycode) return 1;
  }
  return 0;
}

static inline void mb_linux_held_record(MBLinuxHeldKeys *h, uint32_t keycode, int32_t code, int taken) {
  if (!h || !keycode || !code) return;
  for (int i = 0; i < h->count; i++) {
    if (h->keys[i].keycode == keycode) {
      h->keys[i].code = code;
      if (taken) h->keys[i].taken = 1;
      return;
    }
  }
  if (h->count < MB_LINUX_HELD_CAP) {
    h->keys[h->count].keycode = keycode;
    h->keys[h->count].code = code;
    h->keys[h->count].taken = taken ? 1 : 0;
    h->count++;
  }
}

static inline int32_t mb_linux_held_take_ex(MBLinuxHeldKeys *h, uint32_t keycode, int *out_taken) {
  if (!h || !keycode) {
    if (out_taken) *out_taken = 0;
    return 0;
  }
  for (int i = 0; i < h->count; i++) {
    if (h->keys[i].keycode == keycode) {
      int32_t code = h->keys[i].code;
      if (out_taken) *out_taken = h->keys[i].taken;
      h->keys[i] = h->keys[--h->count];
      return code;
    }
  }
  if (out_taken) *out_taken = 0;
  return 0;
}

static inline int32_t mb_linux_held_take(MBLinuxHeldKeys *h, uint32_t keycode) {
  int taken = 0;
  int32_t code = mb_linux_held_take_ex(h, keycode, &taken);
  return taken ? code : 0;
}

static inline int mb_linux_held_release_all(MBLinuxHeldKeys *h, int32_t out_codes[MB_LINUX_HELD_CAP]) {
  if (!h || !h->count) return 0;
  int n = 0;
  for (int i = 0; i < h->count; i++) {
    if (h->keys[i].taken && h->keys[i].code) out_codes[n++] = h->keys[i].code;
  }
  h->count = 0;
  return n;
}

#endif
