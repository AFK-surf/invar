// Cross-platform unit tests for packages/host/native/hotkey_parse.h (including US ANSI
// punctuation & editing keys checked against native macOS Carbon / Win32 SDK constants)
// and packages/host/native/single_instance_env.h (MBUI_NO_SINGLE_INSTANCE & MBUI_SINGLE_INSTANCE).
#include <stdio.h>
#include <stdlib.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#elif defined(__APPLE__)
#include <Carbon/Carbon.h>
#endif

#include "hotkey_parse.h"
#include "single_instance_env.h"
#include "notice_front.h"
#include "win_fg_take.h"
#include "win_reveal.h"

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

int main(void) {
  mb_hotkey_spec s;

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

  // 4. Single-instance env flag predicates (MBUI_NO_SINGLE_INSTANCE / MBUI_SINGLE_INSTANCE).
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
#endif

  // Windows toast foreground intent, deferred front while cloaked (`held != 0`), and op=2 return contract.
  {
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

    // First frame presented (`held` 1 -> 2), then uncloak fails once (front stays pending),
    // then uncloak succeeds and consumes `front_on_uncloak` while `intent_at` is still fresh.
    int win0_rev = 0, sub = 0, pres = 0, retries = 0, want = 0;
    double paced_at = -1.0, paced_margin = 0.0;
    mb_win_on_present_result(1, 1, 1, 0, 0, 640.0, 480.0, 5020.0, &held, &win0_rev, &sub, &pres, &retries, &want,
                             &paced_at, &paced_margin);
    CHECK(held == 2);
    CHECK(!mb_win_front_take_on_uncloak(0, 0, 0, &front_on_uncloak));
    CHECK(front_on_uncloak == 1);  // kept until uncloak actually succeeds
    CHECK(mb_win_front_take_on_uncloak(1, 0, 0, &front_on_uncloak) == 1);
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
