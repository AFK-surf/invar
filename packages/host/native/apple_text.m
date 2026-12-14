// Text with Core Text: shaping into grapheme clusters with their advances,
// and rasterizing each cluster as it is asked for (drawn ahead, off the
// frames' thread, where it was shaped a frame before), put where MoonBit says
// (hostapi's atlas.pion) in an atlas: the words' (their cover, a byte a texel)
// or colour glyphs' (RGBA).
#import "apple.h"
#include "glyph_trim.h"
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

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
} glyph_entry;

static NSMutableDictionary<NSString *, NSNumber *> *keys;
static NSMutableArray<NSString *> *texts;
static glyph_entry *entries;
static int n_entries, cap_entries;
static int generation;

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
static CTFontDescriptorRef han_fallback(double size, int weight, bool mono) {
  CTFontRef sys = mb_platform_font(size, weight, mono);
  if (!sys) return NULL;
  CTFontRef han = CTFontCreateForString(sys, CFSTR("\u56FD"), CFRangeMake(0, 1));
  CFRelease(sys);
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

// Face `face` at this size and weight: its file for the nearest weight, a variable one at the weight itself; its digits
// all one width where `tabular`, its marks narrow where `proportional`, its fractions diagonal where `fractions`; Han
// it lacks drawn as the system's font draws it at the weight its Latin is drawn at (han_fallback; monospaced where
// `mono`), unless not `cascade` (what it fell back to before, its ascent and descent kept as lines' metrics).
static CTFontRef face_font(int face, double size, int weight, bool tabular, bool proportional, bool fractions, bool mono,
                           bool cascade) {
  NSArray<NSNumber *> *ws = face_weights[face];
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
  CTFontDescriptorRef d = (__bridge CTFontDescriptorRef)face_descs[face][best];
  CTFontDescriptorRef at = NULL;
  if (ws[best].intValue == 0) {
    // 'wght': the variable file at this weight
    at = CTFontDescriptorCreateCopyWithVariation(d, (__bridge CFNumberRef)@(0x77676874), (CGFloat)weight);
  }
  // the app's words and what people wrote with the web's alternates (global.css.ts: font-feature-settings "cv11",
  // "ss01": Inter's single-storey a, its open digits; a face without them is as it is)
  CTFontDescriptorRef feat = NULL;
  NSMutableArray *fs = [NSMutableArray new];
  if (face == 1 || face == 2) {
    [fs addObject:@{(__bridge id)kCTFontOpenTypeFeatureTag : @"cv11", (__bridge id)kCTFontOpenTypeFeatureValue : @1}];
    [fs addObject:@{(__bridge id)kCTFontOpenTypeFeatureTag : @"ss01", (__bridge id)kCTFontOpenTypeFeatureValue : @1}];
  }
  if (face_no_lig[face]) {
    [fs addObject:@{(__bridge id)kCTFontOpenTypeFeatureTag : @"calt", (__bridge id)kCTFontOpenTypeFeatureValue : @0}];
    [fs addObject:@{(__bridge id)kCTFontOpenTypeFeatureTag : @"liga", (__bridge id)kCTFontOpenTypeFeatureValue : @0}];
    [fs addObject:@{(__bridge id)kCTFontOpenTypeFeatureTag : @"clig", (__bridge id)kCTFontOpenTypeFeatureValue : @0}];
  }
  if (tabular) [fs addObjectsFromArray:tabular_figures()];
  if (proportional) [fs addObjectsFromArray:proportional_widths()];
  if (fractions) [fs addObjectsFromArray:diagonal_fractions()];
  NSMutableDictionary *extra = [NSMutableDictionary new];
  if (fs.count) extra[(__bridge id)kCTFontFeatureSettingsAttribute] = fs;
  if (cascade) {
    CTFontDescriptorRef han = han_fallback(size, ws[best].intValue ? ws[best].intValue : weight, mono);
    if (han) extra[(__bridge id)kCTFontCascadeListAttribute] = @[ CFBridgingRelease(han) ];
  }
  if (extra.count) feat = CTFontDescriptorCreateCopyWithAttributes(at ? at : d, (__bridge CFDictionaryRef)extra);
  CTFontRef f = CTFontCreateWithFontDescriptor(feat ? feat : at ? at : d, size, NULL);
  if (feat) CFRelease(feat);
  if (at) CFRelease(at);
  return f;
}

// what is asked to be drawn ahead (below), let go
static void ahead_forget(void);

// What was shaped and drawn before a face changed: forgotten (MoonBit drops its glyphs as the generation moves on).
#define MB_FACE_TRY 7
static int face_gen[MB_FACES];
static int keys_stale;  // the keys made before forgotten as the next frame starts (keys_sweep)
// The fonts asked for (font_entry_for), a flat table of the sizes, weights and styles asked since the faces last changed
// (the one asked last first: most calls): each its font, its metrics (mb_host_font_metrics) once measured, and the
// attributes a line is shaped and drawn with in it (line_attrs_for), by flags (1: no ligatures, 2: said to be English),
// each built once. At most FONT_CACHE_CAP of them (far more than a screen's sizes: a scale between its ends asked of
// every size would otherwise keep each passing size's font and its Core Text tables for good), the one used longest ago
// let go to make room for another. Only the frames' thread's; an entry's pointer is not kept past the next call (the
// table grows by realloc, an entry is let go and its slot taken), its font and attributes are where retained (Core
// Foundation's, on the heap: what is drawn ahead holds its attributes itself, MBAhead's attrs).
#define FONT_CACHE_CAP 256
typedef struct {
  double size;
  int weight, style;
  uint64_t used;  // when last asked (font_tick, 64 bits: never wraps): the least recently used let go first
  CTFontRef font;
  double metrics[6];
  uint8_t metrics_ready;  // 1: its own metrics measured (metrics[0..2, 5]); 2: Han's fallback's (metrics[3..4])
  // (its cap height, mb_host_font_cap_height, once asked)
  uint8_t cap_ready;
  double cap_height;
  CFDictionaryRef line_attrs[4];
} font_entry;
static font_entry *font_cache;
static int n_fonts, cap_fonts, last_font_idx = -1;
static uint64_t font_tick;
static int fonts_made;  // fonts made (make_font) since the start: a test's count of what was made again

// an entry's font and attributes let go of (it is then empty)
static void font_entry_release(font_entry *e) {
  for (int j = 0; j < 4; j++) {
    if (e->line_attrs[j]) CFRelease(e->line_attrs[j]);
    e->line_attrs[j] = NULL;
  }
  if (e->font) CFRelease(e->font);
  e->font = NULL;
}

static void font_cache_clear(void) {
  for (int i = 0; i < n_fonts; i++) font_entry_release(&font_cache[i]);
  n_fonts = 0;
  last_font_idx = -1;
  font_tick = 0;
}

// the table and its room let go of (no window shown: mb_text_trim)
static void font_cache_free(void) {
  font_cache_clear();
  free(font_cache);
  font_cache = NULL;
  cap_fonts = 0;
}
static void bmp_forget_face(int32_t face);
static void bmp_invalidate_ascii_nom(void);

static void face_changed(int32_t face) {
  font_cache_clear();
  ahead_forget();
  if (face >= MB_FACE_TRY && face < MB_FACES) {
    face_gen[face]++;
    bmp_forget_face(face);
    return;
  }
  bmp_invalidate_ascii_nom();
  generation++;
  keys_stale = 1;
}

static void faces_changed(void) {
  face_changed(0);
}

void mb_host_request_frame(void);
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

// Drawn at this many pixels a point (the screen the window is on): a change draws every glyph again, as a face's does
// (MoonBit places a glyph by its pixels at the scale it was drawn at).
void mb_text_set_scale(double scale) {
  frame_begins();
  if (scale == text_scale) return;
  text_scale = scale;
  ahead_forget();
  generation++;
}

int32_t mb_host_face_add(int32_t face, moonbit_string_t path, int32_t weight) {
  if (face <= 0 || face >= MB_FACES) return 0;
  NSURL *url = [NSURL fileURLWithPath:mb_ns_from_string(path)];
  CFArrayRef ds = CTFontManagerCreateFontDescriptorsFromURL((__bridge CFURLRef)url);
  if (!ds || CFArrayGetCount(ds) == 0) {
    if (ds) CFRelease(ds);
    return 0;
  }
  if (!face_descs[face]) {
    face_descs[face] = [NSMutableArray new];
    face_weights[face] = [NSMutableArray new];
  }
  [face_descs[face] addObject:(__bridge id)CFArrayGetValueAtIndex(ds, 0)];
  [face_weights[face] addObject:@(weight)];
  CFRelease(ds);
  face_changed(face);
  return 1;
}

int32_t mb_host_face_add_bytes(int32_t face, moonbit_bytes_t data, int32_t weight) {
  if (face <= 0 || face >= MB_FACES) return 0;
  CFDataRef d = CFDataCreate(NULL, data, Moonbit_array_length(data));
  CTFontDescriptorRef desc = CTFontManagerCreateFontDescriptorFromData(d);
  CFRelease(d);
  if (!desc) return 0;
  if (!face_descs[face]) {
    face_descs[face] = [NSMutableArray new];
    face_weights[face] = [NSMutableArray new];
  }
  [face_descs[face] addObject:(__bridge_transfer id)desc];
  [face_weights[face] addObject:@(weight)];
  face_changed(face);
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

// Face `face` set in the family installed here named `family`: its upright styles, each for its weight (a family's
// italics are not what its words take).
int32_t mb_host_face_add_family(int32_t face, moonbit_string_t family) {
  if (face <= 0 || face >= MB_FACES) return 0;
  NSDictionary *attrs = @{(id)kCTFontFamilyNameAttribute : mb_ns_from_string(family)};
  CTFontDescriptorRef base = CTFontDescriptorCreateWithAttributes((__bridge CFDictionaryRef)attrs);
  CFArrayRef ds = CTFontDescriptorCreateMatchingFontDescriptors(base, NULL);
  CFRelease(base);
  if (!ds) return 0;
  NSMutableArray *descs = [NSMutableArray new];
  NSMutableArray<NSNumber *> *weights = [NSMutableArray new];
  for (CFIndex i = 0; i < CFArrayGetCount(ds); i++) {
    CTFontDescriptorRef d = (CTFontDescriptorRef)CFArrayGetValueAtIndex(ds, i);
    NSDictionary *traits = (__bridge_transfer NSDictionary *)CTFontDescriptorCopyAttribute(d, kCTFontTraitsAttribute);
    uint32_t symbolic = [traits[(id)kCTFontSymbolicTrait] unsignedIntValue];
    if (symbolic & kCTFontItalicTrait) continue;
    [descs addObject:(__bridge id)d];
    [weights addObject:@(css_weight([traits[(id)kCTFontWeightTrait] doubleValue]))];
  }
  CFRelease(ds);
  if (descs.count == 0) return 0;
  face_descs[face] = descs;
  face_weights[face] = weights;
  face_changed(face);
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
  face_no_lig[face] = false;
  if (!face_descs[face].count) return;
  [face_descs[face] removeAllObjects];
  [face_weights[face] removeAllObjects];
  face_changed(face);
}

void mb_host_face_set_ligatures(int32_t face, int32_t on) {
  if (face <= 0 || face >= MB_FACES) return;
  bool no_lig = !on;
  if (face_no_lig[face] == no_lig) return;
  face_no_lig[face] = no_lig;
  face_changed(face);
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

// (the same size to the bit: a NaN one found again, not asked anew)
static bool same_size(double a, double b) { return memcmp(&a, &b, sizeof a) == 0; }

// The system font (style & 2: its monospaced face) at this size and weight;
// style & 1 its italic. A face without one (and what the cascade draws a
// cluster in, PingFang's Han) is slanted 12° as it is rasterized, as
// browsers synthesize an oblique.
static CTFontRef make_font(double size, int weight, int style) {
  int face = face_id(style);
  CTFontRef base = face ? face_font(face, size, weight, (style & 32) != 0, (style & 64) != 0, (style & 128) != 0,
                                    (style & 2) != 0, true)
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

static font_entry *font_entry_for(double size, int weight, int style) {
  if (last_font_idx >= 0) {
    font_entry *e = &font_cache[last_font_idx];
    if (same_size(e->size, size) && e->weight == weight && e->style == style) {
      e->used = ++font_tick;
      return e;
    }
  }
  for (int i = 0; i < n_fonts; i++) {
    font_entry *e = &font_cache[i];
    if (same_size(e->size, size) && e->weight == weight && e->style == style) {
      last_font_idx = i;
      e->used = ++font_tick;
      return e;
    }
  }
  int at;
  if (n_fonts < FONT_CACHE_CAP) {
    if (n_fonts == cap_fonts) {
      int ncap = cap_fonts ? cap_fonts * 2 : 32;
      if (ncap > FONT_CACHE_CAP) ncap = FONT_CACHE_CAP;
      font_cache = realloc(font_cache, sizeof(font_entry) * (size_t)ncap);
      cap_fonts = ncap;
    }
    at = n_fonts++;
  } else {
    // (full: the one used longest ago let go, its slot taken; a scan only where a font is made, dearer by far)
    at = 0;
    for (int i = 1; i < n_fonts; i++) {
      if (font_cache[i].used < font_cache[at].used) at = i;
    }
    font_entry_release(&font_cache[at]);
  }
  font_entry *e = &font_cache[at];
  memset(e, 0, sizeof *e);
  e->size = size;
  e->weight = weight;
  e->style = style;
  e->used = ++font_tick;
  e->font = make_font(size, weight, style);
  fonts_made++;
  last_font_idx = at;
  return e;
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

// Whether Core Text's own spacing of Chinese and Japanese words is left out (MBUI_AUTOSPACE=off or =mbui takes
// priority over runtime mb_host_set_host_autospace): the line said to be English, where Core Text (macOS 27) puts
// no room between Han and a Latin letter and sets no full-width mark closer, its letters kerned as before.
static int autospace_override = 1;  // 0: off, 1: on (default)

static int unspaced(void) {
  static int env_said = -2;  // -2: unread, -1: unset, 0: forced on, 1: forced off
  if (env_said == -2) {
    const char *v = getenv("MBUI_AUTOSPACE");
    if (!v || !*v) env_said = -1;
    else env_said = (strcmp(v, "off") == 0 || strcmp(v, "mbui") == 0) ? 1 : 0;
  }
  if (env_said >= 0) return env_said;
  return autospace_override == 0 ? 1 : 0;
}

void mb_host_set_host_autospace(int32_t on) {
  int next = on ? 1 : 0;
  if (autospace_override == next) return;
  autospace_override = next;
  faces_changed();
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

static int intern_at(NSString *cluster, double size, int weight, int style, double dx) {
  if (!keys) {
    keys = [NSMutableDictionary new];
    texts = [NSMutableArray new];
  }
  int fg = face_gen[face_id(style)];
  NSString *k = (dx == 0 && fg == 0)
                    ? [NSString stringWithFormat:@"%@\x01%g\x01%d\x01%d", cluster, size, weight, style]
                    : [NSString stringWithFormat:@"%@\x01%g\x01%d\x01%d\x01%.3f\x01%d", cluster, size, weight, style, dx, fg];
  NSNumber *n = keys[k];
  if (n) return n.intValue;
  if (n_entries == cap_entries) {
    cap_entries = cap_entries ? cap_entries * 2 : 1024;
    entries = realloc(entries, sizeof(glyph_entry) * cap_entries);
  }
  int id_ = n_entries++;
  entries[id_] = (glyph_entry){size, weight, style, 0, 0, 0, 0, 0, dx, 0, 0};
  [texts addObject:cluster];
  keys[k] = @(id_);
  return id_;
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
typedef struct {
  double size;
  int weight, style;
  uint64_t used;  // when last asked (bmp_tick)
  int *pages[256];
  uint8_t ascii_nom_ready;
  uint8_t kern_mode;         // 0: unprobed, 1: half-kern split, 2: next_x, 3: fallback
  uint8_t mono_ascii_state;  // 0: unprobed, 1: verified uniform mono ASCII, 2: rejected
  uint8_t shape_calls;       // saturating counter for lazy mono probe gating (>= 6)
  double mono_adv;           // verified uniform advance for printable ASCII 0x20..0x7E
  uint8_t tab_num_state;     // 0: unprobed, 1: verified tabular numerics (probe_tab_num), 2: rejected
  uint8_t tab_calls;         // saturating counter for lazy tabular probe gating (>= 2)
  CGGlyph tab_glyph[TAB_NUM_COUNT];  // each TAB_NUM_CHARS character's glyph as shaped in this font
  double tab_adv[TAB_NUM_COUNT];     // and its advance
  CGGlyph ascii_glyph[128];
  double ascii_nom[128];
} bmp_keys;
static bmp_keys *bmp_cache;
static int n_bmp, cap_bmp, last_bmp = -1;
static uint64_t bmp_tick;

static void bmp_entry_release(bmp_keys *b) {
  for (int p = 0; p < 256; p++) {
    free(b->pages[p]);
    b->pages[p] = NULL;
  }
}

// every font's paged keys let go of, and the table's room
static void bmp_cache_free(void) {
  for (int i = 0; i < n_bmp; i++) bmp_entry_release(&bmp_cache[i]);
  free(bmp_cache);
  bmp_cache = NULL;
  n_bmp = 0;
  cap_bmp = 0;
  last_bmp = -1;
  bmp_tick = 0;
}

static void bmp_invalidate_ascii_nom(void) {
  for (int i = 0; i < n_bmp; i++) {
    bmp_cache[i].ascii_nom_ready = 0;
    bmp_cache[i].kern_mode = 0;
    bmp_cache[i].mono_ascii_state = 0;
    bmp_cache[i].shape_calls = 0;
    bmp_cache[i].mono_adv = 0.0;
    bmp_cache[i].tab_num_state = 0;
    bmp_cache[i].tab_calls = 0;
    memset(bmp_cache[i].tab_glyph, 0, sizeof(bmp_cache[i].tab_glyph));
    memset(bmp_cache[i].tab_adv, 0, sizeof(bmp_cache[i].tab_adv));
  }
}

static void bmp_forget_face(int32_t face) {
  for (int i = 0; i < n_bmp; i++) {
    if (((bmp_cache[i].style >> 8) & 31) == face) {
      for (int p = 0; p < 256; p++) {
        free(bmp_cache[i].pages[p]);
        bmp_cache[i].pages[p] = NULL;
      }
      bmp_cache[i].ascii_nom_ready = 0;
      bmp_cache[i].kern_mode = 0;
      bmp_cache[i].mono_ascii_state = 0;
      bmp_cache[i].shape_calls = 0;
      bmp_cache[i].mono_adv = 0.0;
      bmp_cache[i].tab_num_state = 0;
      bmp_cache[i].tab_calls = 0;
      memset(bmp_cache[i].tab_glyph, 0, sizeof(bmp_cache[i].tab_glyph));
      memset(bmp_cache[i].tab_adv, 0, sizeof(bmp_cache[i].tab_adv));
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
    bk->kern_mode = 0;
  }
  return bk->ascii_nom;
}
static bmp_keys *bmp_for(double size, int weight, int style) {
  if (last_bmp >= 0) {
    bmp_keys *b = &bmp_cache[last_bmp];
    if (b->size == size && b->weight == weight && b->style == style) {
      b->used = ++bmp_tick;
      return b;
    }
  }
  for (int i = 0; i < n_bmp; i++) {
    if (bmp_cache[i].size == size && bmp_cache[i].weight == weight && bmp_cache[i].style == style) {
      last_bmp = i;
      bmp_cache[i].used = ++bmp_tick;
      return &bmp_cache[i];
    }
  }
  int at;
  if (n_bmp < BMP_CACHE_CAP) {
    if (n_bmp == cap_bmp) {
      int ncap = cap_bmp ? cap_bmp * 2 : 16;
      if (ncap > BMP_CACHE_CAP) ncap = BMP_CACHE_CAP;
      bmp_cache = realloc(bmp_cache, sizeof(bmp_keys) * (size_t)ncap);
      cap_bmp = ncap;
    }
    at = n_bmp++;
  } else {
    at = 0;
    for (int i = 1; i < n_bmp; i++) {
      if (bmp_cache[i].used < bmp_cache[at].used) at = i;
    }
    bmp_entry_release(&bmp_cache[at]);
  }
  bmp_keys *b = &bmp_cache[at];
  b->used = ++bmp_tick;
  b->size = size;
  b->weight = weight;
  b->style = style;
  memset(b->pages, 0, sizeof(b->pages));
  b->ascii_nom_ready = 0;
  b->kern_mode = 0;
  b->mono_ascii_state = 0;
  b->shape_calls = 0;
  b->mono_adv = 0.0;
  b->tab_num_state = 0;
  b->tab_calls = 0;
  memset(b->tab_glyph, 0, sizeof(b->tab_glyph));
  memset(b->tab_adv, 0, sizeof(b->tab_adv));
  last_bmp = at;
  return b;
}

// The key of a single-unit BMP cluster (dx == 0) in this font.
static int bmp_key(bmp_keys *bk, unichar c, double size, int weight, int style) {
  int hi = c >> 8, lo = c & 0xFF;
  int *page = bk->pages[hi];
  if (!page) {
    page = malloc(sizeof(int) * 256);
    for (int i = 0; i < 256; i++) page[i] = -1;
    bk->pages[hi] = page;
  }
  if (page[lo] < 0) page[lo] = intern([NSString stringWithCharacters:&c length:1], size, weight, style);
  return page[lo];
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

static int is_unit_clusters(const unichar *u, int32_t len) {
  return (scan_line_flags(u, len) & SCAN_UNITS) != 0;
}

// Where a caret before character `i` of `u` stands in `line` (takes_no_room: those skipped).
static double offset_at(CTLineRef line, const unichar *u, NSUInteger len, NSUInteger i) {
  while (i < len && takes_no_room(u[i])) i++;
  return CTLineGetOffsetForStringIndex(line, (CFIndex)i, NULL);
}

// Frames'-thread scratch buffers for shape_line (never shared with the background rasterizer queues).
static uint8_t *shape_from;
static uint8_t *shape_simple;
static uint8_t *shape_glyph_ok;
static double *shape_glyph_adv;
static double *shape_glyph_x;
static double *shape_run_end_x;
static size_t shape_char_cap;
static CFIndex *shape_idx;
static CGPoint *shape_pos;
static CGGlyph *shape_glyphs;
static size_t shape_glyph_cap;

static void ensure_shape_glyph_cap(size_t need) {
  if (need <= shape_glyph_cap) return;
  size_t nc = shape_glyph_cap ? shape_glyph_cap : 256;
  while (nc < need) nc *= 2;
  shape_idx = realloc(shape_idx, sizeof(CFIndex) * nc);
  shape_pos = realloc(shape_pos, sizeof(CGPoint) * nc);
  shape_glyphs = realloc(shape_glyphs, sizeof(CGGlyph) * nc);
  shape_glyph_cap = nc;
}

// Each character's share of the line's width (`adv[0..len)`, summing to it): its glyphs' base advances
// (CTRunGetBaseAdvancesAndOrigins), the room each takes before the shaper's offsets. A glyph's place
// (CTRunGetPositions) has its offset in it: a mark (an Arabic letter's dots, a vowel sign, a tanween, Hebrew points)
// is set off its letter and listed before it as the line is seen, so the step from one glyph's place to the next is
// no glyph's room (Noto Sans Arabic's فتح الدرج: a mark's 4.1pt offset taken from the letter before it and given to the
// word after the space, the space itself lost). The frames' thread's (shape_line's scratch).
static CGSize *shape_base_adv;
static size_t shape_base_cap;
static void line_char_advances(CTLineRef line, CFIndex len, double *adv) {
  memset(adv, 0, sizeof(double) * (size_t)(len + 1));
  CFArrayRef runs = CTLineGetGlyphRuns(line);
  CFIndex n_runs = CFArrayGetCount(runs);
  for (CFIndex r = 0; r < n_runs; r++) {
    CTRunRef run = CFArrayGetValueAtIndex(runs, r);
    CFIndex gc = CTRunGetGlyphCount(run);
    if (gc <= 0) continue;
    ensure_shape_glyph_cap((size_t)gc);
    if (shape_base_cap < shape_glyph_cap) {
      CGSize *nb = realloc(shape_base_adv, sizeof(CGSize) * shape_glyph_cap);
      if (!nb) return;
      shape_base_adv = nb;
      shape_base_cap = shape_glyph_cap;
    }
    const CFIndex *idx = CTRunGetStringIndicesPtr(run);
    if (!idx) {
      CTRunGetStringIndices(run, CFRangeMake(0, 0), shape_idx);
      idx = shape_idx;
    }
    CTRunGetBaseAdvancesAndOrigins(run, CFRangeMake(0, 0), shape_base_adv, NULL);
    for (CFIndex g = 0; g < gc; g++) {
      CFIndex ci = idx[g];
      if (ci >= 0 && ci < len) adv[ci] += shape_base_adv[g].width;
    }
  }
}


// make_line's line in fe's font, its attributes built once (line_attrs_for).
static CTLineRef make_line_cached_entry(CFStringRef s, font_entry *fe, int style) {
  return make_line_attrs_of((__bridge NSString *)s, line_attrs_for(fe, line_flags(style)));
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
static int32_t shape_line(moonbit_string_t text, int32_t len, double size, int32_t weight, int32_t style,
                          double *out, int32_t cap) {
  if (len <= 0 || cap <= 0) return 0;
  const unichar *u = (const unichar *)text;
  int flags = scan_line_flags(u, len);
  bmp_keys *bk = bmp_for(size, weight, style);
  font_entry *fe = font_entry_for(size, weight, style);
  CTFontRef f = fe->font;
  if ((flags & SCAN_MONO_ASCII) && (style & 2) && !(style & 128)) {
    if (bk->mono_ascii_state == 0) {
      if (bk->shape_calls < 6) {
        bk->shape_calls++;
      } else {
        probe_mono_ascii(bk, fe, style);
      }
    }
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
          out[i * 4 + 3] = bmp_key(bk, c, size, weight, style);
        }
      }
      return limit;
    }
  }
  // numbers set with tabular digits (TAB_NUM_CHARS and '\n' alone), once probe_tab_num proved the font sets each at
  // its nominal advance whatever is beside it (diagonal fractions, style & 128, join digits into one glyph)
  if ((flags & SCAN_TAB_NUM) && (style & 32) && !(style & (2 | 128))) {
    if (bk->tab_num_state == 0) {
      if (bk->tab_calls < 2) {
        bk->tab_calls++;
      } else {
        probe_tab_num(bk, fe, style);
      }
    }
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
          out[i * 4 + 3] = bmp_key(bk, c, size, weight, style);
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
  // Reusable frames'-thread scratch buffers:
  // - from[j]: whether any glyph came from character j (0 = part of a preceding ligature -> key -2)
  // - simple[j]: 0 = not 1-to-1 monotonic identity-matrix LTR, 1 = simple (non-ASCII/fallback/run>=254),
  //              2..255 = simple in primary-font run r = tag - 2
  // - glyph_ok[j]: whether character j's shaped glyph ID matches bk->ascii_glyph[u[j]]
  // - glyph_adv[j]: visual glyph advance sum (used for RTL lines)
  // - glyph_x[j]: leftmost glyph x position for character j (NAN: none)
  // - run_end_x[j]: exact pen x after the final glyph of a 1-to-1 or single-glyph LTR run ending at j (NAN: interior)
  size_t need_chars = (size_t)len + 1;
  if (need_chars > shape_char_cap) {
    size_t nc = shape_char_cap ? shape_char_cap : 256;
    while (nc < need_chars) nc *= 2;
    shape_from = realloc(shape_from, nc);
    shape_simple = realloc(shape_simple, nc);
    shape_glyph_ok = realloc(shape_glyph_ok, nc);
    shape_glyph_adv = realloc(shape_glyph_adv, sizeof(double) * nc);
    shape_glyph_x = realloc(shape_glyph_x, sizeof(double) * nc);
    shape_run_end_x = realloc(shape_run_end_x, sizeof(double) * nc);
    shape_char_cap = nc;
  }
  uint8_t *from = shape_from;
  uint8_t *simple = shape_simple;
  uint8_t *glyph_ok = shape_glyph_ok;
  double *glyph_adv = shape_glyph_adv;
  double *glyph_x = shape_glyph_x;
  double *run_end_x = shape_run_end_x;
  memset(from, 0, need_chars);
  memset(simple, 0, need_chars);
  memset(glyph_ok, 0, need_chars);
  for (int32_t j = 0; j <= len; j++) {
    glyph_x[j] = NAN;
    run_end_x[j] = NAN;
  }
  // Only the system monospaced face (face_id == 0) is guaranteed fixed-width without kerning; a user-configured face
  // slot with style & 2 may be proportional, so it goes through the nominal-advance + kern_mode path.
  // Keep diagonal fractions (style & 128) off the ASCII nominal-advance path so fraction ligatures stay intact.
  int mono = (style & 2) != 0 && face_id(style) == 0;
  const double *nom = (!has_no_room && !mono && !(style & 128)) ? bmp_ascii_nom(bk, f) : NULL;
  // TAB_NUM_CHARS in a font probe_tab_num proved: their shaped glyphs and advances are its, not the cmap's nominal ones
  // (the proportional digits' glyphs a tabular font does not draw)
  int tab_ok = (style & 32) && bk->tab_num_state == 1;
  int any_rtl = 0;
  int any_nonpos = 0;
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
      ensure_shape_glyph_cap((size_t)gc);
      if (!idx) {
        CTRunGetStringIndices(run, CFRangeMake(0, 0), shape_idx);
        idx = shape_idx;
      }
      if (!pos) {
        CTRunGetPositions(run, CFRangeMake(0, 0), shape_pos);
        pos = shape_pos;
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
    for (CFIndex g = 0; g < gc; g++) {
      CFIndex ci = idx[g];
      if (run_1to1 && ci != rr.location + g) run_1to1 = 0;
      if (!rtl && g > 0 && pos[g].x <= pos[g - 1].x) {
        if (!(pos[g].x == pos[g - 1].x && idx[g - 1] >= 0 && idx[g - 1] < len && u[idx[g - 1]] == '\n')) {
          any_nonpos = 1;
        }
      }
      if (ci < 0 || ci >= len) continue;
      from[ci] = 1;
      if (isnan(glyph_x[ci]) || pos[g].x < glyph_x[ci]) glyph_x[ci] = pos[g].x;
    }
    if (run_1to1 && rr.location >= 0 && rr.location + rr.length <= len) {
      int run_shifted = (r > 0 && (!runs_contig || isnan(prev_run_end) || fabs(pos[0].x - prev_run_end) > 1e-5));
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
      // 2..255 = simple and shaped with primary font `f` in run r = tag - 2 (eligible for ASCII caret fast path).
      // Only query CTRunGetAttributes when the run can contain a printable ASCII pair (zero overhead on CJK runs).
      uint8_t tag = 1;
      if (r < 254 && rr.length >= 2 && (u[rr.location] == '\n' || (u[rr.location] >= 0x20 && u[rr.location] <= 0x7E))) {
        CTFontRef rf = (CTFontRef)CFDictionaryGetValue(CTRunGetAttributes(run), kCTFontAttributeName);
        if (rf == f || (rf && CFEqual(rf, f))) {
          tag = (uint8_t)(r + 2);
          if (nom) {
            const CGGlyph *gs = CTRunGetGlyphsPtr(run);
            if (!gs) {
              ensure_shape_glyph_cap((size_t)gc);
              CTRunGetGlyphs(run, CFRangeMake(0, gc), shape_glyphs);
              gs = shape_glyphs;
            }
            for (CFIndex g = 0; g < gc; g++) {
              unichar uc = u[rr.location + g];
              int ts = tab_ok ? tab_num_slot(uc) : -1;
              if (uc >= 0x20 && uc <= 0x7E && gs[g] != 0
                  && gs[g] == (ts >= 0 ? bk->tab_glyph[ts] : bk->ascii_glyph[uc])) {
                // 2 = run-start glyph shifted by autospace (including right after leading '\n's at pos[0].x):
                // unkerned fast path only; kerned falls back to Core Text.
                int at_shifted_start = run_shifted && (g == 0 || (u[rr.location + g - 1] == '\n' && pos[g].x == pos[0].x));
                glyph_ok[rr.location + g] = at_shifted_start ? 2 : 1;
              }
            }
          }
        }
      }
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
  if (any_rtl) line_char_advances(line, len, glyph_adv);
  int32_t k = 0;
  NSUInteger i = 0;
  int fast_caret = !has_no_room && !any_rtl && !any_nonpos && n_runs > 0;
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
    NSUInteger next_i = r.location + r.length;
    double x1;
    // Avoid CTLineGetOffsetForStringIndex on simple 1-to-1 LTR boundaries and single-glyph run ends (including
    // embedded emoji): even a single call forces Core Text to lazily construct the whole line's caret table. Run
    // boundaries use run_end_x (preserving macOS 27 autospace dx on the following run), line end uses run_end_x /
    // CTLineGetTypographicBounds, CJK letters/trailing-punct/space, verified non-kerning UI symbols, and monospaced
    // ASCII use glyph_x[next_i], and proportional primary-font ASCII pairs use unkerned glyph_x[next_i] or the font's
    // probed kerning caret rule (half-kern split vs next_x).
    if (fast_caret) {
      NSUInteger last_i = next_i - 1;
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
        } else if (c >= 0x20 && c <= 0x7E && cn >= 0x20 && cn <= 0x7E) {
          if (mono) {
            x1 = glyph_x[next_i];
          } else if (nom && simple[r.location] >= 2 && simple[r.location] == simple[next_i]
                     && !isnan(glyph_x[r.location])) {
            if (glyph_ok[r.location] && !isnan(nom_c)) {
              double step = glyph_x[next_i] - glyph_x[r.location];
              if (fabs(step - nom_c) < 1e-6) {
                x1 = glyph_x[next_i];
              } else if (glyph_ok[r.location] == 1 && step > 0 && !((style & 32) && c >= '0' && c <= '9')) {
                if (bk->kern_mode == 1) {
                  x1 = 0.5 * (glyph_x[r.location] + glyph_x[next_i] + nom_c);
                } else if (bk->kern_mode == 2) {
                  x1 = glyph_x[next_i];
                } else if (bk->kern_mode == 0) {
                  x1 = CTLineGetOffsetForStringIndex(line, (CFIndex)next_i, NULL);
                  double half = 0.5 * (glyph_x[r.location] + glyph_x[next_i] + nom_c);
                  if (fabs(half - glyph_x[next_i]) > 1e-4) {
                    if (fabs(x1 - half) < 1e-5) bk->kern_mode = 1;
                    else if (fabs(x1 - glyph_x[next_i]) < 1e-5) bk->kern_mode = 2;
                    else bk->kern_mode = 3;
                  }
                } else {
                  x1 = CTLineGetOffsetForStringIndex(line, (CFIndex)next_i, NULL);
                }
              } else {
                x1 = CTLineGetOffsetForStringIndex(line, (CFIndex)next_i, NULL);
              }
            } else if (bk->kern_mode == 2 && (style & 32) && c >= '0' && c <= '9') {
              x1 = glyph_x[next_i];
            } else {
              x1 = CTLineGetOffsetForStringIndex(line, (CFIndex)next_i, NULL);
            }
          } else {
            x1 = CTLineGetOffsetForStringIndex(line, (CFIndex)next_i, NULL);
          }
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
      // after it: 你是O wner); elsewhere a letter is drawn where its cluster starts (a kerned pair's glyphs a hair
      // off it, as they always were)
      BOOL after_wide = r.location > 0 && u[r.location - 1] >= 0x2E80;
      if (!drawn && k > 0)
        key = -2;
      else if (r.length == 1 && (dx == 0 || (c < 128 && !after_wide)))
        key = bmp_key(bk, c, size, weight, style);
      else
        key = intern_at([NSString stringWithCharacters:u + r.location length:r.length], size, weight, style, dx);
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

// Whether words are drawn with the Mac's font smoothing (draw_cluster_with_attrs): the system's way, unless its user
// turned it off (AppleFontSmoothing 0) or MBUI_FONT_SMOOTHING=0 asks for the bare cover; never on iOS.
static bool mac_smooths_fonts(void) {
#if TARGET_OS_OSX
  static bool on;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    const char *env = getenv("MBUI_FONT_SMOOTHING");
    if (env && *env) {
      on = strcmp(env, "0") != 0;
    } else {
      Boolean set = false;
      CFIndex v = CFPreferencesGetAppIntegerValue(CFSTR("AppleFontSmoothing"), kCFPreferencesAnyApplication, &set);
      on = !set || v != 0;
    }
  });
  return on;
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
      CGPoint *pos = malloc(sizeof(CGPoint) * (gc > 0 ? gc : 1));
      CTRunGetPositions(run, CFRangeMake(0, 0), pos);
      for (CFIndex g = 0; g < gc; g++)
        if (isnan(iso) || pos[g].x < iso) iso = pos[g].x;
      free(pos);
    }
    shift = e_dx - (isnan(iso) ? 0 : iso);
  }
  shift += sub_px / sc;
  CGRect b = CTLineGetBoundsWithOptions(line, kCTLineBoundsUseGlyphPathBounds);
  if (color || b.size.width <= 0 || b.size.height <= 0) {
    CGFloat asc, desc;
    double w = CTLineGetTypographicBounds(line, &asc, &desc, NULL);
    b = CGRectMake(0, -desc, w, asc + desc);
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
  b = CGRectMake(x0 / sc, y0 / sc, (x1 - x0) / sc, (y1 - y0) / sc);
  int pw = x1 - x0, ph = y1 - y0;
  if (pw <= 0 || ph <= 0 || pw > 512 || ph > 512) {
    CFRelease(line);
    return d;
  }
  size_t bpr = (size_t)pw * 4;
  uint8_t *px = calloc(bpr * ph, 1);
  CGContextRef ctx =
      CGBitmapContextCreate(px, pw, ph, 8, bpr, device_rgb_cs(), (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
  // On the Mac, words are drawn as AppKit, Safari and Chrome draw them there: with the system's font smoothing (its
  // stems widened, about a fifth more ink, for dark words on light and light on dark alike, macOS 27), unless its
  // user turned that off. Its cover is taken as black words on white, (255 - red). iOS smooths no fonts: the cover is
  // the words' own, drawn in white on nothing.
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

static MBDrawn *draw_cluster(NSString *cluster, CTFontRef f, int style, double e_dx, double sub_px, double sc) {
  return draw_cluster_with(cluster, f, style, style_no_ligatures(style), unspaced() != 0, e_dx, sub_px, sc);
}

// `cluster`'s picture in the font of `size`, `weight` and `style`, set with that font's attributes as things are now
// (line_attrs_for: none built again).
static MBDrawn *draw_cluster_cached(NSString *cluster, double size, int weight, int style, double e_dx, double sub_px,
                                    double sc) {
  CFDictionaryRef attrs = line_attrs_for(font_entry_for(size, weight, style), line_flags(style));
  return draw_cluster_with_attrs(cluster, attrs, style, e_dx, sub_px, sc);
}

// the glyph drawn last (mb_host_glyph), its picture until it is put in its atlas (mb_host_glyph_put): its key with its
// phase
static int held_key = -1;
static MBDrawn *held;

// The glyph of `full_key` from its picture (drawn at text_scale): its box (in its cluster's entry), and the picture
// held for mb_host_glyph_put (where it goes in its atlas is MoonBit's: hostapi's atlas.pion). Its left is the bitmap's,
// a whole pixel: where the shaper set it and its phase are in the picture (draw_cluster).
static void place(int full_key, MBDrawn *d) {
  glyph_entry *e = &entries[key_base(full_key)];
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

// The oldest asked, let go with what of it is not begun, unless a phase of it is being drawn now; false when not.
// What of it was drawn and never taken, or never drawn, may be asked again.
static BOOL drop_oldest_drawn(void) {
  MBAhead *a = ahead_order.firstObject;
  if (!a) return NO;
  pthread_mutex_lock(&ahead_lock);
  BOOL idle = a.drawing == 0;
  uint8_t left = (uint8_t)(a.have | a.want);
  if (idle) {
    a.gone = YES;
    a.drawn = nil;
    a.have = 0;
    a.want = 0;
    a.first = 0;
    a.skip = 0;
  }
  pthread_mutex_unlock(&ahead_lock);
  if (!idle) return NO;
  if (a.key >= 0 && a.key < n_entries) entries[a.key].subs_queued &= (uint8_t)~left;
  ahead_let_go(a);
  return YES;
}

// Everything asked for let go: the faces or the scale changed, and what is drawn in them with it.
static void ahead_forget(void) {
  for (int i = 0; i < n_entries; i++) {
    entries[i].subs_queued = 0;
    entries[i].fg_queued = 0;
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
// on. Only where MoonBit reads the generation (text.pion text_arrive, as a frame starts: what it shaped is dropped as it
// sees it moved; faces.pion words_forgotten, what it shaped dropped just before), never where it may still draw by a key
// made before (a face given in a frame); a key past the table draws nothing (mb_host_glyph).
#define KEYS_MOST 65536
static void keys_sweep(void) {
  if (!keys_stale && n_entries <= KEYS_MOST) return;
  keys_stale = 0;
  ahead_forget();
  [keys removeAllObjects];
  [texts removeAllObjects];
  n_entries = 0;
  if (cap_entries > 1024) {
    free(entries);
    entries = NULL;
    cap_entries = 0;
  }
  if (cap_fg_pending > 1024) {
    free(fg_pending);
    fg_pending = NULL;
    cap_fg_pending = 0;
  }
  n_fg_pending = 0;
  bmp_cache_free();
  // (the fonts too: each passing size's Core Text tables let go with the keys shaped in it; made again as asked)
  font_cache_clear();
  held = nil;
  held_key = -1;
  generation++;
}

// No window shown (mac_app.m tell_state, after the app was told): the glyphs' keys and tables let go of now, not as the
// next frame starts (keys_sweep), as the atlases they were drawn into are (mb_render_trim); the generation moved on, so
// the app's first frame after drops what it shaped and placed before it draws (text.pion text_arrive). Called outside
// any frame: nothing drawn by a key made before is drawn again before the generation is read.
void mb_text_trim(void) {
  // (the fonts and their Core Text tables let go of whatever was asked: no key is made of them, the generation as it is)
  font_cache_free();
  // (none made since it was last let go of: the generation as it is, nothing the app placed dropped again)
  if (n_entries == 0 && n_bmp == 0) return;
  keys_stale = 1;
  keys_sweep();
}

// (apple_render.m) how many times an atlas's pages failed to be made: each a generation of its own
int32_t mb_render_atlas_lost_bumps(void);

static int32_t last_atlas_generation;

int32_t mb_host_atlas_generation(void) {
  keys_sweep();
  mb_text_flush_ahead();
  int32_t g = generation + mb_render_atlas_lost_bumps();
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
  if (k < 0 || k >= n_entries || want == 0 || ahead_of[@(k)]) return NO;
  if (ahead_order.count >= AHEAD_MOST && !drop_oldest_drawn()) return NO;
  glyph_entry *e = &entries[k];
  e->subs_queued |= want;
  MBAhead *a = [MBAhead new];
  a.key = k;
  a.cluster = texts[k];
  a.attrs = (__bridge NSDictionary *)line_attrs_for(font_entry_for(e->size, e->weight, e->style), line_flags(e->style));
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

// What was asked handed to the queues, a phase an item: each glyph's first phases over the cores there are (a page's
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
      dispatch_apply(firsts.count, DISPATCH_APPLY_AUTO, ^(size_t i) { draw_ahead(firsts[i], YES); });
    });
  }
  if (rests.count) {
    dispatch_async(ahead_rest_q, ^{
      dispatch_apply(rests.count, DISPATCH_APPLY_AUTO, ^(size_t i) { draw_ahead(rests[i], NO); });
    });
  }
}

static void ahead_ensure(void) {
  if (ahead_q) return;
  ahead_q = dispatch_queue_create(
      "mbui glyphs", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0));
  ahead_rest_q = dispatch_queue_create(
      "mbui glyphs' phases", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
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
    NSMutableArray<MBAhead *> *asked = [NSMutableArray new];
    NSMutableArray<MBAhead *> *firsts = [NSMutableArray new];
    for (int32_t i = 0; i < n; i++) {
      if (keys[i] < 0) continue;
      int k = key_base(keys[i]);
      if (k >= n_entries) continue;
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
            entries[k].subs_queued |= bit;
            if (a.batch != ahead_batch) {
              [firsts addObject:a];
              [ahead_order removeObject:a];
              [ahead_order addObject:a];
            }
          }
          continue;
        }
      }
      uint8_t want = (uint8_t)(bit | (SUB_ALL & ~entries[k].subs_queued));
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
      if (k < 0 || k >= n_entries) continue;
      entries[k].fg_queued = 0;
      uint8_t rest = (uint8_t)(SUB_ALL & ~entries[k].subs_queued);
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
  glyph_entry *e = &entries[key];
  MBDrawn *d = drawn_ahead(key, sub);
  if (!d) {
    d = draw_cluster_cached(texts[key], e->size, e->weight, e->style, e->dx, sub_dx(sub), text_scale);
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
}

// The glyph drawn last put in its atlas, its top left at x, y: a colour glyph's MB_ATLAS_COLOR_U across past its
// place in theirs (apple.h).
void mb_host_glyph_put(int32_t key, int32_t x, int32_t y) {
  int colour = x >= MB_ATLAS_COLOR_U;
  if (key != held_key || !held.px || colour != held.color) return;
  // (no memory to queue it: what the app placed there holds nothing; the generation moved on, so every glyph is
  // drawn and put again as the next frame begins, this one with them, not left drawn from an empty place)
  if (!mb_atlas_upload(colour, x - (colour ? MB_ATLAS_COLOR_U : 0), y, held.pw, held.ph, held.px)) put_refused();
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
  return mb_atlas_upload(0, x, y, w, h, px) ? 1 : 0;
}

// ---------------------------------------------------------------------------
// The platform's own drawing of a line (textref_native.pion, for src/textdiff): Core Text's CTLineDraw into a bitmap
// context, the same fonts as above and the same rasterizer settings (no font smoothing), so what differs from
// mbui's picture is where and how mbui puts each cluster.

static CGContextRef ref_ctx;
static uint8_t *ref_px;
static double ref_h, ref_sc;

static void ref_path(NSString *name, char *out, size_t cap) {
  const char *dir = getenv("MBUI_SHOT_DIR");
  snprintf(out, cap, "%s/%s.png", dir ? dir : ".", name.UTF8String);
}

void mb_host_ref_begin(double w, double h, double scale, int32_t bg) {
  if (ref_ctx) {
    CGContextRelease(ref_ctx);
    free(ref_px);
  }
  int pw = (int)round(w * scale), ph = (int)round(h * scale);
  ref_px = calloc((size_t)pw * ph * 4, 1);
  CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
  ref_ctx = CGBitmapContextCreate(ref_px, pw, ph, 8, (size_t)pw * 4, cs, (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
  CGColorSpaceRelease(cs);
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
    CGImageDestinationRef dst = CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL);
    int ok = 0;
    if (dst) {
      CGImageDestinationAddImage(dst, img, NULL);
      ok = CGImageDestinationFinalize(dst);
      CFRelease(dst);
    }
    CFRelease(url);
    CGImageRelease(img);
    CGContextRelease(ref_ctx);
    free(ref_px);
    ref_ctx = NULL;
    ref_px = NULL;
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
// Reuses the tokenizer and caches the last resolved token range per locale/paragraph so finger-drag word selection
// avoids rebuilding CFStringTokenizer and re-segmenting CJK text on every move sample.
static pthread_mutex_t word_tok_mu = PTHREAD_MUTEX_INITIALIZER;
static CFLocaleRef word_tok_loc = NULL;
static CFStringTokenizerRef word_tok = NULL;
static NSString *word_tok_str = nil;
static CFIndex word_tok_s = -1, word_tok_e = -1;
static double word_tok_res = -1.0;

double mb_host_word_at(moonbit_string_t text, int32_t off) {
  NSString *s = mb_ns_from_string(text);
  NSUInteger len = s.length;
  if (off < 0 || (NSUInteger)off >= len) return -1;
  CFLocaleRef loc = CFLocaleCopyCurrent();
  if (len > 65536) {
    CFStringTokenizerRef tok = CFStringTokenizerCreate(NULL, (__bridge CFStringRef)s, CFRangeMake(0, (CFIndex)len),
                                                       kCFStringTokenizerUnitWordBoundary, loc);
    CFRelease(loc);
    if (!tok) return -1;
    CFStringTokenizerTokenType type = CFStringTokenizerGoToTokenAtIndex(tok, off);
    double out = -1;
    if (type != kCFStringTokenizerTokenNone) {
      CFRange r = CFStringTokenizerGetCurrentTokenRange(tok);
      if (r.location != kCFNotFound && r.length > 0) out = (double)r.location * 4294967296.0 + (double)(r.location + r.length);
    }
    CFRelease(tok);
    return out;
  }
  pthread_mutex_lock(&word_tok_mu);
  BOOL loc_same = (word_tok_loc != NULL && loc != NULL && CFEqual(word_tok_loc, loc));
  if (!loc_same || word_tok == NULL) {
    if (word_tok) { CFRelease(word_tok); word_tok = NULL; }
    if (word_tok_loc) { CFRelease(word_tok_loc); word_tok_loc = NULL; }
    word_tok_str = nil;
    word_tok_s = -1;
    word_tok_e = -1;
    word_tok_loc = loc ? (CFLocaleRef)CFRetain(loc) : NULL;
  }
  if (loc) CFRelease(loc);
  BOOL str_same = (word_tok_str != nil && [word_tok_str isEqualToString:s]);
  if (str_same && word_tok != NULL && off >= word_tok_s && off < word_tok_e) {
    double cached = word_tok_res;
    pthread_mutex_unlock(&word_tok_mu);
    return cached;
  }
  if (!str_same || word_tok == NULL) {
    word_tok_str = [s copy];
    word_tok_s = -1;
    word_tok_e = -1;
    if (word_tok == NULL) {
      word_tok = CFStringTokenizerCreate(NULL, (__bridge CFStringRef)word_tok_str, CFRangeMake(0, (CFIndex)len),
                                         kCFStringTokenizerUnitWordBoundary, word_tok_loc);
    } else {
      CFStringTokenizerSetString(word_tok, (__bridge CFStringRef)word_tok_str, CFRangeMake(0, (CFIndex)len));
    }
  }
  double out = -1;
  if (word_tok != NULL) {
    CFStringTokenizerTokenType type = CFStringTokenizerGoToTokenAtIndex(word_tok, off);
    if (type != kCFStringTokenizerTokenNone) {
      CFRange r = CFStringTokenizerGetCurrentTokenRange(word_tok);
      if (r.location != kCFNotFound && r.length > 0) {
        out = (double)r.location * 4294967296.0 + (double)(r.location + r.length);
        if (off >= r.location && off < r.location + r.length) {
          word_tok_s = r.location;
          word_tok_e = r.location + r.length;
          word_tok_res = out;
        }
      }
    }
  }
  pthread_mutex_unlock(&word_tok_mu);
  return out;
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
