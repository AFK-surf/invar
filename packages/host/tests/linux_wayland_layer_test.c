// Real GTK4 Wayland wire-protocol E2E test for zwlr_layer_shell_v1 overlay positioning.
// Runs a minimal in-process libwayland-server compositor in the parent and real GTK4
// (`GDK_BACKEND=wayland`) in a clean forked child per scenario, verifying:
//   1. zwlr_layer_shell_v1 v4 (multi-monitor): primary window stays xdg_toplevel; floating/borderless
//      secondary window binds zwlr_layer_surface_v1 (layer=OVERLAY, anchor=TOP|LEFT, exclusive_zone=-1,
//      keyboard_interactivity=ON_DEMAND, output-local margin + size, ack_configure), supports live
//      mb_host_window_set_frame updates, invalid-arg guards, hide->reposition->re-show, multi-monitor
//      output hop (without spurious blur), and window_blur on wl_keyboard.leave.
//   2. zwlr_layer_shell_v1 v3: keyboard_interactivity degrades cleanly to EXCLUSIVE (1) instead of v4 ON_DEMAND (2).
//   3. Compositor without zwlr_layer_shell_v1 (e.g. GNOME Mutter): graceful fallback to xdg_toplevel with zero errors.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <gtk/gtk.h>
#include <gdk/wayland/gdkwayland.h>
#include <math.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>

#include "moonbit.h"

// Minimal MoonBit stubs needed by linux_app.o / post.h.
moonbit_string_t moonbit_make_string_raw(int32_t len) {
  if (len < 0) len = 0;
  uint32_t *raw = (uint32_t *)calloc(1, 8 + ((size_t)len + 1) * sizeof(uint16_t));
  raw[0] = (uint32_t)len;
  raw[1] = 1;
  return (moonbit_string_t)(raw + 2);
}
moonbit_string_t moonbit_make_string(int32_t len, uint16_t fill) {
  moonbit_string_t s = moonbit_make_string_raw(len);
  for (int32_t i = 0; i < len; i++) s[i] = fill;
  return s;
}
moonbit_bytes_t moonbit_make_bytes(int32_t len, int fill) {
  if (len < 0) len = 0;
  uint32_t *raw = (uint32_t *)calloc(1, 8 + (size_t)len + 1);
  raw[0] = (uint32_t)len;
  raw[1] = 1;
  uint8_t *p = (uint8_t *)(raw + 2);
  if (len > 0) memset(p, fill, (size_t)len);
  return p;
}
void moonbit_decref(void *p) { (void)p; }

extern void mb_host_window_set_frame(int32_t wid, double x, double y, double w, double h);
extern void mb_host_window_set_level(int32_t wid, int32_t level);
extern void mb_host_window_set_visible(int32_t wid, int32_t visible);
extern void mb_host_window_hide(void);
extern void mb_host_window_show(void);
extern int32_t mb_host_windows(int32_t op, int32_t wid, moonbit_string_t what);
extern int32_t mb_host_post_take(void);
extern char *invar_host_post_next_utf8(void);
extern char *invar_host_post_json_utf8(void);
extern void mb_linux_test_bind_window_slot(int32_t wid, GtkWidget *win);
extern void mb_linux_test_bind_window_slot_opts(
    int32_t wid, GtkWidget *win, int32_t panel, int32_t borderless, int32_t level, int32_t no_activate);
extern void mb_linux_test_set_in_snapshot(int32_t wid, int32_t depth);
extern int64_t mb_host_clipboard_gen(void);
extern void *mb_host_clipboard_files_prepare(const char *paths);
extern int32_t mb_host_clipboard_files_publish(void *prepared, int64_t expected);
extern void mb_host_clipboard_files_free(void *prepared);

// ---- Server-side xdg-shell & wlr-layer-shell protocol definitions ----
static const struct wl_interface srv_xdg_positioner_iface;
static const struct wl_interface srv_xdg_surface_iface;
static const struct wl_interface srv_xdg_toplevel_iface;
static const struct wl_interface srv_xdg_popup_iface;
static const struct wl_interface srv_wlr_layer_surface_iface;

static const struct wl_interface *srv_null_types[4] = {NULL, NULL, NULL, NULL};
static const struct wl_interface *srv_xdg_create_pos_types[1] = {&srv_xdg_positioner_iface};
static const struct wl_interface *srv_xdg_get_surf_types[2] = {&srv_xdg_surface_iface, &wl_surface_interface};
static const struct wl_interface *srv_xdg_get_tl_types[1] = {&srv_xdg_toplevel_iface};
static const struct wl_interface *srv_xdg_get_pop_types[3] = {
    &srv_xdg_popup_iface, &srv_xdg_surface_iface, &srv_xdg_positioner_iface};
static const struct wl_interface *srv_xdg_tl_parent_types[1] = {&srv_xdg_toplevel_iface};
static const struct wl_interface *srv_xdg_tl_seat_types[4] = {&wl_seat_interface, NULL, NULL, NULL};
static const struct wl_interface *srv_xdg_tl_fs_types[1] = {&wl_output_interface};
static const struct wl_interface *srv_wlr_get_ls_types[5] = {
    &srv_wlr_layer_surface_iface, &wl_surface_interface, &wl_output_interface, NULL, NULL};
static const struct wl_interface *srv_wlr_get_pop_types[1] = {&srv_xdg_popup_iface};

static const struct wl_message srv_xdg_pos_reqs[10] = {
    {"destroy", "", srv_null_types},
    {"set_size", "ii", srv_null_types},
    {"set_anchor_rect", "iiii", srv_null_types},
    {"set_anchor", "u", srv_null_types},
    {"set_gravity", "u", srv_null_types},
    {"set_constraint_adjustment", "u", srv_null_types},
    {"set_offset", "ii", srv_null_types},
    {"set_reactive", "3", srv_null_types},
    {"set_parent_size", "3ii", srv_null_types},
    {"set_parent_configure", "3u", srv_null_types},
};
static const struct wl_interface srv_xdg_positioner_iface = {
    "xdg_positioner", 3, 10, srv_xdg_pos_reqs, 0, NULL,
};

static const struct wl_message srv_xdg_wm_reqs[4] = {
    {"destroy", "", srv_null_types},
    {"create_positioner", "n", srv_xdg_create_pos_types},
    {"get_xdg_surface", "no", srv_xdg_get_surf_types},
    {"pong", "u", srv_null_types},
};
static const struct wl_message srv_xdg_wm_evs[1] = {
    {"ping", "u", srv_null_types},
};
static const struct wl_interface srv_xdg_wm_base_iface = {
    "xdg_wm_base", 3, 4, srv_xdg_wm_reqs, 1, srv_xdg_wm_evs,
};

static const struct wl_message srv_xdg_surf_reqs[5] = {
    {"destroy", "", srv_null_types},
    {"get_toplevel", "n", srv_xdg_get_tl_types},
    {"get_popup", "n?oo", srv_xdg_get_pop_types},
    {"set_window_geometry", "iiii", srv_null_types},
    {"ack_configure", "u", srv_null_types},
};
static const struct wl_message srv_xdg_surf_evs[1] = {
    {"configure", "u", srv_null_types},
};
static const struct wl_interface srv_xdg_surface_iface = {
    "xdg_surface", 3, 5, srv_xdg_surf_reqs, 1, srv_xdg_surf_evs,
};

static const struct wl_message srv_xdg_tl_reqs[14] = {
    {"destroy", "", srv_null_types},
    {"set_parent", "?o", srv_xdg_tl_parent_types},
    {"set_title", "s", srv_null_types},
    {"set_app_id", "s", srv_null_types},
    {"show_window_menu", "ouii", srv_xdg_tl_seat_types},
    {"move", "ou", srv_xdg_tl_seat_types},
    {"resize", "ouu", srv_xdg_tl_seat_types},
    {"set_max_size", "ii", srv_null_types},
    {"set_min_size", "ii", srv_null_types},
    {"set_maximized", "", srv_null_types},
    {"unset_maximized", "", srv_null_types},
    {"set_fullscreen", "?o", srv_xdg_tl_fs_types},
    {"unset_fullscreen", "", srv_null_types},
    {"set_minimized", "", srv_null_types},
};
static const struct wl_message srv_xdg_tl_evs[2] = {
    {"configure", "iia", srv_null_types},
    {"close", "", srv_null_types},
};
static const struct wl_interface srv_xdg_toplevel_iface = {
    "xdg_toplevel", 3, 14, srv_xdg_tl_reqs, 2, srv_xdg_tl_evs,
};

static const struct wl_message srv_xdg_pop_reqs[3] = {
    {"destroy", "", srv_null_types},
    {"grab", "ou", srv_xdg_tl_seat_types},
    {"reposition", "3ou", srv_null_types},
};
static const struct wl_message srv_xdg_pop_evs[3] = {
    {"configure", "iiii", srv_null_types},
    {"popup_done", "", srv_null_types},
    {"repositioned", "3u", srv_null_types},
};
static const struct wl_interface srv_xdg_popup_iface = {
    "xdg_popup", 3, 3, srv_xdg_pop_reqs, 3, srv_xdg_pop_evs,
};

static const struct wl_message srv_wlr_shell_reqs[2] = {
    {"get_layer_surface", "no?ous", srv_wlr_get_ls_types},
    {"destroy", "3", srv_null_types},
};
static const struct wl_interface srv_wlr_layer_shell_iface = {
    "zwlr_layer_shell_v1", 4, 2, srv_wlr_shell_reqs, 0, NULL,
};

static const struct wl_message srv_wlr_ls_reqs[9] = {
    {"set_size", "uu", srv_null_types},
    {"set_anchor", "u", srv_null_types},
    {"set_exclusive_zone", "i", srv_null_types},
    {"set_margin", "iiii", srv_null_types},
    {"set_keyboard_interactivity", "u", srv_null_types},
    {"get_popup", "o", srv_wlr_get_pop_types},
    {"ack_configure", "u", srv_null_types},
    {"destroy", "", srv_null_types},
    {"set_layer", "2u", srv_null_types},
};
static const struct wl_message srv_wlr_ls_evs[2] = {
    {"configure", "uuu", srv_null_types},
    {"closed", "", srv_null_types},
};
static const struct wl_interface srv_wlr_layer_surface_iface = {
    "zwlr_layer_surface_v1", 4, 9, srv_wlr_ls_reqs, 2, srv_wlr_ls_evs,
};

// ---- Recorded compositor events shared via mmap across parent/child ----
typedef struct RecordedCommit {
  int is_layer;
  int output_idx;
  uint32_t layer;
  uint32_t anchor;
  int32_t exclusive_zone;
  int32_t m_top, m_right, m_bottom, m_left;
  uint32_t width, height;
  uint32_t kb_mode;
  char ns[32];
  uint32_t serial_sent;
} RecordedCommit;

typedef struct SharedLog {
  int layer_shell_bound_ver;
  int xdg_surfaces_created;
  int xdg_toplevels_created;
  int layer_surfaces_created;
  int layer_surfaces_destroyed;
  int layer_acks;
  uint32_t last_layer_ack_serial;
  uint32_t last_layer_sent_serial;
  int commit_count;
  RecordedCommit commits[64];
  int trigger_kb_blur;   // child sets 1 -> server sends wl_keyboard.leave on active layer surface
  int kb_blur_sent;      // server sets 1 once leave sent
  int kb_enter_count;    // how many times server sent wl_keyboard.enter upon EXCLUSIVE grab
  int selections;        // wl_data_device.set_selection requests
  int protocol_errors;   // wlroots-equivalent invalid-state errors raised by mock compositor
  int stale_buffer_detached;  // count of attach(NULL)+commit transitions that cleared a committed buffer
  int roleless_frame_requests;  // wl_surface.frame() requests received while surface had no role
} SharedLog;

typedef struct SrvState SrvState;
typedef struct SrvSurface SrvSurface;
typedef struct SrvLayerSurf SrvLayerSurf;
typedef struct SrvXdgSurf SrvXdgSurf;

struct SrvLayerSurf {
  SrvState *st;
  struct wl_resource *res;
  SrvSurface *surf;
  int output_idx;
  uint32_t layer;
  uint32_t anchor;
  int32_t exclusive_zone;
  int32_t m_top, m_right, m_bottom, m_left;
  uint32_t width, height;
  uint32_t kb_mode;
  char ns[32];
  int dirty;
  int configured_once;
  int acked_once;
  int pending_kb_enter;
};

struct SrvXdgSurf {
  SrvState *st;
  struct wl_resource *res;
  struct wl_resource *tl_res;
  SrvSurface *surf;
  int configured_once;
};

struct SrvSurface {
  SrvState *st;
  struct wl_resource *res;
  SrvLayerSurf *layer;
  SrvXdgSurf *xdg;
  int pending_has_buffer;
  int pending_buffer_changed;
  int current_has_buffer;
};

struct SrvState {
  struct wl_display *display;
  SharedLog *log;
  int advertise_layer_ver;  // 0 = omit zwlr_layer_shell_v1
  uint32_t next_serial;
  struct wl_resource *keyboard_res;
  SrvLayerSurf *active_layer;
};

static uint32_t srv_next_serial(SrvState *st) { return ++st->next_serial; }

// ---- wl_surface ----
static void srv_surf_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void srv_surf_attach(struct wl_client *c, struct wl_resource *r, struct wl_resource *b, int32_t x, int32_t y) {
  (void)c; (void)x; (void)y;
  SrvSurface *s = (SrvSurface *)wl_resource_get_user_data(r);
  if (!s) return;
  s->pending_has_buffer = (b != NULL) ? 1 : 0;
  s->pending_buffer_changed = 1;
}
static void srv_surf_damage(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) {
  (void)c; (void)r; (void)x; (void)y; (void)w; (void)h;
}
static void srv_surf_frame(struct wl_client *c, struct wl_resource *r, uint32_t id) {
  SrvSurface *s = (SrvSurface *)wl_resource_get_user_data(r);
  struct wl_resource *cb = wl_resource_create(c, &wl_callback_interface, 1, id);
  if (!cb) return;
  if (s && !s->layer && !s->xdg) {
    // Real wlroots/Sway never composites a role-less unmapped surface, so wl_callback.done never fires.
    s->st->log->roleless_frame_requests++;
    return;
  }
  wl_callback_send_done(cb, 1);
  wl_resource_destroy(cb);
}
static void srv_surf_set_opaque(struct wl_client *c, struct wl_resource *r, struct wl_resource *reg) {
  (void)c; (void)r; (void)reg;
}
static void srv_surf_set_input(struct wl_client *c, struct wl_resource *r, struct wl_resource *reg) {
  (void)c; (void)r; (void)reg;
}
static void srv_surf_commit(struct wl_client *c, struct wl_resource *r) {
  (void)c;
  SrvSurface *s = (SrvSurface *)wl_resource_get_user_data(r);
  if (!s) return;
  SrvState *st = s->st;
  if (s->pending_buffer_changed) {
    if (s->current_has_buffer && !s->pending_has_buffer) {
      st->log->stale_buffer_detached++;
    }
    s->current_has_buffer = s->pending_has_buffer;
    s->pending_buffer_changed = 0;
  }
  // Enforce wlroots wlr_layer_surface_v1 rule: committing a layer surface with a non-NULL
  // attached buffer before its first configure has been acked is fatal Error 2.
  if (s->layer && !s->layer->acked_once && s->current_has_buffer) {
    st->log->protocol_errors++;
    wl_resource_post_error(s->layer->res, 2, "layer_surface has never been configured");
    return;
  }
  if (s->layer && s->layer->dirty) {
    SrvLayerSurf *ls = s->layer;
    ls->dirty = 0;
    uint32_t ser = srv_next_serial(st);
    st->log->last_layer_sent_serial = ser;
    if (st->log->commit_count < 64) {
      RecordedCommit *rc = &st->log->commits[st->log->commit_count++];
      memset(rc, 0, sizeof *rc);
      rc->is_layer = 1;
      rc->output_idx = ls->output_idx;
      rc->layer = ls->layer;
      rc->anchor = ls->anchor;
      rc->exclusive_zone = ls->exclusive_zone;
      rc->m_top = ls->m_top;
      rc->m_right = ls->m_right;
      rc->m_bottom = ls->m_bottom;
      rc->m_left = ls->m_left;
      rc->width = ls->width;
      rc->height = ls->height;
      rc->kb_mode = ls->kb_mode;
      snprintf(rc->ns, sizeof rc->ns, "%s", ls->ns);
      rc->serial_sent = ser;
    }
    int was_configured = ls->configured_once;
    ls->configured_once = 1;
    if (ls->kb_mode == 1) ls->pending_kb_enter = 1;
    wl_resource_post_event(ls->res, 0 /* configure */, ser, ls->width, ls->height);
    if (was_configured && ls->kb_mode == 1 && st->keyboard_res) {
      ls->pending_kb_enter = 0;
      struct wl_array keys;
      wl_array_init(&keys);
      wl_keyboard_send_enter(st->keyboard_res, srv_next_serial(st), s->res, &keys);
      wl_array_release(&keys);
      st->log->kb_enter_count++;
    }
  } else if (s->layer && s->layer->pending_kb_enter && s->layer->kb_mode == 1 && st->keyboard_res) {
    // Real Sway/wlroots grants wl_keyboard.enter once the layer surface has acked & committed a buffer.
    s->layer->pending_kb_enter = 0;
    struct wl_array keys;
    wl_array_init(&keys);
    wl_keyboard_send_enter(st->keyboard_res, srv_next_serial(st), s->res, &keys);
    wl_array_release(&keys);
    st->log->kb_enter_count++;
  } else if (s->xdg && s->xdg->tl_res && !s->xdg->configured_once) {
    s->xdg->configured_once = 1;
    uint32_t ser = srv_next_serial(st);
    struct wl_array states;
    wl_array_init(&states);
    wl_resource_post_event(s->xdg->tl_res, 0 /* configure */, (int32_t)0, (int32_t)0, &states);
    wl_array_release(&states);
    wl_resource_post_event(s->xdg->res, 0 /* configure */, ser);
  }
}
static void srv_surf_set_transform(struct wl_client *c, struct wl_resource *r, int32_t t) { (void)c; (void)r; (void)t; }
static void srv_surf_set_scale(struct wl_client *c, struct wl_resource *r, int32_t sc) { (void)c; (void)r; (void)sc; }
static void srv_surf_damage_buf(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) {
  (void)c; (void)r; (void)x; (void)y; (void)w; (void)h;
}
static void srv_surf_offset(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y) {
  (void)c; (void)r; (void)x; (void)y;
}

static const struct wl_surface_interface srv_surf_impl = {
    srv_surf_destroy, srv_surf_attach, srv_surf_damage, srv_surf_frame,
    srv_surf_set_opaque, srv_surf_set_input, srv_surf_commit,
    srv_surf_set_transform, srv_surf_set_scale, srv_surf_damage_buf, srv_surf_offset,
};

static void srv_surf_res_destroy(struct wl_resource *r) {
  SrvSurface *s = (SrvSurface *)wl_resource_get_user_data(r);
  if (s) {
    if (s->layer) s->layer->surf = NULL;
    if (s->xdg) s->xdg->surf = NULL;
    free(s);
  }
}

// ---- wl_region ----
static void srv_reg_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void srv_reg_add(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) {
  (void)c; (void)r; (void)x; (void)y; (void)w; (void)h;
}
static void srv_reg_sub(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) {
  (void)c; (void)r; (void)x; (void)y; (void)w; (void)h;
}
static const struct wl_region_interface srv_reg_impl = {srv_reg_destroy, srv_reg_add, srv_reg_sub};

// ---- wl_compositor ----
static void srv_comp_create_surface(struct wl_client *c, struct wl_resource *r, uint32_t id) {
  SrvState *st = (SrvState *)wl_resource_get_user_data(r);
  struct wl_resource *sr = wl_resource_create(c, &wl_surface_interface, wl_resource_get_version(r), id);
  SrvSurface *s = (SrvSurface *)calloc(1, sizeof *s);
  s->st = st;
  s->res = sr;
  wl_resource_set_implementation(sr, &srv_surf_impl, s, srv_surf_res_destroy);
}
static void srv_comp_create_region(struct wl_client *c, struct wl_resource *r, uint32_t id) {
  struct wl_resource *rr = wl_resource_create(c, &wl_region_interface, wl_resource_get_version(r), id);
  wl_resource_set_implementation(rr, &srv_reg_impl, NULL, NULL);
}
static const struct wl_compositor_interface srv_comp_impl = {srv_comp_create_surface, srv_comp_create_region};
static void srv_bind_comp(struct wl_client *c, void *data, uint32_t ver, uint32_t id) {
  struct wl_resource *r = wl_resource_create(c, &wl_compositor_interface, ver < 4 ? ver : 4, id);
  wl_resource_set_implementation(r, &srv_comp_impl, data, NULL);
}

// ---- wl_subcompositor / wl_subsurface ----
static void srv_subsurf_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void srv_subsurf_set_pos(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y) {
  (void)c; (void)r; (void)x; (void)y;
}
static void srv_subsurf_place(struct wl_client *c, struct wl_resource *r, struct wl_resource *sib) {
  (void)c; (void)r; (void)sib;
}
static void srv_subsurf_noop(struct wl_client *c, struct wl_resource *r) { (void)c; (void)r; }
static const struct wl_subsurface_interface srv_subsurf_impl = {
    srv_subsurf_destroy, srv_subsurf_set_pos, srv_subsurf_place, srv_subsurf_place, srv_subsurf_noop, srv_subsurf_noop,
};
static void srv_subcomp_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void srv_subcomp_get_subsurface(struct wl_client *c, struct wl_resource *r, uint32_t id,
                                       struct wl_resource *surf, struct wl_resource *parent) {
  (void)surf; (void)parent;
  struct wl_resource *sr = wl_resource_create(c, &wl_subsurface_interface, wl_resource_get_version(r), id);
  wl_resource_set_implementation(sr, &srv_subsurf_impl, NULL, NULL);
}
static const struct wl_subcompositor_interface srv_subcomp_impl = {srv_subcomp_destroy, srv_subcomp_get_subsurface};
static void srv_bind_subcomp(struct wl_client *c, void *data, uint32_t ver, uint32_t id) {
  (void)data;
  struct wl_resource *r = wl_resource_create(c, &wl_subcompositor_interface, ver < 1 ? ver : 1, id);
  wl_resource_set_implementation(r, &srv_subcomp_impl, NULL, NULL);
}

// ---- wl_data_device_manager ----
static void srv_dd_noop_drag(struct wl_client *c, struct wl_resource *r, struct wl_resource *a,
                             struct wl_resource *b, struct wl_resource *d, uint32_t ser) {
  (void)c; (void)r; (void)a; (void)b; (void)d; (void)ser;
}
static void srv_dd_selection(struct wl_client *c, struct wl_resource *r, struct wl_resource *s, uint32_t ser) {
  (void)c; (void)s; (void)ser;
  SrvState *st = wl_resource_get_user_data(r);
  __atomic_add_fetch(&st->log->selections, 1, __ATOMIC_RELEASE);
}
static void srv_dd_release(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static const struct wl_data_device_interface srv_dd_impl = {srv_dd_noop_drag, srv_dd_selection, srv_dd_release};
static void srv_source_offer(struct wl_client *c, struct wl_resource *r, const char *mime) {
  (void)c; (void)r; (void)mime;
}
static const struct wl_data_source_interface srv_source_impl = {
    .offer = srv_source_offer, .destroy = srv_dd_release,
};
static void srv_ddm_create_src(struct wl_client *c, struct wl_resource *r, uint32_t id) {
  (void)r;
  struct wl_resource *sr = wl_resource_create(c, &wl_data_source_interface, 1, id);
  wl_resource_set_implementation(sr, &srv_source_impl, NULL, NULL);
}
static void srv_ddm_get_dd(struct wl_client *c, struct wl_resource *r, uint32_t id, struct wl_resource *seat) {
  (void)seat;
  struct wl_resource *dr = wl_resource_create(c, &wl_data_device_interface, wl_resource_get_version(r), id);
  wl_resource_set_implementation(dr, &srv_dd_impl, wl_resource_get_user_data(r), NULL);
}
static const struct wl_data_device_manager_interface srv_ddm_impl = {srv_ddm_create_src, srv_ddm_get_dd};
static void srv_bind_ddm(struct wl_client *c, void *data, uint32_t ver, uint32_t id) {
  struct wl_resource *r = wl_resource_create(c, &wl_data_device_manager_interface, ver < 3 ? ver : 3, id);
  wl_resource_set_implementation(r, &srv_ddm_impl, data, NULL);
}

// ---- wl_shm / wl_shm_pool / wl_buffer ----
static void srv_buf_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static const struct wl_buffer_interface srv_buf_impl = {srv_buf_destroy};
static void srv_pool_create_buf(struct wl_client *c, struct wl_resource *r, uint32_t id,
                                int32_t off, int32_t w, int32_t h, int32_t stride, uint32_t fmt) {
  (void)r; (void)off; (void)w; (void)h; (void)stride; (void)fmt;
  struct wl_resource *br = wl_resource_create(c, &wl_buffer_interface, 1, id);
  wl_resource_set_implementation(br, &srv_buf_impl, NULL, NULL);
}
static void srv_pool_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void srv_pool_resize(struct wl_client *c, struct wl_resource *r, int32_t sz) { (void)c; (void)r; (void)sz; }
static const struct wl_shm_pool_interface srv_pool_impl = {srv_pool_create_buf, srv_pool_destroy, srv_pool_resize};
static void srv_shm_create_pool(struct wl_client *c, struct wl_resource *r, uint32_t id, int32_t fd, int32_t sz) {
  (void)r; (void)sz;
  if (fd >= 0) close(fd);
  struct wl_resource *pr = wl_resource_create(c, &wl_shm_pool_interface, 1, id);
  wl_resource_set_implementation(pr, &srv_pool_impl, NULL, NULL);
}
static const struct wl_shm_interface srv_shm_impl = { .create_pool = srv_shm_create_pool };
static void srv_bind_shm(struct wl_client *c, void *data, uint32_t ver, uint32_t id) {
  (void)data;
  struct wl_resource *r = wl_resource_create(c, &wl_shm_interface, ver < 1 ? ver : 1, id);
  wl_resource_set_implementation(r, &srv_shm_impl, NULL, NULL);
  wl_shm_send_format(r, WL_SHM_FORMAT_ARGB8888);
  wl_shm_send_format(r, WL_SHM_FORMAT_XRGB8888);
}

// ---- wl_output (2 monitors: #0 (0,0,1600,1000)@1x and #1 (1600,0,1920,1080)@2x) ----
typedef struct SrvOutputCfg {
  int idx;
  int x, y, mode_w, mode_h, scale;
  const char *name;
} SrvOutputCfg;

static SrvOutputCfg srv_outputs[2] = {
    {0, 0, 0, 1600, 1000, 1, "HEADLESS-1"},
    {1, 1600, 0, 1920, 1080, 1, "HEADLESS-2"},
};

static void srv_output_release(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static const struct wl_output_interface srv_output_impl = {srv_output_release};
static void srv_bind_output(struct wl_client *c, void *data, uint32_t ver, uint32_t id) {
  SrvOutputCfg *cfg = (SrvOutputCfg *)data;
  uint32_t v = ver < 4 ? ver : 4;
  struct wl_resource *r = wl_resource_create(c, &wl_output_interface, v, id);
  wl_resource_set_implementation(r, &srv_output_impl, cfg, NULL);
  wl_output_send_geometry(r, cfg->x, cfg->y, 400, 250, WL_OUTPUT_SUBPIXEL_UNKNOWN, "Invar", cfg->name,
                          WL_OUTPUT_TRANSFORM_NORMAL);
  wl_output_send_mode(r, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED, cfg->mode_w, cfg->mode_h, 60000);
  if (v >= 2) wl_output_send_scale(r, cfg->scale);
  if (v >= 4) {
    wl_output_send_name(r, cfg->name);
    wl_output_send_description(r, cfg->name);
  }
  if (v >= 2) wl_output_send_done(r);
}

// ---- wl_seat / wl_pointer / wl_keyboard ----
static void srv_ptr_set_cursor(struct wl_client *c, struct wl_resource *r, uint32_t ser, struct wl_resource *s,
                               int32_t hx, int32_t hy) {
  (void)c; (void)r; (void)ser; (void)s; (void)hx; (void)hy;
}
static void srv_ptr_release(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static const struct wl_pointer_interface srv_ptr_impl = {srv_ptr_set_cursor, srv_ptr_release};

static void srv_kbd_release(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static const struct wl_keyboard_interface srv_kbd_impl = {srv_kbd_release};
static void srv_kbd_res_destroy(struct wl_resource *r) {
  SrvState *st = (SrvState *)wl_resource_get_user_data(r);
  if (st && st->keyboard_res == r) st->keyboard_res = NULL;
}

static void srv_seat_get_ptr(struct wl_client *c, struct wl_resource *r, uint32_t id) {
  struct wl_resource *pr = wl_resource_create(c, &wl_pointer_interface, wl_resource_get_version(r), id);
  wl_resource_set_implementation(pr, &srv_ptr_impl, NULL, NULL);
}
static void srv_seat_get_kbd(struct wl_client *c, struct wl_resource *r, uint32_t id) {
  SrvState *st = (SrvState *)wl_resource_get_user_data(r);
  struct wl_resource *kr = wl_resource_create(c, &wl_keyboard_interface, wl_resource_get_version(r), id);
  wl_resource_set_implementation(kr, &srv_kbd_impl, st, srv_kbd_res_destroy);
  st->keyboard_res = kr;
  // Send a minimal valid XKB keymap so GTK4's seat initializes cleanly.
  static const char kmap[] =
      "xkb_keymap {\n"
      "  xkb_keycodes { minimum = 8; maximum = 255; <ESC> = 9; };\n"
      "  xkb_types { type \"ONE_LEVEL\" { modifiers = none; }; };\n"
      "  xkb_compatibility { interpret Any { action = NoAction(); }; };\n"
      "  xkb_symbols { key <ESC> { [ Escape ] }; };\n"
      "};\n";
  int fd = memfd_create("invar-test-kmap", MFD_CLOEXEC);
  if (fd >= 0) {
    if (write(fd, kmap, sizeof(kmap)) > 0) {
      wl_keyboard_send_keymap(kr, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, (uint32_t)sizeof(kmap));
    }
    close(fd);
  }
}
static void srv_seat_get_touch(struct wl_client *c, struct wl_resource *r, uint32_t id) {
  (void)c; (void)r; (void)id;
}
static void srv_seat_release(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static const struct wl_seat_interface srv_seat_impl = {
    srv_seat_get_ptr, srv_seat_get_kbd, srv_seat_get_touch, srv_seat_release,
};
static void srv_bind_seat(struct wl_client *c, void *data, uint32_t ver, uint32_t id) {
  uint32_t v = ver < 7 ? ver : 7;
  struct wl_resource *r = wl_resource_create(c, &wl_seat_interface, v, id);
  wl_resource_set_implementation(r, &srv_seat_impl, data, NULL);
  wl_seat_send_capabilities(r, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
  if (v >= 2) wl_seat_send_name(r, "seat0");
}

// ---- xdg_wm_base / xdg_surface / xdg_toplevel ----
static void srv_xdg_tl_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void srv_xdg_tl_noop1(struct wl_client *c, struct wl_resource *r, void *a) { (void)c; (void)r; (void)a; }
static void srv_xdg_tl_noop2(struct wl_client *c, struct wl_resource *r, int32_t a, int32_t b) {
  (void)c; (void)r; (void)a; (void)b;
}
static void srv_xdg_tl_noop0(struct wl_client *c, struct wl_resource *r) { (void)c; (void)r; }
static void srv_xdg_tl_noop_menu(struct wl_client *c, struct wl_resource *r, struct wl_resource *s,
                                 uint32_t ser, int32_t x, int32_t y) {
  (void)c; (void)r; (void)s; (void)ser; (void)x; (void)y;
}
static void srv_xdg_tl_noop_move(struct wl_client *c, struct wl_resource *r, struct wl_resource *s, uint32_t ser) {
  (void)c; (void)r; (void)s; (void)ser;
}
static void srv_xdg_tl_noop_resize(struct wl_client *c, struct wl_resource *r, struct wl_resource *s,
                                   uint32_t ser, uint32_t e) {
  (void)c; (void)r; (void)s; (void)ser; (void)e;
}
struct srv_xdg_tl_iface_funcs {
  void (*destroy)(struct wl_client *, struct wl_resource *);
  void (*set_parent)(struct wl_client *, struct wl_resource *, void *);
  void (*set_title)(struct wl_client *, struct wl_resource *, void *);
  void (*set_app_id)(struct wl_client *, struct wl_resource *, void *);
  void (*show_window_menu)(struct wl_client *, struct wl_resource *, struct wl_resource *, uint32_t, int32_t, int32_t);
  void (*move)(struct wl_client *, struct wl_resource *, struct wl_resource *, uint32_t);
  void (*resize)(struct wl_client *, struct wl_resource *, struct wl_resource *, uint32_t, uint32_t);
  void (*set_max_size)(struct wl_client *, struct wl_resource *, int32_t, int32_t);
  void (*set_min_size)(struct wl_client *, struct wl_resource *, int32_t, int32_t);
  void (*set_maximized)(struct wl_client *, struct wl_resource *);
  void (*unset_maximized)(struct wl_client *, struct wl_resource *);
  void (*set_fullscreen)(struct wl_client *, struct wl_resource *, void *);
  void (*unset_fullscreen)(struct wl_client *, struct wl_resource *);
  void (*set_minimized)(struct wl_client *, struct wl_resource *);
};
static const struct srv_xdg_tl_iface_funcs srv_xdg_tl_impl = {
    srv_xdg_tl_destroy, srv_xdg_tl_noop1, srv_xdg_tl_noop1, srv_xdg_tl_noop1,
    srv_xdg_tl_noop_menu, srv_xdg_tl_noop_move, srv_xdg_tl_noop_resize,
    srv_xdg_tl_noop2, srv_xdg_tl_noop2, srv_xdg_tl_noop0, srv_xdg_tl_noop0,
    srv_xdg_tl_noop1, srv_xdg_tl_noop0, srv_xdg_tl_noop0,
};

static void srv_xdg_tl_res_destroy(struct wl_resource *r) {
  SrvXdgSurf *xs = (SrvXdgSurf *)wl_resource_get_user_data(r);
  if (xs && xs->tl_res == r) xs->tl_res = NULL;
}

static void srv_xdg_surf_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void srv_xdg_surf_get_tl(struct wl_client *c, struct wl_resource *r, uint32_t id) {
  SrvXdgSurf *xs = (SrvXdgSurf *)wl_resource_get_user_data(r);
  struct wl_resource *tr = wl_resource_create(c, &srv_xdg_toplevel_iface, wl_resource_get_version(r), id);
  wl_resource_set_implementation(tr, &srv_xdg_tl_impl, xs, srv_xdg_tl_res_destroy);
  if (xs) {
    xs->tl_res = tr;
    xs->st->log->xdg_toplevels_created++;
  }
}
static void srv_xdg_surf_get_pop(struct wl_client *c, struct wl_resource *r, uint32_t id,
                                 struct wl_resource *p, struct wl_resource *pos) {
  (void)p; (void)pos;
  struct wl_resource *pr = wl_resource_create(c, &srv_xdg_popup_iface, wl_resource_get_version(r), id);
  wl_resource_set_implementation(pr, NULL, NULL, NULL);
}
static void srv_xdg_surf_geom(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) {
  (void)c; (void)r; (void)x; (void)y; (void)w; (void)h;
}
static void srv_xdg_surf_ack(struct wl_client *c, struct wl_resource *r, uint32_t ser) { (void)c; (void)r; (void)ser; }

struct srv_xdg_surf_iface_funcs {
  void (*destroy)(struct wl_client *, struct wl_resource *);
  void (*get_toplevel)(struct wl_client *, struct wl_resource *, uint32_t);
  void (*get_popup)(struct wl_client *, struct wl_resource *, uint32_t, struct wl_resource *, struct wl_resource *);
  void (*set_window_geometry)(struct wl_client *, struct wl_resource *, int32_t, int32_t, int32_t, int32_t);
  void (*ack_configure)(struct wl_client *, struct wl_resource *, uint32_t);
};
static const struct srv_xdg_surf_iface_funcs srv_xdg_surf_impl = {
    srv_xdg_surf_destroy, srv_xdg_surf_get_tl, srv_xdg_surf_get_pop, srv_xdg_surf_geom, srv_xdg_surf_ack,
};
static void srv_xdg_surf_res_destroy(struct wl_resource *r) {
  SrvXdgSurf *xs = (SrvXdgSurf *)wl_resource_get_user_data(r);
  if (xs) {
    if (xs->surf && xs->surf->xdg == xs) xs->surf->xdg = NULL;
    free(xs);
  }
}

static void srv_xdg_wm_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void srv_xdg_wm_create_pos(struct wl_client *c, struct wl_resource *r, uint32_t id) {
  struct wl_resource *pr = wl_resource_create(c, &srv_xdg_positioner_iface, wl_resource_get_version(r), id);
  wl_resource_set_implementation(pr, NULL, NULL, NULL);
}
static void srv_xdg_wm_get_surf(struct wl_client *c, struct wl_resource *r, uint32_t id, struct wl_resource *surf_res) {
  SrvState *st = (SrvState *)wl_resource_get_user_data(r);
  SrvSurface *surf = (SrvSurface *)wl_resource_get_user_data(surf_res);
  struct wl_resource *xr = wl_resource_create(c, &srv_xdg_surface_iface, wl_resource_get_version(r), id);
  SrvXdgSurf *xs = (SrvXdgSurf *)calloc(1, sizeof *xs);
  xs->st = st;
  xs->res = xr;
  xs->surf = surf;
  if (surf) surf->xdg = xs;
  st->log->xdg_surfaces_created++;
  wl_resource_set_implementation(xr, &srv_xdg_surf_impl, xs, srv_xdg_surf_res_destroy);
}
static void srv_xdg_wm_pong(struct wl_client *c, struct wl_resource *r, uint32_t ser) { (void)c; (void)r; (void)ser; }

struct srv_xdg_wm_iface_funcs {
  void (*destroy)(struct wl_client *, struct wl_resource *);
  void (*create_positioner)(struct wl_client *, struct wl_resource *, uint32_t);
  void (*get_xdg_surface)(struct wl_client *, struct wl_resource *, uint32_t, struct wl_resource *);
  void (*pong)(struct wl_client *, struct wl_resource *, uint32_t);
};
static const struct srv_xdg_wm_iface_funcs srv_xdg_wm_impl = {
    srv_xdg_wm_destroy, srv_xdg_wm_create_pos, srv_xdg_wm_get_surf, srv_xdg_wm_pong,
};
static void srv_bind_xdg_wm(struct wl_client *c, void *data, uint32_t ver, uint32_t id) {
  struct wl_resource *r = wl_resource_create(c, &srv_xdg_wm_base_iface, ver < 3 ? ver : 3, id);
  wl_resource_set_implementation(r, &srv_xdg_wm_impl, data, NULL);
}

// ---- zwlr_layer_shell_v1 / zwlr_layer_surface_v1 ----
static void srv_ls_set_size(struct wl_client *c, struct wl_resource *r, uint32_t w, uint32_t h) {
  (void)c;
  SrvLayerSurf *ls = (SrvLayerSurf *)wl_resource_get_user_data(r);
  if (ls) { ls->width = w; ls->height = h; ls->dirty = 1; }
}
static void srv_ls_set_anchor(struct wl_client *c, struct wl_resource *r, uint32_t a) {
  (void)c;
  SrvLayerSurf *ls = (SrvLayerSurf *)wl_resource_get_user_data(r);
  if (ls) { ls->anchor = a; ls->dirty = 1; }
}
static void srv_ls_set_excl(struct wl_client *c, struct wl_resource *r, int32_t z) {
  (void)c;
  SrvLayerSurf *ls = (SrvLayerSurf *)wl_resource_get_user_data(r);
  if (ls) { ls->exclusive_zone = z; ls->dirty = 1; }
}
static void srv_ls_set_margin(struct wl_client *c, struct wl_resource *r,
                              int32_t t, int32_t ri, int32_t b, int32_t l) {
  (void)c;
  SrvLayerSurf *ls = (SrvLayerSurf *)wl_resource_get_user_data(r);
  if (ls) { ls->m_top = t; ls->m_right = ri; ls->m_bottom = b; ls->m_left = l; ls->dirty = 1; }
}
static void srv_ls_set_kb(struct wl_client *c, struct wl_resource *r, uint32_t kb) {
  (void)c;
  SrvLayerSurf *ls = (SrvLayerSurf *)wl_resource_get_user_data(r);
  if (ls) { ls->kb_mode = kb; ls->dirty = 1; }
}
static void srv_ls_get_popup(struct wl_client *c, struct wl_resource *r, struct wl_resource *p) {
  (void)c; (void)r; (void)p;
}
static void srv_ls_ack(struct wl_client *c, struct wl_resource *r, uint32_t ser) {
  (void)c;
  SrvLayerSurf *ls = (SrvLayerSurf *)wl_resource_get_user_data(r);
  if (ls) {
    ls->acked_once = 1;
    ls->st->log->layer_acks++;
    ls->st->log->last_layer_ack_serial = ser;
    if (ls->pending_kb_enter && ls->kb_mode == 1 && ls->st->keyboard_res && ls->surf) {
      ls->pending_kb_enter = 0;
      struct wl_array keys;
      wl_array_init(&keys);
      wl_keyboard_send_enter(ls->st->keyboard_res, srv_next_serial(ls->st), ls->surf->res, &keys);
      wl_array_release(&keys);
      ls->st->log->kb_enter_count++;
    }
  }
}
static void srv_ls_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void srv_ls_set_layer(struct wl_client *c, struct wl_resource *r, uint32_t layer) {
  (void)c;
  SrvLayerSurf *ls = (SrvLayerSurf *)wl_resource_get_user_data(r);
  if (ls) { ls->layer = layer; ls->dirty = 1; }
}

struct srv_wlr_ls_iface_funcs {
  void (*set_size)(struct wl_client *, struct wl_resource *, uint32_t, uint32_t);
  void (*set_anchor)(struct wl_client *, struct wl_resource *, uint32_t);
  void (*set_exclusive_zone)(struct wl_client *, struct wl_resource *, int32_t);
  void (*set_margin)(struct wl_client *, struct wl_resource *, int32_t, int32_t, int32_t, int32_t);
  void (*set_keyboard_interactivity)(struct wl_client *, struct wl_resource *, uint32_t);
  void (*get_popup)(struct wl_client *, struct wl_resource *, struct wl_resource *);
  void (*ack_configure)(struct wl_client *, struct wl_resource *, uint32_t);
  void (*destroy)(struct wl_client *, struct wl_resource *);
  void (*set_layer)(struct wl_client *, struct wl_resource *, uint32_t);
};
static const struct srv_wlr_ls_iface_funcs srv_wlr_ls_impl = {
    srv_ls_set_size, srv_ls_set_anchor, srv_ls_set_excl, srv_ls_set_margin,
    srv_ls_set_kb, srv_ls_get_popup, srv_ls_ack, srv_ls_destroy, srv_ls_set_layer,
};

static void srv_ls_res_destroy(struct wl_resource *r) {
  SrvLayerSurf *ls = (SrvLayerSurf *)wl_resource_get_user_data(r);
  if (ls) {
    ls->st->log->layer_surfaces_destroyed++;
    if (ls->st->active_layer == ls) ls->st->active_layer = NULL;
    if (ls->surf && ls->surf->layer == ls) ls->surf->layer = NULL;
    free(ls);
  }
}

static void srv_wlr_get_ls(struct wl_client *c, struct wl_resource *r, uint32_t id,
                           struct wl_resource *surf_res, struct wl_resource *out_res,
                           uint32_t layer, const char *ns) {
  SrvState *st = (SrvState *)wl_resource_get_user_data(r);
  SrvSurface *surf = (SrvSurface *)wl_resource_get_user_data(surf_res);
  SrvOutputCfg *ocfg = out_res ? (SrvOutputCfg *)wl_resource_get_user_data(out_res) : NULL;
  struct wl_resource *lr = wl_resource_create(c, &srv_wlr_layer_surface_iface, wl_resource_get_version(r), id);
  SrvLayerSurf *ls = (SrvLayerSurf *)calloc(1, sizeof *ls);
  ls->st = st;
  ls->res = lr;
  ls->surf = surf;
  ls->output_idx = ocfg ? ocfg->idx : -1;
  ls->layer = layer;
  ls->dirty = 1;
  snprintf(ls->ns, sizeof ls->ns, "%s", ns ? ns : "");
  if (surf) surf->layer = ls;
  st->active_layer = ls;
  st->log->layer_surfaces_created++;
  wl_resource_set_implementation(lr, &srv_wlr_ls_impl, ls, srv_ls_res_destroy);
}
static void srv_wlr_shell_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }

struct srv_wlr_shell_iface_funcs {
  void (*get_layer_surface)(struct wl_client *, struct wl_resource *, uint32_t,
                            struct wl_resource *, struct wl_resource *, uint32_t, const char *);
  void (*destroy)(struct wl_client *, struct wl_resource *);
};
static const struct srv_wlr_shell_iface_funcs srv_wlr_shell_impl = {srv_wlr_get_ls, srv_wlr_shell_destroy};

static void srv_bind_wlr_shell(struct wl_client *c, void *data, uint32_t ver, uint32_t id) {
  SrvState *st = (SrvState *)data;
  uint32_t v = ver < (uint32_t)st->advertise_layer_ver ? ver : (uint32_t)st->advertise_layer_ver;
  st->log->layer_shell_bound_ver = (int)v;
  struct wl_resource *r = wl_resource_create(c, &srv_wlr_layer_shell_iface, v, id);
  wl_resource_set_implementation(r, &srv_wlr_shell_impl, st, NULL);
}

// ---- Test harness helpers ----
static int g_failed = 0;
#define CHECK(cond)                                                                                   \
  do {                                                                                                \
    if (!(cond)) {                                                                                    \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                 \
      g_failed = 1;                                                                                   \
    }                                                                                                 \
  } while (0)

static void pump_gtk(int ms) {
  int iters = ms / 5;
  if (iters < 1) iters = 1;
  for (int i = 0; i < iters; i++) {
    while (g_main_context_pending(NULL)) g_main_context_iteration(NULL, FALSE);
    g_usleep(5000);
  }
  while (g_main_context_pending(NULL)) g_main_context_iteration(NULL, FALSE);
}

static int drain_blur_count(int target_wid) {
  char needle[64];
  snprintf(needle, sizeof needle, "{\"window_blur\":%d}", target_wid);
  int hits = 0;
  int32_t n = mb_host_post_take();
  for (int32_t i = 0; i < n; i++) {
    char *ch = invar_host_post_next_utf8();
    char *js = invar_host_post_json_utf8();
    if (ch && js && strcmp(ch, "system") == 0 && strcmp(js, needle) == 0) hits++;
    free(ch);
    free(js);
  }
  return hits;
}

typedef void (*ChildScenarioFn)(SharedLog *log);

static int run_wayland_scenario(const char *label, int advertise_layer_ver, ChildScenarioFn fn) {
  char dir_tpl[] = "/tmp/invar-wl-test-XXXXXX";
  char *rdir = mkdtemp(dir_tpl);
  if (!rdir) {
    perror("mkdtemp");
    return 1;
  }
  setenv("XDG_RUNTIME_DIR", rdir, 1);

  SharedLog *log = (SharedLog *)mmap(
      NULL, sizeof(SharedLog), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (log == MAP_FAILED) {
    perror("mmap");
    rmdir(rdir);
    return 1;
  }
  memset(log, 0, sizeof *log);

  SrvState st;
  memset(&st, 0, sizeof st);
  st.display = wl_display_create();
  st.log = log;
  st.advertise_layer_ver = advertise_layer_ver;

  const char *sock = wl_display_add_socket_auto(st.display);
  if (!sock) {
    fprintf(stderr, "FAIL %s: wl_display_add_socket_auto failed\n", label);
    wl_display_destroy(st.display);
    munmap(log, sizeof *log);
    rmdir(rdir);
    return 1;
  }

  wl_global_create(st.display, &wl_compositor_interface, 4, &st, srv_bind_comp);
  wl_global_create(st.display, &wl_subcompositor_interface, 1, &st, srv_bind_subcomp);
  wl_global_create(st.display, &wl_shm_interface, 1, &st, srv_bind_shm);
  wl_global_create(st.display, &wl_data_device_manager_interface, 3, &st, srv_bind_ddm);
  wl_global_create(st.display, &wl_output_interface, 4, &srv_outputs[0], srv_bind_output);
  wl_global_create(st.display, &wl_output_interface, 4, &srv_outputs[1], srv_bind_output);
  wl_global_create(st.display, &wl_seat_interface, 7, &st, srv_bind_seat);
  wl_global_create(st.display, &srv_xdg_wm_base_iface, 3, &st, srv_bind_xdg_wm);
  if (advertise_layer_ver > 0) {
    wl_global_create(st.display, &srv_wlr_layer_shell_iface, advertise_layer_ver, &st, srv_bind_wlr_shell);
  }

  pid_t pid = fork();
  if (pid < 0) {
    perror("fork");
    wl_display_destroy(st.display);
    munmap(log, sizeof *log);
    rmdir(rdir);
    return 1;
  }
  if (pid == 0) {
    unsetenv("WAYLAND_SOCKET");
    setenv("GDK_BACKEND", "wayland", 1);
    setenv("WAYLAND_DISPLAY", sock, 1);
    setenv("GSK_RENDERER", "cairo", 1);
    g_failed = 0;
    fn(log);
    _exit(g_failed ? 1 : 0);
  }

  struct wl_event_loop *loop = wl_display_get_event_loop(st.display);
  int ev_fd = wl_event_loop_get_fd(loop);
  int status = 0;
  int child_done = 0;
  for (int ticks = 0; ticks < 400; ticks++) {
    wl_display_flush_clients(st.display);
    if (__atomic_load_n(&log->trigger_kb_blur, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&log->kb_blur_sent, __ATOMIC_ACQUIRE) &&
        st.keyboard_res && st.active_layer && st.active_layer->surf) {
      wl_keyboard_send_leave(st.keyboard_res, srv_next_serial(&st), st.active_layer->surf->res);
      wl_display_flush_clients(st.display);
      __atomic_store_n(&log->kb_blur_sent, 1, __ATOMIC_RELEASE);
    }
    struct pollfd pfd = {ev_fd, POLLIN, 0};
    if (poll(&pfd, 1, 20) > 0) {
      wl_event_loop_dispatch(loop, 0);
    }
    pid_t w = waitpid(pid, &status, WNOHANG);
    if (w == pid) {
      child_done = 1;
      break;
    }
  }
  if (!child_done) {
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    fprintf(stderr, "FAIL %s: child timed out\n", label);
    wl_display_destroy(st.display);
    munmap(log, sizeof *log);
    rmdir(rdir);
    return 1;
  }

  wl_display_destroy(st.display);
  munmap(log, sizeof *log);
  char sock_path[256];
  snprintf(sock_path, sizeof sock_path, "%s/%s", rdir, sock);
  unlink(sock_path);
  snprintf(sock_path, sizeof sock_path, "%s/%s.lock", rdir, sock);
  unlink(sock_path);
  rmdir(rdir);

  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    fprintf(stderr, "FAIL %s: child exited with status=%d\n", label, status);
    return 1;
  }
  return 0;
}

typedef struct TestShmBind {
  struct wl_shm *shm;
} TestShmBind;

static void test_shm_on_global(void *data, struct wl_registry *reg, uint32_t name,
                               const char *iface, uint32_t ver) {
  (void)ver;
  TestShmBind *b = (TestShmBind *)data;
  if (strcmp(iface, "wl_shm") == 0 && !b->shm) {
    b->shm = (struct wl_shm *)wl_registry_bind(reg, name, &wl_shm_interface, 1);
  }
}
static void test_shm_on_remove(void *data, struct wl_registry *reg, uint32_t name) {
  (void)data; (void)reg; (void)name;
}
static const struct wl_registry_listener test_shm_reg_listener = {
    test_shm_on_global, test_shm_on_remove,
};

// Simulates an in-flight Mesa EGL SwapBuffers commit attaching a non-NULL wl_buffer
// onto a hidden, role-less wl_surface right after hide destroyed its layer_surface.
static struct wl_buffer *test_attach_stale_buffer(struct wl_display *wl_d, struct wl_surface *wl_s) {
  struct wl_event_queue *q = wl_display_create_queue(wl_d);
  struct wl_display *dw = (struct wl_display *)wl_proxy_create_wrapper(wl_d);
  wl_proxy_set_queue((struct wl_proxy *)dw, q);
  struct wl_registry *reg = wl_display_get_registry(dw);
  TestShmBind bind = {NULL};
  wl_registry_add_listener(reg, &test_shm_reg_listener, &bind);
  wl_display_roundtrip_queue(wl_d, q);
  struct wl_buffer *buf = NULL;
  if (bind.shm) {
    char tmpl[] = "/tmp/invar-wl-stale-XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd >= 0) {
      unlink(tmpl);
      if (ftruncate(fd, 16) == 0) {
        struct wl_shm_pool *pool = wl_shm_create_pool(bind.shm, fd, 16);
        if (pool) {
          buf = wl_shm_pool_create_buffer(pool, 0, 2, 2, 8, WL_SHM_FORMAT_ARGB8888);
          wl_shm_pool_destroy(pool);
        }
      }
      close(fd);
    }
    if (buf) {
      wl_proxy_set_queue((struct wl_proxy *)buf, NULL);
      wl_surface_attach(wl_s, buf, 0, 0);
      wl_surface_commit(wl_s);
      wl_display_roundtrip_queue(wl_d, q);
    }
    wl_shm_destroy(bind.shm);
  }
  wl_registry_destroy(reg);
  wl_proxy_wrapper_destroy(dw);
  wl_event_queue_destroy(q);
  return buf;
}

static void test_orphan_frame_done(void *data, struct wl_callback *cb, uint32_t time) {
  (void)time;
  int *hits = (int *)data;
  (*hits)++;
  wl_callback_destroy(cb);
}
static const struct wl_callback_listener test_orphan_frame_listener = {
    test_orphan_frame_done,
};

// ---- Scenario 1: zwlr_layer_shell_v1 v4 full lifecycle + multi-monitor + blur ----
static void scenario_v4_full(SharedLog *log) {
  CHECK(gtk_init_check());
  GdkDisplay *disp = gdk_display_get_default();
  CHECK(disp != NULL && GDK_IS_WAYLAND_DISPLAY(disp));
  if (!disp) return;

  CHECK(!mb_host_windows(18, 0, NULL));

  // Primary window wid=0 must stay a normal xdg_toplevel.
  GtkWidget *main_win = gtk_window_new();
  gtk_window_set_default_size(GTK_WINDOW(main_win), 800, 600);
  mb_linux_test_bind_window_slot(0, main_win);
  gtk_window_present(GTK_WINDOW(main_win));
  pump_gtk(80);
  CHECK(log->xdg_toplevels_created == 1);
  CHECK(log->layer_surfaces_created == 0);

  // Decorated normal secondary window wid=2 must stay xdg_toplevel even after set_frame + hide/show.
  GtkWidget *normal_win = gtk_window_new();
  gtk_window_set_decorated(GTK_WINDOW(normal_win), TRUE);
  mb_linux_test_bind_window_slot_opts(2, normal_win, 0, 0, 0, 0);
  mb_host_window_set_level(2, 1);  // must not opt a normal Wayland window into layer shell
  mb_host_window_set_frame(2, 300.0, 120.0, 400.0, 300.0);
  mb_host_window_set_visible(2, 1);
  pump_gtk(80);
  CHECK(log->xdg_toplevels_created == 2);
  CHECK(log->layer_surfaces_created == 0);
  mb_host_window_set_visible(2, 0);
  pump_gtk(60);
  mb_host_window_set_visible(2, 1);
  pump_gtk(80);
  CHECK(log->xdg_toplevels_created == 3);
  CHECK(log->layer_surfaces_created == 0);
  mb_linux_test_bind_window_slot(2, NULL);
  gtk_window_destroy(GTK_WINDOW(normal_win));
  pump_gtk(40);

  // Floating borderless secondary window wid=1 (activatable tray popover).
  GtkWidget *pop = gtk_window_new();
  gtk_window_set_decorated(GTK_WINDOW(pop), FALSE);
  mb_linux_test_bind_window_slot_opts(1, pop, 1, 0, 3, 0);

  // Case A: set_frame BEFORE initial show -> (40, 40, 260, 320) on output 0.
  // Activatable overlay uses EXCLUSIVE (1) keyboard interactivity while visible so compositors
  // deliver immediate keyboard input without bouncing focus back to the prior toplevel.
  mb_host_window_set_frame(1, 40.0, 40.0, 260.0, 320.0);
  mb_host_window_set_visible(1, 1);
  pump_gtk(120);
  CHECK(log->layer_shell_bound_ver == 4);
  CHECK(log->xdg_toplevels_created == 3);  // did NOT create xdg_toplevel for wid=1!
  CHECK(log->layer_surfaces_created == 1);
  CHECK(log->kb_enter_count >= 1);
  CHECK(log->commit_count == 1);
  if (log->commit_count >= 1) {
    RecordedCommit c0 = log->commits[0];
    CHECK(c0.is_layer == 1);
    CHECK(c0.output_idx == 0);
    CHECK(c0.layer == 3);  // OVERLAY
    CHECK(c0.anchor == 5);  // TOP | LEFT
    CHECK(c0.exclusive_zone == -1);
    CHECK(c0.m_top == 40 && c0.m_left == 40 && c0.m_right == 0 && c0.m_bottom == 0);
    CHECK(c0.width == 260 && c0.height == 320);
    CHECK(c0.kb_mode == 1);  // stays EXCLUSIVE while visible (no bounce back to toplevel)
    CHECK(strcmp(c0.ns, "invar-overlay") == 0);
  }
  CHECK(log->layer_acks >= 1);
  CHECK(log->last_layer_ack_serial == log->last_layer_sent_serial);
  CHECK(drain_blur_count(1) == 0);  // opening must NOT emit spurious window_blur

  // Case B: live move while mapped -> (850, 190, 280, 340) on same output 0 (no recreation).
  int commits_before_b = log->commit_count;
  mb_host_window_set_frame(1, 850.0, 190.0, 280.0, 340.0);
  pump_gtk(80);
  CHECK(log->layer_surfaces_created == 1);  // reused existing layer surface
  CHECK(log->commit_count > commits_before_b);
  if (log->commit_count > commits_before_b) {
    RecordedCommit c = log->commits[log->commit_count - 1];
    CHECK(c.output_idx == 0);
    CHECK(c.m_top == 190 && c.m_left == 850);
    CHECK(c.width == 280 && c.height == 340);
    CHECK(c.kb_mode == 1);  // stays EXCLUSIVE
  }

  // Case C: invalid args ignored without disturbing active layer surface.
  int commits_before_c = log->commit_count;
  mb_host_window_set_frame(1, NAN, 10.0, 260.0, 320.0);
  mb_host_window_set_frame(1, 10.0, 10.0, 0.0, 320.0);
  mb_host_window_set_frame(1, 10.0, 10.0, 260.0, -5.0);
  pump_gtk(40);
  CHECK(log->commit_count == commits_before_c);

  // Case D: hide -> reposition -> re-show destroys old layer surface and creates fresh one at (120, 140),
  // without emitting spurious window_blur on programmatic hide.
  mb_host_window_set_visible(1, 0);
  pump_gtk(80);
  CHECK(log->layer_surfaces_destroyed >= 1);
  CHECK(drain_blur_count(1) == 0);
  mb_host_window_set_frame(1, 120.0, 140.0, 260.0, 320.0);
  mb_host_window_set_visible(1, 1);
  pump_gtk(120);
  CHECK(log->layer_surfaces_created == 2);
  if (log->commit_count >= 1) {
    RecordedCommit c = log->commits[log->commit_count - 1];
    CHECK(c.output_idx == 0);
    CHECK(c.m_top == 140 && c.m_left == 120);
    CHECK(c.width == 260 && c.height == 320);
    CHECK(c.kb_mode == 1);
  }

  // Case D2: simulate in-flight Mesa EGL SwapBuffers attaching and committing a real wl_buffer
  // onto the hidden role-less wl_surface right after hide, then reopen -> hide + stale buffer ->
  // reopen a 3rd time. Without detaching the stale buffer before get_layer_surface, wlroots/Sway
  // terminates the client with Protocol Error 71 ("layer_surface has never been configured").
  {
    GdkSurface *gsurf = gtk_native_get_surface(GTK_NATIVE(pop));
    struct wl_surface *wl_s = gsurf ? gdk_wayland_surface_get_wl_surface(gsurf) : NULL;
    GdkDisplay *gdisp = gdk_display_get_default();
    struct wl_display *wl_d = gdisp ? gdk_wayland_display_get_wl_display(gdisp) : NULL;
    CHECK(wl_s != NULL && wl_d != NULL);
    for (int round = 0; round < 2; round++) {
      int created_before = log->layer_surfaces_created;
      int detached_before = log->stale_buffer_detached;
      mb_host_window_set_visible(1, 0);
      pump_gtk(80);
      struct wl_buffer *stale_buf = test_attach_stale_buffer(wl_d, wl_s);
      CHECK(stale_buf != NULL);
      pump_gtk(40);
      mb_host_window_set_frame(1, 458.0, 2.0, 284.0, 270.0);
      mb_host_window_set_visible(1, 1);
      pump_gtk(120);
      CHECK(log->protocol_errors == 0);
      CHECK(log->stale_buffer_detached > detached_before);
      CHECK(log->layer_surfaces_created == created_before + 1);
      if (log->commit_count >= 1) {
        RecordedCommit c = log->commits[log->commit_count - 1];
        CHECK(c.output_idx == 0);
        CHECK(c.m_top == 2 && c.m_left == 458);
        CHECK(c.width == 284 && c.height == 270);
        CHECK(c.kb_mode == 1);
      }
      if (stale_buf) wl_buffer_destroy(stale_buf);
    }

    // Case D3: simulate an orphaned wl_surface.frame() on a hidden role-less layer surface
    // (as GTK4's gdk_wayland_surface_end_frame emits if unmapped mid-paint). The interposer must
    // intercept it so zero role-less frame callbacks reach the compositor and fire done on idle
    // so GTK4's GdkFrameClock stays unfrozen on the next reopen.
    {
      int orphan_done = 0;
      int enters_before = log->kb_enter_count;
      int created_before = log->layer_surfaces_created;
      mb_host_window_set_visible(1, 0);
      pump_gtk(80);
      struct wl_callback *orphan_cb = wl_surface_frame(wl_s);
      CHECK(orphan_cb != NULL);
      if (orphan_cb) {
        wl_callback_add_listener(orphan_cb, &test_orphan_frame_listener, &orphan_done);
      }
      pump_gtk(60);
      CHECK(orphan_done == 1);
      CHECK(log->roleless_frame_requests == 0);
      mb_host_window_set_frame(1, 458.0, 2.0, 284.0, 270.0);
      mb_host_window_set_visible(1, 1);
      pump_gtk(120);
      CHECK(log->protocol_errors == 0);
      CHECK(log->layer_surfaces_created == created_before + 1);
      CHECK(log->kb_enter_count > enters_before);
    }

    // Case D4: re-entrant hide while inside GtkWidget::snapshot defers unmap until after snapshot
    // exits (preventing gdk_wayland_surface_end_frame on a role-less surface), and a subsequent
    // show before idle cancels defer_hide cleanly.
    {
      int destroyed_before = log->layer_surfaces_destroyed;
      int created_before = log->layer_surfaces_created;
      mb_linux_test_set_in_snapshot(1, 1);
      mb_host_window_set_visible(1, 0);
      CHECK(gtk_widget_get_visible(pop));  // still visible while inside snapshot
      // Re-show before idle cancels deferred hide cleanly.
      mb_host_window_set_visible(1, 1);
      mb_linux_test_set_in_snapshot(1, 0);
      pump_gtk(60);
      CHECK(gtk_widget_get_visible(pop));
      CHECK(log->layer_surfaces_destroyed == destroyed_before);

      // Hide while inside snapshot, then exit snapshot -> idle performs the actual hide -> reopen cleanly.
      mb_linux_test_set_in_snapshot(1, 1);
      mb_host_window_set_visible(1, 0);
      CHECK(gtk_widget_get_visible(pop));
      mb_linux_test_set_in_snapshot(1, 0);
      pump_gtk(80);
      CHECK(!gtk_widget_get_visible(pop));
      CHECK(log->layer_surfaces_destroyed > destroyed_before);
      mb_host_window_set_visible(1, 1);
      pump_gtk(120);
      CHECK(gtk_widget_get_visible(pop));
      CHECK(log->protocol_errors == 0);
      CHECK(log->roleless_frame_requests == 0);
      CHECK(log->layer_surfaces_created == created_before + 1);

      // Primary window (wid=0) hide inside snapshot also defers until idle, then re-shows cleanly.
      mb_linux_test_set_in_snapshot(0, 1);
      mb_host_window_hide();
      CHECK(gtk_widget_get_visible(main_win));
      mb_linux_test_set_in_snapshot(0, 0);
      pump_gtk(80);
      CHECK(!gtk_widget_get_visible(main_win));
      mb_host_window_show();
      pump_gtk(100);
      CHECK(gtk_widget_get_visible(main_win));
      CHECK(log->protocol_errors == 0);

      // Output-hop set_frame inside snapshot defers hide+show remap until idle, then lands on output 1.
      int created_before_hop = log->layer_surfaces_created;
      mb_linux_test_set_in_snapshot(1, 1);
      mb_host_window_set_frame(1, 1700.0, 60.0, 260.0, 360.0);
      CHECK(log->layer_surfaces_created == created_before_hop);  // did NOT remap mid-snapshot
      mb_linux_test_set_in_snapshot(1, 0);
      pump_gtk(120);
      CHECK(log->layer_surfaces_created == created_before_hop + 1);
      CHECK(log->protocol_errors == 0);
      if (log->commit_count >= 1) {
        RecordedCommit c = log->commits[log->commit_count - 1];
        CHECK(c.output_idx == 1);
        CHECK(c.m_top == 60 && c.m_left == 100);
      }
      // Return pop to output 0 so Case E tests normal live hop from output 0 -> output 1.
      mb_host_window_set_frame(1, 120.0, 140.0, 260.0, 320.0);
      pump_gtk(120);
    }
  }

  // Case E: live hop onto secondary monitor #1 (origin x=1600) -> global (1700, 60) => local margin (100, 60).
  (void)drain_blur_count(1);
  int created_before_e = log->layer_surfaces_created;
  mb_host_window_set_frame(1, 1700.0, 60.0, 260.0, 360.0);
  pump_gtk(120);
  CHECK(log->layer_surfaces_created == created_before_e + 1);  // recreated cleanly on output 1
  CHECK(log->protocol_errors == 0);
  if (log->commit_count >= 1) {
    RecordedCommit c = log->commits[log->commit_count - 1];
    CHECK(c.output_idx == 1);
    CHECK(c.m_top == 60 && c.m_left == 100);
    CHECK(c.width == 260 && c.height == 360);
    CHECK(c.kb_mode == 1);
  }
  CHECK(drain_blur_count(1) == 0);  // internal output-hop remap must NOT emit spurious window_blur

  // Case F: if compositor sends wl_keyboard.leave while visible -> emits {"window_blur":1}.
  // Prepare while active. Focus must be checked at publication, even for an unconditional copy.
  void *files = mb_host_clipboard_files_prepare("/proc/self/exe\0");
  CHECK(files != NULL);
  __atomic_store_n(&log->trigger_kb_blur, 1, __ATOMIC_RELEASE);
  pump_gtk(120);
  CHECK(__atomic_load_n(&log->kb_blur_sent, __ATOMIC_ACQUIRE) == 1);
  CHECK(drain_blur_count(1) == 1);
  CHECK(!gtk_window_is_active(GTK_WINDOW(main_win)) && !gtk_window_is_active(GTK_WINDOW(pop)));
  int64_t gen = mb_host_clipboard_gen();
  CHECK(!mb_host_clipboard_files_publish(files, gen));
  CHECK(!mb_host_clipboard_files_publish(files, -1));
  gdk_display_sync(disp);
  CHECK(mb_host_clipboard_gen() == gen && __atomic_load_n(&log->selections, __ATOMIC_ACQUIRE) == 0);

  // Case G: window_front_here (op=2) on mapped overlay re-commits EXCLUSIVE keyboard interactivity.
  int enters_before_g = log->kb_enter_count;
  mb_host_windows(2, 1, NULL);
  pump_gtk(120);
  CHECK(log->kb_enter_count > enters_before_g);
  // Only the second window has focus. A fresh request may now publish exactly once.
  CHECK(!gtk_window_is_active(GTK_WINDOW(main_win)) && gtk_window_is_active(GTK_WINDOW(pop)));
  gen = mb_host_clipboard_gen();
  CHECK(mb_host_clipboard_files_publish(files, gen));
  CHECK(!mb_host_clipboard_files_publish(files, gen));
  gdk_display_sync(disp);
  CHECK(mb_host_clipboard_gen() > gen && __atomic_load_n(&log->selections, __ATOMIC_ACQUIRE) == 1);
  if (files) mb_host_clipboard_files_free(files);
  if (log->commit_count >= 1) {
    CHECK(log->commits[log->commit_count - 1].kb_mode == 1);
  }

  // Case H: noActivate overlay opens with NONE (0) — zero focus steal, zero spurious blur —
  // then window_focus_no_activate (op=9) upgrades it to EXCLUSIVE (1) so keyboard input works,
  // and hide->show resets it back to NONE (0).
  GtkWidget *hud = gtk_window_new();
  gtk_window_set_decorated(GTK_WINDOW(hud), FALSE);
  mb_linux_test_bind_window_slot_opts(3, hud, 1, 0, 3, 1);
  int enters_before_h = log->kb_enter_count;
  int commits_before_h = log->commit_count;
  int created_before_h = log->layer_surfaces_created;
  mb_host_window_set_frame(3, 20.0, 20.0, 180.0, 60.0);
  mb_host_window_set_visible(3, 1);
  pump_gtk(100);
  CHECK(log->layer_surfaces_created == created_before_h + 1);
  CHECK(log->protocol_errors == 0);
  CHECK(log->kb_enter_count == enters_before_h);  // did NOT steal keyboard focus
  CHECK(drain_blur_count(3) == 0);
  CHECK(log->commit_count > commits_before_h);
  if (log->commit_count > commits_before_h) {
    CHECK(log->commits[commits_before_h].kb_mode == 0);  // NONE on map
  }
  mb_host_windows(9, 3, NULL);  // window_focus_no_activate upgrades to EXCLUSIVE (1)
  pump_gtk(100);
  CHECK(log->kb_enter_count > enters_before_h);
  if (log->commit_count >= 1) {
    CHECK(log->commits[log->commit_count - 1].kb_mode == 1);
  }
  // Hide -> re-show resets noActivate overlay back to NONE (0).
  mb_host_window_set_visible(3, 0);
  pump_gtk(60);
  CHECK(drain_blur_count(3) == 0);
  int commits_before_h2 = log->commit_count;
  mb_host_window_set_visible(3, 1);
  pump_gtk(100);
  CHECK(log->commit_count > commits_before_h2);
  if (log->commit_count > commits_before_h2) {
    CHECK(log->commits[log->commit_count - 1].kb_mode == 0);
  }
  mb_linux_test_bind_window_slot(3, NULL);
  gtk_window_destroy(GTK_WINDOW(hud));
  pump_gtk(40);

  mb_linux_test_bind_window_slot(1, NULL);
  mb_linux_test_bind_window_slot(0, NULL);
  gtk_window_destroy(GTK_WINDOW(pop));
  gtk_window_destroy(GTK_WINDOW(main_win));
  pump_gtk(50);
}

// ---- Scenario 2: zwlr_layer_shell_v1 v3 degrades keyboard_interactivity to EXCLUSIVE (1) ----
static void scenario_v3_kb_fallback(SharedLog *log) {
  CHECK(gtk_init_check());
  if (!gdk_display_get_default()) return;
  GtkWidget *pop = gtk_window_new();
  gtk_window_set_decorated(GTK_WINDOW(pop), FALSE);
  mb_linux_test_bind_window_slot(1, pop);
  mb_host_window_set_frame(1, 50.0, 70.0, 240.0, 300.0);
  mb_host_window_set_visible(1, 1);
  pump_gtk(100);
  CHECK(log->layer_shell_bound_ver == 3);
  CHECK(log->layer_surfaces_created == 1);
  CHECK(log->commit_count >= 1);
  if (log->commit_count >= 1) {
    RecordedCommit c = log->commits[0];
    CHECK(c.m_top == 70 && c.m_left == 50);
    CHECK(c.width == 240 && c.height == 300);
    CHECK(c.kb_mode == 1);  // EXCLUSIVE (v3 does not support ON_DEMAND=2)
  }
  mb_linux_test_bind_window_slot(1, NULL);
  gtk_window_destroy(GTK_WINDOW(pop));
  pump_gtk(50);
}

// ---- Scenario 3: Compositor without zwlr_layer_shell_v1 (GNOME Mutter fallback) ----
static void scenario_no_layer_shell_fallback(SharedLog *log) {
  CHECK(gtk_init_check());
  if (!gdk_display_get_default()) return;
  GtkWidget *pop = gtk_window_new();
  gtk_window_set_decorated(GTK_WINDOW(pop), FALSE);
  mb_linux_test_bind_window_slot(1, pop);
  mb_host_window_set_frame(1, 40.0, 40.0, 260.0, 320.0);
  mb_host_window_set_visible(1, 1);
  pump_gtk(100);
  mb_host_window_set_frame(1, 850.0, 190.0, 280.0, 340.0);
  pump_gtk(60);
  mb_host_window_set_visible(1, 0);
  pump_gtk(60);
  mb_host_window_set_visible(1, 1);
  pump_gtk(80);
  CHECK(log->layer_shell_bound_ver == 0);
  CHECK(log->layer_surfaces_created == 0);
  CHECK(log->xdg_toplevels_created >= 2);  // initial map + remap as standard xdg_toplevel
  mb_linux_test_bind_window_slot(1, NULL);
  gtk_window_destroy(GTK_WINDOW(pop));
  pump_gtk(50);
}

int main(void) {
  int fail = 0;
  fail |= run_wayland_scenario("v4_full", 4, scenario_v4_full);
  fail |= run_wayland_scenario("v3_kb_fallback", 3, scenario_v3_kb_fallback);
  fail |= run_wayland_scenario("no_layer_shell_fallback", 0, scenario_no_layer_shell_fallback);
  if (fail) return 1;
  printf("linux_wayland_layer_test: ok\n");
  return 0;
}
