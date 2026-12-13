// Included by linux_views.c. WebKitGTK 6 lets decide-destination return
// TRUE and supply the destination later. Keep WebKit objects on GTK's thread.
typedef struct {
  int vid, id, asked, saving, progress;
  guint timeout;
  void *download;
  const char *scheme;
  MBDownloadTarget *target;
} GtkTransfer;

typedef struct {
  int vid, id, publish, ok;
  char *save;
  MBDownloadTarget *target;
} GtkTransferWork;

static void transfer_event(View *v, int id, const char *state, int progress, const char *reason) {
  if (!v) return;
  GString *e = g_string_new(NULL);
  g_string_printf(e, "{\"download_event\":%d,\"state\":\"%s\",\"progress\":%d,\"reason\":\"%s\"}",
                  id, state, progress, reason);
  say(v, e);
}

static void transfer_work(int vid, int id, const char *save, MBDownloadTarget *target, int publish);

// Once detached, only these two callbacks own the transfer. Both run
// on GTK's main context, and the first disarms the other before release.
static void transfer_stopped(void *dl, GtkTransfer *x) {
  g_signal_handlers_disconnect_by_data(dl, x);
  if (x->timeout) g_source_remove(x->timeout);
  g_object_unref(dl);
  transfer_work(0, 0, NULL, x->target, 0);
  g_free(x);
}

static gboolean transfer_timeout(gpointer data) {
  GtkTransfer *x = data;
  x->timeout = 0;
  transfer_stopped(x->download, x);
  return G_SOURCE_REMOVE;
}

static void transfer_end(View *v, GtkTransfer *x, int publish, int cancel) {
  v->transfers = g_list_remove(v->transfers, x);
  g_signal_handlers_disconnect_by_data(x->download, x);
  if (cancel && x->target) {
    g_signal_connect(x->download, "finished", G_CALLBACK(transfer_stopped), x);
    x->timeout = g_timeout_add(3000, transfer_timeout, x);
    wk.webkit_download_cancel(x->download); // may finish synchronously
    return;
  }
  if (cancel) wk.webkit_download_cancel(x->download);
  g_object_unref(x->download);
  if (x->target) transfer_work(x->vid, x->id, NULL, x->target, publish);
  else if (!cancel && x->asked) transfer_event(v, x->id, "failed", 0, "transfer");
  g_free(x);
}

static GtkTransfer *transfer_find(View *v, int id) {
  for (GList *p = v ? v->transfers : NULL; p; p = p->next) {
    GtkTransfer *x = p->data;
    if (x->id == id) return x;
  }
  return NULL;
}

static gboolean transfer_ready(gpointer data) {
  GtkTransferWork *w = data;
  View *v = find(w->vid);
  if (!w->save) {
    transfer_event(v, w->id, w->ok ? "completed" : "failed", 0, w->publish ? "destination" : "transfer");
  } else {
    GtkTransfer *x = transfer_find(v, w->id);
    if (!x) {
      if (w->target) transfer_work(0, 0, NULL, w->target, 0);
    } else if (!w->target) {
      transfer_event(v, x->id, "failed", 0, "destination");
      transfer_end(v, x, 0, 1);
    } else {
      x->target = w->target;
      wk.webkit_download_set_destination(x->download, w->target->path);
    }
  }
  g_free(w->save);
  g_free(w);
  return G_SOURCE_REMOVE;
}

static gpointer transfer_io(gpointer data) {
  GtkTransferWork *w = data;
  if (w->save) w->target = mb_dl_prepare(w->save);
  else w->ok = mb_dl_finish(w->target, w->publish);
  if (w->vid) g_idle_add(transfer_ready, w);
  else g_free(w);
  return NULL;
}

static void transfer_work(int vid, int id, const char *save, MBDownloadTarget *target, int publish) {
  GtkTransferWork *w = g_new0(GtkTransferWork, 1);
  w->vid = vid;
  w->id = id;
  w->save = g_strdup(save);
  w->target = target;
  w->publish = publish;
  g_thread_unref(g_thread_new("download", transfer_io, w));
}

static void transfer_answer(View *v, const char *text) {
  const char *save;
  int id = mb_dl_answer(text, &save);
  GtkTransfer *x = transfer_find(v, id);
  if (!x || !x->asked) return;
  if (!save) {
    transfer_event(v, id, "cancelled", 0, "");
    transfer_end(v, x, 0, 1);
  }
  else if (!x->saving) {
    x->saving = 1;
    transfer_work(v->vid, id, save, NULL, 0);
  }
}

static gboolean transfer_ask(void *dl, const char *name, GtkTransfer *x) {
  (void)dl;
  View *v = find(x->vid);
  if (!v || x->asked) return TRUE;
  x->asked = 1;
  char clean[MB_DOWNLOAD_NAME_MAX + 1];
  mb_download_name_clean(name, clean, sizeof clean);
  GString *e = g_string_new(NULL);
  g_string_printf(e, "{\"download_ask\":%d,\"scheme\":\"%s\",\"name\":", x->id, x->scheme);
  jquote(e, clean[0] ? clean : "download");
  g_string_append_c(e, '}');
  say(v, e);
  return TRUE;
}

static void transfer_progress(void *dl, GParamSpec *spec, GtkTransfer *x) {
  (void)spec;
  int p = (int)(wk.webkit_download_get_estimated_progress(dl) * 1000);
  if (x->target && p > x->progress) {
    x->progress = p;
    transfer_event(find(x->vid), x->id, "progress", p, "");
  }
}

static void transfer_failed(void *dl, GError *error, GtkTransfer *x) {
  (void)dl, (void)error;
  View *v = find(x->vid);
  if (v) transfer_end(v, x, 0, 0); // also disconnects the following finished signal
}

static void transfer_finished(void *dl, GtkTransfer *x) {
  (void)dl;
  View *v = find(x->vid);
  if (v) transfer_end(v, x, 1, 0);
}

static int transfer_begin(View *v, void *dl, const char *url) {
  if (!v || v->kind != 5 || !v->opts.download_ask || v->transfer_seq == INT_MAX ||
      g_list_length(v->transfers) >= 16) return 0;
  const char *scheme = mb_dl_scheme(url);
  if (!scheme) return 0;
  GtkTransfer *x = g_new0(GtkTransfer, 1);
  x->vid = v->vid;
  x->id = ++v->transfer_seq;
  x->scheme = scheme;
  x->download = g_object_ref(dl);
  v->transfers = g_list_prepend(v->transfers, x);
  g_signal_connect(dl, "decide-destination", G_CALLBACK(transfer_ask), x);
  g_signal_connect(dl, "notify::estimated-progress", G_CALLBACK(transfer_progress), x);
  g_signal_connect(dl, "failed", G_CALLBACK(transfer_failed), x);
  g_signal_connect(dl, "finished", G_CALLBACK(transfer_finished), x);
  return 1;
}
