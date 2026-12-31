// Linux text host (linux_text.c) unit test: Pango/fontconfig faces, without GTK or a GL context.
//
// Faces 1 to 31 (hostapi faces_most = 32, five style bits): a style naming face 17 or 31 is set in that face, not in face
// 1 or 15 (the old four-bit mask); a try face (7 and up) changed leaves the words' generation as it was, its own glyph
// keys apart (face_gen); ligatures turned off for one face (mb_host_face_set_ligatures) shape as style & 8 does there and
// nowhere else, and clearing the face turns them on again; the atlases lost (mb_text_atlas_lost) draws every glyph
// again; the local fonts' metadata (mb_host_local_font_info) answers "" at once and its scan off the calling thread.
//
// And words shaped off the frames' thread (mb_host_shape_detached): the same clusters, advances and keys to the bit as
// mb_host_shape's (detached_parity); nothing made and -1 where asked wrongly or in a generation, faces or keys gone
// (detached_edges); keys found again taking no lock on the frames' thread, a thread off it keeping at most
// LOCAL_KEYS_MOST of its own (detached_local_keys); short-lived threads at once against this one shaping, drawing,
// adding and changing faces, setting the family and sweeping the keys: no key torn and every thread's tables let go of
// (detached_stress); threads shaping in more font files than cairo keeps open while this one draws them: no crash
// (detached_many_files). Text with a glyph in no face installed is left to the frames' thread (-1).
//
// Files of two faces that call their families the same, or as a family installed here is called, are drawn each in its
// own face (faces_of_one_name).
//
// Built and run on Linux by scripts/check-linux-host.sh (linux_text.c included whole, its statics in reach; pangocairo,
// pangoft2 and fontconfig its libraries).
#define INVAR_LINUX_TEXT_TEST 1
#include "linux_text.c"

#include <dlfcn.h>
#include <limits.h>
#include <pango/pangofc-font.h>
#include <pango/pangofc-fontmap.h>
#include <stdarg.h>
#include <stdbool.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

// ---- what linux_text.c takes from the rest of the host (linux_render.c, linux_app.c, pion_mb_compat.c) ----

static void *test_alloc(int32_t len, size_t elem) {
  if (len < 0) len = 0;
  uint32_t *hdr = calloc(1, 8 + ((size_t)len + 1) * elem);
  if (!hdr) abort();
  // (as pion_mb_compat.c's: its length, then its count of references, before what it holds: Moonbit_array_length)
  hdr[0] = (uint32_t)len;
  hdr[1] = 1;
  return hdr + 2;
}
moonbit_string_t moonbit_make_string_raw(int32_t len) { return (moonbit_string_t)test_alloc(len, sizeof(uint16_t)); }
moonbit_bytes_t moonbit_make_bytes(int32_t len, int fill) {
  moonbit_bytes_t b = (moonbit_bytes_t)test_alloc(len, 1);
  if (len > 0) memset(b, fill, (size_t)len);
  return b;
}
int mb_render_atlas_side(int colour) { return colour ? MB_ATLAS_COLOR : MB_ATLAS; }
// (what was put last, as linux_render.c's queue would take it; the pages the words' atlas has, as it says them)
static int put_n, put_colour, put_x, put_y, put_w, put_h, put_first, put_last;
static int pages_now = 1;
static int put_refuse;
int mb_atlas_can_put(size_t bytes) { return bytes > 0 && !put_refuse; }
int mb_atlas_put(int colour, int x, int y, int w, int h, const uint8_t *px) {
  if (put_refuse) return 0;
  put_n++;
  put_colour = colour, put_x = x, put_y = y, put_w = w, put_h = h;
  put_first = px[0], put_last = px[w * h - 1];
  return 1;
}
int32_t mb_host_atlas_pages_now(int32_t colour) { return colour ? 1 : pages_now; }
int mb_render_snapshot(const char *path) {
  (void)path;
  return 0;
}
static int frames_asked;
void mb_host_request_frame(void) { frames_asked++; }

// (Pango's asking for a font, once a font set: counted, and fontconfig's own answer)
static _Atomic long fc_matches;
FcPattern *FcFontSetMatch(FcConfig *cfg, FcFontSet **sets, int nsets, FcPattern *p, FcResult *result) {
  static FcPattern *(*own)(FcConfig *, FcFontSet **, int, FcPattern *, FcResult *);
  if (!own) *(void **)&own = dlsym(RTLD_NEXT, "FcFontSetMatch");
  fc_matches++;
  return own(cfg, sets, nsets, p, result);
}

// ---- checks ----

static int failures;
static void check(int ok, const char *fmt, ...) {
  if (ok) return;
  va_list ap;
  va_start(ap, fmt);
  fputs("FAIL: ", stderr);
  vfprintf(stderr, fmt, ap);
  fputc('\n', stderr);
  va_end(ap);
  failures++;
}

static moonbit_string_t mstr(const char *s) {
  glong n = 0;
  gunichar2 *u = g_utf8_to_utf16(s, -1, NULL, &n, NULL);
  moonbit_string_t m = moonbit_make_string_raw((int32_t)n);
  if (n) memcpy(m, u, (size_t)n * 2);
  g_free(u);
  return m;
}

static char *cstr(moonbit_string_t s) {
  return g_utf16_to_utf8((const gunichar2 *)s, Moonbit_array_length(s), NULL, NULL, NULL);
}

// The first installed family fontconfig lists (by name, for a stable choice) that a face takes (one of Type 1 files alone
// Pango leaves out), or NULL.
static char *some_family(void) {
  FcPattern *pat = FcPatternCreate();
  FcObjectSet *os = FcObjectSetBuild(FC_FAMILY, NULL);
  FcFontSet *fs = FcFontList(NULL, pat, os);
  char *best = NULL;
  for (int i = 0; fs && i < fs->nfont; i++) {
    FcChar8 *fam = NULL;
    if (FcPatternGetString(fs->fonts[i], FC_FAMILY, 0, &fam) != FcResultMatch || !fam || !*fam) continue;
    if (!family_installed((char *)fam)) continue;
    if (!best || strcmp((const char *)fam, best) < 0) {
      g_free(best);
      best = g_strdup((const char *)fam);
    }
  }
  if (fs) FcFontSetDestroy(fs);
  FcObjectSetDestroy(os);
  FcPatternDestroy(pat);
  return best;
}

static void face_slots(void) {
  int before = failures;
  check(MB_FACES == 32, "MB_FACES %d, want 32 (hostapi faces_most)", MB_FACES);
  check(face_id(31 << 8) == 0, "unregistered face 31 not the system's (%d)", face_id(31 << 8));
  char *fam = some_family();
  check(fam != NULL, "no installed font family to name a face with");
  if (!fam) return;
  int ok17 = mb_host_face_add_family(17, mstr(fam));
  int ok31 = mb_host_face_add_family(31, mstr(fam));
  int ok1 = mb_host_face_add_family(1, mstr(fam));
  check(ok17 && ok31 && ok1, "faces 17/31/1 taken: %d %d %d (%s)", ok17, ok31, ok1, fam);
  // (faces 15 and 0 left unnamed: the old & 15 mask folded 17 to 1 and 31 to 15)
  check(face_id(17 << 8) == 17, "face 17 named but %d used", face_id(17 << 8));
  check(face_id(31 << 8) == 31, "face 31 named but %d used", face_id(31 << 8));
  check(face_id((17 << 8) | 4) == 17, "face 17 with serif style but %d used", face_id((17 << 8) | 4));
  check(face_id(15 << 8) == 0, "unnamed face 15 used as %d", face_id(15 << 8));
  check(face_id(1 << 8) == 1, "face 1 named but %d used", face_id(1 << 8));
  // a bit past the five (face 32) names no face: the style's own (here face 1, the words'), never past the table
  check(face_id(32 << 8) == face_id(0), "style naming face 32 (bit 13) used face %d, not %d", face_id(32 << 8),
        face_id(0));

  // a try face's ligatures changed: its own generation, not the words'
  int gen = generation, fg = face_gen[17];
  uint16_t word[] = {'o', 'f', 'f', 'i', 'c', 'e', ' ', 'f', 'i', 'f', 't', 'y'};
  int n = (int)(sizeof word / sizeof word[0]);
  moonbit_string_t w = moonbit_make_string_raw(n);
  memcpy(w, word, sizeof word);
  int32_t key_before = mb_host_text_key(w, 15.0, 400, 17 << 8);
  mb_host_face_set_ligatures(17, 0);
  check(generation == gen, "a try face's ligatures changed the words' generation (%d -> %d)", gen, generation);
  check(face_gen[17] == fg + 1, "face 17's generation %d, want %d", face_gen[17], fg + 1);
  check(faces[17].no_lig == 1, "face 17 still shaped with ligatures");
  check(faces[1].no_lig == 0, "face 1 shaped without ligatures");
  mb_host_face_set_ligatures(17, 0);
  check(face_gen[17] == fg + 1, "ligatures set off twice bumped face 17 again");
  int32_t key_after = mb_host_text_key(w, 15.0, 400, 17 << 8);
  check(key_after != key_before, "face 17's words keyed as before its ligatures went off (%d)", key_after);

  // with ligatures off for the face, its clusters are those of the same words with style & 8
  // (mb_host_shape's out is an array with its length in its header, 4 doubles a cluster)
  double *off = test_alloc(4 * 64, sizeof(double)), *nolig = test_alloc(4 * 64, sizeof(double));
  int32_t k_off = mb_host_shape(w, 15.0, 400, 17 << 8, off);
  int32_t k_8 = mb_host_shape(w, 15.0, 400, (17 << 8) | 8, nolig);
  check(k_off > 0 && k_off == k_8, "face without ligatures: %d clusters, style & 8: %d", k_off, k_8);
  for (int32_t c = 0; c < k_off && c < k_8; c++)
    check(fabs(off[c * 4 + 2] - nolig[c * 4 + 2]) < 1e-6 && off[c * 4 + 1] == nolig[c * 4 + 1],
          "cluster %d: adv %.6f span %.0f, style & 8: adv %.6f span %.0f", c, off[c * 4 + 2], off[c * 4 + 1],
          nolig[c * 4 + 2], nolig[c * 4 + 1]);

  // a primary face changed: the words' generation moves on
  mb_host_face_set_ligatures(1, 0);
  check(generation != gen, "face 1's ligatures off kept the words' generation");
  mb_host_face_set_ligatures(1, 1);

  gen = generation;
  mb_host_face_clear(17);
  check(faces[17].no_lig == 0, "face 17 cleared but still without ligatures");
  check(face_id(17 << 8) == 0, "face 17 cleared but still used");
  check(generation == gen, "clearing a try face changed the words' generation");
  mb_host_face_clear(1);
  check(generation != gen, "clearing face 1 kept the words' generation");
  mb_host_face_clear(31);
  g_free(fam);
  printf("face_slots: %s\n", failures == before ? "ok" : "FAILED");
}

// The installed family fontconfig lists last by name other than `not` (another stable choice) that a face takes, or NULL.
static char *other_family(const char *not) {
  FcPattern *pat = FcPatternCreate();
  FcObjectSet *os = FcObjectSetBuild(FC_FAMILY, NULL);
  FcFontSet *fs = FcFontList(NULL, pat, os);
  char *best = NULL;
  for (int i = 0; fs && i < fs->nfont; i++) {
    FcChar8 *fam = NULL;
    if (FcPatternGetString(fs->fonts[i], FC_FAMILY, 0, &fam) != FcResultMatch || !fam || !*fam) continue;
    if (!family_installed((char *)fam)) continue;
    if (strcmp((const char *)fam, not) == 0 || strchr((const char *)fam, ',')) continue;
    if (!best || strcmp((const char *)fam, best) > 0) {
      g_free(best);
      best = g_strdup((const char *)fam);
    }
  }
  if (fs) FcFontSetDestroy(fs);
  FcObjectSetDestroy(os);
  FcPatternDestroy(pat);
  return best;
}

// What a face falls back to (mb_host_face_set_fallback): the code face's layouts set in its family then the one it
// falls back to, its lines as high as in its own alone, Han's font looked for without the one fallen back to
// (own_family), only while the face fallen back to is given; set again, to itself or out of range, nothing changes;
// what falls back to a face changes with it (the code face: the words' generation; a face tried out: its own); cleared,
// it falls back to nothing.
static void face_fallback_chain(void) {
  int before = failures;
  char *a = some_family();
  char *b = a ? other_family(a) : NULL;
  check(a && b, "two installed families to name faces with: %s, %s", a ? a : "-", b ? b : "-");
  if (!a || !b) {
    g_free(a);
    return;
  }
  check(mb_host_face_add_family(3, mstr(a)) && mb_host_face_add_family(9, mstr(b)), "faces 3 and 9 taken");
  face_pick p;
  pick_face(2, &p);
  check(strcmp(p.family, a) == 0 && strcmp(p.own_family, a) == 0, "no fallback: set in %s (own %s)", p.family,
        p.own_family);
  double m0[6], m1[6];
  mb_host_font_metrics_base(15.0, 400, 2, m0);
  int gen = generation;
  mb_host_face_set_fallback(3, 9);
  check(faces[3].fallback == 9, "face 3 falls back to %d", faces[3].fallback);
  check(generation != gen, "the code face's fallback set kept the words' generation");
  pick_face(2, &p);
  char want[300];
  snprintf(want, sizeof want, "%s, %s", a, b);
  check(strcmp(p.family, want) == 0, "falling back: set in '%s', want '%s'", p.family, want);
  check(strcmp(p.own_family, a) == 0, "falling back: Han looked for in '%s', want '%s'", p.own_family, a);
  mb_host_font_metrics_base(15.0, 400, 2, m1);
  for (int i = 0; i < 3; i++) check(m0[i] == m1[i], "line metric %d moved: %.4f -> %.4f", i, m0[i], m1[i]);
  // (a layout made in it: shaped and measured)
  double *out = test_alloc(4 * 8, sizeof(double));
  uint16_t txt[] = {'a', 0x25CB, 0x25A0};
  moonbit_string_t w = moonbit_make_string_raw(3);
  memcpy(w, txt, sizeof txt);
  check(mb_host_shape(w, 15.0, 400, 2, out) == 3, "shaped into three clusters");

  gen = generation;
  int fg = face_gen[3];
  mb_host_face_set_fallback(3, 9);
  mb_host_face_set_fallback(0, 9);
  mb_host_face_set_fallback(32, 9);
  check(generation == gen && face_gen[3] == fg, "the same fallback set again changed the faces");
  mb_host_face_set_fallback(3, 3);
  check(faces[3].fallback == 0, "falling back to itself kept %d", faces[3].fallback);
  mb_host_face_set_fallback(3, 9);

  // what falls back to face 9 changes with it
  check(mb_host_face_add_family(12, mstr(a)), "face 12 taken");
  mb_host_face_set_fallback(12, 9);
  int fg12 = face_gen[12];
  gen = generation;
  mb_host_face_set_ligatures(9, 0);
  check(face_gen[12] == fg12 + 1, "face 12 falls back to 9, its generation %d want %d", face_gen[12], fg12 + 1);
  check(generation != gen, "face 3 falls back to 9 but the words' generation kept");
  mb_host_face_set_fallback(3, 0);
  fg12 = face_gen[12];
  int fg13 = face_gen[13];
  gen = generation;
  mb_host_face_set_ligatures(9, 1);
  check(face_gen[12] == fg12 + 1 && face_gen[13] == fg13, "only face 12 made anew (%d, %d)", face_gen[12] - fg12,
        face_gen[13] - fg13);
  check(generation == gen, "only faces tried out fall back to face 9, yet the words' generation moved on");
  pick_face(12 << 8, &p);
  check(strcmp(p.family, want) == 0, "face 12 set in '%s'", p.family);

  // the face fallen back to given up: the face's own alone again
  mb_host_face_clear(9);
  pick_face(12 << 8, &p);
  check(strcmp(p.family, a) == 0, "face 9 cleared, face 12 still set in '%s'", p.family);
  mb_host_face_clear(12);
  check(faces[12].fallback == 0, "face 12 cleared, falls back to %d", faces[12].fallback);
  mb_host_face_set_fallback(14, 9);
  int fg14 = face_gen[14];
  mb_host_face_clear(14);
  check(faces[14].fallback == 0 && face_gen[14] == fg14 + 1, "a face never given but falling back, cleared");
  mb_host_face_clear(3);
  g_free(a);
  g_free(b);
  printf("face_fallback_chain: %s\n", failures == before ? "ok" : "FAILED");
}

static void put16(GString *s, unsigned v) {
  g_string_append_c(s, (char)(v >> 8));
  g_string_append_c(s, (char)v);
}

static void put32(GString *s, unsigned v) {
  put16(s, v >> 16);
  put16(s, v);
}

// The font file at `src` written to `dst` with `table` for its table `tag`: put at its end, the file's directory
// pointing there (`table` let go of). 0 where `src` is not one font of tables (a collection, Type 1).
static int with_table(const char *src, const char *tag, GString *table, const char *dst) {
  char *d = NULL;
  gsize n = 0;
  int found = 0;
  if (g_file_get_contents(src, &d, &n, NULL) && n >= 12 && (!memcmp(d, "\0\1\0\0", 4) || !memcmp(d, "OTTO", 4))) {
    GString *out = g_string_new_len(d, (gssize)n);
    while (out->len % 4) g_string_append_c(out, 0);
    size_t at = out->len, len = table->len;
    g_string_append_len(out, table->str, (gssize)len);
    int tables = (uint8_t)out->str[4] << 8 | (uint8_t)out->str[5];
    for (int t = 0; t < tables && !found; t++) {
      uint8_t *e = (uint8_t *)out->str + 12 + 16 * t;
      if (memcmp(e, tag, 4)) continue;
      for (int k = 0; k < 4; k++) {
        e[8 + k] = (uint8_t)(at >> (24 - 8 * k));
        e[12 + k] = (uint8_t)(len >> (24 - 8 * k));
      }
      found = 1;
    }
    found = found && g_file_set_contents(dst, out->str, (gssize)out->len, NULL);
    g_string_free(out, TRUE);
  }
  g_free(d);
  g_string_free(table, TRUE);
  return found;
}

static int files_in(const char *dir) {
  GDir *d = g_dir_open(dir, 0, NULL);
  int n = 0;
  while (d && g_dir_read_name(d)) n++;
  if (d) g_dir_close(d);
  return n;
}

// The font file `src` written to `dst` with its family called `family`. 0 where it cannot be (with_table).
static int renamed(const char *src, const char *family, const char *dst) {
  GString *name = g_string_new(NULL);
  size_t units = strlen(family);
  // (family, style, full name, PostScript's; Windows, Unicode, English; the style "Regular", every other the family's)
  static const int ids[4] = {1, 2, 4, 6};
  static const char regular[] = "Regular";
  put16(name, 0), put16(name, 4), put16(name, 6 + 4 * 12);
  for (int i = 0; i < 4; i++) {
    int style = ids[i] == 2;
    put16(name, 3), put16(name, 1), put16(name, 0x409), put16(name, (unsigned)ids[i]);
    put16(name, (unsigned)((style ? strlen(regular) : units) * 2)), put16(name, (unsigned)(style ? units * 2 : 0));
  }
  for (const char *c = family; *c; c++) put16(name, (unsigned char)*c);
  for (const char *c = regular; *c; c++) put16(name, (unsigned char)*c);
  return with_table(src, "name", name, dst);
}

// The font file at `path` left with the ten digits alone, as a cut for figures is: a character map of nothing else.
static int digits_alone(const char *path) {
  hb_blob_t *blob = hb_blob_create_from_file(path);
  hb_face_t *face = hb_face_create(blob, 0);
  hb_font_t *font = hb_font_create(face);
  GString *map = g_string_new(NULL);
  // (one map, Windows' of all of Unicode, in format 12: a group a digit, its first and last character and its glyph)
  put16(map, 0), put16(map, 1), put16(map, 3), put16(map, 10), put32(map, 12);
  put16(map, 12), put16(map, 0), put32(map, 16 + 10 * 12), put32(map, 0), put32(map, 10);
  for (unsigned c = '0'; c <= '9'; c++) {
    hb_codepoint_t glyph = 0;
    hb_font_get_nominal_glyph(font, c, &glyph);
    put32(map, c), put32(map, c), put32(map, glyph);
  }
  hb_font_destroy(font);
  hb_face_destroy(face);
  hb_blob_destroy(blob);
  return with_table(path, "cmap", map, path);
}

// Whether face `f` is drawn in the file at `path`.
static int drawn_from(int f, const char *path) {
  init();
  PangoLayout *l = make_layout("H", -1, 40.0, 400, f << 8);
  PangoLayoutLine *line = pango_layout_get_line_readonly(l, 0);
  PangoFont *font = (line && line->runs) ? ((PangoGlyphItem *)line->runs->data)->item->analysis.font : NULL;
  FcChar8 *file = NULL;
  int is = font && FcPatternGetString(pango_fc_font_get_pattern(PANGO_FC_FONT(font)), FC_FILE, 0, &file) == FcResultMatch &&
           !strcmp((char *)file, path);
  g_object_unref(l);
  return is;
}

// How wide `words` are, asked for by family `family`, or in face `f` where it is none, at `weight`.
static double wide_as_weight(const char *words, const char *family, int f, int weight) {
  init();
  PangoLayout *l = make_layout(words, -1, 40.0, weight, f << 8);
  if (family) {
    PangoFontDescription *d = desc_with(family, 40.0, weight, 0);
    pango_layout_set_font_description(l, d);
    pango_font_description_free(d);
  }
  int w = 0;
  pango_layout_get_size(l, &w, NULL);
  g_object_unref(l);
  return w / (double)PANGO_SCALE;
}

static double wide_as(const char *words, const char *family, int f) { return wide_as_weight(words, family, f, 400); }

// How wide some words are in face `f`, upright and at a book's weight (or a given weight).
static double wide_in(int f) { return wide_as("Wimmill 0123", NULL, f); }
static double wide_in_weight(int f, int weight) { return wide_as_weight("Wimmill 0123", NULL, f, weight); }

static gint str_order(gconstpointer a, gconstpointer b) {
  return strcmp(*(const char *const *)a, *(const char *const *)b);
}

// The installed files that have the words' letters (a file of emoji or of symbols has them drawn in another), by path
// for a stable choice.
static GPtrArray *letter_files(void) {
  FcPattern *pat = FcPatternCreate();
  FcObjectSet *os = FcObjectSetBuild(FC_FILE, FC_FAMILY, FC_CHARSET, NULL);
  FcFontSet *fs = FcFontList(NULL, pat, os);
  GPtrArray *files = g_ptr_array_new_with_free_func(g_free);
  for (int i = 0; fs && i < fs->nfont; i++) {
    FcChar8 *file = NULL;
    FcCharSet *has = NULL;
    if (FcPatternGetCharSet(fs->fonts[i], FC_CHARSET, 0, &has) != FcResultMatch || !FcCharSetHasChar(has, 'W')) continue;
    if (FcPatternGetString(fs->fonts[i], FC_FILE, 0, &file) == FcResultMatch) g_ptr_array_add(files, g_strdup((char *)file));
  }
  if (fs) FcFontSetDestroy(fs);
  FcObjectSetDestroy(os);
  FcPatternDestroy(pat);
  g_ptr_array_sort(files, str_order);
  return files;
}

// The first two of `files` whose words are not as wide (`two`), and how wide some words are in each (`wide`); `one` and
// `other` written for it. 0 where there are none.
static int two_files(const GPtrArray *files, const char *one, const char *other, const char *two[2], double wide[2]) {
  int n = 0;
  for (guint i = 0; i < files->len && n < 2; i++) {
    const char *file = files->pdata[i], *at = n ? other : one;
    char alone[64];
    // (each measured under a name nothing else has)
    snprintf(alone, sizeof alone, "Invar Alone %u", i);
    if (!renamed(file, alone, at) || !mb_host_face_add(20, mstr(at), 0)) continue;
    double w = wide_in(20);
    int own = drawn_from(20, at);
    mb_host_face_clear(20);
    check(own, "face 20 is not drawn in the one file it was given (%s, called '%s')", file, alone);
    if (!own) break;
    if (!n || fabs(w - wide[0]) > 4.0) two[n] = file, wide[n++] = w;
  }
  return n == 2;
}

// Whether face `f`, taken (`ok`), is drawn in all the files it was given, text asked for after.
static int drawn_now(int ok, int f) {
  init();
  for (size_t i = 0; ok && i < face_groups_n; i++)
    if (faces[f].has && !strcmp(face_groups[i].name, faces[f].family)) return face_groups[i].n == faces[f].slot_files_n;
  return 0;
}
static int add_now(int f, moonbit_string_t path, int weight) { return drawn_now(mb_host_face_add(f, path, weight), f); }
static int add_bytes_now(int f, moonbit_bytes_t data, int weight) {
  return drawn_now(mb_host_face_add_bytes(f, data, weight), f);
}

// Files that call their families the same, each given to a face of its own: each face is drawn in its own file. So is a
// file called as a family installed here is, the installed one never taken for it. One more file given to a face is one
// more cut of it, whatever family it says (the face goes by the name it had); a face given up, then given the other
// file, is drawn in that alone. What a file has none of is looked for as by the name it gives. Such a face's name for
// its files is nobody else's to see: no family by it is listed.
static void faces_of_one_name(void) {
  int before = failures;
  GPtrArray *files = letter_files();
  char *dir = g_dir_make_tmp("invar-text-XXXXXX", NULL);
  check(dir != NULL, "no directory for the test's fonts");
  char *one = g_build_filename(dir ? dir : "", "one.ttf", NULL), *two = g_build_filename(dir ? dir : "", "two.ttf", NULL),
       *like = g_build_filename(dir ? dir : "", "like & <so>.ttf", NULL);
  const char *pair[2];
  double wide[2];
  if (!dir || !two_files(files, one, two, pair, wide)) {
    printf("faces_of_one_name: skipped (no two installed font files of different widths)\n");
  } else {
    const char *first = pair[0], *second = pair[1];
    double w_one = wide[0], w_two = wide[1];
    check(renamed(first, "Invar Twins", one) && renamed(second, "Invar Twins", two), "two files of one name");
    check(add_now(17, mstr(one), 0) && add_now(18, mstr(two), 0), "faces 17 and 18 taken");
    check(fabs(wide_in(17) - w_one) < 0.01, "face 17 is %g wide in its own file, drawn %g", w_one, wide_in(17));
    check(fabs(wide_in(18) - w_two) < 0.01, "face 18 is %g wide in its own file, drawn %g", w_two, wide_in(18));

    // (called as a family installed here is: the one of the two that is not as wide as the installed)
    char *fam = some_family();
    if (fam && g_str_is_ascii(fam)) {
      check(mb_host_face_add_family(19, mstr(fam)), "face 19 taken");
      double installed = wide_in(19);
      int f_one = fabs(installed - w_one) > 2.0;
      double w_like = f_one ? w_one : w_two;
      check(renamed(f_one ? first : second, fam, like) && add_now(19, mstr(like), 0), "a file called %s taken",
            fam);
      check(fabs(wide_in(19) - w_like) < 0.01, "face 19, its file called %s, is %g wide in it, drawn %g (installed %g)",
            fam, w_like, wide_in(19), installed);
    } else {
      printf("faces_of_one_name: a file called as an installed family skipped (%s)\n", fam ? fam : "none installed");
    }

    // (one more file of the name: one more weight of the same face)
    face_pick was, now;
    pick_face(17 << 8, &was);
    size_t rules_before = face_rules_put;
    check(add_now(17, mstr(one), 400) && add_now(17, mstr(one), 700),
          "face 17 repeated same file taken");
    check(face_rules_put == rules_before,
          "repeated mb_host_face_add with same (path, family, name) added %zu rules", face_rules_put - rules_before);
    check(add_now(17, mstr(two), 700), "face 17 takes another weight");
    pick_face(17 << 8, &now);
    check(strncmp(now.family, FACE_NAME, strlen(FACE_NAME)) == 0 && strstr(now.family, ", Invar Twins") != NULL &&
              strcmp(faces[17].files, "Invar Twins") == 0,
          "face 17 given another weight: set in '%s' (files='%s', before '%s')", now.family, faces[17].files, was.family);
    // (and one that says a family of its own, as a cut made smaller may: a cut of it all the same)
    check(renamed(second, "Invar Twins Medium", like) && add_now(17, mstr(like), 500), "a cut of another name taken");
    pick_face(17 << 8, &now);
    check(strncmp(now.family, FACE_NAME, strlen(FACE_NAME)) == 0 && strstr(now.family, ", Invar Twins") != NULL &&
              strcmp(faces[17].files, "Invar Twins") == 0,
          "face 17 given a cut of another name: set in '%s' (files='%s', before '%s')", now.family, faces[17].files,
          was.family);
    mb_host_face_clear(17);
    check(add_now(17, mstr(two), 0), "face 17 taken again");
    check(fabs(wide_in(17) - w_two) < 0.01, "face 17 given up, then given the other file (%g wide): drawn %g", w_two,
          wide_in(17));
    // (read as often as it is given, it goes by at most one FACE_NAME alias per pattern,
    // and repeated clear+add cycles reach a steady state with 0 extra Fontconfig scan rules or patterns)
    size_t rules_steady = face_rules_put;
    FcFontSet *given_before = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication);
    int nfont_steady = given_before ? given_before->nfont : 0;
    for (int i = 0; i < 10; i++) {
      mb_host_face_clear(17);
      check(add_now(17, mstr(two), 0), "face 17 clear+add cycle %d taken", i);
    }
    check(face_rules_put == rules_steady,
          "clear+add(17, two) x10 added %zu extra scan rules (expected 0)", face_rules_put - rules_steady);
    FcFontSet *given = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication);
    check((given ? given->nfont : 0) == nfont_steady,
          "clear+add(17, two) x10 grew FcSetApplication nfont %d -> %d", nfont_steady, given ? given->nfont : 0);
    for (int k = 0; given && k < given->nfont; k++) {
      FcChar8 *too = NULL;
      int names = 0;
      for (int v = 0; FcPatternGetString(given->fonts[k], FC_FAMILY, v, &too) == FcResultMatch; v++)
        names += strncmp((char *)too, FACE_NAME, strlen(FACE_NAME)) == 0;
      check(names <= 1, "a file read once goes by %d names of faces", names);
    }

    // (two slots alternating one/two and sharing one: steady-state 0 extra scan rules, strict width isolation)
    mb_host_face_clear(17);
    mb_host_face_clear(18);
    check(add_now(17, mstr(one), 0) && add_now(18, mstr(two), 0), "warmup 17/18 solo");
    size_t rules_alt = face_rules_put;
    for (int i = 0; i < 10; i++) {
      mb_host_face_clear(17);
      mb_host_face_clear(18);
      if (i % 3 == 0) {
        check(add_now(17, mstr(one), 0) && add_now(18, mstr(two), 0), "alt cycle %d (one/two)", i);
        check(fabs(wide_in(17) - w_one) < 0.01 && fabs(wide_in(18) - w_two) < 0.01,
              "alt cycle %d widths: 17=%g (exp %g), 18=%g (exp %g)", i, wide_in(17), w_one, wide_in(18), w_two);
      } else if (i % 3 == 1) {
        check(add_now(17, mstr(two), 0) && add_now(18, mstr(one), 0), "alt cycle %d (two/one)", i);
        check(fabs(wide_in(17) - w_two) < 0.01 && fabs(wide_in(18) - w_one) < 0.01,
              "alt cycle %d widths: 17=%g (exp %g), 18=%g (exp %g)", i, wide_in(17), w_two, wide_in(18), w_one);
      } else {
        check(add_now(17, mstr(one), 0) && add_now(18, mstr(one), 0), "alt cycle %d (one/one)", i);
        check(fabs(wide_in(17) - w_one) < 0.01 && fabs(wide_in(18) - w_one) < 0.01,
              "alt cycle %d widths: 17=%g, 18=%g (exp %g)", i, wide_in(17), wide_in(18), w_one);
      }
    }
    check(face_rules_put == rules_alt,
          "alternating 17/18 x10 added %zu extra scan rules (expected 0)", face_rules_put - rules_alt);

    // (two slots sharing one's group, then slot 17 appends second weight two: slot 18 stays isolated at w_one)
    mb_host_face_clear(17);
    mb_host_face_clear(18);
    check(add_now(17, mstr(one), 0) && add_now(18, mstr(one), 0), "17/18 share one");
    check(add_now(17, mstr(two), 700), "17 appends second weight two while 18 shares one");
    check(fabs(wide_in(18) - w_one) < 0.01, "slot 18 polluted after slot 17 appended two: drawn %g (exp %g)",
          wide_in(18), w_one);

    // (unshared multi-weight clear+add cycle x10: steady state adds 0 scan rules and 0 FcSetApplication patterns)
    mb_host_face_clear(17);
    mb_host_face_clear(18);
    for (int i = 0; i < 2; i++) {
      mb_host_face_clear(17);
      check(add_now(17, mstr(one), 400) && add_now(17, mstr(two), 700),
            "unshared multi-weight warmup %d", i);
    }
    size_t rules_mw = face_rules_put;
    FcFontSet *fs_mw0 = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication);
    int nfont_mw0 = fs_mw0 ? fs_mw0->nfont : 0;
    for (int i = 0; i < 10; i++) {
      mb_host_face_clear(17);
      check(add_now(17, mstr(one), 400) && add_now(17, mstr(two), 700),
            "unshared multi-weight cycle %d", i);
    }
    FcFontSet *fs_mw1 = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication);
    int nfont_mw1 = fs_mw1 ? fs_mw1->nfont : 0;
    check(face_rules_put == rules_mw,
          "unshared multi-weight clear+add x10 added %zu extra scan rules (expected 0)", face_rules_put - rules_mw);
    check(nfont_mw1 == nfont_mw0,
          "unshared multi-weight clear+add x10 grew FcSetApplication nfont %d -> %d (expected 0)", nfont_mw0, nfont_mw1);

    // (shared solo slot 18 + forked multi-weight slot 17 cycle x10: 0 extra rules, 0 extra patterns, slot 18 isolated)
    mb_host_face_clear(17);
    mb_host_face_clear(18);
    check(add_now(18, mstr(one), 400), "slot 18 holds solo one");
    mb_host_face_clear(17);
    check(add_now(17, mstr(one), 400) && add_now(17, mstr(two), 700),
          "shared fork multi-weight warmup");
    size_t rules_sh = face_rules_put;
    FcFontSet *fs_sh0 = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication);
    int nfont_sh0 = fs_sh0 ? fs_sh0->nfont : 0;
    for (int i = 0; i < 10; i++) {
      mb_host_face_clear(17);
      check(add_now(17, mstr(one), 400) && add_now(17, mstr(two), 700),
            "shared fork multi-weight cycle %d", i);
      check(fabs(wide_in(18) - w_one) < 0.01, "shared fork cycle %d polluted slot 18: drawn %g (exp %g)",
            i, wide_in(18), w_one);
    }
    FcFontSet *fs_sh1 = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication);
    int nfont_sh1 = fs_sh1 ? fs_sh1->nfont : 0;
    check(face_rules_put == rules_sh,
          "shared fork multi-weight x10 added %zu extra scan rules (expected 0)", face_rules_put - rules_sh);
    check(nfont_sh1 == nfont_sh0,
          "shared fork multi-weight x10 grew FcSetApplication nfont %d -> %d (expected 0)", nfont_sh0, nfont_sh1);

    // (verify real weight selection 400 vs 700 when a Regular + Bold pair of distinct widths is installed)
    {
      const char *reg_src = NULL, *bold_src = NULL;
      double w_reg = 0.0, w_bold = 0.0;
      char *w_reg_f = g_build_filename(dir, "w_reg.ttf", NULL);
      char *w_bold_f = g_build_filename(dir, "w_bold.ttf", NULL);
      for (guint i = 0; i < files->len && (!reg_src || !bold_src); i++) {
        const char *fsrc = files->pdata[i];
        int cnt = 0, wt = -1;
        FcPattern *qp = FcFreeTypeQuery((const FcChar8 *)fsrc, 0, NULL, &cnt);
        int has_wt = qp && FcPatternGetInteger(qp, FC_WEIGHT, 0, &wt) == FcResultMatch;
        if (qp) FcPatternDestroy(qp);
        if (!has_wt) continue;
        if (!reg_src && wt <= FC_WEIGHT_REGULAR) {
          if (renamed(fsrc, "Invar Weight Pair", w_reg_f) && add_now(20, mstr(w_reg_f), 400)) {
            w_reg = wide_in_weight(20, 400);
            mb_host_face_clear(20);
            reg_src = fsrc;
          }
        } else if (!bold_src && wt >= FC_WEIGHT_BOLD) {
          if (renamed(fsrc, "Invar Weight Pair", w_bold_f) && add_now(20, mstr(w_bold_f), 700)) {
            double wb = wide_in_weight(20, 700);
            mb_host_face_clear(20);
            if (!reg_src || fabs(wb - w_reg) > 1.0) {
              w_bold = wb;
              bold_src = fsrc;
            }
          }
        }
      }
      check(reg_src && bold_src && fabs(w_bold - w_reg) > 1.0,
            "weight pair 400+700 must be found on host (w_reg=%g, w_bold=%g)", w_reg, w_bold);
      if (reg_src && bold_src && fabs(w_bold - w_reg) > 1.0) {
        mb_host_face_clear(17);
        check(add_now(17, mstr(w_reg_f), 400) && add_now(17, mstr(w_bold_f), 700),
              "weight pair 400+700 added");
        double got_400 = wide_in_weight(17, 400), got_700 = wide_in_weight(17, 700);
        check(fabs(got_400 - w_reg) < 0.01, "weight 400 mismatch: %g (exp %g)", got_400, w_reg);
        check(fabs(got_700 - w_bold) < 0.01, "weight 700 mismatch: %g (exp %g)", got_700, w_bold);
        printf("faces_of_one_name: weight pair verified (400=%g, 700=%g)\n", got_400, got_700);
      }
      g_unlink(w_reg_f);
      g_unlink(w_bold_f);
      g_free(w_reg_f);
      g_free(w_bold_f);
    }

    // (clear + mb_host_face_add_bytes x10 with identical bytes -> 0 extra rules, 0 extra nfont, 0 extra temp files)
    {
      gchar *raw_bytes = NULL;
      gsize raw_len = 0;
      check(g_file_get_contents(one, &raw_bytes, &raw_len, NULL) && raw_len > 0, "read one.ttf bytes");
      if (raw_bytes && raw_len > 0) {
        moonbit_bytes_t mb = moonbit_make_bytes((int32_t)raw_len, 0);
        memcpy(mb, raw_bytes, raw_len);
        mb_host_face_clear(17);
        check(add_bytes_now(17, mb, 400), "add_bytes warmup");
        size_t rules_b0 = face_rules_put;
        FcFontSet *fs_b0 = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication);
        int nfont_b0 = fs_b0 ? fs_b0->nfont : 0;
        int nfiles_b0 = n_font_files;
        for (int i = 0; i < 10; i++) {
          mb_host_face_clear(17);
          check(add_bytes_now(17, mb, 400), "add_bytes cycle %d", i);
        }
        FcFontSet *fs_b1 = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication);
        int nfont_b1 = fs_b1 ? fs_b1->nfont : 0;
        check(face_rules_put == rules_b0, "add_bytes x10 added %zu rules (expected 0)", face_rules_put - rules_b0);
        check(nfont_b1 == nfont_b0, "add_bytes x10 grew nfont %d -> %d (expected 0)", nfont_b0, nfont_b1);
        check(n_font_files == nfiles_b0, "add_bytes x10 grew temp files %d -> %d (expected 0)", nfiles_b0, n_font_files);

        // (a) Unlinking the cached temp file (ENOENT) recovers by rewriting to the exact same path.
        const char *cached_path = n_font_files > 0 ? font_files[n_font_files - 1].path : NULL;
        check(cached_path != NULL && g_unlink(cached_path) == 0, "unlink cached byte-font temp file");
        mb_host_face_clear(17);
        check(add_bytes_now(17, mb, 400), "add_bytes ENOENT recovery");
        check(n_font_files == nfiles_b0, "add_bytes ENOENT recovery grew temp files %d -> %d", nfiles_b0, n_font_files);
        check(cached_path && access(cached_path, R_OK) == 0, "add_bytes ENOENT recovery restored same path");

        // (b) Non-ENOENT read error (e.g. EACCES via chmod 0000) must fail closed without overwriting.
        if (cached_path && geteuid() != 0) {
          check(chmod(cached_path, 0000) == 0, "chmod 0000 cached byte-font");
          mb_host_face_clear(17);
          check(!add_bytes_now(17, mb, 400), "add_bytes EACCES must fail closed");
          check(n_font_files == nfiles_b0, "add_bytes EACCES grew temp files %d -> %d", nfiles_b0, n_font_files);
          struct stat st_acc = {0};
          check(stat(cached_path, &st_acc) == 0 && (st_acc.st_mode & 0777) == 0000,
                "add_bytes EACCES must not overwrite unreadable file");
          check(chmod(cached_path, 0600) == 0, "restore chmod 0600 cached byte-font");
        }

        // (c) Invalid bytes failing face_take must unlink temp file and leave 0 cache entries and 0 files on disk.
        static const char bad_payload[] = "not-a-valid-font-payload-for-invar";
        moonbit_bytes_t bad_mb = moonbit_make_bytes((int32_t)sizeof(bad_payload), 0);
        memcpy(bad_mb, bad_payload, sizeof(bad_payload));
        char *bad_dir = g_build_filename(g_get_user_runtime_dir(), "invar-fonts", NULL);
        int on_disk = files_in(bad_dir);
        int nfiles_bad0 = n_font_files;
        mb_host_face_clear(17);
        check(!add_bytes_now(17, bad_mb, 400), "add_bytes invalid payload must fail");
        check(n_font_files == nfiles_bad0, "add_bytes invalid payload leaked cache entry %d -> %d",
              nfiles_bad0, n_font_files);
        check(files_in(bad_dir) == on_disk, "add_bytes invalid payload left a file on disk");
        // (d) Another run giving the same bytes writes a file of its own, were it of this one's process id.
        FontByteFile *mine = font_files;
        font_files = NULL, n_font_files = 0;
        mb_host_face_clear(17);
        check(add_bytes_now(17, mb, 400) && files_in(bad_dir) == on_disk + 1, "add_bytes in two runs: one file for both");
        font_files_remove();
        font_files = mine, n_font_files = nfiles_bad0;
        g_free(bad_dir);
        free((uint32_t *)bad_mb - 2);
        free((uint32_t *)mb - 2);
        g_free(raw_bytes);
      }
    }

    // (slots 17/18 share z.ttf, then unlink(z.ttf); repeated add(17, a.ttf) x10 must all fail with 0 rule/nfont growth)
    {
      char *zf = g_build_filename(dir, "z_gone.ttf", NULL);
      char *af = g_build_filename(dir, "a_new.ttf", NULL);
      check(renamed(first, "Invar GoneZ", zf) && renamed(second, "Invar GoneZ", af), "prepare z_gone and a_new");
      mb_host_face_clear(17);
      mb_host_face_clear(18);
      check(add_now(17, mstr(zf), 400) && add_now(18, mstr(zf), 400), "17/18 share z_gone");
      g_unlink(zf);
      size_t rules_z0 = face_rules_put;
      FcFontSet *fs_z0 = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication);
      int nfont_z0 = fs_z0 ? fs_z0->nfont : 0;
      for (int i = 0; i < 10; i++) {
        check(!mb_host_face_add(17, mstr(af), 700), "fork with unlinked z_gone cycle %d should fail", i);
        init();
      }
      FcFontSet *fs_z1 = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication);
      int nfont_z1 = fs_z1 ? fs_z1->nfont : 0;
      check(face_rules_put == rules_z0, "unlinked fork x10 leaked %zu rules (expected 0)", face_rules_put - rules_z0);
      check(nfont_z1 == nfont_z0, "unlinked fork x10 leaked nfont %d -> %d (expected 0)", nfont_z0, nfont_z1);
      g_unlink(af);
      g_free(zf);
      g_free(af);
    }

    // (dynamic OOM fault injection across every allocation in face_take — both solo and multi-file groups ->
    // 0 state published, 0 rule leaks, 0 nfont leaks, strict isolation preserved)
    {
      char *fa = g_build_filename(dir, "oom_a.ttf", NULL);
      char *fb = g_build_filename(dir, "oom_b.ttf", NULL);
      check(renamed(first, "Invar OOM", fa) && renamed(second, "Invar OOM", fb), "prepare oom_a and oom_b");
      mb_host_face_clear(17);
      mb_host_face_clear(18);
      int oom_solo_hits = 0;
      for (int fail_at = 1; fail_at <= 64; fail_at++) {
        size_t rules_o0 = face_rules_put;
        FcFontSet *fs_o0 = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication);
        int nfont_o0 = fs_o0 ? fs_o0->nfont : 0;
        face_alloc_fail_countdown = fail_at;
        int res = add_now(17, mstr(fa), 400);
        int fired = (face_alloc_fail_countdown == 0);
        face_alloc_fail_countdown = 0;
        if (fired) {
          oom_solo_hits++;
          FcFontSet *fs_o1 = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication);
          int nfont_o1 = fs_o1 ? fs_o1->nfont : 0;
          check(!res, "solo OOM at alloc #%d should fail", fail_at);
          check(!faces[17].has, "solo OOM at alloc #%d published partial slot state", fail_at);
          check(face_rules_put == rules_o0, "solo OOM at alloc #%d leaked %zu rules", fail_at, face_rules_put - rules_o0);
          check(nfont_o1 == nfont_o0, "solo OOM at alloc #%d leaked nfont %d -> %d", fail_at, nfont_o0, nfont_o1);
          mb_host_face_clear(17);
        } else {
          check(res == 1, "solo OOM loop expected success after %d steps", oom_solo_hits);
          break;
        }
      }
      check(oom_solo_hits >= 4, "solo OOM injection hit only %d steps", oom_solo_hits);

      // Now slot 17 holds oom_a.ttf and slot 18 shares oom_a.ttf: inject OOM across every allocation of the multi-file fork!
      check(add_now(18, mstr(fa), 400), "slot 18 share oom_a before multi-file OOM");
      int oom_multi_hits = 0;
      for (int fail_at = 1; fail_at <= 64; fail_at++) {
        size_t rules_m0 = face_rules_put;
        FcFontSet *fs_m0 = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication);
        int nfont_m0 = fs_m0 ? fs_m0->nfont : 0;
        char was17[128];
        strcpy(was17, faces[17].family);
        face_alloc_fail_countdown = fail_at;
        int res = add_now(17, mstr(fb), 700);
        int fired = (face_alloc_fail_countdown == 0);
        face_alloc_fail_countdown = 0;
        if (fired) {
          oom_multi_hits++;
          FcFontSet *fs_m1 = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication);
          int nfont_m1 = fs_m1 ? fs_m1->nfont : 0;
          check(!res, "multi OOM at alloc #%d should fail", fail_at);
          check(!strcmp(faces[17].family, was17), "multi OOM at alloc #%d: slot 17 not drawn as it was", fail_at);
          check(face_rules_put == rules_m0, "multi OOM at alloc #%d leaked %zu rules", fail_at, face_rules_put - rules_m0);
          check(nfont_m1 == nfont_m0, "multi OOM at alloc #%d leaked nfont %d -> %d", fail_at, nfont_m0, nfont_m1);
          mb_host_face_clear(17);
          check(add_now(17, mstr(fa), 400), "slot 17 holds oom_a again");
        } else {
          check(res == 1, "multi OOM loop expected success after %d steps", oom_multi_hits);
          break;
        }
      }
      check(oom_multi_hits >= 4, "multi OOM injection hit only %d steps", oom_multi_hits);
      printf("faces_of_one_name: OOM injection verified (solo=%d steps, multi=%d steps)\n",
             oom_solo_hits, oom_multi_hits);
      // Subsequent solo add of B in slot 18 must work cleanly with strict isolation.
      mb_host_face_clear(18);
      check(add_now(18, mstr(fb), 400), "slot 18 solo add B after OOM tests");
      check(fabs(wide_in(18) - w_two) < 0.01, "slot 18 width after OOM tests: %g (exp %g)", wide_in(18), w_two);
      g_unlink(fa);
      g_unlink(fb);
      g_free(fa);
      g_free(fb);
    }

    // (partial AddFile failure: slots 17/18 share A -> slot 17 adds B and 2nd FcConfigAppFontAddFile fails after A
    // was written under alias N -> unrelated slot 19 loads same-family C and must measure pure C, never polluted by A)
    {
      char *pa = g_build_filename(dir, "partial_a.ttf", NULL);
      char *pb = g_build_filename(dir, "partial_b.ttf", NULL);
      char *pc = g_build_filename(dir, "partial_c.ttf", NULL);
      check(renamed(first, "Invar Partial", pa) && renamed(second, "Invar Partial", pb) &&
                renamed(second, "Invar Partial", pc),
            "prepare partial_a, partial_b, partial_c");
      mb_host_face_clear(17);
      mb_host_face_clear(18);
      mb_host_face_clear(19);
      check(add_now(17, mstr(pa), 400) && add_now(18, mstr(pa), 400),
            "slots 17/18 share partial_a");
      char *pb_canon = realpath(pb, NULL);
      const char *pb_match = pb_canon ? pb_canon : pb;
      size_t groups_before = face_groups_n;
      face_add_file_fail_hits = 0;
      face_add_file_fail_path = pb_match;
      int res_fail = add_now(17, mstr(pb), 700);
      check(!res_fail && face_add_file_fail_hits == 1,
            "initial path-targeted FcConfigAppFontAddFile failure on B must fire once (hits=%d)",
            face_add_file_fail_hits);
      // Retrying the exact same set {A, B} 10 times while B cannot be read (matched by canonical path of B): refused as
      // it is given, with no group, 0 extra scan rules and 0 extra FcSetApplication patterns.
      size_t rules_p0 = face_rules_put;
      FcFontSet *fs_p0 = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication);
      int nfont_p0 = fs_p0 ? fs_p0->nfont : 0;
      face_add_file_fail_hits = 0;
      for (int i = 0; i < 10; i++) {
        int retry_res = add_now(17, mstr(pb), 700);
        check(!retry_res, "same-set AddFile retry %d must fail on B", i);
      }
      face_add_file_fail_path = NULL;
      FcFontSet *fs_p1 = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication);
      int nfont_p1 = fs_p1 ? fs_p1->nfont : 0;
      check(face_add_file_fail_hits == 10,
            "same-set AddFile retry x10 expected 10 hits on B path, got %d", face_add_file_fail_hits);
      check(face_groups_n == groups_before,
            "same-set AddFile retry x10 grew face_groups_n %zu -> %zu", groups_before, face_groups_n);
      check(face_rules_put == rules_p0,
            "same-set AddFile retry x10 added %zu extra scan rules (expected 0)", face_rules_put - rules_p0);
      check(nfont_p1 == nfont_p0,
            "same-set AddFile retry x10 grew FcSetApplication nfont %d -> %d (expected 0)", nfont_p0, nfont_p1);
      // Unrelated slot 19 loads partial_c and must get a fresh alias (strictly pure C, never polluted by A).
      check(add_now(19, mstr(pc), 400), "unrelated slot 19 loads partial_c after partial failure");
      check(fabs(wide_in(19) - w_two) < 0.01,
            "slot 19 polluted by partial_a after failed alias: drawn %g (exp %g)", wide_in(19), w_two);
      check(fabs(wide_in(18) - w_one) < 0.01 && fabs(wide_in(17) - w_one) < 0.01,
            "slots 17/18 width changed after failed fork: 17=%g 18=%g (exp %g)", wide_in(17), wide_in(18), w_one);
      check(add_now(17, mstr(pb), 700), "recovery add(17, B) after clearing path fault must succeed");
      free(pb_canon);
      mb_host_face_clear(19);
      g_unlink(pa);
      g_unlink(pb);
      g_unlink(pc);
      g_free(pa);
      g_free(pb);
      g_free(pc);
    }

    // (alternating retries of two failing sets {A, B} on slot 17 and {B} on slot 18 while B fails AddFile:
    // B is refused as it is given, before touching cfg, so from BEFORE the very first failing call through 10
    // alternating retry rounds, face_rules_put and FcSetApplication nfont grow by strictly 0;
    // clearing the fault lets both slots recover and select their expected fonts)
    {
      char *aa = g_build_filename(dir, "alt_a.ttf", NULL);
      char *ab = g_build_filename(dir, "alt_b.ttf", NULL);
      check(renamed(first, "Invar Alt", aa) && renamed(second, "Invar Alt", ab), "prepare alt_a, alt_b");
      mb_host_face_clear(17);
      mb_host_face_clear(18);
      check(add_now(17, mstr(aa), 400), "slot 17 loads alt_a");
      char *ab_canon = realpath(ab, NULL);
      const char *ab_match = ab_canon ? ab_canon : ab;
      size_t rules_pre = face_rules_put;
      FcFontSet *fs_pre = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication);
      int nfont_pre = fs_pre ? fs_pre->nfont : 0;
      face_add_file_fail_hits = 0;
      face_add_file_fail_path = ab_match;
      check(!add_now(17, mstr(ab), 700), "round 0: slot 17 {A,B} fails on B");
      check(!add_now(18, mstr(ab), 400), "round 0: slot 18 {B} fails on B");
      size_t groups_r0 = face_groups_n;
      for (int i = 0; i < 10; i++) {
        check(!add_now(17, mstr(ab), 700), "alt retry %d: slot 17 fails on B", i);
        check(!add_now(18, mstr(ab), 400), "alt retry %d: slot 18 fails on B", i);
      }
      face_add_file_fail_path = NULL;
      FcFontSet *fs_post = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication);
      int nfont_post = fs_post ? fs_post->nfont : 0;
      check(face_add_file_fail_hits == 22, "alt retry expected 22 B hits (round 0 + 10 rounds), got %d",
            face_add_file_fail_hits);
      check(face_rules_put == rules_pre,
            "alt retry grew face_rules_put %zu -> %zu from pre-failure baseline (expected 0)", rules_pre,
            face_rules_put);
      check(nfont_post == nfont_pre,
            "alt retry grew FcSetApplication nfont %d -> %d from pre-failure baseline (expected 0)", nfont_pre,
            nfont_post);
      check(face_groups_n == groups_r0,
            "alt retry x10 grew face_groups_n %zu -> %zu (expected 0 growth)", groups_r0, face_groups_n);
      check(add_now(17, mstr(ab), 700) && add_now(18, mstr(ab), 400),
            "both alternating slots recover after clearing B fault");
      check(fabs(wide_in(18) - w_two) < 0.01,
            "slot 18 width after alt recovery: %g (exp %g)", wide_in(18), w_two);
      check(fabs(wide_in(17) - w_one) < 0.01 || fabs(wide_in(17) - w_two) < 0.01,
            "slot 17 width after alt recovery: %g (exp %g or %g)", wide_in(17), w_one, w_two);
      free(ab_canon);
      mb_host_face_clear(17);
      mb_host_face_clear(18);
      g_unlink(aa);
      g_unlink(ab);
      g_free(aa);
      g_free(ab);
    }

    // (TOCTOU countdown failure on real cfg after both files were read as given: slot 17/18 share A -> slot 17 adds B,
    // real cfg 2nd AddFile fails on B after A was written under alias N -> unrelated slot 19 loads C cleanly ->
    // retry resumes without re-adding A)
    {
      char *ta = g_build_filename(dir, "toctou_a.ttf", NULL);
      char *tb = g_build_filename(dir, "toctou_b.ttf", NULL);
      char *tc = g_build_filename(dir, "toctou_c.ttf", NULL);
      check(renamed(first, "Invar Toctou", ta) && renamed(second, "Invar Toctou", tb) &&
                renamed(second, "Invar Toctou", tc),
            "prepare toctou_a, toctou_b, toctou_c");
      mb_host_face_clear(17);
      mb_host_face_clear(18);
      mb_host_face_clear(19);
      check(add_now(17, mstr(ta), 400) && add_now(18, mstr(ta), 400),
            "slots 17/18 share toctou_a");
      face_add_file_fail_countdown = 2;
      check(!add_now(17, mstr(tb), 700), "TOCTOU 2nd AddFile on real cfg must fail");
      face_add_file_fail_countdown = 0;
      check(add_now(19, mstr(tc), 400), "slot 19 loads toctou_c after TOCTOU partial failure");
      check(fabs(wide_in(19) - w_two) < 0.01, "slot 19 isolated from toctou_a: %g (exp %g)", wide_in(19), w_two);
      check(add_now(17, mstr(tb), 700), "slot 17 resumes and finishes {toctou_a, toctou_b}");
      mb_host_face_clear(17);
      mb_host_face_clear(18);
      mb_host_face_clear(19);
      g_unlink(ta);
      g_unlink(tb);
      g_unlink(tc);
      g_free(ta);
      g_free(tb);
      g_free(tc);
    }

    // (FcConfig replacement: slot 18 loads a custom font -> FcConfigSetCurrent replaces global config ->
    // only slot 19 adds a new font -> slot 18 must be replayed onto the new FcConfig and keep its exact width)
    {
      char *ca = g_build_filename(dir, "cfg_slot18.ttf", NULL);
      char *cb = g_build_filename(dir, "cfg_slot19.ttf", NULL);
      check(renamed(second, "Invar CfgReplay", ca) && renamed(first, "Invar CfgReplay", cb),
            "prepare cfg_slot18 and cfg_slot19");
      mb_host_face_clear(18);
      mb_host_face_clear(19);
      check(add_now(18, mstr(ca), 700), "slot 18 loads cfg_slot18");
      double w18_before = wide_in(18);
      check(fabs(w18_before - w_two) < 0.01, "slot 18 initial width %g (exp %g)", w18_before, w_two);
      FcConfig *fresh = FcInitLoadConfigAndFonts();
      check(fresh && FcConfigSetCurrent(fresh), "FcConfigSetCurrent(fresh) succeeded");
      if (fresh) FcConfigDestroy(fresh);
      check(add_now(19, mstr(cb), 400), "slot 19 loads cfg_slot19 on new FcConfig");
      double w18_after = wide_in(18);
      double w19_after = wide_in(19);
      check(fabs(w18_after - w18_before) < 0.01,
            "slot 18 lost custom font after FcConfig replacement: %g vs before %g", w18_after, w18_before);
      check(fabs(w19_after - w_one) < 0.01,
            "slot 19 width on new FcConfig: %g (exp %g)", w19_after, w_one);
      mb_host_face_clear(18);
      mb_host_face_clear(19);
      g_unlink(ca);
      g_unlink(cb);
      g_free(ca);
      g_free(cb);
    }

    // (FcConfig replacement self-slot preservation: slot 17 exclusively holds A -> FcConfigSetCurrent(fresh) ->
    // appending B to slot 17 fails via fail_path -> slot 17's existing A must be replayed and keep width w_one ->
    // clearing fail_path lets slot 17 append B and recover)
    {
      char *sa = g_build_filename(dir, "self_a.ttf", NULL);
      char *sb = g_build_filename(dir, "self_b.ttf", NULL);
      check(renamed(first, "Invar SelfReplay", sa) && renamed(second, "Invar SelfReplay", sb),
            "prepare self_a and self_b");
      mb_host_face_clear(17);
      mb_host_face_clear(18);
      check(add_now(17, mstr(sa), 400), "slot 17 exclusively loads self_a");
      check(fabs(wide_in(17) - w_one) < 0.01, "slot 17 initial self_a width %g (exp %g)", wide_in(17), w_one);
      FcConfig *fresh = FcInitLoadConfigAndFonts();
      check(fresh && FcConfigSetCurrent(fresh), "FcConfigSetCurrent(fresh) for self-slot test");
      if (fresh) FcConfigDestroy(fresh);
      char *sb_canon = realpath(sb, NULL);
      face_add_file_fail_path = sb_canon ? sb_canon : sb;
      check(!add_now(17, mstr(sb), 700), "slot 17 append self_b fails on new FcConfig");
      face_add_file_fail_path = NULL;
      check(fabs(wide_in(17) - w_one) < 0.01,
            "slot 17 lost exclusive self_a after failed append on new FcConfig: %g (exp %g)", wide_in(17), w_one);
      // Also verify that appending a nonexistent path after FcConfigSetCurrent still syncs and replays slot 17!
      FcConfig *fresh2 = FcInitLoadConfigAndFonts();
      check(fresh2 && FcConfigSetCurrent(fresh2), "FcConfigSetCurrent(fresh2) for nonexistent-path replay test");
      if (fresh2) FcConfigDestroy(fresh2);
      check(!add_now(17, mstr("/nonexistent-invar-test-font.ttf"), 0),
            "nonexistent path append must fail");
      check(fabs(wide_in(17) - w_one) < 0.01,
            "slot 17 lost exclusive self_a after nonexistent-path append on new FcConfig: %g (exp %g)", wide_in(17),
            w_one);
      check(add_now(17, mstr(sb), 700), "slot 17 append self_b succeeds after clearing fault");
      check(fabs(wide_in(17) - w_one) < 0.01 || fabs(wide_in(17) - w_two) < 0.01,
            "slot 17 width after self-slot recovery: %g", wide_in(17));
      free(sb_canon);
      mb_host_face_clear(17);
      g_unlink(sa);
      g_unlink(sb);
      g_free(sa);
      g_free(sb);
    }

    // (FcConfig replacement pending-replay retry on same FcConfig: slot 18 holds A -> FcConfigSetCurrent(fresh) ->
    // fail_path=A makes slot 18 replay fail while slot 19 loads C -> clear fail_path -> another mb_host_face_add on
    // the SAME FcConfig retries pending replay and restores slot 18's exact width)
    {
      char *ra = g_build_filename(dir, "pend_a.ttf", NULL);
      char *rc = g_build_filename(dir, "pend_c.ttf", NULL);
      char *rd = g_build_filename(dir, "pend_d.ttf", NULL);
      check(renamed(second, "Invar PendReplay", ra) && renamed(first, "Invar PendReplay", rc) &&
                renamed(first, "Invar PendReplay", rd),
            "prepare pend_a, pend_c, pend_d");
      mb_host_face_clear(18);
      mb_host_face_clear(19);
      mb_host_face_clear(20);
      check(add_now(18, mstr(ra), 700), "slot 18 loads pend_a");
      check(fabs(wide_in(18) - w_two) < 0.01, "slot 18 initial pend_a width %g (exp %g)", wide_in(18), w_two);
      FcConfig *fresh = FcInitLoadConfigAndFonts();
      check(fresh && FcConfigSetCurrent(fresh), "FcConfigSetCurrent(fresh) for pending-replay test");
      if (fresh) FcConfigDestroy(fresh);
      char *ra_canon = realpath(ra, NULL);
      face_add_file_fail_path = ra_canon ? ra_canon : ra;
      check(add_now(19, mstr(rc), 400), "slot 19 loads pend_c while slot 18 replay fails");
      face_add_file_fail_path = NULL;
      // Trigger another face_take on the SAME FcConfig: face_replay_pending must replay slot 18.
      check(add_now(20, mstr(rd), 400), "slot 20 loads pend_d on same FcConfig to trigger pending replay");
      check(fabs(wide_in(18) - w_two) < 0.01,
            "slot 18 not restored by face_replay_pending on same FcConfig: %g (exp %g)", wide_in(18), w_two);
      check(fabs(wide_in(19) - w_one) < 0.01 && fabs(wide_in(20) - w_one) < 0.01,
            "slots 19/20 widths: 19=%g 20=%g (exp %g)", wide_in(19), wide_in(20), w_one);
      free(ra_canon);
      mb_host_face_clear(18);
      mb_host_face_clear(19);
      mb_host_face_clear(20);
      g_unlink(ra);
      g_unlink(rc);
      g_unlink(rd);
      g_free(ra);
      g_free(rc);
      g_free(rd);
    }

    // (what a file has none of is looked for as by the name it gives, which fontconfig may know for a code's or a serif's:
    // whichever of these the file has, all are as wide as asked for by that name)
    static const char *const words[] = {"\u0416\u0443\u043a", "\u03a9\u03bb", "\u05d0\u05d1", "\u0e01\u0e02", "\u2502\u2713"};
    static const char *const known[] = {"Luxi Mono", "Luxi Serif"};
    for (size_t k = 0; k < G_N_ELEMENTS(known); k++) {
      if (family_installed(known[k])) continue;
      mb_host_face_clear(18);
      check(renamed(first, known[k], like) && add_now(18, mstr(like), 0), "a file called %s taken", known[k]);
      for (size_t i = 0; i < G_N_ELEMENTS(words); i++) {
        double in_face = wide_as(words[i], NULL, 18), by_name = wide_as(words[i], known[k], 0);
        check(in_face == by_name, "'%s' in a file called %s: %g wide in its face, %g by its name", words[i], known[k],
              in_face, by_name);
      }
    }

    // (one with a face's name for its own, and one lying where no rule can say, which fontconfig complains of: each drawn
    // in its own file all the same)
    // (XML rule parse failure must fail closed: no AddFile, no slot switch, ready stays 0, and retry succeeds cleanly)
    {
      char *xa = g_build_filename(dir, "xml_fail_a.ttf", NULL);
      char *xb = g_build_filename(dir, "xml_fail_b.ttf", NULL);
      check(renamed(first, "Invar XmlFail", xa) && renamed(second, "Invar XmlFail", xb),
            "prepare xml_fail_a and xml_fail_b");
      mb_host_face_clear(17);
      check(add_now(17, mstr(xa), 400), "slot 17 loads xml_fail_a");
      char prev_family[128];
      strcpy(prev_family, faces[17].family);
      size_t groups_x0 = face_groups_n;
      size_t rules_x0 = face_rules_put;
      FcFontSet *fs_x0 = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication);
      int nfont_x0 = fs_x0 ? fs_x0->nfont : 0;
      face_rule_parse_fail_countdown = 1;
      check(!add_now(17, mstr(xb), 700), "XML rule parse failure must fail closed");
      face_rule_parse_fail_countdown = 0;
      FcFontSet *fs_x1 = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication);
      int nfont_x1 = fs_x1 ? fs_x1->nfont : 0;
      check(strcmp(faces[17].family, prev_family) == 0,
            "slot 17 family mutated on XML parse failure: '%s' vs '%s'", faces[17].family, prev_family);
      check(face_groups_n == groups_x0 + 1 && face_groups[groups_x0].rules_at == 0,
            "XML parse failure must leave a group with no rules");
      check(face_rules_put == rules_x0,
            "XML parse failure incremented face_rules_put %zu -> %zu", rules_x0, face_rules_put);
      check(nfont_x1 == nfont_x0,
            "XML parse failure leaked FcSetApplication nfont %d -> %d", nfont_x0, nfont_x1);
      check(fabs(wide_in(17) - w_one) < 0.01,
            "slot 17 width changed after XML parse failure: %g (exp %g)", wide_in(17), w_one);
      // Clearing the fault lets retry succeed and select the target alias.
      check(add_now(17, mstr(xb), 700), "retry after XML parse failure must succeed");
      check(strcmp(faces[17].family, face_groups[groups_x0].name) == 0,
            "slot 17 must switch to target alias '%s', got '%s'", face_groups[groups_x0].name, faces[17].family);
      check(fabs(wide_in(17) - w_one) < 0.01 || fabs(wide_in(17) - w_two) < 0.01,
            "slot 17 width after XML recovery: %g (exp %g or %g)", wide_in(17), w_one, w_two);
      mb_host_face_clear(17);
      face_rule_parse_fail_countdown = 1;
      check(!add_now(17, mstr(xb), 400), "solo XML rule parse failure must fail closed");
      face_rule_parse_fail_countdown = 0;
      check(!faces[17].has, "solo XML parse failure must leave slot 17 empty");
      check(add_now(17, mstr(xb), 400), "solo retry after XML parse failure must succeed");
      check(fabs(wide_in(17) - w_two) < 0.01,
            "slot 17 solo width after XML recovery: %g (exp %g)", wide_in(17), w_two);
      mb_host_face_clear(17);
      g_unlink(xa);
      g_unlink(xb);
      g_free(xa);
      g_free(xb);
    }

    // (a file of a name XML has no letter for (U+FFFE, U+FFFF), or whose CR is read back as a LF: refused, or drawn by the
    // face's own name, and never again one more of it kept)
    {
      static const char *const odd[] = {"odd\xEF\xBF\xBF.ttf", "odd\xEF\xBF\xBE.ttf", "odd\r.ttf",
                                       "odd\n.ttf",             "odd \t .ttf ",          "odd ]]> <!--&amp;.ttf"};
      for (size_t k = 0; k < G_N_ELEMENTS(odd); k++) {
        char *xo = g_build_filename(dir, odd[k], NULL);
        check(renamed(first, "Invar Odd", xo), "prepare a file of an odd name (%zu)", k);
        mb_host_face_clear(17);
        int nfont_a = -1;
        for (int r = 0; r < 11; r++) {
          mb_host_face_clear(17);
          int taken = mb_host_face_add(17, mstr(xo), 0);
          init();
          check(taken ? app_font_has_alias(FcConfigGetCurrent(), xo, faces[17].family) : !faces[17].has,
                "a file of an odd name (%zu) taken without the face's own name", k);
          FcFontSet *fs_o = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication);
          int nfont_o = fs_o ? fs_o->nfont : 0;
          if (r == 0) nfont_a = nfont_o;
          check(nfont_o == nfont_a, "a file of an odd name (%zu) given again grew nfont %d -> %d", k, nfont_a, nfont_o);
        }
        mb_host_face_clear(17);
        g_unlink(xo);
        g_free(xo);
      }
    }

    // (a face given files one after another: each scanned as it is given and once more for the face, all in one group by
    // one set of rules, however many, and words after are in the face)
    {
      enum { MANY = 5 };
      char *many[MANY];
      for (int i = 0; i < MANY; i++) {
        char leaf[32], family[32];
        snprintf(leaf, sizeof leaf, "many_%d.ttf", i), snprintf(family, sizeof family, "Invar Many %d", i);
        many[i] = g_build_filename(dir, leaf, NULL);
        check(renamed(first, family, many[i]), "prepare file %d of many", i);
      }
      mb_host_face_clear(17);
      init();
      size_t groups_n0 = face_groups_n, rules_n0 = face_rules_put;
      PangoFontMap *map = fontmap;
      face_files_scanned = 0;
      for (int i = 0; i < MANY; i++) check(mb_host_face_add(17, mstr(many[i]), 0), "file %d of many taken", i);
      check(face_files_scanned == MANY && fontmap == map, "%d files given: %d scans", MANY, face_files_scanned);
      check(fabs(wide_in(17) - w_one) < 0.01, "a face of many files is %g wide (exp %g)", wide_in(17), w_one);
      check(face_files_scanned == 2 * MANY, "a face of %d files: %d scans, want %d", MANY, face_files_scanned, 2 * MANY);
      check(face_groups_n == groups_n0 + 1 && face_rules_put == rules_n0 + 1, "a face of %d files: %zu groups, %zu rules",
            MANY, face_groups_n - groups_n0, face_rules_put - rules_n0);
      // (off the frames' thread nothing is shaped in a face not registered yet: left to the frames' one)
      mb_host_face_clear(18);
      check(mb_host_face_add(18, mstr(many[0]), 0), "face 18 taken");
      double out[64];
      moonbit_string_t word = mstr("Wimmill");
      int gen_now = mb_host_atlas_generation();
      check(mb_host_shape_detached(word, 40.0, 400, 18 << 8, out, 64, gen_now) == -1, "shaped in a face not registered");
      init();
      check(mb_host_shape_detached(word, 40.0, 400, 18 << 8, out, 64, gen_now) == 7, "not shaped in a face registered");
      mb_host_face_clear(17);
      mb_host_face_clear(18);
      // (a file that is another by the time it is registered: the face not drawn in it, nor given one more file, and
      // nothing kept of each try; put back, it is drawn)
      char *turned = g_build_filename(dir, "a_turned.ttf", NULL);
      check(renamed(first, "Invar Turned", turned) && mb_host_face_add(17, mstr(turned), 0) &&
                renamed(second, "Invar Other", turned),
            "a file changed once given");
      init();
      check(!faces[17].has, "a face drawn in a file that is not what it was given");
      int nfont_t = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication)->nfont;
      for (int i = 0; i < 10; i++) {
        check(!mb_host_face_add(17, mstr(many[1]), 0), "a face with a file changed given one more");
        init();
      }
      check(faces[17].slot_files_n == 1 && FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication)->nfont == nfont_t,
            "a face with a file changed keeps something of each try");
      check(renamed(first, "Invar Turned", turned), "the file put back");
      mb_host_face_clear(17);
      check(add_now(17, mstr(turned), 0), "a face not drawn in its file put back");
      check(fabs(wide_in(17) - w_one) < 0.01, "a file put back is %g wide (exp %g)", wide_in(17), w_one);
      // (and one another stood in the place of, its directory moved away and back: the very file it was)
      char *home = g_build_filename(dir, "home", NULL), *away = g_build_filename(dir, "away", NULL);
      char *moved = g_build_filename(home, "a.ttf", NULL);
      mb_host_face_clear(17);
      check(!g_mkdir(home, 0700) && renamed(first, "Invar Moved", moved) && mb_host_face_add(17, mstr(moved), 0) &&
                !g_rename(home, away) && !g_mkdir(home, 0700) && renamed(second, "Invar Other", moved),
            "a directory moved away");
      init();
      check(!faces[17].has, "a face drawn in a file that stands in another's place");
      check(!g_unlink(moved) && !g_rmdir(home) && !g_rename(away, home), "the directory moved back");
      mb_host_face_clear(17);
      check(add_now(17, mstr(moved), 0), "a face not drawn in its file moved back");
      g_unlink(moved), g_rmdir(home);
      g_free(home), g_free(away), g_free(moved);
      // (one that was drawn and is no font any more: refused one more until it is one again)
      mb_host_face_clear(17);
      check(add_now(17, mstr(turned), 0) && g_file_set_contents(turned, "no font", -1, NULL), "a file spoilt");
      check(!mb_host_face_add(17, mstr(many[1]), 0) && faces[17].slot_files_n == 1, "a face with a file spoilt given one more");
      check(renamed(first, "Invar Turned", turned) && add_now(17, mstr(many[1]), 0), "a file mended, one more not taken");
      // (one of its files gone before it is registered: drawn in the other; the file back, in it too)
      mb_host_face_clear(17);
      check(mb_host_face_add(17, mstr(many[1]), 0) && mb_host_face_add(17, mstr(turned), 0) && !g_unlink(turned),
            "a file gone once given");
      check(fabs(wide_in(17) - w_one) < 0.01, "a face with a file gone is %g wide in the other (exp %g)", wide_in(17), w_one);
      check(renamed(first, "Invar Turned", turned) && add_now(17, mstr(turned), 0), "a file back, not drawn in");
      // (written anew, a font of the same family, before it is registered: drawn as it is now)
      mb_host_face_clear(17);
      check(mb_host_face_add(17, mstr(turned), 0) && renamed(second, "Invar Turned", turned), "a file written anew");
      check(fabs(wide_in(17) - w_two) < 0.01, "a file written anew is %g wide (exp %g)", wide_in(17), w_two);

      // (and once it was drawn, by the letters it has now)
      mb_host_face_clear(17);
      check(renamed(first, "Invar Letters", turned) && digits_alone(turned) && add_now(17, mstr(turned), 0) &&
                !drawn_from(17, turned),
            "a file of digits alone");
      check(renamed(first, "Invar Letters", turned) && add_now(17, mstr(turned), 0) && drawn_from(17, turned),
            "a file given letters is drawn by those it had");

      // (a rule of the user's own takes the family off a file as it is scanned: not drawn, and scanned once)
      static const char rule[] =
          "<?xml version=\"1.0\"?><!DOCTYPE fontconfig SYSTEM \"urn:fontconfig:fonts.dtd\"><fontconfig><match target=\"scan\">"
          "<test name=\"family\"><string>Invar Ruled</string></test><edit name=\"family\" mode=\"assign\"><string>Invar "
          "Else</string></edit></match></fontconfig>";
      check(FcConfigParseAndLoadFromMemory(FcConfigGetCurrent(), (const FcChar8 *)rule, FcTrue) &&
                renamed(first, "Invar Ruled", turned),
            "a user's rule");
      nfont_t = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication)->nfont;
      for (int i = 0; i < 5; i++) {
        mb_host_face_clear(17);
        check(!add_now(17, mstr(turned), 0), "a face drawn in a file its rule took the name off");
      }
      check(FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication)->nfont <= nfont_t + 1,
            "a file that does not take its name scanned at each try");
      // (beside another: the face is drawn in that one, whichever was given first)
      check(renamed(second, "Invar Ruled", turned), "a file of another width under the rule");
      for (int last = 0; last < 2; last++) {
        mb_host_face_clear(17);
        check(mb_host_face_add(17, mstr(last ? many[1] : turned), 0) && mb_host_face_add(17, mstr(last ? turned : many[1]), 0),
              "two files taken, one under the rule");
        check(fabs(wide_in(17) - w_one) < 0.01, "a face with a file ruled out is %g wide in the other (exp %g)",
              wide_in(17), w_one);
      }

      // (two files, the second not scanned, and its path given rules of another face's since: the first's are put again)
      mb_host_face_clear(17);
      check(mb_host_face_add(17, mstr(many[2]), 0) && mb_host_face_add(17, mstr(many[3]), 0), "two files taken");
      face_add_file_fail_countdown = 2;
      init();
      check(face_add_file_fail_countdown == 0 && !faces[17].has, "the second file scanned");
      check(add_now(16, mstr(many[3]), 0), "the second file in a face of its own");
      check(faces[17].has && add_now(17, mstr(many[3]), 0), "a face not drawn for the rules of another");

      // (registered late, words set in what it was before: their keys are of that, and new ones are made. Registered as
      // it should be, it moves nothing on once more)
      double was[4 * 7], now[4 * 7];
      moonbit_string_t whole = mstr("Wimmill");
      double *row = test_alloc(4 * 7, sizeof *row);
      static const int late[] = {5, 18};
      for (size_t i = 0; i < G_N_ELEMENTS(late); i++) {
        int f = late[i];
        mb_host_face_clear(f);
        check(add_now(f, mstr(many[0]), 0), "face %d drawn", f);
        face_add_file_fail_countdown = 1;
        check(mb_host_face_add(f, mstr(many[i + 1]), 0), "face %d taken", f);
        int gen0 = mb_host_atlas_generation();
        check(mb_host_shape(whole, 40.0, 400, f << 8, row) == 7 && face_add_file_fail_countdown == 0,
              "words in a face not registered");
        check(!faces[f].in, "face %d registered, its file not scanned", f);
        check(mb_host_atlas_generation() == gen0, "a face not registered moved the generation on");
        memcpy(was, row, sizeof was);
        check(mb_host_face_add(20, mstr(many[4]), 0), "face 20 taken");
        check(mb_host_shape(whole, 40.0, 400, f << 8, row) == 7 && faces[f].in, "words in a face registered late");
        check((mb_host_atlas_generation() != gen0) == (f < MB_FACE_TRY), "face %d registered late: generation %d -> %d", f,
              gen0, mb_host_atlas_generation());
        mb_host_shape(whole, 40.0, 400, f << 8, row);
        memcpy(now, row, sizeof now);
        if (f >= MB_FACE_TRY) check(was[3] != now[3], "a face registered late goes by the keys it had before");
        mb_host_face_clear(f);
        check(mb_host_face_add(f, mstr(many[4]), 0), "face %d taken again", f);
        gen0 = mb_host_atlas_generation();
        init();
        check(mb_host_atlas_generation() == gen0, "a face registered as given moved the generation on");
        mb_host_face_clear(f);
        mb_host_face_clear(20);
      }
      free((uint32_t *)row - 2);

      // (another configuration, with a font more, taken up by an add that is refused: a thread off the frames' one, that
      // shaped in the one before, finds the font)
      check(renamed(second, "Invar Only Here", turned), "a family's file");
      char ui[sizeof family_ui];
      strcpy(ui, family_ui);
      mb_text_set_family("Invar Only Here");
      strcpy(face_ui, "Invar Only Here");  // (not the family fontconfig has in its place)
      gen_now = mb_host_atlas_generation();
      check(mb_host_shape_detached(word, 40.0, 400, 0, was, 4 * 7, gen_now) == 7, "words off the frames' thread");
      FcConfig *more = FcInitLoadConfigAndFonts();
      check(more && FcConfigAppFontAddFile(more, (const FcChar8 *)turned) && FcConfigSetCurrent(more), "a font more");
      if (more) FcConfigDestroy(more);
      check(!mb_host_face_add(20, mstr("/nonexistent-invar-test-font.ttf"), 0), "no file taken");
      init();
      double want = wide_as("Wimmill", "Invar Only Here", 0), got = 0;
      check(mb_host_shape_detached(word, 40.0, 400, 0, now, 4 * 7, gen_now) == 7, "words off the frames' thread after");
      for (int i = 0; i < 7; i++) got += now[4 * i + 2];
      check(fabs(want - got) < 0.1, "off the frames' thread %g wide in the configuration before, %g in this", got, want);
      mb_text_set_family(ui);

      mb_host_face_clear(16);
      g_unlink(turned);
      g_free(turned);
      mb_host_face_clear(17);
      for (int i = 0; i < MANY; i++) {
        g_unlink(many[i]);
        g_free(many[i]);
      }
    }

    // (External FcConfigAppFontClear on the SAME FcConfig: re-adding a previously registered file must detect that its
    // alias is no longer in FcSetApplication, reload it, and restore exact width)
    {
      mb_host_face_clear(17);
      check(add_now(17, mstr(one), 0), "pre-clear slot 17 loads one");
      check(fabs(wide_in(17) - w_one) < 0.01, "pre-clear slot 17 width %g (exp %g)", wide_in(17), w_one);
      FcConfigAppFontClear(FcConfigGetCurrent());
      fontmap_let_go();
      mb_host_face_clear(17);
      check(add_now(17, mstr(one), 0), "post-FcConfigAppFontClear slot 17 reloads one");
      FcFontSet *cur_fs = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication);
      int found_alias = 0;
      char *one_canon = realpath(one, NULL);
      const char *one_path = one_canon ? one_canon : one;
      for (int k = 0; cur_fs && k < cur_fs->nfont; k++) {
        FcChar8 *fp = NULL, *fam = NULL;
        if (FcPatternGetString(cur_fs->fonts[k], FC_FILE, 0, &fp) != FcResultMatch) continue;
        if (strcmp((const char *)fp, one_path) != 0) continue;
        for (int v = 0; FcPatternGetString(cur_fs->fonts[k], FC_FAMILY, v, &fam) == FcResultMatch; v++) {
          if (strcmp((const char *)fam, faces[17].family) == 0) found_alias = 1;
        }
      }
      free(one_canon);
      check(found_alias, "post-FcConfigAppFontClear FcSetApplication missing alias '%s' for one", faces[17].family);
      check(fabs(wide_in(17) - w_one) < 0.01,
            "post-FcConfigAppFontClear slot 17 width %g (exp %g)", wide_in(17), w_one);
      mb_host_face_clear(17);
    }

    char *odd = g_build_filename(dir, "od\033d.ttf", NULL);
    mb_host_face_clear(18);
    check(renamed(first, "INVAR-FACE-1 Own", like) && add_now(18, mstr(like), 0),
          "a file called INVAR-FACE-1 Own taken");
    check(drawn_from(18, like), "a file called INVAR-FACE-1 Own is not drawn in itself");
    // A path containing an illegal XML 1.0 control character (\033) fails Fontconfig XML rule parse and fails closed.
    check(renamed(first, "Invar Odd", odd) && !add_now(18, mstr(odd), 0),
          "a path with illegal XML 1.0 byte must fail closed");
    check(drawn_from(18, like), "slot 18 kept prior font after illegal-XML path fail-closed");
    g_unlink(odd);
    g_free(odd);

    // (a file of several families, a collection: a face given it is set in the first of them, the others not called so)
    for (guint i = 0; i < files->len; i++) {
      const char *file = files->pdata[i];
      if (!g_str_has_suffix(file, ".ttc") && !g_str_has_suffix(file, ".otc")) continue;
      mb_host_face_clear(19);
      check(add_now(19, mstr(file), 0), "face 19 taken from a collection");
      FcFontSet *cur_given = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication);
      check(cur_given != NULL, "collection test: FcSetApplication must not be NULL");
      int matched = 0;
      for (int k = 0; cur_given && k < cur_given->nfont; k++) {
        FcChar8 *of = NULL, *own = NULL, *too = NULL;
        if (FcPatternGetString(cur_given->fonts[k], FC_FILE, 0, &of) != FcResultMatch || strcmp((char *)of, file)) continue;
        matched++;
        FcPatternGetString(cur_given->fonts[k], FC_FAMILY, 0, &own);
        int called = 0, face_names = 0;
        for (int v = 0; FcPatternGetString(cur_given->fonts[k], FC_FAMILY, v, &too) == FcResultMatch; v++) {
          called |= strcmp((char *)too, faces[19].family) == 0;
          face_names += strncmp((char *)too, FACE_NAME, strlen(FACE_NAME)) == 0;
        }
        check(face_names <= 1, "collection pattern has %d FACE_NAME aliases (> 1)", face_names);
        check(called == !strcmp((char *)own, faces[19].files), "a collection of %s: its %s %s", faces[19].files, own,
              called ? "called by the face's name" : "not called by the face's name");
      }
      check(matched > 0, "collection file %s matched 0 patterns in FcSetApplication", file);
      break;
    }

    PangoFontFamily **fams = NULL;
    int n = 0;
    init();
    pango_font_map_list_families(fontmap, &fams, &n);
    for (int i = 0; i < n; i++) {
      const char *f = pango_font_family_get_name(fams[i]);
      check(strncmp(f, FACE_NAME, strlen(FACE_NAME)) != 0, "'%s' listed among the families", f);
    }
    g_free(fams);
    g_free(fam);
    for (int f = 17; f <= 19; f++) mb_host_face_clear(f);
    printf("faces_of_one_name: %s\n", failures == before ? "ok" : "FAILED");
  }
  g_ptr_array_free(files, TRUE);
  g_unlink(one), g_unlink(two), g_unlink(like);
  // (and what fontconfig read of them: no words after this are set in a file that is gone)
  FcConfigAppFontClear(FcConfigGetCurrent());
  fontmap_let_go();
  if (dir) g_rmdir(dir);
  g_free(one), g_free(two), g_free(like), g_free(dir);
}

static void atlas_lost(void) {
  int before = failures;
  int gen = mb_host_atlas_generation();
  mb_text_atlas_lost();
  check(mb_host_atlas_generation() != gen, "atlases lost kept the glyphs' generation");
  printf("atlas_lost: %s\n", failures == before ? "ok" : "FAILED");
}

// A halo's cover (A8) put where it lies in the words' atlas, in order with the glyphs; none where it lies outside the
// pages the atlas has or its bytes are short. A glyph's picture given back as RGBA, its cover in all four.
// A frame of the window keeping r: the glyph key drawn and put, its queue refusing it or not.
static void two_windows_frame(mb_text_refusals *r, int32_t key, int refuse) {
  double o[8] = {0};
  mb_text_window(r);
  mb_text_set_scale(text_scale);
  mb_host_glyph(key, o);
  put_refuse = refuse;
  mb_host_glyph_put(key, 0, 0);
  put_refuse = 0;
  mb_text_window(NULL);
}

static void atlas_put_and_picture(void) {
  int before = failures;
  int side = MB_ATLAS;
  moonbit_bytes_t px = moonbit_make_bytes(6 * 4, 0);
  for (int i = 0; i < 24; i++) px[i] = (uint8_t)(10 + i);
  pages_now = 2;
  put_n = 0;
  check(mb_host_atlas_put(5, side + 7, 6, 4, px) == 1, "a cover on page 1 of 2 not put");
  check(put_n == 1 && put_colour == 0 && put_x == 5 && put_y == side + 7 && put_w == 6 && put_h == 4,
        "put as (%d) colour %d at %d,%d %dx%d", put_n, put_colour, put_x, put_y, put_w, put_h);
  check(put_first == 10 && put_last == 33, "its bytes as given: %d..%d", put_first, put_last);
  put_n = 0;
  check(mb_host_atlas_put(5, 2 * side, 6, 4, px) == 0, "a cover on page 2 of 2 put");
  check(mb_host_atlas_put(side - 5, 0, 6, 4, px) == 0, "a cover past the page's right put");
  check(mb_host_atlas_put(0, side - 3, 6, 4, px) == 0, "a cover across two pages put");
  check(mb_host_atlas_put(-1, 0, 6, 4, px) == 0, "a cover left of the atlas put");
  check(mb_host_atlas_put(INT_MAX - 2, 0, 6, 4, px) == 0, "a cover at x near INT_MAX put");
  check(mb_host_atlas_put(0, side - 2, 6, INT_MAX - 1, px) == 0, "a cover INT_MAX tall put");
  check(mb_host_atlas_put(0, 0, INT_MAX, 4, px) == 0, "a cover INT_MAX wide put");
  check(mb_host_atlas_put(0, INT_MAX - 2, 6, 4, px) == 0, "a cover at y near INT_MAX put");
  check(mb_host_atlas_put(0, 0, 0, 4, px) == 0, "an empty cover put");
  check(mb_host_atlas_put(0, 0, 6, 5, px) == 0, "a cover of 30 pixels put from 24 bytes");
  check(put_n == 0, "%d refused covers put all the same", put_n);
  // (a queue with no memory for it: refused, worth asking again)
  put_refuse = 1;
  check(mb_host_atlas_put(5, 7, 6, 4, px) == 0, "a cover the queue could not take said put");
  put_refuse = 0;
  check(mb_host_atlas_put(5, 7, 6, 4, px) == 1, "a cover not put once the queue takes it again");
  pages_now = 1;

  // a glyph's picture, the one held (mb_host_glyph's), RGBA with its cover in all four; none for another key
  uint16_t one[] = {'W'};
  moonbit_string_t w = moonbit_make_string_raw(1);
  memcpy(w, one, sizeof one);
  int32_t key = mb_host_text_key(w, 24.0, 700, 0);
  double out[8] = {0};
  mb_host_glyph(key, out);
  check(held_key == key && held_px && !held_colour && held_w > 2 && held_h > 2, "glyph %d not held as a mask", key);
  if (held_px) {
    int n = held_w * held_h, cover = 0, same = 1;
    moonbit_bytes_t pic = moonbit_make_bytes(n * 4, 7);
    check(mb_host_glyph_picture(key, pic) == 1, "the held glyph's picture not given");
    for (int i = 0; i < n; i++) {
      cover += held_px[i] > 0;
      for (int c = 0; c < 4; c++) same &= pic[i * 4 + c] == held_px[i];
    }
    check(cover > 20 && same, "picture not its cover in all four (%d covered, same %d)", cover, same);
    moonbit_bytes_t small = moonbit_make_bytes(n * 4 - 1, 0);
    check(mb_host_glyph_picture(key, small) == 0, "a picture given into too few bytes");
    check(mb_host_glyph_picture(key + 1, pic) == 0, "a picture given for a glyph not held");
  }
  // (a glyph the queue could not take: the generation moves on, so it is drawn and put again, not drawn from an empty
  // place, and a frame is asked for to do it: once however many are refused in a frame; none where that frame is
  // refused too, till a frame goes by with none refused; one it takes moves nothing)
  {
    double o[8] = {0};
    mb_text_set_scale(text_scale);  // (a frame begins)
    int gen0 = mb_host_atlas_generation();
    int asked0 = frames_asked;
    for (int i = 0; i < 2; i++) {
      mb_host_glyph(key, o);
      put_refuse = 1;
      mb_host_glyph_put(key, 0, 0);
      put_refuse = 0;
    }
    int gen1 = mb_host_atlas_generation();
    check(gen1 == gen0 + 1, "two refused in a frame advanced generation by %d", gen1 - gen0);
    check(frames_asked == asked0 + 1, "two refused in a frame asked %d frames", frames_asked - asked0);
    // (the frame asked for, refused too: nothing more asked)
    mb_text_set_scale(text_scale);
    mb_host_glyph(key, o);
    put_refuse = 1;
    mb_host_glyph_put(key, 0, 0);
    put_refuse = 0;
    check(frames_asked == asked0 + 1, "the frame drawn to put them back, refused too, asked %d more",
          frames_asked - asked0 - 1);
    check(mb_host_atlas_generation() == gen1, "the refused retry advanced the generation");
    // More input while memory is tight: neither a generation change nor another wake.
    put_refuse = 1;
    for (int frame = 3; frame <= 5; frame++) {
      mb_text_set_scale(text_scale);
      check(mb_host_atlas_generation() == gen1, "generation on input frame %d", frame);
      mb_host_glyph(key, o);
      mb_host_glyph_put(key, 0, 0);
      check(mb_host_atlas_generation() == gen1 && frames_asked == asked0 + 1, "refused input frame %d", frame);
    }
    put_refuse = 0;
    // The queue has room again: re-place the glyphs in this frame without asking for another one.
    mb_text_set_scale(text_scale);
    int gen2 = mb_host_atlas_generation();
    check(gen2 == gen1 + 1, "the queue recovered without re-placing its glyphs");
    mb_host_glyph(key, o);
    put_n = 0;
    mb_host_glyph_put(key, 0, 0);
    check(put_n == 1 && mb_host_atlas_generation() == gen2, "a glyph put again: %d puts, generation moved %d", put_n,
          mb_host_atlas_generation() != gen2);
    check(frames_asked == asked0 + 1, "a glyph taken asked a frame");
    // (refused again after a frame with none refused: asked again)
    mb_text_set_scale(text_scale);
    mb_host_glyph(key, o);
    put_refuse = 1;
    mb_host_glyph_put(key, 0, 0);
    put_refuse = 0;
    check(frames_asked == asked0 + 2, "refused after a frame with none refused asked %d frames",
          frames_asked - asked0 - 1);
    check(mb_host_atlas_generation() == gen2 + 1, "a clean frame did not rearm the generation");
    mb_text_set_scale(text_scale);
    mb_text_set_scale(text_scale);
  }
  // (two windows, each its own: one refused on frame after frame while the other's frames go by with none refused asks
  // once; each one's first refusal asked for, though the other's is waiting)
  {
    mb_text_refusals a = {0}, b = {0};
    int asked0 = frames_asked;
    int gen = mb_host_atlas_generation();
    for (int round = 0; round < 8; round++) {
      two_windows_frame(&a, key, 1);
      two_windows_frame(&b, key, 0);
      check(mb_host_atlas_generation() == gen + 1, "generation after refused frame %d", round + 1);
    }
    check(frames_asked == asked0 + 1, "one window refused 8 frames between another's asked %d frames",
          frames_asked - asked0);
    mb_text_refusals c = {0}, d = {0};
    asked0 = frames_asked;
    two_windows_frame(&c, key, 1);
    two_windows_frame(&d, key, 1);
    check(frames_asked == asked0 + 2, "two windows' first refusals asked %d frames", frames_asked - asked0);
    mb_text_set_scale(text_scale);
    mb_text_set_scale(text_scale);
  }
  // Room for one copy need not mean the whole frame fits. Do not invalidate on every input
  // if the queue fills up again after the capacity check.
  {
    mb_text_refusals a = {0};
    int gen = mb_host_atlas_generation(), asked0 = frames_asked;
    double o[8] = {0};
    mb_text_window(&a);
    for (int i = 0; i < 8; i++) {
      mb_text_set_scale(text_scale);
      check(mb_host_atlas_generation() == gen + (i < 2 ? i : 2), "partial recovery frame %d", i);
      mb_host_glyph(key, o);
      put_refuse = 1;
      mb_host_glyph_put(key, 0, 0);
      put_refuse = 0;
    }
    check(frames_asked == asked0 + 1, "partial recovery asked for more frames");
    mb_text_window(NULL);
  }
  // An empty flush after a failed layer does not heal that window. Another window's success and a context
  // rebuild neither spend its retry nor arm it again.
  {
    mb_text_refusals a = {0}, b = {0};
    int asked0 = frames_asked;
    int gen = mb_host_atlas_generation();
    for (int i = 0; i < 3; i++) {
      mb_text_window(&a);
      mb_text_set_scale(text_scale);
      check(mb_text_atlas_uploaded(1, 0) == (i != 0) && mb_text_atlas_uploaded(0, 0) == (i != 0),
            "a lost layer should hold only the first frame at the same limits");
      mb_text_window(&b);
      mb_text_set_scale(text_scale);
      check(mb_text_atlas_uploaded(0, 0), "another window inherited a failed upload");
      check(mb_host_atlas_generation() == gen + 1, "generation after failed layer %d", i + 1);
    }
    mb_text_atlas_lost();
    check(mb_host_atlas_generation() == gen + 2, "a context rebuild did not invalidate the atlas");
    check(frames_asked == asked0 + 1, "a failed window asked %d frames", frames_asked - asked0);
    check(!mb_text_atlas_uploaded(1, 0) && frames_asked == asked0 + 2, "second window lost its retry");
    mb_text_window(&a);
    mb_text_set_scale(text_scale);
    check(!mb_text_atlas_uploaded(1, 0) && frames_asked == asked0 + 3,
          "a context rebuild on another window did not rearm this window");
    mb_text_set_scale(text_scale);
    check(mb_text_atlas_uploaded(1, 0), "a persistent loss froze this window");
    check(mb_host_atlas_generation() == gen + 4, "a persistent loss invalidated the atlas");
    check(!mb_text_atlas_uploaded(1, 1) && !mb_text_atlas_uploaded(1, 1) && !mb_text_atlas_uploaded(0, 0),
          "a second atlas lowered its limit during a later flush");
    check(frames_asked == asked0 + 4, "lower limits need one replacement per frame");
    check(mb_host_atlas_generation() == gen + 5, "lower limits must invalidate exactly once per frame");
    mb_text_set_scale(text_scale);
    check(!mb_text_atlas_uploaded(1, 1) && frames_asked == asked0 + 5, "a lower page cap needs another layout");
    check(mb_host_atlas_generation() == gen + 6, "a lower page cap did not invalidate the atlas");
    mb_text_set_scale(text_scale);
    check(mb_text_atlas_uploaded(0, 0), "clean replacement rejected");
    mb_text_set_scale(text_scale);
    check(!mb_text_atlas_uploaded(1, 0) && frames_asked == asked0 + 6, "clean window did not reset the retry");
    // Two glyphs refused in the first frame must not arm unrecovered backoff; a clean retry clears asked.
    double o[8] = {0};
    mb_text_refusals two_same = {0};
    mb_text_window(&two_same);
    mb_text_set_scale(text_scale);
    int gen_s = mb_host_atlas_generation();
    int asked_s = frames_asked;
    mb_host_glyph(key, o);
    put_refuse = 1;
    mb_host_glyph_put(key, 0, 0);
    mb_host_glyph(key, o);
    mb_host_glyph_put(key, 0, 0);
    put_refuse = 0;
    check(frames_asked == asked_s + 1 && mb_host_atlas_generation() == gen_s + 1,
          "two first-frame refusals asked %d frames", frames_asked - asked_s);
    mb_text_set_scale(text_scale);  // clean retry frame
    mb_text_set_scale(text_scale);  // clears asked because unrecovered was not armed
    check(two_same.asked == 0 && !two_same.unrecovered, "two first-frame refusals prematurely armed backoff");
    usleep(520 * 1000);
    check(mb_host_atlas_generation() == gen_s + 1,
          "generation spuriously advanced after clean retry of two first-frame refusals");
    mb_text_window(NULL);
  }
  printf("atlas_put_and_picture: %s\n", failures == before ? "ok" : "FAILED");
}

static void local_fonts(void) {
  int before = failures;
  moonbit_string_t a = mb_host_local_font_families();
  moonbit_string_t b = mb_host_local_font_families();
  char *sa = cstr(a), *sb = cstr(b);
  check(sa && sa[0] == '[' && !strcmp(sa, sb), "local families not one cached JSON array");
  g_free(sa), g_free(sb);

  struct timespec t0, t1;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  moonbit_string_t first = mb_host_local_font_info();
  clock_gettime(CLOCK_MONOTONIC, &t1);
  double ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
  check(Moonbit_array_length(first) == 0, "local font info answered at once (%d chars): not scanned off the thread",
        Moonbit_array_length(first));
  check(ms < 50.0, "local font info's first call took %.1f ms (the scan on the calling thread?)", ms);
  char *info = NULL;
  for (int i = 0; i < 3000 && !info; i++) {
    moonbit_string_t s = mb_host_local_font_info();
    if (Moonbit_array_length(s) > 0) info = cstr(s);
    else g_usleep(10 * 1000);
  }
  check(info != NULL, "local font info never came (30 s)");
  if (info) {
    size_t len = strlen(info);
    check(len >= 2 && info[0] == '[' && info[len - 1] == ']', "local font info not a JSON array: %.60s", info);
    check(len == 2 || strstr(info, "\"name\":") != NULL, "local font info without names: %.60s", info);
    check(len == 2 || strstr(info, "\"cjk\":") != NULL, "local font info without cjk: %.60s", info);
    // (the worker publishes local_font_info_cache before calling g_idle_add(local_font_info_wake, NULL), so under load
    // the wake may arrive briefly after info becomes non-empty: pump the main loop with a short bounded sleep)
    for (int i = 0; i < 200 && !frames_asked; i++) {
      if (!g_main_context_iteration(NULL, FALSE)) g_usleep(5 * 1000);
    }
    check(frames_asked > 0, "local font info came without a frame asked for");
    printf("local_fonts: %s (%zu bytes of metadata, first call %.2f ms)\n", failures == before ? "ok" : "FAILED", len, ms);
    g_free(info);
  }
}

// Ligatures set before any text (init: no Pango font map yet) neither crash nor get lost: the faces' state is kept,
// a try face's generation moves on, and the face shapes without them once it is named and text first asks.
static void ligatures_before_init(void) {
  int before = failures;
  check(fontmap == NULL && ctx == NULL, "Pango's font map made before the test's first call");
  int gen = generation, fg = face_gen[17];
  mb_host_face_set_ligatures(3, 0);
  mb_host_face_set_ligatures(17, 0);
  check(fontmap == NULL && ctx == NULL, "ligatures before init made the font map");
  check(faces[3].no_lig == 1 && faces[17].no_lig == 1, "ligatures off before init not kept (3: %d, 17: %d)",
        faces[3].no_lig, faces[17].no_lig);
  check(face_gen[17] == fg + 1, "try face 17's generation %d before init, want %d", face_gen[17], fg + 1);
  check(generation != gen, "face 3's ligatures off before init kept the words' generation");
  char *fam = some_family();
  if (fam) {
    check(mb_host_face_add_family(17, mstr(fam)), "face 17 not taken after ligatures set before init");
    check(faces[17].no_lig == 1, "naming face 17 turned its ligatures back on");
    uint16_t word[] = {'o', 'f', 'f', 'i', 'c', 'e'};
    moonbit_string_t w = moonbit_make_string_raw(6);
    memcpy(w, word, sizeof word);
    double *out = test_alloc(4 * 16, sizeof(double));
    check(mb_host_shape(w, 15.0, 400, 17 << 8, out) > 0, "face 17 shaped nothing with ligatures set before init");
    PangoLayout *l = make_layout("office", 6, 15.0, 400, 17 << 8);
    PangoAttrList *attrs = pango_layout_get_attributes(l);
    char *feat = NULL;
    if (attrs) {
      PangoAttrIterator *it = pango_attr_list_get_iterator(attrs);
      PangoAttribute *a = pango_attr_iterator_get(it, PANGO_ATTR_FONT_FEATURES);
      if (a) feat = g_strdup(((PangoAttrFontFeatures *)a)->features);
      pango_attr_iterator_destroy(it);
    }
    check(feat && strstr(feat, "calt=0") && strstr(feat, "liga=0"), "face 17's layout features '%s', want calt/liga off",
          feat ? feat : "(none)");
    g_free(feat);
    g_object_unref(l);
    mb_host_face_clear(17);
    g_free(fam);
  }
  mb_host_face_set_ligatures(3, 1);
  printf("ligatures_before_init: %s\n", failures == before ? "ok" : "FAILED");
}

// mb_host_font_cap_height: an H's ink top over its baseline, below the font's ascent, twice as high at twice the size.
static void cap_height(void) {
  double m[6];
  mb_host_font_metrics(16.0, 400, 0, m);
  double cap = mb_host_font_cap_height(16.0, 400, 0);
  check(cap > 0.6 * 16.0 && cap < 0.8 * 16.0, "16pt cap height %g not 0.6..0.8 em", cap);
  check(cap < m[0], "cap height %g not below the ascent %g", cap, m[0]);
  double cap32 = mb_host_font_cap_height(32.0, 400, 0);
  check(fabs(cap32 - 2.0 * cap) < 0.5, "32pt cap height %g, 16pt's %g", cap32, cap);
  double semi = mb_host_font_cap_height(11.0, 600, 0);
  check(semi > 0.6 * 11.0 && semi < 0.8 * 11.0, "11pt semibold cap height %g not 0.6..0.8 em", semi);
}

// The line keeps Pango's height. Its middle is the glyph's ink middle, or the font's own where it has no such ink.
static int check_line(PangoFont *f, uint32_t cp, const double *got, const char *name) {
  PangoFontMetrics *m = pango_font_get_metrics(f, NULL);
  double up = metric(pango_font_metrics_get_ascent(m)), down = metric(pango_font_metrics_get_descent(m));
  pango_font_metrics_unref(m);
  check(got[0] + got[1] == up + down, "%s's line %g + %g, Pango's %g + %g", name, got[0], got[1], up, down);
  hb_font_t *hb = pango_font_get_hb_font(f);
  hb_codepoint_t gid;
  hb_glyph_extents_t ink;
  if (hb_font_get_nominal_glyph(hb, cp, &gid) && gid && hb_font_get_glyph_extents(hb, gid, &ink) && ink.height < 0) {
    FcMatrix *matrix = NULL;
    double y = FcPatternGetMatrix(pango_fc_font_get_pattern(PANGO_FC_FONT(f)), FC_MATRIX, 0, &matrix) == FcResultMatch
                   ? matrix->yy : 1;
    double mid = (ink.y_bearing + ink.height / 2.0) * y / PANGO_SCALE;
    double half = (up + down) / 2.0;
    if (ink.y_bearing * y >= 1 && mid > -half && mid <= half) {
      // Each edge is truncated to a Pango unit when scaled.
      check(fabs((got[0] - got[1]) / 2.0 - mid) < metric(1), "%s's middle %g, U+%04X ink middle %g", name,
            (got[0] - got[1]) / 2.0, cp, mid);
      return 1;
    }
  }
  check(got[0] == up && got[1] == down, "%s without usable U+%04X: %g %g, Pango's %g %g", name, cp, got[0], got[1], up, down);
  return 0;
}

// Each family's line centred on its capitals, fontconfig asked once a font: no text laid out for it.
static void metrics_line(void) {
  int before = failures, n = 0, caps = 0;
  init();
  PangoFontFamily **fams = NULL;
  pango_font_map_list_families(fontmap, &fams, &n);
  for (int i = 0; i < n; i++) {
    for (int weight = 400; weight <= 700; weight += 300) {
      PangoFontDescription *d = desc_with(pango_font_family_get_name(fams[i]), 15.5, weight, 0);
      double got[3];
      long asked = fc_matches;
      own_metrics(d, 15.5, got);
      check(fc_matches - asked <= 1, "%s's line: fontconfig asked %ld times", pango_font_family_get_name(fams[i]),
            fc_matches - asked);
      PangoFont *f = pango_context_load_font(ctx, d);
      caps += check_line(f, 'H', got, pango_font_family_get_name(fams[i]));
      g_object_unref(f);
      pango_font_description_free(d);
    }
  }
  g_free(fams);
  check(caps > 0, "no capital H measured");
  printf("metrics_line: %s (%d families, %d capitals)\n", failures == before ? "ok" : "FAILED", n, caps);
}

// The Han fallback's own ascent can leave much more room above an ideograph than below it.
static void metrics_han(void) {
  int before = failures, centred = 0;
  for (int size = 12; size <= 13; size++) {
    double got[6];
    mb_host_font_metrics(size, 400, 0, got);
    PangoFontDescription *d = desc_for(size, 400, 0);
    PangoFontset *fs = pango_context_load_fontset(ctx, d, pango_language_from_string("zh-cn"));
    PangoFont *han = fs ? pango_fontset_get_font(fs, 0x56FD) : NULL;
    if (han) {
      centred += check_line(han, 0x56FD, got + 3, "Han");
      g_object_unref(han);
    } else {
      check(got[3] == got[0] && got[4] == got[1], "no Han font: expected the face's own line");
    }
    if (fs) g_object_unref(fs);
    pango_font_description_free(d);
  }
  printf("metrics_han: %s (%d lines with Han ink)\n", failures == before ? "ok" : "FAILED", centred);
}

// mb_host_font_metrics_base: the font's own ascent, descent, line and sixth number as mb_host_font_metrics says
// them, to the bit, without the face Han falls back to (no zh-cn fontset loaded): its ascent and descent -1.
static void metrics_base(void) {
  static const double sz[3] = {15.0, 17.0, 12.5};
  static const int wt[3] = {400, 600, 400}, st[3] = {0, 1, 2};
  for (int i = 0; i < 3; i++) {
    double b[6], m[6];
    mb_host_font_metrics_base(sz[i], wt[i], st[i], b);
    mb_host_font_metrics(sz[i], wt[i], st[i], m);
    check(b[0] == m[0] && b[1] == m[1] && b[2] == m[2] && b[5] == m[5], "style %d: _base %g %g %g %g, full %g %g %g %g",
          i, b[0], b[1], b[2], b[5], m[0], m[1], m[2], m[5]);
    check(b[3] == -1.0 && b[4] == -1.0, "style %d: _base said Han's %g %g", i, b[3], b[4]);
    check(m[3] > 0 && m[4] > 0, "style %d: full Han's %g %g", i, m[3], m[4]);
  }
}


// ---- text shaped off the frames' thread (mb_host_shape_detached) ----

static void mfree(void *p) {
  if (p) free((uint32_t *)p - 2);
}

static double now_s(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec / 1e9;
}

// A family installed here for faces 1, 5 and 7 (and a file of it for face_take), sans-serif's Latin face's first, else
// the first listed; and the file of another for face 5 to take while threads shape.
static char *detached_family(const char *want) {
  char *fam = NULL;
  FcPattern *pat = FcNameParse((const FcChar8 *)want);
  FcConfigSubstitute(NULL, pat, FcMatchPattern);
  FcDefaultSubstitute(pat);
  FcResult r;
  FcPattern *m = FcFontMatch(NULL, pat, &r);
  FcChar8 *f = NULL;
  if (m && FcPatternGetString(m, FC_FAMILY, 0, &f) == FcResultMatch) fam = g_strdup((const char *)f);
  if (m) FcPatternDestroy(m);
  FcPatternDestroy(pat);
  return fam ? fam : some_family();
}

static char *font_file_of(const char *want) {
  char *path = NULL;
  FcPattern *pat = FcNameParse((const FcChar8 *)want);
  FcConfigSubstitute(NULL, pat, FcMatchPattern);
  FcDefaultSubstitute(pat);
  FcResult r;
  FcPattern *m = FcFontMatch(NULL, pat, &r);
  FcChar8 *f = NULL;
  if (m && FcPatternGetString(m, FC_FILE, 0, &f) == FcResultMatch) path = g_strdup((const char *)f);
  if (m) FcPatternDestroy(m);
  FcPatternDestroy(pat);
  return path;
}

// The words, sizes and styles held to the same shapes on and off the frames' thread: Latin kerned and with ligatures,
// Han, CJK marks, Han beside Latin, emoji (a skin tone, a flag, a joined one), right to left and both ways, code,
// digits, fractions, marks over letters, a line break and a tab; in the code face (2), the serif face (4), slanted (1),
// bold, no ligatures (8), the words' second face (16), tabular digits (32), narrow CJK marks (64), diagonal fractions
// (128), a face given (face 1) and a face tried (face 7).
typedef struct {
  const char *s;
  double size;
  int weight, style;
} detached_case;
#define DETACHED_MOST 256
#define DETACHED_UNITS 128
static int detached_cases(detached_case *out, int cap) {
  static const char *named[] = {"fail hover",
                                "office fifty ffi fl",
                                "中文字体测试",
                                "“「中文」”，（测试）。",
                                "你是Owner，好的",
                                "emoji 👍🏽 ok 🇯🇵 👩‍💻",
                                "שלום עולם مرحبا",
                                "abc שלום 123 def",
                                "let x = a->b; // ok != 3",
                                "$84,611.20+3.88%-#10217",
                                "1/2 3/4 7/8",
                                "Àe\xcc\x81 n\xcc\x83 c\xcc\xa7 Ａ全角",
                                "line\nbreak\there\r\n"};
  static const int styles[] = {0, 2, 4, 1, 8, 16, 32, 64, 128, 1 << 8, 7 << 8, 2 | 32, 1 | 8, (7 << 8) | 8};
  int n = 0;
  for (size_t w = 0; w < sizeof named / sizeof named[0]; w++)
    for (size_t si = 0; si < sizeof styles / sizeof styles[0] && n < cap; si++)
      out[n++] = (detached_case){named[w], si % 2 ? 13.0 : 17.0, si % 5 == 3 ? 700 : 400, styles[si]};
  return n;
}

typedef struct {
  const detached_case *cases;
  int n, rounds;
  int32_t gen;
  int32_t k[DETACHED_MOST];
  double out[DETACHED_MOST][4 * DETACHED_UNITS];
} detached_run;

// (a thread of its own, short-lived: each case shaped `rounds` times, the last kept)
static void *detached_thread(void *p) {
  detached_run *r = p;
  for (int round = 0; round < r->rounds; round++) {
    for (int i = 0; i < r->n; i++) {
      moonbit_string_t s = mstr(r->cases[i].s);
      r->k[i] = mb_host_shape_detached(s, r->cases[i].size, r->cases[i].weight, r->cases[i].style, r->out[i],
                                       4 * DETACHED_UNITS, r->gen);
      mfree(s);
    }
  }
  return NULL;
}

// Whether key `key` is of the text of `s` from `at`, `n` long, at this size, weight and style (the shared table's).
static int key_of(int key, moonbit_string_t s, int at, int n, double size, int weight, int style) {
  if (key < 0 || key >= entries_n()) return 0;
  glyph_entry *e = entry_at(key);
  return e->len == n && e->size == size && e->weight == weight && e->style == style &&
         memcmp(entry_text(e), (const uint16_t *)s + at, (size_t)n * 2) == 0;
}

// Every case shaped on a thread of its own (mb_host_shape_detached) and here (mb_host_shape), off it first (its keys
// made there, found here) and then here first (made here, found there): every cluster, advance and key the same to
// the bit; each key of the cluster it is given for, drawn here (mb_host_glyph); the thread's tables let go of as it
// ends.
static void detached_parity(void) {
  int before = failures;
  check(mb_host_shape_detached_able() == 1, "not able to shape off the frames' thread");
  char *fam = detached_family("serif");
  check(fam && mb_host_face_add_family(1, mstr(fam)) && mb_host_face_add_family(7, mstr(fam)),
        "faces 1 and 7 not taken (%s)", fam ? fam : "(none)");
  mb_host_face_set_ligatures(7, 0);
  static detached_case cases[DETACHED_MOST];
  int n = detached_cases(cases, DETACHED_MOST);
  static detached_run run;
  double *here = test_alloc(4 * DETACHED_UNITS, sizeof(double));
  int same = 0, drawn = 0, total = 0, left = 0;
  for (int order = 0; order < 2; order++) {
    mb_host_atlas_generation();
    keys_stale = 1;  // (a table of nothing: the keys made anew by whichever shapes first)
    run.cases = cases;
    run.n = n;
    run.rounds = 3;
    run.gen = mb_host_atlas_generation();
    int live0 = atomic_load(&shape_ctx_live);
    if (order == 1) {
      for (int i = 0; i < n; i++) {
        moonbit_string_t s = mstr(cases[i].s);
        mb_host_shape(s, cases[i].size, cases[i].weight, cases[i].style, here);
        mfree(s);
      }
    }
    pthread_t t;
    pthread_create(&t, NULL, detached_thread, &run);
    pthread_join(t, NULL);
    check(atomic_load(&shape_ctx_live) == live0, "a thread's tables kept past its end (%d, %d)",
          atomic_load(&shape_ctx_live), live0);
    for (int i = 0; i < n; i++) {
      moonbit_string_t s = mstr(cases[i].s);
      int32_t k = 0;
      for (int round = 0; round < run.rounds; round++)
        k = mb_host_shape(s, cases[i].size, cases[i].weight, cases[i].style, here);
      total++;
      if (main_ctx.missing) {
        // (a glyph in no face installed here: its box as wide as PangoCairo makes it, left to the frames' thread)
        check(run.k[i] == -1, "%s (style %d): a glyph in no face, %d clusters off the frames' thread", cases[i].s,
              cases[i].style, run.k[i]);
        left++;
        mfree(s);
        continue;
      }
      check(run.k[i] == k, "%s (style %d): %d clusters off the frames' thread, %d on it", cases[i].s, cases[i].style,
            run.k[i], k);
      if (run.k[i] != k || k <= 0) {
        mfree(s);
        continue;
      }
      if (memcmp(run.out[i], here, sizeof(double) * 4 * (size_t)k) != 0) {
        for (int c = 0; c < k; c++)
          check(memcmp(&run.out[i][c * 4], &here[c * 4], sizeof(double) * 4) == 0,
                "%s (style %d) cluster %d: (%g %g %.17g %g) off it, (%g %g %.17g %g) on it", cases[i].s,
                cases[i].style, c, run.out[i][c * 4], run.out[i][c * 4 + 1], run.out[i][c * 4 + 2],
                run.out[i][c * 4 + 3], here[c * 4], here[c * 4 + 1], here[c * 4 + 2], here[c * 4 + 3]);
        mfree(s);
        continue;
      }
      same++;
      for (int c = 0; c < k; c++) {
        int key = (int)here[c * 4 + 3];
        if (key < 0) continue;
        check(key_of(key, s, (int)here[c * 4], (int)here[c * 4 + 1], cases[i].size, cases[i].weight, cases[i].style),
              "%s: key %d not of cluster %d", cases[i].s, key, c);
        double g[7];
        mb_host_glyph(key, g);
        check(held_key == key || (g[2] == 0 && g[3] == 0), "%s: key %d not drawn here", cases[i].s, key);
        drawn++;
      }
      mfree(s);
    }
  }
  check(same + left == total, "%d of %d cases the same to the bit (%d left to the frames' thread)", same, total, left);
  mfree(here);
  mb_host_face_set_ligatures(7, 1);
  mb_host_face_clear(7);
  mb_host_face_clear(1);
  mb_host_atlas_generation();
  g_free(fam);
  printf("detached_parity: %s (%d of %d cases the same to the bit on and off the frames' thread, %d with a glyph in no "
         "face left to it, %d keys drawn here)\n",
         failures == before ? "ok" : "FAILED", same, total, left, drawn);
}

// What is asked wrongly, or in what is gone: nothing made (no key), -1; no text, 0; `out` filled no further than it is.
static void *detached_edges_thread(void *p) {
  int32_t *res = p;
  moonbit_string_t s = mstr("edge words café");
  double out[4 * 32];
  int32_t g = res[0];
  pthread_mutex_lock(&key_lock);
  int n0 = entries_n();
  size_t pool0 = pool_len;
  pthread_mutex_unlock(&key_lock);
  res[1] = mb_host_shape_detached(s, 15.0, 400, 0, out, 4 * 32, g + 1);
  pthread_mutex_lock(&key_lock);
  res[2] = entries_n() == n0 && pool_len == pool0;
  pthread_mutex_unlock(&key_lock);
  res[3] = mb_host_shape_detached(s, 15.0, 400, 0, out, 3, g);
  res[4] = mb_host_shape_detached(s, 15.0, 400, 0, NULL, 4 * 32, g);
  moonbit_string_t e = mstr("");
  res[5] = mb_host_shape_detached(e, 15.0, 400, 0, out, 4 * 32, g);
  res[8] = mb_host_shape_detached(NULL, 15.0, 400, 0, out, 4 * 32, g);
  // (nine doubles: two clusters, the ninth never written)
  for (int i = 0; i < 32 * 4; i++) out[i] = -7.0;
  res[6] = mb_host_shape_detached(s, 15.0, 400, 0, out, 9, g);
  res[7] = out[8] == -7.0 && out[9] == -7.0 && out[7] != -7.0;
  mfree(e);
  mfree(s);
  return NULL;
}

// (as mb_host_shape_detached shapes, on this thread under guard `g`, in the frames' thread's own Pango context)
static int32_t shape_guarded(linux_shape_ctx *c, const shape_guard *g, moonbit_string_t text, double size, int weight,
                             int style, double *out, int32_t cap) {
  init();
  int32_t len = Moonbit_array_length(text);
  face_pick fp;
  pick_face(style, &fp);
  utf8_text t = to_utf8((const uint16_t *)text, len);
  shape_clusters(c, ctx, &fp, &t, size, weight, style);
  c->guard = g;
  c->aborted = 0;
  int32_t k = clusters_out(c, &t, (const uint16_t *)text, len, size, weight, style, fp.fg, out, cap);
  c->guard = NULL;
  utf8_free(&t);
  return k;
}

// A missing glyph must reject the whole string before even its valid prefix gets keys.
static void *missing_thread(void *p) {
  int32_t gen = *(int32_t *)p;
  moonbit_string_t mixed = mstr("Q\u0378\U0010FFFFZ");
  moonbit_string_t good = mstr("QZ");
  double out[16];
  linux_shape_ctx *c = shape_ctx_mine();
  int shared = entries_n(), local = c ? c->n_lk : -1;
  int k = mb_host_shape_detached(mixed, 19.75, 400, 0, out, 16, gen);
  check(k == -1, "missing glyph: shaped %d", k);
  check(entries_n() == shared, "missing glyph made shared keys");
  check(c && c->n_lk == local, "missing glyph made local keys");
  check(mb_host_shape_detached(good, 19.75, 400, 0, out, 16, gen) > 0, "shape after missing glyph failed");
  mfree(mixed);
  mfree(good);
  return NULL;
}

static void detached_edges(void) {
  int before = failures;
  int32_t res[9] = {mb_host_atlas_generation()};
  pthread_t t;
  pthread_create(&t, NULL, missing_thread, res);
  pthread_join(t, NULL);
  pthread_create(&t, NULL, detached_edges_thread, res);
  pthread_join(t, NULL);
  check(res[1] == -1, "a generation gone: %d", res[1]);
  check(res[2], "a generation gone made keys");
  check(res[3] == -1, "out_cap 3: %d", res[3]);
  check(res[4] == -1, "no out: %d", res[4]);
  check(res[5] == 0 && res[8] == 0, "no text: %d, NULL: %d", res[5], res[8]);
  check(res[6] == 2 && res[7], "out_cap 9: %d clusters, written past it %d", res[6], !res[7]);

  // Each thing that moves the generation, the faces or the keys on while a shape is under way: what it shapes next
  // makes no key and answers -1.
  char *fam = detached_family("serif");
  check(fam && mb_host_face_add_family(7, mstr(fam)), "face 7 not taken");
  linux_shape_ctx c = {0};
  moonbit_string_t w = mstr("Quixotic zephyr 测试");
  double out[4 * 64];
  static const char *what_names[] = {"a try face's ligatures", "the scale",   "the keys swept", "the words' family",
                                     "the atlases lost",       "a glyph refused"};
  for (int what = 0; what < 6; what++) {
    shape_guard g = {mb_host_atlas_generation(), atomic_load(&face_epoch), atomic_load(&sweep_epoch)};
    int32_t k = shape_guarded(&c, &g, w, 15.0, 400, 7 << 8, out, 64);
    check(k > 0 && !c.aborted, "(%s) under a guard that holds: %d", what_names[what], k);
    char old_family[128];
    strcpy(old_family, family_ui);
    switch (what) {
      case 0: mb_host_face_set_ligatures(7, 0); break;
      case 1: mb_text_set_scale(text_scale + 1.0); break;
      case 2:
        keys_stale = 1;
        keys_sweep();
        break;
      case 3: mb_text_set_family("monospace"); break;
      case 4: mb_text_atlas_lost(); break;
      default: put_refused(); break;
    }
    int n0 = entries_n();
    // (new words at a new size: every key made anew; scale change alone keeps the guard valid)
    k = shape_guarded(&c, &g, w, 21.5 + what, 400, 7 << 8, out, 64);
    if (what == 1) {
      check(k > 0 && !c.aborted, "(%s) a scale change alone aborted the guard (%d)", what_names[what], k);
      check(mb_host_atlas_generation() == g.gen, "(%s) a scale change bumped generation (%d -> %d)", what_names[what],
            g.gen, mb_host_atlas_generation());
      // Verify a pure generation++ invalidation (with face_epoch and sweep_epoch unchanged) still aborts.
      uint32_t fe0 = atomic_load(&face_epoch), se0 = atomic_load(&sweep_epoch);
      int n_gen0 = entries_n();
      mb_text_atlas_lost();
      check(mb_host_atlas_generation() != g.gen, "(%s) atlas_lost did not bump generation", what_names[what]);
      check(atomic_load(&face_epoch) == fe0 && atomic_load(&sweep_epoch) == se0,
            "(%s) atlas_lost unexpectedly bumped face_epoch or sweep_epoch", what_names[what]);
      k = shape_guarded(&c, &g, w, 29.5, 400, 7 << 8, out, 64);
      check(k == -1 && c.aborted, "(%s) pure generation++ guard shaped %d", what_names[what], k);
      check(entries_n() == n_gen0, "(%s) pure generation++ guard made keys (%d -> %d)", what_names[what], n_gen0,
            entries_n());
    } else {
      check(k == -1 && c.aborted, "(%s) a guard no longer holding shaped %d", what_names[what], k);
      check(entries_n() == n0, "(%s) a guard no longer holding made keys (%d -> %d)", what_names[what], n0, entries_n());
    }
    if (what == 0) mb_host_face_set_ligatures(7, 1);
    if (what == 1) mb_text_set_scale(text_scale - 1.0);
    if (what == 3) mb_text_set_family(old_family);
    if (what == 5) {
      mb_text_set_scale(text_scale);
      mb_text_set_scale(text_scale);
    }
    local_clear(&c);
  }
  // (and a whole shape off the frames' thread asked after the faces moved on: -1, nothing made)
  {
    int32_t r[9] = {mb_host_atlas_generation()};
    mb_host_face_set_ligatures(1, 0);  // (a primary face: the generation moves on too)
    pthread_create(&t, NULL, detached_edges_thread, r);
    pthread_join(t, NULL);
    mb_host_face_set_ligatures(1, 1);
  }
  free(c.cs);
  local_free(&c);
  mfree(w);
  mb_host_face_clear(7);
  mb_host_atlas_generation();
  g_free(fam);
  printf("detached_edges: %s\n", failures == before ? "ok" : "FAILED");
}

// Keys found again on the frames' thread take no lock (main_ctx's own keys): words shaped once and then a hundred times
// more take key_lock not once; nor do 5 200 clusters (Han ideographs) shaped again, past what a thread
// off it keeps; a sweep empties them with the table. A thread off it keeps at most LOCAL_KEYS_MOST of its own, its keys
// those of the frames' thread before and after it let them go.
#define MARKED_MOST 5200
typedef struct {
  moonbit_string_t *marked;
  int n;
  int32_t gen;
  int32_t keys[2][MARKED_MOST];
  int most_kept, kept_end;
} marked_run;

static void *marked_thread(void *p) {
  marked_run *r = p;
  double out[4 * 4];
  for (int round = 0; round < 2; round++) {
    for (int i = 0; i < r->n; i++) {
      int32_t k = mb_host_shape_detached(r->marked[i], 15.0, 400, 0, out, 4 * 4, r->gen);
      r->keys[round][i] = k == 1 ? (int32_t)out[3] : -100 - k;
      linux_shape_ctx *c = shape_ctx_mine();
      if (c && c->n_lk > r->most_kept) r->most_kept = c->n_lk;
    }
  }
  linux_shape_ctx *c = shape_ctx_mine();
  r->kept_end = c ? c->n_lk : -1;
  return NULL;
}

static void detached_local_keys(void) {
  int before = failures;
  mb_host_atlas_generation();
  static const char *words[] = {"ABC", "😀", "é", "👩‍💻", "“「中文」”，（测试）", "fail hover"};
  int nw = (int)(sizeof words / sizeof words[0]);
  moonbit_string_t ws[8];
  for (int i = 0; i < nw; i++) ws[i] = mstr(words[i]);
  double *out = test_alloc(4 * 64, sizeof(double));
  for (int i = 0; i < nw; i++) mb_host_shape(ws[i], 15, 400, 0, out);
  long takes = key_lock_main_takes;
  int n0 = entries_n();
  for (int round = 0; round < 100; round++)
    for (int i = 0; i < nw; i++) mb_host_shape(ws[i], 15, 400, 0, out);
  check(key_lock_main_takes == takes, "key_lock taken %ld times by keys found again", key_lock_main_takes - takes);
  check(entries_n() == n0, "keys made again (%d -> %d)", n0, entries_n());

  // (a working set past what a thread off the frames' one keeps: the frames' thread keeps all of it until the keys
  // are swept, no lock taken for any of it again)
  // Prefer Han, then fill any gaps from the rest of the BMP. Each key needs a real glyph.
  static moonbit_string_t marked[MARKED_MOST];
  int nm = 0;
  for (uint32_t i = 0; nm < MARKED_MOST && i < 0x10000; i++) {
    uint32_t u = (0x4E00 + i) & 0xFFFF;
    if (!g_unichar_isgraph(u) || g_unichar_ismark(u)) continue;
    moonbit_string_t m = moonbit_make_string_raw(1);
    ((uint16_t *)m)[0] = (uint16_t)u;
    if (mb_host_shape(m, 15, 400, 0, out) == 1 && !main_ctx.missing && out[3] >= 0) marked[nm++] = m;
    else mfree(m);
  }
  check(nm > LOCAL_KEYS_MOST, "%d valid clusters, need more than %d", nm, LOCAL_KEYS_MOST);
  double *one = test_alloc(4 * 4, sizeof(double));
  int32_t *main_keys = calloc((size_t)nm, sizeof(int32_t));
  for (int round = 0; round < 3; round++) {
    long t0 = key_lock_main_takes;
    int e0 = entries_n();
    for (int i = 0; i < nm; i++) {
      int32_t k = mb_host_shape(marked[i], 15, 400, 0, one);
      int32_t key = k == 1 ? (int32_t)one[3] : -100 - k;
      check(key >= 0 && !main_ctx.missing, "cluster %d lost its glyph", i);
      if (round == 0) main_keys[i] = key;
      else check(key == main_keys[i], "round %d: cluster %d keyed %d, first %d", round, i, key, main_keys[i]);
    }
    if (round > 0)
      check(key_lock_main_takes == t0 && entries_n() == e0, "round %d of %d clusters: %ld locks, %d keys made", round,
            nm, key_lock_main_takes - t0, entries_n() - e0);
  }
  // (a thread off it: its own kept no more than LOCAL_KEYS_MOST, let go of past it and made again; each key the
  // frames' thread's)
  static marked_run mr;
  memset(&mr, 0, sizeof mr);
  mr.marked = marked;
  mr.n = nm;
  mr.gen = mb_host_atlas_generation();
  int live0 = atomic_load(&shape_ctx_live);
  pthread_t t;
  pthread_create(&t, NULL, marked_thread, &mr);
  pthread_join(t, NULL);
  check(atomic_load(&shape_ctx_live) == live0, "the thread's tables kept past its end");
  check(mr.most_kept <= LOCAL_KEYS_MOST && mr.most_kept > LOCAL_KEYS_MOST / 2,
        "a thread off the frames' one kept %d keys of its own (at most %d)", mr.most_kept, LOCAL_KEYS_MOST);
  check(mr.kept_end < nm, "a thread off the frames' one kept all %d", mr.kept_end);
  int differ = 0;
  for (int round = 0; round < 2; round++)
    for (int i = 0; i < nm; i++) differ += mr.keys[round][i] != main_keys[i];
  check(differ == 0, "%d of %d keys off the frames' thread not the frames' thread's", differ, 2 * nm);

  // (a sweep empties them with the table: the words' keys made anew, the lock taken for them)
  keys_stale = 1;
  mb_host_atlas_generation();
  takes = key_lock_main_takes;
  for (int i = 0; i < nw; i++) mb_host_shape(ws[i], 15, 400, 0, out);
  check(key_lock_main_takes > takes, "keys found in a table let go of");
  check(main_ctx.n_lk > 0 && main_ctx.n_lk < 64, "the frames' thread kept %d keys after the sweep", main_ctx.n_lk);
  for (int i = 0; i < nm; i++) mfree(marked[i]);
  for (int i = 0; i < nw; i++) mfree(ws[i]);
  free(main_keys);
  mfree(one);
  mfree(out);
  mb_host_atlas_generation();
  printf("detached_local_keys: %s (0 locks in %d lookups of known clusters and in 2 rounds of %d valid clusters; a "
         "thread off it kept at most %d)\n",
         failures == before ? "ok" : "FAILED", 100 * nw, nm, mr.most_kept);
}

// Many threads shaping off the frames' one at once, each short-lived, while this thread shapes, draws, adds a face
// (fontconfig's configuration written), changes faces, the family and the scale, loses the atlases, sweeps the keys and
// reads the generation: no crash or stall; every shape answered in a generation still current here has each of its
// keys of its own cluster (none torn or of a table let go), drawn here; the same words in the same generation and
// faces have the same keys on every thread; and every thread's tables let go of as it ends.
#define STRESS_THREADS 6
#define STRESS_SLOTS 4096
#define STRESS_ANS 64
static _Atomic int32_t stress_gen;
static _Atomic int stress_stop;
static _Atomic long stress_shaped, stress_refused, stress_mismatch, stress_threads_done;
static pthread_mutex_t stress_mu = PTHREAD_MUTEX_INITIALIZER;
typedef struct {
  int used;
  int32_t gen;
  int face_epoch, kase, k;
  int32_t keys[DETACHED_UNITS];
} stress_slot;
static stress_slot stress_slots[STRESS_SLOTS];
typedef struct {
  int32_t gen;
  int kase, k;
  double out[4 * DETACHED_UNITS];
} stress_ans;
static stress_ans stress_answers[STRESS_ANS];
static int stress_n_ans;
static detached_case stress_cases[DETACHED_MOST + 16];
static int stress_n_cases;

static void *stress_thread(void *p) {
  unsigned seed = (unsigned)(uintptr_t)p * 2654435761u;
  double *out = malloc(sizeof(double) * 4 * DETACHED_UNITS);
  for (int it = 0; it < 40 && !atomic_load(&stress_stop); it++) {
    seed = seed * 1103515245u + 12345u;
    int kase = (int)((seed >> 8) % (unsigned)stress_n_cases);
    const detached_case *dc = &stress_cases[kase];
    moonbit_string_t s = mstr(dc->s);
    int32_t g = atomic_load(&stress_gen);
    int fe0 = atomic_load(&face_epoch);
    int32_t k = mb_host_shape_detached(s, dc->size, dc->weight, dc->style, out, 4 * DETACHED_UNITS, g);
    int fe1 = atomic_load(&face_epoch);
    mfree(s);
    if (k < 0) {
      atomic_fetch_add(&stress_refused, 1);
      continue;
    }
    atomic_fetch_add(&stress_shaped, 1);
    pthread_mutex_lock(&stress_mu);
    if (fe0 == fe1) {
      stress_slot *sl = &stress_slots[(((unsigned)g * 31u + (unsigned)fe0) * 131u + (unsigned)kase) % STRESS_SLOTS];
      if (sl->used && sl->gen == g && sl->face_epoch == fe0 && sl->kase == kase) {
        bool same = sl->k == k;
        for (int c = 0; same && c < k; c++) same = sl->keys[c] == (int32_t)out[c * 4 + 3];
        if (!same) atomic_fetch_add(&stress_mismatch, 1);
      } else {
        sl->used = 1;
        sl->gen = g;
        sl->face_epoch = fe0;
        sl->kase = kase;
        sl->k = k;
        for (int c = 0; c < k; c++) sl->keys[c] = (int32_t)out[c * 4 + 3];
      }
    }
    if (stress_n_ans < STRESS_ANS) {
      stress_ans *a = &stress_answers[stress_n_ans++];
      a->gen = g;
      a->kase = kase;
      a->k = k;
      memcpy(a->out, out, sizeof(double) * 4 * (size_t)k);
    }
    pthread_mutex_unlock(&stress_mu);
  }
  free(out);
  atomic_fetch_add(&stress_threads_done, 1);
  return NULL;
}

static void detached_stress_round(int round, double secs, const char *fam, const char *file) {
  int before = failures;
  check(mb_host_face_add_family(1, mstr(fam)) && mb_host_face_add_family(7, mstr(fam)), "faces not taken");
  stress_n_cases = detached_cases(stress_cases, DETACHED_MOST);
  // (and the words in face 5, the one added from a file while the threads shape)
  for (int i = 0; i < 12 && stress_n_cases < DETACHED_MOST + 16; i++)
    stress_cases[stress_n_cases++] = (detached_case){stress_cases[i * 14].s, 15.0, 400, 5 << 8};
  // (but none with a glyph in no face installed here: always left to the frames' thread, -1, it would leave the
  // threads too little to answer in a generation)
  double *probe = test_alloc(4 * DETACHED_UNITS, sizeof(double));
  int kept = 0;
  for (int i = 0; i < stress_n_cases; i++) {
    moonbit_string_t s = mstr(stress_cases[i].s);
    mb_host_shape(s, stress_cases[i].size, stress_cases[i].weight, stress_cases[i].style, probe);
    mfree(s);
    if (!main_ctx.missing) stress_cases[kept++] = stress_cases[i];
  }
  stress_n_cases = kept;
  mfree(probe);
  if (!kept) {
    check(kept > 0, "round %d: no stress cases with all glyphs present", round);
    mb_host_face_clear(7);
    mb_host_face_clear(1);
    mb_host_atlas_generation();
    return;
  }
  memset(stress_slots, 0, sizeof stress_slots);
  stress_n_ans = 0;
  atomic_store(&stress_stop, 0);
  atomic_store(&stress_shaped, 0);
  atomic_store(&stress_refused, 0);
  atomic_store(&stress_mismatch, 0);
  atomic_store(&stress_threads_done, 0);
  atomic_store(&stress_gen, mb_host_atlas_generation());
  int live0 = atomic_load(&shape_ctx_live);
  char family0[128];
  strcpy(family0, family_ui);
  double scale0 = text_scale;
  pthread_t th[STRESS_THREADS];
  int spawned = 0, checked = 0, drawn = 0, torn = 0, steps = 0, taken = 0;
  for (int i = 0; i < STRESS_THREADS; i++) pthread_create(&th[i], NULL, stress_thread, (void *)(uintptr_t)(++spawned));
  double *here = test_alloc(4 * DETACHED_UNITS, sizeof(double));
  static stress_ans got[STRESS_ANS];
  // (then, if no shape was checked yet, frames with nothing changing, up to 3 s more, until one is: how many frames a
  // round has, and so how often the faces and the generation move under the threads, is the machine's)
  double until = now_s() + secs;
  bool moving = true;
  for (int step = 0; (moving = now_s() < until) || (checked == 0 && now_s() < until + 3.0); step++, steps++) {
    // (a frame: the scale said, the generation read, words shaped and drawn)
    mb_text_set_scale(text_scale);
    atomic_store(&stress_gen, mb_host_atlas_generation());
    const detached_case *dc = &stress_cases[step % stress_n_cases];
    moonbit_string_t s = mstr(dc->s);
    int32_t k = mb_host_shape(s, dc->size, dc->weight, dc->style, here);
    for (int c = 0; c < k; c += 3) {
      int key = (int)here[c * 4 + 3];
      if (key < 0) continue;
      double g[7];
      mb_host_glyph(key | ((c & 3) << 26), g);
    }
    mfree(s);
    // (what the threads shaped, checked in the generation it is still)
    int n_got;
    pthread_mutex_lock(&stress_mu);
    n_got = stress_n_ans;
    memcpy(got, stress_answers, sizeof(stress_ans) * (size_t)n_got);
    stress_n_ans = 0;
    pthread_mutex_unlock(&stress_mu);
    for (int i = 0; i < n_got; i++) {
      if (got[i].gen != generation) continue;
      checked++;
      const detached_case *gc = &stress_cases[got[i].kase];
      moonbit_string_t gs = mstr(gc->s);
      for (int c = 0; c < got[i].k; c++) {
        int key = (int)got[i].out[c * 4 + 3];
        if (key < 0) continue;
        if (!key_of(key, gs, (int)got[i].out[c * 4], (int)got[i].out[c * 4 + 1], gc->size, gc->weight, gc->style)) {
          torn++;
          continue;
        }
        if ((c & 7) == 0) {
          double g[7];
          mb_host_glyph(key, g);
          drawn++;
        }
      }
      mfree(gs);
    }
    // (the faces, the family, the scale, the atlases and the keys changing under the threads)
    switch (moving ? step % 29 : 0) {
      case 3: mb_host_face_set_ligatures(7, step & 1); break;
      case 7: mb_text_set_scale(step & 1 ? scale0 * 2 : scale0); break;
      case 11: keys_stale = 1; break;
      case 13: mb_text_set_family(step & 1 ? "monospace" : family0); break;
      case 17: mb_text_atlas_lost(); break;
      case 19: mb_host_face_set_ligatures(1, step & 1); break;
      case 23:
        if (file && taken < 4 && face_take(5, file)) taken++;
        break;
      case 27: mb_host_face_clear(5); break;
      default: break;
    }
    // (threads short-lived: once all have ended, as many again)
    if (atomic_load(&stress_threads_done) >= STRESS_THREADS) {
      for (int i = 0; i < STRESS_THREADS; i++) pthread_join(th[i], NULL);
      atomic_store(&stress_threads_done, 0);
      for (int i = 0; i < STRESS_THREADS; i++)
        pthread_create(&th[i], NULL, stress_thread, (void *)(uintptr_t)(++spawned));
    }
  }
  atomic_store(&stress_stop, 1);
  for (int i = 0; i < STRESS_THREADS; i++) pthread_join(th[i], NULL);
  check(torn == 0, "round %d: %d keys torn or of a table let go", round, torn);
  check(atomic_load(&stress_mismatch) == 0, "round %d: %ld shapes with other keys in one generation and faces", round,
        atomic_load(&stress_mismatch));
  check(atomic_load(&stress_shaped) > 0, "round %d: nothing shaped off the frames' thread", round);
  check(checked > 0, "round %d: no shape off the frames' thread checked in its generation", round);
  check(atomic_load(&shape_ctx_live) == live0, "round %d: %d threads' tables kept past their end", round,
        atomic_load(&shape_ctx_live) - live0);
  mfree(here);
  mb_text_set_family(family0);
  mb_text_set_scale(scale0);
  mb_host_face_set_ligatures(7, 1);
  mb_host_face_set_ligatures(1, 1);
  mb_host_face_clear(5);
  mb_host_face_clear(7);
  mb_host_face_clear(1);
  mb_text_set_scale(text_scale);
  mb_text_set_scale(text_scale);
  mb_host_atlas_generation();
  printf("detached_stress round %d: %s (%d threads, %d frames, %ld shaped, %ld refused as the faces or keys moved, %d "
         "checked, %d keys drawn, %d faces added)\n",
         round, failures == before ? "ok" : "FAILED", spawned, steps, atomic_load(&stress_shaped),
         atomic_load(&stress_refused), checked, drawn, taken);
}

static void detached_stress(void) {
  const char *r = getenv("LINUX_TEXT_STRESS_ROUNDS");
  const char *t = getenv("LINUX_TEXT_STRESS_SECS");
  int rounds = r ? atoi(r) : 2;
  double secs = t ? atof(t) : 0.6;
  char *fam = detached_family("serif");
  char *file = font_file_of("sans-serif");
  check(fam != NULL, "no family to stress faces with");
  for (int i = 0; fam && i < rounds; i++) detached_stress_round(i, secs, fam, file);
  g_free(fam);
  g_free(file);
}

// Threads shaping off the frames' thread in faces of more font files than cairo keeps open (its FreeType backend's
// MAX_OPEN_FACES, 10) while this one draws glyphs of them: cairo closes a face it finds unlocked to open another,
// reading the face's lock count without its lock, so a face one thread has just locked another may close under it
// (cairo MR !81, never merged). Off the frames' thread text is shaped in a map of PangoFT2's (HarfBuzz alone, no
// cairo), so only this thread opens and closes cairo's faces: no crash, as many files as are installed (up to 24,
// faces 8 to 31). LINUX_TEXT_MANY_SECS how long (0.4 s).
#define MANY_THREADS 4
static _Atomic int many_stop;
static _Atomic long many_shaped;
static int many_n;
static struct {
  char text[7];
  int weight, style;
} many_faces[24];

// Match the single character exactly as rasterize does. A family name can resolve to another file.
static void many_file(int i, GHashTable *files) {
  PangoLayout *l = make_layout(many_faces[i].text, -1, 16, many_faces[i].weight, many_faces[i].style);
  PangoLayoutLine *line = pango_layout_get_line_readonly(l, 0);
  if (line && line->runs && !line->runs->next && !pango_layout_get_unknown_glyphs_count(l)) {
    PangoGlyphItem *run = line->runs->data;
    PangoFont *font = run->item->analysis.font;
    FcPattern *pat = PANGO_IS_FC_FONT(font) ? pango_fc_font_get_pattern(PANGO_FC_FONT(font)) : NULL;
    FcChar8 *file = NULL;
    if (pat && FcPatternGetString(pat, FC_FILE, 0, &file) == FcResultMatch)
      g_hash_table_add(files, g_strdup((char *)file));
  }
  g_object_unref(l);
}

static int many_han;  // (a face here has Han: else Latin-1's letters, text with a glyph in no face left to this thread)

static void many_text(unsigned *seed, moonbit_string_t s) {
  // (three characters new to the face as often as not: Latin-1 letters and Han, so glyphs keep being loaded)
  uint16_t *u = (uint16_t *)s;
  for (int i = 0; i < 3; i++) {
    *seed = *seed * 1103515245u + 12345u;
    unsigned r = *seed >> 8;
    u[i] = !(r & 1)   ? (uint16_t)(0x41 + (r >> 1) % 58)
           : many_han ? (uint16_t)(0x4E00 + (r >> 1) % 3000)
                      : (uint16_t)(0xC0 + (r >> 1) % 64);
  }
}

static void *many_thread(void *p) {
  unsigned seed = (unsigned)(uintptr_t)p * 2654435761u;
  double out[4 * 8];
  moonbit_string_t s = mstr("Hag");
  while (!atomic_load(&many_stop)) {
    seed = seed * 1103515245u + 12345u;
    int i = (int)((seed >> 8) % (unsigned)many_n);
    double size = 12 + (double)((seed >> 16) % 3) * 4;
    many_text(&seed, s);
    int32_t g = atomic_load_explicit(&published_gen, memory_order_acquire);
    if (mb_host_shape_detached(s, size, many_faces[i].weight, many_faces[i].style, out, 4 * 8, g) > 0)
      atomic_fetch_add(&many_shaped, 1);
  }
  mfree(s);
  return NULL;
}

static void detached_many_files(void) {
  int before = failures;
  FcPattern *pat = FcPatternCreate();
  FcObjectSet *os = FcObjectSetBuild(FC_FAMILY, FC_WEIGHT, FC_SLANT, FC_CHARSET, NULL);
  FcFontSet *fs = FcFontList(NULL, pat, os);
  GHashTable *files = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  check(fs != NULL, "could not list fonts");
  many_n = 0;
  for (int i = 0; fs && i < fs->nfont && many_n < 24; i++) {
    FcPattern *font = fs->fonts[i];
    FcChar8 *fam = NULL;
    FcCharSet *chars = NULL;
    if (FcPatternGetString(font, FC_FAMILY, 0, &fam) != FcResultMatch ||
        FcPatternGetCharSet(font, FC_CHARSET, 0, &chars) != FcResultMatch) continue;
    // Use a character the face covers, including faces without Latin letters.
    FcChar32 u = 'H';
    if (!FcCharSetHasChar(chars, u)) {
      for (u = 33; u <= 0x10FFFF; u++)
        if (FcCharSetHasChar(chars, u) && g_unichar_isgraph(u) && !g_unichar_ismark(u)) break;
      if (u > 0x10FFFF) continue;
    }
    int j = many_n, f = 8 + j;
    moonbit_string_t m = mstr((const char *)fam);
    int ok = mb_host_face_add_family(f, m);
    mfree(m);
    if (!ok) continue;
    PangoFontDescription *d = pango_fc_font_description_from_pattern(font, FALSE);
    many_faces[j].weight = pango_font_description_get_weight(d);
    many_faces[j].style = (f << 8) | (pango_font_description_get_style(d) != PANGO_STYLE_NORMAL);
    pango_font_description_free(d);
    many_faces[j].text[g_unichar_to_utf8(u, many_faces[j].text)] = 0;
    many_file(j, files);
    if ((int)g_hash_table_size(files) > j) many_n++;
    else mb_host_face_clear(f);
  }
  g_hash_table_remove_all(files);
  if (fs) FcFontSetDestroy(fs);
  FcObjectSetDestroy(os);
  FcPatternDestroy(pat);
  if (many_n < 11) {
    printf("detached_many_files: skipped (Pango resolved only %d distinct font files, need 11)\n", many_n);
    for (int f = 8; f < 8 + many_n; f++) mb_host_face_clear(f);
    g_hash_table_destroy(files);
    return;
  }
  moonbit_string_t han = mstr("\xe4\xb8\x80");  // (U+4E00)
  double *han_out = test_alloc(4 * 4, sizeof(double));
  many_han = mb_host_shape(han, 16.0, 400, 0, han_out) > 0 && !main_ctx.missing;
  mfree(han);
  mfree(han_out);
  atomic_store(&many_stop, 0);
  atomic_store(&many_shaped, 0);
  pthread_t th[MANY_THREADS];
  for (int i = 0; i < MANY_THREADS; i++) pthread_create(&th[i], NULL, many_thread, (void *)(uintptr_t)(i + 1));
  moonbit_string_t s = mstr("Hag");
  double *out = test_alloc(4 * 8, sizeof(double));
  int drawn = 0;
  unsigned seed = 7;
  const char *t = getenv("LINUX_TEXT_MANY_SECS");
  double deadline = now_s() + 3.0;
  while (!atomic_load(&many_shaped) && now_s() < deadline) g_usleep(1000);
  check(atomic_load(&many_shaped) > 0, "many files: no worker ready before drawing");
  double until = now_s() + (t ? atof(t) : 0.4);
  // Visit every face while the workers shape, before the random draws. Count only pictures with ink.
  for (int i = 0; i < many_n; i++) {
    moonbit_string_t sample = mstr(many_faces[i].text);
    int k = mb_host_shape(sample, 16, many_faces[i].weight, many_faces[i].style, out);
    mfree(sample);
    if (k != 1 || main_ctx.missing || out[3] < 0) continue;
    double g[7];
    mb_host_glyph((int)out[3], g);
    if (g[2] > 0 && g[3] > 0) {
      many_file(i, files);
      drawn++;
    }
  }
  int drawn_files = (int)g_hash_table_size(files);
  g_hash_table_destroy(files);
  check(drawn > 0 && drawn_files >= 11, "many files: drew %d glyphs from %d files", drawn, drawn_files);
  while (now_s() < until) {
    seed = seed * 1103515245u + 12345u;
    int i = (int)((seed >> 8) % (unsigned)many_n);
    double size = 12 + (double)((seed >> 16) % 3) * 4;
    many_text(&seed, s);
    int32_t k = mb_host_shape(s, size, many_faces[i].weight, many_faces[i].style, out);
    for (int c = 0; c < k; c++) {
      int key = (int)out[c * 4 + 3];
      if (key < 0) continue;
      double g[7];
      mb_host_glyph(key, g);
      if (g[2] > 0 && g[3] > 0) drawn++;
    }
  }
  atomic_store(&many_stop, 1);
  for (int i = 0; i < MANY_THREADS; i++) pthread_join(th[i], NULL);
  mfree(s);
  mfree(out);
  for (int f = 8; f < 8 + many_n; f++) mb_host_face_clear(f);
  check(atomic_load(&many_shaped) > 0, "many files: nothing shaped off the frames' thread");
  printf("detached_many_files: %s (%d font files drawn, %d threads, %ld shaped off the frames' thread, %d glyphs drawn "
         "here)\n",
         failures == before ? "ok" : "FAILED", drawn_files, MANY_THREADS, atomic_load(&many_shaped), drawn);
}

// A new process whose first text is shaped off the frames' thread: the frames' thread, which has shaped nothing (no
// Pango context, no Latin faces asked), draws the key it was given (mb_host_glyph): ink, not a crash. In a child of
// its own, so the rest begin as a new process does (ligatures_before_init: no font map yet).
static void *first_shape_thread(void *p) {
  int32_t *res = p;
  moonbit_string_t s = mstr("A");
  double out[4 * 4];
  res[1] = mb_host_shape_detached(s, 24.0, 400, 0, out, 4 * 4, res[0]);
  res[2] = res[1] == 1 ? (int32_t)out[3] : -1;
  mfree(s);
  return NULL;
}

static void detached_first(void) {
  fflush(stdout);
  fflush(stderr);
  pid_t pid = fork();
  if (pid == 0) {
    int bad = 0;
    if (fontmap || ctx || face_ui[0]) bad |= 1;
    int32_t res[3] = {mb_host_atlas_generation(), 0, -1};
    pthread_t t;
    pthread_create(&t, NULL, first_shape_thread, res);
    pthread_join(t, NULL);
    if (res[1] != 1 || res[2] < 0) bad |= 2;
    double g[7] = {0};
    if (!bad) mb_host_glyph(res[2], g);
    if (!(g[2] > 0 && g[3] > 0 && held_key == res[2])) bad |= 4;
    if (bad) fprintf(stderr, "detached_first: %d (shaped %d, key %d, glyph %gx%g)\n", bad, res[1], res[2], g[2], g[3]);
    fflush(stderr);
    _exit(bad ? 1 : 0);
  }
  int st = 0;
  int over = pid > 0 && waitpid(pid, &st, 0) == pid;
  check(over && WIFEXITED(st) && WEXITSTATUS(st) == 0,
        "a key made off the frames' thread in a new process not drawn on it (status %d)", st);
  printf("detached_first: %s\n", pid > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0 ? "ok" : "FAILED");
}

// The pool of the keys' texts: past half of it (long words drawn whole) the keys are let go of as the next frame starts,
// though fewer than KEYS_MOST; a key that could not be made for want of room lets them go too, and is made again after;
// a text longer than a pool page is keyed on its own, found again, and let go of with the rest.
static void pool_room(void) {
  int before = failures;
  mb_host_atlas_generation();
  keys_stale = 1;
  int g0 = mb_host_atlas_generation();
  // (a text past a page)
  int big_n = POOL_PAGE_SIZE + 4464;
  moonbit_string_t big = moonbit_make_string_raw(big_n);
  for (int i = 0; i < big_n; i++) ((uint16_t *)big)[i] = (uint16_t)(0x4E00 + i % 5000);
  int32_t kb = mb_host_text_key(big, 15.0, 400, 0);
  check(kb >= 0 && entry_at(kb)->big && entry_at(kb)->len == big_n, "a text of %d units not keyed (%d)", big_n, kb);
  check(mb_host_text_key(big, 15.0, 400, 0) == kb, "a text of %d units keyed again as another", big_n);
  check(key_of(kb, big, 0, big_n, 15.0, 400, 0), "the long text's key not of it");
  check(mb_host_atlas_generation() == g0, "one long text let the keys go");
  // (long words to past half the pool: let go of as the next frame starts, at fewer than KEYS_MOST keys)
  int word_n = POOL_PAGE_SIZE / 2;
  moonbit_string_t w = moonbit_make_string_raw(word_n);
  int made = 0;
  for (; atomic_load(&pool_used) <= POOL_MOST && made < 1000; made++) {
    for (int i = 0; i < word_n; i++) ((uint16_t *)w)[i] = (uint16_t)(0x4E00 + (i + made * 7) % 20000);
    if (mb_host_text_key(w, 15.0, 400, 0) < 0) break;
  }
  check(atomic_load(&pool_used) > POOL_MOST && entries_n() < KEYS_MOST, "%d long words: pool %zu, %d keys", made,
        (size_t)atomic_load(&pool_used), entries_n());
  int g1 = mb_host_atlas_generation();
  check(g1 != g0 && entries_n() == 0 && atomic_load(&pool_used) == 0, "past half the pool not let go (%d keys left)",
        entries_n());
  // (no room at all: the key not made, the keys let go of as the next frame starts, then made)
  pthread_mutex_lock(&key_lock);
  pool_len = (size_t)POOL_PAGES * POOL_PAGE_SIZE - 3;
  pthread_mutex_unlock(&key_lock);
  moonbit_string_t s = mstr("room");
  check(mb_host_text_key(s, 15.0, 400, 0) == -1, "a key made with no room in the pool");
  check(atomic_load(&keys_full), "no room not said");
  int g2 = mb_host_atlas_generation();
  check(g2 != g1 && !atomic_load(&keys_full) && pool_len == 0, "a full pool not let go");
  int32_t kr = mb_host_text_key(s, 15.0, 400, 0);
  check(kr >= 0 && key_of(kr, s, 0, 4, 15.0, 400, 0), "the key not made once the pool was let go (%d)", kr);
  double *out = test_alloc(4 * 8, sizeof(double));
  check(mb_host_shape(s, 15.0, 400, 0, out) == 4, "words not shaped after the pool was let go");
  mfree(out);
  // (texts each longer than a page, kept on their own, counted with the pool: 128 of 70 000 units past half of it let
  // the keys go as the next frame starts, and none kept a second time in the frames' thread's own keys)
  int g3 = mb_host_atlas_generation();
  size_t lk_pool0 = main_ctx.lk_pool_len;
  int n_lk0 = main_ctx.n_lk;
  int bigs = 0;
  for (; bigs < 128; bigs++) {
    for (int i = 0; i < big_n; i++) ((uint16_t *)big)[i] = (uint16_t)(0x4E00 + (i + bigs * 13) % 20000);
    if (mb_host_text_key(big, 15.0, 400, 0) < 0) break;
  }
  check(bigs == 128 && atomic_load(&pool_used) > POOL_MOST, "%d long texts on their own: pool %zu (most %zu)", bigs,
        (size_t)atomic_load(&pool_used), (size_t)POOL_MOST);
  check(main_ctx.lk_pool_len == lk_pool0 && main_ctx.n_lk == n_lk0,
        "long texts kept again in the frames' thread's own keys (%zu -> %zu units)", lk_pool0, main_ctx.lk_pool_len);
  int g4 = mb_host_atlas_generation();
  check(g4 != g3 && entries_n() == 0 && atomic_load(&pool_used) == 0 && big_used == 0,
        "long texts past half the pool not let go (%d keys, pool %zu)", entries_n(), (size_t)atomic_load(&pool_used));
  mfree(s);
  mfree(w);
  mfree(big);
  keys_stale = 1;
  mb_host_atlas_generation();
  printf("pool_room: %s (%d long words to past half the pool, a text of %d units on its own, %d of them past it)\n",
         failures == before ? "ok" : "FAILED", made, big_n, bigs);
}

typedef struct {
  moonbit_string_t text;
  int32_t gen, count;
  double out[21];
} ink_case;

static void *ink_thread(void *arg) {
  ink_case *c = (ink_case *)arg;
  c->count = mb_host_glyph_ink_bbox_detached(c->text, 24, 400, 0, c->out, 21, c->gen);
  return NULL;
}

static void check_ink_worker(ink_case *c, int expected, const double *out) {
  pthread_t thread;
  if (pthread_create(&thread, NULL, ink_thread, c) != 0) {
    check(0, "could not start ink worker");
    return;
  }
  pthread_join(thread, NULL);
  check(c->count == expected, "worker ink count: got %d, expected %d", c->count, expected);
  if (c->count == 3 && expected == 3)
    check(memcmp(c->out, out, sizeof c->out) == 0, "worker ink differs");
}

static int punctuation_covered(void) {
  FcPattern *pat = FcPatternCreate();
  FcObjectSet *os = FcObjectSetBuild(FC_CHARSET, NULL);
  FcFontSet *fonts = FcFontList(NULL, pat, os);
  int open = 0, close = 0, stop = 0;
  check(fonts && fonts->nfont > 0, "Fontconfig could not enumerate installed faces");
  for (int i = 0; fonts && i < fonts->nfont; i++) {
    FcCharSet *chars;
    if (FcPatternGetCharSet(fonts->fonts[i], FC_CHARSET, 0, &chars) != FcResultMatch) continue;
    open |= FcCharSetHasChar(chars, 0x300C);
    close |= FcCharSetHasChar(chars, 0x300D);
    stop |= FcCharSetHasChar(chars, 0x3002);
  }
  if (fonts) FcFontSetDestroy(fonts);
  FcObjectSetDestroy(os);
  FcPatternDestroy(pat);
  return open && close && stop;
}

static void glyph_ink_boxes(void) {
  ink_case c = {0};
  c.text = mstr("Ag ");
  c.gen = mb_host_atlas_generation();
  double out[21] = {0};
  check(mb_host_glyph_ink_bbox(c.text, 24, 400, 0, out, 7) == -1, "short capacity");
  check(mb_host_glyph_ink_bbox_detached(NULL, 24, 400, 0, out, 7, c.gen + 1) == -1, "stale empty text");
  check(mb_host_glyph_ink_bbox_detached(NULL, 24, 400, 0, out, 7, c.gen) == 0, "empty text");
  int n = mb_host_glyph_ink_bbox(c.text, 24, 400, 0, out, 21);
  check(n == 3, "expected three ASCII clusters, got %d", n);
  if (n == 3) {
    check(out[4] < 0 && out[13] > 0, "ascender and descender");
    check(out[16] > 0 && out[17] == 0 && out[18] == 0 && out[19] == 0 && out[20] == 0, "space ink");
  }
  check_ink_worker(&c, 3, out);
  mfree(c.text);

  c.text = mstr("「」。");
  int covered = punctuation_covered();
  int expected = covered ? 3 : -1;
  n = mb_host_glyph_ink_bbox(c.text, 24, 400, 0, out, 21);
  check(n == expected, "CJK punctuation: got %d, expected %d", n, expected);
  if (covered && n == 3) {
    check(out[3] > out[2] - out[5], "opening bracket ink lies to the right");
    check(out[9] - out[12] > out[10], "closing bracket ink lies to the left");
    check(out[19] > out[17] && out[20] > out[18], "ideographic full stop has ink");
  }
  check_ink_worker(&c, expected, out);
  printf("glyph_ink_boxes: CJK coverage %s, foreground %d, worker %d\n",
         covered ? "complete" : "incomplete", n, c.count);
  mfree(c.text);
}

static moonbit_string_t make_ascii_mb(const char *s) {
  int n = (int)strlen(s);
  moonbit_string_t out = moonbit_make_string_raw(n);
  for (int i = 0; i < n; i++) out[i] = (uint16_t)(unsigned char)s[i];
  return out;
}

static void face_features(void) {
  int before = failures;
  char *fam = some_family();
  check(fam != NULL, "face_features: no font family installed");
  if (!fam) return;
  moonbit_string_t mf = make_ascii_mb(fam);
  mb_host_face_add_family(1, mf);
  mb_host_face_add_family(17, mf);
  int gen = generation, fg = face_gen[17];

  // Try slot declaration only bumps face_gen[17] and stores spec.
  moonbit_string_t spec = make_ascii_mb("calt=1,clig=1,frac=0,liga=1,pwid=0,tnum=0,zero=1");
  mb_host_face_set_features(17, 1, spec);
  check(generation == gen && face_gen[17] == fg + 1, "try slot 17 features bumped wrong gen");
  check(faces[17].feat_set == 1 && faces[17].feat_spec && strcmp(faces[17].feat_spec, "calt=1,clig=1,frac=0,liga=1,pwid=0,tnum=0,zero=1") == 0,
        "face 17 feat_spec mismatch");

  // Layout attribute contains merged priority result: no_lig and style flags win over declared features.
  mb_host_face_set_ligatures(17, 0);
  face_pick fp;
  pick_face((17 << 8) | 32 | 64 | 128, &fp);
  PangoLayout *l = layout_with(ctx, &fp, "office 123 1/2", 14, 15.0, 400, (17 << 8) | 32 | 64 | 128);
  PangoAttrList *al = pango_layout_get_attributes(l);
  check(al != NULL, "layout missing font feature attr list");
  if (al) {
    PangoAttrIterator *it = pango_attr_list_get_iterator(al);
    PangoAttribute *at = pango_attr_iterator_get(it, PANGO_ATTR_FONT_FEATURES);
    check(at != NULL, "missing PANGO_ATTR_FONT_FEATURES");
    if (at) {
      const char *val = ((PangoAttrString *)at)->value;
      check(strstr(val, "calt=0") && strstr(val, "liga=0") && strstr(val, "clig=0"), "no_lig override missing: %s", val);
      check(strstr(val, "tnum=1") && strstr(val, "pwid=1") && strstr(val, "frac=1"), "style override missing: %s", val);
      check(strstr(val, "zero=1") != NULL, "declared zero=1 missing: %s", val);
      check(!strstr(val, "liga=1") && !strstr(val, "tnum=0"), "overridden values still present: %s", val);
    }
    pango_attr_iterator_destroy(it);
  }
  g_object_unref(l);
  face_pick_clear(&fp);

  // Clearing resets feat_set/feat_spec.
  mb_host_face_clear(17);
  mb_host_face_clear(1);
  check(!faces[17].feat_set && !faces[17].feat_spec && !faces[1].feat_set, "face_clear did not reset feat_set/feat_spec");
  g_free(fam);
  printf("face_features: %s\n", failures == before ? "ok" : "FAILED");
}

int main(void) {
  detached_first();
  ligatures_before_init();
  face_slots();
  face_features();
  face_fallback_chain();
  faces_of_one_name();
  atlas_lost();
  atlas_put_and_picture();
  local_fonts();
  cap_height();
  metrics_line();
  metrics_han();
  metrics_base();
  detached_parity();
  detached_edges();
  detached_local_keys();
  detached_stress();
  detached_many_files();
  pool_room();
  glyph_ink_boxes();
  if (failures) {
    fprintf(stderr, "linux_text_test: %d failure(s)\n", failures);
    return 1;
  }
  printf("linux_text_test: ok\n");
  return 0;
}
