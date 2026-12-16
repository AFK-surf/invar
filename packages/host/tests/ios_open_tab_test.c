// Pure-C unit tests for ios_open_tab_state.h (in-app browser tab 4-state lifecycle).
//   cc -std=c11 -Wall -Wextra -Werror -O2 -Ipackages/host/native packages/host/tests/ios_open_tab_test.c
//     -o target/ios_open_tab_test && target/ios_open_tab_test
#include <stdio.h>
#include <string.h>

#include "ios_open_tab_state.h"

static int failed;
#define CHECK(c, ...)                                                   \
  do {                                                                  \
    if (!(c)) {                                                         \
      failed++;                                                         \
      fprintf(stderr, "%s:%d: failed: %s: ", __FILE__, __LINE__, #c);   \
      fprintf(stderr, __VA_ARGS__);                                     \
      fprintf(stderr, "\n");                                            \
    }                                                                   \
  } while (0)

static void test_open_presented_close_dismissed(void) {
  MBIosOpenTabState s;
  memset(&s, 0, sizeof s);
  uint64_t g1 = 0, next_gen = 0;
  CHECK(mb_ios_open_tab_latest_gen(&s) == 0, "idle latest_gen is 0");
  CHECK(mb_ios_open_tab_request_open(&s, &g1) == MB_IOS_TAB_ACT_PRESENT && g1 == 1, "open starts presenting");
  CHECK(s.phase == MB_IOS_TAB_PRESENTING && s.active_gen == 1 && mb_ios_open_tab_latest_gen(&s) == 1,
        "phase is PRESENTING");
  CHECK(mb_ios_open_tab_presented(&s, g1) == MB_IOS_TAB_ACT_NONE, "presented without close does not dismiss");
  CHECK(s.phase == MB_IOS_TAB_PRESENTED && mb_ios_open_tab_latest_gen(&s) == 1, "phase is PRESENTED");
  CHECK(mb_ios_open_tab_request_close(&s, 0) == MB_IOS_TAB_ACT_DISMISS, "close triggers dismiss");
  CHECK(s.phase == MB_IOS_TAB_DISMISSING && mb_ios_open_tab_latest_gen(&s) == 0, "phase is DISMISSING");
  CHECK(mb_ios_open_tab_request_close(&s, 0) == MB_IOS_TAB_ACT_NONE, "repeated close while dismissing is no-op");
  CHECK(mb_ios_open_tab_dismissed(&s, g1, &next_gen) == MB_IOS_TAB_ACT_NONE && next_gen == 0, "dismissed finishes");
  CHECK(s.phase == MB_IOS_TAB_IDLE && s.active_gen == 0, "returned to IDLE");
  CHECK(mb_ios_open_tab_request_close(&s, 0) == MB_IOS_TAB_ACT_NONE, "close on IDLE is no-op");
}

static void test_close_while_presenting_defers(void) {
  MBIosOpenTabState s;
  memset(&s, 0, sizeof s);
  uint64_t g1 = 0, next_gen = 0;
  CHECK(mb_ios_open_tab_request_open(&s, &g1) == MB_IOS_TAB_ACT_PRESENT, "open g1");
  CHECK(mb_ios_open_tab_request_close(&s, 0) == MB_IOS_TAB_ACT_NONE, "close during PRESENTING defers");
  CHECK(s.phase == MB_IOS_TAB_PRESENTING && s.close_pending == 1, "close_pending set");
  CHECK(mb_ios_open_tab_presented(&s, g1) == MB_IOS_TAB_ACT_DISMISS, "presented triggers deferred dismiss");
  CHECK(s.phase == MB_IOS_TAB_DISMISSING && s.close_pending == 0, "entered DISMISSING");
  CHECK(mb_ios_open_tab_dismissed(&s, g1, &next_gen) == MB_IOS_TAB_ACT_NONE, "dismissed returns to IDLE");
  CHECK(s.phase == MB_IOS_TAB_IDLE, "IDLE after deferred dismiss");
}

static void test_serialized_reopen_while_presenting_and_presented(void) {
  MBIosOpenTabState s;
  memset(&s, 0, sizeof s);
  uint64_t g1 = 0, g_out = 0, g2 = 0, g3 = 0;
  CHECK(mb_ios_open_tab_request_open(&s, &g1) == MB_IOS_TAB_ACT_PRESENT, "open A");
  CHECK(mb_ios_open_tab_request_open(&s, &g_out) == MB_IOS_TAB_ACT_NONE, "reopen B while A presenting queues");
  uint64_t queued_b = s.reopen_gen;
  CHECK(queued_b > g1 && s.close_pending == 1 && mb_ios_open_tab_latest_gen(&s) == queued_b,
        "reopen_gen allocated and close_pending set");
  CHECK(mb_ios_open_tab_presented(&s, g1) == MB_IOS_TAB_ACT_DISMISS, "A presented -> immediately dismiss A");
  CHECK(mb_ios_open_tab_dismissed(&s, g1, &g2) == MB_IOS_TAB_ACT_PRESENT && g2 == queued_b,
        "A dismissed -> present B reusing queued_b gen");
  CHECK(s.phase == MB_IOS_TAB_PRESENTING && s.active_gen == g2 && s.reopen_gen == 0, "B presenting");
  CHECK(mb_ios_open_tab_presented(&s, g2) == MB_IOS_TAB_ACT_NONE, "B presented");
  // Reopen C while B is presented: dismiss B first, then present C when B finishes dismissing.
  CHECK(mb_ios_open_tab_request_open(&s, &g_out) == MB_IOS_TAB_ACT_DISMISS && g_out == g2, "reopen C dismisses B");
  uint64_t queued_c = s.reopen_gen;
  CHECK(s.phase == MB_IOS_TAB_DISMISSING && queued_c > g2, "B dismissing with C pending");
  CHECK(mb_ios_open_tab_dismissed(&s, g2, &g3) == MB_IOS_TAB_ACT_PRESENT && g3 == queued_c,
        "B dismissed -> present C reusing queued_c");
  // Explicit close while C is presenting cancels any reopen and defers close.
  CHECK(mb_ios_open_tab_request_open(&s, &g_out) == MB_IOS_TAB_ACT_NONE, "queue D");
  CHECK(mb_ios_open_tab_request_close(&s, 0) == MB_IOS_TAB_ACT_NONE, "close cancels queued D");
  CHECK(s.reopen_gen == 0 && s.close_pending == 1, "reopen_gen cleared, close_pending kept");
}

static void test_user_manual_dismiss_delegate(void) {
  MBIosOpenTabState s;
  memset(&s, 0, sizeof s);
  uint64_t g1 = 0, next_gen = 0;
  CHECK(mb_ios_open_tab_request_open(&s, &g1) == MB_IOS_TAB_ACT_PRESENT, "open g1");
  CHECK(mb_ios_open_tab_presented(&s, g1) == MB_IOS_TAB_ACT_NONE, "g1 presented");
  CHECK(mb_ios_open_tab_dismissed(&s, g1, &next_gen) == MB_IOS_TAB_ACT_NONE, "manual dismiss returns to IDLE");
  CHECK(s.phase == MB_IOS_TAB_IDLE && s.active_gen == 0, "IDLE after manual dismiss");
  CHECK(mb_ios_open_tab_request_close(&s, 0) == MB_IOS_TAB_ACT_NONE, "close after manual dismiss is no-op");
}

static void test_gesture_cancel_retries_dismiss(void) {
  MBIosOpenTabState s;
  memset(&s, 0, sizeof s);
  uint64_t g1 = 0;
  CHECK(mb_ios_open_tab_request_open(&s, &g1) == MB_IOS_TAB_ACT_PRESENT, "open g1");
  CHECK(mb_ios_open_tab_presented(&s, g1) == MB_IOS_TAB_ACT_NONE, "g1 presented");
  CHECK(mb_ios_open_tab_request_close(&s, 0) == MB_IOS_TAB_ACT_DISMISS, "close requested during interactive swipe");
  CHECK(mb_ios_open_tab_dismiss_cancelled(&s, g1) == MB_IOS_TAB_ACT_DISMISS,
        "cancelled swipe gesture retries programmatic dismiss");
  CHECK(s.phase == MB_IOS_TAB_DISMISSING, "stays DISMISSING for retry");
}

static void test_stale_close_a_does_not_cancel_queued_b(void) {
  MBIosOpenTabState s;
  memset(&s, 0, sizeof s);
  uint64_t g1 = 0, g_out = 0, g2_presented = 0;
  CHECK(mb_ios_open_tab_request_open(&s, &g1) == MB_IOS_TAB_ACT_PRESENT, "open A");
  CHECK(mb_ios_open_tab_presented(&s, g1) == MB_IOS_TAB_ACT_NONE, "A presented");
  uint64_t captured_a = mb_ios_open_tab_latest_gen(&s);
  CHECK(captured_a == g1, "background thread captured g1");
  // Main thread accepts open(B), allocating reopen_gen = g2.
  CHECK(mb_ios_open_tab_request_open(&s, &g_out) == MB_IOS_TAB_ACT_DISMISS && g_out == g1, "open B dismisses A");
  uint64_t g2 = s.reopen_gen;
  CHECK(g2 > g1 && mb_ios_open_tab_latest_gen(&s) == g2, "latest_gen is now g2");
  // Late close(g1) arrives from background thread: must be ignored without clearing reopen_gen!
  CHECK(mb_ios_open_tab_request_close(&s, captured_a) == MB_IOS_TAB_ACT_NONE, "stale close(g1) ignored");
  CHECK(s.reopen_gen == g2, "reopen_gen stays g2");
  CHECK(mb_ios_open_tab_dismissed(&s, g1, &g2_presented) == MB_IOS_TAB_ACT_PRESENT && g2_presented == g2,
        "A dismissed presents B with g2");
}

static void test_close_queued_b_cancels_reopen(void) {
  MBIosOpenTabState s;
  memset(&s, 0, sizeof s);
  uint64_t g1 = 0, g_out = 0, next_gen = 0;
  CHECK(mb_ios_open_tab_request_open(&s, &g1) == MB_IOS_TAB_ACT_PRESENT, "open A");
  CHECK(mb_ios_open_tab_presented(&s, g1) == MB_IOS_TAB_ACT_NONE, "A presented");
  CHECK(mb_ios_open_tab_request_open(&s, &g_out) == MB_IOS_TAB_ACT_DISMISS, "open B queues reopen_gen");
  uint64_t captured_b = mb_ios_open_tab_latest_gen(&s);
  CHECK(captured_b > g1, "captured g2 while B queued");
  CHECK(mb_ios_open_tab_request_close(&s, captured_b) == MB_IOS_TAB_ACT_NONE, "close(g2) cancels queued B");
  CHECK(s.reopen_gen == 0 && mb_ios_open_tab_latest_gen(&s) == 0, "reopen_gen cleared");
  CHECK(mb_ios_open_tab_dismissed(&s, g1, &next_gen) == MB_IOS_TAB_ACT_NONE && next_gen == 0,
        "A dismissed returns to IDLE without presenting B");
  CHECK(s.phase == MB_IOS_TAB_IDLE, "IDLE");
}

static void test_close_captured_while_b_queued_matches_b_after_present(void) {
  MBIosOpenTabState s;
  memset(&s, 0, sizeof s);
  uint64_t g1 = 0, g_out = 0, g2_presented = 0;
  CHECK(mb_ios_open_tab_request_open(&s, &g1) == MB_IOS_TAB_ACT_PRESENT, "open A");
  CHECK(mb_ios_open_tab_presented(&s, g1) == MB_IOS_TAB_ACT_NONE, "A presented");
  CHECK(mb_ios_open_tab_request_open(&s, &g_out) == MB_IOS_TAB_ACT_DISMISS, "open B");
  uint64_t captured_b = mb_ios_open_tab_latest_gen(&s);
  CHECK(mb_ios_open_tab_dismissed(&s, g1, &g2_presented) == MB_IOS_TAB_ACT_PRESENT && g2_presented == captured_b,
        "B presented with reused gen");
  CHECK(mb_ios_open_tab_presented(&s, g2_presented) == MB_IOS_TAB_ACT_NONE, "B finished presenting");
  // Delayed close(captured_b) arrives after B is presented: must accurately dismiss B.
  CHECK(mb_ios_open_tab_request_close(&s, captured_b) == MB_IOS_TAB_ACT_DISMISS, "close(g2) dismisses B");
  CHECK(s.phase == MB_IOS_TAB_DISMISSING, "B dismissing");
}

static void test_done_then_reopen_waits_for_dismiss_completion(void) {
  MBIosOpenTabState s;
  memset(&s, 0, sizeof s);
  uint64_t g1 = 0, g_out = 0, g2 = 0;
  CHECK(mb_ios_open_tab_request_open(&s, &g1) == MB_IOS_TAB_ACT_PRESENT, "open A");
  CHECK(mb_ios_open_tab_presented(&s, g1) == MB_IOS_TAB_ACT_NONE, "A presented");
  mb_ios_open_tab_begin_dismiss(&s, g1);
  CHECK(s.phase == MB_IOS_TAB_DISMISSING && s.active_gen == g1, "A enters DISMISSING");
  CHECK(mb_ios_open_tab_request_open(&s, &g_out) == MB_IOS_TAB_ACT_NONE && s.reopen_gen > g1,
        "reopen B while A dismissing queues without overlapping present");
  uint64_t expected_b = s.reopen_gen;
  CHECK(mb_ios_open_tab_dismissed(&s, g1, &g2) == MB_IOS_TAB_ACT_PRESENT && g2 == expected_b,
        "A dismissed completion presents B with reused gen");
}

static void test_child_modal_blocks_single_close_then_auto_retries(void) {
  MBIosOpenTabState s;
  memset(&s, 0, sizeof s);
  uint64_t g1 = 0;
  CHECK(mb_ios_open_tab_request_open(&s, &g1) == MB_IOS_TAB_ACT_PRESENT, "open A");
  CHECK(mb_ios_open_tab_presented(&s, g1) == MB_IOS_TAB_ACT_NONE, "A presented");
  CHECK(mb_ios_open_tab_request_close(&s, 0) == MB_IOS_TAB_ACT_DISMISS, "single close requested");
  mb_ios_open_tab_dismiss_blocked(&s, g1);
  CHECK(s.phase == MB_IOS_TAB_PRESENTED && s.close_pending == 1, "blocked restores PRESENTED+close_pending");
  CHECK(mb_ios_open_tab_retry_blocked(&s, g1) == MB_IOS_TAB_ACT_DISMISS,
        "retry_blocked resumes dismiss without a second close call");
  CHECK(s.phase == MB_IOS_TAB_DISMISSING && s.close_pending == 0, "entered DISMISSING");
}

static void test_child_modal_blocks_reopen_preserves_reopen_gen(void) {
  MBIosOpenTabState s;
  memset(&s, 0, sizeof s);
  uint64_t g1 = 0, g_out = 0, g2 = 0;
  CHECK(mb_ios_open_tab_request_open(&s, &g1) == MB_IOS_TAB_ACT_PRESENT, "open A");
  CHECK(mb_ios_open_tab_presented(&s, g1) == MB_IOS_TAB_ACT_NONE, "A presented");
  CHECK(mb_ios_open_tab_request_open(&s, &g_out) == MB_IOS_TAB_ACT_DISMISS && g_out == g1, "reopen B dismisses A");
  uint64_t expected_b = s.reopen_gen;
  mb_ios_open_tab_dismiss_blocked(&s, g1);
  CHECK(s.phase == MB_IOS_TAB_PRESENTED && s.reopen_gen == expected_b, "blocked keeps reopen_gen");
  CHECK(mb_ios_open_tab_retry_blocked(&s, g1) == MB_IOS_TAB_ACT_DISMISS, "retry_blocked resumes dismiss");
  CHECK(s.phase == MB_IOS_TAB_DISMISSING && s.reopen_gen == expected_b, "reopen_gen preserved across retry");
  CHECK(mb_ios_open_tab_dismissed(&s, g1, &g2) == MB_IOS_TAB_ACT_PRESENT && g2 == expected_b,
        "A dismissed presents queued B with expected_b");
}

int main(void) {
  test_open_presented_close_dismissed();
  test_close_while_presenting_defers();
  test_serialized_reopen_while_presenting_and_presented();
  test_user_manual_dismiss_delegate();
  test_gesture_cancel_retries_dismiss();
  test_stale_close_a_does_not_cancel_queued_b();
  test_close_queued_b_cancels_reopen();
  test_close_captured_while_b_queued_matches_b_after_present();
  test_done_then_reopen_waits_for_dismiss_completion();
  test_child_modal_blocks_single_close_then_auto_retries();
  test_child_modal_blocks_reopen_preserves_reopen_gen();
  if (failed) {
    fprintf(stderr, "ios_open_tab_test: %d failed\n", failed);
    return 1;
  }
  printf("ios_open_tab_test: all ok\n");
  return 0;
}
