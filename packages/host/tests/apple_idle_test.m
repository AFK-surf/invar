// The system's idle seconds on macOS (packages/host/native/mac_idle.h): the window server's reading, a number of
// seconds or -1.

#import <Foundation/Foundation.h>

#include <stdio.h>

#include "mac_idle.h"

// Exercise the host's slot table without linking the application or starting AppKit.
#define MB_WIN_SLOTS_ONLY
#define MB_WINS 32
typedef NSObject MBWinSlot;
#import "../native/mac_app.m"

static int test_slots(void) {
  MBWinSlot *first = [MBWinSlot new], *second = [MBWinSlot new], *third = [MBWinSlot new];
  win_slot_set(0, first);
  __block int seen = 0;
  for_each_live_win_slot(^(NSNumber *key, MBWinSlot *slot) {
    seen += key.intValue == 0 && slot == first ? 1 : 100;
  });
  if (seen != 1) return 0;
  win_slot_set(2, second);
  win_slot_set(5, third);
  seen = 0;
  for_each_live_win_slot(^(NSNumber *key, MBWinSlot *slot) {
    if (slot != win_slot_of(key.intValue)) seen = -100;
    seen += 1 << key.intValue;
  });
  if (seen != 37) return 0;
  for (int replace = 0; replace <= 1; replace++) {
    win_slot_set(2, second);
    seen = 0;
    for_each_live_win_slot(^(NSNumber *key, MBWinSlot *slot) {
      if (slot == first) {
        if (replace) win_slot_set(2, [MBWinSlot new]);
        else win_slot_remove(2);
        win_slot_set(4, [MBWinSlot new]);
      }
      seen += 1 << key.intValue;
    });
    if (seen != 33 || (replace ? !win_slot_of(2) || win_slot_of(2) == second : win_slot_of(2) != nil)) return 0;
    win_slot_remove(4);
  }
  win_slot_set(MB_WINS, second);
  seen = 0;
  for_each_live_win_slot(^(NSNumber *key, MBWinSlot *slot) {
    if (key.intValue == MB_WINS && slot == second) seen++;
  });
  return seen == 1;
}

int main(void) {
  @autoreleasepool {
    if (!test_slots()) {
      fprintf(stderr, "FAIL live window slot snapshot\n");
      return 1;
    }
  }
  double s = mb_mac_system_idle_seconds();
  printf("apple_idle_test: the system's reading %.3f s\n", s);
  if (!(s >= 0.0 || s == -1.0)) {
    fprintf(stderr, "FAIL the reading %.3f: neither seconds nor -1\n", s);
    return 1;
  }
  printf("apple_idle_test: ok\n");
  return 0;
}
