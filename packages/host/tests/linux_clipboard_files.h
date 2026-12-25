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

#include "linux_clip_html.h"
static int html_told;
static gunichar2 *html_got;
static gsize html_got_len;
static void html_came(gunichar2 *html, gsize len, gpointer data) {
  (void)data;
  html_got = html;
  html_got_len = len;
  html_told++;
}

// `n` bytes offered as `mime` (words beside them), read back as the host reads them: the HTML in UTF-8, NULL none.
static char *html_read_back(GdkClipboard *cb, const char *mime, const void *bytes, gsize n) {
  GBytes *b = g_bytes_new(bytes, n);
  GdkContentProvider *of[] = {gdk_content_provider_new_typed(G_TYPE_STRING, "words"), gdk_content_provider_new_for_bytes(mime, b)};
  g_bytes_unref(b);
  GdkContentProvider *all = gdk_content_provider_new_union(of, 2);
  CHECK(gdk_clipboard_set_content(cb, all));
  g_object_unref(all);
  const char *kind = clip_html_mime(gdk_clipboard_get_formats(cb));
  CHECK(kind && !strcmp(kind, mime));
  if (!kind) return NULL;
  html_told = 0;
  clip_html_ask(cb, kind, html_came, NULL);
  while (!html_told) g_main_context_iteration(NULL, TRUE);
  CHECK(html_told == 1);
  if (!html_got) return NULL;
  char *s = g_utf16_to_utf8(html_got, (glong)html_got_len, NULL, NULL, NULL);
  g_free(html_got);
  return s;
}

static void test_clipboard_html(GdkClipboard *cb) {
  const char *page = "<meta charset=\"utf-8\"><b onclick=\"x()\">caf\xC3\xA9 \xE4\xBD\xA0\xF0\x9F\x98\x80</b>\r\n";
  gsize n = strlen(page), wide = 0;
  char marked[256] = "\xEF\xBB\xBF";
  strcat(marked, page);
  char *le = g_convert(page, -1, "UTF-16LE", "UTF-8", NULL, &wide, NULL), *be = g_convert(page, -1, "UTF-16BE", "UTF-8", NULL, NULL, NULL);
  char le16[512] = "\xFF\xFE", be16[512] = "\xFE\xFF";
  memcpy(le16 + 2, le, wide), memcpy(be16 + 2, be, wide);
  struct {
    const char *mime;
    const void *bytes;
    gsize n;
    const char *want;
  } cases[] = {
      {"text/html", page, n, page},       {"text/html;charset=utf-8", page, n, page}, {"text/html", page, n + 1, page},
      {"text/html", marked, n + 3, page}, {"text/html", le16, wide + 2, page},        {"text/html", be16, wide + 2, page},
      {"text/html", "<b>\xC3", 4, NULL},  {"text/html", "", 0, NULL},
  };
  for (gsize i = 0; i < G_N_ELEMENTS(cases); i++) {
    char *got = html_read_back(cb, cases[i].mime, cases[i].bytes, cases[i].n);
    if (g_strcmp0(got, cases[i].want)) {
      fprintf(stderr, "FAIL clipboard HTML case %zu: %s\n", (size_t)i, got ? got : "(none)");
      g_failed = 1;
    }
    g_free(got);
  }
  // as much as is read, and one byte more: none
  char *big = g_malloc(CLIP_HTML_MOST + 1);
  memset(big, 'a', CLIP_HTML_MOST + 1);
  char *got = html_read_back(cb, "text/html", big, CLIP_HTML_MOST);
  CHECK(got && strlen(got) == CLIP_HTML_MOST);
  g_free(got);
  CHECK(!html_read_back(cb, "text/html", big, CLIP_HTML_MOST + 1));
  // no HTML offered
  gdk_clipboard_set_text(cb, "words");
  CHECK(!clip_html_mime(gdk_clipboard_get_formats(cb)));
  g_free(big), g_free(le), g_free(be);
}

static int test_clipboard_files(const char *sample) {
  alarm(20);
  gtk_init();
  GdkClipboard *cb = gdk_display_get_clipboard(gdk_display_get_default());
  test_clipboard_html(cb);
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
