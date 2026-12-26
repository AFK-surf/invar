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
// What a face costs (faces_cost): files given make one font map, as text is next asked for, and nothing else a face is
// told makes one; one let go of is freed, whether a loop is turned or not; a style's line, its capitals' height and its
// words take one font set. The line and the height are what Pango says of the fonts, though no words are laid out to
// measure them, the line the face's own whatever it falls back to.
//
// No layout is made of words to shape them or to draw a glyph, and what comes of it is a layout's: every cluster, its
// advance and its ink to the bit (words_as_laid_out), every glyph's picture to the byte (glyphs_as_laid_out), its font
// read no oftener than cairo needs to draw it. And words are shaped in proportion to their length (words_by_length).
//
// Built and run on Linux by scripts/check-linux-host.sh (linux_text.c included whole, its statics in reach; pangocairo,
// pangoft2 and fontconfig its libraries).

// (the font maps the frames' thread makes, counted, and those not freed yet: faces_cost; and the layouts any thread
// makes: words_as_laid_out, glyphs_as_laid_out. No header comes before linux_text.c: the first one read takes its
// _GNU_SOURCE, and with it the kind of lock fc_lock is)
#define pango_cairo_font_map_new map_counted
#define pango_layout_new layout_counted
#include "linux_text.c"
#undef pango_layout_new
#undef pango_cairo_font_map_new
static int maps_made, maps_there;
static void map_freed(gpointer none, GObject *map) {
  (void)none, (void)map;
  maps_there--;
}
PangoFontMap *pango_cairo_font_map_new(void);
PangoFontMap *map_counted(void) {
  PangoFontMap *map = pango_cairo_font_map_new();
  g_object_weak_ref(G_OBJECT(map), map_freed, NULL);
  maps_made++, maps_there++;
  return map;
}
static _Atomic int layouts_made;
PangoLayout *pango_layout_new(PangoContext *pc);
PangoLayout *layout_counted(PangoContext *pc) {
  layouts_made++;
  return pango_layout_new(pc);
}
// (how often FreeType reads a glyph, whoever asks: cairo and Pango ask here, and its own answers)
#include <dlfcn.h>
static _Atomic int glyphs_read;
FT_Error FT_Load_Glyph(FT_Face face, FT_UInt glyph, FT_Int32 how) {
  glyphs_read++;
  return ((FT_Error (*)(FT_Face, FT_UInt, FT_Int32))dlsym(RTLD_NEXT, "FT_Load_Glyph"))(face, glyph, how);
}
// (how many bytes a thread has had characters counted in, whoever asks: GLib's own answer)
static _Thread_local long counted;
glong g_utf8_strlen(const gchar *s, gssize n) {
  counted += n < 0 ? (long)strlen(s) : n;
  return ((glong(*)(const gchar *, gssize))dlsym(RTLD_NEXT, "g_utf8_strlen"))(s, n);
}
// (how many comparisons a thread's code has made, linux_text.c's and this file's: the build has each said here,
// -fsanitize-coverage=trace-cmp)
static _Thread_local long compared;
#define COMPARED(of, type) \
  void __sanitizer_cov_trace_##of(type a, type b) { (void)a, (void)b, compared++; }
COMPARED(cmp1, uint8_t)
COMPARED(cmp2, uint16_t)
COMPARED(cmp4, uint32_t)
COMPARED(cmp8, uint64_t)
COMPARED(const_cmp1, uint8_t)
COMPARED(const_cmp2, uint16_t)
COMPARED(const_cmp4, uint32_t)
COMPARED(const_cmp8, uint64_t)
COMPARED(cmpf, float)
COMPARED(cmpd, double)
void __sanitizer_cov_trace_switch(uint64_t of, void *cases) { (void)of, (void)cases, compared++; }

#include <limits.h>
#include <pango/pangofc-font.h>
#include <pango/pangofc-fontmap.h>
#include <stdarg.h>
#include <stdbool.h>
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
  PangoFont *font = font_drawing(0, letters_language(), 0, 40.0, 400, f << 8);
  FcChar8 *file = NULL;
  int is = font && FcPatternGetString(pango_fc_font_get_pattern(PANGO_FC_FONT(font)), FC_FILE, 0, &file) == FcResultMatch &&
           !strcmp((char *)file, path);
  if (font) g_object_unref(font);
  return is;
}

// How wide `words` are, asked for by family `family`, or in face `f` where it is none.
static double wide_as(const char *words, const char *family, int f) {
  init();
  PangoLayout *l = make_layout(words, -1, 40.0, 400, f << 8);
  if (family) {
    PangoFontDescription *d = desc_with(family, 40.0, 400, 0);
    pango_layout_set_font_description(l, d);
    pango_font_description_free(d);
  }
  int w = 0;
  pango_layout_get_size(l, &w, NULL);
  g_object_unref(l);
  return w / (double)PANGO_SCALE;
}

// How wide some words are in face `f`, upright and at a book's weight.
static double wide_in(int f) { return wide_as("Wimmill 0123", NULL, f); }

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
    check(mb_host_face_add(17, mstr(one), 0) && mb_host_face_add(18, mstr(two), 0), "faces 17 and 18 taken");
    check(fabs(wide_in(17) - w_one) < 0.01, "face 17 is %g wide in its own file, drawn %g", w_one, wide_in(17));
    check(fabs(wide_in(18) - w_two) < 0.01, "face 18 is %g wide in its own file, drawn %g", w_two, wide_in(18));

    // (called as a family installed here is: the one of the two that is not as wide as the installed)
    char *fam = some_family();
    if (fam && g_str_is_ascii(fam)) {
      check(mb_host_face_add_family(19, mstr(fam)), "face 19 taken");
      double installed = wide_in(19);
      int f_one = fabs(installed - w_one) > 2.0;
      double w_like = f_one ? w_one : w_two;
      check(renamed(f_one ? first : second, fam, like) && mb_host_face_add(19, mstr(like), 0), "a file called %s taken",
            fam);
      check(fabs(wide_in(19) - w_like) < 0.01, "face 19, its file called %s, is %g wide in it, drawn %g (installed %g)",
            fam, w_like, wide_in(19), installed);
    } else {
      printf("faces_of_one_name: a file called as an installed family skipped (%s)\n", fam ? fam : "none installed");
    }

    // (one more file of the name: one more weight of the same face)
    face_pick was, now;
    pick_face(17 << 8, &was);
    size_t rules_before = face_rules_added;
    check(mb_host_face_add(17, mstr(one), 400) && mb_host_face_add(17, mstr(one), 700),
          "face 17 repeated same file taken");
    check(face_rules_added == rules_before,
          "repeated mb_host_face_add with same (path, family, name) added %zu rules", face_rules_added - rules_before);
    check(mb_host_face_add(17, mstr(two), 700), "face 17 takes another weight");
    pick_face(17 << 8, &now);
    check(strcmp(now.family, was.family) == 0, "face 17 given another weight: set in '%s', before in '%s'", now.family,
          was.family);
    // (and one that says a family of its own, as a cut made smaller may: a cut of it all the same)
    check(renamed(second, "Invar Twins Medium", like) && mb_host_face_add(17, mstr(like), 500), "a cut of another name taken");
    pick_face(17 << 8, &now);
    check(strcmp(now.family, was.family) == 0, "face 17 given a cut of another name: set in '%s', before in '%s'",
          now.family, was.family);
    mb_host_face_clear(17);
    check(mb_host_face_add(17, mstr(two), 0), "face 17 taken again");
    check(fabs(wide_in(17) - w_two) < 0.01, "face 17 given up, then given the other file (%g wide): drawn %g", w_two,
          wide_in(17));
    // (read as often as it is given, it goes by one such name at a time: they do not add up,
    // and repeated clear+add cycles reach a steady state with 0 extra Fontconfig scan rules)
    size_t rules_steady = face_rules_added;
    for (int i = 0; i < 10; i++) {
      mb_host_face_clear(17);
      check(mb_host_face_add(17, mstr(two), 0), "face 17 clear+add cycle %d taken", i);
    }
    check(face_rules_added == rules_steady,
          "clear+add(17, two) x10 added %zu extra scan rules (expected 0)", face_rules_added - rules_steady);
    FcFontSet *given = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication);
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
    check(mb_host_face_add(17, mstr(one), 0) && mb_host_face_add(18, mstr(two), 0), "warmup 17/18 solo");
    size_t rules_alt = face_rules_added;
    for (int i = 0; i < 10; i++) {
      mb_host_face_clear(17);
      mb_host_face_clear(18);
      if (i % 3 == 0) {
        check(mb_host_face_add(17, mstr(one), 0) && mb_host_face_add(18, mstr(two), 0), "alt cycle %d (one/two)", i);
        check(fabs(wide_in(17) - w_one) < 0.01 && fabs(wide_in(18) - w_two) < 0.01,
              "alt cycle %d widths: 17=%g (exp %g), 18=%g (exp %g)", i, wide_in(17), w_one, wide_in(18), w_two);
      } else if (i % 3 == 1) {
        check(mb_host_face_add(17, mstr(two), 0) && mb_host_face_add(18, mstr(one), 0), "alt cycle %d (two/one)", i);
        check(fabs(wide_in(17) - w_two) < 0.01 && fabs(wide_in(18) - w_one) < 0.01,
              "alt cycle %d widths: 17=%g (exp %g), 18=%g (exp %g)", i, wide_in(17), w_two, wide_in(18), w_one);
      } else {
        check(mb_host_face_add(17, mstr(one), 0) && mb_host_face_add(18, mstr(one), 0), "alt cycle %d (one/one)", i);
        check(fabs(wide_in(17) - w_one) < 0.01 && fabs(wide_in(18) - w_one) < 0.01,
              "alt cycle %d widths: 17=%g, 18=%g (exp %g)", i, wide_in(17), wide_in(18), w_one);
      }
    }
    check(face_rules_added == rules_alt,
          "alternating 17/18 x10 added %zu extra scan rules (expected 0)", face_rules_added - rules_alt);

    // (two slots sharing one's group, then slot 17 appends second weight two: slot 18 stays isolated at w_one)
    mb_host_face_clear(17);
    mb_host_face_clear(18);
    check(mb_host_face_add(17, mstr(one), 0) && mb_host_face_add(18, mstr(one), 0), "17/18 share one");
    check(mb_host_face_add(17, mstr(two), 700), "17 appends second weight two while 18 shares one");
    check(fabs(wide_in(18) - w_one) < 0.01, "slot 18 polluted after slot 17 appended two: drawn %g (exp %g)",
          wide_in(18), w_one);

    // (unshared multi-weight clear+add cycle x10: steady state adds 0 scan rules and 0 FcSetApplication patterns)
    mb_host_face_clear(17);
    mb_host_face_clear(18);
    for (int i = 0; i < 2; i++) {
      mb_host_face_clear(17);
      check(mb_host_face_add(17, mstr(one), 400) && mb_host_face_add(17, mstr(two), 700),
            "unshared multi-weight warmup %d", i);
    }
    size_t rules_mw = face_rules_added;
    FcFontSet *fs_mw0 = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication);
    int nfont_mw0 = fs_mw0 ? fs_mw0->nfont : 0;
    for (int i = 0; i < 10; i++) {
      mb_host_face_clear(17);
      check(mb_host_face_add(17, mstr(one), 400) && mb_host_face_add(17, mstr(two), 700),
            "unshared multi-weight cycle %d", i);
    }
    FcFontSet *fs_mw1 = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication);
    int nfont_mw1 = fs_mw1 ? fs_mw1->nfont : 0;
    check(face_rules_added == rules_mw,
          "unshared multi-weight clear+add x10 added %zu extra scan rules (expected 0)", face_rules_added - rules_mw);
    check(nfont_mw1 == nfont_mw0,
          "unshared multi-weight clear+add x10 grew FcSetApplication nfont %d -> %d (expected 0)", nfont_mw0, nfont_mw1);

    // (shared solo slot 18 + forked multi-weight slot 17 cycle x10: 0 extra rules, 0 extra patterns, slot 18 isolated)
    mb_host_face_clear(17);
    mb_host_face_clear(18);
    check(mb_host_face_add(18, mstr(one), 400), "slot 18 holds solo one");
    mb_host_face_clear(17);
    check(mb_host_face_add(17, mstr(one), 400) && mb_host_face_add(17, mstr(two), 700),
          "shared fork multi-weight warmup");
    size_t rules_sh = face_rules_added;
    FcFontSet *fs_sh0 = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication);
    int nfont_sh0 = fs_sh0 ? fs_sh0->nfont : 0;
    for (int i = 0; i < 10; i++) {
      mb_host_face_clear(17);
      check(mb_host_face_add(17, mstr(one), 400) && mb_host_face_add(17, mstr(two), 700),
            "shared fork multi-weight cycle %d", i);
      check(fabs(wide_in(18) - w_one) < 0.01, "shared fork cycle %d polluted slot 18: drawn %g (exp %g)",
            i, wide_in(18), w_one);
    }
    FcFontSet *fs_sh1 = FcConfigGetFonts(FcConfigGetCurrent(), FcSetApplication);
    int nfont_sh1 = fs_sh1 ? fs_sh1->nfont : 0;
    check(face_rules_added == rules_sh,
          "shared fork multi-weight x10 added %zu extra scan rules (expected 0)", face_rules_added - rules_sh);
    check(nfont_sh1 == nfont_sh0,
          "shared fork multi-weight x10 grew FcSetApplication nfont %d -> %d (expected 0)", nfont_sh0, nfont_sh1);

    // (what a file has none of is looked for as by the name it gives, which fontconfig may know for a code's or a serif's:
    // whichever of these the file has, all are as wide as asked for by that name)
    static const char *const words[] = {"\u0416\u0443\u043a", "\u03a9\u03bb", "\u05d0\u05d1", "\u0e01\u0e02", "\u2502\u2713"};
    static const char *const known[] = {"Luxi Mono", "Luxi Serif"};
    for (size_t k = 0; k < G_N_ELEMENTS(known); k++) {
      if (family_installed(known[k])) continue;
      mb_host_face_clear(18);
      check(renamed(first, known[k], like) && mb_host_face_add(18, mstr(like), 0), "a file called %s taken", known[k]);
      for (size_t i = 0; i < G_N_ELEMENTS(words); i++) {
        double in_face = wide_as(words[i], NULL, 18), by_name = wide_as(words[i], known[k], 0);
        check(in_face == by_name, "'%s' in a file called %s: %g wide in its face, %g by its name", words[i], known[k],
              in_face, by_name);
      }
    }

    // (one with a face's name for its own, and one lying where no rule can say, which fontconfig complains of: each drawn
    // in its own file all the same)
    char *odd = g_build_filename(dir, "od\033d.ttf", NULL);
    static const char *const odds[] = {"INVAR-FACE-1 Own", "Invar Odd"};
    for (size_t k = 0; k < G_N_ELEMENTS(odds); k++) {
      const char *at = k ? odd : like;
      mb_host_face_clear(18);
      check(renamed(first, odds[k], at) && mb_host_face_add(18, mstr(at), 0), "a file called %s taken", odds[k]);
      check(drawn_from(18, at), "a file called %s is not drawn in itself", odds[k]);
    }
    g_unlink(odd);
    g_free(odd);

    // (a file of several families, a collection: a face given it is set in the first of them, the others not called so)
    for (guint i = 0; i < files->len; i++) {
      const char *file = files->pdata[i];
      if (!g_str_has_suffix(file, ".ttc") && !g_str_has_suffix(file, ".otc")) continue;
      mb_host_face_clear(19);
      check(mb_host_face_add(19, mstr(file), 0), "face 19 taken from a collection");
      for (int k = 0; given && k < given->nfont; k++) {
        FcChar8 *of = NULL, *own = NULL, *too = NULL;
        if (FcPatternGetString(given->fonts[k], FC_FILE, 0, &of) != FcResultMatch || strcmp((char *)of, file)) continue;
        FcPatternGetString(given->fonts[k], FC_FAMILY, 0, &own);
        int called = 0;
        for (int v = 0; FcPatternGetString(given->fonts[k], FC_FAMILY, v, &too) == FcResultMatch; v++)
          called |= strcmp((char *)too, faces[19].family) == 0;
        check(called == !strcmp((char *)own, faces[19].files), "a collection of %s: its %s %s", faces[19].files, own,
              called ? "called by the face's name" : "not called by the face's name");
      }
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

// ---- words shaped as a layout has them ----

static int by_start(const void *a, const void *b) { return ((const cluster *)a)->start - ((const cluster *)b)->start; }

// The clusters of `t` as a layout of it has them (c->cs): the glyphs of a run put together by the character each began
// from, whatever their order, a cluster as long as up to the next one's start or its run's end. What shape_clusters
// says is held to these.
static void laid_clusters(linux_shape_ctx *c, PangoContext *pc, const face_pick *fp, const utf8_text *t, double size,
                          int weight, int style) {
  PangoLayout *l = layout_with(pc, fp, t->s, t->n, size, weight, style);
  c->n_cs = 0;
  c->missing = 0;
  c->cs = realloc(c->cs, sizeof *c->cs * (size_t)(t->n + 1));
  for (GSList *line = pango_layout_get_lines_readonly(l); line; line = line->next) {
    for (GSList *r = ((PangoLayoutLine *)line->data)->runs; r; r = r->next) {
      const PangoItem *item = ((PangoGlyphItem *)r->data)->item;
      PangoGlyphString *g = ((PangoGlyphItem *)r->data)->glyphs;
      int first = c->n_cs;
      for (int i = 0; i < g->num_glyphs; i++) {
        int start = item->offset + g->log_clusters[i], k = first, end = i;
        while (k < c->n_cs && c->cs[k].start != start) k++;
        if (k == c->n_cs) {
          c->cs[c->n_cs++] = (cluster){.start = start};
          while (end < g->num_glyphs && g->log_clusters[end] == g->log_clusters[i]) end++;
          pango_glyph_string_extents_range(g, i, end, item->analysis.font, &c->cs[k].ink, NULL);
        }
        c->cs[k].adv += metric(g->glyphs[i].geometry.width);
        if (g->glyphs[i].glyph & PANGO_GLYPH_UNKNOWN_FLAG) c->missing = 1;
      }
      qsort(c->cs + first, (size_t)(c->n_cs - first), sizeof *c->cs, by_start);
      for (int k = first; k < c->n_cs; k++)
        c->cs[k].end = k + 1 < c->n_cs ? c->cs[k + 1].start : item->offset + item->length;
    }
  }
  g_object_unref(l);
  qsort(c->cs, (size_t)c->n_cs, sizeof *c->cs, by_start);
}

// Whether `s` has what only a layout says (runs_of): one is made of it.
static int laid_out_for(const char *s) { return strchr(s, '\t') || strstr(s, "\u2028") || strstr(s, "\u2027"); }

// `s` (`n` bytes) shaped in this style as a layout has it, here and in a map as a thread off this one has: every
// cluster with its advance and its ink to the bit, and whether a glyph is in no font. Where it is not, said once. And
// no layout made for it.
static int shaped_as_laid(const char *why, const char *s, int n, double size, int weight, int style) {
  static PangoFontMap *off;  // (made anew with this thread's, of the same fonts)
  static PangoContext *off_ctx, *of;
  static linux_shape_ctx got, want;
  init();
  if (of != ctx) {
    if (off) g_object_unref(off_ctx), g_object_unref(off);
    off = shape_font_map_new();
    off_ctx = context_new(off);
    of = ctx;
  }
  utf8_text t = {malloc((size_t)n + 1), n, NULL};  // (its own copy: nothing past its end is anyone's to read)
  memcpy(t.s, s, (size_t)n + 1);
  int same = 1;
  for (int k = 0; k < 2 && same; k++) {
    PangoContext *pc = k ? off_ctx : ctx;
    face_pick fp;
    pick_face(style, &fp);
    got.measure_ink = 1;
    laid_clusters(&want, pc, &fp, &t, size, weight, style);
    int laid = layouts_made;
    shape_clusters(&got, pc, &fp, &t, size, weight, style);
    face_pick_clear(&fp);
    check(layouts_made == laid || laid_out_for(t.s), "%s, style %x: laid out to be shaped", why, style);
    int at = 0;
    while (at < got.n_cs && at < want.n_cs && !memcmp(&got.cs[at], &want.cs[at], sizeof(cluster))) at++;
    same = at == got.n_cs && at == want.n_cs && got.missing == want.missing;
    if (same) continue;
    GString *codes = g_string_new(NULL);
    for (const char *c = s; c < s + n; c = g_utf8_next_char(c))
      g_string_append_printf(codes, " %04X", g_utf8_get_char(c));
    cluster none = {0}, g = at < got.n_cs ? got.cs[at] : none, w = at < want.n_cs ? want.cs[at] : none;
    check(0,
          "%s, style %x, %g, %d, %s:%s: shaped into %d clusters%s, laid out %d%s; at %d: bytes %d to %d, %.17g wide, "
          "ink %d %d %d %d, laid out %d to %d, %.17g, %d %d %d %d",
          why, style, size, weight, k ? "off this thread" : "here", codes->str, got.n_cs,
          got.missing ? " (a glyph missing)" : "", want.n_cs, want.missing ? " (a glyph missing)" : "", at, g.start,
          g.end, g.adv, g.ink.x, g.ink.y, g.ink.width, g.ink.height, w.start, w.end, w.adv, w.ink.x, w.ink.y,
          w.ink.width, w.ink.height);
    g_string_free(codes, TRUE);
  }
  free(t.s);
  return same;
}

// Words and what each is there for (`n` its bytes, where one of them is 0).
static const struct {
  const char *why, *s;
  int n;
} shaped_words[] = {
    {"letters kerned and joined", "AVATAR To office fi ffl"},
    {"nothing", ""},
    {"spaces, the last ones too", " a  b\u00A0c\u3000  "},
    {"figures and fractions", "$84,611.20 -3.5% 1/2 3/4 x\u00B2"},
    {"marks over letters, one over none", "\u0301a e\u0301 n\u0323\u0303 \u0627\u0651\u064E"},
    {"a font to each script", "Invar 界面 пример ελληνικά ไทย 한국어 カナ"},
    {"Han's marks", "“「中文」”，（测试）。……"},
    {"letters that change places", "क्षत्रिय हिन्दी தமிழ் កម្ពុជា"},
    {"emoji of several characters", "👍🏽 🇯🇵 👩‍👩‍👧‍👦 5\uFE0F\u20E3 ❤\uFE0E ❤\uFE0F 🏴"},
    {"right to left", "שלום עולם مرحبا بالعالم"},
    {"both ways, figures and brackets between", "abc שלום 123 (def) مرحبا 456, xyz"},
    {"right to left, begun by what goes neither way", "123 (שלום) abc"},
    {"each paragraph its own way, one of neither the way of the one before", "שלום\n12 (3)\nabc 4\n(5) 6\nمرحبا\n7!"},
    {"a paragraph of neither way first: the way of the whole", "12 (3)\nשלום abc\n(4)"},
    {"every end of a paragraph", "a\nb\r\nc\rd\u2029e\n\n"},
    {"told which way to go", "a\u202Eabc\u202C d\u2067שלום 12\u2069\u200F(e)"},
    {"characters of no width", "a\u200Bb\u200D\u200Cc\u2060d\u00ADe\uFEFF"},
    {"controls", "a\001b\177\302\205c"},
    {"characters no font has", "a\U0010FFFFb\u0378\uE000 \uFFFD"},
    {"a text ended by a 0", "ab\0cd", 5},
    {"tabs", "a\tbbb\t\tc"},
    {"a tab, right to left", "שלום\tabc\t1"},
    {"lines ended within a paragraph", "one \u2028two  \u2028 \u2028"},
    {"lines ended within a paragraph, right to left", "שלום \u2028abc 12"},
    {"a line ended by a hyphenation point", "syl\u2027la\u2027\nble\u2027"},
    {"more runs than a few", "aあаαあ1あaあаαあ2あaあаαあ3あaあаαあ4あaあаαあ5あaあаαあ6あaあаαあ7あ"},
};

// Every one of them in each of `n` styles, `size` and `weight`.
static void words_shaped(const int *styles, size_t n, double size, int weight) {
  for (size_t w = 0; w < G_N_ELEMENTS(shaped_words); w++) {
    const char *s = shaped_words[w].s;
    int bytes = shaped_words[w].n ? shaped_words[w].n : (int)strlen(s);
    for (size_t i = 0; i < n; i++) shaped_as_laid(shaped_words[w].why, s, bytes, size, weight, styles[i]);
  }
}

// (a number below `n`, the same ones each time)
static unsigned roll_seed = 1;
static unsigned roll(size_t n) {
  roll_seed = roll_seed * 1103515245u + 12345u;
  return (roll_seed >> 16) % (unsigned)n;
}

// Text is shaped with no layout made of it into what a layout has: over the table's words in every style (in faces of
// files too: faces_cost), and over words of any characters, the same ones each time.
static void words_as_laid_out(void) {
  int before = failures;
  static const int styles[] = {0, 1, 2, 4, 8, 16, 32, 64, 128, 1 | 8 | 32};
  words_shaped(styles, G_N_ELEMENTS(styles), 13.0, 400);
  words_shaped(styles, 4, 22.5, 700);
  // (kinds of characters, each a few reaches of them, the first and the last of each)
  static const gunichar kinds[][8] = {
      {' ', '~', 0xA0, 0x17F, 0x2010, 0x2027, 0x2070, 0x209C},
      {'a', 'z', 0x300, 0x36F, 0x370, 0x4FF, 0x1E00, 0x1EFF},
      {0x5B0, 0x5EA, 0x60C, 0x6F9, 0x200B, 0x200F, 0x202A, 0x202E},
      {0x5D0, 0x5EA, '0', '9', 0x2066, 0x2069, '!', '/'},
      {0x3000, 0x30FF, 0x4E00, 0x4FFF, 0xAC00, 0xACFF, 0xFF00, 0xFFEF},
      {0x900, 0x97F, 0xE01, 0xE5B, 0xB80, 0xBFF, 0x1780, 0x17FF},
      {0x1F1E6, 0x1F1FF, 0x1F3FB, 0x1F3FF, 0x1F440, 0x1F64F, 0x200D, 0x200D},
      {0x23, 0x39, 0xFE0E, 0xFE0F, 0x20D0, 0x20E3, 0x2600, 0x27BF},
      {0x0, 0x20, 0x7F, 0xAD, 0x2028, 0x2029, 0x205F, 0x2064},
      {0xE000, 0xE003, 0x378, 0x37F, 0xFFF9, 0xFFFF, 0x10FFFE, 0x10FFFF},
  };
  int bad = 0, tried = 0;
  for (; tried < 600 && bad < 10; tried++) {
    GString *s = g_string_new(NULL);
    int one = roll(G_N_ELEMENTS(kinds)), other = roll(G_N_ELEMENTS(kinds));
    for (int n = 1 + roll(16); n > 0; n--) {
      const gunichar *of = kinds[roll(3) ? one : other] + 2 * (roll(4));
      g_string_append_unichar(s, of[0] + roll(of[1] - of[0] + 1));
    }
    int bold = !roll(4);  // (in the sizes and weights above: a font is slow to open, and its line to measure)
    bad += !shaped_as_laid("any characters", s->str, (int)s->len, bold ? 22.5 : 13.0, bold ? 700 : 400,
                           styles[roll(bold ? 4 : G_N_ELEMENTS(styles))]);
    g_string_free(s, TRUE);
  }
  printf("words_as_laid_out: %s (%d words of any characters)\n", failures == before ? "ok" : "FAILED", tried);
}

// Words are shaped in proportion to their length: two thousand letters that one font draws in one direction, whichever,
// or ten to a paragraph, take no more than two hundred times what ten take, their ink asked for or not. What they take:
// the comparisons, and the bytes Pango counts the characters of.
static void words_by_length(void) {
  int before = failures;
  static const char *ways[][2] = {
      {"from left to right", "abcdefghij"}, {"from right to left", "אבגדהוזחטי"}, {"in paragraphs", "abcdefghi\n"}};
  static const int long_as[] = {10, 2000};
  double *out = test_alloc(7 * 2000, sizeof(double));
  for (size_t w = 0; w < G_N_ELEMENTS(ways); w++) {
    mb_host_shape(mstr(ways[w][1]), 13.0, 400, 0, out);
    if (main_ctx.missing) {
      printf("words_by_length: letters %s skipped (no installed font has them)\n", ways[w][0]);
      continue;
    }
    long took[2][2];
    for (int i = 0; i < 2; i++) {
      GString *s = g_string_new(NULL);
      for (int n = 0; n < long_as[i]; n += 10) g_string_append(s, ways[w][1]);
      moonbit_string_t words = mstr(s->str);
      for (int ink = 0; ink < 2; ink++) {
        compared = counted = 0;
        int n =
            ink ? mb_host_glyph_ink_bbox(words, 13.0, 400, 0, out, 7 * 2000) : mb_host_shape(words, 13.0, 400, 0, out);
        took[ink][i] = compared + counted;
        check(n == long_as[i], "%d letters %s: %d clusters", long_as[i], ways[w][0], n);
      }
      g_string_free(s, TRUE);
    }
    for (int ink = 0; ink < 2; ink++)
      check(took[ink][0] > 0 && took[ink][1] <= 200 * took[ink][0],
            "letters %s%s: ten take %ld comparisons and bytes counted, two thousand %ld", ways[w][0],
            ink ? ", their ink asked for" : "", took[ink][0], took[ink][1]);
  }
  printf("words_by_length: %s\n", failures == before ? "ok" : "FAILED");
}

// ---- glyphs drawn as a layout draws them ----

// `s` drawn in this style, at each phase, into what a layout of it draws on that baseline: every pixel, with one of
// room round its ink. Nothing drawn where it has no ink, or where that would be over MAX_PX a side. And no layout made
// for it. (Of several runs, one with a character no font has, the size and the place alone: the digits in its box stand
// on a quarter of a pixel, and one half way between two goes to either by how far the picture is moved.)
static void drawn_as_laid(const char *why, const char *s, double size, int weight, int style) {
  init();
  moonbit_string_t words = mstr(s);
  int key = intern(words, Moonbit_array_length(words), size, weight, style);
  PangoLayout *l = make_layout(s, (int)strlen(s), size, weight, style);
  PangoLayoutLine *line = pango_layout_get_line_readonly(l, 0);
  PangoRectangle ink;
  pango_layout_line_get_extents(line, &ink, NULL);
  // (a glyph of its own is laid out with room round it, to see that nothing of it is cut. Several of one font, and the
  // box of a character no font has, on the host's own pixels: cairo and Pango round them by where they are)
  double sc = text_scale, past = 0;
  int own = 1, same = 1, by_place = line->runs && line->runs->next && pango_layout_get_unknown_glyphs_count(l);
  for (GSList *i = line->runs; i; i = i->next) {
    const PangoGlyphItem *run = i->data;
    if (run->glyphs->num_glyphs != 1 || run->glyphs->glyphs[0].glyph & PANGO_GLYPH_UNKNOWN_FLAG) own = 0;
    if (weight_drawn_on(run->item->analysis.font)) past = size / 10;
  }
  int room = own ? 5 : 1;
  double x0 = metric(ink.x) - past, y0 = metric(ink.y) - past;
  double x1 = metric(ink.x + ink.width) + past, y1 = metric(ink.y + ink.height) + past;
  for (int sub = 0; sub < 4 && same; sub++) {
    double dx = sub_dx(sub);
    int left = (int)floor(x0 * sc + dx) - room, w = (int)ceil(x1 * sc + dx) + room - left;
    int top = (int)floor(y0 * sc) - room, h = (int)ceil(y1 * sc) + room - top;
    cairo_surface_t *laid = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    cairo_t *cr = cairo_create(laid);
    cairo_translate(cr, dx - left, -top);
    cairo_scale(cr, sc, sc);
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_move_to(cr, 0, 0);
    pango_cairo_show_layout_line(cr, line);
    cairo_destroy(cr);
    cairo_surface_flush(laid);
    // (its ink, lx to rx and ty to by)
    const uint32_t *px = (const uint32_t *)cairo_image_surface_get_data(laid);
    int row = cairo_image_surface_get_stride(laid) / 4, lx = w, ty = h, rx = -1, by = -1;
    for (int i = 0; i < w * h; i++) {
      int x = i % w, y = i / w;
      if (!(px[y * row + x] >> 24)) continue;
      lx = MIN(lx, x), rx = MAX(rx, x), ty = MIN(ty, y), by = MAX(by, y);
    }
    int pw = rx - lx + 3, ph = by - ty + 3, made = layouts_made;
    if (rx < 0 || pw > MAX_PX || ph > MAX_PX) pw = ph = 0;
    double seven[7];
    mb_host_glyph(key | sub << 26, seven);
    check(layouts_made == made || laid_out_for(s), "%s, style %x: laid out to be drawn", why, style);
    int at_x = (int)lround(seven[4] * sc) - left, at_y = (int)lround(seven[5] * sc) - top, off = 0;
    if (!pw) {
      same = !held_px && !seven[2] && !seven[3];
    } else {
      same = held_px && held_w == pw && held_h == ph && at_x == lx - 1 && at_y == ty - 1;
      for (int i = 0; same && !by_place && i < pw * ph; i++) {
        const uint8_t *g = held_px + (size_t)i * (held_colour ? 4 : 1);
        uint32_t got = held_colour ? (uint32_t)g[3] << 24 | g[0] << 16 | g[1] << 8 | g[2] : g[0] * 0x01010101u;
        int x = at_x + i % pw, y = at_y + i / pw;
        off += got != (x < 0 || y < 0 || x >= w || y >= h ? 0 : px[y * row + x]);
      }
      same = same && !off;
    }
    check(same,
          "%s, style %x, %g, %d, %g pixels a point, phase %d: drawn %d by %d at %d, %d, laid out %d by %d at %d, %d; "
          "%d pixels not the same",
          why, style, size, weight, sc, sub, held_px ? held_w : 0, held_px ? held_h : 0, at_x, at_y, pw, ph, lx - 1,
          ty - 1, off);
    cairo_surface_destroy(laid);
  }
  g_object_unref(l);
}

// What is drawn as one glyph, and what each is there for.
static const struct {
  const char *why, *s;
} drawn_words[] = {
    {"a letter", "R"},
    {"one that leans out of its room", "f"},
    {"one with a foot", "Q"},
    {"an accent far over it", "\u1EAA"},
    {"marks a font places over and under", "q\u0308\u0304\u0323"},
    {"a mark of another font", "\u0915\u0301"},
    {"Han", "界"},
    {"Han with a mark of another font", "漢\u0301"},
    {"a word whose letters join", "مُحَمَّد"},
    {"letters that lie over each other", "لا"},
    {"figures after them, right to left", "لا12"},
    {"letters that change places", "क्षत्रिय"},
    {"two scripts, on the baseline of the first", "界क"},
    {"a vowel and a tone over a letter", "ที่"},
    {"an emoji", "👍"},
    {"a family of four", "👩\u200D👩\u200D👧\u200D👦"},
    {"a flag", "🇯🇵"},
    {"a skin tone", "👋🏽"},
    {"a key cap", "5\uFE0F\u20E3"},
    {"an emoji as text", "❤\uFE0E"},
    {"a character no font has", "\U0010FFFF"},
    {"one after a letter", "a\uE000"},
    {"nothing to see", " "},
    {"a character of no width", "\u200B"},
};

// Every one of them in each of `n` styles, `size` and `weight`.
static void words_drawn(const int *styles, size_t n, double size, int weight) {
  for (size_t w = 0; w < G_N_ELEMENTS(drawn_words); w++)
    for (size_t i = 0; i < n; i++) drawn_as_laid(drawn_words[w].why, drawn_words[w].s, size, weight, styles[i]);
}

// A glyph is drawn with no layout made of it into what a layout draws, at every scale (in faces of files too:
// faces_cost), up to the largest picture; and its font read as seldom as cairo can draw it: once for its box and once
// for its picture, once more for its box at a phase.
static void glyphs_as_laid_out(void) {
  int before = failures;
  double was = text_scale;
  static const double scales[] = {1, 1.25, 1.5, 2, 3};
  static const int styles[] = {0, 1, 2, 4 | 1, 16};
  for (size_t i = 0; i < G_N_ELEMENTS(scales); i++) {
    mb_text_set_scale(scales[i]);
    words_drawn(styles, G_N_ELEMENTS(styles), 13.0, 400);
    words_drawn(styles, 2, 22.5, 700);
  }

  // (the largest, at a scale of 3: from under MAX_PX to over it, `step` pixels at a time; a weight drawn on takes room of
  // its own round the ink)
  static const struct {
    const char *s;
    int weight, step;
  } largest[] = {{"\u2014", 400, 1}, {"|", 400, 1}, {"一", 700, 12}};
  for (size_t i = 0; i < G_N_ELEMENTS(largest); i++) {
    PangoLayout *l = make_layout(largest[i].s, -1, 100.0, largest[i].weight, 0);
    PangoRectangle ink;
    pango_layout_get_extents(l, &ink, NULL);
    double a_point = 3 * metric(MAX(ink.width, ink.height)) / 100;
    g_object_unref(l);
    for (int k = -5; k <= 3; k++)
      drawn_as_laid("the largest", largest[i].s, (MAX_PX + k * largest[i].step) / a_point, largest[i].weight, 0);
  }

  mb_text_set_scale(2);
  // (one glyph each, though a character of no width goes with one; in a size nothing is drawn in before. Shaped before
  // the count, and none counted that no font here has: of a box Pango reads the digits, to say how wide it is and to
  // draw it)
  static const char *alone[] = {"G", "k\u200D", "&", "界", "🦜"};
  double *shaped = test_alloc(4 * 2, sizeof(double)), seven[7];
  for (size_t i = 0; i < G_N_ELEMENTS(alone); i++) {
    moonbit_string_t s = mstr(alone[i]);
    mb_host_shape(s, 19.25, 400, 0, shaped);
    if (main_ctx.missing) continue;
    int key = intern(s, Moonbit_array_length(s), 19.25, 400, 0), sub = i & 1, read = glyphs_read;
    mb_host_glyph(key | sub << 26, seven);
    check(held_px && glyphs_read - read <= 2 + sub, "'%s' at phase %d: read %d times to be drawn", alone[i], sub,
          glyphs_read - read);
  }
  mb_text_set_scale(was);
  printf("glyphs_as_laid_out: %s\n", failures == before ? "ok" : "FAILED");
}

// (the font sets looked up since last begun again at 0: those of a face of files, and any other)
static int sets_face, sets_other;
static void set_counted(FcPattern *p, gpointer data) {
  (void)data;
  FcChar8 *family = NULL;
  FcPatternGetString(p, FC_FAMILY, 0, &family);
  *(family && g_str_has_prefix((char *)family, FACE_NAME) ? &sets_face : &sets_other) += 1;
}

// What Pango's own metrics say of the line of font `f`, its ascent and descent (`f` let go of).
static void pango_line(PangoFont *f, double *out) {
  PangoFontMetrics *m = pango_font_get_metrics(f, NULL);
  out[0] = metric(pango_font_metrics_get_ascent(m));
  out[1] = metric(pango_font_metrics_get_descent(m));
  pango_font_metrics_unref(m);
  g_object_unref(f);
}

// How high the ink of an H laid out in this style stands over its baseline.
static double pango_capital(double size, int weight, int style) {
  PangoLayout *l = make_layout("H", 1, size, weight, style);
  PangoRectangle ink;
  pango_layout_get_extents(l, &ink, NULL);
  double high = metric(pango_layout_get_baseline(l) - ink.y);
  g_object_unref(l);
  return high;
}

static void died_on(gpointer thread, GObject *gone) {
  (void)gone;
  *(GThread **)thread = g_thread_self();
}
static gpointer unref_off(gpointer map) {
  g_object_unref(map);
  return NULL;
}

// What a face costs, and that it says the same for it. In four faces of files: 17 and 18, whose words are not as wide;
// 19, the digits of 18's file alone, as a cut for figures is, falling back to 17; 20, 17's file, which a rule of
// fontconfig's has drawn a quarter taller.
//
// Files given one after another make one font map, as text is next asked for. Whatever else changes a face makes none,
// and words asked for after it are set as it says. The map let go of is freed on this thread, though another one held
// it last; where no loop is turned, as in a program that draws pictures and has no window, as the next is let go of.
//
// A style's line and its capitals' height take one font set, the one its words are laid out in, and lay nothing out.
// The line and Han's are to the bit what Pango's metrics say of those fonts, the capitals as high as the ink of an H
// laid out: in a face that has none, the H of the face it falls back to. The line stays the face's own where the font
// set begins with a font of the face it falls back to: 20's, which a rule puts first where it is named, and an emoji
// family's, which fontconfig's own rules do.
static void faces_cost(void) {
  int before = failures;
  GPtrArray *files = letter_files();
  char *dir = g_dir_make_tmp("invar-text-XXXXXX", NULL);
  check(dir != NULL, "no directory for the test's fonts");
  char *at[4];
  for (int i = 0; i < 4; i++) at[i] = g_strdup_printf("%s/%d.ttf", dir ? dir : "", i);
  const char *pair[2];
  double wide[2];
  if (!dir || !two_files(files, at[0], at[1], pair, wide)) {
    printf("faces_cost: skipped (no two installed font files of different widths)\n");
  } else {
    check(renamed(pair[1], "Invar Figures", at[2]) && digits_alone(at[2]), "a cut for figures written");
    check(renamed(pair[0], "Invar Tall", at[3]), "a file to be drawn taller written");
    static const char taller[] =
        "<fontconfig><match target=\"font\"><test name=\"family\"><string>Invar Tall</string></test>"
        "<edit name=\"matrix\"><matrix><double>1</double><double>0</double><double>0</double><double>1.25</double></matrix>"
        "</edit></match></fontconfig>";
    check(FcConfigParseAndLoadFromMemory(FcConfigGetCurrent(), (const FcChar8 *)taller, FcTrue), "fontconfig's rule read");

    init();
    int maps = maps_made;
    for (int i = 0; i < 4; i++) check(mb_host_face_add(17 + i, mstr(at[i]), 0), "face %d taken", 17 + i);
    mb_host_face_set_fallback(19, 17);
    check(maps_made == maps, "four files given, nothing asked for: %d font maps made", maps_made - maps);
    static const char words[] = "Wimmill";
    double one = wide_as(words, NULL, 17), two = wide_as(words, NULL, 18);
    check(maps_made == maps + 1, "four files given, then text asked for: %d font maps made", maps_made - maps);
    for (int i = 0; i < 4; i++) check(drawn_from(17 + i, at[i]), "face %d is not drawn in its file", 17 + i);

    check(wide_as("0123", NULL, 19) == wide_as("0123", NULL, 18) && wide_as(words, NULL, 19) == one,
          "face 19 is not 18's in its digits and 17's in its letters");
    mb_host_face_set_fallback(19, 18);
    check(wide_as(words, NULL, 19) == two, "face 19 told to fall back to 18: its letters are not 18's");
    mb_host_face_set_fallback(19, 17);
    double *out = test_alloc(4 * 64, sizeof(double));
    mb_host_face_set_ligatures(17, 0);
    check(mb_host_shape(mstr("fi"), 40.0, 400, 17 << 8, out) == 2, "face 17, its ligatures off, sets 'fi' as one");
    mb_host_face_set_ligatures(17, 1);
    double apart = 2 * wide_as("A", NULL, 17) + wide_as("V", NULL, 17);
    mb_host_face_set_features(17, 1, mstr("kern=0"));
    check(fabs(wide_as("AVA", NULL, 17) - apart) < 0.01, "face 17, told not to kern, sets 'AVA' %g wide, its letters %g",
          wide_as("AVA", NULL, 17), apart);
    mb_host_face_set_features(17, 0, mstr(""));
    mb_host_face_clear(18);
    check(wide_as(words, NULL, 18) == wide_as(words, NULL, 0), "face 18 given up is not set as the words are");
    char *fam = some_family();
    check(mb_host_face_add_family(18, mstr(fam)) && wide_as(words, NULL, 18) == wide_as(words, fam, 0),
          "face 18 given family '%s' is not set in it", fam);
    g_free(fam);
    check(maps_made == maps + 1, "faces changed, no file given: %d font maps made", maps_made - maps - 1);

    // (held besides, as Pango's thread holds it for each font set it looks up, and let go of there last)
    PangoFont *font = font_drawing(0, letters_language(), 0, 41.0, 400, 17 << 8);
    GThread *died = NULL;
    g_object_weak_ref(G_OBJECT(font), died_on, &died);
    g_object_unref(font);
    PangoFontMap *map = g_object_ref(fontmap);
    fontmap_let_go();
    g_thread_join(g_thread_new(NULL, unref_off, map));
    for (int i = 0; i < 20000 && !died; i++) {
      g_main_context_iteration(NULL, FALSE);
      g_usleep(1000);
    }
    check(died == g_thread_self(), "a font of the map let go of %s", died ? "died on another thread" : "is never freed");

    init();
    for (int i = 0; i < 4; i++) {
      // (Pango's thread let finish with it: held by this file and by its context alone)
      for (int k = 0; k < 20000 && g_atomic_int_get(&G_OBJECT(fontmap)->ref_count) > 2; k++) g_usleep(1000);
      check(mb_host_face_add(17, mstr(at[0]), 0) && wide_as(words, NULL, 17) == one, "face 17 given its file again");
    }
    check(maps_there <= 2, "a file given 4 times, no loop turned: %d font maps not freed", maps_there - 1);
    pango_fc_font_map_set_default_substitute(PANGO_FC_FONT_MAP(fontmap), set_counted, NULL, NULL);
    static const int styles[] = {17 << 8, 19 << 8, 20 << 8, 0, 2, 4};
    for (int i = 0; i < 8; i++) {
      int w = i & 2 ? 700 : 400;
      double size = i & 4 ? 22.5 : 13.0, line = 0, high = 0;  // (face 17's ascent and capitals)
      for (size_t k = 0; k < G_N_ELEMENTS(styles); k++) {
        int st = styles[k] | (i & 1), f = face_id(st);
        double m[6], want[2];
        sets_face = sets_other = 0;
        mb_host_font_metrics_base(size, w, st, m);
        double cap = mb_host_font_cap_height(size, w, st);
        check(!f || (sets_face == 1 && !sets_other), "style %x, %g, %d: %d font sets of its face and %d others for its line "
              "and capitals", st, size, w, sets_face, sets_other);
        mb_host_shape(mstr("Rent"), size, w, st, out);
        check(!f || sets_face == 1, "style %x, %g, %d: another font set of its face for its words", st, size, w);

        face_pick p;
        pick_face(st, &p);
        PangoFontDescription *d = desc_with(p.own_family, size, w, st);
        pango_line(pango_context_load_font(ctx, d), want);
        check(m[0] == want[0] && m[1] == want[1], "style %x, %g, %d: line %.9g %.9g, Pango says %.9g %.9g", st, size, w, m[0],
              m[1], want[0], want[1]);
        if (f == 17) line = m[0], high = cap;
        check(f != 20 || m[0] > line, "face 20, drawn taller, is %g over its baseline, 17 %g", m[0], line);
        check(cap == pango_capital(size, w, st), "style %x, %g, %d: capitals %.9g high, an H laid out %.9g", st, size, w, cap,
              pango_capital(size, w, st));
        check(f != 19 || cap == high, "%g, %d: capitals %.9g high in face 19, in 17, which draws them, %.9g", size, w, cap,
              high);
        mb_host_font_metrics(size, w, st, m);
        PangoFontset *fs = pango_context_load_fontset(ctx, d, pango_language_from_string("zh-cn"));
        pango_line(pango_fontset_get_font(fs, 0x56FD), want);
        check(m[3] == want[0] && m[4] == want[1], "style %x, %g, %d: Han's line %.9g %.9g, Pango says %.9g %.9g", st, size, w,
              m[3], m[4], want[0], want[1]);
        g_object_unref(fs);
        pango_font_description_free(d);
        face_pick_clear(&p);
      }
    }
    // (words in these faces are shaped and drawn as a layout has them: with 17's letters not joined, 20's not kerned)
    mb_host_face_set_ligatures(17, 0);
    mb_host_face_set_features(20, 1, mstr("kern=0,frac=1"));
    static const int in_faces[] = {17 << 8, 18 << 8, 19 << 8, 20 << 8 | 1};
    words_shaped(in_faces, 4, 13.0, 700);
    words_drawn(in_faces, 4, 13.0, 700);
    // (and a face of the second file alone, where the weight is drawn on: a star's points then go far past its box)
    mb_host_face_add(21, mstr(at[1]), 0);
    drawn_as_laid("a star, its points sharp", "✶", 40.0, 700, 21 << 8);

    char *first = g_strdup_printf(
        "<fontconfig><match target=\"pattern\"><test name=\"family\" ignore-blanks=\"true\"><string>%s</string></test>"
        "<edit name=\"family\" mode=\"prepend_first\" binding=\"strong\"><string>%s</string></edit></match></fontconfig>",
        faces[20].family, faces[20].family);
    check(FcConfigParseAndLoadFromMemory(FcConfigGetCurrent(), (const FcChar8 *)first, FcTrue), "fontconfig's rule read");
    g_free(first);
    mb_host_face_add_family(18, mstr("Noto Color Emoji"));  // (the family it has already, where that is not installed)
    for (int f = 17; f <= 19; f += 2) {
      double own[6], m[6];
      mb_host_face_set_fallback(f, 0);
      mb_host_font_metrics_base(13.0, 400, f << 8, own);
      for (int to = 18; to <= 20; to += 2) {
        mb_host_face_set_fallback(f, to);
        mb_host_font_metrics_base(13.0, 400, f << 8, m);
        check(m[0] == own[0] && m[1] == own[1], "face %d falling back to %d: line %.9g %.9g, to none %.9g %.9g", f, to, m[0],
              m[1], own[0], own[1]);
      }
      check(drawn_from(f, at[3]), "face %d falling back to 20: its font set does not begin with 20's font", f);
    }
    for (int f = 17; f <= 21; f++) mb_host_face_clear(f);
    printf("faces_cost: %s\n", failures == before ? "ok" : "FAILED");
  }
  g_ptr_array_free(files, TRUE);
  for (int i = 0; i < 4; i++) g_unlink(at[i]), g_free(at[i]);
  FcConfigAppFontClear(FcConfigGetCurrent());  // (as after faces_of_one_name)
  fontmap_let_go();
  if (dir) g_rmdir(dir);
  g_free(dir);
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
    check(gen1 != gen0, "a glyph the queue refused left the generation as it was");
    check(frames_asked == asked0 + 1, "two refused in a frame asked %d frames", frames_asked - asked0);
    // (the frame asked for, refused too: nothing more asked)
    mb_text_set_scale(text_scale);
    mb_host_glyph(key, o);
    put_refuse = 1;
    mb_host_glyph_put(key, 0, 0);
    put_refuse = 0;
    check(frames_asked == asked0 + 1, "the frame drawn to put them back, refused too, asked %d more",
          frames_asked - asked0 - 1);
    // (the next frame takes it: put, the generation as it was, nothing asked)
    mb_text_set_scale(text_scale);
    int gen2 = mb_host_atlas_generation();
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
    mb_text_set_scale(text_scale);
    mb_text_set_scale(text_scale);
  }
  // (two windows, each its own: one refused on frame after frame while the other's frames go by with none refused asks
  // once; each one's first refusal asked for, though the other's is waiting)
  {
    mb_text_refusals a = {0}, b = {0};
    int asked0 = frames_asked;
    for (int round = 0; round < 8; round++) {
      two_windows_frame(&a, key, 1);
      two_windows_frame(&b, key, 0);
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
  check(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0,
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
  faces_cost();
  words_as_laid_out();
  words_by_length();
  glyphs_as_laid_out();
  atlas_lost();
  atlas_put_and_picture();
  local_fonts();
  cap_height();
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
