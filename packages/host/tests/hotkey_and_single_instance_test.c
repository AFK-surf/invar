// Cross-platform unit tests for packages/host/native/hotkey_parse.h (including US ANSI
// punctuation & editing keys checked against native macOS Carbon / Win32 SDK constants)
// and packages/host/native/single_instance_env.h (INVAR_NO_SINGLE_INSTANCE & INVAR_SINGLE_INSTANCE),
// packages/host/native/data_root.h (Windows' app data folder: INVAR_DATA_DIR, the folders as they were before it, this
// program's tag as win_views.cpp worked it out), and the foreground taken for what a hotkey asked
// (packages/host/native/win_fg_take.h), and the keys INVAR_FG_TRACE may name (packages/host/native/win_key_trace.h).
#include <stdio.h>
#include <stdlib.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#ifdef _MSC_VER
#pragma comment(lib, "user32.lib")
#endif
#elif defined(__APPLE__)
#include <Carbon/Carbon.h>
#endif

#include "file_drag_parse.h"
#include "hotkey_parse.h"
#include "single_instance_env.h"
#include "win_backdrop.h"
#include "hit_rects.h"
#include "display_capture_math.h"
#include "non_mod_keys.h"
#include "data_root.h"
#include <wchar.h>
#include "win_fg_take.h"
#include "win_reveal.h"
#include "win_key_trace.h"
#include "win_closing.h"
#include "win_chain_wait.h"
#include "win_flight.h"
#include "pointer_kinds.h"
#include "late_event.h"
#include "notice_front.h"

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

static int test_cloak_ok(void *h, int on) {
  (void)h;
  (void)on;
  return 1;
}

static int test_cloak_fail(void *h, int on) {
  (void)h;
  (void)on;
  return 0;
}

// A DWM cloak as win_app.c's cloak keeps it (`cloaked`): what was last taken.
static int test_cloaked;
static int test_cloak_track(void *h, int on) {
  (void)h;
  test_cloaked = on != 0;
  return 1;
}

static void test_file_drag_parse(void) {
  const uint8_t paths[] = "/a b\nc\0/d";
  CHECK(mb_drag_paths_valid(paths, sizeof(paths), 2));
  CHECK(!mb_drag_paths_valid(NULL, 0, 0));
  CHECK(!mb_drag_paths_valid(paths, sizeof(paths) - 1, 2));
  CHECK(!mb_drag_paths_valid(paths, sizeof(paths), 1));
  CHECK(!mb_drag_paths_valid(paths, sizeof(paths), 3));
  CHECK(!mb_drag_paths_valid((const uint8_t *)"a\0\0xx", 6, 3));
  const uint16_t name[] = {'a', 0xd83d, 0xde00};
  uint16_t wide[7];
  size_t used = 0;
  CHECK(mb_drag_append_wide(wide, 7, &used, name, 3));
  CHECK(!mb_drag_append_wide(wide, 7, &used, name, 2));
  CHECK(mb_drag_append_wide(wide, 7, &used, name, 1));
  CHECK(used == 6 && !memcmp(wide, name, sizeof(name)) && wide[3] == 0 &&
        wide[4] == 'a' && wide[5] == 0 && wide[6] == 0);
}

int main(void) {
  test_file_drag_parse();
  const uint32_t borders[] = {0, 1, 2, 16, 17, UINT32_MAX};
  for (unsigned flags = 0; flags < 128; ++flags) {
    for (unsigned i = 0; i < sizeof borders / sizeof borders[0]; ++i) {
      int px = mb_win_inset_top_border_px(flags & 1, flags & 2, flags & 4, flags & 8, flags & 16,
                                          flags & 32, borders[i], flags & 64);
      CHECK(px == (flags == (1 | 32 | 64) && borders[i] <= 16 ? (int)borders[i] : 0));
    }
  }
  mb_hotkey_spec s;

  // 1. Core CmdOrCtrl / modifier / alphanumeric / function / named navigation keys.
  CHECK(mb_hotkey_parse("CmdOrCtrl+Shift+Space", 1, &s) == 1);
  CHECK(s.mods == (MB_HK_CMD | MB_HK_SHIFT) && s.key == MB_HK_KEY_SPACE);
  CHECK(mb_hotkey_mac_keycode(s.key) == 0x31);
  CHECK(mb_hotkey_mac_mods(s.mods) == ((1u << 8) | (1u << 9)));

  CHECK(mb_hotkey_parse("CmdOrCtrl+Shift+Space", 0, &s) == 1);
  CHECK(s.mods == (MB_HK_CTRL | MB_HK_SHIFT) && s.key == MB_HK_KEY_SPACE);
  CHECK(mb_hotkey_win_vk(s.key) == 0x20);
  CHECK(mb_hotkey_win_mods(s.mods) == (0x0002u | 0x0004u));

  CHECK(mb_hotkey_parse("Alt+K", 1, &s) == 1 && s.mods == MB_HK_ALT && s.key == 'K');
  CHECK(mb_hotkey_parse("ctrl+alt+1", 0, &s) == 1 && s.mods == (MB_HK_CTRL | MB_HK_ALT) && s.key == '1');
  CHECK(mb_hotkey_parse("Super+P", 1, &s) == 1 && s.mods == MB_HK_SUPER && s.key == 'P');

  for (int i = 1; i <= 12; i++) {
    char buf[32];
    snprintf(buf, sizeof buf, "Ctrl+F%d", i);
    CHECK(mb_hotkey_parse(buf, 0, &s) == 1);
    CHECK(s.mods == MB_HK_CTRL && s.key == MB_HK_KEY_F1 + (i - 1));
    CHECK(mb_hotkey_mac_keycode(s.key) >= 0);
    CHECK(mb_hotkey_win_vk(s.key) == 0x70 + (i - 1));
  }

  // 2. Punctuation & editing keys: literal single chars + case-insensitive named aliases.
  static const struct {
    const char *literal;
    const char *alias1;
    const char *alias2;
    int key;
    int mac_vk;
    int win_vk;
  } punct[] = {
    {"Alt+,",        "Option+Comma",      "alt+comma",         ',',                 0x2B, 0xBC},
    {"CmdOrCtrl+.",  "Cmd+Period",        "ctrl+period",       '.',                 0x2F, 0xBE},
    {"Cmd+/",        "Ctrl+Slash",        "alt+slash",         '/',                 0x2C, 0xBF},
    {"Alt+;",        "Ctrl+Semicolon",    "shift+semicolon",   ';',                 0x29, 0xBA},
    {"Alt+'",        "Ctrl+Quote",        "alt+quote",         '\'',                0x27, 0xDE},
    {"Cmd+[",        "Ctrl+LeftBracket",  "Alt+BracketLeft",   '[',                 0x21, 0xDB},
    {"Cmd+]",        "Ctrl+RightBracket", "Alt+BracketRight",  ']',                 0x1E, 0xDD},
    {"Cmd+\\",       "Ctrl+Backslash",    "alt+backslash",     '\\',                0x2A, 0xDC},
    {"Ctrl+`",       "Alt+Backquote",     "Cmd+Grave",         '`',                 0x32, 0xC0},
    {"CmdOrCtrl+-",  "Ctrl+Minus",        "alt+minus",         '-',                 0x1B, 0xBD},
    {"CmdOrCtrl+=",  "Ctrl+Equal",        "Alt+Equals",        '=',                 0x18, 0xBB},
    {"Alt+Backspace","Ctrl+backspace",    "Cmd+BACKSPACE",     MB_HK_KEY_BACKSPACE, 0x33, 0x08},
    {"Alt+Delete",   "Ctrl+Del",          "Cmd+del",           MB_HK_KEY_DELETE,    0x75, 0x2E},
  };
  for (size_t i = 0; i < sizeof punct / sizeof punct[0]; i++) {
    const char *forms[3] = {punct[i].literal, punct[i].alias1, punct[i].alias2};
    for (int f = 0; f < 3; f++) {
      CHECK(mb_hotkey_parse(forms[f], 1, &s) == 1);
      CHECK(s.key == punct[i].key);
      CHECK(mb_hotkey_mac_keycode(s.key) == punct[i].mac_vk);
      CHECK(mb_hotkey_win_vk(s.key) == punct[i].win_vk);
    }
  }

  // Exact OS SDK constant lockstep verification on macOS and Windows.
#ifdef __APPLE__
  CHECK(mb_hotkey_mac_keycode(',') == kVK_ANSI_Comma);
  CHECK(mb_hotkey_mac_keycode('.') == kVK_ANSI_Period);
  CHECK(mb_hotkey_mac_keycode('/') == kVK_ANSI_Slash);
  CHECK(mb_hotkey_mac_keycode(';') == kVK_ANSI_Semicolon);
  CHECK(mb_hotkey_mac_keycode('\'') == kVK_ANSI_Quote);
  CHECK(mb_hotkey_mac_keycode('[') == kVK_ANSI_LeftBracket);
  CHECK(mb_hotkey_mac_keycode(']') == kVK_ANSI_RightBracket);
  CHECK(mb_hotkey_mac_keycode('\\') == kVK_ANSI_Backslash);
  CHECK(mb_hotkey_mac_keycode('`') == kVK_ANSI_Grave);
  CHECK(mb_hotkey_mac_keycode('-') == kVK_ANSI_Minus);
  CHECK(mb_hotkey_mac_keycode('=') == kVK_ANSI_Equal);
  CHECK(mb_hotkey_mac_keycode(MB_HK_KEY_BACKSPACE) == kVK_Delete);
  CHECK(mb_hotkey_mac_keycode(MB_HK_KEY_DELETE) == kVK_ForwardDelete);
#endif
#ifdef _WIN32
  CHECK(mb_hotkey_win_vk(',') == VK_OEM_COMMA);
  CHECK(mb_hotkey_win_vk('.') == VK_OEM_PERIOD);
  CHECK(mb_hotkey_win_vk('/') == VK_OEM_2);
  CHECK(mb_hotkey_win_vk(';') == VK_OEM_1);
  CHECK(mb_hotkey_win_vk('\'') == VK_OEM_7);
  CHECK(mb_hotkey_win_vk('[') == VK_OEM_4);
  CHECK(mb_hotkey_win_vk(']') == VK_OEM_6);
  CHECK(mb_hotkey_win_vk('\\') == VK_OEM_5);
  CHECK(mb_hotkey_win_vk('`') == VK_OEM_3);
  CHECK(mb_hotkey_win_vk('-') == VK_OEM_MINUS);
  CHECK(mb_hotkey_win_vk('=') == VK_OEM_PLUS);
  CHECK(mb_hotkey_win_vk(MB_HK_KEY_BACKSPACE) == VK_BACK);
  CHECK(mb_hotkey_win_vk(MB_HK_KEY_DELETE) == VK_DELETE);
#endif

  // 3. Invalid hotkey inputs rejected (including bare punctuation and shifted symbols).
  CHECK(mb_hotkey_parse(NULL, 1, &s) == 0);
  CHECK(mb_hotkey_parse("", 1, &s) == 0);
  CHECK(mb_hotkey_parse("K", 1, &s) == 0);
  CHECK(mb_hotkey_parse(",", 1, &s) == 0);
  CHECK(mb_hotkey_parse("Comma", 1, &s) == 0);
  CHECK(mb_hotkey_parse("Alt+?", 1, &s) == 0);
  CHECK(mb_hotkey_parse("Alt+!", 1, &s) == 0);
  CHECK(mb_hotkey_parse("Ctrl+", 1, &s) == 0);
  CHECK(mb_hotkey_parse("Ctrl++", 1, &s) == 0);
  CHECK(mb_hotkey_parse("Ctrl++K", 1, &s) == 0);
  CHECK(mb_hotkey_parse("Ctrl+Shift", 1, &s) == 0);
  CHECK(mb_hotkey_parse("Ctrl+F13", 1, &s) == 0);
  CHECK(mb_hotkey_parse("Ctrl+F0", 1, &s) == 0);
  CHECK(mb_hotkey_parse("Ctrl+UnknownKey", 1, &s) == 0);
  CHECK(mb_hotkey_parse("Double", 1, &s) == 0);
  CHECK(mb_hotkey_parse("DoubleUnknown", 1, &s) == 0);
  CHECK(mb_hotkey_parse("DoubleMeta+K", 1, &s) == 0);
  CHECK(mb_hotkey_parse("Ctrl+DoubleMeta", 1, &s) == 0);

  // 3b. Global single-modifier double-tap tokens + platform mapping + state machine.
  CHECK(mb_hotkey_parse("DoubleMeta", 1, &s) == 1 && s.key == MB_HK_KEY_DOUBLE_TAP && s.mods == MB_HK_CMD &&
        mb_hotkey_double_tap_mask(s.mods) == MB_DT_META);
  CHECK(mb_hotkey_parse("DoubleCmd", 1, &s) == 1 && s.key == MB_HK_KEY_DOUBLE_TAP && s.mods == MB_HK_CMD);
  CHECK(mb_hotkey_parse("DoubleCommand", 1, &s) == 1 && s.key == MB_HK_KEY_DOUBLE_TAP && s.mods == MB_HK_CMD);
  CHECK(mb_hotkey_parse("DoubleMeta", 0, &s) == 1 && s.key == MB_HK_KEY_DOUBLE_TAP && s.mods == MB_HK_SUPER &&
        mb_hotkey_double_tap_mask(s.mods) == MB_DT_META);
  CHECK(mb_hotkey_parse("DoubleCmdOrCtrl", 1, &s) == 1 && s.key == MB_HK_KEY_DOUBLE_TAP && s.mods == MB_HK_CMD &&
        mb_hotkey_double_tap_mask(s.mods) == MB_DT_META);
  CHECK(mb_hotkey_parse("DoubleCmdOrCtrl", 0, &s) == 1 && s.key == MB_HK_KEY_DOUBLE_TAP && s.mods == MB_HK_CTRL &&
        mb_hotkey_double_tap_mask(s.mods) == MB_DT_CTRL);
  CHECK(mb_hotkey_parse("  doublecontrol  ", 0, &s) == 1 && s.key == MB_HK_KEY_DOUBLE_TAP && s.mods == MB_HK_CTRL);
  CHECK(mb_hotkey_parse("DoubleCtrl", 1, &s) == 1 && s.key == MB_HK_KEY_DOUBLE_TAP && s.mods == MB_HK_CTRL);
  CHECK(mb_hotkey_parse("DoubleAlt", 1, &s) == 1 && s.key == MB_HK_KEY_DOUBLE_TAP && s.mods == MB_HK_ALT &&
        mb_hotkey_double_tap_mask(s.mods) == MB_DT_ALT);
  CHECK(mb_hotkey_parse("DoubleOption", 1, &s) == 1 && s.key == MB_HK_KEY_DOUBLE_TAP && s.mods == MB_HK_ALT);
  CHECK(mb_hotkey_parse("DoubleShift", 0, &s) == 1 && s.key == MB_HK_KEY_DOUBLE_TAP && s.mods == MB_HK_SHIFT &&
        mb_hotkey_double_tap_mask(s.mods) == MB_DT_SHIFT);
  // Sentinel key must never be accepted by combo-only keycode mappers.
  CHECK(mb_hotkey_mac_keycode(MB_HK_KEY_DOUBLE_TAP) == -1);
  CHECK(mb_hotkey_win_vk(MB_HK_KEY_DOUBLE_TAP) == -1);

  {
    mb_dt_state st;
    mb_dt_reset(&st);

    // Clean solo double-tap fires once on 2nd release within 400ms window.
    CHECK(mb_dt_on_mods(&st, MB_DT_META, MB_DT_META, 1000) == 0);
    CHECK(mb_dt_on_mods(&st, MB_DT_META, MB_DT_META, 1040) == 0);  // auto-repeat ignored
    CHECK(mb_dt_on_mods(&st, MB_DT_META, 0, 1080) == 0);
    CHECK(mb_dt_on_mods(&st, MB_DT_META, MB_DT_META, 1250) == 0);
    CHECK(mb_dt_on_mods(&st, MB_DT_META, 0, 1320) == 1);
    // Triple tap must NOT double-fire (3rd tap starts a fresh 1st tap).
    CHECK(mb_dt_on_mods(&st, MB_DT_META, MB_DT_META, 1400) == 0);
    CHECK(mb_dt_on_mods(&st, MB_DT_META, 0, 1450) == 0);

    // Intervening key/click/scroll cancels between 1st and 2nd tap.
    mb_dt_reset(&st);
    CHECK(mb_dt_on_mods(&st, MB_DT_CTRL, MB_DT_CTRL, 2000) == 0);
    CHECK(mb_dt_on_mods(&st, MB_DT_CTRL, 0, 2060) == 0);
    mb_dt_cancel(&st);
    CHECK(mb_dt_on_mods(&st, MB_DT_CTRL, MB_DT_CTRL, 2150) == 0);
    CHECK(mb_dt_on_mods(&st, MB_DT_CTRL, 0, 2200) == 0);  // must NOT fire (was fresh 1st tap)
    // Following tap within window completes the new pair and fires.
    CHECK(mb_dt_on_mods(&st, MB_DT_CTRL, MB_DT_CTRL, 2320) == 0);
    CHECK(mb_dt_on_mods(&st, MB_DT_CTRL, 0, 2380) == 1);

    // Intervening keydown while modifier is held (e.g. Cmd+C) cancels cleanly.
    mb_dt_reset(&st);
    CHECK(mb_dt_on_mods(&st, MB_DT_META, MB_DT_META, 3000) == 0);
    CHECK(mb_dt_on_mods(&st, MB_DT_META, 0, 3050) == 0);
    CHECK(mb_dt_on_mods(&st, MB_DT_META, MB_DT_META, 3150) == 0);
    mb_dt_cancel(&st);  // 'C' pressed while Cmd held
    CHECK(mb_dt_on_mods(&st, MB_DT_META, 0, 3220) == 0);

    // Intervening second modifier (e.g. Cmd+Shift or Windows AltGr Ctrl+Alt) cancels and releasing one
    // while the other remains held does NOT arm a fresh tap.
    mb_dt_reset(&st);
    CHECK(mb_dt_on_mods(&st, MB_DT_CTRL, MB_DT_CTRL, 4000) == 0);
    CHECK(mb_dt_on_mods(&st, MB_DT_CTRL, MB_DT_CTRL | MB_DT_ALT, 4020) == 0);
    CHECK(mb_dt_on_mods(&st, MB_DT_CTRL, MB_DT_CTRL, 4080) == 0);
    CHECK(mb_dt_on_mods(&st, MB_DT_CTRL, 0, 4120) == 0);
    CHECK(mb_dt_on_mods(&st, MB_DT_CTRL, MB_DT_CTRL, 4200) == 0);
    CHECK(mb_dt_on_mods(&st, MB_DT_CTRL, 0, 4260) == 0);  // only 1 clean tap so far

    // Expired gap (>400ms) rolls over into a fresh 1st tap, so the next tap fires.
    mb_dt_reset(&st);
    CHECK(mb_dt_on_mods(&st, MB_DT_SHIFT, MB_DT_SHIFT, 5000) == 0);
    CHECK(mb_dt_on_mods(&st, MB_DT_SHIFT, 0, 5050) == 0);
    CHECK(mb_dt_on_mods(&st, MB_DT_SHIFT, MB_DT_SHIFT, 5600) == 0);  // 550ms > 400ms
    CHECK(mb_dt_on_mods(&st, MB_DT_SHIFT, 0, 5660) == 0);
    CHECK(mb_dt_on_mods(&st, MB_DT_SHIFT, MB_DT_SHIFT, 5800) == 0);
    CHECK(mb_dt_on_mods(&st, MB_DT_SHIFT, 0, 5860) == 1);

    // Long hold (>400ms) on either 1st or 2nd tap does not fire.
    mb_dt_reset(&st);
    CHECK(mb_dt_on_mods(&st, MB_DT_ALT, MB_DT_ALT, 6000) == 0);
    CHECK(mb_dt_on_mods(&st, MB_DT_ALT, 0, 6500) == 0);  // held 500ms
    CHECK(mb_dt_on_mods(&st, MB_DT_ALT, MB_DT_ALT, 6600) == 0);
    CHECK(mb_dt_on_mods(&st, MB_DT_ALT, 0, 6650) == 0);
    CHECK(mb_dt_on_mods(&st, MB_DT_ALT, MB_DT_ALT, 6750) == 0);
    CHECK(mb_dt_on_mods(&st, MB_DT_ALT, 0, 7250) == 0);  // 2nd tap held 500ms
  }

  // 3c. Windows dedicated-hook-thread pure-C tracker: DWORD wrap-safe clock, physical L/R modifier bits,
  //     AltGr (LControl + RMenu) suppression, 5s idle UAC self-heal, and multi-slot dispatch.
  {
#ifdef _WIN32
    CHECK(mb_dt_win_vk_bit(VK_LWIN) == 0 && mb_dt_win_vk_bit(VK_RWIN) == 1);
    CHECK(mb_dt_win_vk_bit(VK_LCONTROL) == 2 && mb_dt_win_vk_bit(VK_RCONTROL) == 3);
    CHECK(mb_dt_win_vk_bit(VK_LMENU) == 4 && mb_dt_win_vk_bit(VK_RMENU) == 5);
    CHECK(mb_dt_win_vk_bit(VK_LSHIFT) == 6 && mb_dt_win_vk_bit(VK_RSHIFT) == 7);
    CHECK(mb_dt_win_vk_bit(VK_CONTROL) == 2 && mb_dt_win_vk_bit(VK_MENU) == 4 && mb_dt_win_vk_bit(VK_SHIFT) == 6);
#endif
    mb_dt_win_tracker tr;
    mb_dt_win_tracker_reset(&tr, 0);
    mb_dt_slot slots[2];
    memset(slots, 0, sizeof slots);
    slots[0].used = 1; slots[0].num_id = 101; slots[0].dt_mask = MB_DT_CTRL;
    slots[1].used = 1; slots[1].num_id = 102; slots[1].dt_mask = MB_DT_SHIFT;
    int fired[2];

    // DWORD rollover across 0xFFFFFFFF -> 0x00000050 still fires DoubleCtrl cleanly.
    uint64_t t0 = mb_dt_clock32_advance(&tr.clk, 0xFFFFFF90u);
    CHECK(mb_dt_win_step(&tr, 0xA2u, 1, 0, t0, 0, 0, slots, 2, fired, 2) == 0);
    uint64_t t1 = mb_dt_clock32_advance(&tr.clk, 0xFFFFFFC0u);
    CHECK(mb_dt_win_step(&tr, 0xA2u, 0, 1, t1, 0, 0, slots, 2, fired, 2) == 0);
    uint64_t t2 = mb_dt_clock32_advance(&tr.clk, 0x00000010u);
    CHECK(mb_dt_win_step(&tr, 0xA3u, 1, 0, t2, 0, 0, slots, 2, fired, 2) == 0);  // RControl as 2nd tap
    uint64_t t3 = mb_dt_clock32_advance(&tr.clk, 0x00000040u);
    CHECK(mb_dt_win_step(&tr, 0xA3u, 0, 1, t3, 0, 0, slots, 2, fired, 2) == 1 && fired[0] == 101);

    // AltGr synthetic LControl + RMenu does not fire DoubleCtrl.
    uint64_t a0 = mb_dt_clock32_advance(&tr.clk, 0x00000500u);
    CHECK(mb_dt_win_step(&tr, 0xA2u, 1, 0, a0, 0, 0, slots, 2, fired, 2) == 0);
    uint64_t a1 = mb_dt_clock32_advance(&tr.clk, 0x00000505u);
    CHECK(mb_dt_win_step(&tr, 0xA5u, 1, 0, a1, 0, 0, slots, 2, fired, 2) == 0);
    uint64_t a2 = mb_dt_clock32_advance(&tr.clk, 0x00000540u);
    CHECK(mb_dt_win_step(&tr, 0xA5u, 0, 1, a2, 0, 0, slots, 2, fired, 2) == 0);
    uint64_t a3 = mb_dt_clock32_advance(&tr.clk, 0x00000545u);
    CHECK(mb_dt_win_step(&tr, 0xA2u, 0, 1, a3, 0, 0, slots, 2, fired, 2) == 0);
    uint64_t a4 = mb_dt_clock32_advance(&tr.clk, 0x000005A0u);
    CHECK(mb_dt_win_step(&tr, 0xA2u, 1, 0, a4, 0, 0, slots, 2, fired, 2) == 0);
    uint64_t a5 = mb_dt_clock32_advance(&tr.clk, 0x000005E0u);
    CHECK(mb_dt_win_step(&tr, 0xA2u, 0, 1, a5, 0, 0, slots, 2, fired, 2) == 0);

    // Stuck Shift bit after a UAC-dropped key-up self-heals after >5000ms idle and lets DoubleCtrl succeed.
    uint64_t s0 = mb_dt_clock32_advance(&tr.clk, 0x00000700u);
    CHECK(mb_dt_win_step(&tr, 0xA0u, 1, 0, s0, 0, 0, slots, 2, fired, 2) == 0);  // LShift down, key-up dropped!
    CHECK(tr.phys_bits == (1u << 6));
    uint64_t h0 = mb_dt_clock32_advance(&tr.clk, 0x00002000u);  // +6400ms > 5000ms
    CHECK(mb_dt_win_needs_resync(&tr, 1, h0) == 1);
    CHECK(mb_dt_win_step(&tr, 0xA2u, 1, 0, h0, 1, 0u, slots, 2, fired, 2) == 0);
    CHECK(tr.phys_bits == (1u << 2));
    uint64_t h1 = mb_dt_clock32_advance(&tr.clk, 0x00002040u);
    CHECK(mb_dt_win_step(&tr, 0xA2u, 0, 1, h1, 0, 0, slots, 2, fired, 2) == 0);
    uint64_t h2 = mb_dt_clock32_advance(&tr.clk, 0x000020C0u);
    CHECK(mb_dt_win_step(&tr, 0xA2u, 1, 0, h2, 0, 0, slots, 2, fired, 2) == 0);
    uint64_t h3 = mb_dt_clock32_advance(&tr.clk, 0x00002100u);
    CHECK(mb_dt_win_step(&tr, 0xA2u, 0, 1, h3, 0, 0, slots, 2, fired, 2) == 1 && fired[0] == 101);

    // Non-modifier keydown and mouse cancel helper reset in-flight state cleanly.
    uint64_t c0 = mb_dt_clock32_advance(&tr.clk, 0x00002200u);
    CHECK(mb_dt_win_step(&tr, 0xA0u, 1, 0, c0, 0, 0, slots, 2, fired, 2) == 0);
    uint64_t c1 = mb_dt_clock32_advance(&tr.clk, 0x00002230u);
    CHECK(mb_dt_win_step(&tr, 0xA0u, 0, 1, c1, 0, 0, slots, 2, fired, 2) == 0);
    uint64_t c2 = mb_dt_clock32_advance(&tr.clk, 0x00002260u);
    CHECK(mb_dt_win_step(&tr, 'A', 1, 0, c2, 0, 0, slots, 2, fired, 2) == 0);
    uint64_t c3 = mb_dt_clock32_advance(&tr.clk, 0x000022A0u);
    CHECK(mb_dt_win_step(&tr, 0xA0u, 1, 0, c3, 0, 0, slots, 2, fired, 2) == 0);
    uint64_t c4 = mb_dt_clock32_advance(&tr.clk, 0x000022D0u);
    CHECK(mb_dt_win_step(&tr, 0xA0u, 0, 1, c4, 0, 0, slots, 2, fired, 2) == 0);
    mb_dt_win_cancel_slots(slots, 2);
    CHECK(slots[1].dt.phase == 0);
  }

  // 4. Single-instance env flag predicates (INVAR_NO_SINGLE_INSTANCE / INVAR_SINGLE_INSTANCE).
  CHECK(mb_single_instance_disabled_str(NULL) == 0);
  CHECK(mb_single_instance_disabled_str("") == 0);
  CHECK(mb_single_instance_disabled_str("0") == 0);
  CHECK(mb_single_instance_disabled_str("false") == 0);
  CHECK(mb_single_instance_disabled_str("FALSE") == 0);
  CHECK(mb_single_instance_disabled_str("False") == 0);
  CHECK(mb_single_instance_disabled_str("no") == 0);
  CHECK(mb_single_instance_disabled_str("NO") == 0);
  CHECK(mb_single_instance_disabled_str("off") == 0);
  CHECK(mb_single_instance_disabled_str("OFF") == 0);
  CHECK(mb_single_instance_disabled_str("1") == 1);
  CHECK(mb_single_instance_disabled_str("true") == 1);
  CHECK(mb_single_instance_disabled_str("yes") == 1);
  CHECK(mb_single_instance_disabled_str("01") == 1);

  CHECK(mb_single_instance_deferred_str(NULL) == 0);
  CHECK(mb_single_instance_deferred_str("") == 0);
  CHECK(mb_single_instance_deferred_str("startup") == 0);
  CHECK(mb_single_instance_deferred_str("gui") == 1);
  CHECK(mb_single_instance_deferred_str("GUI") == 1);
  CHECK(mb_single_instance_deferred_str("Gui") == 1);

#ifdef _WIN32
  CHECK(mb_single_instance_disabled_w(NULL) == 0);
  CHECK(mb_single_instance_disabled_w(L"") == 0);
  CHECK(mb_single_instance_disabled_w(L"0") == 0);
  CHECK(mb_single_instance_disabled_w(L"false") == 0);
  CHECK(mb_single_instance_disabled_w(L"FALSE") == 0);
  CHECK(mb_single_instance_disabled_w(L"no") == 0);
  CHECK(mb_single_instance_disabled_w(L"NO") == 0);
  CHECK(mb_single_instance_disabled_w(L"off") == 0);
  CHECK(mb_single_instance_disabled_w(L"OFF") == 0);
  CHECK(mb_single_instance_disabled_w(L"1") == 1);
  CHECK(mb_single_instance_disabled_w(L"true") == 1);

  CHECK(mb_single_instance_deferred_w(NULL) == 0);
  CHECK(mb_single_instance_deferred_w(L"") == 0);
  CHECK(mb_single_instance_deferred_w(L"startup") == 0);
  CHECK(mb_single_instance_deferred_w(L"gui") == 1);
  CHECK(mb_single_instance_deferred_w(L"GUI") == 1);

  // Verify Win32 SDK extended-style constants match win_backdrop.h literals.
  CHECK(MB_WIN_EX_TOPMOST == (uint32_t)WS_EX_TOPMOST);
  CHECK(MB_WIN_EX_TRANSPARENT == (uint32_t)WS_EX_TRANSPARENT);
  CHECK(MB_WIN_EX_TOOLWINDOW == (uint32_t)WS_EX_TOOLWINDOW);
  CHECK(MB_WIN_EX_LAYERED == (uint32_t)WS_EX_LAYERED);
#ifdef WS_EX_NOREDIRECTIONBITMAP
  CHECK(MB_WIN_EX_NOREDIRECTIONBITMAP == (uint32_t)WS_EX_NOREDIRECTIONBITMAP);
#endif
#endif

  // 4. Windows 11 22H2+ DWM system backdrop policy (win_backdrop.h).
  CHECK(mb_win_backdrop_build_supported(10u, 19045u, 0) == 0);
  CHECK(mb_win_backdrop_build_supported(10u, 22000u, 0) == 0);
  CHECK(mb_win_backdrop_build_supported(10u, 22620u, 0) == 0);
  CHECK(mb_win_backdrop_build_supported(10u, 22621u, 0) == 1);
  CHECK(mb_win_backdrop_build_supported(10u, 26100u, 0) == 1);
  CHECK(mb_win_backdrop_build_supported(11u, 1u, 0) == 1);
  CHECK(mb_win_backdrop_build_supported(10u, 22621u, 1) == 0);

  CHECK(mb_win_backdrop_dwm_type(0) == MB_DWMSBT_NONE);
  CHECK(mb_win_backdrop_dwm_type(-1) == MB_DWMSBT_NONE);
  CHECK(mb_win_backdrop_dwm_type(6) == MB_DWMSBT_NONE);
  CHECK(mb_win_backdrop_dwm_type(1) == MB_DWMSBT_TRANSIENTWINDOW);
  CHECK(mb_win_backdrop_dwm_type(2) == MB_DWMSBT_TRANSIENTWINDOW);
  CHECK(mb_win_backdrop_dwm_type(3) == MB_DWMSBT_MAINWINDOW);
  CHECK(mb_win_backdrop_dwm_type(4) == MB_DWMSBT_TABBEDWINDOW);
  CHECK(mb_win_backdrop_dwm_type(5) == MB_DWMSBT_TRANSIENTWINDOW);

  // Main and normal secondary windows on Win11 22H2+ opt into WS_EX_NOREDIRECTIONBITMAP so DWM
  // backdrop composites without DwmExtendFrameIntoClientArea({-1}) ghost caption buttons.
  CHECK(mb_win_toplevel_ex_style(0, 0, 1) == MB_WIN_EX_NOREDIRECTIONBITMAP);
  CHECK(mb_win_toplevel_ex_style(0, 0, 0) == 0u);
  CHECK(mb_win_toplevel_ex_style(0, 1, 0) == (MB_WIN_EX_NOREDIRECTIONBITMAP | MB_WIN_EX_TOOLWINDOW));
  CHECK(mb_win_toplevel_ex_style(0, 1, 1) == (MB_WIN_EX_NOREDIRECTIONBITMAP | MB_WIN_EX_TOOLWINDOW));
  CHECK(mb_win_toplevel_ex_style(1, 0, 1) == (MB_WIN_EX_TOOLWINDOW | MB_WIN_EX_TOPMOST));
  CHECK(mb_win_toplevel_ex_style(1, 1, 1) == (MB_WIN_EX_TOOLWINDOW | MB_WIN_EX_TOPMOST | MB_WIN_EX_NOREDIRECTIONBITMAP));

  // WS_EX_NOREDIRECTIONBITMAP windows always keep DWM frame margin at 0 (no ghost caption buttons).
  CHECK(mb_win_backdrop_frame_margin(1, 1) == 0);
  CHECK(mb_win_backdrop_frame_margin(1, 0) == 0);
  // Legacy GDI-redirected fallback still extends -1 when active and resets to 0 when cleared.
  CHECK(mb_win_backdrop_frame_margin(0, 1) == -1);
  CHECK(mb_win_backdrop_frame_margin(0, 0) == 0);

  // 4b. Rounded borderless floating panels (win_backdrop.h): two clipped visuals.
  {
    double nan_v = NAN, inf_v = INFINITY;
    CHECK(mb_win_corner_radius_norm(8.0) == 8.0);
    CHECK(mb_win_corner_radius_norm(0.0) == 0.0);
    CHECK(mb_win_corner_radius_norm(-3.0) == 0.0);
    CHECK(mb_win_corner_radius_norm(nan_v) == 0.0);
    CHECK(mb_win_corner_radius_norm(inf_v) == 0.0);
    CHECK(mb_win_corner_radius_norm(-inf_v) == 0.0);
    CHECK(mb_win_rounded_frameless(1, 0, 8.0) == 1 && mb_win_rounded_frameless(0, 1, 2.0) == 1);
    CHECK(mb_win_rounded_frameless(0, 0, 8.0) == 0 && mb_win_rounded_frameless(1, 1, 0.0) == 0);
    CHECK(mb_win_rounded_frameless(1, 0, nan_v) == 0);
    CHECK(mb_win_toplevel_ex_style_rounded(1, 0, 0, 1, 8.0) ==
          (MB_WIN_EX_TOOLWINDOW | MB_WIN_EX_TOPMOST | MB_WIN_EX_NOREDIRECTIONBITMAP));
    CHECK(mb_win_toplevel_ex_style_rounded(1, 0, 1, 1, 8.0) ==
          (MB_WIN_EX_TOOLWINDOW | MB_WIN_EX_TOPMOST | MB_WIN_EX_NOREDIRECTIONBITMAP));
    CHECK(mb_win_toplevel_ex_style_rounded(0, 1, 0, 1, 4.0) == MB_WIN_EX_NOREDIRECTIONBITMAP);
    CHECK(mb_win_toplevel_ex_style_rounded(0, 1, 1, 1, 4.0) == (MB_WIN_EX_NOREDIRECTIONBITMAP | MB_WIN_EX_TOOLWINDOW));
    CHECK(mb_win_toplevel_ex_style_rounded(1, 0, 0, 0, 8.0) ==
          (MB_WIN_EX_TOOLWINDOW | MB_WIN_EX_TOPMOST | MB_WIN_EX_NOREDIRECTIONBITMAP));
    CHECK(mb_win_toplevel_ex_style_rounded(0, 1, 0, 0, 8.0) == MB_WIN_EX_NOREDIRECTIONBITMAP);
    for (int panel = 0; panel < 2; panel++)
      for (int clear = 0; clear < 2; clear++)
        for (int sup = 0; sup < 2; sup++)
          CHECK(mb_win_toplevel_ex_style_rounded(panel, 0, clear, sup, 0.0) == mb_win_toplevel_ex_style(panel, clear, sup));
    for (int clear = 0; clear < 2; clear++) {
      for (int supported = 0; supported < 2; supported++) {
        CHECK(mb_win_backdrop_mode(clear, 1, 12.25, 1, supported) == (supported ? 2 : 0));
        CHECK(mb_win_backdrop_mode(clear, 1, 12.25, 0, supported) == 0);
        CHECK(mb_win_backdrop_mode(clear, 0, 0.0, 0, supported) == 0);
        CHECK(mb_win_backdrop_mode(clear, 0, 12.25, 1, supported) == (!clear && supported));
        CHECK(mb_win_backdrop_mode(clear, 1, 0.0, 1, supported) == (!clear && supported));
        CHECK(mb_win_backdrop_mode(clear, 1, nan_v, 1, supported) == (!clear && supported));
      }
    }
    // The material through a device loss and a setting change: taken off with the app's kind kept, put back once it
    // can show, never brought back after the app cleared it.
    for (int want = 0; want <= 5; want++)
      for (int active = 0; active <= 5; active++)
        for (int available = 0; available < 2; available++) {
          int act = mb_win_backdrop_resync(want, active, available);
          CHECK(act == (active && !available ? -1 : (!active && want && available ? 1 : 0)));
        }
    {
      int want = 2, active = 2, composed = 1, supported = 1;
      int act = mb_win_backdrop_resync(want, active, composed && supported);
      CHECK(act == 0);
      composed = 0;  // device lost
      act = mb_win_backdrop_resync(want, active, composed && supported);
      CHECK(act == -1);
      active = 0;
      CHECK(mb_win_backdrop_resync(want, active, composed && supported) == 0);  // stays off while lost
      composed = 1;  // device back
      act = mb_win_backdrop_resync(want, active, composed && supported);
      CHECK(act == 1);
      active = want;
      supported = 0;  // transparency effects turned off, a remote session, battery saver
      CHECK(mb_win_backdrop_resync(want, active, composed && supported) == -1);
      active = 0;
      supported = 1;
      CHECK(mb_win_backdrop_resync(want, active, composed && supported) == 1);
      want = 0;  // the app cleared it (set_window_backdrop(0)), the material taken off with it
      active = 0;
      composed = 0;
      CHECK(mb_win_backdrop_resync(want, active, composed && supported) == 0);
      composed = 1;
      CHECK(mb_win_backdrop_resync(want, active, composed && supported) == 0);
    }
    CHECK(mb_win_corner_reported(22000, 0, 0, 0, 0.0, 0) == 8.0);
    CHECK(mb_win_corner_reported(26100, 0, 0, 0, 12.25, 1) == 8.0);
    CHECK(mb_win_corner_reported(21999, 0, 0, 0, 0.0, 1) == 0.0);
    CHECK(mb_win_corner_reported(19045, 1, 0, 0, 12.25, 1) == 12.25);
    CHECK(mb_win_corner_reported(26100, 1, 0, 0, 3.5, 1) == 3.5);
    CHECK(mb_win_corner_reported(26100, 1, 0, 0, 12.25, 0) == 0.0);
    CHECK(mb_win_corner_reported(26100, 1, 0, 0, inf_v, 1) == 0.0);
    CHECK(mb_win_corner_reported(26100, 1, 0, 0, 0.0, 1) == 0.0);
    for (int frameless = 0; frameless < 2; frameless++) {
      CHECK(mb_win_corner_reported(26100, frameless, 1, 0, 12.25, 1) == 0.0);
      CHECK(mb_win_corner_reported(26100, frameless, 0, 1, 12.25, 1) == 0.0);
    }
    // Clipped HostBackdropBrush rectangle validation, action state machine, and eligibility (win_backdrop.h).
    CHECK(mb_win_backdrop_rect_kind(8.0, 8.0, 200.0, 140.0) == 1);
    CHECK(mb_win_backdrop_rect_kind(0.0, 0.0, 0.0, 140.0) == 0);
    CHECK(mb_win_backdrop_rect_kind(0.0, 0.0, 200.0, -1.0) == 0);
    CHECK(mb_win_backdrop_rect_kind(nan_v, 0.0, 200.0, 140.0) == -1);
    CHECK(mb_win_backdrop_rect_kind(0.0, 0.0, inf_v, 140.0) == -1);
    CHECK(mb_win_backdrop_rect_kind(nan_v, 0.0, 0.0, 0.0) == -1);
    CHECK(mb_win_backdrop_rect_kind(0.0, -inf_v, 200.0, 140.0) == -1);
    CHECK(mb_win_backdrop_rect_kind(0.0, 0.0, 200.0, nan_v) == -1);
    CHECK(mb_win_backdrop_rect_valid(8.0, 8.0, 200.0, 140.0) == 1);
    CHECK(mb_win_backdrop_rect_valid(0.0, 0.0, 0.0, 140.0) == 0);
    CHECK(mb_win_backdrop_rect_valid(0.0, 0.0, 200.0, -1.0) == 0);
    CHECK(mb_win_backdrop_rect_valid(nan_v, 0.0, 200.0, 140.0) == 0);
    CHECK(mb_win_backdrop_rect_valid(0.0, 0.0, inf_v, 140.0) == 0);
    CHECK(mb_win_backdrop_rect_allowed(1, 0, 1, 1, 1, 1, 1) == 1);  // embedded clear child HWND with opted-in root
    CHECK(mb_win_backdrop_rect_allowed(1, 0, 1, 1, 1, 1, 0) == 0);  // embedded child missing root HWND
    CHECK(mb_win_backdrop_rect_allowed(1, 1, 1, 1, 1, 1, 1) == 0);  // offscreen texture surface has no HWND
    CHECK(mb_win_backdrop_rect_allowed(1, 0, 0, 1, 1, 1, 1) == 0);  // opaque surface rejected
    CHECK(mb_win_backdrop_rect_allowed(1, 0, 1, 0, 1, 1, 1) == 0);  // non-composed surface rejected
    CHECK(mb_win_backdrop_rect_allowed(1, 0, 1, 1, 0, 1, 1) == 0);  // transparency off / software GPU / RDP
    CHECK(mb_win_backdrop_rect_allowed(1, 0, 1, 1, 1, 0, 1) == 0);  // root rejected DWMWA_USE_HOSTBACKDROPBRUSH
    CHECK(mb_win_backdrop_rect_allowed(0, 0, 1, 1, 1, 1, 0) == 1);  // standalone clear window opted into host brush
    // Standalone clear top-level windows opt into DWMWA_USE_HOSTBACKDROPBRUSH even without an outer cornerRadius.
    CHECK(mb_win_wants_host_brush(1, 0, 1, 1, 1, 0.0) == 1);
    CHECK(mb_win_wants_host_brush(0, 1, 1, 1, 1, 0.0) == 1);
    CHECK(mb_win_wants_host_brush(0, 0, 1, 1, 1, 0.0) == 1);
    CHECK(mb_win_wants_host_brush(1, 0, 0, 1, 1, 12.0) == 1);
    CHECK(mb_win_wants_host_brush(0, 0, 0, 1, 1, 0.0) == 0);
    CHECK(mb_win_wants_host_brush(1, 0, 0, 1, 1, 0.0) == 0);
    CHECK(mb_win_wants_host_brush(1, 0, 1, 0, 1, 0.0) == 0);
    CHECK(mb_win_wants_host_brush(1, 0, 1, 1, 0, 0.0) == 0);
    // keepWarm panels retain clipped lower-target backdrop across ordinary hides, releasing on minimize or suspend.
    CHECK(mb_win_backdrop_rect_should_release_on_hide(1, 1, 0, 0, 0, 0) == 1);
    CHECK(mb_win_backdrop_rect_should_release_on_hide(1, 1, 0, 1, 0, 0) == 0);
    CHECK(mb_win_backdrop_rect_should_release_on_hide(1, 1, 0, 1, 1, 0) == 1);
    CHECK(mb_win_backdrop_rect_should_release_on_hide(1, 1, 0, 1, 0, 1) == 1);
    CHECK(mb_win_backdrop_rect_should_release_on_hide(1, 1, 2, 0, 0, 0) == 0);
    CHECK(mb_win_backdrop_rect_should_release_on_hide(0, 1, 0, 0, 0, 0) == 0);
    // Effective visibility, minimize, suspend, and empty-client gating keep the request while releasing the target.
    CHECK(mb_win_backdrop_rect_action(1, 1, 1, 0, 0, 240, 180) == 1);   // visible and ready: attach/update
    CHECK(mb_win_backdrop_rect_action(1, 1, 0, 0, 0, 240, 180) == 0);   // hidden or ancestor-hidden: release, keep req
    CHECK(mb_win_backdrop_rect_action(1, 1, 1, 1, 0, 240, 180) == 0);   // root minimized: release, keep req
    CHECK(mb_win_backdrop_rect_action(1, 1, 1, 0, 1, 240, 180) == 0);   // display off / session locked: release, keep
    CHECK(mb_win_backdrop_rect_action(1, 1, 1, 0, 0, 0, 180) == 0);     // zero client width: release, keep req
    CHECK(mb_win_backdrop_rect_action(1, 1, 1, 0, 0, 240, 0) == 0);     // zero client height: release, keep req
    CHECK(mb_win_backdrop_rect_action(1, 0, 1, 0, 0, 240, 180) == -1);  // unsupported/disallowed: release and fail
    CHECK(mb_win_backdrop_rect_action(0, 1, 1, 0, 0, 240, 180) == -1);  // request cleared: release
    // Opaque rounded standalone panel supports mode-2 window backdrop while rejecting clipped backdrop_rect.
    CHECK(mb_win_backdrop_mode(0, 1, 12.0, 1, 1) == 2);
    CHECK(mb_win_backdrop_rect_allowed(0, 0, 0, 1, 1, 1, 0) == 0);
    // Scaled single-precision range guard rejects double->float overflow before touching DComp.
    CHECK(mb_win_backdrop_rect_scaled_valid(8.0, 8.0, 200.0, 140.0, 12.0, 1.5) == 1);
    CHECK(mb_win_backdrop_rect_scaled_valid(1e100, 0.0, 100.0, 100.0, 8.0, 1.0) == 0);
    CHECK(mb_win_backdrop_rect_scaled_valid(0.0, 0.0, 1e38, 100.0, 8.0, 10.0) == 0);
    CHECK(mb_win_backdrop_rect_scaled_valid(8.0, 8.0, 200.0, 140.0, 1e100, 1.0) == 0);
    CHECK(mb_win_backdrop_rect_scaled_valid(8.0, 8.0, 200.0, 140.0, 12.0, 0.0) == 0);
    CHECK(mb_win_backdrop_rect_scaled_valid(8.0, 8.0, 200.0, 140.0, 12.0, nan_v) == 0);
  }

  // 4c. The outside of rounded corners passes clicks through (hit_rects.h mb_hit_region_takes).
  {
    // 200 x 100 points, radius 8: corners' outside out, the arc's inside and the straight edges in
    CHECK(mb_hit_round_rect_contains(0.5, 0.5, 200.0, 100.0, 8.0) == 0);
    CHECK(mb_hit_round_rect_contains(2.0, 2.0, 200.0, 100.0, 8.0) == 0);
    CHECK(mb_hit_round_rect_contains(3.0, 3.0, 200.0, 100.0, 8.0) == 1);
    CHECK(mb_hit_round_rect_contains(199.5, 0.5, 200.0, 100.0, 8.0) == 0);
    CHECK(mb_hit_round_rect_contains(0.5, 99.5, 200.0, 100.0, 8.0) == 0);
    CHECK(mb_hit_round_rect_contains(199.5, 99.5, 200.0, 100.0, 8.0) == 0);
    CHECK(mb_hit_round_rect_contains(100.0, 0.5, 200.0, 100.0, 8.0) == 1);
    CHECK(mb_hit_round_rect_contains(0.5, 50.0, 200.0, 100.0, 8.0) == 1);
    CHECK(mb_hit_round_rect_contains(8.0, 0.5, 200.0, 100.0, 8.0) == 1);
    CHECK(mb_hit_round_rect_contains(-0.5, 50.0, 200.0, 100.0, 8.0) == 0);
    CHECK(mb_hit_round_rect_contains(200.0, 50.0, 200.0, 100.0, 8.0) == 0);
    CHECK(mb_hit_round_rect_contains(0.5, 0.5, 200.0, 100.0, 0.0) == 1);
    CHECK(mb_hit_round_rect_contains(NAN, 0.5, 200.0, 100.0, 8.0) == 0);
    // a radius past half the shorter side is taken to it (a capsule)
    CHECK(mb_hit_round_rect_contains(10.0, 10.0, 40.0, 20.0, 80.0) == 1);
    CHECK(mb_hit_round_rect_contains(1.0, 1.0, 40.0, 20.0, 80.0) == 0);
    MbHitRects hr;
    memset(&hr, 0, sizeof hr);
    // no click regions: off the window counts as taken (no style churn), the corners' outside alone passes through
    CHECK(mb_hit_region_takes(&hr, 8.0, -20.0, -20.0, 0.5, 200.0, 100.0) == 1);
    CHECK(mb_hit_region_takes(&hr, 8.0, 0.0, 0.0, 0.5, 200.0, 100.0) == 0);
    CHECK(mb_hit_region_takes(&hr, 8.0, 199.0, 99.0, 0.5, 200.0, 100.0) == 0);
    CHECK(mb_hit_region_takes(&hr, 8.0, 100.0, 0.0, 0.5, 200.0, 100.0) == 1);
    CHECK(mb_hit_region_takes(&hr, 0.0, 0.0, 0.0, 0.5, 200.0, 100.0) == 1);
    // The pixel centred just inside the arc and its preceding neighbour at 144 and 192 DPI.
    for (int dpi = 144; dpi <= 192; dpi += 48) {
      double k = dpi / 96.0, half_px = 0.5 / k;
      double first = dpi == 144 ? 5.0 : 7.0;
      double x = first / k, prev = (first - 1.0) / k;
      CHECK(mb_hit_region_takes(&hr, 12.0, x, x, half_px, 200.0, 100.0));
      CHECK(!mb_hit_region_takes(&hr, 12.0, prev, prev, half_px, 200.0, 100.0));
      double sample[4] = {x + half_px * 0.5, x + half_px * 0.5, half_px, half_px};
      CHECK(mb_hit_rects_set(&hr, sample, 1));
      CHECK(mb_hit_region_takes(&hr, 12.0, x, x, half_px, 200.0, 100.0));
      CHECK(!mb_hit_region_takes(&hr, 12.0, x + 1.0 / k, x, half_px, 200.0, 100.0));
      mb_hit_rects_free(&hr);
    }
    // with click regions: their intersection with the rounded shape; off them passes through as before
    double rect[4] = {0.0, 0.0, 200.0, 50.0};
    CHECK(mb_hit_rects_set(&hr, rect, 1) == 1 && hr.active == 1);
    CHECK(mb_hit_region_takes(&hr, 8.0, 0.0, 0.0, 0.5, 200.0, 100.0) == 0);
    CHECK(mb_hit_region_takes(&hr, 8.0, 100.0, 10.0, 0.5, 200.0, 100.0) == 1);
    CHECK(mb_hit_region_takes(&hr, 8.0, 100.0, 70.0, 0.5, 200.0, 100.0) == 0);
    CHECK(mb_hit_region_takes(&hr, 8.0, -20.0, -20.0, 0.5, 200.0, 100.0) == 0);
    CHECK(mb_hit_region_takes(&hr, 0.0, 0.0, 0.0, 0.5, 200.0, 100.0) == 1);
    mb_hit_rects_free(&hr);
  }

  // 5. Win32 click-through (ignoresMouseEvents) extended-style state machine (win_backdrop.h).
  {
    // DirectComposition / WS_EX_NOREDIRECTIONBITMAP window: adds WS_EX_LAYERED | WS_EX_TRANSPARENT, never requests LWA.
    int owned = 0, need_lwa = -1;
    uint32_t ex = MB_WIN_EX_NOREDIRECTIONBITMAP | MB_WIN_EX_TOOLWINDOW;
    ex = mb_win_ignores_mouse_ex_style(ex, 1, &owned, 1, &need_lwa);
    CHECK(ex == (MB_WIN_EX_NOREDIRECTIONBITMAP | MB_WIN_EX_TOOLWINDOW | MB_WIN_EX_LAYERED | MB_WIN_EX_TRANSPARENT));
    CHECK(owned == 1 && need_lwa == 0);
    // Idempotent second enable.
    ex = mb_win_ignores_mouse_ex_style(ex, 1, &owned, 1, &need_lwa);
    CHECK(ex == (MB_WIN_EX_NOREDIRECTIONBITMAP | MB_WIN_EX_TOOLWINDOW | MB_WIN_EX_LAYERED | MB_WIN_EX_TRANSPARENT));
    CHECK(owned == 1 && need_lwa == 0);
    // Disable clears both WS_EX_TRANSPARENT and the WS_EX_LAYERED we added.
    ex = mb_win_ignores_mouse_ex_style(ex, 0, &owned, 1, &need_lwa);
    CHECK(ex == (MB_WIN_EX_NOREDIRECTIONBITMAP | MB_WIN_EX_TOOLWINDOW));
    CHECK(owned == 0 && need_lwa == 0);

    // GDI-redirected window (no_redir=0): adding WS_EX_LAYERED must request SetLayeredWindowAttributes(255, LWA_ALPHA).
    owned = 0;
    need_lwa = 0;
    ex = 0u;
    ex = mb_win_ignores_mouse_ex_style(ex, 1, &owned, 0, &need_lwa);
    CHECK(ex == (MB_WIN_EX_LAYERED | MB_WIN_EX_TRANSPARENT));
    CHECK(owned == 1 && need_lwa == 1);
    // Repeated enable does not re-trigger LWA.
    ex = mb_win_ignores_mouse_ex_style(ex, 1, &owned, 0, &need_lwa);
    CHECK(ex == (MB_WIN_EX_LAYERED | MB_WIN_EX_TRANSPARENT));
    CHECK(owned == 1 && need_lwa == 0);
    // Disable removes owned WS_EX_LAYERED; re-enabling requests LWA again.
    ex = mb_win_ignores_mouse_ex_style(ex, 0, &owned, 0, &need_lwa);
    CHECK(ex == 0u && owned == 0 && need_lwa == 0);
    ex = mb_win_ignores_mouse_ex_style(ex, 1, &owned, 0, &need_lwa);
    CHECK(ex == (MB_WIN_EX_LAYERED | MB_WIN_EX_TRANSPARENT) && owned == 1 && need_lwa == 1);

    // Pre-existing WS_EX_LAYERED is preserved across enable/disable and never re-triggers LWA.
    owned = 0;
    need_lwa = 1;
    ex = MB_WIN_EX_LAYERED | MB_WIN_EX_TOPMOST;
    ex = mb_win_ignores_mouse_ex_style(ex, 1, &owned, 0, &need_lwa);
    CHECK(ex == (MB_WIN_EX_LAYERED | MB_WIN_EX_TOPMOST | MB_WIN_EX_TRANSPARENT));
    CHECK(owned == 0 && need_lwa == 0);
    ex = mb_win_ignores_mouse_ex_style(ex, 0, &owned, 0, &need_lwa);
    CHECK(ex == (MB_WIN_EX_LAYERED | MB_WIN_EX_TOPMOST));
    CHECK(owned == 0 && need_lwa == 0);
  }

  // 5b. Held (DWM-cloaked), closing or hidden windows pass the pointer through whatever their click regions, and take it
  // back once uncloaked or shown (win_backdrop.h mb_win_effective_ignores, win_app.c win_apply_ignores_mouse).
  {
    // each of held / closing / hidden alone forces click-through, even with the pointer inside a click region and a
    // press held (which would otherwise keep the window clickable)
    for (int which = 0; which < 3; which++) {
      int held = which == 0, closing = which == 1, hidden = which == 2;
      for (int region = 0; region < 2; region++)
        for (int inside = 0; inside < 2; inside++)
          for (int drag = 0; drag < 2; drag++)
            CHECK(mb_win_effective_ignores(0, held, closing, hidden, region, inside, drag) == 1);
      for (int no_redir = 0; no_redir < 2; no_redir++) {
        int owned = 0, need_lwa = -1;
        uint32_t base = no_redir ? MB_WIN_EX_NOREDIRECTIONBITMAP | MB_WIN_EX_TOOLWINDOW : MB_WIN_EX_TOOLWINDOW;
        uint32_t ex = mb_win_ignores_mouse_ex_style(base, mb_win_effective_ignores(0, held, closing, hidden, 1, 1, 1),
                                                    &owned, no_redir, &need_lwa);
        CHECK(ex == (base | MB_WIN_EX_LAYERED | MB_WIN_EX_TRANSPARENT));
        CHECK(owned == 1 && need_lwa == !no_redir);
        // uncloaked / shown, no click regions: WS_EX_TRANSPARENT and the WS_EX_LAYERED it added both gone
        ex = mb_win_ignores_mouse_ex_style(ex, mb_win_effective_ignores(0, 0, 0, 0, 0, 0, 0), &owned, no_redir,
                                           &need_lwa);
        CHECK(ex == base && owned == 0 && need_lwa == 0);
        // held again, then shown with click regions: the pointer inside (or a press held) takes it, outside passes it
        ex = mb_win_ignores_mouse_ex_style(ex, mb_win_effective_ignores(0, held, closing, hidden, 1, 1, 0), &owned,
                                           no_redir, &need_lwa);
        CHECK(ex == (base | MB_WIN_EX_LAYERED | MB_WIN_EX_TRANSPARENT));
        ex = mb_win_ignores_mouse_ex_style(ex, mb_win_effective_ignores(0, 0, 0, 0, 1, 1, 0), &owned, no_redir,
                                           &need_lwa);
        CHECK(ex == base && owned == 0);
        CHECK(mb_win_effective_ignores(0, 0, 0, 0, 1, 0, 0) == 1);
        CHECK(mb_win_effective_ignores(0, 0, 0, 0, 1, 0, 1) == 0);
        // a WS_EX_LAYERED it did not add is kept through hold and show
        owned = 0;
        ex = mb_win_ignores_mouse_ex_style(base | MB_WIN_EX_LAYERED,
                                           mb_win_effective_ignores(0, held, closing, hidden, 0, 0, 0), &owned,
                                           no_redir, &need_lwa);
        CHECK(ex == (base | MB_WIN_EX_LAYERED | MB_WIN_EX_TRANSPARENT) && owned == 0 && need_lwa == 0);
        ex = mb_win_ignores_mouse_ex_style(ex, mb_win_effective_ignores(0, 0, 0, 0, 0, 0, 0), &owned, no_redir,
                                           &need_lwa);
        CHECK(ex == (base | MB_WIN_EX_LAYERED) && owned == 0);
      }
    }
    // kept cloaked by the app (keep_cloaked): its held frame lets `held` go with no uncloak, the window still cloaked
    // (win_app.c win_slot_cloaked: held || cloaked) keeps passing the pointer through; once uncloaked it takes it again
    {
      int held = 2, owned = 0, need_lwa = 0;
      double retry = -1.0, paced = -1.0, margin = 0.0;
      test_cloaked = 1;
      uint32_t ex = mb_win_ignores_mouse_ex_style(MB_WIN_EX_NOREDIRECTIONBITMAP,
                                                  mb_win_effective_ignores(0, held || test_cloaked, 0, 0, 1, 1, 0),
                                                  &owned, 1, &need_lwa);
      CHECK(mb_win_held_shown_step((void *)1, &held, 1, 0.0, &retry, &paced, &margin, test_cloak_track) == 0);
      CHECK(held == 0 && test_cloaked == 1);
      CHECK(mb_win_effective_ignores(0, held || test_cloaked, 0, 0, 1, 1, 1) == 1);
      ex = mb_win_ignores_mouse_ex_style(ex, mb_win_effective_ignores(0, held || test_cloaked, 0, 0, 1, 1, 0), &owned,
                                         1, &need_lwa);
      CHECK((ex & (MB_WIN_EX_LAYERED | MB_WIN_EX_TRANSPARENT)) == (MB_WIN_EX_LAYERED | MB_WIN_EX_TRANSPARENT));
      (void)test_cloak_track(NULL, 0);
      ex = mb_win_ignores_mouse_ex_style(ex, mb_win_effective_ignores(0, held || test_cloaked, 0, 0, 1, 1, 0), &owned,
                                         1, &need_lwa);
      CHECK(ex == MB_WIN_EX_NOREDIRECTIONBITMAP && owned == 0);
      // not kept cloaked: its held frame uncloaks it, held and cloaked both let go at once
      held = 2;
      test_cloaked = 1;
      CHECK(mb_win_held_shown_step((void *)1, &held, 0, 0.0, &retry, &paced, &margin, test_cloak_track) == 1);
      CHECK(held == 0 && test_cloaked == 0);
      CHECK(mb_win_effective_ignores(0, held || test_cloaked, 0, 0, 0, 0, 0) == 0);
    }
    // none of them: as hit_rects.h's rule, explicit ignores first
    for (int e = 0; e < 2; e++)
      for (int region = 0; region < 2; region++)
        for (int inside = 0; inside < 2; inside++)
          for (int drag = 0; drag < 2; drag++)
            CHECK(mb_win_effective_ignores(e, 0, 0, 0, region, inside, drag) ==
                  mb_hit_rects_effective_ignores(e, region, inside, drag));
  }

  // 6. Display backdrop capture pure-C sizing, BGRA opaque/downscale, and in-flight cancellation (display_capture_math.h).
  {
    int32_t dw = 0, dh = 0;
    CHECK(mb_capture_fit_dims(0, 100, 0, &dw, &dh) == 0);
    CHECK(mb_capture_fit_dims(100, -1, 0, &dw, &dh) == 0);
    CHECK(mb_capture_fit_dims(100, 100, -1, &dw, &dh) == 0);
    CHECK(mb_capture_fit_dims(2560, 1440, 0, &dw, &dh) == 1 && dw == 2560 && dh == 1440);
    CHECK(mb_capture_fit_dims(2560, 1440, 1280, &dw, &dh) == 1 && dw == 1280 && dh == 720);
    CHECK(mb_capture_fit_dims(1440, 2560, 1280, &dw, &dh) == 1 && dw == 720 && dh == 1280);
    CHECK(mb_capture_fit_dims(10000, 5000, 0, &dw, &dh) == 1 && dw == 8192 && dh == 4096);
    CHECK(mb_capture_fit_dims(10000, 1, 100, &dw, &dh) == 1 && dw == 100 && dh == 1);

    // Padded-stride alpha force-opaque (simulating Win32 GDI BitBlt alpha=0).
    uint8_t padded[2 * 12];
    memset(padded, 0, sizeof padded);
    padded[0] = 10; padded[1] = 20; padded[2] = 30; padded[3] = 0;
    padded[4] = 40; padded[5] = 50; padded[6] = 60; padded[7] = 0;
    padded[12] = 70; padded[13] = 80; padded[14] = 90; padded[15] = 0;
    padded[16] = 100; padded[17] = 110; padded[18] = 120; padded[19] = 0;
    mb_capture_force_opaque_bgra(padded, 2, 2, 12);
    CHECK(padded[3] == 255 && padded[7] == 255 && padded[15] == 255 && padded[19] == 255);
    CHECK(padded[8] == 0 && padded[20] == 0);  // padding bytes untouched

    // 4x2 -> 2x1 box downscale averages 2x2 blocks and forces alpha=255.
    uint8_t src[4 * 2 * 4] = {
      // row 0: (10,20,30,0), (30,40,50,0), (100,120,140,0), (200,220,240,0)
      10, 20, 30, 0,   30, 40, 50, 0,   100, 120, 140, 0,   200, 220, 240, 0,
      // row 1: (50,60,70,0), (70,80,90,0), (100,120,140,0), (200,220,240,0)
      50, 60, 70, 0,   70, 80, 90, 0,   100, 120, 140, 0,   200, 220, 240, 0,
    };
    uint8_t dst[2 * 1 * 4] = {0};
    CHECK(mb_capture_downscale_bgra_box(src, 4, 2, 16, dst, 2, 1, 8) == 1);
    CHECK(dst[0] == 40 && dst[1] == 50 && dst[2] == 60 && dst[3] == 255);
    CHECK(dst[4] == 150 && dst[5] == 170 && dst[6] == 190 && dst[7] == 255);
    // Upscale rejected.
    CHECK(mb_capture_downscale_bgra_box(src, 4, 2, 16, dst, 5, 1, 20) == 0);

    // In-flight tracker: single live capture per layer_id, cancel-on-layer-destroy allows reuse, and 4-slot cap.
    mb_capture_inflight cap;
    mb_capture_inflight_reset(&cap);
    CHECK(mb_capture_inflight_begin(&cap, 0) == 0);
    int32_t r1 = mb_capture_inflight_begin(&cap, 4000001);
    CHECK(r1 == 1);
    // Duplicate live capture on same layer_id is rejected (busy) without wasting a second capture.
    CHECK(mb_capture_inflight_begin(&cap, 4000001) == 0);
    int32_t out_lid = 0;
    CHECK(mb_capture_inflight_finish(&cap, r1, &out_lid) == 1 && out_lid == 4000001);
    // After completion, the same layer_id can start again.
    int32_t r2 = mb_capture_inflight_begin(&cap, 4000001);
    CHECK(r2 == 2);
    // Destroy layer cancels in-flight capture and allows a fresh capture on the reused layer_id.
    mb_capture_inflight_cancel_layer(&cap, 4000001);
    int32_t r3 = mb_capture_inflight_begin(&cap, 4000001);
    CHECK(r3 == 3);
    CHECK(mb_capture_inflight_finish(&cap, r2, &out_lid) == 0 && out_lid == 4000001);  // cancelled dropped
    CHECK(mb_capture_inflight_finish(&cap, r3, &out_lid) == 1 && out_lid == 4000001);  // fresh commits

    // Backpressure: at most MB_CAPTURE_MAX_INFLIGHT (4) active slots; freeing one allows a new begin.
    CHECK(MB_CAPTURE_MAX_INFLIGHT == 4);
    int32_t ids[MB_CAPTURE_MAX_INFLIGHT];
    for (int i = 0; i < MB_CAPTURE_MAX_INFLIGHT; i++) {
      ids[i] = mb_capture_inflight_begin(&cap, 5000 + i);
      CHECK(ids[i] > 0);
    }
    CHECK(mb_capture_inflight_begin(&cap, 6000) == 0);
    CHECK(mb_capture_inflight_finish(&cap, ids[0], &out_lid) == 1 && out_lid == 5000);
    int32_t extra = mb_capture_inflight_begin(&cap, 6000);
    CHECK(extra > 0);
    for (int i = 1; i < MB_CAPTURE_MAX_INFLIGHT; i++) CHECK(mb_capture_inflight_finish(&cap, ids[i], NULL) == 1);
    CHECK(mb_capture_inflight_finish(&cap, extra, NULL) == 1);

    // Multi-monitor cursor point resolution (interior, negative-origin left monitor, stacked Cocoa y, edge clamping).
    const double rects[3 * 4] = {
      0.0, 0.0, 1920.0, 1080.0,
      1920.0, 0.0, 2560.0, 1440.0,
      -1440.0, 0.0, 1440.0, 900.0,
    };
    CHECK(mb_screen_index_for_point(100.0, 100.0, rects, 3, 0) == 0);
    CHECK(mb_screen_index_for_point(2000.0, 500.0, rects, 3, 0) == 1);
    CHECK(mb_screen_index_for_point(-500.0, 450.0, rects, 3, 0) == 2);
    CHECK(mb_screen_index_for_point(4480.0, 1440.0, rects, 3, 0) == 1);
    CHECK(mb_screen_index_for_point(-1440.0, 900.0, rects, 3, 0) == 2);
    CHECK(mb_screen_index_for_point(0.0, 0.0, NULL, 3, 0) == -1);
    CHECK(mb_screen_index_for_point(0.0, 0.0, rects, 0, 0) == -1);

    const double stacked[3 * 4] = {
      0.0, 0.0, 1920.0, 1080.0,
      0.0, 1080.0, 1920.0, 1080.0,
      0.0, -1080.0, 1920.0, 1080.0,
    };
    CHECK(mb_screen_index_for_point(100.0, 1080.0, stacked, 3, 1) == 0);
    CHECK(mb_screen_index_for_point(100.0, 1081.0, stacked, 3, 1) == 1);
    CHECK(mb_screen_index_for_point(100.0, 1.0, stacked, 3, 1) == 0);
    CHECK(mb_screen_index_for_point(100.0, 0.0, stacked, 3, 1) == 2);
  }

  CHECK(!mb_win_embed_vk_valid(0));
  CHECK(mb_win_embed_vk_valid(1));
  CHECK(mb_win_embed_vk_valid(0xFE));
  CHECK(!mb_win_embed_vk_valid(0xFF));
  CHECK(!mb_win_embed_vk_valid(0x10020u));
  CHECK(!mb_win_embed_vk_valid(UINT32_MAX));
  CHECK(mb_win_embed_sys_key(0x79, 0, 0));  // F10 without Alt
  CHECK(mb_win_embed_sys_key(0x27, 1u << 29, 0));  // Alt+Right
  CHECK(!mb_win_embed_sys_key(0x27, 1u << 29, 1));  // Ctrl+Alt+Right
  CHECK(!mb_win_embed_sys_key(0x51, 0x20100001u, 1));  // AltGr+Q
  CHECK(!mb_win_embed_sys_key(0x27, 0xC14D0001u, 0));  // extended Right key-up

  // Physical non-modifier held-key tracking (packages/host/native/non_mod_keys.h).
  {
    MBNonModKeys ks = {0};
    CHECK(mb_non_mod_keys_count(NULL) == 0);
    mb_non_mod_keys_down(NULL, 1);
    mb_non_mod_keys_up(NULL, 1);
    mb_non_mod_keys_clear(NULL);
    CHECK(mb_non_mod_keys_count(&ks) == 0);

    // key == 0 (macOS kVK_ANSI_A) must be tracked identically to non-zero keys.
    mb_non_mod_keys_down(&ks, 0);
    CHECK(mb_non_mod_keys_count(&ks) == 1);
    // Auto-repeat deduplicates.
    mb_non_mod_keys_down(&ks, 0);
    CHECK(mb_non_mod_keys_count(&ks) == 1);

    // Multi-key insert and out-of-order release.
    mb_non_mod_keys_down(&ks, 11);
    mb_non_mod_keys_down(&ks, 49);
    CHECK(mb_non_mod_keys_count(&ks) == 3);
    mb_non_mod_keys_up(&ks, 11);
    CHECK(mb_non_mod_keys_count(&ks) == 2);
    mb_non_mod_keys_up(&ks, 11);  // releasing absent key is a no-op
    CHECK(mb_non_mod_keys_count(&ks) == 2);
    mb_non_mod_keys_up(&ks, 0);
    CHECK(mb_non_mod_keys_count(&ks) == 1);
    mb_non_mod_keys_up(&ks, 49);
    CHECK(mb_non_mod_keys_count(&ks) == 0);

    // Overflow beyond MB_NON_MOD_KEYS_CAP (32) is bounded and clears cleanly.
    for (uint32_t i = 0; i < (uint32_t)(MB_NON_MOD_KEYS_CAP + 8); i++) {
      mb_non_mod_keys_down(&ks, i);
    }
    CHECK(mb_non_mod_keys_count(&ks) == MB_NON_MOD_KEYS_CAP);
    mb_non_mod_keys_clear(&ks);
    CHECK(mb_non_mod_keys_count(&ks) == 0);

    // macOS modifier keyCode classification (kVK_ANSI_A == 0 is NOT a modifier).
    CHECK(!mb_mac_keycode_is_modifier(0));
    CHECK(!mb_mac_keycode_is_modifier(49));
    for (unsigned short kc = 54; kc <= 63; kc++) {
      CHECK(mb_mac_keycode_is_modifier(kc));
    }
    CHECK(!mb_mac_keycode_is_modifier(53));
    CHECK(!mb_mac_keycode_is_modifier(64));
#ifdef __APPLE__
    CHECK(!mb_mac_keycode_is_modifier(kVK_ANSI_A));
    CHECK(mb_mac_keycode_is_modifier(kVK_Command));
    CHECK(mb_mac_keycode_is_modifier(kVK_RightCommand));
    CHECK(mb_mac_keycode_is_modifier(kVK_Shift));
    CHECK(mb_mac_keycode_is_modifier(kVK_RightShift));
    CHECK(mb_mac_keycode_is_modifier(kVK_Option));
    CHECK(mb_mac_keycode_is_modifier(kVK_RightOption));
    CHECK(mb_mac_keycode_is_modifier(kVK_Control));
    CHECK(mb_mac_keycode_is_modifier(kVK_RightControl));
    CHECK(mb_mac_keycode_is_modifier(kVK_CapsLock));
    CHECK(mb_mac_keycode_is_modifier(kVK_Function));
#endif

    // Win32 modifier VK classification & physical scancode pairing (including VK_PROCESSKEY).
    CHECK(!mb_win_vk_is_modifier('A'));
    CHECK(!mb_win_vk_is_modifier(0x20));
    CHECK(!mb_win_vk_is_modifier(0xE5));  // VK_PROCESSKEY
    CHECK(mb_win_vk_is_modifier(0x10));
    CHECK(mb_win_vk_is_modifier(0x11));
    CHECK(mb_win_vk_is_modifier(0x12));
    CHECK(mb_win_vk_is_modifier(0x14));
    CHECK(mb_win_vk_is_modifier(0x5B));
    CHECK(mb_win_vk_is_modifier(0x5C));
    CHECK(mb_win_vk_is_modifier(0x90));
    CHECK(mb_win_vk_is_modifier(0x91));
    for (uint16_t vk = 0xA0; vk <= 0xA5; vk++) {
      CHECK(mb_win_vk_is_modifier(vk));
    }
#ifdef _WIN32
    CHECK(mb_win_vk_is_modifier(VK_SHIFT));
    CHECK(mb_win_vk_is_modifier(VK_CONTROL));
    CHECK(mb_win_vk_is_modifier(VK_MENU));
    CHECK(mb_win_vk_is_modifier(VK_CAPITAL));
    CHECK(mb_win_vk_is_modifier(VK_LWIN));
    CHECK(mb_win_vk_is_modifier(VK_RWIN));
    CHECK(mb_win_vk_is_modifier(VK_NUMLOCK));
    CHECK(mb_win_vk_is_modifier(VK_SCROLL));
    CHECK(mb_win_vk_is_modifier(VK_LSHIFT));
    CHECK(mb_win_vk_is_modifier(VK_RSHIFT));
    CHECK(mb_win_vk_is_modifier(VK_LCONTROL));
    CHECK(mb_win_vk_is_modifier(VK_RCONTROL));
    CHECK(mb_win_vk_is_modifier(VK_LMENU));
    CHECK(mb_win_vk_is_modifier(VK_RMENU));
    CHECK(!mb_win_vk_is_modifier(VK_PROCESSKEY));
#endif
    // IME VK_PROCESSKEY (0xE5) must still filter modifier/lock keys (e.g. Microsoft Pinyin Shift toggle)
    // via resolved VK and hardware scancode, while continuing to count real non-modifier keys ('A', 0x1E).
    uint32_t lp_lshift_dn = (0x2Au << 16) | 1u;
    uint32_t lp_rshift_dn = (0x36u << 16) | 1u;
    uint32_t lp_lctrl_dn  = (0x1Du << 16) | 1u;
    uint32_t lp_rctrl_dn  = (0x11Du << 16) | 1u;
    uint32_t lp_lalt_dn   = (0x38u << 16) | 1u;
    uint32_t lp_ralt_dn   = (0x138u << 16) | 1u;
    uint32_t lp_lwin_dn   = (0x15Bu << 16) | 1u;
    uint32_t lp_rwin_dn   = (0x15Cu << 16) | 1u;
    uint32_t lp_caps_dn   = (0x3Au << 16) | 1u;
    uint32_t lp_num_dn    = (0x145u << 16) | 1u;
    uint32_t lp_scroll_dn = (0x46u << 16) | 1u;
    CHECK(mb_win_event_is_modifier(0xE5, lp_lshift_dn, 0));
    CHECK(mb_win_event_is_modifier(0xE5, lp_rshift_dn, 0));
    CHECK(mb_win_event_is_modifier(0xE5, lp_lctrl_dn, 0));
    CHECK(mb_win_event_is_modifier(0xE5, lp_rctrl_dn, 0));
    CHECK(mb_win_event_is_modifier(0xE5, lp_lalt_dn, 0));
    CHECK(mb_win_event_is_modifier(0xE5, lp_ralt_dn, 0));
    CHECK(mb_win_event_is_modifier(0xE5, lp_lwin_dn, 0));
    CHECK(mb_win_event_is_modifier(0xE5, lp_rwin_dn, 0));
    CHECK(mb_win_event_is_modifier(0xE5, lp_caps_dn, 0));
    CHECK(mb_win_event_is_modifier(0xE5, lp_num_dn, 0));
    CHECK(mb_win_event_is_modifier(0xE5, lp_scroll_dn, 0));
    CHECK(mb_win_event_is_modifier(0xE5, 0, 0x10));   // resolved VK_SHIFT with synthetic lParam == 0
    CHECK(mb_win_event_is_modifier(0xE5, 0, 0xA0));   // resolved VK_LSHIFT
    // IME VK_PROCESSKEY down and real 'A' key-up share hardware scancode 0x1E in lParam.
    uint32_t lp_a_down = (0x1Eu << 16) | 1u;
    uint32_t lp_a_up = (0x1Eu << 16) | 0xC0000001u;
    CHECK(!mb_win_event_is_modifier(0xE5, lp_a_down, 'A'));
    CHECK(!mb_win_event_is_modifier(0xE5, lp_a_down, 0));
    CHECK(mb_win_phys_key(0xE5, lp_a_down) == mb_win_phys_key('A', lp_a_up));
#ifdef _WIN32
    // Verify scancode table matches live Win32 MapVirtualKeyW mappings (including extended 0xE0xx keys).
    static const UINT win_mod_vks[] = {
      VK_LSHIFT, VK_RSHIFT, VK_LCONTROL, VK_RCONTROL, VK_LMENU, VK_RMENU,
      VK_LWIN, VK_RWIN, VK_CAPITAL, VK_SCROLL
    };
    for (size_t i = 0; i < sizeof win_mod_vks / sizeof win_mod_vks[0]; i++) {
      UINT vsc = MapVirtualKeyW(win_mod_vks[i], MAPVK_VK_TO_VSC_EX);
      if (vsc) {
        uint32_t sc9 = ((vsc & 0xFF00u) == 0xE000u ? 0x100u : 0u) | (vsc & 0xFFu);
        CHECK(mb_win_scancode_is_modifier(sc9 << 16));
      }
    }
#endif
    // Extended-key bit 24 distinguishes right/nav keys sharing the same base scancode.
    CHECK(mb_win_phys_key(0x25, (0x4Bu << 16)) != mb_win_phys_key(0x25, (0x14Bu << 16)));
    // Synthetic SendMessageW with lParam == 0 falls back cleanly to 0x10000 | vk.
    CHECK(mb_win_phys_key('A', 0) == (0x10000u | (uint32_t)'A'));
    CHECK(mb_win_phys_key('A', 0) != mb_win_phys_key('B', 0));

    // Monotonic non-modifier key-down sequence counter (including NULL guard and 31-bit wrap).
    CHECK(mb_non_mod_seq_get(NULL) == 0);
    CHECK(mb_non_mod_seq_bump(NULL) == 0);
    uint32_t seq = 0;
    CHECK(mb_non_mod_seq_get(&seq) == 0);
    CHECK(mb_non_mod_seq_bump(&seq) == 1 && mb_non_mod_seq_get(&seq) == 1);
    CHECK(mb_non_mod_seq_bump(&seq) == 2 && mb_non_mod_seq_get(&seq) == 2);
    seq = 0x7ffffffeu;
    CHECK(mb_non_mod_seq_bump(&seq) == 0x7fffffff);
    CHECK(mb_non_mod_seq_bump(&seq) == 0);
    CHECK(mb_non_mod_seq_bump(&seq) == 1);
  }

  // Windows' app data folder (data_root.h).
  {
    wchar_t out[256];
    const wchar_t *local = L"C:\\Users\\lin\\AppData\\Local";
    const char *enabled[] = {"1", "true", "TRUE", "yEs", "On"};
    const char *disabled[] = {NULL, "", "0", "False", "NO", "off", "2", "on ", " yes", "truex", "t", "01"};
    for (size_t i = 0; i < sizeof enabled / sizeof enabled[0]; i++) CHECK(mb_data_dir_only_flag(enabled[i]));
    for (size_t i = 0; i < sizeof disabled / sizeof disabled[0]; i++) CHECK(!mb_data_dir_only_flag(disabled[i]));

    CHECK(mb_data_root_said(NULL, 1, out, 256) == MB_DATA_ROOT_NOT_SAID);
    CHECK(!mb_data_root_use_default(out, 1) && mb_data_root_use_default(out, 0));
    CHECK(mb_data_root_said(L"relative", 1, out, 256) == MB_DATA_ROOT_NOT_ABSOLUTE);
    CHECK(!mb_data_root_use_default(out, 1) && mb_data_root_use_default(out, 0));
    CHECK(mb_data_root_said(L"D:/Data", 1, out, 256) == MB_DATA_ROOT_USED);
    CHECK(!mb_data_root_use_default(out, 1) && !mb_data_root_use_default(out, 0));
    CHECK(wcscmp(out, L"D:\\Data") == 0);
    out[0] = 0;  // data_said_find clears the path when creation fails.
    CHECK(!mb_data_root_use_default(out, 1) && mb_data_root_use_default(out, 0));

    // An empty temp path still produces a relative name. Neither that nor an empty directory is safe in strict mode.
    CHECK(mb_webview2_dir(L"", L"", L"", out, 256) && *out);
    CHECK(!mb_webview2_dir_allowed(1, L"", L"", out));
    CHECK(mb_webview2_dir_allowed(0, L"", L"", out));
    CHECK(!mb_webview2_dir(L"", L"C:\\T\\", L"", out, 2));
    CHECK(!mb_webview2_dir_allowed(1, L"", L"C:\\T\\", out));
    CHECK(mb_webview2_dir_allowed(0, L"", L"C:\\T\\", out));
    CHECK(mb_webview2_dir(L"", L"rel\\", L"", out, 256));
    CHECK(!mb_webview2_dir_allowed(1, L"", L"rel\\", out));
    CHECK(mb_webview2_dir_allowed(0, L"", L"rel\\", out));
    CHECK(mb_webview2_dir(L"", L"C:\\T\\", L"", out, 256));
    CHECK(mb_webview2_dir_allowed(1, L"", L"C:\\T\\", out));
    CHECK(mb_webview2_dir_allowed(1, L"D:\\Data", L"", L"D:\\Data\\webview2"));

    // Without INVAR_DATA_DIR: the folders as they were made before, byte for byte.
    CHECK(mb_data_root_default(local, L"dev.example.app", L"", out, 256) == 1);
    CHECK(wcscmp(out, L"C:\\Users\\lin\\AppData\\Local\\dev.example.app") == 0);
    CHECK(mb_data_root_default(local, L"", L"6380ef25", out, 256) == 1);
    CHECK(wcscmp(out, L"C:\\Users\\lin\\AppData\\Local\\invar-6380ef25") == 0);
    CHECK(mb_data_root_default(local, L"", L"", out, 256) == 0 && out[0] == 0);
    CHECK(mb_data_root_default(L"", L"dev.example.app", L"", out, 256) == 0 && out[0] == 0);
    CHECK(mb_data_root_default(local, L"dev.example.app", L"", out, 20) == 0 && out[0] == 0);
    // The pages' WebView2 folder: in the temporary folder by this program's tag, as before; in the said folder else.
    CHECK(mb_webview2_dir(L"", L"C:\\Users\\lin\\AppData\\Local\\Temp\\", L"6380ef25", out, 256) == 1);
    CHECK(wcscmp(out, L"C:\\Users\\lin\\AppData\\Local\\Temp\\mbui-webview2-6380ef25") == 0);
    CHECK(mb_webview2_dir(NULL, L"C:\\T\\", L"", out, 256) == 1 && wcscmp(out, L"C:\\T\\mbui-webview2") == 0);
    CHECK(mb_webview2_dir(L"D:\\Data\\Example", L"C:\\T\\", L"6380ef25", out, 256) == 1);
    CHECK(wcscmp(out, L"D:\\Data\\Example\\webview2") == 0);
    // INVAR_DATA_DIR: an absolute folder, used as it is said (its trailing separators off, each a backslash: the
    // shell's SHCreateDirectoryExW takes no other).
    CHECK(mb_data_root_said(L"D:\\Data\\Example", 1, out, 256) == MB_DATA_ROOT_USED);
    CHECK(wcscmp(out, L"D:\\Data\\Example") == 0);
    CHECK(mb_data_root_said(L"d:/Data/Example//", 1, out, 256) == MB_DATA_ROOT_USED);
    CHECK(wcscmp(out, L"d:\\Data\\Example") == 0);
    CHECK(mb_data_root_said(L"//server/share/Example", 1, out, 256) == MB_DATA_ROOT_USED);
    CHECK(wcscmp(out, L"\\\\server\\share\\Example") == 0);
    CHECK(mb_data_root_said(L"D:\\My Data\\Example.app\\v1", 1, out, 256) == MB_DATA_ROOT_USED);
    // ... not where it is not plain: the system would read it as another folder (C:\x\.. is C:\), or give it back in
    // another form than it was given (WebView2, a kept partition's folder).
    CHECK(mb_data_root_said(L"C:\\.", 1, out, 256) == MB_DATA_ROOT_NOT_PLAIN && out[0] == 0);
    CHECK(mb_data_root_said(L"C:\\x\\..", 1, out, 256) == MB_DATA_ROOT_NOT_PLAIN);
    CHECK(mb_data_root_said(L"D:\\Data\\.\\Example", 1, out, 256) == MB_DATA_ROOT_NOT_PLAIN);
    CHECK(mb_data_root_said(L"D:\\Data\\..\\Example", 1, out, 256) == MB_DATA_ROOT_NOT_PLAIN);
    CHECK(mb_data_root_said(L"D:\\Data\\\\Example", 1, out, 256) == MB_DATA_ROOT_NOT_PLAIN);
    CHECK(mb_data_root_said(L"D:\\\\Data", 1, out, 256) == MB_DATA_ROOT_NOT_PLAIN);
    CHECK(mb_data_root_said(L"D:/Data//Example", 1, out, 256) == MB_DATA_ROOT_NOT_PLAIN);
    CHECK(mb_data_root_said(L"\\\\.\\C:\\foo", 1, out, 256) == MB_DATA_ROOT_NOT_PLAIN);
    CHECK(mb_data_root_said(L"\\\\?\\C:\\foo", 1, out, 256) == MB_DATA_ROOT_NOT_PLAIN);
    CHECK(mb_data_root_said(L"\\\\..\\share\\foo", 1, out, 256) == MB_DATA_ROOT_NOT_PLAIN);
    CHECK(mb_data_root_said(L"\\\\server\\share\\\\foo", 1, out, 256) == MB_DATA_ROOT_NOT_PLAIN);
    CHECK(mb_data_root_said(L"D:\\Data\\Example.", 1, out, 256) == MB_DATA_ROOT_NOT_PLAIN);
    CHECK(mb_data_root_said(L"D:\\Data \\Example", 1, out, 256) == MB_DATA_ROOT_NOT_PLAIN);
    CHECK(mb_data_root_said(L"D:\\Data:x\\Example", 1, out, 256) == MB_DATA_ROOT_NOT_PLAIN);
    CHECK(mb_data_root_said(L"\\\\server\\share\\Example", 1, out, 256) == MB_DATA_ROOT_USED);
    CHECK(wcscmp(out, L"\\\\server\\share\\Example") == 0);
    CHECK(mb_data_root_said(L"\\\\server\\share", 1, out, 256) == MB_DATA_ROOT_USED);
    // ... else not, and why, each its own: none, a %NAME% not read, not absolute, too long.
    CHECK(mb_data_root_said(L"", 1, out, 256) == MB_DATA_ROOT_NOT_SAID && out[0] == 0);
    CHECK(mb_data_root_said(NULL, 1, out, 256) == MB_DATA_ROOT_NOT_SAID);
    CHECK(mb_data_root_said(L"%NOPE%\\Example", 1, out, 256) == MB_DATA_ROOT_NOT_EXPANDED && out[0] == 0);
    CHECK(mb_data_root_said(L"D:\\Data", 0, out, 256) == MB_DATA_ROOT_NOT_EXPANDED);
    CHECK(mb_data_root_said(L"Data\\Example", 1, out, 256) == MB_DATA_ROOT_NOT_ABSOLUTE);
    CHECK(mb_data_root_said(L"\\Data\\Example", 1, out, 256) == MB_DATA_ROOT_NOT_ABSOLUTE);
    CHECK(mb_data_root_said(L"D:Data", 1, out, 256) == MB_DATA_ROOT_NOT_ABSOLUTE);
    CHECK(mb_data_root_said(L"D:\\", 1, out, 256) == MB_DATA_ROOT_NOT_ABSOLUTE);
    CHECK(mb_data_root_said(L"\\\\server", 1, out, 256) == MB_DATA_ROOT_NOT_ABSOLUTE);
    CHECK(mb_data_root_said(L"\\\\server\\", 1, out, 256) == MB_DATA_ROOT_NOT_ABSOLUTE);
    wchar_t lng[200];
    lng[0] = L'D', lng[1] = L':', lng[2] = L'\\';
    for (int i = 3; i < 161; i++) lng[i] = L'a';
    lng[161] = 0;  // 161 characters
    CHECK(mb_data_root_said(lng, 1, out, 256) == MB_DATA_ROOT_TOO_LONG && out[0] == 0);
    lng[160] = 0;  // 160
    CHECK(mb_data_root_said(lng, 1, out, 256) == MB_DATA_ROOT_USED && wcslen(out) == 160);
    // In the program's own folder (as an installer that puts it in %LOCALAPPDATA%\<id> has it), or beside it.
    CHECK(mb_data_root_inside(L"C:\\Users\\lin\\AppData\\Local\\Example\\data",
                              L"c:\\users\\lin\\appdata\\local\\example\\"));
    CHECK(mb_data_root_inside(L"C:\\Apps\\Example", L"C:/Apps/Example"));
    CHECK(!mb_data_root_inside(L"C:\\Apps\\Example-data", L"C:\\Apps\\Example\\"));
    CHECK(!mb_data_root_inside(L"D:\\Data\\Example", L"C:\\Apps\\Example\\"));
    // ... or in the one it was installed in, where it runs from an updater's slot (<root>\releases\<build>).
    CHECK(mb_install_root_of(L"C:\\Users\\lin\\AppData\\Local\\Example\\releases\\42", out, 256, NULL) == 1);
    CHECK(wcscmp(out, L"C:\\Users\\lin\\AppData\\Local\\Example") == 0);
    CHECK(mb_install_root_of(L"C:\\Apps\\Example\\RELEASES\\1.2.3", out, 256, NULL) == 1);
    CHECK(wcscmp(out, L"C:\\Apps\\Example") == 0);
    CHECK(mb_install_root_of(L"C:\\Apps\\Example", out, 256, NULL) == 1 && wcscmp(out, L"C:\\Apps\\Example") == 0);
    CHECK(mb_install_root_of(L"C:\\Apps\\releases-old\\42", out, 256, NULL) == 1);
    CHECK(wcscmp(out, L"C:\\Apps\\releases-old\\42") == 0);
    CHECK(mb_install_root_of(L"C:\\Apps\\myreleases\\42", out, 256, NULL) == 1);
    CHECK(wcscmp(out, L"C:\\Apps\\myreleases\\42") == 0);
    CHECK(mb_install_root_of(L"C:\\Apps\\Example\\releases\\42", out, 10, NULL) == 0 && out[0] == 0);
    // ... or from the updater's fixed layout (<root>\\current), which alone is told as `fixed`.
    int fixed = -1;
    CHECK(mb_install_root_of(L"C:\\Apps\\Example\\current", out, 256, &fixed) == 1 && fixed == 1);
    CHECK(wcscmp(out, L"C:\\Apps\\Example") == 0);
    CHECK(mb_install_root_of(L"C:\\Apps\\Example\\Current", out, 256, &fixed) == 1 && fixed == 1);
    CHECK(mb_install_root_of(L"C:\\Apps\\Example\\releases\\current", out, 256, &fixed) == 1 && fixed == 1);
    CHECK(wcscmp(out, L"C:\\Apps\\Example\\releases") == 0);
    CHECK(mb_install_root_of(L"C:\\Apps\\Example\\current2", out, 256, &fixed) == 1 && fixed == 0);
    CHECK(mb_install_root_of(L"C:\\Apps\\Example\\curren", out, 256, &fixed) == 1 && fixed == 0);
    CHECK(wcscmp(out, L"C:\\Apps\\Example\\curren") == 0);
    CHECK(mb_install_root_of(L"C:\\Apps\\Example\\releases\\42", out, 256, &fixed) == 1 && fixed == 0);
    CHECK(mb_install_root_of(L"C:\\current", out, 256, &fixed) == 0 && out[0] == 0 && fixed == 0);
    // ... none where that would be a drive's or a share's root alone (any folder of it would lie "in" it).
    CHECK(mb_install_root_of(L"C:\\releases\\42", out, 256, NULL) == 0 && out[0] == 0);
    CHECK(mb_install_root_of(L"\\\\server\\releases\\42", out, 256, NULL) == 0 && out[0] == 0);
    CHECK(mb_install_root_of(L"\\\\server\\share\\releases\\42", out, 256, NULL) == 1);
    CHECK(wcscmp(out, L"\\\\server\\share") == 0);
    // Extended-length/device (\\?\ and \\.\) prefixes must obey the same drive/share/volume root rules.
    CHECK(mb_install_root_of(L"\\\\?\\C:\\releases\\42", out, 256, NULL) == 0 && out[0] == 0);
    CHECK(mb_install_root_of(L"\\\\?\\UNC\\server\\releases\\42", out, 256, NULL) == 0 && out[0] == 0);
    CHECK(mb_install_root_of(L"\\\\.\\C:\\releases\\42", out, 256, NULL) == 0 && out[0] == 0);
    CHECK(mb_install_root_of(L"\\\\.\\UNC\\server\\releases\\42", out, 256, NULL) == 0 && out[0] == 0);
    CHECK(mb_install_root_of(L"\\\\?\\Volume{00000000-0000-0000-0000-000000000000}\\releases\\42", out, 256, NULL) == 0 &&
          out[0] == 0);
    CHECK(mb_install_root_of(L"\\\\.\\Volume{00000000-0000-0000-0000-000000000000}\\releases\\42", out, 256, NULL) == 0 &&
          out[0] == 0);
    CHECK(mb_install_root_of(L"\\\\?\\C:\\Apps\\releases\\42", out, 256, NULL) == 1);
    CHECK(wcscmp(out, L"\\\\?\\C:\\Apps") == 0);
    CHECK(mb_install_root_of(L"\\\\.\\C:\\Apps\\releases\\42", out, 256, NULL) == 1);
    CHECK(wcscmp(out, L"\\\\.\\C:\\Apps") == 0);
    CHECK(mb_install_root_of(L"\\\\?\\unc\\server\\share\\releases\\42", out, 256, NULL) == 1);
    CHECK(wcscmp(out, L"\\\\?\\unc\\server\\share") == 0);
    CHECK(mb_install_root_of(L"\\\\?\\Volume{00000000-0000-0000-0000-000000000000}\\Apps\\releases\\42", out, 256, NULL) ==
          1);
    CHECK(wcscmp(out, L"\\\\?\\Volume{00000000-0000-0000-0000-000000000000}\\Apps") == 0);
    CHECK(mb_install_root_of(L"\\\\.\\Volume{00000000-0000-0000-0000-000000000000}\\Apps\\releases\\42", out, 256, NULL) ==
          1);
    CHECK(wcscmp(out, L"\\\\.\\Volume{00000000-0000-0000-0000-000000000000}\\Apps") == 0);
    CHECK(!mb_data_root_absolute(L"\\\\?\\C:") && !mb_data_root_absolute(L"\\\\?\\C:\\"));
    CHECK(!mb_data_root_absolute(L"\\\\.\\C:") && !mb_data_root_absolute(L"\\\\.\\C:\\"));
    CHECK(!mb_data_root_absolute(L"\\\\?\\UNC\\server") && !mb_data_root_absolute(L"\\\\?\\UNC\\server\\"));
    CHECK(!mb_data_root_absolute(L"\\\\.\\UNC\\server") && !mb_data_root_absolute(L"\\\\.\\UNC\\server\\"));
    CHECK(mb_data_root_absolute(L"\\\\.\\C:\\Apps") && mb_data_root_absolute(L"\\\\.\\unc\\server\\share"));
    CHECK(mb_data_root_absolute(L"\\\\?\\Volume{00000000-0000-0000-0000-000000000000}\\releases"));
    CHECK(mb_data_root_absolute(L"\\\\?\\volume{00000000-0000-0000-0000-000000000000}/Apps"));
    CHECK(mb_data_root_absolute(L"\\\\.\\Volume{00000000-0000-0000-0000-000000000000}\\Apps"));
    CHECK(!mb_data_root_absolute(L"\\\\?\\Volume{00000000-0000-0000-0000-000000000000}"));
    CHECK(!mb_data_root_absolute(L"\\\\?\\Volume{00000000-0000-0000-0000-000000000000}\\"));
    CHECK(!mb_data_root_absolute(L"\\\\.\\Volume{00000000-0000-0000-0000-000000000000}\\"));
    CHECK(!mb_data_root_absolute(L"\\\\?\\Volume{}\\Apps"));
    CHECK(!mb_data_root_absolute(L"\\\\?\\Volume{a\\b}\\Apps"));
    CHECK(!mb_data_root_absolute(L"\\\\?\\Volume{a/b}\\Apps"));
    CHECK(!mb_data_root_absolute(L"\\\\?\\GLOBALROOT\\Device\\HarddiskVolume1\\Apps"));
    CHECK(!mb_data_root_absolute(L"\\\\.\\GLOBALROOT\\Device\\HarddiskVolume1\\Apps"));
    CHECK(mb_data_root_absolute(L"//?/C:/Apps") && !mb_data_root_absolute(L"//?/C:/"));
    CHECK(mb_data_root_absolute(L"//./C:/Apps") && !mb_data_root_absolute(L"//./C:/"));
    CHECK(mb_data_root_absolute(L"//?/unc/server/share") && !mb_data_root_absolute(L"//?/unc/server"));
    CHECK(mb_data_root_absolute(L"//./unc/server/share") && !mb_data_root_absolute(L"//./unc/server"));
    CHECK(mb_install_root_of(L"C:\\Users\\lin\\AppData\\Local\\Example\\releases\\42", out, 256, NULL) == 1);
    CHECK(mb_data_root_inside(L"C:\\Users\\lin\\AppData\\Local\\Example\\data", out));
    // This program's tag, as win_views.cpp's app_tag worked it out before it moved (values from that code).
    const wchar_t *paths[] = {L"C:\\Program Files\\Example\\example.exe",
                              L"C:\\Users\\lin\\AppData\\Local\\Programs\\Example\\Example.exe",
                              L"D:\\apps\\Invar Demo\\DEMO.EXE"};
    const wchar_t *tags[] = {L"6380ef25", L"82d1019a", L"db5affad"};
    for (int i = 0; i < 3; i++) {
      wchar_t tag[9];
      mb_program_tag(paths[i], wcslen(paths[i]), tag);
      CHECK(wcscmp(tag, tags[i]) == 0);
    }
  }

  // The foreground taken for what the user asked (win_fg_take.h): past the lock only right after a hotkey or a click
  // on the notification area icon.
  {
    const double fired = 10000.0;
    // Within the window: a refused plain try sends the input and tries again (in the callback, after a first frame).
    CHECK(mb_win_fg_intent_recent(fired, fired));
    CHECK(mb_win_fg_intent_recent(fired + 300.0, fired));
    CHECK(mb_win_fg_intent_recent(fired + MB_WIN_FG_INTENT_GRACE_MS, fired));
    CHECK(mb_win_fg_should_nudge(0, mb_win_fg_intent_recent(fired + 16.0, fired), 0));
    // Outside it (the app fronting itself as a message comes), before any hotkey, or with the clock gone back: no
    // input, the plain try's answer stands (false).
    CHECK(!mb_win_fg_intent_recent(fired + MB_WIN_FG_INTENT_GRACE_MS + 1.0, fired));
    CHECK(!mb_win_fg_intent_recent(fired, -1.0));
    CHECK(!mb_win_fg_intent_recent(fired - 1.0, fired));
    CHECK(!mb_win_fg_should_nudge(0, mb_win_fg_intent_recent(fired + 60000.0, fired), 0));
    CHECK(!mb_win_fg_took(0, 0));
    // A plain try that took it (a RegisterHotKey hotkey, the app in front already) sends nothing, as before.
    CHECK(!mb_win_fg_should_nudge(1, 1, 0));
    // An earlier SendInput not returned: none more, the try answers as it stands.
    CHECK(!mb_win_fg_should_nudge(0, 1, 1));
    // One hotkey lets the host send the input at most once, and only until something takes the foreground:
    // used up where the input was sent (taken, or refused as an elevated window in front refuses it) ...
    CHECK(mb_win_fg_intent_after(fired, 1, 1) < 0.0);
    CHECK(!mb_win_fg_intent_recent(fired + 300.0, mb_win_fg_intent_after(fired, 1, 1)));
    CHECK(mb_win_fg_intent_after(fired, 1, 0) < 0.0);
    CHECK(!mb_win_fg_should_nudge(0, mb_win_fg_intent_recent(fired + 50.0, mb_win_fg_intent_after(fired, 1, 0)), 0));
    // ... and where the plain try took it (a RegisterHotKey chord, the app in front already): a call 1 s later from
    // anything else (a message, the tray, the first window brought back) after the user has gone elsewhere sends
    // nothing.
    CHECK(mb_win_fg_intent_after(fired, 0, 1) < 0.0);
    CHECK(!mb_win_fg_should_nudge(0, mb_win_fg_intent_recent(fired + 1000.0, mb_win_fg_intent_after(fired, 0, 1)), 0));
    // Kept only where nothing was sent and nothing taken (no hotkey chance spent).
    CHECK(mb_win_fg_intent_after(fired, 0, 0) == fired);
    // 5 s: a call 2.5 s after the act (a slow first frame before the app's callback) still sends the input.
    CHECK(MB_WIN_FG_INTENT_GRACE_MS == 5000.0);
    CHECK(mb_win_fg_should_nudge(0, mb_win_fg_intent_recent(fired + 2500.0, fired), 0));
    CHECK(mb_win_fg_intent_recent(fired + 5000.0, fired) && !mb_win_fg_intent_recent(fired + 5001.0, fired));
    // The window in front before a panel, given the foreground back as it hides: kept only where the panel took it,
    // so a refused panel never gives it to a window the user has since left.
    {
      int before_window = 0;
      CHECK(mb_win_fg_restore_to(1, &before_window) == (void *)&before_window);
      CHECK(mb_win_fg_restore_to(0, &before_window) == (void *)0);
      CHECK(mb_win_fg_restore_to(1, (void *)0) == (void *)0);
    }
    // The notification area icon chosen by the user (a click, Space / Enter on it) notes the same act; hovering it,
    // its balloon, its context menu opening, a mouse button's own message do not.
    CHECK(mb_win_tray_event_is_intent(0x0400u, 0) && mb_win_tray_event_is_intent(0x0401u, 0));
    CHECK(!mb_win_tray_event_is_intent(0x007Bu, 0) && !mb_win_tray_event_is_intent(0x0406u, 0));
    CHECK(!mb_win_tray_event_is_intent(0x0402u, 0) && !mb_win_tray_event_is_intent(0x0405u, 0));
    // The context menu asked for (a right click, Shift+F10 on it) is the same act where the app takes it as a click
    // (`"right": "event"`); nothing else changes with it.
    CHECK(mb_win_tray_event_is_intent(0x007Bu, 1) && mb_win_tray_event_is_intent(0x0400u, 1));
    CHECK(!mb_win_tray_event_is_intent(0x0406u, 1) && !mb_win_tray_event_is_intent(0x0402u, 1) && !mb_win_tray_event_is_intent(0x0205u, 1));
    CHECK(!mb_win_tray_event_is_intent(0x0200u, 0) && !mb_win_tray_event_is_intent(0x0201u, 0) && !mb_win_tray_event_is_intent(0u, 0));
#ifdef _WIN32
    CHECK(mb_win_tray_event_is_intent(NIN_SELECT, 0) && mb_win_tray_event_is_intent(NIN_KEYSELECT, 0));
    CHECK(!mb_win_tray_event_is_intent(NIN_POPUPOPEN, 0) && !mb_win_tray_event_is_intent(NIN_BALLOONSHOW, 0));
    CHECK(!mb_win_tray_event_is_intent(WM_CONTEXTMENU, 0) && !mb_win_tray_event_is_intent(WM_LBUTTONUP, 0));
    CHECK(mb_win_tray_event_is_intent(WM_CONTEXTMENU, 1) && !mb_win_tray_event_is_intent(WM_RBUTTONUP, 1));
#endif
    // A click on the icon after a hotkey's chance was spent: a fresh act, recent again, the same rules after it.
    {
      double at = mb_win_fg_intent_after(fired, 1, 1);
      CHECK(!mb_win_fg_intent_recent(fired + 500.0, at));
      at = fired + 500.0;  // (the icon chosen)
      CHECK(mb_win_fg_should_nudge(0, mb_win_fg_intent_recent(fired + 520.0, at), 0));
      CHECK(!mb_win_fg_intent_recent(fired + 500.0 + MB_WIN_FG_INTENT_GRACE_MS + 1.0, at));
    }
    // Taken: in front and with the keys, both read back; either alone is not.
    CHECK(mb_win_fg_took(1, 1));
    CHECK(!mb_win_fg_took(1, 0));
    CHECK(!mb_win_fg_took(0, 1));
  }

  // A window being closed (win_closing.h): its input, the input method's, focus and activation the app's no more; its
  // close, destroy, painting and sizing as any window's.
  {
    const unsigned drops[] = {0x0100, 0x0101, 0x0102, 0x0104, 0x0109, 0x0200, 0x0201, 0x0202, 0x020A, 0x020E,
                              0x0240, 0x0245, 0x0246, 0x0247, 0x024E, 0x010D, 0x010F, 0x0281, 0x0282, 0x0291,
                              0x0006, 0x0007, 0x0008, 0x0020, 0x0021, 0x00FF, 0x0215, 0x0233, 0x02A1, 0x02A3,
                              0x0319};
    for (size_t i = 0; i < sizeof drops / sizeof drops[0]; i++) CHECK(mb_win_closing_drops(drops[i]));
    // WM_CLOSE, WM_DESTROY, WM_NCDESTROY, WM_PAINT, WM_SIZE, WM_SHOWWINDOW, WM_TIMER, WM_WINDOWPOSCHANGED, WM_APP
    const unsigned keeps[] = {0x0010, 0x0002, 0x0082, 0x000F, 0x0005, 0x0018, 0x0113, 0x0047, 0x8000};
    for (size_t i = 0; i < sizeof keeps / sizeof keeps[0]; i++) CHECK(!mb_win_closing_drops(keeps[i]));
#ifdef _WIN32
    CHECK(mb_win_closing_drops(WM_KEYDOWN) && mb_win_closing_drops(WM_CHAR) && mb_win_closing_drops(WM_LBUTTONUP));
    CHECK(mb_win_closing_drops(WM_MOUSEWHEEL) && mb_win_closing_drops(WM_IME_COMPOSITION));
    CHECK(mb_win_closing_drops(WM_KILLFOCUS));
    CHECK(!mb_win_closing_drops(WM_CLOSE) && !mb_win_closing_drops(WM_DESTROY) && !mb_win_closing_drops(WM_PAINT));
#endif
  }

  // A strict surface waiting for its composed chain (win_chain_wait.h): tries again after 100 ms doubling, up to 30 s
  // and no further; a device made again stands on the first window alone, the others drawn or waiting.
  {
    CHECK(mb_win_chain_retry_ms(0) == 100.0 && mb_win_chain_retry_ms(1) == 200.0);
    CHECK(mb_win_chain_retry_ms(8) == 25600.0);
    CHECK(mb_win_chain_retry_ms(9) == 30000.0 && mb_win_chain_retry_ms(40) == 30000.0);
    CHECK(mb_win_chain_retry_ms(1000) == 30000.0);
    CHECK(mb_win_rebuild_stands(0, 0, 0, 0) == 1);  // nothing open
    CHECK(mb_win_rebuild_stands(1, 0, 1, 0) == 0);  // the first window not made: torn down, retried
    CHECK(mb_win_rebuild_stands(1, 1, 1, 0) == 1);
    CHECK(mb_win_rebuild_stands(1, 1, 0, 1) == 1);  // only strict surfaces, all waiting: the device stands
    CHECK(mb_win_rebuild_stands(1, 1, 0, 0) == 0);  // nothing made, none waiting: torn down, retried
  }

  // A window's frames in flight (win_flight.h): one on a software adapter, two on a GPU; the next frame not built while
  // as many are, but one that must be presented, of a window being sized, or drawn into a texture; a fence taken as done
  // only past its limit (a GPU's a second, a software adapter's 20 s, far past its slowest frame measured, 2.6 s), said
  // once in 5 s at most; a closed window's grave in a free slot, else the oldest's.
  {
    CHECK(mb_win_flight_cap(1) == 1 && mb_win_flight_cap(0) == 2);
    CHECK(!mb_win_flight_holds(0, 1, 0, 0, 0) && mb_win_flight_holds(1, 1, 0, 0, 0));
    CHECK(!mb_win_flight_holds(1, 2, 0, 0, 0) && mb_win_flight_holds(2, 2, 0, 0, 0) && mb_win_flight_holds(3, 2, 0, 0, 0));
    CHECK(!mb_win_flight_holds(1, 1, 1, 0, 0));  // must be presented
    CHECK(!mb_win_flight_holds(1, 1, 0, 1, 0));  // being sized
    CHECK(!mb_win_flight_holds(1, 1, 0, 0, 1));  // drawn into a texture
    CHECK(mb_win_flight_limit_ms(0) == 1000.0 && mb_win_flight_limit_ms(1) == 20000.0);
    CHECK(mb_win_flight_limit_ms(1) > 2600.0 * 5.0);
    CHECK(!mb_win_flight_over_limit(1000.0, 1999.9, 1000.0) && mb_win_flight_over_limit(1000.0, 2000.0, 1000.0));
    CHECK(!mb_win_flight_over_limit(1000.0, 1000.0 + 19999.0, mb_win_flight_limit_ms(1)));
    CHECK(mb_win_flight_over_limit(1000.0, 1000.0 + 20000.0, mb_win_flight_limit_ms(1)));
    CHECK(!mb_win_flight_over_limit(0.0, 1e9, 1000.0));  // never marked
    CHECK(mb_win_flight_say_due(0.0, 1000.0));
    CHECK(!mb_win_flight_say_due(1000.0, 5999.0) && mb_win_flight_say_due(1000.0, 6000.0));
    // A fence reaching its limit wakes the loop by then: where nothing else would (a window away, its frames deferred:
    // -1), and before a later wake; never after.
    CHECK(mb_win_flight_wake_at(-1.0, 5000.0, 100.0) == 5100.0);
    CHECK(mb_win_flight_wake_at(9000.0, 5000.0, 100.0) == 5100.0);
    CHECK(mb_win_flight_wake_at(200.0, 5000.0, 100.0) == 200.0);
    CHECK(mb_win_flight_wake_at(-1.0, 0.0, 100.0) == 100.0);  // (past it already: at once)
    CHECK(mb_win_flight_wake_at(-1.0, -1.0, 100.0) == -1.0 && mb_win_flight_wake_at(300.0, -1.0, 100.0) == 300.0);
    // A kept grave's fence asked each beat for its first second, then twice as long each second on, a second at most:
    // one that never maps wakes a still process once a second, not every beat.
    {
      const double kept[] = {0.0, 999.0, 1000.0, 1999.0, 2000.0, 3000.0, 4000.0, 5000.0, 6000.0, 3600000.0};
      const double want[] = {16.0, 16.0, 32.0, 32.0, 64.0, 128.0, 256.0, 512.0, 1000.0, 1000.0};
      for (int i = 0; i < 10; i++) CHECK(mb_win_grave_ask_in_ms(kept[i], 16.0) == want[i]);
      CHECK(mb_win_grave_ask_in_ms(3600000.0, 0.0) == 1000.0 && mb_win_grave_ask_in_ms(0.0, 0.0) == 1.0);
      CHECK(mb_win_grave_ask_in_ms(0.0, 2000.0) == 1000.0);  // (never longer than a second, whatever the beat)
    }
    {
      int used[4] = {1, 0, 1, 0};
      double at[4] = {5.0, 0.0, 3.0, 0.0};
      CHECK(mb_win_grave_slot(used, at, 4) == 1);
      int full[4] = {1, 1, 1, 1};
      double ages[4] = {5.0, 9.0, 3.0, 7.0};
      CHECK(mb_win_grave_slot(full, ages, 4) == 2);
    }
  }

  // An event of a window beside the first that has closed (late_event.h): dropped (-1), never handed to the app as the
  // first window, which is what the hosts did before (macOS win_use, Linux win_in leaving the first in place); the
  // first's own, an open window's, and none at all as they were.
  {
    CHECK(mb_event_window(3, 0) == -1);  // closed: dropped (was the first's: 0)
    CHECK(mb_event_window(3, 1) == 3);
    CHECK(mb_event_window(0, 0) == 0 && mb_event_window(0, 1) == 0);  // the first is always the first
    CHECK(mb_event_window(-1, 0) == -1 && mb_event_window(-1, 1) == -1);
    // A window's key (Linux): its number and its slot's opening; a key of one opening never names the next in its slot.
    unsigned next = 1;
    unsigned g1 = mb_win_gen_next(&next), g2 = mb_win_gen_next(&next);
    CHECK(g1 == 1 && g2 == 2);
    int k1 = mb_win_key(3, g1), k2 = mb_win_key(3, g2);
    CHECK(k1 != k2 && mb_win_key_wid(k1) == 3 && mb_win_key_wid(k2) == 3);
    CHECK(mb_win_key_gen(k1) == g1 && mb_win_key_gen(k2) == g2);
    CHECK(mb_win_key(0, 0) == 0);  // the first's key: 0, as its handlers given NULL have it
    CHECK(mb_win_key_wid(mb_win_key(15, MB_WIN_KEY_GEN_MASK)) == 15 && mb_win_key(15, MB_WIN_KEY_GEN_MASK) > 0);
    unsigned wrap = MB_WIN_KEY_GEN_MASK;
    CHECK(mb_win_gen_next(&wrap) == MB_WIN_KEY_GEN_MASK && mb_win_gen_next(&wrap) == 1);  // never 0, the first's

    // Async window-close notification (MB_OUTSIDE_WINDOW) vs slot reuse ABA guards (late_event.h):
    // 1. App-initiated close (op=3) suppresses deferred MB_OUTSIDE_WINDOW; external close emits it.
    CHECK(mb_win_close_should_tell(1) == 0);
    CHECK(mb_win_close_should_tell(0) == 1);
    // 2. Slot cannot be reopened while live or while an external close notification is still pending.
    CHECK(mb_win_slot_can_open(0, 0) == 1);
    CHECK(mb_win_slot_can_open(0, 1) == 0);
    CHECK(mb_win_slot_can_open(1, 0) == 0);
    CHECK(mb_win_slot_can_open(1, 1) == 0);
    // 3. Matching (wid, gen) while slot is closed & pending passes validation (including key round-trip).
    unsigned cnext = 1;
    unsigned cg1 = mb_win_gen_next(&cnext);
    int ckey1 = mb_win_key(2, cg1);
    CHECK(mb_win_key_wid(ckey1) == 2 && mb_win_key_gen(ckey1) == cg1);
    CHECK(mb_win_close_tell_valid(mb_win_key_wid(ckey1), mb_win_key_gen(ckey1), 0, 1, cg1) == 1);
    // 4. Duplicate delivery (pending cleared), stale/wrong generation, or live reused slot are all rejected.
    CHECK(mb_win_close_tell_valid(2, cg1, 0, 0, cg1) == 0);
    unsigned cg2 = mb_win_gen_next(&cnext);
    CHECK(mb_win_close_tell_valid(2, cg1, 0, 1, cg2) == 0);
    CHECK(mb_win_close_tell_valid(2, cg1, 1, 1, cg1) == 0);
    // 5. External close cancelled by app op=3 before queue drains: clearing pending allows immediate reuse and
    //    rejects the queued stale notification both while reused and after a later external close with a new gen.
    int slot_live = 0;
    int slot_pending = 1;
    unsigned slot_gen = cg1;
    CHECK(mb_win_slot_can_open(slot_live, slot_pending) == 0);
    slot_pending = 0;  // op=3 cancels pending close notification
    CHECK(mb_win_slot_can_open(slot_live, slot_pending) == 1);
    slot_live = 1;     // slot immediately reused by a new window
    CHECK(mb_win_close_tell_valid(2, cg1, slot_live, slot_pending, slot_gen) == 0);
    slot_live = 0;     // new window closes externally later with fresh gen cg2
    slot_pending = 1;
    slot_gen = cg2;
    CHECK(mb_win_close_tell_valid(2, cg1, slot_live, slot_pending, slot_gen) == 0);
    CHECK(mb_win_close_tell_valid(2, cg2, slot_live, slot_pending, slot_gen) == 1);
    // 6. Primary window (wid == 0) and negative wid are always rejected.
    CHECK(mb_win_close_tell_valid(0, cg1, 0, 1, cg1) == 0);
    CHECK(mb_win_close_tell_valid(-1, cg1, 0, 1, cg1) == 0);
  }

  // The keys INVAR_FG_TRACE names (win_key_trace.h): a short list of keys that type nothing; all else "char".
  {
    const unsigned named[] = {0x1B, 0x0D, 0x09, 0x08, 0x2E, 0x25, 0x26, 0x27, 0x28, 0x24, 0x23, 0x21, 0x22,
                              0x70, 0x7B, 0x87, 0x10, 0x11, 0x12, 0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0x5B, 0x5C};
    for (size_t i = 0; i < sizeof named / sizeof named[0]; i++) CHECK(mb_win_trace_vk_named(named[i]));
    // Letters, digits, Space, the number pad's digits and point, punctuation, an input method's VK_PROCESSKEY (229),
    // a packet's VK_PACKET, F-keys past F24, anything unknown: not named.
    const unsigned typed[] = {'A', 'Z', '0', '9', 0x20, 0x60, 0x69, 0x6E, 0x6A, 0xBA, 0xC0, 0xDE, 0xE5, 0xE7, 0x88,
                              0x5D, 0x2D, 0x00, 0xFF};
    for (size_t i = 0; i < sizeof typed / sizeof typed[0]; i++) CHECK(!mb_win_trace_vk_named(typed[i]));
#ifdef _WIN32
    CHECK(mb_win_trace_vk_named(VK_ESCAPE) && mb_win_trace_vk_named(VK_F24) && mb_win_trace_vk_named(VK_RWIN));
    CHECK(!mb_win_trace_vk_named(VK_PROCESSKEY) && !mb_win_trace_vk_named(VK_NUMPAD5) && !mb_win_trace_vk_named(VK_DECIMAL));
#endif
    // The app's key codes of those keys (Escape 17 among them), and none of a character's or Ctrl+A/C/X's.
    CHECK(mb_win_trace_code_named(17) && mb_win_trace_code_named(7) && mb_win_trace_code_named(1));
    CHECK(mb_win_trace_code_named(42) && mb_win_trace_code_named(53) && mb_win_trace_code_named(15));
    CHECK(!mb_win_trace_code_named(0) && !mb_win_trace_code_named(12) && !mb_win_trace_code_named(14));
    CHECK(!mb_win_trace_code_named(54) && !mb_win_trace_code_named(1000 + 'a') && !mb_win_trace_code_named(1032));
  }

  // What pointing devices the machine has (pointer_kinds.h), as Chromium judges them.
  {
    int p = 0, h = 0;
    // A remote desktop's virtual digitizers beside a mouse (SM_DIGITIZER 0xC1: ready, multi-input, integrated touch;
    // 10 touches): coarse and fine, hovering; not a tablet (a desktop's power role).
    mb_win_pointer_kinds(0xC1, 1, mb_win_used_as_tablet(10, 0, -1, 1, 0), &p, &h);
    CHECK(p == (MB_POINTER_COARSE | MB_POINTER_FINE) && h == MB_HOVER_HOVER);
    // A mouse alone: fine, hovering.
    mb_win_pointer_kinds(0, 1, 0, &p, &h);
    CHECK(p == MB_POINTER_FINE && h == MB_HOVER_HOVER);
    // A touch screen alone (external, ready): coarse, no hover.
    mb_win_pointer_kinds(MB_NID_READY | MB_NID_EXTERNAL_TOUCH, 0, 0, &p, &h);
    CHECK(p == MB_POINTER_COARSE && h == MB_HOVER_NONE);
    // A digitizer not ready, or ready but with no touch (a pen's), is no touch.
    mb_win_pointer_kinds(MB_NID_INTEGRATED_TOUCH, 1, 0, &p, &h);
    CHECK(p == MB_POINTER_FINE && h == MB_HOVER_HOVER);
    mb_win_pointer_kinds(MB_NID_READY | 0x04, 1, 0, &p, &h);
    CHECK(p == MB_POINTER_FINE && h == MB_HOVER_HOVER);
    // Nothing at all: none, no hover.
    mb_win_pointer_kinds(0, 0, 0, &p, &h);
    CHECK(p == MB_POINTER_NONE && h == MB_HOVER_NONE);
    // A tablet in use: coarse and no hover, whatever SM_MOUSEPRESENT says.
    mb_win_pointer_kinds(0xC1, 1, 1, &p, &h);
    CHECK(p == MB_POINTER_COARSE && h == MB_HOVER_NONE);
    // Used as a tablet: a slate's or a mobile's power role, folded flat, able to turn, undocked, touchable.
    CHECK(mb_win_used_as_tablet(10, 0, 0, MB_ROLE_SLATE, 0));
    CHECK(mb_win_used_as_tablet(10, 0, -1, MB_ROLE_MOBILE, 0));
    // ...and not where it cannot be touched (SM_MAXIMUMTOUCHES 0, asked first), is docked, cannot turn (a laptop's, no
    // sensor, not supported), is a desktop's, or is not folded flat.
    CHECK(!mb_win_used_as_tablet(0, 0, 0, MB_ROLE_SLATE, 0));
    CHECK(!mb_win_used_as_tablet(10, 1, 0, MB_ROLE_SLATE, 0));
    CHECK(!mb_win_used_as_tablet(10, 0, 0x80, MB_ROLE_SLATE, 0));
    CHECK(!mb_win_used_as_tablet(10, 0, 0x10, MB_ROLE_SLATE, 0));
    CHECK(!mb_win_used_as_tablet(10, 0, 0x20, MB_ROLE_SLATE, 0));
    CHECK(!mb_win_used_as_tablet(10, 0, 0, 1, 0));
    CHECK(!mb_win_used_as_tablet(10, 0, 0, MB_ROLE_SLATE, 1));
    // Linux: a touch screen and a mouse; a touchpad alone; a touch screen alone; nothing.
    CHECK(mb_linux_pointer_kinds(1, 1, 1, &p, &h) == 1);
    CHECK(p == (MB_POINTER_COARSE | MB_POINTER_FINE) && h == MB_HOVER_HOVER);
    CHECK(mb_linux_pointer_kinds(1, 0, 1, &p, &h) == 1);
    CHECK(p == MB_POINTER_FINE && h == MB_HOVER_HOVER);
    CHECK(mb_linux_pointer_kinds(1, 2, 0, &p, &h) == 1);
    CHECK(p == MB_POINTER_COARSE && h == MB_HOVER_NONE);
    CHECK(mb_linux_pointer_kinds(1, 0, 0, &p, &h) == 1);
    CHECK(p == MB_POINTER_NONE && h == MB_HOVER_NONE);
    // No seat yet: nothing said, the sets left as they were (the host says -1, the ui takes its system's).
    p = 77;
    h = 77;
    CHECK(mb_linux_pointer_kinds(0, 1, 1, &p, &h) == 0 && p == 77 && h == 77);
    // Windows' sets read again: never read; read before the first window was there to ask to be told (then made);
    // not again once told, nor while no window is there; a refused ask counts as asked.
    CHECK(mb_win_pointer_kinds_stale(0, 0, 0));
    CHECK(mb_win_pointer_kinds_stale(1, 0, 1));
    CHECK(!mb_win_pointer_kinds_stale(1, 0, 0));
    CHECK(!mb_win_pointer_kinds_stale(1, 1, 1));
    // A negative SM_MAXIMUMTOUCHES is no touch either.
    CHECK(!mb_win_used_as_tablet(-1, 0, 0, MB_ROLE_SLATE, 0));
  }

  // A nested claim belongs to the inner tap alone. An actual front still counts for both.
  {
    CHECK(!mb_notice_claim());
    mb_notice_scope outer = mb_notice_begin();
    mb_notice_scope inner = mb_notice_begin();
    CHECK(mb_notice_claim() && !mb_notice_claim());
    CHECK(!mb_notice_end(inner));
    CHECK(mb_notice_end(outer));
    CHECK(!mb_notice_claim());

    outer = mb_notice_begin();
    CHECK(mb_notice_claim());
    inner = mb_notice_begin();
    CHECK(mb_notice_end(inner));
    CHECK(!mb_notice_claim());
    CHECK(!mb_notice_end(outer));

    outer = mb_notice_begin();
    inner = mb_notice_begin();
    notice_front_seq++;
    CHECK(!mb_notice_end(inner));
    CHECK(!mb_notice_end(outer));
  }

  // Toast tap foreground intent + deferred front while cloaked (`held != 0`) + cross-platform op=2 return contract
  // (win_fg_take.h, win_reveal.h).
  {
    int dummy_hwnd = 1;
    // 1. WM_MB_TAPPED refreshes win_intent_at from a spent (-1.0) state so foreground nudge is eligible.
    double intent_at = mb_win_fg_intent_after(1000.0, 1, 1);
    CHECK(intent_at < 0.0);
    CHECK(!mb_win_fg_intent_recent(5000.0, intent_at));
    intent_at = mb_win_fg_note_intent(5000.0);
    CHECK(intent_at == 5000.0);
    CHECK(mb_win_fg_intent_recent(5050.0, intent_at));
    CHECK(mb_win_fg_should_nudge(0, mb_win_fg_intent_recent(5050.0, intent_at), 0));

    // 2. Requesting front while cloaked (`held == 1` or `2`): defers foreground, preserves `intent_at`, op=2 returns 1.
    int held = 1, front_on_uncloak = 0;
    CHECK(mb_win_front_op_result(1, 0) == 1);
    CHECK(mb_win_front_defer_if_held(held, &front_on_uncloak) == 1);
    CHECK(front_on_uncloak == 1);
    CHECK(intent_at == 5000.0);  // not spent while cloaked

    // First frame presented (`held` 1 -> 2), then uncloak fails once (retry backed off: front stays pending),
    // then uncloak succeeds and consumes `front_on_uncloak` while `intent_at` is still fresh.
    int win0_rev = 0, sub = 0, pres = 0, retries = 0, want = 0;
    double paced_at = -1.0, paced_margin = 0.0, retry_at = -1.0;
    mb_win_on_present_result(1, 1, 1, 0, 0, 640.0, 480.0, 5020.0, &held, &win0_rev, &sub, &pres, &retries, &want,
                             &paced_at, &paced_margin);
    CHECK(held == 2);
    int uncloaked = mb_win_held_shown_step(&dummy_hwnd, &held, 0, 5020.0, &retry_at, &paced_at, &paced_margin,
                                           test_cloak_fail);
    CHECK(!uncloaked && held == 2);
    CHECK(!mb_win_front_take_on_uncloak(uncloaked, 0, 0, &front_on_uncloak));
    CHECK(front_on_uncloak == 1);  // kept until uncloak actually succeeds
    uncloaked = mb_win_held_shown_step(&dummy_hwnd, &held, 0, 5020.0 + MB_WIN_RETRY_BACKOFF_MS, &retry_at, &paced_at,
                                       &paced_margin, test_cloak_ok);
    CHECK(uncloaked == 1 && held == 0);
    CHECK(mb_win_front_take_on_uncloak(uncloaked, 0, 0, &front_on_uncloak) == 1);
    CHECK(front_on_uncloak == 0);
    // Consumed once; a second check does not re-trigger.
    CHECK(mb_win_front_take_on_uncloak(1, 0, 0, &front_on_uncloak) == 0);
    CHECK(mb_win_fg_should_nudge(0, mb_win_fg_intent_recent(5300.0, intent_at), 0));

    // 3. Closing or hiding before uncloak clears `front_on_uncloak` and never pulls a closed/hidden window to front.
    front_on_uncloak = 0;
    CHECK(mb_win_front_defer_if_held(1, &front_on_uncloak) == 1 && front_on_uncloak == 1);
    mb_win_front_clear(&front_on_uncloak);
    CHECK(front_on_uncloak == 0);
    CHECK(!mb_win_front_take_on_uncloak(1, 0, 0, &front_on_uncloak));

    front_on_uncloak = 1;
    CHECK(!mb_win_front_take_on_uncloak(1, 1, 0, &front_on_uncloak));  // closing
    CHECK(front_on_uncloak == 0);

    front_on_uncloak = 1;
    CHECK(!mb_win_front_take_on_uncloak(1, 0, 1, &front_on_uncloak));  // hidden
    CHECK(front_on_uncloak == 0);

    // 4. Live non-held window (`held == 0`): op=2 returns 1 even when foreground lock refuses activation (`took == 0`),
    //    and triggers HWND_TOP z-order fallback; only missing or closing window returns 0.
    front_on_uncloak = 1;
    CHECK(mb_win_front_defer_if_held(0, &front_on_uncloak) == 0 && front_on_uncloak == 0);
    CHECK(mb_win_front_op_result(1, 0) == 1);
    CHECK(mb_win_front_op_result(0, 0) == 0);
    CHECK(mb_win_front_op_result(1, 1) == 0);
    CHECK(mb_win_front_needs_z_fallback(1, 0) == 1);
    CHECK(mb_win_front_needs_z_fallback(1, 1) == 0);
    CHECK(mb_win_front_needs_z_fallback(0, 0) == 0);
  }

  if (failed) return 1;
  printf("hotkey_and_single_instance_test: ok\n");
  return 0;
}
