// Native Wayland zwlr_layer_shell_v1 positioning for floating/panel/borderless secondary windows.
// Self-contained (zero external gtk4-layer-shell runtime/build dependency): probes the compositor's
// wl_registry for zwlr_layer_shell_v1 (v1..v4) on a private event queue, and when present, interposes
// libwayland-client's wl_proxy_* entry points solely for wl_surface objects explicitly registered as
// layer-shell overlays so GTK4 creates a zwlr_layer_surface_v1 (layer=OVERLAY, anchor=TOP|LEFT,
// exclusive_zone=-1, output-local logical margin + size) instead of an xdg_toplevel.
// Activatable overlays use EXCLUSIVE keyboard interactivity while visible so compositors (e.g. Sway)
// deliver keyboard input immediately without bouncing focus back to the prior toplevel; non-activating
// overlays ("noActivate": true) start with NONE so they never steal focus on map, and upgrade to
// EXCLUSIVE only when explicitly focused via window_focus_no_activate / window_front_here.
// When zwlr_layer_shell_v1 is absent (e.g. pure GNOME Mutter), no wl_surface is registered and all
// calls pass straight through to standard xdg_toplevel.
#ifndef MB_LINUX_WAYLAND_LAYER_H
#define MB_LINUX_WAYLAND_LAYER_H

#ifdef GDK_WINDOWING_WAYLAND
#include <dlfcn.h>
#include <gdk/wayland/gdkwayland.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include <wayland-client-core.h>
#include <wayland-client-protocol.h>
#include "linux_frame_math.h"

// ---- wlr-layer-shell-unstable-v1 protocol wire definitions (v1..v4) ----
enum {
  MB_WLR_LAYER_BACKGROUND = 0,
  MB_WLR_LAYER_BOTTOM = 1,
  MB_WLR_LAYER_TOP = 2,
  MB_WLR_LAYER_OVERLAY = 3,
};

enum {
  MB_WLR_ANCHOR_TOP = 1,
  MB_WLR_ANCHOR_BOTTOM = 2,
  MB_WLR_ANCHOR_LEFT = 4,
  MB_WLR_ANCHOR_RIGHT = 8,
};

enum {
  MB_WLR_KB_NONE = 0,
  MB_WLR_KB_EXCLUSIVE = 1,
  MB_WLR_KB_ON_DEMAND = 2,  // since v4
};

// zwlr_layer_shell_v1 opcodes
enum {
  MB_WLR_SHELL_GET_LAYER_SURFACE = 0,
  MB_WLR_SHELL_DESTROY = 1,  // since v3
};

// zwlr_layer_surface_v1 opcodes
enum {
  MB_WLR_SURF_SET_SIZE = 0,
  MB_WLR_SURF_SET_ANCHOR = 1,
  MB_WLR_SURF_SET_EXCLUSIVE_ZONE = 2,
  MB_WLR_SURF_SET_MARGIN = 3,
  MB_WLR_SURF_SET_KB_INTERACTIVITY = 4,
  MB_WLR_SURF_GET_POPUP = 5,
  MB_WLR_SURF_ACK_CONFIGURE = 6,
  MB_WLR_SURF_DESTROY = 7,
  MB_WLR_SURF_SET_LAYER = 8,  // since v2
};

// xdg_wm_base / xdg_surface / xdg_toplevel opcodes used by GTK4
enum {
  MB_XDG_WM_BASE_GET_XDG_SURFACE = 2,
  MB_XDG_SURFACE_DESTROY = 0,
  MB_XDG_SURFACE_GET_TOPLEVEL = 1,
  MB_XDG_SURFACE_GET_POPUP = 2,
  MB_XDG_SURFACE_SET_WINDOW_GEOMETRY = 3,
  MB_XDG_SURFACE_ACK_CONFIGURE = 4,
  MB_XDG_TOPLEVEL_DESTROY = 0,
  MB_XDG_TOPLEVEL_STATE_ACTIVATED = 4,
};

struct mb_zwlr_layer_shell_v1;
struct mb_zwlr_layer_surface_v1;

struct mb_zwlr_layer_surface_v1_listener {
  void (*configure)(void *data, struct mb_zwlr_layer_surface_v1 *surf,
                    uint32_t serial, uint32_t width, uint32_t height);
  void (*closed)(void *data, struct mb_zwlr_layer_surface_v1 *surf);
};

struct mb_xdg_surface_listener {
  void (*configure)(void *data, void *xdg_surface, uint32_t serial);
};

struct mb_xdg_toplevel_listener {
  void (*configure)(void *data, void *xdg_toplevel,
                    int32_t width, int32_t height, struct wl_array *states);
  void (*close)(void *data, void *xdg_toplevel);
  void (*configure_bounds)(void *data, void *xdg_toplevel, int32_t width, int32_t height);
  void (*wm_capabilities)(void *data, void *xdg_toplevel, struct wl_array *capabilities);
};

static const struct wl_interface mb_wl_xdg_popup_stub_interface = {
    "xdg_popup", 1, 0, NULL, 0, NULL,
};
static const struct wl_interface mb_zwlr_layer_surface_v1_interface;

static const struct wl_interface *mb_wlr_null_types[4] = {NULL, NULL, NULL, NULL};
static const struct wl_interface *mb_wlr_get_layer_surface_types[5] = {
    &mb_zwlr_layer_surface_v1_interface,
    &wl_surface_interface,
    &wl_output_interface,
    NULL,
    NULL,
};
static const struct wl_interface *mb_wlr_get_popup_types[1] = {
    &mb_wl_xdg_popup_stub_interface,
};

static const struct wl_message mb_zwlr_layer_shell_v1_requests[2] = {
    {"get_layer_surface", "no?ous", mb_wlr_get_layer_surface_types},
    {"destroy", "3", mb_wlr_null_types},
};

static const struct wl_interface mb_zwlr_layer_shell_v1_interface = {
    "zwlr_layer_shell_v1", 4, 2, mb_zwlr_layer_shell_v1_requests, 0, NULL,
};

static const struct wl_message mb_zwlr_layer_surface_v1_requests[9] = {
    {"set_size", "uu", mb_wlr_null_types},
    {"set_anchor", "u", mb_wlr_null_types},
    {"set_exclusive_zone", "i", mb_wlr_null_types},
    {"set_margin", "iiii", mb_wlr_null_types},
    {"set_keyboard_interactivity", "u", mb_wlr_null_types},
    {"get_popup", "o", mb_wlr_get_popup_types},
    {"ack_configure", "u", mb_wlr_null_types},
    {"destroy", "", mb_wlr_null_types},
    {"set_layer", "2u", mb_wlr_null_types},
};

static const struct wl_message mb_zwlr_layer_surface_v1_events[2] = {
    {"configure", "uuu", mb_wlr_null_types},
    {"closed", "", mb_wlr_null_types},
};

static const struct wl_interface mb_zwlr_layer_surface_v1_interface = {
    "zwlr_layer_surface_v1", 4, 9, mb_zwlr_layer_surface_v1_requests, 2, mb_zwlr_layer_surface_v1_events,
};

// ---- Real libwayland-client entry points resolved via RTLD_NEXT ----
typedef struct wl_proxy *(*mb_fn_marshal_array_flags)(
    struct wl_proxy *, uint32_t, const struct wl_interface *, uint32_t, uint32_t, union wl_argument *);
typedef int (*mb_fn_add_listener)(struct wl_proxy *, void (**)(void), void *);
typedef const void *(*mb_fn_get_listener)(struct wl_proxy *);
typedef void (*mb_fn_destroy)(struct wl_proxy *);
typedef const char *(*mb_fn_get_class)(struct wl_proxy *);
typedef uint32_t (*mb_fn_get_id)(struct wl_proxy *);
typedef void *(*mb_fn_get_user_data)(struct wl_proxy *);
typedef void (*mb_fn_set_user_data)(struct wl_proxy *, void *);
typedef uint32_t (*mb_fn_get_version)(struct wl_proxy *);
typedef void (*mb_fn_set_queue)(struct wl_proxy *, struct wl_event_queue *);
typedef const char *const *(*mb_fn_get_tag)(struct wl_proxy *);
typedef void (*mb_fn_set_tag)(struct wl_proxy *, const char *const *);

static struct {
  mb_fn_marshal_array_flags marshal_array_flags;
  mb_fn_add_listener add_listener;
  mb_fn_get_listener get_listener;
  mb_fn_destroy destroy;
  mb_fn_get_class get_class;
  mb_fn_get_id get_id;
  mb_fn_get_user_data get_user_data;
  mb_fn_set_user_data set_user_data;
  mb_fn_get_version get_version;
  mb_fn_set_queue set_queue;
  mb_fn_get_tag get_tag;
  mb_fn_set_tag set_tag;
} mb_wl_real;

static pthread_once_t mb_wl_real_once = PTHREAD_ONCE_INIT;

static void mb_wl_resolve_from(void *h) {
  if (!mb_wl_real.marshal_array_flags)
    *(void **)&mb_wl_real.marshal_array_flags = dlsym(h, "wl_proxy_marshal_array_flags");
  if (!mb_wl_real.add_listener)
    *(void **)&mb_wl_real.add_listener = dlsym(h, "wl_proxy_add_listener");
  if (!mb_wl_real.get_listener)
    *(void **)&mb_wl_real.get_listener = dlsym(h, "wl_proxy_get_listener");
  if (!mb_wl_real.destroy)
    *(void **)&mb_wl_real.destroy = dlsym(h, "wl_proxy_destroy");
  if (!mb_wl_real.get_class)
    *(void **)&mb_wl_real.get_class = dlsym(h, "wl_proxy_get_class");
  if (!mb_wl_real.get_id)
    *(void **)&mb_wl_real.get_id = dlsym(h, "wl_proxy_get_id");
  if (!mb_wl_real.get_user_data)
    *(void **)&mb_wl_real.get_user_data = dlsym(h, "wl_proxy_get_user_data");
  if (!mb_wl_real.set_user_data)
    *(void **)&mb_wl_real.set_user_data = dlsym(h, "wl_proxy_set_user_data");
  if (!mb_wl_real.get_version)
    *(void **)&mb_wl_real.get_version = dlsym(h, "wl_proxy_get_version");
  if (!mb_wl_real.set_queue)
    *(void **)&mb_wl_real.set_queue = dlsym(h, "wl_proxy_set_queue");
  if (!mb_wl_real.get_tag)
    *(void **)&mb_wl_real.get_tag = dlsym(h, "wl_proxy_get_tag");
  if (!mb_wl_real.set_tag)
    *(void **)&mb_wl_real.set_tag = dlsym(h, "wl_proxy_set_tag");
}

static void mb_wl_resolve_real(void) {
  mb_wl_resolve_from(RTLD_NEXT);
  if (!mb_wl_real.marshal_array_flags) {
    void *h = dlopen("libwayland-client.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (h) mb_wl_resolve_from(h);
  }
}

static inline void mb_wl_ensure_real(void) {
  pthread_once(&mb_wl_real_once, mb_wl_resolve_real);
}

// ---- Low-level zwlr_layer_shell_v1 / wl_surface helpers calling real_* directly (zero recursion) ----
static inline void mb_wl_real_surface_commit(struct wl_surface *surf) {
  if (!surf || !mb_wl_real.marshal_array_flags) return;
  uint32_t ver = mb_wl_real.get_version ? mb_wl_real.get_version((struct wl_proxy *)surf) : 1;
  mb_wl_real.marshal_array_flags((struct wl_proxy *)surf, WL_SURFACE_COMMIT, NULL, ver, 0, NULL);
}

// Clears any stale pending or committed buffer on a role-less wl_surface (e.g. an in-flight
// Mesa EGL SwapBuffers commit that landed right after hide destroyed the previous layer_surface).
// wlr-layer-shell forbids a non-NULL buffer on the surface before the initial configure+ack.
static inline void mb_wl_real_surface_detach_buffer(struct wl_surface *surf) {
  if (!surf || !mb_wl_real.marshal_array_flags) return;
  uint32_t ver = mb_wl_real.get_version ? mb_wl_real.get_version((struct wl_proxy *)surf) : 1;
  union wl_argument args[3];
  args[0].o = NULL;
  args[1].i = 0;
  args[2].i = 0;
  mb_wl_real.marshal_array_flags((struct wl_proxy *)surf, WL_SURFACE_ATTACH, NULL, ver, 0, args);
  mb_wl_real.marshal_array_flags((struct wl_proxy *)surf, WL_SURFACE_COMMIT, NULL, ver, 0, NULL);
}

static inline struct mb_zwlr_layer_surface_v1 *mb_wlr_get_layer_surface(
    struct mb_zwlr_layer_shell_v1 *shell, struct wl_surface *surf,
    struct wl_output *output, uint32_t layer, const char *ns, uint32_t ver) {
  if (!shell || !surf || !mb_wl_real.marshal_array_flags) return NULL;
  union wl_argument args[5];
  args[0].n = 0;
  args[1].o = (struct wl_object *)surf;
  args[2].o = (struct wl_object *)output;
  args[3].u = layer;
  args[4].s = ns ? ns : "invar-overlay";
  return (struct mb_zwlr_layer_surface_v1 *)mb_wl_real.marshal_array_flags(
      (struct wl_proxy *)shell, MB_WLR_SHELL_GET_LAYER_SURFACE,
      &mb_zwlr_layer_surface_v1_interface, ver, 0, args);
}

static inline void mb_wlr_surf_set_size(struct mb_zwlr_layer_surface_v1 *ls, uint32_t w, uint32_t h, uint32_t ver) {
  if (!ls || !mb_wl_real.marshal_array_flags) return;
  union wl_argument args[2];
  args[0].u = w;
  args[1].u = h;
  mb_wl_real.marshal_array_flags((struct wl_proxy *)ls, MB_WLR_SURF_SET_SIZE, NULL, ver, 0, args);
}

static inline void mb_wlr_surf_set_anchor(struct mb_zwlr_layer_surface_v1 *ls, uint32_t anchor, uint32_t ver) {
  if (!ls || !mb_wl_real.marshal_array_flags) return;
  union wl_argument args[1];
  args[0].u = anchor;
  mb_wl_real.marshal_array_flags((struct wl_proxy *)ls, MB_WLR_SURF_SET_ANCHOR, NULL, ver, 0, args);
}

static inline void mb_wlr_surf_set_exclusive_zone(struct mb_zwlr_layer_surface_v1 *ls, int32_t zone, uint32_t ver) {
  if (!ls || !mb_wl_real.marshal_array_flags) return;
  union wl_argument args[1];
  args[0].i = zone;
  mb_wl_real.marshal_array_flags((struct wl_proxy *)ls, MB_WLR_SURF_SET_EXCLUSIVE_ZONE, NULL, ver, 0, args);
}

static inline void mb_wlr_surf_set_margin(
    struct mb_zwlr_layer_surface_v1 *ls, int32_t top, int32_t right, int32_t bottom, int32_t left, uint32_t ver) {
  if (!ls || !mb_wl_real.marshal_array_flags) return;
  union wl_argument args[4];
  args[0].i = top;
  args[1].i = right;
  args[2].i = bottom;
  args[3].i = left;
  mb_wl_real.marshal_array_flags((struct wl_proxy *)ls, MB_WLR_SURF_SET_MARGIN, NULL, ver, 0, args);
}

static inline void mb_wlr_surf_set_kb(struct mb_zwlr_layer_surface_v1 *ls, uint32_t mode, uint32_t ver) {
  if (!ls || !mb_wl_real.marshal_array_flags) return;
  union wl_argument args[1];
  args[0].u = mode;
  mb_wl_real.marshal_array_flags((struct wl_proxy *)ls, MB_WLR_SURF_SET_KB_INTERACTIVITY, NULL, ver, 0, args);
}

static inline void mb_wlr_surf_get_popup(struct mb_zwlr_layer_surface_v1 *ls, struct wl_proxy *popup, uint32_t ver) {
  if (!ls || !popup || !mb_wl_real.marshal_array_flags) return;
  union wl_argument args[1];
  args[0].o = (struct wl_object *)popup;
  mb_wl_real.marshal_array_flags((struct wl_proxy *)ls, MB_WLR_SURF_GET_POPUP, NULL, ver, 0, args);
}

static inline void mb_wlr_surf_ack_configure(struct mb_zwlr_layer_surface_v1 *ls, uint32_t serial, uint32_t ver) {
  if (!ls || !mb_wl_real.marshal_array_flags) return;
  union wl_argument args[1];
  args[0].u = serial;
  mb_wl_real.marshal_array_flags((struct wl_proxy *)ls, MB_WLR_SURF_ACK_CONFIGURE, NULL, ver, 0, args);
}

static inline void mb_wlr_surf_destroy(struct mb_zwlr_layer_surface_v1 *ls, uint32_t ver) {
  if (!ls || !mb_wl_real.marshal_array_flags) return;
  mb_wl_real.marshal_array_flags(
      (struct wl_proxy *)ls, MB_WLR_SURF_DESTROY, NULL, ver, WL_MARSHAL_FLAG_DESTROY, NULL);
}

// ---- Registry discovery & layer slot / fake proxy state ----
#define MB_WL_MAX_SLOTS 32
#define MB_WL_MAX_FAKES 128
#define MB_WL_FAKE_MAGIC 0x4D42574Cu

enum {
  MB_WL_FAKE_NONE = 0,
  MB_WL_FAKE_XDG_SURFACE = 1,
  MB_WL_FAKE_XDG_TOPLEVEL = 2,
  MB_WL_FAKE_AUX = 3,
  MB_WL_FAKE_CALLBACK = 4,
};

typedef struct MbWlFakeProxy {
  const struct wl_interface *iface;  // first field matches wl_object ABI
  uint32_t magic;
  int alive;
  int kind;
  int slot_idx;
  uint32_t version;
  uint32_t cb_serial;
  guint idle_id;
  void *user_data;
  const void *listener;
  void *listener_data;
  const char *const *tag;
} MbWlFakeProxy;

typedef struct MbWlLayerSlot {
  int active;
  int wid;
  GtkWidget *win;
  GdkDisplay *disp;
  struct wl_surface *wl_surf;
  double req_x, req_y, req_w, req_h;
  int has_frame;
  int no_activate;
  struct mb_zwlr_layer_surface_v1 *layer_surf;
  struct wl_output *bound_output;
  int applied_valid;
  int32_t applied_left, applied_top;
  uint32_t applied_w, applied_h;
  MbWlFakeProxy *fake_surface;
  MbWlFakeProxy *fake_toplevel;
  uint32_t last_serial;
  uint32_t last_acked_serial;
  int has_acked;
  int configured;
  int focused;
  uint32_t kb_mode;
  int remapping;
  int fell_back_xdg;
} MbWlLayerSlot;

static pthread_mutex_t mb_wl_mu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t mb_wl_next_cb_serial = 0;
static int mb_wl_intercept_active = 0;  // atomic fast-path counter
static MbWlFakeProxy mb_wl_fakes[MB_WL_MAX_FAKES];
static MbWlLayerSlot mb_wl_slots[MB_WL_MAX_SLOTS];

static struct {
  struct wl_display *probed_disp;
  struct mb_zwlr_layer_shell_v1 *layer_shell;
  uint32_t layer_shell_name;
  uint32_t layer_shell_ver;
} mb_wl_reg;

static inline MbWlFakeProxy *mb_wl_as_fake(struct wl_proxy *p) {
  if (!p) return NULL;
  uintptr_t addr = (uintptr_t)p;
  uintptr_t lo = (uintptr_t)&mb_wl_fakes[0];
  uintptr_t hi = (uintptr_t)&mb_wl_fakes[MB_WL_MAX_FAKES];
  if (addr >= lo && addr < hi && ((addr - lo) % sizeof(MbWlFakeProxy)) == 0) {
    return (MbWlFakeProxy *)p;
  }
  return NULL;
}

static MbWlFakeProxy *mb_wl_fake_alloc_locked(
    int kind, int slot_idx, const struct wl_interface *iface, uint32_t version) {
  for (int i = 0; i < MB_WL_MAX_FAKES; i++) {
    if (!mb_wl_fakes[i].alive) {
      memset(&mb_wl_fakes[i], 0, sizeof mb_wl_fakes[i]);
      mb_wl_fakes[i].iface = iface;
      mb_wl_fakes[i].magic = MB_WL_FAKE_MAGIC;
      mb_wl_fakes[i].alive = 1;
      mb_wl_fakes[i].kind = kind;
      mb_wl_fakes[i].slot_idx = slot_idx;
      mb_wl_fakes[i].version = version;
      return &mb_wl_fakes[i];
    }
  }
  return NULL;
}

static void mb_wl_fake_free_locked(MbWlFakeProxy *fp) {
  if (!fp) return;
  fp->alive = 0;
  fp->magic = 0;
  fp->listener = NULL;
  fp->listener_data = NULL;
  fp->user_data = NULL;
  fp->tag = NULL;
  fp->slot_idx = -1;
}

static void mb_wl_recount_active_locked(void) {
  int n = 0;
  for (int i = 0; i < MB_WL_MAX_SLOTS; i++) {
    if (mb_wl_slots[i].active) n++;
  }
  for (int i = 0; i < MB_WL_MAX_FAKES; i++) {
    if (mb_wl_fakes[i].alive) n++;
  }
  __atomic_store_n(&mb_wl_intercept_active, n, __ATOMIC_RELEASE);
}

// ---- zwlr_layer_shell_v1 registry probe (private queue, zero GTK4 queue re-entrancy) ----
typedef struct MbWlRegProbe {
  struct wl_registry *reg;
  struct mb_zwlr_layer_shell_v1 *shell;
  uint32_t name;
  uint32_t ver;
} MbWlRegProbe;

static void mb_wl_probe_global(
    void *data, struct wl_registry *reg, uint32_t name, const char *interface, uint32_t version) {
  MbWlRegProbe *p = (MbWlRegProbe *)data;
  if (!p || !interface) return;
  if (strcmp(interface, "zwlr_layer_shell_v1") == 0 && !p->shell) {
    uint32_t bind_ver = version < 4 ? version : 4;
    if (bind_ver < 1) bind_ver = 1;
    union wl_argument args[4];
    args[0].u = name;
    args[1].s = mb_zwlr_layer_shell_v1_interface.name;
    args[2].u = bind_ver;
    args[3].n = 0;
    p->shell = (struct mb_zwlr_layer_shell_v1 *)mb_wl_real.marshal_array_flags(
        (struct wl_proxy *)reg, WL_REGISTRY_BIND, &mb_zwlr_layer_shell_v1_interface, bind_ver, 0, args);
    if (p->shell) {
      p->name = name;
      p->ver = bind_ver;
    }
  }
}

static void mb_wl_probe_global_remove(void *data, struct wl_registry *reg, uint32_t name) {
  (void)data;
  (void)reg;
  (void)name;
}

static const struct wl_registry_listener mb_wl_probe_listener = {
    mb_wl_probe_global,
    mb_wl_probe_global_remove,
};

static struct mb_zwlr_layer_shell_v1 *mb_linux_wayland_ensure_shell(GdkDisplay *disp, uint32_t *out_ver) {
  mb_wl_ensure_real();
  if (!disp || !GDK_IS_WAYLAND_DISPLAY(disp) || !mb_wl_real.marshal_array_flags || !mb_wl_real.add_listener)
    return NULL;
  struct wl_display *wl_disp = gdk_wayland_display_get_wl_display(disp);
  if (!wl_disp) return NULL;

  pthread_mutex_lock(&mb_wl_mu);
  if (mb_wl_reg.probed_disp == wl_disp) {
    struct mb_zwlr_layer_shell_v1 *sh = mb_wl_reg.layer_shell;
    if (out_ver) *out_ver = mb_wl_reg.layer_shell_ver;
    pthread_mutex_unlock(&mb_wl_mu);
    return sh;
  }
  pthread_mutex_unlock(&mb_wl_mu);

  struct wl_event_queue *q = wl_display_create_queue(wl_disp);
  if (!q) return NULL;
  struct wl_display *disp_wrap = (struct wl_display *)wl_proxy_create_wrapper(wl_disp);
  if (!disp_wrap) {
    wl_event_queue_destroy(q);
    return NULL;
  }
  mb_wl_real.set_queue((struct wl_proxy *)disp_wrap, q);

  union wl_argument reg_args[1];
  reg_args[0].n = 0;
  struct wl_registry *reg = (struct wl_registry *)mb_wl_real.marshal_array_flags(
      (struct wl_proxy *)disp_wrap, WL_DISPLAY_GET_REGISTRY, &wl_registry_interface, 1, 0, reg_args);
  MbWlRegProbe probe;
  memset(&probe, 0, sizeof probe);
  probe.reg = reg;
  if (reg) {
    mb_wl_real.add_listener((struct wl_proxy *)reg, (void (**)(void))&mb_wl_probe_listener, &probe);
    wl_display_roundtrip_queue(wl_disp, q);
    if (probe.shell) {
      // Attach layer_shell to the default queue so layer_surface events pump inside GTK4's main loop.
      mb_wl_real.set_queue((struct wl_proxy *)probe.shell, NULL);
    }
    mb_wl_real.destroy((struct wl_proxy *)reg);
  }
  wl_proxy_wrapper_destroy(disp_wrap);
  wl_event_queue_destroy(q);

  pthread_mutex_lock(&mb_wl_mu);
  if (mb_wl_reg.probed_disp != wl_disp) {
    mb_wl_reg.probed_disp = wl_disp;
    mb_wl_reg.layer_shell = probe.shell;
    mb_wl_reg.layer_shell_name = probe.name;
    mb_wl_reg.layer_shell_ver = probe.ver;
  } else if (probe.shell) {
    if (probe.ver >= 3) {
      mb_wl_real.marshal_array_flags(
          (struct wl_proxy *)probe.shell, MB_WLR_SHELL_DESTROY, NULL, probe.ver, WL_MARSHAL_FLAG_DESTROY, NULL);
    } else {
      mb_wl_real.destroy((struct wl_proxy *)probe.shell);
    }
  }
  struct mb_zwlr_layer_shell_v1 *sh = mb_wl_reg.layer_shell;
  if (out_ver) *out_ver = mb_wl_reg.layer_shell_ver;
  pthread_mutex_unlock(&mb_wl_mu);
  return sh;
}

static int mb_linux_wayland_layer_supported(GdkDisplay *disp) {
  return mb_linux_wayland_ensure_shell(disp, NULL) != NULL;
}

// Resolve target wl_output and output-local logical margins/size for a frame request.
static void mb_linux_wayland_compute_placement(
    GdkDisplay *disp, GtkWidget *win, int has_frame, double x, double y, double w, double h,
    struct wl_output **out_output, int32_t *out_left, int32_t *out_top, uint32_t *out_w, uint32_t *out_h) {
  if (out_output) *out_output = NULL;
  double fx = has_frame ? x : 0.0;
  double fy = has_frame ? y : 0.0;
  double fw = (has_frame && isfinite(w) && w > 0.0) ? w : 0.0;
  double fh = (has_frame && isfinite(h) && h > 0.0) ? h : 0.0;
  if ((fw <= 0.0 || fh <= 0.0) && win && GTK_IS_WINDOW(win)) {
    int dw = 0, dh = 0;
    gtk_window_get_default_size(GTK_WINDOW(win), &dw, &dh);
    if (fw <= 0.0 && dw > 0) fw = (double)dw;
    if (fh <= 0.0 && dh > 0) fh = (double)dh;
  }
  if (fw <= 0.0) fw = 260.0;
  if (fh <= 0.0) fh = 200.0;

  int mon_x = 0, mon_y = 0;
  if (disp && GDK_IS_WAYLAND_DISPLAY(disp)) {
    GdkMonitor *mon = mb_linux_monitor_at_point(disp, fx, fy, 0, NULL, NULL);
    if (mon) {
      GdkRectangle g = {0, 0, 0, 0};
      gdk_monitor_get_geometry(mon, &g);
      mon_x = g.x;
      mon_y = g.y;
      if (out_output && GDK_IS_WAYLAND_MONITOR(mon)) {
        *out_output = gdk_wayland_monitor_get_wl_output(mon);
      }
      g_object_unref(mon);
    }
  }
  mb_linux_wayland_layer_margins(fx, fy, fw, fh, mon_x, mon_y, out_left, out_top, out_w, out_h);
}

// ---- zwlr_layer_surface_v1 event callbacks -> synthesized xdg_toplevel/xdg_surface events ----
static void mb_wlr_on_configure(
    void *data, struct mb_zwlr_layer_surface_v1 *ls, uint32_t serial, uint32_t width, uint32_t height) {
  int slot_idx = (int)(intptr_t)data;
  if (slot_idx < 0 || slot_idx >= MB_WL_MAX_SLOTS) return;

  const struct mb_xdg_toplevel_listener *tl_l = NULL;
  void *tl_d = NULL;
  void *tl_p = NULL;
  const struct mb_xdg_surface_listener *sf_l = NULL;
  void *sf_d = NULL;
  void *sf_p = NULL;
  uint32_t eff_w = width, eff_h = height;
  int is_focused = 0;

  pthread_mutex_lock(&mb_wl_mu);
  MbWlLayerSlot *s = &mb_wl_slots[slot_idx];
  if (!s->active || s->layer_surf != ls) {
    pthread_mutex_unlock(&mb_wl_mu);
    return;
  }
  s->configured = 1;
  s->last_serial = serial;
  is_focused = s->focused;
  if (eff_w == 0 && s->req_w > 0.0) eff_w = (uint32_t)lround(s->req_w);
  if (eff_h == 0 && s->req_h > 0.0) eff_h = (uint32_t)lround(s->req_h);
  if (s->fake_toplevel && s->fake_toplevel->alive) {
    tl_l = (const struct mb_xdg_toplevel_listener *)s->fake_toplevel->listener;
    tl_d = s->fake_toplevel->listener_data;
    tl_p = s->fake_toplevel;
  }
  if (s->fake_surface && s->fake_surface->alive) {
    sf_l = (const struct mb_xdg_surface_listener *)s->fake_surface->listener;
    sf_d = s->fake_surface->listener_data;
    sf_p = s->fake_surface;
  }
  pthread_mutex_unlock(&mb_wl_mu);

  if (tl_l && tl_l->configure && tl_p) {
    uint32_t st_val = MB_XDG_TOPLEVEL_STATE_ACTIVATED;
    struct wl_array states;
    states.size = is_focused ? sizeof(st_val) : 0;
    states.alloc = sizeof(st_val);
    states.data = &st_val;
    tl_l->configure(tl_d, tl_p, (int32_t)eff_w, (int32_t)eff_h, &states);
  }
  if (sf_l && sf_l->configure && sf_p) {
    sf_l->configure(sf_d, sf_p, serial);
  }
}

static void mb_wlr_on_closed(void *data, struct mb_zwlr_layer_surface_v1 *ls) {
  int slot_idx = (int)(intptr_t)data;
  if (slot_idx < 0 || slot_idx >= MB_WL_MAX_SLOTS) return;

  const struct mb_xdg_toplevel_listener *tl_l = NULL;
  void *tl_d = NULL;
  void *tl_p = NULL;

  pthread_mutex_lock(&mb_wl_mu);
  MbWlLayerSlot *s = &mb_wl_slots[slot_idx];
  if (!s->active || s->layer_surf != ls) {
    pthread_mutex_unlock(&mb_wl_mu);
    return;
  }
  if (s->fake_toplevel && s->fake_toplevel->alive) {
    tl_l = (const struct mb_xdg_toplevel_listener *)s->fake_toplevel->listener;
    tl_d = s->fake_toplevel->listener_data;
    tl_p = s->fake_toplevel;
  }
  pthread_mutex_unlock(&mb_wl_mu);

  if (tl_l && tl_l->close && tl_p) {
    tl_l->close(tl_d, tl_p);
  }
}

static const struct mb_zwlr_layer_surface_v1_listener mb_wlr_surf_listener = {
    mb_wlr_on_configure,
    mb_wlr_on_closed,
};

// ---- Registration, focus transitions, & live frame updates called from linux_app.c ----
static int mb_wl_find_slot_by_wid_locked(int wid) {
  for (int i = 0; i < MB_WL_MAX_SLOTS; i++) {
    if (mb_wl_slots[i].active && mb_wl_slots[i].wid == wid) return i;
  }
  return -1;
}

static int mb_wl_find_slot_by_surf_locked(struct wl_surface *wl_surf) {
  if (!wl_surf) return -1;
  for (int i = 0; i < MB_WL_MAX_SLOTS; i++) {
    if (mb_wl_slots[i].active && mb_wl_slots[i].wl_surf == wl_surf) return i;
  }
  return -1;
}

static int mb_linux_wayland_layer_is_remapping(int wid) {
  pthread_mutex_lock(&mb_wl_mu);
  int idx = mb_wl_find_slot_by_wid_locked(wid);
  int r = (idx >= 0) ? mb_wl_slots[idx].remapping : 0;
  pthread_mutex_unlock(&mb_wl_mu);
  return r;
}

static int mb_linux_wayland_layer_has_surface(int wid) {
  pthread_mutex_lock(&mb_wl_mu);
  int idx = mb_wl_find_slot_by_wid_locked(wid);
  int h = (idx >= 0 && mb_wl_slots[idx].layer_surf != NULL) ? 1 : 0;
  pthread_mutex_unlock(&mb_wl_mu);
  return h;
}

// Called from GtkEventControllerFocus / notify::is-active: tracks real keyboard focus state.
static void mb_linux_wayland_layer_on_focus(int wid, int entered) {
  pthread_mutex_lock(&mb_wl_mu);
  int idx = mb_wl_find_slot_by_wid_locked(wid);
  if (idx >= 0) {
    mb_wl_slots[idx].focused = entered ? 1 : 0;
  }
  pthread_mutex_unlock(&mb_wl_mu);
}

// Called when a secondary window is explicitly hidden so a noActivate overlay resets to NONE
// for its next show (while preserving kb_mode across internal cross-output remaps).
static void mb_linux_wayland_layer_on_hide(int wid) {
  pthread_mutex_lock(&mb_wl_mu);
  int idx = mb_wl_find_slot_by_wid_locked(wid);
  if (idx >= 0 && !mb_wl_slots[idx].remapping) {
    mb_wl_slots[idx].kb_mode = mb_wl_slots[idx].no_activate ? MB_WLR_KB_NONE : MB_WLR_KB_EXCLUSIVE;
    mb_wl_slots[idx].focused = 0;
  }
  pthread_mutex_unlock(&mb_wl_mu);
}

// Request keyboard focus on an overlay (window_front_here / window_focus_no_activate), including
// noActivate panels that opened with keyboard_interactivity = NONE.
static void mb_linux_wayland_layer_request_focus(int wid) {
  uint32_t ver = 0;
  struct mb_zwlr_layer_surface_v1 *ls = NULL;
  struct wl_surface *wl_surf = NULL;
  GdkDisplay *disp = NULL;
  pthread_mutex_lock(&mb_wl_mu);
  int idx = mb_wl_find_slot_by_wid_locked(wid);
  ver = mb_wl_reg.layer_shell_ver;
  if (idx >= 0) {
    MbWlLayerSlot *s = &mb_wl_slots[idx];
    s->kb_mode = MB_WLR_KB_EXCLUSIVE;
    if (s->layer_surf && s->wl_surf) {
      ls = s->layer_surf;
      wl_surf = s->wl_surf;
      disp = s->disp;
    }
  }
  pthread_mutex_unlock(&mb_wl_mu);
  if (ls && wl_surf) {
    mb_wlr_surf_set_kb(ls, MB_WLR_KB_EXCLUSIVE, ver ? ver : 1);
    mb_wl_real_surface_commit(wl_surf);
    if (disp && GDK_IS_WAYLAND_DISPLAY(disp)) {
      struct wl_display *wl_disp = gdk_wayland_display_get_wl_display(disp);
      if (wl_disp) wl_display_flush(wl_disp);
    }
  }
}

static void mb_linux_wayland_layer_unregister_slot(int wid) {
  struct mb_zwlr_layer_surface_v1 *to_destroy = NULL;
  uint32_t ver = 1;
  pthread_mutex_lock(&mb_wl_mu);
  int idx = mb_wl_find_slot_by_wid_locked(wid);
  if (idx >= 0) {
    MbWlLayerSlot *s = &mb_wl_slots[idx];
    to_destroy = s->layer_surf;
    ver = mb_wl_reg.layer_shell_ver ? mb_wl_reg.layer_shell_ver : 1;
    // Detach fake proxies instead of freeing them here: GTK4's GdkWaylandToplevel dispose
    // still holds these pointers and will call xdg_toplevel_destroy / xdg_surface_destroy,
    // which frees them cleanly without ever passing a fake proxy into libwayland-client.
    if (s->fake_toplevel) {
      s->fake_toplevel->slot_idx = -1;
      s->fake_toplevel->listener = NULL;
      s->fake_toplevel->listener_data = NULL;
    }
    if (s->fake_surface) {
      s->fake_surface->slot_idx = -1;
      s->fake_surface->listener = NULL;
      s->fake_surface->listener_data = NULL;
    }
    memset(s, 0, sizeof *s);
    mb_wl_recount_active_locked();
  }
  pthread_mutex_unlock(&mb_wl_mu);
  if (to_destroy) mb_wlr_surf_destroy(to_destroy, ver);
}

// Ensure slot `wid` is registered for zwlr_layer_shell_v1 interception when running on Wayland
// with compositor support, and if already mapped as a layer surface, immediately apply (x, y, w, h).
// Returns 1 if the slot is actively managed as a Wayland layer surface, 2 if an output-hop
// remap is needed but deferred because the caller is inside GtkWidget::snapshot, or 0 otherwise.
static int mb_linux_wayland_layer_sync(
    int wid, GtkWidget *win, int want_layer, int no_activate, int has_frame,
    double x, double y, double w, double h, int in_snapshot) {
  if (wid <= 0 || !win || !GTK_IS_NATIVE(win)) return 0;
  GdkDisplay *disp = gtk_widget_get_display(win);
  if (!disp || !GDK_IS_WAYLAND_DISPLAY(disp)) return 0;

  uint32_t shell_ver = 0;
  if (!mb_linux_wayland_ensure_shell(disp, &shell_ver)) return 0;

  GdkSurface *gdk_surf = gtk_native_get_surface(GTK_NATIVE(win));
  struct wl_surface *wl_surf = (gdk_surf && GDK_IS_WAYLAND_SURFACE(gdk_surf))
                                   ? gdk_wayland_surface_get_wl_surface(gdk_surf)
                                   : NULL;
  int mapped = gtk_widget_get_mapped(win) ? 1 : 0;

  pthread_mutex_lock(&mb_wl_mu);
  int idx = mb_wl_find_slot_by_wid_locked(wid);
  if (idx < 0) {
    // Only opt an unmapped explicit overlay window into layer-shell; never disturb an xdg_toplevel.
    if (!want_layer || mapped) {
      pthread_mutex_unlock(&mb_wl_mu);
      return 0;
    }
    for (int i = 0; i < MB_WL_MAX_SLOTS; i++) {
      if (!mb_wl_slots[i].active) {
        idx = i;
        memset(&mb_wl_slots[i], 0, sizeof mb_wl_slots[i]);
        mb_wl_slots[i].active = 1;
        mb_wl_slots[i].wid = wid;
        mb_wl_slots[i].kb_mode = no_activate ? MB_WLR_KB_NONE : MB_WLR_KB_EXCLUSIVE;
        break;
      }
    }
    if (idx < 0) {
      pthread_mutex_unlock(&mb_wl_mu);
      return 0;
    }
  }
  MbWlLayerSlot *s = &mb_wl_slots[idx];
  s->win = win;
  s->disp = disp;
  s->no_activate = no_activate ? 1 : 0;
  if (wl_surf) s->wl_surf = wl_surf;
  if (has_frame) {
    s->has_frame = 1;
    s->req_x = x;
    s->req_y = y;
    s->req_w = w;
    s->req_h = h;
  }
  struct mb_zwlr_layer_surface_v1 *ls = s->layer_surf;
  struct wl_output *bound_out = s->bound_output;
  struct wl_surface *cur_surf = s->wl_surf;
  int eff_has = s->has_frame;
  double eff_x = s->req_x, eff_y = s->req_y, eff_w = s->req_w, eff_h = s->req_h;
  int already_remapping = s->remapping;
  int app_valid = s->applied_valid;
  int32_t app_l = s->applied_left, app_t = s->applied_top;
  uint32_t app_w = s->applied_w, app_h = s->applied_h;
  mb_wl_recount_active_locked();
  pthread_mutex_unlock(&mb_wl_mu);

  if (ls && cur_surf && eff_has) {
    struct wl_output *target_out = NULL;
    int32_t left = 0, top = 0;
    uint32_t lw = 1, lh = 1;
    mb_linux_wayland_compute_placement(
        disp, win, 1, eff_x, eff_y, eff_w, eff_h, &target_out, &left, &top, &lw, &lh);
    if (target_out && target_out != bound_out && !already_remapping && mapped) {
      if (in_snapshot) {
        // Defer hide+show output-hop remap until after GtkWidget::snapshot / end_frame finishes
        // so end_frame never attaches a buffer onto an unconfigured replacement layer surface.
        return 2;
      }
      // zwlr_layer_surface_v1 binds its wl_output at creation; re-map cleanly to hop outputs.
      pthread_mutex_lock(&mb_wl_mu);
      if (mb_wl_slots[idx].active && mb_wl_slots[idx].wid == wid) {
        mb_wl_slots[idx].remapping = 1;
        mb_wl_slots[idx].applied_valid = 0;
      }
      pthread_mutex_unlock(&mb_wl_mu);
      gtk_widget_set_visible(win, FALSE);
      gtk_widget_set_visible(win, TRUE);
      gtk_window_present(GTK_WINDOW(win));
      pthread_mutex_lock(&mb_wl_mu);
      if (mb_wl_slots[idx].active && mb_wl_slots[idx].wid == wid) mb_wl_slots[idx].remapping = 0;
      pthread_mutex_unlock(&mb_wl_mu);
      return 1;
    }
    if (!app_valid || app_l != left || app_t != top || app_w != lw || app_h != lh) {
      pthread_mutex_lock(&mb_wl_mu);
      if (mb_wl_slots[idx].active && mb_wl_slots[idx].layer_surf == ls) {
        mb_wl_slots[idx].applied_valid = 1;
        mb_wl_slots[idx].applied_left = left;
        mb_wl_slots[idx].applied_top = top;
        mb_wl_slots[idx].applied_w = lw;
        mb_wl_slots[idx].applied_h = lh;
      }
      pthread_mutex_unlock(&mb_wl_mu);
      mb_wlr_surf_set_margin(ls, top, 0, 0, left, shell_ver);
      mb_wlr_surf_set_size(ls, lw, lh, shell_ver);
      mb_wl_real_surface_commit(cur_surf);
      struct wl_display *wl_disp = gdk_wayland_display_get_wl_display(disp);
      if (wl_disp) wl_display_flush(wl_disp);
    }
  }
  return 1;
}

// ---- Unpack va_list / signature helper ----
#define MB_WL_MAX_ARGS 20

static int mb_wl_sig_arg_types(const char *sig, char *arg_types) {
  int argc = 0;
  if (!sig) return 0;
  for (const char *p = sig; *p && argc < MB_WL_MAX_ARGS; p++) {
    char c = *p;
    if ((c >= '0' && c <= '9') || c == '?') continue;
    arg_types[argc++] = c;
  }
  return argc;
}

static int mb_wl_unpack_va(const char *sig, va_list ap, union wl_argument *args, char *arg_types) {
  int argc = 0;
  if (!sig) return 0;
  for (const char *p = sig; *p && argc < MB_WL_MAX_ARGS; p++) {
    char c = *p;
    if ((c >= '0' && c <= '9') || c == '?') continue;
    arg_types[argc] = c;
    switch (c) {
      case 'i': args[argc].i = va_arg(ap, int32_t); break;
      case 'u': args[argc].u = va_arg(ap, uint32_t); break;
      case 'f': args[argc].f = va_arg(ap, wl_fixed_t); break;
      case 's': args[argc].s = va_arg(ap, const char *); break;
      case 'o': args[argc].o = va_arg(ap, struct wl_object *); break;
      case 'n':
        (void)va_arg(ap, void *);
        args[argc].n = 0;
        break;
      case 'a': args[argc].a = va_arg(ap, struct wl_array *); break;
      case 'h': args[argc].h = va_arg(ap, int32_t); break;
      default: return -1;
    }
    argc++;
  }
  return argc;
}

static gboolean mb_wl_fake_cb_idle(gpointer data) {
  uint32_t serial = (uint32_t)(uintptr_t)data;
  const struct wl_callback_listener *cb_l = NULL;
  void *cb_d = NULL;
  struct wl_proxy *cb_p = NULL;
  pthread_mutex_lock(&mb_wl_mu);
  for (int i = 0; i < MB_WL_MAX_FAKES; i++) {
    if (mb_wl_fakes[i].alive && mb_wl_fakes[i].kind == MB_WL_FAKE_CALLBACK &&
        mb_wl_fakes[i].cb_serial == serial) {
      mb_wl_fakes[i].idle_id = 0;
      cb_l = (const struct wl_callback_listener *)mb_wl_fakes[i].listener;
      cb_d = mb_wl_fakes[i].listener_data;
      cb_p = (struct wl_proxy *)&mb_wl_fakes[i];
      break;
    }
  }
  pthread_mutex_unlock(&mb_wl_mu);
  if (cb_l && cb_l->done && cb_p) {
    cb_l->done(cb_d, (struct wl_callback *)cb_p, (uint32_t)(g_get_monotonic_time() / 1000));
  }
  return G_SOURCE_REMOVE;
}

// Shared dispatcher for both wl_proxy_marshal_flags and wl_proxy_marshal_array_flags.
static struct wl_proxy *mb_wl_dispatch_marshal(
    struct wl_proxy *proxy, uint32_t opcode, const struct wl_interface *interface,
    uint32_t version, uint32_t flags, union wl_argument *args, const char *arg_types, int argc) {
  // 1. Calls targeted at one of our fake proxies (fake xdg_surface / xdg_toplevel / aux).
  MbWlFakeProxy *fp = mb_wl_as_fake(proxy);
  if (fp) {
    if (!fp->alive) return NULL;
    if (fp->kind == MB_WL_FAKE_XDG_SURFACE) {
      if (opcode == MB_XDG_SURFACE_GET_TOPLEVEL) {
        pthread_mutex_lock(&mb_wl_mu);
        MbWlFakeProxy *tl = mb_wl_fake_alloc_locked(MB_WL_FAKE_XDG_TOPLEVEL, fp->slot_idx, interface, version);
        if (tl && fp->slot_idx >= 0 && fp->slot_idx < MB_WL_MAX_SLOTS && mb_wl_slots[fp->slot_idx].active) {
          mb_wl_slots[fp->slot_idx].fake_toplevel = tl;
        }
        mb_wl_recount_active_locked();
        pthread_mutex_unlock(&mb_wl_mu);
        return (struct wl_proxy *)tl;
      }
      if (opcode == MB_XDG_SURFACE_ACK_CONFIGURE && args && argc >= 1) {
        uint32_t serial = args[0].u;
        struct mb_zwlr_layer_surface_v1 *ls = NULL;
        uint32_t ver = 1;
        int should_ack = 0;
        pthread_mutex_lock(&mb_wl_mu);
        if (fp->slot_idx >= 0 && fp->slot_idx < MB_WL_MAX_SLOTS && mb_wl_slots[fp->slot_idx].active) {
          MbWlLayerSlot *s = &mb_wl_slots[fp->slot_idx];
          ls = s->layer_surf;
          ver = mb_wl_reg.layer_shell_ver ? mb_wl_reg.layer_shell_ver : 1;
          if (ls && (!s->has_acked || s->last_acked_serial != serial)) {
            s->has_acked = 1;
            s->last_acked_serial = serial;
            should_ack = 1;
          }
        }
        pthread_mutex_unlock(&mb_wl_mu);
        if (should_ack && ls) mb_wlr_surf_ack_configure(ls, serial, ver);
        return NULL;
      }
      if (opcode == MB_XDG_SURFACE_DESTROY || (flags & WL_MARSHAL_FLAG_DESTROY)) {
        struct mb_zwlr_layer_surface_v1 *to_destroy = NULL;
        uint32_t ver = 1;
        pthread_mutex_lock(&mb_wl_mu);
        if (fp->slot_idx >= 0 && fp->slot_idx < MB_WL_MAX_SLOTS && mb_wl_slots[fp->slot_idx].active) {
          MbWlLayerSlot *s = &mb_wl_slots[fp->slot_idx];
          if (s->fake_surface == fp) {
            s->fake_surface = NULL;
            to_destroy = s->layer_surf;
            s->layer_surf = NULL;
            s->bound_output = NULL;
            s->applied_valid = 0;
            s->configured = 0;
            s->focused = 0;
            s->has_acked = 0;
            ver = mb_wl_reg.layer_shell_ver ? mb_wl_reg.layer_shell_ver : 1;
          }
        }
        mb_wl_fake_free_locked(fp);
        mb_wl_recount_active_locked();
        pthread_mutex_unlock(&mb_wl_mu);
        if (to_destroy) mb_wlr_surf_destroy(to_destroy, ver);
        return NULL;
      }
      if (interface) {
        pthread_mutex_lock(&mb_wl_mu);
        MbWlFakeProxy *aux = mb_wl_fake_alloc_locked(MB_WL_FAKE_AUX, -1, interface, version);
        mb_wl_recount_active_locked();
        pthread_mutex_unlock(&mb_wl_mu);
        return (struct wl_proxy *)aux;
      }
      return NULL;
    }

    if (fp->kind == MB_WL_FAKE_XDG_TOPLEVEL) {
      if (opcode == MB_XDG_TOPLEVEL_DESTROY || (flags & WL_MARSHAL_FLAG_DESTROY)) {
        pthread_mutex_lock(&mb_wl_mu);
        if (fp->slot_idx >= 0 && fp->slot_idx < MB_WL_MAX_SLOTS && mb_wl_slots[fp->slot_idx].active) {
          MbWlLayerSlot *s = &mb_wl_slots[fp->slot_idx];
          if (s->fake_toplevel == fp) s->fake_toplevel = NULL;
        }
        mb_wl_fake_free_locked(fp);
        mb_wl_recount_active_locked();
        pthread_mutex_unlock(&mb_wl_mu);
        return NULL;
      }
      if (interface) {
        pthread_mutex_lock(&mb_wl_mu);
        MbWlFakeProxy *aux = mb_wl_fake_alloc_locked(MB_WL_FAKE_AUX, -1, interface, version);
        mb_wl_recount_active_locked();
        pthread_mutex_unlock(&mb_wl_mu);
        return (struct wl_proxy *)aux;
      }
      return NULL;
    }

    // MB_WL_FAKE_AUX
    if (flags & WL_MARSHAL_FLAG_DESTROY) {
      guint cancel_idle = 0;
      pthread_mutex_lock(&mb_wl_mu);
      if (fp->kind == MB_WL_FAKE_CALLBACK && fp->idle_id) {
        cancel_idle = fp->idle_id;
        fp->idle_id = 0;
      }
      mb_wl_fake_free_locked(fp);
      mb_wl_recount_active_locked();
      pthread_mutex_unlock(&mb_wl_mu);
      if (cancel_idle) g_source_remove(cancel_idle);
      return NULL;
    }
    if (interface) {
      pthread_mutex_lock(&mb_wl_mu);
      MbWlFakeProxy *aux = mb_wl_fake_alloc_locked(MB_WL_FAKE_AUX, -1, interface, version);
      mb_wl_recount_active_locked();
      pthread_mutex_unlock(&mb_wl_mu);
      return (struct wl_proxy *)aux;
    }
    return NULL;
  }

  // 2. Real Wayland proxy: fast-path pass-through when no layer-shell slots or fake proxies exist.
  if (__atomic_load_n(&mb_wl_intercept_active, __ATOMIC_ACQUIRE) > 0) {
    const struct wl_interface *piface = *(const struct wl_interface *const *)proxy;
    const char *pname = (piface && piface->name) ? piface->name : NULL;

    // 2a. Intercept xdg_wm_base.get_xdg_surface(id, wl_surface) for registered layer-shell surfaces.
    if (pname && opcode == MB_XDG_WM_BASE_GET_XDG_SURFACE && args && argc >= 2 &&
        strcmp(pname, "xdg_wm_base") == 0) {
      struct wl_surface *wl_surf = (struct wl_surface *)args[1].o;
      pthread_mutex_lock(&mb_wl_mu);
      int idx = mb_wl_find_slot_by_surf_locked(wl_surf);
      struct mb_zwlr_layer_shell_v1 *shell = mb_wl_reg.layer_shell;
      uint32_t shell_ver = mb_wl_reg.layer_shell_ver;
      if (idx >= 0 && shell) {
        MbWlLayerSlot *s = &mb_wl_slots[idx];
        GdkDisplay *disp = s->disp;
        GtkWidget *win = s->win;
        int has_frame = s->has_frame;
        uint32_t init_kb = s->kb_mode;
        double fx = s->req_x, fy = s->req_y, fw = s->req_w, fh = s->req_h;
        struct mb_zwlr_layer_surface_v1 *old_ls = s->layer_surf;
        s->layer_surf = NULL;
        s->applied_valid = 0;
        s->configured = 0;
        s->focused = 0;
        s->has_acked = 0;
        MbWlFakeProxy *surf_fp = mb_wl_fake_alloc_locked(MB_WL_FAKE_XDG_SURFACE, idx, interface, version);
        s->fake_surface = surf_fp;
        mb_wl_recount_active_locked();
        pthread_mutex_unlock(&mb_wl_mu);

        if (old_ls) mb_wlr_surf_destroy(old_ls, shell_ver);
        if (surf_fp) {
          struct wl_output *wl_out = NULL;
          int32_t left = 0, top = 0;
          uint32_t lw = 260, lh = 200;
          mb_linux_wayland_compute_placement(disp, win, has_frame, fx, fy, fw, fh, &wl_out, &left, &top, &lw, &lh);
          mb_wl_real_surface_detach_buffer(wl_surf);
          struct mb_zwlr_layer_surface_v1 *ls = mb_wlr_get_layer_surface(
              shell, wl_surf, wl_out, MB_WLR_LAYER_OVERLAY, "invar-overlay", shell_ver);
          if (ls) {
            pthread_mutex_lock(&mb_wl_mu);
            if (mb_wl_slots[idx].active && mb_wl_slots[idx].fake_surface == surf_fp) {
              mb_wl_slots[idx].layer_surf = ls;
              mb_wl_slots[idx].fell_back_xdg = 0;
              mb_wl_slots[idx].bound_output = wl_out;
              mb_wl_slots[idx].applied_valid = 1;
              mb_wl_slots[idx].applied_left = left;
              mb_wl_slots[idx].applied_top = top;
              mb_wl_slots[idx].applied_w = lw;
              mb_wl_slots[idx].applied_h = lh;
            }
            pthread_mutex_unlock(&mb_wl_mu);
            mb_wl_real.add_listener(
                (struct wl_proxy *)ls, (void (**)(void))&mb_wlr_surf_listener, (void *)(intptr_t)idx);
            mb_wlr_surf_set_anchor(ls, MB_WLR_ANCHOR_TOP | MB_WLR_ANCHOR_LEFT, shell_ver);
            mb_wlr_surf_set_exclusive_zone(ls, -1, shell_ver);
            mb_wlr_surf_set_margin(ls, top, 0, 0, left, shell_ver);
            mb_wlr_surf_set_size(ls, lw, lh, shell_ver);
            mb_wlr_surf_set_kb(ls, init_kb, shell_ver);
            return (struct wl_proxy *)surf_fp;
          }
          pthread_mutex_lock(&mb_wl_mu);
          if (mb_wl_slots[idx].active && mb_wl_slots[idx].fake_surface == surf_fp) {
            mb_wl_slots[idx].fake_surface = NULL;
            mb_wl_slots[idx].fell_back_xdg = 1;
          }
          mb_wl_fake_free_locked(surf_fp);
          mb_wl_recount_active_locked();
          pthread_mutex_unlock(&mb_wl_mu);
        }
      } else {
        pthread_mutex_unlock(&mb_wl_mu);
      }
    }

    // 2a'. Intercept wl_surface.frame() on a registered layer-shell surface while it has no role
    // (layer_surf == NULL). Compositors never fire wl_callback.done for a role-less unmapped surface,
    // which would leave GTK4's GdkFrameClock frozen across the next reopen. Return a synthetic
    // callback that fires done on the next high-priority idle so GdkFrameClock thaws cleanly.
    if (pname && opcode == WL_SURFACE_FRAME && interface && strcmp(pname, "wl_surface") == 0) {
      struct wl_surface *wl_surf = (struct wl_surface *)proxy;
      pthread_mutex_lock(&mb_wl_mu);
      int idx = mb_wl_find_slot_by_surf_locked(wl_surf);
      if (idx >= 0 && mb_wl_slots[idx].layer_surf == NULL && !mb_wl_slots[idx].fell_back_xdg) {
        MbWlFakeProxy *cb_fp = mb_wl_fake_alloc_locked(MB_WL_FAKE_CALLBACK, idx, interface, version);
        mb_wl_recount_active_locked();
        pthread_mutex_unlock(&mb_wl_mu);
        if (cb_fp) return (struct wl_proxy *)cb_fp;
      } else {
        pthread_mutex_unlock(&mb_wl_mu);
      }
    }

    // 2b. Child xdg_popup anchored to a layer-shell parent: xdg_surface.get_popup(id, fake_parent, positioner).
    if (pname && opcode == MB_XDG_SURFACE_GET_POPUP && args && argc >= 3 &&
        strcmp(pname, "xdg_surface") == 0) {
      MbWlFakeProxy *parent_fp = mb_wl_as_fake((struct wl_proxy *)args[1].o);
      if (parent_fp && parent_fp->alive && parent_fp->kind == MB_WL_FAKE_XDG_SURFACE) {
        struct mb_zwlr_layer_surface_v1 *parent_ls = NULL;
        uint32_t ver = 1;
        pthread_mutex_lock(&mb_wl_mu);
        if (parent_fp->slot_idx >= 0 && parent_fp->slot_idx < MB_WL_MAX_SLOTS &&
            mb_wl_slots[parent_fp->slot_idx].active) {
          parent_ls = mb_wl_slots[parent_fp->slot_idx].layer_surf;
          ver = mb_wl_reg.layer_shell_ver ? mb_wl_reg.layer_shell_ver : 1;
        }
        pthread_mutex_unlock(&mb_wl_mu);
        if (parent_ls) {
          args[1].o = NULL;
          struct wl_proxy *popup = mb_wl_real.marshal_array_flags(proxy, opcode, interface, version, flags, args);
          if (popup) mb_wlr_surf_get_popup(parent_ls, popup, ver);
          return popup;
        }
      }
    }

    // 2c. Guard ANY request on a real proxy that passes one of our fake proxies as an 'o' arg.
    if (args && arg_types) {
      for (int i = 0; i < argc; i++) {
        if (arg_types[i] == 'o' && args[i].o && mb_wl_as_fake((struct wl_proxy *)args[i].o)) {
          if (interface) {
            pthread_mutex_lock(&mb_wl_mu);
            MbWlFakeProxy *aux = mb_wl_fake_alloc_locked(MB_WL_FAKE_AUX, -1, interface, version);
            mb_wl_recount_active_locked();
            pthread_mutex_unlock(&mb_wl_mu);
            return (struct wl_proxy *)aux;
          }
          return NULL;
        }
      }
    }
  }

  return mb_wl_real.marshal_array_flags(proxy, opcode, interface, version, flags, args);
}

// ---- Interposed libwayland-client wl_proxy_* entry points ----
__attribute__((visibility("default")))
struct wl_proxy *wl_proxy_marshal_flags(
    struct wl_proxy *proxy, uint32_t opcode, const struct wl_interface *interface,
    uint32_t version, uint32_t flags, ...) {
  mb_wl_ensure_real();
  if (!proxy) return NULL;

  MbWlFakeProxy *fp = mb_wl_as_fake(proxy);
  if (fp) {
    union wl_argument args[MB_WL_MAX_ARGS];
    char arg_types[MB_WL_MAX_ARGS];
    memset(args, 0, sizeof args);
    memset(arg_types, 0, sizeof arg_types);
    int argc = 0;
    if (fp->alive && fp->kind == MB_WL_FAKE_XDG_SURFACE && opcode == MB_XDG_SURFACE_ACK_CONFIGURE) {
      va_list ap;
      va_start(ap, flags);
      args[0].u = va_arg(ap, uint32_t);
      va_end(ap);
      arg_types[0] = 'u';
      argc = 1;
    }
    return mb_wl_dispatch_marshal(proxy, opcode, interface, version, flags, args, arg_types, argc);
  }

  const struct wl_interface *piface = *(const struct wl_interface *const *)proxy;
  const char *pclass = mb_wl_real.get_class ? mb_wl_real.get_class(proxy) : NULL;
  if (!piface || !piface->name || (pclass && piface->name != pclass) ||
      opcode >= (uint32_t)piface->method_count) {
    return NULL;
  }
  union wl_argument args[MB_WL_MAX_ARGS];
  char arg_types[MB_WL_MAX_ARGS];
  memset(args, 0, sizeof args);
  memset(arg_types, 0, sizeof arg_types);
  va_list ap;
  va_start(ap, flags);
  int argc = mb_wl_unpack_va(piface->methods[opcode].signature, ap, args, arg_types);
  va_end(ap);
  if (argc < 0) return NULL;

  return mb_wl_dispatch_marshal(proxy, opcode, interface, version, flags, args, arg_types, argc);
}

__attribute__((visibility("default")))
struct wl_proxy *wl_proxy_marshal_array_flags(
    struct wl_proxy *proxy, uint32_t opcode, const struct wl_interface *interface,
    uint32_t version, uint32_t flags, union wl_argument *args) {
  mb_wl_ensure_real();
  if (!proxy) return NULL;

  MbWlFakeProxy *fp = mb_wl_as_fake(proxy);
  if (fp) {
    char arg_types[1] = {'u'};
    int argc = (fp->alive && fp->kind == MB_WL_FAKE_XDG_SURFACE && opcode == MB_XDG_SURFACE_ACK_CONFIGURE && args) ? 1 : 0;
    return mb_wl_dispatch_marshal(proxy, opcode, interface, version, flags, args, arg_types, argc);
  }

  if (__atomic_load_n(&mb_wl_intercept_active, __ATOMIC_ACQUIRE) > 0) {
    const struct wl_interface *piface = *(const struct wl_interface *const *)proxy;
    const char *pclass = mb_wl_real.get_class ? mb_wl_real.get_class(proxy) : NULL;
    if (piface && piface->name && (!pclass || piface->name == pclass) &&
        opcode < (uint32_t)piface->method_count) {
      char arg_types[MB_WL_MAX_ARGS];
      memset(arg_types, 0, sizeof arg_types);
      int argc = mb_wl_sig_arg_types(piface->methods[opcode].signature, arg_types);
      return mb_wl_dispatch_marshal(proxy, opcode, interface, version, flags, args, arg_types, argc);
    }
  }
  return mb_wl_real.marshal_array_flags(proxy, opcode, interface, version, flags, args);
}

__attribute__((visibility("default")))
int wl_proxy_add_listener(struct wl_proxy *proxy, void (**implementation)(void), void *data) {
  mb_wl_ensure_real();
  MbWlFakeProxy *fp = mb_wl_as_fake(proxy);
  if (fp) {
    uint32_t cb_serial = 0;
    pthread_mutex_lock(&mb_wl_mu);
    if (fp->alive) {
      fp->listener = (const void *)implementation;
      fp->listener_data = data;
      if (fp->kind == MB_WL_FAKE_CALLBACK && !fp->idle_id) {
        if (++mb_wl_next_cb_serial == 0) mb_wl_next_cb_serial = 1;
        fp->cb_serial = mb_wl_next_cb_serial;
        cb_serial = fp->cb_serial;
      }
    }
    pthread_mutex_unlock(&mb_wl_mu);
    if (cb_serial) {
      guint id = g_idle_add_full(G_PRIORITY_HIGH_IDLE, mb_wl_fake_cb_idle, (gpointer)(uintptr_t)cb_serial, NULL);
      int keep = 0;
      pthread_mutex_lock(&mb_wl_mu);
      if (fp->alive && fp->kind == MB_WL_FAKE_CALLBACK && fp->cb_serial == cb_serial && !fp->idle_id) {
        fp->idle_id = id;
        keep = 1;
      }
      pthread_mutex_unlock(&mb_wl_mu);
      if (!keep && id) g_source_remove(id);
    }
    return 0;
  }
  return mb_wl_real.add_listener(proxy, implementation, data);
}

__attribute__((visibility("default")))
const void *wl_proxy_get_listener(struct wl_proxy *proxy) {
  mb_wl_ensure_real();
  MbWlFakeProxy *fp = mb_wl_as_fake(proxy);
  if (fp) return fp->alive ? fp->listener : NULL;
  return mb_wl_real.get_listener ? mb_wl_real.get_listener(proxy) : NULL;
}

__attribute__((visibility("default")))
void wl_proxy_destroy(struct wl_proxy *proxy) {
  mb_wl_ensure_real();
  MbWlFakeProxy *fp = mb_wl_as_fake(proxy);
  if (fp) {
    struct mb_zwlr_layer_surface_v1 *to_destroy = NULL;
    guint cancel_idle = 0;
    uint32_t ver = 1;
    pthread_mutex_lock(&mb_wl_mu);
    if (fp->kind == MB_WL_FAKE_CALLBACK && fp->idle_id) {
      cancel_idle = fp->idle_id;
      fp->idle_id = 0;
    }
    if (fp->slot_idx >= 0 && fp->slot_idx < MB_WL_MAX_SLOTS && mb_wl_slots[fp->slot_idx].active) {
      MbWlLayerSlot *s = &mb_wl_slots[fp->slot_idx];
      if (s->fake_toplevel == fp) s->fake_toplevel = NULL;
      if (s->fake_surface == fp) {
        s->fake_surface = NULL;
        to_destroy = s->layer_surf;
        s->layer_surf = NULL;
        s->bound_output = NULL;
        s->applied_valid = 0;
        s->configured = 0;
        s->focused = 0;
        s->has_acked = 0;
        ver = mb_wl_reg.layer_shell_ver ? mb_wl_reg.layer_shell_ver : 1;
      }
    }
    mb_wl_fake_free_locked(fp);
    mb_wl_recount_active_locked();
    pthread_mutex_unlock(&mb_wl_mu);
    if (cancel_idle) g_source_remove(cancel_idle);
    if (to_destroy) mb_wlr_surf_destroy(to_destroy, ver);
    return;
  }
  mb_wl_real.destroy(proxy);
}

__attribute__((visibility("default")))
const char *wl_proxy_get_class(struct wl_proxy *proxy) {
  mb_wl_ensure_real();
  MbWlFakeProxy *fp = mb_wl_as_fake(proxy);
  if (fp) return (fp->iface && fp->iface->name) ? fp->iface->name : "";
  return mb_wl_real.get_class(proxy);
}

__attribute__((visibility("default")))
uint32_t wl_proxy_get_id(struct wl_proxy *proxy) {
  mb_wl_ensure_real();
  if (mb_wl_as_fake(proxy)) return 0;
  return mb_wl_real.get_id ? mb_wl_real.get_id(proxy) : 0;
}

__attribute__((visibility("default")))
void *wl_proxy_get_user_data(struct wl_proxy *proxy) {
  mb_wl_ensure_real();
  MbWlFakeProxy *fp = mb_wl_as_fake(proxy);
  if (fp) return fp->user_data;
  return mb_wl_real.get_user_data(proxy);
}

__attribute__((visibility("default")))
void wl_proxy_set_user_data(struct wl_proxy *proxy, void *user_data) {
  mb_wl_ensure_real();
  MbWlFakeProxy *fp = mb_wl_as_fake(proxy);
  if (fp) {
    fp->user_data = user_data;
    return;
  }
  mb_wl_real.set_user_data(proxy, user_data);
}

__attribute__((visibility("default")))
uint32_t wl_proxy_get_version(struct wl_proxy *proxy) {
  mb_wl_ensure_real();
  MbWlFakeProxy *fp = mb_wl_as_fake(proxy);
  if (fp) return fp->version;
  return mb_wl_real.get_version(proxy);
}

__attribute__((visibility("default")))
void wl_proxy_set_queue(struct wl_proxy *proxy, struct wl_event_queue *queue) {
  mb_wl_ensure_real();
  if (mb_wl_as_fake(proxy)) return;
  mb_wl_real.set_queue(proxy, queue);
}

__attribute__((visibility("default")))
const char *const *wl_proxy_get_tag(struct wl_proxy *proxy) {
  mb_wl_ensure_real();
  MbWlFakeProxy *fp = mb_wl_as_fake(proxy);
  if (fp) return fp->alive ? fp->tag : NULL;
  return mb_wl_real.get_tag ? mb_wl_real.get_tag(proxy) : NULL;
}

__attribute__((visibility("default")))
void wl_proxy_set_tag(struct wl_proxy *proxy, const char *const *tag) {
  mb_wl_ensure_real();
  MbWlFakeProxy *fp = mb_wl_as_fake(proxy);
  if (fp) {
    if (fp->alive) fp->tag = tag;
    return;
  }
  if (mb_wl_real.set_tag) mb_wl_real.set_tag(proxy, tag);
}

#else  // !GDK_WINDOWING_WAYLAND

static inline int mb_linux_wayland_layer_supported(GdkDisplay *disp) { (void)disp; return 0; }
static inline int mb_linux_wayland_layer_is_remapping(int wid) { (void)wid; return 0; }
static inline int mb_linux_wayland_layer_has_surface(int wid) { (void)wid; return 0; }
static inline void mb_linux_wayland_layer_on_focus(int wid, int entered) { (void)wid; (void)entered; }
static inline void mb_linux_wayland_layer_on_hide(int wid) { (void)wid; }
static inline void mb_linux_wayland_layer_request_focus(int wid) { (void)wid; }
static inline void mb_linux_wayland_layer_unregister_slot(int wid) { (void)wid; }
static inline int mb_linux_wayland_layer_sync(
    int wid, GtkWidget *win, int want_layer, int no_activate, int has_frame,
    double x, double y, double w, double h, int in_snapshot) {
  (void)wid; (void)win; (void)want_layer; (void)no_activate; (void)has_frame;
  (void)x; (void)y; (void)w; (void)h; (void)in_snapshot;
  return 0;
}

#endif  // GDK_WINDOWING_WAYLAND
#endif  // MB_LINUX_WAYLAND_LAYER_H
