// Included by the GTK integration test, run only on a fresh private X server.
// Exercise the same metadata worker, slot and GTK providers as the host. Substitute
// the frame wake with a queue so both completion orders can be tested without sleeps.
#include <glib/gstdio.h>
extern int64_t mb_host_clipboard_gen(void);
extern int32_t mb_host_clipboard_files_supported(void);
extern void *mb_host_clipboard_files_prepare(const char *);
static GAsyncQueue *wakes, *release_old;
static const char *delayed_path;
static void *test_prepare(const char *paths) {
  if (delayed_path && !strcmp(paths, delayed_path)) g_async_queue_pop(release_old);
  return mb_host_clipboard_files_prepare(paths);
}
static void test_wake(void) { g_async_queue_push(wakes, GINT_TO_POINTER(1)); }
#define mb_host_wake_now test_wake
#define mb_host_clipboard_files_prepare test_prepare
#include "clipboard_files.h"
#undef mb_host_clipboard_files_prepare
#undef mb_host_wake_now

static GAsyncResult *clip_result;
static void clip_ready(GObject *obj, GAsyncResult *result, gpointer data) {
  (void)obj; (void)data;
  clip_result = g_object_ref(result);
}

static void check_mime(GdkClipboard *cb, const char *mime, const char *expected) {
  GdkContentProvider *provider = gdk_clipboard_get_content(cb);
  GOutputStream *out = g_memory_output_stream_new_resizable();
  gdk_content_provider_write_mime_type_async(provider, mime, out, G_PRIORITY_DEFAULT, NULL, clip_ready, NULL);
  while (!clip_result) g_main_context_iteration(NULL, TRUE);
  CHECK(gdk_content_provider_write_mime_type_finish(provider, clip_result, NULL));
  g_clear_object(&clip_result);
  GMemoryOutputStream *bytes = G_MEMORY_OUTPUT_STREAM(out);
  CHECK(g_memory_output_stream_get_data_size(bytes) == strlen(expected) &&
        !memcmp(g_memory_output_stream_get_data(bytes), expected, strlen(expected)));
  g_object_unref(out);
}

static int test_clipboard_files(const char *sample) {
  alarm(20);
  gtk_init();
  GdkClipboard *cb = gdk_display_get_clipboard(gdk_display_get_default());
  wakes = g_async_queue_new();
  release_old = g_async_queue_new();
  char *dir = g_dir_make_tmp("clipboard-XXXXXX", NULL);
  char *first = g_build_filename(dir, "one #.mp4", NULL);
  char *second = g_build_filename(dir, "二.mov", NULL);
  char *data = NULL;
  gsize len = 0;
  if (sample && !g_file_get_contents(sample, &data, &len, NULL)) return 1;
  CHECK(g_file_set_contents(first, data ? data : "abc", data ? (gssize)len : 3, NULL));
  CHECK(g_file_set_contents(second, "def", 3, NULL));
  GString *paths = g_string_new(first);
  g_string_append_c(paths, 0);
  g_string_append(paths, second);
  CHECK(mb_host_clipboard_files_supported());
  int64_t gen = mb_host_clipboard_gen();
  CHECK(gen >= 0);
  CHECK(!file_copy_start("", 0, 0, gen));
  CHECK(!file_copy_start(paths->str, paths->len, 1, gen));
  CHECK(file_copy_start(paths->str, paths->len, 2, gen));
  gdk_clipboard_set_text(cb, "new");
  g_async_queue_pop(wakes);
  CHECK(!file_copy_take());
  CHECK(mb_host_clipboard_gen() > gen);
  gen = mb_host_clipboard_gen();
  CHECK(file_copy_start(dir, strlen(dir), 1, -1));
  g_async_queue_pop(wakes);
  CHECK(!file_copy_take() && mb_host_clipboard_gen() == gen);

  // Old ready first, but superseded before the next frame.
  CHECK(file_copy_start(second, strlen(second), 1, gen));
  g_async_queue_pop(wakes);
  CHECK(file_copy_start(first, strlen(first), 1, gen));
  g_async_queue_pop(wakes);
  CHECK(file_copy_take() == 1 && mb_host_clipboard_gen() > gen);
  gen = mb_host_clipboard_gen();
  // Old ready last, after a newer request with the same generation succeeded.
  delayed_path = second;
  CHECK(file_copy_start(second, strlen(second), 1, gen));
  CHECK(file_copy_start(paths->str, paths->len, 2, gen));
  g_async_queue_pop(wakes);
  CHECK(file_copy_take() == 1 && mb_host_clipboard_gen() > gen);
  gen = mb_host_clipboard_gen();
  g_async_queue_push(release_old, GINT_TO_POINTER(1));
  g_async_queue_pop(wakes);
  CHECK(!file_copy_take() && mb_host_clipboard_gen() == gen);

  GdkContentFormats *formats = gdk_clipboard_get_formats(cb);
#if GTK_CHECK_VERSION(4, 8, 0)
  CHECK(gdk_content_formats_contain_gtype(formats, GDK_TYPE_FILE_LIST));
#endif
  GdkContentFormats *readable = gdk_content_formats_union_deserialize_gtypes(gdk_content_formats_ref(formats));
  CHECK(gdk_content_formats_contain_gtype(readable, GDK_TYPE_FILE_LIST));
  gdk_content_formats_unref(readable);
  char *a = g_filename_to_uri(first, NULL, NULL), *b = g_filename_to_uri(second, NULL, NULL);
  char *uris = g_strdup_printf("%s\r\n%s\r\n", a, b);
  char *gnome = g_strdup_printf("copy\n%s\n%s", a, b);
  check_mime(cb, "text/uri-list", uris);
  check_mime(cb, "x-special/gnome-copied-files", gnome);
  gdk_clipboard_read_value_async(cb, GDK_TYPE_FILE_LIST, G_PRIORITY_DEFAULT, NULL, clip_ready, NULL);
  while (!clip_result) g_main_context_iteration(NULL, TRUE);
  const GValue *value = gdk_clipboard_read_value_finish(cb, clip_result, NULL);
  if (!value || !G_VALUE_HOLDS(value, GDK_TYPE_FILE_LIST)) return 1;
  GSList *files = gdk_file_list_get_files(g_value_get_boxed(value));
  if (g_slist_length(files) != 2) return 1;
  char *one = g_file_get_path(files->data), *two = g_file_get_path(files->next->data);
  CHECK(!strcmp(one, first) && !strcmp(two, second));
  if (sample) {
    char *got = NULL;
    gsize n = 0;
    CHECK(g_file_get_contents(one, &got, &n, NULL) && n == len && !memcmp(data, got, n));
    char *hash = g_compute_checksum_for_data(G_CHECKSUM_SHA256, (const guchar *)got, n);
    printf("GTK file list: %zu bytes, sha256=%s\n", n, hash);
    g_free(hash);
    g_free(got);
  }
  g_slist_free(files);
  g_clear_object(&clip_result);
  CHECK(g_remove(second) == 0);
  CHECK(file_copy_start(paths->str, paths->len, 2, -1));
  g_async_queue_pop(wakes);
  CHECK(!file_copy_take() && mb_host_clipboard_gen() == gen);
  CHECK(g_remove(first) == 0 && g_rmdir(dir) == 0);
  g_async_queue_unref(wakes);
  g_async_queue_unref(release_old);
  g_string_free(paths, TRUE);
  g_free(one); g_free(two); g_free(a); g_free(b); g_free(uris); g_free(gnome);
  g_free(first); g_free(second); g_free(dir); g_free(data);
  if (!g_failed) puts("linux clipboard files: ok");
  return g_failed;
}
