#import <AppKit/AppKit.h>
#import <objc/runtime.h>
#include <assert.h>
#include <mach/mach.h>
#include "../native/iv_remote.h"

extern void guest_start(const void *, int);
extern void guest_change(int);
extern int guest_status(int);

extern void guest_ax(NSView *);
static NSView *testTree;
static NSData *packet;
static iv_gpu_lease lease;
static NSTask *task;
static NSPipe *requests, *answers;
static const char *consumer;
static int wakes, reject;
static iv_base base;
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

static int enqueue(void *ctx, const iv_gpu_lease *l, const uint8_t *bytes, size_t size) {
  guest_ax(testTree);
  if (reject) return 0;
  assert(!packet);
  graphics();
  lease = *l;
  packet = [NSData dataWithBytes:bytes length:size];
  return 1;
}
static void wake(void *ctx) { ++wakes; }
static int hit(void *ctx, int wid, double x, double y) { return x < 170; }
static double now(void) { return NSProcessInfo.processInfo.systemUptime * 1000; }

static void stop(void) {
  [requests.fileHandleForWriting closeFile];
  [task waitUntilExit];
  assert(task.terminationStatus == 0);
  task = nil;
}

static void draw(void) {
  iv_result rc = iv_remote_tick(now());
  if (rc || !packet) printf("tick rc=%d packet=%lu wakes=%d\n", rc, packet.length, wakes);
  assert(rc == IV_OK && packet);
  if (base.epoch != lease.epoch || base.generation != lease.generation)
    base = (iv_base){lease.epoch, lease.generation, 0, lease.surface, 0, 0};
  frame.struct_size = sizeof(frame);
  assert(iv_wire_decode(packet.bytes, packet.length, &base, &frame, records, sizeof(records) / sizeof(float)) == IV_OK);
  base.serial = frame.serial;
  base.atlas_generation = frame.atlas_generation;
  printf("epoch=%llu serial=%llu generation=%llu atlas=%u flags=%u updates=%u damage=%u instances=%u groups=%d\n",
    frame.epoch, frame.serial, frame.generation, frame.atlas_generation, frame.flags, frame.update_count,
    frame.damage_count, frame.instance_count, guest_status(4));
  for (unsigned j = 0; j < frame.instance_count; ++j) assert(records[j * IV_INSTANCE_FLOATS + 5] != 13);
}

static NSData *render(int red) {
  if (!task) {
    task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:@(consumer)];
    task.arguments = @[@(lease.epoch).stringValue, @(lease.generation).stringValue];
    task.standardInput = requests = [NSPipe pipe];
    task.standardOutput = answers = [NSPipe pipe];
    assert([task launchAndReturnError:NULL]);
    printf("consumer pid=%d\n", task.processIdentifier);
  }
  uint32_t n = (uint32_t)packet.length;
  [requests.fileHandleForWriting writeData:[NSData dataWithBytes:&n length:sizeof(n)]];
  [requests.fileHandleForWriting writeData:packet];
  packet = nil;
  NSData *reply = [answers.fileHandleForReading readDataOfLength:33];
  assert(reply.length == 33);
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

static void input(NSView<NSTextInputClient> *v) {
  assert(!v.window && !v.wantsLayer && v.trackingAreas.count == 1);
  assert([v hitTest:NSMakePoint(24, 104)] == v && ![v hitTest:NSMakePoint(180, 104)]);
  iv_remote_flags(1, MB_EMBED_CLICK_THROUGH);
  assert(![v hitTest:NSMakePoint(24, 104)]);
  iv_remote_flags(1, MB_EMBED_NON_ACTIVATING);
  assert(!v.acceptsFirstResponder);
  iv_remote_flags(1, 0);
  assert([v becomeFirstResponder] && guest_status(6) == 3);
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
  guest_change(2);
  iv_remote_request(1);
  draw();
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
  assert([[field accessibilityValue] isEqual:@"\"\\文 字"]);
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

int main(int argc, char **argv) {
  @autoreleasepool {
    assert(argc == 3);
    setbuf(stdout, NULL);
    consumer = argv[1];
    printf("producer pid=%d\n", NSProcessInfo.processInfo.processIdentifier);
    graphics();
    NSData *png = [NSData dataWithContentsOfFile:@(argv[2])];
    assert(png.length);
    iv_remote_sink sink = {sizeof(sink), IV_WIRE_V1, NULL, wake, enqueue, hit};
    assert(iv_remote_configure(&sink, 1) == IV_OK);
    guest_start(png.bytes, (int)png.length);
    NSView *parent = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 192, 128)];
    assert(iv_remote_attach((__bridge void *)parent, "test", 0) == 1 && wakes);
    NSView *v = (__bridge NSView *)iv_remote_view(1);
    assert(v.superview == parent);
    (void)v.accessibilityChildren;
    assert(iv_remote_resize(1, 192, 128, 2) == IV_OK);
    uint64_t ticket = iv_remote_request(1);
    draw();
    assert(frame.ticket == ticket && frame.flags == 3 && updated(IV_ATLAS_MASK, IV_R8));
    render(0);
    iv_remote_retire(&lease, IV_HIDDEN);
    assert(!iv_remote_take(1));
    for (int i = 0; i < 100; ++i) {
      [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.005]];
      iv_remote_request(1);
      draw();
      if (updated(1, IV_BGRA8_PREMUL)) break;
      render(0);
      iv_remote_retire(&lease, IV_HIDDEN);
    }
    assert(updated(1, IV_BGRA8_PREMUL));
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
    stop();
    assert(guest_status(4) > 0);
    region(v);
    input((NSView<NSTextInputClient> *)v);
    testTree = v;
    assert(iv_remote_resize_with_target(1, 192, 128, 2, NULL) == IV_OK);
    draw();
    assert(!frame.origin_x && !frame.origin_y && frame.width == 384 && frame.height == 256 && frame.flags == 3);
    packet = nil;
    iv_remote_retire(&lease, IV_RELEASED);
    iv_remote_detach(1);
    assert(!v.superview && !iv_remote_view(1));
    graphics();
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
  }
}
