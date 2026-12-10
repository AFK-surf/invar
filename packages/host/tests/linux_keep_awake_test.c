// The display kept on on Linux (packages/host/native/linux_keep_awake.h): what is asked of the screen saver and when,
// its calls stubbed and their answers given by hand. Kept on twice asks once, let go twice lets go once; let go while
// the bus or Inhibit is on its way, the cookie that comes is let go of at once (no inhibition left behind), kept on
// again meanwhile it is kept; no bus or no screen saver holds nothing, retries nothing by itself and tries again as
// it is next asked; answers that come when none is awaited change nothing.
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "linux_keep_awake.h"

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

// What was asked of the bus, in order.
static int n_bus, n_inhibit, n_uninhibit;
static uint32_t uninhibited[16];

static void stub_bus_get(mb_keep_awake *k) {
  (void)k;
  n_bus++;
}
static void stub_inhibit(mb_keep_awake *k) {
  (void)k;
  n_inhibit++;
}
static void stub_uninhibit(mb_keep_awake *k, uint32_t cookie) {
  (void)k;
  if (n_uninhibit < 16) uninhibited[n_uninhibit] = cookie;
  n_uninhibit++;
}

static const mb_keep_awake_calls stubs = {stub_bus_get, stub_inhibit, stub_uninhibit};

static void fresh(mb_keep_awake *k) {
  n_bus = n_inhibit = n_uninhibit = 0;
  memset(uninhibited, 0, sizeof uninhibited);
  mb_keep_awake_init(k, &stubs, NULL);
}

// Inhibitions held at the screen saver now, by what was asked and answered: Inhibits answered ok less UnInhibits.
static int held_at_screen_saver(int answered_ok) { return answered_ok - n_uninhibit; }

static void idempotent(void) {
  mb_keep_awake k;
  fresh(&k);
  // (let go while never kept: nothing asked)
  mb_keep_awake_set(&k, 0);
  mb_keep_awake_set(&k, 0);
  CHECK(n_bus == 0 && n_inhibit == 0 && n_uninhibit == 0);
  // (kept on: the bus, then Inhibit, once however often it is asked)
  mb_keep_awake_set(&k, 1);
  mb_keep_awake_set(&k, 1);
  CHECK(n_bus == 1 && n_inhibit == 0);
  mb_keep_awake_bus_got(&k, 1);
  CHECK(n_inhibit == 1);
  mb_keep_awake_set(&k, 1);
  CHECK(n_inhibit == 1);
  mb_keep_awake_inhibited(&k, 1, 7);
  CHECK(k.held && k.cookie == 7 && n_uninhibit == 0);
  mb_keep_awake_set(&k, 1);
  mb_keep_awake_set(&k, 1);
  CHECK(n_bus == 1 && n_inhibit == 1 && n_uninhibit == 0);
  // (let go: one UnInhibit of its cookie, however often it is asked)
  mb_keep_awake_set(&k, 0);
  mb_keep_awake_set(&k, 0);
  CHECK(n_uninhibit == 1 && uninhibited[0] == 7 && !k.held);
  // (kept on again: the bus kept, Inhibit alone)
  mb_keep_awake_set(&k, 1);
  CHECK(n_bus == 1 && n_inhibit == 2);
  mb_keep_awake_inhibited(&k, 1, 8);
  mb_keep_awake_set(&k, 0);
  CHECK(n_uninhibit == 2 && uninhibited[1] == 8);
  CHECK(held_at_screen_saver(2) == 0);
}

static void let_go_while_inhibit_under_way(void) {
  mb_keep_awake k;
  fresh(&k);
  mb_keep_awake_set(&k, 1);
  mb_keep_awake_bus_got(&k, 1);
  CHECK(n_inhibit == 1);
  // (1 -> 0 with Inhibit on its way: nothing to let go of yet, nothing asked)
  mb_keep_awake_set(&k, 0);
  CHECK(n_uninhibit == 0);
  // (its cookie come: let go of at once)
  mb_keep_awake_inhibited(&k, 1, 42);
  CHECK(n_uninhibit == 1 && uninhibited[0] == 42);
  CHECK(!k.held && !k.busy);
  CHECK(held_at_screen_saver(1) == 0);
  // (nothing more asked after)
  mb_keep_awake_set(&k, 0);
  CHECK(n_inhibit == 1 && n_uninhibit == 1);
}

static void let_go_while_bus_under_way(void) {
  mb_keep_awake k;
  fresh(&k);
  mb_keep_awake_set(&k, 1);
  CHECK(n_bus == 1);
  mb_keep_awake_set(&k, 0);
  // (the bus come with nothing asked any more: no Inhibit at all)
  mb_keep_awake_bus_got(&k, 1);
  CHECK(n_inhibit == 0 && n_uninhibit == 0 && !k.busy);
  // (asked again: the bus kept, Inhibit at once)
  mb_keep_awake_set(&k, 1);
  CHECK(n_bus == 1 && n_inhibit == 1);
  mb_keep_awake_inhibited(&k, 1, 3);
  CHECK(k.held && k.cookie == 3);
}

static void on_off_on_converges(void) {
  mb_keep_awake k;
  // (1 -> 0 -> 1 with Inhibit on its way: the cookie kept, nothing let go, no second Inhibit)
  fresh(&k);
  mb_keep_awake_set(&k, 1);
  mb_keep_awake_bus_got(&k, 1);
  mb_keep_awake_set(&k, 0);
  mb_keep_awake_set(&k, 1);
  CHECK(n_inhibit == 1);
  mb_keep_awake_inhibited(&k, 1, 5);
  CHECK(k.held && k.cookie == 5 && n_uninhibit == 0 && n_inhibit == 1);
  // (1 -> 0 -> 1 -> 0 on its way: let go of as it comes)
  fresh(&k);
  mb_keep_awake_set(&k, 1);
  mb_keep_awake_set(&k, 0);
  mb_keep_awake_set(&k, 1);
  mb_keep_awake_set(&k, 0);
  mb_keep_awake_bus_got(&k, 1);
  CHECK(n_inhibit == 0);
  // (1 -> 0 -> 1 with the bus on its way: Inhibit once it comes)
  mb_keep_awake_set(&k, 1);
  CHECK(n_inhibit == 1);
  mb_keep_awake_set(&k, 0);
  mb_keep_awake_set(&k, 1);
  mb_keep_awake_inhibited(&k, 1, 9);
  CHECK(k.held && k.cookie == 9 && n_uninhibit == 0);
  // (held, then 0 -> 1 at once: let go and asked anew, held by the new cookie alone)
  mb_keep_awake_set(&k, 0);
  mb_keep_awake_set(&k, 1);
  CHECK(n_uninhibit == 1 && uninhibited[0] == 9 && n_inhibit == 2);
  mb_keep_awake_inhibited(&k, 1, 10);
  CHECK(k.held && k.cookie == 10);
  CHECK(held_at_screen_saver(2) == 1);
}

static void no_bus_then_retry(void) {
  mb_keep_awake k;
  fresh(&k);
  mb_keep_awake_set(&k, 1);
  // (no session bus: nothing held, nothing retried by itself)
  mb_keep_awake_bus_got(&k, 0);
  CHECK(!k.busy && !k.bus && !k.held && n_bus == 1 && n_inhibit == 0);
  // (asked again: the bus tried again)
  mb_keep_awake_set(&k, 1);
  CHECK(n_bus == 2);
  mb_keep_awake_bus_got(&k, 1);
  CHECK(n_inhibit == 1);
  mb_keep_awake_inhibited(&k, 1, 11);
  CHECK(k.held && k.cookie == 11);
  // (let go after no bus at all: nothing to let go of)
  fresh(&k);
  mb_keep_awake_set(&k, 1);
  mb_keep_awake_bus_got(&k, 0);
  mb_keep_awake_set(&k, 0);
  CHECK(n_uninhibit == 0 && n_inhibit == 0);
}

static void no_screen_saver_then_retry(void) {
  mb_keep_awake k;
  fresh(&k);
  mb_keep_awake_set(&k, 1);
  mb_keep_awake_bus_got(&k, 1);
  // (no screen saver on the bus, or the bus gone: nothing held, nothing retried by itself)
  mb_keep_awake_inhibited(&k, 0, 0);
  CHECK(!k.busy && !k.held && !k.bus && n_inhibit == 1);
  mb_keep_awake_set(&k, 0);
  CHECK(n_uninhibit == 0);
  // (asked again: the bus got again, then Inhibit)
  mb_keep_awake_set(&k, 1);
  CHECK(n_bus == 2 && n_inhibit == 1);
  mb_keep_awake_bus_got(&k, 1);
  CHECK(n_inhibit == 2);
  mb_keep_awake_inhibited(&k, 1, 12);
  CHECK(k.held && k.cookie == 12);
  mb_keep_awake_set(&k, 0);
  CHECK(n_uninhibit == 1 && uninhibited[0] == 12);
}

static void answers_not_awaited(void) {
  mb_keep_awake k;
  fresh(&k);
  // (answers with nothing under way: nothing changes, nothing asked)
  mb_keep_awake_bus_got(&k, 1);
  mb_keep_awake_inhibited(&k, 1, 99);
  CHECK(!k.bus && !k.held && n_bus == 0 && n_inhibit == 0 && n_uninhibit == 0);
  // (an Inhibit's answer while the bus is awaited, a bus's while Inhibit is: let be)
  mb_keep_awake_set(&k, 1);
  mb_keep_awake_inhibited(&k, 1, 98);
  CHECK(k.busy && !k.held && !k.bus);
  mb_keep_awake_bus_got(&k, 1);
  mb_keep_awake_bus_got(&k, 1);
  CHECK(n_inhibit == 1 && k.busy);
  mb_keep_awake_inhibited(&k, 1, 13);
  mb_keep_awake_inhibited(&k, 1, 14);
  CHECK(k.held && k.cookie == 13 && n_inhibit == 1 && n_uninhibit == 0);
}

int main(void) {
  idempotent();
  let_go_while_inhibit_under_way();
  let_go_while_bus_under_way();
  on_off_on_converges();
  no_bus_then_retry();
  no_screen_saver_then_retry();
  answers_not_awaited();
  if (failed) return 1;
  printf("linux_keep_awake_test: ok\n");
  return 0;
}
