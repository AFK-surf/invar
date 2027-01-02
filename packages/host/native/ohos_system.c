// System services of the HarmonyOS host. Only the app thread calls back into the app.
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include "linux.h"
#include "invar_env.h"
#ifdef __OHOS__
#include "ohos.h"
#include "ohos_system.h"
#include <database/pasteboard/oh_pasteboard.h>
#include <database/udmf/udmf.h>
#include <database/udmf/uds.h>
// As in ohos_image.c, avoid the raw file header's C++ declarations.
#define GLOBAL_RAW_FILE_H
typedef struct RawFileDescriptor RawFileDescriptor;
#include <multimedia/image_framework/image/image_source_native.h>
#include <multimedia/image_framework/image/image_packer_native.h>
#include <multimedia/image_framework/image/pixelmap_native.h>
#endif

static atomic_int keyboard_px, screen_reader, permissions[2];

double mb_host_ime_inset(void) {
  int px = atomic_load(&keyboard_px);
  double scale = mb_app_scale();
  return px > 0 && scale > 0 ? px / scale : 0;
}

int32_t mb_host_screen_reader_on(void) { return atomic_load(&screen_reader); }

void mb_host_set_system_bars_hidden(int32_t hidden) {
  mb_ohos_system_ask("systemBars", hidden ? "1" : "0");
}

int32_t mb_host_permission_status(int32_t kind, moonbit_string_t target) {
  (void)target;
  if (invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_DRIVE") || invar_getenv("INVAR_DRIVE_B64")) return 0;
  return kind == 0 || kind == 1 ? atomic_load(&permissions[kind]) : 0;
}

int32_t mb_host_permission_request(int32_t kind, moonbit_string_t target) {
  int status = mb_host_permission_status(kind, target);
  return status == 4 || (status == 2 && mb_ohos_system_ask("permission", kind ? "1" : "0"));
}

int32_t mb_host_permission_open_settings(int32_t kind) {
  return mb_host_permission_status(kind, NULL) == 2 && mb_ohos_system_ask("permissionSettings", kind ? "1" : "0");
}

// Two fingers, tracked by ID on the app thread. If the app declines the
// gesture its normal multi-touch path keeps both fingers. If it takes it,
// cancel the first pointer and consume the rest of this contact sequence.
typedef struct { int id; double x, y; } finger;
static struct {
  finger a, b;
  int count, claimed, active, crowded;
  double span;
} pinch;
static mb_pinch_fn pinch_cb;

static void pinch_finish(int phase) {
  if (!pinch.active) return;
  pinch.active = 0;
  pinch_cb(0, phase, (pinch.a.x + pinch.b.x) / 2, (pinch.a.y + pinch.b.y) / 2, 0, mb_host_mods_held());
}

// Focus can return while claimed contacts are still down. Drain them
// without leaking moves or releases to the ordinary pointer callback.
void mb_ohos_pinch_cancel(void) {
  if (pinch.count) pinch.crowded = 1;
  pinch_finish(4);
}

void mb_ohos_pinch_surface_gone(void) {
  mb_ohos_pinch_cancel();
  if (pinch.count == 1 && !pinch.claimed && mb_cb.pointer)
    mb_cb.pointer(0, 13, pinch.a.x, pinch.a.y, pinch.a.id);
  memset(&pinch, 0, sizeof pinch);
}

void mb_host_set_pinch(mb_pinch_fn f) {
  if (pinch_cb != f) mb_ohos_pinch_cancel();
  pinch_cb = f;
}

int mb_ohos_pinch(int kind, int id, double x, double y, int more) {
  int taken = pinch.claimed;
  if (kind == 10) {
    if (++pinch.count == 1) {
      pinch.a = (finger){id, x, y};
    } else if (pinch.count == 2 && !pinch.active && !pinch.crowded) {
      pinch.b = (finger){id, x, y};
      pinch.span = hypot(x - pinch.a.x, y - pinch.a.y);
      if (pinch_cb && pinch_cb(0, 1, (pinch.a.x + x) / 2, (pinch.a.y + y) / 2, 0, mb_host_mods_held())) {
        pinch.active = 1;
        pinch.claimed = 1;
        if (!taken && mb_cb.pointer) mb_cb.pointer(0, 13, pinch.a.x, pinch.a.y, pinch.a.id);
      }
    } else {
      mb_ohos_pinch_cancel();
    }
    return pinch.claimed;
  }
  if (kind == 12 || kind == 13) {
    if (kind == 13) mb_ohos_pinch_cancel();
    else pinch_finish(3);
    if (pinch.count == 2 && id == pinch.a.id) pinch.a = pinch.b;
    if (pinch.count && --pinch.count == 0) memset(&pinch, 0, sizeof pinch);
    return taken;
  }
  if (kind == 11 && pinch.count) {
    if (id == pinch.a.id) pinch.a = (finger){id, x, y};
    else if (id == pinch.b.id) pinch.b = (finger){id, x, y};
    if (pinch.active && taken && !more) {
      double span = hypot(pinch.a.x - pinch.b.x, pinch.a.y - pinch.b.y);
      double mag = pinch.span > 0 ? span / pinch.span - 1 : 0;
      pinch.span = span;
      pinch_cb(0, 2, (pinch.a.x + pinch.b.x) / 2, (pinch.a.y + pinch.b.y) / 2, mag, mb_host_mods_held());
    }
  }
  return taken;
}

// A request is owned by this list until clip_end. Workers only
// retain its ID. A late result cannot revive a cancelled or completed read.
enum { SOURCE_MAX = 32 * 1024 * 1024, PIXELS_MAX = 16 * 1024 * 1024, PNG_MAX = 1024 * 1024 * 1024 };
typedef struct clip {
  struct clip *next;
  int id, state, picture;
  moonbit_string_t text, html;
  moonbit_bytes_t png;
} clip;
static clip *reads;
static int last_id;
static pthread_mutex_t read_mu = PTHREAD_MUTEX_INITIALIZER;

static clip *find_read(int id) {
  for (clip *c = reads; c; c = c->next) if (c->id == id) return c;
  return NULL;
}

static void clip_ready(int id, int picture, moonbit_string_t text, moonbit_string_t html, moonbit_bytes_t png) {
  pthread_mutex_lock(&read_mu);
  clip *c = find_read(id);
  int waiting = c && !c->state;
  if (waiting) {
    c->state = picture < 0 ? -1 : 1;
    c->text = text;
    c->html = html;
    c->picture = picture == 1 && (!png || !Moonbit_array_length(png)) ? 3 : picture;
    c->png = png;
  }
  pthread_mutex_unlock(&read_mu);
  if (waiting) {
    mb_ohos_clip_read(id);
    mb_host_request_frame();
  } else {
    moonbit_decref(text);
    moonbit_decref(html);
    moonbit_decref(png);
  }
}

void mb_host_clip_end(int32_t id) {
  pthread_mutex_lock(&read_mu);
  clip **at = &reads;
  while (*at && (*at)->id != id) at = &(*at)->next;
  clip *c = *at;
  if (c) *at = c->next;
  pthread_mutex_unlock(&read_mu);
  if (c) {
    moonbit_decref(c->text);
    moonbit_decref(c->html);
    moonbit_decref(c->png);
    free(c);
  }
}

int32_t mb_host_clip_state(int32_t id) {
  pthread_mutex_lock(&read_mu);
  clip *c = find_read(id);
  int state = c ? c->state : -1;
  pthread_mutex_unlock(&read_mu);
  return state;
}

int32_t mb_host_clip_picture(int32_t id) {
  pthread_mutex_lock(&read_mu);
  clip *c = find_read(id);
  int picture = c && c->state == 1 ? c->picture : 0;
  pthread_mutex_unlock(&read_mu);
  return picture;
}

// Return another reference. The compatibility layer consumes it immediately.
static void *clip_part(int id, int part) {
  pthread_mutex_lock(&read_mu);
  clip *c = find_read(id);
  void *p = NULL;
  if (c && c->state == 1) {
    if (part == 0) p = c->text;
    if (part == 1) p = c->html;
    if (part == 2 && c->picture == 1) p = c->png;
    moonbit_incref(p);
  }
  pthread_mutex_unlock(&read_mu);
  return p;
}

moonbit_string_t mb_host_clip_text(int32_t id) {
  moonbit_string_t s = clip_part(id, 0);
  return s ? s : moonbit_make_string_raw(0);
}
moonbit_string_t mb_host_clip_html(int32_t id) {
  moonbit_string_t s = clip_part(id, 1);
  return s ? s : moonbit_make_string_raw(0);
}
moonbit_bytes_t mb_host_clip_png(int32_t id) {
  moonbit_bytes_t b = clip_part(id, 2);
  return b ? b : moonbit_make_bytes(0, 0);
}

static int queue_read(int id);

int32_t mb_host_clip_read(void) {
  clip *c = calloc(1, sizeof *c);
  if (!c) return 0;
  pthread_mutex_lock(&read_mu);
  do {
    last_id = last_id == INT32_MAX ? 1 : last_id + 1;
  } while (find_read(last_id));
  int id = c->id = last_id;
  c->next = reads;
  reads = c;
  pthread_mutex_unlock(&read_mu);
  if (queue_read(id)) return id;
  mb_host_clip_end(id);
  return 0;
}

// The void UDMF getter leaves its destination unchanged on failure.
static int clip_placeholder(uint32_t w, uint32_t h, int32_t format) {
  return w == 1 && h == 1 && format == PIXEL_FORMAT_ALPHA_8;
}

#ifdef __OHOS__
int64_t mb_host_clipboard_gen(void) {
  OH_Pasteboard *board = OH_Pasteboard_Create();
  if (!board) return -1;
  uint32_t count = OH_Pasteboard_GetChangeCount(board);
  OH_Pasteboard_Destroy(board);
  return count;
}

static OH_PixelmapNative *decode_image(moonbit_bytes_t bytes) {
  OH_ImageSourceNative *source = NULL;
  OH_ImageSource_Info *info = NULL;
  OH_DecodingOptions *opts = NULL;
  OH_PixelmapNative *map = NULL;
  uint32_t w = 0, h = 0;
  if (bytes && Moonbit_array_length(bytes) > 0 && Moonbit_array_length(bytes) <= SOURCE_MAX &&
      OH_ImageSourceNative_CreateFromData(bytes, Moonbit_array_length(bytes), &source) == IMAGE_SUCCESS &&
      OH_ImageSourceInfo_Create(&info) == IMAGE_SUCCESS &&
      OH_ImageSourceNative_GetImageInfo(source, 0, info) == IMAGE_SUCCESS &&
      OH_ImageSourceInfo_GetWidth(info, &w) == IMAGE_SUCCESS &&
      OH_ImageSourceInfo_GetHeight(info, &h) == IMAGE_SUCCESS &&
      w && h && (uint64_t)w * h <= PIXELS_MAX && OH_DecodingOptions_Create(&opts) == IMAGE_SUCCESS) {
    OH_DecodingOptions_SetPixelFormat(opts, PIXEL_FORMAT_RGBA_8888);
    if (OH_ImageSourceNative_CreatePixelmap(source, opts, &map) != IMAGE_SUCCESS) map = NULL;
  }
  if (opts) OH_DecodingOptions_Release(opts);
  if (info) OH_ImageSourceInfo_Release(info);
  if (source) OH_ImageSourceNative_Release(source);
  return map;
}

static int put_record(OH_UdmfRecord *record) {
  OH_Pasteboard *board = OH_Pasteboard_Create();
  OH_UdmfData *data = OH_UdmfData_Create();
  int ok = board && data && OH_UdmfData_AddRecord(data, record) == 0 && OH_Pasteboard_SetData(board, data) == 0;
  if (data) OH_UdmfData_Destroy(data);
  if (board) OH_Pasteboard_Destroy(board);
  return ok;
}

int32_t mb_host_clipboard_image_result(moonbit_bytes_t bytes) {
  OH_PixelmapNative *map = decode_image(bytes);
  if (!map) return 0;
  OH_UdmfRecord *record = OH_UdmfRecord_Create();
  OH_UdsPixelMap *image = OH_UdsPixelMap_Create();
  int ok = record && image && OH_UdsPixelMap_SetPixelMap(image, map) == 0 &&
           OH_UdmfRecord_AddPixelMap(record, image) == 0 && put_record(record);
  if (image) OH_UdsPixelMap_Destroy(image);
  if (record) OH_UdmfRecord_Destroy(record);
  OH_PixelmapNative_Release(map);
  return ok;
}

int32_t mb_host_clipboard_set_html_result(moonbit_string_t text, moonbit_string_t html) {
  char *words = mb_ohos_utf8_of(text);
  char *markup = html && Moonbit_array_length(html) ? mb_ohos_utf8_of(html) : NULL;
  OH_UdmfRecord *record = OH_UdmfRecord_Create();
  OH_UdsPlainText *plain = OH_UdsPlainText_Create();
  OH_UdsHtml *rich = markup ? OH_UdsHtml_Create() : NULL;
  int ok = words && record && plain;
  if (ok && html && Moonbit_array_length(html))
    ok = rich && OH_UdsHtml_SetContent(rich, markup) == 0 && OH_UdsHtml_SetPlainContent(rich, words) == 0 &&
         OH_UdmfRecord_AddHtml(record, rich) == 0;
  if (ok) ok = OH_UdsPlainText_SetContent(plain, words) == 0 &&
               OH_UdmfRecord_AddPlainText(record, plain) == 0 && put_record(record);
  if (rich) OH_UdsHtml_Destroy(rich);
  if (plain) OH_UdsPlainText_Destroy(plain);
  if (record) OH_UdmfRecord_Destroy(record);
  free(markup);
  free(words);
  return ok;
}

int32_t mb_host_clipboard_set_result(moonbit_string_t text) {
  return mb_host_clipboard_set_html_result(text, NULL);
}

// UDMF fills an existing native PixelMap. Give it a minimal destination;
// read dimensions only after the record has supplied its own pixel data.
static int pack_image(OH_UdsPixelMap *image, moonbit_bytes_t *png) {
  OH_Pixelmap_InitializationOptions *init = NULL;
  OH_PixelmapNative *map = NULL;
  OH_Pixelmap_ImageInfo *info = NULL;
  OH_PackingOptions *opts = NULL;
  OH_ImagePackerNative *packer = NULL;
  Image_MimeType type = {"image/png", 9};
  uint32_t w = 0, h = 0;
  int32_t fmt = 0;
  int result = 3;
  if (OH_PixelmapInitializationOptions_Create(&init) != IMAGE_SUCCESS ||
      OH_PixelmapInitializationOptions_SetWidth(init, 1) != IMAGE_SUCCESS ||
      OH_PixelmapInitializationOptions_SetHeight(init, 1) != IMAGE_SUCCESS ||
      OH_PixelmapInitializationOptions_SetPixelFormat(init, PIXEL_FORMAT_ALPHA_8) != IMAGE_SUCCESS ||
      OH_PixelmapNative_CreateEmptyPixelmap(init, &map) != IMAGE_SUCCESS) goto done;
  OH_UdsPixelMap_GetPixelMap(image, map);
  if (OH_PixelmapImageInfo_Create(&info) != IMAGE_SUCCESS ||
      OH_PixelmapNative_GetImageInfo(map, info) != IMAGE_SUCCESS ||
      OH_PixelmapImageInfo_GetWidth(info, &w) != IMAGE_SUCCESS ||
      OH_PixelmapImageInfo_GetHeight(info, &h) != IMAGE_SUCCESS ||
      OH_PixelmapImageInfo_GetPixelFormat(info, &fmt) != IMAGE_SUCCESS ||
      !w || !h || clip_placeholder(w, h, fmt)) goto done;
  if ((uint64_t)w * h > PIXELS_MAX) {
    result = 2;
    goto done;
  }
  if (OH_PackingOptions_Create(&opts) != IMAGE_SUCCESS ||
      OH_PackingOptions_SetMimeType(opts, &type) != IMAGE_SUCCESS ||
      OH_PackingOptions_SetQuality(opts, 100) != IMAGE_SUCCESS ||
      OH_ImagePackerNative_Create(&packer) != IMAGE_SUCCESS) goto done;
  // Leave room for scanline filters, zlib framing and PNG chunks.
  size_t cap = (size_t)w * h * 5 + h + 65536, size = cap;
  uint8_t *out = malloc(cap);
  if (out && OH_ImagePackerNative_PackToDataFromPixelmap(packer, opts, map, out, &size) == IMAGE_SUCCESS &&
      size && size <= cap) {
    if (size > PNG_MAX) result = 2;
    else if ((*png = pion_mb_bytes_from_raw(out, size))) result = 1;
  }
  free(out);
done:
  if (packer) OH_ImagePackerNative_Release(packer);
  if (opts) OH_PackingOptions_Release(opts);
  if (info) OH_PixelmapImageInfo_Release(info);
  if (map) OH_PixelmapNative_Release(map);
  if (init) OH_PixelmapInitializationOptions_Release(init);
  return result;
}

static moonbit_string_t clip_string(const char *s) {
  size_t len = s ? strnlen(s, SOURCE_MAX + 1) : 0;
  return len && len <= SOURCE_MAX ? pion_mb_str_from_utf8(s, len) : NULL;
}

// As for a field's PasteButton, the system enforces READ_PASTEBOARD or a
// temporary grant. Never prompt for permission, cache or retry a denied read.
static void read_clip(int id) {
  if (mb_host_clip_state(id) != 0) return;
  OH_Pasteboard *board = OH_Pasteboard_Create();
  int status = -1, picture = -1;
  OH_UdmfData *data = board ? OH_Pasteboard_GetData(board, &status) : NULL;
  moonbit_string_t text = NULL, html = NULL;
  moonbit_bytes_t png = NULL;
  if (data && status == 0) {
    OH_UdsPlainText *plain = OH_UdsPlainText_Create();
    OH_UdsHtml *rich = OH_UdsHtml_Create();
    OH_UdsPixelMap *image = OH_UdsPixelMap_Create();
    if (plain && OH_UdmfData_GetPrimaryPlainText(data, plain) == 0)
      text = clip_string(OH_UdsPlainText_GetContent(plain));
    if (rich && OH_UdmfData_GetPrimaryHtml(data, rich) == 0) {
      html = clip_string(OH_UdsHtml_GetContent(rich));
      if (!text) text = clip_string(OH_UdsHtml_GetPlainContent(rich));
    }
    picture = 0;
    unsigned count = 0;
    OH_UdmfRecord **records = OH_UdmfData_GetRecords(data, &count);
    for (unsigned i = 0; image && records && i < count; i++) {
      if (OH_UdmfRecord_GetPixelMap(records[i], image) == 0) {
        picture = pack_image(image, &png);
        break;
      }
    }
    if (image) OH_UdsPixelMap_Destroy(image);
    if (rich) OH_UdsHtml_Destroy(rich);
    if (plain) OH_UdsPlainText_Destroy(plain);
  }
  if (data) OH_UdmfData_Destroy(data);
  if (board) OH_Pasteboard_Destroy(board);
  clip_ready(id, picture, text, html, png);
}

static napi_value js_keyboard(napi_env env, napi_callback_info info) {
  size_t n = 1;
  napi_value v;
  int32_t px;
  if (napi_get_cb_info(env, info, &n, &v, NULL, NULL) == napi_ok && n == 1 &&
      napi_get_value_int32(env, v, &px) == napi_ok && atomic_exchange(&keyboard_px, px) != px)
    mb_host_request_frame();
  return NULL;
}

static napi_value js_reader(napi_env env, napi_callback_info info) {
  size_t n = 1;
  napi_value v;
  bool on;
  if (napi_get_cb_info(env, info, &n, &v, NULL, NULL) == napi_ok && n == 1 &&
      napi_get_value_bool(env, v, &on) == napi_ok && atomic_exchange(&screen_reader, on) != on)
    mb_host_request_frame();
  return NULL;
}

static napi_value js_permissions(napi_env env, napi_callback_info info) {
  size_t n = 2;
  napi_value args[2];
  if (napi_get_cb_info(env, info, &n, args, NULL, NULL) != napi_ok || n != 2) return NULL;
  for (int i = 0; i < 2; i++) {
    int32_t state;
    if (napi_get_value_int32(env, args[i], &state) == napi_ok) atomic_store(&permissions[i], state);
  }
  mb_host_request_frame();
  return NULL;
}

void mb_ohos_system_init(napi_env env, napi_value exports) {
  static const napi_property_descriptor calls[] = {
      {"keyboardHeight", NULL, js_keyboard, NULL, NULL, NULL, napi_default, NULL},
      {"screenReader", NULL, js_reader, NULL, NULL, NULL, napi_default, NULL},
      {"permissionStates", NULL, js_permissions, NULL, NULL, NULL, napi_default, NULL},
  };
  napi_define_properties(env, exports, sizeof calls / sizeof *calls, calls);
}
#endif

// Serialize clipboard operations so a slow image decode cannot overwrite a later copy.
// The worker owns separate allocations (the compatibility refcount is not atomic).
typedef struct clip_job {
  struct clip_job *next;
  int request, read_id;
  moonbit_string_t text, html;
  moonbit_bytes_t image;
} clip_job;
static pthread_mutex_t queue_mu = PTHREAD_MUTEX_INITIALIZER;
static clip_job *first, *last;

static void drop_job(clip_job *job) {
  moonbit_decref(job->image);
  moonbit_decref(job->text);
  moonbit_decref(job->html);
  free(job);
}

static void *run_clips(void *unused) {
  (void)unused;
  for (;;) {
    pthread_mutex_lock(&queue_mu);
    clip_job *job = first;
    pthread_mutex_unlock(&queue_mu);
    if (job->read_id) {
      read_clip(job->read_id);
    } else {
      int ok = job->image ? mb_host_clipboard_image_result(job->image)
                          : mb_host_clipboard_set_html_result(job->text, job->html);
      if (job->request) mb_ohos_clip_written(job->request, ok);
    }
    pthread_mutex_lock(&queue_mu);
    first = job->next;
    int more = first != NULL;
    if (!more) last = NULL;
    pthread_mutex_unlock(&queue_mu);
    drop_job(job);
    if (!more) return NULL;
  }
}

static moonbit_string_t copy_words(moonbit_string_t s) {
  if (!s) return NULL;
  int n = Moonbit_array_length(s);
  moonbit_string_t out = moonbit_make_string_raw(n);
  if (n && out) memcpy(out, s, n * sizeof *s);
  return out;
}

static int enqueue(clip_job *job) {
  pthread_mutex_lock(&queue_mu);
  if (last) {
    last->next = job;
    last = job;
  } else {
    pthread_t thread;
    if (pthread_create(&thread, NULL, run_clips, NULL) != 0) {
      pthread_mutex_unlock(&queue_mu);
      drop_job(job);
      return 0;
    }
    pthread_detach(thread);
    first = last = job;
  }
  pthread_mutex_unlock(&queue_mu);
  return 1;
}

static int queue_read(int id) {
  clip_job *job = calloc(1, sizeof *job);
  if (!job) return 0;
  job->read_id = id;
  return enqueue(job);
}

static int queue_write(int request, moonbit_string_t text, moonbit_string_t html, moonbit_bytes_t image) {
  if (!text && (!image || Moonbit_array_length(image) <= 0 || Moonbit_array_length(image) > SOURCE_MAX)) return 0;
  clip_job *job = calloc(1, sizeof *job);
  if (!job) return 0;
  job->request = request;
  job->text = copy_words(text);
  job->html = copy_words(html);
  if (image) job->image = pion_mb_bytes_from_raw(image, Moonbit_array_length(image));
  if ((text && !job->text) || (html && !job->html) || (image && !job->image)) {
    drop_job(job);
    return 0;
  }
  return enqueue(job) ? 2 : 0;  // pending, settled by outside event 26
}

int32_t mb_host_clipboard_set_result_async(moonbit_string_t s, int32_t request) {
  return queue_write(request, s, NULL, NULL);
}
int32_t mb_host_clipboard_set_html_result_async(moonbit_string_t s, moonbit_string_t html, int32_t request) {
  return queue_write(request, s, html, NULL);
}
int32_t mb_host_clipboard_image_result_async(moonbit_bytes_t data, int32_t request) {
  return queue_write(request, NULL, NULL, data);
}
void mb_host_clipboard_image(moonbit_bytes_t data) { queue_write(0, NULL, NULL, data); }
void mb_host_clipboard_set(moonbit_string_t s) { queue_write(0, s, NULL, NULL); }
void mb_host_clipboard_set_html(moonbit_string_t text, moonbit_string_t html) { queue_write(0, text, html, NULL); }
void mb_host_clip_set(moonbit_string_t text, moonbit_bytes_t png, moonbit_string_t label) {
  (void)label;
  if (png && Moonbit_array_length(png)) mb_host_clipboard_image(png);
  else if (text && Moonbit_array_length(text)) mb_host_clipboard_set(text);
}
