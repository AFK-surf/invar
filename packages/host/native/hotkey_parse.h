// Shared desktop global hotkey accelerator parser (macOS Carbon/CGEventTap & Win32 RegisterHotKey/LL hooks).
// Parses combo strings like "CmdOrCtrl+Shift+Space", "Alt+,", "Ctrl+Alt+1", "Super+P" AND
// single-modifier double-tap tokens like "DoubleMeta", "DoubleCmd", "DoubleCtrl", "DoubleAlt",
// "DoubleShift", "DoubleCmdOrCtrl" into canonical modifier bits and key ids, rejecting bare keys
// or unknown tokens.
// Note: punctuation keys map to physical US ANSI keycodes (kVK_ANSI_*) on macOS Carbon and
// layout-dependent virtual keys (VK_OEM_*) on Win32, matching standard accelerator conventions.
#ifndef MB_HOTKEY_PARSE_H
#define MB_HOTKEY_PARSE_H
#include <ctype.h>
#include <stdint.h>
#include <string.h>

enum {
  MB_HK_CMD   = 1u << 0,
  MB_HK_CTRL  = 1u << 1,
  MB_HK_ALT   = 1u << 2,
  MB_HK_SHIFT = 1u << 3,
  MB_HK_SUPER = 1u << 4,
};

enum {
  MB_HK_KEY_NONE = 0,
  // '0'..'9' (48..57), 'A'..'Z' (65..90), and US ANSI punctuation (, . / ; ' [ ] \ ` - =)
  // use their ASCII codes directly.
  MB_HK_KEY_F1 = 256,
  MB_HK_KEY_F2,
  MB_HK_KEY_F3,
  MB_HK_KEY_F4,
  MB_HK_KEY_F5,
  MB_HK_KEY_F6,
  MB_HK_KEY_F7,
  MB_HK_KEY_F8,
  MB_HK_KEY_F9,
  MB_HK_KEY_F10,
  MB_HK_KEY_F11,
  MB_HK_KEY_F12,
  MB_HK_KEY_SPACE,
  MB_HK_KEY_ENTER,
  MB_HK_KEY_TAB,
  MB_HK_KEY_ESCAPE,
  MB_HK_KEY_UP,
  MB_HK_KEY_DOWN,
  MB_HK_KEY_LEFT,
  MB_HK_KEY_RIGHT,
  MB_HK_KEY_BACKSPACE,
  MB_HK_KEY_DELETE,
  // Sentinel key for single-modifier global double-tap hotkeys (e.g. "DoubleMeta", "DoubleCtrl").
  // Intentionally maps to -1 in mb_hotkey_mac_keycode / mb_hotkey_win_vk so combo-only paths reject it.
  MB_HK_KEY_DOUBLE_TAP = 1024,
};

// Canonical 4-bit modifier mask for global single-modifier double-tap detection.
enum {
  MB_DT_META  = 1u << 0,  // Command on macOS, Win/Super on Windows
  MB_DT_CTRL  = 1u << 1,
  MB_DT_ALT   = 1u << 2,
  MB_DT_SHIFT = 1u << 3,
};

enum {
  MB_DT_WINDOW_MS   = 400u,  // max ms between 1st tap release and 2nd tap press
  MB_DT_HOLD_MAX_MS = 400u,  // max ms each modifier tap may be held down
};

typedef struct mb_dt_state {
  int phase;           // 0: idle, 1: first down, 2: first up, 3: second down
  uint32_t prev_mods;  // last observed 4-bit modifier mask
  uint64_t t_ms;       // monotonic ms timestamp of current phase entry
} mb_dt_state;

static inline void mb_dt_reset(mb_dt_state *st) {
  if (!st) return;
  st->phase = 0;
  st->prev_mods = 0;
  st->t_ms = 0;
}

// Cancels any in-progress tap sequence (e.g. intervening keydown, mouse click, or scroll) while
// preserving prev_mods so releasing an already-held modifier never falsely starts a new tap.
static inline void mb_dt_cancel(mb_dt_state *st) {
  if (!st) return;
  st->phase = 0;
  st->t_ms = 0;
}

static inline uint32_t mb_hotkey_double_tap_mask(uint32_t mods) {
  if (mods & (MB_HK_CMD | MB_HK_SUPER)) return MB_DT_META;
  if (mods & MB_HK_CTRL) return MB_DT_CTRL;
  if (mods & MB_HK_ALT) return MB_DT_ALT;
  if (mods & MB_HK_SHIFT) return MB_DT_SHIFT;
  return 0;
}

// Advances a single-modifier double-tap detector on a modifier bitmask update at monotonic `now_ms`.
// Returns 1 exactly once when the target modifier completes two clean solo taps within MB_DT_WINDOW_MS.
static inline int mb_dt_on_mods(mb_dt_state *st, uint32_t target, uint32_t mods, uint64_t now_ms) {
  if (!st || target == 0) return 0;
  uint32_t prev = st->prev_mods;
  st->prev_mods = mods;
  if (mods == prev) return 0;  // ignore auto-repeat / unrelated flags with unchanged 4-mod mask
  switch (st->phase) {
    case 0:
      if (prev == 0 && mods == target) {
        st->phase = 1;
        st->t_ms = now_ms;
      }
      return 0;
    case 1:
      if (mods == 0) {
        if (now_ms >= st->t_ms && (now_ms - st->t_ms) <= (uint64_t)MB_DT_HOLD_MAX_MS) {
          st->phase = 2;
          st->t_ms = now_ms;
        } else {
          st->phase = 0;
          st->t_ms = 0;
        }
      } else {
        st->phase = 0;
        st->t_ms = 0;
      }
      return 0;
    case 2:
      if (prev == 0 && mods == target) {
        if (now_ms >= st->t_ms && (now_ms - st->t_ms) <= (uint64_t)MB_DT_WINDOW_MS) {
          st->phase = 3;
          st->t_ms = now_ms;
        } else {
          // Prior single tap expired: treat this clean press as a fresh first tap.
          st->phase = 1;
          st->t_ms = now_ms;
        }
      } else {
        st->phase = 0;
        st->t_ms = 0;
      }
      return 0;
    case 3:
      if (mods == 0) {
        int fired = (now_ms >= st->t_ms && (now_ms - st->t_ms) <= (uint64_t)MB_DT_HOLD_MAX_MS) ? 1 : 0;
        st->phase = 0;
        st->t_ms = 0;
        return fired;
      }
      st->phase = 0;
      st->t_ms = 0;
      return 0;
    default:
      st->phase = 0;
      st->t_ms = 0;
      return 0;
  }
}

// Wrap-safe monotonic 64-bit millisecond clock extended from 32-bit OS event timestamps (e.g. Win32 KBDLLHOOKSTRUCT::time).
typedef struct mb_dt_clock32 {
  int init;
  uint32_t last32;
  uint64_t acc_ms;
} mb_dt_clock32;

static inline void mb_dt_clock32_reset(mb_dt_clock32 *c) {
  if (!c) return;
  c->init = 0;
  c->last32 = 0;
  c->acc_ms = 0;
}

static inline uint64_t mb_dt_clock32_advance(mb_dt_clock32 *c, uint32_t t32) {
  if (!c) return (uint64_t)t32;
  if (!c->init) {
    c->init = 1;
    c->last32 = t32;
    c->acc_ms = (uint64_t)t32;
    return c->acc_ms;
  }
  uint32_t delta = (uint32_t)(t32 - c->last32);
  if (delta <= 0x80000000u) {
    c->acc_ms += (uint64_t)delta;
    c->last32 = t32;
  }
  return c->acc_ms;
}

// Pure-C Windows physical modifier bit tracker + multi-slot double-tap dispatcher (zero Win32 headers,
// shared between win_life.h dedicated hook thread and cross-platform C unit tests).
enum { MB_DT_IDLE_RESYNC_MS = 5000u };

typedef struct mb_dt_slot {
  int used;
  int num_id;
  uint32_t dt_mask;
  mb_dt_state dt;
} mb_dt_slot;

typedef struct mb_dt_win_tracker {
  uint32_t phys_bits;
  uint64_t last_mod_ms;
  mb_dt_clock32 clk;
} mb_dt_win_tracker;

static inline void mb_dt_win_tracker_reset(mb_dt_win_tracker *tr, uint32_t init_phys) {
  if (!tr) return;
  tr->phys_bits = init_phys;
  tr->last_mod_ms = 0;
  mb_dt_clock32_reset(&tr->clk);
}

// Maps Win32 virtual key codes (VK_LWIN=0x5B, VK_RWIN=0x5C, VK_LCONTROL=0xA2, VK_RCONTROL=0xA3,
// VK_LMENU=0xA4, VK_RMENU=0xA5, VK_LSHIFT=0xA0, VK_RSHIFT=0xA1, generic VK_SHIFT=0x10/VK_CONTROL=0x11/VK_MENU=0x12)
// to physical bit index 0..7, or -1 for non-modifier keys.
static inline int mb_dt_win_vk_bit(uint32_t vk) {
  switch (vk) {
    case 0x5Bu: return 0;  // VK_LWIN
    case 0x5Cu: return 1;  // VK_RWIN
    case 0xA2u:
    case 0x11u: return 2;  // VK_LCONTROL / VK_CONTROL
    case 0xA3u: return 3;  // VK_RCONTROL
    case 0xA4u:
    case 0x12u: return 4;  // VK_LMENU / VK_MENU
    case 0xA5u: return 5;  // VK_RMENU
    case 0xA0u:
    case 0x10u: return 6;  // VK_LSHIFT / VK_SHIFT
    case 0xA1u: return 7;  // VK_RSHIFT
    default: return -1;
  }
}

static inline uint32_t mb_dt_win_mods_from_phys(uint32_t phys) {
  uint32_t mods = 0;
  if (phys & ((1u << 0) | (1u << 1))) mods |= MB_DT_META;
  if (phys & ((1u << 2) | (1u << 3))) mods |= MB_DT_CTRL;
  if (phys & ((1u << 4) | (1u << 5))) mods |= MB_DT_ALT;
  if (phys & ((1u << 6) | (1u << 7))) mods |= MB_DT_SHIFT;
  return mods;
}

static inline int mb_dt_win_needs_resync(const mb_dt_win_tracker *tr, int is_down, uint64_t now_ms) {
  return (tr && is_down && tr->last_mod_ms != 0 && now_ms >= tr->last_mod_ms &&
          (now_ms - tr->last_mod_ms) > (uint64_t)MB_DT_IDLE_RESYNC_MS) ? 1 : 0;
}

static inline void mb_dt_win_cancel_slots(mb_dt_slot *slots, int n_slots) {
  for (int i = 0; i < n_slots; i++) {
    if (slots[i].used) mb_dt_cancel(&slots[i].dt);
  }
}

// Processes a single keyboard hook event against `slots`, returning the number of fired slot num_ids written to `fired`.
static inline int mb_dt_win_step(mb_dt_win_tracker *tr, uint32_t vk, int is_down, int is_up, uint64_t now_ms,
                                 int has_os_sync, uint32_t os_sync_phys, mb_dt_slot *slots, int n_slots,
                                 int *fired, int max_fired) {
  if (!tr || !slots || n_slots <= 0) return 0;
  int bit = mb_dt_win_vk_bit(vk);
  if (bit < 0) {
    if (is_down) mb_dt_win_cancel_slots(slots, n_slots);
    return 0;
  }
  if (!is_down && !is_up) return 0;
  if (has_os_sync) {
    tr->phys_bits = os_sync_phys & ~(1u << bit);
    uint32_t healed_prev = mb_dt_win_mods_from_phys(tr->phys_bits);
    for (int i = 0; i < n_slots; i++) {
      if (slots[i].used) {
        mb_dt_cancel(&slots[i].dt);
        slots[i].dt.prev_mods = healed_prev;
      }
    }
  }
  tr->last_mod_ms = now_ms;
  if (is_down) tr->phys_bits |= (1u << bit);
  else tr->phys_bits &= ~(1u << bit);
  uint32_t mods = mb_dt_win_mods_from_phys(tr->phys_bits);
  int n = 0;
  for (int i = 0; i < n_slots; i++) {
    if (slots[i].used && mb_dt_on_mods(&slots[i].dt, slots[i].dt_mask, mods, now_ms)) {
      if (fired && n < max_fired) fired[n] = slots[i].num_id;
      n++;
    }
  }
  return n;
}

typedef struct mb_hotkey_spec {
  uint32_t mods;
  int key;
} mb_hotkey_spec;

static int mb_hk_ieq(const char *s, size_t n, const char *lit) {
  size_t ln = strlen(lit);
  if (n != ln) return 0;
  for (size_t i = 0; i < n; i++) {
    if (tolower((unsigned char)s[i]) != tolower((unsigned char)lit[i])) return 0;
  }
  return 1;
}

static uint32_t mb_hk_parse_mod(const char *tok, size_t n, int is_macos) {
  if (mb_hk_ieq(tok, n, "CmdOrCtrl") || mb_hk_ieq(tok, n, "CommandOrControl")) {
    return is_macos ? MB_HK_CMD : MB_HK_CTRL;
  }
  if (mb_hk_ieq(tok, n, "Cmd") || mb_hk_ieq(tok, n, "Command")) return MB_HK_CMD;
  if (mb_hk_ieq(tok, n, "Ctrl") || mb_hk_ieq(tok, n, "Control")) return MB_HK_CTRL;
  if (mb_hk_ieq(tok, n, "Alt") || mb_hk_ieq(tok, n, "Option")) return MB_HK_ALT;
  if (mb_hk_ieq(tok, n, "Shift")) return MB_HK_SHIFT;
  if (mb_hk_ieq(tok, n, "Super") || mb_hk_ieq(tok, n, "Meta") || mb_hk_ieq(tok, n, "Win")) return MB_HK_SUPER;
  return 0;
}

static int mb_hk_parse_key(const char *tok, size_t n) {
  if (n == 1) {
    unsigned char c = (unsigned char)tok[0];
    if (c >= 'a' && c <= 'z') return (int)(c - 'a' + 'A');
    if (c >= 'A' && c <= 'Z') return (int)c;
    if (c >= '0' && c <= '9') return (int)c;
    switch (c) {
      case ',':
      case '.':
      case '/':
      case ';':
      case '\'':
      case '[':
      case ']':
      case '\\':
      case '`':
      case '-':
      case '=':
        return (int)c;
      default:
        return MB_HK_KEY_NONE;
    }
  }
  if (n >= 2 && n <= 3 && (tok[0] == 'F' || tok[0] == 'f')) {
    int num = 0;
    for (size_t i = 1; i < n; i++) {
      if (tok[i] < '0' || tok[i] > '9') return MB_HK_KEY_NONE;
      num = num * 10 + (tok[i] - '0');
    }
    if (num >= 1 && num <= 12) return MB_HK_KEY_F1 + (num - 1);
    return MB_HK_KEY_NONE;
  }
  if (mb_hk_ieq(tok, n, "Space")) return MB_HK_KEY_SPACE;
  if (mb_hk_ieq(tok, n, "Enter") || mb_hk_ieq(tok, n, "Return")) return MB_HK_KEY_ENTER;
  if (mb_hk_ieq(tok, n, "Tab")) return MB_HK_KEY_TAB;
  if (mb_hk_ieq(tok, n, "Escape") || mb_hk_ieq(tok, n, "Esc")) return MB_HK_KEY_ESCAPE;
  if (mb_hk_ieq(tok, n, "Up")) return MB_HK_KEY_UP;
  if (mb_hk_ieq(tok, n, "Down")) return MB_HK_KEY_DOWN;
  if (mb_hk_ieq(tok, n, "Left")) return MB_HK_KEY_LEFT;
  if (mb_hk_ieq(tok, n, "Right")) return MB_HK_KEY_RIGHT;
  if (mb_hk_ieq(tok, n, "Backspace")) return MB_HK_KEY_BACKSPACE;
  if (mb_hk_ieq(tok, n, "Delete") || mb_hk_ieq(tok, n, "Del")) return MB_HK_KEY_DELETE;
  if (mb_hk_ieq(tok, n, "Comma")) return ',';
  if (mb_hk_ieq(tok, n, "Period")) return '.';
  if (mb_hk_ieq(tok, n, "Slash")) return '/';
  if (mb_hk_ieq(tok, n, "Semicolon")) return ';';
  if (mb_hk_ieq(tok, n, "Quote")) return '\'';
  if (mb_hk_ieq(tok, n, "LeftBracket") || mb_hk_ieq(tok, n, "BracketLeft")) return '[';
  if (mb_hk_ieq(tok, n, "RightBracket") || mb_hk_ieq(tok, n, "BracketRight")) return ']';
  if (mb_hk_ieq(tok, n, "Backslash")) return '\\';
  if (mb_hk_ieq(tok, n, "Backquote") || mb_hk_ieq(tok, n, "Grave")) return '`';
  if (mb_hk_ieq(tok, n, "Minus")) return '-';
  if (mb_hk_ieq(tok, n, "Equal") || mb_hk_ieq(tok, n, "Equals")) return '=';
  return MB_HK_KEY_NONE;
}

static uint32_t mb_hk_parse_double_tap(const char *tok, size_t n, int is_macos) {
  if (mb_hk_ieq(tok, n, "DoubleCmdOrCtrl") || mb_hk_ieq(tok, n, "DoubleCommandOrControl")) {
    return is_macos ? MB_HK_CMD : MB_HK_CTRL;
  }
  if (mb_hk_ieq(tok, n, "DoubleMeta") || mb_hk_ieq(tok, n, "DoubleCmd") || mb_hk_ieq(tok, n, "DoubleCommand") ||
      mb_hk_ieq(tok, n, "DoubleSuper") || mb_hk_ieq(tok, n, "DoubleWin")) {
    return is_macos ? MB_HK_CMD : MB_HK_SUPER;
  }
  if (mb_hk_ieq(tok, n, "DoubleControl") || mb_hk_ieq(tok, n, "DoubleCtrl")) return MB_HK_CTRL;
  if (mb_hk_ieq(tok, n, "DoubleAlt") || mb_hk_ieq(tok, n, "DoubleOption")) return MB_HK_ALT;
  if (mb_hk_ieq(tok, n, "DoubleShift")) return MB_HK_SHIFT;
  return 0;
}

// Parse accelerator string. Returns 1 on success, 0 if invalid or missing modifier/key.
static int mb_hotkey_parse(const char *accel, int is_macos, mb_hotkey_spec *out) {
  if (!accel || !*accel || !out) return 0;
  if (!strchr(accel, '+')) {
    const char *s = accel;
    const char *end = accel + strlen(accel);
    while (s < end && isspace((unsigned char)*s)) s++;
    while (end > s && isspace((unsigned char)end[-1])) end--;
    uint32_t dm = mb_hk_parse_double_tap(s, (size_t)(end - s), is_macos);
    if (dm != 0) {
      out->mods = dm;
      out->key = MB_HK_KEY_DOUBLE_TAP;
      return 1;
    }
    return 0;
  }
  uint32_t mods = 0;
  int key = MB_HK_KEY_NONE;
  const char *p = accel;
  while (1) {
    const char *plus = strchr(p, '+');
    const char *end = plus ? plus : p + strlen(p);
    const char *s = p;
    while (s < end && isspace((unsigned char)*s)) s++;
    while (end > s && isspace((unsigned char)end[-1])) end--;
    size_t n = (size_t)(end - s);
    if (n == 0) return 0;
    if (plus) {
      uint32_t m = mb_hk_parse_mod(s, n, is_macos);
      if (!m) return 0;
      mods |= m;
      p = plus + 1;
    } else {
      // Final token must be a key, never a modifier.
      if (mb_hk_parse_mod(s, n, is_macos) != 0) return 0;
      key = mb_hk_parse_key(s, n);
      if (key == MB_HK_KEY_NONE) return 0;
      break;
    }
  }
  if (mods == 0 || key == MB_HK_KEY_NONE) return 0;
  out->mods = mods;
  out->key = key;
  return 1;
}

// macOS Carbon virtual keycode for a parsed key, or -1 if unsupported.
static inline int mb_hotkey_mac_keycode(int key) {
  static const int alpha_vk[26] = {
    0x00, // A
    0x0B, // B
    0x08, // C
    0x02, // D
    0x0E, // E
    0x03, // F
    0x05, // G
    0x04, // H
    0x22, // I
    0x26, // J
    0x28, // K
    0x25, // L
    0x2E, // M
    0x2D, // N
    0x1F, // O
    0x23, // P
    0x0C, // Q
    0x0F, // R
    0x01, // S
    0x11, // T
    0x20, // U
    0x09, // V
    0x0D, // W
    0x07, // X
    0x10, // Y
    0x06, // Z
  };
  static const int digit_vk[10] = {
    0x1D, // 0
    0x12, // 1
    0x13, // 2
    0x14, // 3
    0x15, // 4
    0x17, // 5
    0x16, // 6
    0x1A, // 7
    0x1C, // 8
    0x19, // 9
  };
  static const int fn_vk[12] = {
    0x7A, // F1
    0x78, // F2
    0x63, // F3
    0x76, // F4
    0x60, // F5
    0x61, // F6
    0x62, // F7
    0x64, // F8
    0x65, // F9
    0x6D, // F10
    0x67, // F11
    0x6F, // F12
  };
  if (key >= 'A' && key <= 'Z') return alpha_vk[key - 'A'];
  if (key >= '0' && key <= '9') return digit_vk[key - '0'];
  if (key >= MB_HK_KEY_F1 && key <= MB_HK_KEY_F12) return fn_vk[key - MB_HK_KEY_F1];
  switch (key) {
    case MB_HK_KEY_SPACE:     return 0x31;
    case MB_HK_KEY_ENTER:     return 0x24;
    case MB_HK_KEY_TAB:       return 0x30;
    case MB_HK_KEY_ESCAPE:    return 0x35;
    case MB_HK_KEY_LEFT:      return 0x7B;
    case MB_HK_KEY_RIGHT:     return 0x7C;
    case MB_HK_KEY_DOWN:      return 0x7D;
    case MB_HK_KEY_UP:        return 0x7E;
    case MB_HK_KEY_BACKSPACE: return 0x33;
    case MB_HK_KEY_DELETE:    return 0x75;
    case ',':                 return 0x2B;
    case '.':                 return 0x2F;
    case '/':                 return 0x2C;
    case ';':                 return 0x29;
    case '\'':                return 0x27;
    case '[':                 return 0x21;
    case ']':                 return 0x1E;
    case '\\':                return 0x2A;
    case '`':                 return 0x32;
    case '-':                 return 0x1B;
    case '=':                 return 0x18;
    default: return -1;
  }
}

// macOS Carbon modifier flags (cmdKey=1<<8, shiftKey=1<<9, optionKey=1<<11, controlKey=1<<12).
static inline uint32_t mb_hotkey_mac_mods(uint32_t mods) {
  uint32_t out = 0;
  if (mods & (MB_HK_CMD | MB_HK_SUPER)) out |= (1u << 8);
  if (mods & MB_HK_SHIFT) out |= (1u << 9);
  if (mods & MB_HK_ALT) out |= (1u << 11);
  if (mods & MB_HK_CTRL) out |= (1u << 12);
  return out;
}

// Win32 virtual-key code for a parsed key, or -1 if unsupported.
static inline int mb_hotkey_win_vk(int key) {
  if (key >= 'A' && key <= 'Z') return key;
  if (key >= '0' && key <= '9') return key;
  if (key >= MB_HK_KEY_F1 && key <= MB_HK_KEY_F12) return 0x70 + (key - MB_HK_KEY_F1);
  switch (key) {
    case MB_HK_KEY_SPACE:     return 0x20;
    case MB_HK_KEY_ENTER:     return 0x0D;
    case MB_HK_KEY_TAB:       return 0x09;
    case MB_HK_KEY_ESCAPE:    return 0x1B;
    case MB_HK_KEY_LEFT:      return 0x25;
    case MB_HK_KEY_UP:        return 0x26;
    case MB_HK_KEY_RIGHT:     return 0x27;
    case MB_HK_KEY_DOWN:      return 0x28;
    case MB_HK_KEY_BACKSPACE: return 0x08;
    case MB_HK_KEY_DELETE:    return 0x2E;
    case ',':                 return 0xBC;
    case '.':                 return 0xBE;
    case '/':                 return 0xBF;
    case ';':                 return 0xBA;
    case '\'':                return 0xDE;
    case '[':                 return 0xDB;
    case ']':                 return 0xDD;
    case '\\':                return 0xDC;
    case '`':                 return 0xC0;
    case '-':                 return 0xBD;
    case '=':                 return 0xBB;
    default: return -1;
  }
}

// Win32 RegisterHotKey modifier flags (MOD_ALT=1, MOD_CONTROL=2, MOD_SHIFT=4, MOD_WIN=8).
static inline uint32_t mb_hotkey_win_mods(uint32_t mods) {
  uint32_t out = 0;
  if (mods & MB_HK_ALT) out |= 0x0001u;
  if (mods & MB_HK_CTRL) out |= 0x0002u;
  if (mods & MB_HK_SHIFT) out |= 0x0004u;
  if (mods & (MB_HK_CMD | MB_HK_SUPER)) out |= 0x0008u;
  return out;
}

#ifdef MB_HOTKEY_PARSE_TEST
#include <assert.h>
#include <stdio.h>

int main(void) {
  mb_hotkey_spec s;

  // CmdOrCtrl on macOS vs non-macOS
  assert(mb_hotkey_parse("CmdOrCtrl+Shift+Space", 1, &s) == 1);
  assert(s.mods == (MB_HK_CMD | MB_HK_SHIFT));
  assert(s.key == MB_HK_KEY_SPACE);
  assert(mb_hotkey_mac_keycode(s.key) == 0x31);
  assert(mb_hotkey_mac_mods(s.mods) == ((1u << 8) | (1u << 9)));

  assert(mb_hotkey_parse("CmdOrCtrl+Shift+Space", 0, &s) == 1);
  assert(s.mods == (MB_HK_CTRL | MB_HK_SHIFT));
  assert(s.key == MB_HK_KEY_SPACE);
  assert(mb_hotkey_win_vk(s.key) == 0x20);
  assert(mb_hotkey_win_mods(s.mods) == (0x0002u | 0x0004u));

  // Standard combos & case insensitivity
  assert(mb_hotkey_parse("Alt+K", 1, &s) == 1);
  assert(s.mods == MB_HK_ALT && s.key == 'K');
  assert(mb_hotkey_mac_keycode('K') == 0x28);
  assert(mb_hotkey_win_vk('K') == 'K');

  assert(mb_hotkey_parse("ctrl+alt+1", 0, &s) == 1);
  assert(s.mods == (MB_HK_CTRL | MB_HK_ALT) && s.key == '1');
  assert(mb_hotkey_mac_keycode('1') == 0x12);
  assert(mb_hotkey_win_vk('1') == '1');

  assert(mb_hotkey_parse("Super+P", 1, &s) == 1);
  assert(s.mods == MB_HK_SUPER && s.key == 'P');
  assert(mb_hotkey_mac_keycode('P') == 0x23);
  assert(mb_hotkey_win_mods(s.mods) == 0x0008u);

  // Function keys F1-F12
  for (int i = 1; i <= 12; i++) {
    char buf[32];
    snprintf(buf, sizeof buf, "Ctrl+F%d", i);
    assert(mb_hotkey_parse(buf, 0, &s) == 1);
    assert(s.mods == MB_HK_CTRL && s.key == MB_HK_KEY_F1 + (i - 1));
    assert(mb_hotkey_mac_keycode(s.key) >= 0);
    assert(mb_hotkey_win_vk(s.key) == 0x70 + (i - 1));
  }

  // Named keys
  assert(mb_hotkey_parse("Alt+Enter", 1, &s) == 1 && s.key == MB_HK_KEY_ENTER);
  assert(mb_hotkey_parse("Ctrl+Tab", 0, &s) == 1 && s.key == MB_HK_KEY_TAB);
  assert(mb_hotkey_parse("Shift+Escape", 1, &s) == 1 && s.key == MB_HK_KEY_ESCAPE);
  assert(mb_hotkey_parse("Alt+Up", 1, &s) == 1 && s.key == MB_HK_KEY_UP);
  assert(mb_hotkey_parse("Alt+Down", 1, &s) == 1 && s.key == MB_HK_KEY_DOWN);
  assert(mb_hotkey_parse("Alt+Left", 1, &s) == 1 && s.key == MB_HK_KEY_LEFT);
  assert(mb_hotkey_parse("Alt+Right", 1, &s) == 1 && s.key == MB_HK_KEY_RIGHT);

  // Invalid inputs rejected
  assert(mb_hotkey_parse(NULL, 1, &s) == 0);
  assert(mb_hotkey_parse("", 1, &s) == 0);
  assert(mb_hotkey_parse("K", 1, &s) == 0);
  assert(mb_hotkey_parse("Space", 0, &s) == 0);
  assert(mb_hotkey_parse("Ctrl+", 1, &s) == 0);
  assert(mb_hotkey_parse("+K", 1, &s) == 0);
  assert(mb_hotkey_parse("Ctrl++K", 1, &s) == 0);
  assert(mb_hotkey_parse("Ctrl+Shift", 1, &s) == 0);
  assert(mb_hotkey_parse("UnknownMod+K", 1, &s) == 0);
  assert(mb_hotkey_parse("Ctrl+F13", 1, &s) == 0);
  assert(mb_hotkey_parse("Ctrl+F0", 1, &s) == 0);
  assert(mb_hotkey_parse("Ctrl+UnknownKey", 1, &s) == 0);

  // Double-tap single-modifier tokens & state machine
  assert(mb_hotkey_parse("DoubleMeta", 1, &s) == 1 && s.key == MB_HK_KEY_DOUBLE_TAP &&
         mb_hotkey_double_tap_mask(s.mods) == MB_DT_META);
  mb_dt_state dt;
  mb_dt_reset(&dt);
  assert(mb_dt_on_mods(&dt, MB_DT_META, MB_DT_META, 100) == 0);
  assert(mb_dt_on_mods(&dt, MB_DT_META, 0, 150) == 0);
  mb_dt_cancel(&dt);
  assert(mb_dt_on_mods(&dt, MB_DT_META, MB_DT_META, 220) == 0);
  assert(mb_dt_on_mods(&dt, MB_DT_META, 0, 260) == 0);
  assert(mb_dt_on_mods(&dt, MB_DT_META, MB_DT_META, 350) == 0);
  assert(mb_dt_on_mods(&dt, MB_DT_META, 0, 400) == 1);

  // 32-bit wrap-safe clock + Windows physical-modifier double-tap tracker
  mb_dt_clock32 clk;
  mb_dt_clock32_reset(&clk);
  assert(mb_dt_clock32_advance(&clk, 0xFFFFFFF0u) == 0xFFFFFFF0ULL);
  assert(mb_dt_clock32_advance(&clk, 0x00000010u) == 0x100000010ULL);
  mb_dt_win_tracker tr;
  mb_dt_win_tracker_reset(&tr, 0u);
  mb_dt_slot slots[1];
  memset(slots, 0, sizeof slots);
  slots[0].used = 1;
  slots[0].num_id = 7;
  slots[0].dt_mask = MB_DT_CTRL;
  mb_dt_reset(&slots[0].dt);
  int fired[1] = {0};
  assert(mb_dt_win_step(&tr, 0xA2u, 1, 0, 100u, 0, 0u, slots, 1, fired, 1) == 0);
  assert(mb_dt_win_step(&tr, 0xA2u, 0, 1, 140u, 0, 0u, slots, 1, fired, 1) == 0);
  assert(mb_dt_win_needs_resync(&tr, 1, 1000u) == 0);
  assert(mb_dt_win_needs_resync(&tr, 1, 7000u) == 1);
  assert(mb_dt_win_step(&tr, 0xA2u, 1, 0, 220u, 0, 0u, slots, 1, fired, 1) == 0);
  assert(mb_dt_win_step(&tr, 0xA2u, 0, 1, 260u, 0, 0u, slots, 1, fired, 1) == 1 && fired[0] == 7);

  printf("hotkey_parse_test: all assertions passed\n");
  return 0;
}
#endif
#endif // MB_HOTKEY_PARSE_H
