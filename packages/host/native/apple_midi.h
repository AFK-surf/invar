// macOS and iOS MIDI 1.0 input (Web MIDI `requestMIDIAccess({sysex: false})` parity) via CoreMIDI:
// a client watching hot-plug notifications, one MIDI 1.0 protocol input port per opened source
// (MIDIInputPortCreateWithProtocol, macOS 11+ / iOS 14+), and the shared midi_buf.h queue.
// The receive block runs on CoreMIDI's real-time thread: it only locks, decodes UMP words into the
// fixed ring and, on news, schedules one coalesced main-queue `MB_OUTSIDE_MIDI` notice.
// Included from apple_stream.m (which already imports Foundation, QuartzCore, os/lock.h, stdatomic.h).
#pragma once

#import <CoreMIDI/CoreMIDI.h>
#include <mach/mach_time.h>
#include <stdio.h>

#include "midi_buf.h"

__asm__(".linker_option \"-framework\", \"CoreMIDI\"");

#define MB_APPLE_MIDI_MAX_OPEN 64

typedef struct MBAppleMidiOpen {
  int32_t handle;  // 0: free slot
  MIDIPortRef port;
} MBAppleMidiOpen;

static os_unfair_lock g_midi_lock = OS_UNFAIR_LOCK_INIT;
static MBMidiQueue g_midi_q;
static MIDIClientRef g_midi_client = 0;
static uint64_t g_midi_gen = 0;
static int32_t g_midi_next_handle = 0;
static MBAppleMidiOpen g_midi_open[MB_APPLE_MIDI_MAX_OPEN];
static atomic_int g_midi_notify_pending = 0;
static double g_midi_tick_ms = 0.0;  // milliseconds per mach host-time tick

static void mb_midi_schedule_notify(void) {
  if (atomic_exchange(&g_midi_notify_pending, 1) != 0) return;
  dispatch_async(dispatch_get_main_queue(), ^{
    atomic_store(&g_midi_notify_pending, 0);
    int32_t st = 0, seq = 0;
    os_unfair_lock_lock(&g_midi_lock);
    int has = mb_midi_queue_take_notify(&g_midi_q, &st, &seq);
    os_unfair_lock_unlock(&g_midi_lock);
    if (has) {
      mb_host_outside(MB_OUTSIDE_MIDI, st, seq);
      mb_host_outside_frame();
    }
  });
}

static int mb_apple_midi_is_open_locked(int32_t handle) {
  for (int i = 0; i < MB_APPLE_MIDI_MAX_OPEN; i++) {
    if (g_midi_open[i].handle == handle) return 1;
  }
  return 0;
}

// CoreMIDI's real-time thread: no heap or Objective-C allocation here.
static void mb_apple_midi_receive(int32_t handle, const MIDIEventList *list) {
  if (!list) return;
  double now = CACurrentMediaTime() * 1000.0;
  int wake = 0;
  os_unfair_lock_lock(&g_midi_lock);
  if (g_midi_q.state == MB_MIDI_STATE_ACTIVE && mb_apple_midi_is_open_locked(handle)) {
    const MIDIEventPacket *pkt = &list->packet[0];
    for (UInt32 i = 0; i < list->numPackets; i++) {
      double t = (pkt->timeStamp != 0 && g_midi_tick_ms > 0.0) ? (double)pkt->timeStamp * g_midi_tick_ms : now;
      UInt32 n = pkt->wordCount <= 64 ? pkt->wordCount : 64;
      wake |= mb_midi_push_ump_words(&g_midi_q, handle, pkt->words, n, t);
      pkt = MIDIEventPacketNext(pkt);
    }
  }
  os_unfair_lock_unlock(&g_midi_lock);
  if (wake) mb_midi_schedule_notify();
}

// Stable id: kMIDIPropertyUniqueID (persists across launches and re-plugging), else the endpoint ref.
static void mb_apple_midi_src_id(MIDIEndpointRef src, char *out, size_t cap) {
  SInt32 uid = 0;
  if (MIDIObjectGetIntegerProperty(src, kMIDIPropertyUniqueID, &uid) == noErr && uid != 0) {
    snprintf(out, cap, "%d", (int)uid);
  } else {
    snprintf(out, cap, "ep:%u", (unsigned)src);
  }
}

static void mb_apple_midi_src_name(MIDIEndpointRef src, char *out, size_t cap) {
  CFStringRef name = NULL;
  if (MIDIObjectGetStringProperty(src, kMIDIPropertyDisplayName, &name) != noErr || !name) {
    name = NULL;
    if (MIDIObjectGetStringProperty(src, kMIDIPropertyName, &name) != noErr) name = NULL;
  }
  int ok = 0;
  if (name) {
    ok = CFStringGetCString(name, out, (CFIndex)cap, kCFStringEncodingUTF8) && out[0] != '\0';
    CFRelease(name);
  }
  if (!ok) snprintf(out, cap, "%s", "MIDI Input");
}

static int mb_apple_midi_src_online(MIDIEndpointRef src) {
  SInt32 offline = 0;
  return !(MIDIObjectGetIntegerProperty(src, kMIDIPropertyOffline, &offline) == noErr && offline == 1);
}

static void mb_apple_midi_notify(uint64_t gen, const MIDINotification *msg) {
  if (!msg) return;
  switch (msg->messageID) {
    case kMIDIMsgSetupChanged:
    case kMIDIMsgObjectAdded:
    case kMIDIMsgObjectRemoved:
    case kMIDIMsgPropertyChanged: {
      int wake = 0;
      os_unfair_lock_lock(&g_midi_lock);
      if (gen == g_midi_gen && g_midi_q.state == MB_MIDI_STATE_ACTIVE) wake = mb_midi_queue_bump_inputs(&g_midi_q);
      os_unfair_lock_unlock(&g_midi_lock);
      if (wake) mb_midi_schedule_notify();
      break;
    }
    default:
      break;
  }
}

int32_t mb_host_midi_start(void) {
  if (g_midi_client) return 1;
  if (g_midi_tick_ms <= 0.0) {
    mach_timebase_info_data_t tb = {0, 0};
    if (mach_timebase_info(&tb) == KERN_SUCCESS && tb.denom != 0) {
      g_midi_tick_ms = (double)tb.numer / (double)tb.denom / 1.0e6;
    }
  }
  os_unfair_lock_lock(&g_midi_lock);
  g_midi_gen += 1;
  uint64_t gen = g_midi_gen;
  int32_t seq = g_midi_q.inputs_seq;
  mb_midi_queue_init(&g_midi_q);
  g_midi_q.inputs_seq = seq;
  os_unfair_lock_unlock(&g_midi_lock);

  MIDIClientRef client = 0;
  OSStatus st = MIDIClientCreateWithBlock(CFSTR("Invar MIDI"), &client, ^(const MIDINotification *msg) {
    mb_apple_midi_notify(gen, msg);
  });
  os_unfair_lock_lock(&g_midi_lock);
  if (st != noErr || client == 0) {
    mb_midi_queue_set_state(&g_midi_q, MB_MIDI_STATE_UNAVAILABLE);
  } else {
    g_midi_client = client;
    mb_midi_queue_set_state(&g_midi_q, MB_MIDI_STATE_ACTIVE);
    mb_midi_queue_bump_inputs(&g_midi_q);
  }
  g_midi_q.notify_dirty = 0;  // the caller polls right away
  os_unfair_lock_unlock(&g_midi_lock);
  return g_midi_client ? 1 : 0;
}

void mb_host_midi_stop(void) {
  MIDIPortRef ports[MB_APPLE_MIDI_MAX_OPEN];
  int nports = 0;
  os_unfair_lock_lock(&g_midi_lock);
  g_midi_gen += 1;
  for (int i = 0; i < MB_APPLE_MIDI_MAX_OPEN; i++) {
    if (g_midi_open[i].handle != 0) {
      ports[nports++] = g_midi_open[i].port;
      g_midi_open[i].handle = 0;
      g_midi_open[i].port = 0;
    }
  }
  MIDIClientRef client = g_midi_client;
  g_midi_client = 0;
  mb_midi_queue_clear(&g_midi_q);
  mb_midi_queue_set_state(&g_midi_q, MB_MIDI_STATE_IDLE);
  g_midi_q.notify_dirty = 0;
  os_unfair_lock_unlock(&g_midi_lock);
  for (int i = 0; i < nports; i++) MIDIPortDispose(ports[i]);
  if (client) MIDIClientDispose(client);
}

char *mb_host_midi_inputs(void) {
  MBMidiJson j;
  mb_midi_json_begin(&j);
  if (g_midi_client) {
    ItemCount n = MIDIGetNumberOfSources();
    for (ItemCount i = 0; i < n; i++) {
      MIDIEndpointRef src = MIDIGetSource(i);
      if (!src || !mb_apple_midi_src_online(src)) continue;
      char id[32];
      char name[512];
      mb_apple_midi_src_id(src, id, sizeof(id));
      mb_apple_midi_src_name(src, name, sizeof(name));
      mb_midi_json_add(&j, id, name);
    }
  }
  return mb_midi_json_end(&j);
}

int32_t mb_host_midi_open(const char *id) {
  if (!g_midi_client || !id || !id[0]) return 0;
  MIDIEndpointRef src = 0;
  ItemCount n = MIDIGetNumberOfSources();
  for (ItemCount i = 0; i < n && !src; i++) {
    MIDIEndpointRef s = MIDIGetSource(i);
    if (!s || !mb_apple_midi_src_online(s)) continue;
    char sid[32];
    mb_apple_midi_src_id(s, sid, sizeof(sid));
    if (strcmp(sid, id) == 0) src = s;
  }
  if (!src) return 0;

  int slot = -1;
  int32_t handle = 0;
  os_unfair_lock_lock(&g_midi_lock);
  for (int i = 0; i < MB_APPLE_MIDI_MAX_OPEN; i++) {
    if (g_midi_open[i].handle == 0) {
      slot = i;
      break;
    }
  }
  if (slot >= 0) {
    g_midi_next_handle = g_midi_next_handle >= 0x7FFFFFFE ? 1 : g_midi_next_handle + 1;
    handle = g_midi_next_handle;
  }
  os_unfair_lock_unlock(&g_midi_lock);
  if (slot < 0) return 0;

  MIDIPortRef port = 0;
  const int32_t h = handle;
  OSStatus st = MIDIInputPortCreateWithProtocol(g_midi_client, CFSTR("Invar MIDI In"), kMIDIProtocol_1_0, &port,
                                                ^(const MIDIEventList *list, void *ref) {
                                                  (void)ref;
                                                  mb_apple_midi_receive(h, list);
                                                });
  if (st != noErr || port == 0) return 0;
  // Registered before connecting so the very first packets are kept.
  os_unfair_lock_lock(&g_midi_lock);
  g_midi_open[slot].handle = h;
  g_midi_open[slot].port = port;
  os_unfair_lock_unlock(&g_midi_lock);
  if (MIDIPortConnectSource(port, src, NULL) != noErr) {
    os_unfair_lock_lock(&g_midi_lock);
    g_midi_open[slot].handle = 0;
    g_midi_open[slot].port = 0;
    os_unfair_lock_unlock(&g_midi_lock);
    MIDIPortDispose(port);
    return 0;
  }
  return h;
}

void mb_host_midi_close(int32_t handle) {
  if (handle <= 0) return;
  MIDIPortRef port = 0;
  os_unfair_lock_lock(&g_midi_lock);
  for (int i = 0; i < MB_APPLE_MIDI_MAX_OPEN; i++) {
    if (g_midi_open[i].handle == handle) {
      port = g_midi_open[i].port;
      g_midi_open[i].handle = 0;
      g_midi_open[i].port = 0;
      break;
    }
  }
  mb_midi_queue_forget(&g_midi_q, handle);
  os_unfair_lock_unlock(&g_midi_lock);
  if (port) MIDIPortDispose(port);  // disconnects its source too
}

int32_t mb_host_midi_poll(double *out, int32_t max_len) {
  os_unfair_lock_lock(&g_midi_lock);
  int32_t n = mb_midi_queue_drain(&g_midi_q, out, max_len);
  os_unfair_lock_unlock(&g_midi_lock);
  return n;
}
