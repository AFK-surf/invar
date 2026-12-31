// Text with DirectWrite: shaping into clusters with their advances, and
// rasterizing each cluster with Direct2D into the RGBA atlas: drawn ahead by
// threads of their own where the app says which it will draw, else when it is
// first drawn. Segoe UI, with Han, kana and CJK punctuation mapped to Microsoft
// YaHei UI ahead of the system fallback (which supplies Segoe UI Emoji).
//
// Text is shaped on the frames' thread (mb_host_shape) and, for paragraphs laid out ahead (ui::RichPrewarmer), on any
// other (mb_host_shape_detached): the same steps in a text format and cluster scratch of the thread's own, keyed in the
// one table of glyph keys every thread shares, to the bit the same clusters, advances and keys.
#ifndef MB_TEXT_STAGE
#define MB_TEXT_STAGE(field) ((void)0)
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <dwrite_3.h>
#include <d2d1.h>
#include <wincodec.h>
#include "glyph_trim.h"
#include "invar_env.h"
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <atomic>
#if defined(_M_X64) || defined(__x86_64__)
#include <emmintrin.h>
#endif
#include "win.h"

#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "user32.lib")

static const WCHAR *FAMILY = L"Segoe UI";
static bool has_segoe_var_small, has_segoe_var_display;
static const WCHAR *MONO = L"Consolas";  // the code face (style & 2)
static const WCHAR *SERIF = L"SimSun";   // the serif face (style & 4): 宋体, its Latin too
static const int RT_SIZE = 512;  // largest cluster bitmap, in pixels
static const int FINE = 4;        // a gray glyph drawn at this many times its size, its cover averaged back

// (the tests fail them on purpose: memory out)
#ifndef MB_TEXT_REALLOC
#define MB_TEXT_REALLOC(p, n) realloc((p), (n))
#endif
#ifndef MB_TEXT_CALLOC
#define MB_TEXT_CALLOC(n, sz) calloc((n), (sz))
#endif
#ifndef MB_TEXT_MALLOC
#define MB_TEXT_MALLOC(n) malloc((n))
#endif

struct ClusterBounds {
  double x0, y0, x1, y1, base;
  double box_w, box_h;
  int color;
  // the least weight of the fonts without variations its runs are drawn in (0: none such): a Medium asked of a face
  // with none (Microsoft YaHei UI: 290, 400, 700), drawn in its Regular
  int static_weight;
  bool valid;
  bool ink_bounds;  // false: typographic placeholder only, a solo glyph supplies its own pixel bounds
};

typedef struct {
  int off, len;  // the cluster's text in the pool's pages (pool_at), or (past POOL_PAGE_SIZE) in `big`: entry_text
  WCHAR *big;    // (a text longer than a pool page: its own, let go of by keys_sweep with the entry's page)
  double size;
  int weight;
  int style;  // 1 italic, 2 the code face
  int fg;     // per-slot face generation (for preview slots >= MB_FACE_TRY)
  // (the frames' thread's alone, as it draws the glyph: rasterize)
  double w, h, ox, oy;
  int color;
  // its ink across, from where it starts (punct_ink); ink_known: worked out (any thread: written under key_lock with
  // ink_l and ink_r before it, read with a barrier, reset under key_lock as the faces change)
  double ink_l, ink_r;
  volatile LONG ink_known;
  // (the frames' thread's alone)
  ClusterBounds bounds;
  uint8_t subs_queued;
} glyph_entry;

static IDWriteFactory2 *dw;
// (any thread's) whether DirectWrite's part was made (dw_init: `dw` and all it makes published before it): read before
// `dw` wherever it may not be, and nothing made here where it was not
static std::atomic<bool> dw_done;
static inline bool dw_made(void) { return dw_done.load(std::memory_order_acquire); }
static IDWriteFontFallback *fallback;
// Whether Segoe UI Emoji is here (init): what emoji_sequences sets its sequences in.
static bool has_emoji_face;
static IDWriteRenderingParams *params, *params_gray, *params_gray_small;
static ID2D1Factory *d2d;
static IWICImagingFactory *wic;
// Where a glyph is drawn: a bitmap of RT_SIZE pixels, Direct2D's target over it at the scale it was made for, white
// and black brushes. The frames' thread has its own (the factories made in init); each thread drawing ahead its own, of
// its own factories (Direct2D's single-threaded one, WIC's).
struct Target {
  ID2D1Factory *d2d;
  IWICImagingFactory *wic;
  IWICBitmap *bitmap;
  ID2D1RenderTarget *rt;
  ID2D1SolidColorBrush *white;
  ID2D1SolidColorBrush *black;
  double scale;
  // a gray glyph's fine drawing: a bitmap as large as the largest drawn so far (fine_w × fine_h, RT_SIZE × FINE at
  // most: what draw_cluster takes), its target at FINE times the scale, a black brush
  IWICBitmap *fine_bitmap;
  int fine_w, fine_h;
  ID2D1RenderTarget *fine_rt;
  ID2D1SolidColorBrush *fine_black;
  double fine_scale;
  // DirectWrite writes the gray glyph straight into this canvas, one byte per pixel.
  uint8_t *a8;
  size_t a8_cap;
#ifdef MB_WIN_TEXT_TEST
  uint8_t *tex;  // former intermediate texture, for comparison only
  size_t tex_cap;
#endif
};
static Target main_target;
static double text_scale = 1;

// ---- what the frames' thread shares with the threads shaping off it (mb_host_shape_detached) ----
//
// The glyph keys' entries and their texts are kept in fixed pages (KEY_PAGE_SIZE entries, POOL_PAGE_SIZE UTF-16 units
// each, at most KEY_PAGES / POOL_PAGES of them: KEYS_CAP keys, past which none is made), a page never moved once made:
// the frames' thread reads an entry below n_entries (and its text) with no lock while another thread makes one, the
// entry and its text written before n_entries is moved past it (release).
//
// key_lock holds the keys' dictionary (table), the making of an entry, its text and their pages, keys_sweep's letting
// go of them all, what the faces are (faces[]'s collection, family, system and no_lig, face_gen) as another thread
// reads them, the typographies' making and an entry's ink (ink_known): never held round DirectWrite's layouts
// (CreateTextLayout, GetClusterMetrics), Direct2D or a font file. The pages are let go of only on the frames' thread
// (keys_sweep), outside the lock: a thread shaping off it reads them (same, table_put, its ink) only under key_lock,
// and keeps no more than integer keys after. The frames' thread is the only one to change the faces, so it reads them
// with no lock; a thread shaping off it copies what it needs of them under the lock (its text format its own).
#define KEY_PAGE_SHIFT 10
#define KEY_PAGE_SIZE (1 << KEY_PAGE_SHIFT)
#define KEY_PAGES 256
#define KEYS_CAP (KEY_PAGE_SIZE * KEY_PAGES)
#define POOL_PAGE_SHIFT 16
#define POOL_PAGE_SIZE (1 << POOL_PAGE_SHIFT)
#define POOL_PAGES 256
static SRWLOCK key_lock = SRWLOCK_INIT;
static glyph_entry *entries_pages[KEY_PAGES];
static WCHAR *pool_pages[POOL_PAGES];
static std::atomic<int> n_entries;
static size_t pool_len;  // (key_lock) where the next text goes, across the pages (pool_at)
static size_t big_used;  // (key_lock) the units of the texts kept on their own (glyph_entry.big)
// (any thread's) pool_len + big_used as last said, and whether a key could not be made for want of room (KEYS_CAP, the
// pool's pages): keys_sweep lets every key go as the next frame starts past half the pool, or once one could not be made
static std::atomic<size_t> pool_used;
static std::atomic<int> keys_full;
static int *table;  // (key_lock) open addressing: entry index + 1, 0 is empty
static size_t table_cap;
// (the frames' thread's) the generation and the renderer's atlas losses as last read (mb_render_atlas_lost_bumps);
// (any thread's) published_gen: generation + last_atlas_bumps, as mb_host_atlas_generation answers it, moved on with it
// wherever it moves; sweep_epoch moves on as keys_sweep lets every key go, face_epoch as any face changes
static int generation;
static int32_t last_atlas_bumps;
static std::atomic<int32_t> published_gen;
static std::atomic<int> sweep_epoch;
static std::atomic<int> face_epoch;
static int keys_stale;  // (the frames' thread's) set as the faces change: every key let go as the next frame starts

static inline void publish_gen(void) { published_gen.store(generation + last_atlas_bumps, std::memory_order_release); }

static inline void gen_moved(void) {
  generation++;
  publish_gen();
}

// (the frames' thread's, with no lock; another's under key_lock) the keys made so far, and entry / text at `k`
static inline int entries_n(void) { return n_entries.load(std::memory_order_acquire); }
static inline glyph_entry *entry_at(int k) { return &entries_pages[k >> KEY_PAGE_SHIFT][k & (KEY_PAGE_SIZE - 1)]; }
static inline WCHAR *pool_at(size_t off) { return &pool_pages[off >> POOL_PAGE_SHIFT][off & (POOL_PAGE_SIZE - 1)]; }
static inline const WCHAR *entry_text(const glyph_entry *e) { return e->big ? e->big : pool_at((size_t)e->off); }
static inline bool ink_is_known(glyph_entry *e) { return InterlockedCompareExchange(&e->ink_known, 0, 0) != 0; }

// the glyph drawn last (mb_host_glyph), its picture until it is put in the atlas (mb_host_glyph_put)
static int held_key = -1, held_w, held_h;
static uint8_t *held_px;
#define FORMATS_CAP 128
// (the frames' thread's)
static struct { double size; int weight; int style; IDWriteTextFormat *f; } formats[FORMATS_CAP];
static int n_formats;

// ---- a cluster that is one glyph: what DirectWrite draws it from, kept by its key ----
//
// A cluster whose layout (make_layout / layout_with) draws one glyph of one run in no colour (a Han, a kana, a letter,
// a mark, a ligature of one glyph) is drawn from that glyph straight (draw_solo: IDWriteGlyphRunAnalysis' alpha
// texture, the same cover Direct2D's software target blends black on white at linear gamma, no target, no bitmap), and
// its measures (ClusterBounds) and glyph are kept by key (memo_put) by whichever thread measured it first, so no other
// thread or phase makes its layout or measures it again (memo_get). Every face's glyphs are let go of with the keys
// (keys_sweep) and as any face changes (face_changed_after): memo_epoch moves on, and what a thread measured in an epoch
// gone is not kept.
struct SoloRun {
  IDWriteFontFace *face;  // (held: AddRef'd by whoever has the SoloRun, solo_release lets go)
  UINT16 gid;
  FLOAT em;
  FLOAT adv;
  DWRITE_GLYPH_OFFSET off;
  FLOAT bx, by;  // its baseline origin in the layout drawn at 0, 0 (DIPs)
  BOOL sideways;
  UINT32 bidi;
  DWRITE_MEASURING_MODE mode;
};

static void solo_release(SoloRun *r) {
  if (r->face) r->face->Release();
  *r = {};
}

struct RunMemo {
  ClusterBounds cb;  // (valid: kept)
  SoloRun solo;      // (face NULL: not one glyph, or in colour; its layout drawn)
};

// (tests alone, MB_WIN_TEXT_TEST: Direct2D's drawing alone, no glyph kept, nothing waited for: the way before, for its
// timing beside this one; never so in the program)
#ifdef MB_WIN_TEXT_TEST
static bool text_legacy, test_scalar_grow, test_copy_texture, test_fail_texture, test_use_overhang;
// (tests: the probe's drawing of a layout fails at this run, counted across every probe while it is set; 0 never)
static int test_probe_fail_run, test_probe_runs;
#else
static constexpr bool text_legacy = false;
#endif

static SRWLOCK memo_lock = SRWLOCK_INIT;
static RunMemo *memo_pages[KEY_PAGES];
// (written under memo_lock by the frames' thread alone: it reads it with no lock)
static int memo_epoch;

// Key `k`'s kept measures and glyph (its face held for the caller: solo_release) as kept in `epoch`: false where none.
static bool memo_get(int k, int epoch, RunMemo *out) {
  *out = {};
  if (text_legacy || k < 0 || k >= KEYS_CAP) return false;
  bool ok = false;
  AcquireSRWLockShared(&memo_lock);
  RunMemo *page = memo_pages[k >> KEY_PAGE_SHIFT];
  if (epoch == memo_epoch && page && page[k & (KEY_PAGE_SIZE - 1)].cb.valid) {
    *out = page[k & (KEY_PAGE_SIZE - 1)];
    if (out->solo.face) out->solo.face->AddRef();
    ok = true;
  }
  ReleaseSRWLockShared(&memo_lock);
  return ok;
}

// Key `k`'s measures and glyph (NULL: not one glyph) kept, where measured in the epoch of now and none kept before.
static void memo_put(int k, int epoch, const ClusterBounds *cb, const SoloRun *solo) {
  if (text_legacy || k < 0 || k >= KEYS_CAP || !cb->valid) return;
  int p = k >> KEY_PAGE_SHIFT;
  AcquireSRWLockExclusive(&memo_lock);
  if (epoch == memo_epoch) {
    if (!memo_pages[p]) memo_pages[p] = (RunMemo *)MB_TEXT_CALLOC(KEY_PAGE_SIZE, sizeof(RunMemo));
    RunMemo *m = memo_pages[p] ? &memo_pages[p][k & (KEY_PAGE_SIZE - 1)] : NULL;
    if (m && !m->cb.valid) {
      m->cb = *cb;
      if (solo && solo->face) {
        m->solo = *solo;
        m->solo.face->AddRef();
      }
    }
  }
  ReleaseSRWLockExclusive(&memo_lock);
}

// (the frames' thread) every key's let go of, the epoch moved on
static void memo_clear(void) {
  RunMemo *old[KEY_PAGES];
  AcquireSRWLockExclusive(&memo_lock);
  memo_epoch++;
  memcpy(old, memo_pages, sizeof old);
  memset(memo_pages, 0, sizeof memo_pages);
  ReleaseSRWLockExclusive(&memo_lock);
  for (int p = 0; p < KEY_PAGES; p++) {
    if (!old[p]) continue;
    for (int i = 0; i < KEY_PAGE_SIZE; i++)
      if (old[p][i].solo.face) old[p][i].solo.face->Release();
    free(old[p]);
  }
}


// Factory `f`'s system font collection's family named `name`, if there is one.
static bool family_in(IDWriteFactory *f, const WCHAR *name) {
  IDWriteFontCollection *fc = NULL;
  if (!f || FAILED(f->GetSystemFontCollection(&fc, FALSE)) || !fc) return false;
  UINT32 at = 0;
  BOOL there = FALSE;
  fc->FindFamilyName(name, &at, &there);
  fc->Release();
  return there;
}

// The system's font collection's family named `name`, if there is one (false with no DirectWrite).
static bool system_family(const WCHAR *name) { return dw_made() && family_in(dw, name); }

// (the tests fail it on purpose: no DirectWrite the first time it is asked)
#ifndef MB_TEXT_CREATE_DWRITE
#define MB_TEXT_CREATE_DWRITE(type, iid, out) DWriteCreateFactory((type), (iid), (out))
#endif

// What every layout falls back to after a face's own (dw_init's `fallback`, and after the face a face falls back to:
// build_face_fallback), added to builder `b` of factory `f`: Han to Microsoft YaHei UI, the Latin of the words' family
// `family` to it where it is not Segoe UI, then the system's own. False where DirectWrite took none of it.
static bool add_base_mappings(IDWriteFactory2 *f, IDWriteFontFallbackBuilder *b, const WCHAR *family) {
  DWRITE_UNICODE_RANGE cjk[] = {
      {0x2E80, 0x2FDF}, {0x3000, 0x31FF}, {0x3200, 0x4DBF},   {0x4E00, 0x9FFF},
      {0xF900, 0xFAFF}, {0xFE30, 0xFE4F}, {0xFF00, 0xFFEF}, {0x20000, 0x3FFFF},
  };
  const WCHAR *cjk_fonts[] = {L"Microsoft YaHei UI", L"Microsoft YaHei", L"SimSun"};
  bool ok = SUCCEEDED(b->AddMapping(cjk, sizeof cjk / sizeof cjk[0], cjk_fonts, 3, NULL, NULL, NULL, 1.0f));
  if (ok && wcscmp(family, L"Segoe UI") != 0) {
    DWRITE_UNICODE_RANGE latin[] = {{0x0020, 0x024F}, {0x1E00, 0x1EFF}, {0x2000, 0x206F}};
    const WCHAR *latin_fonts[] = {family, L"Segoe UI"};
    ok = SUCCEEDED(b->AddMapping(latin, sizeof latin / sizeof latin[0], latin_fonts, 2, NULL, NULL, NULL, 1.0f));
  }
  IDWriteFontFallback *sys = NULL;
  ok = ok && SUCCEEDED(f->GetSystemFontFallback(&sys)) && sys && SUCCEEDED(b->AddMappings(sys));
  if (sys) sys->Release();
  return ok;
}

// DirectWrite's factory, its fallback (Han to Microsoft YaHei UI, Segoe UI Variable's Latin) and rendering parameters,
// made once by whichever thread first asks (init_once: a new process's first text may be shaped off the frames'
// thread, mb_host_shape_detached), never changed after. Each made in a local first and all published together once
// every one is made: where any is not, those made are let go of and FALSE answered, so InitOnceExecuteOnce leaves it
// not done and the next to ask tries again (meanwhile `dw` stays NULL and every entry point says nothing).
static BOOL CALLBACK dw_init(PINIT_ONCE, PVOID, PVOID *) {
  IDWriteFactory2 *f = NULL;
  IDWriteFontFallbackBuilder *b = NULL;
  IDWriteFontFallback *fb = NULL;
  IDWriteRenderingParams2 *p2 = NULL, *g2 = NULL, *s2 = NULL;
  const WCHAR *family = L"Segoe UI";
  bool var_small = false, var_display = false;
  bool ok = SUCCEEDED(MB_TEXT_CREATE_DWRITE(DWRITE_FACTORY_TYPE_ISOLATED, __uuidof(IDWriteFactory2), (IUnknown **)&f)) &&
            f != NULL;
  if (ok) {
    if (family_in(f, L"Segoe UI Variable")) {
      family = L"Segoe UI Variable";
    } else if (family_in(f, L"Segoe UI Variable Text")) {
      family = L"Segoe UI Variable Text";
      var_small = family_in(f, L"Segoe UI Variable Small");
      var_display = family_in(f, L"Segoe UI Variable Display");
    }
  }
  ok = ok && SUCCEEDED(f->CreateFontFallbackBuilder(&b)) && b && add_base_mappings(f, b, family) &&
       SUCCEEDED(b->CreateFontFallback(&fb)) && fb;
  // the font's own features, ligatures with them, as DirectWrite draws any app's text: a ligature is one
  // cluster of its letters (GetClusterMetrics), drawn whole
  // plain coverage without contrast boost for colour glyphs (emojis)
  ok = ok && SUCCEEDED(f->CreateCustomRenderingParams(1.0f, 0.0f, 0.0f, 0.0f, DWRITE_PIXEL_GEOMETRY_FLAT,
                                                      DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC,
                                                      DWRITE_GRID_FIT_MODE_DISABLED, &p2)) && p2;
  // Monochrome text is covered as the Apple hosts cover it (the outline's own area of each pixel, unhinted, at linear
  // gamma with no contrast added). DirectWrite's antialiasing is 6x5 a pixel: drawn at four times the size (params_gray,
  // draw_cluster's fine target) and averaged back, 24x20 a pixel. Under 125% DPI (100% DPI), every monochrome size uses
  // this 4x unhinted grayscale path (paired with polarity-aware sRGB gamma in win_render.cpp), avoiding ClearType
  // RGB/BGR/OLED color fringing and per-glyph TrueType vertical-hinting baseline jumps on CJK faces. At 125%+ DPI,
  // small glyphs (< 15 px/em) keep params_gray_small, unless text tuning is on (mb_host_set_win_text_tuning): then
  // every scale and size takes the 4x path.
  ok = ok && SUCCEEDED(f->CreateCustomRenderingParams(1.0f, 0.0f, 0.0f, 0.0f, DWRITE_PIXEL_GEOMETRY_FLAT,
                                                      DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC,
                                                      DWRITE_GRID_FIT_MODE_DISABLED, &g2)) && g2;
  ok = ok && SUCCEEDED(f->CreateCustomRenderingParams(1.0f, 0.0f, 0.0f, 0.0f, DWRITE_PIXEL_GEOMETRY_FLAT,
                                                      DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC,
                                                      DWRITE_GRID_FIT_MODE_DEFAULT, &s2)) && s2;
  bool emoji = ok && family_in(f, L"Segoe UI Emoji");
  if (b) b->Release();
  if (!ok) {
    if (s2) s2->Release();
    if (g2) g2->Release();
    if (p2) p2->Release();
    if (fb) fb->Release();
    if (f) f->Release();
    return FALSE;
  }
  FAMILY = family;
  has_segoe_var_small = var_small;
  has_segoe_var_display = var_display;
  has_emoji_face = emoji;
  fallback = fb;
  params = p2;
  params_gray = g2;
  params_gray_small = s2;
  dw = f;
  dw_done.store(true, std::memory_order_release);
  return TRUE;
}

static INIT_ONCE dw_once = INIT_ONCE_STATIC_INIT;
// (any thread's) DirectWrite's part made, or asked for again where it could not be: whether it is made (dw_made)
static bool init_once(void) { return InitOnceExecuteOnce(&dw_once, dw_init, NULL, NULL) && dw_done.load(std::memory_order_acquire); }
// (any thread's) whether it was, by a thread that asked for text, with none made here where none was asked yet

// (the frames' thread's) DirectWrite's part, then the frames' thread's own: its Direct2D and WIC factories (COM's
// apartment of this thread), its target's
static bool main_made;
static void init(void) {
  init_once();
  if (main_made) return;
  main_made = true;
  D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), NULL, (void **)&d2d);
  CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
  CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, __uuidof(IWICImagingFactory),
                   (void **)&wic);
  main_target.d2d = d2d;
  main_target.wic = wic;
}

// The faces given (mb_host_face_add, style.pion): each its files, made into a collection of their own (DirectWrite's
// font set from the files: a variable file's named weights in it), and the family the files make.
#define MB_FACES 32
static struct {
  WCHAR **paths;  // a file's path, or NULL: its bytes (data, sizes)
  void **data;
  UINT32 *sizes;
  int n;
  IDWriteFontCollection1 *fc;
  WCHAR family[128];
  bool system;  // a family installed here (mb_host_face_add_family): the system's collection, no files of its own
  bool no_lig;  // programming/contextual ligatures disabled on this slot
  bool feat_set;  // declared slot OpenType features override host defaults (cv11/ss01 on slots 1/2)
  bool feat_frac;  // true when declared slot features set OpenType 'frac' to a non-zero value
  char *feat_spec;  // UTF-8 canonical CSV "tag=val,..." (NULL or "" when empty)
  uint32_t custom_typo_ready;  // bitmask of cached custom_typo[0..31] entries
  IDWriteTypography *custom_typo[32];  // indexed by (style&8)|tnum|pwid|no_lig|frac
  // the face it falls back to for a character it has none of (mb_host_face_set_fallback), 0 none
  int fallback;
  // (its own: made where a face falls back to this one, build_face_fallback) the fallback a face falling back to this
  // one lays out with: this face first, then dw_init's; let go of as this face is given up or made again
  IDWriteFontFallback *as_fallback;
} faces[MB_FACES];
// fonts given as bytes: DirectWrite's in-memory loader (it keeps a copy of each)
static IDWriteInMemoryFontFileLoader *mem_loader;

// The face a style is set in: the one it names; else code's (style & 2), what people wrote's (style & 16), the app's
// words' (not the serif face's); 0 none given.
static bool face_has(int f) { return faces[f].fc || faces[f].system; }

static int face_id(int style) {
  int f = (style >> 8) & 31;
  if (f > 0) return face_has(f) ? f : 0;
  if (style & 2) return face_has(3) ? 3 : 0;
  if (style & 4) return 0;
  if ((style & 16) && face_has(2)) return 2;
  return face_has(1) ? 1 : 0;
}

#define MB_FACE_TRY 7
static int face_gen[MB_FACES];
static void face_changed_locked(int f);
static void face_changed_after(void);

// A fallback with family `family` (in collection `fc`, NULL: the system's) first for every character, then what every
// layout falls back to (add_base_mappings): what a face falling back to that family lays its text out with
// (fallback_for_locked). NULL where DirectWrite makes none. (Made outside key_lock: DirectWrite asked.)
static IDWriteFontFallback *build_face_fallback(const WCHAR *family, IDWriteFontCollection *fc) {
  if (!dw_made()) return NULL;
  IDWriteFontFallbackBuilder *b = NULL;
  IDWriteFontFallback *out = NULL;
  DWRITE_UNICODE_RANGE all[] = {{0x0000, 0x10FFFF}};
  const WCHAR *fams[] = {family};
  bool ok = SUCCEEDED(dw->CreateFontFallbackBuilder(&b)) && b &&
            SUCCEEDED(b->AddMapping(all, 1, fams, 1, fc, NULL, NULL, 1.0f)) && add_base_mappings(dw, b, FAMILY) &&
            SUCCEEDED(b->CreateFontFallback(&out)) && out;
  if (b) b->Release();
  if (!ok && out) {
    out->Release();
    out = NULL;
  }
  return out;
}

// (the frames' thread's: only it changes the faces) whether a face falls back to face `f`
static bool fallen_back_to(int f) {
  for (int s = 1; s < MB_FACES; s++) {
    if (s != f && faces[s].fallback == f) return true;
  }
  return false;
}

// (under key_lock, or the frames' thread's) the fallback a layout of `style` takes, held (AddRef'd: Release it): the
// face its face falls back to first where that one is given (mb_host_face_set_fallback), else dw_init's
static IDWriteFontFallback *fallback_for_locked(int style) {
  int face = face_id(style);
  int fb = face > 0 ? faces[face].fallback : 0;
  IDWriteFontFallback *out =
      fb > 0 && fb < MB_FACES && fb != face && face_has(fb) && faces[fb].as_fallback ? faces[fb].as_fallback : fallback;
  if (out) out->AddRef();
  return out;
}

// Face `f`'s files as a collection, its family's name from it (false: not fonts DirectWrite reads); taken as face `f`
// under key_lock (another thread shaping reads the faces there), the one it replaces let go of after.
static bool face_build(int f) {
  IDWriteFactory5 *dw5 = NULL;
  if (!dw_made() || FAILED(dw->QueryInterface(__uuidof(IDWriteFactory5), (void **)&dw5))) return false;
  IDWriteFontSetBuilder1 *b = NULL;
  IDWriteFontSet *set = NULL;
  IDWriteFontCollection1 *fc = NULL;
  IDWriteFontFamily1 *fam = NULL;
  IDWriteLocalizedStrings *names = NULL;
  WCHAR family[128];
  bool ok = SUCCEEDED(dw5->CreateFontSetBuilder(&b));
  for (int i = 0; ok && i < faces[f].n; i++) {
    IDWriteFontFile *file = NULL;
    if (faces[f].paths[i]) {
      ok = SUCCEEDED(dw5->CreateFontFileReference(faces[f].paths[i], NULL, &file));
    } else {
      if (!mem_loader && SUCCEEDED(dw5->CreateInMemoryFontFileLoader(&mem_loader))) dw5->RegisterFontFileLoader(mem_loader);
      ok = mem_loader && SUCCEEDED(mem_loader->CreateInMemoryFontFileReference(dw5, faces[f].data[i], faces[f].sizes[i], NULL, &file));
    }
    ok = ok && SUCCEEDED(b->AddFontFile(file));
    if (file) file->Release();
  }
  ok = ok && SUCCEEDED(b->CreateFontSet(&set)) && SUCCEEDED(dw5->CreateFontCollectionFromFontSet(set, &fc)) &&
       fc->GetFontFamilyCount() > 0 && SUCCEEDED(fc->GetFontFamily(0, &fam)) && SUCCEEDED(fam->GetFamilyNames(&names)) &&
       SUCCEEDED(names->GetString(0, family, 128));
  // (what falls back to it, made with it where any face does, so no layout under its new epoch takes the face before)
  IDWriteFontFallback *as_fb = ok && fallen_back_to(f) ? build_face_fallback(family, fc) : NULL;
  if (ok) {
    AcquireSRWLockExclusive(&key_lock);
    IDWriteFontCollection1 *old = faces[f].fc;
    IDWriteFontFallback *old_fb = faces[f].as_fallback;
    faces[f].fc = fc;
    memcpy(faces[f].family, family, sizeof family);
    faces[f].system = false;
    faces[f].as_fallback = as_fb;
    face_changed_locked(f);
    ReleaseSRWLockExclusive(&key_lock);
    fc = old;  // (let go of below)
    as_fb = old_fb;
  }
  if (as_fb) as_fb->Release();
  if (names) names->Release();
  if (fam) fam->Release();
  if (fc) fc->Release();
  if (set) set->Release();
  if (b) b->Release();
  dw5->Release();
  return ok;
}

// A file of face `f`: its path, or its bytes (path NULL); made part of it if DirectWrite reads them as a font.
static int32_t face_take(int32_t f, WCHAR *path, void *data, UINT32 size) {
  init();
  if (f <= 0 || f >= MB_FACES) {
    free(path);
    free(data);
    return 0;
  }
  int n = faces[f].n;
  faces[f].paths = (WCHAR **)realloc(faces[f].paths, sizeof(WCHAR *) * (n + 1));
  faces[f].data = (void **)realloc(faces[f].data, sizeof(void *) * (n + 1));
  faces[f].sizes = (UINT32 *)realloc(faces[f].sizes, sizeof(UINT32) * (n + 1));
  faces[f].paths[n] = path;
  faces[f].data[n] = data;
  faces[f].sizes[n] = size;
  faces[f].n = n + 1;
  if (!face_build(f)) {
    faces[f].n = n;
    free(path);
    free(data);
    return 0;
  }
  face_changed_after();
  return 1;
}

extern "C" int32_t mb_host_face_add(int32_t f, moonbit_string_t path, int32_t weight) {
  (void)weight;  // the files' own weights say which is which (a variable file: its named instances)
  int len = Moonbit_array_length(path);
  WCHAR *p = (WCHAR *)malloc(sizeof(WCHAR) * (len + 1));
  memcpy(p, path, sizeof(WCHAR) * len);
  p[len] = 0;
  return face_take(f, p, NULL, 0);
}

extern "C" int32_t mb_host_face_add_bytes(int32_t f, moonbit_bytes_t data, int32_t weight) {
  (void)weight;
  UINT32 size = (UINT32)Moonbit_array_length(data);
  void *copy = malloc(size);
  memcpy(copy, data, size);
  return face_take(f, NULL, copy, size);
}

// (the frames' thread's) face `f`'s files let go of
static void face_files_free(int f) {
  for (int i = 0; i < faces[f].n; i++) {
    free(faces[f].paths[i]);
    free(faces[f].data[i]);
  }
  faces[f].n = 0;
}

extern "C" void mb_host_face_clear(int32_t f) {
  if (f <= 0 || f >= MB_FACES) return;
  IDWriteTypography *old_typos[32] = {};
  AcquireSRWLockExclusive(&key_lock);
  faces[f].no_lig = false;
  bool had_feats = faces[f].feat_set;
  char *old_spec = faces[f].feat_spec;
  faces[f].feat_set = false;
  faces[f].feat_frac = false;
  faces[f].feat_spec = NULL;
  faces[f].custom_typo_ready = 0;
  for (int i = 0; i < 32; i++) {
    old_typos[i] = faces[f].custom_typo[i];
    faces[f].custom_typo[i] = NULL;
  }
  bool loaded = face_has(f);
  bool had = loaded || had_feats || faces[f].fallback != 0;
  IDWriteFontCollection1 *old = NULL;
  IDWriteFontFallback *old_fb = faces[f].as_fallback;
  faces[f].as_fallback = NULL;
  faces[f].fallback = 0;
  if (loaded) {
    old = faces[f].fc;
    faces[f].fc = NULL;
    faces[f].system = false;
  }
  if (had) face_changed_locked(f);
  ReleaseSRWLockExclusive(&key_lock);
  free(old_spec);
  for (int i = 0; i < 32; i++) {
    if (old_typos[i]) old_typos[i]->Release();
  }
  if (old_fb) old_fb->Release();
  if (!had) return;
  face_files_free(f);
  if (old) old->Release();
  face_changed_after();
}

extern "C" void mb_host_face_set_ligatures(int32_t f, int32_t on) {
  if (f <= 0 || f >= MB_FACES) return;
  bool no_lig = !on;
  if (faces[f].no_lig == no_lig) return;
  AcquireSRWLockExclusive(&key_lock);
  faces[f].no_lig = no_lig;
  face_changed_locked(f);
  ReleaseSRWLockExclusive(&key_lock);
  face_changed_after();
}

static bool win_ot_spec_has_frac(const char *spec);

extern "C" void mb_host_face_set_features(int32_t f, int32_t declared, moonbit_string_t spec) {
  if (f <= 0 || f >= MB_FACES) return;
  bool next_set = declared != 0;
  char *next_spec = NULL;
  if (next_set) {
    int len = spec ? Moonbit_array_length(spec) : 0;
    next_spec = (char *)malloc((size_t)len + 1);
    if (!next_spec) return;
    for (int i = 0; i < len; i++) {
      uint16_t ch = spec[i];
      next_spec[i] = (ch >= 0x20 && ch <= 0x7E) ? (char)ch : '?';
    }
    next_spec[len] = 0;
  }
  bool next_frac = next_set && win_ot_spec_has_frac(next_spec);
  IDWriteTypography *old_typos[32] = {};
  AcquireSRWLockExclusive(&key_lock);
  bool same = faces[f].feat_set == next_set &&
              (!next_set || strcmp(faces[f].feat_spec ? faces[f].feat_spec : "", next_spec ? next_spec : "") == 0);
  if (same) {
    ReleaseSRWLockExclusive(&key_lock);
    free(next_spec);
    return;
  }
  char *old_spec = faces[f].feat_spec;
  faces[f].feat_set = next_set;
  faces[f].feat_frac = next_frac;
  faces[f].feat_spec = next_spec;
  faces[f].custom_typo_ready = 0;
  for (int i = 0; i < 32; i++) {
    old_typos[i] = faces[f].custom_typo[i];
    faces[f].custom_typo[i] = NULL;
  }
  face_changed_locked(f);
  ReleaseSRWLockExclusive(&key_lock);
  free(old_spec);
  for (int i = 0; i < 32; i++) {
    if (old_typos[i]) old_typos[i]->Release();
  }
  face_changed_after();
}

// Face `fb` what face `f` falls back to for a character it has none of, ahead of every other fallback (0, `f` itself or
// one out of range: none): its layouts set with `fb`'s fallback (build_face_fallback, made once for `fb` as a face first
// falls back to it), only while `fb` is given; its lines measured in its own face alone (own_metrics).
extern "C" void mb_host_face_set_fallback(int32_t f, int32_t fb) {
  if (f <= 0 || f >= MB_FACES) return;
  int next = fb > 0 && fb < MB_FACES && fb != f ? fb : 0;
  if (faces[f].fallback == next) return;
  init();
  IDWriteFontFallback *made = NULL;
  if (next && face_has(next) && !faces[next].as_fallback)
    made = build_face_fallback(faces[next].family, faces[next].system ? NULL : faces[next].fc);
  AcquireSRWLockExclusive(&key_lock);
  faces[f].fallback = next;
  if (made && !faces[next].as_fallback) {
    faces[next].as_fallback = made;
    made = NULL;
  }
  face_changed_locked(f);
  ReleaseSRWLockExclusive(&key_lock);
  if (made) made->Release();
  face_changed_after();
}

extern "C" void mb_host_set_host_autospace(int32_t on) { (void)on; }

// Face `f` set in the family installed here named `family`: the system's collection, by its name.
extern "C" int32_t mb_host_face_add_family(int32_t f, moonbit_string_t family) {
  init();
  int len = Moonbit_array_length(family);
  if (!dw_made() || f <= 0 || f >= MB_FACES || len <= 0 || len >= 128) return 0;
  WCHAR name[128];
  memcpy(name, family, sizeof(WCHAR) * len);
  name[len] = 0;
  if (!system_family(name)) {
    if (wcscmp(name, L"Segoe UI Variable") == 0 && system_family(L"Segoe UI Variable Text")) {
      wcscpy_s(name, 128, L"Segoe UI Variable Text");
    } else {
      return 0;
    }
  }
  face_files_free(f);
  IDWriteFontFallback *as_fb = fallen_back_to(f) ? build_face_fallback(name, NULL) : NULL;
  AcquireSRWLockExclusive(&key_lock);
  IDWriteFontCollection1 *old = faces[f].fc;
  IDWriteFontFallback *old_fb = faces[f].as_fallback;
  faces[f].fc = NULL;
  memcpy(faces[f].family, name, sizeof(name));
  faces[f].system = true;
  faces[f].as_fallback = as_fb;
  face_changed_locked(f);
  ReleaseSRWLockExclusive(&key_lock);
  if (old) old->Release();
  if (old_fb) old_fb->Release();
  face_changed_after();
  return 1;
}

// The font families installed here, as a JSON array of their names (each its name in the user's language, else its
// first), sorted as the collection has them.
// the user's locale, the families' names are shown and sorted in
static WCHAR names_locale[LOCALE_NAME_MAX_LENGTH];

static int name_order(const void *a, const void *b) {
  return CompareStringEx(names_locale[0] ? names_locale : NULL, LINGUISTIC_IGNORECASE, *(const WCHAR *const *)a, -1,
                         *(const WCHAR *const *)b, -1, NULL, NULL, 0) - CSTR_EQUAL;
}

static WCHAR *local_families_cache;
static size_t local_families_cache_len;

extern "C" moonbit_string_t mb_host_local_font_families(void) {
  init();
  if (!local_families_cache) {
    IDWriteFontCollection *fc = NULL;
    if (!dw_made() || FAILED(dw->GetSystemFontCollection(&fc, FALSE)) || !fc) return moonbit_make_string_raw(0);
    if (!GetUserDefaultLocaleName(names_locale, LOCALE_NAME_MAX_LENGTH)) names_locale[0] = 0;
    UINT32 count = fc->GetFontFamilyCount();
    WCHAR **all = (WCHAR **)calloc(count ? count : 1, sizeof(WCHAR *));
    UINT32 had = 0;
    for (UINT32 i = 0; i < count; i++) {
      IDWriteFontFamily *fam = NULL;
      IDWriteLocalizedStrings *names = NULL;
      WCHAR name[256];
      name[0] = 0;
      if (SUCCEEDED(fc->GetFontFamily(i, &fam)) && SUCCEEDED(fam->GetFamilyNames(&names))) {
        UINT32 at = 0;
        BOOL there = FALSE;
        if (names_locale[0]) names->FindLocaleName(names_locale, &at, &there);
        if (!there) at = 0;
        UINT32 len = 0;
        if (SUCCEEDED(names->GetStringLength(at, &len)) && len < 255) names->GetString(at, name, 256);
      }
      if (names) names->Release();
      if (fam) fam->Release();
      if (name[0]) all[had++] = _wcsdup(name);
    }
    fc->Release();
    // in the order of the user's language, as the web's localeCompare
    qsort(all, had, sizeof(WCHAR *), name_order);
    size_t cap = 4096, n = 0;
    WCHAR *out = (WCHAR *)malloc(sizeof(WCHAR) * cap);
    out[n++] = L'[';
    for (UINT32 i = 0; i < had; i++) {
      const WCHAR *name = all[i];
      size_t len = wcslen(name);
      // its name as a JSON string: a quote and a backslash escaped, the rest as it is
      if (n + 2 * len + 4 >= cap) {
        cap = (n + 2 * len + 4) * 2;
        out = (WCHAR *)realloc(out, sizeof(WCHAR) * cap);
      }
      if (n > 1) out[n++] = L',';
      out[n++] = L'"';
      for (size_t k = 0; k < len; k++) {
        if (name[k] == L'"' || name[k] == L'\\') out[n++] = L'\\';
        out[n++] = name[k] < 0x20 ? L' ' : name[k];
      }
      out[n++] = L'"';
      free(all[i]);
    }
    free(all);
    out[n++] = L']';
    local_families_cache = out;
    local_families_cache_len = n;
  }
  moonbit_string_t s = moonbit_make_string_raw((int32_t)local_families_cache_len);
  memcpy(s, local_families_cache, sizeof(WCHAR) * local_families_cache_len);
  return s;
}

static WCHAR *local_font_info_cache;
static size_t local_font_info_cache_len;

static void wbuf_append(WCHAR **buf, size_t *n, size_t *cap, const WCHAR *s, size_t len) {
  if (*n + len + 4 >= *cap) {
    *cap = (*n + len + 4) * 2;
    *buf = (WCHAR *)realloc(*buf, sizeof(WCHAR) * (*cap));
  }
  memcpy(*buf + *n, s, sizeof(WCHAR) * len);
  *n += len;
}

static void wbuf_append_json_str(WCHAR **buf, size_t *n, size_t *cap, const WCHAR *s) {
  size_t len = wcslen(s);
  if (*n + 2 * len + 4 >= *cap) {
    *cap = (*n + 2 * len + 4) * 2;
    *buf = (WCHAR *)realloc(*buf, sizeof(WCHAR) * (*cap));
  }
  (*buf)[(*n)++] = L'"';
  for (size_t k = 0; k < len; k++) {
    if (s[k] == L'"' || s[k] == L'\\') (*buf)[(*n)++] = L'\\';
    (*buf)[(*n)++] = s[k] < 0x20 ? L' ' : s[k];
  }
  (*buf)[(*n)++] = L'"';
}

extern "C" void mb_host_request_frame(void);

static volatile LONG local_font_info_started = 0;

static void local_font_info_wake(void *) { mb_host_request_frame(); }

static WCHAR local_font_info_empty[2] = {L'[', L']'};

static void local_font_info_finish_empty(bool wake) {
  local_font_info_cache_len = 2;
  InterlockedExchangePointer((PVOID *)&local_font_info_cache, local_font_info_empty);
  if (wake) mb_app_call(local_font_info_wake, NULL);
}

static DWORD WINAPI local_font_info_worker(LPVOID) {
  IDWriteFactory *factory = NULL;
  if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                 (IUnknown **)&factory)) || !factory) {
    local_font_info_finish_empty(true);
    return 0;
  }
  IDWriteFontCollection *fc = NULL;
  if (FAILED(factory->GetSystemFontCollection(&fc, FALSE)) || !fc) {
    factory->Release();
    local_font_info_finish_empty(true);
    return 0;
  }
  WCHAR locale[LOCALE_NAME_MAX_LENGTH] = {0};
  if (!GetUserDefaultLocaleName(locale, LOCALE_NAME_MAX_LENGTH)) locale[0] = 0;
  UINT32 count = fc->GetFontFamilyCount();
  size_t cap = 4096, n = 0;
  WCHAR *out = (WCHAR *)malloc(sizeof(WCHAR) * cap);
  out[n++] = L'[';
  for (UINT32 i = 0; i < count; i++) {
    IDWriteFontFamily *fam = NULL;
    IDWriteLocalizedStrings *names = NULL;
    WCHAR en_name[256] = {0}, loc_name[256] = {0};
    bool mono = false, serif = false, cjk = false;
    if (SUCCEEDED(fc->GetFontFamily(i, &fam)) && SUCCEEDED(fam->GetFamilyNames(&names))) {
      UINT32 at = 0;
      BOOL there = FALSE;
      names->FindLocaleName(L"en-us", &at, &there);
      if (!there) at = 0;
      UINT32 len = 0;
      if (SUCCEEDED(names->GetStringLength(at, &len)) && len < 255) names->GetString(at, en_name, 256);
      at = 0;
      there = FALSE;
      if (locale[0]) names->FindLocaleName(locale, &at, &there);
      if (!there) at = 0;
      len = 0;
      if (SUCCEEDED(names->GetStringLength(at, &len)) && len < 255) names->GetString(at, loc_name, 256);
      IDWriteFont *font = NULL;
      if (SUCCEEDED(fam->GetFirstMatchingFont(DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                              DWRITE_FONT_STYLE_NORMAL, &font)) && font) {
        IDWriteFont1 *font1 = NULL;
        if (SUCCEEDED(font->QueryInterface(__uuidof(IDWriteFont1), (void **)&font1)) && font1) {
          mono = font1->IsMonospacedFont() != FALSE;
          DWRITE_PANOSE panose;
          font1->GetPanose(&panose);
          if (panose.familyKind == DWRITE_PANOSE_FAMILY_TEXT_DISPLAY &&
              panose.text.serifStyle >= DWRITE_PANOSE_SERIF_STYLE_COVE &&
              panose.text.serifStyle <= DWRITE_PANOSE_SERIF_STYLE_TRIANGLE) {
            serif = true;
          }
          font1->Release();
        }
        BOOL has_han = FALSE;
        if (SUCCEEDED(font->HasCharacter(0x4E2D, &has_han)) && has_han) cjk = true;
        font->Release();
      }
    }
    if (names) names->Release();
    if (fam) fam->Release();
    if (!en_name[0] && loc_name[0]) wcscpy_s(en_name, 256, loc_name);
    if (!loc_name[0] && en_name[0]) wcscpy_s(loc_name, 256, en_name);
    if (!en_name[0]) continue;
    if (n > 1) out[n++] = L',';
    wbuf_append(&out, &n, &cap, L"{\"name\":", 8);
    wbuf_append_json_str(&out, &n, &cap, en_name);
    wbuf_append(&out, &n, &cap, L",\"localized\":", 13);
    wbuf_append_json_str(&out, &n, &cap, loc_name);
    const WCHAR *tail_m = mono ? L",\"mono\":true" : L",\"mono\":false";
    wbuf_append(&out, &n, &cap, tail_m, wcslen(tail_m));
    const WCHAR *tail_s = serif ? L",\"serif\":true" : L",\"serif\":false";
    wbuf_append(&out, &n, &cap, tail_s, wcslen(tail_s));
    const WCHAR *tail_c = cjk ? L",\"cjk\":true}" : L",\"cjk\":false}";
    wbuf_append(&out, &n, &cap, tail_c, wcslen(tail_c));
  }
  fc->Release();
  factory->Release();
  out[n++] = L']';
  local_font_info_cache_len = n;
  InterlockedExchangePointer((PVOID *)&local_font_info_cache, out);
  mb_app_call(local_font_info_wake, NULL);
  return 0;
}

extern "C" moonbit_string_t mb_host_local_font_info(void) {
  WCHAR *cached = (WCHAR *)InterlockedCompareExchangePointer((PVOID *)&local_font_info_cache, NULL, NULL);
  if (!cached) {
    if (InterlockedCompareExchange(&local_font_info_started, 1, 0) == 0) {
      HANDLE th = CreateThread(NULL, 0, local_font_info_worker, NULL, 0, NULL);
      if (th) {
        CloseHandle(th);
      } else {
        local_font_info_finish_empty(true);
        cached = local_font_info_empty;
      }
    }
    if (!cached) return moonbit_make_string_raw(0);
  }
  size_t len = local_font_info_cache_len;
  moonbit_string_t s = moonbit_make_string_raw((int32_t)len);
  memcpy(s, cached, sizeof(WCHAR) * len);
  return s;
}

// (any thread's) the words' family as dw_init found it, read only once it is known to be made (dw_made: FAMILY written
// before it), else Segoe UI; dw_init's caller alone reads FAMILY before it
static inline const WCHAR *ui_family(void) { return dw_made() ? FAMILY : L"Segoe UI"; }

// (only where DirectWrite was made, dw_made: has_segoe_var_* and FAMILY written before it)
static const WCHAR *segoe_family_for_size(double size) {
  if (has_segoe_var_small && size < 10.5) return L"Segoe UI Variable Small";
  if (has_segoe_var_display && size >= 20.0) return L"Segoe UI Variable Display";
  return FAMILY;
}

// A text format of the words' face, or face `face` (its family `ffam`, whether it is one installed here `fsys`, its own
// collection `ffc`), at this size, weight and style: the frames' thread's (format_for) and a thread's shaping off it
// (ctx_format) made alike. NULL where DirectWrite makes none.
static IDWriteTextFormat *format_make(double size, int weight, int style, int face, const WCHAR *ffam, bool fsys,
                                      IDWriteFontCollection *ffc) {
  IDWriteTextFormat *f = NULL;
  if (!dw_made()) return NULL;
  const WCHAR *fam = face ? (fsys && wcscmp(ffam, L"Segoe UI Variable Text") == 0 ? segoe_family_for_size(size) : ffam)
                   : (style & 2) ? MONO
                   : (style & 4) ? SERIF
                   : segoe_family_for_size(size);
  if (FAILED(dw->CreateTextFormat(fam, face ? ffc : NULL, (DWRITE_FONT_WEIGHT)weight,
                                  (style & 1) ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL,
                                  DWRITE_FONT_STRETCH_NORMAL, (FLOAT)size, L"zh-cn", &f)) ||
      !f)
    return NULL;
  f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
  // (No font axis is said on the format, the optical size made automatic either: DirectWrite then matches the fallback
  // by its axes too, and Microsoft YaHei UI, which has none, is taken at its 400 whatever the weight, a Bold title's Han
  // drawn Regular.)
  return f;
}

// (the frames' thread's: the faces as they are now)
static IDWriteTextFormat *format_for(double size, int weight, int style) {
  int face = face_id(style);
  int fkey = (face << 8) | (style & 7);
  for (int i = 0; i < n_formats; i++) {
    if (formats[i].size == size && formats[i].weight == weight && formats[i].style == fkey) {
      if (i > 0) {
        auto hit = formats[i];
        memmove(formats + 1, formats, (size_t)i * sizeof formats[0]);
        formats[0] = hit;
      }
      return formats[0].f;
    }
  }
  IDWriteTextFormat *f = format_make(size, weight, style, face, faces[face].family, faces[face].system,
                                     faces[face].fc);
  if (!f) return NULL;
  if (n_formats == FORMATS_CAP) {
    formats[FORMATS_CAP - 1].f->Release();
    n_formats--;
  }
  if (n_formats > 0) memmove(formats + 1, formats, (size_t)n_formats * sizeof formats[0]);
  formats[0].size = size;
  formats[0].weight = weight;
  formats[0].style = fkey;
  formats[0].f = f;
  n_formats++;
  return f;
}

// style & 8: no ligatures (words with letter spacing, each cluster spaced on its own): liga and clig off; style & 32:
// digits all one width (style.pion style_tabular): tnum; style & 64: a CJK face's marks narrow among Latin letters
// (style.pion style_proportional): pwid; the app's words and what people wrote (faces 1 and 2) with the web's
// alternates, as the Apple hosts set them (apple_text.m face_font: cv11 and ss01, Inter's single-storey a and its open
// digits; a face without them is as it is); k & 16: per-face ligatures disabled (calt, liga, clig off).
// bit 5 (k & 32) enables diagonal fractions (style & 128)
// (made once by whichever thread first asks, under key_lock; never let go of)
static std::atomic<IDWriteTypography *> typographies[64];

// The kind of typography `style` takes in face `face` (its ligatures off: `no_lig`); 0: none, the font's own.
static int typography_kind(int style, int face, bool no_lig) {
  return ((style & 8) ? 1 : 0) | ((style & 32) ? 2 : 0) | ((style & 64) ? 4 : 0) | (face == 1 || face == 2 ? 8 : 0) |
         ((face > 0 && no_lig) ? 16 : 0) | ((style & 128) ? 32 : 0);
}

// (key_lock held) typography kind `k`'s, made where it is not yet
static IDWriteTypography *typography_locked(int k) {
  IDWriteTypography *have = typographies[k].load(std::memory_order_relaxed);
  if (have) return have;
  IDWriteTypography *t = NULL;
  if (!dw_made() || FAILED(dw->CreateTypography(&t)) || !t) return NULL;
  if (k & 1) {
    t->AddFontFeature({DWRITE_FONT_FEATURE_TAG_STANDARD_LIGATURES, 0});
    t->AddFontFeature({DWRITE_FONT_FEATURE_TAG_CONTEXTUAL_LIGATURES, 0});
  }
  if (k & 16) {
    t->AddFontFeature({DWRITE_FONT_FEATURE_TAG_CONTEXTUAL_ALTERNATES, 0});
    t->AddFontFeature({DWRITE_FONT_FEATURE_TAG_STANDARD_LIGATURES, 0});
    t->AddFontFeature({DWRITE_FONT_FEATURE_TAG_CONTEXTUAL_LIGATURES, 0});
  }
  if (k & 2) {
    t->AddFontFeature({DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES, 1});
    t->AddFontFeature({DWRITE_FONT_FEATURE_TAG_KERNING, 1});
  }
  // (kern said again: DirectWrite sets a range with pwid unkerned otherwise, quotes round "Wo" 3 pt wider at 20)
  if (k & 4) {
    t->AddFontFeature({DWRITE_FONT_FEATURE_TAG_PROPORTIONAL_WIDTHS, 1});
    t->AddFontFeature({DWRITE_FONT_FEATURE_TAG_KERNING, 1});
  }
  if (k & 8) {
    t->AddFontFeature({(DWRITE_FONT_FEATURE_TAG)DWRITE_MAKE_OPENTYPE_TAG('c', 'v', '1', '1'), 1});
    t->AddFontFeature({(DWRITE_FONT_FEATURE_TAG)DWRITE_MAKE_OPENTYPE_TAG('s', 's', '0', '1'), 1});
    t->AddFontFeature({DWRITE_FONT_FEATURE_TAG_KERNING, 1});
  }
  // diagonal fractions (style & 128)
  if (k & 32) t->AddFontFeature({DWRITE_FONT_FEATURE_TAG_FRACTIONS, 1});
  typographies[k].store(t, std::memory_order_release);
  return t;
}

struct WinOtFeat {
  DWRITE_FONT_FEATURE_TAG tag;
  UINT32 val;
};

static void win_ot_upsert(WinOtFeat **arr, int *n, int *cap, DWRITE_FONT_FEATURE_TAG tag, UINT32 val) {
  for (int i = 0; i < *n; i++) {
    if ((*arr)[i].tag == tag) {
      (*arr)[i].val = val;
      return;
    }
  }
  if (*n == *cap) {
    int ncap = *cap ? (*cap * 2) : 16;
    WinOtFeat *grown = (WinOtFeat *)realloc(*arr, sizeof(WinOtFeat) * (size_t)ncap);
    if (!grown) return;
    *arr = grown;
    *cap = ncap;
  }
  (*arr)[*n].tag = tag;
  (*arr)[*n].val = val;
  (*n)++;
}

static bool win_ot_has_tag(const WinOtFeat *arr, int n, DWRITE_FONT_FEATURE_TAG tag) {
  for (int i = 0; i < n; i++) {
    if (arr[i].tag == tag) return true;
  }
  return false;
}

static void win_ot_parse_csv(WinOtFeat **arr, int *n, int *cap, const char *spec) {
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
        if (end && *end == 0 && v >= 0) {
          DWRITE_FONT_FEATURE_TAG tag =
              (DWRITE_FONT_FEATURE_TAG)DWRITE_MAKE_OPENTYPE_TAG(p[0], p[1], p[2], p[3]);
          win_ot_upsert(arr, n, cap, tag, (UINT32)v);
        }
      }
    }
    if (!comma) break;
    p = comma + 1;
  }
}

static bool win_ot_spec_has_frac(const char *spec) {
  WinOtFeat *feats = NULL;
  int n = 0, cap = 0;
  win_ot_parse_csv(&feats, &n, &cap, spec);
  bool has_frac = false;
  for (int i = 0; i < n; i++) {
    if (feats[i].tag == DWRITE_FONT_FEATURE_TAG_FRACTIONS && feats[i].val != 0) {
      has_frac = true;
      break;
    }
  }
  free(feats);
  return has_frac;
}

static int custom_typography_mask(int style, bool no_lig) {
  return ((style & 8) ? 1 : 0) | ((style & 32) ? 2 : 0) | ((style & 64) ? 4 : 0) | (no_lig ? 8 : 0) |
         ((style & 128) ? 16 : 0);
}

// (key_lock held) per-slot typography when `faces[face].feat_set` is true; `*has_typo` says whether non-NULL is needed.
static IDWriteTypography *custom_typography_locked(int face, int style, bool no_lig, bool *has_typo) {
  int m = custom_typography_mask(style, no_lig);
  uint32_t bit = 1u << m;
  if (faces[face].custom_typo_ready & bit) {
    IDWriteTypography *have = faces[face].custom_typo[m];
    *has_typo = have != NULL;
    return have;
  }
  WinOtFeat *feats = NULL;
  int n = 0, cap = 0;
  win_ot_parse_csv(&feats, &n, &cap, faces[face].feat_spec);
  bool user_kern = win_ot_has_tag(feats, n, DWRITE_FONT_FEATURE_TAG_KERNING);
  if (m & 8) {
    win_ot_upsert(&feats, &n, &cap, DWRITE_FONT_FEATURE_TAG_CONTEXTUAL_ALTERNATES, 0);
    win_ot_upsert(&feats, &n, &cap, DWRITE_FONT_FEATURE_TAG_STANDARD_LIGATURES, 0);
    win_ot_upsert(&feats, &n, &cap, DWRITE_FONT_FEATURE_TAG_CONTEXTUAL_LIGATURES, 0);
  } else if (m & 1) {
    win_ot_upsert(&feats, &n, &cap, DWRITE_FONT_FEATURE_TAG_STANDARD_LIGATURES, 0);
    win_ot_upsert(&feats, &n, &cap, DWRITE_FONT_FEATURE_TAG_CONTEXTUAL_LIGATURES, 0);
  }
  if (m & 2) {
    win_ot_upsert(&feats, &n, &cap, DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES, 1);
    if (!user_kern) win_ot_upsert(&feats, &n, &cap, DWRITE_FONT_FEATURE_TAG_KERNING, 1);
  }
  if (m & 4) {
    win_ot_upsert(&feats, &n, &cap, DWRITE_FONT_FEATURE_TAG_PROPORTIONAL_WIDTHS, 1);
    if (!user_kern) win_ot_upsert(&feats, &n, &cap, DWRITE_FONT_FEATURE_TAG_KERNING, 1);
  }
  if (m & 16) win_ot_upsert(&feats, &n, &cap, DWRITE_FONT_FEATURE_TAG_FRACTIONS, 1);
  if (n == 0) {
    free(feats);
    faces[face].custom_typo[m] = NULL;
    faces[face].custom_typo_ready |= bit;
    *has_typo = false;
    return NULL;
  }
  IDWriteTypography *t = NULL;
  if (!dw_made() || FAILED(dw->CreateTypography(&t)) || !t) {
    free(feats);
    *has_typo = true;
    return NULL;
  }
  for (int i = 0; i < n; i++) t->AddFontFeature({feats[i].tag, feats[i].val});
  free(feats);
  faces[face].custom_typo[m] = t;
  faces[face].custom_typo_ready |= bit;
  *has_typo = true;
  return t;
}

// the typography of a style's features (NULL: none, the font's own; the frames' thread's: the faces as they are now)
static IDWriteTypography *typography_for(int style) {
  int face = face_id(style);
  if (face > 0 && faces[face].feat_set) {
    bool has_typo = false;
    AcquireSRWLockExclusive(&key_lock);
    IDWriteTypography *t = custom_typography_locked(face, style, faces[face].no_lig, &has_typo);
    ReleaseSRWLockExclusive(&key_lock);
    return t;
  }
  int k = typography_kind(style, face, faces[face].no_lig);
  if (!k) return NULL;
  IDWriteTypography *t = typographies[k].load(std::memory_order_acquire);
  if (t) return t;
  AcquireSRWLockExclusive(&key_lock);
  t = typography_locked(k);
  ReleaseSRWLockExclusive(&key_lock);
  return t;
}

static void set_style_features(IDWriteTextLayout *l, int len, int style) {
  IDWriteTypography *t = typography_for(style);
  if (t) l->SetTypography(t, {0, (UINT32)len});
}

// The code point at s[i] and how many WCHARs it takes.
static uint32_t code_at(const WCHAR *s, int len, int i, int *n) {
  WCHAR c = s[i];
  if (c >= 0xD800 && c < 0xDC00 && i + 1 < len && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000) {
    *n = 2;
    return 0x10000 + (((uint32_t)c - 0xD800) << 10) + ((uint32_t)s[i + 1] - 0xDC00);
  }
  *n = 1;
  return c;
}

// An emoji asked for by U+FE0F, or a keycap (U+20E3), whose base the face has as text: a digit, # or *, ©, ®, ❤, ☺,
// ✔ and the like. DirectWrite does not let U+FE0F choose the font: it takes the base from the face (Consolas, Segoe
// UI) and the keycap's enclosing mark from a fallback, drawn on its own about the base (no width of its own, over the
// next character: 1️⃣ before a CJK character drawn as a box across both). Each such sequence, with the ZWJ sequence or skin tone
// that goes on from it (❤️‍🔥), set in Segoe UI Emoji, as Edge and Chrome set it; one its base is not in falls back as
// any other text.
static void emoji_sequences(IDWriteTextLayout *l, const WCHAR *s, int len) {
  if (!has_emoji_face || len <= 1) return;
  for (int i = 0; i < len;) {
    int bn;
    uint32_t b = code_at(s, len, i, &bn);
    int end = i + bn;
    bool keycap_base = (b >= '0' && b <= '9') || b == '#' || b == '*';
    bool asked = false;
    if (end < len && s[end] == 0xFE0F && (keycap_base || b == 0xA9 || b == 0xAE || b >= 0x2000)) {
      end++;
      asked = true;
    }
    if (keycap_base && end < len && s[end] == 0x20E3) {
      end++;
      asked = true;
    }
    if (!asked) {
      i += bn;
      continue;
    }
    // what goes on from it: a skin tone, or a ZWJ and the next emoji (with its own U+FE0F)
    for (;;) {
      int n;
      if (end < len) {
        uint32_t c = code_at(s, len, end, &n);
        if (c >= 0x1F3FB && c <= 0x1F3FF) {
          end += n;
          continue;
        }
      }
      if (end + 1 < len && s[end] == 0x200D) {
        code_at(s, len, end + 1, &n);
        end += 1 + n;
        if (end < len && s[end] == 0xFE0F) end++;
        continue;
      }
      break;
    }
    l->SetFontFamilyName(L"Segoe UI Emoji", {(UINT32)i, (UINT32)(end - i)});
    i = end;
  }
}

static IDWriteTextLayout *make_layout(const WCHAR *s, int len, double size, int weight, int style) {
  IDWriteTextLayout *l = NULL;
  IDWriteTextFormat *f = format_for(size, weight, style);
  if (!f || FAILED(dw->CreateTextLayout(s, (UINT32)len, f, 1e6f, 1e6f, &l)) || !l) return NULL;
  IDWriteTextLayout2 *l2 = NULL;
  if (SUCCEEDED(l->QueryInterface(__uuidof(IDWriteTextLayout2), (void **)&l2))) {
    IDWriteFontFallback *fb = fallback_for_locked(style);
    l2->SetFontFallback(fb);
    if (fb) fb->Release();
    l2->Release();
  }
  set_style_features(l, len, style);
  emoji_sequences(l, s, len);
  return l;
}

#define LAYOUT_CACHE_CAP 256
static struct {
  int key;
  IDWriteTextLayout *l;
} layout_cache[LAYOUT_CACHE_CAP];
static bool layout_cache_inited;

static void layout_cache_clear(void) {
  for (int i = 0; i < LAYOUT_CACHE_CAP; i++) {
    if (layout_cache[i].l) layout_cache[i].l->Release();
    layout_cache[i].l = NULL;
    layout_cache[i].key = -1;
  }
  layout_cache_inited = true;
}

static IDWriteTextLayout *main_layout_for(int key) {
  MB_TEXT_STAGE(layout);
  if (!layout_cache_inited) layout_cache_clear();
  int slot = key & (LAYOUT_CACHE_CAP - 1);
  if (layout_cache[slot].key == key && layout_cache[slot].l) return layout_cache[slot].l;
  if (layout_cache[slot].l) layout_cache[slot].l->Release();
  layout_cache[slot].l = NULL;
  layout_cache[slot].key = -1;
  glyph_entry *e = entry_at(key);
  IDWriteTextLayout *l = make_layout(entry_text(e), e->len, e->size, e->weight, e->style);
  if (!l) return NULL;  // (none made: nothing kept, asked again next time)
  layout_cache[slot].key = key;
  layout_cache[slot].l = l;
  return l;
}

// A family's metrics at this weight and style (false: not on this system, `m` as it was); in a face's collection
// where one is given.
static bool family_metrics(const WCHAR *name, int weight, int style, DWRITE_FONT_METRICS *m, IDWriteFontCollection *in = NULL,
                           bool *han = NULL) {
  IDWriteFontCollection *fc = NULL;
  IDWriteFontFamily *fam = NULL;
  IDWriteFont *font = NULL;
  UINT32 i = 0;
  BOOL found = FALSE;
  bool ok = false;
  if (in) {
    fc = in;
    fc->AddRef();
  } else if (!dw_made() || FAILED(dw->GetSystemFontCollection(&fc, FALSE)) || !fc) {
    return false;
  }
  if (SUCCEEDED(fc->FindFamilyName(name, &i, &found)) && found && SUCCEEDED(fc->GetFontFamily(i, &fam)) &&
      SUCCEEDED(fam->GetFirstMatchingFont((DWRITE_FONT_WEIGHT)weight, DWRITE_FONT_STRETCH_NORMAL,
                                          (style & 1) ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL, &font))) {
    font->GetMetrics(m);
    ok = true;
    BOOL has = FALSE;
    if (han && SUCCEEDED(font->HasCharacter(0x56FD, &has))) *han = has;
  }
  if (font) font->Release();
  if (fam) fam->Release();
  fc->Release();
  return ok;
}

// The ink of code point `cp` in a family at this weight and style, in its design units: how far it reaches above the
// baseline and below it (false: not on this system, or no such glyph). In a face's collection where one is given.
static bool family_ink(const WCHAR *name, int weight, int style, UINT32 cp, double *above, double *below,
                       IDWriteFontCollection *in = NULL) {
  IDWriteFontCollection *fc = NULL;
  IDWriteFontFamily *fam = NULL;
  IDWriteFont *font = NULL;
  IDWriteFontFace *ff = NULL;
  UINT32 i = 0;
  BOOL found = FALSE;
  bool ok = false;
  if (in) {
    fc = in;
    fc->AddRef();
  } else if (!dw_made() || FAILED(dw->GetSystemFontCollection(&fc, FALSE)) || !fc) {
    return false;
  }
  UINT16 gi = 0;
  DWRITE_GLYPH_METRICS gm = {};
  if (SUCCEEDED(fc->FindFamilyName(name, &i, &found)) && found && SUCCEEDED(fc->GetFontFamily(i, &fam)) &&
      SUCCEEDED(fam->GetFirstMatchingFont((DWRITE_FONT_WEIGHT)weight, DWRITE_FONT_STRETCH_NORMAL,
                                          (style & 1) ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL, &font)) &&
      SUCCEEDED(font->CreateFontFace(&ff)) && SUCCEEDED(ff->GetGlyphIndices(&cp, 1, &gi)) && gi &&
      SUCCEEDED(ff->GetDesignGlyphMetrics(&gi, 1, &gm, FALSE))) {
    *above = (double)gm.verticalOriginY - gm.topSideBearing;
    *below = (double)gm.advanceHeight - gm.bottomSideBearing - gm.verticalOriginY;
    ok = true;
  }
  if (ff) ff->Release();
  if (font) font->Release();
  if (fam) fam->Release();
  fc->Release();
  return ok;
}

// A line's ascent and descent for a face, as tall in all as the face's own (its ascent and descent, design units),
// the baseline moved so that the line's middle is the middle of the ink reaching `above` over it and `below` under it: a line
// centred in a box then shows its words centred in it (Segoe UI's ascent, 1.08 em, keeps room for accents over
// capitals 0.70 high, and set its words low in every capsule).
static void centred_line(double ascent, double descent, double above, double below, double *a, double *d) {
  double half = (ascent + descent) / 2.0, mid = (above - below) / 2.0;
  *a = half + mid;
  *d = half - mid;
}

// The face's cap height (how far over the baseline its capitals' flat tops stand: the face's own figure), in points at
// this size; an H's ink where the face says none. Asked once a font by ui (text.pion's all_metrics keeps it).
extern "C" double mb_host_font_cap_height(double size, int32_t weight, int32_t style) {
  if (!(size > 0)) return -1.0;
  init();
  DWRITE_FONT_METRICS m = {};
  m.designUnitsPerEm = 2048;
  int face = face_id(style);
  const WCHAR *fam_name = face ? faces[face].family : (style & 2) ? MONO : (style & 4) ? SERIF : ui_family();
  IDWriteFontCollection *fc = face ? faces[face].fc : NULL;
  if (!family_metrics(fam_name, weight, style, &m, fc)) return -1.0;
  double cap = m.capHeight;
  if (cap <= 0) {
    double above = 0.0, below = 0.0;
    if (!family_ink(fam_name, weight, style, 'H', &above, &below, fc)) return -1.0;
    cap = above;
  }
  return size > 0 && cap > 0 && m.designUnitsPerEm > 0 ? size * cap / m.designUnitsPerEm : -1.0;
}

extern "C" int32_t mb_host_shape_num_table_ok(double size, int32_t weight, int32_t style, const char *chars, int32_t len) {
  (void)size;
  (void)weight;
  (void)style;
  (void)chars;
  (void)len;
  return 0;
}

// The face's own line (ascent, descent, line height: out[0..2]) and its design metrics in `mo`, whether it has Han in
// `han` (mb_host_font_metrics and its _base).
static void own_metrics(double size, int32_t weight, int32_t style, double *out, DWRITE_FONT_METRICS *mo, bool *han) {
  init();
  DWRITE_FONT_METRICS m = {};
  m.designUnitsPerEm = 2048;
  m.ascent = 2210;
  m.descent = 514;
  int face = face_id(style);
  *han = false;
  if (face) family_metrics(faces[face].family, weight, style, &m, faces[face].fc, han);
  else family_metrics((style & 2) ? MONO : (style & 4) ? SERIF : ui_family(), weight, style, &m, NULL, han);
  // (centred on its capitals' ink, H's; on the face's cap height where it has no H)
  double em = m.designUnitsPerEm, a = m.ascent, d = m.descent, above = m.capHeight, below = 0.0;
  const WCHAR *fam_name = face ? faces[face].family : (style & 2) ? MONO : (style & 4) ? SERIF : ui_family();
  family_ink(fam_name, weight, style, 'H', &above, &below, face ? faces[face].fc : NULL);
  centred_line(m.ascent, m.descent, above, below, &a, &d);
  out[0] = size * a / em;
  out[1] = size * d / em;
  out[2] = round(size * 1.42);
  *mo = m;
}

extern "C" void mb_host_font_metrics(double size, int32_t weight, int32_t style, double *out) {
  DWRITE_FONT_METRICS m = {};
  bool han = false;
  own_metrics(size, weight, style, out, &m, &han);
  int face = face_id(style);
  const WCHAR *fam_name = face ? faces[face].family : (style & 2) ? MONO : (style & 4) ? SERIF : ui_family();
  // the face a Han ideograph is drawn in: a line with Chinese in it is measured by the taller of the two (as
  // apple_text.m asks Core Text for 国's): the face's own where it has Han (Noto Sans SC, LXGW WenKai, SimSun), else
  // the one Han falls back to (Chinese Windows' UI font)
  DWRITE_FONT_METRICS h = m;
  if (!han) family_metrics(L"Microsoft YaHei UI", weight, style, &h);
  // (centred on an ideograph's ink, 国's, in the face Han is drawn in)
  double ha = h.ascent, hd = h.descent, habove = h.capHeight, hbelow = 0.0;
  family_ink(han ? fam_name : L"Microsoft YaHei UI", weight, style, 0x56FD, &habove, &hbelow, han && face ? faces[face].fc : NULL);
  centred_line(h.ascent, h.descent, habove, hbelow, &ha, &hd);
  out[3] = size * ha / h.designUnitsPerEm;
  out[4] = size * hd / h.designUnitsPerEm;
  out[5] = 0;  // lines as asked, not on whole pixels
}

// mb_host_font_metrics without the face Han is drawn in (Microsoft YaHei UI not opened, no ideograph's ink measured):
// its ascent and descent -1, asked of mb_host_font_metrics once Han is measured.
extern "C" void mb_host_font_metrics_base(double size, int32_t weight, int32_t style, double *out) {
  DWRITE_FONT_METRICS m = {};
  bool han = false;
  own_metrics(size, weight, style, out, &m, &han);
  out[3] = -1.0;
  out[4] = -1.0;
  out[5] = 0;  // lines as asked, not on whole pixels
}

// ---- the clusters' keys ----

static uint32_t hash(const WCHAR *s, int len, double size, int weight, int style, int fg) {
  uint32_t h = 2166136261u;
  for (int i = 0; i < len; i++) h = (h ^ s[i]) * 16777619u;
  h = (h ^ (uint32_t)(size * 64)) * 16777619u;
  h = (h ^ (uint32_t)style) * 16777619u;
  h = (h ^ (uint32_t)fg) * 16777619u;
  return (h ^ (uint32_t)weight) * 16777619u;
}

// (under key_lock, or the frames' thread's) whether entry `e` is of these
static int same(const glyph_entry *e, const WCHAR *s, int len, double size, int weight, int style, int fg) {
  return e->len == len && e->size == size && e->weight == weight && e->style == style && e->fg == fg &&
         memcmp(entry_text(e), s, (size_t)len * sizeof(WCHAR)) == 0;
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
struct shape_guard {
  int32_t gen;
  int face_epoch, sweep_epoch;
};

// (under key_lock, or as the last word on them) whether `g` still holds
static inline bool guard_holds(const shape_guard *g) {
  return published_gen.load(std::memory_order_acquire) == g->gen &&
         face_epoch.load(std::memory_order_acquire) == g->face_epoch &&
         sweep_epoch.load(std::memory_order_acquire) == g->sweep_epoch;
}

// A key a thread found or made, with its own copy of what it is of (its text in the thread's pool): found again with
// no lock, never read from the shared pages (which may be let go of under a thread shaping off the frames' one).
struct local_key {
  uint32_t h;
  int id, len, weight, style, fg;
  size_t off;
  double size;
};

// A text format a thread shaping off the frames' one made (ctx_format) for a size, weight and style, with the
// typography and face generation that go with it, the faces as they were under face_epoch (ShapeCtx's cached_face_epoch)
struct CtxFormat {
  double size;
  int weight, style;
  IDWriteTextFormat *f;  // (its own: let go of with the thread's)
  IDWriteTypography *typo;
  IDWriteFontFallback *fb;  // (held, let go of with it: fallback_for_locked's under the faces of its epoch)
  int fg;
};
#define CTX_FORMATS 16

// A thread's own cluster scratch and keys found (intern_key): the frames' thread's is main_ctx; a thread shaping off it
// has its own (shape_ctx_mine), its formats and keys let go of where the faces or the keys changed since it last shaped
// (its cached epochs), all of it let go of as the thread ends.
struct ShapeCtx {
  DWRITE_CLUSTER_METRICS *cm;  // (off the frames' thread: the frames' thread's is mb_host_shape's own)
  UINT32 cm_cap;
  local_key *lk;
  int n_lk, lk_cap;
  int *lk_slots;  // open addressing: lk index + 1, 0 is empty
  size_t slot_cap;
  WCHAR *lk_pool;
  size_t lk_pool_len, lk_pool_cap;
  CtxFormat fmts[CTX_FORMATS];
  int n_fmts, next_fmt;
  // (off the frames' thread) what it shapes under, NULL on the frames' thread; aborted where a key asked under it found
  // it no longer held
  const shape_guard *guard;
  int aborted;
  int cached_face_epoch, cached_sweep_epoch;
};
static ShapeCtx main_ctx;

// What intern_key answers where the guard it was asked under no longer holds: nothing made (never a key).
#define KEY_STALE INT_MIN
// The most keys a thread shaping off the frames' one keeps of its own (local_key), all let go past it; the frames'
// thread keeps all it finds until keys_sweep, which the shared table's bound, KEYS_MOST, moves on
#define LOCAL_KEYS_MOST 4096
// (the frames' thread's) how many times intern_key took key_lock: a test's count of keys found again without it
static long key_lock_main_takes;

static void local_clear(ShapeCtx *c) {
  c->n_lk = 0;
  c->lk_pool_len = 0;
  if (c->lk_slots) memset(c->lk_slots, 0, c->slot_cap * sizeof(int));
}

static void local_free(ShapeCtx *c) {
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

static int local_find(const ShapeCtx *c, uint32_t h, const WCHAR *s, int len, double size, int weight, int style,
                      int fg) {
  if (!c->slot_cap) return -1;
  for (size_t i = h & (c->slot_cap - 1); c->lk_slots[i]; i = (i + 1) & (c->slot_cap - 1)) {
    const local_key *k = &c->lk[c->lk_slots[i] - 1];
    if (k->h == h && k->len == len && k->size == size && k->weight == weight && k->style == style && k->fg == fg &&
        memcmp(c->lk_pool + k->off, s, (size_t)len * sizeof(WCHAR)) == 0)
      return k->id;
  }
  return -1;
}

static void local_slot_put(ShapeCtx *c, int j) {
  size_t i = c->lk[j].h & (c->slot_cap - 1);
  while (c->lk_slots[i]) i = (i + 1) & (c->slot_cap - 1);
  c->lk_slots[i] = j + 1;
}

// (kept where there is memory for it; else only not found again with no lock. A text longer than a pool page, a word
// drawn whole and never a cluster shaped, is not kept twice: found again under key_lock)
static void local_add(ShapeCtx *c, uint32_t h, const WCHAR *s, int len, double size, int weight, int style, int fg,
                      int id) {
  if (len > POOL_PAGE_SIZE) return;
  if (c->lk_pool_len > SIZE_MAX / 4 - (size_t)len) return;
  if (c->n_lk == c->lk_cap) {
    int cap = c->lk_cap ? c->lk_cap * 2 : 256;
    local_key *lk = (local_key *)MB_TEXT_REALLOC(c->lk, sizeof *lk * (size_t)cap);
    if (!lk) return;
    c->lk = lk;
    c->lk_cap = cap;
  }
  if (c->lk_pool_len + (size_t)len > c->lk_pool_cap) {
    size_t cap = (c->lk_pool_len + (size_t)len) * 2 + 1024;
    WCHAR *pool = (WCHAR *)MB_TEXT_REALLOC(c->lk_pool, cap * sizeof(WCHAR));
    if (!pool) return;
    c->lk_pool = pool;
    c->lk_pool_cap = cap;
  }
  if ((size_t)(c->n_lk + 1) * 2 > c->slot_cap) {
    size_t cap = c->slot_cap ? c->slot_cap * 2 : 512;
    int *slots = (int *)MB_TEXT_CALLOC(cap, sizeof(int));
    if (!slots) return;
    free(c->lk_slots);
    c->lk_slots = slots;
    c->slot_cap = cap;
    for (int j = 0; j < c->n_lk; j++) local_slot_put(c, j);
  }
  if (len) memcpy(c->lk_pool + c->lk_pool_len, s, (size_t)len * sizeof(WCHAR));
  local_key *k = &c->lk[c->n_lk];
  k->h = h;
  k->id = id;
  k->len = len;
  k->weight = weight;
  k->style = style;
  k->fg = fg;
  k->off = c->lk_pool_len;
  k->size = size;
  c->lk_pool_len += (size_t)len;
  local_slot_put(c, c->n_lk++);
}

// (intern_key's: the key in the table every thread shares, found or made under key_lock: an entry and its text put in
// their pages before n_entries is moved past it). -1 where there is no room (KEYS_CAP, the pool's pages, memory:
// nothing drawn of it, every key before still good; the keys let go of as the next frame starts where it was for want
// of room), KEY_STALE in its place off the frames' thread; KEY_STALE, nothing made, where `g` no longer holds once the
// lock is taken.
static int intern_shared(uint32_t h, const WCHAR *s, int len, double size, int weight, int style, int fg,
                         const shape_guard *g) {
  AcquireSRWLockExclusive(&key_lock);
  if (!g) key_lock_main_takes++;
  if (g && !guard_holds(g)) {
    ReleaseSRWLockExclusive(&key_lock);
    return KEY_STALE;
  }
  int none = g ? KEY_STALE : -1;
  if (table_cap) {
    for (size_t i = h & (table_cap - 1); table[i]; i = (i + 1) & (table_cap - 1)) {
      if (same(entry_at(table[i] - 1), s, len, size, weight, style, fg)) {
        int got = table[i] - 1;
        ReleaseSRWLockExclusive(&key_lock);
        return got;
      }
    }
  }
  int id = n_entries.load(std::memory_order_relaxed);
  bool big = len > POOL_PAGE_SIZE;  // (a text longer than a page: kept on its own, not in the pool)
  size_t at = pool_len;
  if (!big && (at & (POOL_PAGE_SIZE - 1)) + (size_t)len > (size_t)POOL_PAGE_SIZE)
    at = ((at >> POOL_PAGE_SHIFT) + 1) << POOL_PAGE_SHIFT;  // (a text never across two pages)
  size_t pp = at >> POOL_PAGE_SHIFT;
  int ep = id >> KEY_PAGE_SHIFT;
  if (id >= KEYS_CAP || (!big && pp >= (size_t)POOL_PAGES) || (big && big_used > SIZE_MAX / 2 - (size_t)len)) {
    // (no room: every key let go of as the next frame starts, keys_sweep, and made again)
    keys_full.store(1, std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&key_lock);
    return none;
  }
  // (the pages made first, each kept once made; the table grown last, so no failure leaves it made and let go)
  if (!big && !pool_pages[pp]) pool_pages[pp] = (WCHAR *)MB_TEXT_MALLOC(sizeof(WCHAR) * POOL_PAGE_SIZE);
  if (!entries_pages[ep]) entries_pages[ep] = (glyph_entry *)MB_TEXT_MALLOC(sizeof(glyph_entry) * KEY_PAGE_SIZE);
  WCHAR *own = big ? (WCHAR *)MB_TEXT_MALLOC(sizeof(WCHAR) * (size_t)len) : NULL;
  if ((!big && !pool_pages[pp]) || !entries_pages[ep] || (big && !own)) {
    free(own);
    ReleaseSRWLockExclusive(&key_lock);
    return none;
  }
  size_t want = table_cap;
  while ((size_t)(id + 1) * 2 > want) want = want ? want * 2 : 4096;
  int *grown = NULL;
  if (want != table_cap && !(grown = (int *)MB_TEXT_CALLOC(want, sizeof(int)))) {
    free(own);
    ReleaseSRWLockExclusive(&key_lock);
    return none;
  }
  glyph_entry *e = entry_at(id);
  memset(e, 0, sizeof *e);
  if (big) {
    memcpy(own, s, (size_t)len * sizeof(WCHAR));
    big_used += (size_t)len;
    e->big = own;
  } else {
    if (len) memcpy(pool_at(at), s, (size_t)len * sizeof(WCHAR));
    pool_len = at + (size_t)len;
    e->off = (int)at;
  }
  e->len = len;
  e->size = size;
  e->weight = weight;
  e->style = style;
  e->fg = fg;
  // (the long texts kept on their own counted with the pool's: keys_sweep lets them all go past POOL_MOST)
  pool_used.store(pool_len + big_used, std::memory_order_relaxed);
  if (grown) {
    free(table);
    table = grown;
    table_cap = want;
    for (int j = 0; j <= id; j++) table_put(j);
  } else {
    table_put(id);
  }
  n_entries.store(id + 1, std::memory_order_release);
  ReleaseSRWLockExclusive(&key_lock);
  return id;
}

// The key of `s` at this size, weight and style, in its face's generation `fg`, for the thread of `c`: found again in
// its own keys with no lock, else found or made in the shared table (intern_shared: -1 where there is no room; off the
// frames' thread KEY_STALE, nothing made, where its guard no longer holds or there is no room), then kept in its own.
static int intern_key(ShapeCtx *c, const WCHAR *s, int len, double size, int weight, int style, int fg) {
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

// (the frames' thread's: the faces as they are now) -1 where there is no room for it (memory out: no key, as a
// space's, every key given before still good)
static int intern(const WCHAR *s, int len, double size, int weight, int style) {
  if (len < 0) return -1;
  return intern_key(&main_ctx, s, len, size, weight, style, face_gen[face_id(style)]);
}

// CJK punctuation two in a row set solid, as Core Text sets it on the Apple hosts (and DirectWrite would, for a font
// with chws: Microsoft YaHei, the fallback Han is drawn in, has neither chws nor halt, so "），" stood a whole empty
// half em apart). 1: a closing mark or a pause (，。、：；and the closing brackets), its ink in its first half in a
// Simplified Chinese font; 2: an opening bracket, its ink in its second half. ！？ and the quotes (narrow in YaHei)
// are left as they are.
static int punct_kind(WCHAR c) {
  switch (c) {
    case 0xFF0C: case 0x3002: case 0x3001: case 0xFF1A: case 0xFF1B: case 0xFF0E:
    case 0xFF09: case 0x300D: case 0x300F: case 0x3011: case 0x300B: case 0x3009: case 0x3015: case 0xFF3D:
    case 0xFF5D:
      return 1;
    case 0xFF08: case 0x300C: case 0x300E: case 0x3010: case 0x300A: case 0x3008: case 0x3014: case 0xFF3B:
    case 0xFF5B:
      return 2;
  }
  return 0;
}

// The ink across of a layout of one cluster, from where it starts (its own layout: its width and height made the
// layout's, as punct_ink and a thread shaping off the frames' one both ask it). False, nothing said, where DirectWrite
// gives no figures.
static bool layout_ink(IDWriteTextLayout *l, double *ink_l, double *ink_r) {
  DWRITE_TEXT_METRICS tm = {};
  DWRITE_OVERHANG_METRICS om = {};
  if (!l || FAILED(l->GetMetrics(&tm)) || FAILED(l->SetMaxWidth(tm.widthIncludingTrailingWhitespace)) ||
      FAILED(l->SetMaxHeight(tm.height)) || FAILED(l->GetOverhangMetrics(&om)))
    return false;
  *ink_l = -om.left;
  *ink_r = tm.widthIncludingTrailingWhitespace + om.right;
  return true;
}

// Where glyph `key`'s ink is across, from where it starts: worked out once, from the face it is drawn in (by the
// frames' thread, or a thread shaping off it first: the same layout, the same figures), kept in its entry under
// key_lock. False where it could not be worked out (no layout or figures): nothing kept, asked again next time.
static bool punct_ink(int key) {
  glyph_entry *e = entry_at(key);
  if (ink_is_known(e)) return true;
  double il = 0, ir = 0;
  if (!layout_ink(main_layout_for(key), &il, &ir)) return false;
  AcquireSRWLockExclusive(&key_lock);
  if (!e->ink_known) {
    e->ink_l = il;
    e->ink_r = ir;
    InterlockedExchange(&e->ink_known, 1);
  }
  ReleaseSRWLockExclusive(&key_lock);
  return true;
}

// Glyph `key`'s ink across (character `ch` alone, in its face), in *ink_l and *ink_r: 1 given; 0 not to be had, the
// pair left as it is; -1 not to be had and the shape to be given up (a thread shaping off the frames' one whose guard
// no longer holds, or that could not work it out: it gives the frames' thread's figures or none).
typedef int (*ink_of_fn)(void *arg, int key, WCHAR ch, double *ink_l, double *ink_r);

// (the frames' thread's)
static int main_ink(void *, int key, WCHAR, double *ink_l, double *ink_r) {
  if (!punct_ink(key)) return 0;
  glyph_entry *e = entry_at(key);
  *ink_l = e->ink_l;
  *ink_r = e->ink_r;
  return 1;
}

// Each pair of full-width marks in a line's clusters (out, as mb_host_shape gives them): the first's advance a half
// em less where its ink still ends before the second's begins (a closing mark's empty second half; before an opening
// bracket, that bracket's empty first half), as chws sets them. An opening bracket then a closing one ("（）") is
// left. False where `ink` said to give the shape up, `out` then partly so set.
static bool punct_solid_by(const WCHAR *s, double size, double *out, int32_t k, ink_of_fn ink, void *arg) {
  double half = size / 2, tol = size * 0.05;
  for (int32_t i = 0; i + 1 < k; i++) {
    int a = (int)out[i * 4 + 3], b = (int)out[(i + 1) * 4 + 3];
    if (a < 0 || b < 0 || out[i * 4 + 1] != 1 || out[(i + 1) * 4 + 1] != 1) continue;
    WCHAR ca = s[(int)out[i * 4]], cb = s[(int)out[(i + 1) * 4]];
    int ka = punct_kind(ca), kb = punct_kind(cb);
    if (!ka || !kb || (ka == 2 && kb == 1)) continue;
    double adv = out[i * 4 + 2];
    if (fabs(adv - size) > tol || fabs(out[(i + 1) * 4 + 2] - size) > tol) continue;
    double al = 0, ar = 0, bl = 0, br = 0;
    int got_a = ink(arg, a, ca, &al, &ar);
    int got_b = got_a > 0 ? ink(arg, b, cb, &bl, &br) : got_a;
    if (got_a < 0 || got_b < 0) return false;
    if (got_a == 0 || got_b == 0) continue;
    if (ar <= adv - half + bl + tol) out[i * 4 + 2] = adv - half;
  }
  return true;
}

// (the frames' thread's)
static void punct_solid(const WCHAR *s, double size, double *out, int32_t k) {
  punct_solid_by(s, size, out, k, main_ink, NULL);
}

// ---- DirectWrite shaping caches (per (size, weight, style, fg)): 2-level BMP intern table, probe-gated monospace
// ASCII O(L) fast path, and probe-gated space/Han-isolated piece + Han advance caches (0-ULP bit-exact to
// DirectWrite; cleared on keys_sweep and face_changed) ----

#define WIN_SHAPE_FONTS_MOST 32
#define WIN_PIECE_SETS 256
#define WIN_PIECE_MAX_LEN 32
#define WIN_HAN_FIRST 0x4E00
#define WIN_HAN_LAST 0x9FFF
#define WIN_HAN_PAGES 82

struct WinShapePiece {
  uint32_t hash;
  uint8_t len;
  uint8_t n_cl;
  uint8_t lru;
  WCHAR chars[WIN_PIECE_MAX_LEN];
  uint8_t clen[WIN_PIECE_MAX_LEN];
  float adv[WIN_PIECE_MAX_LEN];
  int keys[WIN_PIECE_MAX_LEN];
};

#define WIN_PROBE_MONO       1u
#define WIN_PROBE_PIECE      2u
#define WIN_PROBE_HAN        4u
#define WIN_PROBE_CJK_PUNCT  8u

struct WinShapeFont {
  double size;
  int weight;
  int style;
  int fg;
  uint32_t shape_calls;
  uint8_t probed_mask;
  bool mono_ascii_ok;
  bool piece_ok;
  bool han_ok;
  bool cjk_punct_ok;
  float space_adv;
  float ascii_adv[95];
  // Isolated reference widths recorded once during piece probe (29 pure Latin/UI chars, no CJK fallback)
  // and reused by the lazy Han probe.
  float iso_w[29];
  int *bmp_pages[256];
  float *han_adv_pages[WIN_HAN_PAGES];
  // Worst-case piece cache footprint: WIN_PIECE_SETS(256) * 2 ways * ~360B * WIN_SHAPE_FONTS_MOST(32) ~= 5.9 MiB
  // (allocated lazily only for proportional fonts that pass piece_ok and shape >= 2 safe strings).
  WinShapePiece *pieces;
};

static WinShapeFont *shape_fonts[WIN_SHAPE_FONTS_MOST];
static int n_shape_fonts;

static void win_shape_font_free(WinShapeFont *sf) {
  if (!sf) return;
  for (int i = 0; i < 256; i++) free(sf->bmp_pages[i]);
  for (int i = 0; i < WIN_HAN_PAGES; i++) free(sf->han_adv_pages[i]);
  free(sf->pieces);
  free(sf);
}

static void win_shape_cache_clear(void) {
  for (int i = 0; i < n_shape_fonts; i++) {
    win_shape_font_free(shape_fonts[i]);
    shape_fonts[i] = NULL;
  }
  n_shape_fonts = 0;
}

static WinShapeFont *win_shape_font_get(double size, int weight, int style) {
  int fg = face_gen[face_id(style)];
  for (int i = 0; i < n_shape_fonts; i++) {
    WinShapeFont *sf = shape_fonts[i];
    if (sf->size == size && sf->weight == weight && sf->style == style && sf->fg == fg) {
      if (i > 0) {
        memmove(shape_fonts + 1, shape_fonts, (size_t)i * sizeof shape_fonts[0]);
        shape_fonts[0] = sf;
      }
      return sf;
    }
  }
  WinShapeFont *sf = (WinShapeFont *)calloc(1, sizeof(WinShapeFont));
  if (!sf) return NULL;
  sf->size = size;
  sf->weight = weight;
  sf->style = style;
  sf->fg = fg;
  if (n_shape_fonts == WIN_SHAPE_FONTS_MOST) {
    win_shape_font_free(shape_fonts[WIN_SHAPE_FONTS_MOST - 1]);
    n_shape_fonts--;
  }
  if (n_shape_fonts > 0) memmove(shape_fonts + 1, shape_fonts, (size_t)n_shape_fonts * sizeof shape_fonts[0]);
  shape_fonts[0] = sf;
  n_shape_fonts++;
  return sf;
}

static inline int intern_bmp(WinShapeFont *sf, WCHAR ch) {
  int hi = (unsigned)ch >> 8;
  int lo = (unsigned)ch & 0xFF;
  int *page = sf->bmp_pages[hi];
  if (page && page[lo] >= 0) return page[lo];
  int id = intern(&ch, 1, sf->size, sf->weight, sf->style);
  if (!page) {
    page = (int *)malloc(256 * sizeof(int));
    if (page) {
      for (int i = 0; i < 256; i++) page[i] = -1;
      sf->bmp_pages[hi] = page;
    }
  }
  if (page) page[lo] = id;
  return id;
}

static inline bool is_han_bmp(WCHAR c) {
  return c >= WIN_HAN_FIRST && c <= WIN_HAN_LAST;
}

static inline bool is_safe_ui_punct(WCHAR c) {
  switch (c) {
    case 0x00B7:
    case 0x2013: case 0x2014:
    case 0x2018: case 0x2019: case 0x201C: case 0x201D:
    case 0x2026:
      return true;
    default:
      return false;
  }
}

static inline bool is_safe_cjk_punct(WCHAR c) {
  if (punct_kind(c) != 0) return true;
  switch (c) {
    case 0x3000:
    case 0xFF01: case 0xFF1F: case 0xFF5E:
      return true;
    default:
      return false;
  }
}

static inline float han_adv_get(const WinShapeFont *sf, WCHAR c) {
  int idx = (int)c - WIN_HAN_FIRST;
  float *page = sf->han_adv_pages[idx >> 8];
  return page ? page[idx & 0xFF] : -1.0f;
}

static inline void han_adv_put(WinShapeFont *sf, WCHAR c, float adv) {
  if (adv < 0.0f) adv = 0.0f;
  int idx = (int)c - WIN_HAN_FIRST;
  int p = idx >> 8;
  float *page = sf->han_adv_pages[p];
  if (!page) {
    page = (float *)malloc(256 * sizeof(float));
    if (!page) return;
    for (int i = 0; i < 256; i++) page[i] = -1.0f;
    sf->han_adv_pages[p] = page;
  }
  page[idx & 0xFF] = adv;
}

static inline uint32_t piece_hash(const WCHAR *s, int len) {
  uint32_t h = 2166136261u;
  for (int i = 0; i < len; i++) h = (h ^ (uint32_t)s[i]) * 16777619u;
  return h ? h : 1u;
}

static const WinShapePiece *piece_cache_find(WinShapeFont *sf, const WCHAR *s, int len) {
  if (!sf->pieces || len <= 0 || len > WIN_PIECE_MAX_LEN) return NULL;
  uint32_t h = piece_hash(s, len);
  int set = (int)(h & (WIN_PIECE_SETS - 1));
  WinShapePiece *w0 = &sf->pieces[set * 2];
  WinShapePiece *w1 = w0 + 1;
  if (w0->len == (uint8_t)len && w0->hash == h && memcmp(w0->chars, s, (size_t)len * sizeof(WCHAR)) == 0) {
    w0->lru = 1;
    w1->lru = 0;
    return w0;
  }
  if (w1->len == (uint8_t)len && w1->hash == h && memcmp(w1->chars, s, (size_t)len * sizeof(WCHAR)) == 0) {
    w1->lru = 1;
    w0->lru = 0;
    return w1;
  }
  return NULL;
}

static WinShapePiece *piece_cache_slot(WinShapeFont *sf, const WCHAR *s, int len, uint32_t *out_h) {
  if (!sf->pieces) {
    sf->pieces = (WinShapePiece *)calloc(WIN_PIECE_SETS * 2, sizeof(WinShapePiece));
    if (!sf->pieces) return NULL;
  }
  uint32_t h = piece_hash(s, len);
  *out_h = h;
  int set = (int)(h & (WIN_PIECE_SETS - 1));
  WinShapePiece *w0 = &sf->pieces[set * 2];
  WinShapePiece *w1 = w0 + 1;
  if (w0->len == (uint8_t)len && w0->hash == h && memcmp(w0->chars, s, (size_t)len * sizeof(WCHAR)) == 0) {
    w0->lru = 1;
    w1->lru = 0;
    return w0;
  }
  if (w1->len == (uint8_t)len && w1->hash == h && memcmp(w1->chars, s, (size_t)len * sizeof(WCHAR)) == 0) {
    w1->lru = 1;
    w0->lru = 0;
    return w1;
  }
  if (w0->len == 0 || !w0->lru) {
    w0->lru = 1;
    w1->lru = 0;
    return w0;
  }
  w1->lru = 1;
  w0->lru = 0;
  return w1;
}

static bool dw_cluster_metrics(const WCHAR *s, int len, double size, int weight, int style,
                               DWRITE_CLUSTER_METRICS **cm_buf, UINT32 *cm_cap, UINT32 *out_n) {
  IDWriteTextLayout *l = make_layout(s, len, size, weight, style);
  if (!l) {
    *out_n = 0;
    return false;
  }
  UINT32 n = 0;
  HRESULT hr = l->GetClusterMetrics(*cm_buf, *cm_cap, &n);
  if (hr == E_NOT_SUFFICIENT_BUFFER) {
    UINT32 next_cap = n * 2;
    if (next_cap < 64) next_cap = 64;
    DWRITE_CLUSTER_METRICS *next = (DWRITE_CLUSTER_METRICS *)realloc(*cm_buf, next_cap * sizeof *next);
    if (!next) {
      l->Release();
      *out_n = 0;
      return false;
    }
    *cm_buf = next;
    *cm_cap = next_cap;
    hr = l->GetClusterMetrics(*cm_buf, *cm_cap, &n);
  }
  l->Release();
  if (FAILED(hr)) {
    *out_n = 0;
    return false;
  }
  *out_n = n;
  return true;
}

static bool dw_single_width(WCHAR ch, double size, int weight, int style,
                            DWRITE_CLUSTER_METRICS **cm_buf, UINT32 *cm_cap, float *out_w) {
  UINT32 n = 0;
  if (!dw_cluster_metrics(&ch, 1, size, weight, style, cm_buf, cm_cap, &n)) return false;
  if (n != 1 || (*cm_buf)[0].length != 1 || (*cm_buf)[0].isNewline || (*cm_buf)[0].width < 0.0f) return false;
  *out_w = (*cm_buf)[0].width;
  return true;
}

// Isolated pure Latin/UI reference characters measured in one newline-separated DirectWrite layout during piece probe
// (all 8 is_safe_ui_punct chars included; no Han chars, so Latin-only fonts never trigger CJK fallback).
static const WCHAR kIsoChars[29] = {
    L'A', L'T', L'V', L'W', L'Y', L'L', L'f', L'r', L'y', L',', L'.', L'-',
    L'\'', L'"', L'0', L':', L';', L'!', L'?', L'(', L')',
    0x00B7, 0x2013, 0x2014, 0x2018, 0x2019, 0x201C, 0x201D, 0x2026,
};

static void win_shape_probe_mono(WinShapeFont *sf, DWRITE_CLUSTER_METRICS **cm_buf, UINT32 *cm_cap) {
  sf->probed_mask |= WIN_PROBE_MONO;
  // 1-call fast reject for proportional fonts ('i' != 'W' or != ' ').
  static const WCHAR kQuick[3] = {L'i', L'W', L' '};
  UINT32 n = 0;
  if (!dw_cluster_metrics(kQuick, 3, sf->size, sf->weight, sf->style, cm_buf, cm_cap, &n) || n != 3 ||
      (*cm_buf)[0].length != 1 || (*cm_buf)[1].length != 1 || (*cm_buf)[2].length != 1 ||
      (*cm_buf)[0].width < 0.0f || (*cm_buf)[0].width != (*cm_buf)[1].width ||
      (*cm_buf)[1].width != (*cm_buf)[2].width) {
    return;
  }
  WCHAR ascii95[95];
  for (int i = 0; i < 95; i++) ascii95[i] = (WCHAR)(0x20 + i);
  if (!dw_cluster_metrics(ascii95, 95, sf->size, sf->weight, sf->style, cm_buf, cm_cap, &n) || n != 95) return;
  float w0 = (*cm_buf)[0].width;
  if (w0 < 0.0f) return;
  for (int i = 0; i < 95; i++) {
    if ((*cm_buf)[i].length != 1 || (*cm_buf)[i].isNewline || (*cm_buf)[i].width < 0.0f ||
        fabsf((*cm_buf)[i].width - w0) > 1e-5f) {
      return;
    }
    sf->ascii_adv[i] = (*cm_buf)[i].width;
  }
  static const WCHAR kMonoProbe[] =
      L"AV To Wa fi fl ff ffi ffl -> != === <= >= :: /* // && || => <-> == !== =~ 0123456789";
  int plen = (int)(sizeof kMonoProbe / sizeof kMonoProbe[0]) - 1;
  if (!dw_cluster_metrics(kMonoProbe, plen, sf->size, sf->weight, sf->style, cm_buf, cm_cap, &n) || (int)n != plen) {
    return;
  }
  for (int i = 0; i < plen; i++) {
    if ((*cm_buf)[i].length != 1 || (*cm_buf)[i].isNewline ||
        (*cm_buf)[i].width != sf->ascii_adv[kMonoProbe[i] - 0x20]) {
      return;
    }
  }
  if ((sf->probed_mask & WIN_PROBE_PIECE) && sf->space_adv != w0) return;
  if (!(sf->probed_mask & WIN_PROBE_PIECE)) sf->space_adv = w0;
  sf->mono_ascii_ok = true;
}

static void win_shape_probe_piece(WinShapeFont *sf, DWRITE_CLUSTER_METRICS **cm_buf, UINT32 *cm_cap) {
  sf->probed_mask |= WIN_PROBE_PIECE;
  float w_a_solo = 0.0f;
  if (!dw_single_width(L' ', sf->size, sf->weight, sf->style, cm_buf, cm_cap, &sf->space_adv)) return;
  if (!dw_single_width(L'A', sf->size, sf->weight, sf->style, cm_buf, cm_cap, &w_a_solo)) return;

  // Measure all 29 isolated Latin/UI reference characters in a single newline-separated DirectWrite layout (each char
  // sits on its own line, verified against solo 'A' at index 0; no CJK fallback triggered).
  WCHAR iso_buf[64];
  int ipos = 0;
  for (int i = 0; i < 29; i++) {
    if (i > 0) iso_buf[ipos++] = L'\n';
    iso_buf[ipos++] = kIsoChars[i];
  }
  UINT32 n = 0;
  if (!dw_cluster_metrics(iso_buf, ipos, sf->size, sf->weight, sf->style, cm_buf, cm_cap, &n) || (int)n != ipos) return;
  for (int i = 0; i < 29; i++) {
    int ci = i * 2;
    if ((*cm_buf)[ci].length != 1 || (*cm_buf)[ci].isNewline || (*cm_buf)[ci].width < 0.0f) return;
    if (i > 0 && ((*cm_buf)[ci - 1].length != 1 || !(*cm_buf)[ci - 1].isNewline)) return;
    sf->iso_w[i] = (*cm_buf)[ci].width;
  }
  if (sf->iso_w[0] != w_a_solo) return;

  // Verify ' ' does not kern on either side with all 29 ASCII letters, digits, punctuation, and UI marks (all 8).
  WCHAR sp_buf[96];
  int spos = 0;
  for (int i = 0; i < 29; i++) {
    sp_buf[spos++] = L' ';
    sp_buf[spos++] = kIsoChars[i];
    sp_buf[spos++] = L' ';
  }
  if (!dw_cluster_metrics(sp_buf, spos, sf->size, sf->weight, sf->style, cm_buf, cm_cap, &n) || (int)n != spos) return;
  for (int i = 0; i < 29; i++) {
    int b = i * 3;
    if ((*cm_buf)[b].length != 1 || (*cm_buf)[b].width != sf->space_adv ||
        (*cm_buf)[b + 1].length != 1 || (*cm_buf)[b + 1].width != sf->iso_w[i] ||
        (*cm_buf)[b + 2].length != 1 || (*cm_buf)[b + 2].width != sf->space_adv) {
      return;
    }
  }
  sf->piece_ok = true;
}

static void win_shape_probe_han(WinShapeFont *sf, DWRITE_CLUSTER_METRICS **cm_buf, UINT32 *cm_cap) {
  sf->probed_mask |= WIN_PROBE_HAN;
  if (!sf->piece_ok) return;
  // Measure solo Han widths directly (no newline layout fallback assumption).
  float w_zh = 0.0f, w_gu = 0.0f, w_yi = 0.0f;
  if (!dw_single_width(0x4E2D, sf->size, sf->weight, sf->style, cm_buf, cm_cap, &w_zh) ||
      !dw_single_width(0x56FD, sf->size, sf->weight, sf->style, cm_buf, cm_cap, &w_gu) ||
      !dw_single_width(0x4E00, sf->size, sf->weight, sf->style, cm_buf, cm_cap, &w_yi)) {
    return;
  }
  // Verify Han additivity against Han, space, letters, digits, ASCII punct (: ; ! ? ( ) " ' , . -), and all 8 UI marks.
  static const int kAdjIdx[] = {
      0, 1, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28,
  };
  const int nadj = (int)(sizeof kAdjIdx / sizeof kAdjIdx[0]);
  WCHAR hbuf[160];
  float hexp[160];
  int pos = 0;
  hbuf[pos] = 0x4E2D; hexp[pos++] = w_zh;
  hbuf[pos] = 0x56FD; hexp[pos++] = w_gu;
  hbuf[pos] = 0x4E00; hexp[pos++] = w_yi;
  hbuf[pos] = 0x4E2D; hexp[pos++] = w_zh;
  hbuf[pos] = L' ';   hexp[pos++] = sf->space_adv;
  hbuf[pos] = 0x4E2D; hexp[pos++] = w_zh;
  for (int i = 0; i < nadj; i++) {
    int idx = kAdjIdx[i];
    WCHAR ch = kIsoChars[idx];
    float cw = sf->iso_w[idx];
    hbuf[pos] = L' ';   hexp[pos++] = sf->space_adv;
    hbuf[pos] = ch;     hexp[pos++] = cw;
    hbuf[pos] = 0x4E2D; hexp[pos++] = w_zh;
    hbuf[pos] = L' ';   hexp[pos++] = sf->space_adv;
    hbuf[pos] = 0x4E2D; hexp[pos++] = w_zh;
    hbuf[pos] = ch;     hexp[pos++] = cw;
  }
  UINT32 n = 0;
  if (!dw_cluster_metrics(hbuf, pos, sf->size, sf->weight, sf->style, cm_buf, cm_cap, &n) || (int)n != pos) return;
  for (int i = 0; i < pos; i++) {
    if ((*cm_buf)[i].length != 1 || (*cm_buf)[i].isNewline || (*cm_buf)[i].width != hexp[i]) return;
  }
  sf->han_ok = true;
  han_adv_put(sf, 0x4E2D, w_zh);
  han_adv_put(sf, 0x56FD, w_gu);
  han_adv_put(sf, 0x4E00, w_yi);
}

static void win_shape_probe_cjk_punct(WinShapeFont *sf, DWRITE_CLUSTER_METRICS **cm_buf, UINT32 *cm_cap) {
  sf->probed_mask |= WIN_PROBE_CJK_PUNCT;
  if (!sf->piece_ok || !sf->han_ok) return;
  static const WCHAR kPunctProbe[] = {
      0xFF0C, 0x3002, 0xFF08, 0xFF09, 0xFF1A, 0xFF01, 0xFF1F, 0x3001,
  };
  const int npp = (int)(sizeof kPunctProbe / sizeof kPunctProbe[0]);
  WCHAR iso_p[24];
  int ipos = 0;
  for (int i = 0; i < npp; i++) {
    if (i > 0) iso_p[ipos++] = L'\n';
    iso_p[ipos++] = kPunctProbe[i];
  }
  UINT32 n = 0;
  if (!dw_cluster_metrics(iso_p, ipos, sf->size, sf->weight, sf->style, cm_buf, cm_cap, &n) || (int)n != ipos) return;
  float pw[16];
  for (int i = 0; i < npp; i++) {
    int ci = i * 2;
    if ((*cm_buf)[ci].length != 1 || (*cm_buf)[ci].isNewline || (*cm_buf)[ci].width < 0.0f) return;
    if (i > 0 && ((*cm_buf)[ci - 1].length != 1 || !(*cm_buf)[ci - 1].isNewline)) return;
    pw[i] = (*cm_buf)[ci].width;
  }
  float w_p0_solo = 0.0f;
  if (!dw_single_width(kPunctProbe[0], sf->size, sf->weight, sf->style, cm_buf, cm_cap, &w_p0_solo) ||
      w_p0_solo != pw[0]) {
    return;
  }
  float w_zh = han_adv_get(sf, 0x4E2D);
  if (w_zh < 0.0f) return;
  WCHAR pbuf[64];
  float pexp[64];
  int pos = 0;
  for (int i = 0; i < npp; i++) {
    pbuf[pos] = 0x4E2D;         pexp[pos++] = w_zh;
    pbuf[pos] = kPunctProbe[i]; pexp[pos++] = pw[i];
    pbuf[pos] = 0x4E2D;         pexp[pos++] = w_zh;
    pbuf[pos] = L' ';           pexp[pos++] = sf->space_adv;
    pbuf[pos] = kPunctProbe[i]; pexp[pos++] = pw[i];
    pbuf[pos] = L' ';           pexp[pos++] = sf->space_adv;
  }
  if (!dw_cluster_metrics(pbuf, pos, sf->size, sf->weight, sf->style, cm_buf, cm_cap, &n) || (int)n != pos) return;
  for (int i = 0; i < pos; i++) {
    if ((*cm_buf)[i].length != 1 || (*cm_buf)[i].isNewline || (*cm_buf)[i].width != pexp[i]) return;
  }
  sf->cjk_punct_ok = true;
}

static bool han_adv_fill(WinShapeFont *sf, WCHAR ch, DWRITE_CLUSTER_METRICS **cm_buf, UINT32 *cm_cap) {
  float w = 0.0f;
  if (!dw_single_width(ch, sf->size, sf->weight, sf->style, cm_buf, cm_cap, &w)) return false;
  han_adv_put(sf, ch, w);
  return true;
}

static const WinShapePiece *piece_cache_fill(WinShapeFont *sf, const WCHAR *s, int len,
                                             DWRITE_CLUSTER_METRICS **cm_buf, UINT32 *cm_cap) {
  if (len <= 0 || len > WIN_PIECE_MAX_LEN) return NULL;
  UINT32 n = 0;
  if (!dw_cluster_metrics(s, len, sf->size, sf->weight, sf->style, cm_buf, cm_cap, &n)) return NULL;
  if (n == 0 || n > WIN_PIECE_MAX_LEN) return NULL;
  int pos = 0;
  for (UINT32 i = 0; i < n; i++) {
    int clen = (*cm_buf)[i].length;
    if (clen <= 0 || pos + clen > len || (*cm_buf)[i].isNewline) return NULL;
    WCHAR c = s[pos];
    if (c == '\n' || c == ' ' || c == '\t') return NULL;
    pos += clen;
  }
  if (pos != len) return NULL;
  uint32_t h = 0;
  WinShapePiece *slot = piece_cache_slot(sf, s, len, &h);
  if (!slot) return NULL;
  slot->hash = h;
  slot->len = (uint8_t)len;
  slot->n_cl = (uint8_t)n;
  memcpy(slot->chars, s, (size_t)len * sizeof(WCHAR));
  pos = 0;
  for (UINT32 i = 0; i < n; i++) {
    int clen = (*cm_buf)[i].length;
    float adv = (*cm_buf)[i].width;
    if (adv < 0.0f) adv = 0.0f;
    slot->clen[i] = (uint8_t)clen;
    slot->adv[i] = adv;
    slot->keys[i] = clen == 1 ? intern_bmp(sf, s[pos]) : intern(s + pos, clen, sf->size, sf->weight, sf->style);
    if (slot->keys[i] < 0) {
      // (memory out: no key for a cluster; the piece not kept, so a later shaping with memory again gets real keys)
      slot->len = 0;
      return NULL;
    }
    pos += clen;
  }
  return slot;
}

static void win_shape_populate_from_out(WinShapeFont *sf, const WCHAR *s, int32_t len, const double *out, int32_t k) {
  int32_t ci = 0;
  while (ci < k) {
    int32_t pos = (int32_t)out[ci * 4];
    int32_t clen = (int32_t)out[ci * 4 + 1];
    if (pos < 0 || pos >= len) break;
    WCHAR c = s[pos];
    if (c == ' ' || c == '\n') {
      ci++;
      continue;
    }
    if (is_han_bmp(c)) {
      if (clen == 1 && (int)out[ci * 4 + 3] >= 0) han_adv_put(sf, c, (float)out[ci * 4 + 2]);
      ci++;
      continue;
    }
    int32_t tok_start = pos;
    int32_t tok_end = pos;
    while (tok_end < len && s[tok_end] != ' ' && s[tok_end] != '\n' && !is_han_bmp(s[tok_end])) tok_end++;
    int32_t ci_end = ci;
    bool clean = true;
    int32_t expect_pos = tok_start;
    while (ci_end < k && (int32_t)out[ci_end * 4] < tok_end) {
      int32_t cp = (int32_t)out[ci_end * 4];
      int32_t cl = (int32_t)out[ci_end * 4 + 1];
      int ck = (int)out[ci_end * 4 + 3];
      if (cp != expect_pos || cl <= 0 || cp + cl > tok_end || ck < 0) {
        clean = false;
        break;
      }
      expect_pos += cl;
      ci_end++;
    }
    if (!clean) {
      while (ci_end < k && (int32_t)out[ci_end * 4] < tok_end) ci_end++;
    } else {
      int32_t tok_len = tok_end - tok_start;
      int32_t n_cl = ci_end - ci;
      if (expect_pos == tok_end && tok_len > 0 && tok_len <= WIN_PIECE_MAX_LEN &&
          n_cl > 0 && n_cl <= WIN_PIECE_MAX_LEN) {
        bool keyed = true;  // (a cluster without a key, memory out: the piece not kept)
        for (int32_t j = 0; j < n_cl; j++) keyed = keyed && (int)out[(ci + j) * 4 + 3] >= 0;
        uint32_t h = 0;
        WinShapePiece *slot = keyed ? piece_cache_slot(sf, s + tok_start, tok_len, &h) : NULL;
        if (slot) {
          slot->hash = h;
          slot->len = (uint8_t)tok_len;
          slot->n_cl = (uint8_t)n_cl;
          memcpy(slot->chars, s + tok_start, (size_t)tok_len * sizeof(WCHAR));
          for (int32_t j = 0; j < n_cl; j++) {
            slot->clen[j] = (uint8_t)(int)out[(ci + j) * 4 + 1];
            slot->adv[j] = (float)out[(ci + j) * 4 + 2];
            slot->keys[j] = (int)out[(ci + j) * 4 + 3];
          }
        }
      }
    }
    ci = ci_end > ci ? ci_end : ci + 1;
  }
}

extern "C" int32_t mb_host_shape(moonbit_string_t text, double size, int32_t weight, int32_t style, double *out) {
  init();
  if (!dw_made()) return 0;
  int32_t len = Moonbit_array_length(text);
  int32_t cap = Moonbit_array_length(out) / 4;
  if (len <= 0 || cap <= 0) return 0;
  const WCHAR *s = (const WCHAR *)text;
  WinShapeFont *sf = win_shape_font_get(size, weight, style);
  static DWRITE_CLUSTER_METRICS *cm;
  static UINT32 cm_cap;

  // Classify string BEFORE running any probes so complex/RTL/emoji strings and cold/rare font sizes pay 0 probe cost.
  bool has_ui_punct = false, has_han = false, has_cjk_punct = false, has_other = false;
  int punct_solid_n = 0;
  for (int32_t i = 0; i < len; i++) {
    WCHAR c = s[i];
    if ((c >= 0x20 && c <= 0x7E) || c == '\n') continue;
    if (is_safe_ui_punct(c)) {
      has_ui_punct = true;
    } else if (is_han_bmp(c)) {
      has_han = true;
    } else if (is_safe_cjk_punct(c)) {
      has_cjk_punct = true;
      if (punct_kind(c) != 0) punct_solid_n++;
    } else {
      has_other = true;
      if (punct_kind(c) != 0) punct_solid_n++;
    }
  }
  bool all_ascii_nl = !has_ui_punct && !has_han && !has_cjk_punct && !has_other;
  int face = face_id(style);
  bool allow_mono = (style & 128) == 0 && !(face > 0 && faces[face].feat_frac);

  // Delay probing until a font is genuinely warm (6 calls for mono ASCII, 16 calls for proportional) so cold startup
  // across dozens of short-lived headings/labels pays zero probe overhead.
  if (sf) {
    sf->shape_calls++;
    if (all_ascii_nl && allow_mono && !(sf->probed_mask & WIN_PROBE_MONO) && sf->shape_calls >= 6) {
      win_shape_probe_mono(sf, &cm, &cm_cap);
    }
    if (!has_other && !(allow_mono && sf->mono_ascii_ok) && sf->shape_calls >= 16) {
      if (!(sf->probed_mask & WIN_PROBE_PIECE)) win_shape_probe_piece(sf, &cm, &cm_cap);
      if (has_han && sf->piece_ok && !(sf->probed_mask & WIN_PROBE_HAN)) win_shape_probe_han(sf, &cm, &cm_cap);
      if (has_cjk_punct && sf->piece_ok && !(sf->probed_mask & WIN_PROBE_CJK_PUNCT)) {
        if (!(sf->probed_mask & WIN_PROBE_HAN)) win_shape_probe_han(sf, &cm, &cm_cap);
        if (sf->han_ok) win_shape_probe_cjk_punct(sf, &cm, &cm_cap);
      }
    }
  }

  bool all_piece_safe = sf != NULL && !has_other && sf->piece_ok &&
                        (!has_han || sf->han_ok) && (!has_cjk_punct || sf->cjk_punct_ok);

  // Fast path 1: verified monospace ASCII (+ '\n'), 0 DirectWrite calls on both cold and warm strings.
  if (all_ascii_nl && allow_mono && sf && sf->mono_ascii_ok) {
    int32_t k = len < cap ? len : cap;
    for (int32_t i = 0; i < k; i++) {
      WCHAR c = s[i];
      out[i * 4] = i;
      out[i * 4 + 1] = 1;
      if (c == '\n') {
        out[i * 4 + 2] = 0.0;
        out[i * 4 + 3] = -1;
      } else if (c == ' ') {
        out[i * 4 + 2] = sf->ascii_adv[0];
        out[i * 4 + 3] = -1;
      } else {
        out[i * 4 + 2] = sf->ascii_adv[c - 0x20];
        out[i * 4 + 3] = intern_bmp(sf, c);
      }
    }
    return k;
  }

  // Fast path 2: verified space/Han-isolated piece + Han cache (0 DirectWrite calls on warm hit; 1 tiny call on
  // single-token miss; falls through to 1 full DirectWrite call on >= 2 cold misses to avoid per-word overhead).
  if (all_piece_safe && sf) {
    int n_miss = 0;
    int32_t miss_start = 0, miss_len = 0;
    bool miss_is_han = false;
    bool any_oversize = false;
    int32_t est_cl = 0;
    for (int32_t i = 0; i < len && est_cl < cap;) {
      WCHAR c = s[i];
      if (c == ' ' || c == '\n') {
        est_cl++;
        i++;
      } else if (is_han_bmp(c)) {
        if (han_adv_get(sf, c) < 0.0f) {
          n_miss++;
          miss_start = i;
          miss_len = 1;
          miss_is_han = true;
          if (n_miss >= 2) break;
        }
        est_cl++;
        i++;
      } else {
        int32_t start = i;
        while (i < len && s[i] != ' ' && s[i] != '\n' && !is_han_bmp(s[i])) i++;
        int32_t plen = i - start;
        if (plen > WIN_PIECE_MAX_LEN) {
          any_oversize = true;
          break;
        }
        const WinShapePiece *p = piece_cache_find(sf, s + start, plen);
        if (!p) {
          n_miss++;
          miss_start = start;
          miss_len = plen;
          miss_is_han = false;
          if (n_miss >= 2) break;
          est_cl += 1;
        } else {
          est_cl += p->n_cl;
        }
      }
    }
    if (!any_oversize && n_miss <= 1) {
      bool ready = true;
      if (n_miss == 1) {
        if (miss_is_han) {
          ready = han_adv_fill(sf, s[miss_start], &cm, &cm_cap);
        } else {
          ready = piece_cache_fill(sf, s + miss_start, miss_len, &cm, &cm_cap) != NULL;
        }
      }
      if (ready) {
        int32_t k = 0;
        for (int32_t i = 0; i < len && k < cap;) {
          WCHAR c = s[i];
          if (c == '\n') {
            out[k * 4] = i;
            out[k * 4 + 1] = 1;
            out[k * 4 + 2] = 0.0;
            out[k * 4 + 3] = -1;
            k++;
            i++;
          } else if (c == ' ') {
            out[k * 4] = i;
            out[k * 4 + 1] = 1;
            out[k * 4 + 2] = sf->space_adv;
            out[k * 4 + 3] = -1;
            k++;
            i++;
          } else if (is_han_bmp(c)) {
            float adv = han_adv_get(sf, c);
            if (adv < 0.0f) {
              ready = false;
              break;
            }
            out[k * 4] = i;
            out[k * 4 + 1] = 1;
            out[k * 4 + 2] = adv;
            out[k * 4 + 3] = intern_bmp(sf, c);
            k++;
            i++;
          } else {
            int32_t start = i;
            while (i < len && s[i] != ' ' && s[i] != '\n' && !is_han_bmp(s[i])) i++;
            const WinShapePiece *p = piece_cache_find(sf, s + start, i - start);
            if (!p) {
              ready = false;
              break;
            }
            int32_t pos = start;
            for (int ci = 0; ci < (int)p->n_cl && k < cap; ci++) {
              int clen = p->clen[ci];
              out[k * 4] = pos;
              out[k * 4 + 1] = clen;
              out[k * 4 + 2] = p->adv[ci];
              out[k * 4 + 3] = p->keys[ci];
              k++;
              pos += clen;
            }
          }
        }
        if (ready) {
          if (punct_solid_n >= 2) punct_solid(s, size, out, k);
          return k;
        }
      }
    }
  }

  // Full DirectWrite fallback (cold multi-miss strings, oversize tokens, or complex/RTL/emoji/combining text).
  UINT32 n = 0;
  if (!dw_cluster_metrics(s, len, size, weight, style, &cm, &cm_cap, &n)) return 0;
  int32_t k = 0, pos = 0;
  for (UINT32 i = 0; i < n && k < cap; i++) {
    int clen = cm[i].length;
    WCHAR c = s[pos];
    double adv = cm[i].width;
    int key;
    if (c == '\n' || cm[i].isNewline) {
      adv = 0;
      key = -1;
    } else if (c == ' ' || c == '\t') {
      key = -1;
    } else if (clen == 1 && sf) {
      key = intern_bmp(sf, c);
    } else {
      key = intern(s + pos, clen, size, weight, style);
    }
    out[k * 4] = pos;
    out[k * 4 + 1] = clen;
    out[k * 4 + 2] = adv < 0 ? 0 : adv;
    out[k * 4 + 3] = key;
    k++;
    pos += clen;
  }
  if (all_piece_safe && sf && k > 0) win_shape_populate_from_out(sf, s, len, out, k);
  if (punct_solid_n >= 2) punct_solid(s, size, out, k);
  return k;
}

// The key of a piece of text drawn whole (a word of a joining script): host_native.pion's text_key.
extern "C" int32_t mb_host_text_key(moonbit_string_t text, double size, int32_t weight, int32_t style) {
  init();
  return intern((const WCHAR *)text, Moonbit_array_length(text), size, weight, style);
}

// The glyphs' keys and what each is of forgotten (the faces changed, or more than KEYS_MOST of them: each a cluster of a
// size, weight and style ever shaped, a run left open on changing text growing them without end), the generation moved
// on. Only where the app reads the generation (text.pion text_arrive, as a frame starts: what it shaped is dropped as it
// sees it moved; faces.pion words_forgotten, what it shaped dropped just before), never where it may still draw by a key
// made before (a face given in a frame); a key past the table draws nothing (mb_host_glyph). What the threads drawing
// ahead hold is their own (Ahead: its text copied), let go of by ahead_forget.
#define KEYS_MOST 65536
// (and past half the pool's room for their texts, those kept on their own counted with it: long words drawn whole fill
// it sooner than KEYS_MOST keys)
#define POOL_MOST ((size_t)(POOL_PAGES / 2) * POOL_PAGE_SIZE)
static void ahead_forget(void);
static void keys_sweep(void) {
  if (!keys_stale && entries_n() <= KEYS_MOST && pool_used.load(std::memory_order_relaxed) <= POOL_MOST &&
      !keys_full.load(std::memory_order_relaxed))
    return;
  keys_stale = 0;
  ahead_forget();
  layout_cache_clear();
  win_shape_cache_clear();
  memo_clear();
  // (under key_lock, the epochs and the generation moved on before the table is emptied, so a thread shaping off the
  // frames' one never finds the new table under the epochs it began in; the old pages let go of outside it, read by no
  // other thread once the lock is let go: another reads them only under it)
  static glyph_entry *old_entries[KEY_PAGES];
  static WCHAR *old_pool[POOL_PAGES];
  AcquireSRWLockExclusive(&key_lock);
  sweep_epoch.fetch_add(1, std::memory_order_release);
  gen_moved();
  memcpy(old_entries, entries_pages, sizeof old_entries);
  memcpy(old_pool, pool_pages, sizeof old_pool);
  memset(entries_pages, 0, sizeof entries_pages);
  memset(pool_pages, 0, sizeof pool_pages);
  int *old_table = table;
  table = NULL;
  table_cap = 0;
  pool_len = 0;
  big_used = 0;
  pool_used.store(0, std::memory_order_relaxed);
  keys_full.store(0, std::memory_order_relaxed);
  int old_n = n_entries.load(std::memory_order_relaxed);
  n_entries.store(0, std::memory_order_release);
  ReleaseSRWLockExclusive(&key_lock);
  for (int i = 0; i < old_n; i++) free(old_entries[i >> KEY_PAGE_SHIFT][i & (KEY_PAGE_SIZE - 1)].big);
  for (int p = 0; p < KEY_PAGES; p++) free(old_entries[p]);
  for (int p = 0; p < POOL_PAGES; p++) free(old_pool[p]);
  free(old_table);
  local_clear(&main_ctx);
  free(held_px);
  held_px = NULL;
  held_key = -1;
}

extern "C" int32_t mb_atlas_gen_now(void) {
  return generation;
}

// Side-effect-free read of the current text generation (no key sweep, ahead flush, or atlas reset), as apple_text.m's.
extern "C" int32_t mb_text_generation_now(void) { return generation; }

// Kept for each window (mb_text_window): the one whose frame is drawn.
// Extra per-window state is keyed by pointer while r->asked is non-zero so win.h / remote_win.cpp keep their ABI.
static std::atomic<uint64_t> global_rearm_epoch{0};
static uint64_t refusal_lru_seq;
struct RefusalState {
  mb_text_refusals *key;
  uint64_t rearm_epoch;
  uint64_t retry_at_ms;
  uint64_t lru;
  int unrecovered;
  int replaying_backoff;
  int woke_in_frame;
  int backoff_ms;
};
static RefusalState refusal_states[64];
static RefusalState *refusal_find(mb_text_refusals *r, bool create) {
  RefusalState *empty = NULL, *oldest = &refusal_states[0];
  for (int i = 0; i < 64; i++) {
    if (refusal_states[i].key == r) {
      refusal_states[i].lru = ++refusal_lru_seq;
      return &refusal_states[i];
    }
    if (!refusal_states[i].key && !empty) empty = &refusal_states[i];
    if (refusal_states[i].lru < oldest->lru) oldest = &refusal_states[i];
  }
  if (!create) return NULL;
  RefusalState *slot = empty ? empty : oldest;
  *slot = {};
  slot->key = r;
  slot->rearm_epoch = global_rearm_epoch.load(std::memory_order_acquire);
  slot->lru = ++refusal_lru_seq;
  return slot;
}
static void refusal_clear(mb_text_refusals *r) {
  r->asked = 0;
  for (int i = 0; i < 64; i++) {
    if (refusal_states[i].key == r) {
      refusal_states[i] = {};
      return;
    }
  }
}
static void refusal_sync_epoch(mb_text_refusals *r) {
  if (!r->asked) {
    refusal_clear(r);
    return;
  }
  RefusalState *s = refusal_find(r, false);
  if (s && s->rearm_epoch != global_rearm_epoch.load(std::memory_order_acquire)) refusal_clear(r);
}
static bool refusal_backoff_due(mb_text_refusals *r) {
  if (!r->asked) return false;
  RefusalState *s = refusal_find(r, false);
  if (!s || !s->unrecovered || !s->retry_at_ms || GetTickCount64() < s->retry_at_ms) return false;
  s->retry_at_ms = 0;
  s->replaying_backoff = 1;
  return true;
}
static mb_text_refusals own_refusals;
static mb_text_refusals *refusals = &own_refusals;
extern "C" void mb_text_window(mb_text_refusals *r) { refusals = r ? r : &own_refusals; }

static int32_t last_atlas_rearm;
static int32_t last_atlas_generation;

// (what the threads shaping off the frames' one are held to, published_gen, said again with the renderer's atlas
// losses: mb_render_atlas_lost_bumps is the frames' thread's alone; where the sum moves on, what the renderer kept
// placed is dropped, mb_render_atlas_reset, as apple_text.m's)
extern "C" int32_t mb_host_atlas_generation(void) {
  // Frame-start fallback: exit active-paint mode and flush any deferred foreground prewarm (e.g. if an earlier
  // off-paint glyph probe ran or present was skipped).
  mb_text_flush_ahead();
  keys_sweep();
  int32_t bumps = mb_render_atlas_lost_bumps();
  int32_t rearm = mb_render_atlas_rearm_bumps();
  int32_t prev_bumps = last_atlas_bumps;
  last_atlas_bumps = bumps;
  if (rearm != last_atlas_rearm) {
    last_atlas_rearm = rearm;
    global_rearm_epoch.fetch_add(1, std::memory_order_release);
    if (bumps == prev_bumps) generation++;
  }
  refusal_sync_epoch(refusals);
  if (bumps != prev_bumps) {
    RefusalState *s = refusals->asked ? refusal_find(refusals, false) : NULL;
    if (s && s->unrecovered) {
      s->retry_at_ms = 0;
      s->replaying_backoff = 1;
    }
  } else if (refusal_backoff_due(refusals)) {
    generation++;
  }
  publish_gen();
  int32_t g = generation + last_atlas_bumps;
  if (g != last_atlas_generation) {
    last_atlas_generation = g;
    mb_render_atlas_reset();
  }
  return g;
}

// (one atlas: colour glyphs in it with the others)
extern "C" int32_t mb_host_atlas_size(int32_t colour) { return colour ? 0 : mb_atlas_size; }

// What was drawn before is drawn again: the app drops its glyphs as the generation moves on.
static void reset_atlas(void) {
  gen_moved();
}

// what the atlas held is gone (win_render.cpp: its device made anew): every glyph drawn again across all windows.
extern "C" void mb_atlas_lost(void) {
  global_rearm_epoch.fetch_add(1, std::memory_order_release);
  refusal_sync_epoch(refusals);
  reset_atlas();
}

// A face changed: said under key_lock with the change, so a thread shaping off the frames' one sees it as it next
// makes a key (face_epoch) and makes none in the faces it began with (a face tried, f >= MB_FACE_TRY: its keys made
// anew with its face_gen; any other: every glyph's ink and bounds worked out again, the generation moved on, every key
// let go as the next frame starts). Then (face_changed_after, the lock let go) what the frames' thread measured and
// drew with the faces before: its formats made again, its glyphs drawn again.
// What falls back to `f` (mb_host_face_set_fallback) changes with it: a face tried out, its keys made anew; any other,
// as a change of every face.
static void face_changed_locked(int f) {
  face_epoch.fetch_add(1, std::memory_order_release);
  bool whole = !(f >= MB_FACE_TRY && f < MB_FACES);
  if (f > 0 && f < MB_FACES) {
    for (int s = 1; s < MB_FACES; s++) {
      if (s == f || faces[s].fallback != f) continue;
      if (s < MB_FACE_TRY) whole = true;
      else face_gen[s]++;
    }
  }
  if (f >= MB_FACE_TRY && f < MB_FACES) face_gen[f]++;
  if (!whole) return;
  int n = entries_n();
  for (int i = 0; i < n; i++) {
    glyph_entry *e = entry_at(i);
    InterlockedExchange(&e->ink_known, 0);
    e->bounds = {};
    e->subs_queued = 0;
  }
  reset_atlas();
  keys_stale = 1;
}

static void face_changed_after(void) {
  layout_cache_clear();
  win_shape_cache_clear();
  memo_clear();
  for (int i = 0; i < n_formats; i++) formats[i].f->Release();
  n_formats = 0;
  ahead_forget();
}

// Invalidate and request one retry together. Advancing the generation on a failed retry would
// make even an unrelated input frame redraw every glyph and fail again. If the retry itself is
// refused, retain the refusal across unrelated clean frames and retry on a real atlas rearm or
// after a bounded exponential backoff (500 ms doubling to 16 s).
static void put_refused(void) {
  refusal_sync_epoch(refusals);
  refusals->in_frame++;
  if (refusals->asked) {
    RefusalState *s = refusal_find(refusals, true);
    if (s && !s->woke_in_frame && (!s->unrecovered || s->replaying_backoff)) {
      s->unrecovered = 1;
      s->replaying_backoff = 0;
      s->backoff_ms = s->backoff_ms ? (s->backoff_ms < 8000 ? s->backoff_ms * 2 : 16000) : 500;
      s->retry_at_ms = GetTickCount64() + (uint64_t)s->backoff_ms;
    }
    return;
  }
  refusals->asked = 1;
  RefusalState *s = refusal_find(refusals, true);
  *s = {};
  s->key = refusals;
  s->rearm_epoch = global_rearm_epoch.load(std::memory_order_acquire);
  s->lru = ++refusal_lru_seq;
  s->woke_in_frame = 1;
  gen_moved();
  mb_host_request_frame();
}
// A frame of a window begins (mb_text_set_scale, as the host draws each): one of its before it with none refused ends
// what was asked for them, unless a retry already failed and has not been replayed yet.
static void frame_begins(void) {
  refusal_sync_epoch(refusals);
  if (refusals->asked) {
    RefusalState *s = refusal_find(refusals, false);
    if (!refusals->in_frame && (!s || !s->unrecovered || s->replaying_backoff)) {
      refusal_clear(refusals);
    } else if (s) {
      s->woke_in_frame = 0;
    }
  }
  refusals->in_frame = 0;
}

// Drawn at this many pixels a point (the screen the window is on): the app keys glyphs by quantized scale, so a
// change drops only pending prewarmed rasters from the old scale without resetting the atlas generation.
extern "C" void mb_text_set_scale(double scale) {
  frame_begins();
  if (scale == text_scale) return;
  text_scale = scale;
  ahead_forget();
}

// Windows text tuning (experimental, off by default; ui::set_win_text_tuning): on, gray text is drawn the 4x unhinted
// way at every scale and size (no hinted params_gray_small below 15 px/em at 125%+) and win_render.cpp's polarity-aware
// gamma runs at every scale, kind 7 (glass text) too, calibrated against macOS's own drawing at 2x. Changed, every
// glyph is drawn again (as a scale change does) and the next frame drawn whole.
static volatile LONG text_tuning;

static bool text_tuned(void) { return InterlockedCompareExchange(&text_tuning, 0, 0) != 0; }

extern "C" void mb_host_set_win_text_tuning(int32_t on) {
  LONG v = on ? 1 : 0;
  if (InterlockedExchange(&text_tuning, v) == v) return;
  mb_render_set_win_text_tuning(v);
  ahead_forget();
  reset_atlas();
  mb_host_request_frame();
}

// Draws nothing; tells whether any run of a layout comes from a color font
// (emoji), the way the Core Text host checks kCTFontTraitColorGlyphs.
struct ColorProbe : public IDWriteTextRenderer {
  bool check_weight = false;
  int color = 0;
  int static_weight = 0;
  // (with want_solo) the runs and glyphs drawn, the first run's glyph where it is one (its face held)
  bool want_solo = false;
  // (a run it could not look at: what it says of the layout is not to be taken; Draw itself still says S_OK)
  bool failed = false;
  int runs = 0;
  UINT32 glyphs = 0;
  SoloRun solo = {};
  ~ColorProbe() { solo_release(&solo); }
  // The one glyph of one run in no colour the layout draws, moved to `out` (false, nothing held: not so).
  bool take_solo(SoloRun *out) {
    if (runs != 1 || glyphs != 1 || color || !solo.face) {
      solo_release(&solo);
      return false;
    }
    *out = solo;
    solo = {};
    return true;
  }
  STDMETHOD(QueryInterface)(REFIID iid, void **o) override {
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IDWritePixelSnapping) ||
        iid == __uuidof(IDWriteTextRenderer)) {
      *o = this;
      return S_OK;
    }
    *o = NULL;
    return E_NOINTERFACE;
  }
  STDMETHOD_(ULONG, AddRef)() override { return 1; }
  STDMETHOD_(ULONG, Release)() override { return 1; }
  STDMETHOD(IsPixelSnappingDisabled)(void *, BOOL *d) override {
    *d = TRUE;
    return S_OK;
  }
  STDMETHOD(GetCurrentTransform)(void *, DWRITE_MATRIX *m) override {
    *m = {1, 0, 0, 1, 0, 0};
    return S_OK;
  }
  STDMETHOD(GetPixelsPerDip)(void *, FLOAT *p) override {
    *p = 1;
    return S_OK;
  }
  STDMETHOD(DrawGlyphRun)(void *, FLOAT x, FLOAT y, DWRITE_MEASURING_MODE mode, DWRITE_GLYPH_RUN const *run,
                          DWRITE_GLYPH_RUN_DESCRIPTION const *desc, IUnknown *) override {
#ifdef MB_WIN_TEXT_TEST
    // (tests: the layout's drawing failed at run `test_probe_fail_run` (1 the first), after what came before it)
    if (test_probe_fail_run > 0 && ++test_probe_runs >= test_probe_fail_run) {
      failed = true;
      return E_FAIL;
    }
#endif
    if (want_solo) {
      runs++;
      glyphs += run->glyphCount;
      if (runs == 1 && run->glyphCount == 1 && run->fontFace && run->glyphIndices) {
        solo.face = run->fontFace;
        solo.face->AddRef();
        solo.gid = run->glyphIndices[0];
        solo.em = run->fontEmSize;
        solo.adv = run->glyphAdvances ? run->glyphAdvances[0] : 0.0f;
        if (run->glyphOffsets) solo.off = run->glyphOffsets[0];
        solo.bx = x;
        solo.by = y;
        solo.sideways = run->isSideways;
        solo.bidi = run->bidiLevel;
        solo.mode = mode;
      }
    }
    bool need_color = true;
    if (run->fontFace) {
      if (check_weight) {
        // the weight of a font with no variations a run is drawn in (a variable one's is what was asked)
        IDWriteFontFace5 *f5 = NULL;
        if (SUCCEEDED(run->fontFace->QueryInterface(__uuidof(IDWriteFontFace5), (void **)&f5))) {
          need_color = f5->IsColorFont() != FALSE;
          if (!f5->HasVariations()) {
            int w = (int)f5->GetWeight();
            if (static_weight == 0 || w < static_weight) static_weight = w;
          }
          f5->Release();
        } else {
          IDWriteFontFace2 *f2 = NULL;
          if (SUCCEEDED(run->fontFace->QueryInterface(__uuidof(IDWriteFontFace2), (void **)&f2))) {
            need_color = f2->IsColorFont() != FALSE;
            f2->Release();
          }
        }
      } else {
        IDWriteFontFace2 *f2 = NULL;
        if (SUCCEEDED(run->fontFace->QueryInterface(__uuidof(IDWriteFontFace2), (void **)&f2))) {
          need_color = f2->IsColorFont() != FALSE;
          f2->Release();
        }
      }
    }
    if (!color && need_color) {
      IDWriteColorGlyphRunEnumerator *runs = NULL;
      HRESULT hr = dw->TranslateColorGlyphRun(x, y, run, desc, mode, NULL, 0, &runs);
      if (SUCCEEDED(hr)) {
        color = 1;
        if (runs) runs->Release();
      } else if (hr != DWRITE_E_NOCOLOR) {
        // (not "no colour": DirectWrite could not tell, the layout's drawing ended with it; said in `failed` too, as
        // IDWriteTextLayout::Draw does not hand a renderer's failure back)
        failed = true;
        return hr;
      }
    }
    return S_OK;
  }
  STDMETHOD(DrawUnderline)(void *, FLOAT, FLOAT, DWRITE_UNDERLINE const *, IUnknown *) override {
    return S_OK;
  }
  STDMETHOD(DrawStrikethrough)(void *, FLOAT, FLOAT, DWRITE_STRIKETHROUGH const *, IUnknown *) override {
    return S_OK;
  }
  STDMETHOD(DrawInlineObject)(void *, FLOAT, FLOAT, IDWriteInlineObject *, BOOL, BOOL, IUnknown *) override {
    return S_OK;
  }
};

static void target_ensure(Target *t, double scale) {
  if (t->rt && t->scale == scale) return;
  if (t->white) t->white->Release();
  if (t->black) t->black->Release();
  if (t->rt) t->rt->Release();
  t->white = NULL;
  t->black = NULL;
  t->rt = NULL;
  if (!t->wic || !t->d2d) return;
  if (!t->bitmap && FAILED(t->wic->CreateBitmap(RT_SIZE, RT_SIZE, GUID_WICPixelFormat32bppPBGRA,
                                                  WICBitmapCacheOnDemand, &t->bitmap)))
    return;
  float dpi = (float)(96.0 * scale);
  D2D1_RENDER_TARGET_PROPERTIES p = D2D1::RenderTargetProperties(
      D2D1_RENDER_TARGET_TYPE_SOFTWARE,
      D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpi, dpi);
  if (FAILED(t->d2d->CreateWicBitmapRenderTarget(t->bitmap, &p, &t->rt))) return;
  t->rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
  t->rt->SetTextRenderingParams(params);
  t->rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &t->white);
  t->rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1), &t->black);
  t->scale = scale;
}

// A cluster drawn: its picture (pw × ph pixels, RGBA, NULL none), its box in points as its entry has it, whether it is
// in its own colours (an emoji), and the measured ClusterBounds used to draw it
struct Drawn {
  int pw, ph;
  uint8_t *px;
  double w, h, ox, oy;
  int color;
  ClusterBounds bounds;
};

// The layout's one glyph in no colour into `out` (its face NULL where it draws none such), drawn where measure_bounds
// left the layout: false where the drawing failed (part way: what it gave before is not the layout's glyph).
static bool solo_of(IDWriteTextLayout *l, SoloRun *out) {
  *out = {};
  if (text_legacy) return true;
  ColorProbe probe;
  probe.want_solo = true;
  if (FAILED(l->Draw(NULL, &probe, 0, 0)) || probe.failed) return false;
  probe.take_solo(out);
  return true;
}

// On an insufficient buffer only the required count is reliable. Keep a single line
// allocation-free and read the first baseline only from a successful call.
static bool first_line_baseline(IDWriteTextLayout *l, double *base) {
  DWRITE_LINE_METRICS lm = {};
  UINT32 count = 0;
  HRESULT hr = l->GetLineMetrics(&lm, 1, &count);
  if (hr == E_NOT_SUFFICIENT_BUFFER && count > 1) {
    UINT32 capacity = count;
    DWRITE_LINE_METRICS *lines = (DWRITE_LINE_METRICS *)MB_TEXT_CALLOC(capacity, sizeof *lines);
    if (!lines) return false;
    hr = l->GetLineMetrics(lines, capacity, &count);
    if (SUCCEEDED(hr) && count) lm = lines[0];
    free(lines);
  }
  if (FAILED(hr)) return false;
  *base = count ? lm.baseline : 0;
  return true;
}

// A layout drawn by Direct2D needs its ink box. A color run also keeps the typographic box.
// Keep the original FLOAT additions before widening to the cached doubles.
static bool complete_ink_bounds(IDWriteTextLayout *l, ClusterBounds *cb) {
  // The box can be cached while this particular layout is still at its initial size.
  {
    MB_TEXT_STAGE(set_max);
    if (l->GetMaxWidth() != (FLOAT)cb->box_w && FAILED(l->SetMaxWidth((FLOAT)cb->box_w))) return false;
    if (l->GetMaxHeight() != (FLOAT)cb->box_h && FAILED(l->SetMaxHeight((FLOAT)cb->box_h))) return false;
  }
  if (cb->ink_bounds) return true;
  DWRITE_OVERHANG_METRICS om;
  {
    MB_TEXT_STAGE(overhang);
    if (FAILED(l->GetOverhangMetrics(&om))) return false;
  }
  double x1 = (FLOAT)cb->box_w + om.right, y1 = (FLOAT)cb->box_h + om.bottom;
  if (x1 > -om.left && y1 > -om.top) {
    cb->x0 = cb->color ? fmin(0, -om.left) : -om.left;
    cb->y0 = cb->color ? fmin(0, -om.top) : -om.top;
    cb->x1 = cb->color ? fmax(cb->box_w, x1) : x1;
    cb->y1 = cb->color ? fmax(cb->box_h, y1) : y1;
  }
  cb->ink_bounds = true;
  return true;
}

static bool solo_available(const SoloRun *solo) {
  return solo && solo->face && params_gray && !text_legacy;
}

// `l` measured into `cb`, keeping its initial layout size for a solo glyph. With `solo`, return its one glyph
// in no colour where it draws one (solo->face NULL where not: solo_of). False where DirectWrite failed any step of it
// (`cb` then not made valid, `solo` empty: nothing to draw or keep of it, measured again as it is next asked for).
static bool measure_bounds(IDWriteTextLayout *l, int weight, ClusterBounds *cb, SoloRun *solo = NULL) {
  MB_TEXT_STAGE(measure);
  if (solo) *solo = {};
  if (cb->valid) {
#ifdef MB_WIN_TEXT_TEST
    if (test_use_overhang && !complete_ink_bounds(l, cb)) return false;
#endif
    if (solo && !cb->color && !solo_of(l, solo)) return false;
    if (solo_available(solo)) return true;
    if (complete_ink_bounds(l, cb)) return true;
    if (solo) solo_release(solo);
    return false;
  }
  DWRITE_TEXT_METRICS tm;
  ClusterBounds measured = {};
  // (a measure DirectWrite could not give, or a drawing that failed part way: nothing measured, `cb` left not valid
  // and no glyph, so nothing is kept of it and it is measured again as it is next drawn)
  {
    MB_TEXT_STAGE(metrics);
    if (FAILED(l->GetMetrics(&tm))) return false;
  }
  {
    MB_TEXT_STAGE(lines);
    if (!first_line_baseline(l, &measured.base)) return false;
  }
  measured.x1 = measured.box_w = tm.widthIncludingTrailingWhitespace;
  measured.y1 = measured.box_h = tm.height;
#ifdef MB_WIN_TEXT_TEST
  // The reference measures overhang before probing the layout.
  if (test_use_overhang && !complete_ink_bounds(l, &measured)) return false;
#endif
  bool check_weight = (weight > 400 && weight < 700);
  ColorProbe probe;
  probe.check_weight = check_weight;
  probe.want_solo = solo != NULL && !text_legacy;
  {
    MB_TEXT_STAGE(probe_draw);
    if (FAILED(l->Draw(NULL, &probe, 0, 0)) || probe.failed) return false;
  }
  if (solo) probe.take_solo(solo);
  measured.color = probe.color;
  measured.static_weight = probe.static_weight;
#ifdef MB_WIN_TEXT_TEST
  if (test_use_overhang && probe.color) {
    measured.x0 = fmin(0, measured.x0);
    measured.y0 = fmin(0, measured.y0);
    measured.x1 = fmax(measured.box_w, measured.x1);
    measured.y1 = fmax(measured.box_h, measured.y1);
  }
#endif
  if (!measured.ink_bounds && !solo_available(solo) && !complete_ink_bounds(l, &measured)) {
    if (solo) solo_release(solo);
    return false;
  }
  measured.valid = true;
  *cb = measured;
  return true;
}

// How much a stroke drawn in a face's Regular for a weight it has not grows on each side for each 100 asked over 400,
// a share of its size: as much heavier as PingFang SC's Medium is than its Regular on the Mac (render_words.sh's last
// line beside its second: 1.25 times the ink, the same here), so a Medium the face has not (Microsoft YaHei UI: 290,
// 400, 700, DirectWrite taking 500 to its 400, 600 to its 700) still reads as one; nothing else is grown: what the Apple hosts draw is the outline's own cover, no
// dilation (its ink a point the same at 1, 1.5 and 2; render_words.sh, 2026-11-16).
static const double MEDIUM_EM = 0.0075;

// How far the edges of a cluster drawn in gray are moved out, in fine pixels (0: none). No stem darkening besides: with
// text tuning on, win_render.cpp's polarity-aware gamma puts the light a line of text adds or takes away within 2% of
// macOS's own drawing at 2x (Inter, light and dark, 400 to 700, 100% to 200%), where moving every edge out makes
// dark-on-light and light-on-dark text heavier alike.
static double grown_fine(const ClusterBounds *cb, double size, int weight, double sc) {
  if (weight > 400 && weight < 700 && cb->static_weight > 0 && cb->static_weight <= 400)
    return MEDIUM_EM * (weight - 400) / 100.0 * size * sc * FINE;
  return 0;
}

// The fine target of `t` at `scale` (FINE times its pixels), `fw` × `fh` of them at least, made when it is not (its
// bitmap made larger, a 64-pixel step at a time, only where a cluster is larger than any before: most are a glyph's,
// a word drawn whole the widest).
static bool fine_ensure(Target *t, double scale, int fw, int fh) {
  bool larger = fw > t->fine_w || fh > t->fine_h;
  if (t->fine_rt && t->fine_scale == scale && !larger) return true;
  if (t->fine_black) t->fine_black->Release();
  if (t->fine_rt) t->fine_rt->Release();
  t->fine_black = NULL;
  t->fine_rt = NULL;
  if (larger) {
    if (t->fine_bitmap) t->fine_bitmap->Release();
    t->fine_bitmap = NULL;
    t->fine_w = ((fw > t->fine_w ? fw : t->fine_w) + 63) & ~63;
    t->fine_h = ((fh > t->fine_h ? fh : t->fine_h) + 63) & ~63;
  }
  if (!t->wic || !t->d2d) return false;
  if (!t->fine_bitmap && FAILED(t->wic->CreateBitmap((UINT)t->fine_w, (UINT)t->fine_h, GUID_WICPixelFormat32bppPBGRA,
                                                       WICBitmapCacheOnDemand, &t->fine_bitmap))) {
    t->fine_w = t->fine_h = 0;
    return false;
  }
  float dpi = (float)(96.0 * scale * FINE);
  D2D1_RENDER_TARGET_PROPERTIES p = D2D1::RenderTargetProperties(
      D2D1_RENDER_TARGET_TYPE_SOFTWARE,
      D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpi, dpi);
  if (FAILED(t->d2d->CreateWicBitmapRenderTarget(t->fine_bitmap, &p, &t->fine_rt))) return false;
  t->fine_rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
  t->fine_rt->SetTextRenderingParams(params_gray);
  t->fine_rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1), &t->fine_black);
  t->fine_scale = scale;
  return true;
}

// A cluster's cover drawn at FINE times its pixels (pw × ph of them, its top left at x0, y0 in points, shifted across by
// `dx` points: a quarter pixel's phase is a whole fine pixel), its edges moved out `grow` fine pixels, averaged back
// into `px` (RGBA, each the cover). False when it could not be drawn so.
//
// The edges are moved along the cover's own gradient, the same way whichever way a stroke runs (a level set of the
// cover advected outward, first order: A + δ·|∇A|, the gradient by central differences): a horizontal, a vertical, a
// diagonal and a curve grow alike, the middle of a narrow counter (where the gradient is nothing, its two sides
// pulling apart) does not fill, and a quarter pixel's shift is a whole fine pixel's, so each phase is the same picture
// moved (hostapi's atlas keeps four).
static inline uint8_t fine_cover_from_sum(int sum) {
  int c = (sum + (FINE * FINE) / 2) / (FINE * FINE);
  return (uint8_t)(c > 255 ? 255 : c);
}

static void fine_downsample_nogrow(const uint8_t *src, UINT stride, int pw, int ph, uint8_t *px) {
  static_assert(FINE == 4, "fine_downsample_nogrow assumes FINE == 4");
  for (int y = 0; y < ph; y++) {
    const uint8_t *r0 = src + (size_t)(y * 4) * stride;
    const uint8_t *r1 = r0 + stride;
    const uint8_t *r2 = r1 + stride;
    const uint8_t *r3 = r2 + stride;
    uint8_t *o = px + (size_t)y * pw * 4;
    for (int x = 0; x < pw; x++, r0 += 16, r1 += 16, r2 += 16, r3 += 16, o += 4) {
      int inv = r0[1] + r0[5] + r0[9] + r0[13] +
                r1[1] + r1[5] + r1[9] + r1[13] +
                r2[1] + r2[5] + r2[9] + r2[13] +
                r3[1] + r3[5] + r3[9] + r3[13];
      uint8_t c = fine_cover_from_sum(255 * 16 - inv);
      o[0] = o[1] = o[2] = o[3] = c;
    }
  }
}

// (the cover of each of the 256 grays a fine pixel can be, black on white at linear gamma: 255 less the green; the same
// float the cover was always made with, so what is grown is bit for bit what it was)
struct FineCover {
  float c[256];
  FineCover() {
    for (int g = 0; g < 256; g++) c[g] = (255 - g) / 255.0f;
  }
};
static const FineCover fine_cover;

#if defined(_M_X64) || defined(__x86_64__)
// Four adjacent samples of a DirectWrite row. Reuse the same rounded floats as the scalar bitmap path.
static inline __m128 fine_row(const uint8_t *p) {
  const float *cv = fine_cover.c;
  return _mm_setr_ps(cv[255 - p[0]], cv[255 - p[1]], cv[255 - p[2]], cv[255 - p[3]]);
}

// Grow four samples together, but add them to the pixel in the original row-major order. Reassociating
// the 16 adds (even summing each row first) can change the final rounded byte.
static inline float fine_grow_pixel(const uint8_t *src, int fw, int fh, int x, int y, float delta) {
  static_assert(FINE == 4, "one vector per row");
  const uint8_t *p = src + (size_t)y * fw + x;
  __m128 up = y ? fine_row(p - fw) : _mm_setzero_ps();
  __m128 mid = fine_row(p);
  float sum = 0;
  for (int j = 0; j < FINE; j++) {
    __m128 down = y + j + 1 < fh ? fine_row(p + fw) : _mm_setzero_ps();
    float left = x ? fine_cover.c[255 - p[-1]] : 0.0f;
    float right = x + FINE < fw ? fine_cover.c[255 - p[FINE]] : 0.0f;
    __m128 l = _mm_move_ss(_mm_shuffle_ps(mid, mid, _MM_SHUFFLE(2, 1, 0, 0)), _mm_set_ss(left));
    __m128 r = _mm_or_ps(_mm_castsi128_ps(_mm_srli_si128(_mm_castps_si128(mid), 4)),
                         _mm_setr_ps(0, 0, 0, right));
    __m128 gx = _mm_mul_ps(_mm_sub_ps(r, l), _mm_set1_ps(0.5f));
    __m128 gy = _mm_mul_ps(_mm_sub_ps(down, up), _mm_set1_ps(0.5f));
    __m128 mag = _mm_sqrt_ps(_mm_add_ps(_mm_mul_ps(gx, gx), _mm_mul_ps(gy, gy)));
    float row[4];
    _mm_storeu_ps(row, _mm_min_ps(_mm_add_ps(mid, _mm_mul_ps(_mm_set1_ps(delta), mag)), _mm_set1_ps(1.0f)));
    for (int k = 0; k < FINE; k++) sum += row[k];
    up = mid;
    mid = down;
    if (j + 1 < FINE) p += fw;
  }
  return sum;
}
#endif

// The cover read straight from the drawing, no copy of it made: no memory taken. A fine pixel past the cluster's
// fw × fh (the bitmap's row or column beyond, or before its first) counts as no cover. `STEP` bytes a fine pixel, its
// gray at byte `OFF`: the locked bitmap's green black on white (STEP 4, OFF 1, INV: the cover 255 less it), or
// DirectWrite's own cover (STEP 1, OFF 0). Only the output pixels whose fine pixels, or a neighbour of one, fall in
// fine columns ix0..ix1 and rows iy0..iy1 (end exclusive: where any cover is) are worked out; every other is no cover,
// as it would come out (each of its terms nothing, a sum of +0 that adds nothing), so the bytes are the same.
template <int STEP, int OFF, bool INV, bool A8_VECTOR = false>
static void fine_grow_t(const uint8_t *src, size_t stride, int pw, int ph, double grow, uint8_t *px, int ix0, int ix1,
                        int iy0, int iy1) {
  const float *cv = fine_cover.c;
  int fw = pw * FINE, fh = ph * FINE;
  // (the step: an edge's cover goes from 0 to 1 within a fine pixel, where a central difference is a half; δ twice
  // the distance moved)
  float delta = (float)(2.0 * grow);
  // (the output pixels reached: a fine pixel's cover, or a neighbour's, one fine pixel out of the covered box)
  int ox0 = (ix0 - 1) / FINE, ox1 = (ix1 + FINE) / FINE, oy0 = (iy0 - 1) / FINE, oy1 = (iy1 + FINE) / FINE;
  if (ox0 < 0) ox0 = 0;
  if (oy0 < 0) oy0 = 0;
  if (ox1 > pw) ox1 = pw;
  if (oy1 > ph) oy1 = ph;
  if (ix1 <= ix0 || iy1 <= iy0) ox1 = ox0, oy1 = oy0;
  memset(px, 0, (size_t)pw * ph * 4);
  for (int y = oy0; y < oy1; y++) {
    uint8_t *o = px + ((size_t)y * pw + ox0) * 4;
    for (int x = ox0; x < ox1; x++, o += 4) {
      float sum = 0.0f;
      int fx0 = x * FINE;
#if defined(_M_X64) || defined(__x86_64__)
      if (A8_VECTOR) {
        static_assert(!A8_VECTOR || (STEP == 1 && OFF == 0 && !INV), "packed A8 only");
        sum = fine_grow_pixel(src, fw, fh, fx0, y * FINE, delta);
      } else
#endif
      for (int j = 0; j < FINE; j++) {
        int fy = y * FINE + j;
        const uint8_t *row = src + (size_t)fy * stride;
        const uint8_t *row_u = fy > 0 ? row - stride : NULL;
        const uint8_t *row_d = fy + 1 < fh ? row + stride : NULL;
        for (int k = 0; k < FINE; k++) {
          int fx = fx0 + k;
          const uint8_t *at = row + fx * STEP + OFF;
          float a_c = cv[INV ? at[0] : 255 - at[0]];
          if (a_c >= 1.0f) {
            sum += 1.0f;
            continue;
          }
          float xl = fx > 0 ? cv[INV ? at[-STEP] : 255 - at[-STEP]] : 0.0f;
          float xr = fx + 1 < fw ? cv[INV ? at[STEP] : 255 - at[STEP]] : 0.0f;
          float yu = row_u ? cv[INV ? row_u[fx * STEP + OFF] : 255 - row_u[fx * STEP + OFF]] : 0.0f;
          float yd = row_d ? cv[INV ? row_d[fx * STEP + OFF] : 255 - row_d[fx * STEP + OFF]] : 0.0f;
          if (xr == xl && yd == yu) {
            sum += a_c;
            continue;
          }
          float gx = (xr - xl) * 0.5f;
          float gy = (yd - yu) * 0.5f;
          float v = a_c + delta * sqrtf(gx * gx + gy * gy);
          sum += v > 1.0f ? 1.0f : v;
        }
      }
      int c = (int)(sum * (255.0f / (FINE * FINE)) + 0.5f);
      o[0] = o[1] = o[2] = o[3] = (uint8_t)(c > 255 ? 255 : c);
    }
  }
}

static void fine_downsample_grow(const uint8_t *src, UINT stride, int pw, int ph, double grow, uint8_t *px) {
  fine_grow_t<4, 1, true>(src, stride, pw, ph, grow, px, 0, pw * FINE, 0, ph * FINE);
}

// The same from DirectWrite's own cover (a byte a fine pixel, `fw` = pw × FINE a row), any cover only within fine
// columns ix0..ix1, rows iy0..iy1.
static void fine_downsample_grow_a8(const uint8_t *src, int pw, int ph, double grow, uint8_t *px, int ix0, int ix1,
                                    int iy0, int iy1) {
#ifdef MB_WIN_TEXT_TEST
  MB_TEXT_STAGE(grow);
  if (test_scalar_grow) {
    fine_grow_t<1, 0, false>(src, (size_t)pw * FINE, pw, ph, grow, px, ix0, ix1, iy0, iy1);
    return;
  }
#endif
  fine_grow_t<1, 0, false, true>(src, (size_t)pw * FINE, pw, ph, grow, px, ix0, ix1, iy0, iy1);
}

// fine_downsample_nogrow from DirectWrite's own cover (a byte a fine pixel): the same sums, so the same bytes.
static void fine_downsample_nogrow_a8(const uint8_t *src, int pw, int ph, uint8_t *px) {
  static_assert(FINE == 4, "fine_downsample_nogrow_a8 assumes FINE == 4");
  size_t stride = (size_t)pw * FINE;
  for (int y = 0; y < ph; y++) {
    const uint8_t *r0 = src + (size_t)(y * 4) * stride;
    const uint8_t *r1 = r0 + stride;
    const uint8_t *r2 = r1 + stride;
    const uint8_t *r3 = r2 + stride;
    uint8_t *o = px + (size_t)y * pw * 4;
    for (int x = 0; x < pw; x++, r0 += 4, r1 += 4, r2 += 4, r3 += 4, o += 4) {
      int sum = r0[0] + r0[1] + r0[2] + r0[3] + r1[0] + r1[1] + r1[2] + r1[3] +
                r2[0] + r2[1] + r2[2] + r2[3] + r3[0] + r3[1] + r3[2] + r3[3];
      uint8_t c = fine_cover_from_sum(sum);
      o[0] = o[1] = o[2] = o[3] = c;
    }
  }
}

static bool draw_fine(IDWriteTextLayout *l, double sc, double x0, double y0, double dx, int pw, int ph, double grow,
                      Target *t, uint8_t *px) {
  int fw = pw * FINE, fh = ph * FINE;
  if (!fine_ensure(t, sc, fw + 1, fh + 1)) return false;
  ID2D1RenderTarget *rt = t->fine_rt;
  rt->BeginDraw();
  rt->PushAxisAlignedClip(D2D1::RectF(0.0f, 0.0f, (FLOAT)((fw + 1) / (sc * FINE)), (FLOAT)((fh + 1) / (sc * FINE))),
                          D2D1_ANTIALIAS_MODE_ALIASED);
  rt->Clear(D2D1::ColorF(1, 1, 1, 1));
  rt->DrawTextLayout(D2D1::Point2F((FLOAT)(-x0 + dx), (FLOAT)-y0), l, t->fine_black,
                     D2D1_DRAW_TEXT_OPTIONS_NO_SNAP);
  rt->PopAxisAlignedClip();
  if (FAILED(rt->EndDraw())) return false;
  WICRect r = {0, 0, fw, fh};
  IWICBitmapLock *lock = NULL;
  if (FAILED(t->fine_bitmap->Lock(&r, WICBitmapLockRead, &lock))) return false;
  UINT stride = 0, bytes = 0;
  BYTE *src = NULL;
  lock->GetStride(&stride);
  lock->GetDataPointer(&bytes, &src);
  if (grow <= 0.0) {
    // No dilation: downsample directly from the locked WIC bitmap in pure integer arithmetic (zero allocations).
    fine_downsample_nogrow(src, stride, pw, ph, px);
    lock->Release();
    return true;
  }
  fine_downsample_grow(src, stride, pw, ph, grow, px);
  lock->Release();
  return true;
}

// `t`'s scratch of `n` bytes at least (false: memory out, as it was).
static bool scratch_room(uint8_t **buf, size_t *cap, size_t n) {
  if (n <= *cap) return true;
  size_t want = n < 4096 ? 4096 : n + n / 4;
  uint8_t *grown = (uint8_t *)MB_TEXT_REALLOC(*buf, want);
  if (!grown) return false;
  *buf = grown;
  *cap = want;
  return true;
}

#ifdef MB_WIN_TEXT_TEST
// (tests: a target they made let go of) what a target keeps besides Direct2D's: its scratch.
static void target_scratch_free(Target *t) {
  free(t->a8);
  free(t->tex);
  t->a8 = t->tex = NULL;
  t->a8_cap = t->tex_cap = 0;
}

static bool copy_solo_cover(const SoloRun *, double, double, double, bool, uint8_t *, int, int, Target *, RECT *);
#endif

// One analysis owns both the pixel bounds and the texture for a single phase.
struct SoloAnalysis {
  IDWriteGlyphRunAnalysis *ga = NULL;
  RECT bounds = {};
  SoloAnalysis() = default;
  SoloAnalysis(const SoloAnalysis &) = delete;
  SoloAnalysis &operator=(const SoloAnalysis &) = delete;
  ~SoloAnalysis() {
    if (ga) ga->Release();
  }
};

static bool analyze_solo(const SoloRun *r, double k, double ox, double oy, bool hinted, SoloAnalysis *a) {
  DWRITE_GLYPH_RUN run = {};
  run.fontFace = r->face;
  run.fontEmSize = r->em;
  run.glyphCount = 1;
  run.glyphIndices = &r->gid;
  run.glyphAdvances = &r->adv;
  run.glyphOffsets = &r->off;
  run.isSideways = r->sideways;
  run.bidiLevel = r->bidi;
  DWRITE_MATRIX m = {(FLOAT)k, 0.0f, 0.0f, (FLOAT)k, 0.0f, 0.0f};
  // (the baseline origin as Direct2D's DrawTextLayout gives it: the layout's origin plus the run's, in floats)
  FLOAT bx = (FLOAT)ox + r->bx, by = (FLOAT)oy + r->by;
  {
    MB_TEXT_STAGE(analysis);
    if (FAILED(dw->CreateGlyphRunAnalysis(&run, &m, DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC, r->mode,
                                          hinted ? DWRITE_GRID_FIT_MODE_DEFAULT : DWRITE_GRID_FIT_MODE_DISABLED,
                                          DWRITE_TEXT_ANTIALIAS_MODE_GRAYSCALE, bx, by, &a->ga)) ||
        !a->ga)
      return false;
  }
  MB_TEXT_STAGE(texture_bounds);
  return SUCCEEDED(a->ga->GetAlphaTextureBounds(DWRITE_TEXTURE_ALIASED_1x1, &a->bounds));
}

// Texture coordinates are relative to the baseline. The downsampler expects local canvas coordinates.
static bool write_cover(const SoloAnalysis &a, const RECT &canvas, uint8_t *a8, RECT *cover) {
  int64_t w = (int64_t)canvas.right - canvas.left, h = (int64_t)canvas.bottom - canvas.top;
  if (w <= 0 || h <= 0 || (uint64_t)w * (uint64_t)h > UINT32_MAX) return false;
  UINT32 bytes = (UINT32)((uint64_t)w * (uint64_t)h);
  {
    MB_TEXT_STAGE(clear_copy);
    memset(a8, 0, bytes);
    if (!IntersectRect(cover, &canvas, &a.bounds)) {
      *cover = {};
      return true;
    }
    cover->left -= canvas.left;
    cover->right -= canvas.left;
    cover->top -= canvas.top;
    cover->bottom -= canvas.top;
  }
  MB_TEXT_STAGE(texture);
  bool ok = SUCCEEDED(a.ga->CreateAlphaTexture(DWRITE_TEXTURE_ALIASED_1x1, &canvas, a8, bytes));
#ifdef MB_WIN_TEXT_TEST
  if (test_fail_texture) ok = false;
#endif
  if (!ok) *cover = {};
  return ok;
}

#ifdef MB_WIN_TEXT_TEST
// The previous origin and fixed canvas, also used by the clipping and row-copy comparisons.
static bool solo_cover(const SoloRun *r, double k, double ox, double oy, bool hinted, uint8_t *a8, int w, int h,
                       Target *t, RECT *cover) {
  if (w <= 0 || h <= 0 || (uint64_t)w * (uint64_t)h > UINT32_MAX) return false;
  if (test_copy_texture) return copy_solo_cover(r, k, ox, oy, hinted, a8, w, h, t, cover);
  SoloAnalysis a;
  RECT canvas = {0, 0, w, h};
  return analyze_solo(r, k, ox, oy, hinted, &a) && write_cover(a, canvas, a8, cover);
}
#endif

// Integer output pixels from the baseline, including one pixel of padding. Rounding outwards
// before scaling back to fine pixels keeps each 4x4 sample group on the same grid, even left
// of or above the origin. The grow kernel reads just one fine pixel beyond the ink.
static bool solo_canvas(const SoloRun *r, const ClusterBounds *cb, double sc, double dx, bool hinted,
                        Target *t, Drawn *d, RECT *cover) {
  int f = hinted ? 1 : FINE;
  SoloAnalysis a;
  if (!analyze_solo(r, sc * f, dx, -cb->base, hinted, &a)) return false;
  const RECT &b = a.bounds;
  if (b.left >= b.right || b.top >= b.bottom) {
    // No pixels to trim. Preserve the public offsets of the blank typographic box.
    d->ox = (floor(dx * sc) - 1) / sc;
    d->oy = (cb->base + (floor(-cb->base * sc) - 1) / sc) - cb->base;
    d->bounds = *cb;
    return true;
  }
  double left = floor((double)b.left / f) - 1, top = floor((double)b.top / f) - 1;
  double right = ceil((double)b.right / f) + 1, bottom = ceil((double)b.bottom / f) + 1;
  if (left * f < LONG_MIN || top * f < LONG_MIN || right * f > LONG_MAX || bottom * f > LONG_MAX ||
      right <= left || bottom <= top || right - left > RT_SIZE || bottom - top > RT_SIZE)
    return false;
  RECT canvas = {(LONG)(left * f), (LONG)(top * f), (LONG)(right * f), (LONG)(bottom * f)};
  int pw = (int)(right - left), ph = (int)(bottom - top);
  if (!scratch_room(&t->a8, &t->a8_cap, (size_t)pw * ph * f * f) ||
      !write_cover(a, canvas, t->a8, cover))
    return false;
  d->pw = pw;
  d->ph = ph;
  d->ox = left / sc;
  d->oy = top / sc;
  d->bounds = *cb;
  return true;
}

static void solo_pixels(Target *t, const RECT &c, bool hinted, double grow, int pw, int ph, uint8_t *px) {
  MB_TEXT_STAGE(downsample);
  if (hinted) {
    size_t n = (size_t)pw * ph;
    for (size_t i = 0; i < n; i++) px[i * 4] = px[i * 4 + 1] = px[i * 4 + 2] = px[i * 4 + 3] = t->a8[i];
  } else if (grow <= 0.0) {
    fine_downsample_nogrow_a8(t->a8, pw, ph, px);
  } else {
    fine_downsample_grow_a8(t->a8, pw, ph, grow, px, c.left, c.right, c.top, c.bottom);
  }
}

// `d`'s picture (drawn at `sc` pixels a point) trimmed to its ink, a pixel of room round it (glyph_trim.h): none where
// it has no ink, its bounds kept.
static void trim_drawn(Drawn *d, double sc) {
  int cut_x, cut_y;
  if (!mb_glyph_trim(&d->px, &d->pw, &d->ph, 4, 3, RT_SIZE, &cut_x, &cut_y)) {
    free(d->px);
    d->px = NULL;
    d->pw = d->ph = 0;
    d->w = d->h = 0;
    return;
  }
  d->ox += cut_x / sc;
  d->oy += cut_y / sc;
  d->w = d->pw / sc;
  d->h = d->ph / sc;
}

// The common monochrome case needs no layout or layout ink box. On failure without a layout,
// return false so the caller can recreate one. Direct2D always gets complete ink bounds.
static bool draw_cluster(IDWriteTextLayout *l, const ClusterBounds *cb, double sc, double dx, double size, int weight,
                         Target *t, Drawn *d, const SoloRun *solo = NULL) {
  MB_TEXT_STAGE(raster);
  *d = {};
  int color = cb->color;
  bool mono = !color && params_gray != NULL;
  // Monochrome text: 4x fine unhinted grayscale for all sizes under 125% DPI and for >= 15 px/em at 125%+ DPI; at every
  // scale and size with text tuning on. Small (< 15 px/em) glyphs at 125%+ DPI otherwise keep the direct
  // params_gray_small path.
  bool small_hinted = !text_tuned() && sc >= 1.25 && size * sc < 15.0;
  bool single = mono && solo_available(solo);
#ifdef MB_WIN_TEXT_TEST
  if (test_use_overhang) single = false;
#endif
  if (single) {
    RECT cover = {};
    if (solo_canvas(solo, cb, sc, dx, small_hinted, t, d, &cover)) {
      if (!d->pw) return true;
      d->px = (uint8_t *)MB_TEXT_MALLOC((size_t)d->pw * d->ph * 4);
      if (d->px) {
        solo_pixels(t, cover, small_hinted, grown_fine(cb, size, weight, sc), d->pw, d->ph, d->px);
        trim_drawn(d, sc);
        return true;
      }
      *d = {};
    }
  }
  ClusterBounds full;
  // A failed solo draw can leave even a fully measured cache entry with an unfitted layout.
  if (!cb->ink_bounds || (single && l)) {
    if (!l) return false;
    full = *cb;
    if (!complete_ink_bounds(l, &full)) return false;
    cb = &full;
  }
  // The bitmap's edges on whole pixels from the baseline, a pixel of room
  // around: the baseline then falls on a pixel row of every glyph's bitmap,
  // so glyphs placed on the same rounded baseline line up.
  // (across, where its ink is once moved by its phase's `dx`: a pixel of room on both sides at every phase)
  double base = cb->base;
  int px0 = (int)floor((cb->x0 + dx) * sc) - 1, px1 = (int)ceil((cb->x1 + dx) * sc) + 1;
  int py0 = (int)floor((cb->y0 - base) * sc) - 1, py1 = (int)ceil((cb->y1 - base) * sc) + 1;
  if (color) {
    // The overhang can omit color layers. Leave room on the WIC target and
    // read them back before trimming; cap each axis at the available space.
    int extra = (int)fmax(4, ceil(size * sc * 0.35)) - 1;
    int pad_x = (int)fmin(extra, fmax(0, (RT_SIZE - (px1 - px0)) / 2));
    int pad_y = (int)fmin(extra, fmax(0, (RT_SIZE - (py1 - py0)) / 2));
    px0 -= pad_x;
    px1 += pad_x;
    py0 -= pad_y;
    py1 += pad_y;
  }
  double x0 = px0 / sc;
  double y0 = base + py0 / sc;
  int pw = px1 - px0, ph = py1 - py0;
  if (pw <= 0 || ph <= 0 || pw > RT_SIZE || ph > RT_SIZE) return true;
  d->w = pw / sc;
  d->h = ph / sc;
  d->ox = x0;
  d->oy = y0 - base;
#ifdef MB_WIN_TEXT_TEST
  if (test_use_overhang && mono && solo_available(solo)) {
    int f = small_hinted ? 1 : FINE;
    RECT c;
    uint8_t *px = (uint8_t *)MB_TEXT_MALLOC((size_t)pw * ph * 4);
    if (px && scratch_room(&t->a8, &t->a8_cap, (size_t)pw * ph * f * f) &&
        solo_cover(solo, sc * f, -x0 + dx, -y0, small_hinted, t->a8, pw * f, ph * f, t, &c)) {
      solo_pixels(t, c, small_hinted, grown_fine(cb, size, weight, sc), pw, ph, px);
      d->pw = pw;
      d->ph = ph;
      d->px = px;
      d->bounds = *cb;
      trim_drawn(d, sc);
      return true;
    }
    free(px);
  }
#endif
  if (!l) {
    *d = {};
    return false;
  }
  if (mono && !small_hinted) {
    // (fallback on allocation/target failure: straight on the target below)
    uint8_t *px = (uint8_t *)MB_TEXT_MALLOC((size_t)pw * ph * 4);
    if (px && draw_fine(l, sc, x0, y0, dx, pw, ph, grown_fine(cb, size, weight, sc), t, px)) {
      d->pw = pw;
      d->ph = ph;
      d->px = px;
      d->bounds = *cb;
      trim_drawn(d, sc);
      return true;
    }
    free(px);
  }
  target_ensure(t, sc);
  if (!t->rt) {
    *d = {};
    return true;
  }
  // Color glyphs, < 15 px/em at 125%+ DPI without text tuning (params_gray_small), or draw_fine OOM fallback
  // (params_gray).
  // Clip to the glyph's own bounds so Clear() does not wipe the entire 512x512 (1 MiB) WIC bitmap per glyph.
  FLOAT clip_w = (FLOAT)((pw < RT_SIZE ? pw + 1 : pw) / sc);
  FLOAT clip_h = (FLOAT)((ph < RT_SIZE ? ph + 1 : ph) / sc);
  t->rt->BeginDraw();
  t->rt->PushAxisAlignedClip(D2D1::RectF(0.0f, 0.0f, clip_w, clip_h), D2D1_ANTIALIAS_MODE_ALIASED);
  t->rt->Clear(mono ? D2D1::ColorF(1, 1, 1, 1) : D2D1::ColorF(0, 0, 0, 0));
  if (mono) {
    t->rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    t->rt->SetTextRenderingParams(small_hinted ? params_gray_small : params_gray);
  }
  t->rt->DrawTextLayout(D2D1::Point2F((FLOAT)(-x0 + dx), (FLOAT)-y0), l, mono ? t->black : t->white,
                        D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT | D2D1_DRAW_TEXT_OPTIONS_NO_SNAP);
  t->rt->PopAxisAlignedClip();
  t->rt->EndDraw();
  if (mono) {
    t->rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    t->rt->SetTextRenderingParams(params);
  }
  WICRect r = {0, 0, pw, ph};
  IWICBitmapLock *lock = NULL;
  if (SUCCEEDED(t->bitmap->Lock(&r, WICBitmapLockRead, &lock))) {
    UINT stride = 0, bytes = 0;
    BYTE *src = NULL;
    lock->GetStride(&stride);
    lock->GetDataPointer(&bytes, &src);
    uint8_t *px = (uint8_t *)MB_TEXT_MALLOC((size_t)pw * ph * 4);
    if (!px || !src) {
      // (memory out, or nothing to read: no picture, as where there is no target)
      free(px);
      lock->Release();
      *d = {};
      return true;
    }
    for (int y = 0; y < ph; y++) {
      const BYTE *s = src + (size_t)y * stride;
      uint8_t *o = px + (size_t)y * pw * 4;
      for (int x = 0; x < pw; x++, s += 4, o += 4) {
        o[0] = mono ? (uint8_t)(255 - s[2]) : s[2];
        o[1] = mono ? (uint8_t)(255 - s[1]) : s[1];
        o[2] = mono ? (uint8_t)(255 - s[0]) : s[0];
        o[3] = mono ? (uint8_t)((o[0] + o[1] + o[2] + 1) / 3) : s[3];
        // premultiplied: drawn in white, a mask's pixel has its colour equal to its alpha; an emoji's does not
        if (color == 1 && o[3] > 64 && (o[0] + 32 < o[3] || o[1] + 32 < o[3] || o[2] + 32 < o[3])) color = 2;
      }
    }
    lock->Release();
    d->pw = pw;
    d->ph = ph;
    d->px = px;
    d->bounds = *cb;
    trim_drawn(d, sc);
  }
  // a color font's glyph drawn in the text's colour (Segoe UI Emoji's flags are letters): a mask after all
  d->color = color == 2;
  return true;
}

// ---- drawing ahead: the glyphs a frame shaped (text.pion glyphs_ahead) and the remaining subpixel phases of any
// glyph first drawn on the main thread, drawn by threads of their own a phase at a time: each glyph's first at the
// phase its key says (where its line put it), every glyph's before the rest of any; the frames' thread waits only for
// the phase it asks for while a thread draws it, and draws one no thread has begun ----

#define SUB_COUNT 4
#define SUB_ALL 0x0F

// Horizontal quarter-pixel shift (in device pixels) encoded in bits 26..27 of a glyph key (text.pion glyph_col_sub: a
// half pixel is one phase, on the column to its right, never split between two):
// 0 -> 0.0, 1 -> +0.25, 2 -> -0.50, 3 -> -0.25.
static double sub_dx(int sub) {
  switch (sub) {
    case 1: return 0.25;
    case 2: return -0.50;
    case 3: return -0.25;
    default: return 0.0;
  }
}

// One glyph cluster asked to be drawn ahead: what it is drawn from (set before a thread has it, not changed after);
// under ahead_lock, by phase (bit `sub`), those asked and not begun (`want_mask`), those of them drawn before any other
// phase of any glyph (`first_mask`: the phase its line put it at, text.pion laid_ahead), those a thread draws now
// (`drawing_mask`), those drawn and not taken (`have_mask`, their pictures in `drawn`); whether the frames' thread let
// go of it (`dropped`: what is still drawn of it then is let go); and how many hold it (`refs`: the frames' thread
// while it keeps it, each place in a queue, each thread drawing it), freed by the last of them.
struct Ahead {
  int key;
  WCHAR *text;
  int len;
  IDWriteTextFormat *format;
  IDWriteTypography *typography;
  IDWriteFontFallback *font_fallback;  // (held: fallback_for_locked's as it was asked)
  double scale;
  double size;
  int weight;
  ClusterBounds bounds;
  uint8_t want_mask;
  uint8_t first_mask;
  uint8_t paint_mask;
  uint8_t drawing_mask;
  uint8_t skip_mask;
  uint8_t have_mask;
  // (under ahead_lock) of drawing_mask, the phases drawn by a thread at normal priority (ahead_paint, ahead_first):
  // what the frames' thread waits for a little (drawn_ahead) rather than draw again
  uint8_t normal_mask;
  int memo_epoch;  // (the epoch it was asked in: what is measured of it kept only in it, memo_put)
  bool dropped;
  int refs;
  int order_slot;
  Drawn drawn[SUB_COUNT];
};

// One queued slot for the ahead workers: carries the specific phase bit (1 << s) for ahead_paint / ahead_first
// (preserving exact dispatch order even when the same glyph appears multiple times at different phases), or 0 for ahead_rest.
struct AheadSlot {
  Ahead *a;
  uint8_t phase_bit;
};

// A queue of glyphs for the threads ahead, oldest first (under ahead_lock).
struct AheadQueue {
  AheadSlot *at;
  int head, n, cap;
};

// The most glyph clusters asked for or drawn ahead and not all placed yet (the oldest drawn let go past it).
#define AHEAD_MOST 2048
// During active frame_paint misses, workers look this many live items ahead of ahead_first's head so they neither
// collide in FIFO lockstep with the UI thread's head-scan nor jump over visible glyphs to offscreen tail items.
#define PAINT_LOOKAHEAD 8
// Optional flag bit set on phased keys dispatched by mid-paint block prewarm so the first missing block routes
// directly to ahead_paint and pauses ahead_rest even before glyph 0 triggers a foreground rasterize() miss.
static const int32_t MB_AHEAD_PAINT_BIT = (1 << 29);
static CRITICAL_SECTION ahead_lock;
static CONDITION_VARIABLE ahead_more;
// (with ahead_lock) told as any phase a thread drew is put down (ahead_finish_phase_ex) or dropped (ahead_begin_phase)
static CONDITION_VARIABLE ahead_done;
static int ahead_started;
// the threads drawing ahead (none: nothing waited for, drawn_ahead)
static int ahead_threads;
// The most the frames' thread waits, in all, in a frame (from one mb_text_flush_ahead to the next), for phases threads
// at normal priority are drawing (drawn_ahead): a glyph begun is done sooner than drawn again; past it, none waited for.
#define AHEAD_WAIT_FRAME_MS 1.5
#ifdef MB_WIN_TEXT_TEST
// (tests: the share made long, so a wait the test makes is never cut short by a busy machine's clock)
static double ahead_wait_frame_ms = AHEAD_WAIT_FRAME_MS;
#else
static constexpr double ahead_wait_frame_ms = AHEAD_WAIT_FRAME_MS;
#endif
static double ahead_waited_ms;
// (QueryPerformanceFrequency, asked once as the threads start)
static LARGE_INTEGER ahead_qpf;
#ifdef MB_WIN_TEXT_TEST
// (tests: the frames' thread's) what its glyphs came of: taken drawn ahead, drawn here, waited for (and found), drawn
// here though a thread was drawing it (skipped), and the ms waited
static struct {
  long taken, drawn, waited, waited_found, skipped;
  double wait_ms;
} text_stats;
#define MB_TEXT_STAT(x) (x)
#else
#define MB_TEXT_STAT(x) ((void)0)
#endif
// (under ahead_lock) true while the frames' thread is actively rasterizing misses in frame_paint: workers look ahead
// in ahead_first and pause ahead_rest until mb_text_flush_ahead runs at frame end / start.
static bool ahead_in_paint;
// (the frames' thread's mirror of ahead_in_paint, and deferred remaining-phase keys flushed in one batch at frame end)
static bool ahead_in_paint_local;
static int *fg_pending;
static int n_fg_pending, cap_fg_pending;
// (under ahead_lock) what the threads are to draw: mid-paint visible block batches (ahead_paint, dispatched in reverse
// block order by the UI layer so FIFO pops meet the UI thread in the middle), then layout-dispatched first phases
// (ahead_first), then remaining phases (ahead_rest, paused during active paint).
static AheadQueue ahead_paint, ahead_first, ahead_rest;
// (the frames' thread's) what was asked for and not placed yet, by key, and in the order asked
static Ahead **ahead_of;  // by key, the keys' room
static int ahead_of_cap;
static Ahead **ahead_order;
static int order_head, order_n, order_cap;

static void fg_pending_push(int key) {
  if (n_fg_pending == cap_fg_pending) {
    int cap = cap_fg_pending ? cap_fg_pending * 2 : 64;
    int *next = (int *)realloc(fg_pending, (size_t)cap * sizeof(int));
    if (!next) return;
    fg_pending = next;
    cap_fg_pending = cap;
  }
  fg_pending[n_fg_pending++] = key;
}

static void ahead_free(Ahead *a) {
  if (a->format) a->format->Release();
  if (a->typography) a->typography->Release();
  if (a->font_fallback) a->font_fallback->Release();
  free(a->text);
  for (int s = 0; s < SUB_COUNT; s++) free(a->drawn[s].px);
  free(a);
}

// `a` (with `phase_bit`: `1 << s` for ahead_paint / ahead_first, 0 for ahead_rest) put last in `q`, which holds it
// (under ahead_lock).
// false where there is no room for it (memory out): nothing held then, the phase drawn by the frames' thread as it asks
// for it (no thread having begun it).
static bool queue_push(AheadQueue *q, Ahead *a, uint8_t phase_bit = 0) {
  if (q->n + 1 > q->cap) {
    int cap = q->cap ? q->cap * 2 : 256;
    AheadSlot *next = (AheadSlot *)MB_TEXT_MALLOC((size_t)cap * sizeof *next);
    if (!next) return false;
    for (int j = 0; j < q->n; j++) next[j] = q->at[(q->head + j) % q->cap];
    free(q->at);
    q->at = next;
    q->head = 0;
    q->cap = cap;
  }
  AheadSlot s = {a, phase_bit};
  q->at[(q->head + q->n++) % q->cap] = s;
  a->refs++;
  return true;
}

// The first slot of `q`, taken out with its hold (under ahead_lock; `q` not empty).
static AheadSlot queue_pop(AheadQueue *q) {
  AheadSlot s = q->at[q->head];
  q->head = (q->head + 1) % q->cap;
  q->n--;
  return s;
}

// The slot at offset `off` from the head of `q` (0 <= off < q->n), taken out with its hold while preserving exact
// order of all remaining items (under ahead_lock; `q` not empty; for small bounded `off` <= PAINT_LOOKAHEAD).
static AheadSlot queue_pop_at(AheadQueue *q, int off) {
  if (off <= 0) return queue_pop(q);
  if (off >= q->n - 1) {
    q->n--;
    return q->at[(q->head + q->n) % q->cap];
  }
  AheadSlot s = q->at[(q->head + off) % q->cap];
  for (int i = off; i > 0; i--) {
    q->at[(q->head + i) % q->cap] = q->at[(q->head + i - 1) % q->cap];
  }
  q->head = (q->head + 1) % q->cap;
  q->n--;
  return s;
}

// A hold on `a` let go (under ahead_lock): whether it was the last, `a` to be freed (outside the lock).
static bool ahead_unref(Ahead *a) {
  return --a->refs == 0;
}

// (`fb`: the fallback it takes, fallback_for_locked's as it was asked; NULL: dw_init's)
static IDWriteTextLayout *layout_with(const WCHAR *s, int len, IDWriteTextFormat *f, IDWriteTypography *typo,
                                      IDWriteFontFallback *fb = NULL) {
  MB_TEXT_STAGE(layout);
  IDWriteTextLayout *l = NULL;
  if (FAILED(dw->CreateTextLayout(s, (UINT32)len, f, 1e6f, 1e6f, &l))) return NULL;
  IDWriteTextLayout2 *l2 = NULL;
  if (SUCCEEDED(l->QueryInterface(__uuidof(IDWriteTextLayout2), (void **)&l2))) {
    l2->SetFontFallback(fb ? fb : fallback);
    l2->Release();
  }
  if (typo) l->SetTypography(typo, {0, (UINT32)len});
  emoji_sequences(l, s, len);
  return l;
}

static bool ahead_begin_phase(Ahead *a, int s) {
  uint8_t bit = (uint8_t)(1 << s);
  EnterCriticalSection(&ahead_lock);
  bool drop_now = a->dropped || (a->skip_mask & bit) != 0;
  if (drop_now) {
    a->drawing_mask &= (uint8_t)~bit;
    a->normal_mask &= (uint8_t)~bit;
    a->skip_mask &= (uint8_t)~bit;
    WakeAllConditionVariable(&ahead_done);
  }
  LeaveCriticalSection(&ahead_lock);
  return !drop_now;
}

static void ahead_finish_phase_ex(Ahead *a, int s, bool built, Drawn d, bool unref, bool *free_out) {
  uint8_t bit = (uint8_t)(1 << s);
  EnterCriticalSection(&ahead_lock);
  a->drawing_mask &= (uint8_t)~bit;
  a->normal_mask &= (uint8_t)~bit;
  bool skipped = (a->skip_mask & bit) != 0;
  a->skip_mask &= (uint8_t)~bit;
  if (built && !a->dropped && !skipped) {
    if (d.bounds.valid && !a->bounds.valid) a->bounds = d.bounds;
    a->drawn[s] = d;
    a->have_mask |= bit;
  } else {
    free(d.px);
  }
  if (unref && free_out) *free_out = ahead_unref(a);
  WakeAllConditionVariable(&ahead_done);
  LeaveCriticalSection(&ahead_lock);
}

#ifdef MB_WIN_TEXT_TEST
// (tests: a thread's phase put down, its hold kept)
static void ahead_finish_phase(Ahead *a, int s, bool built, Drawn d) {
  ahead_finish_phase_ex(a, s, built, d, false, NULL);
}
#endif

// Claim the next work item under ahead_lock: ahead_paint first (exact phase_bit order), then ahead_first (FIFO outside
// paint, or PAINT_LOOKAHEAD live items ahead of head while frame_paint is active), then ahead_rest when not in paint.
// Returns true with *out_a / *out_claim / *out_prio set; returns false either with *out_free != NULL (caller must
// release lock, call ahead_free(*out_free), re-acquire lock and retry) or *out_free == NULL (no claimable work now).
static bool ahead_try_claim_locked(Ahead **out_a, uint8_t *out_claim, int *out_prio, Ahead **out_free) {
  *out_free = NULL;
  for (;;) {
    AheadSlot slot = {};
    uint8_t claim = 0;
    int prio = THREAD_PRIORITY_BELOW_NORMAL;
    if (ahead_paint.n > 0) {
      slot = queue_pop(&ahead_paint);
      claim = slot.a->dropped ? 0 : (uint8_t)(slot.a->want_mask & slot.a->paint_mask & slot.phase_bit);
      prio = THREAD_PRIORITY_NORMAL;
    } else if (ahead_first.n > 0) {
      if (ahead_in_paint) {
        while (ahead_first.n > 0) {
          AheadSlot h = ahead_first.at[ahead_first.head];
          if (h.a->dropped || (h.a->want_mask & h.a->first_mask & h.phase_bit) == 0) {
            queue_pop(&ahead_first);
            if (ahead_unref(h.a)) {
              *out_free = h.a;
              return false;
            }
            continue;
          }
          break;
        }
        if (ahead_first.n == 0) continue;
      }
      int off = (ahead_in_paint && ahead_first.n > PAINT_LOOKAHEAD) ? PAINT_LOOKAHEAD : 0;
      slot = queue_pop_at(&ahead_first, off);
      claim = slot.a->dropped ? 0 : (uint8_t)(slot.a->want_mask & slot.a->first_mask & slot.phase_bit);
      prio = THREAD_PRIORITY_NORMAL;
    } else if (!ahead_in_paint && ahead_rest.n > 0) {
      slot = queue_pop(&ahead_rest);
      claim = slot.a->dropped ? 0 : (uint8_t)(slot.a->want_mask & ~(slot.a->first_mask | slot.a->paint_mask));
      prio = THREAD_PRIORITY_BELOW_NORMAL;
    } else {
      return false;
    }
    if (claim) {
      slot.a->want_mask &= (uint8_t)~claim;
      slot.a->first_mask &= (uint8_t)~claim;
      slot.a->paint_mask &= (uint8_t)~claim;
      slot.a->drawing_mask |= claim;
      if (prio == THREAD_PRIORITY_NORMAL) slot.a->normal_mask |= claim;
      *out_a = slot.a;
      *out_claim = claim;
      *out_prio = prio;
      return true;
    }
    if (ahead_unref(slot.a)) {
      *out_free = slot.a;
      return false;
    }
  }
}

// The phases of `claim` of `a` (claimed under ahead_lock: ahead_try_claim_locked) drawn on this thread's target `t`,
// its hold on `a` let go after. Its measures and glyph taken from what is kept of its key (memo_get) where they are,
// else from its layout made here and kept for the frames' thread and other phases (memo_put).
static void ahead_draw_claimed(Ahead *a, uint8_t claim, Target *t) {
  EnterCriticalSection(&ahead_lock);
  ClusterBounds cb = a->bounds;
  LeaveCriticalSection(&ahead_lock);
  bool can = t->d2d && t->wic;
  RunMemo m = {};
  bool kept = can && memo_get(a->key, a->memo_epoch, &m);
  if (kept && !cb.valid) cb = m.cb;
  SoloRun solo = {};
  if (kept) {
    solo = m.solo;
    m.solo = {};
  }
  IDWriteTextLayout *l = NULL;
  // (no glyph kept to draw it from alone: its layout made and measured, what it is kept where nothing was; where it
  // could not be measured, nothing drawn or kept: the frames' thread draws it as it asks)
  bool measured = true;
  if (can && !solo.face) {
    l = layout_with(a->text, a->len, a->format, a->typography, a->font_fallback);
    if (l) {
      measured = measure_bounds(l, a->weight, &cb, kept ? NULL : &solo);
      if (measured && !kept) memo_put(a->key, a->memo_epoch, &cb, &solo);
    }
  }
  int last_s = -1;
  for (int s = 0; s < SUB_COUNT; s++) {
    if (claim & (1 << s)) last_s = s;
  }
  bool unreffed = false;
  bool free_it = false;
  for (int s = 0; s < SUB_COUNT; s++) {
    uint8_t bit = (uint8_t)(1 << s);
    if (!(claim & bit)) continue;
    if (!ahead_begin_phase(a, s)) continue;
    Drawn d = {};
    bool built = measured && (l != NULL || solo.face != NULL);
    if (built && !draw_cluster(l, &cb, a->scale, sub_dx(s) / a->scale, a->size, a->weight, t, &d, &solo)) {
      // (drawn alone it could not be: from its layout after all)
      if (!l) l = layout_with(a->text, a->len, a->format, a->typography, a->font_fallback);
      measured = l != NULL && measure_bounds(l, a->weight, &cb);
      solo_release(&solo);
      built = measured && draw_cluster(l, &cb, a->scale, sub_dx(s) / a->scale, a->size, a->weight, t, &d);
    }
    bool do_unref = (s == last_s);
    ahead_finish_phase_ex(a, s, built, d, do_unref, &free_it);
    if (do_unref) unreffed = true;
  }
  if (l) l->Release();
  solo_release(&solo);
  if (!unreffed) {
    EnterCriticalSection(&ahead_lock);
    free_it = ahead_unref(a);
    LeaveCriticalSection(&ahead_lock);
  }
  if (free_it) ahead_free(a);
}

// A thread drawing ahead (with a target of its own, on COM's multithreaded apartment): mid-paint visible block batches
// first (ahead_paint), then layout first phases (ahead_first: oldest outside paint, or PAINT_LOOKAHEAD live items
// ahead of head while frame_paint is actively rasterizing misses so workers avoid FIFO lockstep collisions without
// jumping over visible glyphs to offscreen tail items), else remaining phases (ahead_rest) when not in paint.
static DWORD WINAPI ahead_thread(void *) {
  CoInitializeEx(NULL, COINIT_MULTITHREADED);
  Target t = {};
  D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), NULL, (void **)&t.d2d);
  CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, __uuidof(IWICImagingFactory), (void **)&t.wic);
  int cur_prio = THREAD_PRIORITY_BELOW_NORMAL;
  for (;;) {
    EnterCriticalSection(&ahead_lock);
    Ahead *a = NULL;
    uint8_t claim = 0;
    int want_prio = THREAD_PRIORITY_BELOW_NORMAL;
    for (;;) {
      Ahead *to_free = NULL;
      if (ahead_try_claim_locked(&a, &claim, &want_prio, &to_free)) break;
      if (to_free) {
        LeaveCriticalSection(&ahead_lock);
        ahead_free(to_free);
        EnterCriticalSection(&ahead_lock);
        continue;
      }
      SleepConditionVariableCS(&ahead_more, &ahead_lock, INFINITE);
    }
    LeaveCriticalSection(&ahead_lock);
    if (want_prio != cur_prio) {
      if (SetThreadPriority(GetCurrentThread(), want_prio) != 0) cur_prio = want_prio;
    }
    ahead_draw_claimed(a, claim, &t);
  }
}

// (the frames' thread) its hold on `a` let go, and with it what is not begun of it: freed here when nothing else holds
// it, else by the last that does
static void ahead_drop(Ahead *a) {
  EnterCriticalSection(&ahead_lock);
  a->dropped = true;
  a->want_mask = 0;
  a->first_mask = 0;
  a->paint_mask = 0;
  bool free_it = ahead_unref(a);
  LeaveCriticalSection(&ahead_lock);
  if (free_it) ahead_free(a);
}

static void order_remove_front(void) {
  ahead_order[order_head] = NULL;
  order_head = (order_head + 1) % order_cap;
  order_n--;
}

static void order_clear_ptr(Ahead *a) {
  int slot = a->order_slot;
  if (slot >= 0 && slot < order_cap && ahead_order[slot] == a) {
    ahead_order[slot] = NULL;
  }
  a->order_slot = -1;
}

// Everything asked for let go: the faces or the scale changed, and what is drawn with them with it.
static void ahead_forget(void) {
  n_fg_pending = 0;
  if (cap_fg_pending > 1024) {
    free(fg_pending);
    fg_pending = NULL;
    cap_fg_pending = 0;
  }
  ahead_in_paint_local = false;
  bool wake_rest = false;
  if (ahead_started) {
    EnterCriticalSection(&ahead_lock);
    wake_rest = ahead_in_paint && ahead_rest.n > 0;
    ahead_in_paint = false;
    LeaveCriticalSection(&ahead_lock);
  }
  for (int i = 0, n = entries_n(); i < n; i++) entry_at(i)->subs_queued = 0;
  for (int i = 0; i < order_n; i++) {
    int slot = (order_head + i) % order_cap;
    Ahead *a = ahead_order[slot];
    ahead_order[slot] = NULL;
    if (!a) continue;
    a->order_slot = -1;
    if (a->key < ahead_of_cap) ahead_of[a->key] = NULL;
    ahead_drop(a);
  }
  order_n = order_head = 0;
  if (wake_rest) WakeAllConditionVariable(&ahead_more);
}

// The oldest asked, let go with what of it is not begun, unless a thread draws a phase of it now; false when not. What
// of it was drawn and never taken, or never drawn, may be asked again.
static bool drop_oldest_drawn(void) {
  while (order_n > 0 && !ahead_order[order_head]) order_remove_front();
  if (order_n == 0) return false;
  Ahead *a = ahead_order[order_head];
  EnterCriticalSection(&ahead_lock);
  bool idle = a->drawing_mask == 0;
  uint8_t left_mask = (uint8_t)(a->have_mask | a->want_mask);
  LeaveCriticalSection(&ahead_lock);
  if (!idle) return false;
  if (a->key >= 0 && a->key < entries_n()) entry_at(a->key)->subs_queued &= (uint8_t)~left_mask;
  ahead_of[a->key] = NULL;
  a->order_slot = -1;
  order_remove_front();
  ahead_drop(a);
  return true;
}

// What was drawn ahead of `key` at subpixel phase `sub` and the scale of now, taken (true, its picture in *d); false
// when it was not ready (asked and not begun: no longer asked; being drawn on a worker thread: waited for while a thread
// at normal priority draws it and the frame's share of waiting (AHEAD_WAIT_FRAME_MS) lasts, as it is done sooner than
// drawn again; else, or past it, marked skipped via skip_mask so the worker discards it and the frames' thread draws
// it at once).
static bool drawn_ahead(int key, int sub, Drawn *d) {
  MB_TEXT_STAGE(take);
  if (sub < 0 || sub >= SUB_COUNT) return false;
  Ahead *a = key < ahead_of_cap ? ahead_of[key] : NULL;
  if (!a) return false;
  uint8_t bit = (uint8_t)(1 << sub);
  bool ok = false;
  EnterCriticalSection(&ahead_lock);
  if ((a->drawing_mask & a->normal_mask & bit) && ahead_threads > 0 && !text_legacy &&
      ahead_waited_ms + 1.0 <= ahead_wait_frame_ms) {
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    MB_TEXT_STAT(text_stats.waited++);
    while ((a->drawing_mask & bit) && ahead_waited_ms < ahead_wait_frame_ms) {
      // (whole ms left, rounded down: under one, no more waited)
      DWORD left = (DWORD)(ahead_wait_frame_ms - ahead_waited_ms);
      if (left == 0) break;
      SleepConditionVariableCS(&ahead_done, &ahead_lock, left);
      QueryPerformanceCounter(&t1);
      double ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)ahead_qpf.QuadPart;
      ahead_waited_ms += ms;
      MB_TEXT_STAT(text_stats.wait_ms += ms);
      t0 = t1;
    }
    if (a->have_mask & bit) MB_TEXT_STAT(text_stats.waited_found++);
  }
  if (a->want_mask & bit) {
    // (left out of what the threads draw, which pass over it where nothing is left)
    a->want_mask &= (uint8_t)~bit;
    a->first_mask &= (uint8_t)~bit;
    a->paint_mask &= (uint8_t)~bit;
  } else if (a->drawing_mask & bit) {
    // (a worker thread is drawing this phase and is not waited for (any longer): mark skip_mask so the worker frees
    // its bitmap when done and draw here immediately)
    a->skip_mask |= bit;
    MB_TEXT_STAT(text_stats.skipped++);
  } else if ((a->have_mask & bit) && a->scale == text_scale) {
    *d = a->drawn[sub];
    a->drawn[sub] = {};
    a->have_mask &= (uint8_t)~bit;
    ok = true;
  }
  bool done = (a->want_mask | a->drawing_mask | a->have_mask) == 0 || a->scale != text_scale;
  LeaveCriticalSection(&ahead_lock);
  if (done) {
    ahead_of[key] = NULL;
    order_clear_ptr(a);
    ahead_drop(a);
  }
  return ok;
}

static void ahead_ensure_started(void) {
  if (ahead_started) return;
  ahead_started = 1;
  InitializeCriticalSection(&ahead_lock);
  InitializeConditionVariable(&ahead_more);
  InitializeConditionVariable(&ahead_done);
  QueryPerformanceFrequency(&ahead_qpf);
  ahead_in_paint = ahead_in_paint_local;
#ifndef MB_WIN_AHEAD_NO_THREADS
  // (a page's few hundred glyphs drawn in the time a frame or two takes, over the cores there are, the frames'
  // thread's left to it)
  SYSTEM_INFO si;
  GetSystemInfo(&si);
  int threads = (int)si.dwNumberOfProcessors - 1;
  threads = threads < 1 ? 1 : threads > 4 ? 4 : threads;
  for (int i = 0; i < threads; i++) {
    HANDLE h = CreateThread(NULL, 0, ahead_thread, NULL, 0, NULL);
    if (h) SetThreadPriority(h, THREAD_PRIORITY_BELOW_NORMAL), CloseHandle(h), ahead_threads++;
  }
#else
  (void)&ahead_thread;
#endif
}

// ahead_of with room for key `k` (false: memory out, the array as it was).
static bool ahead_of_room(int k) {
  if (ahead_of_cap > k) return true;
  int cap = entries_n() * 2;
  if (cap <= k) cap = (k + 1) * 2;
  Ahead **grown = (Ahead **)MB_TEXT_REALLOC(ahead_of, (size_t)cap * sizeof *ahead_of);
  if (!grown) return false;
  memset(grown + ahead_of_cap, 0, (size_t)(cap - ahead_of_cap) * sizeof *grown);
  ahead_of = grown;
  ahead_of_cap = cap;
  return true;
}

// Glyph `k` asked of the threads ahead at the phases of `mask`, those of `first` before any other phase of any glyph,
// where it is not asked already (and there is room): whether it was.
static bool ahead_enqueue_one(int k, uint8_t mask, uint8_t first, bool paint_prio = false) {
  if (k < 0 || k >= entries_n() || mask == 0) return false;
  ahead_ensure_started();
  if (!ahead_of_room(k)) return false;
  if (ahead_of[k]) return false;
  if (order_n >= AHEAD_MOST && !drop_oldest_drawn()) return false;
  if (order_n + 1 > order_cap) {
    int cap = order_cap ? order_cap * 2 : 256;
    Ahead **next = (Ahead **)calloc((size_t)cap, sizeof *next);
    if (!next) return false;
    for (int j = 0; j < order_n; j++) {
      Ahead *item = ahead_order[(order_head + j) % order_cap];
      next[j] = item;
      if (item) item->order_slot = j;
    }
    free(ahead_order);
    ahead_order = next;
    order_head = 0;
    order_cap = cap;
  }
  glyph_entry *e = entry_at(k);
  // (memory out, or no format: not asked, drawn by the frames' thread as it is needed)
  IDWriteTextFormat *format = format_for(e->size, e->weight, e->style);
  if (!format) return false;
  Ahead *a = (Ahead *)MB_TEXT_CALLOC(1, sizeof(Ahead));
  if (!a) return false;
  a->text = (WCHAR *)MB_TEXT_MALLOC(sizeof(WCHAR) * (e->len ? e->len : 1));
  if (!a->text) {
    free(a);
    return false;
  }
  e->subs_queued |= mask;
  a->key = k;
  a->len = e->len;
  memcpy(a->text, entry_text(e), sizeof(WCHAR) * e->len);
  a->format = format;
  a->format->AddRef();
  a->typography = typography_for(e->style);
  if (a->typography) a->typography->AddRef();
  a->font_fallback = fallback_for_locked(e->style);
  a->scale = text_scale;
  a->size = e->size;
  a->weight = e->weight;
  a->bounds = e->bounds;
  a->memo_epoch = memo_epoch;
  uint8_t prio = (uint8_t)(first & mask);
  a->want_mask = mask;
  a->paint_mask = paint_prio ? prio : 0;
  a->first_mask = paint_prio ? 0 : prio;
  // (the frames' thread's hold, till it lets go of it)
  a->refs = 1;
  a->order_slot = -1;
  ahead_of[k] = a;
  int slot = (order_head + order_n++) % order_cap;
  ahead_order[slot] = a;
  a->order_slot = slot;
  AheadQueue *first_q = paint_prio ? &ahead_paint : &ahead_first;
  uint8_t q_mask = paint_prio ? a->paint_mask : a->first_mask;
  EnterCriticalSection(&ahead_lock);
  for (int s = 0; s < SUB_COUNT; s++) {
    uint8_t bit = (uint8_t)(1 << s);
    if (q_mask & bit) queue_push(first_q, a, bit);
  }
  if (a->want_mask & ~(a->first_mask | a->paint_mask)) queue_push(&ahead_rest, a, 0);
  LeaveCriticalSection(&ahead_lock);
  return true;
}

// Glyph `k` asked of the threads ahead at `mask` (with `first` prioritized): adds phases to an existing Ahead if one is
// already tracked for `k`, else creates a new one.
static bool ahead_enqueue_phases(int k, uint8_t mask, uint8_t first, bool paint_prio = false) {
  if (k < 0 || k >= entries_n() || mask == 0) return false;
  ahead_ensure_started();
  if (!ahead_of_room(k)) return false;
  Ahead *a = ahead_of[k];
  if (a) {
    bool queued = false;
    EnterCriticalSection(&ahead_lock);
    if (!a->dropped && a->scale == text_scale) {
      uint8_t unskip = (uint8_t)(mask & a->drawing_mask & a->skip_mask);
      if (unskip) {
        a->skip_mask &= (uint8_t)~unskip;
      }
      uint8_t add = (uint8_t)(mask & ~(a->want_mask | a->drawing_mask | a->have_mask));
      if (paint_prio) {
        if (add) {
          a->want_mask |= add;
          entry_at(k)->subs_queued |= add;
          uint8_t add_paint = (uint8_t)(first & add);
          if (add_paint) {
            a->paint_mask |= add_paint;
            for (int s = 0; s < SUB_COUNT; s++) {
              uint8_t bit = (uint8_t)(1 << s);
              if (add_paint & bit) queue_push(&ahead_paint, a, bit);
            }
          }
          if (add & ~add_paint) queue_push(&ahead_rest, a, 0);
          queued = true;
        }
        uint8_t promote_paint = (uint8_t)(first & a->want_mask & ~a->paint_mask);
        if (promote_paint) {
          a->paint_mask |= promote_paint;
          a->first_mask &= (uint8_t)~promote_paint;
          for (int s = 0; s < SUB_COUNT; s++) {
            uint8_t bit = (uint8_t)(1 << s);
            if (promote_paint & bit) queue_push(&ahead_paint, a, bit);
          }
          queued = true;
        }
      } else {
        if (add) {
          a->want_mask |= add;
          entry_at(k)->subs_queued |= add;
          uint8_t add_first = (uint8_t)(first & add);
          if (add_first) {
            a->first_mask |= add_first;
            for (int s = 0; s < SUB_COUNT; s++) {
              uint8_t bit = (uint8_t)(1 << s);
              if (add_first & bit) queue_push(&ahead_first, a, bit);
            }
          }
          if (add & ~add_first) queue_push(&ahead_rest, a, 0);
          queued = true;
        }
        uint8_t promote_first = (uint8_t)(first & a->want_mask & ~(a->first_mask | a->paint_mask));
        if (promote_first) {
          a->first_mask |= promote_first;
          for (int s = 0; s < SUB_COUNT; s++) {
            uint8_t bit = (uint8_t)(1 << s);
            if (promote_first & bit) queue_push(&ahead_first, a, bit);
          }
          queued = true;
        }
      }
    }
    LeaveCriticalSection(&ahead_lock);
    return queued;
  }
  return ahead_enqueue_one(k, mask, first, paint_prio);
}

// The glyphs of keys[0..n) (each with the phase to draw first: bits 26..27, where its line put it) to draw ahead at
// that phase alone on first sight; the remaining phases are queued into ahead_rest only once the same glyph is actually
// requested at a second distinct phase (horizontal subpixel motion).
extern "C" void mb_host_glyphs_ahead(int32_t *keys, int32_t n) {
  if (n <= 0 || !dw_made()) return;
  if (!ahead_in_paint_local) {
    for (int32_t i = 0; i < n; i++) {
      if (keys[i] >= 0 && (keys[i] & MB_AHEAD_PAINT_BIT) != 0) {
        ahead_in_paint_local = true;
        if (ahead_started) {
          EnterCriticalSection(&ahead_lock);
          ahead_in_paint = true;
          LeaveCriticalSection(&ahead_lock);
        }
        break;
      }
    }
  }
  int asked = 0;
  for (int32_t i = 0; i < n; i++) {
    if (keys[i] < 0) continue;
    bool paint_prio = ahead_in_paint_local || ((keys[i] & MB_AHEAD_PAINT_BIT) != 0);
    int k = keys[i] & 0x03FFFFFF;
    int sub = (keys[i] >> 26) & 3;
    if (k >= entries_n()) continue;
    uint8_t bit = (uint8_t)(1 << sub);
    uint8_t prev = entry_at(k)->subs_queued;
    bool moved = prev != 0 && (prev & bit) == 0;
    uint8_t want = moved ? (uint8_t)(SUB_ALL & ~prev) : bit;
    if (ahead_enqueue_phases(k, want, bit, paint_prio)) asked++;
  }
  if (asked) WakeAllConditionVariable(&ahead_more);
}

// Flush deferred remaining-phase prewarm keys recorded during foreground rasterize() misses and resume ahead_rest
// once frame_paint completes (called at the start of mb_render_present_opts).
extern "C" void mb_text_flush_ahead(void) {
  ahead_waited_ms = 0;
  int asked = 0;
  if (n_fg_pending > 0 && dw_made()) {
    for (int i = 0; i < n_fg_pending; i++) {
      int k = fg_pending[i];
      if (k < 0 || k >= entries_n()) continue;
      uint8_t rem = (uint8_t)(SUB_ALL & ~entry_at(k)->subs_queued);
      if (rem && ahead_enqueue_phases(k, rem, 0)) asked++;
    }
    n_fg_pending = 0;
  } else {
    n_fg_pending = 0;
  }
  bool wake_rest = false;
  if (ahead_in_paint_local) {
    ahead_in_paint_local = false;
    if (ahead_started) {
      EnterCriticalSection(&ahead_lock);
      ahead_in_paint = false;
      wake_rest = (ahead_rest.n > 0);
      LeaveCriticalSection(&ahead_lock);
    }
  }
  if (asked > 0 || wake_rest) WakeAllConditionVariable(&ahead_more);
}

// Glyph `full_key` drawn in white, a pixel round its bounds: its box (in its entry) and its picture, held for
// mb_host_glyph_put (where it goes in the atlas is managed by hostapi). From what was drawn ahead of it
// when ready, else drawn here using cached cluster bounds and layout; remaining subpixel phases are deferred into
// fg_pending and flushed once per frame by mb_text_flush_ahead so workers do not contend on ahead_rest mid-paint.
static void rasterize(int full_key) {
  int key = full_key & 0x03FFFFFF;
  int sub = (full_key >> 26) & 7;
  if (sub >= SUB_COUNT) sub = 0;
  free(held_px);
  held_px = NULL;
  held_key = -1;
  entry_at(key)->w = entry_at(key)->h = 0;
  Drawn d = {};
  uint8_t bit = (uint8_t)(1 << sub);
  glyph_entry *e = entry_at(key);
  bool moved = e->subs_queued != 0 && (e->subs_queued & bit) == 0;
  if (!drawn_ahead(key, sub, &d)) {
    MB_TEXT_STAT(text_stats.drawn++);
    if (!ahead_in_paint_local) {
      ahead_in_paint_local = true;
      if (ahead_started) {
        EnterCriticalSection(&ahead_lock);
        ahead_in_paint = true;
        LeaveCriticalSection(&ahead_lock);
      }
    }
    // (its measures and glyph as kept by whichever thread measured it, drawn from the glyph alone: no layout; else its
    // layout, measured and kept)
    RunMemo m = {};
    bool kept = memo_get(key, memo_epoch, &m);
    if (kept && !e->bounds.valid) e->bounds = m.cb;
    bool done = kept && m.solo.face &&
                draw_cluster(NULL, &e->bounds, text_scale, sub_dx(sub) / text_scale, e->size, e->weight, &main_target,
                             &d, &m.solo);
    solo_release(&m.solo);
    if (!done) {
      // (no layout to draw it from: nothing drawn, an empty glyph)
      IDWriteTextLayout *l = main_layout_for(key);
      if (l) {
        // (kept and drawn from its layout: not one glyph, nothing to look for)
        SoloRun solo = {};
        if (measure_bounds(l, e->weight, &e->bounds, kept ? NULL : &solo)) {
          if (!kept) memo_put(key, memo_epoch, &e->bounds, &solo);
          if (!draw_cluster(l, &e->bounds, text_scale, sub_dx(sub) / text_scale, e->size, e->weight, &main_target,
                            &d, &solo))
            put_refused();
        } else {
          // Not measured: leave the glyph unplaced and request one retry via put_refused (backing off if the retry
          // also fails, until a real atlas rearm or bounded backoff deadline).
          put_refused();
        }
        solo_release(&solo);
      }
    }
  } else {
    MB_TEXT_STAT(text_stats.taken++);
    if (!e->bounds.valid && d.bounds.valid) e->bounds = d.bounds;
  }
  e->subs_queued |= bit;
  if (moved) {
    uint8_t rem = (uint8_t)(SUB_ALL & ~e->subs_queued);
    if (rem) fg_pending_push(key);
  }
  if (d.px) {
    held_key = full_key;
    held_w = d.pw;
    held_h = d.ph;
    held_px = d.px;
  }
  e->w = d.w;
  e->h = d.h;
  e->ox = d.ox;
  e->oy = d.oy;
  e->color = d.color;
}

extern "C" void mb_host_glyph(int32_t key, double *out) {
  // (the frames' thread's factories and target made: a key may have been made off it, mb_host_shape_detached, before
  // this thread shaped anything)
  init();
  int base_key = key >= 0 ? (key & 0x03FFFFFF) : key;
  if (base_key < 0 || base_key >= entries_n()) {
    for (int i = 0; i < 7; i++) out[i] = 0;
    return;
  }
  rasterize(key);
  glyph_entry *e = entry_at(base_key);
  out[0] = 0;
  out[1] = 0;
  out[2] = e->w;
  out[3] = e->h;
  out[4] = e->ox;
  out[5] = e->oy;
  out[6] = e->color;
}

// The glyph drawn last put in the atlas, its top left at x, y.
extern "C" void mb_host_glyph_put(int32_t key, int32_t x, int32_t y) {
  if (key != held_key || !held_px) return;
  // (refused: what the app placed there holds nothing; the generation moved on, so every glyph is drawn and put again
  // as the next frame begins, this one with them, not left drawn from an empty place)
  if (!mb_atlas_upload(x, y, held_w, held_h, held_px)) put_refused();
  free(held_px);
  held_px = NULL;
  held_key = -1;
}

// The picture of the glyph drawn last, as mb_host_glyph_put would put it, copied out (RGBA, a mask's colour its
// cover): what words' halo is blurred from (packages/ui/src/halo.pion). 1 when given.
extern "C" int32_t mb_host_glyph_picture(int32_t key, moonbit_bytes_t out) {
  if (key != held_key || !held_px) return 0;
  size_t n = (size_t)held_w * held_h * 4;
  if ((size_t)Moonbit_array_length(out) < n) return 0;
  memcpy(out, held_px, n);
  return 1;
}

// Cover made by the app (a halo: a byte a pixel, A8) put in the atlas, its top left at x, y (y down the pages, as a
// glyph's), as a glyph's mask is: each pixel's colour its cover (the atlas is RGBA here). 1 when put; 0, nothing put,
// where it is outside the pages the atlas has, its bytes are short, there is no memory to expand it or the atlas
// refused it (no atlas or device: made anew, or not yet), the app asking again (halo.pion).
extern "C" int32_t mb_host_atlas_put(int32_t x, int32_t y, int32_t w, int32_t h, moonbit_bytes_t px) {
  // multi-page atlas bounds check
  if (!mb_atlas_fits(x, y, w, h)) return 0;
  size_t n = (size_t)w * h;
  if ((size_t)Moonbit_array_length(px) < n) return 0;
  uint8_t *rgba = (uint8_t *)malloc(n * 4);
  if (!rgba) return 0;
  for (size_t i = 0; i < n; i++) rgba[i * 4] = rgba[i * 4 + 1] = rgba[i * 4 + 2] = rgba[i * 4 + 3] = px[i];
  int put = mb_atlas_upload(x, y, w, h, rgba);
  free(rgba);
  return put ? 1 : 0;
}

// ---------------------------------------------------------------------------
// The platform's own drawing of a line (textref_native.pion, for src/textdiff): DirectWrite's text layout with its
// default features (ligatures as any app has them) and the fonts above, drawn by Direct2D into a WIC bitmap with the
// rasterizer settings above, at the places Invar draws the same words.

static IWICBitmap *ref_bmp;
static ID2D1RenderTarget *ref_rt;
static ID2D1SolidColorBrush *ref_brush;
static int ref_w, ref_h;

static void ref_path(moonbit_string_t name, WCHAR *out, size_t cap) {
  const WCHAR *dir = invar_wgetenv(L"INVAR_SHOT_DIR");
  int n = Moonbit_array_length(name);
  _snwprintf(out, cap, L"%ls\\%.*ls.png", dir ? dir : L".", n, (const WCHAR *)name);
}

static void ref_release(void) {
  if (ref_brush) ref_brush->Release();
  if (ref_rt) ref_rt->Release();
  if (ref_bmp) ref_bmp->Release();
  ref_brush = NULL;
  ref_rt = NULL;
  ref_bmp = NULL;
}

static D2D1_COLOR_F rgb(int c) {
  return D2D1::ColorF(((c >> 16) & 255) / 255.0f, ((c >> 8) & 255) / 255.0f, (c & 255) / 255.0f, 1);
}

extern "C" void mb_host_ref_begin(double w, double h, double scale, int32_t bg) {
  init();
  ref_release();
  if (!dw_made() || !wic || !d2d) return;
  ref_w = (int)floor(w * scale + 0.5);
  ref_h = (int)floor(h * scale + 0.5);
  wic->CreateBitmap(ref_w, ref_h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnDemand, &ref_bmp);
  float dpi = (float)(96.0 * scale);
  D2D1_RENDER_TARGET_PROPERTIES p = D2D1::RenderTargetProperties(
      D2D1_RENDER_TARGET_TYPE_SOFTWARE,
      D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpi, dpi);
  d2d->CreateWicBitmapRenderTarget(ref_bmp, &p, &ref_rt);
  ref_rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
  ref_rt->SetTextRenderingParams(params_gray);
  ref_rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1), &ref_brush);
  ref_rt->BeginDraw();
  ref_rt->Clear(rgb(bg));
}

extern "C" void mb_host_ref_text(moonbit_string_t text, double size, int32_t weight, int32_t style, double x,
                                 double base, int32_t color, double *out) {
  for (int i = 0; i < 5; i++) out[i] = 0;
  if (!ref_rt) return;
  int len = Moonbit_array_length(text);
  IDWriteTextLayout *l = NULL;
  IDWriteTextFormat *f = format_for(size, weight, style);
  if (!f || FAILED(dw->CreateTextLayout((const WCHAR *)text, (UINT32)len, f, 1e6f, 1e6f, &l)) || !l) return;
  IDWriteTextLayout2 *l2 = NULL;
  if (SUCCEEDED(l->QueryInterface(__uuidof(IDWriteTextLayout2), (void **)&l2))) {
    IDWriteFontFallback *fb = fallback_for_locked(style);
    l2->SetFontFallback(fb);
    if (fb) fb->Release();
    l2->Release();
  }
  set_style_features(l, len, style);
  emoji_sequences(l, (const WCHAR *)text, len);
  double baseline = 0;
  DWRITE_TEXT_METRICS tm = {};
  if (!first_line_baseline(l, &baseline) || FAILED(l->GetMetrics(&tm))) {
    l->Release();
    return;
  }
  ref_brush->SetColor(rgb(color));
  ref_rt->DrawTextLayout(D2D1::Point2F((FLOAT)x, (FLOAT)(base - baseline)), l, ref_brush,
                         D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT | D2D1_DRAW_TEXT_OPTIONS_NO_SNAP);
  out[0] = tm.widthIncludingTrailingWhitespace;
  l->Release();
}

extern "C" int32_t mb_host_ref_end(moonbit_string_t name) {
  if (!ref_rt) return 0;
  ref_rt->EndDraw();
  WCHAR path[1024];
  ref_path(name, path, 1024);
  int ok = 0;
  WICRect r = {0, 0, ref_w, ref_h};
  IWICBitmapLock *lock = NULL;
  IWICStream *stream = NULL;
  IWICBitmapEncoder *enc = NULL;
  IWICBitmapFrameEncode *frame = NULL;
  if (SUCCEEDED(ref_bmp->Lock(&r, WICBitmapLockRead, &lock))) {
    UINT stride = 0, bytes = 0;
    BYTE *px = NULL;
    lock->GetStride(&stride);
    lock->GetDataPointer(&bytes, &px);
    // the ground is opaque: premultiplied or not, the same bytes
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    if (SUCCEEDED(wic->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename(path, GENERIC_WRITE)) &&
        SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, NULL, &enc)) &&
        SUCCEEDED(enc->Initialize(stream, WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&frame, NULL)) &&
        SUCCEEDED(frame->Initialize(NULL)) && SUCCEEDED(frame->SetSize((UINT)ref_w, (UINT)ref_h)) &&
        SUCCEEDED(frame->SetPixelFormat(&fmt)))
      ok = SUCCEEDED(frame->WritePixels((UINT)ref_h, stride, stride * ref_h, px)) && SUCCEEDED(frame->Commit()) &&
           SUCCEEDED(enc->Commit());
    lock->Release();
  }
  if (frame) frame->Release();
  if (enc) enc->Release();
  if (stream) stream->Release();
  ref_release();
  return ok;
}

extern "C" int32_t mb_host_ref_frame(moonbit_string_t name) {
  WCHAR path[1024];
  ref_path(name, path, 1024);
  return mb_render_snapshot(path);
}


// ---- text shaped off the frames' thread (hostapi::shape_detached: a ui::Worker's, ui::RichPrewarmer) ----

// A thread's own formats let go of (it then has none)
static void ctx_formats_free(ShapeCtx *c) {
  for (int i = 0; i < c->n_fmts; i++) {
    c->fmts[i].f->Release();
    if (c->fmts[i].typo) c->fmts[i].typo->Release();
    if (c->fmts[i].fb) c->fmts[i].fb->Release();
  }
  c->n_fmts = 0;
  c->next_fmt = 0;
}

// The text format, typography and face generation of this size, weight and style for the thread of `c`, the faces as
// they are under `g`: its own where it made one, else made (what it needs of the faces copied under key_lock, where `g`
// is checked, the typography made there where none is yet; DirectWrite's format made outside it, as format_for makes
// the frames' thread's) and kept, the oldest let go past CTX_FORMATS. NULL where `g` no longer holds or DirectWrite
// makes none.
static const CtxFormat *ctx_format(ShapeCtx *c, const shape_guard *g, double size, int weight, int style) {
  for (int i = 0; i < c->n_fmts; i++) {
    const CtxFormat *have = &c->fmts[i];
    if (have->size == size && have->weight == weight && have->style == style) return have;
  }
  WCHAR family[128];
  AcquireSRWLockExclusive(&key_lock);
  if (!guard_holds(g)) {
    ReleaseSRWLockExclusive(&key_lock);
    return NULL;
  }
  int face = face_id(style);
  memcpy(family, faces[face].family, sizeof family);
  bool system = faces[face].system;
  IDWriteFontCollection1 *fc = faces[face].fc;
  if (fc) fc->AddRef();
  bool need_typo = false;
  IDWriteTypography *typo = NULL;
  if (face > 0 && faces[face].feat_set) {
    typo = custom_typography_locked(face, style, faces[face].no_lig, &need_typo);
  } else {
    int kind = typography_kind(style, face, faces[face].no_lig);
    need_typo = kind != 0;
    typo = kind ? typography_locked(kind) : NULL;
  }
  if (typo) typo->AddRef();
  int fg = face_gen[face];
  IDWriteFontFallback *fb = fallback_for_locked(style);
  ReleaseSRWLockExclusive(&key_lock);
  IDWriteTextFormat *f = (!need_typo || typo) ? format_make(size, weight, style, face, family, system, fc) : NULL;
  if (fc) fc->Release();
  if (!f) {
    if (typo) typo->Release();
    if (fb) fb->Release();
    return NULL;
  }
  CtxFormat *slot;
  if (c->n_fmts < CTX_FORMATS) {
    slot = &c->fmts[c->n_fmts++];
  } else {
    slot = &c->fmts[c->next_fmt];
    c->next_fmt = (c->next_fmt + 1) % CTX_FORMATS;
    slot->f->Release();
    if (slot->typo) slot->typo->Release();
    if (slot->fb) slot->fb->Release();
  }
  slot->size = size;
  slot->weight = weight;
  slot->style = style;
  slot->f = f;
  slot->typo = typo;
  slot->fb = fb;
  slot->fg = fg;
  return slot;
}

// (a thread's own) the clusters' metrics of layout `l` in c->cm, `*out_n` of them: false where there is no memory
static bool ctx_cluster_metrics(ShapeCtx *c, IDWriteTextLayout *l, UINT32 *out_n) {
  UINT32 n = 0;
  HRESULT hr = l->GetClusterMetrics(c->cm, c->cm_cap, &n);
  if (hr == E_NOT_SUFFICIENT_BUFFER) {
    UINT32 cap = n < 32 ? 64 : n * 2;
    DWRITE_CLUSTER_METRICS *grown =
        (DWRITE_CLUSTER_METRICS *)MB_TEXT_REALLOC(c->cm, (size_t)cap * sizeof(DWRITE_CLUSTER_METRICS));
    if (!grown) return false;
    c->cm = grown;
    c->cm_cap = cap;
    hr = l->GetClusterMetrics(c->cm, c->cm_cap, &n);
  }
  if (FAILED(hr)) return false;
  *out_n = n;
  return true;
}

// What a thread shaping off the frames' one works a mark's ink out by (detached_ink): its guard, its format.
struct DetachedInk {
  const shape_guard *g;
  IDWriteTextFormat *f;
  IDWriteTypography *typo;
  IDWriteFontFallback *fb;
};

// (ink_of_fn, off the frames' thread) glyph `key`'s ink across: its entry's where it is known (read under key_lock),
// else worked out from character `ch` alone in the thread's own format (the layout punct_ink's is, so the same
// figures) and kept in the entry under key_lock where no thread kept it meanwhile. -1 where the guard no longer
// holds (its entry may be let go of) or there is no layout or figures.
static int detached_ink(void *arg, int key, WCHAR ch, double *ink_l, double *ink_r) {
  const DetachedInk *d = (const DetachedInk *)arg;
  AcquireSRWLockShared(&key_lock);
  bool holds = guard_holds(d->g);
  glyph_entry *e = holds ? entry_at(key) : NULL;
  bool known = holds && e->ink_known != 0;
  if (known) {
    *ink_l = e->ink_l;
    *ink_r = e->ink_r;
  }
  ReleaseSRWLockShared(&key_lock);
  if (!holds) return -1;
  if (known) return 1;
  IDWriteTextLayout *l = layout_with(&ch, 1, d->f, d->typo, d->fb);
  double il = 0, ir = 0;
  bool measured = layout_ink(l, &il, &ir);
  if (l) l->Release();
  // (no figures: given up, the frames' thread perhaps having them or leaving the pair as it is)
  if (!measured) return -1;
  AcquireSRWLockExclusive(&key_lock);
  holds = guard_holds(d->g);
  if (holds) {
    if (!e->ink_known) {
      e->ink_l = il;
      e->ink_r = ir;
      InterlockedExchange(&e->ink_known, 1);
    }
    *ink_l = e->ink_l;
    *ink_r = e->ink_r;
  }
  ReleaseSRWLockExclusive(&key_lock);
  return holds ? 1 : -1;
}

// The clusters of `s` (`len` units) at this size, weight and style, as mb_host_shape gives them (its own way through
// DirectWrite's whole layout: its quicker ways give the same to the bit), at most `cap` of them in `out`, keyed for the
// thread of `c` under its guard in the format of `cf`; full-width marks two in a row set solid as there. -1 where a key
// or a mark's ink asked under the guard found it no longer held (c->aborted), there was no room for a key or no memory.
static int32_t shape_detached_ctx(ShapeCtx *c, const CtxFormat *cf, const WCHAR *s, int32_t len, double size,
                                  int weight, int style, double *out, int32_t cap) {
  IDWriteTextLayout *l = layout_with(s, len, cf->f, cf->typo, cf->fb);
  if (!l) return -1;
  UINT32 n = 0;
  bool measured = ctx_cluster_metrics(c, l, &n);
  l->Release();
  if (!measured) return -1;
  int punct_n = 0;
  for (int32_t i = 0; i < len; i++) punct_n += punct_kind(s[i]) != 0 ? 1 : 0;
  int32_t k = 0, pos = 0;
  for (UINT32 i = 0; i < n && k < cap; i++) {
    int clen = (int)c->cm[i].length;
    WCHAR ch = s[pos];
    double adv = c->cm[i].width;
    int key;
    if (ch == '\n' || c->cm[i].isNewline) {
      adv = 0;
      key = -1;
    } else if (ch == ' ' || ch == '\t') {
      key = -1;
    } else {
      key = intern_key(c, s + pos, clen, size, weight, style, cf->fg);
      if (key < 0) {
        c->aborted = 1;
        return -1;
      }
    }
    out[k * 4] = pos;
    out[k * 4 + 1] = clen;
    out[k * 4 + 2] = adv < 0 ? 0 : adv;
    out[k * 4 + 3] = key;
    k++;
    pos += clen;
  }
  if (punct_n >= 2) {
    DetachedInk d = {c->guard, cf->f, cf->typo, cf->fb};
    if (!punct_solid_by(s, size, out, k, detached_ink, &d)) {
      c->aborted = 1;
      return -1;
    }
  }
  return k;
}

static void shape_ctx_free(ShapeCtx *c) {
  ctx_formats_free(c);
  free(c->cm);
  local_free(c);
  memset(c, 0, sizeof *c);
}

// Each thread's own (shape_ctx_mine), let go of as the thread ends (a fiber-local slot's callback).
static DWORD shape_ctx_slot = FLS_OUT_OF_INDEXES;
static INIT_ONCE shape_ctx_once = INIT_ONCE_STATIC_INIT;
static std::atomic<int> shape_ctx_live;  // (made and not let go of yet: a test's count)

static VOID NTAPI shape_ctx_end(PVOID p) {
  ShapeCtx *c = (ShapeCtx *)p;
  if (!c) return;
  shape_ctx_free(c);
  free(c);
  shape_ctx_live.fetch_sub(1, std::memory_order_relaxed);
}

static BOOL CALLBACK shape_ctx_make_slot(PINIT_ONCE, PVOID, PVOID *) {
  shape_ctx_slot = FlsAlloc(shape_ctx_end);
  return TRUE;
}

// This thread's own, made as it first shapes; NULL where there is no memory for it.
static ShapeCtx *shape_ctx_mine(void) {
  InitOnceExecuteOnce(&shape_ctx_once, shape_ctx_make_slot, NULL, NULL);
  if (shape_ctx_slot == FLS_OUT_OF_INDEXES) return NULL;
  ShapeCtx *c = (ShapeCtx *)FlsGetValue(shape_ctx_slot);
  if (c) return c;
  c = (ShapeCtx *)MB_TEXT_CALLOC(1, sizeof *c);
  if (!c) return NULL;
  // (none shaped yet: emptied, nothing in it, as it first begins)
  c->cached_face_epoch = -1;
  c->cached_sweep_epoch = -1;
  if (!FlsSetValue(shape_ctx_slot, c)) {
    free(c);
    return NULL;
  }
  shape_ctx_live.fetch_add(1, std::memory_order_relaxed);
  return c;
}

// Whether text can be shaped off the UI thread (@hostapi.shape_detached_able).
extern "C" int32_t mb_host_shape_detached_able(void) { return 1; }

// Text shaped on any thread but the frames' one (@hostapi.shape_detached), as mb_host_shape shapes it there (the same
// steps in this thread's own format and scratch, keyed in the shared table): its clusters (start, length, advance, key)
// in `out`, `out_cap` doubles (at most out_cap / 4 clusters); 0 for no text; -1 where `out` holds no cluster, or the
// glyphs' generation is not `expected_gen` as it begins, or the faces, the keys or the generation moved on before it
// ended (no key of the faces or table it began with is put in a table the frames' thread made since), or there was no
// memory or room for a key.
extern "C" int32_t mb_host_shape_detached(moonbit_string_t text, double size, int32_t weight, int32_t style, double *out,
                                          int32_t out_cap, int32_t expected_gen) {
  if (!out || out_cap < 4) return -1;
  int32_t len = text ? Moonbit_array_length(text) : 0;
  if (len <= 0) return 0;
  if (!init_once()) return -1;
  shape_guard g;
  g.gen = published_gen.load(std::memory_order_acquire);
  g.face_epoch = face_epoch.load(std::memory_order_acquire);
  g.sweep_epoch = sweep_epoch.load(std::memory_order_acquire);
  if (g.gen != expected_gen) return -1;
  ShapeCtx *c = shape_ctx_mine();
  if (!c) return -1;
  // (its formats made with faces since changed, its keys found in a table since let go of: none kept)
  if (c->cached_face_epoch != g.face_epoch) {
    ctx_formats_free(c);
    local_clear(c);
    c->cached_face_epoch = g.face_epoch;
  }
  if (c->cached_sweep_epoch != g.sweep_epoch) {
    local_clear(c);
    c->cached_sweep_epoch = g.sweep_epoch;
  }
  const CtxFormat *cf = ctx_format(c, &g, size, weight, style);
  if (!cf) return -1;
  c->guard = &g;
  c->aborted = 0;
  int32_t k = shape_detached_ctx(c, cf, (const WCHAR *)text, len, size, weight, style, out, out_cap / 4);
  c->guard = NULL;
  if (k < 0 || c->aborted) {
    c->aborted = 0;
    return -1;
  }
  return guard_holds(&g) ? k : -1;
}

// The layout supplies the selected fallback faces, actual glyph advances, offsets and UTF-16 cluster map.
struct ClusterInk : ColorProbe {
  double *rows;
  int count;
  IDWriteTextLayout *layout;
  ClusterInk(double *out, int n, IDWriteTextLayout *l) : rows(out), count(n), layout(l) {}

  STDMETHOD(DrawGlyphRun)(void *, FLOAT x, FLOAT, DWRITE_MEASURING_MODE, DWRITE_GLYPH_RUN const *run,
                          DWRITE_GLYPH_RUN_DESCRIPTION const *desc, IUnknown *) override {
    if (!desc || !desc->clusterMap || !run || !run->fontFace) return E_FAIL;
    DWRITE_FONT_METRICS fm;
    run->fontFace->GetMetrics(&fm);
    if (!fm.designUnitsPerEm) return E_FAIL;
    const double scale = run->fontEmSize / fm.designUnitsPerEm;
    const bool rtl = (run->bidiLevel & 1) != 0;
    double pen = x;
    UINT32 ch = 0;
    for (UINT32 j = 0; j < run->glyphCount; ++j) {
      while (ch + 1 < desc->stringLength && desc->clusterMap[ch+1] <= j) ++ch;
      UINT32 at = desc->textPosition + ch;
      int lo = 0, hi = count;
      while (hi - lo > 1) {
        int mid = lo + (hi-lo)/2;
        if (rows[7*mid] <= at) lo = mid;
        else hi = mid;
      }
      double *row = rows + 7*lo;
      FLOAT x0, y0;
      DWRITE_HIT_TEST_METRICS hit;
      if (FAILED(layout->HitTestTextPosition((UINT32)row[0], FALSE, &x0, &y0, &hit))) return E_FAIL;
      DWRITE_GLYPH_METRICS gm;
      if (FAILED(run->fontFace->GetDesignGlyphMetrics(run->glyphIndices+j, 1, &gm, run->isSideways))) return E_FAIL;
      double dx = run->glyphOffsets ? run->glyphOffsets[j].advanceOffset : 0;
      double dy = run->glyphOffsets ? run->glyphOffsets[j].ascenderOffset : 0;
      double origin = pen - hit.left + (rtl ? -dx - run->glyphAdvances[j] : dx);
      double l = origin + gm.leftSideBearing*scale;
      double r = origin + ((double)gm.advanceWidth - gm.rightSideBearing)*scale;
      double t = ((double)gm.topSideBearing - gm.verticalOriginY)*scale - dy;
      double b = ((double)gm.advanceHeight - gm.bottomSideBearing - gm.verticalOriginY)*scale - dy;
      pen += (rtl ? -1 : 1)*run->glyphAdvances[j];
      if (r <= l || b <= t || iswspace(desc->string[ch]) || iswcntrl(desc->string[ch])) continue;
      bool empty = row[3] == row[5] && row[4] == row[6];
      if (empty || l < row[3]) row[3] = l;
      if (empty || t < row[4]) row[4] = t;
      if (empty || r > row[5]) row[5] = r;
      if (empty || b > row[6]) row[6] = b;
    }
    return S_OK;
  }
};

extern "C" int32_t mb_host_glyph_ink_bbox_detached_able(void) { return 1; }

extern "C" int32_t mb_host_glyph_ink_bbox_detached(moonbit_string_t text, double size, int32_t weight, int32_t style,
                                                   double *out, int32_t cap, int32_t expected_gen) {
  if (!out || cap < 7) return -1;
  shape_guard g;
  g.gen = expected_gen;
  g.face_epoch = face_epoch.load(std::memory_order_acquire);
  g.sweep_epoch = sweep_epoch.load(std::memory_order_acquire);
  if (!guard_holds(&g)) return -1;
  int len = text ? Moonbit_array_length(text) : 0;
  if (!len) return guard_holds(&g) ? 0 : -1;
  int n = mb_host_shape_detached(text, size, weight, style, out, cap / 7 * 4, expected_gen);
  if (n <= 0 || out[4*(n-1)] + out[4*(n-1)+1] != len || !guard_holds(&g)) return -1;
  ShapeCtx *ctx = shape_ctx_mine();
  if (!ctx) return -1;
  const CtxFormat *cf = ctx_format(ctx, &g, size, weight, style);
  if (!cf) return -1;
  IDWriteTextLayout *layout = layout_with((const WCHAR *)text, len, cf->f, cf->typo, cf->fb);
  if (!layout) return -1;
  for (int i = n - 1; i >= 0; --i) {
    memmove(out + 7*i, out + 4*i, 3*sizeof(double));
    memset(out + 7*i + 3, 0, 4*sizeof(double));
  }
  ClusterInk ink(out, n, layout);
  HRESULT hr = layout->Draw(NULL, &ink, 0, 0);
  layout->Release();
  return SUCCEEDED(hr) && guard_holds(&g) ? n : -1;
}

extern "C" int32_t mb_host_glyph_ink_bbox(moonbit_string_t text, double size, int32_t weight, int32_t style,
                                          double *out, int32_t cap) {
  return mb_host_glyph_ink_bbox_detached(text, size, weight, style, out, cap,
                                         published_gen.load(std::memory_order_acquire));
}
