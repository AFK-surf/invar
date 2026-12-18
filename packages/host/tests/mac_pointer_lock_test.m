// Exercise macOS pointer lock lifecycle (mac_pointer_lock.h) without a window server or live cursor.
#import <AppKit/AppKit.h>
#include <assert.h>
#include <stdint.h>

@interface TestLockWindow : NSObject
@property(nonatomic, getter=isKeyWindow) BOOL keyWindow;
@property(nonatomic, getter=isVisible) BOOL visible;
@property(nonatomic, getter=isMiniaturized) BOOL miniaturized;
@property(nonatomic) NSWindowOcclusionState occlusionState;
@end
@implementation TestLockWindow
@end

@interface TestLockSlot : NSObject
@property(nonatomic, strong) NSWindow *win;
@end
@implementation TestLockSlot
@end

@interface TestLockEvent : NSObject
@property(nonatomic) CGFloat deltaX, deltaY;
@end
@implementation TestLockEvent
@end

#define MBWinSlot TestLockSlot

static BOOL test_app_active = YES;
static BOOL test_displays_off = NO;
static int win_active = 0;
static TestLockSlot *test_slots[4];

static BOOL displays_off(void) { return test_displays_off; }
static TestLockSlot *win_slot_of(int wid) { return (wid >= 0 && wid < 4) ? test_slots[wid] : nil; }

static int assoc_false_calls = 0;
static int assoc_true_calls = 0;
static int hide_calls = 0;
static int unhide_calls = 0;
static BOOL cursor_associated = YES;
static BOOL cursor_hidden = NO;

#define MB_APP_IS_ACTIVE() (test_app_active)
#define MB_POINTER_LOCK_ASSOCIATE(assoc) do { \
  if (assoc) { assoc_true_calls++; cursor_associated = YES; } \
  else { assoc_false_calls++; cursor_associated = NO; } \
} while (0)
#define MB_POINTER_LOCK_HIDE() do { hide_calls++; cursor_hidden = YES; } while (0)
#define MB_POINTER_LOCK_UNHIDE() do { unhide_calls++; cursor_hidden = NO; } while (0)

#include "mac_pointer_lock.h"

static TestLockWindow *make_ready_window(void) {
  TestLockWindow *w = [TestLockWindow new];
  w.keyWindow = YES;
  w.visible = YES;
  w.miniaturized = NO;
  w.occlusionState = NSWindowOcclusionStateVisible;
  return w;
}

static void assert_unlocked_balanced(void) {
  assert(lock_on == 0);
  assert(lock_wid == -1);
  assert(lock_win == nil);
  assert(cursor_associated == YES);
  assert(cursor_hidden == NO);
  assert(assoc_false_calls == assoc_true_calls);
  assert(hide_calls == unhide_calls);
}

int main(void) {
  @autoreleasepool {
    TestLockWindow *w0 = make_ready_window();
    TestLockWindow *w1 = make_ready_window();
    w1.keyWindow = NO;
    test_slots[0] = [TestLockSlot new];
    test_slots[0].win = (NSWindow *)w0;
    test_slots[1] = [TestLockSlot new];
    test_slots[1].win = (NSWindow *)w1;

    // Entry preconditions: reject inactive app, displays off, hidden, miniaturized, occluded, or non-key.
    win_active = 0;
    test_app_active = NO;
    mb_host_pointer_lock(1);
    assert_unlocked_balanced();
    test_app_active = YES;

    test_displays_off = YES;
    mb_host_pointer_lock(1);
    assert_unlocked_balanced();
    test_displays_off = NO;

    w0.visible = NO;
    mb_host_pointer_lock(1);
    assert_unlocked_balanced();
    w0.visible = YES;

    w0.miniaturized = YES;
    mb_host_pointer_lock(1);
    assert_unlocked_balanced();
    w0.miniaturized = NO;

    w0.occlusionState = 0;
    mb_host_pointer_lock(1);
    assert_unlocked_balanced();
    w0.occlusionState = NSWindowOcclusionStateVisible;

    w0.keyWindow = NO;
    mb_host_pointer_lock(1);
    assert_unlocked_balanced();
    w0.keyWindow = YES;

    // Acquire lock on window 0: locked for window 0 alone, ignores other window deltas.
    mb_host_pointer_lock(1);
    assert(lock_on == 1 && lock_wid == 0 && lock_win == (NSWindow *)w0);
    assert(mb_host_pointer_locked() == 1);
    assert(cursor_associated == NO && cursor_hidden == YES);
    assert(assoc_false_calls == 1 && hide_calls == 1);

    win_active = 1;
    assert(mb_host_pointer_locked() == 0);
    TestLockEvent *ev = [TestLockEvent new];
    ev.deltaX = 7.0;
    ev.deltaY = -3.0;
    lock_moved(1, (NSEvent *)ev);
    // Non-owning window calling pointer_lock(0) must not unlock an active owning window,
    // and calling pointer_delta must not drain the owning window's deltas.
    lock_moved(0, (NSEvent *)ev);
    mb_host_pointer_lock(0);
    assert(lock_on == 1 && lock_wid == 0 && lock_win == (NSWindow *)w0);
    double delta[2] = {99.0, 99.0};
    mb_host_pointer_delta(delta);
    assert(delta[0] == 0.0 && delta[1] == 0.0);

    win_active = 0;
    mb_host_pointer_delta(delta);
    assert(delta[0] == 7.0 && delta[1] == -3.0);

    // Multi-window focus switch within the same active app releases lock on window 0.
    w0.keyWindow = NO;
    w1.keyWindow = YES;
    mac_pointer_lock_sync();
    assert_unlocked_balanced();

    // Acquire on window 1, then lose occlusion -> released on sync.
    win_active = 1;
    mb_host_pointer_lock(1);
    assert(mb_host_pointer_locked() == 1);
    w1.occlusionState = 0;
    mac_pointer_lock_sync();
    assert_unlocked_balanced();
    w1.occlusionState = NSWindowOcclusionStateVisible;

    // Window close / miniaturize releases lock; unrelated window close keeps lock.
    mb_host_pointer_lock(1);
    assert(mb_host_pointer_locked() == 1);
    mac_pointer_lock_release_window(0, (NSWindow *)w0);
    assert(mb_host_pointer_locked() == 1);
    mac_pointer_lock_release_window(1, (NSWindow *)w1);
    assert_unlocked_balanced();

    // Slot reuse with a new NSWindow* instance invalidates the old lock.
    mb_host_pointer_lock(1);
    assert(mb_host_pointer_locked() == 1);
    TestLockWindow *w1_replacement = make_ready_window();
    test_slots[1].win = (NSWindow *)w1_replacement;
    assert(mb_host_pointer_locked() == 0);
    mac_pointer_lock_sync();
    assert_unlocked_balanced();

    // Space change / sleep / resign active / terminate release path is idempotent.
    mb_host_pointer_lock(1);
    assert(mb_host_pointer_locked() == 1);
    mac_pointer_lock_release();
    mac_pointer_lock_release();
    assert_unlocked_balanced();

    // App resign active releases on sync.
    mb_host_pointer_lock(1);
    assert(mb_host_pointer_locked() == 1);
    test_app_active = NO;
    mac_pointer_lock_sync();
    assert_unlocked_balanced();
  }
  return 0;
}
