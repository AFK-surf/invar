// Text on Linux: Pango shapes it into clusters with their advances (HarfBuzz, the fonts fontconfig finds: Han, kana and
// CJK punctuation in the simplified Chinese faces first, the language being zh-cn; Noto Color Emoji's colour glyphs),
// and cairo draws each cluster, as it is first asked for, into a picture the atlas takes (MoonBit says where: hostapi's
// atlas.pion). Unhinted, positions not rounded to pixels, plain coverage: as Core Text and DirectWrite draw them for the
// other hosts. The words' face is the system's (GTK's gtk-font-name, told by linux_app.c), else fontconfig's
// sans-serif.
#include <cairo.h>
#include "glyph_trim.h"
#include <fontconfig/fontconfig.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <pango/pangofc-fontmap.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "linux.h"

static char family_ui[128] = "sans-serif";
static const char *MONO = "monospace";  // the code face (style & 2)
static const char *SERIF = "serif";     // the serif face (style & 4): Noto Serif CJK SC's Latin and Han
// the words' and the code's faces as fontconfig names them for Latin (latin_family)
static char face_ui[128], face_mono[128];
static const int MAX_PX = 1024;         // largest cluster picture, in pixels a side

typedef struct {
  int off, len;  // the cluster's text in pool
  double size;
  int weight;
  int style;  // 1 italic, 2 the code face, … (style.pion)
  int fg;     // per-slot face generation (for preview slots >= MB_FACE_TRY)
  double w, h, ox, oy;
  int color;
} glyph_entry;

static PangoFontMap *fontmap;
static PangoContext *ctx;
static double text_scale = 1;
static glyph_entry *entries;
static int n_entries, cap_entries;
static uint16_t *pool;
static size_t pool_len, pool_cap;
static int *table;  // open addressing: entry index + 1, 0 is empty
static size_t table_cap;
static int generation;
// the glyph drawn last (mb_host_glyph), its picture until it is put in its atlas (mb_host_glyph_put)
static int held_key = -1, held_w, held_h, held_colour;
static uint8_t *held_px;

void mb_text_set_family(const char *family) {
  if (!family || !*family || strlen(family) >= sizeof family_ui) return;
  strcpy(family_ui, family);
  face_ui[0] = 0;
  generation++;
}

// The family fontconfig gives `name` (an alias: sans-serif, monospace, GTK's "Sans"; or a family installed) for Latin
// words: the face the words are set in, Han then falling back by the context's language (zh-cn) to the simplified
// Chinese faces. Asked as the context asks, with zh-cn, sans-serif would be a CJK face, its Latin and its taller lines
// setting every word.
static void latin_family(const char *name, char *out, size_t cap) {
  snprintf(out, cap, "%s", name);
  FcPattern *p = FcNameParse((const FcChar8 *)name);
  if (!p) return;
  FcPatternAddString(p, FC_LANG, (const FcChar8 *)"en");
  FcConfigSubstitute(NULL, p, FcMatchPattern);
  FcDefaultSubstitute(p);
  FcResult r;
  FcPattern *m = FcFontMatch(NULL, p, &r);
  FcChar8 *f = NULL;
  if (m && FcPatternGetString(m, FC_FAMILY, 0, &f) == FcResultMatch && strlen((const char *)f) < cap)
    snprintf(out, cap, "%s", (const char *)f);
  if (m) FcPatternDestroy(m);
  FcPatternDestroy(p);
}

static void init(void) {
  if (!face_ui[0]) latin_family(family_ui, face_ui, sizeof face_ui);
  if (!face_mono[0]) latin_family(MONO, face_mono, sizeof face_mono);
  if (ctx) return;
  fontmap = pango_cairo_font_map_new();
  ctx = pango_font_map_create_context(fontmap);
  pango_context_set_language(ctx, pango_language_from_string("zh-cn"));
  pango_context_set_round_glyph_positions(ctx, FALSE);
  cairo_font_options_t *o = cairo_font_options_create();
  cairo_font_options_set_antialias(o, CAIRO_ANTIALIAS_GRAY);
  cairo_font_options_set_hint_style(o, CAIRO_HINT_STYLE_NONE);
  cairo_font_options_set_hint_metrics(o, CAIRO_HINT_METRICS_OFF);
  pango_cairo_context_set_font_options(ctx, o);
  cairo_font_options_destroy(o);
}

// ---- UTF-16 (MoonBit's) to UTF-8 (Pango's), each UTF-8 byte's place in the UTF-16 kept ----

typedef struct {
  char *s;
  int n;        // bytes
  int *at;      // at[byte]: the UTF-16 index the byte's character starts at; at[n]: the UTF-16 length
} utf8_text;

static utf8_text to_utf8(const uint16_t *u, int len) {
  utf8_text t = {malloc((size_t)len * 3 + 1), 0, malloc(((size_t)len * 3 + 1) * sizeof(int))};
  for (int i = 0; i < len;) {
    int start = i;
    uint32_t c = u[i++];
    if (c >= 0xD800 && c < 0xDC00 && i < len && u[i] >= 0xDC00 && u[i] < 0xE000)
      c = 0x10000 + ((c - 0xD800) << 10) + (u[i++] - 0xDC00);
    else if (c >= 0xD800 && c < 0xE000)
      c = 0xFFFD;  // a lone surrogate
    char b[4];
    int k = g_unichar_to_utf8(c, b);
    for (int j = 0; j < k; j++) {
      t.s[t.n] = b[j];
      t.at[t.n++] = start;
    }
  }
  t.s[t.n] = 0;
  t.at[t.n] = len;
  return t;
}

static void utf8_free(utf8_text *t) {
  free(t->s);
  free(t->at);
}

// ---- faces given (mb_host_face_add, style.pion): fontconfig's application fonts, by the family their files make ----

#define MB_FACES 32
static struct {
  char family[128];
  int has;
  int no_lig;
} faces[MB_FACES];

static int face_id(int style) {
  int f = (style >> 8) & 31;
  if (f > 0) return faces[f].has ? f : 0;
  if (style & 2) return faces[3].has ? 3 : 0;
  if (style & 4) return 0;
  if ((style & 16) && faces[2].has) return 2;
  return faces[1].has ? 1 : 0;
}

#define MB_FACE_TRY 7
static int face_gen[MB_FACES];
static int keys_stale;  // the keys made before forgotten as the next frame starts (keys_sweep)
static void face_changed(int f) {
  // (Pango's font map made anew where there is one: before the first text (init) there is none yet, and the faces'
  // state alone changes, the map made with it as text first asks for it)
  if (fontmap && ctx) {
    pango_fc_font_map_config_changed(PANGO_FC_FONT_MAP(fontmap));
    g_object_unref(ctx);
    ctx = NULL;
    PangoFontMap *fm = fontmap;
    fontmap = NULL;
    init();
    g_object_unref(fm);
  }
  if (f >= MB_FACE_TRY && f < MB_FACES) {
    face_gen[f]++;
    return;
  }
  keys_stale = 1;
  generation++;
}

// The file at `path` (fontconfig reads it) made part of face `f`: its family's name kept.
static int face_take(int f, const char *path) {
  init();
  if (f <= 0 || f >= MB_FACES) return 0;
  int count = 0;
  FcPattern *p = FcFreeTypeQuery((const FcChar8 *)path, 0, NULL, &count);
  FcChar8 *family = NULL;
  int ok = p && FcPatternGetString(p, FC_FAMILY, 0, &family) == FcResultMatch && strlen((char *)family) < 128 &&
           FcConfigAppFontAddFile(FcConfigGetCurrent(), (const FcChar8 *)path);
  if (ok) {
    strcpy(faces[f].family, (char *)family);
    faces[f].has = 1;
  }
  if (p) FcPatternDestroy(p);
  if (ok) face_changed(f);
  return ok;
}

static char *utf8_of(moonbit_string_t s) {
  utf8_text t = to_utf8((const uint16_t *)s, Moonbit_array_length(s));
  free(t.at);
  return t.s;
}

int32_t mb_host_face_add(int32_t f, moonbit_string_t path, int32_t weight) {
  (void)weight;  // the files' own weights say which is which (a variable file: its named instances)
  char *p = utf8_of(path);
  int ok = face_take(f, p);
  free(p);
  return ok;
}

// The files fonts given as bytes were written to, removed as the run ends (atexit): not before, fontconfig and FreeType
// opening them again whenever they draw in them.
static char **font_files;
static int n_font_files;
static void font_files_remove(void) {
  for (int i = 0; i < n_font_files; i++) {
    g_unlink(font_files[i]);
    g_free(font_files[i]);
  }
  free(font_files);
  font_files = NULL;
  n_font_files = 0;
}

// A font as bytes: written to a file of this run's (fontconfig reads files), then as a file.
int32_t mb_host_face_add_bytes(int32_t f, moonbit_bytes_t data, int32_t weight) {
  (void)weight;
  static int n;
  if (!n) atexit(font_files_remove);
  char *dir = g_build_filename(g_get_user_runtime_dir(), "mbui-fonts", NULL);
  g_mkdir_with_parents(dir, 0700);
  char name[64];
  snprintf(name, sizeof name, "%d-%d.font", (int)getpid(), n++);
  char *path = g_build_filename(dir, name, NULL);
  int written = g_file_set_contents(path, (const char *)data, Moonbit_array_length(data), NULL);
  if (written) {
    font_files = realloc(font_files, sizeof(char *) * (size_t)(n_font_files + 1));
    font_files[n_font_files++] = g_strdup(path);
  }
  int ok = written && face_take(f, path);
  g_free(path);
  g_free(dir);
  return ok;
}

void mb_host_face_clear(int32_t f) {
  if (f <= 0 || f >= MB_FACES) return;
  faces[f].no_lig = 0;
  if (!faces[f].has) return;
  faces[f].has = 0;
  face_changed(f);
}

void mb_host_face_set_ligatures(int32_t f, int32_t on) {
  if (f <= 0 || f >= MB_FACES) return;
  int no_lig = on ? 0 : 1;
  if (faces[f].no_lig == no_lig) return;
  faces[f].no_lig = no_lig;
  face_changed(f);
}

void mb_host_set_host_autospace(int32_t on) { (void)on; }

static int family_installed(const char *name) {
  init();
  PangoFontFamily **fams = NULL;
  int n = 0, there = 0;
  pango_font_map_list_families(fontmap, &fams, &n);
  for (int i = 0; i < n && !there; i++) there = g_ascii_strcasecmp(pango_font_family_get_name(fams[i]), name) == 0;
  g_free(fams);
  return there;
}

int32_t mb_host_face_add_family(int32_t f, moonbit_string_t family) {
  char *name = utf8_of(family);
  int ok = f > 0 && f < MB_FACES && strlen(name) > 0 && strlen(name) < 128 && family_installed(name);
  if (ok) {
    strcpy(faces[f].family, name);
    faces[f].has = 1;
    face_changed(f);
  }
  free(name);
  return ok;
}

static int name_order(const void *a, const void *b) { return g_utf8_collate(*(char *const *)a, *(char *const *)b); }

static char *local_families_cache;

// The families installed here as a JSON array of their names, in the order of the user's language (cached once).
moonbit_string_t mb_host_local_font_families(void) {
  init();
  if (!local_families_cache) {
    PangoFontFamily **fams = NULL;
    int n = 0;
    pango_font_map_list_families(fontmap, &fams, &n);
    const char **names = calloc((size_t)(n ? n : 1), sizeof(char *));
    for (int i = 0; i < n; i++) names[i] = pango_font_family_get_name(fams[i]);
    qsort(names, (size_t)n, sizeof(char *), name_order);
    GString *out = g_string_new("[");
    for (int i = 0; i < n; i++) {
      if (i) g_string_append_c(out, ',');
      g_string_append_c(out, '"');
      for (const char *c = names[i]; *c; c++) {
        if (*c == '"' || *c == '\\') g_string_append_c(out, '\\');
        g_string_append_c(out, (unsigned char)*c < 0x20 ? ' ' : *c);
      }
      g_string_append_c(out, '"');
    }
    g_string_append_c(out, ']');
    free(names);
    g_free(fams);
    local_families_cache = g_string_free(out, FALSE);
  }
  glong len = 0;
  gunichar2 *u = g_utf8_to_utf16(local_families_cache, -1, NULL, &len, NULL);
  if (!u) len = 0;
  moonbit_string_t s = moonbit_make_string_raw((int32_t)len);
  if (u && len) memcpy(s, u, (size_t)len * 2);
  g_free(u);
  return s;
}

extern void mb_host_request_frame(void);

static char *local_font_info_cache;
static int local_font_info_started;

static void json_append_escaped(GString *out, const char *str) {
  g_string_append_c(out, '"');
  for (const char *c = str; *c; c++) {
    if (*c == '"' || *c == '\\') g_string_append_c(out, '\\');
    g_string_append_c(out, (unsigned char)*c < 0x20 ? ' ' : *c);
  }
  g_string_append_c(out, '"');
}

static gboolean local_font_info_wake(gpointer data) {
  (void)data;
  mb_host_request_frame();
  return G_SOURCE_REMOVE;
}

typedef struct {
  int mono;
  int serif;
  int cjk;
} LinuxFontMeta;

static gint ptr_str_order(gconstpointer a, gconstpointer b) {
  const char *sa = *(const char *const *)a;
  const char *sb = *(const char *const *)b;
  int c = g_ascii_strcasecmp(sa, sb);
  return c != 0 ? c : strcmp(sa, sb);
}

static void *local_font_info_worker(void *arg) {
  (void)arg;
  FcConfig *cfg = FcInitLoadConfigAndFonts();
  FcPattern *pat = FcPatternCreate();
  FcObjectSet *os = FcObjectSetBuild(FC_FAMILY, FC_LANG, FC_SPACING, NULL);
  FcFontSet *fs = cfg ? FcFontList(cfg, pat, os) : NULL;
  GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
  GPtrArray *order = g_ptr_array_new();
  if (fs) {
    for (int i = 0; i < fs->nfont; i++) {
      FcChar8 *fam = NULL;
      if (FcPatternGetString(fs->fonts[i], FC_FAMILY, 0, &fam) != FcResultMatch || !fam || !*fam) continue;
      const char *name = (const char *)fam;
      LinuxFontMeta *meta = (LinuxFontMeta *)g_hash_table_lookup(seen, name);
      if (!meta) {
        meta = g_new0(LinuxFontMeta, 1);
        meta->serif = (strstr(name, "Serif") || strstr(name, "serif") || strstr(name, "Song") ||
                       strstr(name, "Ming") || strstr(name, "Mincho") || strstr(name, "Georgia") ||
                       strstr(name, "Times"))
                          ? 1
                          : 0;
        char *key = g_strdup(name);
        g_hash_table_insert(seen, key, meta);
        g_ptr_array_add(order, key);
      }
      int spacing = 0;
      if (FcPatternGetInteger(fs->fonts[i], FC_SPACING, 0, &spacing) == FcResultMatch &&
          (spacing == FC_MONO || spacing == FC_DUAL)) {
        meta->mono = 1;
      }
      if (!meta->cjk) {
        FcLangSet *ls = NULL;
        if (FcPatternGetLangSet(fs->fonts[i], FC_LANG, 0, &ls) == FcResultMatch && ls) {
          if (FcLangSetHasLang(ls, (const FcChar8 *)"zh-cn") != FcLangDifferentLang ||
              FcLangSetHasLang(ls, (const FcChar8 *)"zh-tw") != FcLangDifferentLang ||
              FcLangSetHasLang(ls, (const FcChar8 *)"ja") != FcLangDifferentLang ||
              FcLangSetHasLang(ls, (const FcChar8 *)"ko") != FcLangDifferentLang) {
            meta->cjk = 1;
          }
        }
      }
    }
    FcFontSetDestroy(fs);
  }
  FcObjectSetDestroy(os);
  FcPatternDestroy(pat);
  if (cfg) FcConfigDestroy(cfg);
  g_ptr_array_sort(order, ptr_str_order);
  GString *out = g_string_new("[");
  for (guint i = 0; i < order->len; i++) {
    const char *name = (const char *)g_ptr_array_index(order, i);
    LinuxFontMeta *meta = (LinuxFontMeta *)g_hash_table_lookup(seen, name);
    if (out->len > 1) g_string_append_c(out, ',');
    g_string_append(out, "{\"name\":");
    json_append_escaped(out, name);
    g_string_append(out, ",\"localized\":");
    json_append_escaped(out, name);
    g_string_append_printf(out, ",\"mono\":%s,\"serif\":%s,\"cjk\":%s}",
                           meta->mono ? "true" : "false", meta->serif ? "true" : "false",
                           meta->cjk ? "true" : "false");
  }
  g_string_append_c(out, ']');
  g_ptr_array_free(order, TRUE);
  g_hash_table_destroy(seen);
  char *json = g_string_free(out, FALSE);
  __atomic_store_n(&local_font_info_cache, json, __ATOMIC_RELEASE);
  g_idle_add(local_font_info_wake, NULL);
  return NULL;
}

// Asynchronous cached metadata for locally installed font families (name, localized, mono, serif, cjk).
// Returns "" immediately on first call while a detached pthread performs a single FcFontList scan.
moonbit_string_t mb_host_local_font_info(void) {
  char *cached = __atomic_load_n(&local_font_info_cache, __ATOMIC_ACQUIRE);
  if (!cached) {
    if (__atomic_exchange_n(&local_font_info_started, 1, __ATOMIC_ACQ_REL) == 0) {
      pthread_t tid;
      if (pthread_create(&tid, NULL, local_font_info_worker, NULL) == 0) {
        pthread_detach(tid);
      } else {
        char *empty = g_strdup("[]");
        __atomic_store_n(&local_font_info_cache, empty, __ATOMIC_RELEASE);
        g_idle_add(local_font_info_wake, NULL);
        cached = empty;
      }
    }
    if (!cached) return moonbit_make_string_raw(0);
  }
  glong len = 0;
  gunichar2 *u = g_utf8_to_utf16(cached, -1, NULL, &len, NULL);
  if (!u) len = 0;
  moonbit_string_t s = moonbit_make_string_raw((int32_t)len);
  if (u && len) memcpy(s, u, (size_t)len * 2);
  g_free(u);
  return s;
}

// ---- a style's font and layouts ----

static PangoFontDescription *desc_for(double size, int weight, int style) {
  int face = face_id(style);
  PangoFontDescription *d = pango_font_description_new();
  const char *family = face ? faces[face].family : (style & 2) ? face_mono : (style & 4) ? SERIF : face_ui;
  pango_font_description_set_family(d, family);
  pango_font_description_set_weight(d, (PangoWeight)weight);
  pango_font_description_set_style(d, (style & 1) ? PANGO_STYLE_ITALIC : PANGO_STYLE_NORMAL);
  pango_font_description_set_absolute_size(d, size * PANGO_SCALE);
  return d;
}

// style & 8: no ligatures (words with letter spacing, each cluster spaced on its own); style & 32: digits all one
// width (style.pion style_tabular); style & 64: a CJK face's marks narrow among Latin letters (style_proportional);
// style & 128: fractions set diagonally (hostapi style_diagonal_fractions)
static PangoLayout *make_layout(const char *s, int n, double size, int weight, int style) {
  PangoLayout *l = pango_layout_new(ctx);
  PangoFontDescription *d = desc_for(size, weight, style);
  pango_layout_set_font_description(l, d);
  pango_font_description_free(d);
  int face = face_id(style);
  int no_lig = face > 0 && faces[face].no_lig;
  if ((style & (8 | 32 | 64 | 128)) || no_lig) {
    PangoAttrList *a = pango_attr_list_new();
    char f[64] = "";
    if (no_lig) strcat(f, "calt=0,liga=0,clig=0,");
    else if (style & 8) strcat(f, "liga=0,clig=0,");
    if (style & 32) strcat(f, "tnum=1,");
    if (style & 64) strcat(f, "pwid=1,");
    if (style & 128) strcat(f, "frac=1,");
    f[strlen(f) - 1] = 0;
    pango_attr_list_insert(a, pango_attr_font_features_new(f));
    pango_layout_set_attributes(l, a);
    pango_attr_list_unref(a);
  }
  pango_layout_set_text(l, s, n);
  return l;
}

static double metric(int v) { return v / (double)PANGO_SCALE; }

// The font's own line (ascent, descent, line height: out[0..2]) of description `d`.
static void own_metrics(PangoFontDescription *d, double size, double *out) {
  PangoFont *f = pango_context_load_font(ctx, d);
  PangoFontMetrics *m = f ? pango_font_get_metrics(f, NULL) : NULL;
  out[0] = m ? metric(pango_font_metrics_get_ascent(m)) : size * 0.93;
  out[1] = m ? metric(pango_font_metrics_get_descent(m)) : size * 0.24;
  out[2] = round(size * 1.42);
  if (m) pango_font_metrics_unref(m);
  if (f) g_object_unref(f);
}

void mb_host_font_metrics(double size, int32_t weight, int32_t style, double *out) {
  init();
  PangoFontDescription *d = desc_for(size, weight, style);
  own_metrics(d, size, out);
  // the face a Han ideograph falls back to: a line with Chinese in it is measured by the taller
  PangoFontset *fs = pango_context_load_fontset(ctx, d, pango_language_from_string("zh-cn"));
  PangoFont *han = fs ? pango_fontset_get_font(fs, 0x56FD) : NULL;
  PangoFontMetrics *hm = han ? pango_font_get_metrics(han, NULL) : NULL;
  out[3] = hm ? metric(pango_font_metrics_get_ascent(hm)) : out[0];
  out[4] = hm ? metric(pango_font_metrics_get_descent(hm)) : out[1];
  out[5] = 0;  // lines as asked, not on whole pixels
  if (hm) pango_font_metrics_unref(hm);
  if (han) g_object_unref(han);
  if (fs) g_object_unref(fs);
  pango_font_description_free(d);
}

// mb_host_font_metrics without the face Han falls back to (no zh-cn fontset loaded): its ascent and descent -1, asked
// of mb_host_font_metrics once Han is measured.
void mb_host_font_metrics_base(double size, int32_t weight, int32_t style, double *out) {
  init();
  PangoFontDescription *d = desc_for(size, weight, style);
  own_metrics(d, size, out);
  out[3] = -1.0;
  out[4] = -1.0;
  out[5] = 0;  // lines as asked, not on whole pixels
  pango_font_description_free(d);
}

// The font's cap height (how far over the baseline its capitals' flat tops stand), in points at this size: an H's ink
// top over its baseline, as Pango lays it out (a Pango font's metrics carry no cap height). -1 where it draws no H.
// Asked once a font by ui (text.pion's all_metrics keeps it).
double mb_host_font_cap_height(double size, int32_t weight, int32_t style) {
  init();
  PangoLayout *l = make_layout("H", 1, size, weight, style);
  PangoRectangle ink;
  pango_layout_get_extents(l, &ink, NULL);
  double cap = metric(pango_layout_get_baseline(l) - ink.y);
  g_object_unref(l);
  return ink.height > 0 && cap > 0 ? cap : -1.0;
}

// ---- the clusters' keys ----

static uint32_t hash(const uint16_t *s, int len, double size, int weight, int style, int fg) {
  uint32_t h = 2166136261u;
  for (int i = 0; i < len; i++) h = (h ^ s[i]) * 16777619u;
  h = (h ^ (uint32_t)(size * 64)) * 16777619u;
  h = (h ^ (uint32_t)style) * 16777619u;
  h = (h ^ (uint32_t)fg) * 16777619u;
  return (h ^ (uint32_t)weight) * 16777619u;
}

static int same(const glyph_entry *e, const uint16_t *s, int len, double size, int weight, int style, int fg) {
  return e->len == len && e->size == size && e->weight == weight && e->style == style && e->fg == fg &&
         memcmp(pool + e->off, s, (size_t)len * sizeof(uint16_t)) == 0;
}

static void table_put(int id) {
  glyph_entry *e = &entries[id];
  size_t i = hash(pool + e->off, e->len, e->size, e->weight, e->style, e->fg) & (table_cap - 1);
  while (table[i]) i = (i + 1) & (table_cap - 1);
  table[i] = id + 1;
}

static int intern(const uint16_t *s, int len, double size, int weight, int style) {
  int fg = face_gen[face_id(style)];
  if (table_cap) {
    size_t i = hash(s, len, size, weight, style, fg) & (table_cap - 1);
    for (; table[i]; i = (i + 1) & (table_cap - 1))
      if (same(&entries[table[i] - 1], s, len, size, weight, style, fg)) return table[i] - 1;
  }
  if (n_entries == cap_entries) {
    cap_entries = cap_entries ? cap_entries * 2 : 1024;
    entries = realloc(entries, sizeof(glyph_entry) * (size_t)cap_entries);
  }
  if (pool_len + (size_t)len > pool_cap) {
    pool_cap = (pool_len + len) * 2 + 4096;
    pool = realloc(pool, pool_cap * sizeof(uint16_t));
  }
  memcpy(pool + pool_len, s, (size_t)len * sizeof(uint16_t));
  int id = n_entries++;
  entries[id] = (glyph_entry){(int)pool_len, len, size, weight, style, fg, 0, 0, 0, 0, 0};
  pool_len += len;
  if ((size_t)n_entries * 2 > table_cap) {
    free(table);
    table_cap = table_cap ? table_cap * 2 : 4096;
    table = calloc(table_cap, sizeof(int));
    for (int j = 0; j < n_entries; j++) table_put(j);
  } else {
    table_put(id);
  }
  return id;
}

// ---- shaping: the layout's clusters in the text's order, each its bytes and its advance ----

typedef struct {
  int start, end;  // bytes
  double adv;
} cluster;

static int by_start(const void *a, const void *b) { return ((const cluster *)a)->start - ((const cluster *)b)->start; }

static cluster *cs;
static int n_cs, cs_cap;

// A run's clusters: its glyphs grouped by the character each began from (log_clusters; in a right-to-left run the
// glyphs go the other way), each as wide as its glyphs, as long as up to the next one's start (or the run's end).
static void run_clusters(PangoGlyphItem *run) {
  PangoItem *item = run->item;
  PangoGlyphString *g = run->glyphs;
  int first = n_cs;
  for (int i = 0; i < g->num_glyphs; i++) {
    int at = item->offset + g->log_clusters[i];
    int k = n_cs - 1;
    while (k >= first && cs[k].start != at) k--;
    if (k < first) {
      if (n_cs == cs_cap) {
        cs_cap = cs_cap ? cs_cap * 2 : 1024;
        cs = realloc(cs, sizeof *cs * (size_t)cs_cap);
      }
      cs[n_cs++] = (cluster){at, 0, 0};
      k = n_cs - 1;
    }
    cs[k].adv += metric(g->glyphs[i].geometry.width);
  }
  qsort(cs + first, (size_t)(n_cs - first), sizeof *cs, by_start);
  for (int k = first; k < n_cs; k++) cs[k].end = k + 1 < n_cs ? cs[k + 1].start : item->offset + item->length;
}

int32_t mb_host_shape(moonbit_string_t text, double size, int32_t weight, int32_t style, double *out) {
  init();
  int32_t len = Moonbit_array_length(text);
  int32_t cap = Moonbit_array_length(out) / 4;
  const uint16_t *s = (const uint16_t *)text;
  if (len == 0) return 0;
  utf8_text t = to_utf8(s, len);
  PangoLayout *l = make_layout(t.s, t.n, size, weight, style);
  n_cs = 0;
  for (GSList *line = pango_layout_get_lines_readonly(l); line; line = line->next)
    for (GSList *r = ((PangoLayoutLine *)line->data)->runs; r; r = r->next) run_clusters(r->data);
  g_object_unref(l);
  qsort(cs, (size_t)n_cs, sizeof *cs, by_start);
  // each cluster with its UTF-16 span from its bytes'; what lies in none (a line break, a control) as its own, 0 wide
  int32_t k = 0, pos = 0;
  for (int i = 0; i <= n_cs && k < cap; i++) {
    int from = i < n_cs ? t.at[cs[i].start] : len;
    while (pos < from && k < cap) {
      out[k * 4] = pos;
      out[k * 4 + 1] = 1;
      out[k * 4 + 2] = 0;
      out[k * 4 + 3] = -1;
      k++;
      pos++;
    }
    if (i == n_cs || k >= cap) break;
    int to = t.at[cs[i].end];
    if (to <= pos) continue;
    uint16_t c = s[pos];
    int blank = c == ' ' || c == '\t' || c == '\n' || c == '\r';
    out[k * 4] = pos;
    out[k * 4 + 1] = to - pos;
    out[k * 4 + 2] = c == '\n' || c == '\r' ? 0 : cs[i].adv < 0 ? 0 : cs[i].adv;
    out[k * 4 + 3] = blank ? -1 : intern(s + pos, to - pos, size, weight, style);
    k++;
    pos = to;
  }
  utf8_free(&t);
  return k;
}

// The key of a piece of text drawn whole (a word of a joining script): host_native.pion's text_key.
int32_t mb_host_text_key(moonbit_string_t text, double size, int32_t weight, int32_t style) {
  init();
  return intern((const uint16_t *)text, Moonbit_array_length(text), size, weight, style);
}

// The glyphs' keys and what each is of forgotten (the faces changed, or more than KEYS_MOST of them: each a cluster of a
// size, weight and style ever shaped, a run left open on changing text growing them without end), the generation moved
// on. Only where MoonBit reads the generation (text.pion text_arrive, as a frame starts: what it shaped is dropped as it
// sees it moved; faces.pion words_forgotten, what it shaped dropped just before), never where it may still draw by a key
// made before (a face given in a frame); a key past the table draws nothing (mb_host_glyph).
#define KEYS_MOST 65536
static void keys_sweep(void) {
  if (!keys_stale && n_entries <= KEYS_MOST) return;
  keys_stale = 0;
  n_entries = 0;
  pool_len = 0;
  if (cap_entries > 1024) {
    free(entries);
    entries = NULL;
    cap_entries = 0;
    free(pool);
    pool = NULL;
    pool_cap = 0;
  }
  free(table);
  table = NULL;
  table_cap = 0;
  free(held_px);
  held_px = NULL;
  held_key = -1;
  generation++;
}

int32_t mb_host_atlas_generation(void) {
  keys_sweep();
  return generation;
}

// What the atlases held is gone (linux_render.c: a context made anew, pages there was no memory for): every glyph
// drawn again.
void mb_text_atlas_lost(void) { generation++; }

int32_t mb_host_atlas_size(int32_t colour) { return mb_render_atlas_side(colour); }

// A glyph its queue had no memory for (mb_host_glyph_put): what the app placed there holds nothing. The generation
// moves on, so every glyph is drawn and put again, this one with them, and a frame is asked for to do it, so words
// that stand still are drawn whole again too. Asked once however many are refused in a frame, and not again while no
// frame has gone by with none refused: where the frame drawn to put them back is refused too, it asks nothing more
// (as words the atlas has no room for: text.pion's none_short), their glyphs put back by the next frame something
// else asks for.
// Kept for each window (mb_text_window): the one whose frame is drawn.
static mb_text_refusals own_refusals;
static mb_text_refusals *refusals = &own_refusals;
void mb_text_window(mb_text_refusals *r) { refusals = r ? r : &own_refusals; }
static void put_refused(void) {
  generation++;
  refusals->in_frame++;
  if (refusals->asked) return;
  refusals->asked = 1;
  mb_host_request_frame();
}
// A frame of a window begins (mb_text_set_scale, as the host draws each): one of its before it with none refused ends
// what was asked for them.
static void frame_begins(void) {
  if (!refusals->in_frame) refusals->asked = 0;
  refusals->in_frame = 0;
}

void mb_text_set_scale(double scale) {
  frame_begins();
  if (scale == text_scale) return;
  text_scale = scale;
  generation++;
}

// ---- a cluster drawn: in white, a pixel round its ink, its picture held for mb_host_glyph_put ----

// A glyph key's horizontal quarter-pixel phase (bits 26..27: text.pion glyph_col_sub), in pixels: how far right of the
// whole pixel column its quad is put on a glyph at it is drawn (win_text.cpp's, the same).
static double sub_dx(int sub) {
  switch (sub) {
    case 1: return 0.25;
    case 2: return -0.50;
    case 3: return -0.25;
    default: return 0.0;
  }
}

// Glyph `full_key` (its cluster's key and its phase) drawn, its ink moved right by its phase and the picture's edges on
// whole pixels round it so moved.
static void rasterize(int full_key) {
  int key = full_key & 0x03FFFFFF;
  int sub = (full_key >> 26) & 7;
  double dx_px = sub < 4 ? sub_dx(sub) : 0.0;
  glyph_entry *e = &entries[key];
  free(held_px);
  held_px = NULL;
  held_key = -1;
  e->w = e->h = 0;
  utf8_text t = to_utf8(pool + e->off, e->len);
  PangoLayout *l = make_layout(t.s, t.n, e->size, e->weight, e->style);
  utf8_free(&t);
  PangoRectangle ink, logical;
  pango_layout_get_extents(l, &ink, &logical);
  double base = metric(pango_layout_get_baseline(l));
  double x0 = metric(ink.x), y0 = metric(ink.y), x1 = metric(ink.x + ink.width), y1 = metric(ink.y + ink.height);
  if (ink.width <= 0 || ink.height <= 0) {
    x0 = 0, y0 = 0, x1 = metric(logical.width), y1 = metric(logical.height);
  }
  double sc = text_scale;
  // the picture's edges on whole pixels from the baseline, a pixel of room round it: the baseline then falls on a pixel
  // row of every glyph's picture, so glyphs on the same rounded baseline line up
  int px0 = (int)floor(x0 * sc + dx_px) - 1, px1 = (int)ceil(x1 * sc + dx_px) + 1;
  int py0 = (int)floor((y0 - base) * sc) - 1, py1 = (int)ceil((y1 - base) * sc) + 1;
  int pw = px1 - px0, ph = py1 - py0;
  if (pw <= 0 || ph <= 0 || pw > MAX_PX || ph > MAX_PX) {
    g_object_unref(l);
    return;
  }
  cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph);
  cairo_t *cr = cairo_create(surf);
  // (the context's options, no hinting and the pen where it is, on what draws too)
  cairo_set_font_options(cr, pango_cairo_context_get_font_options(ctx));
  cairo_translate(cr, -px0 + dx_px, -py0);
  cairo_scale(cr, sc, sc);
  cairo_move_to(cr, 0, -base);
  cairo_set_source_rgb(cr, 1, 1, 1);
  pango_cairo_show_layout(cr, l);
  cairo_destroy(cr);
  cairo_surface_flush(surf);
  const uint8_t *src = cairo_image_surface_get_data(surf);
  int stride = cairo_image_surface_get_stride(surf);
  // a colour glyph's (an emoji's): drawn in white, a mask's pixel has its colour equal to its cover; an emoji's does
  // not
  int colour = 0;
  for (int y = 0; y < ph && !colour; y++) {
    const uint32_t *p = (const uint32_t *)(src + (size_t)y * stride);
    for (int x = 0; x < pw; x++) {
      uint32_t v = p[x];
      int a = v >> 24, r = (v >> 16) & 255, g = (v >> 8) & 255, b = v & 255;
      if (a > 64 && (r + 32 < a || g + 32 < a || b + 32 < a)) {
        colour = 1;
        break;
      }
    }
  }
  uint8_t *px = malloc((size_t)pw * ph * (colour ? 4 : 1));
  for (int y = 0; y < ph; y++) {
    const uint32_t *p = (const uint32_t *)(src + (size_t)y * stride);
    for (int x = 0; x < pw; x++) {
      uint32_t v = p[x];
      if (colour) {
        uint8_t *d = px + ((size_t)y * pw + x) * 4;
        d[0] = (v >> 16) & 255;
        d[1] = (v >> 8) & 255;
        d[2] = v & 255;
        d[3] = v >> 24;
      } else {
        px[(size_t)y * pw + x] = v >> 24;
      }
    }
  }
  cairo_surface_destroy(surf);
  g_object_unref(l);
  // (trimmed to its ink, a pixel of room round it: glyph_trim.h; none where it has no ink)
  int cut_x, cut_y;
  if (!mb_glyph_trim(&px, &pw, &ph, colour ? 4 : 1, colour ? 3 : 0, MAX_PX, &cut_x, &cut_y)) {
    free(px);
    return;
  }
  px0 += cut_x;
  py0 += cut_y;
  held_key = full_key;
  held_w = pw;
  held_h = ph;
  held_colour = colour;
  held_px = px;
  e->w = pw / sc;
  e->h = ph / sc;
  e->ox = px0 / sc;
  e->oy = py0 / sc;
  e->color = colour;
}

// (a glyph drawn as it is first asked for: nothing ahead)
void mb_host_glyphs_ahead(int32_t *keys, int32_t n) {
  (void)keys;
  (void)n;
}

void mb_host_glyph(int32_t key, double *out) {
  int base = key >= 0 ? (key & 0x03FFFFFF) : key;
  if (base < 0 || base >= n_entries) {
    for (int i = 0; i < 7; i++) out[i] = 0;
    return;
  }
  rasterize(key);
  glyph_entry *e = &entries[base];
  out[0] = 0;
  out[1] = 0;
  out[2] = e->w;
  out[3] = e->h;
  out[4] = e->ox;
  out[5] = e->oy;
  out[6] = e->color;
}

// The glyph drawn last put in its atlas, its top left at x, y (a colour glyph's x MB_ATLAS_COLOR_U past its place).
void mb_host_glyph_put(int32_t key, int32_t x, int32_t y) {
  if (key != held_key || !held_px) return;
  int ok = held_colour ? mb_atlas_put(1, x - MB_ATLAS_COLOR_U, y, held_w, held_h, held_px)
                       : mb_atlas_put(0, x, y, held_w, held_h, held_px);
  // (no memory to queue it: what the app placed there holds nothing; the generation moved on, so every glyph is
  // drawn and put again as the next frame begins, this one with them, not left drawn from an empty place)
  if (!ok) put_refused();
  free(held_px);
  held_px = NULL;
  held_key = -1;
}

// The picture of the glyph drawn last, as mb_host_glyph_put would put it, copied out as RGBA (a mask's colour its
// cover): what words' halo is blurred from (packages/ui/src/halo.pion). 1 when given.
int32_t mb_host_glyph_picture(int32_t key, moonbit_bytes_t out) {
  if (key != held_key || !held_px) return 0;
  size_t n = (size_t)held_w * held_h;
  if ((size_t)Moonbit_array_length(out) < n * 4) return 0;
  if (held_colour) {
    memcpy(out, held_px, n * 4);
  } else {
    for (size_t i = 0; i < n; i++) out[i * 4] = out[i * 4 + 1] = out[i * 4 + 2] = out[i * 4 + 3] = held_px[i];
  }
  return 1;
}

// (linux_render.c) the pages the words' atlas has for what is put from now on (its PAGES ops, in order)
int32_t mb_host_atlas_pages_now(int32_t colour);

// Cover made by MoonBit (a halo: a byte a pixel, A8) put in the words' atlas, its top left at x, y (y down the pages,
// a page's side each, as a glyph's), in order with the glyphs put before it. 1 when put; 0, nothing put, where it is
// outside the pages the atlas has, its bytes are short, or there is no memory to queue it (worth asking again).
int32_t mb_host_atlas_put(int32_t x, int32_t y, int32_t w, int32_t h, moonbit_bytes_t px) {
  int side = mb_host_atlas_size(0);
  // (each bound taken apart before any sum, so a place or size near INT_MAX is refused, never wrapped round)
  if (side <= 0 || w <= 0 || h <= 0 || w > side || h > side || x < 0 || y < 0) return 0;
  int page = y / side, ly = y - page * side;
  if (page >= mb_host_atlas_pages_now(0) || x > side - w || ly > side - h) return 0;
  if ((size_t)Moonbit_array_length(px) < (size_t)w * h) return 0;
  return mb_atlas_put(0, x, y, w, h, px) ? 1 : 0;
}

// ---------------------------------------------------------------------------
// The platform's own drawing of a line (textref_native.pion, for src/textdiff): Pango's layout with its default features
// and the fonts above, drawn by cairo with the settings above, at the places mbui draws the same words.

static cairo_surface_t *ref_surf;
static cairo_t *ref_cr;

static void ref_path(moonbit_string_t name, char *out, size_t cap) {
  const char *dir = getenv("MBUI_SHOT_DIR");
  char *n = utf8_of(name);
  snprintf(out, cap, "%s/%s.png", dir ? dir : ".", n);
  free(n);
}

static void rgb(cairo_t *cr, int c) {
  cairo_set_source_rgb(cr, ((c >> 16) & 255) / 255.0, ((c >> 8) & 255) / 255.0, (c & 255) / 255.0);
}

void mb_host_ref_begin(double w, double h, double scale, int32_t bg) {
  init();
  if (ref_cr) cairo_destroy(ref_cr);
  if (ref_surf) cairo_surface_destroy(ref_surf);
  ref_surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, (int)floor(w * scale + 0.5), (int)floor(h * scale + 0.5));
  ref_cr = cairo_create(ref_surf);
  rgb(ref_cr, bg);
  cairo_paint(ref_cr);
  cairo_scale(ref_cr, scale, scale);
}

void mb_host_ref_text(moonbit_string_t text, double size, int32_t weight, int32_t style, double x, double base,
                      int32_t color, double *out) {
  for (int i = 0; i < 5; i++) out[i] = 0;
  if (!ref_cr) return;
  utf8_text t = to_utf8((const uint16_t *)text, Moonbit_array_length(text));
  PangoLayout *l = make_layout(t.s, t.n, size, weight, style);
  utf8_free(&t);
  PangoRectangle logical;
  pango_layout_get_extents(l, NULL, &logical);
  rgb(ref_cr, color);
  cairo_move_to(ref_cr, x, base - metric(pango_layout_get_baseline(l)));
  pango_cairo_show_layout(ref_cr, l);
  out[0] = metric(logical.width);
  g_object_unref(l);
}

int32_t mb_host_ref_end(moonbit_string_t name) {
  if (!ref_cr) return 0;
  char path[1024];
  ref_path(name, path, sizeof path);
  cairo_surface_flush(ref_surf);
  int ok = cairo_surface_write_to_png(ref_surf, path) == CAIRO_STATUS_SUCCESS;
  cairo_destroy(ref_cr);
  cairo_surface_destroy(ref_surf);
  ref_cr = NULL;
  ref_surf = NULL;
  return ok;
}

int32_t mb_host_ref_frame(moonbit_string_t name) {
  char path[1024];
  ref_path(name, path, sizeof path);
  return mb_render_snapshot(path);
}


// Text shaped off the UI thread (hostapi::shape_detached): not on this host yet (shaped on the UI thread alone).
int32_t mb_host_shape_detached_able(void) { return 0; }
int32_t mb_host_shape_detached(moonbit_string_t text, double size, int32_t weight, int32_t style, double *out,
                               int32_t out_cap, int32_t expected_gen) {
  (void)text;
  (void)size;
  (void)weight;
  (void)style;
  (void)out;
  (void)out_cap;
  (void)expected_gen;
  return -1;
}
