// Linux text host (linux_text.c) unit test: Pango/fontconfig faces, without GTK or a GL context.
//
// Faces 1 to 31 (hostapi faces_most = 32, five style bits): a style naming face 17 or 31 is set in that face, not in face
// 1 or 15 (the old four-bit mask); a try face (7 and up) changed leaves the words' generation as it was, its own glyph
// keys apart (face_gen); ligatures turned off for one face (mb_host_face_set_ligatures) shape as style & 8 does there and
// nowhere else, and clearing the face turns them on again; the atlases lost (mb_text_atlas_lost) draws every glyph
// again; the local fonts' metadata (mb_host_local_font_info) answers "" at once and its scan off the calling thread.
//
// Built and run on Linux by scripts/check-linux-host.sh (linux_text.c included whole, its statics in reach; pangocairo,
// pangoft2 and fontconfig its libraries).
#include "linux_text.c"

#include <limits.h>
#include <stdarg.h>
#include <time.h>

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

// The first installed family fontconfig lists (by name, for a stable choice), or NULL.
static char *some_family(void) {
  FcPattern *pat = FcPatternCreate();
  FcObjectSet *os = FcObjectSetBuild(FC_FAMILY, NULL);
  FcFontSet *fs = FcFontList(NULL, pat, os);
  char *best = NULL;
  for (int i = 0; fs && i < fs->nfont; i++) {
    FcChar8 *fam = NULL;
    if (FcPatternGetString(fs->fonts[i], FC_FAMILY, 0, &fam) != FcResultMatch || !fam || !*fam) continue;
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

int main(void) {
  ligatures_before_init();
  face_slots();
  atlas_lost();
  atlas_put_and_picture();
  local_fonts();
  cap_height();
  metrics_base();
  if (failures) {
    fprintf(stderr, "linux_text_test: %d failure(s)\n", failures);
    return 1;
  }
  printf("linux_text_test: ok\n");
  return 0;
}
