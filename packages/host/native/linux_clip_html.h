// The clipboard's HTML read on Linux: what it is offered as, its bytes taken as they come, in the app's UTF-16.
// Included by linux_device.h; linux_clipboard_files.h (the tests') reads a real clipboard with it.
#ifndef MB_LINUX_CLIP_HTML_H
#define MB_LINUX_CLIP_HTML_H

#include <gtk/gtk.h>

#define CLIP_HTML_MOST ((gsize)32 << 20)  // hostapi clip_source_max

// The HTML the bytes say, in UTF-16: UTF-8, or UTF-16 with its mark (Firefox's); NULL where they are neither. Never
// cleaned: the app's to read. (A NUL some programs end it with is not of it.)
static gunichar2 *clip_html_of(const guint8 *b, gsize n, gsize *len) {
  const char *from = "UTF-8";
  *len = 0;
  if (n >= 2 && ((b[0] == 0xFF && b[1] == 0xFE) || (b[0] == 0xFE && b[1] == 0xFF))) {
    from = b[0] == 0xFF ? "UTF-16LE" : "UTF-16BE";
    b += 2;
    n = (n - 2) & ~(gsize)1;
    while (n >= 2 && !b[n - 1] && !b[n - 2]) n -= 2;
  } else {
    if (n >= 3 && b[0] == 0xEF && b[1] == 0xBB && b[2] == 0xBF) b += 3, n -= 3;
    while (n && !b[n - 1]) n--;
  }
  if (!n) return NULL;
  gsize bytes = 0;
  char *u = g_convert((const char *)b, (gssize)n, G_BYTE_ORDER == G_LITTLE_ENDIAN ? "UTF-16LE" : "UTF-16BE", from, NULL,
                      &bytes, NULL);
  if (u) *len = bytes / 2;
  return (gunichar2 *)u;
}

// What the clipboard's HTML is offered as, NULL with none.
static const char *clip_html_mime(GdkContentFormats *f) {
  static const char *const kinds[] = {"text/html", "text/html;charset=utf-8"};
  for (size_t i = 0; i < G_N_ELEMENTS(kinds); i++)
    if (gdk_content_formats_contain_mime_type(f, kinds[i])) return kinds[i];
  return NULL;
}

// The HTML read (its own to free) and its length; NULL with none.
typedef void (*clip_html_fn)(gunichar2 *html, gsize len, gpointer data);

// One read under way: a piece at a time, let go of past CLIP_HTML_MOST (then there is none).
typedef struct {
  clip_html_fn done;
  gpointer data;
  GByteArray *got;
} clip_html_read;

static void clip_html_end(clip_html_read *h, GInputStream *in, int whole) {
  gsize n = 0;
  gunichar2 *html = whole ? clip_html_of(h->got->data, h->got->len, &n) : NULL;
  clip_html_fn done = h->done;
  gpointer data = h->data;
  g_byte_array_unref(h->got);
  g_free(h);
  if (in) g_object_unref(in);
  done(html, n, data);
}

static void clip_html_piece(GObject *src, GAsyncResult *res, gpointer data) {
  clip_html_read *h = data;
  GInputStream *in = G_INPUT_STREAM(src);
  GBytes *b = g_input_stream_read_bytes_finish(in, res, NULL);
  gsize n = b ? g_bytes_get_size(b) : 0;
  int fits = b && h->got->len + n <= CLIP_HTML_MOST;
  if (fits && n) g_byte_array_append(h->got, g_bytes_get_data(b, NULL), (guint)n);
  if (b) g_bytes_unref(b);
  if (fits && n) g_input_stream_read_bytes_async(in, 64 * 1024, G_PRIORITY_DEFAULT, NULL, clip_html_piece, h);
  else clip_html_end(h, in, fits);
}

static void clip_html_done(GObject *src, GAsyncResult *res, gpointer data) {
  clip_html_read *h = data;
  GInputStream *in = gdk_clipboard_read_finish(GDK_CLIPBOARD(src), res, NULL, NULL);
  if (in) g_input_stream_read_bytes_async(in, 64 * 1024, G_PRIORITY_DEFAULT, NULL, clip_html_piece, h);
  else clip_html_end(h, NULL, 0);
}

static void clip_html_ask(GdkClipboard *cb, const char *mime, clip_html_fn done, gpointer data) {
  clip_html_read *h = g_new0(clip_html_read, 1);
  h->done = done;
  h->data = data;
  h->got = g_byte_array_new();
  const char *kinds[] = {mime, NULL};
  gdk_clipboard_read_async(cb, kinds, G_PRIORITY_DEFAULT, NULL, clip_html_done, h);
}

#endif
