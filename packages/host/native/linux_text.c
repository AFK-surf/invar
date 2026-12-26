// Text on Linux: Pango shapes it into clusters with their advances (HarfBuzz, the fonts fontconfig finds: Han, kana and
// CJK punctuation in the simplified Chinese faces first, the language being zh-cn; Noto Color Emoji's colour glyphs),
// and cairo draws each cluster, as it is first asked for, into a picture the atlas takes (the app says where: hostapi's
// atlas.pion). Unhinted, positions not rounded to pixels, plain coverage: as Core Text and DirectWrite draw them for the
// other hosts. The words' face is the system's (GTK's gtk-font-name, told by linux_app.c), else fontconfig's
// sans-serif.
//
// Text is shaped on the frames' thread (mb_host_shape) and, for paragraphs laid out ahead (ui::RichPrewarmer), on any
// other (mb_host_shape_detached): the same steps in a Pango context of the thread's own, keyed in the one table of
// glyph keys every thread shares, to the bit the same clusters, advances and keys.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE  // (glibc's writer-first rwlock: fc_lock)
#endif
#include <cairo.h>
#include <cairo-ft.h>
#include "glyph_trim.h"
#include "invar_env.h"
#include <fontconfig/fontconfig.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <hb-ot.h>
#include <hb.h>
#include <limits.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <pango/pangofc-font.h>
#include <pango/pangofc-fontmap.h>
#include <pango/pangoft2.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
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
  int off, len;  // the cluster's text in the pool's pages (pool_at), or (past POOL_PAGE_SIZE) in `big`: entry_text
  uint16_t *big;  // (a text longer than a pool page: its own, let go of by keys_sweep with the entry's page)
  double size;
  int weight;
  int style;  // 1 italic, 2 the code face, … (style.pion)
  int fg;     // per-slot face generation (for preview slots >= MB_FACE_TRY)
  double w, h, ox, oy;  // (the frames' thread's alone, as it draws the glyph: rasterize)
  int color;
} glyph_entry;

static PangoFontMap *fontmap;  // (the frames' thread's; a thread shaping off it has its own: linux_shape_ctx)
static PangoContext *ctx;
static double text_scale = 1;

// ---- what the frames' thread shares with the threads shaping off it (mb_host_shape_detached) ----
//
// The glyph keys' entries and their texts are kept in fixed pages (KEY_PAGE_SIZE entries, POOL_PAGE_SIZE UTF-16 units
// each, at most KEY_PAGES / POOL_PAGES of them: KEYS_CAP keys, past which none is made), a page never moved once made:
// the frames' thread reads an entry below n_entries (and its text) with no lock while another thread makes one, the
// entry and its text written before n_entries is moved past it (release).
//
// key_lock holds the keys' dictionary (table), the making of an entry, its text and their pages, keys_sweep's letting
// go of them all, and what the faces are (faces[], face_gen[], family_ui, face_ui, face_mono, keys_stale): never held
// round Pango, fontconfig or cairo. The pages are let go of only on the frames' thread (keys_sweep), outside the lock:
// a thread shaping off it reads them (same, table_put) only under key_lock, and keeps no more than integer keys after.
//
// fc_lock holds fontconfig's current configuration: written by face_take alone (file_called's rule, then
// FcConfigAppFontAddFile; the frames' thread), read by a thread shaping off it round all it asks Pango and fontconfig;
// never taken with key_lock held, and key_lock never taken with it held. (The frames' thread is the only writer, so it
// asks Pango with no lock.)
#define KEY_PAGE_SHIFT 10
#define KEY_PAGE_SIZE (1 << KEY_PAGE_SHIFT)
#define KEY_PAGES 256
#define KEYS_CAP (KEY_PAGE_SIZE * KEY_PAGES)
#define POOL_PAGE_SHIFT 16
#define POOL_PAGE_SIZE (1 << POOL_PAGE_SHIFT)
#define POOL_PAGES 256
static pthread_mutex_t key_lock = PTHREAD_MUTEX_INITIALIZER;
#ifdef PTHREAD_RWLOCK_WRITER_NONRECURSIVE_INITIALIZER_NP
// (writer first: the frames' thread adding a font is never kept waiting by a stream of shapes off it)
static pthread_rwlock_t fc_lock = PTHREAD_RWLOCK_WRITER_NONRECURSIVE_INITIALIZER_NP;
#else
static pthread_rwlock_t fc_lock = PTHREAD_RWLOCK_INITIALIZER;
#endif
static glyph_entry *entries_pages[KEY_PAGES];
static uint16_t *pool_pages[POOL_PAGES];
static _Atomic int n_entries;
static size_t pool_len;  // (key_lock) where the next text goes, across the pages (pool_at)
static size_t big_used;  // (key_lock) the units of the texts kept on their own (glyph_entry.big)
// (any thread's) pool_len + big_used as last said, and whether a key could not be made for want of room (KEYS_CAP, the pool's
// pages): keys_sweep lets every key go as the next frame starts past half the pool, or once one could not be made
static _Atomic size_t pool_used;
static _Atomic int keys_full;
static int *table;       // (key_lock) open addressing: entry index + 1, 0 is empty
static size_t table_cap;
// (the frames' thread's) the generation; (any thread's) published_gen, the same, moved on with it wherever it moves;
// sweep_epoch moves on as keys_sweep lets every key go, face_epoch as any face (or the words' family) changes
static int generation;
static _Atomic int32_t published_gen;
static _Atomic int sweep_epoch;
static _Atomic int face_epoch;

static inline void gen_moved(void) {
  generation++;
  atomic_store_explicit(&published_gen, generation, memory_order_release);
}

// (the frames' thread's, with no lock; another's under key_lock) the keys made so far, and entry / text at `k`
static inline int entries_n(void) { return atomic_load_explicit(&n_entries, memory_order_acquire); }
static inline glyph_entry *entry_at(int k) { return &entries_pages[k >> KEY_PAGE_SHIFT][k & (KEY_PAGE_SIZE - 1)]; }
static inline uint16_t *pool_at(int off) { return &pool_pages[off >> POOL_PAGE_SHIFT][off & (POOL_PAGE_SIZE - 1)]; }
static inline const uint16_t *entry_text(const glyph_entry *e) { return e->big ? e->big : pool_at(e->off); }
// the glyph drawn last (mb_host_glyph), its picture until it is put in its atlas (mb_host_glyph_put)
static int held_key = -1, held_w, held_h, held_colour;
static uint8_t *held_px;

void mb_text_set_family(const char *family) {
  if (!family || !*family || strlen(family) >= sizeof family_ui) return;
  pthread_mutex_lock(&key_lock);
  strcpy(family_ui, family);
  face_ui[0] = 0;
  atomic_fetch_add_explicit(&face_epoch, 1, memory_order_release);
  gen_moved();
  pthread_mutex_unlock(&key_lock);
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

// A Pango context of map `fm` as every thread's is set: zh-cn, positions not rounded, plain coverage, unhinted.
static PangoContext *context_new(PangoFontMap *fm) {
  PangoContext *c = pango_font_map_create_context(fm);
  pango_context_set_language(c, pango_language_from_string("zh-cn"));
  pango_context_set_round_glyph_positions(c, FALSE);
  cairo_font_options_t *o = cairo_font_options_create();
  cairo_font_options_set_antialias(o, CAIRO_ANTIALIAS_GRAY);
  cairo_font_options_set_hint_style(o, CAIRO_HINT_STYLE_NONE);
  cairo_font_options_set_hint_metrics(o, CAIRO_HINT_METRICS_OFF);
  pango_cairo_context_set_font_options(c, o);
  cairo_font_options_destroy(o);
  return c;
}

// (the frames' thread's) the words' and the code's Latin faces asked of fontconfig (outside key_lock) and kept (in
// it: a thread shaping off this one reads them there)
static void latin_faces(void) {
  if (face_ui[0] && face_mono[0]) return;
  char ui[128] = "", mono[128] = "";
  if (!face_ui[0]) latin_family(family_ui, ui, sizeof ui);
  if (!face_mono[0]) latin_family(MONO, mono, sizeof mono);
  pthread_mutex_lock(&key_lock);
  if (ui[0]) strcpy(face_ui, ui);
  if (mono[0]) strcpy(face_mono, mono);
  pthread_mutex_unlock(&key_lock);
}

// (the frames' thread's) those faces, and the Pango map and context made where there are none: before the first text,
// and after a font was added (face_take)
static void init(void) {
  latin_faces();
  if (ctx) return;
  fontmap = pango_cairo_font_map_new();
  ctx = context_new(fontmap);
}

// ---- UTF-16 (MoonBit's) to UTF-8 (Pango's), each UTF-8 byte's place in the UTF-16 kept ----

typedef struct {
  char *s;
  int n;        // bytes
  int *at;      // at[byte]: the UTF-16 index the byte's character starts at; at[n]: the UTF-16 length
} utf8_text;

// (t.s NULL where there is no memory for it)
static utf8_text to_utf8(const uint16_t *u, int len) {
  utf8_text t = {malloc((size_t)len * 3 + 1), 0, malloc(((size_t)len * 3 + 1) * sizeof(int))};
  if (!t.s || !t.at) {
    free(t.s);
    free(t.at);
    return (utf8_text){NULL, 0, NULL};
  }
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

// ---- faces given (mb_host_face_add, style.pion): fontconfig's application fonts, by a name of the face's own ----

#define MB_FACES 32
typedef struct {
  char *path;
  char *family;
} FaceSlotFile;

// (`family`: what Pango is asked for the face by; `files`: what its files call their family (face_take), the shortest of
// them (a cut's name is its family's with its own after it), "" where it is a family installed here; `fallback`: the
// face it falls back to for a character it has none of, mb_host_face_set_fallback; 0 none)
static struct {
  char family[128];
  char files[128];
  int has;
  int no_lig;
  int feat_set;
  char *feat_spec;
  int fallback;
  FaceSlotFile *slot_files;
  size_t slot_files_n, slot_files_cap;
} faces[MB_FACES];

static void face_slot_clear_files(int f) {
  for (size_t i = 0; i < faces[f].slot_files_n; i++) {
    g_free(faces[f].slot_files[i].path);
    g_free(faces[f].slot_files[i].family);
  }
  faces[f].slot_files_n = 0;
}

static int face_slot_has_file(int f, const char *path, const char *family) {
  for (size_t i = 0; i < faces[f].slot_files_n; i++) {
    if (strcmp(faces[f].slot_files[i].path, path) == 0 && strcmp(faces[f].slot_files[i].family, family) == 0)
      return 1;
  }
  return 0;
}

static void face_slot_add_file(int f, const char *path, const char *family) {
  if (face_slot_has_file(f, path, family)) return;
  if (faces[f].slot_files_n == faces[f].slot_files_cap) {
    size_t cap = faces[f].slot_files_cap ? faces[f].slot_files_cap * 2 : 4;
    FaceSlotFile *grown = (FaceSlotFile *)realloc(faces[f].slot_files, cap * sizeof *grown);
    if (!grown) return;
    faces[f].slot_files = grown;
    faces[f].slot_files_cap = cap;
  }
  faces[f].slot_files[faces[f].slot_files_n++] = (FaceSlotFile){g_strdup(path), g_strdup(family)};
}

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
// A face changed: said under key_lock with the change, so a thread shaping off the frames' one sees it as it next
// makes a key (face_epoch) and makes none in the faces it began with (a face tried, f >= MB_FACE_TRY: its keys made
// anew with its face_gen; any other: the generation moved on, every key let go as the next frame starts).
// What falls back to `f` (mb_host_face_set_fallback) changes with it: a face tried out, its keys made anew; any
// other, as a change of every face.
static void face_changed_locked(int f) {
  atomic_fetch_add_explicit(&face_epoch, 1, memory_order_release);
  int whole = !(f >= MB_FACE_TRY && f < MB_FACES);
  if (f > 0 && f < MB_FACES) {
    for (int s = 1; s < MB_FACES; s++) {
      if (s == f || faces[s].fallback != f) continue;
      if (s < MB_FACE_TRY) whole = 1;
      else face_gen[s]++;
    }
  }
  if (!whole) {
    face_gen[f]++;
    return;
  }
  if (f >= MB_FACE_TRY && f < MB_FACES) face_gen[f]++;
  keys_stale = 1;
  gen_moved();
}

// (the frames' thread's) frees the font maps let go of (`gone`, a GSList **) that no one else holds, and says whether one
// is left. Pango's own thread holds a map for each font set it still looks up. Were that thread the last to hold it, the
// map's fonts would close cairo's faces there (shape_font_map_new); were the map closed meanwhile
// (pango_fc_font_map_shutdown), both threads would go through one table of Pango's at once.
static gboolean fontmaps_free(gpointer gone) {
  for (GSList **at = gone; *at;) {
    GObject *map = (*at)->data;
    if (g_atomic_int_get(&map->ref_count) > 1) {
      at = &(*at)->next;
      continue;
    }
    *at = g_slist_delete_link(*at, *at);
    g_object_unref(map);
  }
  return *(GSList **)gone != NULL;
}

// The frames' thread's Pango map and context let go of, a font added to fontconfig's configuration: a map keeps the
// list of the fonts there were as it was first asked. The next is made as text is next asked for (init), one for
// however many were added. (What else a face changes, a map is only asked for: its family, the one fallen back to, the
// features.)
//
// A timer frees it, between two frames. Where no loop is turned, in a program that draws pictures and has no window, each
// is freed as the next is let go of, and the last stays.
static void fontmap_let_go(void) {
  static GSList *gone;
  g_clear_object(&ctx);
  if (!fontmap) return;
  fontmaps_free(&gone);
  gone = g_slist_prepend(gone, fontmap);
  fontmap = NULL;
  g_source_remove_by_user_data(&gone);
  g_timeout_add(100, fontmaps_free, &gone);
}

// The faces of family `family` in the file at `path` called `name` too, after the names the file gives them, as
// fontconfig comes to read it. Said to the configuration as a rule on what it scans: the patterns of a font set are
// fontconfig's own, not to be written to. (It promises nothing of a rule told once its fonts are read;
// faces_of_one_name holds it to what it does.) The name the file was called by as it was read before (FACE_NAME) is
// taken from it first, so one given again goes by its newest alone (never the only name it has: Pango does not bear a
// font of none); the rules themselves add up, two with each file given, and every reading goes through them all. Where
// a rule takes no hold (a path XML has no letter for) the file goes by the name it gives alone, which is asked for too
// (pick_face).
#define FACE_NAME "invar-face-"
typedef struct {
  char *path;
  char *family;
  char *last_name;
} FaceRule;
static FaceRule *face_rules;
static size_t face_rules_n, face_rules_cap, face_rules_added;

typedef struct {
  char *name;
  FaceSlotFile *files;
  size_t n;
} FaceGroup;
static FaceGroup *face_groups;
static size_t face_groups_n, face_groups_cap;

static int face_file_cmp(const void *a, const void *b) {
  const FaceSlotFile *fa = (const FaceSlotFile *)a, *fb = (const FaceSlotFile *)b;
  int c = strcmp(fa->path, fb->path);
  return c != 0 ? c : strcmp(fa->family, fb->family);
}

static int face_set_eq(const FaceSlotFile *a, size_t na, const FaceSlotFile *b, size_t nb) {
  if (na != nb) return 0;
  for (size_t i = 0; i < na; i++) {
    if (strcmp(a[i].path, b[i].path) != 0 || strcmp(a[i].family, b[i].family) != 0) return 0;
  }
  return 1;
}

static void face_set_free(FaceSlotFile *s, size_t n) {
  for (size_t i = 0; i < n; i++) {
    g_free(s[i].path);
    g_free(s[i].family);
  }
  free(s);
}

static FaceSlotFile *face_set_build(const FaceSlotFile *base, size_t base_n, const char *path, const char *family,
                                    size_t *out_n) {
  FaceSlotFile *s = (FaceSlotFile *)malloc((base_n + 1) * sizeof *s);
  if (!s) return NULL;
  size_t n = 0;
  for (size_t i = 0; i < base_n; i++) s[n++] = (FaceSlotFile){g_strdup(base[i].path), g_strdup(base[i].family)};
  s[n++] = (FaceSlotFile){g_strdup(path), g_strdup(family)};
  qsort(s, n, sizeof *s, face_file_cmp);
  size_t w = 0;
  for (size_t i = 0; i < n; i++) {
    if (w > 0 && strcmp(s[w - 1].path, s[i].path) == 0 && strcmp(s[w - 1].family, s[i].family) == 0) {
      g_free(s[i].path);
      g_free(s[i].family);
    } else {
      s[w++] = s[i];
    }
  }
  *out_n = w;
  return s;
}

static FaceGroup *face_group_find_set(const FaceSlotFile *s, size_t n) {
  for (size_t i = 0; i < face_groups_n; i++) {
    if (face_set_eq(face_groups[i].files, face_groups[i].n, s, n)) return &face_groups[i];
  }
  return NULL;
}

static FaceGroup *face_group_find_name(const char *name) {
  for (size_t i = 0; i < face_groups_n; i++) {
    if (strcmp(face_groups[i].name, name) == 0) return &face_groups[i];
  }
  return NULL;
}

static FaceRule *face_rule_get_or_add(const char *path, const char *family) {
  for (size_t i = 0; i < face_rules_n; i++) {
    if (strcmp(face_rules[i].path, path) == 0 && strcmp(face_rules[i].family, family) == 0) return &face_rules[i];
  }
  if (face_rules_n == face_rules_cap) {
    size_t cap = face_rules_cap ? face_rules_cap * 2 : 16;
    FaceRule *grown = (FaceRule *)realloc(face_rules, cap * sizeof *grown);
    if (!grown) return NULL;
    face_rules = grown;
    face_rules_cap = cap;
  }
  face_rules[face_rules_n] = (FaceRule){g_strdup(path), g_strdup(family), NULL};
  return &face_rules[face_rules_n++];
}

static int app_font_has(FcConfig *cfg, const char *path, const char *family, const char *name) {
  FcFontSet *fs = FcConfigGetFonts(cfg, FcSetApplication);
  if (!fs) return 0;
  for (int k = 0; k < fs->nfont; k++) {
    FcChar8 *fp = NULL;
    if (FcPatternGetString(fs->fonts[k], FC_FILE, 0, &fp) != FcResultMatch) continue;
    if (strcmp((const char *)fp, path) != 0) continue;
    int has_fam = 0, has_name = 0;
    FcChar8 *fam = NULL;
    for (int v = 0; FcPatternGetString(fs->fonts[k], FC_FAMILY, v, &fam) == FcResultMatch; v++) {
      if (strcmp((const char *)fam, family) == 0) has_fam = 1;
      if (strcmp((const char *)fam, name) == 0) has_name = 1;
    }
    if (has_fam && has_name) return 1;
  }
  return 0;
}

static void file_called(const char *path, const char *family, const char *name) {
  FaceRule *r = face_rule_get_or_add(path, family);
  if (r) {
    if (r->last_name && strcmp(r->last_name, name) == 0) return;
    g_free(r->last_name);
    r->last_name = g_strdup(name);
  }
  face_rules_added++;
  char *file = g_markup_escape_text(path, -1), *own = g_markup_escape_text(family, -1);
  char *rule = g_strdup_printf(
      "<?xml version=\"1.0\"?><!DOCTYPE fontconfig SYSTEM \"urn:fontconfig:fonts.dtd\"><fontconfig>"
      "<match target=\"scan\"><test name=\"file\"><string>%s</string></test>"
      "<test name=\"family\" compare=\"contains\"><string>" FACE_NAME "</string></test>"
      "<test name=\"family\" compare=\"not_contains\"><string>" FACE_NAME "</string></test>"
      "<edit name=\"family\" mode=\"delete\"/></match>"
      "<match target=\"scan\"><test name=\"file\"><string>%s</string></test>"
      "<test name=\"family\"><string>%s</string></test>"
      "<edit name=\"family\" mode=\"append_last\"><string>%s</string></edit></match></fontconfig>",
      file, file, own, name);
  FcConfigParseAndLoadFromMemory(FcConfigGetCurrent(), (const FcChar8 *)rule, FcFalse);
  g_free(rule);
  g_free(own);
  g_free(file);
}

static int face_register_locked(FcConfig *cfg, const char *path, const char *family, const char *name) {
  if (app_font_has(cfg, path, family, name)) return 1;
  file_called(path, family, name);
  return FcConfigAppFontAddFile(cfg, (const FcChar8 *)path) ? 1 : 0;
}

// The file at `path` (fontconfig reads it) made part of face `f`. Pango and fontconfig know a face by its family's name
// alone, and the files of two faces may well give one name (two cuts of one family), or the name of a family installed
// here, which is then drawn in their place. So a face's files go by a name of the face's own too (file_called), the one
// it is asked for by: each is drawn in its own files, as on every other host. Canonical file sets share a single
// FaceGroup alias so repeated clear+add cycles (single or multi-weight, solo or shared) reach a steady state with zero
// extra Fontconfig scan rules or application font patterns.
// (fontconfig's configuration changed under fc_lock written, no thread shaping off this one asking it meanwhile; the
// face under key_lock after.)
static int face_take(int f, const char *path) {
  static int made;
  if (f <= 0 || f >= MB_FACES) return 0;
  // (the words' and the code's own faces asked for while this file cannot yet be found for them)
  latin_faces();
  int count = 0;
  FcPattern *p = FcFreeTypeQuery((const FcChar8 *)path, 0, NULL, &count);
  FcChar8 *family = NULL;
  int ok = p && FcPatternGetString(p, FC_FAMILY, 0, &family) == FcResultMatch && strlen((char *)family) < 128;
  char name[128];
  int more = 0;
  if (ok) {
    more = faces[f].has && faces[f].files[0];
    size_t target_n = 0;
    FaceSlotFile *target =
        face_set_build(more ? faces[f].slot_files : NULL, more ? faces[f].slot_files_n : 0, path, (char *)family, &target_n);
    if (!target) {
      ok = 0;
    } else {
      pthread_rwlock_wrlock(&fc_lock);
      FcConfig *cfg = FcConfigGetCurrent();
      FaceGroup *hit = face_group_find_set(target, target_n);
      FaceGroup *grow = NULL;
      if (hit && strlen(hit->name) < sizeof name) {
        strcpy(name, hit->name);
      } else {
        hit = NULL;
        int shared = 0;
        if (more) {
          for (int g = 1; g < MB_FACES; g++) {
            if (g != f && faces[g].has && faces[g].files[0] && strcmp(faces[g].family, faces[f].family) == 0) {
              shared = 1;
              break;
            }
          }
          if (!shared) grow = face_group_find_name(faces[f].family);
        }
        if (grow && strlen(grow->name) < sizeof name) {
          strcpy(name, grow->name);
        } else {
          grow = NULL;
          snprintf(name, sizeof name, FACE_NAME "%d", ++made);
        }
      }
      for (size_t i = 0; ok && i < target_n; i++) {
        ok = face_register_locked(cfg, target[i].path, target[i].family, name);
      }
      if (ok) {
        if (hit) {
          face_set_free(target, target_n);
        } else if (grow) {
          face_set_free(grow->files, grow->n);
          grow->files = target;
          grow->n = target_n;
        } else {
          if (face_groups_n == face_groups_cap) {
            size_t cap = face_groups_cap ? face_groups_cap * 2 : 16;
            FaceGroup *grown = (FaceGroup *)realloc(face_groups, cap * sizeof *grown);
            if (grown) face_groups = grown, face_groups_cap = cap;
          }
          if (face_groups_n < face_groups_cap) {
            face_groups[face_groups_n++] = (FaceGroup){g_strdup(name), target, target_n};
          } else {
            face_set_free(target, target_n);
          }
        }
      } else {
        face_set_free(target, target_n);
      }
      pthread_rwlock_unlock(&fc_lock);
    }
  }
  if (ok) {
    pthread_mutex_lock(&key_lock);
    if (!more) face_slot_clear_files(f);
    face_slot_add_file(f, path, (char *)family);
    strcpy(faces[f].family, name);
    if (!more || strlen((char *)family) < strlen(faces[f].files)) strcpy(faces[f].files, (char *)family);
    faces[f].has = 1;
    face_changed_locked(f);
    pthread_mutex_unlock(&key_lock);
    fontmap_let_go();
  }
  if (p) FcPatternDestroy(p);
  return ok;
}

// (NULL where there is no memory for it)
static char *utf8_of(moonbit_string_t s) {
  utf8_text t = to_utf8((const uint16_t *)s, Moonbit_array_length(s));
  free(t.at);
  return t.s;
}

int32_t mb_host_face_add(int32_t f, moonbit_string_t path, int32_t weight) {
  (void)weight;  // the files' own weights say which is which (a variable file: its named instances)
  char *p = utf8_of(path);
  int ok = p && face_take(f, p);
  free(p);
  return ok;
}

// The files fonts given as bytes were written to, removed as the run ends (atexit): not before, fontconfig and FreeType
// opening them again whenever they draw in them.
static char **font_files;
static int n_font_files;
static void font_files_remove(void) {
  // (no thread shaping off the frames' one opening them meanwhile: fc_lock written)
  pthread_rwlock_wrlock(&fc_lock);
  for (int i = 0; i < n_font_files; i++) {
    g_unlink(font_files[i]);
    g_free(font_files[i]);
  }
  free(font_files);
  font_files = NULL;
  n_font_files = 0;
  pthread_rwlock_unlock(&fc_lock);
}

// A font as bytes: written to a file of this run's (fontconfig reads files), then as a file.
int32_t mb_host_face_add_bytes(int32_t f, moonbit_bytes_t data, int32_t weight) {
  (void)weight;
  static int n;
  if (!n) atexit(font_files_remove);
  char *dir = g_build_filename(g_get_user_runtime_dir(), "invar-fonts", NULL);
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
  pthread_mutex_lock(&key_lock);
  face_slot_clear_files(f);
  faces[f].no_lig = 0;
  int had_feats = faces[f].feat_set;
  faces[f].feat_set = 0;
  char *old_spec = faces[f].feat_spec;
  faces[f].feat_spec = NULL;
  int had = faces[f].has || had_feats || faces[f].fallback;
  faces[f].has = 0;
  faces[f].fallback = 0;
  if (had) face_changed_locked(f);
  pthread_mutex_unlock(&key_lock);
  g_free(old_spec);
}

void mb_host_face_set_ligatures(int32_t f, int32_t on) {
  if (f <= 0 || f >= MB_FACES) return;
  int no_lig = on ? 0 : 1;
  if (faces[f].no_lig == no_lig) return;
  pthread_mutex_lock(&key_lock);
  faces[f].no_lig = no_lig;
  face_changed_locked(f);
  pthread_mutex_unlock(&key_lock);
}

void mb_host_face_set_features(int32_t f, int32_t declared, moonbit_string_t spec) {
  if (f <= 0 || f >= MB_FACES) return;
  int next_set = declared ? 1 : 0;
  char *next_spec = NULL;
  if (next_set) {
    int32_t len = spec ? Moonbit_array_length(spec) : 0;
    if (len > 0) {
      utf8_text u = to_utf8((const uint16_t *)spec, len);
      if (!u.s) return;
      next_spec = g_strndup(u.s, (gsize)u.n);
      utf8_free(&u);
    } else {
      next_spec = g_strdup("");
    }
  }
  pthread_mutex_lock(&key_lock);
  int same = faces[f].feat_set == next_set &&
             (!next_set || strcmp(faces[f].feat_spec ? faces[f].feat_spec : "", next_spec ? next_spec : "") == 0);
  if (same) {
    pthread_mutex_unlock(&key_lock);
    g_free(next_spec);
    return;
  }
  char *old_spec = faces[f].feat_spec;
  faces[f].feat_set = next_set;
  faces[f].feat_spec = next_spec;
  face_changed_locked(f);
  pthread_mutex_unlock(&key_lock);
  g_free(old_spec);
}

// Face `fb` what face `f` falls back to for a character it has none of, ahead of fontconfig's own (0, `f` itself or one
// out of range: none): its family listed after `f`'s as a layout asks for it (pick_face), only while `fb` is given.
void mb_host_face_set_fallback(int32_t f, int32_t fb) {
  if (f <= 0 || f >= MB_FACES) return;
  int next = fb > 0 && fb < MB_FACES && fb != f ? fb : 0;
  if (faces[f].fallback == next) return;
  pthread_mutex_lock(&key_lock);
  faces[f].fallback = next;
  face_changed_locked(f);
  pthread_mutex_unlock(&key_lock);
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
  int ok = name && f > 0 && f < MB_FACES && strlen(name) > 0 && strlen(name) < 128 && family_installed(name);
  if (ok) {
    pthread_mutex_lock(&key_lock);
    face_slot_clear_files(f);
    strcpy(faces[f].family, name);
    faces[f].files[0] = 0;
    faces[f].has = 1;
    face_changed_locked(f);
    pthread_mutex_unlock(&key_lock);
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

// (fontconfig asked in a configuration of its own, not the current one face_take adds to: no fc_lock, so a scan of every
// font, slow on a cold cache, never keeps the frames' thread waiting to add a face)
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

// The face `style` is set in, as the faces are now (read on the frames' thread, else under key_lock): its family (""
// where it is the words' or the code's Latin face, not asked of fontconfig yet: `latin_of` the name to ask it by),
// whether its ligatures are off, and its generation (face_gen: a try face's keys apart). `family` is what a layout is
// set in: the face's own, then the face it falls back to where one is given (mb_host_face_set_fallback), then what its
// files call themselves: by that fontconfig knows a code's or a serif's face, and looks for what they have none of
// among the like of them. `own_family` is the same without the face fallen back to, for a line is as high as with none:
// Han's font is looked for in it, and the face's own where the font set of `family` begins with another
// (mb_host_font_metrics_base).
typedef struct {
  char family[390];
  char own_family[260];
  char latin_of[128];
  int no_lig, fg, feat_set;
  char *feat_spec;
} face_pick;
static void face_pick_clear(face_pick *p) {
  g_free(p->feat_spec);
  p->feat_spec = NULL;
}
static void pick_face(int style, face_pick *p) {
  int face = face_id(style);
  const char *family = face ? faces[face].family : (style & 2) ? face_mono : (style & 4) ? SERIF : face_ui;
  const char *files = face ? faces[face].files : "", *then = files[0] ? ", " : "";
  snprintf(p->own_family, sizeof p->own_family, "%s%s%s", family, then, files);
  int fb = face > 0 ? faces[face].fallback : 0;
  if (fb > 0 && fb < MB_FACES && fb != face && faces[fb].has && strcmp(family, faces[fb].family) != 0)
    snprintf(p->family, sizeof p->family, "%s, %s%s%s", family, faces[fb].family, then, files);
  else
    snprintf(p->family, sizeof p->family, "%s", p->own_family);
  p->latin_of[0] = 0;
  if (!p->family[0] && !face) snprintf(p->latin_of, sizeof p->latin_of, "%s", (style & 2) ? MONO : family_ui);
  p->no_lig = face > 0 && faces[face].no_lig;
  p->feat_set = face > 0 && faces[face].feat_set;
  p->feat_spec = p->feat_set && faces[face].feat_spec ? g_strdup(faces[face].feat_spec) : NULL;
  p->fg = face_gen[face];
}

typedef struct {
  char tag[5];
  int val;
} ot_feat_kv;

static void ot_feat_upsert(GArray *arr, const char *tag, int val) {
  for (guint i = 0; i < arr->len; i++) {
    ot_feat_kv *kv = &g_array_index(arr, ot_feat_kv, i);
    if (memcmp(kv->tag, tag, 4) == 0) {
      kv->val = val;
      return;
    }
  }
  ot_feat_kv next;
  memcpy(next.tag, tag, 4);
  next.tag[4] = 0;
  next.val = val;
  g_array_append_val(arr, next);
}

static void ot_feat_parse_csv(GArray *arr, const char *spec) {
  if (!spec || !spec[0]) return;
  const char *p = spec;
  while (*p) {
    const char *comma = strchr(p, ',');
    size_t len = comma ? (size_t)(comma - p) : strlen(p);
    if (len > 5 && p[4] == '=') {
      char num[32];
      size_t nlen = len - 5;
      if (nlen > 0 && nlen < sizeof(num)) {
        memcpy(num, p + 5, nlen);
        num[nlen] = 0;
        char *end = NULL;
        long v = strtol(num, &end, 10);
        if (end && *end == 0) ot_feat_upsert(arr, p, (int)v);
      }
    }
    if (!comma) break;
    p = comma + 1;
  }
}

static PangoFontDescription *desc_with(const char *family, double size, int weight, int style) {
  PangoFontDescription *d = pango_font_description_new();
  pango_font_description_set_family(d, family);
  pango_font_description_set_weight(d, (PangoWeight)weight);
  pango_font_description_set_style(d, (style & 1) ? PANGO_STYLE_ITALIC : PANGO_STYLE_NORMAL);
  pango_font_description_set_absolute_size(d, size * PANGO_SCALE);
  return d;
}

// What a style asks of the features of face `fp`'s fonts, NULL nothing.
// Priority (low -> high): declared slot features (no host default on Linux) -> explicit face_set_ligatures(false) ->
// run-level style flags (style & 8: liga=0,clig=0; style & 32: tnum=1; style & 64: pwid=1; style & 128: frac=1).
static PangoAttribute *features_with(const face_pick *fp, int style) {
  int no_lig = fp->no_lig;
  if (!(style & (8 | 32 | 64 | 128)) && !no_lig && !(fp->feat_set && fp->feat_spec && fp->feat_spec[0])) return NULL;
  GArray *arr = g_array_new(FALSE, FALSE, sizeof(ot_feat_kv));
  if (fp->feat_set) ot_feat_parse_csv(arr, fp->feat_spec);
  if (no_lig) {
    ot_feat_upsert(arr, "calt", 0);
    ot_feat_upsert(arr, "liga", 0);
    ot_feat_upsert(arr, "clig", 0);
  } else if (style & 8) {
    ot_feat_upsert(arr, "liga", 0);
    ot_feat_upsert(arr, "clig", 0);
  }
  if (style & 32) ot_feat_upsert(arr, "tnum", 1);
  if (style & 64) ot_feat_upsert(arr, "pwid", 1);
  if (style & 128) ot_feat_upsert(arr, "frac", 1);
  PangoAttribute *a = NULL;
  if (arr->len > 0) {
    GString *gs = g_string_new(NULL);
    for (guint i = 0; i < arr->len; i++) {
      ot_feat_kv *kv = &g_array_index(arr, ot_feat_kv, i);
      if (i > 0) g_string_append_c(gs, ',');
      g_string_append_printf(gs, "%s=%d", kv->tag, kv->val);
    }
    a = pango_attr_font_features_new(gs->str);
    g_string_free(gs, TRUE);
  }
  g_array_free(arr, TRUE);
  return a;
}

// (in context `pc`, the face `fp`: any thread's)
static PangoLayout *layout_with(PangoContext *pc, const face_pick *fp, const char *s, int n, double size, int weight,
                                int style) {
  PangoLayout *l = pango_layout_new(pc);
  PangoFontDescription *d = desc_with(fp->family, size, weight, style);
  pango_layout_set_font_description(l, d);
  pango_font_description_free(d);
  PangoAttribute *features = features_with(fp, style);
  if (features) {
    PangoAttrList *a = pango_attr_list_new();
    pango_attr_list_insert(a, features);
    pango_layout_set_attributes(l, a);
    pango_attr_list_unref(a);
  }
  pango_layout_set_text(l, s, n);
  return l;
}

// (the frames' thread's: its context, the faces as they are now)
static PangoLayout *make_layout(const char *s, int n, double size, int weight, int style) {
  face_pick p;
  pick_face(style, &p);
  PangoLayout *l = layout_with(ctx, &p, s, n, size, weight, style);
  face_pick_clear(&p);
  return l;
}

// The way `s` (`n` bytes) goes: its first letter's, `other` where it has none.
static PangoDirection way_of(const char *s, int n, PangoDirection other) {
  G_GNUC_BEGIN_IGNORE_DEPRECATIONS  // (Pango names nothing in its place, and a layout asks it too)
  PangoDirection way = pango_find_base_dir(s, n);
  G_GNUC_END_IGNORE_DEPRECATIONS
  return way == PANGO_DIRECTION_NEUTRAL ? other : way;
}

static void run_free(gpointer run) {
  pango_item_free(((PangoGlyphItem *)run)->item);
  pango_glyph_string_free(((PangoGlyphItem *)run)->glyphs);
}

// The runs of `s` (PangoGlyphItem) in the order they are seen: what of it one font draws in one direction, and its
// glyphs. They are those a layout of it has, and no layout is made for them: it would work out how high each line is
// and each glyph's box besides, a colour glyph's by reading its picture. As in a layout the text ends at its first 0,
// and a paragraph goes the way of its first letter, one with none the way of the paragraph before it (of the whole
// text, before the first that has one).
//
// Three things are the layout's to say: how wide a tab is (to the next stop from where it stands), what a line ended
// within its paragraph (U+2028) leaves of the space before it, and the hyphen in place of a hyphenation point (U+2027)
// a line ends by. Words with one of these are laid out.
static GArray *runs_of(PangoContext *pc, const face_pick *fp, const char *s, double size, int weight, int style) {
  GArray *runs = g_array_new(FALSE, FALSE, sizeof(PangoGlyphItem));
  g_array_set_clear_func(runs, run_free);
  if (strchr(s, '\t') || strstr(s, "\u2028") || strstr(s, "\u2027")) {
    PangoLayout *l = layout_with(pc, fp, s, -1, size, weight, style);
    for (GSList *line = pango_layout_get_lines_readonly(l); line; line = line->next) {
      for (GSList *r = ((PangoLayoutLine *)line->data)->runs; r; r = r->next) {
        PangoGlyphItem *laid = r->data;
        PangoGlyphItem run = {.item = pango_item_copy(laid->item), .glyphs = pango_glyph_string_copy(laid->glyphs)};
        g_array_append_val(runs, run);
      }
    }
    g_object_unref(l);
    return runs;
  }
  PangoAttrList *asked = pango_attr_list_new();
  PangoFontDescription *d = desc_with(fp->family, size, weight, style);
  pango_attr_list_insert(asked, pango_attr_font_desc_new(d));
  pango_font_description_free(d);
  PangoAttribute *features = features_with(fp, style);
  if (features) pango_attr_list_insert(asked, features);
  int n = (int)strlen(s);
  PangoDirection way = way_of(s, n, pango_context_get_base_dir(pc));
  for (int at = 0, end, next; at < n; at += next) {
    pango_find_paragraph_boundary(s + at, n - at, &end, &next);
    way = way_of(s + at, end, way);
    // (its text alone given: in a longer one Pango counts the characters of all that stands before the paragraph)
    GList *items = pango_itemize_with_base_dir(pc, way, s + at, 0, end, asked, NULL),
          *seen = pango_reorder_items(items);
    for (GList *i = seen; i; i = i->next) {
      PangoGlyphItem run = {.item = i->data, .glyphs = pango_glyph_string_new()};
      run.item->offset += at;
      // (positions not rounded: context_new)
      pango_shape_item(run.item, s, n, NULL, run.glyphs, PANGO_SHAPE_NONE);
      g_array_append_val(runs, run);
    }
    g_list_free(seen);
    g_list_free(items);
  }
  pango_attr_list_unref(asked);
  return runs;
}

static double metric(int v) { return v / (double)PANGO_SCALE; }

static gboolean first_font(PangoFontset *fs, PangoFont *f, gpointer out) {
  (void)fs;
  *(PangoFont **)out = g_object_ref(f);
  return TRUE;
}

// The font a style draws character `c` of language `lang` in, `c` 0 the first it looks in: of its layouts' families, or
// (`own`) without the face fallen back to (face_pick); NULL where there is none.
static PangoFont *font_drawing(gunichar c, PangoLanguage *lang, int own, double size, int weight, int style) {
  face_pick p;
  pick_face(style, &p);
  PangoFontDescription *d = desc_with(own ? p.own_family : p.family, size, weight, style);
  PangoFontset *fs = pango_context_load_fontset(ctx, d, lang);
  PangoFont *f = NULL;
  if (fs && c) f = pango_fontset_get_font(fs, c);
  if (fs && !c) pango_fontset_foreach(fs, first_font, &f);
  if (fs) g_object_unref(fs);
  pango_font_description_free(d);
  face_pick_clear(&p);
  return f;
}

// The language Pango looks for letters in, whatever the context's (compute_derived_language in its itemize.c). A font
// set is one language's, so a style's line and its capitals' height are asked in this one: the set its words are laid
// out in.
static PangoLanguage *letters_language(void) { return pango_script_get_sample_language(PANGO_SCRIPT_LATIN); }

// The line of font `f`, its ascent and descent, in out[0..1]; 0 where there is none. Read off the font as Pango reads
// them for its metrics: pango_font_get_metrics lays out a line of sample words and one of figures besides, to say how
// wide letters and digits run.
static int font_line(PangoFont *f, double *out) {
  if (!f) return 0;
  hb_font_extents_t e;
  hb_font_get_extents_for_direction(pango_font_get_hb_font(f), HB_DIRECTION_LTR, &e);
  // (times the height of the matrix fontconfig has the font drawn through, as Pango has it, though HarfBuzz's font is
  // made to that matrix already)
  double yy = 1;
  FcMatrix *m;
  if (FcPatternGetMatrix(pango_fc_font_get_pattern(PANGO_FC_FONT(f)), FC_MATRIX, 0, &m) == FcResultMatch) yy = m->yy;
  out[0] = metric((int)(e.ascender * yy));
  out[1] = metric((int)(-e.descender * yy));
  return 1;
}

// Whether font `f` goes by the family name `name`, one its file gives it or that of a face's own (file_called).
static int goes_by(PangoFont *f, const char *name) {
  FcPattern *p = pango_fc_font_get_pattern(PANGO_FC_FONT(f));
  FcChar8 *family;
  for (int i = 0; FcPatternGetString(p, FC_FAMILY, i, &family) == FcResultMatch; i++)
    if (!g_ascii_strcasecmp((char *)family, name)) return 1;
  return 0;
}

// mb_host_font_metrics without the face Han falls back to (its font not loaded): its ascent and descent -1, asked of
// mb_host_font_metrics once Han is measured.
void mb_host_font_metrics_base(double size, int32_t weight, int32_t style, double *out) {
  init();
  int face = face_id(style);
  // (the serif face is an alias, another font for each language: its line is measured in the context's, as Han's is)
  int serif = (style & 6) == 4 && !face;
  PangoLanguage *lang = serif ? pango_context_get_language(ctx) : letters_language();
  PangoFont *f = font_drawing(0, lang, 0, size, weight, style);
  // (the line is the face's own, whatever it falls back to. The words' font set may begin with another font: with a
  // colour one where it names an emoji family, by fontconfig's rules; with one of the face fallen back to where Pango
  // takes none of the face's own, a .woff2, or the face is an alias of Pango's, Monospace)
  if (f && faces[face].fallback && !goes_by(f, faces[face].family)) {
    g_object_unref(f);
    f = font_drawing(0, lang, 1, size, weight, style);
  }
  if (!font_line(f, out)) {
    out[0] = size * 0.93;
    out[1] = size * 0.24;
  }
  out[2] = round(size * 1.42);
  out[3] = -1.0;
  out[4] = -1.0;
  out[5] = 0;  // lines as asked, not on whole pixels
  if (f) g_object_unref(f);
}

void mb_host_font_metrics(double size, int32_t weight, int32_t style, double *out) {
  mb_host_font_metrics_base(size, weight, style, out);
  // the face a Han ideograph falls back to: a line with Chinese in it is measured by the taller
  PangoFont *han = font_drawing(0x56FD, pango_language_from_string("zh-cn"), 1, size, weight, style);
  if (!font_line(han, out + 3)) {
    out[3] = out[0];
    out[4] = out[1];
  }
  if (han) g_object_unref(han);
}

// The font's cap height (how far over the baseline its capitals' flat tops stand), in points at this size: the top of
// the H, as it is drawn, of the font the style's letters are in (a Pango font's metrics carry no cap height). -1 where
// none has one. Asked once a font by ui (text.pion's all_metrics keeps it).
double mb_host_font_cap_height(double size, int32_t weight, int32_t style) {
  init();
  PangoFont *f = font_drawing('H', letters_language(), 0, size, weight, style);
  hb_codepoint_t h;
  PangoRectangle ink = {0, 0, 0, 0};
  if (f && hb_font_get_nominal_glyph(pango_font_get_hb_font(f), 'H', &h))
    pango_font_get_glyph_extents(f, h, &ink, NULL);
  if (f) g_object_unref(f);
  return ink.y < 0 ? metric(-ink.y) : -1.0;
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

// (under key_lock, or the frames' thread's) whether entry `e` is of these
static int same(const glyph_entry *e, const uint16_t *s, int len, double size, int weight, int style, int fg) {
  return e->len == len && e->size == size && e->weight == weight && e->style == style && e->fg == fg &&
         memcmp(entry_text(e), s, (size_t)len * sizeof(uint16_t)) == 0;
}

// (key_lock)
static void table_put(int id) {
  glyph_entry *e = entry_at(id);
  size_t i = hash(entry_text(e), e->len, e->size, e->weight, e->style, e->fg) & (table_cap - 1);
  while (table[i]) i = (i + 1) & (table_cap - 1);
  table[i] = id + 1;
}

// What a thread shaping off the frames' one checks the faces and keys by (mb_host_shape_detached): the generation it
// was asked in and the epochs as it began; while all three hold, what it makes is of the table it began with.
typedef struct {
  int32_t gen;
  int face_epoch, sweep_epoch;
} shape_guard;

// (under key_lock, or as the last word on them) whether `g` still holds
static inline int guard_holds(const shape_guard *g) {
  return atomic_load_explicit(&published_gen, memory_order_acquire) == g->gen &&
         atomic_load_explicit(&face_epoch, memory_order_acquire) == g->face_epoch &&
         atomic_load_explicit(&sweep_epoch, memory_order_acquire) == g->sweep_epoch;
}

// A key a thread found or made, with its own copy of what it is of (its text in the thread's pool): found again with
// no lock, never read from the shared pages (which may be let go of under a thread shaping off the frames' one).
typedef struct {
  uint32_t h;
  int id, len, weight, style, fg;
  size_t off;
  double size;
} local_key;

typedef struct {
  int start, end;  // bytes
  double adv;
  PangoRectangle ink;
} cluster;

// A thread's own Pango context, scratch (shape_clusters) and keys found (intern_key): the frames' thread's is main_ctx
// (its Pango context the global ctx, made by init); a thread shaping off it has its own (shape_ctx_mine), its context
// made anew where the faces changed since it last shaped and its keys emptied where they or the faces did (its cached
// epochs), let go of as the thread ends.
typedef struct linux_shape_ctx {
  PangoFontMap *fontmap;  // (off the frames' thread) its own map (PangoFT2's: shape_font_map_new) and context
  PangoContext *pctx;
  cluster *cs;
  int n_cs, cs_cap;
  int measure_ink;
  local_key *lk;
  int n_lk, lk_cap;
  int *lk_slots;  // open addressing: lk index + 1, 0 is empty
  size_t slot_cap;
  uint16_t *lk_pool;
  size_t lk_pool_len, lk_pool_cap;
  // (off the frames' thread) what it shapes under, NULL on the frames' thread; aborted where a key asked under it
  // found it no longer held
  const shape_guard *guard;
  int aborted;
  int missing;  // (shape_clusters) a glyph no face has (PANGO_GLYPH_UNKNOWN_FLAG) among its clusters
  int cached_face_epoch, cached_sweep_epoch;
} linux_shape_ctx;
static linux_shape_ctx main_ctx;

// What intern_key answers where the guard it was asked under no longer holds: nothing made (never a key).
#define KEY_STALE INT_MIN
// The most keys a thread shaping off the frames' one keeps of its own (local_key), all let go past it; the frames'
// thread keeps all it finds until keys_sweep, which the shared table's bound, KEYS_MOST, moves on
#define LOCAL_KEYS_MOST 4096
// (the frames' thread's) how many times intern_key took key_lock: a test's count of keys found again without it
static long key_lock_main_takes;

static void local_clear(linux_shape_ctx *c) {
  c->n_lk = 0;
  c->lk_pool_len = 0;
  if (c->lk_slots) memset(c->lk_slots, 0, c->slot_cap * sizeof(int));
}

static void local_free(linux_shape_ctx *c) {
  free(c->lk);
  free(c->lk_slots);
  free(c->lk_pool);
  c->lk = NULL;
  c->lk_slots = NULL;
  c->lk_pool = NULL;
  c->n_lk = c->lk_cap = 0;
  c->slot_cap = 0;
  c->lk_pool_len = c->lk_pool_cap = 0;
}

static int local_find(const linux_shape_ctx *c, uint32_t h, const uint16_t *s, int len, double size, int weight,
                      int style, int fg) {
  if (!c->slot_cap) return -1;
  for (size_t i = h & (c->slot_cap - 1); c->lk_slots[i]; i = (i + 1) & (c->slot_cap - 1)) {
    const local_key *k = &c->lk[c->lk_slots[i] - 1];
    if (k->h == h && k->len == len && k->size == size && k->weight == weight && k->style == style && k->fg == fg &&
        memcmp(c->lk_pool + k->off, s, (size_t)len * sizeof(uint16_t)) == 0)
      return k->id;
  }
  return -1;
}

static void local_slot_put(linux_shape_ctx *c, int j) {
  size_t i = c->lk[j].h & (c->slot_cap - 1);
  while (c->lk_slots[i]) i = (i + 1) & (c->slot_cap - 1);
  c->lk_slots[i] = j + 1;
}

// (kept where there is memory for it; else only not found again with no lock. A text longer than a pool page, a word
// drawn whole and never a cluster shaped, is not kept twice: found again under key_lock)
static void local_add(linux_shape_ctx *c, uint32_t h, const uint16_t *s, int len, double size, int weight, int style,
                      int fg, int id) {
  if (len > POOL_PAGE_SIZE) return;
  if (c->lk_pool_len > SIZE_MAX / 4 - (size_t)len) return;
  if (c->n_lk == c->lk_cap) {
    int cap = c->lk_cap ? c->lk_cap * 2 : 256;
    local_key *lk = realloc(c->lk, sizeof *lk * (size_t)cap);
    if (!lk) return;
    c->lk = lk;
    c->lk_cap = cap;
  }
  if (c->lk_pool_len + (size_t)len > c->lk_pool_cap) {
    size_t cap = (c->lk_pool_len + (size_t)len) * 2 + 1024;
    uint16_t *pool = realloc(c->lk_pool, cap * sizeof(uint16_t));
    if (!pool) return;
    c->lk_pool = pool;
    c->lk_pool_cap = cap;
  }
  if ((size_t)(c->n_lk + 1) * 2 > c->slot_cap) {
    size_t cap = c->slot_cap ? c->slot_cap * 2 : 512;
    int *slots = calloc(cap, sizeof(int));
    if (!slots) return;
    free(c->lk_slots);
    c->lk_slots = slots;
    c->slot_cap = cap;
    for (int j = 0; j < c->n_lk; j++) local_slot_put(c, j);
  }
  if (len) memcpy(c->lk_pool + c->lk_pool_len, s, (size_t)len * sizeof(uint16_t));
  c->lk[c->n_lk] = (local_key){h, id, len, weight, style, fg, c->lk_pool_len, size};
  c->lk_pool_len += (size_t)len;
  local_slot_put(c, c->n_lk++);
}

// (intern_key's: the key in the table every thread shares, found or made under key_lock: an entry and its text put in
// their pages before n_entries is moved past it). -1 where there is no room (KEYS_CAP, the pool's pages, memory:
// nothing drawn of it; the keys let go of as the next frame starts where it was for want of room), KEY_STALE in its
// place off the frames' thread; KEY_STALE, nothing made, where `g` no longer
// holds once the lock is taken.
static int intern_shared(uint32_t h, const uint16_t *s, int len, double size, int weight, int style, int fg,
                         const shape_guard *g) {
  pthread_mutex_lock(&key_lock);
  if (!g) key_lock_main_takes++;
  if (g && !guard_holds(g)) {
    pthread_mutex_unlock(&key_lock);
    return KEY_STALE;
  }
  int none = g ? KEY_STALE : -1;
  if (table_cap) {
    for (size_t i = h & (table_cap - 1); table[i]; i = (i + 1) & (table_cap - 1)) {
      if (same(entry_at(table[i] - 1), s, len, size, weight, style, fg)) {
        int got = table[i] - 1;
        pthread_mutex_unlock(&key_lock);
        return got;
      }
    }
  }
  int id = atomic_load_explicit(&n_entries, memory_order_relaxed);
  int big = len > POOL_PAGE_SIZE;  // (a text longer than a page: kept on its own, not in the pool)
  size_t at = pool_len;
  if (!big && (at & (POOL_PAGE_SIZE - 1)) + (size_t)len > POOL_PAGE_SIZE)
    at = ((at >> POOL_PAGE_SHIFT) + 1) << POOL_PAGE_SHIFT;  // (a text never across two pages)
  int pp = (int)(at >> POOL_PAGE_SHIFT), ep = id >> KEY_PAGE_SHIFT;
  if (id >= KEYS_CAP || (!big && pp >= POOL_PAGES) || (big && big_used > SIZE_MAX / 2 - (size_t)len)) {
    // (no room: every key let go of as the next frame starts, keys_sweep, and made again)
    atomic_store_explicit(&keys_full, 1, memory_order_relaxed);
    pthread_mutex_unlock(&key_lock);
    return none;
  }
  // (the pages made first, each kept once made; the table grown last, so no failure leaves it made and let go)
  if (!big && !pool_pages[pp]) pool_pages[pp] = malloc(sizeof(uint16_t) * POOL_PAGE_SIZE);
  if (!entries_pages[ep]) entries_pages[ep] = malloc(sizeof(glyph_entry) * KEY_PAGE_SIZE);
  uint16_t *own = big ? malloc(sizeof(uint16_t) * (size_t)len) : NULL;
  if ((!big && !pool_pages[pp]) || !entries_pages[ep] || (big && !own)) {
    free(own);
    pthread_mutex_unlock(&key_lock);
    return none;
  }
  size_t want = table_cap;
  while ((size_t)(id + 1) * 2 > want) want = want ? want * 2 : 4096;
  int *grown = NULL;
  if (want != table_cap && !(grown = calloc(want, sizeof(int)))) {
    free(own);
    pthread_mutex_unlock(&key_lock);
    return none;
  }
  if (big) {
    memcpy(own, s, (size_t)len * sizeof(uint16_t));
    big_used += (size_t)len;
    *entry_at(id) = (glyph_entry){0, len, own, size, weight, style, fg, 0, 0, 0, 0, 0};
  } else {
    if (len) memcpy(pool_at((int)at), s, (size_t)len * sizeof(uint16_t));
    pool_len = at + (size_t)len;
    *entry_at(id) = (glyph_entry){(int)at, len, NULL, size, weight, style, fg, 0, 0, 0, 0, 0};
  }
  // (the long texts kept on their own counted with the pool's: keys_sweep lets them all go past POOL_MOST)
  atomic_store_explicit(&pool_used, pool_len + big_used, memory_order_relaxed);
  if (grown) {
    free(table);
    table = grown;
    table_cap = want;
    for (int j = 0; j <= id; j++) table_put(j);
  } else {
    table_put(id);
  }
  atomic_store_explicit(&n_entries, id + 1, memory_order_release);
  pthread_mutex_unlock(&key_lock);
  return id;
}

// The key of `s` at this size, weight and style, in its face's generation `fg`, for the thread of `c`: found again in
// its own keys with no lock, else found or made in the shared table (intern_shared: -1 where there is no room; off the
// frames' thread KEY_STALE, nothing made, where its guard no longer holds), then kept in its own.
static int intern_key(linux_shape_ctx *c, const uint16_t *s, int len, double size, int weight, int style, int fg) {
  uint32_t h = hash(s, len, size, weight, style, fg);
  int got = local_find(c, h, s, len, size, weight, style, fg);
  if (got >= 0) return got;
  got = intern_shared(h, s, len, size, weight, style, fg, c->guard);
  if (got >= 0) {
    if (c->guard && c->n_lk >= LOCAL_KEYS_MOST) local_clear(c);
    local_add(c, h, s, len, size, weight, style, fg, got);
  }
  return got;
}

// (the frames' thread's: the faces as they are now)
static int intern(const uint16_t *s, int len, double size, int weight, int style) {
  return intern_key(&main_ctx, s, len, size, weight, style, face_gen[face_id(style)]);
}

// ---- shaping: the clusters of some words' runs, in the text's order, each its bytes and its advance ----

static int by_offset(const void *a, const void *b) {
  return ((const PangoGlyphItem *)a)->item->offset - ((const PangoGlyphItem *)b)->item->offset;
}

// The clusters of `run`, of text `s`, after those there are: in the text's order whichever way it goes, each as wide as
// its glyphs, as long as up to the next one's start (or the run's end). 0 where there is no memory for them.
static int run_clusters(linux_shape_ctx *c, PangoGlyphItem *run, const char *s) {
  PangoGlyphString *g = run->glyphs;
  PangoGlyphItemIter at;
  for (int more = pango_glyph_item_iter_init_start(&at, run, s); more; more = pango_glyph_item_iter_next_cluster(&at)) {
    if (c->n_cs == c->cs_cap) {
      int cap = c->cs_cap ? c->cs_cap * 2 : 1024;
      cluster *cs = realloc(c->cs, sizeof *cs * (size_t)cap);
      if (!cs) return 0;
      c->cs = cs;
      c->cs_cap = cap;
    }
    cluster *one = &c->cs[c->n_cs++];
    *one = (cluster){.start = at.start_index, .end = at.end_index};
    // (its glyphs, `from` to `to`: a run from right to left is walked from its last one)
    int from = MIN(at.start_glyph, at.end_glyph + 1), to = MAX(at.start_glyph + 1, at.end_glyph);
    for (int i = from; i < to; i++) {
      if (g->glyphs[i].glyph & PANGO_GLYPH_UNKNOWN_FLAG) c->missing = 1;
      one->adv += metric(g->glyphs[i].geometry.width);
    }
    if (c->measure_ink) pango_glyph_string_extents_range(g, from, to, run->item->analysis.font, &one->ink, NULL);
  }
  return 1;
}

// The clusters of `t` in context `pc` in face `fp` (c->cs, in the text's order): Pango's part, asked with no key made
// (off the frames' thread, under fc_lock read). 0 where there is no memory for them.
static int shape_clusters(linux_shape_ctx *c, PangoContext *pc, const face_pick *fp, const utf8_text *t, double size,
                          int weight, int style) {
  GArray *runs = runs_of(pc, fp, t->s, size, weight, style);
  int ok = 1;
  c->n_cs = 0;
  c->missing = 0;
  g_array_sort(runs, by_offset);
  for (guint i = 0; i < runs->len && ok; i++) ok = run_clusters(c, &g_array_index(runs, PangoGlyphItem, i), t->s);
  g_array_free(runs, TRUE);
  return ok;
}

// The clusters (c->cs) put in `out`, at most `cap` of them, each with its UTF-16 span from its bytes', its advance and
// its key (fg its face's generation); what lies in none (a line break, a control) as its own, 0 wide. -1 where a key
// asked under c's guard found it no longer held (c->aborted).
static int32_t clusters_out(linux_shape_ctx *c, const utf8_text *t, const uint16_t *s, int32_t len, double size,
                            int weight, int style, int fg, double *out, int32_t cap) {
  int32_t k = 0, pos = 0;
  for (int i = 0; i <= c->n_cs && k < cap; i++) {
    int from = i < c->n_cs ? t->at[c->cs[i].start] : len;
    while (pos < from && k < cap) {
      out[k * 4] = pos;
      out[k * 4 + 1] = 1;
      out[k * 4 + 2] = 0;
      out[k * 4 + 3] = -1;
      k++;
      pos++;
    }
    if (i == c->n_cs || k >= cap) break;
    int to = t->at[c->cs[i].end];
    if (to <= pos) continue;
    uint16_t ch = s[pos];
    int blank = ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r';
    int key = blank ? -1 : intern_key(c, s + pos, to - pos, size, weight, style, fg);
    if (key == KEY_STALE) {
      c->aborted = 1;
      return -1;
    }
    out[k * 4] = pos;
    out[k * 4 + 1] = to - pos;
    out[k * 4 + 2] = ch == '\n' || ch == '\r' ? 0 : c->cs[i].adv < 0 ? 0 : c->cs[i].adv;
    out[k * 4 + 3] = key;
    k++;
    pos = to;
  }
  return k;
}

int32_t mb_host_shape(moonbit_string_t text, double size, int32_t weight, int32_t style, double *out) {
  init();
  int32_t len = Moonbit_array_length(text);
  int32_t cap = Moonbit_array_length(out) / 4;
  const uint16_t *s = (const uint16_t *)text;
  if (len == 0) return 0;
  face_pick fp;
  pick_face(style, &fp);
  utf8_text t = to_utf8(s, len);
  if (!t.s) return 0;
  int32_t k = shape_clusters(&main_ctx, ctx, &fp, &t, size, weight, style)
                  ? clusters_out(&main_ctx, &t, s, len, size, weight, style, fp.fg, out, cap)
                  : 0;
  face_pick_clear(&fp);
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
// on. Only where the app reads the generation (text.pion text_arrive, as a frame starts: what it shaped is dropped as it
// sees it moved; faces.pion words_forgotten, what it shaped dropped just before), never where it may still draw by a key
// made before (a face given in a frame); a key past the table draws nothing (mb_host_glyph).
#define KEYS_MOST 65536
// (and past half the pool's room for their texts, those kept on their own counted with it: long words drawn whole fill
// it sooner than KEYS_MOST keys)
#define POOL_MOST ((size_t)(POOL_PAGES / 2) * POOL_PAGE_SIZE)
static void keys_sweep(void) {
  if (!keys_stale && entries_n() <= KEYS_MOST && atomic_load_explicit(&pool_used, memory_order_relaxed) <= POOL_MOST &&
      !atomic_load_explicit(&keys_full, memory_order_relaxed))
    return;
  keys_stale = 0;
  // (under key_lock, the epochs and the generation moved on before the table is emptied, so a thread shaping off the
  // frames' one never finds the new table under the epochs it began in; the old pages let go of outside it, read by no
  // other thread once the lock is let go: another reads them only under it)
  glyph_entry *old_entries[KEY_PAGES];
  uint16_t *old_pool[POOL_PAGES];
  int *old_table;
  int old_n;
  pthread_mutex_lock(&key_lock);
  atomic_fetch_add_explicit(&sweep_epoch, 1, memory_order_release);
  gen_moved();
  memcpy(old_entries, entries_pages, sizeof old_entries);
  memcpy(old_pool, pool_pages, sizeof old_pool);
  memset(entries_pages, 0, sizeof entries_pages);
  memset(pool_pages, 0, sizeof pool_pages);
  old_table = table;
  table = NULL;
  table_cap = 0;
  pool_len = 0;
  big_used = 0;
  atomic_store_explicit(&pool_used, 0, memory_order_relaxed);
  atomic_store_explicit(&keys_full, 0, memory_order_relaxed);
  old_n = atomic_load_explicit(&n_entries, memory_order_relaxed);
  atomic_store_explicit(&n_entries, 0, memory_order_release);
  pthread_mutex_unlock(&key_lock);
  for (int i = 0; i < old_n; i++) free(old_entries[i >> KEY_PAGE_SHIFT][i & (KEY_PAGE_SIZE - 1)].big);
  for (int p = 0; p < KEY_PAGES; p++) free(old_entries[p]);
  for (int p = 0; p < POOL_PAGES; p++) free(old_pool[p]);
  free(old_table);
  local_clear(&main_ctx);
  free(held_px);
  held_px = NULL;
  held_key = -1;
}

int32_t mb_host_atlas_generation(void) {
  keys_sweep();
  return generation;
}

// What the atlases held is gone (linux_render.c: a context made anew, pages there was no memory for): every glyph
// drawn again.
void mb_text_atlas_lost(void) { gen_moved(); }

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
  gen_moved();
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

// Drawn at this many pixels a point (the screen the window is on): the app keys glyphs by quantized scale, so a
// change leaves the atlas generation intact.
void mb_text_set_scale(double scale) {
  frame_begins();
  if (scale == text_scale) return;
  text_scale = scale;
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

// How high the baseline `script` is written on (the head line of Devanagari, the foot of Han's box) lies in the font of
// `item`, for its own script and language. 0 where HarfBuzz is too old to be asked: all on one baseline then.
static int baseline_of(const PangoItem *item, GUnicodeScript script) {
  hb_position_t y = 0;
#if HB_VERSION_ATLEAST(4, 0, 0)
  hb_tag_t scripts[HB_OT_MAX_TAGS_PER_SCRIPT], languages[HB_OT_MAX_TAGS_PER_LANGUAGE];
  unsigned int n_scripts = G_N_ELEMENTS(scripts), n_languages = G_N_ELEMENTS(languages);
  hb_ot_tags_from_script_and_language(
      (hb_script_t)g_unicode_script_to_iso15924(item->analysis.script),
      hb_language_from_string(pango_language_to_string(item->analysis.language), -1), &n_scripts, scripts, &n_languages,
      languages);
  hb_ot_layout_get_baseline_with_fallback(
      pango_font_get_hb_font(item->analysis.font),
      hb_ot_layout_get_horizontal_baseline_tag_for_script((hb_script_t)g_unicode_script_to_iso15924(script)),
      HB_DIRECTION_LTR, scripts[n_scripts - 1], n_languages ? languages[n_languages - 1] : HB_TAG_NONE, &y);
#endif
  return y;
}

// The runs of a line put side by side, as a layout puts them, on the baseline the first of them in the text is written
// on: each glyph's offsets are then from the line's origin.
static void runs_placed(GArray *runs) {
  const PangoItem *first = NULL;
  for (guint i = 0; i < runs->len; i++) {
    const PangoItem *item = g_array_index(runs, PangoGlyphItem, i).item;
    if (item->analysis.font && (!first || item->offset < first->offset)) first = item;
  }
  int x = 0;
  for (guint i = 0; i < runs->len; i++) {
    const PangoItem *item = g_array_index(runs, PangoGlyphItem, i).item;
    PangoGlyphString *g = g_array_index(runs, PangoGlyphItem, i).glyphs;
    int up = 0, width = pango_glyph_string_get_width(g);
    if (item != first && item->analysis.font)
      up = baseline_of(first, first->analysis.script) - baseline_of(item, first->analysis.script);
    for (int k = 0; k < g->num_glyphs; k++) {
      g->glyphs[k].geometry.x_offset += x;
      g->glyphs[k].geometry.y_offset -= up;
    }
    x += width;
  }
}

// Whether font `f` has its weight drawn on, its family having none so bold (fontconfig's embolden). FreeType then moves
// each corner of an outline out along its bisector, a sharp one up to a tenth of the size past the box it says.
static int weight_drawn_on(PangoFont *f) {
  FcBool on = FcFalse;
  return f && FcPatternGetBool(pango_fc_font_get_pattern(PANGO_FC_FONT(f)), FC_EMBOLDEN, 0, &on) == FcResultMatch && on;
}

typedef struct {
  double x0, y0, x1, y1;  // (x0 = x1: nothing)
} ink_box;

static void ink_add(ink_box *b, double x, double y, double w, double h) {
  if (w <= 0 || h <= 0) return;
  if (b->x0 == b->x1) *b = (ink_box){x, y, x, y};
  b->x0 = fmin(b->x0, x);
  b->y0 = fmin(b->y0, y);
  b->x1 = fmax(b->x1, x + w);
  b->y1 = fmax(b->y1, y + h);
}

// `runs` (runs_placed) drawn by `cr` from its origin, or, given `box`, nothing drawn and a box that holds them added to
// it. Both ask cairo's fonts at the scale of `cr`: a glyph measured is read once more to be drawn, not again to be
// measured.
static void runs_draw(cairo_t *cr, GArray *runs, ink_box *box) {
  for (guint i = 0; i < runs->len; i++) {
    PangoGlyphString *g = g_array_index(runs, PangoGlyphItem, i).glyphs;
    PangoFont *font = g_array_index(runs, PangoGlyphItem, i).item->analysis.font;
    cairo_scaled_font_t *f = pango_cairo_font_get_scaled_font(PANGO_CAIRO_FONT(font));
    int n = 0, by_pango = !f || cairo_scaled_font_status(f) != CAIRO_STATUS_SUCCESS;
    cairo_glyph_t *at = g_new(cairo_glyph_t, g->num_glyphs);
    for (int k = 0, pen = 0; k < g->num_glyphs; pen += g->glyphs[k++].geometry.width) {
      const PangoGlyphInfo *gi = &g->glyphs[k];
      if (gi->glyph == PANGO_GLYPH_EMPTY) continue;
      if (gi->glyph & PANGO_GLYPH_UNKNOWN_FLAG) by_pango = 1;
      at[n++] = (cairo_glyph_t){gi->glyph, metric(pen + gi->geometry.x_offset), metric(gi->geometry.y_offset)};
    }
    if (by_pango && box) {
      // (a glyph no font has: a box with its number in it, Pango's to measure and to draw)
      PangoRectangle ink;
      pango_glyph_string_extents(g, font, &ink, NULL);
      ink_add(box, metric(ink.x), metric(ink.y), metric(ink.width), metric(ink.height));
    } else if (by_pango) {
      pango_cairo_show_glyph_string(cr, font, g);
    } else if (n) {
      cairo_set_scaled_font(cr, f);
      if (n == 1) {
        // (its box in whole pixels, which holds its ink as well: the exact one takes cairo a second reading, at the
        // size the font is designed at. Not that of several: whether they touch, cairo tells by their boxes)
        cairo_font_options_t *o = cairo_font_options_create();
        cairo_get_font_options(cr, o);
        cairo_font_options_set_hint_metrics(o, CAIRO_HINT_METRICS_ON);
        cairo_set_font_options(cr, o);
        cairo_font_options_destroy(o);
      }
      if (box) {
        cairo_text_extents_t e;
        cairo_glyph_extents(cr, at, n, &e);
        ink_add(box, at[0].x + e.x_bearing, at[0].y + e.y_bearing, e.width, e.height);
      } else {
        cairo_show_glyphs(cr, at, n);
      }
    }
    g_free(at);
  }
}

// Glyph `full_key` (its cluster's key and its phase) drawn, its ink moved right by its phase and the picture's edges on
// whole pixels round it so moved.
static void rasterize(int full_key) {
  // (the frames' thread's context and faces made: a key may have been made off it, mb_host_shape_detached, before
  // this thread shaped anything, or the words' family set since)
  init();
  int key = full_key & 0x03FFFFFF;
  int sub = (full_key >> 26) & 7;
  double dx_px = sub < 4 ? sub_dx(sub) : 0.0;
  glyph_entry *e = entry_at(key);
  free(held_px);
  held_px = NULL;
  held_key = -1;
  e->w = e->h = 0;
  utf8_text t = to_utf8(entry_text(e), e->len);
  if (!t.s) return;
  face_pick fp;
  pick_face(e->style, &fp);
  GArray *runs = runs_of(ctx, &fp, t.s, e->size, e->weight, e->style);
  face_pick_clear(&fp);
  utf8_free(&t);
  runs_placed(runs);
  double sc = text_scale, past = 0;  // (how far ink may lie past the box said of it)
  for (guint i = 0; i < runs->len; i++)
    if (weight_drawn_on(g_array_index(runs, PangoGlyphItem, i).item->analysis.font)) past = e->size / 10;
  ink_box ink = {0};
  cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 0, 0);
  cairo_t *cr = cairo_create(surf);
  cairo_scale(cr, sc, sc);
  runs_draw(cr, runs, &ink);
  cairo_destroy(cr);
  cairo_surface_destroy(surf);
  // the picture's edges on whole pixels from the baseline, a pixel of room round it: the baseline then falls on a pixel
  // row of every glyph's picture, so glyphs on the same rounded baseline line up
  int px0 = (int)floor((ink.x0 - past) * sc + dx_px) - 1, px1 = (int)ceil((ink.x1 + past) * sc + dx_px) + 1;
  int py0 = (int)floor((ink.y0 - past) * sc) - 1, py1 = (int)ceil((ink.y1 + past) * sc) + 1;
  int pw = px1 - px0, ph = py1 - py0;
  // (a box may be larger than its ink: MAX_PX is asked of the picture, once it is trimmed)
  if (pw > 2 * MAX_PX || ph > 2 * MAX_PX) {
    g_array_free(runs, TRUE);
    return;
  }
  surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph);
  cr = cairo_create(surf);
  cairo_translate(cr, -px0 + dx_px, -py0);
  cairo_scale(cr, sc, sc);
  cairo_set_source_rgb(cr, 1, 1, 1);
  runs_draw(cr, runs, NULL);
  g_array_free(runs, TRUE);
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
  // (trimmed to its ink, a pixel of room round it: glyph_trim.h; none where it has no ink)
  int cut_x, cut_y;
  if (!mb_glyph_trim(&px, &pw, &ph, colour ? 4 : 1, colour ? 3 : 0, MAX_PX, &cut_x, &cut_y) || pw > MAX_PX ||
      ph > MAX_PX) {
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
  if (base < 0 || base >= entries_n()) {
    for (int i = 0; i < 7; i++) out[i] = 0;
    return;
  }
  rasterize(key);
  glyph_entry *e = entry_at(base);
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

// Cover made by the app (a halo: a byte a pixel, A8) put in the words' atlas, its top left at x, y (y down the pages,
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
// and the fonts above, drawn by cairo with the settings above, at the places Invar draws the same words.

static cairo_surface_t *ref_surf;
static cairo_t *ref_cr;

static void ref_path(moonbit_string_t name, char *out, size_t cap) {
  const char *dir = invar_getenv("INVAR_SHOT_DIR");
  char *n = utf8_of(name);
  snprintf(out, cap, "%s/%s.png", dir ? dir : ".", n ? n : "");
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
  init();
  utf8_text t = to_utf8((const uint16_t *)text, Moonbit_array_length(text));
  if (!t.s) return;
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


// ---- text shaped off the frames' thread (hostapi::shape_detached: a ui::Worker's, ui::RichPrewarmer) ----

// (its patterns given the options context_new gives PangoCairo's, cairo_ft_font_options_substitute setting an
// FcPattern's values alone, no face: a pattern matched and set as on the frames' thread)
static void shape_substitute(FcPattern *p, gpointer data) {
  (void)data;
  cairo_font_options_t *o = cairo_font_options_create();
  cairo_font_options_set_antialias(o, CAIRO_ANTIALIAS_GRAY);
  cairo_font_options_set_hint_style(o, CAIRO_HINT_STYLE_NONE);
  cairo_font_options_set_hint_metrics(o, CAIRO_HINT_METRICS_OFF);
  cairo_ft_font_options_substitute(o, p);
  cairo_font_options_destroy(o);
}

// A thread's own Pango map to shape in off the frames' thread: PangoFT2's, not PangoCairo's. Both are fontconfig's
// (PangoFcFontMap) and shape with HarfBuzz, so the clusters and advances are the same to the bit (detached_parity), at
// cairo's resolution (96 dpi, PangoFT2's own is 72); but a PangoCairo font opens its face in cairo's FreeType backend,
// one for the whole process, which keeps at most 10 faces open and closes one it finds unlocked to open another,
// reading that face's lock count without its lock: with more than 10 font files in use, a face the frames' thread has
// just locked to draw a glyph (rasterize) another thread may close under it (FT_Done_Face; cairo MR !81, never merged).
// PangoFT2 asks no cairo (its faces in a FreeType library of the map's own), so only the frames' thread opens and
// closes cairo's faces (detached_many_files). Only a glyph no face has is not as wide in both (its hex box:
// PangoCairo's measured by cairo): text with one is left to the frames' thread (mb_host_shape_detached's -1).
static PangoFontMap *shape_font_map_new(void) {
  PangoFontMap *fm = pango_ft2_font_map_new();
  if (!fm) return NULL;
  pango_ft2_font_map_set_resolution(PANGO_FT2_FONT_MAP(fm), 96, 96);
  G_GNUC_BEGIN_IGNORE_DEPRECATIONS
  pango_ft2_font_map_set_default_substitute(PANGO_FT2_FONT_MAP(fm), shape_substitute, NULL, NULL);
  G_GNUC_END_IGNORE_DEPRECATIONS
  return fm;
}

// (fc_lock read) a thread's own Pango map and context let go of
static void shape_ctx_pango_free(linux_shape_ctx *c) {
  if (c->pctx) g_object_unref(c->pctx);
  if (c->fontmap) g_object_unref(c->fontmap);
  c->pctx = NULL;
  c->fontmap = NULL;
}

static void shape_ctx_free(linux_shape_ctx *c) {
  if (c->pctx || c->fontmap) {
    pthread_rwlock_rdlock(&fc_lock);
    shape_ctx_pango_free(c);
    pthread_rwlock_unlock(&fc_lock);
  }
  free(c->cs);
  local_free(c);
  memset(c, 0, sizeof *c);
}

// Each thread's own (shape_ctx_mine), let go of as the thread ends.
static pthread_key_t shape_ctx_key;
static pthread_once_t shape_ctx_once = PTHREAD_ONCE_INIT;
static int shape_ctx_key_made;
static _Atomic int shape_ctx_live;  // (made and not let go of yet: a test's count)

static void shape_ctx_end(void *p) {
  linux_shape_ctx *c = p;
  if (!c) return;
  shape_ctx_free(c);
  free(c);
  atomic_fetch_sub_explicit(&shape_ctx_live, 1, memory_order_relaxed);
}

static void shape_ctx_make_key(void) { shape_ctx_key_made = pthread_key_create(&shape_ctx_key, shape_ctx_end) == 0; }

// This thread's own, made as it first shapes; NULL where there is no memory for it.
static linux_shape_ctx *shape_ctx_mine(void) {
  pthread_once(&shape_ctx_once, shape_ctx_make_key);
  if (!shape_ctx_key_made) return NULL;
  linux_shape_ctx *c = pthread_getspecific(shape_ctx_key);
  if (c) return c;
  c = calloc(1, sizeof *c);
  if (!c) return NULL;
  // (none shaped yet: made anew, nothing in it, as it first begins)
  c->cached_face_epoch = -1;
  c->cached_sweep_epoch = -1;
  if (pthread_setspecific(shape_ctx_key, c) != 0) {
    free(c);
    return NULL;
  }
  atomic_fetch_add_explicit(&shape_ctx_live, 1, memory_order_relaxed);
  return c;
}

// Whether text can be shaped off the UI thread (@hostapi.shape_detached_able).
int32_t mb_host_shape_detached_able(void) { return 1; }

// Text shaped on any thread but the frames' one (@hostapi.shape_detached), as mb_host_shape shapes it there (the same
// steps in this thread's own Pango context, keyed in the shared table): its clusters (start, length, advance, key) in
// `out`, `out_cap` doubles (at most out_cap / 4 clusters); 0 for no text; -1 where `out` holds no cluster, or the
// glyphs' generation is not `expected_gen` as it begins, or the faces, the keys or the generation moved on before it
// ended (no key of the faces or table it began with is put in a table the frames' thread made since), or a glyph of
// the text is in no face (shape_font_map_new).
int32_t mb_host_shape_detached(moonbit_string_t text, double size, int32_t weight, int32_t style, double *out,
                               int32_t out_cap, int32_t expected_gen) {
  if (!out || out_cap < 4) return -1;
  int32_t len = text ? Moonbit_array_length(text) : 0;
  if (len <= 0) return 0;
  shape_guard g;
  g.gen = atomic_load_explicit(&published_gen, memory_order_acquire);
  g.face_epoch = atomic_load_explicit(&face_epoch, memory_order_acquire);
  g.sweep_epoch = atomic_load_explicit(&sweep_epoch, memory_order_acquire);
  if (g.gen != expected_gen) return -1;
  linux_shape_ctx *c = shape_ctx_mine();
  if (!c) return -1;
  // (the face as it is under the guard: copied under key_lock, no Pango asked there)
  face_pick fp;
  pthread_mutex_lock(&key_lock);
  int holds = guard_holds(&g);
  if (holds) pick_face(style, &fp);
  pthread_mutex_unlock(&key_lock);
  if (!holds) return -1;
  const uint16_t *s = (const uint16_t *)text;
  utf8_text t = to_utf8(s, len);
  if (!t.s) {
    face_pick_clear(&fp);
    return -1;
  }
  // (Pango and fontconfig asked under fc_lock read, key_lock not held: the context made anew where the faces changed
  // since this thread last shaped, so a face given or the words' family set is shaped in as the frames' thread does)
  pthread_rwlock_rdlock(&fc_lock);
  if (c->cached_face_epoch != g.face_epoch) {
    shape_ctx_pango_free(c);
    local_clear(c);
    c->cached_face_epoch = g.face_epoch;
  }
  if (fp.latin_of[0]) latin_family(fp.latin_of, fp.family, sizeof fp.family);
  if (!c->pctx) {
    c->fontmap = shape_font_map_new();
    c->pctx = c->fontmap ? context_new(c->fontmap) : NULL;
  }
  // (a glyph no face has, drawn as its hex box, is as wide as PangoCairo's box, which asks cairo: not shaped here, so
  // shaped on the frames' thread)
  int shaped = c->pctx && shape_clusters(c, c->pctx, &fp, &t, size, weight, style) && !c->missing;
  pthread_rwlock_unlock(&fc_lock);
  if (c->cached_sweep_epoch != g.sweep_epoch) {
    local_clear(c);
    c->cached_sweep_epoch = g.sweep_epoch;
  }
  int32_t k = -1;
  if (shaped) {
    c->guard = &g;
    c->aborted = 0;
    k = clusters_out(c, &t, s, len, size, weight, style, fp.fg, out, out_cap / 4);
    c->guard = NULL;
  }
  utf8_free(&t);
  face_pick_clear(&fp);
  if (k < 0 || c->aborted) {
    c->aborted = 0;
    return -1;
  }
  return guard_holds(&g) ? k : -1;
}


int32_t mb_host_glyph_ink_bbox_detached_able(void) { return 1; }

int32_t mb_host_glyph_ink_bbox_detached(moonbit_string_t text, double size, int32_t weight, int32_t style, double *out,
                               int32_t out_cap, int32_t expected_gen) {
  if (!out || out_cap < 7) return -1;
  int32_t len = text ? Moonbit_array_length(text) : 0;
  shape_guard g;
  g.gen = atomic_load_explicit(&published_gen, memory_order_acquire);
  g.face_epoch = atomic_load_explicit(&face_epoch, memory_order_acquire);
  g.sweep_epoch = atomic_load_explicit(&sweep_epoch, memory_order_acquire);
  if (g.gen != expected_gen) return -1;
  if (!len) return guard_holds(&g) ? 0 : -1;
  linux_shape_ctx *c = shape_ctx_mine();
  if (!c) return -1;
  // (the face as it is under the guard: copied under key_lock, no Pango asked there)
  face_pick fp;
  pthread_mutex_lock(&key_lock);
  int holds = guard_holds(&g);
  if (holds) pick_face(style, &fp);
  pthread_mutex_unlock(&key_lock);
  if (!holds) return -1;
  const uint16_t *s = (const uint16_t *)text;
  utf8_text t = to_utf8(s, len);
  if (!t.s) {
    face_pick_clear(&fp);
    return -1;
  }
  // (Pango and fontconfig asked under fc_lock read, key_lock not held: the context made anew where the faces changed
  // since this thread last shaped, so a face given or the words' family set is shaped in as the frames' thread does)
  pthread_rwlock_rdlock(&fc_lock);
  if (c->cached_face_epoch != g.face_epoch) {
    shape_ctx_pango_free(c);
    local_clear(c);
    c->cached_face_epoch = g.face_epoch;
  }
  if (fp.latin_of[0]) latin_family(fp.latin_of, fp.family, sizeof fp.family);
  if (!c->pctx) {
    c->fontmap = shape_font_map_new();
    c->pctx = c->fontmap ? context_new(c->fontmap) : NULL;
  }
  // (a glyph no face has, drawn as its hex box, is as wide as PangoCairo's box, which asks cairo: not shaped here, so
  // shaped on the frames' thread)
  c->measure_ink = 1;
  int shaped = c->pctx && shape_clusters(c, c->pctx, &fp, &t, size, weight, style) && !c->missing;
  c->measure_ink = 0;
  pthread_rwlock_unlock(&fc_lock);
  int32_t k = 0, pos = 0, i = 0;
  while (shaped && pos < len && k < out_cap / 7) {
    while (i < c->n_cs && t.at[c->cs[i].end] <= pos) ++i;
    cluster *cl = i < c->n_cs && t.at[c->cs[i].start] == pos ? &c->cs[i] : NULL;
    int end = cl ? t.at[cl->end] : pos + 1;
    double *row = out + 7*k++;
    row[0] = pos;
    row[1] = end - pos;
    row[2] = cl && s[pos] != '\n' && s[pos] != '\r' ? fmax(0, cl->adv) : 0;
    memset(row + 3, 0, 4*sizeof(double));
    if (cl && cl->ink.width && cl->ink.height && !g_unichar_iscntrl(s[pos]) && !g_unichar_isspace(s[pos])) {
      row[3] = metric(cl->ink.x);
      row[4] = metric(cl->ink.y);
      row[5] = row[3] + metric(cl->ink.width);
      row[6] = row[4] + metric(cl->ink.height);
    }
    pos = end;
  }
  utf8_free(&t);
  face_pick_clear(&fp);
  return shaped && pos == len && guard_holds(&g) ? k : -1;
}

int32_t mb_host_glyph_ink_bbox(moonbit_string_t text, double size, int32_t weight, int32_t style,
                               double *out, int32_t out_cap) {
  return mb_host_glyph_ink_bbox_detached(text, size, weight, style, out, out_cap,
                                         atomic_load_explicit(&published_gen, memory_order_acquire));
}
