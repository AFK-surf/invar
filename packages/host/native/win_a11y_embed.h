// Headless embed accessibility snapshot & action dispatch contract for Windows
// (`win_a11y.cpp` / `win.h`). Allows a host compositor (e.g., an external-texture
// host view with no child HWND) to receive committed Invar semantic trees with
// viewport-clipped offscreen flags and route assistive/automation actions back
// into Invar.
//
// Threading & lifetime contract:
// - All functions and the `mb_embed_a11y_tree_fn` callback run on the Windows UI thread.
// - The `nodes` array and all `const wchar_t *` pointers inside `MbEmbedA11yNode` are
//   borrowed and valid strictly for the duration of the synchronous callback invocation;
//   hosts that retain tree state must copy any strings/fields they need.
// - `label_len`, `value_len`, and `description_len` report exact UTF-16 code-unit lengths
//   (including any embedded NULs); all string pointers remain NUL-terminated for convenience.
// - `mb_embed_a11y_action` and `mb_embed_a11y_set_text` operate only on reachable,
//   non-virtual, enabled nodes exported in the latest snapshot while `host_enabled` is on.
#pragma once
#include <stdint.h>
#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  int32_t id;
  int32_t parent_id;
  const wchar_t *role;
  const wchar_t *label;
  int32_t label_len;
  const wchar_t *value;
  int32_t value_len;
  const wchar_t *description;
  int32_t description_len;
  const wchar_t *flags;
  const wchar_t *actions;
  double x;
  double y;
  double w;
  double h;
  int32_t offscreen;
  int32_t has_range;
  double range_min;
  double range_val;
  double range_max;
  int32_t controls_id;
} MbEmbedA11yNode;

typedef void (*mb_embed_a11y_tree_fn)(int32_t wid,
                                      int32_t focused_id,
                                      const MbEmbedA11yNode *nodes,
                                      int32_t count);

void mb_embed_set_a11y_callback(mb_embed_a11y_tree_fn fn);
void mb_embed_set_a11y_enabled(int32_t wid, int32_t enabled);
int32_t mb_embed_a11y_action(int32_t wid, int32_t node_id, const char *action);
int32_t mb_embed_a11y_set_text(int32_t wid, int32_t node_id, const uint16_t *utf16, int32_t len);

#ifdef __cplusplus
}
#endif
