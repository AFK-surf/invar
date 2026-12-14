// Text with DirectWrite: shaping into clusters with their advances, and
// rasterizing each cluster with Direct2D into the RGBA atlas: drawn ahead by
// threads of their own where the app says which it will draw, else when it is
// first drawn. Segoe UI, with Han, kana and CJK punctuation mapped to Microsoft
// YaHei UI ahead of the system fallback (which supplies Segoe UI Emoji).
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <dwrite_3.h>
#include <d2d1.h>
#include <wincodec.h>
#include "glyph_trim.h"
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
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

struct ClusterBounds {
  double x0, y0, x1, y1, base;
  double box_w, box_h;
  int color;
  // the least weight of the fonts without variations its runs are drawn in (0: none such): a Medium asked of a face
  // with none (Microsoft YaHei UI: 290, 400, 700), drawn in its Regular
  int static_weight;
  bool valid;
};

typedef struct {
  int off, len;  // the cluster's text in pool
  double size;
  int weight;
  int style;  // 1 italic, 2 the code face
  int fg;     // per-slot face generation (for preview slots >= MB_FACE_TRY)
  double w, h, ox, oy;
  int color;
  // its ink across, from where it starts (punct_ink); known: worked out
  double ink_l, ink_r;
  bool ink_known;
  ClusterBounds bounds;
  uint8_t subs_queued;
} glyph_entry;

static IDWriteFactory2 *dw;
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
};
static Target main_target;
static double text_scale = 1;
static glyph_entry *entries;
static int n_entries, cap_entries;
static WCHAR *pool;
static size_t pool_len, pool_cap;
static int *table;  // open addressing: entry index + 1, 0 is empty
static size_t table_cap;
static int generation;
// the glyph drawn last (mb_host_glyph), its picture until it is put in the atlas (mb_host_glyph_put)
static int held_key = -1, held_w, held_h;
static uint8_t *held_px;
#define FORMATS_CAP 128
static struct { double size; int weight; int style; IDWriteTextFormat *f; } formats[FORMATS_CAP];
static int n_formats;


// The system's font collection's family named `name` (its index), if there is one.
static bool system_family(const WCHAR *name) {
  IDWriteFontCollection *fc = NULL;
  if (FAILED(dw->GetSystemFontCollection(&fc, FALSE))) return false;
  UINT32 at = 0;
  BOOL there = FALSE;
  fc->FindFamilyName(name, &at, &there);
  fc->Release();
  return there;
}

static void init(void) {
  if (dw) return;
  DWriteCreateFactory(DWRITE_FACTORY_TYPE_ISOLATED, __uuidof(IDWriteFactory2), (IUnknown **)&dw);
  if (system_family(L"Segoe UI Variable")) {
    FAMILY = L"Segoe UI Variable";
  } else if (system_family(L"Segoe UI Variable Text")) {
    FAMILY = L"Segoe UI Variable Text";
    has_segoe_var_small = system_family(L"Segoe UI Variable Small");
    has_segoe_var_display = system_family(L"Segoe UI Variable Display");
  }
  IDWriteFontFallbackBuilder *b = NULL;
  IDWriteFontFallback *sys = NULL;
  dw->CreateFontFallbackBuilder(&b);
  DWRITE_UNICODE_RANGE cjk[] = {
      {0x2E80, 0x2FDF}, {0x3000, 0x31FF}, {0x3200, 0x4DBF},   {0x4E00, 0x9FFF},
      {0xF900, 0xFAFF}, {0xFE30, 0xFE4F}, {0xFF00, 0xFFEF}, {0x20000, 0x3FFFF},
  };
  const WCHAR *cjk_fonts[] = {L"Microsoft YaHei UI", L"Microsoft YaHei", L"SimSun"};
  b->AddMapping(cjk, sizeof cjk / sizeof cjk[0], cjk_fonts, 3, NULL, NULL, NULL, 1.0f);
  if (wcscmp(FAMILY, L"Segoe UI") != 0) {
    DWRITE_UNICODE_RANGE latin[] = {{0x0020, 0x024F}, {0x1E00, 0x1EFF}, {0x2000, 0x206F}};
    const WCHAR *latin_fonts[] = {FAMILY, L"Segoe UI"};
    b->AddMapping(latin, sizeof latin / sizeof latin[0], latin_fonts, 2, NULL, NULL, NULL, 1.0f);
  }
  has_emoji_face = system_family(L"Segoe UI Emoji");
  dw->GetSystemFontFallback(&sys);
  b->AddMappings(sys);
  b->CreateFontFallback(&fallback);
  sys->Release();
  b->Release();
  // the font's own features, ligatures with them, as DirectWrite draws any app's text: a ligature is one
  // cluster of its letters (GetClusterMetrics), drawn whole
  // plain coverage without contrast boost for colour glyphs (emojis)
  IDWriteRenderingParams2 *p2 = NULL;
  dw->CreateCustomRenderingParams(1.0f, 0.0f, 0.0f, 0.0f, DWRITE_PIXEL_GEOMETRY_FLAT,
                                  DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC,
                                  DWRITE_GRID_FIT_MODE_DISABLED, &p2);
  params = p2;
  // Monochrome text is covered as the Apple hosts cover it (the outline's own area of each pixel, unhinted, at linear
  // gamma with no contrast added). DirectWrite's antialiasing is 6x5 a pixel: drawn at four times the size (params_gray,
  // draw_cluster's fine target) and averaged back, 24x20 a pixel. Under 125% DPI (100% DPI), every monochrome size uses
  // this 4x unhinted grayscale path (paired with polarity-aware sRGB gamma in win_render.cpp), avoiding ClearType
  // RGB/BGR/OLED color fringing and per-glyph TrueType vertical-hinting baseline jumps on CJK faces. At 125%+ DPI,
  // small glyphs (< 15 px/em) keep params_gray_small, unless text tuning is on (mb_host_set_win_text_tuning): then
  // every scale and size takes the 4x path.
  IDWriteRenderingParams2 *g2 = NULL;
  dw->CreateCustomRenderingParams(1.0f, 0.0f, 0.0f, 0.0f, DWRITE_PIXEL_GEOMETRY_FLAT,
                                  DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC, DWRITE_GRID_FIT_MODE_DISABLED, &g2);
  params_gray = g2;
  IDWriteRenderingParams2 *s2 = NULL;
  dw->CreateCustomRenderingParams(1.0f, 0.0f, 0.0f, 0.0f, DWRITE_PIXEL_GEOMETRY_FLAT,
                                  DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC, DWRITE_GRID_FIT_MODE_DEFAULT, &s2);
  params_gray_small = s2;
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

// Face `f`'s files as a collection, its family's name from it (false: not fonts DirectWrite reads).
static bool face_build(int f) {
  IDWriteFactory5 *dw5 = NULL;
  if (FAILED(dw->QueryInterface(__uuidof(IDWriteFactory5), (void **)&dw5))) return false;
  IDWriteFontSetBuilder1 *b = NULL;
  IDWriteFontSet *set = NULL;
  IDWriteFontCollection1 *fc = NULL;
  IDWriteFontFamily1 *fam = NULL;
  IDWriteLocalizedStrings *names = NULL;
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
       SUCCEEDED(names->GetString(0, faces[f].family, 128));
  if (ok) {
    if (faces[f].fc) faces[f].fc->Release();
    faces[f].fc = fc;
    faces[f].system = false;
    fc = NULL;
  }
  if (names) names->Release();
  if (fam) fam->Release();
  if (fc) fc->Release();
  if (set) set->Release();
  if (b) b->Release();
  dw5->Release();
  return ok;
}

#define MB_FACE_TRY 7
static int face_gen[MB_FACES];
static void face_changed(int32_t f);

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
  face_changed(f);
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

extern "C" void mb_host_face_clear(int32_t f) {
  if (f <= 0 || f >= MB_FACES) return;
  faces[f].no_lig = false;
  if (!face_has(f)) return;
  for (int i = 0; i < faces[f].n; i++) {
    free(faces[f].paths[i]);
    free(faces[f].data[i]);
  }
  faces[f].n = 0;
  if (faces[f].fc) faces[f].fc->Release();
  faces[f].fc = NULL;
  faces[f].system = false;
  face_changed(f);
}

extern "C" void mb_host_face_set_ligatures(int32_t f, int32_t on) {
  if (f <= 0 || f >= MB_FACES) return;
  bool no_lig = !on;
  if (faces[f].no_lig == no_lig) return;
  faces[f].no_lig = no_lig;
  face_changed(f);
}

extern "C" void mb_host_set_host_autospace(int32_t on) { (void)on; }

// Face `f` set in the family installed here named `family`: the system's collection, by its name.
extern "C" int32_t mb_host_face_add_family(int32_t f, moonbit_string_t family) {
  init();
  int len = Moonbit_array_length(family);
  if (f <= 0 || f >= MB_FACES || len <= 0 || len >= 128) return 0;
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
  for (int i = 0; i < faces[f].n; i++) {
    free(faces[f].paths[i]);
    free(faces[f].data[i]);
  }
  faces[f].n = 0;
  if (faces[f].fc) faces[f].fc->Release();
  faces[f].fc = NULL;
  memcpy(faces[f].family, name, sizeof(name));
  faces[f].system = true;
  face_changed(f);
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
    if (FAILED(dw->GetSystemFontCollection(&fc, FALSE))) return moonbit_make_string_raw(0);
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

static const WCHAR *segoe_family_for_size(double size) {
  if (has_segoe_var_small && size < 10.5) return L"Segoe UI Variable Small";
  if (has_segoe_var_display && size >= 20.0) return L"Segoe UI Variable Display";
  return FAMILY;
}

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
  IDWriteTextFormat *f = NULL;
  const WCHAR *fam = face ? (faces[face].system && wcscmp(faces[face].family, L"Segoe UI Variable Text") == 0
                                 ? segoe_family_for_size(size)
                                 : faces[face].family)
                   : (style & 2) ? MONO
                   : (style & 4) ? SERIF
                   : segoe_family_for_size(size);
  dw->CreateTextFormat(fam,
                       face && faces[face].fc ? faces[face].fc : NULL, (DWRITE_FONT_WEIGHT)weight,
                       (style & 1) ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL,
                       DWRITE_FONT_STRETCH_NORMAL, (FLOAT)size, L"zh-cn", &f);
  f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
  // (No font axis is said on the format, the optical size made automatic either: DirectWrite then matches the fallback
  // by its axes too, and Microsoft YaHei UI, which has none, is taken at its 400 whatever the weight, a Bold title's Han
  // drawn Regular.)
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
static IDWriteTypography *typographies[64];

// the typography of a style's features (NULL: none, the font's own)
static IDWriteTypography *typography_for(int style) {
  int face = face_id(style);
  int k = ((style & 8) ? 1 : 0) | ((style & 32) ? 2 : 0) | ((style & 64) ? 4 : 0) |
          (face == 1 || face == 2 ? 8 : 0) | ((face > 0 && faces[face].no_lig) ? 16 : 0) |
          ((style & 128) ? 32 : 0);
  if (!k) return NULL;
  if (!typographies[k]) {
    IDWriteTypography *t = NULL;
    dw->CreateTypography(&t);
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
    typographies[k] = t;
  }
  return typographies[k];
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
  dw->CreateTextLayout(s, (UINT32)len, format_for(size, weight, style), 1e6f, 1e6f, &l);
  IDWriteTextLayout2 *l2 = NULL;
  if (SUCCEEDED(l->QueryInterface(__uuidof(IDWriteTextLayout2), (void **)&l2))) {
    l2->SetFontFallback(fallback);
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
  if (!layout_cache_inited) layout_cache_clear();
  int slot = key & (LAYOUT_CACHE_CAP - 1);
  if (layout_cache[slot].key == key && layout_cache[slot].l) return layout_cache[slot].l;
  if (layout_cache[slot].l) layout_cache[slot].l->Release();
  glyph_entry *e = &entries[key];
  IDWriteTextLayout *l = make_layout(pool + e->off, e->len, e->size, e->weight, e->style);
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
  } else {
    dw->GetSystemFontCollection(&fc, FALSE);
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
  } else {
    dw->GetSystemFontCollection(&fc, FALSE);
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
  const WCHAR *fam_name = face ? faces[face].family : (style & 2) ? MONO : (style & 4) ? SERIF : FAMILY;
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
  else family_metrics((style & 2) ? MONO : (style & 4) ? SERIF : FAMILY, weight, style, &m, NULL, han);
  // (centred on its capitals' ink, H's; on the face's cap height where it has no H)
  double em = m.designUnitsPerEm, a = m.ascent, d = m.descent, above = m.capHeight, below = 0.0;
  const WCHAR *fam_name = face ? faces[face].family : (style & 2) ? MONO : (style & 4) ? SERIF : FAMILY;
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
  const WCHAR *fam_name = face ? faces[face].family : (style & 2) ? MONO : (style & 4) ? SERIF : FAMILY;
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

static uint32_t hash(const WCHAR *s, int len, double size, int weight, int style, int fg) {
  uint32_t h = 2166136261u;
  for (int i = 0; i < len; i++) h = (h ^ s[i]) * 16777619u;
  h = (h ^ (uint32_t)(size * 64)) * 16777619u;
  h = (h ^ (uint32_t)style) * 16777619u;
  h = (h ^ (uint32_t)fg) * 16777619u;
  return (h ^ (uint32_t)weight) * 16777619u;
}

static int same(const glyph_entry *e, const WCHAR *s, int len, double size, int weight, int style, int fg) {
  return e->len == len && e->size == size && e->weight == weight && e->style == style && e->fg == fg &&
         memcmp(pool + e->off, s, (size_t)len * sizeof(WCHAR)) == 0;
}

static void table_put(int id) {
  glyph_entry *e = &entries[id];
  size_t i = hash(pool + e->off, e->len, e->size, e->weight, e->style, e->fg) & (table_cap - 1);
  while (table[i]) i = (i + 1) & (table_cap - 1);
  table[i] = id + 1;
}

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

static int intern(const WCHAR *s, int len, double size, int weight, int style) {
  int fg = face_gen[face_id(style)];
  if (table_cap) {
    size_t i = hash(s, len, size, weight, style, fg) & (table_cap - 1);
    for (; table[i]; i = (i + 1) & (table_cap - 1))
      if (same(&entries[table[i] - 1], s, len, size, weight, style, fg)) return table[i] - 1;
  }
  // (memory out: -1, no key, as a space's: the arrays and the table as they were, every key given before still good)
  if (len < 0) return -1;
  if (n_entries == cap_entries) {
    int cap = cap_entries ? cap_entries * 2 : 1024;
    glyph_entry *grown = (glyph_entry *)MB_TEXT_REALLOC(entries, sizeof(glyph_entry) * (size_t)cap);
    if (!grown) return -1;
    entries = grown;
    cap_entries = cap;
  }
  if (pool_len + len > pool_cap) {
    size_t cap = (pool_len + len) * 2 + 4096;
    WCHAR *grown = (WCHAR *)MB_TEXT_REALLOC(pool, cap * sizeof(WCHAR));
    if (!grown) return -1;
    pool = grown;
    pool_cap = cap;
  }
  if ((size_t)n_entries * 2 + 2 > table_cap) {
    // the table made bigger before the entry is added: none to take back where it cannot be
    size_t cap = table_cap ? table_cap * 2 : 4096;
    int *grown = (int *)MB_TEXT_CALLOC(cap, sizeof(int));
    if (grown) {
      free(table);
      table = grown;
      table_cap = cap;
      for (int j = 0; j < n_entries; j++) table_put(j);
    } else if ((size_t)n_entries + 1 >= table_cap) {
      return -1;  // (no empty place left in the old one to probe to)
    }
  }
  memcpy(pool + pool_len, s, (size_t)len * sizeof(WCHAR));
  int id = n_entries++;
  glyph_entry ge = {};
  ge.off = (int)pool_len;
  ge.len = len;
  ge.size = size;
  ge.weight = weight;
  ge.style = style;
  ge.fg = fg;
  entries[id] = ge;
  pool_len += len;
  table_put(id);
  return id;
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

// Where glyph `key`'s ink is across, from where it starts: worked out once, from the face it is drawn in.
static void punct_ink(int key) {
  glyph_entry *e = &entries[key];
  if (e->ink_known) return;
  IDWriteTextLayout *l = main_layout_for(key);
  DWRITE_TEXT_METRICS tm;
  DWRITE_OVERHANG_METRICS om;
  l->GetMetrics(&tm);
  l->SetMaxWidth(tm.widthIncludingTrailingWhitespace);
  l->SetMaxHeight(tm.height);
  l->GetOverhangMetrics(&om);
  e->ink_l = -om.left;
  e->ink_r = tm.widthIncludingTrailingWhitespace + om.right;
  e->ink_known = true;
}

// Each pair of full-width marks in a line's clusters (out, as mb_host_shape gives them): the first's advance a half
// em less where its ink still ends before the second's begins (a closing mark's empty second half; before an opening
// bracket, that bracket's empty first half), as chws sets them. An opening bracket then a closing one ("（）") is
// left.
static void punct_solid(const WCHAR *s, double size, double *out, int32_t k) {
  double half = size / 2, tol = size * 0.05;
  for (int32_t i = 0; i + 1 < k; i++) {
    int a = (int)out[i * 4 + 3], b = (int)out[(i + 1) * 4 + 3];
    if (a < 0 || b < 0 || out[i * 4 + 1] != 1 || out[(i + 1) * 4 + 1] != 1) continue;
    int ka = punct_kind(s[(int)out[i * 4]]), kb = punct_kind(s[(int)out[(i + 1) * 4]]);
    if (!ka || !kb || (ka == 2 && kb == 1)) continue;
    double adv = out[i * 4 + 2];
    if (fabs(adv - size) > tol || fabs(out[(i + 1) * 4 + 2] - size) > tol) continue;
    punct_ink(a);
    punct_ink(b);
    if (entries[a].ink_r <= adv - half + entries[b].ink_l + tol) out[i * 4 + 2] = adv - half;
  }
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
  bool allow_mono = (style & 128) == 0;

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
// on. Only where MoonBit reads the generation (text.pion text_arrive, as a frame starts: what it shaped is dropped as it
// sees it moved; faces.pion words_forgotten, what it shaped dropped just before), never where it may still draw by a key
// made before (a face given in a frame); a key past the table draws nothing (mb_host_glyph). What the threads drawing
// ahead hold is their own (Ahead: its text copied), let go of by ahead_forget.
#define KEYS_MOST 65536
static int keys_stale;  // set as the faces change (faces_changed)
static void ahead_forget(void);
static void keys_sweep(void) {
  if (!keys_stale && n_entries <= KEYS_MOST) return;
  keys_stale = 0;
  ahead_forget();
  layout_cache_clear();
  win_shape_cache_clear();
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

extern "C" int32_t mb_atlas_gen_now(void) {
  return generation;
}

extern "C" int32_t mb_host_atlas_generation(void) {
  // Frame-start fallback: exit active-paint mode and flush any deferred foreground prewarm (e.g. if an earlier
  // off-paint glyph probe ran or present was skipped).
  mb_text_flush_ahead();
  keys_sweep();
  return generation;
}

// (one atlas: colour glyphs in it with the others)
extern "C" int32_t mb_host_atlas_size(int32_t colour) { return colour ? 0 : mb_atlas_size; }

// What was drawn before is drawn again: MoonBit drops its glyphs as the generation moves on.
static void reset_atlas(void) {
  generation++;
}

// what the atlas held is gone (win_render.cpp: its device made anew): every glyph drawn again.
extern "C" void mb_atlas_lost(void) { reset_atlas(); }

// What was measured and drawn before a face changed: its formats made again, its glyphs drawn again.
static void ahead_forget(void);

static void face_changed(int32_t f) {
  layout_cache_clear();
  win_shape_cache_clear();
  for (int i = 0; i < n_formats; i++) formats[i].f->Release();
  n_formats = 0;
  ahead_forget();
  if (f >= MB_FACE_TRY && f < MB_FACES) {
    face_gen[f]++;
    return;
  }
  for (int i = 0; i < n_entries; i++) {
    entries[i].ink_known = false;
    entries[i].bounds = {};
    entries[i].subs_queued = 0;
  }
  reset_atlas();
  keys_stale = 1;
}

// A glyph the atlas refused (mb_host_glyph_put: no atlas or device, made anew or not yet, or a place outside its
// pages): what the app placed there holds nothing. The generation moves on, so every glyph is drawn and put again, this
// one with them, and a frame is asked for to do it, so words that stand still are drawn whole again too. Asked once
// however many are refused in a frame, and not again while no frame has gone by with none refused: where the frame
// drawn to put them back is refused too, it asks nothing more (text.pion's none_short), their glyphs put back by the
// next frame something else asks for (apple_text.m, linux_text.c put_refused).
// Kept for each window (mb_text_window): the one whose frame is drawn.
static mb_text_refusals own_refusals;
static mb_text_refusals *refusals = &own_refusals;
extern "C" void mb_text_window(mb_text_refusals *r) { refusals = r ? r : &own_refusals; }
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

extern "C" void mb_text_set_scale(double scale) {
  frame_begins();
  if (scale == text_scale) return;
  text_scale = scale;
  ahead_forget();
  reset_atlas();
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
      if (SUCCEEDED(dw->TranslateColorGlyphRun(x, y, run, desc, mode, NULL, 0, &runs))) {
        color = 1;
        runs->Release();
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

static void measure_bounds(IDWriteTextLayout *l, int weight, ClusterBounds *cb) {
  if (cb->valid) {
    if (l->GetMaxWidth() != (FLOAT)cb->box_w) l->SetMaxWidth((FLOAT)cb->box_w);
    if (l->GetMaxHeight() != (FLOAT)cb->box_h) l->SetMaxHeight((FLOAT)cb->box_h);
    return;
  }
  DWRITE_TEXT_METRICS tm;
  DWRITE_LINE_METRICS lm;
  UINT32 nl = 0;
  l->GetMetrics(&tm);
  l->GetLineMetrics(&lm, 1, &nl);
  l->SetMaxWidth(tm.widthIncludingTrailingWhitespace);
  l->SetMaxHeight(tm.height);
  DWRITE_OVERHANG_METRICS om;
  l->GetOverhangMetrics(&om);
  bool check_weight = (weight > 400 && weight < 700);
  ColorProbe probe;
  probe.check_weight = check_weight;
  l->Draw(NULL, &probe, 0, 0);
  // the ink box in layout coordinates (y down, the baseline at lm.baseline);
  // color glyphs and blanks use the typographic box
  double x0 = -om.left, y0 = -om.top;
  double x1 = tm.widthIncludingTrailingWhitespace + om.right, y1 = tm.height + om.bottom;
  if (probe.color || x1 - x0 <= 0 || y1 - y0 <= 0) {
    x0 = 0;
    y0 = 0;
    x1 = tm.widthIncludingTrailingWhitespace;
    y1 = tm.height;
  }
  cb->x0 = x0;
  cb->y0 = y0;
  cb->x1 = x1;
  cb->y1 = y1;
  cb->base = nl ? lm.baseline : 0;
  cb->box_w = tm.widthIncludingTrailingWhitespace;
  cb->box_h = tm.height;
  cb->color = probe.color;
  cb->static_weight = probe.static_weight;
  cb->valid = true;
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

// The cover read straight from the locked bitmap (its green, through fine_cover), no copy of it made: no memory taken.
// A fine pixel past the cluster's fw × fh (the bitmap's row or column beyond, or before its first) counts as no cover.
static void fine_downsample_grow(const uint8_t *src, UINT stride, int pw, int ph, double grow, uint8_t *px) {
  const float *cv = fine_cover.c;
  int fw = pw * FINE, fh = ph * FINE;
  // (the step: an edge's cover goes from 0 to 1 within a fine pixel, where a central difference is a half; δ twice
  // the distance moved)
  float delta = (float)(2.0 * grow);
  for (int y = 0; y < ph; y++) {
    uint8_t *o = px + (size_t)y * pw * 4;
    for (int x = 0; x < pw; x++, o += 4) {
      float sum = 0.0f;
      int fx0 = x * FINE;
      for (int j = 0; j < FINE; j++) {
        int fy = y * FINE + j;
        const uint8_t *row = src + (size_t)fy * stride;
        const uint8_t *row_u = fy > 0 ? row - stride : NULL;
        const uint8_t *row_d = fy + 1 < fh ? row + stride : NULL;
        for (int k = 0; k < FINE; k++) {
          int fx = fx0 + k;
          float a_c = cv[row[fx * 4 + 1]];
          if (a_c >= 1.0f) {
            sum += 1.0f;
            continue;
          }
          float xl = fx > 0 ? cv[row[fx * 4 - 3]] : 0.0f;
          float xr = fx + 1 < fw ? cv[row[fx * 4 + 5]] : 0.0f;
          float yu = row_u ? cv[row_u[fx * 4 + 1]] : 0.0f;
          float yd = row_d ? cv[row_d[fx * 4 + 1]] : 0.0f;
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

// A cluster's layout drawn in white at `sc` pixels a point (shifted horizontally by `dx` points for its
// quarter-pixel subpixel phase), a pixel round its cached bounds `cb`, on `t`; `size` and `weight` as it was asked.
static void draw_cluster(IDWriteTextLayout *l, const ClusterBounds *cb, double sc, double dx, double size, int weight,
                         Target *t, Drawn *d) {
  *d = {};
  int color = cb->color;
  // The bitmap's edges on whole pixels from the baseline, a pixel of room
  // around: the baseline then falls on a pixel row of every glyph's bitmap,
  // so glyphs placed on the same rounded baseline line up.
  // (across, where its ink is once moved by its phase's `dx`: a pixel of room on both sides at every phase)
  double base = cb->base;
  int px0 = (int)floor((cb->x0 + dx) * sc) - 1, px1 = (int)ceil((cb->x1 + dx) * sc) + 1;
  int py0 = (int)floor((cb->y0 - base) * sc) - 1, py1 = (int)ceil((cb->y1 - base) * sc) + 1;
  double x0 = px0 / sc;
  double y0 = base + py0 / sc;
  int pw = px1 - px0, ph = py1 - py0;
  if (pw <= 0 || ph <= 0 || pw > RT_SIZE || ph > RT_SIZE) return;
  bool mono = !color && params_gray != NULL;
  d->w = pw / sc;
  d->h = ph / sc;
  d->ox = x0;
  d->oy = y0 - base;
  // Monochrome text: 4x fine unhinted grayscale for all sizes under 125% DPI and for >= 15 px/em at 125%+ DPI; at every
  // scale and size with text tuning on. Small (< 15 px/em) glyphs at 125%+ DPI otherwise keep the direct
  // params_gray_small path.
  bool small_hinted = !text_tuned() && sc >= 1.25 && size * sc < 15.0;
  if (mono && !small_hinted) {
    // (fallback on allocation/target failure: straight on the target below)
    uint8_t *px = (uint8_t *)MB_TEXT_MALLOC((size_t)pw * ph * 4);
    if (px && draw_fine(l, sc, x0, y0, dx, pw, ph, grown_fine(cb, size, weight, sc), t, px)) {
      d->pw = pw;
      d->ph = ph;
      d->px = px;
      d->bounds = *cb;
      trim_drawn(d, sc);
      return;
    }
    free(px);
  }
  target_ensure(t, sc);
  if (!t->rt) {
    *d = {};
    return;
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
      return;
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
static int ahead_started;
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
static Ahead **ahead_of;  // by key, n_entries' room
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

static IDWriteTextLayout *layout_with(const WCHAR *s, int len, IDWriteTextFormat *f, IDWriteTypography *typo) {
  IDWriteTextLayout *l = NULL;
  if (FAILED(dw->CreateTextLayout(s, (UINT32)len, f, 1e6f, 1e6f, &l))) return NULL;
  IDWriteTextLayout2 *l2 = NULL;
  if (SUCCEEDED(l->QueryInterface(__uuidof(IDWriteTextLayout2), (void **)&l2))) {
    l2->SetFontFallback(fallback);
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
    a->skip_mask &= (uint8_t)~bit;
  }
  LeaveCriticalSection(&ahead_lock);
  return !drop_now;
}

static void ahead_finish_phase_ex(Ahead *a, int s, bool built, Drawn d, bool unref, bool *free_out) {
  uint8_t bit = (uint8_t)(1 << s);
  EnterCriticalSection(&ahead_lock);
  a->drawing_mask &= (uint8_t)~bit;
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
  LeaveCriticalSection(&ahead_lock);
}

static void ahead_finish_phase(Ahead *a, int s, bool built, Drawn d) {
  ahead_finish_phase_ex(a, s, built, d, false, NULL);
}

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
    ClusterBounds cb = a->bounds;
    LeaveCriticalSection(&ahead_lock);
    if (want_prio != cur_prio) {
      if (SetThreadPriority(GetCurrentThread(), want_prio) != 0) cur_prio = want_prio;
    }
    IDWriteTextLayout *l = t.d2d && t.wic ? layout_with(a->text, a->len, a->format, a->typography) : NULL;
    if (l) measure_bounds(l, a->weight, &cb);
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
      bool built = l != NULL;
      if (built) draw_cluster(l, &cb, a->scale, sub_dx(s) / a->scale, a->size, a->weight, &t, &d);
      bool do_unref = (s == last_s);
      ahead_finish_phase_ex(a, s, built, d, do_unref, &free_it);
      if (do_unref) unreffed = true;
    }
    if (l) l->Release();
    if (!unreffed) {
      EnterCriticalSection(&ahead_lock);
      free_it = ahead_unref(a);
      LeaveCriticalSection(&ahead_lock);
    }
    if (free_it) ahead_free(a);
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
  for (int i = 0; i < n_entries; i++) entries[i].subs_queued = 0;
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
  if (a->key >= 0 && a->key < n_entries) entries[a->key].subs_queued &= (uint8_t)~left_mask;
  ahead_of[a->key] = NULL;
  a->order_slot = -1;
  order_remove_front();
  ahead_drop(a);
  return true;
}

// What was drawn ahead of `key` at subpixel phase `sub` and the scale of now, taken (true, its picture in *d); false
// when it was not ready (asked and not begun: no longer asked; being drawn on a worker thread — NORMAL for ahead_first,
// BELOW_NORMAL for ahead_rest — marked skipped via skip_mask so the worker discards it and the frames' thread draws it
// immediately without ever blocking).
static bool drawn_ahead(int key, int sub, Drawn *d) {
  if (sub < 0 || sub >= SUB_COUNT) return false;
  Ahead *a = key < ahead_of_cap ? ahead_of[key] : NULL;
  if (!a) return false;
  uint8_t bit = (uint8_t)(1 << sub);
  bool ok = false;
  EnterCriticalSection(&ahead_lock);
  if (a->want_mask & bit) {
    // (left out of what the threads draw, which pass over it where nothing is left)
    a->want_mask &= (uint8_t)~bit;
    a->first_mask &= (uint8_t)~bit;
    a->paint_mask &= (uint8_t)~bit;
  } else if (a->drawing_mask & bit) {
    // (a worker thread — NORMAL for ahead_first, BELOW_NORMAL for ahead_rest — is drawing this phase: never stall the
    // frames' thread on it; mark skip_mask so the worker frees its bitmap when done and draw here immediately)
    a->skip_mask |= bit;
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
    if (h) SetThreadPriority(h, THREAD_PRIORITY_BELOW_NORMAL), CloseHandle(h);
  }
#else
  (void)&ahead_thread;
#endif
}

// ahead_of with room for key `k` (false: memory out, the array as it was).
static bool ahead_of_room(int k) {
  if (ahead_of_cap > k) return true;
  int cap = n_entries * 2;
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
  if (k < 0 || k >= n_entries || mask == 0) return false;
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
  glyph_entry *e = &entries[k];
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
  memcpy(a->text, pool + e->off, sizeof(WCHAR) * e->len);
  a->format = format;
  a->format->AddRef();
  a->typography = typography_for(e->style);
  if (a->typography) a->typography->AddRef();
  a->scale = text_scale;
  a->size = e->size;
  a->weight = e->weight;
  a->bounds = e->bounds;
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
  if (k < 0 || k >= n_entries || mask == 0) return false;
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
          entries[k].subs_queued |= add;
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
          entries[k].subs_queued |= add;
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
  if (n <= 0 || !dw) return;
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
    if (k >= n_entries) continue;
    uint8_t bit = (uint8_t)(1 << sub);
    uint8_t prev = entries[k].subs_queued;
    bool moved = prev != 0 && (prev & bit) == 0;
    uint8_t want = moved ? (uint8_t)(SUB_ALL & ~prev) : bit;
    if (ahead_enqueue_phases(k, want, bit, paint_prio)) asked++;
  }
  if (asked) WakeAllConditionVariable(&ahead_more);
}

// Flush deferred remaining-phase prewarm keys recorded during foreground rasterize() misses and resume ahead_rest
// once frame_paint completes (called at the start of mb_render_present_opts).
extern "C" void mb_text_flush_ahead(void) {
  int asked = 0;
  if (dw && n_fg_pending > 0) {
    for (int i = 0; i < n_fg_pending; i++) {
      int k = fg_pending[i];
      if (k < 0 || k >= n_entries) continue;
      uint8_t rem = (uint8_t)(SUB_ALL & ~entries[k].subs_queued);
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
  entries[key].w = entries[key].h = 0;
  Drawn d = {};
  uint8_t bit = (uint8_t)(1 << sub);
  glyph_entry *e = &entries[key];
  bool moved = e->subs_queued != 0 && (e->subs_queued & bit) == 0;
  if (!drawn_ahead(key, sub, &d)) {
    if (!ahead_in_paint_local) {
      ahead_in_paint_local = true;
      if (ahead_started) {
        EnterCriticalSection(&ahead_lock);
        ahead_in_paint = true;
        LeaveCriticalSection(&ahead_lock);
      }
    }
    IDWriteTextLayout *l = main_layout_for(key);
    measure_bounds(l, e->weight, &e->bounds);
    draw_cluster(l, &e->bounds, text_scale, sub_dx(sub) / text_scale, e->size, e->weight, &main_target, &d);
  } else if (!e->bounds.valid && d.bounds.valid) {
    e->bounds = d.bounds;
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
  int base_key = key >= 0 ? (key & 0x03FFFFFF) : key;
  if (base_key < 0 || base_key >= n_entries) {
    for (int i = 0; i < 7; i++) out[i] = 0;
    return;
  }
  rasterize(key);
  glyph_entry *e = &entries[base_key];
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

// Cover made by MoonBit (a halo: a byte a pixel, A8) put in the atlas, its top left at x, y (y down the pages, as a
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
// rasterizer settings above, at the places mbui draws the same words.

static IWICBitmap *ref_bmp;
static ID2D1RenderTarget *ref_rt;
static ID2D1SolidColorBrush *ref_brush;
static int ref_w, ref_h;

static void ref_path(moonbit_string_t name, WCHAR *out, size_t cap) {
  const WCHAR *dir = _wgetenv(L"MBUI_SHOT_DIR");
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
  dw->CreateTextLayout((const WCHAR *)text, (UINT32)len, format_for(size, weight, style), 1e6f, 1e6f, &l);
  IDWriteTextLayout2 *l2 = NULL;
  if (SUCCEEDED(l->QueryInterface(__uuidof(IDWriteTextLayout2), (void **)&l2))) {
    l2->SetFontFallback(fallback);
    l2->Release();
  }
  set_style_features(l, len, style);
  emoji_sequences(l, (const WCHAR *)text, len);
  DWRITE_LINE_METRICS lm;
  UINT32 nl = 0;
  l->GetLineMetrics(&lm, 1, &nl);
  DWRITE_TEXT_METRICS tm;
  l->GetMetrics(&tm);
  ref_brush->SetColor(rgb(color));
  ref_rt->DrawTextLayout(D2D1::Point2F((FLOAT)x, (FLOAT)(base - (nl ? lm.baseline : 0))), l, ref_brush,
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


// Text shaped off the UI thread (hostapi::shape_detached): not on this host yet (shaped on the UI thread alone).
extern "C" int32_t mb_host_shape_detached_able(void) { return 0; }
extern "C" int32_t mb_host_shape_detached(moonbit_string_t text, double size, int32_t weight, int32_t style, double *out,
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
