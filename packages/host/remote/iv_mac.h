#ifndef IV_MAC_H
#define IV_MAC_H

#include "iv_host.h"
#include "../native/embed_flags.h"

#ifdef __cplusplus
extern "C" {
#endif

// Existing CPU text entry points exported by this target.
int32_t pion_host_shape(const char *, int64_t, double, int32_t, int32_t, double *, int32_t);
int32_t pion_host_atlas_put(int32_t, int32_t, int32_t, int32_t, const uint8_t *, int32_t);
int32_t pion_host_text_key(const char *, int64_t, double, int32_t, int32_t);
void mb_host_glyph(int32_t key, double *out);
void mb_host_glyph_put(int32_t key, int32_t x, int32_t y);
int32_t mb_host_atlas_generation(void);

// AppKit objects are local and borrowed. Text offsets are UTF-16. Events
// carry their native type, flags and timestamp. Null hit accepts the bounds.
typedef struct {
  uint32_t struct_size, abi_version;
  void *context;
  int (*hit)(void *, double x, double y);
  int (*event)(void *, void *ns_event, double x, double y);
  void (*text)(void *, int kind, const char *utf8, size_t length, int start, int count);
  void (*focus)(void *, int focused);
  void *(*children)(void *);
  void *(*focused_element)(void *);
  void *(*hit_element)(void *, double screen_x, double screen_y);
} iv_mac_input;

// Attach on the main thread to an existing NSView. Detach before releasing
// the callback context. The host positions the input view independently of
// the cropped output, and owns its accessibility tree.
// Pass MB_EMBED_WINDOW_CLICK_THROUGH (in flags, via iv_mac_attach or iv_mac_flags)
// to authorize hit_rects to toggle window.ignoresMouseEvents on a transparent
// borderless overlay window even when non-interactive backdrop views share the
// window; without that flag, only pure IVInputView-only overlays toggle it.
iv_result iv_mac_attach(void *parent, const iv_mac_input *input, int flags, void **view);
typedef void (*iv_mac_unhandled_key_fn)(int id, int keycode, int mods);
typedef int (*iv_mac_unhandled_key_handler_fn)(int id, int keycode, int mods, void *context);
void iv_mac_set_unhandled_key(void *view, int id, iv_mac_unhandled_key_fn callback);
void iv_mac_set_unhandled_key_handler(void *view, int id, iv_mac_unhandled_key_handler_fn callback, void *context);
void iv_mac_flags(void *view, int flags);
void iv_mac_set_hit_rects(void *view, const double *rects, int32_t count);
void iv_mac_ime(void *view, const char *utf8, size_t length, size_t start, size_t count,
                double x, double y, double width, double height);
void iv_mac_detach(void *view);
void iv_mac_frame_callback(void (*request)(void *), void *context);

#ifdef __cplusplus
}
#endif
#endif
