// Streams on Linux (packages/hostapi/src/stream.pion, @ui's Stream): JPEG frames decoded by gdk-pixbuf on a thread of a small
// pool, a stream's one after another in the order they came; H.264 by GStreamer (linux_gst.h: where it is, with a
// decoder of H.264, h264_here is true), a live pipeline of the stream's own from its config (appsrc ! decodebin, the
// system's best decoder, VA-API's where it has one, else gst-libav's, which takes a live stream on slice threads,
// holding no frame back; its frames as the decoder made them, NV12 or I420: GS_YUV_CAPS). Each frame decoded is kept
// as it came until the app shows it ("f TS W H", then mb_host_stream_show) or a later one; one that does not decode,
// or that its decoder passed over, is let go ("d TS"); the decoder failing says "b" and starts anew from the next key
// frame. The one shown becomes the stream's texture in the GL context before the frame that showed it is drawn: a
// JPEG's pixels as the renderer first draws it (mb_stream_tex), an H.264 frame's planes as the frame is presented
// (mb_streams_upload: drawn into it by linux_render.c's mb_yuv_draw, its colours the GPU's, as Apple's, Android's and
// Windows' hosts have theirs). Each event asks for a frame (mb_app_wake). As Windows' win_stream.cpp has its JPEG.
#include <epoxy/gl.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <glib.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "linux.h"
#include "stream_pace.h"

#define vlog(...) (fprintf(stdout, __VA_ARGS__), fputc('\n', stdout), fflush(stdout))
#include "linux_gst.h"

typedef struct {
  double ts;
  int w, h;
  uint8_t *px;  // a JPEG's: RGBA, w × h (opaque)
  mb_yuv yuv;   // an H.264 frame's: its planes as decoded
} Frame;

#define MAX_DECODER_FAIL_STREAK 3

// A stream's H.264 decoder (its config's: started anew with each, and lazily on the next key frame after failure):
// its pipeline, its source, its bus; the config's caps (avcC as codec_data, an access unit a buffer); whether it
// waits for a key frame; each frame's time in it a count (`next`, ms), and those fed it not out of it yet, oldest
// first, by it (under lock)
typedef struct {
  void *pipe, *src, *bus;
  char *caps;
  int need_key;
  int decoded_since_start;
  int fail_streak;
  int config_bad;
  int config_rejected;
  guint64 next;
  GQueue fed;
} Decoder;

typedef struct {
  guint64 n;
  double ts;
  double arrived_ms;
} Fed;

typedef struct {
  Frame *frame;
  double arrived_ms;
  double base_ms;
  uint8_t immediate;
} PacedFrame;

typedef struct {
  int id, closed, busy, broken_pending;
  Decoder *dec;
  // (under lock) what it says, oldest first; frames decoded, not shown yet; JPEGs waiting, their stamps
  GQueue events, decoded, jobs;
  // (under lock) adaptive jitter buffer for H.264 frames (stream_pace.h), ticked by linux_app.c's GdkFrameClock
  mb_pace_t pace;
  GQueue paced;
  int pace_drawn;
  double pace_idle_since_ms; // mb_pace_idle_done's
  // (the main thread's) the one shown: its pixels until they are its texture, then its texture
  Frame *shown;
  GLuint tex;
  int tex_w, tex_h;
} Stream;

typedef struct {
  double ts;
  GBytes *data;
} Job;

static GPtrArray *streams;  // by id (ids are not reused; 0 is none)
static GMutex lock;
static GThreadPool *pool;

static Stream *stream_of(int id) {
  return streams && id > 0 && (guint)id < streams->len ? g_ptr_array_index(streams, id) : NULL;
}

static void frame_free(Frame *f) {
  if (!f) return;
  g_free(f->px);
  g_free(f->yuv.data);
  g_free(f);
}

static void paced_frame_free(PacedFrame *pf) {
  if (!pf) return;
  frame_free(pf->frame);
  g_free(pf);
}

static double linux_now_ms(void) {
  return (double)g_get_monotonic_time() / 1000.0;
}

// (under lock) an event for the app: its frame asked for
static void say_locked(Stream *s, char *e) {
  if (s->closed) {
    g_free(e);
    return;
  }
  if (e && e[0] == 'b' && e[1] == '\0') {
    if (s->broken_pending) {
      g_free(e);
      return;
    }
    s->broken_pending = 1;
  }
  g_queue_push_tail(&s->events, e);
}

static char *stamp(double ts) {
  return ts == floor(ts) && fabs(ts) < 1e15 ? g_strdup_printf("%lld", (long long)ts) : g_strdup_printf("%.17g", ts);
}

static void say_dropped(Stream *s, double ts) {
  char *t = stamp(ts);
  g_mutex_lock(&lock);
  say_locked(s, g_strdup_printf("d %s", t));
  g_mutex_unlock(&lock);
  g_free(t);
  mb_app_wake();
}

// A JPEG's pixels as RGBA: NULL when it does not decode.
static uint8_t *decode_jpeg(GBytes *data, int *w, int *h) {
  GdkPixbufLoader *l = gdk_pixbuf_loader_new_with_type("jpeg", NULL);
  if (!l) return NULL;
  gsize n = 0;
  const guchar *d = g_bytes_get_data(data, &n);
  int ok = gdk_pixbuf_loader_write(l, d, n, NULL);
  ok = gdk_pixbuf_loader_close(l, NULL) && ok;
  GdkPixbuf *pb = ok ? gdk_pixbuf_loader_get_pixbuf(l) : NULL;
  uint8_t *out = NULL;
  if (pb) {
    int pw = gdk_pixbuf_get_width(pb), ph = gdk_pixbuf_get_height(pb), stride = gdk_pixbuf_get_rowstride(pb);
    int ch = gdk_pixbuf_get_n_channels(pb);
    const guchar *src = gdk_pixbuf_read_pixels(pb);
    if (pw > 0 && ph > 0 && (ch == 3 || ch == 4)) {
      out = g_malloc((size_t)pw * ph * 4);
      for (int y = 0; y < ph; y++) {
        const guchar *r = src + (size_t)y * stride;
        uint8_t *o = out + (size_t)y * pw * 4;
        for (int x = 0; x < pw; x++, r += ch, o += 4) o[0] = r[0], o[1] = r[1], o[2] = r[2], o[3] = 255;
      }
      *w = pw;
      *h = ph;
    }
  }
  g_object_unref(l);
  return out;
}

// A stream's JPEGs decoded one after another, until none waits (a thread of the pool).
static void work(gpointer data, gpointer user) {
  (void)user;
  Stream *s = data;
  for (;;) {
    g_mutex_lock(&lock);
    Job *j = s->closed ? NULL : g_queue_pop_head(&s->jobs);
    if (!j) {
      s->busy = 0;
      g_mutex_unlock(&lock);
      break;
    }
    g_mutex_unlock(&lock);
    int w = 0, h = 0;
    uint8_t *px = decode_jpeg(j->data, &w, &h);
    char *t = stamp(j->ts);
    g_mutex_lock(&lock);
    if (px && !s->closed) {
      Frame *f = g_new0(Frame, 1);
      f->ts = j->ts, f->w = w, f->h = h, f->px = px;
      g_queue_push_tail(&s->decoded, f);
      say_locked(s, g_strdup_printf("f %s %d %d", t, w, h));
      px = NULL;
    } else {
      say_locked(s, g_strdup_printf("d %s", t));
    }
    g_mutex_unlock(&lock);
    g_free(px);
    g_free(t);
    g_bytes_unref(j->data);
    g_free(j);
    mb_app_wake();
  }
}

int32_t mb_host_stream_open(void) {
  if (!streams) {
    streams = g_ptr_array_new();
    g_ptr_array_add(streams, NULL);  // 0 is none
    pool = g_thread_pool_new(work, NULL, 2, FALSE, NULL);
  }
  Stream *s = g_new0(Stream, 1);
  s->id = (int)streams->len;
  g_queue_init(&s->events);
  g_queue_init(&s->decoded);
  g_queue_init(&s->jobs);
  g_queue_init(&s->paced);
  mb_pace_init(&s->pace);
  g_ptr_array_add(streams, s);
  return s->id;
}

// ---- H.264 / H.265 (GStreamer's) ----

// whether GStreamer is here with a decoder of H.264 / H.265 (0 not looked for, 1 here, -1 not)
static int h264_state;
static int h265_state;

static int pipeline_elements_here(void) {
  static const char *const req[] = {"appsrc", "decodebin", "videoconvert", "appsink"};
  for (size_t i = 0; i < sizeof(req) / sizeof(req[0]); i++) {
    void *f = gs.gst_element_factory_find(req[i]);
    if (!f) {
      vlog("streams: GStreamer is missing required element \"%s\"", req[i]);
      return 0;
    }
    gs.gst_object_unref(f);
  }
  return 1;
}

static int codec_decodes(const char *mime, int *state, const char *missing_msg) {
  if (*state) return *state > 0;
  *state = -1;
  if (!gs_here() || !pipeline_elements_here()) return 0;
  GList *all = gs.gst_element_factory_list_get_elements(GFACTORY_DECODER | GFACTORY_VIDEO, GRANK_MARGINAL);
  void *caps = gs.gst_caps_from_string(mime);
  GList *ok = caps ? gs.gst_element_factory_list_filter(all, caps, GPAD_SINK, FALSE) : NULL;
  if (ok) *state = 1;
  else vlog("%s", missing_msg);
  gs.gst_plugin_feature_list_free(ok);
  gs.gst_plugin_feature_list_free(all);
  if (caps) gs.gst_mini_object_unref(caps);
  return *state > 0;
}

static int h264_decodes(void) {
  return codec_decodes("video/x-h264", &h264_state,
                       "streams: GStreamer has no decoder of H.264 (gst-libav's, VA-API's): JPEG only");
}

static int h265_decodes(void) {
  const char *env = getenv("INVAR_H265");
  if (env && strcmp(env, "0") == 0) return 0;
  return codec_decodes("video/x-h265", &h265_state,
                       "streams: GStreamer has no decoder of H.265 (gst-libav's, VA-API's)");
}

// (under lock) the frames fed it up to `n` (all: -1) let go, said as one "d" of the last one's time
static void fed_let_go(Stream *s, guint64 n) {
  Fed *last = NULL, *f;
  while ((f = g_queue_peek_head(&s->dec->fed)) && f->n <= n) {
    g_free(last);
    last = g_queue_pop_head(&s->dec->fed);
  }
  if (last) {
    char *t = stamp(last->ts);
    say_locked(s, g_strdup_printf("d %s", t));
    g_free(t);
    g_free(last);
  }
}

// (under lock) emit one due paced frame into s->decoded with client wait_us
static void pace_emit_locked(Stream *s, PacedFrame *pf, double now) {
  Frame *fr = pf->frame;
  uint32_t wait_us = mb_pace_wait_us(pf->arrived_ms, now);
  g_queue_push_tail(&s->decoded, fr);
  char *t = stamp(fr->ts);
  say_locked(s, wait_us > 0 ? g_strdup_printf("f %s %d %d %u", t, fr->w, fr->h, wait_us)
                            : g_strdup_printf("f %s %d %d", t, fr->w, fr->h));
  g_free(t);
  s->pace_drawn = 1;
  g_free(pf);
}

// (under lock) trim excess due paced frames via four-state catch-up and report wait_us
static int pace_trim_locked(Stream *s, double now, int draws) {
  int due = 0;
  for (GList *l = s->paced.head; l; l = l->next) {
    PacedFrame *pf = l->data;
    if (!mb_pace_is_due(&s->pace, pf->frame->ts, pf->base_ms, pf->immediate, now)) break;
    due++;
  }
  if (due <= 0) {
    mb_pace_trim(&s->pace, 0, draws, 0.0, now, NULL);
    return 0;
  }
  PacedFrame *head = g_queue_peek_head(&s->paced);
  int drop = mb_pace_trim(&s->pace, due, draws, head->arrived_ms, now, NULL);
  int dropped = 0;
  while (drop > 0 && !g_queue_is_empty(&s->paced)) {
    PacedFrame *old = g_queue_pop_head(&s->paced);
    uint32_t wait_us = mb_pace_wait_us(old->arrived_ms, now);
    char *t = stamp(old->frame->ts);
    say_locked(s, wait_us > 0 ? g_strdup_printf("d %s %u", t, wait_us) : g_strdup_printf("d %s", t));
    g_free(t);
    paced_frame_free(old);
    drop--;
    dropped = 1;
  }
  return dropped;
}

// (under lock) clear paced queue
static void pace_clear_locked(Stream *s) {
  g_queue_clear_full(&s->paced, (GDestroyNotify)paced_frame_free);
  s->pace_drawn = 0;
  s->pace_idle_since_ms = 0.0;
  mb_pace_reset(&s->pace);
}

// Called from linux_app.c's GTK GdkFrameClock on_tick (hardware VSync, main thread).
// Sets *wake_out = 1 if any stream emitted or dropped a frame; returns 1 while any stream needs further VSync ticks.
int mb_linux_stream_tick(int *wake_out) {
  int wake = 0;
  int keep = 0;
  double now = linux_now_ms();
  g_mutex_lock(&lock);
  if (streams) {
    for (guint i = 1; i < streams->len; i++) {
      Stream *s = g_ptr_array_index(streams, i);
      if (!s || s->closed) continue;
      if (g_queue_is_empty(&s->paced) && !s->pace_drawn && s->pace_idle_since_ms <= 0.0) continue;
      s->pace_drawn = 0;
      if (pace_trim_locked(s, now, 1)) wake = 1;
      int drew = 0;
      PacedFrame *head = g_queue_peek_head(&s->paced);
      if (head && mb_pace_is_due(&s->pace, head->frame->ts, head->base_ms, head->immediate, now)) {
        g_queue_pop_head(&s->paced);
        pace_emit_locked(s, head, now);
        drew = 1;
        wake = 1;
      }
      if (drew || !g_queue_is_empty(&s->paced)) {
        s->pace_idle_since_ms = 0.0;
        keep = 1;
      } else if (!mb_pace_idle_done(&s->pace_idle_since_ms, now)) {
        keep = 1;
      }
    }
  }
  g_mutex_unlock(&lock);
  if (wake_out) *wake_out = wake;
  return keep;
}

// a frame decoded (a streaming thread's): paced by stream_pace.h, those fed before it and not out passed over
static int on_decoded(void *sink, gpointer data) {
  Stream *s = data;
  void *sample = NULL;
  g_signal_emit_by_name(sink, "pull-sample", &sample);
  if (!sample) return 0;
  GstBufferHead *b = gs.gst_sample_get_buffer(sample);
  mb_yuv yuv;
  int got = gs_sample_yuv(sample, &yuv);
  guint64 n = b && b->pts != GCLOCK_NONE ? b->pts / 1000000 : 0;
  gs.gst_mini_object_unref(sample);
  int wake = 0;
  g_mutex_lock(&lock);
  Fed *f = NULL;
  if (s->dec && !s->closed) {
    if (n > 0) fed_let_go(s, n - 1);
    f = g_queue_peek_head(&s->dec->fed);
    if (f && f->n == n) g_queue_pop_head(&s->dec->fed);
    else f = NULL;
  }
  if (f && got) {
    if (s->dec) {
      s->dec->decoded_since_start = 1;
      s->dec->fail_streak = 0;
      s->dec->config_bad = 0;
    }
    double now = linux_now_ms();
    double arrived = f->arrived_ms > 0.0 ? f->arrived_ms : now;
    s->pace_idle_since_ms = 0.0;
    mb_pace_arrival_t obs = mb_pace_observe(&s->pace, f->ts, arrived);
    while (g_queue_get_length(&s->paced) >= MB_PACE_QUEUE_CAP) {
      PacedFrame *old = g_queue_pop_head(&s->paced);
      uint32_t wait_us = mb_pace_wait_us(old->arrived_ms, now);
      char *t = stamp(old->frame->ts);
      say_locked(s, wait_us > 0 ? g_strdup_printf("d %s %u", t, wait_us) : g_strdup_printf("d %s", t));
      g_free(t);
      paced_frame_free(old);
      wake = 1;
    }
    int was_empty = g_queue_is_empty(&s->paced);
    Frame *fr = g_new0(Frame, 1);
    fr->ts = f->ts, fr->w = yuv.w, fr->h = yuv.h, fr->yuv = yuv;
    PacedFrame *pf = g_new0(PacedFrame, 1);
    pf->frame = fr;
    pf->arrived_ms = obs.arrived_ms;
    pf->base_ms = obs.base_ms;
    pf->immediate = obs.immediate;
    g_queue_push_tail(&s->paced, pf);
    if (pace_trim_locked(s, now, 0)) wake = 1;
    PacedFrame *head = g_queue_peek_head(&s->paced);
    if (was_empty && !s->pace_drawn && head &&
        mb_pace_is_due(&s->pace, head->frame->ts, head->base_ms, head->immediate, now)) {
      g_queue_pop_head(&s->paced);
      pace_emit_locked(s, head, now);
      wake = 1;
    }
    if (!g_queue_is_empty(&s->paced) || s->pace_drawn) wake = 1;
    got = 0;
  } else if (f) {
    char *t = stamp(f->ts);
    say_locked(s, g_strdup_printf("d %s", t));
    g_free(t);
    wake = 1;
  }
  g_mutex_unlock(&lock);
  g_free(f);
  if (got) g_free(yuv.data);
  if (wake) mb_app_wake();
  return 0;
}

static void decoder_start(Stream *s);

// the decoder let go of (its streams stopped: none of its callbacks after), the frames in it said let go
static void decoder_stop(Stream *s) {
  Decoder *d = s->dec;
  d->need_key = 1;
  if (!d->pipe) return;
  g_signal_handlers_disconnect_matched(d->bus, G_SIGNAL_MATCH_DATA, 0, 0, NULL, NULL, GINT_TO_POINTER(s->id));
  gs.gst_bus_remove_signal_watch(d->bus);
  gs.gst_object_unref(d->bus);
  gs.gst_element_set_state(d->pipe, GSTATE_NULL);
  gs.gst_object_unref(d->src);
  gs.gst_object_unref(d->pipe);
  d->pipe = d->src = d->bus = NULL;
  g_mutex_lock(&lock);
  fed_let_go(s, (guint64)-1);
  pace_clear_locked(s);
  g_mutex_unlock(&lock);
  mb_app_wake();
}

// it failed (its bus's word, on the main thread): stop the broken pipeline and ask for a key frame
// (up to MAX_DECODER_FAIL_STREAK consecutive failures without a decoded frame). Recreated lazily on
// the next key frame or fresh config rather than eagerly here, preventing an unbounded error loop.
static void on_decoder_error(void *bus, void *msg, gpointer data) {
  (void)bus;
  Stream *s = stream_of(GPOINTER_TO_INT(data));
  if (!s || !s->dec || !s->dec->pipe || s->closed) return;
  GError *e = NULL;
  char *dbg = NULL;
  gs.gst_message_parse_error(msg, &e, &dbg);
  vlog("stream %d: its decoder failed: %s", s->id, e ? e->message : "?");
  g_clear_error(&e);
  g_free(dbg);
  decoder_stop(s);
  int emit_broken = 0;
  int tripped = 0;
  g_mutex_lock(&lock);
  s->dec->fail_streak = s->dec->decoded_since_start ? 0 : s->dec->fail_streak + 1;
  s->dec->decoded_since_start = 0;
  if (s->dec->fail_streak >= MAX_DECODER_FAIL_STREAK) {
    if (!s->dec->config_bad) tripped = 1;
    s->dec->config_bad = 1;
  } else {
    say_locked(s, g_strdup("b"));
    emit_broken = 1;
  }
  g_mutex_unlock(&lock);
  if (tripped) vlog("stream %d: pausing video decoder after repeated failures until config changes", s->id);
  if (emit_broken) mb_app_wake();
}

static void decoder_start(Stream *s) {
  Decoder *d = s->dec;
  d->need_key = 1;
  if (!d->caps || d->config_bad || d->config_rejected) return;
  GError *e = NULL;
  void *pipe = gs.gst_parse_launch(
      "appsrc name=in is-live=true format=time ! decodebin ! videoconvert ! " GS_YUV_CAPS " ! "
      "appsink name=out sync=false emit-signals=true",
      &e);
  void *src = pipe ? gs.gst_bin_get_by_name(pipe, "in") : NULL, *sink = pipe ? gs.gst_bin_get_by_name(pipe, "out") : NULL;
  void *caps = gs.gst_caps_from_string(d->caps);
  if (e || !src || !sink || !caps) {
    vlog("stream %d: no decoder (%s)", s->id, e ? e->message : "its config's caps");
    g_clear_error(&e);
    if (src) gs.gst_object_unref(src);
    if (sink) gs.gst_object_unref(sink);
    if (pipe) gs.gst_object_unref(pipe);
    if (caps) gs.gst_mini_object_unref(caps);
    int tripped = 0;
    g_mutex_lock(&lock);
    d->fail_streak++;
    if (d->fail_streak >= MAX_DECODER_FAIL_STREAK) {
      if (!d->config_bad) tripped = 1;
      d->config_bad = 1;
    }
    g_mutex_unlock(&lock);
    if (tripped) vlog("stream %d: pausing video decoder after repeated failures until config changes", s->id);
    return;
  }
  g_clear_error(&e);
  g_object_set(src, "caps", caps, NULL);
  gs.gst_mini_object_unref(caps);
  g_signal_connect(sink, "new-sample", G_CALLBACK(on_decoded), s);
  gs.gst_object_unref(sink);
  g_mutex_lock(&lock);
  d->decoded_since_start = 0;
  g_mutex_unlock(&lock);
  d->pipe = pipe, d->src = src;
  d->bus = gs.gst_element_get_bus(pipe);
  gs.gst_bus_add_signal_watch(d->bus);
  g_signal_connect(d->bus, "message::error", G_CALLBACK(on_decoder_error), GINT_TO_POINTER(s->id));
  gs.gst_element_set_state(pipe, GSTATE_PLAYING);
}

static void stream_reject_config(int32_t id) {
  Stream *s = stream_of(id);
  if (!s || s->closed || !s->dec) return;
  decoder_stop(s);
  g_mutex_lock(&lock);
  s->dec->config_rejected = 1;
  s->dec->decoded_since_start = 0;
  g_mutex_unlock(&lock);
}

// Validate an ISO/IEC 14496-15 HEVCDecoderConfigurationRecord (hvcC): header, lengthSizeMinusOne,
// reserved bit (bit 6 == 0; array_completeness bit 7 may be 0 or 1, matching FFmpeg/GStreamer and
// other native hosts), NALU header/type/length bounds (each NALU at least its 2-byte header plus one
// RBSP byte, forbidden_zero_bit == 0, nuh_temporal_id_plus1 != 0 per ITU-T H.265 7.4.2.2) with no
// truncation or trailing bytes, and presence of VPS (32), SPS (33), and PPS (34).
static int hvcc_valid(const uint8_t *b, int32_t n) {
  if (!b || n < 23 || b[0] != 1) return 0;
  int length_size = (b[21] & 3) + 1;
  if (length_size == 3) return 0;
  int arrays = b[22];
  size_t at = 23, total = (size_t)n;
  int have_vps = 0, have_sps = 0, have_pps = 0;
  for (int a = 0; a < arrays; a++) {
    if (at + 3 > total) return 0;
    if ((b[at] & 0x40) != 0) return 0;
    int type = b[at] & 0x3f;
    int units = (b[at + 1] << 8) | b[at + 2];
    at += 3;
    for (int i = 0; i < units; i++) {
      if (at + 2 > total) return 0;
      size_t len = ((size_t)b[at] << 8) | b[at + 1];
      at += 2;
      if (len < 3 || at + len > total) return 0;
      if ((b[at] & 0x80) != 0) return 0;
      if ((b[at + 1] & 7) == 0) return 0;
      int nalu_type = (b[at] >> 1) & 0x3f;
      if (nalu_type != type) return 0;
      if (type == 32) have_vps = 1;
      else if (type == 33) have_sps = 1;
      else if (type == 34) have_pps = 1;
      at += len;
    }
  }
  return at == total && have_vps && have_sps && have_pps;
}

static void stream_configure_codec(int32_t id, const char *mime, const char *stream_format,
                                   moonbit_bytes_t cfg, int32_t w, int32_t h) {
  Stream *s = stream_of(id);
  if (!s || s->closed) return;
  int32_t n = cfg ? Moonbit_array_length(cfg) : 0;
  if (n <= 0 || w <= 0 || h <= 0) {
    vlog("stream %d: ignoring invalid %s config (len=%d, %dx%d)", id, mime, (int)n, (int)w, (int)h);
    stream_reject_config(id);
    return;
  }
  if (!s->dec) {
    s->dec = g_new0(Decoder, 1);
    g_queue_init(&s->dec->fed);
  }
  decoder_stop(s);
  // (its codec config as the caps' codec_data, a buffer written as hex)
  GString *c = g_string_new(NULL);
  g_string_printf(c, "%s,stream-format=%s,alignment=au,codec_data=(buffer)", mime, stream_format);
  for (int32_t i = 0; i < n; i++) g_string_append_printf(c, "%02x", cfg[i]);
  g_string_append_printf(c, ",width=%d,height=%d", w, h);
  char *next_caps = g_string_free(c, FALSE);
  int changed = !s->dec->caps || strcmp(s->dec->caps, next_caps) != 0;
  g_free(s->dec->caps);
  s->dec->caps = next_caps;
  // Only reset the consecutive-failure breaker when the config actually changes; senders such as
  // X11/Android resend an identical config on every keyframe request, which must not bypass the cap.
  g_mutex_lock(&lock);
  s->dec->config_rejected = 0;
  s->dec->decoded_since_start = 0;
  if (changed) {
    s->dec->fail_streak = 0;
    s->dec->config_bad = 0;
  }
  int bad = s->dec->config_bad;
  g_mutex_unlock(&lock);
  if (!bad) decoder_start(s);
}

void mb_host_stream_h264(int32_t id, moonbit_bytes_t avcc, int32_t w, int32_t h) {
  if (!h264_decodes()) {
    stream_reject_config(id);
    return;
  }
  stream_configure_codec(id, "video/x-h264", "avc", avcc, w, h);
}

void mb_host_stream_frame(int32_t id, moonbit_bytes_t data, int32_t key, double ts) {
  Stream *s = stream_of(id);
  if (!s || s->closed) return;
  Decoder *d = s->dec;
  if (!d || (d->need_key && !key)) {
    say_dropped(s, ts);
    return;
  }
  if (!d->pipe) {
    if (!key || !d->caps || d->config_bad || d->config_rejected) {
      say_dropped(s, ts);
      return;
    }
    decoder_start(s);
    if (!d->pipe) {
      say_dropped(s, ts);
      return;
    }
  }
  d->need_key = 0;
  GstBufferHead *b = gs.gst_buffer_new_memdup(data, (gsize)Moonbit_array_length(data));
  b->pts = ++d->next * 1000000;
  Fed *f = g_new(Fed, 1);
  f->n = d->next, f->ts = ts, f->arrived_ms = linux_now_ms();
  g_mutex_lock(&lock);
  g_queue_push_tail(&d->fed, f);
  g_mutex_unlock(&lock);
  int flow = 0;
  g_signal_emit_by_name(d->src, "push-buffer", b, &flow);
  gs.gst_mini_object_unref(b);
}

void mb_host_stream_jpeg(int32_t id, moonbit_bytes_t data, double ts) {
  Stream *s = stream_of(id);
  if (!s) return;
  Job *j = g_new(Job, 1);
  j->ts = ts;
  j->data = g_bytes_new(data, (gsize)Moonbit_array_length(data));
  g_mutex_lock(&lock);
  // (closed: nothing more of it decoded, its bytes let go of)
  if (s->closed) {
    g_mutex_unlock(&lock);
    g_bytes_unref(j->data);
    g_free(j);
    return;
  }
  g_queue_push_tail(&s->jobs, j);
  int start = !s->busy && !s->closed;
  if (start) s->busy = 1;
  g_mutex_unlock(&lock);
  if (start) g_thread_pool_push(pool, s, NULL);
}

moonbit_string_t mb_host_stream_next(int32_t id) {
  Stream *s = stream_of(id);
  char *e = NULL;
  if (s) {
    g_mutex_lock(&lock);
    e = g_queue_pop_head(&s->events);
    if (e && e[0] == 'b' && e[1] == '\0') s->broken_pending = 0;
    g_mutex_unlock(&lock);
  }
  int n = e ? (int)strlen(e) : 0;
  moonbit_string_t out = moonbit_make_string_raw(n);
  for (int i = 0; i < n; i++) out[i] = (uint16_t)(unsigned char)e[i];
  g_free(e);
  return out;
}

void mb_host_stream_show(int32_t id, double ts) {
  Stream *s = stream_of(id);
  if (!s) return;
  Frame *shown = NULL;
  g_mutex_lock(&lock);
  for (GList *l = s->decoded.head; l; l = l->next)
    if (((Frame *)l->data)->ts == ts) shown = l->data;
  if (shown) {
    // it, and those decoded before it passed over
    GList *l = s->decoded.head;
    while (l) {
      GList *next = l->next;
      Frame *f = l->data;
      if (f->ts <= ts) {
        g_queue_delete_link(&s->decoded, l);
        if (f != shown) frame_free(f);
      }
      l = next;
    }
  }
  g_mutex_unlock(&lock);
  if (!shown) return;
  frame_free(s->shown);
  s->shown = shown;
}

void mb_host_stream_close(int32_t id) {
  Stream *s = stream_of(id);
  if (!s) return;
  g_mutex_lock(&lock);
  s->closed = 1;
  s->broken_pending = 0;
  pace_clear_locked(s);
  g_queue_clear_full(&s->events, g_free);
  g_queue_clear_full(&s->decoded, (GDestroyNotify)frame_free);
  Job *j;
  while ((j = g_queue_pop_head(&s->jobs))) g_bytes_unref(j->data), g_free(j);
  g_mutex_unlock(&lock);
  frame_free(s->shown);
  s->shown = NULL;
  if (s->dec) {
    decoder_stop(s);
    g_mutex_lock(&lock);
    g_queue_clear_full(&s->dec->fed, g_free);
    g_mutex_unlock(&lock);
    g_free(s->dec->caps);
    g_clear_pointer(&s->dec, g_free);
  }
  // (its texture let go as the next frame begins, in the GL context, and the stream itself once no JPEG of it is being
  // decoded (its pool thread holds it till then): mb_streams_upload. Its decoder's callbacks ended with its pipeline,
  // decoder_stop; whatever looks it up by its id after finds none, stream_of)
}

int32_t mb_host_h264_here(void) { return h264_decodes(); }

// (its H.264 decoded here, nothing for the framework to drive: @hostapi.stream_feeds)
int32_t mb_host_stream_feeds(void) { return 0; }
void mb_host_stream_codec(int32_t id, moonbit_string_t cmd, moonbit_bytes_t data) { (void)id, (void)cmd, (void)data; }

// The texture a stream's instances are drawn with (the GL context current): the frame shown last, a JPEG's made its
// texture here the first time it is drawn (an H.264 frame's already, mb_streams_upload); 0 before one is shown.
unsigned mb_stream_tex(int id) {
  Stream *s = stream_of(id);
  if (!s) return 0;
  if (s->shown && s->shown->px) {
    Frame *f = s->shown;
    // (on the images' unit, which the renderer binds this texture to next: the atlases' stay bound on theirs)
    glActiveTexture(GL_TEXTURE1);
    if (!s->tex) {
      glGenTextures(1, &s->tex);
      glBindTexture(GL_TEXTURE_2D, s->tex);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    } else {
      glBindTexture(GL_TEXTURE_2D, s->tex);
    }
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    if (f->w == s->tex_w && f->h == s->tex_h) {
      glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, f->w, f->h, GL_RGBA, GL_UNSIGNED_BYTE, f->px);
    } else {
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, f->w, f->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, f->px);
      s->tex_w = f->w, s->tex_h = f->h;
    }
    // (its pixels are the texture's now; the frame kept for its size, to be made again in a new context)
    g_free(f->px);
    f->px = NULL;
  }
  return s->tex;
}

// As a frame begins and as it is presented (the GL context current): the textures of the streams closed since let go,
// and an H.264 frame shown since drawn into its stream's (its planes let go then: the frame kept for its size).
void mb_streams_upload(void) {
  for (guint i = 1; streams && i < streams->len; i++) {
    Stream *s = g_ptr_array_index(streams, i);
    if (!s) continue;
    if (s->closed) {
      if (s->tex) glDeleteTextures(1, &s->tex);
      s->tex = 0;
      g_mutex_lock(&lock);
      int busy = s->busy;
      g_mutex_unlock(&lock);
      // (its pool thread done with it: let go of, its id kept from another, stream_of none)
      if (!busy) {
        g_queue_clear_full(&s->events, g_free);
        g_queue_clear_full(&s->decoded, (GDestroyNotify)frame_free);
        g_ptr_array_index(streams, i) = NULL;
        g_free(s);
      }
      continue;
    }
    if (!s->closed && s->shown && s->shown->yuv.data) {
      mb_yuv_draw(&s->shown->yuv, &s->tex, &s->tex_w, &s->tex_h);
      g_clear_pointer(&s->shown->yuv.data, g_free);
    }
  }
}

// A new context: the old one's textures gone with it (a stream's picture comes again with its next frame shown).
void mb_streams_lost(void) {
  for (guint i = 1; streams && i < streams->len; i++) {
    Stream *s = g_ptr_array_index(streams, i);
    if (!s) continue;
    s->tex = 0;
    s->tex_w = s->tex_h = 0;
  }
}

int32_t mb_host_stream_audio_here(void) { return 0; }
void mb_host_stream_audio(int32_t id, moonbit_bytes_t data) { (void)id; (void)data; }
// (no system video layer here: a stream drawn by the app, @hostapi.stream_layers)
int32_t mb_host_stream_layers(void) { return 0; }
// (nor a pointer on one: the app draws its own, @hostapi.stream_pointer)
void mb_host_stream_pointer(int32_t id, moonbit_bytes_t png, double w, double h, double hx, double hy) {
  (void)id; (void)png; (void)w; (void)h; (void)hx; (void)hy;
}
void mb_host_stream_pointer_at(int32_t id, double x, double y, int32_t shown) { (void)id; (void)x; (void)y; (void)shown; }
// (no CVPixelBuffer here: a dmabuf's picture gets a function of its own beside this one, @hostapi.stream_pixels)
int64_t mb_host_stream_pixels(int32_t id, int64_t px, double ts, int32_t turn, int32_t mirrored, double at) {
  (void)id; (void)px; (void)ts; (void)turn; (void)mirrored; (void)at;
  return 0;
}
// (no engine routes a stream's frames past the app here: @hostapi.stream_direct)
void mb_host_stream_direct(int32_t id, double route, double after, int32_t what) { (void)id; (void)route; (void)after; (void)what; }

// H.265 / HEVC via GStreamer (when a video/x-h265 decoder is available and INVAR_H265 != "0").
int32_t mb_host_h265_here(void) { return h265_decodes(); }
void mb_host_stream_hevc(int32_t id, moonbit_bytes_t hvcc, int32_t w, int32_t h) {
  if (!h265_decodes()) {
    stream_reject_config(id);
    return;
  }
  int32_t n = hvcc ? Moonbit_array_length(hvcc) : 0;
  if (!hvcc_valid(hvcc, n) || w <= 0 || h <= 0) {
    vlog("stream %d: ignoring invalid HEVC hvcC config (len=%d, %dx%d)", id, (int)n, (int)w, (int)h);
    stream_reject_config(id);
    return;
  }
  stream_configure_codec(id, "video/x-h265", "hvc1", hvcc, w, h);
}

// Nor AV1 (Windows' decodes it: win_stream.cpp).
int32_t mb_host_av1_here(void) { return 0; }
void mb_host_stream_av1(int32_t id, moonbit_bytes_t av1c, int32_t w, int32_t h) { (void)id; (void)av1c; (void)w; (void)h; }

// A frame not to be shown, a decoder emptied, the sound's clock, reserve and volume (@hostapi.stream_frame_shown,
// stream_flush, stream_audio_played, _queued, _wanted, _volume): win_stream.cpp's alone so far. Here a frame not to be
// shown is decoded as any (below); the rest nothing, or 0.
int32_t mb_host_stream_frame_shown(int32_t id, moonbit_bytes_t data, int32_t key, double ts, int32_t show) {
  // (no frame decoded unseen here: decoded as any, and its "f" taken as "d" by @ui.Stream, which never asks it shown;
  // the references the frames after it need are there, the path the frames shown take is as before)
  (void)show;
  mb_host_stream_frame(id, data, key, ts);
  return 1;
}
void mb_host_stream_flush(int32_t id, int32_t drain) {
  Stream *s = stream_of(id);
  if (!s || s->closed || !s->dec) return;
  if (!drain) decoder_stop(s);
  g_mutex_lock(&lock);
  if (!drain) s->dec->decoded_since_start = 0;
  s->dec->fail_streak = 0;
  s->dec->config_bad = 0;
  g_mutex_unlock(&lock);
}
double mb_host_stream_audio_played(int32_t id) { (void)id; return 0; }
double mb_host_stream_audio_queued(int32_t id) { (void)id; return 0; }
double mb_host_stream_audio_wanted(int32_t id) { (void)id; return 0; }
void mb_host_stream_audio_volume(int32_t id, double v) { (void)id; (void)v; }

#include "linux_mic.h"
#include "linux_midi.h"

// Desktop Linux has no standard device-orientation tilt sensor; report Unavailable (4) cleanly.
static int32_t g_linux_tilt_state = 0;
static int32_t g_linux_tilt_seq = 0;

int32_t mb_host_tilt_start(void) {
  g_linux_tilt_state = 4; // UNAVAILABLE
  g_linux_tilt_seq += 1;
  return 0;
}

void mb_host_tilt_stop(void) {
  g_linux_tilt_state = 0; // IDLE
  g_linux_tilt_seq += 1;
}

int32_t mb_host_tilt_poll(double *out, int32_t max_len) {
  if (!out || max_len < 5) return 0;
  out[0] = (double)g_linux_tilt_state;
  out[1] = (double)g_linux_tilt_seq;
  out[2] = 0.0;
  out[3] = 0.0;
  out[4] = 0.0;
  return 5;
}
