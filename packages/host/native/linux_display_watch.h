// Linux GTK4 / GIO display configuration watcher (`{"display_changed":true}` on
// hostapi::system_channel). Tracks a GListModel of monitor objects (GdkDisplay::monitors in
// production, or a GListStore of mock GObjects in unit tests), keeps strong refs + signal handler
// IDs for clean teardown even after items are removed from the model, never emits during initial
// enumeration, and coalesces same-tick multi-monitor changes onto a single idle callback.
#ifndef MB_LINUX_DISPLAY_WATCH_H
#define MB_LINUX_DISPLAY_WATCH_H

#include <gio/gio.h>
#include <glib-object.h>

typedef void (*mb_linux_display_emit_fn)(void *ctx);

typedef struct MbLinuxMonitorEntry {
  GObject *monitor;
  gulong geom_handler;
  gulong scale_handler;
} MbLinuxMonitorEntry;

typedef struct MbLinuxDisplayWatch {
  GListModel *model;
  gulong items_handler;
  GPtrArray *entries;
  guint idle_id;
  mb_linux_display_emit_fn emit;
  void *emit_ctx;
} MbLinuxDisplayWatch;

static gboolean mb_linux_display_watch_idle_cb(gpointer data) {
  MbLinuxDisplayWatch *w = (MbLinuxDisplayWatch *)data;
  w->idle_id = 0;
  if (w->emit) w->emit(w->emit_ctx);
  return G_SOURCE_REMOVE;
}

static void mb_linux_display_watch_schedule(MbLinuxDisplayWatch *w) {
  if (!w || !w->emit || w->idle_id != 0) return;
  w->idle_id = g_idle_add(mb_linux_display_watch_idle_cb, w);
}

static void mb_linux_display_watch_on_prop(GObject *obj, GParamSpec *pspec, gpointer data) {
  (void)obj;
  (void)pspec;
  mb_linux_display_watch_schedule((MbLinuxDisplayWatch *)data);
}

static void mb_linux_display_entry_free(MbLinuxMonitorEntry *e) {
  if (!e) return;
  if (e->monitor) {
    if (e->geom_handler) g_signal_handler_disconnect(e->monitor, e->geom_handler);
    if (e->scale_handler) g_signal_handler_disconnect(e->monitor, e->scale_handler);
    g_object_unref(e->monitor);
  }
  g_free(e);
}

static void mb_linux_display_watch_sync(MbLinuxDisplayWatch *w) {
  if (!w || !w->model || !w->entries) return;
  guint n = g_list_model_get_n_items(w->model);
  GPtrArray *live = g_ptr_array_new_with_free_func(g_object_unref);
  for (guint i = 0; i < n; i++) {
    gpointer item = g_list_model_get_item(w->model, i);
    if (item) g_ptr_array_add(live, item);
  }

  // Disconnect and release monitors that were removed from the model.
  for (guint i = w->entries->len; i > 0; i--) {
    MbLinuxMonitorEntry *e = (MbLinuxMonitorEntry *)g_ptr_array_index(w->entries, i - 1);
    gboolean found = FALSE;
    for (guint j = 0; j < live->len; j++) {
      if (g_ptr_array_index(live, j) == e->monitor) {
        found = TRUE;
        break;
      }
    }
    if (!found) {
      g_ptr_array_remove_index_fast(w->entries, i - 1);
      mb_linux_display_entry_free(e);
    }
  }

  // Bind monitors newly present in the model.
  for (guint j = 0; j < live->len; j++) {
    GObject *m = (GObject *)g_ptr_array_index(live, j);
    gboolean tracked = FALSE;
    for (guint i = 0; i < w->entries->len; i++) {
      MbLinuxMonitorEntry *e = (MbLinuxMonitorEntry *)g_ptr_array_index(w->entries, i);
      if (e->monitor == m) {
        tracked = TRUE;
        break;
      }
    }
    if (!tracked) {
      MbLinuxMonitorEntry *e = g_new0(MbLinuxMonitorEntry, 1);
      e->monitor = (GObject *)g_object_ref(m);
      e->geom_handler =
          g_signal_connect(e->monitor, "notify::geometry", G_CALLBACK(mb_linux_display_watch_on_prop), w);
      e->scale_handler =
          g_signal_connect(e->monitor, "notify::scale-factor", G_CALLBACK(mb_linux_display_watch_on_prop), w);
      g_ptr_array_add(w->entries, e);
    }
  }

  g_ptr_array_unref(live);
}

static void mb_linux_display_watch_on_items_changed(
    GListModel *model, guint position, guint removed, guint added, gpointer data) {
  (void)model;
  (void)position;
  (void)removed;
  (void)added;
  MbLinuxDisplayWatch *w = (MbLinuxDisplayWatch *)data;
  mb_linux_display_watch_sync(w);
  mb_linux_display_watch_schedule(w);
}

static void mb_linux_display_watch_stop(MbLinuxDisplayWatch *w) {
  if (!w) return;
  if (w->idle_id) {
    g_source_remove(w->idle_id);
    w->idle_id = 0;
  }
  if (w->model) {
    if (w->items_handler) {
      g_signal_handler_disconnect(w->model, w->items_handler);
      w->items_handler = 0;
    }
    g_object_unref(w->model);
    w->model = NULL;
  }
  if (w->entries) {
    for (guint i = 0; i < w->entries->len; i++) {
      mb_linux_display_entry_free((MbLinuxMonitorEntry *)g_ptr_array_index(w->entries, i));
    }
    g_ptr_array_free(w->entries, TRUE);
    w->entries = NULL;
  }
  w->emit = NULL;
  w->emit_ctx = NULL;
}

static void mb_linux_display_watch_start(
    MbLinuxDisplayWatch *w, GListModel *model, mb_linux_display_emit_fn emit, void *emit_ctx) {
  if (!w) return;
  mb_linux_display_watch_stop(w);
  if (!model) return;
  w->model = (GListModel *)g_object_ref(model);
  w->emit = emit;
  w->emit_ctx = emit_ctx;
  w->entries = g_ptr_array_new();
  // Initial enumeration binds existing monitors without emitting a startup display_changed event.
  mb_linux_display_watch_sync(w);
  w->items_handler =
      g_signal_connect(w->model, "items-changed", G_CALLBACK(mb_linux_display_watch_on_items_changed), w);
}

#endif
