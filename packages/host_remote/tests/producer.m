#import <AppKit/AppKit.h>
#import <objc/runtime.h>
#include <assert.h>
#include <mach/mach.h>
#include <stdlib.h>
#include <unistd.h>
#include "../native/iv_remote.h"

extern void guest_start(const void *, int);
extern void guest_change(int);
extern int guest_status(int);

extern void guest_ax(NSView *);
extern NSArray<NSArray *> *guest_ax_posted(void);
extern void guest_ax_reads(NSView *);
static NSView *testTree;
static NSData *packet;
static iv_gpu_lease lease;
static NSTask *task;
static dispatch_semaphore_t task_done;
static NSPipe *requests, *answers;
static const char *consumer;
static int wakes, reject;
static iv_frame frame;
static float records[IV_INSTANCE_FLOATS * IV_MAX_INSTANCES];

static void graphics(void) {
  task_vm_info_data_t info = {0};
  mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
  assert(task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) == KERN_SUCCESS);
  assert(count >= TASK_VM_INFO_REV3_COUNT);
  printf("ledger_tag_graphics_footprint=%lld B\n", (long long)info.ledger_tag_graphics_footprint);
  assert(!info.ledger_tag_graphics_footprint);
}

static NSData *queued_pkts[8];
static iv_gpu_lease queued_leases[8];
static unsigned q_head, q_tail;

static int enqueue(void *ctx, const iv_gpu_lease *l, const uint8_t *bytes, size_t size) {
  guest_ax(testTree);
  if (reject) return 0;
  assert(q_tail - q_head < 8);
  graphics();
  queued_leases[q_tail & 7] = *l;
  queued_pkts[q_tail & 7] = [NSData dataWithBytes:bytes length:size];
  ++q_tail;
  return 1;
}
static void wake(void *ctx) { ++wakes; }
static int hit(void *ctx, int wid, double x, double y) { return x < 170; }
static double now(void) { return NSProcessInfo.processInfo.systemUptime * 1000; }

static double test_jitter_ms(void) {
  static int init = 0;
  static double ms = 0.0;
  if (!init) {
    init = 1;
    const char *env = getenv("IV_TEST_JITTER_MS");
    if (env && env[0]) {
      double v = strtod(env, NULL);
      if (v > 0.0) ms = v;
    }
  }
  return ms;
}

static void pump_runloop(double seconds) {
  [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:seconds + test_jitter_ms() / 1000.0]];
}

static void drain_owed_timers(const char *label) {
  double t0 = now();
  while (iv_remote_owed_timer_inflight_for_test() > 0 && now() - t0 < 5000.0) {
    pump_runloop(0.01);
  }
  uint32_t inflight = iv_remote_owed_timer_inflight_for_test();
  if (inflight != 0) {
    fprintf(stderr, "%s: owed timers failed to drain after %.1f ms (inflight=%u fires=%llu stale=%llu delay_ms=%u)\n",
            label, now() - t0, inflight,
            (unsigned long long)iv_remote_owed_timer_fires_for_test(),
            (unsigned long long)iv_remote_owed_timer_stale_fires_for_test(),
            iv_remote_owed_timer_delay_ms_for_test());
    assert(0);
  }
}

static void launch_consumer(void) {
  dispatch_semaphore_t done = dispatch_semaphore_create(0);
  task_done = done;
  task.terminationHandler = ^(NSTask *finished) {
    (void)finished;
    dispatch_semaphore_signal(done);
  };
  assert([task launchAndReturnError:NULL]);
}

static int spawn_count, reset_count, first_frame_count, post_reset_frame_count, warm_frame_count;
static double launch_ms, reset_ms, first_frame_ms, post_reset_frame_ms, warm_frame_ms, producer_t0;
static BOOL consumer_needs_reset, consumer_needs_first_frame, consumer_needs_post_reset;
static const uint32_t kResetMagic = 0x7fffffffU;

static void stop(void) {
  [requests.fileHandleForWriting closeFile];
  // Wait for the exit notification before joining to avoid run-loop polling on each restart.
  dispatch_semaphore_wait(task_done, DISPATCH_TIME_FOREVER);
  [task waitUntilExit];
  assert(task.terminationStatus == 0);
  task = nil;
  task_done = nil;
  consumer_needs_reset = NO;
  consumer_needs_first_frame = NO;
  consumer_needs_post_reset = NO;
}

static void reset_consumer_next(void) {
  assert(task != nil);
  consumer_needs_reset = YES;
}

static iv_base bases[8];
static uint32_t last_rep_len, last_rep_fails;
static uint32_t last_dev_programs, last_dev_layers, last_dev_quota_stops;
static uint64_t last_dev_layer_bytes, last_dev_ops_applied;
static uint8_t last_rep_buf[IV_REPORT_MAX];
static uint8_t last_a0_px[6][4];
static BOOL next_render_force_err;

static int pop_packet(void) {
  if (q_head == q_tail) return 0;
  lease = queued_leases[q_head & 7];
  packet = queued_pkts[q_head & 7];
  queued_pkts[q_head & 7] = nil;
  ++q_head;
  return 1;
}

static void decode_current(uint32_t abi, uint32_t caps) {
  assert(lease.surface > 0 && lease.surface < 8);
  iv_base *b = &bases[lease.surface];
  if (b->epoch != lease.epoch || b->generation != lease.generation || b->abi_version != abi)
    *b = (iv_base){lease.epoch, lease.generation, 0, lease.surface, 0, caps, abi};
  frame.struct_size = sizeof(frame);
  assert(iv_wire_decode(packet.bytes, packet.length, b, &frame, records, sizeof(records) / sizeof(float)) == IV_OK);
  b->serial = frame.serial;
  b->atlas_generation = frame.atlas_generation;
}

static void draw_abi(uint32_t abi, uint32_t caps) {
  if (q_head == q_tail) {
    iv_result rc = iv_remote_tick(now());
    if (rc || q_head == q_tail) printf("tick rc=%d q=%u wakes=%d\n", rc, q_tail - q_head, wakes);
    assert(rc == IV_OK && q_head != q_tail);
  }
  assert(pop_packet());
  decode_current(abi, caps);
  printf("surf=%u epoch=%llu serial=%llu generation=%llu atlas=%u flags=%u updates=%u ops=%u damage=%u instances=%u groups=%d\n",
    frame.surface, frame.epoch, frame.serial, frame.generation, frame.atlas_generation, frame.flags, frame.update_count,
    frame.op_count, frame.damage_count, frame.instance_count, guest_status(4));
  for (unsigned j = 0; j < frame.instance_count; ++j) assert(records[j * IV_INSTANCE_FLOATS + 5] != 13);
}

// Main-queue test probe. Cursor blinks and other UI wakes can also produce packets.
static void check_fallback_wake(const char *label) {
  draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
  uint32_t armed_delay = iv_remote_owed_timer_delay_ms_for_test();
  if (armed_delay != 100) {
    fprintf(stderr, "%s: expected initial owed delay 100ms, got %u ms (fires=%llu stale=%llu)\n",
            label, armed_delay,
            (unsigned long long)iv_remote_owed_timer_fires_for_test(),
            (unsigned long long)iv_remote_owed_timer_stale_fires_for_test());
    assert(armed_delay == 100);
  }
  uint64_t fires0 = iv_remote_owed_timer_fires_for_test();
  uint64_t stale0 = iv_remote_owed_timer_stale_fires_for_test();
  double start = now(), wake_ms = -1.0;
  packet = nil;  // Drop the report without consumer IPC.
  iv_remote_retire(&lease, IV_RELEASED);
  while (now() - start < 5000.0) {
    pump_runloop(0.01);
    if (q_head == q_tail) assert(iv_remote_tick(now()) == IV_OK);
    if (!pop_packet()) continue;
    decode_current(IV_WIRE_V2, IV_CAP_SHADER);
    packet = nil;
    iv_remote_retire(&lease, IV_RELEASED);
    if (iv_remote_owed_timer_fires_for_test() > fires0) {
      wake_ms = now() - start;
      break;
    }
  }
  uint64_t fires_delta = iv_remote_owed_timer_fires_for_test() - fires0;
  uint64_t stale_delta = iv_remote_owed_timer_stale_fires_for_test() - stale0;
  double elapsed_ms = now() - start;
  printf("%s: %.1f ms (fires=%llu stale=%llu delay_ms=%u)\n",
         label, wake_ms, (unsigned long long)fires_delta, (unsigned long long)stale_delta,
         iv_remote_owed_timer_delay_ms_for_test());
  if (fires_delta < 1 || wake_ms < 80.0) {
    fprintf(stderr, "%s failed after %.1f ms: wake_ms=%.1f fires=%llu stale=%llu delay_ms=%u inflight=%u\n",
            label, elapsed_ms, wake_ms, (unsigned long long)fires_delta, (unsigned long long)stale_delta,
            iv_remote_owed_timer_delay_ms_for_test(), iv_remote_owed_timer_inflight_for_test());
    assert(fires_delta >= 1 && wake_ms >= 80.0);
  }
}

// Ticks and loses every packet. Returns the surfaces whose packet carried ops, as bits.
static unsigned lose_packets(uint32_t caps) {
  unsigned sent = 0;
  assert(iv_remote_tick(now()) == IV_OK);
  while (pop_packet()) {
    decode_current(IV_WIRE_V2, caps);
    if (frame.op_count > 0) sent |= 1U << lease.surface;
    packet = nil;
    iv_remote_retire(&lease, IV_RELEASED);
  }
  return sent;
}

// Runs the main queue, without a tick, until the timer asks for frames.
static void await_owed_timer(void) {
  uint64_t fires = iv_remote_owed_timer_fires_for_test();
  double start = now();
  while (iv_remote_owed_timer_fires_for_test() == fires && now() - start < 10000.0) pump_runloop(0.01);
  assert(iv_remote_owed_timer_fires_for_test() > fires);
}

static void draw(void) { draw_abi(IV_WIRE_V1, 0); }

static BOOL v2_use_layer = NO;
static BOOL v2_use_mesh = NO;
static BOOL v2_use_import = NO;
static int v2_use_gpu3d = 0;  // 0=off, 1=v2gpu3d, 2=v2gpu3d_noapi

static NSData *render_v2_ex(BOOL deliver_report) {
  double frame_t0 = 0.0;
  BOOL is_first_frame = NO;
  BOOL is_post_reset = NO;
  NSString *mode = v2_use_gpu3d == 2 ? @"v2gpu3d_noapi" :
                   (v2_use_gpu3d == 1 ? @"v2gpu3d" :
                   (v2_use_mesh ? @"v2mesh" :
                   (v2_use_import ? @"v2import" : (v2_use_layer ? @"v2layer" : @"v2"))));
  if (!task) {
    task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:@(consumer)];
    task.arguments = @[@(lease.epoch).stringValue, @(lease.generation).stringValue, mode];
    task.standardInput = requests = [NSPipe pipe];
    task.standardOutput = answers = [NSPipe pipe];
    double tl0 = now();
    launch_consumer();
    launch_ms += now() - tl0;
    ++spawn_count;
    consumer_needs_reset = NO;
    consumer_needs_first_frame = YES;
    consumer_needs_post_reset = NO;
    printf("consumer(v2) pid=%d\n", task.processIdentifier);
  } else if (consumer_needs_reset) {
    double tr0 = now();
    uint64_t ep = lease.epoch, gen = lease.generation;
    const char *mstr = mode.UTF8String;
    uint32_t mlen = (uint32_t)strlen(mstr);
    assert(mlen > 0 && mlen < 32);
    [requests.fileHandleForWriting writeData:[NSData dataWithBytes:&kResetMagic length:sizeof(kResetMagic)]];
    [requests.fileHandleForWriting writeData:[NSData dataWithBytes:&ep length:sizeof(ep)]];
    [requests.fileHandleForWriting writeData:[NSData dataWithBytes:&gen length:sizeof(gen)]];
    [requests.fileHandleForWriting writeData:[NSData dataWithBytes:&mlen length:sizeof(mlen)]];
    [requests.fileHandleForWriting writeData:[NSData dataWithBytes:mstr length:mlen]];
    NSData *ack = [answers.fileHandleForReading readDataOfLength:1];
    assert(ack.length == 1 && ((const uint8_t *)ack.bytes)[0] == 0xAA);
    reset_ms += now() - tr0;
    ++reset_count;
    consumer_needs_reset = NO;
    consumer_needs_post_reset = YES;
    printf("consumer(v2) reset pid=%d epoch=%llu mode=%s\n", task.processIdentifier, ep, mstr);
  }
  is_first_frame = consumer_needs_first_frame;
  is_post_reset = consumer_needs_post_reset;
  consumer_needs_first_frame = NO;
  consumer_needs_post_reset = NO;
  frame_t0 = now();
  uint32_t n = (uint32_t)packet.length;
  uint32_t wire_n = next_render_force_err ? (n | 0x80000000U) : n;
  next_render_force_err = NO;
  [requests.fileHandleForWriting writeData:[NSData dataWithBytes:&wire_n length:sizeof(wire_n)]];
  [requests.fileHandleForWriting writeData:packet];
  packet = nil;
  NSData *st_data = [answers.fileHandleForReading readDataOfLength:1];
  assert(st_data.length == 1);
  if (((const uint8_t *)st_data.bytes)[0] == 0) {
    double dt = now() - frame_t0;
    if (is_first_frame) { first_frame_ms += dt; ++first_frame_count; }
    else if (is_post_reset) { post_reset_frame_ms += dt; ++post_reset_frame_count; }
    else { warm_frame_ms += dt; ++warm_frame_count; }
    return nil;  // IV_NEED_FULL
  }
  NSData *reply = [answers.fileHandleForReading readDataOfLength:45];
  assert(reply.length == 45);
  NSData *rl_data = [answers.fileHandleForReading readDataOfLength:sizeof(uint32_t)];
  assert(rl_data.length == sizeof(uint32_t));
  uint32_t rl = 0;
  memcpy(&rl, rl_data.bytes, sizeof(rl));
  assert(rl <= sizeof(last_rep_buf));
  last_rep_len = rl;
  last_rep_fails = 0;
  if (rl) {
    NSData *r_data = [answers.fileHandleForReading readDataOfLength:rl];
    assert(r_data.length == rl);
    memcpy(last_rep_buf, r_data.bytes, rl);
    if (rl >= 8) {
      last_rep_fails = (uint32_t)last_rep_buf[4] | ((uint32_t)last_rep_buf[5] << 8) |
                       ((uint32_t)last_rep_buf[6] << 16) | ((uint32_t)last_rep_buf[7] << 24);
    }
    if (deliver_report) iv_remote_ops_report(last_rep_buf, rl);
  }
  NSData *stats = [answers.fileHandleForReading readDataOfLength:28];
  assert(stats.length == 28);
  memcpy(&last_dev_programs, (const uint8_t *)stats.bytes, 4);
  memcpy(&last_dev_layers, (const uint8_t *)stats.bytes + 4, 4);
  memcpy(&last_dev_layer_bytes, (const uint8_t *)stats.bytes + 8, 8);
  memcpy(&last_dev_ops_applied, (const uint8_t *)stats.bytes + 16, 8);
  memcpy(&last_dev_quota_stops, (const uint8_t *)stats.bytes + 24, 4);
  NSData *a0_data = [answers.fileHandleForReading readDataOfLength:24];
  assert(a0_data.length == 24);
  memcpy(last_a0_px, a0_data.bytes, 24);
  double dt = now() - frame_t0;
  if (is_first_frame) { first_frame_ms += dt; ++first_frame_count; }
  else if (is_post_reset) { post_reset_frame_ms += dt; ++post_reset_frame_count; }
  else { warm_frame_ms += dt; ++warm_frame_count; }
  return reply;
}

static NSData *render_v2(void) { return render_v2_ex(YES); }

static NSData *render(int red) {
  if (!task) {
    task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:@(consumer)];
    task.arguments = @[@(lease.epoch).stringValue, @(lease.generation).stringValue];
    task.standardInput = requests = [NSPipe pipe];
    task.standardOutput = answers = [NSPipe pipe];
    double tl0 = now();
    launch_consumer();
    launch_ms += now() - tl0;
    ++spawn_count;
    consumer_needs_reset = NO;
    consumer_needs_first_frame = YES;
    printf("consumer pid=%d\n", task.processIdentifier);
  }
  assert(!consumer_needs_reset);
  BOOL is_first_frame = consumer_needs_first_frame;
  consumer_needs_first_frame = NO;
  double frame_t0 = now();
  uint32_t n = (uint32_t)packet.length;
  uint32_t wire_n = next_render_force_err ? (n | 0x80000000U) : n;
  next_render_force_err = NO;
  [requests.fileHandleForWriting writeData:[NSData dataWithBytes:&wire_n length:sizeof(wire_n)]];
  [requests.fileHandleForWriting writeData:packet];
  packet = nil;
  NSData *reply = [answers.fileHandleForReading readDataOfLength:33];
  assert(reply.length == 33);
  double dt = now() - frame_t0;
  if (is_first_frame) { first_frame_ms += dt; ++first_frame_count; }
  else { warm_frame_ms += dt; ++warm_frame_count; }
  const uint8_t *bytes = reply.bytes;
  printf("sha256=");
  for (int i = 0; i < 32; ++i) printf("%02x", bytes[i]);
  puts("");
  assert((bytes[32] > 200) == red);
  return reply;
}

static int updated(unsigned id, unsigned format) {
  for (unsigned j = 0; j < frame.update_count; ++j)
    if (frame.updates[j].id == id && frame.updates[j].format == format) return 1;
  return 0;
}

static NSEvent *mouse(NSEventType type) {
  return [NSEvent mouseEventWithType:type location:NSMakePoint(24, 104) modifierFlags:0 timestamp:now() / 1000
                        windowNumber:0 context:nil eventNumber:0 clickCount:1 pressure:0];
}
static NSEvent *space(NSEventType type) {
  return [NSEvent keyEventWithType:type location:NSZeroPoint modifierFlags:0 timestamp:now() / 1000
                      windowNumber:0 context:nil characters:@" " charactersIgnoringModifiers:@" " isARepeat:NO keyCode:49];
}
static NSEvent *command(NSEventType type, NSString *c, unsigned short code) {
  return [NSEvent keyEventWithType:type location:NSZeroPoint modifierFlags:NSEventModifierFlagCommand
                         timestamp:now() / 1000 windowNumber:0 context:nil characters:c
       charactersIgnoringModifiers:c isARepeat:NO keyCode:code];
}
static id button(NSArray *children) {
  for (id child in children) {
    if ([[child accessibilityLabel] isEqual:@"Remote action"]) return child;
    id found = button([child accessibilityChildren]);
    if (found) return found;
  }
  return nil;
}

static unsigned count_of(NSArray<NSArray *> *posted, NSString *name, id target) {
  unsigned n = 0;
  for (NSArray *p in posted) n += [p[0] isEqual:name] && p[1] == target;
  return n;
}

static void input(NSView<NSTextInputClient> *v) {
  assert(!v.window && !v.wantsLayer && v.trackingAreas.count == 1);
  assert([v hitTest:NSMakePoint(24, 104)] == v && ![v hitTest:NSMakePoint(180, 104)]);
  iv_remote_flags(1, MB_EMBED_CLICK_THROUGH);
  assert(![v hitTest:NSMakePoint(24, 104)]);
  iv_remote_flags(1, MB_EMBED_NON_ACTIVATING);
  assert(!v.acceptsFirstResponder);
  iv_remote_flags(1, 0);
  assert([v becomeFirstResponder] && guest_status(6) == 3);
  // Refresh AX activity timestamp before draw() so kAxIdleMs (10 s) cannot expire AX state
  // when preceding multi-process render tests run slow under CI load.
  (void)v.accessibilityChildren;
  [v mouseMoved:mouse(NSEventTypeMouseMoved)];
  draw();
  packet = nil;
  iv_remote_retire(&lease, IV_HIDDEN);
  assert(guest_status(1));
  [v mouseDown:mouse(NSEventTypeLeftMouseDown)];
  [v mouseUp:mouse(NSEventTypeLeftMouseUp)];
  assert(guest_status(0) == 1);
  [v keyDown:space(NSEventTypeKeyDown)];
  [v keyUp:space(NSEventTypeKeyUp)];
  assert(guest_status(2) == 1 && guest_status(3) == 1);
  id action = button(v.accessibilityChildren);
  assert(action && [v accessibilityHitTest:NSMakePoint(24, 24)] == action);
  assert([action accessibilityPerformPress]);
  draw();
  packet = nil;
  iv_remote_retire(&lease, IV_HIDDEN);
  assert(guest_status(0) == 2);
  guest_ax_posted();
  guest_change(2);
  iv_remote_request(1);
  draw();
  assert(count_of(guest_ax_posted(), NSAccessibilityFocusedUIElementChangedNotification, v.accessibilityFocusedUIElement) == 1);
  packet = nil;
  iv_remote_retire(&lease, IV_HIDDEN);
  assert([[v.accessibilityFocusedUIElement accessibilityRole] isEqual:NSAccessibilityTextFieldRole]);
  [v setMarkedText:@"中文" selectedRange:NSMakeRange(2, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
  assert(v.hasMarkedText && v.selectedRange.location == 2);
  [v unmarkText];
  assert(!v.hasMarkedText && guest_status(5));
  id field = v.accessibilityFocusedUIElement;
  assert([field isAccessibilityFocused] && ![action isAccessibilityFocused]);
  [field setAccessibilityValue:@"\"\\文\n字"];
  draw();
  packet = nil;
  iv_remote_retire(&lease, IV_HIDDEN);
  assert(guest_status(7));
  assert([[field accessibilityValue] isEqual:@"\"\\文\n字"]);
  // A board of the test's own stands in for the system clipboard, which is never touched.
  NSPasteboard *pb = [NSPasteboard pasteboardWithUniqueName];
  Method general = class_getClassMethod(NSPasteboard.class, @selector(generalPasteboard));
  IMP system = method_setImplementation(general, imp_implementationWithBlock(^NSPasteboard *(id cls) { return pb; }));
  NSEventType down = NSEventTypeKeyDown, up = NSEventTypeKeyUp;
  [pb setString:@"paste 文" forType:NSPasteboardTypeString];
  [v keyDown:command(down, @"a", 0)];
  [v keyDown:command(down, @"v", 9)];
  [v keyUp:command(up, @"v", 9)];
  assert(guest_status(8) && guest_status(10) == 0);
  [pb clearContents];
  [v keyDown:command(down, @"a", 0)];
  [v keyDown:command(down, @"x", 7)];
  draw();
  packet = nil;
  iv_remote_retire(&lease, IV_HIDDEN);
  assert(guest_status(9) && [[pb stringForType:NSPasteboardTypeString] isEqual:@"paste 文"]);
  assert(guest_status(11) && [[pb stringForType:NSPasteboardTypeString] isEqual:@""]);
  // A file is the app's shortcut: its key is held, then let go once by its key up or by the focus leaving.
  [pb clearContents];
  [pb writeObjects:@[[NSURL fileURLWithPath:@"/tmp"]]];
  [v keyDown:command(down, @"v", 9)];
  assert(guest_status(9) && guest_status(10) == 0);
  [v keyUp:command(up, @"v", 9)];
  assert(guest_status(10) == 1);
  [v keyDown:command(down, @"v", 9)];
  assert([v resignFirstResponder] && guest_status(6) == 1 && guest_status(10) == 2);
  [v keyUp:command(up, @"v", 9)];
  assert(guest_status(10) == 2);
  method_setImplementation(general, system);
  [pb releaseGlobally];
  puts("custom hit, click-through, hover, press, focus, key down/up, AX press, Chinese IME, paste, cut ok");
}

static void frame_now(void) {
  iv_remote_request(1);
  draw();
  packet = nil;
  iv_remote_retire(&lease, IV_HIDDEN);
}
// Frames until surface `id` has drawn one, every packet given back.
static void frame_of(uint32_t id) {
  iv_remote_request(id);
  for (BOOL drawn = NO; !drawn || q_head != q_tail;) {
    draw();
    drawn |= frame.surface == id;
    packet = nil;
    iv_remote_retire(&lease, IV_HIDDEN);
  }
}
// The surface as it is once nothing has asked it for `ms`.
static void unasked(id element, double ms) {
  id surface = [element valueForKey:@"surface"];
  Ivar at = class_getInstanceVariable([surface class], "ax_last_query_ms");
  assert(surface && at);
  *(double *)((char *)(__bridge void *)surface + ivar_getOffset(at)) = now() - ms;
}

static void accessible(NSView *v) {
  id action = button(v.accessibilityChildren);
  id field = v.accessibilityFocusedUIElement;
  assert(action && [[field accessibilityRole] isEqual:NSAccessibilityTextFieldRole]);
  // One element has the focus only while its surface has the keyboard.
  assert(![field isAccessibilityFocused] && [v becomeFirstResponder] && [field isAccessibilityFocused]);
  frame_now();
  guest_ax_posted();
  guest_change(110);
  frame_now();
  NSArray *posted = guest_ax_posted();
  assert(count_of(posted, NSAccessibilityTitleChangedNotification, action) == 1);
  [field setAccessibilityValue:@"abcd"];
  frame_now();
  posted = guest_ax_posted();
  assert(count_of(posted, NSAccessibilityValueChangedNotification, field) == 1 &&
         count_of(posted, NSAccessibilitySelectedTextChangedNotification, field) == 1);
  assert([field accessibilityNumberOfCharacters] == 4 && [[field accessibilitySelectedText] isEqual:@""]);
  assert(NSEqualRanges([field accessibilitySelectedTextRange], NSMakeRange(4, 0)));
  // Which words of a field show is not known, and not said.
  assert(![field isAccessibilitySelectorAllowed:@selector(accessibilityVisibleCharacterRange)]);
  assert([field isAccessibilitySelectorAllowed:@selector(accessibilitySelectedTextRange)]);
  assert(![action isAccessibilitySelectorAllowed:@selector(accessibilitySelectedTextRange)]);
  // The value, its length and the caret are of the same words, in UTF-16, whatever is in them; none where it is empty.
  for (NSString *words in @[@"", @"a\\nb\\\\", @"one\ntwo\r\x1f", @"文😀e\u0301", @"abcd"]) {
    [field setAccessibilityValue:words];
    frame_now();
    NSString *read = [field accessibilityValue] ?: @"";
    if (![words containsString:@"\r"]) assert([read isEqual:words]);
    else assert([read hasPrefix:@"one\ntwo"]);
    assert([field accessibilityNumberOfCharacters] == (NSInteger)read.length);
    assert(NSEqualRanges([field accessibilitySelectedTextRange], NSMakeRange(read.length, 0)));
  }
  // A surface not read before, first read as another tells a change: its own tree comes with its next frame.
  NSView *parent2 = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 192, 128)];
  assert(iv_remote_attach((__bridge void *)parent2, "cold", 0) == 2 && iv_remote_resize(2, 192, 128, 2) == IV_OK);
  NSView *cold = (__bridge NSView *)iv_remote_view(2);
  frame_of(2);
  guest_ax_posted();
  guest_ax_reads(cold);
  guest_change(111);
  frame_of(1);
  guest_ax_reads(nil);
  // (the other surface can draw in the same tick)
  NSArray *heard = guest_ax_posted();
  assert(count_of(heard, NSAccessibilityTitleChangedNotification, action) == 1);
  frame_of(2);
  heard = [heard arrayByAddingObjectsFromArray:guest_ax_posted()];
  assert(count_of(heard, NSAccessibilityLayoutChangedNotification, cold) == 1);
  assert(button(cold.accessibilityChildren) && button(cold.accessibilityChildren) != action);
  iv_remote_detach(2);
  guest_change(110);
  frame_now();
  guest_ax_posted();
  guest_ax_posted();
  // Unread for 10 s, a surface with the keyboard still tells its changes.
  unasked(action, 11000);
  guest_change(111);
  frame_now();
  assert(count_of(guest_ax_posted(), NSAccessibilityTitleChangedNotification, action) == 1);
  // Without it nothing is made, and what a client holds is brought up to date as it asks, with no frame.
  assert([v resignFirstResponder]);
  frame_now();
  guest_ax_posted();
  unasked(action, 11000);
  guest_change(110);
  frame_now();
  assert(!guest_ax_posted().count);
  int before = wakes;
  assert([[action accessibilityLabel] isEqual:@"Renamed action"] && button(v.accessibilityChildren) == nil);
  assert(wakes == before && q_head == q_tail);
  assert(v.accessibilityFocusedUIElement == field && [[field accessibilityValue] isEqual:@"abcd"]);
  guest_change(111);
  frame_now();
  assert(button(v.accessibilityChildren) == action);
  // AppKit passes the view over: the window holds its children, and says so both ways.
  NSView *parent = v.superview;
  NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 192, 128) styleMask:NSWindowStyleMaskBorderless
                                              backing:NSBackingStoreBuffered defer:YES];
  w.releasedWhenClosed = NO;
  [w.contentView addSubview:parent];
  id top = v.accessibilityChildren[0];
  assert([top accessibilityParent] == NSAccessibilityUnignoredAncestor(v) && [top accessibilityParent] != v);
  // A query never moves the keyboard. A client that asks for the focus of a widget does.
  assert(w.firstResponder != v);
  [field setAccessibilityFocused:YES];
  assert(w.firstResponder == v);
  [w makeFirstResponder:nil];
  [parent removeFromSuperview];
  frame_now();
  assert([v becomeFirstResponder]);
  puts("AX first query, notifications, selection, idle and holder ok");
}

static void region(NSView *v) {
  uint64_t gen = lease.generation;
  iv_bounds target = {.x = 34.25f, .y = 17.25f, .width = 90, .height = 60,
                      .left = 2, .top = 1, .right = 3.5f, .bottom = 2.5f};
  uint64_t ticket = iv_remote_request(1);
  assert(iv_remote_resize_with_target(1, 192, 128, 2, &target) == IV_OK);
  target.x = NAN;
  assert(iv_remote_resize_with_target(1, 64, 64, 2, &target) != IV_OK);
  target.x = 0;
  target.scale = 1;
  assert(iv_remote_resize_with_target(1, 64, 64, 2, &target) == IV_INVALID);
  assert(NSEqualSizes(v.frame.size, NSMakeSize(192, 128)));
  iv_remote_presented(&lease);
  assert(!iv_remote_take(1));
  draw();
  assert(frame.generation == gen + 1 && frame.flags == 3 && frame.ticket == ticket);
  assert(frame.origin_x == 32 && frame.origin_y == 16 && frame.width == 192 && frame.height == 128);
  assert(records[0] == -32 && records[1] == -16 && records[2] == 192 && records[3] == 128);
  packet = nil;
  iv_remote_retire(&lease, IV_RELEASED);
  guest_change(5);
  iv_remote_request(1);
  draw();
  assert(!frame.flags && frame.damage_count == 2);
  iv_rect a = frame.damage[0], b = frame.damage[1];
  assert(!a.x && !a.y && a.width == 3 && a.height == 7);
  assert(b.x == 189 && b.y == 126 && b.width == 3 && b.height == 2);
  packet = nil;
  iv_remote_retire(&lease, IV_RELEASED);
  guest_change(0);
  puts("atomic target, full layout and clipped damage ok");
}

static void assert_query_tier(int sh, int ly, int lr, int ms, int tw, int el) {
  assert(guest_status(34) == sh);
  assert(guest_status(112) == ly);
  assert(guest_status(35) == lr);
  assert(guest_status(25) == ms);
  assert(guest_status(26) == tw);
  assert(guest_status(36) == el);
}

int main(int argc, char **argv) {
  @autoreleasepool {
    assert(argc == 3);
    setbuf(stdout, NULL);
    consumer = argv[1];
    producer_t0 = now();
    printf("producer pid=%d\n", NSProcessInfo.processInfo.processIdentifier);
    graphics();
    NSData *png = [NSData dataWithContentsOfFile:@(argv[2])];
    assert(png.length);
    guest_start(png.bytes, (int)png.length);
    // Unconfigured (before iv_remote_configure): all 6 capability queries must be false.
    assert_query_tier(0, 0, 0, 0, 0, 0);
    assert(guest_status(14) == 0);
    iv_remote_sink sink = {sizeof(sink), IV_WIRE_V1, NULL, wake, enqueue, hit};
    assert(iv_remote_configure(&sink, 1) == IV_OK);
    // v1 sink must report all 6 capability queries false and CustomShader::compile() == None.
    assert_query_tier(0, 0, 0, 0, 0, 0);
    assert(guest_status(14) == 0);
    NSView *parent = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 192, 128)];
    assert(iv_remote_attach((__bridge void *)parent, "test", 0) == 1 && wakes);
    NSView *v = (__bridge NSView *)iv_remote_view(1);
    assert(v.superview == parent);
    assert(iv_remote_resize(1, 192, 128, 2) == IV_OK);
    uint64_t ticket = iv_remote_request(1);
    draw();
    assert(frame.ticket == ticket && frame.flags == 3 && updated(IV_ATLAS_MASK, IV_R8));
    // The first query is answered at once, from the frame that was drawn before it.
    int asked = wakes;
    assert(button(v.accessibilityChildren) && wakes == asked && q_head == q_tail);
    render(0);
    iv_remote_retire(&lease, IV_HIDDEN);
    assert(!iv_remote_take(1));
    {
      double t_img = now();
      int iters = 0;
      while (now() - t_img < 5000.0) {
        pump_runloop(0.005);
        ++iters;
        iv_remote_request(1);
        draw();
        if (updated(1, IV_BGRA8_PREMUL)) break;
        render(0);
        iv_remote_retire(&lease, IV_HIDDEN);
      }
      if (!updated(1, IV_BGRA8_PREMUL)) {
        fprintf(stderr, "v1 red.png decode timed out after %.1f ms (%d iters)\n", now() - t_img, iters);
        assert(updated(1, IV_BGRA8_PREMUL));
      }
    }
    NSData *photo = render(1);
    iv_remote_retire(&lease, IV_RELEASED);
    guest_change(1);
    ticket = iv_remote_request(1);
    draw();
    assert(updated(IV_ATLAS_MASK, IV_R8) && !updated(1, IV_BGRA8_PREMUL));
    NSData *reference = render(1);
    assert(![reference isEqual:photo]);
    iv_gpu_lease stale = lease;
    unsigned atlas = frame.atlas_generation;
    stop();
    graphics();
    assert(iv_remote_restart(2) == IV_OK && iv_remote_restart(1) == IV_STALE);
    draw();
    assert(frame.flags == 3 && frame.atlas_generation > atlas && frame.ticket == ticket);
    assert(updated(1, IV_BGRA8_PREMUL) && updated(IV_ATLAS_MASK, IV_R8));
    assert([reference isEqual:render(1)]);
    iv_remote_presented(&stale);
    iv_remote_retire(&stale, IV_CANCELED);
    assert(!iv_remote_take(1));
    iv_remote_presented(&lease);
    iv_remote_retire(&lease, IV_RELEASED);
    assert(iv_remote_take(1) == ticket && !iv_remote_take(1));
    ticket = iv_remote_request(1);
    iv_remote_cancel(1, ticket);
    reject = 1;
    assert(iv_remote_tick(now()) == IV_NO_SPACE);
    reject = 0;
    draw();
    assert(frame.flags == 3 && !frame.ticket && [reference isEqual:render(1)]);
    iv_remote_retire(&lease, IV_RELEASED);
    guest_change(3);
    iv_remote_request(1);
    draw();
    assert(updated(1, IV_DROP));
    NSData *dropped = render(0);
    iv_remote_retire(&lease, IV_RELEASED);
    guest_change(4);
    iv_remote_invalidate(1);
    draw();
    assert(![dropped isEqual:render(0)]);
    iv_remote_retire(&lease, IV_RELEASED);
    puts("clipped list scroll and glass pixels ok");
    reset_consumer_next();
    assert(guest_status(4) > 0);
    region(v);
    input((NSView<NSTextInputClient> *)v);
    accessible(v);
    testTree = v;
    assert(iv_remote_resize_with_target(1, 192, 128, 2, NULL) == IV_OK);
    draw();
    assert(!frame.origin_x && !frame.origin_y && frame.width == 384 && frame.height == 256 && frame.flags == 3);
    packet = nil;
    iv_remote_retire(&lease, IV_RELEASED);
    iv_remote_detach(1);
    assert(!v.superview && !iv_remote_view(1));
    graphics();
    // Wire v2 without IV_CAP_SHADER must report all 6 capability queries false.
    testTree = nil;
    // Old-size sink (pre-capabilities struct_size = offsetof(capabilities)) must default capabilities to 0.
    iv_remote_sink sink2_old = {offsetof(iv_remote_sink, capabilities), IV_WIRE_V2, NULL, wake, enqueue, hit, IV_CAP_SHADER};
    assert(iv_remote_configure(&sink2_old, 3) == IV_OK);
    assert_query_tier(0, 0, 0, 0, 0, 0);
    assert(guest_status(14) == 0);

    iv_remote_sink sink2_nocap = {sizeof(sink2_nocap), IV_WIRE_V2, NULL, wake, enqueue, hit, 0};
    assert(iv_remote_configure(&sink2_nocap, 3) == IV_OK);
    assert_query_tier(0, 0, 0, 0, 0, 0);
    assert(guest_status(14) == 0);

    // Tier: SHADER | MESH (without LAYER): shader=1, layer=1, layer_render=0, mesh=1, texture_warp=1, effect_layer=0.
    iv_remote_sink sink2_sm = {sizeof(sink2_sm), IV_WIRE_V2, NULL, wake, enqueue, hit, IV_CAP_SHADER | IV_CAP_MESH};
    assert(iv_remote_configure(&sink2_sm, 3) == IV_OK);
    assert_query_tier(1, 1, 0, 1, 1, 0);

    // Reconfiguring back down to V2 without SHADER must unhook shader_supported() -> 0.
    assert(iv_remote_configure(&sink2_nocap, 3) == IV_OK);
    assert_query_tier(0, 0, 0, 0, 0, 0);

    // Wire v2 with IV_CAP_SHADER only: shader=1, layer=1, layer_render=0, mesh=0, texture_warp=0, effect_layer=0.
    iv_remote_sink sink2 = {sizeof(sink2), IV_WIRE_V2, NULL, wake, enqueue, hit, IV_CAP_SHADER};
    assert(iv_remote_configure(&sink2, 3) == IV_OK);
    assert_query_tier(1, 1, 0, 0, 0, 0);
    assert(iv_remote_attach((__bridge void *)parent, "v2", 0) == 1);
    assert(iv_remote_resize(1, 192, 128, 2) == IV_OK);
    guest_change(106);
    iv_remote_request(1);
    draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
    assert(frame.abi_version == IV_WIRE_V2 && frame.op_count >= 2);
    NSData *shader_ref = render_v2();
    const uint8_t *px = (const uint8_t *)shader_ref.bytes + 33;
    // Expected vec4(0.25, 0.85, 0.65, 1.0) in BGRA8: B~166, G~217, R~64, A=255.
    assert(abs((int)px[0] - 166) <= 2 && abs((int)px[1] - 217) <= 2 &&
           abs((int)px[2] - 64) <= 2 && px[3] == 255);
    iv_remote_retire(&lease, IV_RELEASED);

    // 1) One-shot shader target survives resize and atlas reset, with gpu_surface_epoch unchanged.
    guest_change(12);
    iv_remote_invalidate(1);
    draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
    NSData *oneshot_ref = render_v2();
    iv_remote_retire(&lease, IV_RELEASED);
    {
      const uint8_t *p2 = (const uint8_t *)oneshot_ref.bytes + 37;
      // Magenta (0.9, 0.2, 0.8, 1.0) in BGRA8: B~204, G~51, R~230, A=255.
      assert(abs((int)p2[0] - 204) <= 2 && abs((int)p2[1] - 51) <= 2 &&
             abs((int)p2[2] - 230) <= 2 && p2[3] == 255);
    }
    int ep_stable = guest_status(113);
    assert(iv_remote_resize(1, 188, 128, 2) == IV_OK);
    draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
    assert(frame.flags == 3 && guest_status(113) == ep_stable);
    {
      NSData *resized = render_v2();
      iv_remote_retire(&lease, IV_RELEASED);
      const uint8_t *p2 = (const uint8_t *)resized.bytes + 37;
      assert(abs((int)p2[0] - 204) <= 2 && abs((int)p2[1] - 51) <= 2 &&
             abs((int)p2[2] - 230) <= 2 && p2[3] == 255);
    }
    assert(iv_remote_resize(1, 192, 128, 2) == IV_OK);
    draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
    render_v2();
    iv_remote_retire(&lease, IV_RELEASED);

    // Atlas reset (full replay): gpu_surface_epoch must NOT increment, one-shot target must still show magenta.
    guest_change(8);
    iv_remote_invalidate(1);
    draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
    assert(frame.flags == 3 && guest_status(113) == ep_stable);
    {
      NSData *after_atlas = render_v2();
      iv_remote_retire(&lease, IV_RELEASED);
      const uint8_t *p2 = (const uint8_t *)after_atlas.bytes + 37;
      assert(abs((int)p2[0] - 204) <= 2 && abs((int)p2[1] - 51) <= 2 &&
             abs((int)p2[2] - 230) <= 2 && p2[3] == 255);
    }

    // A0) Single surface: 6 distinct new programs + 6 targets + 6 runs in ONE frame (guest truncates at 4 new PROGRAMs).
    //     After convergence, all 6 non-overlapping views must show their own colors (5th=cyan, 6th=magenta).
    {
      // Warm up "0" and "1" glyphs before A0 so toggling a0_tick produces a pure delta (flags=0, damage=1, updates=0).
      guest_change(42);
      iv_remote_invalidate(1);
      draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
      render_v2();
      iv_remote_retire(&lease, IV_RELEASED);
      guest_change(42);
      iv_remote_invalidate(1);
      draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
      render_v2();
      iv_remote_retire(&lease, IV_RELEASED);

      guest_change(40);
      for (int iter = 0; iter < 6; ++iter) {
        if (iter > 0) guest_change(42);  // unrelated dirty box on subsequent frames -> keeps kept=1!
        if (q_head == q_tail) {
          assert(iv_remote_tick(now()) == IV_OK);
          if (q_head == q_tail) break;
        }
        assert(pop_packet());
        decode_current(IV_WIRE_V2, IV_CAP_SHADER);
        printf("A0 iter=%d serial=%llu base=%llu flags=%u updates=%u ops=%u damage=%u\n",
               iter, frame.serial, frame.base_serial, frame.flags, frame.update_count, frame.op_count, frame.damage_count);
        render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
        if (iter > 0 && frame.op_count == 0) break;
      }
      printf("A0 pixels BGRA: 0=(%u,%u,%u) 1=(%u,%u,%u) 2=(%u,%u,%u) 3=(%u,%u,%u) 4=(%u,%u,%u) 5=(%u,%u,%u)\n",
             last_a0_px[0][0], last_a0_px[0][1], last_a0_px[0][2],
             last_a0_px[1][0], last_a0_px[1][1], last_a0_px[1][2],
             last_a0_px[2][0], last_a0_px[2][1], last_a0_px[2][2],
             last_a0_px[3][0], last_a0_px[3][1], last_a0_px[3][2],
             last_a0_px[4][0], last_a0_px[4][1], last_a0_px[4][2],
             last_a0_px[5][0], last_a0_px[5][1], last_a0_px[5][2]);
      // 0: red, 1: green, 2: blue, 3: yellow, 4: cyan (B>200,G>200,R<30), 5: magenta (B>200,G<30,R>200)
      assert(last_a0_px[0][2] > 200 && last_a0_px[0][1] < 30 && last_a0_px[0][0] < 30);
      assert(last_a0_px[1][1] > 200 && last_a0_px[1][2] < 30 && last_a0_px[1][0] < 30);
      assert(last_a0_px[2][0] > 200 && last_a0_px[2][1] < 30 && last_a0_px[2][2] < 30);
      assert(last_a0_px[3][2] > 200 && last_a0_px[3][1] > 200 && last_a0_px[3][0] < 30);
      assert(last_a0_px[4][0] > 200 && last_a0_px[4][1] > 200 && last_a0_px[4][2] < 30);
      assert(last_a0_px[5][0] > 200 && last_a0_px[5][1] < 30 && last_a0_px[5][2] > 200);
      guest_change(41);
      for (int iter = 0; iter < 4; ++iter) {
        if (q_head == q_tail) {
          assert(iv_remote_tick(now()) == IV_OK);
          if (q_head == q_tail) break;
        }
        assert(pop_packet());
        decode_current(IV_WIRE_V2, IV_CAP_SHADER);
        render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
      }
    }

    // 2) Cross-surface sharing: attach surface 2 and display the layer rendered on surface 1.
    NSView *parent2 = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 192, 128)];
    assert(iv_remote_attach((__bridge void *)parent2, "v2-s2", 0) == 2);
    assert(iv_remote_resize(2, 192, 128, 2) == IV_OK);
    draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
    assert(frame.surface == 2);
    {
      NSData *s2_f = render_v2();
      iv_remote_retire(&lease, IV_RELEASED);
      const uint8_t *p2 = (const uint8_t *)s2_f.bytes + 37;
      assert(abs((int)p2[0] - 204) <= 2 && abs((int)p2[1] - 51) <= 2 &&
             abs((int)p2[2] - 230) <= 2 && p2[3] == 255);
    }
    iv_remote_detach(2);

    // 3) Ordered drop Order A: read previously rendered oneshot_tgt into box3_tgt, then destroy oneshot_tgt in same frame.
    guest_change(13);
    iv_remote_invalidate(1);
    draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
    {
      NSData *ord_a = render_v2();
      iv_remote_retire(&lease, IV_RELEASED);
      const uint8_t *p3 = (const uint8_t *)ord_a.bytes + 41;
      assert(abs((int)p3[0] - 204) <= 2 && abs((int)p3[1] - 51) <= 2 &&
             abs((int)p3[2] - 230) <= 2 && p3[3] == 255);
    }

    // 4) Ordered drop Order B: same-frame create temp T (yellow), read T into box3_tgt, then destroy T.
    guest_change(14);
    iv_remote_invalidate(1);
    draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
    {
      NSData *ord_b = render_v2();
      iv_remote_retire(&lease, IV_RELEASED);
      const uint8_t *p3 = (const uint8_t *)ord_b.bytes + 41;
      // Yellow (0.9, 0.9, 0.1, 1.0) in BGRA8: B~26, G~230, R~230, A=255.
      assert(abs((int)p3[0] - 26) <= 2 && abs((int)p3[1] - 230) <= 2 &&
             abs((int)p3[2] - 230) <= 2 && p3[3] == 255);
    }

    // 5) (L) / A1: Image ID as shader input returns false; freeing image immediately does not stall frames.
    guest_change(15);
    {
      double t_img = now();
      while (!guest_status(16) && now() - t_img < 5000.0)
        pump_runloop(0.005);
      if (guest_status(16) != 1) {
        fprintf(stderr, "A1 shader_only_id decode timed out after %.1f ms (status=%d)\n",
                now() - t_img, guest_status(16));
        assert(guest_status(16) == 1);
      }
    }
    guest_change(21);
    assert(guest_status(22) == 1);
    iv_remote_invalidate(1);
    draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
    render_v2();
    iv_remote_retire(&lease, IV_RELEASED);

    // 6) Canceled packet keeps ops in unacked window and delivers on next frame without GPU reset.
    guest_change(18);
    iv_remote_invalidate(1);
    reject = 1;
    assert(iv_remote_tick(now()) == IV_NO_SPACE);
    assert(guest_status(113) == ep_stable);
    reject = 0;
    draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
    assert(frame.flags == 3 && frame.op_count >= 2 && guest_status(113) == ep_stable);
    {
      NSData *replayed = render_v2();
      iv_remote_retire(&lease, IV_RELEASED);
      const uint8_t *p3 = (const uint8_t *)replayed.bytes + 41;
      assert(abs((int)p3[0] - 26) <= 2 && abs((int)p3[1] - 128) <= 2 &&
             abs((int)p3[2] - 242) <= 2 && p3[3] == 255);
    }

    // 7) Report chain: compile failure -> iv_gpu_take_report -> iv_remote_ops_report -> subsequent run returns false.
    guest_change(16);
    iv_remote_invalidate(1);
    draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
    render_v2();
    iv_remote_retire(&lease, IV_RELEASED);
    assert(last_rep_fails >= 1);
    guest_change(17);
    assert(guest_status(17) == 1);

    // Precompile check: compile() emits PROGRAM without RUN; after ack, first run emits only SHADER_RUN.
    guest_change(10);
    iv_remote_invalidate(1);
    draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
    {
      unsigned progs = 0, runs = 0;
      size_t off = 0;
      iv_op item;
      while (iv_wire_op_read(frame.ops_wire, frame.ops_bytes, &off, &item)) {
        if (item.kind == IV_OP_PROGRAM) ++progs;
        if (item.kind == IV_OP_SHADER_RUN) ++runs;
      }
      assert(progs == 1 && runs == 0);
    }
    render_v2();
    iv_remote_retire(&lease, IV_RELEASED);
    guest_change(11);
    iv_remote_invalidate(1);
    draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
    {
      unsigned progs = 0, runs = 0;
      size_t off = 0;
      iv_op item;
      while (iv_wire_op_read(frame.ops_wire, frame.ops_bytes, &off, &item)) {
        if (item.kind == IV_OP_PROGRAM) ++progs;
        if (item.kind == IV_OP_SHADER_RUN) ++runs;
      }
      assert(progs == 0 && runs == 1);
    }
    render_v2();
    iv_remote_retire(&lease, IV_RELEASED);

    // 7b) Simulated realistic embedding host chaos test (O):
    //     Two surfaces, random skip-and-retire-RELEASED (never reaches device!), drop-and-retire-CANCELED,
    //     interleaved surface delivery, same-epoch device restart, plus exact-once accumulator shader proof!
    {
      guest_change(107);  // turn off shader_on
      reset_consumer_next();
      assert(iv_remote_restart(5) == IV_OK);
      // Reattach surface 2 so both surfaces are live.
      assert(iv_remote_attach((__bridge void *)parent2, "v2-chaos2", 0) == 2);
      assert(iv_remote_resize(2, 192, 128, 2) == IV_OK);
      // Establish clean baseline on epoch 5 (surface 1 & 2).
      for (int s_id = 1; s_id <= 2; ++s_id) {
        iv_remote_invalidate(s_id);
        draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
        render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
      }

      // Phase A: same-epoch device restart detection!
      // Start accumulator (R=0), step 3 times, then kill consumer and restart with SAME epoch 5.
      guest_change(34);
      for (int k = 0; k < 3; ++k) guest_change(35);
      iv_remote_invalidate(1);
      draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
      render_v2();
      iv_remote_retire(&lease, IV_RELEASED);
      // Drain any queued packet from surface 2 before killing consumer.
      while (pop_packet()) {
        decode_current(IV_WIRE_V2, IV_CAP_SHADER);
        render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
      }
      int ep_before_same_epoch_restart = guest_status(113);
      stop();  // consumer dies and will respawn with SAME epoch 5 (new random instance!)
      // Rebind surfaces on same epoch 5 so the fresh consumer gets a FULL frame; ops_first_seq > 1 hits gap ->
      // device emits report with new instance -> guest detects instance change, emits OUTSIDE_GPU_RESET,
      // re-enqueues live programs, realigns seq!
      assert(iv_remote_resize(1, 192, 128, 2) == IV_OK);
      assert(iv_remote_resize(2, 192, 128, 2) == IV_OK);
      guest_change(35);
      draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
      render_v2();
      iv_remote_retire(&lease, IV_RELEASED);
      assert(guest_status(113) > ep_before_same_epoch_restart);
      while (pop_packet()) {
        decode_current(IV_WIRE_V2, IV_CAP_SHADER);
        render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
      }
      guest_change(36);
      // Drain drops from Phase A.
      for (int iter = 0; iter < 8; ++iter) {
        if (q_head == q_tail) assert(iv_remote_tick(now()) == IV_OK);
        if (!pop_packet()) break;
        iv_base *b = &bases[lease.surface];
        if (b->epoch != lease.epoch || b->generation != lease.generation || b->abi_version != IV_WIRE_V2)
          *b = (iv_base){lease.epoch, lease.generation, 0, lease.surface, 0, IV_CAP_SHADER, IV_WIRE_V2};
        frame.struct_size = sizeof(frame);
        assert(iv_wire_decode(packet.bytes, packet.length, b, &frame, records, sizeof(records) / sizeof(float)) == IV_OK);
        b->serial = frame.serial;
        b->atlas_generation = frame.atlas_generation;
        render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
      }

      // Phase B: Exact-once accumulator under realistic host chaos (N = 12 steps).
      // Every step adds +1/255 to R. Randomly skip+RELEASED, drop+CANCELED, interleave surfaces 1 & 2,
      // and drop some reports; final pixel R MUST be exactly 12!
      guest_change(34);  // R = 0
      const int N_STEPS = 12;
      uint32_t rng = 0xCAFEBABEU;
      for (int step = 0; step < N_STEPS; ++step) {
        guest_change(35);  // R += 1/255
        rng = rng * 1664525U + 1013904223U;
        int surf_pick = (rng & 1) ? 2 : 1;
        iv_remote_invalidate(surf_pick);
        draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
        uint32_t action = (rng >> 8) % 4;
        if (action == 0) {
          // Real host behavior: accept packet, DO NOT send to device, retire IV_RELEASED!
          packet = nil;
          iv_remote_retire(&lease, IV_RELEASED);
        } else if (action == 1) {
          // Drop queued packet, retire IV_CANCELED!
          packet = nil;
          iv_remote_retire(&lease, IV_CANCELED);
        } else if (action == 2) {
          // Deliver to device, but DROP the report (guest will resend prefix on next frame, device deduplicates!).
          NSData *r = render_v2_ex(NO);
          iv_remote_retire(&lease, r ? IV_RELEASED : IV_CANCELED);
        } else {
          // Normal delivery + report.
          NSData *r = render_v2_ex(YES);
          iv_remote_retire(&lease, r ? IV_RELEASED : IV_CANCELED);
        }
      }
      // Deliver remaining unacked ops and read box3 pixel on surface 1.
      NSData *acc_final = nil;
      for (int iter = 0; iter < 12; ++iter) {
        iv_remote_invalidate(1);
        draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
        NSData *r = render_v2();
        if (!r) {
          iv_remote_retire(&lease, IV_CANCELED);
          continue;
        }
        iv_remote_retire(&lease, IV_RELEASED);
        if (lease.surface == 1) acc_final = r;
        if (lease.surface == 1 && frame.op_count == 0) break;
      }
      assert(acc_final != nil);
      const uint8_t *pacc = (const uint8_t *)acc_final.bytes + 41;
      // Exact-once proof: R MUST be exactly N_STEPS (12)!
      assert(pacc[2] == N_STEPS && pacc[3] == 255);

      // Destroy accumulator objects and detach surface 2 -> drain and assert zero device leaks.
      guest_change(36);
      iv_remote_detach(2);
      while (pop_packet()) {
        decode_current(IV_WIRE_V2, IV_CAP_SHADER);
        NSData *r = render_v2();
        iv_remote_retire(&lease, r ? IV_RELEASED : IV_CANCELED);
      }
      for (int iter = 0; iter < 8; ++iter) {
        iv_remote_invalidate(1);
        draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
        NSData *r = render_v2();
        iv_remote_retire(&lease, r ? IV_RELEASED : IV_CANCELED);
        if (r && frame.op_count == 0) break;
      }
      assert(last_dev_layers == 0 && last_dev_layer_bytes == 0);
    }

    // 8) Queue full with 1024 RUNs (backpressure) -> DROPs still enqueue and drain so device programs/layers/bytes reach 0.
    {
      guest_change(107);
      reset_consumer_next();
      assert(iv_remote_restart(6) == IV_OK);
      draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
      render_v2();
      iv_remote_retire(&lease, IV_RELEASED);

      guest_change(29);  // fills 1024 ops, confirms 1025th fails, then destroys all 3 targets + 3 programs
      assert(guest_status(21) == 1);
      for (int iter = 0; iter < 16; ++iter) {
        if (q_head == q_tail) assert(iv_remote_tick(now()) == IV_OK);
        if (!pop_packet()) break;
        iv_base *b = &bases[lease.surface];
        if (b->epoch != lease.epoch || b->generation != lease.generation || b->abi_version != IV_WIRE_V2)
          *b = (iv_base){lease.epoch, lease.generation, 0, lease.surface, 0, IV_CAP_SHADER, IV_WIRE_V2};
        frame.struct_size = sizeof(frame);
        assert(iv_wire_decode(packet.bytes, packet.length, b, &frame, records, sizeof(records) / sizeof(float)) == IV_OK);
        b->serial = frame.serial;
        b->atlas_generation = frame.atlas_generation;
        render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
      }
      assert(last_dev_layers == 0 && last_dev_layer_bytes == 0);
    }

    // 9) C / P1-2: GPU Error -> content_lost -> OUTSIDE_GPU_RESET -> GpuCanvas redraws identically (kills O6 & G2).
    {
      guest_change(106);
      iv_remote_invalidate(1);
      draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
      render_v2();
      iv_remote_retire(&lease, IV_RELEASED);
      int ep_before_err = guest_status(113);
      next_render_force_err = YES;
      iv_remote_invalidate(1);
      draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
      render_v2();
      iv_remote_retire(&lease, IV_CANCELED);
      assert(guest_status(113) > ep_before_err);
      draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
      NSData *after_err = render_v2();
      iv_remote_retire(&lease, IV_RELEASED);
      const uint8_t *p1 = (const uint8_t *)after_err.bytes + 33;
      assert(abs((int)p1[0] - 166) <= 2 && abs((int)p1[1] - 217) <= 2 &&
             abs((int)p1[2] - 64) <= 2 && p1[3] == 255);
    }

    // 10) A.4 + A.5 + D + E:
    //     (A.4) Skip+RELEASED packet with 4 PROGRAMs, then add 2 more PROGRAMs+RUNs -> device quota_stops == 0!
    //     (A.5) Drop report while truncated -> 100ms fallback timer wakes & converges; no-report timer fires bounded!
    //     (D) Same-epoch device rebuild when acked_op_seq == 0 -> NO OUTSIDE_GPU_RESET, destroy leaks 0 layers!
    //     (E) Report with ops_applied > next_op_seq -> desync triggers OUTSIDE_GPU_RESET!
    {
      guest_change(107);
      reset_consumer_next();
      assert(iv_remote_restart(7) == IV_OK);
      // Warm up surface 1 with 0 ops (acked_op_seq == 0) so we can test (D) first!
      draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
      render_v2();
      iv_remote_retire(&lease, IV_RELEASED);
      // (D) Now dev_instance is known (from an empty-ops report? Send a synthetic 0-ack report for old instance,
      //     then rebuild consumer on same epoch 7 -> acked_op_seq is still 0 -> must NOT emit OUTSIDE_GPU_RESET!).
      {
        uint8_t syn0[IV_REPORT_HEADER_BYTES] = {0};
        uint32_t v2r = IV_REPORT_V3;
        uint64_t ep7 = 7, old_inst = 0x1122334455667788ULL;
        memcpy(syn0 + 0, &v2r, 4);
        memcpy(syn0 + 16, &ep7, 8);
        memcpy(syn0 + 24, &old_inst, 8);
        iv_remote_ops_report(syn0, sizeof(syn0));
        int ep_before_d = guest_status(113);
        guest_change(12);  // one-shot target + program (seqs 1..2, acked_op_seq == 0)
        iv_remote_invalidate(1);
        draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
        render_v2();  // real consumer has different instance != old_inst, executes seqs 1..2
        iv_remote_retire(&lease, IV_RELEASED);
        // Must NOT have triggered OUTSIDE_GPU_RESET!
        assert(guest_status(113) == ep_before_d);
        // Destroy one-shot target: because layers_sent was NOT cleared, DROP is sent and device layers == 0!
        guest_change(107);
        for (int iter = 0; iter < 4; ++iter) {
          if (q_head == q_tail) { assert(iv_remote_tick(now()) == IV_OK); if (q_head == q_tail) break; }
          assert(pop_packet());
          decode_current(IV_WIRE_V2, IV_CAP_SHADER);
          render_v2();
          iv_remote_retire(&lease, IV_RELEASED);
        }
        assert(last_dev_layers == 0 && last_dev_layer_bytes == 0);
      }

      // (A.4) Skip+RELEASED a packet carrying 4 PROGRAMs, then add 2 more -> device quota_stops stays 0!
      uint32_t qstops_before = last_dev_quota_stops;
      guest_change(40);  // 6 programs + 6 runs in one frame
      iv_remote_invalidate(1);
      draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
      // Real host skips first packet (4 PROGRAMs) and retires IV_RELEASED!
      packet = nil;
      iv_remote_retire(&lease, IV_RELEASED);
      // Host drives full replay (via resize) and delivers all packets normally:
      assert(iv_remote_resize(1, 192, 128, 2) == IV_OK);
      for (int iter = 0; iter < 6; ++iter) {
        if (q_head == q_tail) { assert(iv_remote_tick(now()) == IV_OK); if (q_head == q_tail) break; }
        assert(pop_packet());
        decode_current(IV_WIRE_V2, IV_CAP_SHADER);
        render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
      }
      assert(last_dev_quota_stops == qstops_before);
      assert(last_a0_px[4][0] > 200 && last_a0_px[4][1] > 200 && last_a0_px[4][2] < 30);
      assert(last_a0_px[5][0] > 200 && last_a0_px[5][1] < 30 && last_a0_px[5][2] > 200);
      guest_change(41);
      for (int iter = 0; iter < 4; ++iter) {
        if (q_head == q_tail) { assert(iv_remote_tick(now()) == IV_OK); if (q_head == q_tail) break; }
        assert(pop_packet());
        decode_current(IV_WIRE_V2, IV_CAP_SHADER);
        render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
      }

      // (A.5a) Clean-state truncation + dropped report: ivr_present itself must arm the
      //        100ms fallback timer (no prior timer armed, no report delivered).
      drain_owed_timers("A5a pre-drain");
      guest_change(40);  // truncated at 4 PROGRAMs -> surface 1 becomes newly owed & arms 100ms timer
      check_fallback_wake("A5a clean-state truncation fallback wake");
      // Only surface 1 owes a retry. Let the queued callback drain without
      // advancing backoff or rearming until the surface resumes.
      {
        uint64_t fires = iv_remote_owed_timer_fires_for_test();
        assert(iv_remote_owed_timer_inflight_for_test() > 0);
        iv_remote_set_paused(1, 1);
        drain_owed_timers("A5a paused");
        assert(iv_remote_owed_timer_fires_for_test() == fires);
        assert(iv_remote_tick(now()) == IV_OK && q_head == q_tail);
        int before = wakes;
        iv_remote_set_paused(1, 0);
        assert(wakes == before + 1 && iv_remote_owed_timer_inflight_for_test() == 1);
      }
      // Converge (full replay via resize after skipped packets) and clean up before backoff test.
      assert(iv_remote_resize(1, 192, 128, 2) == IV_OK);
      for (int iter = 0; iter < 6; ++iter) {
        if (q_head == q_tail) { assert(iv_remote_tick(now()) == IV_OK); if (q_head == q_tail) break; }
        assert(pop_packet());
        decode_current(IV_WIRE_V2, IV_CAP_SHADER);
        render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
      }
      assert(last_a0_px[5][0] > 200 && last_a0_px[5][2] > 200);
      guest_change(41);
      for (int iter = 0; iter < 4; ++iter) {
        if (q_head == q_tail) { assert(iv_remote_tick(now()) == IV_OK); if (q_head == q_tail) break; }
        assert(pop_packet());
        decode_current(IV_WIRE_V2, IV_CAP_SHADER);
        render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
      }

      // (A.5b) Backoff when host never forwards reports: wait until >= 3 idle fires, verify the
      //        armed delay starts at 100ms, strictly increases on each fire, reaches >= 800ms,
      //        and elapsed time is >= 650ms (3 idle fires require at least 100+200+400 = 700ms).
      //        Drain prior timers (inflight == 0) and record t_arm0 before arming so every counted
      //        fire originates after t_arm0 on the same monotonic clock family as
      //        dispatch_time(DISPATCH_TIME_NOW, ...), preventing preemption from shortening elapsed.
      drain_owed_timers("A5b pre-drain");
      double t_arm0 = now();
      guest_change(40);
      draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
      uint64_t fires0 = iv_remote_owed_timer_fires_for_test();
      uint64_t stale0 = iv_remote_owed_timer_stale_fires_for_test();
      uint32_t prev_delay = iv_remote_owed_timer_delay_ms_for_test();
      if (prev_delay != 100) {
        fprintf(stderr, "A5b expected initial delay 100ms, got %u ms\n", prev_delay);
        assert(prev_delay == 100);
      }
      uint64_t prev_fires = 0;
      packet = nil;  // host does not forward reports
      iv_remote_retire(&lease, IV_RELEASED);
      while (now() - t_arm0 < 10000.0) {
        pump_runloop(0.016);
        if (q_head == q_tail) assert(iv_remote_tick(now()) == IV_OK);
        if (pop_packet()) {
          decode_current(IV_WIRE_V2, IV_CAP_SHADER);
          packet = nil;  // host does not forward reports
          iv_remote_retire(&lease, IV_RELEASED);
        }
        uint64_t cur_fires = iv_remote_owed_timer_fires_for_test() - fires0;
        uint32_t cur_delay = iv_remote_owed_timer_delay_ms_for_test();
        if (cur_fires > prev_fires) {
          if (cur_delay <= prev_delay && prev_delay < 6400) {
            fprintf(stderr, "A5b backoff did not increase after %.1f ms: fires=%llu->%llu delay=%u->%u\n",
                    now() - t_arm0, (unsigned long long)prev_fires, (unsigned long long)cur_fires,
                    prev_delay, cur_delay);
            assert(cur_delay > prev_delay || prev_delay == 6400);
          }
          prev_fires = cur_fires;
          prev_delay = cur_delay;
        }
        if (cur_fires >= 3) break;
      }
      uint64_t fires = iv_remote_owed_timer_fires_for_test() - fires0;
      uint64_t stale = iv_remote_owed_timer_stale_fires_for_test() - stale0;
      uint32_t final_delay = iv_remote_owed_timer_delay_ms_for_test();
      double b_ms = now() - t_arm0;
      printf("A5b no-report backoff: elapsed=%.1f ms fires=%llu stale=%llu delay_ms=%u\n",
             b_ms, (unsigned long long)fires, (unsigned long long)stale, final_delay);
      if (fires < 3 || final_delay < 800 || b_ms < 650.0) {
        fprintf(stderr, "A5b failed after %.1f ms: fires=%llu stale=%llu delay_ms=%u inflight=%u\n",
                b_ms, (unsigned long long)fires, (unsigned long long)stale, final_delay,
                iv_remote_owed_timer_inflight_for_test());
        assert(fires >= 3 && final_delay >= 800 && b_ms >= 650.0);
      }
      // Resume reports & converge (full replay via resize after skipped packets).
      assert(iv_remote_resize(1, 192, 128, 2) == IV_OK);
      for (int iter = 0; iter < 6; ++iter) {
        if (q_head == q_tail) { assert(iv_remote_tick(now()) == IV_OK); if (q_head == q_tail) break; }
        assert(pop_packet());
        decode_current(IV_WIRE_V2, IV_CAP_SHADER);
        render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
      }
      assert(last_a0_px[5][0] > 200 && last_a0_px[5][2] > 200);
      guest_change(41);
      for (int iter = 0; iter < 4; ++iter) {
        if (q_head == q_tail) { assert(iv_remote_tick(now()) == IV_OK); if (q_head == q_tail) break; }
        assert(pop_packet());
        decode_current(IV_WIRE_V2, IV_CAP_SHADER);
        render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
      }

      // (A.5c) Backoff reset on fresh truncation: after backing off to >= 800ms above and converging,
      //        a new truncation + dropped report must reset the armed fallback delay to 100ms and wake.
      guest_change(40);
      check_fallback_wake("A5c post-backoff fresh truncation wake");
      assert(iv_remote_resize(1, 192, 128, 2) == IV_OK);
      for (int iter = 0; iter < 6; ++iter) {
        if (q_head == q_tail) { assert(iv_remote_tick(now()) == IV_OK); if (q_head == q_tail) break; }
        assert(pop_packet());
        decode_current(IV_WIRE_V2, IV_CAP_SHADER);
        render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
      }
      assert(last_a0_px[5][0] > 200 && last_a0_px[5][2] > 200);
      guest_change(41);
      for (int iter = 0; iter < 4; ++iter) {
        if (q_head == q_tail) { assert(iv_remote_tick(now()) == IV_OK); if (q_head == q_tail) break; }
        assert(pop_packet());
        decode_current(IV_WIRE_V2, IV_CAP_SHADER);
        render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
      }

      // (A.5d) Report wakeup gating: no-progress report does NOT wake owed surface;
      //        progress report wakes immediately (timer_fires unchanged).
      {
        drain_owed_timers("A5d pre-drain");
        uint64_t f_d0 = iv_remote_owed_timer_fires_for_test();
        double td = now();
        guest_change(40);
        draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
        // Deliver a duplicate (no-progress) report: rep_ops == current acked_op_seq.
        uint8_t dup_rep[IV_REPORT_HEADER_BYTES];
        memcpy(dup_rep, last_rep_buf, IV_REPORT_HEADER_BYTES);
        uint32_t zero_cnt = 0;
        memcpy(dup_rep + 4, &zero_cnt, 4);
        iv_remote_ops_report(dup_rep, IV_REPORT_HEADER_BYTES);
        assert(iv_remote_tick(now()) == IV_OK);
        assert(q_head == q_tail);  // must NOT have woken owed surface on no-progress report!
        // Now deliver real device render + progress report -> must wake immediately (0 timer fires)!
        render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
        if (iv_remote_owed_timer_fires_for_test() != f_d0) {
          fprintf(stderr, "A5d unexpected timer fire after %.1f ms: fires=%llu (expected %llu)\n",
                  now() - td, (unsigned long long)iv_remote_owed_timer_fires_for_test(),
                  (unsigned long long)f_d0);
          assert(iv_remote_owed_timer_fires_for_test() == f_d0);
        }
        assert(iv_remote_tick(now()) == IV_OK);
        assert(pop_packet());  // woken immediately by progress report!
        decode_current(IV_WIRE_V2, IV_CAP_SHADER);
        render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
        for (int iter = 0; iter < 4; ++iter) {
          if (q_head == q_tail) { assert(iv_remote_tick(now()) == IV_OK); if (q_head == q_tail) break; }
          assert(pop_packet());
          decode_current(IV_WIRE_V2, IV_CAP_SHADER);
          render_v2();
          iv_remote_retire(&lease, IV_RELEASED);
        }
        guest_change(41);
        for (int iter = 0; iter < 4; ++iter) {
          if (q_head == q_tail) { assert(iv_remote_tick(now()) == IV_OK); if (q_head == q_tail) break; }
          assert(pop_packet());
          decode_current(IV_WIRE_V2, IV_CAP_SHADER);
          render_v2();
          iv_remote_retire(&lease, IV_RELEASED);
        }
      }

      // (A.5e) Stale timer generation check: arm Timer 1 (gen=G, 100ms), immediately restart (gen=G+1)
      //        and re-arm Timer 2 (gen=G+2, 100ms). Wait until current-gen fires >= 1 and stale-gen
      //        ignored >= 1, then assert exact 1 stale ignore (Timer 1) and >= 1 current-gen fire
      //        (extra backoff fires under jitter do not affect the assertion).
      {
        drain_owed_timers("A5e pre-drain");
        uint64_t f_e0 = iv_remote_owed_timer_fires_for_test();
        uint64_t s_e0 = iv_remote_owed_timer_stale_fires_for_test();
        double te = now();
        guest_change(40);
        draw_abi(IV_WIRE_V2, IV_CAP_SHADER);  // arms Timer 1 (gen=G, 100ms)
        packet = nil;
        iv_remote_retire(&lease, IV_RELEASED);
        uint8_t syn_rst[IV_REPORT_HEADER_BYTES];
        memcpy(syn_rst, last_rep_buf, IV_REPORT_HEADER_BYTES);
        uint32_t zero_cnt = 0;
        uint64_t new_inst = 0xfeedfaceULL;
        memcpy(syn_rst + 4, &zero_cnt, 4);
        memcpy(syn_rst + 24, &new_inst, 8);
        iv_remote_ops_report(syn_rst, IV_REPORT_HEADER_BYTES);  // bumps gen=G+1, clears owed_surfaces
        guest_change(40);
        draw_abi(IV_WIRE_V2, IV_CAP_SHADER);  // newly_owed -> gen=G+2, arms Timer 2 (100ms)
        packet = nil;
        iv_remote_retire(&lease, IV_RELEASED);
        while (now() - te < 5000.0) {
          if (iv_remote_owed_timer_fires_for_test() - f_e0 >= 1 &&
              iv_remote_owed_timer_stale_fires_for_test() - s_e0 >= 1)
            break;
          pump_runloop(0.01);
        }
        uint64_t e_fires = iv_remote_owed_timer_fires_for_test() - f_e0;
        uint64_t e_stale = iv_remote_owed_timer_stale_fires_for_test() - s_e0;
        double e_ms = now() - te;
        printf("A5e stale-gen timer: elapsed=%.1f ms fires=%llu stale=%llu delay_ms=%u\n",
               e_ms, (unsigned long long)e_fires, (unsigned long long)e_stale,
               iv_remote_owed_timer_delay_ms_for_test());
        if (e_stale != 1 || e_fires < 1) {
          fprintf(stderr, "A5e failed after %.1f ms: fires=%llu stale=%llu inflight=%u delay_ms=%u\n",
                  e_ms, (unsigned long long)e_fires, (unsigned long long)e_stale,
                  iv_remote_owed_timer_inflight_for_test(), iv_remote_owed_timer_delay_ms_for_test());
          assert(e_stale == 1 && e_fires >= 1);
        }
        guest_change(41);
      }

      // Without IV_CAP_LAYER on v2 sink, hostapi::layer_render must return false.
      guest_change(50);
      assert(guest_status(23) == 0);

      // (E) Report claiming ops_applied > next_op_seq triggers desync restart (OUTSIDE_GPU_RESET).
      {
        int ep_before_e = guest_status(113);
        uint8_t syn_hi[IV_REPORT_HEADER_BYTES] = {0};
        uint32_t v2r = IV_REPORT_V3;
        uint64_t ep7 = 7, huge_ops = 999999ULL;
        memcpy(syn_hi + 0, &v2r, 4);
        memcpy(syn_hi + 16, &ep7, 8);
        memcpy(syn_hi + 24, last_rep_buf + 24, 8);  // same instance!
        memcpy(syn_hi + 32, &huge_ops, 8);
        iv_remote_ops_report(syn_hi, sizeof(syn_hi));
        assert(guest_status(113) > ep_before_e);
      }
    }

    // 11) iv_remote_restart (new epoch) emits OUTSIDE_GPU_RESET and GpuCanvas redraws identically.
    reset_consumer_next();
    assert(iv_remote_restart(8) == IV_OK);
    guest_change(106);
    iv_remote_invalidate(1);
    draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
    render_v2();
    iv_remote_retire(&lease, IV_RELEASED);
    reset_consumer_next();
    int ep_before_restart = guest_status(113);
    assert(iv_remote_restart(9) == IV_OK);
    assert(guest_status(113) > ep_before_restart);
    draw_abi(IV_WIRE_V2, IV_CAP_SHADER);
    assert(frame.flags == 3 && frame.op_count >= 2);
    {
      NSData *after_restart = render_v2();
      iv_remote_retire(&lease, IV_RELEASED);
      const uint8_t *p1 = (const uint8_t *)after_restart.bytes + 33;
      assert(abs((int)p1[0] - 166) <= 2 && abs((int)p1[1] - 217) <= 2 &&
             abs((int)p1[2] - 64) <= 2 && p1[3] == 255);
    }

    guest_change(107);
    reset_consumer_next();
    iv_remote_detach(1);
    graphics();
    puts("v2 two-process custom shader, seq-ack, chaos exact-once, same-epoch restart, A1, backpressure ok");

    // 12) Wire v2 with IV_CAP_SHADER | IV_CAP_LAYER: two-process IV_OP_LAYER_RENDER
    //     (perspective_3d, capture_subtree_snapshot with layer-only image, freed-image N3,
    //      covered vs uncovered failure + 2s->4s cooldown backoff, >2MiB cap, 1000-inst measurement).
    {
      uint32_t lcaps = IV_CAP_SHADER | IV_CAP_LAYER;
      iv_remote_sink bad_lsink = {sizeof(bad_lsink), IV_WIRE_V2, NULL, wake, enqueue, hit, IV_CAP_LAYER};
      assert(iv_remote_configure(&bad_lsink, 10) == IV_UNSUPPORTED);

      iv_remote_sink sink_lr = {sizeof(sink_lr), IV_WIRE_V2, NULL, wake, enqueue, hit, lcaps};
      assert(iv_remote_configure(&sink_lr, 10) == IV_OK);
      assert(iv_remote_attach((__bridge void *)parent, "v2layer", 0) == 1);
      assert(iv_remote_resize(1, 192, 128, 2) == IV_OK);
      v2_use_layer = YES;

      // Warm up initial frame & let mem:lr_only decode finish.
      draw_abi(IV_WIRE_V2, lcaps);
      render_v2();
      iv_remote_retire(&lease, IV_RELEASED);

      // (12a) > 2 MiB single LAYER_RENDER (8192 instances) rejected by guest hook;
      //       SHADER|LAYER tier: shader=1, layer=1, layer_render=1, mesh=0, texture_warp=0, effect_layer=1.
      assert_query_tier(1, 1, 1, 0, 0, 1);
      guest_change(59);
      assert(guest_status(23) == 0);

      // (12b) perspective_3d card + capture_subtree_snapshot with layer-only image ("mem:lr_only").
      guest_change(51);  // perspective_3d cyan card at box2 (356, 112)
      guest_change(52);  // first capture starts async decode of mem:lr_only
      {
        double t_dec = now();
        while (!guest_status(37) && now() - t_dec < 5000.0) {
          pump_runloop(0.005);
        }
        if (guest_status(37) != 1) {
          fprintf(stderr, "12b mem:lr_only decode timed out after %.1f ms (status=%d)\n",
                  now() - t_dec, guest_status(37));
          assert(guest_status(37) == 1);
        }
      }
      guest_change(52);  // second capture emits kind=4 for decoded mem:lr_only (layer-only image!)
      assert(guest_status(24) == 1);
      iv_remote_invalidate(1);
      draw_abi(IV_WIRE_V2, lcaps);
      {
        NSData *ans = render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
        // Second frame if capture/perspective needed another pass:
        if (q_head == q_tail) { assert(iv_remote_tick(now()) == IV_OK); }
        if (pop_packet()) {
          decode_current(IV_WIRE_V2, lcaps);
          ans = render_v2();
          iv_remote_retire(&lease, IV_RELEASED);
        }
        const uint8_t *p2 = (const uint8_t *)ans.bytes + 37;  // box2 (356, 112): cyan (B>200, G>200, R<40)
        const uint8_t *p3 = (const uint8_t *)ans.bytes + 41;  // box3 (356, 192): red (R>200, G<40, B<40)
        printf("v2layer p3d=(%u,%u,%u,%u) snap_lr_img=(%u,%u,%u,%u)\n",
               p2[0], p2[1], p2[2], p2[3], p3[0], p3[1], p3[2], p3[3]);
        assert(p2[0] > 200 && p2[1] > 200 && p2[2] < 40);
        assert(p3[2] > 200 && p3[1] < 40 && p3[0] < 40);
      }

      // (12c) Covered failure: bad LAYER_RENDER followed by good LAYER_RENDER on same layer ->
      //       NO gpu_surface_epoch bump, NOT blocked, green pixels at box3!
      {
        int ep_before = guest_status(113);
        guest_change(54);
        assert(guest_status(23) == 1);
        draw_abi(IV_WIRE_V2, lcaps);
        NSData *ans = render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
        assert(guest_status(113) == ep_before);  // covered -> NO reset!
        guest_change(50);
        assert(guest_status(23) == 1);  // NOT blocked!
        draw_abi(IV_WIRE_V2, lcaps);
        render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
        const uint8_t *p3 = (const uint8_t *)ans.bytes + 41;  // green (G>200, R<40, B<40)
        assert(p3[1] > 200 && p3[2] < 40 && p3[0] < 40);
      }

      // (12d) N3: image freed immediately after LAYER_RENDER enqueue -> ivr_present MUST NOT stall;
      //       device skips op, reports LAYER_CONTENT -> triggers 1 reset + blocks ONLY layer 4000201;
      //       unrelated layer 4000200 (guest_change 50) is NOT blocked!
      {
        int ep_before = guest_status(113);
        guest_change(53);
        iv_remote_invalidate(1);
        draw_abi(IV_WIRE_V2, lcaps);  // must succeed (no IV_INVALID stall!)
        render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
        assert(guest_status(113) == ep_before);  // hard failure defers reset until unblock (no wasted redraw while blocked)
        guest_change(50);
        assert(guest_status(23) == 1);  // unrelated layer 4000200 is NOT blocked!
        guest_change(58);
        draw_abi(IV_WIRE_V2, lcaps);
        render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
      }

      // (12e) Two-process reset-storm test: simulate UI reset recovery that calls
      //       layer_destroy on GPU reset and re-requests the persistently failing layer
      //       every frame. Under global reset throttle, at most 2 resets may occur across 12 frames.
      {
        reset_consumer_next();
        assert(iv_remote_restart(11) == IV_OK);
        draw_abi(IV_WIRE_V2, lcaps);
        render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
        int ep0 = guest_status(113);
        guest_change(61);
        for (int step = 0; step < 12; ++step) {
          guest_change(60);
          iv_remote_invalidate(1);
          draw_abi(IV_WIRE_V2, lcaps);
          render_v2();
          iv_remote_retire(&lease, IV_RELEASED);
        }
        int resets = guest_status(113) - ep0;
        printf("v2layer storm test: resets=%d over 12 frames\n", resets);
        assert(resets <= 2);
        // Reset epoch cleanly before (12f) measurement:
        reset_consumer_next();
        assert(iv_remote_restart(12) == IV_OK);
        draw_abi(IV_WIRE_V2, lcaps);
        render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
      }

      // (12f) Brief #7 measurement: 1000-instance LAYER_RENDER packet bytes & retransmit count
      //       before ack across 2 frames (frame 1 report delayed until after frame 2).
      {
        guest_change(57);
        assert(guest_status(23) == 1);
        draw_abi(IV_WIRE_V2, lcaps);
        size_t pkt1_bytes = packet.length;
        int carried_count = frame.op_count > 0 ? 1 : 0;
        render_v2_ex(NO);  // delay report by 1 frame
        iv_remote_retire(&lease, IV_RELEASED);
        iv_remote_invalidate(1);
        draw_abi(IV_WIRE_V2, lcaps);
        size_t pkt2_bytes = packet.length;
        if (frame.op_count > 0) ++carried_count;
        render_v2();  // delivers ack
        iv_remote_retire(&lease, IV_RELEASED);
        printf("v2layer 1000-inst measurement: pkt1=%zu B pkt2=%zu B carried_before_ack=%d\n",
               pkt1_bytes, pkt2_bytes, carried_count);
        assert(pkt1_bytes > 256000 && carried_count == 2);
      }

      guest_change(58);
      draw_abi(IV_WIRE_V2, lcaps);
      render_v2();
      iv_remote_retire(&lease, IV_RELEASED);
      assert(last_dev_layers == 0);
      v2_use_layer = NO;
      reset_consumer_next();
      iv_remote_detach(1);
      graphics();
      puts("v2layer two-process layer_render (p3d, snapshot, N3, covered, backoff, 1000-inst) ok");
    }

    // 13) Wire v2 with IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH: two-process TextureWarp
    //     (identity, warped, blurred, raw image rejected, 256x256 >2MiB rejected, target rejection,
    //      chaos drop/delay final pixel match, 16x16 & 32x32 bandwidth measurement).
    {
      uint32_t mcaps = IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH;
      iv_remote_sink bad_msink = {sizeof(bad_msink), IV_WIRE_V2, NULL, wake, enqueue, hit, IV_CAP_MESH};
      assert(iv_remote_configure(&bad_msink, 13) == IV_UNSUPPORTED);

      iv_remote_sink sink_mesh = {sizeof(sink_mesh), IV_WIRE_V2, NULL, wake, enqueue, hit, mcaps};
      assert(iv_remote_configure(&sink_mesh, 13) == IV_OK);
      assert_query_tier(1, 1, 1, 1, 1, 1);
      assert(guest_status(25) == 1 && guest_status(26) == 1);
      assert(iv_remote_attach((__bridge void *)parent, "v2mesh", 0) == 1);
      assert(iv_remote_resize(1, 192, 128, 2) == IV_OK);
      v2_use_mesh = YES;

      // Initial warm-up frame
      draw_abi(IV_WIRE_V2, mcaps);
      render_v2();
      iv_remote_retire(&lease, IV_RELEASED);

      // (13a) TextureWarp: identity (70), non-identity warp (71), non-identity + blur (72).
      NSData *sha_id = nil, *sha_warp = nil, *sha_blur = nil;
      int modes[3] = {70, 71, 72};
      for (int m = 0; m < 3; ++m) {
        guest_change(modes[m]);
        assert(guest_status(27) == 1);
        iv_remote_invalidate(1);
        draw_abi(IV_WIRE_V2, mcaps);
        NSData *ans = render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
        // Drain any remaining queued ops if truncated.
        while (q_head < q_tail) {
          if (pop_packet()) {
            decode_current(IV_WIRE_V2, mcaps);
            ans = render_v2();
            iv_remote_retire(&lease, IV_RELEASED);
          }
        }
        NSData *h = [ans subdataWithRange:NSMakeRange(0, 32)];
        if (m == 0) sha_id = h;
        else if (m == 1) sha_warp = h;
        else sha_blur = h;
      }
      assert(![sha_id isEqualToData:sha_warp]);
      assert(![sha_warp isEqualToData:sha_blur]);
      assert(![sha_id isEqualToData:sha_blur]);

      // (13b) TextureSource::raw(image_id) rejected & 256x256 grid (> 2 MiB) rejected.
      guest_change(73);
      assert(guest_status(29) == 1);
      guest_change(76);
      assert(guest_status(30) == 1);

      // (13c) Chaos test: drop packets & delay reports across alternating warps, then settle on identity ->
      //       final frame SHA-256 MUST equal clean sha_id!
      {
        for (int step = 0; step < 6; ++step) {
          guest_change((step & 1) ? 71 : 70);
          assert(guest_status(27) == 1);
          iv_remote_invalidate(1);
          draw_abi(IV_WIRE_V2, mcaps);
          if (step == 1 || step == 3) {
            // Simulate dropped packet (cancel lease without sending to consumer).
            iv_remote_retire(&lease, IV_CANCELED);
          } else {
            // Delay report on even steps, deliver on odd.
            render_v2_ex((step & 1) != 0);
            iv_remote_retire(&lease, IV_RELEASED);
          }
        }
        // Final clean identity frame with ack delivery:
        guest_change(70);
        assert(guest_status(27) == 1);
        iv_remote_invalidate(1);
        draw_abi(IV_WIRE_V2, mcaps);
        NSData *ans = render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
        // One more frame if needed to flush any trailing acked state:
        iv_remote_invalidate(1);
        draw_abi(IV_WIRE_V2, mcaps);
        ans = render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
        assert([[ans subdataWithRange:NSMakeRange(0, 32)] isEqualToData:sha_id]);
      }

      // (13d) Bandwidth measurement: 16x16 & 32x32 per-frame set (R=1 immediate ack & R=2 1-frame delayed ack).
      {
        size_t op16_r1 = 0, op16_r2 = 0, op32_r1 = 0, op32_r2 = 0;
        // 16x16 R=1
        guest_change(74);
        assert(guest_status(27) == 1);
        iv_remote_invalidate(1);
        draw_abi(IV_WIRE_V2, mcaps);
        op16_r1 = frame.ops_bytes;
        render_v2_ex(NO);  // delay ack for R=2
        iv_remote_retire(&lease, IV_RELEASED);
        // 16x16 R=2 (carries frame 1 + frame 2)
        guest_change(74);
        assert(guest_status(27) == 1);
        iv_remote_invalidate(1);
        draw_abi(IV_WIRE_V2, mcaps);
        op16_r2 = frame.ops_bytes;
        render_v2();
        iv_remote_retire(&lease, IV_RELEASED);

        // 32x32 R=1
        guest_change(75);
        assert(guest_status(27) == 1);
        iv_remote_invalidate(1);
        draw_abi(IV_WIRE_V2, mcaps);
        op32_r1 = frame.ops_bytes;
        render_v2_ex(NO);  // delay ack for R=2
        iv_remote_retire(&lease, IV_RELEASED);
        // 32x32 R=2 (carries frame 1 + frame 2)
        guest_change(75);
        assert(guest_status(27) == 1);
        iv_remote_invalidate(1);
        draw_abi(IV_WIRE_V2, mcaps);
        op32_r2 = frame.ops_bytes;
        render_v2();
        iv_remote_retire(&lease, IV_RELEASED);

        printf("v2mesh bandwidth: 16x16 R1=%zu B R2=%zu B | 32x32 R1=%zu B R2=%zu B\n",
               op16_r1, op16_r2, op32_r1, op32_r2);
        assert(op16_r1 > 10000 && op16_r2 >= 2 * op16_r1);
        assert(op32_r1 > 40000 && op32_r2 >= 2 * op32_r1);
      }

      // (13e) Unified recovery in two-process:
      //       (i) Real device soft IV_OP_FAIL_LAYER_INPUT_MISSING (guest_change 78 reads missing layer 4000998):
      //           triggers throttled reset WITHOUT blocking TextureWarp, redraw recovers exact sha_id!
      //       (ii) Real dropped failure report: consumer emits soft record, producer drops that report
      //            (render_v2_ex(NO)), next clean report carries higher fail_total -> triggers reset!
      //       (iii) Hard IV_OP_FAIL_LAYER_BUDGET blocks that target (TextureWarp::set returns false).
      {
        uint32_t lid = (uint32_t)guest_status(28);
        assert(lid > 0);
        // (i) Real device IV_OP_FAIL_LAYER_INPUT_MISSING:
        int ep_before = guest_status(113);
        guest_change(78);
        assert(guest_status(27) == 1);
        iv_remote_invalidate(1);
        draw_abi(IV_WIRE_V2, mcaps);
        render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
        assert(last_rep_fails == 1);
        assert(guest_status(113) == ep_before + 1);  // soft record triggered reset!
        // Target NOT blocked: OUTSIDE_GPU_RESET drives guest auto-recovery without manual guest_change(70)!
        iv_remote_invalidate(1);
        draw_abi(IV_WIRE_V2, mcaps);
        NSData *ans = render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
        assert([[ans subdataWithRange:NSMakeRange(0, 32)] isEqualToData:sha_id]);

        // (ii) Real dropped failure report (fail_total reconciliation):
        //      Restart epoch cleanly so global reset throttle is out of cooldown,
        //      and rebuild source shader target + warp on the fresh device.
        reset_consumer_next();
        assert(iv_remote_restart(14) == IV_OK);
        draw_abi(IV_WIRE_V2, mcaps);
        render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
        guest_change(77);
        guest_change(70);
        assert(guest_status(27) == 1);
        lid = (uint32_t)guest_status(28);
        iv_remote_invalidate(1);
        draw_abi(IV_WIRE_V2, mcaps);
        render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
        int ep_drop = guest_status(113);
        guest_change(78);  // device will emit 1 soft record (fail_total increments)
        iv_remote_invalidate(1);
        draw_abi(IV_WIRE_V2, mcaps);
        render_v2_ex(NO);  // DROP the report containing the soft record!
        iv_remote_retire(&lease, IV_RELEASED);
        assert(guest_status(113) == ep_drop);
        // Next frame has 0 failure records, but fail_total jumped -> guest detects lost record & resets!
        iv_remote_invalidate(1);
        draw_abi(IV_WIRE_V2, mcaps);
        render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
        assert(last_rep_fails == 0);
        assert(guest_status(113) == ep_drop + 1);
        // Next frame is driven purely by that reset -> recovers exact sha_id without manual guest_change(70)!
        iv_remote_invalidate(1);
        draw_abi(IV_WIRE_V2, mcaps);
        ans = render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
        assert([[ans subdataWithRange:NSMakeRange(0, 32)] isEqualToData:sha_id]);

        // (iii) Synthetic hard IV_OP_FAIL_LAYER_BUDGET (seq_lo=0) on tw's target:
        //       first draw a non-identity warp so recovery back to sha_id is observable,
        //       then inject the hard failure (defers reset and blocks target), wait out
        //       the real-clock 2s+grace delayed reset timer, and verify auto-recovery to sha_id.
        guest_change(71);
        assert(guest_status(27) == 1);
        iv_remote_invalidate(1);
        draw_abi(IV_WIRE_V2, mcaps);
        ans = render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
        assert(![[ans subdataWithRange:NSMakeRange(0, 32)] isEqualToData:sha_id]);
        int ep_hard = guest_status(113);
        uint64_t cur_ft = 0;
        memcpy(&cur_ft, last_rep_buf + 48, 8);
        uint8_t rep_hard[IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES] = {0};
        uint32_t ver = IV_REPORT_V3, cnt = 1;
        uint64_t rep_ep = 14, rep_ops = last_dev_ops_applied, rep_ft = cur_ft + 1;
        uint32_t reason = IV_OP_FAIL_LAYER_BUDGET, seq_lo = 0, aux = 0;
        memcpy(rep_hard + 0, &ver, 4);
        memcpy(rep_hard + 4, &cnt, 4);
        memcpy(rep_hard + 16, &rep_ep, 8);
        memcpy(rep_hard + 24, last_rep_buf + 24, 8);
        memcpy(rep_hard + 32, &rep_ops, 8);
        memcpy(rep_hard + 48, &rep_ft, 8);
        memcpy(rep_hard + 56, &reason, 4);
        memcpy(rep_hard + 60, &seq_lo, 4);
        memcpy(rep_hard + 64, &lid, 4);
        memcpy(rep_hard + 68, &aux, 4);
        iv_remote_ops_report(rep_hard, sizeof(rep_hard));
        assert(guest_status(113) == ep_hard);  // hard failure defers reset until unblock!
        guest_change(70);  // different grid forces TextureWarp::set to call mesh hook -> blocked!
        assert(guest_status(27) == 0);  // blocked!
        // Wait for real-clock delayed reset timer (~2.05s) to unblock and emit OUTSIDE_GPU_RESET:
        double t_unblock = now();
        while (guest_status(113) == ep_hard && now() - t_unblock < 6000.0) {
          pump_runloop(0.02);
        }
        if (guest_status(113) != ep_hard + 1) {
          fprintf(stderr, "v2mesh delayed reset timed out after %.1f ms: ep=%d expected=%d\n",
                  now() - t_unblock, guest_status(113), ep_hard + 1);
          assert(guest_status(113) == ep_hard + 1);
        }
        // Next frame is driven purely by that delayed reset -> tw_auto_recover redraws exact sha_id!
        iv_remote_invalidate(1);
        draw_abi(IV_WIRE_V2, mcaps);
        ans = render_v2();
        iv_remote_retire(&lease, IV_RELEASED);
        assert(guest_status(27) == 1);
        assert([[ans subdataWithRange:NSMakeRange(0, 32)] isEqualToData:sha_id]);
      }

      // Cleanup
      guest_change(77);
      iv_remote_invalidate(1);
      draw_abi(IV_WIRE_V2, mcaps);
      render_v2();
      iv_remote_retire(&lease, IV_RELEASED);
      assert(last_dev_layers == 0);
      v2_use_mesh = NO;
      reset_consumer_next();
      iv_remote_detach(1);
      graphics();
      puts("v2mesh two-process TextureWarp (identity/warp/blur, raw/256 reject, chaos, bw, target-reject) ok");
    }

    // 14) v2gpu3d two-process ui::Gpu3d* end-to-end:
    {
      assert(guest_status(31) == 0);
      uint32_t gcaps = IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_GPU3D;
      uint32_t init_rt_caps = 1U | 2U | 4U | 8U | 64U;  // SUPPORTED | MSAA_4X | FLOAT_TARGETS | FLOAT_MSAA | BGRA8_TARGETS
      iv_remote_sink gcfg = {sizeof(gcfg), IV_WIRE_V2, NULL, wake, enqueue, hit, gcaps, init_rt_caps};
      assert(iv_remote_configure(&gcfg, 15) == IV_OK);
      assert_query_tier(1, 1, 1, 0, 0, 1);
      assert(guest_status(31) == 1 && (uint32_t)guest_status(33) == init_rt_caps);
      assert(iv_remote_attach((__bridge void *)parent, "v2gpu3d", 0) == 1);
      assert(iv_remote_resize(1, 192, 128, 2) == IV_OK);
      v2_use_gpu3d = 1;

      NSView *more[2];
      for (int i = 0; i < 2; ++i) {
        more[i] = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 192, 128)];
        assert(iv_remote_attach((__bridge void *)more[i], "v2gpu3d-more", 0) == 2 + i);
        assert(iv_remote_resize(2 + i, 192, 128, 2) == IV_OK);
      }
      (void)lose_packets(gcaps);

      // Red 3D quad into box3 -> center pixel (356, 192) is RED (BGRA: B=0, G=0, R=255, A=255).
      guest_change(80);
      assert(guest_status(32) == 1);
      assert(guest_status(45) == 1);  // pending until the device reports the pipeline

      // Nothing that is sent arrives, and one surface after another pauses before the frame it was asked for: the ops go
      // out from whichever is left. With all three paused nothing runs, and the first one resumed sends them.
      iv_remote_set_paused(2, 1);
      iv_remote_set_paused(3, 1);
      iv_remote_invalidate(1);
      assert(lose_packets(gcaps) == 1U << 1);
      iv_remote_set_paused(2, 0);
      iv_remote_set_paused(3, 0);
      (void)lose_packets(gcaps);
      iv_remote_set_paused(1, 1);
      await_owed_timer();
      iv_remote_set_paused(2, 1);
      assert(lose_packets(gcaps) == 1U << 3);
      iv_remote_set_paused(3, 1);
      while (iv_remote_owed_timer_inflight_for_test() > 0) pump_runloop(0.01);
      assert(lose_packets(gcaps) == 0U);
      iv_remote_set_paused(2, 0);
      assert(lose_packets(gcaps) == 1U << 2 && iv_remote_owed_timer_inflight_for_test() > 0);
      assert(guest_status(45) == 1);
      iv_remote_set_paused(2, 1);
      iv_remote_set_paused(1, 0);
      assert(iv_remote_resize(1, 192, 128, 2) == IV_OK);  // (its frames were lost as well: from the start again)
      puts("v2gpu3d: ops sent again by the surface left, and by the first one resumed");

      iv_remote_invalidate(1);
      draw_abi(IV_WIRE_V2, gcaps);
      assert(guest_status(45) == 1);
      // The report is lost and nothing else happens: the guest sends the ops again by itself, for another report.
      assert(frame.op_count > 0);
      uint32_t lost_ops = frame.op_count;
      assert(render_v2_ex(NO));
      assert(last_rep_len > 0);
      iv_remote_retire(&lease, IV_RELEASED);
      double lost_at = now();
      while (now() - lost_at < 5000.0) {
        pump_runloop(0.01);
        if (q_head == q_tail) assert(iv_remote_tick(now()) == IV_OK);
        if (!pop_packet()) continue;
        decode_current(IV_WIRE_V2, gcaps);
        if (frame.op_count == lost_ops) break;
        packet = nil;
        iv_remote_retire(&lease, IV_RELEASED);
      }
      printf("v2gpu3d: ops sent again %.1f ms after their report was lost\n", now() - lost_at);
      assert(packet && frame.op_count == lost_ops && guest_status(45) == 1);
      // The report comes with every surface paused. The one resumed after it has not sent these ops last, and nothing is
      // left to send: its frame still tells the app.
      iv_remote_set_paused(1, 1);
      NSData *ans = render_v2();
      iv_remote_retire(&lease, IV_RELEASED);
      const uint8_t *p3 = (const uint8_t *)ans.bytes + 41;
      assert(p3[2] > 200 && p3[0] == 0 && p3[3] == 255);
      while (iv_remote_owed_timer_inflight_for_test() > 0) pump_runloop(0.01);
      assert(lose_packets(gcaps) == 0U && guest_status(45) == 1);
      iv_remote_set_paused(3, 0);
      (void)lose_packets(gcaps);
      assert(guest_status(45) == 2);
      puts("v2gpu3d: the app hears of the report from another surface than the one that sent the ops");
      iv_remote_detach(2);
      iv_remote_detach(3);
      iv_remote_set_paused(1, 0);

      // Uniform update to BLUE -> center pixel becomes BLUE (BGRA: B=255, G=0, R=0, A=255).
      guest_change(81);
      assert(guest_status(32) == 1);
      iv_remote_invalidate(1);
      draw_abi(IV_WIRE_V2, gcaps);
      ans = render_v2();
      iv_remote_retire(&lease, IV_RELEASED);
      p3 = (const uint8_t *)ans.bytes + 41;
      assert(p3[0] > 200 && p3[2] == 0 && p3[3] == 255);

      // Instanced no-depth/no-MSAA workload (1000x32B upload, then steady-state 16B uniform update).
      guest_change(82);
      assert(guest_status(32) == 1);
      iv_remote_invalidate(1);
      draw_abi(IV_WIRE_V2, gcaps);
      size_t upload_pkt_bytes = packet.length;
      ans = render_v2();
      iv_remote_retire(&lease, IV_RELEASED);
      p3 = (const uint8_t *)ans.bytes + 41;
      assert(p3[1] > 200 && p3[0] == 0 && p3[2] == 0);
      guest_change(82);
      assert(guest_status(32) == 1);
      iv_remote_invalidate(1);
      draw_abi(IV_WIRE_V2, gcaps);
      size_t steady_pkt_bytes = packet.length;
      render_v2();
      iv_remote_retire(&lease, IV_RELEASED);
      printf("v2gpu3d instanced-1000 (no-depth/no-MSAA): upload_pkt=%zu B steady_pkt=%zu B\n",
             upload_pkt_bytes, steady_pkt_bytes);
      assert(steady_pkt_bytes < 8192 && steady_pkt_bytes < upload_pkt_bytes / 4);

      // Restart consumer with gpu3d_api == NULL (runtime caps drop to 0) -> guest updates gpu3d_caps() to 0 & emits OUTSIDE_GPU_RESET!
      int ep_before_drop = guest_status(113);
      reset_consumer_next();
      v2_use_gpu3d = 2;
      iv_remote_invalidate(1);
      draw_abi(IV_WIRE_V2, gcaps);
      ans = render_v2();
      if (!ans) {
        iv_remote_retire(&lease, IV_CANCELED);
        draw_abi(IV_WIRE_V2, gcaps);
        ans = render_v2();
      }
      assert(ans != nil);
      iv_remote_retire(&lease, IV_RELEASED);
      assert(guest_status(33) == 0 && guest_status(31) == 0);
      assert(guest_status(113) > ep_before_drop);
      assert(guest_status(45) == 4);  // the device is gone, and the handle with it: no compile error

      guest_change(83);
      iv_remote_invalidate(1);
      draw_abi(IV_WIRE_V2, gcaps);
      render_v2();
      iv_remote_retire(&lease, IV_RELEASED);
      assert(last_dev_layers == 0);
      v2_use_gpu3d = 0;
      reset_consumer_next();
      iv_remote_detach(1);
      graphics();
      puts("v2gpu3d two-process (ui::Gpu3d red/blue-update/instanced/caps-drop-restart) ok");
    }

    // 15) Static effect_layer falls back to flat immediately when a queued output layer write fails:
    {
      uint32_t lcaps = IV_CAP_SHADER | IV_CAP_LAYER;
      iv_remote_sink lcfg = {sizeof(lcfg), IV_WIRE_V2, NULL, wake, enqueue, hit, lcaps};
      assert(iv_remote_configure(&lcfg, 16) == IV_OK);
      assert(iv_remote_attach((__bridge void *)parent, "v2ellost", 0) == 1);
      assert(iv_remote_resize(1, 192, 128, 2) == IV_OK);
      v2_use_layer = YES;

      // Enable static effect_layer (top red + bottom blue through channel-swap shader -> top green + bottom blue).
      guest_change(84);
      iv_remote_invalidate(1);
      draw_abi(IV_WIRE_V2, lcaps);
      NSData *ans = render_v2();
      iv_remote_retire(&lease, IV_RELEASED);
      const uint8_t *p_top = (const uint8_t *)ans.bytes + 33;  // (356, 36)
      const uint8_t *p_bot = (const uint8_t *)ans.bytes + 41;  // (356, 192)
      printf("effect_layer before-fail: top_bgra=(%u,%u,%u,%u) bot_bgra=(%u,%u,%u,%u) is_active=%d out_lid=%d\n",
             p_top[0], p_top[1], p_top[2], p_top[3],
             p_bot[0], p_bot[1], p_bot[2], p_bot[3],
             guest_status(38), guest_status(39));
      assert(p_top[1] > 200 && p_top[2] == 0 && p_top[0] == 0 && p_top[3] == 255);  // green (swapped)
      assert(p_bot[0] > 200 && p_bot[1] == 0 && p_bot[2] == 0 && p_bot[3] == 255);  // blue
      int active_before = guest_status(38);
      uint32_t out_lid = (uint32_t)guest_status(39);
      assert(active_before == 1 && out_lid > 0);

      // Inject synthetic hard IV_OP_FAIL_LAYER_BUDGET (seq_lo=0) on the output layer.
      uint64_t cur_ft = 0;
      memcpy(&cur_ft, last_rep_buf + 48, 8);
      uint8_t rep_hard[IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES] = {0};
      uint32_t ver = IV_REPORT_V3, cnt = 1;
      uint64_t rep_ep = 16, rep_ops = last_dev_ops_applied, rep_ft = cur_ft + 1;
      uint32_t reason = IV_OP_FAIL_LAYER_BUDGET, seq_lo = 0, aux = 0;
      memcpy(rep_hard + 0, &ver, 4);
      memcpy(rep_hard + 4, &cnt, 4);
      memcpy(rep_hard + 16, &rep_ep, 8);
      memcpy(rep_hard + 24, last_rep_buf + 24, 8);
      memcpy(rep_hard + 32, &rep_ops, 8);
      memcpy(rep_hard + 48, &rep_ft, 8);
      memcpy(rep_hard + 56, &reason, 4);
      memcpy(rep_hard + 60, &seq_lo, 4);
      memcpy(rep_hard + 64, &out_lid, 4);
      memcpy(rep_hard + 68, &aux, 4);
      iv_remote_ops_report(rep_hard, sizeof(rep_hard));

      // Draw next frame without mutating any subtree signal: must fall back to flat (top red, bottom blue, is_active=0).
      draw_abi(IV_WIRE_V2, lcaps);
      ans = render_v2();
      iv_remote_retire(&lease, IV_RELEASED);
      p_top = (const uint8_t *)ans.bytes + 33;
      p_bot = (const uint8_t *)ans.bytes + 41;
      int active_after = guest_status(38);
      printf("effect_layer after-fail: top_bgra=(%u,%u,%u,%u) bot_bgra=(%u,%u,%u,%u) is_active=%d out_lid=%d\n",
             p_top[0], p_top[1], p_top[2], p_top[3],
             p_bot[0], p_bot[1], p_bot[2], p_bot[3],
             active_after, guest_status(39));
      assert(active_after == 0);
      assert(p_top[2] > 200 && p_top[1] == 0 && p_top[0] == 0 && p_top[3] == 255);  // red (flat fallback)
      assert(p_bot[0] > 200 && p_bot[1] == 0 && p_bot[2] == 0 && p_bot[3] == 255);  // blue

      // Cleanup
      guest_change(85);
      iv_remote_invalidate(1);
      draw_abi(IV_WIRE_V2, lcaps);
      render_v2();
      iv_remote_retire(&lease, IV_RELEASED);
      v2_use_layer = NO;
      reset_consumer_next();
      iv_remote_detach(1);
      graphics();
      puts("v2 effect_layer outside_layer_lost immediate flat fallback ok");
    }

    // 16) Embedder texture import (IV_CAP_IMPORT) two-process end-to-end:
    {
      uint32_t icaps = IV_CAP_SHADER | IV_CAP_IMPORT;
      iv_remote_sink icfg = {sizeof(icfg), IV_WIRE_V2, NULL, wake, enqueue, hit, icaps};
      assert(iv_remote_configure(&icfg, 17) == IV_OK);
      assert(iv_remote_attach((__bridge void *)parent, "v2import", 0) == 1);
      assert(iv_remote_resize(1, 192, 128, 2) == IV_OK);
      v2_use_import = YES;
      assert(guest_status(40) == 1);

      guest_change(86);
      iv_remote_invalidate(1);
      draw_abi(IV_WIRE_V2, icaps);
      render_v2();
      iv_remote_retire(&lease, IV_RELEASED);
      assert(guest_status(41) == 1 && guest_status(42) == 1);
      assert(guest_status(43) == 32 && guest_status(44) == 32);

      // Next frame displays the imported layer in box3 (356, 192) -> BGRA (0x33, 0xcc, 0x99, 0xff).
      iv_remote_invalidate(1);
      draw_abi(IV_WIRE_V2, icaps);
      NSData *ans = render_v2();
      iv_remote_retire(&lease, IV_RELEASED);
      const uint8_t *p_imp = (const uint8_t *)ans.bytes + 41;
      printf("v2import box3(356,192) bgra=(%u,%u,%u,%u)\n", p_imp[0], p_imp[1], p_imp[2], p_imp[3]);
      assert(abs((int)p_imp[0] - 0x33) <= 1 && abs((int)p_imp[1] - 0xcc) <= 1 &&
             abs((int)p_imp[2] - 0x99) <= 1 && p_imp[3] == 0xff);

      guest_change(87);
      iv_remote_invalidate(1);
      draw_abi(IV_WIRE_V2, icaps);
      render_v2();
      iv_remote_retire(&lease, IV_RELEASED);
      assert(last_dev_layers == 0);
      v2_use_import = NO;
      stop();
      iv_remote_detach(1);
      graphics();
      puts("v2import two-process end-to-end ok");
    }

    // Attach a live surface inside a real NSWindow so at_window=1 resolves to a valid NSWindow.
    NSWindow *warpWin = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 200, 200)
                                                    styleMask:NSWindowStyleMaskBorderless
                                                      backing:NSBackingStoreBuffered
                                                        defer:NO];
    warpWin.releasedWhenClosed = NO;
    NSView *warpParent = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 200, 200)];
    warpWin.contentView = warpParent;
    int warpWid = iv_remote_attach((__bridge void *)warpParent, "warp", 0);
    assert(warpWid == 1);
    assert(guest_status(12) == 1);
    guest_change(6);
    assert(guest_status(13) == 1);
    int warp_panels = 0;
    for (NSWindow *win in [NSApp windows]) {
      if ([NSStringFromClass([win class]) isEqualToString:@"MBRemoteBackdropWarpPanel"]) {
        assert(win.ignoresMouseEvents == YES);
        assert(!win.canBecomeKeyWindow && !win.canBecomeMainWindow);
        warp_panels++;
      }
    }
    assert(warp_panels == 1);
    guest_change(7);
    warp_panels = 0;
    for (NSWindow *win in [NSApp windows]) {
      if ([NSStringFromClass([win class]) isEqualToString:@"MBRemoteBackdropWarpPanel"] && win.isVisible) {
        warp_panels++;
      }
    }
    assert(warp_panels == 0);
    iv_remote_detach(warpWid);
    warpWin.contentView = nil;
    [warpWin close];
    puts("remote backdrop warp panel ok");
    printf("producer summary: spawns=%d launch=%.1fms first_frames=%d first=%.1fms resets=%d reset=%.1fms post_reset_frames=%d post_reset=%.1fms warm_frames=%d warm=%.1fms total=%.1fms\n",
           spawn_count, launch_ms, first_frame_count, first_frame_ms,
           reset_count, reset_ms, post_reset_frame_count, post_reset_frame_ms,
           warm_frame_count, warm_frame_ms, now() - producer_t0);
  }
}
