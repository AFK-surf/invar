// Text with Core Text: shaping into grapheme clusters with their advances,
// and rasterizing each cluster as it is asked for (drawn ahead, off the
// frames' thread, where it was shaped a frame before), put where the app says
// (hostapi's atlas.pion) in an atlas: the words' (their cover, a byte a texel)
// or colour glyphs' (RGBA).
#import "apple.h"
#include "invar_env.h"
#include "glyph_trim.h"
#if TARGET_OS_OSX
#import <AppKit/AppKit.h>
#else
#import <UIKit/UIKit.h>
#endif
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double text_scale = 2.0;

typedef struct {
  double size;
  int weight;
  int style;  // 1 slanted, 2 the code face
  double w, h, ox, oy;
  int color;
  // where the shaper put the cluster's glyph in its line, past where it starts on its own (a CJK bracket after
  // another, set half a width closer)
  double dx;
  // (the frames' thread's) the quarter-pixel phases of it drawn here or asked to be drawn ahead (bit `sub`: glyph
  // keys' bits 26..27, text.pion glyph_col_sub), so each is asked of the queue once
  uint8_t subs_queued;
  // (the frames' thread's) 1 while this glyph is queued in fg_pending awaiting end-of-frame batch prewarm
  uint8_t fg_queued;
  CGGlyph alternate;  // the glyph selected in context, zero to shape the cluster on its own
} glyph_entry;

// The glyphs' keys, each a cluster of a size, weight and style shaped (intern_at): its entry and its text in fixed
// pages (KEY_PAGE_SIZE each, at most KEY_PAGES of them: KEYS_CAP keys, past which none is made), a page never moved
// once made, so the frames' thread reads an entry below n_entries with no lock while a thread shaping off it
// (mb_host_shape_detached) makes another. key_lock holds `keys`, the making of an entry and of its page (the entry and
// its text written before n_entries is moved on past it, with release), keys_sweep's letting go of them all, and what
// the faces are (face_descs, face_weights, face_no_lig, face_gen, autospace_override): never held round Core Text or
// ahead_forget (ahead_lock). The pages are let go of only on the frames' thread (keys_sweep), outside the lock.
#define KEY_PAGE_SHIFT 10
#define KEY_PAGE_SIZE (1 << KEY_PAGE_SHIFT)
#define KEY_PAGES 256
#define KEYS_CAP (KEY_PAGE_SIZE * KEY_PAGES)
static pthread_mutex_t key_lock = PTHREAD_MUTEX_INITIALIZER;
static NSMutableDictionary<NSString *, NSNumber *> *keys;
static glyph_entry *entries_pages[KEY_PAGES];
static CFStringRef *texts_pages[KEY_PAGES];
static _Atomic int n_entries;
// (the frames' thread's) what the generation is, and (any thread's) what it was last said to be with the atlas's pages
// lost (published_gen: generation + last_atlas_bumps, as mb_host_atlas_generation answers it), moved on with it;
// sweep_epoch moves on as keys_sweep lets every key go, face_epoch as any face (or the autospacing) changes
static int generation;
static int32_t last_atlas_bumps;
static _Atomic int32_t published_gen;
static _Atomic int sweep_epoch;
static _Atomic int face_epoch;

static inline void publish_gen(void) {
  atomic_store_explicit(&published_gen, generation + last_atlas_bumps, memory_order_release);
}

// (the frames' thread's) the keys made so far, and entry / text `k` of one of them
static inline int entries_n(void) { return atomic_load_explicit(&n_entries, memory_order_acquire); }
static inline glyph_entry *entry_at(int k) { return &entries_pages[k >> KEY_PAGE_SHIFT][k & (KEY_PAGE_SIZE - 1)]; }
static inline NSString *text_at(int k) {
  return (__bridge NSString *)texts_pages[k >> KEY_PAGE_SHIFT][k & (KEY_PAGE_SIZE - 1)];
}

moonbit_string_t mb_string_from_ns(NSString *s) {
  NSUInteger n = s.length;
  moonbit_string_t out = moonbit_make_string_raw((int32_t)n);
  [s getCharacters:(unichar *)out range:NSMakeRange(0, n)];
  return out;
}

NSString *mb_ns_from_string(moonbit_string_t s) {
  return [[NSString alloc] initWithCharacters:(const unichar *)s length:Moonbit_array_length(s)];
}

// The serif face (style & 4): Songti SC (宋体, its Latin too) at the weight nearest; the system's face where there is
// no Songti.
static CTFontRef serif_font(double size, int weight) {
  NSString *face = weight >= 600 ? @"STSongti-SC-Bold" : weight <= 300 ? @"STSongti-SC-Light" : @"STSongti-SC-Regular";
  CTFontRef f = CTFontCreateWithName((__bridge CFStringRef)face, size, NULL);
  if (f) {
    CFStringRef got = CTFontCopyPostScriptName(f);
    BOOL ok = got && [(__bridge NSString *)got hasPrefix:@"STSongti"];
    if (got) CFRelease(got);
    if (ok) return f;
    CFRelease(f);
  }
  return mb_platform_font(size, weight, 0);
}

// The faces given (mb_host_face_add, style.pion): each a list of font files, by the weight each is for (0: one variable
// file for every weight), its descriptors read once.
#define MB_FACES 32
static NSMutableArray<NSNumber *> *face_weights[MB_FACES];
static NSMutableArray *face_descs[MB_FACES];  // CTFontDescriptorRef, as id
static bool face_no_lig[MB_FACES];
static bool face_feat_set[MB_FACES];
static bool face_feat_frac[MB_FACES];
static NSString *face_feat_spec[MB_FACES];
static NSArray<NSDictionary *> *face_feats[MB_FACES];  // immutable parsed tag/value dicts
// the face each face falls back to for a character it has none of, ahead of Han's and the system's
// (mb_host_face_set_fallback), 0 none; under key_lock as the other faces' state
static int face_fallback[MB_FACES];

// The face a style is set in (style.pion): the one it names; else code's for the code face, what people wrote's for
// theirs, the app's own words' for the rest (not the serif face's); 0: none given, the system's.
static int face_id(int style) {
  int f = (style >> 8) & 31;
  if (f > 0) return face_descs[f].count ? f : 0;
  if (style & 2) return face_descs[3].count ? 3 : 0;
  if (style & 4) return 0;
  if ((style & 16) && face_descs[2].count) return 2;
  return face_descs[1].count ? 1 : 0;
}

// Digits all one width (style.pion style_tabular), as UIFont's monospacedDigitSystemFont: OpenType's 'tnum', which a
// face loaded from its file (Inter) takes and the system's too; the AAT selector beside it, as the system's face was
// set before (scripts/apple_text_test.m holds both faces' digits one width).
static NSArray *tabular_figures(void) {
  return @[
    @{(__bridge id)kCTFontOpenTypeFeatureTag : @"tnum", (__bridge id)kCTFontOpenTypeFeatureValue : @1},
    @{
      (__bridge id)kCTFontFeatureTypeIdentifierKey : @(kNumberSpacingType),
      (__bridge id)kCTFontFeatureSelectorIdentifierKey : @(kMonospacedNumbersSelector),
    },
  ];
}

// A fraction set as one, diagonally (hostapi style_diagonal_fractions, style & 128): OpenType's 'frac', which a face
// loaded from its file takes, and the AAT selector beside it, as the system's face takes it (as tabular_figures).
static NSArray *diagonal_fractions(void) {
  return @[
    @{(__bridge id)kCTFontOpenTypeFeatureTag : @"frac", (__bridge id)kCTFontOpenTypeFeatureValue : @1},
    @{
      (__bridge id)kCTFontFeatureTypeIdentifierKey : @(kFractionsType),
      (__bridge id)kCTFontFeatureSelectorIdentifierKey : @(kDiagonalFractionsSelector),
    },
  ];
}

// A CJK face's marks narrow among Latin letters (style.pion style_proportional): its pwid, kern said with it (DirectWrite
// sets what has pwid unkerned otherwise; said here too, to be sure of it).
static NSArray *proportional_widths(void) {
  return @[
    @{(__bridge id)kCTFontOpenTypeFeatureTag : @"pwid", (__bridge id)kCTFontOpenTypeFeatureValue : @1},
    @{(__bridge id)kCTFontOpenTypeFeatureTag : @"kern", (__bridge id)kCTFontOpenTypeFeatureValue : @1},
  ];
}

// The face the system's own font (monospaced where `mono`) draws a Han ideograph in at this size, at `weight` itself
// where that face varies by weight (macOS and iOS 27: .PingFangUITextSC, 100..900), else at the system's nearest:
// what a face given falls back to for Chinese and Japanese (face_font). Core Text's own fallback from a face given is
// PingFang SC's static files, a weight it has at or below the one asked (InterVariable at 450: PingFang SC Regular; at
// 700: Semibold), so Chinese beside the face's Latin was set lighter than the Latin, and lighter than the same words in
// the system's font.
// (han_font: the face itself, as the system's font falls back to it; han_desc: its descriptor at `weight`, `han` let
// go)
static CTFontRef han_font(double size, int weight, bool mono) {
  CTFontRef sys = mb_platform_font(size, weight, mono);
  if (!sys) return NULL;
  CTFontRef han = CTFontCreateForString(sys, CFSTR("\u56FD"), CFRangeMake(0, 1));
  CFRelease(sys);
  return han;
}

static CTFontDescriptorRef han_desc(CTFontRef han, int weight) {
  if (!han) return NULL;
  CTFontDescriptorRef d = CTFontCopyFontDescriptor(han);
  CFArrayRef axes = CTFontCopyVariationAxes(han);
  bool wght = false;
  for (CFIndex i = 0; axes && i < CFArrayGetCount(axes); i++) {
    CFDictionaryRef ax = CFArrayGetValueAtIndex(axes, i);
    CFNumberRef id = CFDictionaryGetValue(ax, kCTFontVariationAxisIdentifierKey);
    long v = 0;
    if (id && CFNumberGetValue(id, kCFNumberLongType, &v) && v == 0x77676874) wght = true;
  }
  if (axes) CFRelease(axes);
  CFRelease(han);
  if (d && wght) {
    CTFontDescriptorRef at =
        CTFontDescriptorCreateCopyWithVariation(d, (__bridge CFNumberRef)@(0x77676874), (CGFloat)weight);
    if (at) {
      CFRelease(d);
      d = at;
    }
  }
  return d;
}

static CTFontDescriptorRef han_fallback(double size, int weight, bool mono) {
  return han_desc(han_font(size, weight, mono), weight);
}

typedef struct shape_ctx shape_ctx;
static CTFontDescriptorRef ctx_han_fallback(shape_ctx *c, double size, int weight, bool mono);

// (of a face's files `ws`) the one for the weight nearest `weight` (0: a variable one, every weight)
static NSUInteger nearest_weight(NSArray<NSNumber *> *ws, int weight) {
  NSUInteger best = 0;
  int bestd = INT_MAX;
  for (NSUInteger i = 0; i < ws.count; i++) {
    int w = ws[i].intValue;
    int d = w == 0 ? 0 : abs(w - weight);
    if (d < bestd) {
      bestd = d;
      best = i;
    }
  }
  return best;
}

// What a face falls back to (mb_host_face_set_fallback) at this weight, for a cascade list: its file for the nearest
// weight, a variable one at the weight itself, its ligatures off where `no_lig` (retained; NULL: none to fall back to)
static CTFontDescriptorRef fallback_desc(NSArray *descs, NSArray<NSNumber *> *ws, int weight, bool no_lig) {
  if (descs.count == 0 || ws.count != descs.count) return NULL;
  NSUInteger best = nearest_weight(ws, weight);
  CTFontDescriptorRef d = (__bridge CTFontDescriptorRef)descs[best];
  CTFontDescriptorRef at = ws[best].intValue == 0
                               ? CTFontDescriptorCreateCopyWithVariation(d, (__bridge CFNumberRef)@(0x77676874), (CGFloat)weight)
                               : NULL;
  if (no_lig) {
    NSDictionary *extra = @{
      (__bridge id)kCTFontFeatureSettingsAttribute : @[
        @{(__bridge id)kCTFontOpenTypeFeatureTag : @"calt", (__bridge id)kCTFontOpenTypeFeatureValue : @0},
        @{(__bridge id)kCTFontOpenTypeFeatureTag : @"liga", (__bridge id)kCTFontOpenTypeFeatureValue : @0},
        @{(__bridge id)kCTFontOpenTypeFeatureTag : @"clig", (__bridge id)kCTFontOpenTypeFeatureValue : @0},
      ]
    };
    CTFontDescriptorRef nl = CTFontDescriptorCreateCopyWithAttributes(at ? at : d, (__bridge CFDictionaryRef)extra);
    if (nl) {
      if (at) CFRelease(at);
      at = nl;
    }
  }
  return at ? at : (CTFontDescriptorRef)CFRetain(d);
}

static void upsert_ct_feature(NSMutableArray<NSDictionary *> *fs, NSString *tag, NSNumber *val) {
  NSDictionary *entry = @{(__bridge id)kCTFontOpenTypeFeatureTag : tag, (__bridge id)kCTFontOpenTypeFeatureValue : val};
  for (NSUInteger i = 0; i < fs.count; i++) {
    NSString *have = fs[i][(__bridge id)kCTFontOpenTypeFeatureTag];
    if ([have isEqualToString:tag]) {
      fs[i] = entry;
      return;
    }
  }
  [fs addObject:entry];
}

static NSArray<NSDictionary *> *parse_ot_features_ns(NSString *spec) {
  if (!spec || spec.length == 0) return @[];
  NSMutableArray<NSDictionary *> *out = [NSMutableArray new];
  for (NSString *part in [spec componentsSeparatedByString:@","]) {
    NSRange eq = [part rangeOfString:@"="];
    if (eq.location != 4 || eq.location + 1 >= part.length) continue;
    NSString *tag = [part substringToIndex:4];
    NSString *raw = [part substringFromIndex:eq.location + 1];
    char *end = NULL;
    long v = strtol(raw.UTF8String, &end, 10);
    if (!end || *end != 0) continue;
    upsert_ct_feature(out, tag, @((int)v));
  }
  return [out copy];
}

static bool ct_feats_has_frac(NSArray<NSDictionary *> *feats) {
  for (NSDictionary *item in feats) {
    if ([item[(__bridge id)kCTFontOpenTypeFeatureTag] isEqualToString:@"frac"]) {
      return [item[(__bridge id)kCTFontOpenTypeFeatureValue] intValue] != 0;
    }
  }
  return false;
}

static NSArray<NSDictionary *> *build_face_feature_settings(int face, bool no_lig, bool run_no_lig, bool feat_set,
                                                            NSArray<NSDictionary *> *feats, bool tabular,
                                                            bool proportional, bool fractions) {
  // Priority (low -> high): host default (cv11/ss01 on slots 1/2 when undeclared) -> declared slot features ->
  // explicit face_set_ligatures(false) -> run-level style flags (no_lig, tnum, pwid, frac).
  NSMutableArray<NSDictionary *> *fs = [NSMutableArray new];
  if (!feat_set) {
    if (face == 1 || face == 2) {
      upsert_ct_feature(fs, @"cv11", @1);
      upsert_ct_feature(fs, @"ss01", @1);
    }
  } else if (feats) {
    for (NSDictionary *item in feats) {
      upsert_ct_feature(fs, item[(__bridge id)kCTFontOpenTypeFeatureTag], item[(__bridge id)kCTFontOpenTypeFeatureValue]);
    }
  }
  if (no_lig) {
    upsert_ct_feature(fs, @"calt", @0);
    upsert_ct_feature(fs, @"liga", @0);
    upsert_ct_feature(fs, @"clig", @0);
  } else if (feat_set && run_no_lig) {
    upsert_ct_feature(fs, @"liga", @0);
    upsert_ct_feature(fs, @"clig", @0);
  }
  if (tabular) {
    for (NSDictionary *item in tabular_figures()) {
      NSString *tag = item[(__bridge id)kCTFontOpenTypeFeatureTag];
      if (tag) upsert_ct_feature(fs, tag, item[(__bridge id)kCTFontOpenTypeFeatureValue]);
      else [fs addObject:item];
    }
  }
  if (proportional) {
    bool has_kern = false;
    for (NSDictionary *existing in fs) {
      if ([existing[(__bridge id)kCTFontOpenTypeFeatureTag] isEqualToString:@"kern"]) {
        has_kern = true;
        break;
      }
    }
    for (NSDictionary *item in proportional_widths()) {
      NSString *tag = item[(__bridge id)kCTFontOpenTypeFeatureTag];
      if (tag) {
        if ([tag isEqualToString:@"kern"] && has_kern) continue;
        upsert_ct_feature(fs, tag, item[(__bridge id)kCTFontOpenTypeFeatureValue]);
      } else {
        [fs addObject:item];
      }
    }
  }
  if (fractions) {
    for (NSDictionary *item in diagonal_fractions()) {
      NSString *tag = item[(__bridge id)kCTFontOpenTypeFeatureTag];
      if (tag) upsert_ct_feature(fs, tag, item[(__bridge id)kCTFontOpenTypeFeatureValue]);
      else [fs addObject:item];
    }
  }
  return fs;
}

// Face `face` at this size and weight: its file for the nearest weight, a variable one at the weight itself; its digits
// all one width where `tabular`, its marks narrow where `proportional`, its fractions diagonal where `fractions`; what
// it lacks drawn first in the face it falls back to (`fb_descs`, `fb_ws`, `fb_no_lig`: mb_host_face_set_fallback's,
// nil for none), then Han as the system's font draws it at the weight its Latin is drawn at (han_fallback; monospaced
// where `mono`), unless not `cascade` (what it fell back to before, its ascent and descent kept as lines' metrics:
// neither the face fallen back to nor Han's).
// (`descs`, `ws` and `no_lig`: face `face`'s, as face_descs, face_weights and face_no_lig say it, or a copy taken of
// them under key_lock off the frames' thread: font_snap; `c`: the thread's tables the Han fallback is kept in, NULL for
// none: ctx_han_fallback)
static CTFontRef face_font_of(shape_ctx *c, int face, NSArray *descs, NSArray<NSNumber *> *ws, bool no_lig,
                              bool run_no_lig, bool feat_set, NSArray<NSDictionary *> *feats, double size, int weight,
                              bool tabular, bool proportional, bool fractions, bool mono, bool cascade,
                              NSArray *fb_descs, NSArray<NSNumber *> *fb_ws, bool fb_no_lig) {
  NSUInteger best = nearest_weight(ws, weight);
  CTFontDescriptorRef d = (__bridge CTFontDescriptorRef)descs[best];
  CTFontDescriptorRef at = NULL;
  if (ws[best].intValue == 0) {
    // 'wght': the variable file at this weight
    at = CTFontDescriptorCreateCopyWithVariation(d, (__bridge CFNumberRef)@(0x77676874), (CGFloat)weight);
  }
  CTFontDescriptorRef feat = NULL;
  NSArray<NSDictionary *> *fs =
      build_face_feature_settings(face, no_lig, run_no_lig, feat_set, feats, tabular, proportional, fractions);
  NSMutableDictionary *extra = [NSMutableDictionary new];
  if (fs.count) extra[(__bridge id)kCTFontFeatureSettingsAttribute] = fs;
  if (cascade) {
    NSMutableArray *list = [NSMutableArray arrayWithCapacity:2];
    CTFontDescriptorRef fb = fallback_desc(fb_descs, fb_ws, weight, no_lig || fb_no_lig);
    if (fb) [list addObject:CFBridgingRelease(fb)];
    CTFontDescriptorRef han = ctx_han_fallback(c, size, ws[best].intValue ? ws[best].intValue : weight, mono);
    if (han) [list addObject:CFBridgingRelease(han)];
    if (list.count) extra[(__bridge id)kCTFontCascadeListAttribute] = list;
  }
  if (extra.count) feat = CTFontDescriptorCreateCopyWithAttributes(at ? at : d, (__bridge CFDictionaryRef)extra);
  CTFontRef f = CTFontCreateWithFontDescriptor(feat ? feat : at ? at : d, size, NULL);
  if (feat) CFRelease(feat);
  if (at) CFRelease(at);
  return f;
}

// what is asked to be drawn ahead (below), let go
static void ahead_forget(void);

// What was shaped and drawn before a face changed: forgotten (the app drops its glyphs as the generation moves on).
#define MB_FACE_TRY 7
static int face_gen[MB_FACES];
static int keys_stale;  // the keys made before forgotten as the next frame starts (keys_sweep)
// The fonts asked for (font_entry_for), a flat table of the sizes, weights and styles asked since the faces last changed
// (the one asked last first: most calls): each its font, its metrics (mb_host_font_metrics) once measured, and the
// attributes a line is shaped and drawn with in it (line_attrs_for), by flags (1: no ligatures, 2: said to be English),
// each built once. At most FONT_CACHE_CAP of them (far more than a screen's sizes: a scale between its ends asked of
// every size would otherwise keep each passing size's font and its Core Text tables for good), the one used longest ago
// let go to make room for another. A thread's own (shape_ctx: the frames' thread's main_ctx, each thread shaping off it
// its own); an entry's pointer is not kept past the next call (the table grows by realloc, an entry is let go and its
// slot taken), its font and attributes are where retained (Core Foundation's, on the heap: what is drawn ahead holds
// its attributes itself, MBAhead's attrs).
#define FONT_CACHE_CAP 256
typedef struct {
  double size;
  int weight, style;
  uint64_t used;  // when last asked (font_tick, 64 bits: never wraps): the least recently used let go first
  CTFontRef font;
  // what the font was made in, as the faces were then (font_snap): the face it is set in, its line flags (line_flags),
  // whether its slot declares non-zero OpenType 'frac', and the face's generation (face_gen)
  int face, lflags, fg;
  bool feat_frac;
  double metrics[6];
  uint8_t metrics_ready;  // 1: its own metrics measured (metrics[0..2, 5]); 2: Han's fallback's (metrics[3..4])
  // (its cap height, mb_host_font_cap_height, once asked)
  uint8_t cap_ready;
  double cap_height;
  CFDictionaryRef line_attrs[4];
} font_entry;

typedef struct bmp_keys bmp_keys;

// A Han fallback made (han_fallback): the descriptor a face given cascades to at this size, weight and monospacedness,
// kept so every style and size falling back to the one face at one weight cascades to the one descriptor (Core Text
// shapes a descriptor first met cold, ~10 ms a time: a palette's 13pt words in three styles paid it three times, and
// 14pt's again). Found by the size to the bit, else by the face the system's font falls back to at that size (its
// PostScript name: from 20pt .PingFangUIDisplaySC, not .PingFangUITextSC), the descriptor of another size of that
// face drawing the same glyphs, advances and pixels (apple_text_test's han_cache). At most HAN_CACHE_CAP (a scale
// between its ends asked of every size), the one used longest ago let go. None found is not kept.
#define HAN_CACHE_CAP 64
typedef struct {
  double size;
  int weight;
  bool mono;
  uint64_t used;
  CFStringRef ps;  // the face's PostScript name (NULL: none)
  CTFontDescriptorRef desc;
} han_entry;

// What a thread shaping off the frames' thread checks the faces and keys by (mb_host_shape_detached): the generation it
// was asked in and the epochs as it began; while all three hold, what it makes is of the table it began with.
typedef struct {
  int32_t gen;
  int face_epoch, sweep_epoch;
} shape_guard;

// (under key_lock, or as the frames' thread's last word on them) whether `g` still holds
static inline bool guard_holds(const shape_guard *g) {
  return atomic_load_explicit(&published_gen, memory_order_acquire) == g->gen &&
         atomic_load_explicit(&face_epoch, memory_order_acquire) == g->face_epoch &&
         atomic_load_explicit(&sweep_epoch, memory_order_acquire) == g->sweep_epoch;
}

// A thread's own tables and scratch for shaping (shape_line_ctx): the frames' thread's is main_ctx, kept as the faces
// change (face_changed); a thread shaping off it has its own (shape_ctx_mine), emptied as it begins where the faces or
// keys changed since it last shaped (its cached epochs), let go of as the thread ends.
typedef struct shape_ctx {
  font_entry *font_cache;
  int n_fonts, cap_fonts, last_font_idx;
  uint64_t font_tick;
  // the Han fallbacks made (ctx_han_fallback), emptied with the fonts
  han_entry *han_cache;
  int n_han;
  uint64_t han_tick;
  bmp_keys *bmp_cache;
  int n_bmp, cap_bmp, last_bmp;
  uint64_t bmp_tick;
  // shape_line's scratch
  uint8_t *from, *simple, *glyph_ok;
  CGGlyph *alternate;
  double *glyph_adv, *glyph_x, *run_end_x;
  size_t char_cap;
  CFIndex *idx;
  CGPoint *pos;
  CGGlyph *glyphs;
  size_t glyph_cap;
  CGSize *base_adv;
  size_t base_cap;
  // (off the frames' thread) what it shapes under, NULL on the frames' thread; set where a key or font asked under it
  // found it no longer held
  const shape_guard *guard;
  int aborted;
  int cached_face_epoch, cached_sweep_epoch;
  // the keys this thread found or made, by their strings (intern_key: an NSMutableDictionary retained, found again
  // with no lock), emptied with the table they are of (keys_sweep, shape_ctx_clear) and, off the frames' thread, past
  // LOCAL_KEYS_MOST
  void *local_keys;
} shape_ctx;
static shape_ctx main_ctx = {.last_font_idx = -1, .last_bmp = -1};

// (the frames' thread's) face_font_of in face `face` as it is now
static CTFontRef face_font(int face, double size, int weight, bool tabular, bool proportional, bool fractions,
                           bool mono, bool cascade) {
  return face_font_of(&main_ctx, face, face_descs[face], face_weights[face], face_no_lig[face], false,
                      face_feat_set[face], face_feats[face], size, weight, tabular, proportional, fractions, mono,
                      cascade, nil, nil, false);
}
// fonts made on the frames' thread (make_font) since the start: a test's count of what was made again
static int fonts_made;

// an entry's font and attributes let go of (it is then empty)
static void font_entry_release(font_entry *e) {
  for (int j = 0; j < 4; j++) {
    if (e->line_attrs[j]) CFRelease(e->line_attrs[j]);
    e->line_attrs[j] = NULL;
  }
  if (e->font) CFRelease(e->font);
  e->font = NULL;
}

static void han_entry_release(han_entry *h) {
  if (h->desc) CFRelease(h->desc);
  if (h->ps) CFRelease(h->ps);
  h->desc = NULL;
  h->ps = NULL;
}

static void ctx_font_cache_clear(shape_ctx *c) {
  for (int i = 0; i < c->n_fonts; i++) font_entry_release(&c->font_cache[i]);
  c->n_fonts = 0;
  c->last_font_idx = -1;
  c->font_tick = 0;
  for (int i = 0; i < c->n_han; i++) han_entry_release(&c->han_cache[i]);
  c->n_han = 0;
  c->han_tick = 0;
}

// (the same size to the bit: a NaN one found again, not asked anew)
static bool same_size(double a, double b) { return memcmp(&a, &b, sizeof a) == 0; }

// han_fallback(size, weight, mono), retained, as `c` kept it (han_entry; NULL `c`: made each time)
static _Atomic int han_descs_made;  // (descriptors made by ctx_han_fallback: a test's count)
static CTFontDescriptorRef ctx_han_fallback(shape_ctx *c, double size, int weight, bool mono) {
  if (!c) return han_fallback(size, weight, mono);
  for (int i = 0; i < c->n_han; i++) {
    han_entry *h = &c->han_cache[i];
    if (same_size(h->size, size) && h->weight == weight && h->mono == mono) {
      h->used = ++c->han_tick;
      return h->desc ? CFRetain(h->desc) : NULL;
    }
  }
  if (!c->han_cache) {
    c->han_cache = malloc(sizeof(han_entry) * HAN_CACHE_CAP);
    if (!c->han_cache) return han_fallback(size, weight, mono);
  }
  CTFontRef han = han_font(size, weight, mono);
  CFStringRef ps = han ? CTFontCopyPostScriptName(han) : NULL;
  CTFontDescriptorRef d = NULL;
  bool found = false;
  for (int i = 0; ps && i < c->n_han; i++) {
    han_entry *h = &c->han_cache[i];
    if (h->ps && h->weight == weight && h->mono == mono && CFEqual(h->ps, ps)) {
      d = h->desc ? CFRetain(h->desc) : NULL;
      found = true;
      break;
    }
  }
  if (found) {
    if (han) CFRelease(han);
  } else {
    d = han_desc(han, weight);
    atomic_fetch_add_explicit(&han_descs_made, 1, memory_order_relaxed);
  }
  if (!d) {
    // (none now: not kept, asked again next time, as it may be found then)
    if (ps) CFRelease(ps);
    return NULL;
  }
  int at;
  if (c->n_han < HAN_CACHE_CAP) {
    at = c->n_han++;
  } else {
    at = 0;
    for (int i = 1; i < c->n_han; i++) {
      if (c->han_cache[i].used < c->han_cache[at].used) at = i;
    }
    han_entry_release(&c->han_cache[at]);
  }
  han_entry *h = &c->han_cache[at];
  h->size = size;
  h->weight = weight;
  h->mono = mono;
  h->used = ++c->han_tick;
  h->ps = ps;
  h->desc = CFRetain(d);
  return d;
}

// the table and its room let go of
static void ctx_font_cache_free(shape_ctx *c) {
  ctx_font_cache_clear(c);
  free(c->font_cache);
  c->font_cache = NULL;
  c->cap_fonts = 0;
  free(c->han_cache);
  c->han_cache = NULL;
}

static void font_cache_clear(void) { ctx_font_cache_clear(&main_ctx); }
// (no window shown: mb_text_trim)
static void font_cache_free(void) { ctx_font_cache_free(&main_ctx); }
static void bmp_forget_face(int32_t face);
static void bmp_invalidate_ascii_nom(void);

// A face changed (or the autospacing): said under key_lock, so a thread shaping off the frames' one sees it as it next
// makes a font or a key (face_epoch) and makes neither in the faces it began with (a face tried, face >= MB_FACE_TRY,
// its keys made anew with its face_gen; any other, the generation moved on and every key let go as the next frame
// starts). Then (face_changed_after, the lock let go) what the frames' thread kept of the faces before. What falls back
// to `face` (mb_host_face_set_fallback) changes with it: a face tried out, its keys made anew; any other, as a change
// of every face. Answers what changed, for face_changed_after: bit 0 every face, bit `s` face tried out `s`.
static uint32_t face_changed_locked(int32_t face) {
  atomic_fetch_add_explicit(&face_epoch, 1, memory_order_release);
  bool tried = face >= MB_FACE_TRY && face < MB_FACES;
  uint32_t changed = tried ? 1u << face : 1u;
  if (face > 0 && face < MB_FACES) {
    for (int s = 1; s < MB_FACES; s++) {
      if (s == face || face_fallback[s] != face) continue;
      changed |= s < MB_FACE_TRY ? 1u : 1u << s;
    }
  }
  for (int s = MB_FACE_TRY; s < MB_FACES; s++) {
    if (changed & (1u << s)) face_gen[s]++;
  }
  if (changed & 1u) {
    generation++;
    publish_gen();
    keys_stale = 1;
  }
  return changed;
}

static void face_changed_after(uint32_t changed) {
  font_cache_clear();
  ahead_forget();
  if (changed & 1u) {
    bmp_invalidate_ascii_nom();
    return;
  }
  for (int s = MB_FACE_TRY; s < MB_FACES; s++) {
    if (changed & (1u << s)) bmp_forget_face(s);
  }
}

void mb_host_request_frame(void);
// Invalidate and request one retry together. Advancing the generation on a failed retry would
// make even an unrelated input frame redraw every glyph and fail again. If the retry itself is
// refused, retain the refusal across unrelated clean frames and retry on a real atlas rearm or
// after a bounded exponential backoff (500 ms doubling to 16 s).
// Extra per-window state is keyed by pointer while r->asked is non-zero so apple.h keeps its ABI.
static uint64_t global_rearm_epoch;
static uint64_t refusal_lru_seq;
typedef struct {
  mb_text_refusals *key;
  uint64_t rearm_epoch;
  uint64_t retry_at_ms;
  uint64_t lru;
  int unrecovered;
  int replaying_backoff;
  int woke_in_frame;
  int backoff_ms;
} mb_refusal_state;
static mb_refusal_state refusal_states[64];
static uint64_t text_monotonic_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}
static mb_refusal_state *refusal_find(mb_text_refusals *r, int create) {
  mb_refusal_state *empty = NULL, *oldest = &refusal_states[0];
  for (int i = 0; i < 64; i++) {
    if (refusal_states[i].key == r) {
      refusal_states[i].lru = ++refusal_lru_seq;
      return &refusal_states[i];
    }
    if (!refusal_states[i].key && !empty) empty = &refusal_states[i];
    if (refusal_states[i].lru < oldest->lru) oldest = &refusal_states[i];
  }
  if (!create) return NULL;
  mb_refusal_state *slot = empty ? empty : oldest;
  *slot = (mb_refusal_state){.key = r, .rearm_epoch = global_rearm_epoch, .lru = ++refusal_lru_seq};
  return slot;
}
static void refusal_clear(mb_text_refusals *r) {
  r->asked = 0;
  for (int i = 0; i < 64; i++) {
    if (refusal_states[i].key == r) {
      refusal_states[i] = (mb_refusal_state){0};
      return;
    }
  }
}
static void refusal_sync_epoch(mb_text_refusals *r) {
  if (!r->asked) {
    refusal_clear(r);
    return;
  }
  mb_refusal_state *s = refusal_find(r, 0);
  if (s && s->rearm_epoch != global_rearm_epoch) refusal_clear(r);
}
static int refusal_backoff_due(mb_text_refusals *r) {
  if (!r->asked) return 0;
  mb_refusal_state *s = refusal_find(r, 0);
  if (!s || !s->unrecovered || !s->retry_at_ms || text_monotonic_ms() < s->retry_at_ms) return 0;
  s->retry_at_ms = 0;
  s->replaying_backoff = 1;
  return 1;
}
// Kept for each window (mb_text_window): the one whose frame is drawn.
static mb_text_refusals own_refusals;
static mb_text_refusals *refusals = &own_refusals;
void mb_text_window(mb_text_refusals *r) { refusals = r ? r : &own_refusals; }
static void put_refused(void) {
  refusal_sync_epoch(refusals);
  refusals->in_frame++;
  if (refusals->asked) {
    mb_refusal_state *s = refusal_find(refusals, 1);
    if (s && !s->woke_in_frame && (!s->unrecovered || s->replaying_backoff)) {
      s->unrecovered = 1;
      s->replaying_backoff = 0;
      s->backoff_ms = s->backoff_ms ? (s->backoff_ms < 8000 ? s->backoff_ms * 2 : 16000) : 500;
      s->retry_at_ms = text_monotonic_ms() + (uint64_t)s->backoff_ms;
    }
    return;
  }
  refusals->asked = 1;
  mb_refusal_state *s = refusal_find(refusals, 1);
  *s = (mb_refusal_state){.key = refusals, .rearm_epoch = global_rearm_epoch, .lru = ++refusal_lru_seq, .woke_in_frame = 1};
  generation++;
  publish_gen();
  mb_host_request_frame();
}
// A frame of a window begins (mb_text_set_scale, as the host draws each): one of its before it with none refused ends
// what was asked for them, unless a retry already failed and has not been replayed yet.
static void frame_begins(void) {
  refusal_sync_epoch(refusals);
  if (refusals->asked) {
    mb_refusal_state *s = refusal_find(refusals, 0);
    if (!refusals->in_frame && (!s || !s->unrecovered || s->replaying_backoff)) {
      refusal_clear(refusals);
    } else if (s) {
      s->woke_in_frame = 0;
    }
  }
  refusals->in_frame = 0;
}

// Drawn at this many pixels a point (the screen the window is on): the app keys glyphs by quantized scale, so a
// change drops only pending prewarmed rasters from the old scale without moving the atlas generation on.
void mb_text_set_scale(double scale) {
  frame_begins();
  if (scale == text_scale) return;
  text_scale = scale;
  ahead_forget();
}

int32_t mb_host_face_add(int32_t face, moonbit_string_t path, int32_t weight) {
  if (face <= 0 || face >= MB_FACES) return 0;
  NSURL *url = [NSURL fileURLWithPath:mb_ns_from_string(path)];
  CFArrayRef ds = CTFontManagerCreateFontDescriptorsFromURL((__bridge CFURLRef)url);
  if (!ds || CFArrayGetCount(ds) == 0) {
    if (ds) CFRelease(ds);
    return 0;
  }
  pthread_mutex_lock(&key_lock);
  if (!face_descs[face]) {
    face_descs[face] = [NSMutableArray new];
    face_weights[face] = [NSMutableArray new];
  }
  [face_descs[face] addObject:(__bridge id)CFArrayGetValueAtIndex(ds, 0)];
  [face_weights[face] addObject:@(weight)];
  uint32_t changed = face_changed_locked(face);
  pthread_mutex_unlock(&key_lock);
  CFRelease(ds);
  face_changed_after(changed);
  return 1;
}

int32_t mb_host_face_add_bytes(int32_t face, moonbit_bytes_t data, int32_t weight) {
  if (face <= 0 || face >= MB_FACES) return 0;
  CFDataRef d = CFDataCreate(NULL, data, Moonbit_array_length(data));
  CTFontDescriptorRef desc = CTFontManagerCreateFontDescriptorFromData(d);
  CFRelease(d);
  if (!desc) return 0;
  pthread_mutex_lock(&key_lock);
  if (!face_descs[face]) {
    face_descs[face] = [NSMutableArray new];
    face_weights[face] = [NSMutableArray new];
  }
  [face_descs[face] addObject:(__bridge_transfer id)desc];
  [face_weights[face] addObject:@(weight)];
  uint32_t changed = face_changed_locked(face);
  pthread_mutex_unlock(&key_lock);
  face_changed_after(changed);
  return 1;
}

// A family's weight as CSS says it (100 … 900), from Core Text's (-1 … 1; AppKit's NSFontWeight constants).
static int css_weight(double w) {
  static const double ct[] = {-0.8, -0.6, -0.4, 0.0, 0.23, 0.3, 0.4, 0.56, 0.62};
  int best = 3;
  for (int i = 0; i < 9; i++) {
    if (fabs(ct[i] - w) < fabs(ct[best] - w)) best = i;
  }
  return (best + 1) * 100;
}

// CSS Fonts Level 4 system UI design families ("ui-rounded", "ui-serif", "ui-monospace", "ui-sans-serif"), resolved
// via public NSFontDescriptor / UIFontDescriptor system design APIs across all 9 CSS weights (100..900).
// Returns YES when `name` matches a system design family (populating `descs` and `weights`); NO otherwise.
static BOOL system_design_family(NSString *name, NSMutableArray *descs, NSMutableArray<NSNumber *> *weights) {
#if TARGET_OS_OSX
  NSFontDescriptorSystemDesign design = nil;
  if ([name caseInsensitiveCompare:@"ui-rounded"] == NSOrderedSame) {
    design = NSFontDescriptorSystemDesignRounded;
  } else if ([name caseInsensitiveCompare:@"ui-serif"] == NSOrderedSame) {
    design = NSFontDescriptorSystemDesignSerif;
  } else if ([name caseInsensitiveCompare:@"ui-monospace"] == NSOrderedSame) {
    design = NSFontDescriptorSystemDesignMonospaced;
  } else if ([name caseInsensitiveCompare:@"ui-sans-serif"] == NSOrderedSame) {
    design = NSFontDescriptorSystemDesignDefault;
  } else {
    return NO;
  }
  const NSFontWeight kWeights[9] = {
      NSFontWeightUltraLight, NSFontWeightThin,     NSFontWeightLight,
      NSFontWeightRegular,    NSFontWeightMedium,   NSFontWeightSemibold,
      NSFontWeightBold,       NSFontWeightHeavy,    NSFontWeightBlack,
  };
  for (int i = 0; i < 9; i++) {
    NSFont *f = [NSFont systemFontOfSize:16.0 weight:kWeights[i]];
    NSFontDescriptor *d = [f.fontDescriptor fontDescriptorWithDesign:design];
    if (d) {
      [descs addObject:d];
      [weights addObject:@((i + 1) * 100)];
    }
  }
  return YES;
#else
  UIFontDescriptorSystemDesign design = nil;
  if ([name caseInsensitiveCompare:@"ui-rounded"] == NSOrderedSame) {
    design = UIFontDescriptorSystemDesignRounded;
  } else if ([name caseInsensitiveCompare:@"ui-serif"] == NSOrderedSame) {
    design = UIFontDescriptorSystemDesignSerif;
  } else if ([name caseInsensitiveCompare:@"ui-monospace"] == NSOrderedSame) {
    design = UIFontDescriptorSystemDesignMonospaced;
  } else if ([name caseInsensitiveCompare:@"ui-sans-serif"] == NSOrderedSame) {
    design = UIFontDescriptorSystemDesignDefault;
  } else {
    return NO;
  }
  const UIFontWeight kWeights[9] = {
      UIFontWeightUltraLight, UIFontWeightThin,     UIFontWeightLight,
      UIFontWeightRegular,    UIFontWeightMedium,   UIFontWeightSemibold,
      UIFontWeightBold,       UIFontWeightHeavy,    UIFontWeightBlack,
  };
  for (int i = 0; i < 9; i++) {
    UIFont *f = [UIFont systemFontOfSize:16.0 weight:kWeights[i]];
    UIFontDescriptor *d = [f.fontDescriptor fontDescriptorWithDesign:design];
    if (d) {
      [descs addObject:d];
      [weights addObject:@((i + 1) * 100)];
    }
  }
  return YES;
#endif
}

// Face `face` set in the family installed here named `family` (or a CSS Fonts Level 4 system design name:
// "ui-rounded", "ui-serif", "ui-monospace", "ui-sans-serif"): its upright styles, each for its weight (a family's
// italics are not what its words take).
int32_t mb_host_face_add_family(int32_t face, moonbit_string_t family) {
  if (face <= 0 || face >= MB_FACES) return 0;
  NSString *name = mb_ns_from_string(family);
  NSMutableArray *descs = [NSMutableArray new];
  NSMutableArray<NSNumber *> *weights = [NSMutableArray new];
  if (!system_design_family(name, descs, weights)) {
    NSDictionary *attrs = @{(id)kCTFontFamilyNameAttribute : name};
    CTFontDescriptorRef base = CTFontDescriptorCreateWithAttributes((__bridge CFDictionaryRef)attrs);
    CFArrayRef ds = CTFontDescriptorCreateMatchingFontDescriptors(base, NULL);
    CFRelease(base);
    if (!ds) return 0;
    for (CFIndex i = 0; i < CFArrayGetCount(ds); i++) {
      CTFontDescriptorRef d = (CTFontDescriptorRef)CFArrayGetValueAtIndex(ds, i);
      NSDictionary *traits = (__bridge_transfer NSDictionary *)CTFontDescriptorCopyAttribute(d, kCTFontTraitsAttribute);
      uint32_t symbolic = [traits[(id)kCTFontSymbolicTrait] unsignedIntValue];
      if (symbolic & kCTFontItalicTrait) continue;
      [descs addObject:(__bridge id)d];
      [weights addObject:@(css_weight([traits[(id)kCTFontWeightTrait] doubleValue]))];
    }
    CFRelease(ds);
  }
  if (descs.count == 0) return 0;
  // (the arrays they were in let go of outside the lock)
  NSMutableArray *old_descs, *old_weights;
  pthread_mutex_lock(&key_lock);
  old_descs = face_descs[face];
  old_weights = face_weights[face];
  face_descs[face] = descs;
  face_weights[face] = weights;
  uint32_t changed = face_changed_locked(face);
  pthread_mutex_unlock(&key_lock);
  (void)old_descs;  // (let go of here, the lock let go of)
  (void)old_weights;
  face_changed_after(changed);
  return 1;
}

// The font families installed here, as a JSON array of their names (the system's hidden ones, named with a dot first,
// left out); "" on iOS (no list of them to the app).
moonbit_string_t mb_host_local_font_families(void) {
#if TARGET_OS_OSX
  static NSString *cached = nil;
  if (!cached) {
    @autoreleasepool {
      NSArray<NSString *> *names = (__bridge_transfer NSArray *)CTFontManagerCopyAvailableFontFamilyNames();
      NSMutableArray<NSString *> *shown = [NSMutableArray new];
      for (NSString *n in names) {
        if (![n hasPrefix:@"."]) [shown addObject:n];
      }
      [shown sortUsingSelector:@selector(localizedCaseInsensitiveCompare:)];
      NSData *json = [NSJSONSerialization dataWithJSONObject:shown options:0 error:nil];
      cached = json ? [[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding] : @"";
    }
  }
  return mb_string_from_ns(cached);
#else
  return mb_string_from_ns(@"");
#endif
}

void mb_host_face_clear(int32_t face) {
  if (face <= 0 || face >= MB_FACES) return;
  pthread_mutex_lock(&key_lock);
  face_no_lig[face] = false;
  bool had_feats = face_feat_set[face];
  face_feat_set[face] = false;
  face_feat_frac[face] = false;
  face_feat_spec[face] = nil;
  face_feats[face] = nil;
  bool loaded = face_descs[face].count > 0;
  bool had = loaded || had_feats || face_fallback[face] != 0;
  face_fallback[face] = 0;
  if (loaded) {
    [face_descs[face] removeAllObjects];
    [face_weights[face] removeAllObjects];
  }
  uint32_t changed = had ? face_changed_locked(face) : 0;
  pthread_mutex_unlock(&key_lock);
  if (had) face_changed_after(changed);
}

void mb_host_face_set_ligatures(int32_t face, int32_t on) {
  if (face <= 0 || face >= MB_FACES) return;
  bool no_lig = !on;
  if (face_no_lig[face] == no_lig) return;
  pthread_mutex_lock(&key_lock);
  face_no_lig[face] = no_lig;
  uint32_t changed = face_changed_locked(face);
  pthread_mutex_unlock(&key_lock);
  face_changed_after(changed);
}

void mb_host_face_set_features(int32_t face, int32_t declared, moonbit_string_t spec) {
  if (face <= 0 || face >= MB_FACES) return;
  bool next_set = declared != 0;
  NSString *next_spec = next_set ? mb_ns_from_string(spec) : nil;
  NSArray<NSDictionary *> *next_feats = next_set ? parse_ot_features_ns(next_spec) : nil;
  bool next_frac = next_set && ct_feats_has_frac(next_feats);
  pthread_mutex_lock(&key_lock);
  bool same = face_feat_set[face] == next_set &&
              (!next_set || (face_feat_spec[face] == next_spec || [face_feat_spec[face] isEqualToString:next_spec]));
  if (same) {
    pthread_mutex_unlock(&key_lock);
    return;
  }
  face_feat_set[face] = next_set;
  face_feat_frac[face] = next_frac;
  face_feat_spec[face] = next_spec;
  face_feats[face] = next_feats;
  uint32_t changed = face_changed_locked(face);
  pthread_mutex_unlock(&key_lock);
  face_changed_after(changed);
}

// Face `fallback` what face `face` falls back to for a character it has none of, ahead of Han's and the system's
// cascade (0, `face` itself or one out of range: none): the first of its font's cascade list (face_font_of), only
// while `fallback` is given; its lines measured by its own font (CTFontGetAscent of the face, not of its cascade).
void mb_host_face_set_fallback(int32_t face, int32_t fallback) {
  if (face <= 0 || face >= MB_FACES) return;
  int next = fallback > 0 && fallback < MB_FACES && fallback != face ? fallback : 0;
  if (face_fallback[face] == next) return;
  pthread_mutex_lock(&key_lock);
  face_fallback[face] = next;
  uint32_t changed = face_changed_locked(face);
  pthread_mutex_unlock(&key_lock);
  face_changed_after(changed);
}

void mb_host_request_frame(void);

#if TARGET_OS_OSX
static NSString *local_font_info_json;
static dispatch_once_t local_font_info_once;

static NSString *scan_local_font_info_macos(void) {
  @autoreleasepool {
    NSArray<NSString *> *names = (__bridge_transfer NSArray *)CTFontManagerCopyAvailableFontFamilyNames();
    NSMutableArray<NSString *> *shown = [NSMutableArray new];
    for (NSString *n in names) {
      if (![n hasPrefix:@"."]) [shown addObject:n];
    }
    [shown sortUsingSelector:@selector(localizedCaseInsensitiveCompare:)];
    NSMutableArray<NSDictionary *> *items = [NSMutableArray arrayWithCapacity:shown.count];
    for (NSString *name in shown) {
      NSDictionary *attrs = @{(__bridge id)kCTFontFamilyNameAttribute : name};
      CTFontDescriptorRef base = CTFontDescriptorCreateWithAttributes((__bridge CFDictionaryRef)attrs);
      CFArrayRef ds = base ? CTFontDescriptorCreateMatchingFontDescriptors(base, NULL) : NULL;
      if (base) CFRelease(base);
      BOOL mono = NO, serif = NO, cjk = NO;
      NSString *localized = name;
      if (ds && CFArrayGetCount(ds) > 0) {
        CTFontDescriptorRef d = (CTFontDescriptorRef)CFArrayGetValueAtIndex(ds, 0);
        NSString *loc = (__bridge_transfer NSString *)CTFontDescriptorCopyLocalizedAttribute(
            d, kCTFontFamilyNameAttribute, NULL);
        if (loc && loc.length > 0) localized = loc;
        NSDictionary *traits = (__bridge_transfer NSDictionary *)CTFontDescriptorCopyAttribute(
            d, kCTFontTraitsAttribute);
        uint32_t sym = [traits[(__bridge id)kCTFontSymbolicTrait] unsignedIntValue];
        if (sym & kCTFontMonoSpaceTrait) mono = YES;
        uint32_t cls = sym & kCTFontClassMaskTrait;
        if (cls == kCTFontOldStyleSerifsClass || cls == kCTFontTransitionalSerifsClass ||
            cls == kCTFontModernSerifsClass || cls == kCTFontClarendonSerifsClass ||
            cls == kCTFontSlabSerifsClass || cls == kCTFontFreeformSerifsClass) {
          serif = YES;
        }
        NSArray<NSString *> *langs = (__bridge_transfer NSArray *)CTFontDescriptorCopyAttribute(
            d, kCTFontLanguagesAttribute);
        for (NSString *lang in langs) {
          if ([lang hasPrefix:@"zh"] || [lang hasPrefix:@"ja"] || [lang hasPrefix:@"ko"]) {
            cjk = YES;
            break;
          }
        }
      }
      if (ds) CFRelease(ds);
      [items addObject:@{
        @"name" : name,
        @"localized" : localized,
        @"mono" : @(mono),
        @"serif" : @(serif),
        @"cjk" : @(cjk),
      }];
    }
    NSData *json = [NSJSONSerialization dataWithJSONObject:items options:0 error:nil];
    return json ? [[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding] : @"[]";
  }
}
#endif

// Asynchronous non-blocking metadata scan on macOS: returns "" immediately on first call while GCD scans
// CTFontDescriptor attributes off the main thread, publishes the cached JSON, and wakes the UI via
// mb_host_request_frame(). Returns "" on iOS.
moonbit_string_t mb_host_local_font_info(void) {
#if TARGET_OS_OSX
  @autoreleasepool {
    NSString *ready = nil;
    @synchronized(@"mb_local_font_info") {
      ready = local_font_info_json;
    }
    if (ready) return mb_string_from_ns(ready);
    dispatch_once(&local_font_info_once, ^{
      dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSString *res = scan_local_font_info_macos();
        @synchronized(@"mb_local_font_info") {
          local_font_info_json = res;
        }
        dispatch_async(dispatch_get_main_queue(), ^{
          mb_host_request_frame();
        });
      });
    });
    return mb_string_from_ns(@"");
  }
#else
  return mb_string_from_ns(@"");
#endif
}

// The system font (style & 2: its monospaced face) at this size and weight;
// style & 1 its italic. A face without one (and what the cascade draws a
// cluster in, PingFang's Han) is slanted 12° as it is rasterized, as
// browsers synthesize an oblique.
// (`face`, `descs`, `ws`, `no_lig`: the face the style is set in and what it is, font_snap)
// (`fb_descs`, `fb_ws`, `fb_no_lig`: the face it falls back to, font_snap; nil for none)
static CTFontRef make_font_of(shape_ctx *c, double size, int weight, int style, int face, NSArray *descs,
                              NSArray<NSNumber *> *ws, bool no_lig, bool feat_set, NSArray<NSDictionary *> *feats,
                              NSArray *fb_descs, NSArray<NSNumber *> *fb_ws, bool fb_no_lig) {
  CTFontRef base = face ? face_font_of(c, face, descs, ws, no_lig, (style & 8) != 0, feat_set, feats, size, weight,
                                       (style & 32) != 0, (style & 64) != 0, (style & 128) != 0, (style & 2) != 0,
                                       true, fb_descs, fb_ws, fb_no_lig)
                        : NULL;
  if (!base && (style & 32) && !(style & (1 | 2 | 4 | 64 | 128))) {
    // the upright system face with its digits all one width, as the platform gives it (monospacedDigitSystemFont): the
    // same font, metrics and glyphs as tabular_figures() set on the system face (apple_text_test's tabular_fastpath),
    // without copying it with feature settings (a third of the time on macOS 27). Not slanted: an older Core Text
    // finds another italic for it (18 and 24pt at 500 and 600) than for the system face copied with tabular_figures()
    base = mb_platform_font(size, weight, 2);
  }
  if (!base) {
    base = (style & 4) && !(style & 2) ? serif_font(size, weight) : mb_platform_font(size, weight, (style & 2) != 0);
    if (style & (32 | 64 | 128)) {
      // digits all one width (style.pion style_tabular); marks narrow (style_proportional); fractions diagonal
      // (style_diagonal_fractions)
      NSMutableArray *fs = [NSMutableArray new];
      if (style & 32) [fs addObjectsFromArray:tabular_figures()];
      if (style & 64) [fs addObjectsFromArray:proportional_widths()];
      if (style & 128) [fs addObjectsFromArray:diagonal_fractions()];
      CTFontDescriptorRef d = CTFontDescriptorCreateWithAttributes(
          (__bridge CFDictionaryRef)@{(__bridge id)kCTFontFeatureSettingsAttribute : fs});
      CTFontRef t = CTFontCreateCopyWithAttributes(base, 0.0, NULL, d);
      CFRelease(d);
      if (t) {
        CFRelease(base);
        base = t;
      }
    }
  }
  if (style & 1) {
    CTFontRef it = CTFontCreateCopyWithSymbolicTraits(base, 0, NULL, kCTFontTraitItalic, kCTFontTraitItalic);
    if (it) {
      CFRelease(base);
      base = it;
    }
  }
  return base;
}

static int unspaced(void);

// What a font of `style` is made in, as the faces are now (the frames' thread's; else under key_lock): the face it is
// set in, that face's files and weights (copies: kept by the font's maker past the lock), whether it takes no
// ligatures, the line flags (line_flags) and the face's generation; the face it falls back to (mb_host_face_set_fallback,
// where that one is given: `fb`, its files and weights in `fb_descs` and `fb_ws`, whether it takes no ligatures).
typedef struct {
  int face, lflags, fg, fb;
  bool no_lig, fb_no_lig, feat_set, feat_frac;
} font_snap;
static font_snap font_snap_of(int style, NSArray *__strong *descs, NSArray<NSNumber *> *__strong *ws,
                              NSArray<NSDictionary *> *__strong *feats, NSArray *__strong *fb_descs,
                              NSArray<NSNumber *> *__strong *fb_ws, bool copy) {
  font_snap fs;
  fs.face = face_id(style);
  fs.no_lig = fs.face > 0 && face_no_lig[fs.face];
  fs.feat_set = fs.face > 0 && face_feat_set[fs.face];
  fs.feat_frac = fs.feat_set && face_feat_frac[fs.face];
  fs.lflags = ((style & 8) || fs.no_lig ? 1 : 0) | (unspaced() ? 2 : 0);
  fs.fg = face_gen[fs.face];
  fs.fb = 0;
  fs.fb_no_lig = false;
  if (fs.face > 0) {
    *descs = copy ? [face_descs[fs.face] copy] : face_descs[fs.face];
    *ws = copy ? [face_weights[fs.face] copy] : face_weights[fs.face];
    *feats = fs.feat_set ? face_feats[fs.face] : nil;
    int fb = face_fallback[fs.face];
    if (fb > 0 && fb < MB_FACES && fb != fs.face && face_descs[fb].count) {
      fs.fb = fb;
      fs.fb_no_lig = face_no_lig[fb];
      *fb_descs = copy ? [face_descs[fb] copy] : face_descs[fb];
      *fb_ws = copy ? [face_weights[fb] copy] : face_weights[fb];
    }
  }
  return fs;
}

// (the frames' thread's) the font of `style` in the faces as they are now
__attribute__((unused)) static CTFontRef make_font(double size, int weight, int style) {
  NSArray *descs = nil, *fb_descs = nil;
  NSArray<NSNumber *> *ws = nil, *fb_ws = nil;
  NSArray<NSDictionary *> *feats = nil;
  font_snap fs = font_snap_of(style, &descs, &ws, &feats, &fb_descs, &fb_ws, false);
  return make_font_of(&main_ctx, size, weight, style, fs.face, descs, ws, fs.no_lig, fs.feat_set, feats, fb_descs,
                      fb_ws, fs.fb_no_lig);
}

static font_entry *ctx_font_entry_for(shape_ctx *c, double size, int weight, int style) {
  if (c->last_font_idx >= 0) {
    font_entry *e = &c->font_cache[c->last_font_idx];
    if (same_size(e->size, size) && e->weight == weight && e->style == style) {
      e->used = ++c->font_tick;
      return e;
    }
  }
  for (int i = 0; i < c->n_fonts; i++) {
    font_entry *e = &c->font_cache[i];
    if (same_size(e->size, size) && e->weight == weight && e->style == style) {
      c->last_font_idx = i;
      e->used = ++c->font_tick;
      return e;
    }
  }
  // (made from the faces as they are: off the frames' thread, copied under key_lock while the faces are still those
  // its shape began in, the font made once the lock is let go)
  NSArray *descs = nil, *fb_descs = nil;
  NSArray<NSNumber *> *ws = nil, *fb_ws = nil;
  NSArray<NSDictionary *> *feats = nil;
  font_snap fs;
  if (c->guard) {
    pthread_mutex_lock(&key_lock);
    bool held = guard_holds(c->guard);
    if (held) fs = font_snap_of(style, &descs, &ws, &feats, &fb_descs, &fb_ws, true);
    pthread_mutex_unlock(&key_lock);
    if (!held) {
      c->aborted = 1;
      return NULL;
    }
  } else {
    fs = font_snap_of(style, &descs, &ws, &feats, &fb_descs, &fb_ws, false);
  }
  CTFontRef font = make_font_of(c, size, weight, style, fs.face, descs, ws, fs.no_lig, fs.feat_set, feats, fb_descs,
                                fb_ws, fs.fb_no_lig);
  int at;
  if (c->n_fonts < FONT_CACHE_CAP) {
    if (c->n_fonts == c->cap_fonts) {
      int ncap = c->cap_fonts ? c->cap_fonts * 2 : 32;
      if (ncap > FONT_CACHE_CAP) ncap = FONT_CACHE_CAP;
      font_entry *grown = realloc(c->font_cache, sizeof(font_entry) * (size_t)ncap);
      if (!grown) abort();
      c->font_cache = grown;
      c->cap_fonts = ncap;
    }
    at = c->n_fonts++;
  } else {
    // (full: the one used longest ago let go, its slot taken; a scan only where a font is made, dearer by far)
    at = 0;
    for (int i = 1; i < c->n_fonts; i++) {
      if (c->font_cache[i].used < c->font_cache[at].used) at = i;
    }
    font_entry_release(&c->font_cache[at]);
  }
  font_entry *e = &c->font_cache[at];
  memset(e, 0, sizeof *e);
  e->size = size;
  e->weight = weight;
  e->style = style;
  e->used = ++c->font_tick;
  e->font = font;
  e->face = fs.face;
  e->lflags = fs.lflags;
  e->fg = fs.fg;
  e->feat_frac = fs.feat_frac;
  if (c == &main_ctx) fonts_made++;
  c->last_font_idx = at;
  return e;
}

// (the frames' thread's)
static font_entry *font_entry_for(double size, int weight, int style) {
  return ctx_font_entry_for(&main_ctx, size, weight, style);
}

static CTFontRef font_for(double size, int weight, int style) {
  return font_entry_for(size, weight, style)->font;
}

// An entry's own metrics (its ascent, descent, line and whether lines are on whole pixels: metrics_ready bit 1),
// measured once; the font Han falls back to not asked (bit 2: font_entry_han_metrics).
static void font_entry_base_metrics(font_entry *fe) {
  if (!(fe->metrics_ready & 1)) {
    CTFontRef f = fe->font;
    double *m = fe->metrics;
    m[0] = CTFontGetAscent(f);
    m[1] = CTFontGetDescent(f);
    m[2] = round(fe->size * 1.42);
    m[5] = 0;  // lines as asked, not on whole pixels
    fe->metrics_ready |= 1;
  }
}

// The ascent and descent of the font a Han ideograph falls back to (metrics_ready bit 2), measured once: a line with
// Chinese in it is measured by the taller of the two (the system font's is .PingFangUITextSC, made to the San
// Francisco's ascent and descent: the same numbers, macOS 26). A face given is measured by what it fell back to
// before its Han was drawn as the system's (face_font's `cascade`): its lines as tall as they were. Loading that font
// is dear (PingFang's tables), so it is asked only once Han is measured (mb_host_font_metrics, not _base).
static void font_entry_han_metrics(font_entry *fe) {
  if (!(fe->metrics_ready & 2)) {
    CTFontRef f = fe->font;
    double *m = fe->metrics;
    int face = face_id(fe->style);
    CTFontRef plain = face ? face_font(face, fe->size, fe->weight, false, false, false, (fe->style & 2) != 0, false) : NULL;
    CTFontRef han = CTFontCreateForString(plain ? plain : f, CFSTR("\u56FD"), CFRangeMake(0, 1));
    if (plain) CFRelease(plain);
    m[3] = han ? CTFontGetAscent(han) : m[0];
    m[4] = han ? CTFontGetDescent(han) : m[1];
    if (han) CFRelease(han);
    fe->metrics_ready |= 2;
  }
}

void mb_host_font_metrics(double size, int32_t weight, int32_t style, double *out) {
  font_entry *fe = font_entry_for(size, weight, style);
  font_entry_base_metrics(fe);
  font_entry_han_metrics(fe);
  memcpy(out, fe->metrics, sizeof(fe->metrics));
}

// mb_host_font_metrics without the font Han falls back to: its ascent and descent -1 unless measured already.
void mb_host_font_metrics_base(double size, int32_t weight, int32_t style, double *out) {
  font_entry *fe = font_entry_for(size, weight, style);
  font_entry_base_metrics(fe);
  const double *m = fe->metrics;
  out[0] = m[0];
  out[1] = m[1];
  out[2] = m[2];
  out[3] = (fe->metrics_ready & 2) ? m[3] : -1.0;
  out[4] = (fe->metrics_ready & 2) ? m[4] : -1.0;
  out[5] = m[5];
}

// The font's cap height (how far over the baseline its capitals' flat tops stand, as the font says it), in points:
// what words are centred on by their ink (ui's optical_shift_y, View::words_trim). Kept with its font once asked.
double mb_host_font_cap_height(double size, int32_t weight, int32_t style) {
  font_entry *fe = font_entry_for(size, weight, style);
  if (!fe->cap_ready) {
    double cap = CTFontGetCapHeight(fe->font);
    fe->cap_height = cap > 0 ? cap : -1.0;
    fe->cap_ready = 1;
  }
  return fe->cap_height;
}

// ---- NumTable certification: OpenType GSUB/GPOS & AAT morx/mort/kerx/kern inspection ----

static CTLineRef make_line_cached_entry(CFStringRef s, font_entry *fe, int style);

static inline uint16_t nt_u16(const uint8_t *p) { return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }
static inline uint32_t nt_u32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

typedef struct {
  CGGlyph g[64];
  int n;
} nt_glyph_set;

static int nt_set_has(const nt_glyph_set *s, uint16_t g) {
  for (int i = 0; i < s->n; i++) {
    if (s->g[i] == g) return 1;
  }
  return 0;
}

static int nt_set_add(nt_glyph_set *s, uint16_t g) {
  if (nt_set_has(s, g)) return 0;
  if (s->n >= 64) return -1;
  s->g[s->n++] = g;
  return 1;
}

static int nt_cov_hits(const uint8_t *t, size_t len, size_t off, const nt_glyph_set *s) {
  if (off + 4 > len) return -1;
  uint16_t fmt = nt_u16(t + off);
  uint16_t cnt = nt_u16(t + off + 2);
  if (fmt == 1) {
    if (off + 4 + (size_t)cnt * 2 > len) return -1;
    for (uint16_t i = 0; i < cnt; i++) {
      if (nt_set_has(s, nt_u16(t + off + 4 + (size_t)i * 2))) return 1;
    }
    return 0;
  }
  if (fmt == 2) {
    if (off + 4 + (size_t)cnt * 6 > len) return -1;
    for (uint16_t i = 0; i < cnt; i++) {
      const uint8_t *rec = t + off + 4 + (size_t)i * 6;
      uint16_t a = nt_u16(rec), b = nt_u16(rec + 2);
      if (a > b) return -1;
      for (int k = 0; k < s->n; k++) {
        if (s->g[k] >= a && s->g[k] <= b) return 1;
      }
    }
    return 0;
  }
  return -1;
}

// Returns 1 if glyph at coverage index `idx` is in `s`, 0 if not, -1 on bounds/format error.
static int nt_cov_at_hits(const uint8_t *t, size_t len, size_t off, uint16_t idx, const nt_glyph_set *s) {
  if (off + 4 > len) return -1;
  uint16_t fmt = nt_u16(t + off);
  uint16_t cnt = nt_u16(t + off + 2);
  if (fmt == 1) {
    if (off + 4 + (size_t)cnt * 2 > len) return -1;
    if (idx >= cnt) return -1;
    return nt_set_has(s, nt_u16(t + off + 4 + (size_t)idx * 2));
  }
  if (fmt == 2) {
    if (off + 4 + (size_t)cnt * 6 > len) return -1;
    for (uint16_t i = 0; i < cnt; i++) {
      const uint8_t *rec = t + off + 4 + (size_t)i * 6;
      uint16_t a = nt_u16(rec), b = nt_u16(rec + 2), start = nt_u16(rec + 4);
      if (a > b) return -1;
      uint32_t span = (uint32_t)(b - a) + 1u;
      if (idx >= start && (uint32_t)(idx - start) < span) {
        return nt_set_has(s, (uint16_t)(a + (idx - start)));
      }
    }
    return 0;
  }
  return -1;
}

// Returns glyph class in ClassDef (0 if uncovered), or -1 on error.
static int nt_class_of(const uint8_t *t, size_t len, size_t off, uint16_t g) {
  if (off + 4 > len) return -1;
  uint16_t fmt = nt_u16(t + off);
  if (fmt == 1) {
    uint16_t start = nt_u16(t + off + 2);
    if (off + 6 > len) return -1;
    uint16_t cnt = nt_u16(t + off + 4);
    if (off + 6 + (size_t)cnt * 2 > len) return -1;
    if (g >= start && (uint32_t)(g - start) < cnt) return nt_u16(t + off + 6 + (size_t)(g - start) * 2);
    return 0;
  }
  if (fmt == 2) {
    uint16_t cnt = nt_u16(t + off + 2);
    if (off + 4 + (size_t)cnt * 6 > len) return -1;
    for (uint16_t i = 0; i < cnt; i++) {
      const uint8_t *rec = t + off + 4 + (size_t)i * 6;
      uint16_t a = nt_u16(rec), b = nt_u16(rec + 2), cls = nt_u16(rec + 4);
      if (a > b) return -1;
      if (g >= a && g <= b) return cls;
    }
    return 0;
  }
  return -1;
}

// Returns 1 if any glyph in `s` has class `cls` under ClassDef at `off`, 0 if none, -1 on error.
static int nt_class_hits(const uint8_t *t, size_t len, size_t off, uint16_t cls, const nt_glyph_set *s) {
  for (int i = 0; i < s->n; i++) {
    int c = nt_class_of(t, len, off, s->g[i]);
    if (c < 0) return -1;
    if ((uint16_t)c == cls) return 1;
  }
  return 0;
}

// Returns 1 if feature `tag` is active under `effective_feats` (built by `build_face_feature_settings`)
// or required by `ScriptList.requiredFeatureIndex`. Unknown tags return 1 (fail-closed).
static int nt_ot_feature_active(const char tag[4], int is_required, NSArray<NSDictionary *> *effective_feats) {
  if (is_required) return 1;
  int found = -1;
  if (effective_feats) {
    for (NSDictionary *item in effective_feats) {
      NSString *ft = item[(__bridge id)kCTFontOpenTypeFeatureTag];
      if (ft && ft.length == 4) {
        const char *u = ft.UTF8String;
        if (u && memcmp(u, tag, 4) == 0) {
          found = [item[(__bridge id)kCTFontOpenTypeFeatureValue] intValue] != 0 ? 1 : 0;
        }
      }
    }
  }
  // CoreText ignores value=0 for default-on/required features (e.g. kern, ccmp),
  // so only an explicit non-zero value forces active; 0 falls through to the optional list.
  if (found > 0) return 1;
  // Known optional features that Core Text keeps inactive by default unless explicitly requested.
  if (memcmp(tag, "ss", 2) == 0 && tag[2] >= '0' && tag[2] <= '2' && tag[3] >= '0' && tag[3] <= '9') {
    int n = (tag[2] - '0') * 10 + (tag[3] - '0');
    if (n >= 1 && n <= 20) return 0;
  }
  if (memcmp(tag, "cv", 2) == 0 && tag[2] >= '0' && tag[2] <= '9' && tag[3] >= '0' && tag[3] <= '9') {
    int n = (tag[2] - '0') * 10 + (tag[3] - '0');
    if (n >= 1 && n <= 99) return 0;
  }
  if (memcmp(tag, "jp", 2) == 0 && tag[2] >= '0' && tag[2] <= '9' && tag[3] >= '0' && tag[3] <= '9') return 0;
  static const char *const inactive[] = {
      "frac", "afrc", "dnom", "numr", "sups", "subs", "sinf", "ordn", "smcp", "c2sc", "salt", "case",
      "cpsp", "zero", "onum", "pnum", "tnum", "lnum", "hwid", "fwid", "pwid", "twid", "qwid", "trad",
      "smpl", "titl", "swsh", "cswh", "hist", "dlig", "hlig", "nalt", "ruby", "pcap", "unic", "c2pc",
      "mgrk", "vkrn", "vpal", "vhal", "valt", "vkna", "vert", "vrt2", NULL,
  };
  for (int i = 0; inactive[i]; i++) {
    if (memcmp(tag, inactive[i], 4) == 0) return 0;
  }
  return 1;
}

// Check whether a Context (fmt 1/2/3) or Chaining Context (fmt 1/2/3) or Reverse Chaining (fmt 1) subtable can match
// a string drawn solely from `s`. Returns 1 if it can match (reject), 0 if disjoint (safe), -1 on error (reject).
static int nt_check_context_subtable(const uint8_t *t, size_t len, uint16_t ltype, size_t sp, int is_gpos,
                                     const nt_glyph_set *s) {
  if (sp + 2 > len) return -1;
  uint16_t fmt = nt_u16(t + sp);
  int is_chain = is_gpos ? (ltype == 8) : (ltype == 6);
  int is_rev = (!is_gpos && ltype == 8);
  if (is_rev) {
    if (fmt != 1 || sp + 6 > len) return -1;
    int h = nt_cov_hits(t, len, sp + nt_u16(t + sp + 2), s);
    if (h != 1) return h;
    uint16_t bc = nt_u16(t + sp + 4);
    size_t p = sp + 6;
    if (p + (size_t)bc * 2 + 2 > len) return -1;
    for (uint16_t i = 0; i < bc; i++) {
      h = nt_cov_hits(t, len, sp + nt_u16(t + p + (size_t)i * 2), s);
      if (h != 1) return h;
    }
    p += (size_t)bc * 2;
    uint16_t lc = nt_u16(t + p);
    p += 2;
    if (p + (size_t)lc * 2 > len) return -1;
    for (uint16_t i = 0; i < lc; i++) {
      h = nt_cov_hits(t, len, sp + nt_u16(t + p + (size_t)i * 2), s);
      if (h != 1) return h;
    }
    return 1;
  }
  if (!is_chain) {
    // Context (GSUB 5 / GPOS 7)
    if (fmt == 1) {
      if (sp + 6 > len) return -1;
      size_t cov = sp + nt_u16(t + sp + 2);
      uint16_t rsc = nt_u16(t + sp + 4);
      if (sp + 6 + (size_t)rsc * 2 > len) return -1;
      for (uint16_t ri = 0; ri < rsc; ri++) {
        uint16_t rso = nt_u16(t + sp + 6 + (size_t)ri * 2);
        if (!rso) continue;
        int fh = nt_cov_at_hits(t, len, cov, ri, s);
        if (fh < 0) return -1;
        if (!fh) continue;
        size_t rs = sp + rso;
        if (rs + 2 > len) return -1;
        uint16_t rc = nt_u16(t + rs);
        if (rs + 2 + (size_t)rc * 2 > len) return -1;
        for (uint16_t k = 0; k < rc; k++) {
          size_t rp = rs + nt_u16(t + rs + 2 + (size_t)k * 2);
          if (rp + 4 > len) return -1;
          uint16_t gc = nt_u16(t + rp);
          uint16_t sc = nt_u16(t + rp + 2);
          if (gc == 0 || rp + 4 + (size_t)(gc - 1) * 2 + (size_t)sc * 4 > len) return -1;
          int all = 1;
          for (uint16_t j = 1; j < gc; j++) {
            if (!nt_set_has(s, nt_u16(t + rp + 4 + (size_t)(j - 1) * 2))) {
              all = 0;
              break;
            }
          }
          if (all) return 1;
        }
      }
      return 0;
    }
    if (fmt == 2) {
      if (sp + 8 > len) return -1;
      size_t cov = sp + nt_u16(t + sp + 2);
      int ch = nt_cov_hits(t, len, cov, s);
      if (ch != 1) return ch;
      size_t cls_off = sp + nt_u16(t + sp + 4);
      uint16_t csc = nt_u16(t + sp + 6);
      if (sp + 8 + (size_t)csc * 2 > len) return -1;
      for (uint16_t ci = 0; ci < csc; ci++) {
        uint16_t cso = nt_u16(t + sp + 8 + (size_t)ci * 2);
        if (!cso) continue;
        int fh = nt_class_hits(t, len, cls_off, ci, s);
        if (fh < 0) return -1;
        if (!fh) continue;
        size_t cs = sp + cso;
        if (cs + 2 > len) return -1;
        uint16_t rc = nt_u16(t + cs);
        if (cs + 2 + (size_t)rc * 2 > len) return -1;
        for (uint16_t k = 0; k < rc; k++) {
          size_t rp = cs + nt_u16(t + cs + 2 + (size_t)k * 2);
          if (rp + 4 > len) return -1;
          uint16_t gc = nt_u16(t + rp);
          uint16_t sc = nt_u16(t + rp + 2);
          if (gc == 0 || rp + 4 + (size_t)(gc - 1) * 2 + (size_t)sc * 4 > len) return -1;
          int all = 1;
          for (uint16_t j = 1; j < gc; j++) {
            int mh = nt_class_hits(t, len, cls_off, nt_u16(t + rp + 4 + (size_t)(j - 1) * 2), s);
            if (mh < 0) return -1;
            if (!mh) {
              all = 0;
              break;
            }
          }
          if (all) return 1;
        }
      }
      return 0;
    }
    if (fmt == 3) {
      if (sp + 6 > len) return -1;
      uint16_t gc = nt_u16(t + sp + 2);
      uint16_t sc = nt_u16(t + sp + 4);
      if (gc == 0 || sp + 6 + (size_t)gc * 2 + (size_t)sc * 4 > len) return -1;
      for (uint16_t i = 0; i < gc; i++) {
        int h = nt_cov_hits(t, len, sp + nt_u16(t + sp + 6 + (size_t)i * 2), s);
        if (h != 1) return h;
      }
      return 1;
    }
    return -1;
  }
  // Chaining Context (GSUB 6 / GPOS 8)
  if (fmt == 1) {
    if (sp + 6 > len) return -1;
    size_t cov = sp + nt_u16(t + sp + 2);
    uint16_t rsc = nt_u16(t + sp + 4);
    if (sp + 6 + (size_t)rsc * 2 > len) return -1;
    for (uint16_t ri = 0; ri < rsc; ri++) {
      uint16_t rso = nt_u16(t + sp + 6 + (size_t)ri * 2);
      if (!rso) continue;
      int fh = nt_cov_at_hits(t, len, cov, ri, s);
      if (fh < 0) return -1;
      if (!fh) continue;
      size_t rs = sp + rso;
      if (rs + 2 > len) return -1;
      uint16_t rc = nt_u16(t + rs);
      if (rs + 2 + (size_t)rc * 2 > len) return -1;
      for (uint16_t k = 0; k < rc; k++) {
        size_t rp = rs + nt_u16(t + rs + 2 + (size_t)k * 2);
        size_t p = rp;
        if (p + 2 > len) return -1;
        uint16_t bc = nt_u16(t + p);
        p += 2;
        if (p + (size_t)bc * 2 + 2 > len) return -1;
        int all = 1;
        for (uint16_t i = 0; i < bc; i++) {
          if (!nt_set_has(s, nt_u16(t + p + (size_t)i * 2))) {
            all = 0;
            break;
          }
        }
        p += (size_t)bc * 2;
        uint16_t ic = nt_u16(t + p);
        p += 2;
        if (ic == 0 || p + (size_t)(ic - 1) * 2 + 2 > len) return -1;
        for (uint16_t i = 1; all && i < ic; i++) {
          if (!nt_set_has(s, nt_u16(t + p + (size_t)(i - 1) * 2))) {
            all = 0;
            break;
          }
        }
        p += (size_t)(ic - 1) * 2;
        uint16_t lc = nt_u16(t + p);
        p += 2;
        if (p + (size_t)lc * 2 > len) return -1;
        for (uint16_t i = 0; all && i < lc; i++) {
          if (!nt_set_has(s, nt_u16(t + p + (size_t)i * 2))) {
            all = 0;
            break;
          }
        }
        if (all) return 1;
      }
    }
    return 0;
  }
  if (fmt == 2) {
    if (sp + 12 > len) return -1;
    size_t cov = sp + nt_u16(t + sp + 2);
    int ch = nt_cov_hits(t, len, cov, s);
    if (ch != 1) return ch;
    uint16_t bc_off_r = nt_u16(t + sp + 4);
    uint16_t ic_off_r = nt_u16(t + sp + 6);
    uint16_t lc_off_r = nt_u16(t + sp + 8);
    size_t bc_off = sp + bc_off_r;
    size_t ic_off = sp + ic_off_r;
    size_t lc_off = sp + lc_off_r;
    uint16_t csc = nt_u16(t + sp + 10);
    if (sp + 12 + (size_t)csc * 2 > len) return -1;
    for (uint16_t ci = 0; ci < csc; ci++) {
      uint16_t cso = nt_u16(t + sp + 12 + (size_t)ci * 2);
      if (!cso) continue;
      // First input glyph must be in Coverage ∩ S ∩ InputClass(ci).
      int fh = 0;
      for (int gi = 0; gi < s->n; gi++) {
        int icls = nt_class_of(t, len, ic_off, s->g[gi]);
        if (icls < 0) return -1;
        if ((uint16_t)icls == ci) {
          nt_glyph_set one = {.n = 1};
          one.g[0] = s->g[gi];
          int h = nt_cov_hits(t, len, cov, &one);
          if (h < 0) return -1;
          if (h) {
            fh = 1;
            break;
          }
        }
      }
      if (!fh) continue;
      size_t cs = sp + cso;
      if (cs + 2 > len) return -1;
      uint16_t rc = nt_u16(t + cs);
      if (cs + 2 + (size_t)rc * 2 > len) return -1;
      for (uint16_t k = 0; k < rc; k++) {
        size_t rp = cs + nt_u16(t + cs + 2 + (size_t)k * 2);
        size_t p = rp;
        if (p + 2 > len) return -1;
        uint16_t bc = nt_u16(t + p);
        p += 2;
        if (p + (size_t)bc * 2 + 2 > len) return -1;
        int all = 1;
        for (uint16_t i = 0; i < bc; i++) {
          int mh = nt_class_hits(t, len, bc_off, nt_u16(t + p + (size_t)i * 2), s);
          if (mh < 0) return -1;
          if (!mh) {
            all = 0;
            break;
          }
        }
        p += (size_t)bc * 2;
        uint16_t ic = nt_u16(t + p);
        p += 2;
        if (ic == 0 || p + (size_t)(ic - 1) * 2 + 2 > len) return -1;
        for (uint16_t i = 1; all && i < ic; i++) {
          int mh = nt_class_hits(t, len, ic_off, nt_u16(t + p + (size_t)(i - 1) * 2), s);
          if (mh < 0) return -1;
          if (!mh) {
            all = 0;
            break;
          }
        }
        p += (size_t)(ic - 1) * 2;
        uint16_t lc = nt_u16(t + p);
        p += 2;
        if (p + (size_t)lc * 2 > len) return -1;
        for (uint16_t i = 0; all && i < lc; i++) {
          int mh = nt_class_hits(t, len, lc_off, nt_u16(t + p + (size_t)i * 2), s);
          if (mh < 0) return -1;
          if (!mh) {
            all = 0;
            break;
          }
        }
        if (all) return 1;
      }
    }
    return 0;
  }
  if (fmt == 3) {
    size_t p = sp + 2;
    if (p + 2 > len) return -1;
    uint16_t bc = nt_u16(t + p);
    p += 2;
    if (p + (size_t)bc * 2 + 2 > len) return -1;
    for (uint16_t i = 0; i < bc; i++) {
      int h = nt_cov_hits(t, len, sp + nt_u16(t + p + (size_t)i * 2), s);
      if (h != 1) return h;
    }
    p += (size_t)bc * 2;
    uint16_t ic = nt_u16(t + p);
    p += 2;
    if (ic == 0 || p + (size_t)ic * 2 + 2 > len) return -1;
    for (uint16_t i = 0; i < ic; i++) {
      int h = nt_cov_hits(t, len, sp + nt_u16(t + p + (size_t)i * 2), s);
      if (h != 1) return h;
    }
    p += (size_t)ic * 2;
    uint16_t lc = nt_u16(t + p);
    p += 2;
    if (p + (size_t)lc * 2 > len) return -1;
    for (uint16_t i = 0; i < lc; i++) {
      int h = nt_cov_hits(t, len, sp + nt_u16(t + p + (size_t)i * 2), s);
      if (h != 1) return h;
    }
    return 1;
  }
  return -1;
}

// Collect active SingleSubst (Type 1) target glyphs into `s` (bounded at 64 glyphs).
// Returns 1 on success (added if any changed), -1 on error/overflow.
static int nt_gsub_single_closure(const uint8_t *t, size_t len, size_t sp, nt_glyph_set *s, int *changed) {
  if (sp + 6 > len) return -1;
  uint16_t fmt = nt_u16(t + sp);
  size_t cov = sp + nt_u16(t + sp + 2);
  if (cov + 4 > len) return -1;
  uint16_t cfmt = nt_u16(t + cov);
  uint16_t ccnt = nt_u16(t + cov + 2);
  if (fmt == 1) {
    int16_t delta = (int16_t)nt_u16(t + sp + 4);
    int n0 = s->n;
    for (int i = 0; i < n0; i++) {
      nt_glyph_set one = {.n = 1};
      one.g[0] = s->g[i];
      int h = nt_cov_hits(t, len, cov, &one);
      if (h < 0) return -1;
      if (h) {
        uint16_t out_g = (uint16_t)(s->g[i] + delta);
        int a = nt_set_add(s, out_g);
        if (a < 0) return -1;
        if (a > 0) *changed = 1;
      }
    }
    return 1;
  }
  if (fmt == 2) {
    uint16_t gcnt = nt_u16(t + sp + 4);
    if (sp + 6 + (size_t)gcnt * 2 > len) return -1;
    if (cfmt == 1) {
      if (cov + 4 + (size_t)ccnt * 2 > len) return -1;
      for (uint16_t i = 0; i < ccnt && i < gcnt; i++) {
        if (nt_set_has(s, nt_u16(t + cov + 4 + (size_t)i * 2))) {
          int a = nt_set_add(s, nt_u16(t + sp + 6 + (size_t)i * 2));
          if (a < 0) return -1;
          if (a > 0) *changed = 1;
        }
      }
      return 1;
    }
    if (cfmt == 2) {
      if (cov + 4 + (size_t)ccnt * 6 > len) return -1;
      for (uint16_t r = 0; r < ccnt; r++) {
        const uint8_t *rec = t + cov + 4 + (size_t)r * 6;
        uint16_t a = nt_u16(rec), b = nt_u16(rec + 2), start = nt_u16(rec + 4);
        if (a > b) return -1;
        for (int k = 0; k < s->n; k++) {
          if (s->g[k] >= a && s->g[k] <= b) {
            uint32_t idx = (uint32_t)start + (uint32_t)(s->g[k] - a);
            if (idx >= gcnt) return -1;
            int ad = nt_set_add(s, nt_u16(t + sp + 6 + idx * 2));
            if (ad < 0) return -1;
            if (ad > 0) *changed = 1;
          }
        }
      }
      return 1;
    }
    return -1;
  }
  return -1;
}

static int nt_check_gsub_sub(const uint8_t *t, size_t len, uint16_t ltype, size_t sp, const nt_glyph_set *s, int depth) {
  if (depth > 2 || sp + 2 > len) return -1;
  if (ltype == 7) {
    if (sp + 8 > len || nt_u16(t + sp) != 1) return -1;
    return nt_check_gsub_sub(t, len, nt_u16(t + sp + 2), sp + nt_u32(t + sp + 4), s, depth + 1);
  }
  if (ltype == 1) return 0;
  if (ltype == 2 || ltype == 3) {
    if (sp + 4 > len) return -1;
    return nt_cov_hits(t, len, sp + nt_u16(t + sp + 2), s);
  }
  if (ltype == 4) {
    if (sp + 6 > len || nt_u16(t + sp) != 1) return -1;
    size_t cov = sp + nt_u16(t + sp + 2);
    uint16_t scnt = nt_u16(t + sp + 4);
    if (sp + 6 + (size_t)scnt * 2 > len) return -1;
    for (uint16_t si = 0; si < scnt; si++) {
      int fh = nt_cov_at_hits(t, len, cov, si, s);
      if (fh < 0) return -1;
      if (!fh) continue;
      size_t ls = sp + nt_u16(t + sp + 6 + (size_t)si * 2);
      if (ls + 2 > len) return -1;
      uint16_t lcnt = nt_u16(t + ls);
      if (ls + 2 + (size_t)lcnt * 2 > len) return -1;
      for (uint16_t k = 0; k < lcnt; k++) {
        size_t lp = ls + nt_u16(t + ls + 2 + (size_t)k * 2);
        if (lp + 4 > len) return -1;
        uint16_t cc = nt_u16(t + lp + 2);
        if (cc == 0 || lp + 4 + (size_t)(cc - 1) * 2 > len) return -1;
        int all = 1;
        for (uint16_t c = 1; c < cc; c++) {
          if (!nt_set_has(s, nt_u16(t + lp + 4 + (size_t)(c - 1) * 2))) {
            all = 0;
            break;
          }
        }
        if (all) return 1;
      }
    }
    return 0;
  }
  if (ltype == 5 || ltype == 6 || ltype == 8) {
    return nt_check_context_subtable(t, len, ltype, sp, 0, s);
  }
  return -1;
}

typedef struct {
  int present;
  int valid;
  const uint8_t *data;
  size_t len;
  uint16_t class_off;
} nt_gdef_info;

static int nt_check_gpos_sub(const uint8_t *t, size_t len, uint16_t ltype, uint16_t lflag, size_t sp,
                             const nt_glyph_set *s, const nt_gdef_info *gdef, int depth) {
  if (depth > 2 || sp + 2 > len) return -1;
  if (ltype == 9) {
    if (sp + 8 > len || nt_u16(t + sp) != 1) return -1;
    return nt_check_gpos_sub(t, len, nt_u16(t + sp + 2), lflag, sp + nt_u32(t + sp + 4), s, gdef, depth + 1);
  }
  if (ltype == 1) {
    if (sp + 6 > len) return -1;
    uint16_t fmt = nt_u16(t + sp);
    if (fmt != 1 && fmt != 2) return -1;
    int h = nt_cov_hits(t, len, sp + nt_u16(t + sp + 2), s);
    if (h <= 0) return h;
    uint16_t vf = nt_u16(t + sp + 4);
    return (vf & ~0x0044u) == 0 ? 0 : 1;
  }
  if (ltype == 2) {
    if (sp + 8 > len) return -1;
    uint16_t fmt = nt_u16(t + sp);
    if (fmt != 1 && fmt != 2) return -1;
    int h = nt_cov_hits(t, len, sp + nt_u16(t + sp + 2), s);
    if (h <= 0) return h;
    uint16_t vf1 = nt_u16(t + sp + 4);
    uint16_t vf2 = nt_u16(t + sp + 6);
    if (vf2 != 0 || (vf1 & ~0x0044u) != 0) return 1;
    uint16_t lf = (uint16_t)(lflag & 0xFF1Eu);
    if (lf == 0) return 0;
    if ((lf & 0xFF10u) != 0) return 1;
    if (!gdef || !gdef->valid) return -1;
    if (gdef->present && gdef->class_off != 0) {
      for (int i = 0; i < s->n; i++) {
        int cls = nt_class_of(gdef->data, gdef->len, gdef->class_off, s->g[i]);
        if (cls < 0) return -1;
        if (((lf & 0x0002u) && cls == 1) || ((lf & 0x0004u) && cls == 2) || ((lf & 0x0008u) && cls == 3)) return 1;
      }
      return 0;
    }
    return ((lf & 0x000Eu) == 0x0008u) ? 0 : 1;
  }
  if (ltype == 3) {
    if (sp + 4 > len) return -1;
    return nt_cov_hits(t, len, sp + nt_u16(t + sp + 2), s);
  }
  if (ltype == 4 || ltype == 5 || ltype == 6) {
    if (sp + 6 > len) return -1;
    int h1 = nt_cov_hits(t, len, sp + nt_u16(t + sp + 2), s);
    int h2 = nt_cov_hits(t, len, sp + nt_u16(t + sp + 4), s);
    if (h1 < 0 || h2 < 0) return -1;
    return (h1 && h2) ? 1 : 0;
  }
  if (ltype == 7 || ltype == 8) {
    return nt_check_context_subtable(t, len, ltype, sp, 1, s);
  }
  return -1;
}

static int nt_collect_required_features(const uint8_t *t, size_t len, uint16_t script_off, uint16_t fcnt,
                                        uint8_t *req_feat) {
  if (script_off + 2 > len) return 0;
  uint16_t scnt = nt_u16(t + script_off);
  if (script_off + 2 + (size_t)scnt * 6 > len) return 0;
  for (uint16_t si = 0; si < scnt; si++) {
    size_t sc = script_off + nt_u16(t + script_off + 2 + (size_t)si * 6 + 4);
    if (sc + 4 > len) return 0;
    uint16_t def_ls_rel = nt_u16(t + sc);
    if (def_ls_rel != 0) {
      size_t ls = sc + def_ls_rel;
      if (ls + 6 > len) return 0;
      uint16_t rfi = nt_u16(t + ls + 2);
      if (rfi != 0xFFFFu) {
        if (rfi >= fcnt) return 0;
        req_feat[rfi] = 1;
      }
    }
    uint16_t lscnt = nt_u16(t + sc + 2);
    if (sc + 4 + (size_t)lscnt * 6 > len) return 0;
    for (uint16_t li = 0; li < lscnt; li++) {
      size_t ls = sc + nt_u16(t + sc + 4 + (size_t)li * 6 + 4);
      if (ls + 6 > len) return 0;
      uint16_t rfi = nt_u16(t + ls + 2);
      if (rfi != 0xFFFFu) {
        if (rfi >= fcnt) return 0;
        req_feat[rfi] = 1;
      }
    }
  }
  return 1;
}

static int nt_collect_active_lookups(const uint8_t *t, size_t len, uint16_t script_off, uint16_t feat_off,
                                     uint16_t lcnt, uint8_t *active, NSArray<NSDictionary *> *effective_feats) {
  if (feat_off + 2 > len) return 0;
  uint16_t fcnt = nt_u16(t + feat_off);
  if (feat_off + 2 + (size_t)fcnt * 6 > len) return 0;
  uint8_t *req_feat = fcnt ? calloc(fcnt, 1) : NULL;
  if (fcnt && !req_feat) return 0;
  if (!nt_collect_required_features(t, len, script_off, fcnt, req_feat)) {
    free(req_feat);
    return 0;
  }
  for (uint16_t fi = 0; fi < fcnt; fi++) {
    const uint8_t *rec = t + feat_off + 2 + (size_t)fi * 6;
    char tag[4];
    memcpy(tag, rec, 4);
    if (!nt_ot_feature_active(tag, req_feat ? req_feat[fi] : 0, effective_feats)) continue;
    size_t fp = feat_off + nt_u16(rec + 4);
    if (fp + 4 > len) {
      free(req_feat);
      return 0;
    }
    uint16_t lc = nt_u16(t + fp + 2);
    if (fp + 4 + (size_t)lc * 2 > len) {
      free(req_feat);
      return 0;
    }
    for (uint16_t j = 0; j < lc; j++) {
      uint16_t li = nt_u16(t + fp + 4 + (size_t)j * 2);
      if (li >= lcnt) {
        free(req_feat);
        return 0;
      }
      active[li] = 1;
    }
  }
  free(req_feat);
  return 1;
}

static int nt_check_ot_table(CTFontRef f, CTFontTableTag ttag, int is_gpos, nt_glyph_set *s,
                             NSArray<NSDictionary *> *effective_feats, const nt_gdef_info *gdef) {
  CFDataRef d = CTFontCopyTable(f, ttag, kCTFontTableOptionNoOptions);
  if (!d) return 1;
  const uint8_t *t = CFDataGetBytePtr(d);
  size_t len = (size_t)CFDataGetLength(d);
  int ok = 0;
  if (len < 10) goto out;
  uint16_t maj = nt_u16(t), min_ = nt_u16(t + 2);
  if (maj != 1 || min_ > 1) goto out;
  if (min_ == 1) {
    if (len < 14 || nt_u32(t + 10) != 0) goto out;
  }
  uint16_t script_off = nt_u16(t + 4), feat_off = nt_u16(t + 6), lookup_off = nt_u16(t + 8);
  if (lookup_off + 2 > len) goto out;
  uint16_t lcnt = nt_u16(t + lookup_off);
  if (lookup_off + 2 + (size_t)lcnt * 2 > len) goto out;
  uint8_t *active = lcnt ? calloc(lcnt, 1) : NULL;
  if (lcnt && !active) goto out;
  if (!nt_collect_active_lookups(t, len, script_off, feat_off, lcnt, active, effective_feats)) {
    free(active);
    goto out;
  }
  if (!is_gpos) {
    // Expand `s` with any active SingleSubst (Type 1) targets so Type 1 -> Type 4/6 chains cannot hide.
    int changed = 1;
    for (int iter = 0; changed && iter < 8; iter++) {
      changed = 0;
      for (uint16_t li = 0; li < lcnt; li++) {
        if (!active[li]) continue;
        size_t lp = lookup_off + nt_u16(t + lookup_off + 2 + (size_t)li * 2);
        if (lp + 6 > len) {
          free(active);
          goto out;
        }
        uint16_t ltype = nt_u16(t + lp), scnt = nt_u16(t + lp + 4);
        if (lp + 6 + (size_t)scnt * 2 > len) {
          free(active);
          goto out;
        }
        for (uint16_t si = 0; si < scnt; si++) {
          size_t sp = lp + nt_u16(t + lp + 6 + (size_t)si * 2);
          uint16_t et = ltype;
          size_t esp = sp;
          if (ltype == 7) {
            if (sp + 8 > len || nt_u16(t + sp) != 1) {
              free(active);
              goto out;
            }
            et = nt_u16(t + sp + 2);
            esp = sp + nt_u32(t + sp + 4);
          }
          if (et == 1 && nt_gsub_single_closure(t, len, esp, s, &changed) < 0) {
            free(active);
            goto out;
          }
        }
      }
    }
    if (changed) {
      free(active);
      goto out;
    }
  }
  for (uint16_t li = 0; li < lcnt; li++) {
    if (!active[li]) continue;
    size_t lp = lookup_off + nt_u16(t + lookup_off + 2 + (size_t)li * 2);
    if (lp + 6 > len) {
      free(active);
      goto out;
    }
    uint16_t ltype = nt_u16(t + lp), lflag = nt_u16(t + lp + 2), scnt = nt_u16(t + lp + 4);
    if (lp + 6 + (size_t)scnt * 2 > len) {
      free(active);
      goto out;
    }
    for (uint16_t si = 0; si < scnt; si++) {
      size_t sp = lp + nt_u16(t + lp + 6 + (size_t)si * 2);
      int hit = is_gpos ? nt_check_gpos_sub(t, len, ltype, lflag, sp, s, gdef, 0)
                        : nt_check_gsub_sub(t, len, ltype, sp, s, 0);
      if (hit != 0) {
        free(active);
        goto out;
      }
    }
  }
  free(active);
  ok = 1;
out:
  CFRelease(d);
  return ok;
}

static int nt_check_aat_tables(CTFontRef f, const nt_glyph_set *s) {
  // Legacy `mort` table: fail-closed if present.
  CFDataRef mort = CTFontCopyTable(f, kCTFontTableMort, kCTFontTableOptionNoOptions);
  if (mort) {
    size_t mlen = (size_t)CFDataGetLength(mort);
    CFRelease(mort);
    if (mlen > 0) return 0;
  }
  // `morx`: fail-closed on unknown version/type or active non-empty state-machine subtable that can touch `s`.
  CFDataRef morx = CTFontCopyTable(f, kCTFontTableMorx, kCTFontTableOptionNoOptions);
  if (morx) {
    const uint8_t *t = CFDataGetBytePtr(morx);
    size_t len = (size_t)CFDataGetLength(morx);
    int ok = 0;
    if (len >= 8) {
      uint16_t maj = nt_u16(t);
      uint32_t nchains = nt_u32(t + 4);
      if (maj == 2 || maj == 3) {
        size_t pos = 8;
        ok = 1;
        for (uint32_t ci = 0; ci < nchains && ok; ci++) {
          if (pos + 16 > len) {
            ok = 0;
            break;
          }
          uint32_t clen = nt_u32(t + pos + 4);
          uint32_t nfeat = nt_u32(t + pos + 8);
          uint32_t nsub = nt_u32(t + pos + 12);
          if (clen < 16 || pos + clen > len || (size_t)nfeat * 12 > clen - 16) {
            ok = 0;
            break;
          }
          size_t spos = pos + 16 + (size_t)nfeat * 12;
          for (uint32_t si = 0; si < nsub && ok; si++) {
            if (spos + 12 > pos + clen) {
              ok = 0;
              break;
            }
            uint32_t slen = nt_u32(t + spos);
            uint32_t cov = nt_u32(t + spos + 4);
            uint32_t type = cov & 0xFFu;
            if (slen < 12 || spos + slen > pos + clen) {
              ok = 0;
              break;
            }
            // Non-contextual glyph substitution (type 4) is a 1:1 mapping already reflected in single-char shaping.
            if (type != 4) {
              (void)s;
              ok = 0;
              break;
            }
            spos += slen;
          }
          pos += clen;
        }
      }
    }
    CFRelease(morx);
    if (!ok) return 0;
  }
  // `kerx`: allow pure pairwise formats 0/2/6 (no cross-stream / variation tuples); reject state-machine 1/4.
  CFDataRef kerx = CTFontCopyTable(f, kCTFontTableKerx, kCTFontTableOptionNoOptions);
  if (kerx) {
    const uint8_t *t = CFDataGetBytePtr(kerx);
    size_t len = (size_t)CFDataGetLength(kerx);
    int ok = 0;
    if (len >= 8) {
      uint16_t maj = nt_u16(t);
      uint32_t ntables = nt_u32(t + 4);
      if (maj == 2 || maj == 3 || maj == 4) {
        size_t pos = 8;
        ok = 1;
        for (uint32_t ti = 0; ti < ntables && ok; ti++) {
          if (pos + 12 > len) {
            ok = 0;
            break;
          }
          uint32_t tlen = nt_u32(t + pos);
          uint32_t cov = nt_u32(t + pos + 4);
          uint32_t ntuple = nt_u32(t + pos + 8);
          uint32_t fmt = cov & 0xFFu;
          if (tlen < 12 || pos + tlen > len || ntuple > 1 || (cov & 0x40000000u)) {
            ok = 0;
            break;
          }
          if (fmt != 0 && fmt != 2 && fmt != 6) {
            ok = 0;
            break;
          }
          pos += tlen;
        }
      }
    }
    CFRelease(kerx);
    if (!ok) return 0;
  }
  // Legacy `kern`: allow pure pairwise formats 0/2/3 (no cross-stream); reject state-machine format 1 or unknown.
  CFDataRef kern = CTFontCopyTable(f, kCTFontTableKern, kCTFontTableOptionNoOptions);
  if (kern) {
    const uint8_t *t = CFDataGetBytePtr(kern);
    size_t len = (size_t)CFDataGetLength(kern);
    int ok = 0;
    if (len >= 4) {
      uint16_t ver = nt_u16(t);
      if (ver == 0) {
        uint16_t ntables = nt_u16(t + 2);
        size_t pos = 4;
        ok = 1;
        for (uint16_t ti = 0; ti < ntables && ok; ti++) {
          if (pos + 6 > len) {
            ok = 0;
            break;
          }
          uint16_t tlen = nt_u16(t + pos + 2);
          uint16_t cov = nt_u16(t + pos + 4);
          uint16_t fmt = cov >> 8;
          if (tlen < 6 || pos + tlen > len || (cov & 0x0004u) || (fmt != 0 && fmt != 2)) {
            ok = 0;
            break;
          }
          pos += tlen;
        }
      } else if (ver == 1 && len >= 8) {
        uint32_t ntables = nt_u32(t + 4);
        size_t pos = 8;
        ok = 1;
        for (uint32_t ti = 0; ti < ntables && ok; ti++) {
          if (pos + 8 > len) {
            ok = 0;
            break;
          }
          uint32_t tlen = nt_u32(t + pos);
          uint16_t cov = nt_u16(t + pos + 4);
          uint16_t fmt = cov & 0xFFu;
          if (tlen < 8 || pos + tlen > len || (cov & 0x4000u) || (fmt != 0 && fmt != 2 && fmt != 3)) {
            ok = 0;
            break;
          }
          pos += tlen;
        }
      }
    }
    CFRelease(kern);
    if (!ok) return 0;
  }
  return 1;
}

int32_t mb_host_shape_num_table_ok(double size, int32_t weight, int32_t style, const char *chars, int32_t len) {
  if (!chars || len <= 0 || len > 64 || !isfinite(size) || size <= 0.0) return 0;
  if ((style & 128) != 0) return 0;
  font_entry *fe = font_entry_for(size, weight, style);
  if (!fe || !fe->font || fe->feat_frac) return 0;
  CTFontRef f = fe->font;
  nt_glyph_set s = {.n = 0};
  for (int32_t i = 0; i < len; i++) {
    unsigned char ch = (unsigned char)chars[i];
    if (ch < 0x20 || ch > 0x7E) return 0;
    unichar uc = (unichar)ch;
    CGGlyph cmap_g = 0;
    if (!CTFontGetGlyphsForCharacters(f, &uc, &cmap_g, 1) || cmap_g == 0 || nt_set_add(&s, cmap_g) < 0) return 0;
    CFStringRef cs = CFStringCreateWithCharactersNoCopy(NULL, &uc, 1, kCFAllocatorNull);
    CTLineRef line = make_line_cached_entry(cs, fe, style);
    int single_ok = 0;
    CGGlyph g = 0;
    if (line) {
      CFArrayRef runs = CTLineGetGlyphRuns(line);
      if (CFArrayGetCount(runs) == 1) {
        CTRunRef run = CFArrayGetValueAtIndex(runs, 0);
        CTRunStatus st = CTRunGetStatus(run);
        CTFontRef rf = (CTFontRef)CFDictionaryGetValue(CTRunGetAttributes(run), kCTFontAttributeName);
        if (!(st & (kCTRunStatusRightToLeft | kCTRunStatusNonMonotonic | kCTRunStatusHasNonIdentityMatrix)) &&
            CTRunGetGlyphCount(run) == 1 && (rf == f || (rf && CFEqual(rf, f)))) {
          CTRunGetGlyphs(run, CFRangeMake(0, 1), &g);
          single_ok = (g != 0);
        }
      }
      CFRelease(line);
    }
    CFRelease(cs);
    if (!single_ok || nt_set_add(&s, g) < 0) return 0;
  }
  NSArray *descs = nil, *fb_descs = nil;
  NSArray<NSNumber *> *ws = nil, *fb_ws = nil;
  NSArray<NSDictionary *> *feats = nil;
  font_snap fs = font_snap_of(style, &descs, &ws, &feats, &fb_descs, &fb_ws, false);
  NSArray<NSDictionary *> *effective_feats = build_face_feature_settings(
      fs.face, fs.no_lig, (style & 8) != 0, fs.feat_set, feats, (style & 32) != 0, (style & 64) != 0,
      (style & 128) != 0);
  nt_gdef_info gdef = {.present = 0, .valid = 1, .data = NULL, .len = 0, .class_off = 0};
  CFDataRef gdef_d = CTFontCopyTable(f, kCTFontTableGDEF, kCTFontTableOptionNoOptions);
  if (gdef_d) {
    const uint8_t *gt = CFDataGetBytePtr(gdef_d);
    size_t glen = (size_t)CFDataGetLength(gdef_d);
    gdef.present = 1;
    gdef.valid = 0;
    if (glen >= 12 && nt_u16(gt) == 1) {
      uint16_t gmin = nt_u16(gt + 2);
      if (gmin == 0 || gmin == 2 || (gmin == 3 && glen >= 14)) {
        gdef.valid = 1;
        gdef.data = gt;
        gdef.len = glen;
        gdef.class_off = nt_u16(gt + 4);
      }
    }
  }
  int ok = nt_check_ot_table(f, kCTFontTableGSUB, 0, &s, effective_feats, &gdef) &&
           nt_check_ot_table(f, kCTFontTableGPOS, 1, &s, effective_feats, &gdef) && nt_check_aat_tables(f, &s);
  if (gdef_d) CFRelease(gdef_d);
  return ok;
}

// Whether Core Text's own spacing of Chinese and Japanese words is left out (INVAR_AUTOSPACE=off or =invar takes
// priority over runtime mb_host_set_host_autospace): the line said to be English, where Core Text (macOS 27) puts
// no room between Han and a Latin letter and sets no full-width mark closer, its letters kerned as before.
static int autospace_override = 1;  // 0: off, 1: on (default)

static int env_said = -1;  // -1: unset, 0: forced on, 1: forced off
static pthread_once_t env_said_once = PTHREAD_ONCE_INIT;
static void env_said_read(void) {
  const char *v = invar_getenv("INVAR_AUTOSPACE");
  if (!v || !*v) env_said = -1;
  else env_said = (strcmp(v, "off") == 0 || strcmp(v, "invar") == 0) ? 1 : 0;
}

// (the frames' thread's; else under key_lock)
static int unspaced(void) {
  pthread_once(&env_said_once, env_said_read);
  if (env_said >= 0) return env_said;
  return autospace_override == 0 ? 1 : 0;
}

void mb_host_set_host_autospace(int32_t on) {
  int next = on ? 1 : 0;
  if (autospace_override == next) return;
  pthread_mutex_lock(&key_lock);
  autospace_override = next;
  uint32_t changed = face_changed_locked(0);
  pthread_mutex_unlock(&key_lock);
  face_changed_after(changed);
}

static bool style_no_ligatures(int style) {
  if (style & 8) return true;
  int face = face_id(style);
  return face > 0 && face_no_lig[face];
}

// The attributes a line is shaped and drawn with in font `f`: no ligatures where `no_lig` (style & 8 or per-face
// ligatures disabled), said to be English where `no_autospace` (unspaced).
static NSMutableDictionary *make_line_attrs(CTFontRef f, bool no_lig, bool no_autospace) {
  NSMutableDictionary *attrs = [@{
    (__bridge id)kCTFontAttributeName : (__bridge id)f,
    (__bridge id)kCTForegroundColorFromContextAttributeName : @YES,
  } mutableCopy];
  if (no_lig) attrs[(__bridge id)kCTLigatureAttributeName] = @0;
  if (no_autospace) attrs[(__bridge id)kCTLanguageAttributeName] = @"en";
  return attrs;
}

// The line flags of `style` as things are now: 1 no ligatures, 2 said to be English.
static int line_flags(int style) { return (style_no_ligatures(style) ? 1 : 0) | (unspaced() ? 2 : 0); }

// fe's attributes for `flags` (line_flags), built once while its font stays in the table (font_cache_clear).
static CFDictionaryRef line_attrs_for(font_entry *fe, int flags) {
  if (!fe->line_attrs[flags]) {
    NSMutableDictionary *attrs = make_line_attrs(fe->font, (flags & 1) != 0, (flags & 2) != 0);
    fe->line_attrs[flags] = (__bridge_retained CFDictionaryRef)[attrs copy];
  }
  return fe->line_attrs[flags];
}

// `s` as a line set with `attrs`. (An NSAttributedString, not CFAttributedStringCreate: with ligatures off, macOS 27's
// Core Text shapes a CFAttributedStringCreate string some 6x slower, 30us against 5us for a 12-letter line.)
static CTLineRef make_line_attrs_of(NSString *s, CFDictionaryRef attrs) {
  NSAttributedString *as = [[NSAttributedString alloc] initWithString:s attributes:(__bridge NSDictionary *)attrs];
  return CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)as);
}

static CTLineRef make_line_with(NSString *s, CTFontRef f, bool no_lig, bool no_autospace) {
  return make_line_attrs_of(s, (__bridge CFDictionaryRef)make_line_attrs(f, no_lig, no_autospace));
}

static CTLineRef make_line(NSString *s, CTFontRef f, int style) {
  return make_line_with(s, f, style_no_ligatures(style), unspaced() != 0);
}

// What intern_key answers where the guard it was asked under no longer holds: nothing made (never a key).
#define KEY_STALE INT_MIN

// The most keys a thread shaping off the frames' one keeps of its own (shape_ctx's local_keys), all let go past it
#define LOCAL_KEYS_MOST 4096
// (the frames' thread's) how many times intern_key took key_lock: a test's count of keys found again without it
static long key_lock_main_takes;

static void local_keys_clear(shape_ctx *c) {
  if (c->local_keys) [(__bridge NSMutableDictionary *)c->local_keys removeAllObjects];
}

static void local_keys_free(shape_ctx *c) {
  if (c->local_keys) CFRelease(c->local_keys);
  c->local_keys = NULL;
}

// (intern_key's: the key of string `k` in the table every thread shares, found or made under key_lock)
static int intern_shared(NSString *k, NSString *cluster, double size, int weight, int style, double dx,
                         CGGlyph alternate, const shape_guard *g) {
  pthread_mutex_lock(&key_lock);
  if (!g) key_lock_main_takes++;
  if (g && !guard_holds(g)) {
    pthread_mutex_unlock(&key_lock);
    return KEY_STALE;
  }
  if (!keys) keys = [NSMutableDictionary new];
  NSNumber *n = keys[k];
  if (n) {
    int got = n.intValue;
    pthread_mutex_unlock(&key_lock);
    return got;
  }
  int id_ = atomic_load_explicit(&n_entries, memory_order_relaxed);
  int p = id_ >> KEY_PAGE_SHIFT, o = id_ & (KEY_PAGE_SIZE - 1);
  if (id_ >= KEYS_CAP) {
    pthread_mutex_unlock(&key_lock);
    return g ? KEY_STALE : -1;
  }
  if (!entries_pages[p]) {
    glyph_entry *ep = malloc(sizeof(glyph_entry) * KEY_PAGE_SIZE);
    CFStringRef *tp = malloc(sizeof(CFStringRef) * KEY_PAGE_SIZE);
    if (!ep || !tp) {
      free(ep);
      free(tp);
      pthread_mutex_unlock(&key_lock);
      return g ? KEY_STALE : -1;
    }
    entries_pages[p] = ep;
    texts_pages[p] = tp;
  }
  entries_pages[p][o] = (glyph_entry){size, weight, style, 0, 0, 0, 0, 0, dx, 0, 0, alternate};
  texts_pages[p][o] = (CFStringRef)CFBridgingRetain([cluster copy]);
  keys[k] = @(id_);
  atomic_store_explicit(&n_entries, id_ + 1, memory_order_release);
  pthread_mutex_unlock(&key_lock);
  return id_;
}


// The key of `cluster` at this size, weight and style, set `dx` closer in its line, in its face's generation `fg`:
// found, or made (an entry and its text put in its page before n_entries is moved past it). -1 where the table is full
// (KEYS_CAP: nothing drawn of it); KEY_STALE, nothing made, where `g` (a thread shaping off the frames' one) no longer
// holds once the lock is taken: never a key of the faces or table it began with put in another's. A key `c` found or
// made before, in the table it keeps them for, is found again in its own (local_keys) with no lock taken.
static int intern_key(shape_ctx *c, NSString *cluster, double size, int weight, int style, double dx, int fg,
                      CGGlyph alternate, const shape_guard *g) {
  NSString *k = (dx == 0 && fg == 0)
                    ? [NSString stringWithFormat:@"%@\x01%g\x01%d\x01%d", cluster, size, weight, style]
                    : [NSString stringWithFormat:@"%@\x01%g\x01%d\x01%d\x01%.3f\x01%d", cluster, size, weight, style, dx, fg];
  if (alternate) k = [k stringByAppendingFormat:@"#%u", alternate];
  NSMutableDictionary<NSString *, NSNumber *> *local = (__bridge NSMutableDictionary *)c->local_keys;
  NSNumber *mine = local[k];
  if (mine) return mine.intValue;
  int got = intern_shared(k, cluster, size, weight, style, dx, alternate, g);
  if (got >= 0) {
    if (!local) {
      local = [NSMutableDictionary new];
      c->local_keys = (__bridge_retained void *)local;
    } else if (g && local.count >= LOCAL_KEYS_MOST) {
      // (a thread shaping off the frames' one keeps at most so many; the frames' thread all it found until keys_sweep,
      // which the shared table's own bound, KEYS_MOST, moves on)
      [local removeAllObjects];
    }
    local[k] = @(got);
  }
  return got;
}

// (the frames' thread's: the faces as they are now)
static int intern_at(NSString *cluster, double size, int weight, int style, double dx) {
  return intern_key(&main_ctx, cluster, size, weight, style, dx, face_gen[face_id(style)], 0, NULL);
}

static int intern(NSString *cluster, double size, int weight, int style) {
  return intern_at(cluster, size, weight, style, 0);
}

// The keys of single-unit BMP clusters (dx == 0), per font, in a 2-level paged table (256 pages of 256 ints,
// allocated on demand), found without building a string for the cluster and its key; and the font's nominal advances
// of printable ASCII (ascii_nom, NAN where the font has no glyph), measured once (bmp_ascii_nom). At most BMP_CACHE_CAP
// fonts' (the one used longest ago let go, its pages freed: what they held is in `keys` still, found again by its
// string), the table grown by doubling. Its entries' pointers are not kept past the next bmp_for.
#define BMP_CACHE_CAP 256
// The characters of numbers set with tabular digits (style & 32): digits, the decimal and grouping marks, currency,
// percent, signs and the number sign. Every ordered pair of them shapes in the system face with no kerning and no
// contextual glyph (probe_tab_num proves it per font); '/', ' ' and ':' are left out: '/' and ' ' kern against '.'
// and ',', and ':' between digits takes a centred glyph of its own ("1:2").
#define TAB_NUM_CHARS "0123456789.,$%+-#"
#define TAB_NUM_COUNT 17
static const int8_t tab_num_slots[128] = {
    ['0'] = 1,  ['1'] = 2,  ['2'] = 3,  ['3'] = 4,  ['4'] = 5,  ['5'] = 6,  ['6'] = 7,  ['7'] = 8,  ['8'] = 9,
    ['9'] = 10, ['.'] = 11, [','] = 12, ['$'] = 13, ['%'] = 14, ['+'] = 15, ['-'] = 16, ['#'] = 17,
};
// `c`'s place in TAB_NUM_CHARS, -1 where it is none of them
static inline int tab_num_slot(unichar c) { return c < 128 ? tab_num_slots[c] - 1 : -1; }
struct bmp_keys {
  double size;
  int weight, style;
  uint64_t used;  // when last asked (bmp_tick)
  int *pages[256];
  uint8_t ascii_nom_ready;
  uint8_t mono_ascii_state;  // 0: unprobed, 1: verified uniform mono ASCII, 2: rejected
  double mono_adv;           // verified uniform advance for printable ASCII 0x20..0x7E
  uint8_t tab_num_state;     // 0: unprobed, 1: verified tabular numerics (probe_tab_num), 2: rejected
  CGGlyph tab_glyph[TAB_NUM_COUNT];  // each TAB_NUM_CHARS character's glyph as shaped in this font
  double tab_adv[TAB_NUM_COUNT];     // and its advance
  CGGlyph ascii_glyph[128];
  struct {
    CGGlyph isolated, alternate;
    int key;
  } marks[128];
  double ascii_nom[128];
};

static void bmp_entry_release(bmp_keys *b) {
  for (int p = 0; p < 256; p++) {
    free(b->pages[p]);
    b->pages[p] = NULL;
  }
}

// every font's paged keys let go of, and the table's room
static void ctx_bmp_cache_free(shape_ctx *c) {
  for (int i = 0; i < c->n_bmp; i++) bmp_entry_release(&c->bmp_cache[i]);
  free(c->bmp_cache);
  c->bmp_cache = NULL;
  c->n_bmp = 0;
  c->cap_bmp = 0;
  c->last_bmp = -1;
  c->bmp_tick = 0;
}
static void bmp_cache_free(void) { ctx_bmp_cache_free(&main_ctx); }

// (what is learned of a font's shaping, forgotten)
static void bmp_forget_learned(bmp_keys *b) {
  b->ascii_nom_ready = 0;
  memset(b->marks, 0, sizeof(b->marks));
  b->mono_ascii_state = 0;
  b->mono_adv = 0.0;
  b->tab_num_state = 0;
  memset(b->tab_glyph, 0, sizeof(b->tab_glyph));
  memset(b->tab_adv, 0, sizeof(b->tab_adv));
}

// (the frames' thread's: a thread shaping off it empties its own as it begins, shape_ctx_mine)
static void bmp_invalidate_ascii_nom(void) {
  for (int i = 0; i < main_ctx.n_bmp; i++) bmp_forget_learned(&main_ctx.bmp_cache[i]);
}

static void bmp_forget_face(int32_t face) {
  for (int i = 0; i < main_ctx.n_bmp; i++) {
    bmp_keys *b = &main_ctx.bmp_cache[i];
    if (((b->style >> 8) & 31) == face) {
      bmp_entry_release(b);
      bmp_forget_learned(b);
    }
  }
}

static const double *bmp_ascii_nom(bmp_keys *bk, CTFontRef f) {
  if (!bk->ascii_nom_ready) {
    UniChar chars[95];
    CGGlyph glyphs[95];
    CGSize advs[95];
    for (int i = 0; i < 128; i++) {
      bk->ascii_nom[i] = NAN;
      bk->ascii_glyph[i] = 0;
    }
    for (int i = 0; i < 95; i++) chars[i] = (UniChar)(0x20 + i);
    CTFontGetGlyphsForCharacters(f, chars, glyphs, 95);
    CTFontGetAdvancesForGlyphs(f, kCTFontOrientationHorizontal, glyphs, advs, 95);
    for (int i = 0; i < 95; i++) {
      if (glyphs[i] != 0) {
        bk->ascii_glyph[0x20 + i] = glyphs[i];
        bk->ascii_nom[0x20 + i] = advs[i].width;
      }
    }
    bk->ascii_nom_ready = 1;
  }
  return bk->ascii_nom;
}
static bmp_keys *ctx_bmp_for(shape_ctx *c, double size, int weight, int style) {
  if (c->last_bmp >= 0) {
    bmp_keys *b = &c->bmp_cache[c->last_bmp];
    if (b->size == size && b->weight == weight && b->style == style) {
      b->used = ++c->bmp_tick;
      return b;
    }
  }
  for (int i = 0; i < c->n_bmp; i++) {
    if (c->bmp_cache[i].size == size && c->bmp_cache[i].weight == weight && c->bmp_cache[i].style == style) {
      c->last_bmp = i;
      c->bmp_cache[i].used = ++c->bmp_tick;
      return &c->bmp_cache[i];
    }
  }
  int at;
  if (c->n_bmp < BMP_CACHE_CAP) {
    if (c->n_bmp == c->cap_bmp) {
      int ncap = c->cap_bmp ? c->cap_bmp * 2 : 16;
      if (ncap > BMP_CACHE_CAP) ncap = BMP_CACHE_CAP;
      bmp_keys *grown = realloc(c->bmp_cache, sizeof(bmp_keys) * (size_t)ncap);
      if (!grown) abort();
      c->bmp_cache = grown;
      c->cap_bmp = ncap;
    }
    at = c->n_bmp++;
  } else {
    at = 0;
    for (int i = 1; i < c->n_bmp; i++) {
      if (c->bmp_cache[i].used < c->bmp_cache[at].used) at = i;
    }
    bmp_entry_release(&c->bmp_cache[at]);
  }
  bmp_keys *b = &c->bmp_cache[at];
  b->used = ++c->bmp_tick;
  b->size = size;
  b->weight = weight;
  b->style = style;
  memset(b->pages, 0, sizeof(b->pages));
  bmp_forget_learned(b);
  c->last_bmp = at;
  return b;
}

// (the frames' thread's)
__attribute__((unused)) static bmp_keys *bmp_for(double size, int weight, int style) {
  return ctx_bmp_for(&main_ctx, size, weight, style);
}

// The key of a single-unit BMP cluster (dx == 0) in this font (`fe`'s: its face's generation). Off the frames' thread a
// key its guard no longer holds for is none: -1, `c` aborted, nothing kept.
static int ctx_bmp_key(shape_ctx *c, bmp_keys *bk, const font_entry *fe, unichar ch, double size, int weight,
                       int style) {
  int hi = ch >> 8, lo = ch & 0xFF;
  int *page = bk->pages[hi];
  if (page && page[lo] >= 0) return page[lo];
  if (!page) {
    page = malloc(sizeof(int) * 256);
    if (!page) {
      if (c->guard) c->aborted = 1;
      return -1;
    }
    for (int i = 0; i < 256; i++) page[i] = -1;
    bk->pages[hi] = page;
  }
  int k = intern_key(c, [NSString stringWithCharacters:&ch length:1], size, weight, style, 0, fe->fg, 0, c->guard);
  if (k == KEY_STALE) {
    c->aborted = 1;
    return -1;
  }
  page[lo] = k;
  return k;
}

// Whether `c` takes no room and draws nothing (zero width space, joiners, word joiner, the byte order mark). Where one
// ends the line, Core Text answers 0 as its offset (macOS 27.2): a composer's mark (`@[…]` drawn with one in each
// bracket's place, refs_look) at the end of its words had its last letter at no width and its closing bracket as wide
// as the whole line, the caret after it twice as far as the words went (2026-11-08). A caret before one stands where
// the next character that takes room starts.
static int takes_no_room(unichar c) {
  return c == 0x200B || c == 0x200C || c == 0x200D || c == 0x2060 || c == 0xFEFF;
}

static int is_han(unichar c) { return c >= 0x3400 && c <= 0x9FFF; }

// Non-opening fullwidth CJK clause/sentence punctuation: adjacent to Han or ASCII space (never another CJK mark
// or bracket), Core Text's CJK faces do not apply contextual half-width compression across these boundaries, so the
// caret offset matches glyph_x[next_i] directly. (Kana is excluded: Hiragino Sans carries pairwise kerning for
// katakana pairs.)
static int is_cjk_trailing_punct(unichar c) {
  return c == 0xFF0C || c == 0x3002 || c == 0x3001 || c == 0xFF1B || c == 0xFF1A || c == 0xFF01 || c == 0xFF1F;
}

// Non-kerning UI symbols (arrows, math operators, box drawing, check/cross): verified 0-error intra-run caret parity
// across macOS system and installed families (excludes ellipsis/quotes/dashes which proportional faces may kern).
static inline int is_nonkern_symbol(unichar c) {
  return (c >= 0x2190 && c <= 0x2193)
      || c == 0x2212 || c == 0x221E || c == 0x2248
      || c == 0x2260 || c == 0x2264 || c == 0x2265
      || (c >= 0x2500 && c <= 0x257F)
      || c == 0x2713 || c == 0x2717;
}

// Whether a single UTF-16 unit `c` is a standalone non-joining LTR extended grapheme cluster (same safe BMP ranges as
// text.pion's is_unit_char and Android TextPieces.isUnitChar): none of surrogates, CR, combining marks, variation
// selectors, ZWJ, or takes_no_room characters are included. Any adjacent pair of unit chars is unconditionally a
// grapheme boundary.
static inline int is_unit_char(unichar c) {
  if (c >= 0x20 && c <= 0x7E) return 1;
  if (c < 0x3000) {
    return c == '\n' || c == '\t'
        || c == 0x00A5 || c == 0x00A7 || c == 0x00AB
        || (c >= 0x00B0 && c <= 0x00B3) || c == 0x00B7 || c == 0x00B9
        || (c >= 0x00BB && c <= 0x00FF)
        || c == 0x2013 || c == 0x2014 || (c >= 0x2018 && c <= 0x201D)
        || c == 0x2022 || c == 0x2026 || c == 0x2030
        || c == 0x2032 || c == 0x2033 || c == 0x20AC || c == 0x2103
        || (c >= 0x2190 && c <= 0x2193)
        || c == 0x2212 || c == 0x221E || c == 0x2248
        || c == 0x2260 || c == 0x2264 || c == 0x2265
        || (c >= 0x2500 && c <= 0x257F)
        || c == 0x2713 || c == 0x2717;
  }
  return c <= 0x3029 || (c >= 0x3041 && c <= 0x3096) || (c >= 0x30A1 && c <= 0x30FF)
      || is_han(c) || (c >= 0xAC00 && c <= 0xD7A3) || (c >= 0xFF01 && c <= 0xFF60);
}

#define SCAN_UNITS      1
#define SCAN_MONO_ASCII 2
#define SCAN_NO_ROOM    4
#define SCAN_TAB_NUM    8

// Single-pass scan over `u[0..len)`: tracks whether every unit is a standalone cluster (SCAN_UNITS), whether all units
// are printable ASCII or '\n' (SCAN_MONO_ASCII), whether all are TAB_NUM_CHARS or '\n' (SCAN_TAB_NUM), and whether
// any zero-width takes_no_room char appears (SCAN_NO_ROOM).
static int scan_line_flags(const unichar *u, int32_t len) {
  int flags = SCAN_UNITS | SCAN_MONO_ASCII | SCAN_TAB_NUM;
  for (int32_t i = 0; i < len; i++) {
    unichar c = u[i];
    if (c >= 0x20 && c <= 0x7E) {
      if (tab_num_slot(c) < 0) flags &= ~SCAN_TAB_NUM;
      continue;
    }
    if (c == '\n') continue;
    flags &= ~(SCAN_MONO_ASCII | SCAN_TAB_NUM);
    if (is_han(c)) continue;
    if (!is_unit_char(c)) {
      flags &= ~SCAN_UNITS;
      if (takes_no_room(c)) flags |= SCAN_NO_ROOM;
    }
  }
  return flags;
}

__attribute__((unused)) static int is_unit_clusters(const unichar *u, int32_t len) {
  return (scan_line_flags(u, len) & SCAN_UNITS) != 0;
}

// Where a caret before character `i` of `u` stands in `line` (takes_no_room: those skipped).
static double offset_at(CTLineRef line, const unichar *u, NSUInteger len, NSUInteger i) {
  while (i < len && takes_no_room(u[i])) i++;
  return CTLineGetOffsetForStringIndex(line, (CFIndex)i, NULL);
}

static void ensure_shape_glyph_cap(shape_ctx *c, size_t need) {
  if (need <= c->glyph_cap) return;
  size_t nc = c->glyph_cap ? c->glyph_cap : 256;
  while (nc < need) nc *= 2;
  c->idx = realloc(c->idx, sizeof(CFIndex) * nc);
  c->pos = realloc(c->pos, sizeof(CGPoint) * nc);
  c->glyphs = realloc(c->glyphs, sizeof(CGGlyph) * nc);
  if (!c->idx || !c->pos || !c->glyphs) abort();
  c->glyph_cap = nc;
}

// Each character's share of the line's width (`adv[0..len)`, summing to it): its glyphs' base advances
// (CTRunGetBaseAdvancesAndOrigins), the room each takes before the shaper's offsets. A glyph's place
// (CTRunGetPositions) has its offset in it: a mark (an Arabic letter's dots, a vowel sign, a tanween, Hebrew points)
// is set off its letter and listed before it as the line is seen, so the step from one glyph's place to the next is
// no glyph's room (Noto Sans Arabic's فتح الدرج: a mark's 4.1pt offset taken from the letter before it and given to the
// word after the space, the space itself lost). (shape_line's scratch, `c`'s.)
static void line_char_advances(shape_ctx *c, CTLineRef line, CFIndex len, double *adv) {
  memset(adv, 0, sizeof(double) * (size_t)(len + 1));
  CFArrayRef runs = CTLineGetGlyphRuns(line);
  CFIndex n_runs = CFArrayGetCount(runs);
  for (CFIndex r = 0; r < n_runs; r++) {
    CTRunRef run = CFArrayGetValueAtIndex(runs, r);
    CFIndex gc = CTRunGetGlyphCount(run);
    if (gc <= 0) continue;
    ensure_shape_glyph_cap(c, (size_t)gc);
    if (c->base_cap < c->glyph_cap) {
      CGSize *nb = realloc(c->base_adv, sizeof(CGSize) * c->glyph_cap);
      if (!nb) return;
      c->base_adv = nb;
      c->base_cap = c->glyph_cap;
    }
    const CFIndex *idx = CTRunGetStringIndicesPtr(run);
    if (!idx) {
      CTRunGetStringIndices(run, CFRangeMake(0, 0), c->idx);
      idx = c->idx;
    }
    CTRunGetBaseAdvancesAndOrigins(run, CFRangeMake(0, 0), c->base_adv, NULL);
    for (CFIndex g = 0; g < gc; g++) {
      CFIndex ci = idx[g];
      if (ci >= 0 && ci < len) adv[ci] += c->base_adv[g].width;
    }
  }
}


// make_line's line in fe's font, its attributes built once (line_attrs_for).
// (its line flags fe's own, as the faces were as it was made: font_snap)
static CTLineRef make_line_cached_entry(CFStringRef s, font_entry *fe, int style) {
  (void)style;
  return make_line_attrs_of((__bridge NSString *)s, line_attrs_for(fe, fe->lflags));
}

// Some faces centre punctuation between digits. A font feature such as tabular figures
// can also change the nominal glyph even in isolation. Check those characters once per font.
static CGGlyph contextual_glyph(bmp_keys *bk, font_entry *fe, unichar ch, CGGlyph glyph) {
  if (!bk->marks[ch].isolated) {
    NSString *s = [NSString stringWithCharacters:&ch length:1];
    CTLineRef one = make_line_cached_entry((__bridge CFStringRef)s, fe, bk->style);
    if (!one) return 0;
    CFArrayRef runs = CTLineGetGlyphRuns(one);
    if (CFArrayGetCount(runs) == 1) {
      CTRunRef run = CFArrayGetValueAtIndex(runs, 0);
      if (CTRunGetGlyphCount(run) == 1) CTRunGetGlyphs(run, CFRangeMake(0, 1), &bk->marks[ch].isolated);
    }
    CFRelease(one);
  }
  return bk->marks[ch].isolated && glyph != bk->marks[ch].isolated ? glyph : 0;
}

// Repeated marks (a clock's colons, for example) need no string lookup after the first.
static int contextual_key(shape_ctx *c, bmp_keys *bk, const font_entry *fe, unichar ch, CGGlyph glyph, double dx) {
  if (!dx && bk->marks[ch].alternate == glyph) return bk->marks[ch].key;
  int key = intern_key(c, [NSString stringWithCharacters:&ch length:1], bk->size, bk->weight, bk->style, dx,
                       fe->fg, glyph, c->guard);
  if (key == KEY_STALE) c->aborted = 1;
  if (!dx && key >= 0) {
    bk->marks[ch].alternate = glyph;
    bk->marks[ch].key = key;
  }
  return key;
}

// Lazily verifies that a code face (`style & 2`) has uniform fixed-width ASCII advances with zero kerning, zero
// ligatures, and zero contextual glyph substitutions across all 95 printable ASCII characters and common typography /
// programming-ligature pairs. Once verified (after >= 6 calls so cold one-shot previews pay zero probe cost),
// pure printable-ASCII + '\n' chunks bypass Core Text completely in O(len).
static int probe_mono_ascii(bmp_keys *bk, font_entry *fe, int style) {
  CTFontRef f = fe->font;
  if (!(CTFontGetSymbolicTraits(f) & kCTFontTraitMonoSpace)) {
    bk->mono_ascii_state = 2;
    return 0;
  }
  const double *nom = bmp_ascii_nom(bk, f);
  double w = nom[' '];
  if (bk->ascii_glyph[' '] == 0 || isnan(w) || !(w > 0.0)) {
    bk->mono_ascii_state = 2;
    return 0;
  }
  for (int c = 0x20; c <= 0x7E; c++) {
    if (bk->ascii_glyph[c] == 0 || isnan(nom[c]) || fabs(nom[c] - w) > 1e-6) {
      bk->mono_ascii_state = 2;
      return 0;
    }
  }
  static const char probe_utf8[] =
      " !\"#$%&'()*+,-./0123456789:;<=>?@ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_`abcdefghijklmnopqrstuvwxyz{|}~"
      " fi fl ff ffi ffl AV To Wa Va Yo"
      " -> <- => <= >= != == === !== :: ;; && || ++ -- --- ... /* */ // /** <=> <> ~= := >>= <<= ** //="
      " |> <|> www ..= ..< ::= =~ !~ ?? ?. <~ ~> << >> ~~ ## /// <!-- --> <?= ?> ";
  enum { PROBE_LEN = (int)(sizeof(probe_utf8) - 1) };
  unichar pu[PROBE_LEN];
  for (int i = 0; i < PROBE_LEN; i++) pu[i] = (unichar)(unsigned char)probe_utf8[i];
  CFStringRef pcf = CFStringCreateWithCharactersNoCopy(NULL, pu, PROBE_LEN, kCFAllocatorNull);
  CTLineRef pline = make_line_cached_entry(pcf, fe, style);
  int ok = 0;
  CFArrayRef pruns = CTLineGetGlyphRuns(pline);
  if (CFArrayGetCount(pruns) == 1) {
    CTRunRef run = CFArrayGetValueAtIndex(pruns, 0);
    CTRunStatus st = CTRunGetStatus(run);
    CFIndex gc = CTRunGetGlyphCount(run);
    CTFontRef rf = (CTFontRef)CFDictionaryGetValue(CTRunGetAttributes(run), kCTFontAttributeName);
    if (!(st & (kCTRunStatusRightToLeft | kCTRunStatusNonMonotonic | kCTRunStatusHasNonIdentityMatrix))
        && gc == PROBE_LEN
        && (rf == f || (rf && CFEqual(rf, f)))) {
      CFIndex pidx[PROBE_LEN];
      CGPoint ppos[PROBE_LEN];
      CGGlyph pgs[PROBE_LEN];
      CTRunGetStringIndices(run, CFRangeMake(0, PROBE_LEN), pidx);
      CTRunGetPositions(run, CFRangeMake(0, PROBE_LEN), ppos);
      CTRunGetGlyphs(run, CFRangeMake(0, PROBE_LEN), pgs);
      CGSize last_adv;
      CTRunGetAdvances(run, CFRangeMake(PROBE_LEN - 1, 1), &last_adv);
      ok = (fabs(ppos[0].x) < 1e-6 && fabs(last_adv.width - w) < 1e-6);
      for (int g = 0; ok && g < PROBE_LEN; g++) {
        if (pidx[g] != g || pgs[g] != bk->ascii_glyph[pu[g]]) ok = 0;
        else if (g > 0 && fabs((ppos[g].x - ppos[g - 1].x) - w) > 1e-6) ok = 0;
      }
      if (ok) {
        double bounds = CTLineGetTypographicBounds(pline, NULL, NULL, NULL);
        if (fabs(bounds - (double)PROBE_LEN * w) > 1e-5) ok = 0;
      }
    }
  }
  CFRelease(pline);
  CFRelease(pcf);
  if (ok) {
    bk->mono_adv = w;
    bk->mono_ascii_state = 1;
    return 1;
  }
  bk->mono_ascii_state = 2;
  return 0;
}

// The probe of probe_tab_num: a de Bruijn sequence of TAB_NUM_CHARS of order 2 (each of its 17 x 17 ordered pairs
// side by side once: the Lyndon words of length 1 and 2 in order, its first character again at its end), then numbers
// as they are written.
#define TAB_PROBE_DB (TAB_NUM_COUNT * TAB_NUM_COUNT + 1)
#define TAB_PROBE_TAIL "$84,611.20+3.88%-#10217-0.05"
#define TAB_PROBE_LEN (TAB_PROBE_DB + (int)sizeof(TAB_PROBE_TAIL) - 1)
static void tab_probe_text(unichar *pu) {
  static const char a[] = TAB_NUM_CHARS;
  int n = 0;
  for (int i = 0; i < TAB_NUM_COUNT; i++) {
    pu[n++] = (unichar)a[i];
    for (int j = i + 1; j < TAB_NUM_COUNT; j++) {
      pu[n++] = (unichar)a[i];
      pu[n++] = (unichar)a[j];
    }
  }
  pu[n++] = (unichar)a[0];
  for (const char *t = TAB_PROBE_TAIL; *t; t++) pu[n++] = (unichar)*t;
}

// Lazily proves that a font with tabular digits (style & 32) shapes TAB_NUM_CHARS each as its own glyph, at its
// nominal advance, whatever is beside it: one line of every ordered pair and of numbers as written, in one run of the
// font itself, left to right, each glyph its character's alone, each step the glyph's nominal advance, the line's width
// their sum. Once proven (after >= 2 calls, so a number drawn once pays nothing), numbers of those characters and '\n'
// bypass Core Text in O(len), and their carets in mixed lines are taken from the shaped glyphs.
static int probe_tab_num(bmp_keys *bk, font_entry *fe, int style) {
  CTFontRef f = fe->font;
  unichar pu[TAB_PROBE_LEN];
  tab_probe_text(pu);
  CFStringRef pcf = CFStringCreateWithCharactersNoCopy(NULL, pu, TAB_PROBE_LEN, kCFAllocatorNull);
  CTLineRef pline = make_line_cached_entry(pcf, fe, style);
  int ok = 0;
  CGGlyph tg[TAB_NUM_COUNT] = {0};
  CGSize nom_advs[TAB_NUM_COUNT];
  CFArrayRef pruns = CTLineGetGlyphRuns(pline);
  if (CFArrayGetCount(pruns) == 1) {
    CTRunRef run = CFArrayGetValueAtIndex(pruns, 0);
    CTRunStatus st = CTRunGetStatus(run);
    CFIndex gc = CTRunGetGlyphCount(run);
    CTFontRef rf = (CTFontRef)CFDictionaryGetValue(CTRunGetAttributes(run), kCTFontAttributeName);
    if (!(st & (kCTRunStatusRightToLeft | kCTRunStatusNonMonotonic | kCTRunStatusHasNonIdentityMatrix))
        && gc == TAB_PROBE_LEN && (rf == f || (rf && CFEqual(rf, f)))) {
      CFIndex pidx[TAB_PROBE_LEN];
      CGPoint ppos[TAB_PROBE_LEN];
      CGGlyph pgs[TAB_PROBE_LEN];
      CTRunGetStringIndices(run, CFRangeMake(0, TAB_PROBE_LEN), pidx);
      CTRunGetPositions(run, CFRangeMake(0, TAB_PROBE_LEN), ppos);
      CTRunGetGlyphs(run, CFRangeMake(0, TAB_PROBE_LEN), pgs);
      CGSize last_adv;
      CTRunGetAdvances(run, CFRangeMake(TAB_PROBE_LEN - 1, 1), &last_adv);
      ok = fabs(ppos[0].x) < 1e-6;
      for (int g = 0; ok && g < TAB_PROBE_LEN; g++) {
        int s = tab_num_slot(pu[g]);
        if (pidx[g] != g || s < 0) ok = 0;
        else if (!tg[s]) tg[s] = pgs[g];
      }
      for (int s = 0; ok && s < TAB_NUM_COUNT; s++) {
        if (tg[s] == 0) ok = 0;
      }
      if (ok) {
        CTFontGetAdvancesForGlyphs(f, kCTFontOrientationHorizontal, tg, nom_advs, TAB_NUM_COUNT);
        for (int s = 0; ok && s < TAB_NUM_COUNT; s++) {
          if (!(nom_advs[s].width > 0.0)) ok = 0;
        }
      }
      double sum_adv = 0.0;
      for (int g = 0; ok && g < TAB_PROBE_LEN; g++) {
        int s = tab_num_slot(pu[g]);
        double step = g + 1 < TAB_PROBE_LEN ? ppos[g + 1].x - ppos[g].x : last_adv.width;
        if (pgs[g] != tg[s] || fabs(step - nom_advs[s].width) >= 1e-6) ok = 0;
        sum_adv += nom_advs[s].width;
      }
      if (ok && fabs(CTLineGetTypographicBounds(pline, NULL, NULL, NULL) - sum_adv) >= 1e-4) ok = 0;
    }
  }
  CFRelease(pline);
  CFRelease(pcf);
  if (ok) {
    for (int s = 0; s < TAB_NUM_COUNT; s++) {
      bk->tab_glyph[s] = tg[s];
      bk->tab_adv[s] = nom_advs[s].width;
    }
    bk->tab_num_state = 1;
    return 1;
  }
  bk->tab_num_state = 2;
  return 0;
}

// Every proportional string is shaped by Core Text as a whole line. A fast path for printable ASCII in proportional
// faces (each character's advance and each pair's kerning learned once) was given up: Core Text kerns a letter by what
// is on both sides of it (macOS 27's system font: the "a" of "fail" 0.09 narrower than of "ail", the "v" of "hover"
// than of "ver"), so words laid out by pairs moved by up to half a point along a line from where Core Text has them,
// and words that were cut with an ellipsis (no longer ASCII) were laid out the other way: their letters shifted the
// moment they were cut. Verified uniform monospaced faces (`style & 2`, `probe_mono_ascii`) have zero kerning and
// zero ligatures across all printable ASCII, so they take the O(len) fast path directly.
//
// The frames' thread shapes with main_ctx (shape_line), a thread shaping off it with its own under its guard
// (mb_host_shape_detached): the same steps, so the same clusters, advances and keys of the same words where their
// tables learned the same of the font. -1 where the guard stopped holding as a font or key was made (nothing of it
// kept).
static int32_t shape_line_ctx(shape_ctx *cx, const unichar *u, int32_t len, double size, int32_t weight, int32_t style,
                              double *out, int32_t cap, double **origins) {
  if (len <= 0 || cap <= 0) return 0;
  int flags = scan_line_flags(u, len);
  bmp_keys *bk = ctx_bmp_for(cx, size, weight, style);
  font_entry *fe = ctx_font_entry_for(cx, size, weight, style);
  if (!fe) return -1;
  CTFontRef f = fe->font;
  int frac_on = (style & 128) != 0 || fe->feat_frac;
  // (each font's probes made as it is first shaped in, never after some calls: a line comes out the same to the bit
  // whatever was shaped before it, on whichever thread, so a thread shaping off the frames' one, its tables new, gives
  // what the frames' thread does with its tables long kept)
  if ((flags & SCAN_MONO_ASCII) && (style & 2) && !frac_on) {
    if (bk->mono_ascii_state == 0) probe_mono_ascii(bk, fe, style);
    if (bk->mono_ascii_state == 1) {
      int32_t limit = len < cap ? len : cap;
      double w = bk->mono_adv;
      for (int32_t i = 0; i < limit; i++) {
        unichar c = u[i];
        out[i * 4] = i;
        out[i * 4 + 1] = 1;
        if (c == '\n') {
          out[i * 4 + 2] = 0.0;
          out[i * 4 + 3] = -1;
        } else if (c == ' ') {
          out[i * 4 + 2] = w;
          out[i * 4 + 3] = -1;
        } else {
          out[i * 4 + 2] = w;
          out[i * 4 + 3] = ctx_bmp_key(cx, bk, fe, c, size, weight, style);
          if (cx->aborted) return -1;
        }
      }
      return limit;
    }
  }
  // numbers set with tabular digits (TAB_NUM_CHARS and '\n' alone), once probe_tab_num proved the font sets each at
  // its nominal advance whatever is beside it (diagonal fractions, style & 128, join digits into one glyph)
  // (proven or refused as the font is first shaped in, whatever its words: mixed lines take its digits' carets from
  // the shaped glyphs once proven, tab_ok)
  if ((style & 32) && !(style & 2) && !frac_on && bk->tab_num_state == 0) probe_tab_num(bk, fe, style);
  if ((flags & SCAN_TAB_NUM) && (style & 32) && !(style & 2) && !frac_on) {
    if (bk->tab_num_state == 1) {
      int32_t limit = len < cap ? len : cap;
      for (int32_t i = 0; i < limit; i++) {
        unichar c = u[i];
        out[i * 4] = i;
        out[i * 4 + 1] = 1;
        if (c == '\n') {
          out[i * 4 + 2] = 0.0;
          out[i * 4 + 3] = -1;
        } else {
          out[i * 4 + 2] = bk->tab_adv[tab_num_slot(c)];
          out[i * 4 + 3] = ctx_bmp_key(cx, bk, fe, c, size, weight, style);
          if (cx->aborted) return -1;
        }
      }
      return limit;
    }
  }
  int units = (flags & SCAN_UNITS) != 0;
  int has_no_room = (flags & SCAN_NO_ROOM) != 0;
  CFStringRef cf_s = CFStringCreateWithCharactersNoCopy(NULL, u, len, kCFAllocatorNull);
  NSString *s = (__bridge NSString *)cf_s;
  CTLineRef line = make_line_cached_entry(cf_s, fe, style);
  // Reusable scratch buffers (cx's):
  // - from[j]: whether any glyph came from character j (0 = part of a preceding ligature -> key -2)
  // - simple[j]: 0 = not 1-to-1 monotonic identity-matrix LTR, 1 = simple (non-ASCII/fallback/run>=254),
  //              2..255 = simple in primary-font run r = tag - 2
  // - alternate[j]: a different glyph selected by the primary font in context, or zero
  // - glyph_ok[j]: whether character j's shaped glyph ID matches bk->ascii_glyph[u[j]]
  // - glyph_adv[j]: visual advances on RTL lines, cluster origins for ink boxes on simple LTR lines
  // - glyph_x[j]: leftmost glyph x position for character j (NAN: none)
  // - run_end_x[j]: exact pen x after the final glyph of a 1-to-1 or single-glyph LTR run ending at j (NAN: interior)
  size_t need_chars = (size_t)len + 1;
  if (need_chars > cx->char_cap) {
    size_t nc = cx->char_cap ? cx->char_cap : 256;
    while (nc < need_chars) nc *= 2;
    cx->from = realloc(cx->from, nc);
    cx->simple = realloc(cx->simple, nc);
    cx->glyph_ok = realloc(cx->glyph_ok, nc);
    cx->alternate = realloc(cx->alternate, nc * sizeof(CGGlyph));
    cx->glyph_adv = realloc(cx->glyph_adv, sizeof(double) * nc);
    cx->glyph_x = realloc(cx->glyph_x, sizeof(double) * nc);
    cx->run_end_x = realloc(cx->run_end_x, sizeof(double) * nc);
    if (!cx->from || !cx->simple || !cx->glyph_ok || !cx->alternate
        || !cx->glyph_adv || !cx->glyph_x || !cx->run_end_x) abort();
    cx->char_cap = nc;
  }
  uint8_t *from = cx->from;
  uint8_t *simple = cx->simple;
  uint8_t *glyph_ok = cx->glyph_ok;
  double *glyph_adv = cx->glyph_adv;
  double *glyph_x = cx->glyph_x;
  double *run_end_x = cx->run_end_x;
  memset(from, 0, need_chars);
  memset(simple, 0, need_chars);
  memset(glyph_ok, 0, need_chars);
  memset(cx->alternate, 0, need_chars * sizeof(CGGlyph));
  for (int32_t j = 0; j <= len; j++) {
    glyph_x[j] = NAN;
    run_end_x[j] = NAN;
  }
  // A user-configured face with style & 2 may still be proportional.
  // Keep diagonal fractions (style & 128) off the ASCII nominal-advance path so fraction ligatures stay intact.
  int mono = (style & 2) != 0 && fe->face == 0;
  const double *nom = (!has_no_room && !mono && !frac_on) ? bmp_ascii_nom(bk, f) : NULL;
  // TAB_NUM_CHARS in a font probe_tab_num proved: their shaped glyphs and advances are its, not the cmap's nominal ones
  // (the proportional digits' glyphs a tabular font does not draw)
  int tab_ok = (style & 32) && !frac_on && bk->tab_num_state == 1;
  int any_rtl = 0;
  int any_nonpos = 0;
  int nonincreasing_run = 0;
  int seen_glyph_run = 0;
  int runs_contig = 1;
  CFIndex expect_loc = 0;
  double prev_run_end = 0.0;
  CFArrayRef runs = CTLineGetGlyphRuns(line);
  CFIndex n_runs = CFArrayGetCount(runs);
  for (CFIndex r = 0; r < n_runs; r++) {
    CTRunRef run = CFArrayGetValueAtIndex(runs, r);
    CFIndex gc = CTRunGetGlyphCount(run);
    if (gc <= 0) {
      runs_contig = 0;
      continue;
    }
    const CFIndex *idx = CTRunGetStringIndicesPtr(run);
    const CGPoint *pos = CTRunGetPositionsPtr(run);
    if (!idx || !pos) {
      ensure_shape_glyph_cap(cx, (size_t)gc);
      if (!idx) {
        CTRunGetStringIndices(run, CFRangeMake(0, 0), cx->idx);
        idx = cx->idx;
      }
      if (!pos) {
        CTRunGetPositions(run, CFRangeMake(0, 0), cx->pos);
        pos = cx->pos;
      }
    }
    if (!seen_glyph_run) {
      seen_glyph_run = 1;
      if (fabs(pos[0].x) > 1e-6) any_nonpos = 1;
    }
    CTRunStatus status = CTRunGetStatus(run);
    int rtl = (status & kCTRunStatusRightToLeft) != 0;
    if (rtl) any_rtl = 1;
    CFRange rr = CTRunGetStringRange(run);
    if (rr.location != expect_loc || rr.length <= 0) runs_contig = 0;
    expect_loc = rr.location + rr.length;
    int run_ltr_mono = !rtl && !(status & (kCTRunStatusNonMonotonic | kCTRunStatusHasNonIdentityMatrix));
    int run_1to1 = run_ltr_mono && gc == rr.length;
    int has_ascii = 0;
    for (CFIndex g = 0; g < gc; g++) {
      CFIndex ci = idx[g];
      if (run_1to1 && ci != rr.location + g) run_1to1 = 0;
      if (!rtl && g > 0 && pos[g].x <= pos[g - 1].x) {
        if (!(pos[g].x == pos[g - 1].x && idx[g - 1] >= 0 && idx[g - 1] < len && u[idx[g - 1]] == '\n')) {
          any_nonpos = 1;
          nonincreasing_run = 1;
        }
      }
      if (ci < 0 || ci >= len) continue;
      from[ci] = 1;
      has_ascii |= u[ci] > ' ' && u[ci] <= '~';
      if (isnan(glyph_x[ci]) || pos[g].x < glyph_x[ci]) glyph_x[ci] = pos[g].x;
    }
    // A mark may be the only ASCII in its run. Its glyph belongs to that character
    // even when a different cluster or a different run rules out fast caret offsets.
    uint8_t tag = 1;
    if (has_ascii && run_ltr_mono && rr.location >= 0 && rr.location + rr.length <= len) {
      CTFontRef rf = (CTFontRef)CFDictionaryGetValue(CTRunGetAttributes(run), kCTFontAttributeName);
      if (rf == f || (rf && CFEqual(rf, f))) {
        if (run_1to1 && r < 254 && rr.length >= 2) tag = (uint8_t)(r + 2);
        const CGGlyph *gs = CTRunGetGlyphsPtr(run);
        if (!gs) {
          ensure_shape_glyph_cap(cx, (size_t)gc);
          CTRunGetGlyphs(run, CFRangeMake(0, gc), cx->glyphs);
          gs = cx->glyphs;
        }
        for (CFIndex g = 0; g < gc; g++) {
          CFIndex ci = idx[g];
          // Neither a ligature spanning more than one character nor a character
          // drawn by several glyphs can be drawn by a single alternate glyph.
          if (!run_1to1 && (ci < rr.location || ci >= rr.location + rr.length
              || (g && idx[g - 1] == ci)
              || (g + 1 < gc ? idx[g + 1] : rr.location + rr.length) != ci + 1)) continue;
          unichar uc = u[ci];
          if (uc < ' ' || uc > '~' || !gs[g]) continue;
          int ts = tab_ok ? tab_num_slot(uc) : -1;
          if (nom && gs[g] == (ts >= 0 ? bk->tab_glyph[ts] : bk->ascii_glyph[uc])) {
            glyph_ok[ci] = 1;
          } else if (uc != ' ') {
            cx->alternate[ci] = contextual_glyph(bk, fe, uc, gs[g]);
          }
        }
      }
    }
    if (run_1to1 && rr.location >= 0 && rr.location + rr.length <= len) {
      if (r > 0 && !isnan(prev_run_end) && pos[0].x < prev_run_end - 1e-5) any_nonpos = 1;
      if (!has_no_room && !any_rtl) {
        CGSize last_adv;
        CTRunGetAdvances(run, CFRangeMake(gc - 1, 1), &last_adv);
        int last_nl = (u[rr.location + rr.length - 1] == '\n');
        if (last_adv.width < 0.0 || (last_adv.width == 0.0 && !last_nl && (r + 1 < n_runs || !units))) any_nonpos = 1;
        double re = pos[gc - 1].x + last_adv.width;
        run_end_x[rr.location + rr.length - 1] = re;
        prev_run_end = re;
      } else {
        prev_run_end = NAN;
      }
      // Encode 1-to-1 LTR run membership in simple[j]: 1 = simple (non-ASCII, fallback font, or run >= 254),
      // 2..255 = simple and shaped with primary font `f` in run r = tag - 2 (eligible for nominal-width checks).
      memset(simple + rr.location, tag, (size_t)rr.length);
    } else if (!has_no_room && !any_rtl && run_ltr_mono && gc == 1
               && rr.location >= 0 && rr.location + rr.length <= len) {
      // Single-glyph multi-UTF-16-unit LTR run (e.g. surrogate/skin-tone/VS16 emoji in Apple Color Emoji):
      // record exact run_end_x so emoji embedded in prose never forces CTLineGetOffsetForStringIndex.
      if (r > 0 && !isnan(prev_run_end) && pos[0].x < prev_run_end - 1e-5) any_nonpos = 1;
      CGSize last_adv;
      CTRunGetAdvances(run, CFRangeMake(0, 1), &last_adv);
      if (last_adv.width <= 0.0) {
        any_nonpos = 1;
        prev_run_end = NAN;
      } else {
        double re = pos[0].x + last_adv.width;
        run_end_x[rr.location + rr.length - 1] = re;
        prev_run_end = re;
      }
    } else {
      prev_run_end = NAN;
    }
  }
  if (expect_loc != len) runs_contig = 0;
  if (any_rtl) line_char_advances(cx, line, len, glyph_adv);
  int32_t k = 0;
  NSUInteger i = 0;
  int fast_caret = !has_no_room && !any_rtl && !any_nonpos && n_runs > 0;
  // Leading punctuation can start away from zero. A previous run can also end with
  // zero advance. Both rule out fast_caret, but neither changes an ASCII pair's
  // positions inside a one-to-one run.
  int ascii_pairs = !has_no_room && !any_rtl && !nonincreasing_run && !frac_on;
  // Ink boxes need exactly the same origin as the drawing. On these LTR lines the scratch
  // for RTL advances is free. Its lifetime extends to the next shape on this thread.
  if (origins && (fast_caret || ascii_pairs)) *origins = glyph_adv;
  // a cluster starts where the one before it ended
  double x0 = fast_caret ? 0.0 : offset_at(line, u, (NSUInteger)len, 0);
  while (i < (NSUInteger)len && k < cap) {
    NSRange r;
    if (units || (is_unit_char(u[i]) && (i + 1 >= (NSUInteger)len || is_unit_char(u[i + 1])))) {
      r = NSMakeRange(i, 1);
    } else {
      r = [s rangeOfComposedCharacterSequenceAtIndex:i];
      if (r.location != i) x0 = offset_at(line, u, (NSUInteger)len, r.location);
    }
    unichar c = u[r.location];
    double start_x = x0;
    if (origins && (fast_caret || ascii_pairs)) glyph_adv[k] = start_x;
    NSUInteger next_i = r.location + r.length;
    double x1;
    // Avoid CTLineGetOffsetForStringIndex on simple 1-to-1 LTR boundaries and single-glyph run ends (including
    // embedded emoji): even a single call forces Core Text to lazily construct the whole line's caret table. Run
    // boundaries use run_end_x (preserving macOS 27 autospace dx on the following run), line end uses run_end_x /
    // CTLineGetTypographicBounds, CJK letters/trailing-punct/space, verified non-kerning UI symbols, and simple
    // ASCII pairs in one run use glyph_x[next_i].
    NSUInteger last_i = next_i - 1;
    if (ascii_pairs && r.length == 1 && c >= ' ' && c <= '~' && next_i < (NSUInteger)len
        && u[next_i] >= ' ' && u[next_i] <= '~' && simple[r.location] && simple[next_i]
        && isnan(run_end_x[last_i]) && !isnan(glyph_x[next_i])
        && (units || next_i + 1 == (NSUInteger)len || is_unit_char(u[next_i + 1])
            || [s rangeOfComposedCharacterSequenceAtIndex:next_i].length == 1)) {
      // A caret may split the pair adjustment. Use the absolute glyph position
      // so any leading autospace stays with its run.
      x1 = glyph_x[next_i];
    } else if (fast_caret) {
      if (next_i == (NSUInteger)len) {
        if (runs_contig && !isnan(run_end_x[last_i])) {
          x1 = run_end_x[last_i];
        } else {
          x1 = CTLineGetTypographicBounds(line, NULL, NULL, NULL);
        }
      } else if (runs_contig && !isnan(run_end_x[last_i])) {
        x1 = run_end_x[last_i];
      } else if (r.length == 1 && isnan(run_end_x[last_i]) && simple[r.location] && simple[next_i] && !isnan(glyph_x[next_i])) {
        unichar cn = u[next_i];
        // c's nominal advance (printable ASCII): its tabular glyph's where probe_tab_num proved them
        double nom_c = NAN;
        if (nom && c >= 0x20 && c <= 0x7E) {
          int ts = tab_ok ? tab_num_slot(c) : -1;
          nom_c = ts >= 0 ? bk->tab_adv[ts] : nom[c];
        }
        if (c == '\n') {
          if (!isnan(glyph_x[r.location]) && fabs(glyph_x[next_i] - glyph_x[r.location]) < 1e-6) {
            x1 = glyph_x[next_i];
          } else {
            x1 = CTLineGetOffsetForStringIndex(line, (CFIndex)next_i, NULL);
          }
        } else if (cn == '\n') {
          if (mono || is_han(c) || is_cjk_trailing_punct(c) || is_nonkern_symbol(c) || c == ' ') {
            x1 = glyph_x[next_i];
          } else if (c >= 0x20 && c <= 0x7E && nom && simple[r.location] >= 2
                     && !isnan(glyph_x[r.location]) && glyph_ok[r.location] && !isnan(nom_c)
                     && fabs((glyph_x[next_i] - glyph_x[r.location]) - nom_c) < 1e-6) {
            x1 = glyph_x[next_i];
          } else {
            x1 = CTLineGetOffsetForStringIndex(line, (CFIndex)next_i, NULL);
          }
        } else if ((is_han(c) && (is_han(cn) || is_cjk_trailing_punct(cn) || cn == ' '))
            || (is_cjk_trailing_punct(c) && (is_han(cn) || cn == ' '))
            || (c == ' ' && (is_han(cn) || is_nonkern_symbol(cn)))
            || (is_nonkern_symbol(c) && (is_nonkern_symbol(cn) || cn == ' ' || mono || is_han(cn)))
            || (is_nonkern_symbol(cn) && (mono || is_han(c)
                || (c >= 0x20 && c <= 0x7E && nom && simple[r.location] >= 2
                    && !isnan(glyph_x[r.location]) && glyph_ok[r.location] && !isnan(nom_c)
                    && fabs((glyph_x[next_i] - glyph_x[r.location]) - nom_c) < 1e-6)))) {
          x1 = glyph_x[next_i];
        } else {
          x1 = CTLineGetOffsetForStringIndex(line, (CFIndex)next_i, NULL);
        }
      } else {
        x1 = CTLineGetOffsetForStringIndex(line, (CFIndex)next_i, NULL);
      }
    } else {
      x1 = offset_at(line, u, (NSUInteger)len, next_i);
    }
    double adv = x1 - x0;
    x0 = x1;
    if (any_rtl) {
      adv = 0;
      for (NSUInteger j = r.location; j < next_i; j++) adv += glyph_adv[j];
    }
    int key;
    if (c == '\n') {
      adv = 0;
      key = -1;
    } else if (c == ' ' || c == '\t') {
      key = -1;
    } else {
      int drawn = 0;
      double gx = NAN;
      if (r.length == 1) {
        drawn = from[r.location];
        gx = glyph_x[r.location];
      } else {
        for (NSUInteger j = r.location; j < next_i; j++) {
          drawn |= from[j];
          if (!isnan(glyph_x[j]) && (isnan(gx) || glyph_x[j] < gx)) gx = glyph_x[j];
        }
      }
      // a glyph the shaper moved within its cluster's advance (contextual spacing of CJK punctuation): drawn
      // there, not where it sits on its own
      // (the leftmost of its glyphs: a vowel sign the shaper put before its consonant is where it starts)
      double dx = any_rtl || isnan(gx) ? 0 : gx - start_x;
      if (fabs(dx) < 0.01) dx = 0;
      // A Latin letter right after Han (or kana, a full-width sign): the room Core Text puts between them since iOS 26
      // and macOS 27 is the letter's cluster's, before it, so it is drawn where its glyph is (else the room shows
      // after it: 你是O wner). Elsewhere ASCII draws at its cluster start.
      BOOL after_wide = r.location > 0 && u[r.location - 1] >= 0x2E80;
      if (!drawn && k > 0)
        key = -2;
      else if (r.length == 1 && cx->alternate[r.location])
        key = contextual_key(cx, bk, fe, c, cx->alternate[r.location], after_wide ? dx : 0);
      else if (r.length == 1 && (dx == 0 || (c < 128 && !after_wide)))
        key = ctx_bmp_key(cx, bk, fe, c, size, weight, style);
      else {
        key = intern_key(cx, [NSString stringWithCharacters:u + r.location length:r.length], size, weight, style, dx,
                         fe->fg, 0, cx->guard);
        if (key == KEY_STALE) cx->aborted = 1;
      }
      if (cx->aborted) {
        CFRelease(line);
        CFRelease(cf_s);
        return -1;
      }
    }
    out[k * 4] = r.location;
    out[k * 4 + 1] = r.length;
    out[k * 4 + 2] = adv < 0 ? 0 : adv;
    out[k * 4 + 3] = key;
    k++;
    i = next_i;
  }
  CFRelease(line);
  CFRelease(cf_s);
  return k;
}

// (the frames' thread's)
static int32_t shape_line(moonbit_string_t text, int32_t len, double size, int32_t weight, int32_t style, double *out,
                          int32_t cap) {
  return shape_line_ctx(&main_ctx, (const unichar *)text, len, size, weight, style, out, cap, NULL);
}

// The key of a piece of text drawn whole (a word of a joining script, a ligature): host_native.pion's text_key.
int32_t mb_host_text_key(moonbit_string_t text, double size, int32_t weight, int32_t style) {
  @autoreleasepool {
    return intern(mb_ns_from_string(text), size, weight, style);
  }
}

int32_t mb_host_shape(moonbit_string_t text, double size, int32_t weight, int32_t style, double *out) {
  @autoreleasepool {
    int32_t len = Moonbit_array_length(text);
    int32_t cap = Moonbit_array_length(out) / 4;
    return shape_line(text, len, size, weight, style, out, cap);
  }
}


// The side of the words' atlas, or of colour glyphs' (apple.h).
int32_t mb_host_atlas_size(int32_t colour) { return colour ? MB_ATLAS_COLOR_SIDE : MB_ATLAS_SIDE; }

// A glyph key's horizontal quarter-pixel phase (bits 26..27: text.pion glyph_col_sub), in device pixels: how far right
// of the whole pixel column its quad is put on a glyph at it is drawn (win_text.cpp's, the same).
#define SUB_COUNT 4
#define SUB_ALL 0x0F
static double sub_dx(int sub) {
  switch (sub) {
    case 1: return 0.25;
    case 2: return -0.50;
    case 3: return -0.25;
    default: return 0.0;
  }
}

// A glyph key's base (its cluster's entry) and its phase.
static int key_base(int full_key) { return full_key >= 0 ? (full_key & 0x03FFFFFF) : full_key; }
static int key_sub(int full_key) {
  int sub = full_key >= 0 ? ((full_key >> 26) & 7) : 0;
  return sub < SUB_COUNT ? sub : 0;
}

// A cluster's picture: drawn in white at `sc` pixels a point, a pixel of room round it (no pixels: nothing to draw),
// on whichever thread draws it, from its font alone; and where it is from the pen (b, points, on whole pixels), whether
// it is drawn from a colour font. Its ink is drawn moved right of where it is on its own by `e_dx` points, past where
// Core Text puts its glyphs in a line of it alone (a cluster the shaper set closer in its line: glyph_entry's dx), and
// by `sub_px` device pixels (its phase: sub_dx), the bitmap's edges on whole pixels round the ink so moved: what is
// moved is drawn so, never a pixel's rounding of the picture's place added to it (b's left is the bitmap's, a whole
// pixel), so a glyph's ink lands within an eighth of a pixel of where it is laid out.
@interface MBDrawn : NSObject
@property(nonatomic) uint8_t *px;
@property(nonatomic) int pw, ph;
@property(nonatomic) CGRect b;
@property(nonatomic) int color;
@end
@implementation MBDrawn
- (void)dealloc { free(_px); }
@end

// The device RGB colour space the pictures are drawn in, made once (immutable: shared by the frames' thread and the
// queues drawing ahead).
static CGColorSpaceRef device_rgb_cs(void) {
  static CGColorSpaceRef cs;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    cs = CGColorSpaceCreateDeviceRGB();
  });
  return cs;
}

// Whether words are drawn with the Mac's font smoothing (draw_cluster_with_attrs, mb_host_ref_begin): only where
// INVAR_FONT_SMOOTHING asks for it (any value but "0"); never on iOS. Smoothed (black on white, 255 - red), every stem
// of every face and weight was widened about a fifth, dark words on light and light on dark alike: words drew heavier
// than asked. Bare, dark words are given their weight back in the shader instead (apple_render.m mb_text_dark_gamma).
// Read where asked (no state kept): the words' atlas and its reference drawing agree.
static bool mac_smooths_fonts(void) {
#if TARGET_OS_OSX
  const char *env = invar_getenv("INVAR_FONT_SMOOTHING");
  return env && *env && strcmp(env, "0") != 0;
#else
  return false;
#endif
}

// `cluster`'s picture, set with `attrs` (line_attrs_for; their font is what it is drawn from).
static MBDrawn *draw_cluster_with_attrs(NSString *cluster, CFDictionaryRef attrs, int style, double e_dx, double sub_px,
                                        double sc) {
  MBDrawn *d = [MBDrawn new];
  CTLineRef line = make_line_attrs_of(cluster, attrs);
  // is it drawn from a color font (emoji)? slanted, from a face with no italic?
  int color = 0, oblique = 0;
  const double slant = 0.2126;  // tan 12°
  CFArrayRef runs = CTLineGetGlyphRuns(line);
  if (CFArrayGetCount(runs) > 0) {
    CTRunRef run = CFArrayGetValueAtIndex(runs, 0);
    CTFontRef rf = CFDictionaryGetValue(CTRunGetAttributes(run), kCTFontAttributeName);
    CTFontSymbolicTraits traits = rf ? CTFontGetSymbolicTraits(rf) : 0;
    if (traits & kCTFontTraitColorGlyphs) color = 1;
    if ((style & 1) && !color && !(traits & kCTFontTraitItalic)) oblique = 1;
  }
  // (set closer in its line: moved by as much as its glyphs sit further right there than they do on their own, the
  // leftmost of them)
  double shift = 0;
  if (e_dx != 0) {
    double iso = NAN;
    for (CFIndex r = 0; r < CFArrayGetCount(runs); r++) {
      CTRunRef run = CFArrayGetValueAtIndex(runs, r);
      CFIndex gc = CTRunGetGlyphCount(run);
      if (gc <= 0) continue;
      CGPoint stack_pos[32];
      CGPoint *heap_pos = NULL;
      const CGPoint *pos = CTRunGetPositionsPtr(run);
      if (!pos) {
        CGPoint *buf = stack_pos;
        if (gc > 32) {
          heap_pos = malloc(sizeof(CGPoint) * (size_t)gc);
          if (!heap_pos) continue;
          buf = heap_pos;
        }
        CTRunGetPositions(run, CFRangeMake(0, 0), buf);
        pos = buf;
      }
      for (CFIndex g = 0; g < gc; g++)
        if (isnan(iso) || pos[g].x < iso) iso = pos[g].x;
      free(heap_pos);
    }
    shift = e_dx - (isnan(iso) ? 0 : iso);
  }
  shift += sub_px / sc;
  CGRect b = CTLineGetBoundsWithOptions(line, kCTLineBoundsUseGlyphPathBounds);
  if (color || b.size.width <= 0 || b.size.height <= 0) {
    CGFloat asc, desc;
    double w = CTLineGetTypographicBounds(line, &asc, &desc, NULL);
    CGRect logical = CGRectMake(0, -desc, w, asc + desc);
    b = color && !CGRectIsEmpty(b) ? CGRectUnion(b, logical) : logical;
  }
  if (oblique) {
    // what is above the baseline leans right, what is below left
    double top = b.origin.y + b.size.height, bottom = b.origin.y;
    double l = b.origin.x + (bottom < 0 ? slant * bottom : 0);
    double r = b.origin.x + b.size.width + (top > 0 ? slant * top : 0);
    b = CGRectMake(l, b.origin.y, r - l, b.size.height);
  }
  // The bitmap's edges on whole pixels from the baseline, a pixel of room
  // around: the baseline then falls on a pixel row of every glyph's bitmap,
  // so glyphs placed on the same rounded baseline line up (rounding each
  // glyph's own fractional top made them wander up and down a pixel). Across,
  // round the ink where it is drawn, moved by `shift`.
  // (smoothed, the stems widened past the outline by under a pixel at any size and scale: a pixel more room; the room
  // the ink leaves empty is trimmed to a pixel each side once drawn, glyph_trim.h)
  bool smooth = !color && mac_smooths_fonts();
  int pad = smooth ? 2 : 1;
  int x0 = (int)floor((b.origin.x + shift) * sc) - pad, y0 = (int)floor(b.origin.y * sc) - pad;
  int x1 = (int)ceil((b.origin.x + b.size.width + shift) * sc) + pad;
  int y1 = (int)ceil((b.origin.y + b.size.height) * sc) + pad;
  if (color) {
    // Bitmap strikes can paint outside both Core Text boxes. Only the temporary
    // canvas grows: trim below retains the baseline and a single atlas gutter.
    int extra = (int)fmax(4, ceil(fmax(b.size.width, b.size.height) * sc * 0.25)) - 1;
    int pad_x = MIN(extra, MAX(0, (512 - (x1 - x0)) / 2));
    int pad_y = MIN(extra, MAX(0, (512 - (y1 - y0)) / 2));
    x0 -= pad_x;
    x1 += pad_x;
    y0 -= pad_y;
    y1 += pad_y;
    // Core Text samples bitmap strikes at their user-space text position.
    // At integer and half-integer scales, move the origin to whole points
    // without introducing a fractional device pixel or exceeding the limit.
    int period = (int)(2 * sc);
    if (period > 0 && period == 2 * sc) {
      if (period % 2 == 0) period /= 2;
      int ax = (int)floor((double)x0 / period) * period;
      int ay = (int)floor((double)y0 / period) * period;
      if (x1 - ax > 512) ax += period;
      if (y1 - ay > 512) ay += period;
      if (ax <= x0 + pad_x) x0 = ax;
      if (ay <= y0 + pad_y) y0 = ay;
    }
  }
  b = CGRectMake(x0 / sc, y0 / sc, (x1 - x0) / sc, (y1 - y0) / sc);
  int pw = x1 - x0, ph = y1 - y0;
  if (pw <= 0 || ph <= 0 || pw > 512 || ph > 512) {
    CFRelease(line);
    return d;
  }
  size_t bpr = (size_t)pw * 4;
  uint8_t *px = calloc(bpr * (size_t)ph, 1);
  if (!px) {
    CFRelease(line);
    return d;
  }
  CGColorSpaceRef cs = device_rgb_cs();
  CGContextRef ctx =
      cs ? CGBitmapContextCreate(px, pw, ph, 8, bpr, cs, (CGBitmapInfo)kCGImageAlphaPremultipliedLast) : NULL;
  if (!ctx) {
    free(px);
    CFRelease(line);
    return d;
  }
  // The cover is the words' own, drawn in white on nothing: the shader gives dark words their weight (apple_render.m
  // mb_text_dark_gamma), light words on dark drawn with it as it is. Smoothed (INVAR_FONT_SMOOTHING=1 on the Mac), the
  // system's font smoothing widens every stem, about a fifth more ink for dark words on light and light on dark alike
  // (macOS 27): its cover taken as black words on white, (255 - red).
  CGContextScaleCTM(ctx, sc, sc);
  if (smooth) {
    CGContextSetRGBFillColor(ctx, 1, 1, 1, 1);
    CGContextFillRect(ctx, CGRectMake(0, 0, pw / sc, ph / sc));
    CGContextSetRGBFillColor(ctx, 0, 0, 0, 1);
  } else {
    CGContextSetRGBFillColor(ctx, 1, 1, 1, 1);
  }
  CGContextSetAllowsFontSmoothing(ctx, smooth);
  CGContextSetShouldSmoothFonts(ctx, smooth);
  // (its glyphs at their own places: by default Core Text puts a glyph on the nearest half pixel, so a quarter
  // pixel's phase drew as none or as half a pixel, scripts/apple_text_test.m)
  CGContextSetShouldSubpixelPositionFonts(ctx, true);
  CGContextSetShouldSubpixelQuantizeFonts(ctx, false);
  CGContextSetTextMatrix(ctx, oblique ? CGAffineTransformMake(1, 0, slant, 1, 0, 0) : CGAffineTransformIdentity);
  CGContextSetTextPosition(ctx, -b.origin.x + shift, -b.origin.y);
  CTLineDraw(line, ctx);
  if (!color) {
    // (drawn in white: its cover alone is kept, the words' atlas's byte a texel)
    uint8_t *a = malloc((size_t)pw * ph);
    if (!a) {
      free(px);
      CGContextRelease(ctx);
      CFRelease(line);
      return d;
    }
    if (smooth) {
      for (size_t i = 0; i < (size_t)pw * ph; i++) a[i] = (uint8_t)(255 - px[i * 4]);
    } else {
      for (size_t i = 0; i < (size_t)pw * ph; i++) a[i] = px[i * 4 + 3];
    }
    free(px);
    px = a;
  }
  // (trimmed to its ink, a pixel of room round it: glyph_trim.h; row 0 its top, y1 in Core Text's y-up)
  int cut_x, cut_y;
  if (!mb_glyph_trim(&px, &pw, &ph, color ? 4 : 1, color ? 3 : 0, 512, &cut_x, &cut_y)) {
    free(px);
    CGContextRelease(ctx);
    CFRelease(line);
    return d;
  }
  x0 += cut_x;
  y1 -= cut_y;
  b = CGRectMake(x0 / sc, (y1 - ph) / sc, pw / sc, ph / sc);
  d.px = px;
  d.pw = pw;
  d.ph = ph;
  d.b = b;
  d.color = color;
  CGContextRelease(ctx);
  CFRelease(line);
  return d;
}

static MBDrawn *draw_cluster_with(NSString *cluster, CTFontRef f, int style, bool no_lig, bool no_autospace,
                                  double e_dx, double sub_px, double sc) {
  NSMutableDictionary *attrs = make_line_attrs(f, no_lig, no_autospace);
  return draw_cluster_with_attrs(cluster, (__bridge CFDictionaryRef)attrs, style, e_dx, sub_px, sc);
}

__attribute__((unused)) static MBDrawn *draw_cluster(NSString *cluster, CTFontRef f, int style, double e_dx,
                                                     double sub_px, double sc) {
  return draw_cluster_with(cluster, f, style, style_no_ligatures(style), unspaced() != 0, e_dx, sub_px, sc);
}

// `cluster`'s picture in the font of `size`, `weight` and `style`, set with that font's attributes as things are now
// (line_attrs_for: none built again).
static MBDrawn *draw_cluster_cached(NSString *cluster, double size, int weight, int style, double e_dx, double sub_px,
                                    double sc) {
  CFDictionaryRef attrs = line_attrs_for(font_entry_for(size, weight, style), line_flags(style));
  return draw_cluster_with_attrs(cluster, attrs, style, e_dx, sub_px, sc);
}

// Keep the same glyph on the frame thread and in the other phases drawn ahead.
static NSDictionary *glyph_attrs(glyph_entry *e, NSString *cluster) {
  font_entry *fe = font_entry_for(e->size, e->weight, e->style);
  NSDictionary *attrs = (__bridge NSDictionary *)line_attrs_for(fe, line_flags(e->style));
  if (!e->alternate) return attrs;
  CTGlyphInfoRef info = CTGlyphInfoCreateWithGlyph(e->alternate, fe->font, (__bridge CFStringRef)cluster);
  if (!info) return attrs;
  NSMutableDictionary *copy = [attrs mutableCopy];
  copy[(__bridge id)kCTGlyphInfoAttributeName] = CFBridgingRelease(info);
  return [copy copy];
}

// the glyph drawn last (mb_host_glyph), its picture until it is put in its atlas (mb_host_glyph_put): its key with its
// phase
static int held_key = -1;
static MBDrawn *held;

// The glyph of `full_key` from its picture (drawn at text_scale): its box (in its cluster's entry), and the picture
// held for mb_host_glyph_put (where it goes in its atlas is the app's: hostapi's atlas.pion). Its left is the bitmap's,
// a whole pixel: where the shaper set it and its phase are in the picture (draw_cluster).
static void place(int full_key, MBDrawn *d) {
  glyph_entry *e = entry_at(key_base(full_key));
  held = nil;
  held_key = -1;
  e->w = e->h = 0;
  if (!d.px) return;
  held = d;
  held_key = full_key;
  double sc = text_scale;
  CGRect b = d.b;
  e->w = d.pw / sc;
  e->h = d.ph / sc;
  e->ox = b.origin.x;
  e->oy = -(b.origin.y + b.size.height);
  e->color = d.color;
}

// ---- drawing ahead: the glyphs a frame shaped and did not draw (text.pion glyphs_ahead), and the remaining subpixel
// phases of glyphs first rasterized on the frames' thread (deferred until frame end via mb_text_flush_ahead so cold
// foreground bursts pay zero per-glyph GCD overhead and avoid mid-frame CoreText lock contention while still warming
// the remaining phases during the inter-frame idle window for horizontal motion), drawn on queues of their own; each
// phase taken as it is first asked for when ready, or drawn immediately on the frames' thread without ever blocking
// on a background worker (skip mask). ----

// One glyph asked to be drawn ahead at some of its phases: what it is drawn from (set before a queue has it, not
// changed after); under ahead_lock, by phase (bit `sub`), those asked and not begun (`want`), those of them drawn
// first (`first`), those being drawn (`drawing`), those taken over by the frames' thread while drawing (`skip`, so the
// worker drops its bitmap when done), those drawn and not taken (`have`) and their pictures, and whether it was let go
// (`gone`: what is still drawn of it then is dropped).
@interface MBAhead : NSObject
@property(nonatomic) int key;
@property(nonatomic, copy) NSString *cluster;
// what it is set with (line_attrs_for: immutable, its font in it), held while it is drawn
@property(nonatomic, strong) NSDictionary *attrs;
@property(nonatomic) int style;
@property(nonatomic) double dx;
@property(nonatomic) double scale;
@property(nonatomic) BOOL gone;
// (the frames' thread's) the batch it was asked in (ahead_batch)
@property(nonatomic) unsigned batch;
@property(nonatomic) uint8_t want;
@property(nonatomic) uint8_t first;
@property(nonatomic) uint8_t drawing;
@property(nonatomic) uint8_t skip;
@property(nonatomic) uint8_t have;
// by phase: an MBDrawn, NSNull where none
@property(nonatomic, strong) NSMutableArray *drawn;
@end
@implementation MBAhead
@end

// The most glyphs asked for or drawn ahead and not placed yet (the oldest let go past it).
#define AHEAD_MOST 1024
static pthread_mutex_t ahead_lock = PTHREAD_MUTEX_INITIALIZER;
// the first phases' queue and the rest's, of less weight
static dispatch_queue_t ahead_q, ahead_rest_q;
// (the frames' thread's) what was asked for and not all taken yet, by key, and in the order asked
static NSMutableDictionary<NSNumber *, MBAhead *> *ahead_of;
static NSMutableOrderedSet<MBAhead *> *ahead_order;
// (the frames' thread's) the batch of glyphs asked now (mb_host_glyphs_ahead), counted
static unsigned ahead_batch;
// (the frames' thread's) glyphs rasterized in foreground during the current frame awaiting one batched ahead_rest_q
// dispatch at frame end (mb_text_flush_ahead)
static int *fg_pending;
static int n_fg_pending, cap_fg_pending;

// A phase of `a` drawn: the lowest of its first not begun, or (`first` NO) of the rest; nothing where none is left.
static void draw_ahead(MBAhead *a, BOOL first) {
  pthread_mutex_lock(&ahead_lock);
  uint8_t of = first ? (uint8_t)(a.want & a.first) : (uint8_t)(a.want & ~a.first);
  uint8_t bit = a.gone ? 0 : (uint8_t)(of & -of);
  if (bit) {
    a.want = (uint8_t)(a.want & ~bit);
    a.first = (uint8_t)(a.first & ~bit);
    a.drawing = (uint8_t)(a.drawing | bit);
  }
  pthread_mutex_unlock(&ahead_lock);
  if (!bit) return;
  int s = __builtin_ctz(bit);
  MBDrawn *d;
  @autoreleasepool {
    d = draw_cluster_with_attrs(a.cluster, (__bridge CFDictionaryRef)a.attrs, a.style, a.dx, sub_dx(s), a.scale);
  }
  pthread_mutex_lock(&ahead_lock);
  a.drawing = (uint8_t)(a.drawing & ~bit);
  BOOL skipped = (a.skip & bit) != 0;
  a.skip = (uint8_t)(a.skip & ~bit);
  if (d && !a.gone && !skipped) {
    a.drawn[s] = d;
    a.have = (uint8_t)(a.have | bit);
  }
  pthread_mutex_unlock(&ahead_lock);
}

// `a` no longer asked for: out of what the frames' thread keeps (a queue that still has it passes over it).
static void ahead_let_go(MBAhead *a) {
  [ahead_of removeObjectForKey:@(a.key)];
  [ahead_order removeObject:a];
}

// The oldest asked no phase of which is being drawn now, let go with what of it is not begun; false where there is none
// (the oldest of all is most often the one ahead_rest_q is at: passed over, or a glyph a frame is about to need would
// not be asked at all while the phases of those before it are caught up with, as on a phone's few cores).
// Only phases never drawn (a.want) may be asked again; phases already drawn and never taken (a.have) stay marked in
// subs_queued so repeatedly evicted offscreen prefetches do not re-trigger background Core Text draws every frame.
static BOOL drop_oldest_drawn(void) {
  MBAhead *a = nil;
  pthread_mutex_lock(&ahead_lock);
  for (MBAhead *o in ahead_order) {
    if (o.drawing == 0) {
      a = o;
      break;
    }
  }
  uint8_t left = a.want;
  if (a) {
    a.gone = YES;
    a.drawn = nil;
    a.have = 0;
    a.want = 0;
    a.first = 0;
    a.skip = 0;
  }
  pthread_mutex_unlock(&ahead_lock);
  if (!a) return NO;
  if (a.key >= 0 && a.key < entries_n()) entry_at(a.key)->subs_queued &= (uint8_t)~left;
  ahead_let_go(a);
  return YES;
}

// Everything asked for let go: the faces or the scale changed, and what is drawn in them with it.
static void ahead_forget(void) {
  for (int i = 0, n = entries_n(); i < n; i++) {
    glyph_entry *e = entry_at(i);
    e->subs_queued = 0;
    e->fg_queued = 0;
  }
  n_fg_pending = 0;
  if (!ahead_order.count) return;
  pthread_mutex_lock(&ahead_lock);
  for (MBAhead *a in ahead_order) {
    a.gone = YES;
    a.drawn = nil;
    a.have = 0;
    a.want = 0;
    a.first = 0;
    a.skip = 0;
  }
  pthread_mutex_unlock(&ahead_lock);
  [ahead_of removeAllObjects];
  [ahead_order removeAllObjects];
}

// The glyphs' keys and what each is of forgotten (the faces changed, or more than KEYS_MOST of them: each a cluster of a
// size, weight and style ever shaped, a run left open on changing text growing them without end), the generation moved
// on. Only where the app reads the generation (text.pion text_arrive, as a frame starts: what it shaped is dropped as it
// sees it moved; faces.pion words_forgotten, what it shaped dropped just before), never where it may still draw by a key
// made before (a face given in a frame); a key past the table draws nothing (mb_host_glyph).
#define KEYS_MOST 65536
static void keys_sweep(void) {
  if (!keys_stale && entries_n() <= KEYS_MOST) return;
  keys_stale = 0;
  // (under key_lock, the epochs and the generation moved on before the table is emptied, so a thread shaping off the
  // frames' one never finds the new table under the epochs it began in; what is let go of, let go outside it)
  glyph_entry *old_entries[KEY_PAGES];
  CFStringRef *old_texts[KEY_PAGES];
  NSMutableDictionary *old_keys;
  pthread_mutex_lock(&key_lock);
  atomic_fetch_add_explicit(&sweep_epoch, 1, memory_order_release);
  generation++;
  publish_gen();
  int old_n = atomic_load_explicit(&n_entries, memory_order_relaxed);
  old_keys = keys;
  keys = nil;
  memcpy(old_entries, entries_pages, sizeof old_entries);
  memcpy(old_texts, texts_pages, sizeof old_texts);
  memset(entries_pages, 0, sizeof entries_pages);
  memset(texts_pages, 0, sizeof texts_pages);
  atomic_store_explicit(&n_entries, 0, memory_order_release);
  pthread_mutex_unlock(&key_lock);
  ahead_forget();
  (void)old_keys;  // (let go of as this ends, the lock let go of)
  for (int i = 0; i < old_n; i++) CFRelease(old_texts[i >> KEY_PAGE_SHIFT][i & (KEY_PAGE_SIZE - 1)]);
  for (int p = 0; p < KEY_PAGES; p++) {
    free(old_entries[p]);
    free(old_texts[p]);
  }
  if (cap_fg_pending > 1024) {
    free(fg_pending);
    fg_pending = NULL;
    cap_fg_pending = 0;
  }
  n_fg_pending = 0;
  bmp_cache_free();
  local_keys_clear(&main_ctx);
  // (the fonts too: each passing size's Core Text tables let go with the keys shaped in it; made again as asked)
  font_cache_clear();
  held = nil;
  held_key = -1;
}

// No window shown (mac_app.m tell_state, after the app was told): the glyphs' keys and tables let go of now, not as the
// next frame starts (keys_sweep), as the atlases they were drawn into are (mb_render_trim); the generation moved on, so
// the app's first frame after drops what it shaped and placed before it draws (text.pion text_arrive). Called outside
// any frame: nothing drawn by a key made before is drawn again before the generation is read.
void mb_text_trim(void) {
  // (the fonts and their Core Text tables let go of whatever was asked: no key is made of them, the generation as it is)
  font_cache_free();
  // (none made since it was last let go of: the generation as it is, nothing the app placed dropped again)
  if (entries_n() == 0 && main_ctx.n_bmp == 0) return;
  keys_stale = 1;
  global_rearm_epoch++;
  keys_sweep();
}

// (apple_render.m / iv_host.c) how many times an atlas's pages failed to be made, or truly recovered/reset
int32_t mb_render_atlas_lost_bumps(void);
int32_t mb_render_atlas_rearm_bumps(void);

static int32_t last_atlas_rearm;
static int32_t last_atlas_generation;
static uint64_t atlas_gen_calls;

// Side-effect-free read of the current text generation (no key sweep, ahead flush, or atlas reset).
int32_t mb_text_generation_now(void) { return generation; }
uint64_t mb_text_atlas_gen_calls_for_test(void) { return atlas_gen_calls; }

// (what the threads shaping off the frames' one are held to, published_gen, said again with the atlas's pages lost:
// mb_render_atlas_lost_bumps is the frames' thread's alone)
int32_t mb_host_atlas_generation(void) {
  atlas_gen_calls++;
  keys_sweep();
  mb_text_flush_ahead();
  int32_t bumps = mb_render_atlas_lost_bumps();
  int32_t rearm = mb_render_atlas_rearm_bumps();
  int32_t prev_bumps = last_atlas_bumps;
  last_atlas_bumps = bumps;
  if (rearm != last_atlas_rearm) {
    last_atlas_rearm = rearm;
    global_rearm_epoch++;
    if (bumps == prev_bumps) generation++;
  }
  refusal_sync_epoch(refusals);
  if (bumps == prev_bumps && refusal_backoff_due(refusals)) generation++;
  publish_gen();
  int32_t g = generation + last_atlas_bumps;
  if (g != last_atlas_generation) {
    last_atlas_generation = g;
    mb_render_atlas_reset();
  }
  return g;
}

// Glyph `k` asked to be drawn ahead at the phases of `want`, those of `first` before the rest (none of it asked before:
// its entry's subs_queued); the asked put in `asked` for the queues. False where it is not (asked
// already and not all taken, or too many asked).
static BOOL ahead_ask(int k, uint8_t want, uint8_t first, NSMutableArray<MBAhead *> *asked) {
  if (k < 0 || k >= entries_n() || want == 0 || ahead_of[@(k)]) return NO;
  if (ahead_order.count >= AHEAD_MOST && !drop_oldest_drawn()) return NO;
  glyph_entry *e = entry_at(k);
  e->subs_queued |= want;
  MBAhead *a = [MBAhead new];
  a.key = k;
  a.cluster = text_at(k);
  a.attrs = glyph_attrs(e, a.cluster);
  a.style = e->style;
  a.dx = e->dx;
  a.scale = text_scale;
  a.want = want;
  a.first = first;
  a.batch = ahead_batch;
  a.drawn = [NSMutableArray arrayWithObjects:NSNull.null, NSNull.null, NSNull.null, NSNull.null, nil];
  ahead_of[@(k)] = a;
  [ahead_order addObject:a];
  [asked addObject:a];
  return YES;
}

// The phases of `asked` other than their first, a phase an item, in the order the queue of less weight draws them: a
// phase of every glyph in turn, one more of each before a third of any (so a page moved across by a quarter of a pixel
// a frame finds the next phase of all its glyphs drawn, not all four of a few).
static NSMutableArray<MBAhead *> *ahead_rests(NSArray<MBAhead *> *asked) {
  NSMutableArray<MBAhead *> *rests = [NSMutableArray new];
  for (int pass = 0; pass < SUB_COUNT; pass++) {
    for (MBAhead *a in asked) {
      if (pass < __builtin_popcount((uint8_t)(a.want & ~a.first))) [rests addObject:a];
    }
  }
  return rests;
}

// The most threads that draw ahead at once, on either queue. Core Text draws what it has not drawn before no faster on
// more than about six at once (each only takes longer: a glyph 50 us alone, 140 on six, 500 on eighteen), and
// the frames' thread waits its turn among them for each glyph it draws itself.
static int ahead_width = 6;

// `draw` called once for each of 0..n-1, taken in order, on no more than ahead_width threads at once.
static void ahead_each(size_t n, void (^draw)(size_t i)) {
  _Atomic size_t next = 0;
  _Atomic size_t *at = &next;  // (dispatch_apply is over before `next` is)
  dispatch_apply(MIN(n, (size_t)ahead_width), DISPATCH_APPLY_AUTO, ^(size_t worker) {
    (void)worker;
    for (size_t i; (i = atomic_fetch_add_explicit(at, 1, memory_order_relaxed)) < n;) draw(i);
  });
}

// What was asked handed to the queues, a phase an item: each glyph's first phases over a few cores (ahead_each: a page's
// few hundred drawn in the time a frame or two takes, not one after another), each batch after the one before; the
// rest of their phases on the queue of less weight (ahead_rests). `firsts`: more first phases of glyphs asked before.
static void ahead_go(NSMutableArray<MBAhead *> *asked, NSMutableArray<MBAhead *> *firsts) {
  if (!asked.count && !firsts.count) return;
  for (MBAhead *a in asked) {
    for (int n = __builtin_popcount(a.first); n > 0; n--) [firsts addObject:a];
  }
  NSMutableArray<MBAhead *> *rests = ahead_rests(asked);
  if (firsts.count) {
    dispatch_async(ahead_q, ^{
      ahead_each(firsts.count, ^(size_t i) { draw_ahead(firsts[i], YES); });
    });
  }
  if (rests.count) {
    dispatch_async(ahead_rest_q, ^{
      ahead_each(rests.count, ^(size_t i) { draw_ahead(rests[i], NO); });
    });
  }
}

static void ahead_ensure(void) {
  if (ahead_q) return;
  ahead_q = dispatch_queue_create(
      "invar glyphs", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0));
  ahead_rest_q = dispatch_queue_create(
      "invar glyphs' phases", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
  ahead_of = [NSMutableDictionary new];
  ahead_order = [NSMutableOrderedSet new];
}

// The glyphs of keys[0..n) (each with the phase to draw first: key_sub) to draw ahead at the phases of each not drawn
// or asked yet (first phase on ahead_q, remaining phases interleaved on ahead_rest_q so horizontal slide-in animations
// find subsequent phases warm); a glyph asked again at another phase not begun has that phase promoted to ahead_q too.
void mb_host_glyphs_ahead(int32_t *keys, int32_t n) {
  @autoreleasepool {
    ahead_ensure();
    ahead_batch++;
    int n_now = entries_n();
    NSMutableArray<MBAhead *> *asked = [NSMutableArray new];
    NSMutableArray<MBAhead *> *firsts = [NSMutableArray new];
    for (int32_t i = 0; i < n; i++) {
      if (keys[i] < 0) continue;
      int k = key_base(keys[i]);
      if (k >= n_now) continue;
      uint8_t bit = (uint8_t)(1 << key_sub(keys[i]));
      MBAhead *a = ahead_of[@(k)];
      if (a) {
        pthread_mutex_lock(&ahead_lock);
        BOOL stale = a.gone || a.scale != text_scale;
        BOOL add_first = NO;
        if (stale) {
          a.gone = YES;
          a.drawn = nil;
          a.have = 0;
          a.want = 0;
          a.first = 0;
          a.skip = 0;
        } else if ((a.drawing & bit) && (a.skip & bit)) {
          a.skip = (uint8_t)(a.skip & ~bit);
        } else if ((a.want & bit) && !(a.first & bit)) {
          a.first = (uint8_t)(a.first | bit);
          add_first = YES;
        } else if (!((a.want | a.drawing | a.have) & bit)) {
          a.want = (uint8_t)(a.want | bit);
          a.first = (uint8_t)(a.first | bit);
          add_first = YES;
        }
        pthread_mutex_unlock(&ahead_lock);
        if (stale) {
          ahead_let_go(a);
        } else {
          if (add_first) {
            entry_at(k)->subs_queued |= bit;
            if (a.batch != ahead_batch) {
              [firsts addObject:a];
              [ahead_order removeObject:a];
              [ahead_order addObject:a];
            }
          }
          continue;
        }
      }
      uint8_t want = (uint8_t)(SUB_ALL & ~entry_at(k)->subs_queued);
      if (!ahead_ask(k, want, (uint8_t)(want & bit), asked)) continue;
    }
    ahead_go(asked, firsts);
    mb_text_flush_ahead();
  }
}

// Dispatch the remaining subpixel phases of all glyphs rasterized on the frames' thread during this frame as a single
// ahead_rest_q batch (called at end of mb_render_present, at end of mb_host_glyphs_ahead, and on frame-start
// mb_host_atlas_generation).
void mb_text_flush_ahead(void) {
  if (n_fg_pending == 0) return;
  @autoreleasepool {
    ahead_ensure();
    NSMutableArray<MBAhead *> *asked = [NSMutableArray new];
    for (int i = 0; i < n_fg_pending; i++) {
      int k = fg_pending[i];
      if (k < 0 || k >= entries_n()) continue;
      entry_at(k)->fg_queued = 0;
      uint8_t rest = (uint8_t)(SUB_ALL & ~entry_at(k)->subs_queued);
      // (if an empty skipped MBAhead still sits in ahead_of[@(k)], wait until reclaimed by drop_oldest_drawn)
      if (rest && !ahead_of[@(k)]) {
        ahead_ask(k, rest, 0, asked);
      }
    }
    n_fg_pending = 0;
    ahead_go(asked, [NSMutableArray new]);
  }
}

// What was drawn ahead of glyph `key` at phase `sub` and the scale of now, taken; nil when it was not ready (asked and
// not begun: that phase no longer asked; currently drawing on a background queue: marked skipped so the worker drops
// its bitmap when done and the frames' thread draws immediately without blocking; any resulting empty MBAhead entry is
// reclaimed by drop_oldest_drawn / ahead_forget, bounded by AHEAD_MOST).
static MBDrawn *drawn_ahead(int key, int sub) {
  MBAhead *a = ahead_of[@(key)];
  if (!a) return nil;
  uint8_t bit = (uint8_t)(1 << sub);
  pthread_mutex_lock(&ahead_lock);
  MBDrawn *d = nil;
  if (a.want & bit) {
    // (left out of what the queues draw, which pass over it)
    a.want = (uint8_t)(a.want & ~bit);
    a.first = (uint8_t)(a.first & ~bit);
  } else if (a.drawing & bit) {
    // (a background worker — possibly UTILITY QoS — is drawing this phase: never stall the frames' thread on it;
    // mark skip so the worker discards its bitmap when done and draw here immediately)
    a.skip = (uint8_t)(a.skip | bit);
  } else if (a.have & bit) {
    id got = a.drawn[sub];
    if (got != NSNull.null && a.scale == text_scale) d = got;
    a.drawn[sub] = NSNull.null;
    a.have = (uint8_t)(a.have & ~bit);
  }
  BOOL done = (a.want | a.drawing | a.have) == 0 || a.scale != text_scale;
  if (done) {
    a.gone = YES;
    a.drawn = nil;
    a.have = 0;
    a.want = 0;
    a.first = 0;
    a.skip = 0;
  }
  pthread_mutex_unlock(&ahead_lock);
  if (done) ahead_let_go(a);
  return d;
}

// Glyph `full_key` (its cluster's and its phase) drawn, from what was drawn ahead of it when ready, else here; the
// remaining subpixel phases are recorded in fg_pending and dispatched in one batch by mb_text_flush_ahead at frame end
// rather than per-glyph mid-frame, eliminating per-glyph GCD/ObjC overhead and mid-frame CoreText lock contention while
// keeping subsequent horizontal motion frames warm.
static void rasterize(int full_key) {
  int key = key_base(full_key), sub = key_sub(full_key);
  glyph_entry *e = entry_at(key);
  MBDrawn *d = drawn_ahead(key, sub);
  if (!d) {
    NSString *cluster = text_at(key);
    if (e->alternate)
      d = draw_cluster_with_attrs(cluster, (__bridge CFDictionaryRef)glyph_attrs(e, cluster), e->style,
                                  e->dx, sub_dx(sub), text_scale);
    else
      d = draw_cluster_cached(cluster, e->size, e->weight, e->style, e->dx, sub_dx(sub), text_scale);
  }
  e->subs_queued |= (uint8_t)(1 << sub);
  uint8_t rest = (uint8_t)(SUB_ALL & ~e->subs_queued);
  if (rest && !e->fg_queued && !ahead_of[@(key)]) {
    if (n_fg_pending == cap_fg_pending) {
      int ncap = cap_fg_pending ? cap_fg_pending * 2 : 64;
      int *p = realloc(fg_pending, (size_t)ncap * sizeof(int));
      if (p) {
        fg_pending = p;
        cap_fg_pending = ncap;
      }
    }
    if (n_fg_pending < cap_fg_pending) {
      fg_pending[n_fg_pending++] = key;
      e->fg_queued = 1;
    }
  }
  place(full_key, d);
}

void mb_host_glyph(int32_t key, double *out) {
  @autoreleasepool {
    int base = key_base(key);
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
}

// The glyph drawn last put in its atlas, its top left at x, y: a colour glyph's MB_ATLAS_COLOR_U across past its
// place in theirs (apple.h).
void mb_host_glyph_put(int32_t key, int32_t x, int32_t y) {
  int colour = x >= MB_ATLAS_COLOR_U;
  if (key != held_key || !held.px || colour != held.color) return;
  // (no memory to queue it: what the app placed there holds nothing; the generation moved on, so every glyph is
  // drawn and put again as the next frame begins, this one with them, not left drawn from an empty place)
  if (!mb_atlas_upload(colour, x - (colour ? MB_ATLAS_COLOR_U : 0), y, held.pw, held.ph, held.px)) {
    put_refused();
  } else if (mb_render_atlas_rearm_bumps() != last_atlas_rearm) {
    mb_host_request_frame();
  }
  held = nil;
  held_key = -1;
}

// The picture of the glyph drawn last, as mb_host_glyph_put would put it, copied out as RGBA (a mask's colour its
// cover): what words' halo is blurred from (packages/ui/src/halo.pion). 1 when given.
int32_t mb_host_glyph_picture(int32_t key, moonbit_bytes_t out) {
  if (key != held_key || !held.px) return 0;
  size_t n = (size_t)held.pw * held.ph;
  if ((size_t)Moonbit_array_length(out) < n * 4) return 0;
  if (held.color) {
    memcpy(out, held.px, n * 4);
  } else {
    for (size_t i = 0; i < n; i++) out[i * 4] = out[i * 4 + 1] = out[i * 4 + 2] = out[i * 4 + 3] = held.px[i];
  }
  return 1;
}

// (apple_render.m) the pages the words' atlas has for what is put from now on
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
  return mb_atlas_upload(0, x, y, w, h, px) ? 1 : 0;
}

// ---------------------------------------------------------------------------
// The platform's own drawing of a line (textref_native.pion, for src/textdiff): Core Text's CTLineDraw into a bitmap
// context, the same fonts as above and the same rasterizer settings (no font smoothing), so what differs from
// Invar's picture is where and how Invar puts each cluster.

static CGContextRef ref_ctx;
static uint8_t *ref_px;
static double ref_h, ref_sc;

static void ref_path(NSString *name, char *out, size_t cap) {
  const char *dir = invar_getenv("INVAR_SHOT_DIR");
  snprintf(out, cap, "%s/%s.png", dir ? dir : ".", name.UTF8String);
}

void mb_host_ref_begin(double w, double h, double scale, int32_t bg) {
  if (ref_ctx) {
    CGContextRelease(ref_ctx);
    ref_ctx = NULL;
  }
  free(ref_px);
  ref_px = NULL;
  ref_h = 0;
  ref_sc = 0;
  if (!(w > 0 && h > 0 && scale > 0) || !isfinite(w) || !isfinite(h) || !isfinite(scale)) return;
  double dw = round(w * scale), dh = round(h * scale);
  if (!isfinite(dw) || !isfinite(dh) || dw <= 0 || dh <= 0 || dw > 16384 || dh > 16384) return;
  int pw = (int)dw, ph = (int)dh;
  ref_px = calloc((size_t)pw * (size_t)ph * 4, 1);
  if (!ref_px) return;
  CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
  if (!cs) {
    free(ref_px);
    ref_px = NULL;
    return;
  }
  ref_ctx = CGBitmapContextCreate(ref_px, pw, ph, 8, (size_t)pw * 4, cs, (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
  CGColorSpaceRelease(cs);
  if (!ref_ctx) {
    free(ref_px);
    ref_px = NULL;
    return;
  }
  CGContextSetRGBFillColor(ref_ctx, ((bg >> 16) & 255) / 255.0, ((bg >> 8) & 255) / 255.0, (bg & 255) / 255.0, 1);
  CGContextFillRect(ref_ctx, CGRectMake(0, 0, pw, ph));
  CGContextScaleCTM(ref_ctx, scale, scale);
  // (smoothed as the words' atlas is: draw_cluster_with_attrs)
  CGContextSetAllowsFontSmoothing(ref_ctx, mac_smooths_fonts());
  CGContextSetShouldSmoothFonts(ref_ctx, mac_smooths_fonts());
  ref_h = h;
  ref_sc = scale;
}

void mb_host_ref_text(moonbit_string_t text, double size, int32_t weight, int32_t style, double x, double base,
                      int32_t color, double *out) {
  @autoreleasepool {
    for (int i = 0; i < 5; i++) out[i] = 0;
    if (!ref_ctx) return;
    CTLineRef line = make_line(mb_ns_from_string(text), font_for(size, weight, style), style);
    CGContextSetRGBFillColor(ref_ctx, ((color >> 16) & 255) / 255.0, ((color >> 8) & 255) / 255.0,
                             (color & 255) / 255.0, 1);
    CGContextSetTextMatrix(ref_ctx, CGAffineTransformIdentity);
    CGContextSetTextPosition(ref_ctx, x, ref_h - base);
    CTLineDraw(line, ref_ctx);
    out[0] = CTLineGetTypographicBounds(line, NULL, NULL, NULL);
    CGRect b = CTLineGetBoundsWithOptions(line, kCTLineBoundsUseGlyphPathBounds);
    out[1] = b.origin.x;
    out[2] = -(b.origin.y + b.size.height);
    out[3] = b.origin.x + b.size.width;
    out[4] = -b.origin.y;
    CFRelease(line);
  }
}

int32_t mb_host_ref_end(moonbit_string_t name) {
  @autoreleasepool {
    if (!ref_ctx) return 0;
    char path[4096];
    ref_path(mb_ns_from_string(name), path, sizeof path);
    CGImageRef img = CGBitmapContextCreateImage(ref_ctx);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
    CGImageDestinationRef dst =
        (img && url) ? CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL) : NULL;
    int ok = 0;
    if (img && dst) {
      CGImageDestinationAddImage(dst, img, NULL);
      ok = CGImageDestinationFinalize(dst);
    }
    if (dst) CFRelease(dst);
    if (url) CFRelease(url);
    if (img) CGImageRelease(img);
    CGContextRelease(ref_ctx);
    free(ref_px);
    ref_ctx = NULL;
    ref_px = NULL;
    ref_h = 0;
    ref_sc = 0;
    return ok;
  }
}

int32_t mb_host_ref_frame(moonbit_string_t name) {
  @autoreleasepool {
    char path[4096];
    ref_path(mb_ns_from_string(name), path, sizeof path);
    return mb_render_snapshot(path);
  }
}

// The word around a UTF-16 offset as the system finds words (@hostapi.word_at): CFStringTokenizer's word boundaries (a
// dictionary's words in Chinese and Japanese); start × 2^32 + end, or -1 when there is none there.
// Slices texts longer than WORD_WIN_MAX into a bounded UTF-16 window (<= WORD_WIN_MAX code units, never splitting
// surrogate pairs) without converting the full string, caches the window contents for safe memcmp reuse, and advances
// sequentially with CFStringTokenizerAdvanceToNextToken when moving directly to the next token in the same window.
#define WORD_WIN_MAX 4096
#define WORD_WIN_CORE 4094
#define WORD_WIN_HALF 2048
#define WORD_WIN_MARGIN 256
#define WORD_WIN_KEEP_CTX 384

static pthread_mutex_t word_tok_mu = PTHREAD_MUTEX_INITIALIZER;
static CFLocaleRef word_tok_loc = NULL;
static CFStringTokenizerRef word_tok = NULL;
static NSString *word_tok_str = nil;
static uint16_t *word_tok_utf16 = NULL;
static CFIndex word_tok_win_s = -1;
static CFIndex word_tok_win_len = 0;
static CFIndex word_tok_s = -1, word_tok_e = -1;

static inline int word_win_is_break(uint16_t c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == 0x3000;
}

double mb_host_word_at(moonbit_string_t text, int32_t off) {
  if (!text || off < 0) return -1.0;
  CFIndex len = (CFIndex)Moonbit_array_length(text);
  if ((CFIndex)off >= len) return -1.0;
  const uint16_t *chars = (const uint16_t *)text;
  CFLocaleRef loc = CFLocaleCopyCurrent();
  pthread_mutex_lock(&word_tok_mu);
  BOOL loc_same = ((word_tok_loc == NULL && loc == NULL) ||
                   (word_tok_loc != NULL && loc != NULL && CFEqual(word_tok_loc, loc)));
  if (!loc_same || word_tok == NULL) {
    if (word_tok) { CFRelease(word_tok); word_tok = NULL; }
    if (word_tok_loc) { CFRelease(word_tok_loc); word_tok_loc = NULL; }
    word_tok_str = nil;
    word_tok_win_s = -1;
    word_tok_win_len = 0;
    word_tok_s = -1;
    word_tok_e = -1;
    word_tok_loc = loc ? (CFLocaleRef)CFRetain(loc) : NULL;
  }
  if (loc) CFRelease(loc);

  CFIndex cwin_s = word_tok_win_s;
  CFIndex cwin_len = word_tok_win_len;
  CFIndex cwin_e = cwin_s + cwin_len;
  BOOL win_covers_bounds =
      (word_tok != NULL && word_tok_utf16 != NULL && cwin_len > 0 && cwin_s >= 0 && cwin_e <= len);
  CFIndex cand_local = (CFIndex)off - cwin_s;
  BOOL in_cached_span =
      win_covers_bounds && word_tok_s >= 0 && word_tok_e > word_tok_s &&
      cand_local >= word_tok_s && cand_local < word_tok_e &&
      (cwin_s == 0 || word_tok_s > 0) &&
      (cwin_e == len || word_tok_e < cwin_len);
  BOOL in_safe_window =
      win_covers_bounds &&
      (cwin_s == 0 || (CFIndex)off >= cwin_s + WORD_WIN_MARGIN) &&
      (cwin_e == len || (CFIndex)off < cwin_e - WORD_WIN_MARGIN);
  BOOL win_same = NO;
  if ((in_cached_span || in_safe_window) &&
      memcmp(chars + cwin_s, word_tok_utf16, (size_t)cwin_len * sizeof(uint16_t)) == 0) {
    win_same = YES;
  }
  if (win_same && in_cached_span) {
    double cached = (double)(cwin_s + word_tok_s) * 4294967296.0 + (double)(cwin_s + word_tok_e);
    pthread_mutex_unlock(&word_tok_mu);
    return cached;
  }

  CFIndex win_s = cwin_s;
  CFIndex win_len = cwin_len;
  if (!win_same || word_tok == NULL) {
    CFIndex win_e;
    if (len <= WORD_WIN_MAX) {
      win_s = 0;
      win_e = len;
    } else {
      CFIndex raw_s, raw_e;
      if (cwin_len > 0 && cwin_s >= 0 && cwin_e <= len &&
          (CFIndex)off >= cwin_e - WORD_WIN_MARGIN && (CFIndex)off <= cwin_e + 512) {
        // Sequential forward step: keep WORD_WIN_KEEP_CTX of left context to advance ~3454 units per window.
        raw_s = (CFIndex)off - WORD_WIN_KEEP_CTX;
        if (raw_s < 0) raw_s = 0;
        raw_e = raw_s + WORD_WIN_CORE;
        if (raw_e > len) {
          raw_e = len;
          raw_s = len > WORD_WIN_CORE ? len - WORD_WIN_CORE : 0;
        }
      } else if (cwin_len > 0 && cwin_s >= 0 && cwin_e <= len &&
                 (CFIndex)off < cwin_s + WORD_WIN_MARGIN && (CFIndex)off + 512 >= cwin_s) {
        // Sequential backward step: keep WORD_WIN_KEEP_CTX of right context.
        raw_e = (CFIndex)off + WORD_WIN_KEEP_CTX;
        if (raw_e > len) raw_e = len;
        raw_s = raw_e > WORD_WIN_CORE ? raw_e - WORD_WIN_CORE : 0;
      } else {
        raw_s = (CFIndex)off - (WORD_WIN_HALF - 1);
        if (raw_s < 0) raw_s = 0;
        raw_e = raw_s + WORD_WIN_CORE;
        if (raw_e > len) {
          raw_e = len;
          raw_s = len > WORD_WIN_CORE ? len - WORD_WIN_CORE : 0;
        }
      }
      win_s = raw_s;
      if (win_s > 0) {
        CFIndex hi = (CFIndex)off - WORD_WIN_MARGIN - 1;
        for (CFIndex k = raw_s; k <= hi; k++) {
          if (word_win_is_break(chars[k])) { win_s = k + 1; break; }
        }
      }
      win_e = raw_e;
      if (win_e < len) {
        CFIndex lo = (CFIndex)off + WORD_WIN_MARGIN + 1;
        for (CFIndex k = raw_e - 1; k >= lo; k--) {
          if (word_win_is_break(chars[k])) { win_e = k; break; }
        }
      }
      if (win_s > 0 && chars[win_s] >= 0xDC00 && chars[win_s] <= 0xDFFF) win_s--;
      if (win_e < len && chars[win_e - 1] >= 0xD800 && chars[win_e - 1] <= 0xDBFF) win_e++;
    }
    win_len = win_e - win_s;
    if (!word_tok_utf16) {
      word_tok_utf16 = (uint16_t *)malloc(WORD_WIN_MAX * sizeof(uint16_t));
      if (!word_tok_utf16) {
        pthread_mutex_unlock(&word_tok_mu);
        return -1.0;
      }
    }
    memcpy(word_tok_utf16, chars + win_s, (size_t)win_len * sizeof(uint16_t));
    word_tok_win_s = win_s;
    word_tok_win_len = win_len;
    word_tok_s = -1;
    word_tok_e = -1;
    word_tok_str = [[NSString alloc] initWithCharacters:word_tok_utf16 length:(NSUInteger)win_len];
    if (word_tok == NULL) {
      word_tok = CFStringTokenizerCreate(NULL, (__bridge CFStringRef)word_tok_str, CFRangeMake(0, win_len),
                                         kCFStringTokenizerUnitWordBoundary, word_tok_loc);
    } else {
      CFStringTokenizerSetString(word_tok, (__bridge CFStringRef)word_tok_str, CFRangeMake(0, win_len));
    }
  }

  double out = -1.0;
  if (word_tok != NULL) {
    CFIndex local_off = (CFIndex)off - win_s;
    CFStringTokenizerTokenType type = kCFStringTokenizerTokenNone;
    CFRange r = {kCFNotFound, 0};
    BOOL used_advance = NO;
    if (win_same && word_tok_e >= 0 && local_off == word_tok_e) {
      type = CFStringTokenizerAdvanceToNextToken(word_tok);
      if (type != kCFStringTokenizerTokenNone) {
        r = CFStringTokenizerGetCurrentTokenRange(word_tok);
        if (r.location != kCFNotFound && r.length > 0 && r.location <= local_off &&
            local_off < r.location + r.length) {
          used_advance = YES;
        }
      }
    }
    if (!used_advance) {
      type = CFStringTokenizerGoToTokenAtIndex(word_tok, local_off);
      if (type != kCFStringTokenizerTokenNone) {
        r = CFStringTokenizerGetCurrentTokenRange(word_tok);
      }
    }
    if (type != kCFStringTokenizerTokenNone && r.location != kCFNotFound && r.length > 0) {
      CFIndex gs = win_s + r.location;
      CFIndex ge = gs + r.length;
      out = (double)gs * 4294967296.0 + (double)ge;
      if (local_off >= r.location && local_off < r.location + r.length) {
        word_tok_s = r.location;
        word_tok_e = r.location + r.length;
      } else {
        word_tok_s = -1;
        word_tok_e = -1;
      }
    } else {
      word_tok_s = -1;
      word_tok_e = -1;
    }
  }
  pthread_mutex_unlock(&word_tok_mu);
  return out;
}


// ---- text shaped off the frames' thread (hostapi::shape_detached: a ui::Worker's, ui::RichPrewarmer) ----

// A shaping table's fonts, keys and scratch let go of (it is then empty, as made)
static void shape_ctx_clear(shape_ctx *c) {
  ctx_font_cache_free(c);
  ctx_bmp_cache_free(c);
  local_keys_clear(c);
}

static void shape_ctx_free(shape_ctx *c) {
  shape_ctx_clear(c);
  free(c->from);
  free(c->simple);
  free(c->glyph_ok);
  free(c->alternate);
  free(c->glyph_adv);
  free(c->glyph_x);
  free(c->run_end_x);
  free(c->idx);
  free(c->pos);
  free(c->glyphs);
  free(c->base_adv);
  local_keys_free(c);
  memset(c, 0, sizeof *c);
}

// Each thread's own (shape_ctx_mine), let go of as the thread ends.
static pthread_key_t shape_ctx_key;
static pthread_once_t shape_ctx_once = PTHREAD_ONCE_INIT;
static int shape_ctx_key_made;
static _Atomic int shape_ctx_live;  // (made and not let go of yet: a test's count)

static void shape_ctx_end(void *p) {
  shape_ctx *c = p;
  if (!c) return;
  @autoreleasepool {
    shape_ctx_free(c);
  }
  free(c);
  atomic_fetch_sub_explicit(&shape_ctx_live, 1, memory_order_relaxed);
}

static void shape_ctx_make_key(void) { shape_ctx_key_made = pthread_key_create(&shape_ctx_key, shape_ctx_end) == 0; }

// This thread's own tables, made as it first shapes; NULL where there is no memory for them.
static shape_ctx *shape_ctx_mine(void) {
  pthread_once(&shape_ctx_once, shape_ctx_make_key);
  if (!shape_ctx_key_made) return NULL;
  shape_ctx *c = pthread_getspecific(shape_ctx_key);
  if (c) return c;
  c = calloc(1, sizeof *c);
  if (!c) return NULL;
  c->last_font_idx = -1;
  c->last_bmp = -1;
  // (none shaped yet: emptied, nothing in it, as it first begins)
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

// Text shaped on any thread but the frames' one (@hostapi.shape_detached), as mb_host_shape shapes it there
// (shape_line_ctx, in this thread's own tables): its clusters (start, length, advance, key) in `out`, `out_cap` doubles
// (at most out_cap / 4 clusters); 0 for no text; -1 where `out` holds no cluster, or the glyphs' generation is not
// `expected_gen` as it begins, or the faces, the keys or the generation moved on before it ended (no key it made is in
// a table the frames' thread made since).
static int32_t shape_detached(moonbit_string_t text, double size, int32_t weight, int32_t style, double *out,
                              int32_t out_cap, int32_t expected_gen, double **origins) {
  if (!out || out_cap < 4) return -1;
  int32_t len = text ? Moonbit_array_length(text) : 0;
  if (len <= 0) return 0;
  shape_guard g;
  g.gen = atomic_load_explicit(&published_gen, memory_order_acquire);
  g.face_epoch = atomic_load_explicit(&face_epoch, memory_order_acquire);
  g.sweep_epoch = atomic_load_explicit(&sweep_epoch, memory_order_acquire);
  if (g.gen != expected_gen) return -1;
  shape_ctx *c = shape_ctx_mine();
  if (!c) return -1;
  int32_t k;
  @autoreleasepool {
    if (c->cached_face_epoch != g.face_epoch || c->cached_sweep_epoch != g.sweep_epoch) {
      shape_ctx_clear(c);
      c->cached_face_epoch = g.face_epoch;
      c->cached_sweep_epoch = g.sweep_epoch;
    }
    c->guard = &g;
    c->aborted = 0;
    k = shape_line_ctx(c, (const unichar *)text, len, size, weight, style, out, out_cap / 4, origins);
    c->guard = NULL;
  }
  if (k < 0 || c->aborted) {
    c->aborted = 0;
    return -1;
  }
  return guard_holds(&g) ? k : -1;
}

int32_t mb_host_shape_detached(moonbit_string_t text, double size, int32_t weight, int32_t style, double *out,
                               int32_t out_cap, int32_t expected_gen) {
  return shape_detached(text, size, weight, style, out, out_cap, expected_gen, NULL);
}

int32_t mb_host_glyph_ink_bbox_detached_able(void) { return 1; }

int32_t mb_host_glyph_ink_bbox_detached(moonbit_string_t text, double size, int32_t weight, int32_t style,
                                        double *out, int32_t out_cap, int32_t expected_gen) {
  if (!out || out_cap < 7) return -1;
  shape_guard g;
  g.gen = expected_gen;
  g.face_epoch = atomic_load_explicit(&face_epoch, memory_order_acquire);
  g.sweep_epoch = atomic_load_explicit(&sweep_epoch, memory_order_acquire);
  if (!guard_holds(&g)) return -1;
  int len = text ? Moonbit_array_length(text) : 0;
  if (!len) return guard_holds(&g) ? 0 : -1;
  double *origins = NULL;
  int n = shape_detached(text, size, weight, style, out, out_cap / 7 * 4, expected_gen, &origins);
  if (n <= 0 || out[4*(n-1)] + out[4*(n-1)+1] != len || !guard_holds(&g)) return -1;
  shape_ctx *c = shape_ctx_mine();
  if (!c) return -1;
  @autoreleasepool {
    c->guard = &g;
    font_entry *entry = ctx_font_entry_for(c, size, weight, style);
    c->guard = NULL;
    if (!entry || !guard_holds(&g)) return -1;
    CFStringRef s = CFStringCreateWithCharactersNoCopy(NULL, (const UniChar *)text, len, kCFAllocatorNull);
    if (!s) return -1;
    CTLineRef line = make_line_cached_entry(s, entry, style);
    CFRelease(s);
    if (!line) return -1;
    for (int i = n - 1; i >= 0; --i) {
      memmove(out + 7*i, out + 4*i, 3*sizeof(double));
      memset(out + 7*i + 3, 0, 4*sizeof(double));
    }
    CFArrayRef runs = CTLineGetGlyphRuns(line);
    for (CFIndex r = 0; r < CFArrayGetCount(runs); ++r) {
      CTRunRef run = CFArrayGetValueAtIndex(runs, r);
      CTFontRef font = CFDictionaryGetValue(CTRunGetAttributes(run), kCTFontAttributeName);
      for (CFIndex j = 0; j < CTRunGetGlyphCount(run); ++j) {
        CFRange range = CFRangeMake(j, 1);
        CFIndex index;
        CTRunGetStringIndices(run, range, &index);
        if (index < 0 || index >= len || CFCharacterSetIsCharacterMember(
                CFCharacterSetGetPredefined(kCFCharacterSetWhitespaceAndNewline), text[index]) ||
            CFCharacterSetIsCharacterMember(CFCharacterSetGetPredefined(kCFCharacterSetControl), text[index])) continue;
        int lo = 0, hi = n;
        while (hi - lo > 1) {
          int mid = lo + (hi - lo)/2;
          if (out[7*mid] <= index) lo = mid;
          else hi = mid;
        }
        double *row = out + 7*lo;
        CGGlyph glyph;
        CGPoint pos;
        CTRunGetGlyphs(run, range, &glyph);
        CTRunGetPositions(run, range, &pos);
        CGRect ink = CTFontGetBoundingRectsForGlyphs(font, kCTFontOrientationHorizontal, &glyph, NULL, 1);
        if (CGRectIsEmpty(ink)) continue;
        double origin = origins ? origins[lo] : CTLineGetOffsetForStringIndex(line, (CFIndex)row[0], NULL);
        if (CTRunGetStatus(run) & kCTRunStatusRightToLeft)
          origin = CTLineGetOffsetForStringIndex(line, (CFIndex)(row[0]+row[1]), NULL);
        double x = pos.x - origin, y = -pos.y;
        double l = x + CGRectGetMinX(ink), t = y - CGRectGetMaxY(ink);
        double right = x + CGRectGetMaxX(ink), bottom = y - CGRectGetMinY(ink);
        int empty = row[3] == row[5] && row[4] == row[6];
        row[3] = empty ? l : fmin(row[3], l);
        row[4] = empty ? t : fmin(row[4], t);
        row[5] = empty ? right : fmax(row[5], right);
        row[6] = empty ? bottom : fmax(row[6], bottom);
      }
    }
    CFRelease(line);
  }
  return guard_holds(&g) ? n : -1;
}

int32_t mb_host_glyph_ink_bbox(moonbit_string_t text, double size, int32_t weight, int32_t style,
                               double *out, int32_t out_cap) {
  return mb_host_glyph_ink_bbox_detached(text, size, weight, style, out, out_cap,
                                         atomic_load_explicit(&published_gen, memory_order_acquire));
}
