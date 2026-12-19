// Embedded Windows shortcut routing for non-system key-down events (win_app.c).
// Kept header-only and SDK-free so macOS, Linux, and Windows CI test one copy (win_embed_key_test.c).
#ifndef MB_WIN_EMBED_KEY_H
#define MB_WIN_EMBED_KEY_H

#include <stddef.h>
#include <stdint.h>
#include "non_mod_keys.h"

typedef int32_t (*mb_win_embed_unhandled_key_fn)(int32_t wid, int32_t vk, int32_t mods, void *context);

// Field-editing Ctrl shortcuts that stay inside the embedded text field when IME is active:
// Ctrl+A/C/X/V/Z/Y (mods == 2), Ctrl+Shift+Z (mods == 3), or Ctrl + arrows / Backspace / Delete.
static inline int mb_win_embed_is_ime_edit_shortcut(uint32_t vk, int32_t mods) {
  if (mods == 2) {
    if (vk == 'A' || vk == 'C' || vk == 'X' || vk == 'V' || vk == 'Z' || vk == 'Y') return 1;
  } else if (mods == 3 && vk == 'Z') {
    return 1;
  }
  // VK_BACK (0x08), VK_LEFT..VK_DOWN (0x25..0x28), VK_DELETE (0x2E)
  return vk == 0x08u || (vk >= 0x25u && vk <= 0x28u) || vk == 0x2Eu;
}

// Whether a non-system Win32 key-down in embed_mode should be forwarded to the host's
// unhandled-key handler instead of Invar's key_down().
//   mods bits (win_keys.h mods_now): Shift=1, Ctrl=2, Alt=4, Win=8.
//   Only non-modifier keys with Ctrl pressed and Alt not pressed (excludes AltGr) qualify.
//   While `ime_active` is nonzero, field-editing shortcuts stay with Invar.
static inline int mb_win_embed_should_dispatch_unhandled_key(int embed_mode,
                                                             int has_handler,
                                                             int is_modifier,
                                                             int ime_active,
                                                             uint32_t vk,
                                                             int32_t mods) {
  if (!embed_mode || !has_handler || is_modifier) return 0;
  if (vk <= 0xFFFFu && mb_win_vk_is_modifier((uint16_t)vk)) return 0;
  if ((mods & 2) == 0 || (mods & 4) != 0) return 0;
  if (ime_active && mb_win_embed_is_ime_edit_shortcut(vk, mods)) return 0;
  return 1;
}

// Dispatch helper shared by win_app.c and unit tests.
// Returns:
//   -1 if the key should proceed to normal key_down() handling (not forwarded to handler)
//    0 if the handler was invoked and returned 0 (not consumed -> DefWindowProc / host fallback)
//    1 if the handler was invoked and returned nonzero (consumed)
static inline int mb_win_embed_try_unhandled_key(int embed_mode,
                                                 mb_win_embed_unhandled_key_fn handler,
                                                 void *context,
                                                 int32_t wid,
                                                 int is_modifier,
                                                 int ime_active,
                                                 uint32_t vk,
                                                 int32_t mods) {
  if (!mb_win_embed_should_dispatch_unhandled_key(embed_mode, handler != NULL, is_modifier, ime_active, vk, mods)) {
    return -1;
  }
  return handler(wid, (int32_t)vk, mods, context) != 0 ? 1 : 0;
}

#endif
