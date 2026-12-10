// CoreMIDI host test for packages/host/native/apple_midi.h on real macOS CoreMIDI: rapid
// start/stop, JSON device list validity (special characters in names), open of unknown ids,
// poll state, and an end-to-end virtual source: hot-plug notice, open, UMP delivery with SysEx7
// dropped, close and removal.
#import "apple.h"
#include <os/lock.h>
#include <stdatomic.h>
#include <stdio.h>

static int outside_calls;
static int32_t last_kind, last_state, last_seq;
void mb_host_outside(int32_t kind, int32_t id, int32_t state) {
  outside_calls++;
  last_kind = kind;
  last_state = id;
  last_seq = state;
}
static int frames_asked;
void mb_host_request_frame(void) { frames_asked++; }
void mb_host_outside_frame(void) { mb_host_request_frame(); }

#include "apple_midi.h"

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

static double buf[4 + 3 * 64];

static NSArray *inputs_json(void) {
  char *s = mb_host_midi_inputs();
  if (!s) return nil;
  NSData *data = [NSData dataWithBytes:s length:strlen(s)];
  free(s);
  NSError *err = nil;
  id v = [NSJSONSerialization JSONObjectWithData:data options:0 error:&err];
  if (![v isKindOfClass:[NSArray class]]) return nil;
  for (id e in (NSArray *)v) {
    if (![e isKindOfClass:[NSDictionary class]]) return nil;
    if (![e[@"id"] isKindOfClass:[NSString class]] || ![e[@"name"] isKindOfClass:[NSString class]]) return nil;
    if ([(NSString *)e[@"id"] length] == 0) return nil;
  }
  return (NSArray *)v;
}

static NSString *id_named(NSArray *list, NSString *name) {
  for (NSDictionary *e in list) {
    if ([e[@"name"] isEqualToString:name]) return e[@"id"];
  }
  return nil;
}

// Runs the main run loop (CoreMIDI notifications, main-queue notices) until `done` or a timeout.
static BOOL spin_until(BOOL (^done)(void), double seconds) {
  CFAbsoluteTime end = CFAbsoluteTimeGetCurrent() + seconds;
  while (CFAbsoluteTimeGetCurrent() < end) {
    if (done()) return YES;
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, true);
  }
  return done();
}

int main(void) {
  @autoreleasepool {
    // Before start: idle, empty list, nothing opens.
    CHECK(mb_host_midi_poll(buf, 3) == 0);
    CHECK(mb_host_midi_poll(buf, 64) == 4 && buf[0] == MB_MIDI_STATE_IDLE && buf[3] == 0.0);
    NSArray *none = inputs_json();
    CHECK(none != nil && none.count == 0);
    CHECK(mb_host_midi_open("1") == 0);

    // Rapid start/stop never wedges the caller.
    CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
    for (int i = 0; i < 6; i++) {
      int ok = mb_host_midi_start();
      CHECK(mb_host_midi_start() == ok);  // idempotent
      mb_host_midi_stop();
      mb_host_midi_stop();
    }
    double cycle_ms = (CFAbsoluteTimeGetCurrent() - t0) * 1000.0;
    CHECK(mb_host_midi_poll(buf, 64) == 4 && buf[0] == MB_MIDI_STATE_IDLE);

    if (!mb_host_midi_start()) {
      CHECK(mb_host_midi_poll(buf, 64) == 4 && buf[0] == MB_MIDI_STATE_UNAVAILABLE);
      printf("apple_midi_test: CoreMIDI unavailable here; lifecycle checks only\n");
      return failed;
    }
    CHECK(mb_host_midi_poll(buf, 64) == 4 && buf[0] == MB_MIDI_STATE_ACTIVE && buf[1] > 0.0);
    double seq0 = buf[1];
    NSArray *before = inputs_json();
    CHECK(before != nil);
    CHECK(mb_host_midi_open("") == 0);
    CHECK(mb_host_midi_open(NULL) == 0);
    CHECK(mb_host_midi_open("no-such-input") == 0);
    CHECK(mb_host_midi_open("ep:0") == 0);

    // A virtual source of another client plays a device being plugged in.
    MIDIClientRef other = 0;
    CHECK(MIDIClientCreateWithBlock(CFSTR("Invar MIDI Test"), &other, nil) == noErr);
    NSString *vname = @"Invar \"Test\" \\ Src ♫";
    MIDIEndpointRef vsrc = 0;
    CHECK(MIDISourceCreateWithProtocol(other, (__bridge CFStringRef)vname, kMIDIProtocol_1_0, &vsrc) == noErr);
    int outside_before = outside_calls;
    BOOL heard = spin_until(^BOOL { return outside_calls > outside_before; }, 5.0);
    CHECK(heard);
    CHECK(last_kind == MB_OUTSIDE_MIDI && last_state == MB_MIDI_STATE_ACTIVE && last_seq > (int32_t)seq0);
    CHECK(frames_asked > 0);
    __block NSString *vid = nil;
    CHECK(spin_until(^BOOL {
      vid = id_named(inputs_json(), vname);
      return vid != nil;
    }, 5.0));
    int32_t h = vid ? mb_host_midi_open(vid.UTF8String) : 0;
    CHECK(h > 0);
    int32_t h2 = vid ? mb_host_midi_open(vid.UTF8String) : 0;
    CHECK(h2 > 0 && h2 != h);
    mb_host_midi_close(h2);

    // Note on, a SysEx7 (two words), clock, program change, a MIDI 2.0 note (dropped).
    Byte raw[1024];
    MIDIEventList *list = (MIDIEventList *)raw;
    MIDIEventPacket *pkt = MIDIEventListInit(list, kMIDIProtocol_1_0);
    const UInt32 words[] = {0x20903C64u, 0x30160102u, 0x03040506u, 0x10F80000u, 0x20C00500u, 0x40903C00u, 0xFFFF0000u};
    pkt = MIDIEventListAdd(list, sizeof(raw), pkt, 0, sizeof(words) / sizeof(words[0]), words);
    CHECK(pkt != NULL);
    int outside_mid = outside_calls;
    CHECK(MIDIReceivedEventList(vsrc, list) == noErr);
    CHECK(spin_until(^BOOL { return outside_calls > outside_mid; }, 5.0));
    int32_t n = mb_host_midi_poll(buf, 4 + 3 * 64);
    CHECK(n == 4 + 3 * 3 && buf[3] == 3.0 && buf[2] == 0.0);
    if (n == 4 + 3 * 3) {
      double now = CACurrentMediaTime() * 1000.0;
      CHECK(buf[4] == (double)h && (uint32_t)buf[5] == mb_midi_pack(3, 0x90, 0x3C, 0x64));
      CHECK((uint32_t)buf[8] == mb_midi_pack(1, 0xF8, 0, 0));
      CHECK((uint32_t)buf[11] == mb_midi_pack(2, 0xC0, 5, 0));
      CHECK(buf[6] > now - 5000.0 && buf[6] <= now + 1.0);  // the host clock (CACurrentMediaTime)
    }

    // Closed: nothing more arrives from it.
    mb_host_midi_close(h);
    mb_host_midi_close(h);
    CHECK(MIDIReceivedEventList(vsrc, list) == noErr);
    spin_until(^BOOL { return NO; }, 0.2);
    CHECK(mb_host_midi_poll(buf, 64) == 4 && buf[3] == 0.0);

    // Unplugged: the list moves on and no longer holds it.
    int outside_rm = outside_calls;
    MIDIEndpointDispose(vsrc);
    CHECK(spin_until(^BOOL { return outside_calls > outside_rm; }, 5.0));
    CHECK(spin_until(^BOOL { return id_named(inputs_json(), vname) == nil; }, 5.0));
    MIDIClientDispose(other);

    mb_host_midi_stop();
    CHECK(mb_host_midi_poll(buf, 64) == 4 && buf[0] == MB_MIDI_STATE_IDLE);
    NSArray *after = inputs_json();
    CHECK(after != nil && after.count == 0);
    if (vid) CHECK(mb_host_midi_open(vid.UTF8String) == 0);
    if (failed) return 1;
    printf("apple_midi_test: OK (%lu inputs at start, 6 start/stop cycles in %.1f ms)\n",
           (unsigned long)before.count, cycle_ms);
  }
  return 0;
}
