// Linux's keys as the keyboard has them (key_physical.h), from the key events the canvas's own controller sees before an
// input method: evdev's code (GDK's hardware keycode less X's 8, on Wayland too) and the keysym. What the compositor
// takes for itself or for its input method never comes. Included by linux_app.c.
#pragma once

#include "key_physical.h"

// The modifier key `scan`'s bit, 0 another key; `other`: the same modifier's key on the other side.
static int32_t linux_phys_modifier(int32_t scan, uint32_t *other) {
  switch (scan) {
    case 42: *other = 54; return 1;
    case 54: *other = 42; return 1;
    case 29: *other = 97; return 2;
    case 97: *other = 29; return 2;
    case 56: *other = 100; return 4;
    case 100: *other = 56; return 4;
    case 125: *other = 126; return 8;
    case 126: *other = 125; return 8;
    default: *other = 0; return 0;
  }
}
static int32_t linux_phys_typed(guint keyval) {
  if (keyval == GDK_KEY_ISO_Level3_Shift) return MB_KEY_PHYS_ALTGR;
  if (keyval >= GDK_KEY_dead_grave && keyval <= 0xFE93) return MB_KEY_PHYS_DEAD;  // (0xFE93: XK_dead_longsolidusoverlay)
  return mb_key_phys_char(gdk_keyval_to_unicode(keyval));
}

static int linux_phys_told(uint32_t key) {
  for (int i = 0; i < ws->phys_told.count; i++)
    if (ws->phys_told.keys[i] == key) return 1;
  return 0;
}
static void linux_phys_all_up(void) {
  mb_non_mod_keys_clear(&ws->phys_told);
  if (key_physical && ws->key_physical) key_physical(win_active, MB_KEY_PHYS_LINUX | MB_KEY_PHYS_ALL_UP, -1, 0, 0, 0, 0);
}

// A key event of the canvas's (its window in place).
static void linux_phys_event(GdkEvent *event, int down) {
  guint keycode = gdk_key_event_get_keycode(event), keyval = gdk_key_event_get_keyval(event);
  int32_t scan = keycode > 8 ? (int32_t)keycode - 8 : -1;
  uint32_t key = keycode ? keycode : 0x80000000u | keyval;  // (one with no code: a virtual keyboard's)
  int again = linux_phys_told(key);
  if (!key_physical || (down ? !(ws->key_physical && ws->ime_active) : !again)) return;
  GdkModifierType state = gdk_event_get_modifier_state(event);
  GdkDevice *keyboard = gdk_event_get_device(event);
  int32_t mods = mods_of(state);
  // (GDK says what was held before a modifier's own key)
  uint32_t other = 0;
  int32_t own = linux_phys_modifier(scan, &other);
  if (keyval == GDK_KEY_ISO_Level3_Shift) own = 0;
  if (down) mods |= own;
  else if (!linux_phys_told(other + 8)) mods &= ~own;
  if (state & GDK_LOCK_MASK) mods |= MB_KEY_PHYS_CAPS_LOCK;
  if (keyboard && gdk_device_get_num_lock_state(keyboard)) mods |= MB_KEY_PHYS_NUM_LOCK;
  guint bare = 0;
  if (!keycode || !gdk_display_translate_key(gdk_event_get_display(event), keycode, 0, (int)gdk_key_event_get_layout(event),
                                             &bare, NULL, NULL, NULL))
    bare = 0;
  int32_t plain = linux_phys_typed(bare);
  if (down) mb_non_mod_keys_down(&ws->phys_told, key);
  else mb_non_mod_keys_up(&ws->phys_told, key);
  key_physical(win_active,
               MB_KEY_PHYS_LINUX | (down ? MB_KEY_PHYS_DOWN | (again ? MB_KEY_PHYS_REPEAT : 0) : 0) |
                   (ws->marked_len > 0 ? MB_KEY_PHYS_COMPOSING : 0),
               scan, (int32_t)keyval, mods, plain > 0 ? plain : 0, linux_phys_typed(keyval));
}
