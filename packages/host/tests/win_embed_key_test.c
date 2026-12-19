// Pure-C unit test for Windows embedded unhandled-key shortcut routing (win_embed_key.h).
// Compiles cleanly on macOS, Linux, and Windows (/W4 /WX, -Wall -Wextra -Werror):
//   cc -std=c99 -Wall -Wextra -Werror -O2 -Ipackages/host/native \
//     packages/host/tests/win_embed_key_test.c -o target/win_embed_key_test && target/win_embed_key_test
#include <stdio.h>
#include <stdlib.h>
#include "win_embed_key.h"

static int g_failed = 0;

#define CHECK(cond)                                                                      \
  do {                                                                                   \
    if (!(cond)) {                                                                       \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                    \
      g_failed = 1;                                                                      \
    }                                                                                    \
  } while (0)

typedef struct {
  int calls;
  int32_t last_wid;
  int32_t last_vk;
  int32_t last_mods;
  int32_t ret_val;
} HandlerProbe;

static int32_t test_handler(int32_t wid, int32_t vk, int32_t mods, void *context) {
  HandlerProbe *p = (HandlerProbe *)context;
  p->calls++;
  p->last_wid = wid;
  p->last_vk = vk;
  p->last_mods = mods;
  return p->ret_val;
}

int main(void) {
  HandlerProbe probe = {0, 0, 0, 0, 1};

  // 1. Zero-change when not in embed_mode or handler is NULL.
  CHECK(mb_win_embed_try_unhandled_key(0, test_handler, &probe, 1, 0, 0, 'Z', 2) == -1);
  CHECK(mb_win_embed_try_unhandled_key(1, NULL, &probe, 1, 0, 0, 'Z', 2) == -1);
  CHECK(probe.calls == 0);

  // 2. Modifier keys and non-Ctrl keys never dispatch to handler.
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 1, 1, 0, 'Z', 2) == -1);
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 1, 0, 0, 0x10u, 2) == -1);  // VK_SHIFT
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 1, 0, 0, 0x11u, 2) == -1);  // VK_CONTROL
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 1, 0, 0, 0x12u, 2) == -1);  // VK_MENU
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 1, 0, 0, 0xA2u, 2) == -1);  // VK_LCONTROL
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 1, 0, 0, 0xA5u, 2) == -1);  // VK_RMENU
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 1, 0, 0, 'Z', 0) == -1);
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 1, 0, 0, 'Z', 1) == -1);    // Shift+Z
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 1, 0, 0, 'Z', 4) == -1);    // Alt+Z
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 1, 0, 0, 'Z', 8) == -1);    // Win+Z
  CHECK(probe.calls == 0);

  // 3. AltGr (Ctrl+Alt, mods bit 2 | 4) is excluded even with Shift/Win.
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 1, 0, 0, 'Q', 6) == -1);    // Ctrl+Alt+Q
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 1, 0, 0, 'Z', 7) == -1);    // Ctrl+Shift+Alt+Z
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 1, 0, 0, 'Z', 14) == -1);   // Ctrl+Alt+Win+Z
  CHECK(probe.calls == 0);

  // 4. !ime_active: Ctrl+Z forwards to handler; consumed=1 -> 1, consumed=0 -> 0.
  probe.ret_val = 1;
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 3, 0, 0, 'Z', 2) == 1);
  CHECK(probe.calls == 1 && probe.last_wid == 3 && probe.last_vk == 'Z' && probe.last_mods == 2);

  probe.ret_val = 0;
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 4, 0, 0, 'Z', 2) == 0);
  CHECK(probe.calls == 2 && probe.last_wid == 4 && probe.last_vk == 'Z' && probe.last_mods == 2);

  // Nonzero values other than 1 normalize to 1.
  probe.ret_val = 9;
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 5, 0, 0, 'T', 2) == 1);
  CHECK(probe.calls == 3 && probe.last_wid == 5 && probe.last_vk == 'T' && probe.last_mods == 2);

  // Ctrl+Shift+Z and Ctrl+Win+Z also forward when !ime_active.
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 5, 0, 0, 'Z', 3) == 1);
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 5, 0, 0, 'Z', 10) == 1);
  CHECK(probe.calls == 5);

  // 5. ime_active: field-editing shortcuts stay in Invar (-1), non-editing Ctrl shortcuts forward.
  const uint32_t edit_keys[] = {'A', 'C', 'X', 'V', 'Z', 'Y'};
  for (size_t i = 0; i < sizeof(edit_keys) / sizeof(edit_keys[0]); i++) {
    CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 2, 0, 1, edit_keys[i], 2) == -1);
  }
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 2, 0, 1, 'Z', 3) == -1);      // Ctrl+Shift+Z
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 2, 0, 1, 0x08u, 2) == -1);    // Ctrl+Backspace
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 2, 0, 1, 0x2Eu, 2) == -1);    // Ctrl+Delete
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 2, 0, 1, 0x25u, 2) == -1);    // Ctrl+Left
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 2, 0, 1, 0x26u, 2) == -1);    // Ctrl+Up
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 2, 0, 1, 0x27u, 3) == -1);    // Ctrl+Shift+Right
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 2, 0, 1, 0x28u, 2) == -1);    // Ctrl+Down
  CHECK(probe.calls == 5);

  // Host shortcuts while ime_active still forward to handler.
  probe.ret_val = 1;
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 2, 0, 1, 'T', 2) == 1);
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 2, 0, 1, 'W', 2) == 1);
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 2, 0, 1, 'K', 2) == 1);
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 2, 0, 1, 'L', 2) == 1);
  probe.ret_val = 0;
  CHECK(mb_win_embed_try_unhandled_key(1, test_handler, &probe, 2, 0, 1, 'T', 3) == 0);
  CHECK(probe.calls == 10 && probe.last_wid == 2 && probe.last_vk == 'T' && probe.last_mods == 3);

  if (g_failed) return 1;
  printf("win_embed_key_test: ok\n");
  return 0;
}
