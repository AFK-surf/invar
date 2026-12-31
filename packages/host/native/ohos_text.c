// Text on HarmonyOS: the system's own typography (OH_Drawing) shapes it into clusters with their advances, in the faces
// the system falls back to by itself (Han, kana, emoji), and draws each cluster, as it is first asked for, into a
// picture the atlas takes (the app says where: hostapi's atlas.pion). Unhinted, plain coverage, as the other hosts draw
// them. All of it on the frames' thread: nothing is shaped off it here (mb_host_shape_detached_able).
//
// HarmonyOS 5.1 (API 18) and later: the runs of a line and their glyphs' places are asked for (drawing_text_run.h).
#include <math.h>
#include <native_drawing/drawing_bitmap.h>
#include <native_drawing/drawing_canvas.h>
#include <native_drawing/drawing_font.h>
#include <native_drawing/drawing_font_collection.h>
#include <native_drawing/drawing_point.h>
#include <native_drawing/drawing_rect.h>
#include <native_drawing/drawing_register_font.h>
#include <native_drawing/drawing_text_line.h>
#include <native_drawing/drawing_text_run.h>
#include <native_drawing/drawing_text_typography.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "glyph_trim.h"
#include "linux.h"
#include "ohos.h"

#define MAX_PX 1024      // the largest cluster's picture, in pixels a side
#define LAYOUT_W 1.0e6   // a line's room: text is laid out on one line, the app breaks it
#define NO_KEY -1

// ---- UTF-16 (the app's) to UTF-8 (the system's) ----

char *mb_ohos_utf8(const uint16_t *u, int32_t len) {
  char *out = malloc((size_t)len * 3 + 1);
  if (!out) return NULL;
  size_t n = 0;
  for (int32_t i = 0; i < len;) {
    uint32_t c = u[i++];
    if (c >= 0xD800 && c < 0xDC00 && i < len && u[i] >= 0xDC00 && u[i] < 0xE000)
      c = 0x10000 + ((c - 0xD800) << 10) + (u[i++] - 0xDC00u);
    else if ((c >= 0xD800 && c < 0xE000) || c == 0)
      c = 0xFFFD;  // a lone surrogate; a NUL, which would end the text here
    if (c < 0x80) {
      out[n++] = (char)c;
    } else if (c < 0x800) {
      out[n++] = (char)(0xC0 | c >> 6);
      out[n++] = (char)(0x80 | (c & 63));
    } else if (c < 0x10000) {
      out[n++] = (char)(0xE0 | c >> 12);
      out[n++] = (char)(0x80 | (c >> 6 & 63));
      out[n++] = (char)(0x80 | (c & 63));
    } else {
      out[n++] = (char)(0xF0 | c >> 18);
      out[n++] = (char)(0x80 | (c >> 12 & 63));
      out[n++] = (char)(0x80 | (c >> 6 & 63));
      out[n++] = (char)(0x80 | (c & 63));
    }
  }
  out[n] = 0;
  return out;
}

char *mb_ohos_utf8_of(moonbit_string_t s) { return mb_ohos_utf8((const uint16_t *)s, s ? Moonbit_array_length(s) : 0); }

// ---- the glyphs' keys ----

typedef struct {
  uint16_t *s;
  int len, weight, style, fg;
  double size;
  uint32_t h;
} glyph_entry;

#define KEYS_MOST 65536
static glyph_entry *entries;
static int n_entries, cap_entries;
static int *table;  // open addressing: entry index + 1, 0 is empty
static size_t table_cap;
static int generation, keys_stale;
static double text_scale = 1;

// the glyph drawn last (mb_host_glyph), its picture until it is put in its atlas (mb_host_glyph_put)
static int held_key = -1, held_w, held_h, held_colour;
static uint8_t *held_px;

static uint32_t key_hash(const uint16_t *s, int len, double size, int weight, int style, int fg) {
  uint32_t h = 2166136261u;
  for (int i = 0; i < len; i++) h = (h ^ s[i]) * 16777619u;
  h = (h ^ (uint32_t)(size * 64)) * 16777619u;
  h = (h ^ (uint32_t)style) * 16777619u;
  h = (h ^ (uint32_t)fg) * 16777619u;
  return (h ^ (uint32_t)weight) * 16777619u;
}

// The key of `s` so set, made where there is none yet; NO_KEY where there is no memory for it (nothing drawn of it).
static int intern(const uint16_t *s, int len, double size, int weight, int style, int fg) {
  uint32_t h = key_hash(s, len, size, weight, style, fg);
  if (table_cap) {
    for (size_t i = h & (table_cap - 1); table[i]; i = (i + 1) & (table_cap - 1)) {
      const glyph_entry *e = &entries[table[i] - 1];
      if (e->h == h && e->len == len && e->size == size && e->weight == weight && e->style == style && e->fg == fg &&
          memcmp(e->s, s, (size_t)len * 2) == 0)
        return table[i] - 1;
    }
  }
  if (n_entries == cap_entries) {
    int cap = cap_entries ? cap_entries * 2 : 1024;
    glyph_entry *grown = realloc(entries, sizeof *grown * (size_t)cap);
    if (!grown) return NO_KEY;
    entries = grown;
    cap_entries = cap;
  }
  if ((size_t)(n_entries + 1) * 2 > table_cap) {
    size_t cap = table_cap ? table_cap * 2 : 4096;
    int *grown = calloc(cap, sizeof *grown);
    if (!grown) return NO_KEY;
    for (int j = 0; j < n_entries; j++) {
      size_t i = entries[j].h & (cap - 1);
      while (grown[i]) i = (i + 1) & (cap - 1);
      grown[i] = j + 1;
    }
    free(table);
    table = grown;
    table_cap = cap;
  }
  uint16_t *own = malloc((size_t)(len ? len : 1) * 2);
  if (!own) return NO_KEY;
  memcpy(own, s, (size_t)len * 2);
  int id = n_entries++;
  entries[id] = (glyph_entry){own, len, weight, style, fg, size, h};
  size_t i = h & (table_cap - 1);
  while (table[i]) i = (i + 1) & (table_cap - 1);
  table[i] = id + 1;
  return id;
}

static void held_drop(void) {
  free(held_px);
  held_px = NULL;
  held_key = -1;
}

// The keys let go of where the faces changed or there are too many: only where the app reads the generation, as a frame
// starts (linux_text.c's keys_sweep says why).
static void keys_sweep(void) {
  if (!keys_stale && n_entries <= KEYS_MOST) return;
  keys_stale = 0;
  generation++;
  for (int i = 0; i < n_entries; i++) free(entries[i].s);
  n_entries = 0;
  if (table) memset(table, 0, table_cap * sizeof *table);
  held_drop();
}

// ---- faces given (mb_host_face_add, style.pion) ----

#define MB_FACES 32
#define MB_FACE_TRY 7

static struct {
  char family[48];  // what the system knows it by here: a name of its own, new as the face is given anew
  int has, no_lig, feat_set, fallback;
  char *feat_spec;
} faces[MB_FACES];
static int face_gen[MB_FACES];

static OH_Drawing_FontCollection *fonts(void) {
  static OH_Drawing_FontCollection *made;
  if (!made) made = OH_Drawing_CreateSharedFontCollection();
  return made;
}

static int face_id(int style) {
  int f = (style >> 8) & 31;
  if (f > 0) return faces[f].has ? f : 0;
  if (style & 2) return faces[3].has ? 3 : 0;
  if (style & 4) return 0;
  if ((style & 16) && faces[2].has) return 2;
  return faces[1].has ? 1 : 0;
}

// (a face tried, from MB_FACE_TRY: its own keys made anew; any other: every key, as the next frame starts)
static void face_changed(int f) {
  int whole = f < MB_FACE_TRY;
  for (int s = 1; s < MB_FACES; s++) {
    if (s == f || faces[s].fallback != f) continue;
    if (s < MB_FACE_TRY) whole = 1;
    face_gen[s]++;
  }
  face_gen[f]++;
  if (!whole) return;
  keys_stale = 1;
  generation++;
}

// The bytes of every font given, kept for the run: the system draws from them, and a font given again is the same one.
typedef struct {
  uint8_t *px;
  size_t len;
} font_bytes;
static font_bytes *kept_fonts;
static int n_kept;

static uint8_t *font_keep(const uint8_t *d, size_t len) {
  for (int i = 0; i < n_kept; i++)
    if (kept_fonts[i].len == len && memcmp(kept_fonts[i].px, d, len) == 0) return kept_fonts[i].px;
  font_bytes *grown = realloc(kept_fonts, sizeof *grown * (size_t)(n_kept + 1));
  if (!grown) return NULL;
  kept_fonts = grown;
  uint8_t *copy = malloc(len);
  if (!copy) return NULL;
  memcpy(copy, d, len);
  kept_fonts[n_kept++] = (font_bytes){copy, len};
  return copy;
}

static int32_t face_take(int f, const uint8_t *d, size_t len) {
  static unsigned made;
  if (f <= 0 || f >= MB_FACES || !d || !len) return 0;
  uint8_t *own = font_keep(d, len);
  if (!own) return 0;
  char name[sizeof faces[f].family];
  if (faces[f].has)
    memcpy(name, faces[f].family, sizeof name);  // another cut of the same face
  else
    snprintf(name, sizeof name, "invar-face-%u", ++made);
  uint32_t err = OH_Drawing_RegisterFontBuffer(fonts(), name, own, len);
  if (err != 0) {
    LOG("font of %zu bytes not taken as face %d: %u", len, f, err);
    return 0;
  }
  memcpy(faces[f].family, name, sizeof name);
  faces[f].has = 1;
  face_changed(f);
  return 1;
}

int32_t mb_host_face_add_bytes(int32_t f, moonbit_bytes_t data, int32_t weight) {
  (void)weight;  // the fonts' own weights say which is which
  return face_take(f, (const uint8_t *)data, (size_t)Moonbit_array_length(data));
}

int32_t mb_host_face_add(int32_t f, moonbit_string_t path, int32_t weight) {
  (void)weight;
  char *p = mb_ohos_utf8_of(path);
  size_t len = 0;
  uint8_t *d = p ? mb_ohos_read_file(p, &len) : NULL;
  int32_t ok = face_take(f, d, len);
  free(d);
  free(p);
  return ok;
}

// (as on the other phones: the app is told of no installed family it could name)
int32_t mb_host_face_add_family(int32_t f, moonbit_string_t family) { return (void)f, (void)family, 0; }
moonbit_string_t mb_host_local_font_families(void) { return moonbit_make_string_raw(0); }
moonbit_string_t mb_host_local_font_info(void) { return moonbit_make_string_raw(0); }

void mb_host_face_clear(int32_t f) {
  if (f <= 0 || f >= MB_FACES) return;
  int had = faces[f].has || faces[f].feat_set || faces[f].fallback || faces[f].no_lig;
  free(faces[f].feat_spec);
  memset(&faces[f], 0, sizeof faces[f]);
  if (had) face_changed(f);
}

void mb_host_face_set_ligatures(int32_t f, int32_t on) {
  if (f <= 0 || f >= MB_FACES || faces[f].no_lig == !on) return;
  faces[f].no_lig = !on;
  face_changed(f);
}

void mb_host_face_set_features(int32_t f, int32_t declared, moonbit_string_t spec) {
  if (f <= 0 || f >= MB_FACES) return;
  int set = declared != 0;
  char *next = set ? mb_ohos_utf8_of(spec) : NULL;
  if (set && !next) return;
  if (faces[f].feat_set == set && (!set || strcmp(faces[f].feat_spec, next) == 0)) {
    free(next);
    return;
  }
  free(faces[f].feat_spec);
  faces[f].feat_spec = next;
  faces[f].feat_set = set;
  face_changed(f);
}

void mb_host_face_set_fallback(int32_t f, int32_t fb) {
  if (f <= 0 || f >= MB_FACES) return;
  int next = fb > 0 && fb < MB_FACES && fb != f ? fb : 0;
  if (faces[f].fallback == next) return;
  faces[f].fallback = next;
  face_changed(f);
}

void mb_host_set_host_autospace(int32_t on) { (void)on; }

// ---- a text laid out ----

typedef struct {
  OH_Drawing_TypographyStyle *ps;
  OH_Drawing_TextStyle *ts;
  OH_Drawing_TypographyCreate *made;
  OH_Drawing_Typography *t;
} layout;

// `tag=value` pairs, comma-separated (mb_host_face_set_features)
static void add_features(OH_Drawing_TextStyle *ts, const char *spec) {
  while (spec && *spec) {
    if (strlen(spec) > 5 && spec[4] == '=') {
      char tag[5] = {spec[0], spec[1], spec[2], spec[3], 0};
      OH_Drawing_TextStyleAddFontFeature(ts, tag, atoi(spec + 5));
    }
    spec = strchr(spec, ',');
    if (spec) spec++;
  }
}

static layout lay(const char *utf8, double size, int weight, int style) {
  layout l = {0};
  int f = face_id(style), fb = f ? faces[f].fallback : 0, n = 0;
  const char *families[3];
  if (f) families[n++] = faces[f].family;
  if (fb && faces[fb].has) families[n++] = faces[fb].family;
  if (!f && (style & 2)) families[n++] = "monospace";
  if (!f && !(style & 2) && (style & 4)) families[n++] = "serif";
  int step = (weight + 50) / 100;
  step = step < 1 ? 1 : step > 9 ? 9 : step;
  l.ps = OH_Drawing_CreateTypographyStyle();
  OH_Drawing_SetTypographyTextDirection(l.ps, TEXT_DIRECTION_LTR);
  OH_Drawing_SetTypographyTextAlign(l.ps, TEXT_ALIGN_LEFT);
  OH_Drawing_TypographyStyleSetHintsEnabled(l.ps, false);
  l.ts = OH_Drawing_CreateTextStyle();
  OH_Drawing_SetTextStyleColor(l.ts, 0xFFFFFFFF);
  OH_Drawing_SetTextStyleFontSize(l.ts, size);
  OH_Drawing_SetTextStyleFontWeight(l.ts, step - 1);  // (FONT_WEIGHT_100 is 0)
  OH_Drawing_SetTextStyleBaseLine(l.ts, TEXT_BASELINE_ALPHABETIC);
  OH_Drawing_SetTextStyleFontStyle(l.ts, style & 1 ? FONT_STYLE_ITALIC : FONT_STYLE_NORMAL);
  OH_Drawing_SetTextStyleLocale(l.ts, "zh-Hans");
  if (n) OH_Drawing_SetTextStyleFontFamilies(l.ts, n, families);
  // (a weight between the nine: the variable faces' own axis)
  if (weight % 100) OH_Drawing_TextStyleAddFontVariation(l.ts, "wght", (float)weight);
  // (least first: the face's own features, its ligatures off, then what the words ask: linux_text.c's layout_with)
  if (f && faces[f].feat_set) add_features(l.ts, faces[f].feat_spec);
  if (f && faces[f].no_lig) add_features(l.ts, "calt=0,liga=0,clig=0");
  else if (style & 8) add_features(l.ts, "liga=0,clig=0");
  if (style & 32) add_features(l.ts, "tnum=1");
  if (style & 64) add_features(l.ts, "pwid=1");
  if (style & 128) add_features(l.ts, "frac=1");
  l.made = OH_Drawing_CreateTypographyHandler(l.ps, fonts());
  OH_Drawing_TypographyHandlerPushTextStyle(l.made, l.ts);
  OH_Drawing_TypographyHandlerAddText(l.made, utf8);
  OH_Drawing_TypographyHandlerPopTextStyle(l.made);
  l.t = OH_Drawing_CreateTypography(l.made);
  OH_Drawing_TypographyLayout(l.t, LAYOUT_W);
  return l;
}

static void lay_free(layout *l) {
  OH_Drawing_DestroyTypography(l->t);
  OH_Drawing_DestroyTypographyHandler(l->made);
  OH_Drawing_DestroyTextStyle(l->ts);
  OH_Drawing_DestroyTypographyStyle(l->ps);
}

// ---- a font's line ----

static int own_metrics(double size, int weight, int style, OH_Drawing_Font_Metrics *m) {
  layout l = lay("H", size, weight, style);
  memset(m, 0, sizeof *m);
  int ok = OH_Drawing_TextStyleGetFontMetrics(l.t, l.ts, m) && m->ascent != 0;
  lay_free(&l);
  return ok;
}

void mb_host_font_metrics_base(double size, int32_t weight, int32_t style, double *out) {
  OH_Drawing_Font_Metrics m;
  int ok = own_metrics(size, weight, style, &m);
  out[0] = ok ? fabs(m.ascent) : size * 0.93;
  out[1] = ok ? fabs(m.descent) : size * 0.24;
  out[2] = round(size * 1.42);
  out[3] = out[4] = -1.0;
  out[5] = 0;  // lines as asked, not on whole pixels
}

void mb_host_font_metrics(double size, int32_t weight, int32_t style, double *out) {
  mb_host_font_metrics_base(size, weight, style, out);
  out[3] = out[0];
  out[4] = out[1];
  // the face a Han ideograph falls back to: a line with Chinese in it is measured by the taller
  layout l = lay("\xE5\x9B\xBD", size, weight, style);
  size_t n = 0;
  OH_Drawing_Font_Metrics *m = OH_Drawing_TypographyGetLineFontMetrics(l.t, 1, &n);
  if (m && n > 0 && m[0].ascent != 0) {
    out[3] = fabs(m[0].ascent);
    out[4] = fabs(m[0].descent);
  }
  if (m) OH_Drawing_TypographyDestroyLineFontMetrics(m);
  lay_free(&l);
}

double mb_host_font_cap_height(double size, int32_t weight, int32_t style) {
  OH_Drawing_Font_Metrics m;
  return own_metrics(size, weight, style, &m) && m.capHeight > 0 ? m.capHeight : -1.0;
}

int32_t mb_host_shape_num_table_ok(double size, int32_t weight, int32_t style, const char *chars, int32_t len) {
  (void)size;
  (void)weight;
  (void)style;
  (void)chars;
  (void)len;
  return 0;
}

// ---- shaping ----

typedef struct {
  int start, end;  // UTF-16
  double x, adv, l, t, r, b;
} cluster;
static cluster *cs;
static int n_cs, cap_cs;

static int by_start(const void *a, const void *b) { return ((const cluster *)a)->start - ((const cluster *)b)->start; }

// A run's clusters, in the order they lie on the line: its glyphs grouped by the character each began from, each as wide
// as the way to the next one's.
static int run_clusters(OH_Drawing_Run *run, int len) {
  uint32_t n = OH_Drawing_GetRunGlyphCount(run);
  if (!n) return 1;
  uint64_t from = 0, count = 0;
  OH_Drawing_GetRunStringRange(run, &from, &count);
  OH_Drawing_Array *at = OH_Drawing_GetRunStringIndices(run, 0, 0), *pos = OH_Drawing_GetRunPositions(run, 0, 0);
  float asc, desc, lead;
  double width = OH_Drawing_GetRunTypographicBounds(run, &asc, &desc, &lead), x0 = 0;
  int first = n_cs, ok = at && pos;
  for (uint32_t i = 0; ok && i < n; i++) {
    int s = (int)OH_Drawing_GetRunStringIndicesByIndex(at, i);
    float x = 0;
    OH_Drawing_Point *p = OH_Drawing_GetRunPositionsByIndex(pos, i);
    if (p) OH_Drawing_PointGetX(p, &x);
    if (!i) x0 = x;
    if (n_cs > first && cs[n_cs - 1].start == s) continue;
    if (n_cs == cap_cs) {
      int cap = cap_cs ? cap_cs * 2 : 1024;
      cluster *grown = realloc(cs, sizeof *grown * (size_t)cap);
      if (!grown) {
        ok = 0;
        break;
      }
      cs = grown;
      cap_cs = cap;
    }
    if (n_cs > first) cs[n_cs - 1].adv = x - cs[n_cs - 1].x;
    cs[n_cs++] = (cluster){.start = s, .x = x};
  }
  if (n_cs > first) cs[n_cs - 1].adv = x0 + width - cs[n_cs - 1].x;
  if (at) OH_Drawing_DestroyRunStringIndices(at);
  if (pos) OH_Drawing_DestroyRunPositions(pos);
  qsort(cs + first, (size_t)(n_cs - first), sizeof *cs, by_start);
  int end = (int)(from + count);
  if (end > len) end = len;
  for (int k = first; k < n_cs; k++) cs[k].end = k + 1 < n_cs ? cs[k + 1].start : end;
  return ok;
}

// A line's clusters (cs, in the text's order).
static int shape_clusters(const uint16_t *s, int len, double size, int weight, int style) {
  n_cs = 0;
  // (the blanks a line ends in are not among its runs: a word joiner after them, no wider than nothing, keeps them)
  int joined = s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == 0x3000;
  uint16_t *with = NULL;
  if (joined && (with = malloc((size_t)(len + 1) * 2))) {
    memcpy(with, s, (size_t)len * 2);
    with[len] = 0x2060;
  }
  char *u = mb_ohos_utf8(with ? with : s, with ? len + 1 : len);
  free(with);
  if (!u) return 0;
  layout l = lay(u, size, weight, style);
  free(u);
  OH_Drawing_Array *lines = OH_Drawing_TypographyGetTextLines(l.t);
  int ok = lines != NULL;
  size_t nl = lines ? OH_Drawing_GetDrawingArraySize(lines) : 0;
  for (size_t i = 0; ok && i < nl; i++) {
    OH_Drawing_Array *runs = OH_Drawing_TextLineGetGlyphRuns(OH_Drawing_GetTextLineByIndex(lines, i));
    size_t nr = runs ? OH_Drawing_GetDrawingArraySize(runs) : 0;
    for (size_t r = 0; ok && r < nr; r++) ok = run_clusters(OH_Drawing_GetRunByIndex(runs, r), len);
    if (runs) OH_Drawing_DestroyRuns(runs);
  }
  if (lines) OH_Drawing_DestroyTextLines(lines);
  lay_free(&l);
  qsort(cs, (size_t)n_cs, sizeof *cs, by_start);
  while (n_cs > 0 && cs[n_cs - 1].start >= len) n_cs--;
  return ok;
}

int32_t mb_host_shape(moonbit_string_t text, double size, int32_t weight, int32_t style, double *out) {
  int32_t len = Moonbit_array_length(text), cap = Moonbit_array_length(out) / 4, k = 0, pos = 0;
  const uint16_t *s = (const uint16_t *)text;
  if (!len || !shape_clusters(s, len, size, weight, style)) return 0;
  int fg = face_gen[face_id(style)];
  for (int i = 0; i <= n_cs && k < cap; i++) {
    int from = i < n_cs ? cs[i].start : len;
    // what lies in no cluster (a line's end, a control): each its own, no wider than nothing
    for (; pos < from && k < cap; pos++, k++) {
      double *row = out + k * 4;
      row[0] = pos, row[1] = 1, row[2] = 0, row[3] = NO_KEY;
    }
    if (i == n_cs || k >= cap) break;
    int to = cs[i].end;
    if (to <= pos) continue;
    uint16_t ch = s[pos];
    int ends = ch == '\n' || ch == '\r', blank = ch == ' ' || ch == '\t' || ends;
    double *row = out + k++ * 4;
    row[0] = pos;
    row[1] = to - pos;
    row[2] = ends || cs[i].adv < 0 ? 0 : cs[i].adv;
    row[3] = blank ? NO_KEY : intern(s + pos, to - pos, size, weight, style, fg);
    pos = to;
  }
  return k;
}

int32_t mb_host_text_key(moonbit_string_t text, double size, int32_t weight, int32_t style) {
  return intern((const uint16_t *)text, Moonbit_array_length(text), size, weight, style, face_gen[face_id(style)]);
}

// (nothing is shaped off the frames' thread, nor any ink measured: the app does without, hostapi's shape_detached)
int32_t mb_host_shape_detached_able(void) { return 0; }
int32_t mb_host_shape_detached(moonbit_string_t text, double size, int32_t weight, int32_t style, double *out,
                               int32_t out_cap, int32_t gen) {
  return (void)text, (void)size, (void)weight, (void)style, (void)out, (void)out_cap, (void)gen, -1;
}
int32_t mb_host_glyph_ink_bbox_detached_able(void) { return 0; }
int32_t mb_host_glyph_ink_bbox_detached(moonbit_string_t text, double size, int32_t weight, int32_t style, double *out,
                                        int32_t out_cap, int32_t gen) {
  return (void)text, (void)size, (void)weight, (void)style, (void)out, (void)out_cap, (void)gen, -1;
}
int32_t mb_host_glyph_ink_bbox(moonbit_string_t text, double size, int32_t weight, int32_t style, double *out,
                               int32_t out_cap) {
  return (void)text, (void)size, (void)weight, (void)style, (void)out, (void)out_cap, -1;
}

// ---- glyphs refused by the atlas's queue (linux_text.c says it whole) ----

static uint64_t global_rearm_epoch;
static mb_text_refusals own_refusals;
static mb_text_refusals *refusals = &own_refusals;
void mb_text_window(mb_text_refusals *r) { refusals = r ? r : &own_refusals; }

static uint64_t text_monotonic_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static void refusal_sync_epoch(mb_text_refusals *r) {
  if (r->rearm_epoch != global_rearm_epoch) mb_text_refusal_clear(r, global_rearm_epoch);
}

int32_t mb_host_atlas_generation(void) {
  refusal_sync_epoch(refusals);
  if (mb_text_queue_recovered(refusals) || mb_text_backoff_due(refusals, text_monotonic_ms())) generation++;
  keys_sweep();
  return generation;
}

int32_t mb_host_atlas_size(int32_t colour) { return mb_render_atlas_side(colour); }

// A new GL context has no glyphs, even if the previous atlas was refusing uploads.
void mb_text_atlas_lost(void) {
  global_rearm_epoch++;
  refusal_sync_epoch(refusals);
  generation++;
}

static void put_refused(void) {
  refusal_sync_epoch(refusals);
  refusals->in_frame++;
  if (refusals->asked) {
    if (!refusals->woke) mb_text_refusal_backoff_arm(refusals, text_monotonic_ms());
    return;
  }
  refusals->asked = refusals->woke = 1;
  refusals->rearm_epoch = global_rearm_epoch;
  generation++;
  mb_host_request_frame();
}

int mb_text_atlas_uploaded(int lost, int lowered) {
  refusal_sync_epoch(refusals);
  if (lost) {
    if (lowered && !refusals->woke) mb_text_refusal_clear(refusals, global_rearm_epoch);
    put_refused();
    if (refusals->woke) refusals->upload_lost = 1;
  }
  return refusals == &own_refusals ? !lost : !refusals->upload_lost;
}

void mb_text_set_scale(double scale) {
  refusal_sync_epoch(refusals);
  if (!refusals->in_frame && (!refusals->unrecovered || refusals->replaying_backoff)) {
    mb_text_refusal_clear(refusals, global_rearm_epoch);
  }
  refusals->in_frame = refusals->woke = refusals->upload_lost = 0;
  text_scale = scale;
}

// ---- a cluster drawn: in white, a pixel round its ink, held for mb_host_glyph_put ----

// A key's horizontal quarter-pixel phase (bits 26..27: text.pion glyph_col_sub), in pixels.
static double sub_dx(int sub) {
  static const double by[4] = {0.0, 0.25, -0.50, -0.25};
  return sub < 4 ? by[sub] : 0.0;
}

// (drawn in white a mask's pixel has its colour equal to its cover; an emoji's does not)
static int is_colour(const uint8_t *px, size_t n) {
  for (size_t i = 0; i < n; i++, px += 4)
    if (px[3] > 64 && (px[0] + 32 < px[3] || px[1] + 32 < px[3] || px[2] + 32 < px[3])) return 1;
  return 0;
}

static int rasterize(int full_key, double *out) {
  const glyph_entry *e = &entries[full_key & 0x03FFFFFF];
  double dx = sub_dx((full_key >> 26) & 7), sc = text_scale;
  held_drop();
  char *u = mb_ohos_utf8(e->s, e->len);
  if (!u) return 0;
  layout l = lay(u, e->size, e->weight, e->style);
  free(u);
  double base = OH_Drawing_TypographyGetAlphabeticBaseline(l.t);
  // room for ink past the line's own box (an italic's overhang, a tall mark), trimmed after
  int pad = (int)ceil(e->size * sc * 0.5) + 2;
  int up = (int)ceil(base * sc) + pad;  // the baseline on a whole row: glyphs of one line stand level
  int pw = (int)ceil(OH_Drawing_TypographyGetLongestLine(l.t) * sc) + 2 * pad;
  int ph = up + (int)ceil((OH_Drawing_TypographyGetHeight(l.t) - base) * sc) + pad;
  if (pw <= 0 || ph <= 0 || pw > 4 * MAX_PX || ph > 4 * MAX_PX) {
    lay_free(&l);
    return 0;
  }
  OH_Drawing_Bitmap *bm = OH_Drawing_BitmapCreate();
  OH_Drawing_BitmapFormat fmt = {COLOR_FORMAT_RGBA_8888, ALPHA_FORMAT_PREMUL};
  OH_Drawing_BitmapBuild(bm, (uint32_t)pw, (uint32_t)ph, &fmt);
  OH_Drawing_Canvas *cv = OH_Drawing_CanvasCreate();
  OH_Drawing_CanvasBind(cv, bm);
  OH_Drawing_CanvasClear(cv, 0);
  OH_Drawing_CanvasTranslate(cv, (float)(pad + dx), (float)up);
  OH_Drawing_CanvasScale(cv, (float)sc, (float)sc);
  OH_Drawing_TypographyPaint(l.t, cv, 0, -base);
  const uint8_t *src = OH_Drawing_BitmapGetPixels(bm);
  size_t n = (size_t)pw * ph;
  int colour = src && is_colour(src, n);
  uint8_t *px = src ? malloc(n * (colour ? 4 : 1)) : NULL;
  if (px && colour) memcpy(px, src, n * 4);
  for (size_t i = 0; px && !colour && i < n; i++) px[i] = src[i * 4 + 3];
  OH_Drawing_CanvasDestroy(cv);
  OH_Drawing_BitmapDestroy(bm);
  lay_free(&l);
  int cx = 0, cy = 0;
  if (!px || !mb_glyph_trim(&px, &pw, &ph, colour ? 4 : 1, colour ? 3 : 0, MAX_PX, &cx, &cy) || pw > MAX_PX ||
      ph > MAX_PX) {
    free(px);
    return 0;
  }
  held_key = full_key;
  held_w = pw;
  held_h = ph;
  held_colour = colour;
  held_px = px;
  out[2] = pw / sc;
  out[3] = ph / sc;
  out[4] = (cx - pad) / sc;
  out[5] = (cy - up) / sc;
  out[6] = colour;
  return 1;
}

void mb_host_glyphs_ahead(int32_t *keys, int32_t n) { (void)keys, (void)n; }

void mb_host_glyph(int32_t key, double *out) {
  for (int i = 0; i < 7; i++) out[i] = 0;
  if (key >= 0 && (key & 0x03FFFFFF) < n_entries) rasterize(key, out);
}

void mb_host_glyph_put(int32_t key, int32_t x, int32_t y) {
  if (key != held_key || !held_px) return;
  if (!mb_atlas_put(held_colour, held_colour ? x - MB_ATLAS_COLOR_U : x, y, held_w, held_h, held_px)) {
    mb_text_queue_refused(refusals, held_colour, held_w, held_h);
    put_refused();
  }
  held_drop();
}

int32_t mb_host_glyph_picture(int32_t key, moonbit_bytes_t out) {
  if (key != held_key || !held_px) return 0;
  size_t n = (size_t)held_w * held_h;
  if ((size_t)Moonbit_array_length(out) < n * 4) return 0;
  if (held_colour) memcpy(out, held_px, n * 4);
  for (size_t i = 0; !held_colour && i < n; i++) memset(out + i * 4, held_px[i], 4);
  return 1;
}

int32_t mb_host_atlas_pages_now(int32_t colour);

int32_t mb_host_atlas_put(int32_t x, int32_t y, int32_t w, int32_t h, moonbit_bytes_t px) {
  int side = mb_host_atlas_size(0);
  // (each bound taken apart before any sum, so a place or size near INT_MAX is refused, never wrapped round)
  if (side <= 0 || w <= 0 || h <= 0 || w > side || h > side || x < 0 || y < 0) return 0;
  int page = y / side, ly = y - page * side;
  if (page >= mb_host_atlas_pages_now(0) || x > side - w || ly > side - h) return 0;
  if ((size_t)Moonbit_array_length(px) < (size_t)w * h) return 0;
  return mb_atlas_put(0, x, y, w, h, px) ? 1 : 0;
}

// (the system's own drawing of a line, for textdiff's comparisons: not made here)
void mb_host_ref_begin(double w, double h, double scale, int32_t bg) { (void)w, (void)h, (void)scale, (void)bg; }
int32_t mb_host_ref_end(moonbit_string_t name) { return (void)name, 0; }
int32_t mb_host_ref_frame(moonbit_string_t name) { return (void)name, 0; }
void mb_host_ref_text(moonbit_string_t text, double size, int32_t weight, int32_t style, double x, double base,
                      int32_t color, double *out) {
  (void)text, (void)size, (void)weight, (void)style, (void)x, (void)base, (void)color, (void)out;
}
