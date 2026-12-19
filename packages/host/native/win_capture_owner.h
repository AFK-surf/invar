#ifndef INVAR_WIN_CAPTURE_OWNER_H
#define INVAR_WIN_CAPTURE_OWNER_H

#include <stdint.h>
#include <windows.h>

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011u
#endif

// Validation and affinity-restore helpers for Windows embedded display-capture owners.
//
// An embedded surface (child HWND or headless shared texture) does not own a top-level
// window of its own. The embedder registers the top-level window hosting the surface via
// `mb_embed_set_capture_owner(wid, top_level_hwnd)`. The host validates that the HWND is
// a live, in-process, non-child, non-message-only root window and pins its thread ID so
// HWND reuse across threads/processes or mid-stream destruction is detected fail-closed.

// Whether an embedded surface slot can register a capture owner or start a display capture stream:
// must be live (child HWND or headless shared texture) and not closing.
// Headless texture surfaces have `h == NULL`, so callers pass `win_slot_live(s)` rather than
// `win_slot_open(wid)` (which requires a non-NULL HWND).
static inline int mb_win_capture_embed_surface_ok(int is_live, int is_closing, int is_embedded_child,
                                                  int is_embedded_texture) {
  return is_live && !is_closing && (is_embedded_child || is_embedded_texture) ? 1 : 0;
}

static inline int mb_win_capture_owner_validate(HWND h, DWORD *out_tid) {
  if (out_tid) *out_tid = 0;
  if (!h || !IsWindow(h)) return 0;
  DWORD pid = 0;
  DWORD tid = GetWindowThreadProcessId(h, &pid);
  if (!tid || pid != GetCurrentProcessId()) return 0;
  if ((GetWindowLongPtrW(h, GWL_STYLE) & WS_CHILD) != 0) return 0;
  if (GetAncestor(h, GA_ROOT) != h) return 0;
  HWND desktop = GetDesktopWindow();
  if (!desktop || GetAncestor(h, GA_PARENT) != desktop) return 0;
  if (out_tid) *out_tid = tid;
  return 1;
}

static inline int mb_win_capture_owner_still_valid(HWND h, DWORD expected_tid) {
  if (!h || !expected_tid) return 0;
  DWORD tid = 0;
  if (!mb_win_capture_owner_validate(h, &tid)) return 0;
  return tid == expected_tid ? 1 : 0;
}

// Decides whether finishing the last capture stream on `owner` should restore `previous_affinity`.
// Skips restoring when `previous_affinity` was already `WDA_EXCLUDEFROMCAPTURE`, or when
// `GetWindowDisplayAffinity` succeeded and reports a value other than `WDA_EXCLUDEFROMCAPTURE`
// (meaning the embedder changed the window's affinity mid-stream). When the query fails (which
// Windows can do on non-layered windows), restores `previous_affinity` so standalone non-layered
// windows are never left permanently excluded from capture.
static inline int mb_win_capture_should_restore_affinity(int affinity_query_ok, DWORD current_affinity,
                                                         DWORD previous_affinity) {
  if (previous_affinity == WDA_EXCLUDEFROMCAPTURE) return 0;
  if (affinity_query_ok && current_affinity != WDA_EXCLUDEFROMCAPTURE) return 0;
  return 1;
}

#endif
