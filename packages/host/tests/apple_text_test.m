// packages/host/native/apple_text.m's glyph prewarm tests, on Core Text itself: glyphs first drawn on the frames'
// thread queue their other quarter-pixel phases once, as one batch at the frame's end (mb_text_flush_ahead), drawn
// byte-identical to the frames' thread; a phase a queue is still drawing is drawn here at once rather than waited for
// (the skip mask), its queue's picture dropped and its entry reclaimed; with as many asked as may be, a glyph more
// asked all the same; no more threads drawing ahead at once than ahead_width; a scale change mid-frame forgets what was
// pending; and frames racing the queues neither stall nor crash. And shape_line's fast paths (single-unit clusters,
// carets taken from the shaped glyphs, the nominal ASCII advances) held to the line Core Text shapes: every cluster,
// advance (< 1e-6) and key the same as its unoptimized reference's (shape_parity), the nominal advances forgotten as a
// face changes (ascii_nominal); diagonal fractions shaped whole in a font of their own (fractions); right-to-left words
// whose marks the shaper sets apart, each character the room the pen walks for it (rtl_marks); numbers in tabular
// digits from the platform's font and, once probed, in O(len), as the reference shapes them (tabular_fastpath). And
// words shaped off the frames' thread (mb_host_shape_detached): the same clusters, advances and keys to the bit as
// shape_line's (detached_parity); nothing made and -1 where asked wrongly or in a generation, faces or keys gone
// (detached_edges); six short-lived threads at once against this one shaping, drawing, changing faces and sweeping the
// keys, no key torn and every thread's tables let go of (detached_stress).
//   cc -Wall -Werror -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_text_test.m \
//     -framework Foundation -framework AppKit -framework CoreText -framework CoreGraphics -framework ImageIO \
//     -o target/apple_text_test && target/apple_text_test
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#import <AppKit/AppKit.h>
#import "../native/apple_text.m"

// (what apple_text.m asks of the rest of the host: the Mac's system face, as mac_app.m gives it, or none where
// platform_font_none says so, counted; an atlas and a snapshot it is not asked for here)
static int platform_font_none;
static _Atomic int platform_fonts_asked;
CTFontRef mb_platform_font(double size, int weight, int mono) {
  atomic_fetch_add_explicit(&platform_fonts_asked, 1, memory_order_relaxed);
  if (platform_font_none) return NULL;
  NSFontWeight w = weight >= 700 ? NSFontWeightBold
                   : weight >= 600 ? NSFontWeightSemibold
                   : weight >= 500 ? NSFontWeightMedium
                                   : NSFontWeightRegular;
  // mono 1: the monospaced face; 2: the system face with its digits all one width (style & 32, as tnum)
  NSFont *f = mono == 1   ? [NSFont monospacedSystemFontOfSize:size weight:w]
              : mono == 2 ? [NSFont monospacedDigitSystemFontOfSize:size weight:w]
                          : [NSFont systemFontOfSize:size weight:w];
  return (CTFontRef)CFBridgingRetain(f);
}
// (what was put last, as apple_render.m's queue would take it; the pages the words' atlas has, as it says them)
static int up_n, up_color, up_x, up_y, up_w, up_h, up_first, up_last;
static int pages_now = 1;
static int up_refuse;
int mb_atlas_upload(int color, int x, int y, int w, int h, const void *px) {
  if (up_refuse) return 0;
  up_n++;
  up_color = color, up_x = x, up_y = y, up_w = w, up_h = h;
  up_first = ((const uint8_t *)px)[0], up_last = ((const uint8_t *)px)[color ? w * h * 4 - 1 : w * h - 1];
  return 1;
}
int32_t mb_host_atlas_pages_now(int32_t colour) { return colour ? 1 : pages_now; }
static int frames_asked;
void mb_host_request_frame(void) { frames_asked++; }
static int32_t fake_atlas_lost_bumps;
static int32_t fake_atlas_rearm_bumps;
static int atlas_reset_calls;
int32_t mb_render_atlas_lost_bumps(void) { return fake_atlas_lost_bumps; }
int32_t mb_render_atlas_rearm_bumps(void) { return fake_atlas_lost_bumps + fake_atlas_rearm_bumps; }
void mb_render_atlas_reset(void) { atlas_reset_calls++; }
int mb_render_snapshot(const char *path) {
  (void)path;
  return 0;
}
moonbit_string_t moonbit_make_string_raw(int32_t n) {
  (void)n;
  return NULL;
}

static int failed;

#define CHECK(c, ...)                                                 \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s: ", __FILE__, __LINE__, #c); \
      fprintf(stderr, __VA_ARGS__);                                   \
      fprintf(stderr, "\n");                                          \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

// `s` shaped as mb_host_shape shapes it: its clusters (start, length, advance, key), how many
static int shape(NSString *s, double size, int style, double *out, int cap) {
  unichar buf[512];
  NSUInteger n = s.length < 512 ? s.length : 512;
  [s getCharacters:buf range:NSMakeRange(0, n)];
  return shape_line((moonbit_string_t)buf, (int32_t)n, size, 400, style, out, cap);
}

// `s` shaped at weight `weight` (shape: at 400).
static int shape_at(NSString *s, double size, int weight, int style, double *out, int cap) {
  unichar buf[64];
  NSUInteger n = s.length < 64 ? s.length : 64;
  [s getCharacters:buf range:NSMakeRange(0, n)];
  return shape_line((moonbit_string_t)buf, (int32_t)n, size, weight, style, out, cap);
}

static int key_of(NSString *c, double size, int style) {
  double out[4 * 8];
  int k = shape(c, size, style, out, 8);
  return k > 0 ? (int)out[3] : -1;
}

// Face `face` set in the installed family `family` (as mb_host_face_add_family is called); whether it was found.
// (the name in a string laid out as the host's strings are: its length in the header just before its characters)
static int face_family(int face, NSString *family) {
  uint32_t mem[2 + 64] = {0};
  NSUInteger n = family.length < 128 ? family.length : 128;
  mem[0] = (uint32_t)n;
  [family getCharacters:(unichar *)(mem + 2) range:NSMakeRange(0, n)];
  return mb_host_face_add_family(face, (moonbit_string_t)(mem + 2));
}

static void drain_ahead_queues(void) {
  dispatch_sync(ahead_q, ^{
                });
  dispatch_sync(ahead_rest_q, ^{
                });
}

static BOOL drawn_eq(MBDrawn *d, MBDrawn *r) {
  if (!d || !r) return d == r;
  if (d.pw != r.pw || d.ph != r.ph || d.color != r.color || !CGRectEqualToRect(d.b, r.b)) return NO;
  if (!d.px || !r.px) return d.px == r.px;
  return memcmp(d.px, r.px, (size_t)d.pw * d.ph * (d.color ? 4 : 1)) == 0;
}

// What the frames' thread draws of glyph `k` at phase `sub` itself.
static MBDrawn *drawn_here(int k, int sub) {
  glyph_entry *e = entry_at(k);
  return draw_cluster(text_at(k), font_for(e->size, e->weight, e->style), e->style, e->dx, sub_dx(sub), text_scale);
}

// Glyphs first drawn on the frames' thread ask nothing of the queues while the frame draws; at its end
// (mb_text_flush_ahead, also from mb_host_atlas_generation and mb_host_glyphs_ahead) their other phases are asked
// in one batch, drawn as the frames' thread draws them, to the byte.
static void flush_batched(void) {
  mb_host_atlas_generation();
  ahead_ensure();
  drain_ahead_queues();
  int k1 = key_of(@"批", 19, 0);
  int k2 = key_of(@"刷", 19, 0);
  CHECK(k1 >= 0 && k2 >= 0, "no keys");
  double out[8] = {0};
  mb_host_glyph(k1 | (0 << 26), out);
  mb_host_glyph(k2 | (2 << 26), out);
  mb_host_glyph(k1 | (0 << 26), out);  // (drawn twice in a frame: pending once)
  drain_ahead_queues();
  CHECK(n_fg_pending == 2, "pending %d, not 2", n_fg_pending);
  CHECK(entry_at(k1)->subs_queued == 0x1 && entry_at(k1)->fg_queued == 1, "k1 mid-frame (subs=%u fg=%u)",
        entry_at(k1)->subs_queued, entry_at(k1)->fg_queued);
  CHECK(entry_at(k2)->subs_queued == 0x4 && entry_at(k2)->fg_queued == 1, "k2 mid-frame (subs=%u fg=%u)",
        entry_at(k2)->subs_queued, entry_at(k2)->fg_queued);
  CHECK(ahead_of[@(k1)] == nil && ahead_of[@(k2)] == nil, "asked of the queues mid-frame");

  mb_text_flush_ahead();
  CHECK(n_fg_pending == 0, "pending left after flush: %d", n_fg_pending);
  mb_text_flush_ahead();  // (nothing pending: nothing asked)
  drain_ahead_queues();
  CHECK(entry_at(k1)->subs_queued == SUB_ALL && entry_at(k1)->fg_queued == 0, "k1 not flushed");
  CHECK(entry_at(k2)->subs_queued == SUB_ALL && entry_at(k2)->fg_queued == 0, "k2 not flushed");
  for (int s = 1; s < SUB_COUNT; s++) {
    MBDrawn *d = drawn_ahead(k1, s);
    CHECK(d != nil, "k1 phase %d missing", s);
    CHECK(drawn_eq(d, drawn_here(k1, s)), "k1 phase %d not as the frames' thread draws it", s);
  }
  CHECK(drawn_ahead(k1, 0) == nil, "k1 phase 0 drawn again");
  for (int s = 0; s < SUB_COUNT; s++) {
    if (s == 2) continue;
    MBDrawn *d = drawn_ahead(k2, s);
    CHECK(d != nil && drawn_eq(d, drawn_here(k2, s)), "k2 phase %d missing or unlike", s);
  }
  CHECK(drawn_ahead(k2, 2) == nil, "k2 phase 2 drawn again");
  CHECK(ahead_of[@(k1)] == nil && ahead_of[@(k2)] == nil, "ahead_of not cleared");

  // the frame's end in mb_host_atlas_generation, as the next frame starts
  int k3 = key_of(@"帧", 19, 0);
  mb_host_glyph(k3 | (1 << 26), out);
  CHECK(n_fg_pending == 1 && ahead_of[@(k3)] == nil, "k3 asked mid-frame");
  mb_host_atlas_generation();
  CHECK(n_fg_pending == 0 && ahead_of[@(k3)] != nil, "mb_host_atlas_generation did not flush");
  drain_ahead_queues();
  for (int s = 0; s < SUB_COUNT; s++) {
    if (s != 1) CHECK(drawn_ahead(k3, s) != nil, "k3 phase %d missing", s);
  }
  printf("flush_batched: ok\n");
}

// A phase a queue is drawing when the frames' thread comes to it: not waited for, marked skipped (asked again: kept);
// the queue's picture of it dropped when it is done and the entry, empty, reclaimed.
static void skip_mask(void) {
  ahead_ensure();
  drain_ahead_queues();
  int k = key_of(@"跳", 19, 0);
  CHECK(k >= 0, "no key");
  MBAhead *a = [MBAhead new];
  a.key = k;
  a.cluster = text_at(k);
  font_entry *fe = font_entry_for(entry_at(k)->size, entry_at(k)->weight, entry_at(k)->style);
  a.attrs = (__bridge NSDictionary *)line_attrs_for(fe, 0);
  a.style = entry_at(k)->style;
  a.dx = entry_at(k)->dx;
  a.scale = text_scale;
  a.drawing = (uint8_t)(1 << 1);
  a.drawn = [NSMutableArray arrayWithObjects:NSNull.null, NSNull.null, NSNull.null, NSNull.null, nil];
  ahead_of[@(k)] = a;
  [ahead_order addObject:a];

  // (the old drawn_ahead waited here for the queue, which never finishes: a deadlock the watchdog would catch)
  MBDrawn *d = drawn_ahead(k, 1);
  CHECK(d == nil, "expected nil while drawing");
  CHECK((a.skip & (1 << 1)) != 0, "skip bit not set");
  CHECK(ahead_of[@(k)] == a, "entry let go while drawing");
  double out[8] = {0};
  mb_host_glyph(k | (1 << 26), out);
  CHECK(out[2] > 0 && out[3] > 0, "not drawn here at once (%g x %g)", out[2], out[3]);
  CHECK(n_fg_pending == 0, "glyph with an entry pending again");

  int32_t req[1] = {k | (1 << 26)};
  mb_host_glyphs_ahead(req, 1);
  CHECK((a.skip & (1 << 1)) == 0, "asked again and still skipped");

  // a queue's draw of a skipped phase: its picture dropped, nothing left to take
  a.drawing = 0;
  a.want = (uint8_t)(1 << 1);
  a.first = (uint8_t)(1 << 1);
  a.skip = (uint8_t)(1 << 1);
  dispatch_sync(ahead_q, ^{
    draw_ahead(a, YES);
  });
  CHECK(a.drawing == 0 && a.want == 0 && a.skip == 0 && a.have == 0,
        "skipped phase kept (drawing=%u want=%u skip=%u have=%u)", a.drawing, a.want, a.skip, a.have);
  CHECK(a.drawn[1] == NSNull.null, "skipped picture kept");
  CHECK(ahead_of[@(k)] == a, "empty entry let go before reclaimed");
  while (ahead_order.firstObject != a && drop_oldest_drawn()) {
  }
  CHECK(drop_oldest_drawn(), "empty entry not reclaimed");
  CHECK(ahead_of[@(k)] == nil, "reclaimed entry still asked");
  entry_at(k)->subs_queued = 0;
  printf("skip_mask: ok\n");
}

// As many asked as may be, a phase of the oldest being drawn: a glyph more is asked all the same, the oldest none of
// which is being drawn let go for it, and may be asked again.
static void full_asked(void) {
  ahead_ensure();
  drain_ahead_queues();
  ahead_forget();
  dispatch_suspend(ahead_q);
  dispatch_suspend(ahead_rest_q);
  int first = -1, second = -1, last = -1;
  for (int i = 0; i <= AHEAD_MOST; i++) {
    unichar c = (unichar)(0x5000 + i);
    int32_t k = key_of([NSString stringWithCharacters:&c length:1], 18, 0);
    if (i == 0) first = k;
    if (i == 1) second = k;
    if (i == AHEAD_MOST) {
      CHECK(ahead_order.count == AHEAD_MOST, "%lu asked", (unsigned long)ahead_order.count);
      ahead_of[@(first)].drawing = 1;
      last = k;
    }
    mb_host_glyphs_ahead(&k, 1);
  }
  CHECK(ahead_of[@(last)] != nil, "not asked: the oldest is being drawn");
  CHECK(ahead_of[@(first)] != nil, "let go while it is being drawn");
  CHECK(ahead_of[@(second)] == nil && entry_at(second)->subs_queued == 0, "the oldest not being drawn kept");
  CHECK(ahead_order.count == AHEAD_MOST, "%lu asked, more than may be", (unsigned long)ahead_order.count);
  ahead_of[@(first)].drawing = 0;
  dispatch_resume(ahead_q);
  dispatch_resume(ahead_rest_q);
  drain_ahead_queues();
  ahead_forget();
  printf("full_asked: ok\n");
}

// Evicting an entry whose phases were already drawn (a.have) keeps those bits in subs_queued while clearing only
// never-drawn phases (a.want), and a later mb_host_glyphs_ahead call does not re-enqueue phases already in subs_queued.
static void evicted_have_not_requeued(void) {
  ahead_ensure();
  drain_ahead_queues();
  ahead_forget();
  dispatch_suspend(ahead_q);
  dispatch_suspend(ahead_rest_q);
  unichar c = 0x5600;
  int32_t k = key_of([NSString stringWithCharacters:&c length:1], 18, 0);
  entry_at(k)->subs_queued = 0x5;
  MBAhead *a = [MBAhead new];
  a.key = k;
  a.cluster = text_at(k);
  font_entry *fe = font_entry_for(entry_at(k)->size, entry_at(k)->weight, entry_at(k)->style);
  a.attrs = (__bridge NSDictionary *)line_attrs_for(fe, 0);
  a.style = entry_at(k)->style;
  a.dx = entry_at(k)->dx;
  a.scale = text_scale;
  a.have = 0x1;
  a.want = 0x4;
  a.drawn = [NSMutableArray arrayWithObjects:NSNull.null, NSNull.null, NSNull.null, NSNull.null, nil];
  ahead_of[@(k)] = a;
  [ahead_order addObject:a];
  CHECK(drop_oldest_drawn(), "drawn entry not evicted");
  CHECK(ahead_of[@(k)] == nil, "evicted entry still present");
  CHECK(entry_at(k)->subs_queued == 0x1, "subs_queued after evict: got 0x%x, want 0x1", entry_at(k)->subs_queued);
  int32_t req = k;
  mb_host_glyphs_ahead(&req, 1);
  CHECK(ahead_of[@(k)] != nil, "missing phases not queued");
  CHECK(ahead_of[@(k)].want == 0xE, "re-queued already-drawn phase: got 0x%x, want 0xE", ahead_of[@(k)].want);
  ahead_forget();
  entry_at(k)->subs_queued = SUB_ALL;
  mb_host_glyphs_ahead(&req, 1);
  CHECK(ahead_of[@(k)] == nil, "re-queued glyph with all phases in subs_queued");
  dispatch_resume(ahead_q);
  dispatch_resume(ahead_rest_q);
  drain_ahead_queues();
  ahead_forget();
  printf("evicted_have_not_requeued: ok\n");
}

// What is drawn ahead at once: each asked for once, taken in order, on no more threads than ahead_width.
static void bounded_width(void) {
  enum { MANY = 200 };
  static _Atomic int now, most, times[MANY];
  int was = ahead_width;
  for (int width = 1; width <= 2; width++) {
    ahead_width = width;
    atomic_store(&now, 0), atomic_store(&most, 0);
    for (int i = 0; i < MANY; i++) atomic_store(&times[i], 0);
    ahead_each(MANY, ^(size_t i) {
      int n = atomic_fetch_add(&now, 1) + 1, m = atomic_load(&most);
      while (n > m && !atomic_compare_exchange_weak(&most, &m, n)) {
      }
      atomic_fetch_add(&times[i], 1);
      usleep(200);
      atomic_fetch_sub(&now, 1);
    });
    CHECK(atomic_load(&most) <= width, "%d drawn at once, not %d at most", atomic_load(&most), width);
    for (int i = 0; i < MANY; i++) CHECK(atomic_load(&times[i]) == 1, "%d drawn %d times", i, atomic_load(&times[i]));
  }
  ahead_width = was;
  ahead_each(0, ^(size_t i) { CHECK(0, "%zu drawn of none", i); });
  printf("bounded_width: ok\n");
}

// The scale changed with glyphs pending and phases being drawn: all forgotten, nothing drawn at the old scale taken.
static void scale_change(void) {
  ahead_ensure();
  drain_ahead_queues();
  NSString *page = @"缩放切换时帧末预热的字形全部作废Scale change drops pending glyphs";
  double out[4 * 128];
  int n = shape(page, 17, 0, out, 128);
  CHECK(n > 10, "page shaped to %d", n);
  double g[8];
  for (int i = 0; i < n; i++) mb_host_glyph((int)out[4 * i + 3], g);
  CHECK(n_fg_pending > 0, "nothing pending");
  int32_t keys[128];
  for (int i = 0; i < n; i++) keys[i] = (int)out[4 * i + 3] | (1 << 26);
  int32_t many[128];
  double out2[4 * 128];
  int n2 = shape(@"另一页尚未画过的字形在队列里画着", 21, 0, out2, 128);
  for (int i = 0; i < n2; i++) many[i] = (int)out2[4 * i + 3];
  mb_host_glyphs_ahead(many, n2);  // (also flushes what is pending)
  int gen = generation;
  mb_text_set_scale(3.0);
  CHECK(generation == gen, "scale change must not move generation on");
  CHECK(n_fg_pending == 0 && ahead_of.count == 0 && ahead_order.count == 0, "not forgotten (pending %d, asked %lu)",
        n_fg_pending, (unsigned long)ahead_of.count);
  for (int i = 0; i < n_entries; i++) {
    if (entry_at(i)->fg_queued || entry_at(i)->subs_queued) {
      CHECK(0, "entry %d still queued", i);
      break;
    }
  }
  mb_text_flush_ahead();
  drain_ahead_queues();
  CHECK(ahead_of.count == 0, "flushed after the scale changed");
  // drawn again at the new scale: ahead as here
  for (int i = 0; i < n; i++) mb_host_glyph(keys[i] & ~(3 << 26), g);
  mb_text_flush_ahead();
  drain_ahead_queues();
  int k = (int)out[3];
  MBDrawn *d = drawn_ahead(k, 1);
  CHECK(d != nil && drawn_eq(d, drawn_here(k, 1)), "not drawn at the new scale");
  mb_text_set_scale(2.0);
  printf("scale_change: ok\n");
}

// Frames racing the queues: pages asked ahead and drawn at once at every phase (taking, skipping, drawing here),
// flushed, the scale changed between some; each glyph drawn as the frames' thread draws it, no stall, no crash.
static void racing(void) {
  ahead_ensure();
  drain_ahead_queues();
  NSString *page = @"文字渲染横向推入页面每个字形的四分之一像素相位Rendering every glyph's phases ahead 0123456789";
  int sizes[] = {13, 15, 17, 19, 23};
  for (int round = 0; round < 60; round++) {
    @autoreleasepool {
      double out[4 * 256];
      int n = shape(page, sizes[round % 5], round & 1, out, 256);
      int32_t keys[256];
      for (int i = 0; i < n; i++) keys[i] = (int)out[4 * i + 3] | ((round % SUB_COUNT) << 26);
      mb_host_glyphs_ahead(keys, n);
      double g[8];
      for (int s = 0; s < SUB_COUNT; s++) {
        for (int i = 0; i < n; i++) {
          int k = key_base(keys[i]);
          mb_host_glyph(k | (s << 26), g);
          if (round % 7 == 0 && s == 1 && i % 9 == 0) {
            MBDrawn *h = drawn_here(k, s);
            CHECK((h.px ? h.pw / text_scale : 0) == entry_at(k)->w, "round %d glyph %d phase %d drawn unlike", round,
                  i, s);
          }
        }
        mb_text_flush_ahead();
      }
      if (round % 10 == 9) mb_text_set_scale(round % 20 == 9 ? 3.0 : 2.0);
      if (round % 15 == 14) mb_host_atlas_generation();
    }
  }
  drain_ahead_queues();
  mb_text_set_scale(2.0);
  drain_ahead_queues();
  CHECK(ahead_order.count <= AHEAD_MOST, "more asked than AHEAD_MOST: %lu", (unsigned long)ahead_order.count);
  printf("racing: ok\n");
}

// The reference takes the next glyph position for simple ASCII pairs, Core Text carets
// elsewhere. Ask NSString for every cluster and intern every key from its string.
static double ref_offset_at(CTLineRef line, NSString *s, NSUInteger len, NSUInteger i) {
  while (i < len && takes_no_room([s characterAtIndex:i])) i++;
  return CTLineGetOffsetForStringIndex(line, (CFIndex)i, NULL);
}

static int32_t shape_line_with_font_ref(const unichar *text, int32_t len, CTFontRef f, double size, int32_t weight,
                                        int32_t style, double *out, int32_t cap) {
  NSString *s = [[NSString alloc] initWithCharacters:text length:(NSUInteger)len];
  CTLineRef line = make_line(s, f, style);
  uint8_t *from = calloc((size_t)len + 1, 1);
  int any_rtl = 0;
  BOOL use_positions = !(style & 128);
  for (int j = 0; j < len; j++) if (takes_no_room(text[j])) use_positions = NO;
  uint8_t *pair = calloc((size_t)len + 1, 1);
  double *glyph_adv = calloc((size_t)len + 1, sizeof(double));
  double *glyph_x = malloc(sizeof(double) * ((size_t)len + 1));
  for (int32_t j = 0; j <= len; j++) glyph_x[j] = NAN;
  CFArrayRef runs = CTLineGetGlyphRuns(line);
  for (CFIndex r = 0; r < CFArrayGetCount(runs); r++) {
    CTRunRef run = CFArrayGetValueAtIndex(runs, r);
    CFIndex gc = CTRunGetGlyphCount(run);
    CFIndex *idx = malloc(sizeof(CFIndex) * (size_t)(gc > 0 ? gc : 1));
    CGPoint *pos = malloc(sizeof(CGPoint) * (size_t)(gc > 0 ? gc : 1));
    CTRunGetStringIndices(run, CFRangeMake(0, 0), idx);
    CTRunGetPositions(run, CFRangeMake(0, 0), pos);
    if (CTRunGetStatus(run) & kCTRunStatusRightToLeft) any_rtl = 1;
    CFRange span = CTRunGetStringRange(run);
    BOOL simple = gc == span.length && span.location >= 0 && span.location + span.length <= len
                  && !(CTRunGetStatus(run) & (kCTRunStatusNonMonotonic | kCTRunStatusHasNonIdentityMatrix));
    for (CFIndex g = 0; g < gc; g++) {
      if (idx[g] != span.location + g) simple = NO;
      if (g && pos[g].x <= pos[g-1].x &&
          !(pos[g].x == pos[g-1].x && idx[g-1] >= 0 && idx[g-1] < len && text[idx[g-1]] == '\n')) use_positions = NO;
    }
    if (simple) for (CFIndex g = 1; g < gc; g++) {
      unichar a = text[idx[g-1]], b = text[idx[g]];
      if (a >= ' ' && a <= '~' && b >= ' ' && b <= '~') pair[idx[g]] = 1;
    }
    for (CFIndex g = 0; g < gc; g++) {
      if (idx[g] < 0 || idx[g] >= len) continue;
      from[idx[g]] = 1;
      if (isnan(glyph_x[idx[g]]) || pos[g].x < glyph_x[idx[g]]) glyph_x[idx[g]] = pos[g].x;
    }
    free(idx);
    free(pos);
  }
  // (a right-to-left line's characters' room as they are seen: line_char_advances, held to the carets by rtl_marks)
  if (any_rtl) line_char_advances(&main_ctx, line, len, glyph_adv);
  int32_t k = 0;
  NSUInteger i = 0;
  double x0 = ref_offset_at(line, s, (NSUInteger)len, 0);
  while (i < (NSUInteger)len && k < cap) {
    NSRange r = [s rangeOfComposedCharacterSequenceAtIndex:i];
    unichar c = [s characterAtIndex:r.location];
    if (r.location != i) x0 = ref_offset_at(line, s, (NSUInteger)len, r.location);
    double start_x = x0;
    double x1 = ref_offset_at(line, s, (NSUInteger)len, r.location + r.length);
    NSUInteger next = NSMaxRange(r);
    if (use_positions && !any_rtl && r.length == 1 && pair[next] &&
        [s rangeOfComposedCharacterSequenceAtIndex:next].length == 1) x1 = glyph_x[next];
    double adv = x1 - x0;
    x0 = x1;
    if (any_rtl) {
      adv = 0;
      for (NSUInteger j = r.location; j < r.location + r.length; j++) adv += glyph_adv[j];
    }
    int key;
    if (c == '\n') {
      adv = 0;
      key = -1;
    } else if (c == ' ' || c == '\t') {
      key = -1;
    } else {
      int drawn = 0;
      for (NSUInteger j = r.location; j < r.location + r.length; j++) drawn |= from[j];
      double gx = NAN;
      for (NSUInteger j = r.location; j < r.location + r.length; j++)
        if (!isnan(glyph_x[j]) && (isnan(gx) || glyph_x[j] < gx)) gx = glyph_x[j];
      double dx = any_rtl || isnan(gx) ? 0 : gx - start_x;
      if (fabs(dx) < 0.01) dx = 0;
      BOOL after_wide = r.location > 0 && [s characterAtIndex:r.location - 1] >= 0x2E80;
      if (!drawn && k > 0)
        key = -2;
      else if (r.length == 1 && c < 128 && (dx == 0 || !after_wide))
        key = intern([s substringWithRange:r], size, weight, style);
      else
        key = intern_at([s substringWithRange:r], size, weight, style, dx);
    }
    out[k * 4] = r.location;
    out[k * 4 + 1] = r.length;
    out[k * 4 + 2] = adv < 0 ? 0 : adv;
    out[k * 4 + 3] = key;
    k++;
    i = r.location + r.length;
  }
  free(pair);
  free(from);
  free(glyph_adv);
  free(glyph_x);
  CFRelease(line);
  return k;
}

static int32_t shape_line_ref(const unichar *text, int32_t len, double size, int32_t weight, int32_t style,
                              double *out, int32_t cap) {
  return shape_line_with_font_ref(text, len, font_for(size, weight, style), size, weight, style, out, cap);
}

// The strings shape_line is held to its reference on: Latin with kerned pairs and ligatures, digits, code, CJK with
// its punctuation squeezed and auto-spaced against Latin, kana, Hangul, emoji sequences, combining marks, characters
// that take no room, right-to-left and mixed lines, tabs and newlines.
static NSArray<NSString *> *parity_corpus(void) {
  static NSArray<NSString *> *corpus;
  if (!corpus) corpus = @[
    @"",
    @"a",
    @" ",
    @"\n",
    @"\t",
    @"Hello, world!",
    @"AVATAR WAVE To The Office official offline difficult",
    @"fi fl ffi ffl ff fj",
    @"Today Type AVATAR Av To Ty 7.5 F, P.",
    @"「Today」", @"“Today”", @"中\u0301To",
    @"中To かなTo 你是Owner",
    @"To\u0301",
    @"To אבג",
    @"To fi To",
    @"0123456789 1111 8888 0:01 40:08",
    @"The quick brown fox jumps over the lazy dog.",
    @"const x = foo(bar, 123); // comment: a->b != c",
    @"https://example.com/path/to/file.m?a=1&b=2#L123",
    @"纯中文段落测试，不包含任何英文字符与数字。",
    @"汉字连续排版测量性能基准测试中文汉字简体繁体漢字",
    @"你是Owner，我在macOS 27上测试中英混排自动间距！",
    @"中文English中文123中文ABC中文",
    @"你好World世界Hello测试Test2026年11月22日",
    @"「（中文括号挤压测试）」，《书名号》【方括号】！？：；、。",
    @"“引号”‘单引号’——破折号……省略号·中点",
    @"（测试）、「测试」、『测试』、【测试】、《测试》",
    @"ＡＢＣ１２３！＠＃￥％……＆＊（）",
    @"日本語のひらがなとカタカナと漢字の混在テストです。",
    @"いろはにほへとちりぬるを カタカナ・ヴ・ヵ・ヶ",
    @"한국어 테스트입니다. 한글과 English 123 혼용.",
    @"完成任务 ✅ 下一步 → 延迟 ≤ 16ms 🎉 汉字缓存命中测试",
    @"👩🏽‍💻 👪 ❤️ 🏳️‍🌈 👍🏻 🧑‍🤝‍🧑",
    @"emoji💡中间穿插中文and English🚀",
    @"e\u0301 cafe\u0301 a\u0308 o\u0302 n\u0303",
    @"Z\u0300\u0301\u0302\u0303 combining stack",
    @"中文\u0301组合音标测试",
    @"zero\u200Bwidth\u200Cjoiner\u200Dword\u2060bom\uFEFFend",
    @"trailing zero width\u200B",
    @"\u200Bleading zero width",
    @"@[mention\u200B]\u200B",
    @"العربية مرحبا بالعالم",
    @"שלום עולם 123",
    @"Mixed العربية and English and 中文 together",
    @"RTL שלום + LTR hello + 数字 42",
    @"line1\nline2\n\nline4",
    @"col1\tcol2\tcol3\t中文\t123",
    @"CRLF\r\nline\r\nend",
    @"¥100 §1 20° ±0.5 · × ÷ – — ‘a’ “b” • … ‰ ′ ″ € ℃",
    @"αβγδε ΑΒΓΔΕ π ≈ 3.14159 ∑ ∫ √ ∞ ≠ ≤ ≥",
    @"Кириллица привет мир 12345",
    @"Tiếng Việt có dấu phức tạp hơn",
    @"ภาษาไทยทดสอบการตัดคำ",
    @"हिन्दी देवनागरी परीक्षण",
    @"fail ail hover ver AV To We",
    @"Hello…",
    @"中文 Hello…",
    @"真机性能剖析显示 tree words measured 是当前双端最大的 CPU 卡顿源。",
    @"perf(host): reduce Apple & Android text shaping hotpath overhead (500 rounds).",
    @"# Heading\n## 二级标题\n- 列表项 1: `code_span` 与 **粗体**",
    @"   leading and trailing spaces   ",
    @"\t\t\n\n  "
  ];
  return corpus;
}

// shape_line against shape_line_ref on every string of parity_corpus in each of `styles` and `weights` at 15pt: the
// same clusters, advances within 1e-6, the same keys (or keys of the same cluster and dx); how many strings matched.
static int parity_over(const int *styles, int n_styles, const int *weights, int n_weights, const char *what) {
  int checked = 0;
  double got[4 * 512], want[4 * 512];
  for (int si = 0; si < n_styles; si++) {
    for (int wi = 0; wi < n_weights; wi++) {
      int st = styles[si], wt = weights[wi];
      for (NSString *s in parity_corpus()) {
        unichar buf[512];
        NSUInteger n = s.length < 512 ? s.length : 512;
        [s getCharacters:buf range:NSMakeRange(0, n)];
        int32_t k_ref = shape_line_ref(buf, (int32_t)n, 15.0, wt, st, want, 512);
        int32_t k_got = shape_line((moonbit_string_t)buf, (int32_t)n, 15.0, wt, st, got, 512);
        CHECK(k_got == k_ref, "%s: cluster count mismatch (%d != %d) style=%d weight=%d in \"%s\"", what, k_got,
              k_ref, st, wt, s.UTF8String);
        if (k_got != k_ref) continue;
        BOOL ok = YES;
        for (int32_t c = 0; c < k_ref; c++) {
          BOOL range_ok = got[c * 4] == want[c * 4] && got[c * 4 + 1] == want[c * 4 + 1];
          CHECK(range_ok, "%s: range mismatch at %d style=%d weight=%d in \"%s\"", what, c, st, wt, s.UTF8String);
          double derr = fabs(got[c * 4 + 2] - want[c * 4 + 2]);
          CHECK(derr < 1e-6, "%s: adv mismatch at %d (%.6f != %.6f, err=%.6f) style=%d weight=%d in \"%s\"", what, c,
                got[c * 4 + 2], want[c * 4 + 2], derr, st, wt, s.UTF8String);
          int gk = (int)got[c * 4 + 3], wk = (int)want[c * 4 + 3];
          BOOL key_ok = gk == wk || (gk >= 0 && wk >= 0 && [text_at(gk) isEqualToString:text_at(wk)]
                                     && fabs(entry_at(gk)->dx - entry_at(wk)->dx) < 1e-6);
          CHECK(key_ok, "%s: key mismatch at %d (%d != %d) style=%d weight=%d in \"%s\"", what, c, gk, wk, st, wt,
                s.UTF8String);
          ok = ok && range_ok && derr < 1e-6 && key_ok;
        }
        if (ok) checked++;
      }
    }
  }
  return checked;
}

// Every string of the corpus in the system face, each style (slanted, code, serif, no ligatures, tabular, proportional,
// diagonal fractions alone and with tabular digits) at two weights: shape_line's clusters, advances and keys are its
// reference's.
static void shape_parity(void) {
  static const int styles[] = {0, 1, 2, 4, 8, 32, 64, 128, 32 | 128};
  static const int weights[] = {400, 700};
  int n_styles = (int)(sizeof(styles) / sizeof(styles[0]));
  int total = n_styles * (int)(sizeof(weights) / sizeof(weights[0])) * (int)parity_corpus().count;
  int checked = parity_over(styles, n_styles, weights, 2, "system");
  CHECK(checked == total, "%d of %d cases matched", checked, total);
  printf("shape_parity: %d cases matched reference (< 1e-6)\n", checked);
}

// Multi-font, autospace on/off, tabular/proportional/diagonal-fractions, CJK punctuation, and cross-run parity check
// against shape_line_ref (verifies kerned ASCII positions, run_end_x, CJK trailing punctuation, diagonal fractions, and
// line-end fast paths across system and installed font families).
static void shape_parity_fonts(void) {
  NSArray<NSString *> *corpus = @[
    @"The quick brown fox jumps over the lazy dog. AVAWATToTaVaVeVoWaWeWoYaYeYo fi fl hover fail Case-71 1234567890",
    @"你是Owner吗？中文English混排123测试。",
    @"你好ToWaVaAV世界测试Test2026年11月22日",
    @"中文，测试。好的！吗？对：是的；顿、号。",
    @"，。！？：；（内容）「引号」【方】），」。《书》",
    @"English（中文） （English） English「中文」 中文fi中文 中文 Hello…",
    @"fn shape_line(text: String, size: Double, weight: Int) -> Array[Cluster] { return [] }",
    @"11:11 40:08 0:01 0:48 Case-72 120Hz",
    @"1/2 3/4 24/7 5/8 cup",
    @"\u5B8C\u6210\u4EFB\u52A1 \u2705 \u4E0B\u4E00\u6B65 \u2192 \u5EF6\u8FDF \u2264 16ms \U0001F389 \u6C49\u5B57\u7F13\u5B58\u547D\u4E2D\u6D4B\u8BD5",
    @"\u72B6\u6001 \U0001F4CA \u6307\u6807 \U0001F44D\U0001F3FD \u544A\u8B66 \u26A0\uFE0F \u7ED3\u675F caf\u00E9 e\u0301 end",
    @"\u5EF6\u8FDF 145ms \u2192 125ms \u2190 \u2191 \u2193 \u2264 16ms \u2265 0ms \u2260 1 \u2248 99% \u22125 \u221E \u2713 \u2717",
    @"\u250C\u2500\u2500 root \u251C\u2500\u2500 child \u2514\u2500\u2500 leaf \u2502 \u2550\u2550\u2550 \u2551",
    @"\u65E5\u672C\u8A9E\u3072\u3089\u304C\u306A\u30AB\u30BF\u30AB\u30CA\u6F22\u5B57 \uD55C\uAD6D\uC5B4 \uC74C\uC808 \uD14C\uC2A4\uD2B8",
    @"\u30A2\u30FB\u30A4 \u30C6\u30B9\u30C8\u30FB\u30B1\u30FC\u30B9\u3002 \u3001\u30FB \u30FB\u3001 \u30FB\u3002 \u30FB\uFF01",
    @"\u5B8C\u6210\u2705\u4E0B\u4E00\u6B65 \u4E2D\u2192\u6587 \u5EF6\u8FDF\u226416ms \u2192\u2192\u2190 \u2605\u4E2D \U0001F44D\U0001F3FD\u4E2D \u4E2D\U0001F44D\U0001F3FD\u6587",
    @"hello\r\nworld\r\nline3",
    @"abc   ",
    @"abc\t",
    @"abc\n",
    @"国\nTe",
    @"   ",
    @"\n",
  ];
  NSArray<NSString *> *families = @[
    @"Helvetica Neue", @"Avenir Next", @"Times New Roman", @"Arial", @"Georgia",
    @"Menlo", @"PingFang SC", @"Hiragino Sans", @"Songti SC", @"Optima",
    @"Baskerville", @"Charter", @"Apple SD Gothic Neo"
  ];
  int styles[] = {0, 1, 2, 4, 8, 32, 64, 128, 32 | 128};
  int checked = 0;
  double got[4 * 512], want[4 * 512];
  for (int as = 1; as >= 0; as--) {
    mb_host_set_host_autospace(as);
    for (int fi = -1; fi < (int)families.count; fi++) {
      int face_bits = 0;
      const char *fname = "System";
      if (fi >= 0) {
        if (!face_family(7, families[fi])) continue;
        face_bits = 7 << 8;
        fname = families[fi].UTF8String;
      }
      for (int si = 0; si < (int)(sizeof(styles) / sizeof(styles[0])); si++) {
        int st = styles[si] | face_bits;
        for (int pass = 0; pass < 2; pass++) {
          for (NSString *s in corpus) {
            unichar buf[512];
            NSUInteger n = s.length < 512 ? s.length : 512;
            [s getCharacters:buf range:NSMakeRange(0, n)];
            int32_t k_ref = shape_line_ref(buf, (int32_t)n, 15.0, 400, st, want, 512);
            int32_t k_got = shape_line((moonbit_string_t)buf, (int32_t)n, 15.0, 400, st, got, 512);
            CHECK(k_got == k_ref, "fonts parity count mismatch (%d != %d) face=%s as=%d st=%d pass=%d in \"%s\"",
                  k_got, k_ref, fname, as, styles[si], pass, s.UTF8String);
            if (k_got != k_ref) continue;
            for (int32_t c = 0; c < k_ref; c++) {
              CHECK(got[c * 4] == want[c * 4] && got[c * 4 + 1] == want[c * 4 + 1],
                    "fonts parity range mismatch at %d face=%s as=%d st=%d pass=%d in \"%s\"", c, fname, as, styles[si],
                    pass, s.UTF8String);
              double derr = fabs(got[c * 4 + 2] - want[c * 4 + 2]);
              CHECK(derr < 1e-5,
                    "fonts parity adv mismatch at %d (%.6f != %.6f, err=%.6f) face=%s as=%d st=%d pass=%d in \"%s\"",
                    c, got[c * 4 + 2], want[c * 4 + 2], derr, fname, as, styles[si], pass, s.UTF8String);
              int gk = (int)got[c * 4 + 3], wk = (int)want[c * 4 + 3];
              if (gk != wk) {
                BOOL same_entry = gk >= 0 && wk >= 0 && [text_at(gk) isEqualToString:text_at(wk)]
                                  && fabs(entry_at(gk)->dx - entry_at(wk)->dx) < 1e-5;
                CHECK(same_entry, "fonts parity key mismatch at %d (%d != %d) face=%s as=%d st=%d pass=%d in \"%s\"",
                      c, gk, wk, fname, as, styles[si], pass, s.UTF8String);
              }
            }
            checked++;
          }
        }
        // Verify verified-mono ASCII probe activates on System Mono and Menlo (style == 2) and rejects proportional.
        if (as == 1 && styles[si] == 2) {
          bmp_keys *bk_m = bmp_for(15.0, 400, st);
          if (fi < 0 || [families[fi] isEqualToString:@"Menlo"]) {
            CHECK(bk_m->mono_ascii_state == 1, "expected verified mono_ascii_state == 1 for %s (got %d)",
                  fname, bk_m->mono_ascii_state);
          } else if ([families[fi] isEqualToString:@"Times New Roman"] || [families[fi] isEqualToString:@"Georgia"]) {
            CHECK(bk_m->mono_ascii_state == 2, "expected rejected mono_ascii_state == 2 for proportional %s (got %d)",
                  fname, bk_m->mono_ascii_state);
          }
        }
      }
      if (fi >= 0) mb_host_face_clear(7);
    }
  }
  // Verify code slot (face_id = 3) with a proportional custom face and style & 2 at larger size / bold weight.
  mb_host_set_host_autospace(1);
  if (face_family(3, @"Times New Roman")) {
    double sizes[] = {15.0, 28.0};
    int weights[] = {400, 700};
    for (int szi = 0; szi < 2; szi++) {
      for (int wi = 0; wi < 2; wi++) {
        for (int pass = 0; pass < 2; pass++) {
          for (NSString *s in corpus) {
            unichar buf[512];
            NSUInteger n = s.length < 512 ? s.length : 512;
            [s getCharacters:buf range:NSMakeRange(0, n)];
            int32_t k_ref = shape_line_ref(buf, (int32_t)n, sizes[szi], weights[wi], 2, want, 512);
            int32_t k_got = shape_line((moonbit_string_t)buf, (int32_t)n, sizes[szi], weights[wi], 2, got, 512);
            CHECK(k_got == k_ref, "code-slot parity count mismatch (%d != %d) sz=%g wt=%d in \"%s\"",
                  k_got, k_ref, sizes[szi], weights[wi], s.UTF8String);
            if (k_got != k_ref) continue;
            for (int32_t c = 0; c < k_ref; c++) {
              double derr = fabs(got[c * 4 + 2] - want[c * 4 + 2]);
              CHECK(derr < 1e-5, "code-slot parity adv mismatch at %d (%.6f != %.6f) sz=%g wt=%d in \"%s\"",
                    c, got[c * 4 + 2], want[c * 4 + 2], sizes[szi], weights[wi], s.UTF8String);
            }
            checked++;
          }
        }
        bmp_keys *bk_c = bmp_for(sizes[szi], weights[wi], 2);
        CHECK(bk_c->mono_ascii_state == 2, "expected Times New Roman in code slot 3 to reject mono_ascii (got %d)",
              bk_c->mono_ascii_state);
      }
    }
    mb_host_face_clear(3);
    bmp_keys *bk_cleared = bmp_for(15.0, 400, 2);
    CHECK(bk_cleared->mono_ascii_state == 0, "mb_host_face_clear(3) must reset mono_ascii_state (got %d)",
          bk_cleared->mono_ascii_state);
  }
  printf("shape_parity_fonts: %d cases matched reference (< 1e-5)\n", checked);
}

static double nominal_advance(CTFontRef f, unichar c) {
  CGGlyph g = 0;
  CGSize adv = CGSizeZero;
  if (!CTFontGetGlyphsForCharacters(f, &c, &g, 1) || g == 0) return NAN;
  CTFontGetAdvancesForGlyphs(f, kCTFontOrientationHorizontal, &g, &adv, 1);
  return adv.width;
}

// The nominal ASCII advances (bmp_ascii_nom): measured once per font where the ASCII caret fast path may be taken (not
// in the system code face, nor with diagonal fractions; unlocked for tabular and proportional styles), equal to the
// font's own; Latin runs in the primary font tagged for it; forgotten the moment a face changes (before keys_sweep),
// measured again in the new face, where shape_line still matches its reference; and the paged keys let go at
// keys_sweep.
static void ascii_nominal(void) {
  mb_host_atlas_generation();
  double out[4 * 64];
  shape(@"Hello, world", 15, 0, out, 64);
  bmp_keys *bk = bmp_for(15, 400, 0);
  CHECK(bk->ascii_nom_ready, "nominal advances not measured");
  CTFontRef sys = font_for(15, 400, 0);
  for (unichar c = 0x20; c <= 0x7E; c++) {
    double want = nominal_advance(sys, c);
    CHECK((isnan(want) && isnan(bk->ascii_nom[c])) || bk->ascii_nom[c] == want, "nominal advance of '%c': %f != %f",
          (char)c, bk->ascii_nom[c], want);
  }
  CHECK(isnan(bk->ascii_nom[0x1F]) && isnan(bk->ascii_nom[0x7F]), "nominal advance outside printable ASCII");
  CHECK(main_ctx.simple[0] >= 2 && main_ctx.simple[0] == main_ctx.simple[4],
        "Latin run in the primary font not tagged: %d %d",
        main_ctx.simple[0], main_ctx.simple[4]);
  shape(@"国国国", 15, 0, out, 64);
  CHECK(main_ctx.simple[0] == 1, "a Han run tagged for the ASCII path: %d", main_ctx.simple[0]);
  static const int skipped[] = {2, 128};
  for (int i = 0; i < 2; i++) {
    // (a line not all ASCII: the code face's own probe, probe_mono_ascii, measures them for ASCII lines alone)
    shape(@"Hello, world 中", 15, skipped[i], out, 64);
    CHECK(!bmp_for(15, 400, skipped[i])->ascii_nom_ready, "nominal advances measured in style %d", skipped[i]);
  }
  static const int measured[] = {32, 64};
  for (int i = 0; i < 2; i++) {
    shape(@"Hello, world", 15, measured[i], out, 64);
    CHECK(bmp_for(15, 400, measured[i])->ascii_nom_ready, "nominal advances not measured in style %d", measured[i]);
  }
  double sys_w = bmp_for(15, 400, 0)->ascii_nom['W'];
  CHECK(face_family(1, @"Times New Roman") || face_family(1, @"Helvetica"), "no face for slot 1");
  for (int i = 0; i < main_ctx.n_bmp; i++)
    CHECK(!main_ctx.bmp_cache[i].ascii_nom_ready, "nominal advances kept as the face changed");
  shape(@"Hello, world", 15, 0, out, 64);
  bk = bmp_for(15, 400, 0);
  CHECK(bk->ascii_nom_ready, "nominal advances not measured in the new face");
  CHECK(bk->ascii_nom['W'] == nominal_advance(font_for(15, 400, 0), 'W') && bk->ascii_nom['W'] != sys_w,
        "nominal advance of W in the new face: %f (system's %f)", bk->ascii_nom['W'], sys_w);
  static const int styles[] = {0, 8};
  static const int weights[] = {400, 700};
  int total = 4 * (int)parity_corpus().count;
  int checked = parity_over(styles, 2, weights, 2, "face");
  CHECK(checked == total, "%d of %d cases matched in the given face", checked, total);
  printf("shape_parity (given face): %d cases matched reference (< 1e-6)\n", checked);
  mb_host_face_clear(1);
  for (int i = 0; i < main_ctx.n_bmp; i++)
    CHECK(!main_ctx.bmp_cache[i].ascii_nom_ready, "nominal advances kept as the face was cleared");
  CHECK(main_ctx.n_bmp > 0, "paged keys let go before keys_sweep");
  mb_host_atlas_generation();
  CHECK(main_ctx.n_bmp == 0 && main_ctx.bmp_cache == NULL && main_ctx.last_bmp == -1,
        "paged keys kept past keys_sweep: %d", main_ctx.n_bmp);
  printf("ascii_nominal: ok\n");
}

// The width of `s` shaped as mb_host_shape shapes it (its clusters' advances summed).
static double shaped_width(NSString *s, int style) {
  double out[4 * 64];
  int k = shape(s, 15, style, out, 64);
  double w = 0;
  for (int i = 0; i < k; i++) w += out[i * 4 + 2];
  return w;
}

// Diagonal fractions (style & 128, hostapi style_diagonal_fractions): a font of their own, apart from the plain one's and
// the tabular one's; "1/2" and "24/7" (printable ASCII the nominal-advance path would take) shaped whole by Core Text with
// frac, narrower than unset and equal to the line Core Text sets; their keys and paged keys apart from style 0's.
static void fractions(void) {
  CTFontRef plain = font_for(15, 400, 0), tab = font_for(15, 400, 32);
  CTFontRef frac = font_for(15, 400, 128), both = font_for(15, 400, 32 | 128);
  CHECK(frac != plain && frac != tab && both != frac && both != tab, "fraction fonts shared with another style's");
  NSArray *feats = CFBridgingRelease(CTFontCopyFeatureSettings(font_for(15, 400, 128)));
  BOOL has_frac = NO;
  for (NSDictionary *f in feats) {
    if ([f[(__bridge id)kCTFontOpenTypeFeatureTag] isEqual:@"frac"]
        || ([f[(__bridge id)kCTFontFeatureTypeIdentifierKey] intValue] == kFractionsType
            && [f[(__bridge id)kCTFontFeatureSelectorIdentifierKey] intValue] == kDiagonalFractionsSelector))
      has_frac = YES;
  }
  CHECK(has_frac, "style 128's font has no frac feature: %s", [feats description].UTF8String);
  for (NSString *s in @[ @"1/2", @"24/7", @"3/4 cup" ]) {
    double w0 = shaped_width(s, 0), w1 = shaped_width(s, 128);
    CHECK(w1 < w0 - 1, "\"%s\" not set as a fraction: %f vs %f unset", s.UTF8String, w1, w0);
    CTLineRef line = make_line(s, font_for(15, 400, 128), 128);
    double want = CTLineGetTypographicBounds(line, NULL, NULL, NULL);
    CFRelease(line);
    CHECK(fabs(w1 - want) < 1e-6, "\"%s\" shaped %f, Core Text's line %f", s.UTF8String, w1, want);
  }
  CHECK(key_of(@"1", 15, 128) != key_of(@"1", 15, 0) && key_of(@"1", 15, 128) != key_of(@"1", 15, 32),
        "a digit's key shared across fraction and plain styles");
  CHECK(bmp_for(15, 400, 128) != bmp_for(15, 400, 0), "paged keys shared with style 0");
  CHECK(!bmp_for(15, 400, 128)->ascii_nom_ready, "nominal advances measured with fractions");
  printf("fractions: ok\n");
}

// The upright tabular system face as it was made before make_font asked the platform for it: the system face copied
// with tabular_figures() set.
static CTFontRef tab_font_before(double size, int weight) {
  CTFontRef base = mb_platform_font(size, weight, 0);
  CTFontDescriptorRef d = CTFontDescriptorCreateWithAttributes(
      (__bridge CFDictionaryRef)@{(__bridge id)kCTFontFeatureSettingsAttribute : tabular_figures()});
  CTFontRef t = CTFontCreateCopyWithAttributes(base, 0.0, NULL, d);
  CFRelease(d);
  if (t) {
    CFRelease(base);
    base = t;
  }
  return base;
}

// Whether `s` set in `a` and in `b` is the same line to the bit: its runs, their glyphs, places and advances, and its
// width.
static BOOL same_line(NSString *s, CTFontRef a, CTFontRef b, int style) {
  CTLineRef la = make_line(s, a, style), lb = make_line(s, b, style);
  BOOL ok = CTLineGetTypographicBounds(la, NULL, NULL, NULL) == CTLineGetTypographicBounds(lb, NULL, NULL, NULL);
  CFArrayRef ra = CTLineGetGlyphRuns(la), rb = CTLineGetGlyphRuns(lb);
  ok = ok && CFArrayGetCount(ra) == CFArrayGetCount(rb);
  for (CFIndex r = 0; ok && r < CFArrayGetCount(ra); r++) {
    CTRunRef x = CFArrayGetValueAtIndex(ra, r), y = CFArrayGetValueAtIndex(rb, r);
    CFIndex n = CTRunGetGlyphCount(x);
    if (n != CTRunGetGlyphCount(y)) {
      ok = NO;
      break;
    }
    for (CFIndex g = 0; ok && g < n; g++) {
      CGGlyph gx, gy;
      CGPoint px, py;
      CGSize ax, ay;
      CTRunGetGlyphs(x, CFRangeMake(g, 1), &gx);
      CTRunGetGlyphs(y, CFRangeMake(g, 1), &gy);
      CTRunGetPositions(x, CFRangeMake(g, 1), &px);
      CTRunGetPositions(y, CFRangeMake(g, 1), &py);
      CTRunGetAdvances(x, CFRangeMake(g, 1), &ax);
      CTRunGetAdvances(y, CFRangeMake(g, 1), &ay);
      ok = gx == gy && px.x == py.x && px.y == py.y && ax.width == ay.width && ax.height == ay.height;
    }
  }
  CFRelease(la);
  CFRelease(lb);
  return ok;
}

// `s` shaped by shape_line as by shape_line_ref (the same clusters, advances within 1e-6, the same keys); whether so.
static BOOL tab_parity(NSString *s, double size, int weight, int style) {
  unichar buf[512];
  NSUInteger n = s.length < 512 ? s.length : 512;
  [s getCharacters:buf range:NSMakeRange(0, n)];
  double got[4 * 512], want[4 * 512];
  int32_t k_got = shape_line((moonbit_string_t)buf, (int32_t)n, size, weight, style, got, 512);
  int32_t k_ref = shape_line_ref(buf, (int32_t)n, size, weight, style, want, 512);
  BOOL ok = k_got == k_ref;
  CHECK(ok, "tabular: %d clusters, reference %d, style=%d weight=%d in \"%s\"", k_got, k_ref, style, weight,
        s.UTF8String);
  for (int32_t c = 0; ok && c < k_ref; c++) {
    int gk = (int)got[c * 4 + 3], wk = (int)want[c * 4 + 3];
    BOOL c_ok = got[c * 4] == want[c * 4] && got[c * 4 + 1] == want[c * 4 + 1]
             && fabs(got[c * 4 + 2] - want[c * 4 + 2]) < 1e-6
             && (gk == wk || (gk >= 0 && wk >= 0 && [text_at(gk) isEqualToString:text_at(wk)]
                              && fabs(entry_at(gk)->dx - entry_at(wk)->dx) < 1e-6));
    CHECK(c_ok, "tabular: cluster %d (adv %.6f, reference %.6f; key %d, %d) style=%d weight=%d in \"%s\"", c,
          got[c * 4 + 2], want[c * 4 + 2], gk, wk, style, weight, s.UTF8String);
    ok = c_ok;
  }
  return ok;
}

// Tabular digits (style & 32) in the system face: make_font's platform font (monospacedDigitSystemFont) the same font
// as the system face copied with tabular_figures() (metrics, glyphs, places, advances, widths to the bit, upright at
// each size and weight: the slanted one is made as before); probe_tab_num's line holding every ordered pair of TAB_NUM_CHARS, run only on a
// font's third pure number; once proven, every character alone, every pair and numbers as written shaped by the
// O(len) path as by the reference; '/', ' ', ':' and words beside numbers, diagonal fractions and proportional marks
// still as the reference shapes them, the digits of mixed lines taking their carets from the shaped glyphs; and a face
// given or cleared forgetting what was proven.
static void tabular_fastpath(void) {
  static const double sizes[] = {11, 12, 13, 14, 15, 18, 24};
  static const int weights[] = {400, 500, 600, 700};
  NSArray<NSString *> *lines = @[
    @"0123456789", @"$84,611.20", @"+3.88%", @"#10217", @"1:2 1/2 12:34", @"Order #10217 total", @"Hello, World 2026"
  ];
  int fonts = 0;
  for (int si = 0; si < 7; si++) {
    for (int wi = 0; wi < 4; wi++) {
      CTFontRef was = tab_font_before(sizes[si], weights[wi]);
      CTFontRef now = make_font(sizes[si], weights[wi], 32);
      BOOL ok = CTFontGetAscent(was) == CTFontGetAscent(now) && CTFontGetDescent(was) == CTFontGetDescent(now)
             && CTFontGetLeading(was) == CTFontGetLeading(now) && CTFontGetSize(was) == CTFontGetSize(now);
      CHECK(ok, "tabular font's metrics changed: size %g weight %d", sizes[si], weights[wi]);
      for (NSString *l in lines) {
        BOOL same = same_line(l, was, now, 32);
        CHECK(same, "tabular font sets \"%s\" otherwise: size %g weight %d", l.UTF8String, sizes[si], weights[wi]);
        ok = ok && same;
      }
      if (ok) fonts++;
      CFRelease(was);
      CFRelease(now);
    }
  }
  CHECK(fonts == 28, "%d of 28 tabular fonts the same as before", fonts);

  // the probe: every ordered pair of TAB_NUM_CHARS once, then numbers as written
  unichar pu[TAB_PROBE_LEN];
  tab_probe_text(pu);
  CHECK(TAB_PROBE_LEN == 318, "probe %d long", TAB_PROBE_LEN);
  uint8_t seen[TAB_NUM_COUNT][TAB_NUM_COUNT] = {{0}};
  int pairs = 0, all_tab = 1;
  for (int i = 0; i < TAB_PROBE_LEN; i++) all_tab &= tab_num_slot(pu[i]) >= 0;
  for (int i = 0; i + 1 < TAB_PROBE_DB; i++) {
    int a = tab_num_slot(pu[i]), b = tab_num_slot(pu[i + 1]);
    if (a >= 0 && b >= 0 && !seen[a][b]) seen[a][b] = 1, pairs++;
  }
  CHECK(all_tab && pairs == 289, "probe covers %d of 289 pairs (all of TAB_NUM_CHARS: %d)", pairs, all_tab);
  for (unichar c = 0; c < 128; c++) {
    const char *at = c ? strchr(TAB_NUM_CHARS, c) : NULL;
    int want = at ? (int)(at - TAB_NUM_CHARS) : -1;
    CHECK(tab_num_slot(c) == want, "slot of %d: %d, want %d", c, tab_num_slot(c), want);
  }
  CHECK(tab_num_slot(0x0660) == -1 && tab_num_slot(0xFF10) == -1, "a non-ASCII digit given a slot");
  unichar t1[] = {'1', '2', '\n', '3'}, t2[] = {'1', ' ', '2'}, t3[] = {'1', 0x0661};
  CHECK((scan_line_flags(t1, 4) & (SCAN_TAB_NUM | SCAN_MONO_ASCII)) == (SCAN_TAB_NUM | SCAN_MONO_ASCII)
            && !(scan_line_flags(t2, 3) & SCAN_TAB_NUM) && (scan_line_flags(t2, 3) & SCAN_MONO_ASCII)
            && !(scan_line_flags(t3, 2) & (SCAN_TAB_NUM | SCAN_MONO_ASCII)),
        "scan_line_flags' SCAN_TAB_NUM");

  // cold: a font is proven as it is first shaped in, whatever its words (a line not all number too), so its first
  // number is shaped as every later one
  double out[4 * 64];
  int cold_style = 32;
  CHECK(bmp_for(17, 400, cold_style)->tab_num_state == 0, "proven before shaped in");
  shape_at(@"Total 12", 17, 400, cold_style, out, 64);
  CHECK(bmp_for(17, 400, cold_style)->tab_num_state == 1, "system tabular face not proven as first shaped (state %d)",
        bmp_for(17, 400, cold_style)->tab_num_state);

  // proven: every character alone, every ordered pair, numbers as written, shaped as the reference does
  static const int tab_styles[] = {32, 32 | 1, 32 | 8, 32 | 16};
  NSMutableArray<NSString *> *nums = [NSMutableArray new];
  for (int a = 0; a < TAB_NUM_COUNT; a++) {
    [nums addObject:[NSString stringWithFormat:@"%c", TAB_NUM_CHARS[a]]];
    for (int b = 0; b < TAB_NUM_COUNT; b++)
      [nums addObject:[NSString stringWithFormat:@"%c%c", TAB_NUM_CHARS[a], TAB_NUM_CHARS[b]]];
  }
  [nums addObjectsFromArray:@[
    @"$84,611", @"$1,593.80", @"#10217", @"3.88%", @"2,458", @"-0.05", @"+12.5%", @"$84,611.20+3.88%-#10217-0.05",
    @"12\n34", @"\n", @"1\n\n2\n", @"0000000000", @"1111111111", @"-$1,000,000.00", @"#1-#2-#3"
  ]];
  int nums_ok = 0, nums_run = 0;
  for (int si = 0; si < 4; si++) {
    for (int wi = 0; wi < 2; wi++) {
      int st = tab_styles[si], wt = wi ? 700 : 400;
      for (int i = 0; i < 3; i++) shape_at(@"0", 13, wt, st, out, 64);
      // (with ligatures off, style & 8, Core Text sets the line in a copy of the font, not equal to it: refused, and
      // shaped by Core Text as before)
      int state = bmp_for(13, wt, st)->tab_num_state;
      CHECK(st & 8 ? state != 0 : state == 1, "style %d weight %d not proven (state %d)", st, wt, state);
      for (NSString *n in nums) {
        nums_ok += tab_parity(n, 13, wt, st);
        nums_run++;
      }
    }
  }
  CHECK(nums_ok == nums_run, "%d of %d numbers shaped as the reference", nums_ok, nums_run);

  // left out and mixed: the reference's still, the digits of mixed lines on the shaped glyphs' carets
  NSArray<NSString *> *mixed = @[
    @"12:34:56", @"1:2", @"1/2", @"01/02/2026", @"1, 2", @"1. 2", @"Order #10217", @"$12.34 USD", @"Total: $84,611.20",
    @"v1.2.3-beta", @"12 345 678", @"25%-off", @"1 2", @"¥1,234", @"€12.50", @"12 345"
  ];
  static const int mixed_styles[] = {32, 32 | 128, 32 | 64, 32 | 1};
  int mixed_ok = 0, mixed_run = 0;
  for (int si = 0; si < 4; si++) {
    for (int i = 0; i < 3; i++) shape_at(@"0", 13, 400, mixed_styles[si], out, 64);
    for (NSString *m in mixed) {
      mixed_ok += tab_parity(m, 13, 400, mixed_styles[si]);
      mixed_run++;
    }
  }
  CHECK(mixed_ok == mixed_run, "%d of %d mixed lines shaped as the reference", mixed_ok, mixed_run);
  CHECK(bmp_for(13, 400, 32 | 128)->tab_num_state == 0, "diagonal fractions probed for tabular numbers");
  CHECK(bmp_for(13, 400, 32 | 2)->tab_num_state == 0, "code face probed for tabular numbers");
  shape_at(@"Order #10217", 13, 400, 32, out, 64);
  int digits_ok = 0;
  for (int j = 7; j < 12; j++) digits_ok += main_ctx.glyph_ok[j] != 0;
  CHECK(digits_ok == 5, "%d of 5 tabular digits of a mixed line on the shaped glyphs' carets", digits_ok);

  // a face given: proven or refused in it, shaped as the reference; forgotten as it is cleared
  int faces = 0;
  for (int pass = 0; pass < 2; pass++) {
    int slot = pass ? 1 : 7;
    if (!face_family(slot, @"Helvetica Neue")) continue;
    int st = 32 | (pass ? 0 : 7 << 8);
    for (int i = 0; i < 3; i++) shape_at(@"$84,611", 13, 400, st, out, 64);
    CHECK(bmp_for(13, 400, st)->tab_num_state != 0, "face %d not probed", slot);
    int fine = 0;
    for (NSString *n in @[ @"$84,611", @"#10217", @"3.88%", @"12\n34", @"Order #10217", @"12:34" ])
      fine += tab_parity(n, 13, 400, st);
    CHECK(fine == 6, "face %d: %d of 6 shaped as the reference", slot, fine);
    mb_host_face_clear(slot);
    CHECK(bmp_for(13, 400, st)->tab_num_state == 0,
          "face %d cleared but what was proven in it kept", slot);
    fine = 0;
    for (int i = 0; i < 3; i++) shape_at(@"$84,611", 13, 400, st, out, 64);
    for (NSString *n in @[ @"$84,611", @"#10217", @"Order #10217" ]) fine += tab_parity(n, 13, 400, st);
    CHECK(fine == 3, "face %d cleared: %d of 3 shaped as the reference", slot, fine);
    faces++;
  }
  CHECK(faces == 2, "%d of 2 faces given", faces);
  printf("tabular_fastpath: %d fonts as before, %d numbers and %d mixed lines matched reference\n", fonts, nums_ok,
         mixed_ok);
}

// The single-unit fast path's technical, math, box-drawing, check/cross and Latin-1 symbols (is_unit_clusters): taken,
// each unit a cluster of its own as Foundation cuts them, and shaped as shape_line_ref shapes them; ↔, ©, ®, the soft
// hyphen and an emoji with a modifier still kept off it, and shaped as the reference too.
static void unit_fastpath(void) {
  NSString *fast = @"延迟 145ms → 125ms ← ↑ ↓ ≤ 16ms ≥ 0ms ≠ 1 ≈ 99% −5 ∞ ✓ ✗ ┌─┬─┐ │ └─┴─┘ café «ok» ¹²³ ½ ¿ × ÷";
  NSArray<NSString *> *slow = @[ @"a ↔ b", @"© 2026", @"Brand®", @"soft\u00ADhyphen", @"ok 👍🏻" ];
  unichar buf[512];
  NSUInteger n = fast.length;
  [fast getCharacters:buf range:NSMakeRange(0, n)];
  CHECK(is_unit_clusters(buf, (int32_t)n), "fast path not taken for \"%s\"", fast.UTF8String);
  for (NSUInteger i = 0; i < n; i++) {
    NSRange r = [fast rangeOfComposedCharacterSequenceAtIndex:i];
    CHECK(r.location == i && r.length == 1, "U+%04X not a cluster of its own", buf[i]);
  }
  for (NSString *s in slow) {
    NSUInteger m = s.length;
    [s getCharacters:buf range:NSMakeRange(0, m)];
    CHECK(!is_unit_clusters(buf, (int32_t)m), "fast path taken for \"%s\"", s.UTF8String);
  }
  double got[4 * 512], want[4 * 512];
  int cases = 0;
  for (NSString *s in [@[ fast ] arrayByAddingObjectsFromArray:slow]) {
    NSUInteger m = s.length;
    [s getCharacters:buf range:NSMakeRange(0, m)];
    for (int wt = 400; wt <= 700; wt += 300) {
      int32_t k_ref = shape_line_ref(buf, (int32_t)m, 15.0, wt, 0, want, 512);
      int32_t k_got = shape_line((moonbit_string_t)buf, (int32_t)m, 15.0, wt, 0, got, 512);
      CHECK(k_got == k_ref, "cluster count %d != %d weight=%d in \"%s\"", k_got, k_ref, wt, s.UTF8String);
      if (k_got != k_ref) continue;
      for (int32_t c = 0; c < k_ref; c++) {
        CHECK(got[c * 4] == want[c * 4] && got[c * 4 + 1] == want[c * 4 + 1], "range mismatch at %d in \"%s\"", c,
              s.UTF8String);
        CHECK(fabs(got[c * 4 + 2] - want[c * 4 + 2]) < 1e-6, "adv mismatch at %d (%.6f != %.6f) in \"%s\"", c,
              got[c * 4 + 2], want[c * 4 + 2], s.UTF8String);
        int gk = (int)got[c * 4 + 3], wk = (int)want[c * 4 + 3];
        CHECK(gk == wk || (gk >= 0 && wk >= 0 && [text_at(gk) isEqualToString:text_at(wk)]
                           && fabs(entry_at(gk)->dx - entry_at(wk)->dx) < 1e-6),
              "key mismatch at %d (%d != %d) in \"%s\"", c, gk, wk, s.UTF8String);
      }
      cases++;
    }
  }
  printf("unit_fastpath: %d cases matched reference\n", cases);
}

// A named face's ASCII runs come back from Core Text in a font equal to, but not the same object as, the line's own
// (font_for's): they are still tagged primary-font runs (simple[j] >= 2, eligible for the ASCII caret fast path), and
// still shaped as shape_line_ref shapes them.
static void named_face_fastpath(void) {
  NSString *s = @"The quick brown fox jumps over the lazy dog.";
  NSArray<NSString *> *families = @[ @"Helvetica Neue", @"Georgia" ];
  int styles[] = {2, 4, 16, 32, 64};
  unichar buf[64];
  NSUInteger n = s.length;
  [s getCharacters:buf range:NSMakeRange(0, n)];
  double got[4 * 64], want[4 * 64];
  int cases = 0;
  mb_host_set_host_autospace(1);
  for (NSString *family in families) {
    if (!face_family(7, family)) continue;
    for (int si = 0; si < (int)(sizeof(styles) / sizeof(styles[0])); si++) {
      int st = styles[si] | (7 << 8);
      int32_t k_ref = shape_line_ref(buf, (int32_t)n, 15.0, 400, st, want, 64);
      int32_t k_got = shape_line((moonbit_string_t)buf, (int32_t)n, 15.0, 400, st, got, 64);
      int primary = 0;
      for (NSUInteger j = 0; j < n; j++) primary += main_ctx.simple[j] >= 2;
      CHECK(primary == (int)n, "primary-font fast path not taken (%d of %d) face=%s st=%d", primary, (int)n,
            family.UTF8String, styles[si]);
      CHECK(k_got == k_ref, "cluster count %d != %d face=%s st=%d", k_got, k_ref, family.UTF8String, styles[si]);
      if (k_got != k_ref) continue;
      for (int32_t c = 0; c < k_ref; c++) {
        CHECK(fabs(got[c * 4 + 2] - want[c * 4 + 2]) < 1e-5, "adv mismatch at %d (%.6f != %.6f) face=%s st=%d", c,
              got[c * 4 + 2], want[c * 4 + 2], family.UTF8String, styles[si]);
      }
      cases++;
    }
    mb_host_face_clear(7);
  }
  CHECK(cases == 10, "%d of 10 named-face cases run", cases);
  printf("named_face_fastpath: %d cases matched reference on the primary-font path\n", cases);
}

// Faces 1 to 31 (hostapi faces_most = 32, five style bits): a style naming face 17 or 31 is set in that face, not in
// face 1 or 15 (the old four-bit mask); a try face (7 and up) changed leaves the words' generation as it was, its own
// glyphs keyed apart (face_gen); ligatures turned off for one face (mb_host_face_set_ligatures) shape as style & 8 does
// there and nowhere else, and clearing the face turns them on again.
static void face_slots(void) {
  CHECK(face_id(31 << 8) == 0, "unregistered face 31 not the system's (%d)", face_id(31 << 8));
  // (Georgia and Helvetica Neue come with every macOS)
  int ok17 = face_family(17, @"Georgia"), ok1 = face_family(1, @"Helvetica Neue");
  CHECK(ok17, "face 17 not taken (faces 16 to 31 refused)");
  CHECK(ok1, "face 1 not taken");
  if (!ok17 || !ok1) return;
  CHECK(face_id(17 << 8) == 17, "face 17 named but %d used", face_id(17 << 8));
  CHECK(face_id((17 << 8) | 4) == 17, "face 17 with serif style but %d used", face_id((17 << 8) | 4));
  CHECK(face_id(1 << 8) == 1, "face 1 named but %d used", face_id(1 << 8));
  CTFontRef f17 = font_for(15.0, 400, 17 << 8);
  CTFontRef f1 = font_for(15.0, 400, 1 << 8);
  NSString *n17 = (__bridge_transfer NSString *)CTFontCopyFamilyName(f17);
  NSString *n1 = (__bridge_transfer NSString *)CTFontCopyFamilyName(f1);
  CHECK([n17 isEqualToString:@"Georgia"], "face 17 set in %s", n17.UTF8String);
  CHECK([n1 isEqualToString:@"Helvetica Neue"], "face 1 set in %s", n1.UTF8String);

  int gen = generation, fg = face_gen[17];
  mb_host_face_set_ligatures(17, 0);
  CHECK(generation == gen, "a try face's ligatures changed the words' generation (%d -> %d)", gen, generation);
  CHECK(face_gen[17] == fg + 1, "face 17's generation %d, want %d", face_gen[17], fg + 1);
  CHECK(style_no_ligatures(17 << 8), "face 17 still shaped with ligatures");
  CHECK(!style_no_ligatures(1 << 8), "face 1 shaped without ligatures");
  mb_host_face_set_ligatures(17, 0);
  CHECK(face_gen[17] == fg + 1, "ligatures set off twice bumped face 17 again");

  // with ligatures off for the face, shape_line's clusters are those of the same words with style & 8
  NSString *s = @"office fifty flaws";
  unichar buf[64];
  NSUInteger n = s.length;
  [s getCharacters:buf range:NSMakeRange(0, n)];
  double off[4 * 64], nolig[4 * 64];
  int32_t k_off = shape_line((moonbit_string_t)buf, (int32_t)n, 15.0, 400, 17 << 8, off, 64);
  int32_t k_8 = shape_line((moonbit_string_t)buf, (int32_t)n, 15.0, 400, (17 << 8) | 8, nolig, 64);
  CHECK(k_off == k_8, "face without ligatures: %d clusters, style & 8: %d", k_off, k_8);
  for (int32_t c = 0; c < k_off && c < k_8; c++) {
    CHECK(fabs(off[c * 4 + 2] - nolig[c * 4 + 2]) < 1e-6, "adv %d: %.6f != %.6f", c, off[c * 4 + 2],
          nolig[c * 4 + 2]);
  }

  mb_host_face_clear(17);
  CHECK(!style_no_ligatures(17 << 8), "face 17 cleared but still without ligatures");
  CHECK(face_id(17 << 8) == 0, "face 17 cleared but still used");
  CHECK(generation == gen, "clearing a try face changed the words' generation");
  mb_host_face_clear(1);
  CHECK(generation != gen, "clearing face 1 kept the words' generation");
  printf("face_slots: ok\n");
}

// ---- text shaped off the frames' thread (mb_host_shape_detached) ----

// `s` laid out as the host's strings are (its length in the header just before its characters), on the heap: free()
// what mb_str_base gives back
static moonbit_string_t mb_str(NSString *s, uint32_t **base) {
  NSUInteger n = s.length;
  uint32_t *mem = calloc(2 + (n + 2) / 2, sizeof(uint32_t));
  mem[0] = (uint32_t)n;
  mem[1] = 2;
  [s getCharacters:(unichar *)(mem + 2) range:NSMakeRange(0, n)];
  *base = mem;
  return (moonbit_string_t)(mem + 2);
}

// The family the glyph for `cp` (the second character of "a" + cp) is drawn in, in the font of `style` at 15pt: what
// Core Text's line laid it out in (its run's font)
static NSString *drawn_family(int style, unichar cp) {
  unichar buf[2] = {'a', cp};
  CFStringRef str = CFStringCreateWithCharacters(NULL, buf, 2);
  NSDictionary *attrs = @{(__bridge id)kCTFontAttributeName : (__bridge id)font_for(15.0, 400, style)};
  CFAttributedStringRef as = CFAttributedStringCreate(NULL, str, (__bridge CFDictionaryRef)attrs);
  CTLineRef line = CTLineCreateWithAttributedString(as);
  NSString *fam = nil;
  CFArrayRef runs = CTLineGetGlyphRuns(line);
  for (CFIndex i = 0; i < CFArrayGetCount(runs) && !fam; i++) {
    CTRunRef run = CFArrayGetValueAtIndex(runs, i);
    CFRange r = CTRunGetStringRange(run);
    if (r.location <= 1 && r.location + r.length > 1) {
      CTFontRef f = CFDictionaryGetValue(CTRunGetAttributes(run), kCTFontAttributeName);
      fam = (__bridge_transfer NSString *)CTFontCopyFamilyName(f);
    }
  }
  CFRelease(line);
  CFRelease(as);
  CFRelease(str);
  return fam ? fam : @"";
}

// What a face falls back to (mb_host_face_set_fallback): the code face in Monaco, which has no white circle (U+25CB)
// nor black square (U+25A0), falling back to face 9 in Andale Mono, which has both: they are drawn in Andale Mono
// (the system's cascade, without it, draws them in another), the face's own glyphs (its arrow) still its own, its
// lines measured by Monaco alone; shaped off the frames' thread alike; setting it again, to itself or out of range
// changes nothing; what falls back to a face changes with it (the code face, not tried out: every face's generation;
// a face tried out falling back to one: its own); clearing it, or the face fallen back to, draws in the system's again.
static void face_fallback_chain(void) {
  int f0 = failed;
  int ok3 = face_family(3, @"Monaco"), ok9 = face_family(9, @"Andale Mono");
  if (!ok3 || !ok9) {
    printf("face_fallback_chain: skipped (no Monaco or Andale Mono)\n");
    if (ok3) mb_host_face_clear(3);
    if (ok9) mb_host_face_clear(9);
    return;
  }
  const int code = 2;  // (the code face's style: face 3 given)
  CHECK(face_id(code) == 3, "code style in face %d", face_id(code));
  NSString *before = drawn_family(code, 0x25CB);
  CHECK(![before isEqualToString:@"Andale Mono"], "without a fallback the circle already in %s", before.UTF8String);
  double m_before[6], m_after[6];
  mb_host_font_metrics_base(15.0, 400, code, m_before);

  int gen = generation;
  mb_host_face_set_fallback(3, 9);
  CHECK(face_fallback[3] == 9, "face 3 falls back to %d", face_fallback[3]);
  CHECK(generation != gen, "the code face's fallback set kept every face's generation");
  NSString *circle = drawn_family(code, 0x25CB), *square = drawn_family(code, 0x25A0);
  NSString *arrow = drawn_family(code, 0x2192);
  CHECK([circle isEqualToString:@"Andale Mono"], "circle drawn in %s", circle.UTF8String);
  CHECK([square isEqualToString:@"Andale Mono"], "square drawn in %s", square.UTF8String);
  CHECK([arrow isEqualToString:@"Monaco"], "the face's own arrow drawn in %s", arrow.UTF8String);
  mb_host_font_metrics_base(15.0, 400, code, m_after);
  for (int i = 0; i < 3; i++) {
    CHECK(m_after[i] == m_before[i], "line metric %d moved with the fallback: %.4f -> %.4f", i, m_before[i], m_after[i]);
  }
  // (an advance of Andale Mono's: its circle as wide as its other glyphs, 0.6 em)
  uint32_t *base = NULL;
  moonbit_string_t s = mb_str(@"a\u25CB\u25A0", &base);
  double main_out[4 * 8], off_out[4 * 8];
  int32_t k_main = shape_line(s, 3, 15.0, 400, code, main_out, 8);
  int32_t k_off = mb_host_shape_detached(s, 15.0, 400, code, off_out, 4 * 8, mb_host_atlas_generation());
  CHECK(k_main == 3, "shaped into %d clusters", k_main);
  CHECK(k_off == k_main, "off the frames' thread %d clusters, on it %d", k_off, k_main);
  for (int32_t c = 0; c < k_main && c < k_off; c++) {
    CHECK(fabs(main_out[c * 4 + 2] - off_out[c * 4 + 2]) < 1e-6, "advance %d off the thread %.4f, on it %.4f", c,
          off_out[c * 4 + 2], main_out[c * 4 + 2]);
  }
  CTFontRef andale = CTFontCreateWithName(CFSTR("AndaleMono"), 15.0, NULL);
  CGGlyph g = 0;
  unichar ch = 0x25CB;
  CTFontGetGlyphsForCharacters(andale, &ch, &g, 1);
  double want = CTFontGetAdvancesForGlyphs(andale, kCTFontOrientationHorizontal, &g, NULL, 1);
  CFRelease(andale);
  CHECK(k_main == 3 && fabs(main_out[6] - want) < 0.01, "circle %.4f wide, Andale Mono's %.4f", main_out[6], want);

  // (set again, to itself, out of range: nothing changes)
  gen = generation;
  int epoch = atomic_load(&face_epoch);
  mb_host_face_set_fallback(3, 9);
  mb_host_face_set_fallback(0, 9);
  mb_host_face_set_fallback(32, 9);
  CHECK(generation == gen && atomic_load(&face_epoch) == epoch, "the same fallback set again changed the faces");
  mb_host_face_set_fallback(3, 3);
  CHECK(face_fallback[3] == 0, "a face falling back to itself kept %d", face_fallback[3]);
  mb_host_face_set_fallback(3, 40);
  CHECK(face_fallback[3] == 0, "a fallback out of range kept %d", face_fallback[3]);
  mb_host_face_set_fallback(3, 9);

  // what falls back to face 9 changes with it: face 12 (tried out) its own generation, face 3 every face's
  int ok12 = face_family(12, @"Courier");
  CHECK(ok12, "face 12 not taken");
  mb_host_face_set_fallback(12, 9);
  int fg12 = face_gen[12];
  gen = generation;
  mb_host_face_set_ligatures(9, 0);
  CHECK(face_gen[12] == fg12 + 1, "face 12 falls back to 9 but its generation %d, want %d", face_gen[12], fg12 + 1);
  CHECK(generation != gen, "face 3 falls back to face 9 but every face's generation kept");
  mb_host_face_set_fallback(3, 0);
  fg12 = face_gen[12];
  int fg13 = face_gen[13];
  gen = generation;
  mb_host_face_set_ligatures(9, 1);
  CHECK(face_gen[12] == fg12 + 1, "face 12 not made anew with face 9 (%d, want %d)", face_gen[12], fg12 + 1);
  CHECK(face_gen[13] == fg13, "face 13 falls back to nothing but made anew");
  CHECK(generation == gen, "only faces tried out fall back to face 9, yet every face's generation moved on");
  NSString *c12 = drawn_family(12 << 8, 0x25CB);
  CHECK([c12 isEqualToString:@"Andale Mono"], "face 12's circle drawn in %s", c12.UTF8String);

  // the face fallen back to given up: the system's cascade again
  mb_host_face_set_fallback(3, 9);
  mb_host_face_clear(9);
  NSString *gone = drawn_family(code, 0x25CB);
  CHECK(![gone isEqualToString:@"Andale Mono"], "face 9 cleared, circle still in %s", gone.UTF8String);
  // a face given up falls back to nothing: given again, its own and the system's
  gen = generation;
  mb_host_face_clear(12);
  CHECK(face_fallback[12] == 0, "face 12 cleared, falls back to %d", face_fallback[12]);
  mb_host_face_clear(3);
  CHECK(face_fallback[3] == 0, "face 3 cleared, falls back to %d", face_fallback[3]);
  CHECK(generation != gen, "face 3 cleared kept the generation");
  // (one never given but falling back: cleared, it changes)
  mb_host_face_set_fallback(14, 9);
  int fg14 = face_gen[14];
  mb_host_face_clear(14);
  CHECK(face_fallback[14] == 0 && face_gen[14] == fg14 + 1, "a face falling back, never given, cleared: %d, %d",
        face_fallback[14], face_gen[14] - fg14);
  free(base);
  if (failed == f0) printf("face_fallback_chain: ok\n");
}

// The words, sizes and styles held to the same shapes on and off the frames' thread: Latin kerned by what is on both
// sides ("fail hover"), Han, CJK marks set closer by their neighbours, Han beside Latin (autospacing), emoji, right to
// left and both ways, the code face (its O(len) path once probed), tabular digits (theirs), a face given (face 1), a
// face tried (face 7), the serif face, slanted, bold, diagonal fractions, no ligatures.
typedef struct {
  NSString *s;
  double size;
  int weight, style;
} detached_case;
static int detached_cases(detached_case *out, int cap) {
  NSArray *corpus = parity_corpus();
  const int styles[] = {0, 2, 32, 1 << 8, 7 << 8, 4, 1, 8, 128};
  int n = 0;
  NSArray<NSString *> *named = @[
    @"fail hover", @"中文字体测试", @"“「中文」”", @"你是Owner", @"emoji 👍🏽 ok 🇯🇵", @"שלום עולם مرحبا",
    @"abc שלום 123 def", @"let x = a->b; // ok != 3", @"$84,611.20+3.88%-#10217", @"1/2 3/4"
  ];
  for (NSString *w in named) {
    for (size_t si = 0; si < sizeof styles / sizeof styles[0] && n < cap; si++) {
      out[n++] = (detached_case){w, si % 2 ? 13.0 : 17.0, si == 5 ? 700 : 400, styles[si]};
    }
  }
  for (NSUInteger i = 0; i < corpus.count && n < cap; i++) {
    if (![corpus[i] length]) continue;
    int st = styles[i % (sizeof styles / sizeof styles[0])];
    out[n++] = (detached_case){corpus[i], 15.0, (int)(i % 3 == 0 ? 600 : 400), st};
  }
  return n;
}

#define DETACHED_MOST 192
#define DETACHED_UNITS 128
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
  @autoreleasepool {
    for (int round = 0; round < r->rounds; round++) {
      for (int i = 0; i < r->n; i++) {
        uint32_t *base;
        moonbit_string_t s = mb_str(r->cases[i].s, &base);
        r->k[i] = mb_host_shape_detached(s, r->cases[i].size, r->cases[i].weight, r->cases[i].style, r->out[i],
                                         4 * DETACHED_UNITS, r->gen);
        free(base);
      }
    }
  }
  return NULL;
}

// Every case shaped on a thread of its own (mb_host_shape_detached) and here (shape_line), each as many times (so the
// fonts' probes, kerning rule and fast paths are learned alike on both): every cluster, advance and key the same to the
// bit; each key the thread made drawn here (mb_host_glyph) as the cluster it is of; the thread's tables let go of as it
// ends.
static void detached_parity(void) {
  int ok1 = face_family(1, @"Helvetica Neue"), ok7 = face_family(7, @"Georgia");
  CHECK(ok1 && ok7, "faces 1 and 7 not taken");
  static detached_case cases[DETACHED_MOST];
  int n = detached_cases(cases, DETACHED_MOST);
  static detached_run run;
  run.cases = cases;
  run.n = n;
  run.rounds = 8;
  run.gen = mb_host_atlas_generation();
  CHECK(mb_host_shape_detached_able() == 1, "not able to shape off the frames' thread");
  int live0 = atomic_load(&shape_ctx_live);
  pthread_t t;
  pthread_create(&t, NULL, detached_thread, &run);
  pthread_join(t, NULL);
  CHECK(atomic_load(&shape_ctx_live) == live0, "a thread's tables kept past its end (%d, %d)",
        atomic_load(&shape_ctx_live), live0);
  static double here[4 * DETACHED_UNITS];
  int same = 0, drawn = 0;
  for (int i = 0; i < n; i++) {
    unichar buf[DETACHED_UNITS * 2];
    NSUInteger len = cases[i].s.length;
    [cases[i].s getCharacters:buf range:NSMakeRange(0, len)];
    int32_t k = 0;
    for (int round = 0; round < run.rounds; round++) {
      k = shape_line((moonbit_string_t)buf, (int32_t)len, cases[i].size, cases[i].weight, cases[i].style, here,
                     DETACHED_UNITS);
    }
    CHECK(run.k[i] == k, "%s (style %d): %d clusters off the frames' thread, %d on it", cases[i].s.UTF8String,
          cases[i].style, run.k[i], k);
    if (run.k[i] != k || k <= 0) continue;
    if (memcmp(run.out[i], here, sizeof(double) * 4 * (size_t)k) != 0) {
      for (int c = 0; c < k; c++) {
        CHECK(memcmp(&run.out[i][c * 4], &here[c * 4], sizeof(double) * 4) == 0,
              "%s (style %d) cluster %d: (%g %g %.17g %g) off it, (%g %g %.17g %g) on it", cases[i].s.UTF8String,
              cases[i].style, c, run.out[i][c * 4], run.out[i][c * 4 + 1], run.out[i][c * 4 + 2], run.out[i][c * 4 + 3],
              here[c * 4], here[c * 4 + 1], here[c * 4 + 2], here[c * 4 + 3]);
      }
      continue;
    }
    same++;
    for (int c = 0; c < k; c++) {
      int key = (int)run.out[i][c * 4 + 3];
      if (key < 0) continue;
      NSString *cl = [cases[i].s substringWithRange:NSMakeRange((NSUInteger)run.out[i][c * 4],
                                                                (NSUInteger)run.out[i][c * 4 + 1])];
      CHECK(key < entries_n() && [text_at(key) isEqualToString:cl], "%s: key %d not of %s", cases[i].s.UTF8String,
            key, cl.UTF8String);
      double g[7];
      mb_host_glyph(key, g);
      // (drawn and held, or a cluster with no ink: nothing to hold, no room)
      CHECK(held_key == key || (g[2] == 0 && g[3] == 0), "%s: key %d not drawn here", cases[i].s.UTF8String, key);
      drawn++;
    }
  }
  CHECK(same == n, "%d of %d cases the same to the bit", same, n);
  mb_host_face_clear(7);
  mb_host_face_clear(1);
  mb_host_atlas_generation();
  printf("detached_parity: %d cases the same to the bit on and off the frames' thread, %d keys drawn here\n", same,
         drawn);
}

// What is asked wrongly, or in what is gone: nothing made (no key), -1; no text, 0; `out` filled no further than it is.
static void *detached_edges_thread(void *p) {
  int32_t *res = p;
  uint32_t *base;
  moonbit_string_t s = mb_str(@"edge words 中文", &base);
  double out[4 * 32];
  int32_t g = res[0];
  int n0 = entries_n();
  NSUInteger keys0 = keys.count;
  res[1] = mb_host_shape_detached(s, 15.0, 400, 0, out, 4 * 32, g + 1);
  res[2] = entries_n() == n0 && keys.count == keys0;
  res[3] = mb_host_shape_detached(s, 15.0, 400, 0, out, 3, g);
  res[4] = mb_host_shape_detached(s, 15.0, 400, 0, NULL, 4 * 32, g);
  uint32_t *ebase;
  moonbit_string_t e = mb_str(@"", &ebase);
  res[5] = mb_host_shape_detached(e, 15.0, 400, 0, out, 4 * 32, g);
  // (nine doubles: two clusters, the ninth never written)
  for (int i = 0; i < 32 * 4; i++) out[i] = -7.0;
  res[6] = mb_host_shape_detached(s, 15.0, 400, 0, out, 9, g);
  res[7] = out[8] == -7.0 && out[9] == -7.0 && out[7] != -7.0;
  free(ebase);
  free(base);
  return NULL;
}

static void detached_edges(void) {
  int32_t res[8] = {mb_host_atlas_generation()};
  pthread_t t;
  pthread_create(&t, NULL, detached_edges_thread, res);
  pthread_join(t, NULL);
  CHECK(res[1] == -1, "a generation gone: %d", res[1]);
  CHECK(res[2], "a generation gone made keys");
  CHECK(res[3] == -1, "out_cap 3: %d", res[3]);
  CHECK(res[4] == -1, "no out: %d", res[4]);
  CHECK(res[5] == 0, "no text: %d", res[5]);
  CHECK(res[6] == 2 && res[7], "out_cap 9: %d clusters, written past it %d", res[6], !res[7]);

  // A face tried changing while a shape is under way (its face_epoch moved): what it shapes next makes no key and
  // answers -1; so does the keys' sweep (sweep_epoch) and the generation moving on.
  CHECK(face_family(7, @"Georgia"), "face 7 not taken");
  shape_ctx c = {.last_font_idx = -1, .last_bmp = -1};
  NSString *w = @"Quixotic zephyr 测试";
  unichar buf[64];
  NSUInteger len = w.length;
  [w getCharacters:buf range:NSMakeRange(0, len)];
  double out[4 * 64];
  for (int what = 0; what < 3; what++) {
    shape_guard g = {mb_host_atlas_generation(), atomic_load(&face_epoch), atomic_load(&sweep_epoch)};
    c.guard = &g;
    c.aborted = 0;
    int32_t k = shape_line_ctx(&c, buf, (int32_t)len, 15.0, 400, 7 << 8, out, 64, NULL);
    CHECK(k > 0 && !c.aborted, "(%d) under a guard that holds: %d", what, k);
    if (what == 0) mb_host_face_set_ligatures(7, 0);
    else if (what == 1) put_refused();
    else {
      keys_stale = 1;
      keys_sweep();
    }
    int n0 = entries_n();
    NSUInteger keys0 = keys.count;
    // (new words at a new size: every key made anew)
    k = shape_line_ctx(&c, buf, (int32_t)len, 21.5 + what, 400, 7 << 8, out, 64, NULL);
    CHECK(k == -1 && c.aborted, "(%d) a guard no longer holding shaped %d", what, k);
    CHECK(entries_n() == n0 && keys.count == keys0, "(%d) a guard no longer holding made keys (%d -> %d)", what, n0,
          entries_n());
    if (what == 1) {
      mb_text_set_scale(text_scale);
      mb_text_set_scale(text_scale);
    }
    shape_ctx_clear(&c);
  }
  c.guard = NULL;
  shape_ctx_free(&c);
  mb_host_face_clear(7);
  mb_host_atlas_generation();
  printf("detached_edges: ok\n");
}

// Keys found again on the frames' thread take no lock (shape_ctx's local_keys): words of clusters past the paged
// single units (emoji, a letter and its mark, a joined emoji, CJK marks set closer by their neighbours, dx != 0) shaped
// once and then a hundred times more take key_lock not once.
static void detached_local_keys(void) {
  mb_host_atlas_generation();
  NSArray<NSString *> *words = @[ @"ABC", @"😀", @"é", @"👩‍💻", @"“「中文」”，（测试）" ];
  double out[4 * 64];
  int dx_keys = 0;
  for (NSString *w in words) {
    int32_t k = shape(w, 15, 0, out, 64);
    for (int c = 0; c < k; c++) {
      int key = (int)out[c * 4 + 3];
      if (key >= 0 && entry_at(key)->dx != 0) dx_keys++;
    }
  }
  // (whether the system face sets these marks closer is the OS's: macOS 27 does, 15 need not; a key set closer, dx !=
  // 0, made here on every OS)
  int kdx = intern_at(@"「", 15, 400, 0, -3.75);
  CHECK(kdx >= 0 && fabs(entry_at(kdx)->dx + 3.75) < 1e-6, "a key set closer not made (%d)", kdx);
  long takes = key_lock_main_takes;
  int n0 = entries_n();
  for (int round = 0; round < 100; round++) {
    for (NSString *w in words) shape(w, 15, 0, out, 64);
    CHECK(intern_at(@"「", 15, 400, 0, -3.75) == kdx, "round %d: a key set closer found as another", round);
  }
  CHECK(key_lock_main_takes == takes, "key_lock taken %ld times by keys found again", key_lock_main_takes - takes);
  CHECK(entries_n() == n0, "keys made again (%d -> %d)", n0, entries_n());
  // (a working set past what a thread off the frames' one keeps, LOCAL_KEYS_MOST: the frames' thread keeps all of it
  // until the keys are swept, no lock taken for any of it again)
  NSMutableArray<NSString *> *marked = [NSMutableArray new];
  for (unichar b = 'A'; marked.count <= LOCAL_KEYS_MOST && b <= 'z'; b++) {
    if (b > 'Z' && b < 'a') continue;
    for (unichar m = 0x0300; marked.count <= LOCAL_KEYS_MOST && m <= 0x036F; m++) {
      unichar pair[2] = {b, m};
      [marked addObject:[NSString stringWithCharacters:pair length:2]];
    }
  }
  CHECK(marked.count == LOCAL_KEYS_MOST + 1, "%lu clusters", (unsigned long)marked.count);
  for (int round = 0; round < 3; round++) {
    long t0 = key_lock_main_takes;
    int e0 = entries_n();
    for (NSString *w in marked) shape(w, 15, 0, out, 64);
    if (round > 0) {
      CHECK(key_lock_main_takes == t0 && entries_n() == e0, "round %d of %lu clusters: %ld locks, %d keys made",
            round, (unsigned long)marked.count, key_lock_main_takes - t0, entries_n() - e0);
    }
  }
  // (a sweep empties them with the table: the words' keys made anew, the lock taken for them)
  mb_text_trim();
  mb_host_atlas_generation();
  takes = key_lock_main_takes;
  for (NSString *w in words) shape(w, 15, 0, out, 64);
  CHECK(key_lock_main_takes > takes, "keys found in a table let go of");
  takes = key_lock_main_takes;
  CHECK(intern_at(@"「", 15, 400, 0, -3.75) >= 0 && key_lock_main_takes == takes + 1,
        "a key set closer found in a table let go of (%ld locks)", key_lock_main_takes - takes);
  printf("detached_local_keys: 0 locks in 600 lookups of known clusters (%d set closer by the OS) and in 2 rounds of "
         "%lu marked\n",
         dx_keys, (unsigned long)marked.count);
}

// One shape of `dc` on a thread of its own (its tables new), after `warm` more there: the last kept.
typedef struct {
  const detached_case *dc;
  int warm;
  int32_t gen, k;
  double out[4 * 64];
} once_run;
static void *once_thread(void *p) {
  once_run *r = p;
  @autoreleasepool {
    uint32_t *base;
    moonbit_string_t s = mb_str(r->dc->s, &base);
    for (int i = 0; i <= r->warm; i++)
      r->k = mb_host_shape_detached(s, r->dc->size, r->dc->weight, r->dc->style, r->out, 4 * 64, r->gen);
    free(base);
  }
  return NULL;
}
static int32_t shape_off_thread(const detached_case *dc, int warm, double *out) {
  once_run r = {dc, warm, mb_host_atlas_generation(), 0, {0}};
  pthread_t t;
  pthread_create(&t, NULL, once_thread, &r);
  pthread_join(t, NULL);
  if (r.k > 0) memcpy(out, r.out, sizeof(double) * 4 * (size_t)r.k);
  return r.k;
}

// Whatever either side shaped before: the frames' thread warm (each word shaped ten times) against a thread's first
// shape in its new tables, and the frames' thread's first shape (its tables let go of, mb_text_trim) against a thread's
// eleventh; at 40 sizes between whole points, the system face, the code face and tabular digits: the same to the bit.
static void detached_cold_warm(void) {
  NSArray<NSString *> *words = @[ @"AVATAR To Wa", @"code test!", @"123.45", @"fail hover" ];
  const int styles[] = {0, 2, 32};
  int same = 0, run = 0;
  double here[4 * 64], there[4 * 64];
  for (int dir = 0; dir < 2; dir++) {
    for (int j = 0; j < 40; j++) {
      for (int si = 0; si < 3; si++) {
        for (NSString *w in words) {
          detached_case dc = {w, 12.0 + j * 0.1, 400, styles[si]};
          unichar buf[64];
          NSUInteger len = w.length;
          [w getCharacters:buf range:NSMakeRange(0, len)];
          int32_t kh = 0, kt;
          if (dir == 0) {
            for (int i = 0; i < 10; i++)
              kh = shape_line((moonbit_string_t)buf, (int32_t)len, dc.size, 400, dc.style, here, 64);
            kt = shape_off_thread(&dc, 0, there);
          } else {
            mb_text_trim();
            kt = shape_off_thread(&dc, 10, there);
            kh = shape_line((moonbit_string_t)buf, (int32_t)len, dc.size, 400, dc.style, here, 64);
          }
          run++;
          bool eq = kh == kt && kh > 0 && memcmp(here, there, sizeof(double) * 4 * (size_t)kh) == 0;
          if (eq) {
            same++;
            continue;
          }
          for (int c = 0; c < kh && c < kt; c++) {
            if (memcmp(&here[c * 4], &there[c * 4], sizeof(double) * 4) == 0) continue;
            CHECK(false, "%s %s %.1fpt style %d cluster %d: here (%g %g %.17g %g), there (%g %g %.17g %g)",
                  dir ? "frames' cold, thread warm" : "frames' warm, thread cold", w.UTF8String, dc.size, dc.style,
                  c, here[c * 4], here[c * 4 + 1], here[c * 4 + 2], here[c * 4 + 3], there[c * 4], there[c * 4 + 1],
                  there[c * 4 + 2], there[c * 4 + 3]);
            break;
          }
          CHECK(kh == kt, "%s %.1fpt style %d: %d clusters here, %d there", w.UTF8String, dc.size, dc.style, kh, kt);
        }
      }
    }
  }
  CHECK(same == run, "%d of %d the same to the bit", same, run);
  mb_host_atlas_generation();
  printf("detached_cold_warm: %d of %d shapes the same to the bit both ways\n", same, run);
}

// Many threads shaping off the frames' one at once, each short-lived, while this thread shapes, draws, asks glyphs
// ahead, changes faces and the autospacing, sweeps the keys and reads the generation: no crash or stall; every shape
// answered in a generation still current here has each of its keys of its own cluster (no key torn or of a table let
// go), drawn here; the same words in the same generation and faces have the same keys on every thread; and every
// thread's tables let go of as it ends.
#define STRESS_THREADS 6
#define STRESS_SLOTS 4096
static _Atomic int32_t stress_gen;
static _Atomic int stress_stop;
static _Atomic long stress_shaped, stress_refused, stress_mismatch, stress_threads_done;
// (the keys of each case's shape in a generation and faces: a seqlock-free table, under its own lock)
static pthread_mutex_t stress_mu = PTHREAD_MUTEX_INITIALIZER;
typedef struct {
  int used;
  int32_t gen;
  int face_epoch, kase, k;
  int32_t keys[DETACHED_UNITS];
} stress_slot;
static stress_slot stress_slots[STRESS_SLOTS];
// what the threads shaped, for this thread to check in its generation
typedef struct {
  int32_t gen;
  int kase, k;
  double out[4 * DETACHED_UNITS];
} stress_ans;
#define STRESS_ANS 64
static stress_ans stress_answers[STRESS_ANS];
static int stress_n_ans;
static detached_case stress_cases[DETACHED_MOST];
static int stress_n_cases;

static void *stress_thread(void *p) {
  unsigned seed = (unsigned)(uintptr_t)p * 2654435761u;
  @autoreleasepool {
    double *out = malloc(sizeof(double) * 4 * DETACHED_UNITS);
    for (int it = 0; it < 120 && !atomic_load(&stress_stop); it++) {
      seed = seed * 1103515245u + 12345u;
      int kase = (int)((seed >> 8) % (unsigned)stress_n_cases);
      const detached_case *dc = &stress_cases[kase];
      uint32_t *base;
      moonbit_string_t s = mb_str(dc->s, &base);
      int32_t g = atomic_load(&stress_gen);
      int fe0 = atomic_load(&face_epoch);
      int32_t k = mb_host_shape_detached(s, dc->size, dc->weight, dc->style, out, 4 * DETACHED_UNITS, g);
      int fe1 = atomic_load(&face_epoch);
      free(base);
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
  }
  atomic_fetch_add(&stress_threads_done, 1);
  return NULL;
}

static void detached_stress_round(int round) {
  CHECK(face_family(1, @"Helvetica Neue") && face_family(7, @"Georgia"), "faces not taken");
  stress_n_cases = detached_cases(stress_cases, DETACHED_MOST);
  memset(stress_slots, 0, sizeof stress_slots);
  stress_n_ans = 0;
  atomic_store(&stress_stop, 0);
  atomic_store(&stress_shaped, 0);
  atomic_store(&stress_refused, 0);
  atomic_store(&stress_mismatch, 0);
  atomic_store(&stress_threads_done, 0);
  atomic_store(&stress_gen, mb_host_atlas_generation());
  int live0 = atomic_load(&shape_ctx_live);
  pthread_t th[STRESS_THREADS];
  int spawned = 0, checked = 0, drawn = 0, torn = 0;
  for (int i = 0; i < STRESS_THREADS; i++) {
    pthread_create(&th[i], NULL, stress_thread, (void *)(uintptr_t)(spawned++ + 1));
  }
  double here[4 * DETACHED_UNITS];
  CFAbsoluteTime until = CFAbsoluteTimeGetCurrent() + 1.5;
  for (int step = 0; CFAbsoluteTimeGetCurrent() < until; step++) {
    @autoreleasepool {
      // (a frame: the generation read, words shaped and drawn, glyphs asked ahead)
      atomic_store(&stress_gen, mb_host_atlas_generation());
      const detached_case *dc = &stress_cases[step % stress_n_cases];
      unichar buf[DETACHED_UNITS * 2];
      NSUInteger len = dc->s.length;
      [dc->s getCharacters:buf range:NSMakeRange(0, len)];
      int32_t k = shape_line((moonbit_string_t)buf, (int32_t)len, dc->size, dc->weight, dc->style, here,
                             DETACHED_UNITS);
      int32_t ahead[DETACHED_UNITS];
      int na = 0;
      for (int c = 0; c < k; c++) {
        int key = (int)here[c * 4 + 3];
        if (key < 0) continue;
        if (c % 3 == 0) {
          double g[7];
          mb_host_glyph(key, g);
        } else {
          ahead[na++] = key | ((c & 3) << 26);
        }
      }
      if (na) mb_host_glyphs_ahead(ahead, na);
      // (what the threads shaped, checked in the generation it is still)
      stress_ans got[STRESS_ANS];
      int n_got;
      pthread_mutex_lock(&stress_mu);
      n_got = stress_n_ans;
      memcpy(got, stress_answers, sizeof(stress_ans) * (size_t)n_got);
      stress_n_ans = 0;
      pthread_mutex_unlock(&stress_mu);
      int32_t now = generation + last_atlas_bumps;
      for (int i = 0; i < n_got; i++) {
        if (got[i].gen != now) continue;
        checked++;
        NSString *s = stress_cases[got[i].kase].s;
        for (int c = 0; c < got[i].k; c++) {
          int key = (int)got[i].out[c * 4 + 3];
          if (key < 0) continue;
          NSString *cl =
              [s substringWithRange:NSMakeRange((NSUInteger)got[i].out[c * 4], (NSUInteger)got[i].out[c * 4 + 1])];
          if (key >= entries_n() || ![text_at(key) isEqualToString:cl]) {
            torn++;
            continue;
          }
          if ((c & 7) == 0) {
            double g[7];
            mb_host_glyph(key, g);
            drawn++;
          }
        }
      }
      // (the faces and keys changing under the threads)
      switch (step % 23) {
        case 5: mb_host_face_set_ligatures(7, step & 1); break;
        case 11: mb_host_set_host_autospace(step & 1); break;
        case 17: keys_stale = 1; break;
        case 19: if (step % 46 == 19) mb_text_trim(); break;
        default: break;
      }
      // (threads short-lived: once all have ended, as many again)
      if (atomic_load(&stress_threads_done) >= STRESS_THREADS) {
        for (int i = 0; i < STRESS_THREADS; i++) pthread_join(th[i], NULL);
        atomic_store(&stress_threads_done, 0);
        for (int i = 0; i < STRESS_THREADS; i++)
          pthread_create(&th[i], NULL, stress_thread, (void *)(uintptr_t)(spawned++ + 1));
      }
    }
  }
  atomic_store(&stress_stop, 1);
  for (int i = 0; i < STRESS_THREADS; i++) pthread_join(th[i], NULL);
  drain_ahead_queues();
  CHECK(torn == 0, "round %d: %d keys torn or of a table let go", round, torn);
  CHECK(atomic_load(&stress_mismatch) == 0, "round %d: %ld shapes with other keys in one generation and faces", round,
        atomic_load(&stress_mismatch));
  CHECK(atomic_load(&stress_shaped) > 0, "round %d: nothing shaped off the frames' thread", round);
  CHECK(atomic_load(&shape_ctx_live) == live0, "round %d: %d threads' tables kept past their end", round,
        atomic_load(&shape_ctx_live) - live0);
  mb_host_set_host_autospace(1);
  mb_host_face_clear(7);
  mb_host_face_clear(1);
  mb_host_atlas_generation();
  printf("detached_stress round %d: %d threads, %ld shaped, %ld refused (moved on), %d checked here, %d drawn, "
         "%d entries\n",
         round, spawned, atomic_load(&stress_shaped), atomic_load(&stress_refused), checked, drawn, entries_n());
}

static void detached_stress(void) {
  for (int round = 0; round < 3; round++) detached_stress_round(round);
}

static void stalled(int sig) {
  (void)sig;
  static const char msg[] = "apple_text_test: stalled (deadlock?)\n";
  write(2, msg, sizeof msg - 1);
  _exit(2);
}

static void atlas_reset_on_generation_change(void) {
  int32_t g0 = mb_host_atlas_generation();
  int c0 = atlas_reset_calls;
  // Repeated call without generation change must not trigger another reset.
  CHECK(mb_host_atlas_generation() == g0, "generation unchanged on steady read");
  CHECK(atlas_reset_calls == c0, "steady mb_host_atlas_generation must not reset atlas");
  // Scale change keeps generation and atlas occupancy intact (multi-scale glyph coexistence).
  double prev_scale = text_scale;
  mb_text_set_scale(prev_scale + 1.0);
  CHECK(mb_host_atlas_generation() == g0, "mb_text_set_scale must not advance generation");
  CHECK(atlas_reset_calls == c0, "mb_text_set_scale must not trigger mb_render_atlas_reset");
  // Real generation bump (refused glyph upload) advances generation and resets atlas occupancy once.
  put_refused();
  int32_t g1 = mb_host_atlas_generation();
  CHECK(g1 == g0 + 1, "put_refused must advance generation");
  CHECK(atlas_reset_calls == c0 + 1, "put_refused must trigger mb_render_atlas_reset once");
  CHECK(mb_host_atlas_generation() == g1 && atlas_reset_calls == c0 + 1,
        "second read after generation bump must not reset again");
  mb_text_set_scale(prev_scale);
  mb_text_set_scale(prev_scale);
  // Lost-pages bump also advances generation and resets atlas occupancy once.
  fake_atlas_lost_bumps++;
  int32_t g2 = mb_host_atlas_generation();
  CHECK(g2 == g1 + 1, "atlas_lost bump must advance generation");
  CHECK(atlas_reset_calls == c0 + 2, "atlas_lost bump must trigger mb_render_atlas_reset once");
  // No window shown (mb_text_trim): the keys and their tables let go of at once, the generation moved on once; trimmed
  // again with nothing made since, nothing more.
  int ka = intern(@"W", 13.0, 400, 0);
  bmp_for(13.0, 400, 0);
  CHECK(ka >= 0 && n_entries > 0 && main_ctx.n_bmp > 0, "keys made before the trim");
  mb_text_trim();
  CHECK(n_entries == 0 && main_ctx.n_bmp == 0 && main_ctx.bmp_cache == NULL && keys.count == 0,
        "mb_text_trim must let go of the keys");
  int32_t g3 = mb_host_atlas_generation();
  CHECK(g3 == g2 + 1 && atlas_reset_calls == c0 + 3, "mb_text_trim must advance generation once");
  mb_text_trim();
  CHECK(mb_host_atlas_generation() == g3 && atlas_reset_calls == c0 + 3, "an idle mb_text_trim must not move it again");
  // Restore scale for clean exit.
  mb_text_set_scale(prev_scale);
  mb_host_atlas_generation();
  printf("atlas_reset_on_generation_change: ok\n");
}

static double ref_word_at(NSString *s, int32_t off) {
  NSUInteger len = s.length;
  if (off < 0 || (NSUInteger)off >= len) return -1;
  CFLocaleRef loc = CFLocaleCopyCurrent();
  CFStringTokenizerRef tok = CFStringTokenizerCreate(NULL, (__bridge CFStringRef)s, CFRangeMake(0, (CFIndex)len),
                                                     kCFStringTokenizerUnitWordBoundary, loc);
  if (loc) CFRelease(loc);
  if (!tok) return -1;
  CFStringTokenizerTokenType type = CFStringTokenizerGoToTokenAtIndex(tok, off);
  double out = -1;
  if (type != kCFStringTokenizerTokenNone) {
    CFRange r = CFStringTokenizerGetCurrentTokenRange(tok);
    if (r.location != kCFNotFound && r.length > 0) {
      out = (double)r.location * 4294967296.0 + (double)(r.location + r.length);
    }
  }
  CFRelease(tok);
  return out;
}

static double call_mb_word_at(NSString *s, int32_t off) {
  NSUInteger n = s.length;
  size_t words = 2 + (n + 2) / 2;
  uint32_t *mem = (uint32_t *)calloc(words, sizeof(uint32_t));
  mem[0] = (uint32_t)n;
  if (n > 0) [s getCharacters:(unichar *)(mem + 2) range:NSMakeRange(0, n)];
  double r = mb_host_word_at((moonbit_string_t)(mem + 2), off);
  free(mem);
  return r;
}

static void word_at_parity(void) {
  NSArray<NSString *> *cases = @[
    @"",
    @"Hello, world! foo_bar 12345.",
    @"安卓上按住文字进行范围选择测试，中英混排 HelloWorld 2026年！",
    @"日本語のテキスト選択と😀🚀👨‍👩‍👧‍👦絵文字の境界テスト",
    @"مرحبا بالعالم שלום עולם mixed 42",
    @"   \t\n  a  ",
  ];
  // Repeat twice in opposite directions to exercise cache hits, cache misses, and string switches.
  for (int pass = 0; pass < 2; pass++) {
    for (NSString *s in cases) {
      int32_t len = (int32_t)s.length;
      CHECK(call_mb_word_at(s, -1) == -1.0, "negative off must return -1");
      CHECK(call_mb_word_at(s, len) == -1.0, "off==len must return -1");
      for (int32_t i = 0; i < len; i++) {
        int32_t off = (pass == 0) ? i : (len - 1 - i);
        double got = call_mb_word_at(s, off);
        double exp = ref_word_at(s, off);
        CHECK(got == exp, "word_at mismatch pass=%d off=%d got=%.0f exp=%.0f", pass, off, got, exp);
        // Immediate repeated hit on same (s, off) must also match.
        double got2 = call_mb_word_at(s, off);
        CHECK(got2 == exp, "word_at repeat mismatch pass=%d off=%d got=%.0f exp=%.0f", pass, off, got2, exp);
      }
    }
  }
  printf("word_at_parity: ok\n");
}

static double word_at_now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
  return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static NSString *repeat_to_len(NSString *unit, NSUInteger target) {
  NSMutableString *ms = [NSMutableString stringWithCapacity:target + unit.length];
  while (ms.length < target) [ms appendString:unit];
  NSString *out = [ms substringToIndex:target];
  if (target > 0) {
    unichar last = [out characterAtIndex:target - 1];
    if (last >= 0xD800 && last <= 0xDBFF) out = [ms substringToIndex:target + 1];
  }
  return out;
}

static double scan_mb_word_at(const char *label, NSString *s, int32_t *out_words) {
  NSUInteger n = s.length;
  size_t words = 2 + (n + 2) / 2;
  uint32_t *mem = (uint32_t *)calloc(words, sizeof(uint32_t));
  mem[0] = (uint32_t)n;
  [s getCharacters:(unichar *)(mem + 2) range:NSMakeRange(0, n)];
  moonbit_string_t ms = (moonbit_string_t)(mem + 2);
  const uint16_t *chars = (const uint16_t *)ms;

  double t0 = word_at_now_ms();
  int32_t off = 0, count = 0;
  while (off < (int32_t)n) {
    double r = mb_host_word_at(ms, off);
    CHECK(r >= 0.0, "%s: unexpected -1 at off=%d", label, off);
    int32_t ws = (int32_t)((uint64_t)r >> 32);
    int32_t we = (int32_t)((uint64_t)r & 0xFFFFFFFFULL);
    CHECK(ws == off && we > ws && we <= (int32_t)n,
          "%s: gap/overlap at off=%d got=[%d,%d) len=%lu", label, off, ws, we, (unsigned long)n);
    CHECK(!(chars[ws] >= 0xDC00 && chars[ws] <= 0xDFFF),
          "%s: word start splits surrogate pair at %d", label, ws);
    CHECK(!(we < (int32_t)n && chars[we] >= 0xDC00 && chars[we] <= 0xDFFF),
          "%s: word end splits surrogate pair at %d", label, we);
    if (we <= off) break;
    off = we;
    count++;
  }
  double dt = word_at_now_ms() - t0;
  CHECK(off == (int32_t)n, "%s: did not cover whole string (%d/%lu)", label, off, (unsigned long)n);
  free(mem);
  *out_words = count;
  printf("word_at_long_cjk_linear %s len=%lu words=%d elapsed=%.1f ms\n",
         label, (unsigned long)n, count, dt);
  return dt;
}

static void word_at_long_cjk_linear(void) {
  NSString *cjk = @"中华人民共和国今天在北京举行重要会议人工智能技术发展迅速城市建设不断进步科技创新推动经济高质量发展";
  NSString *thai = @"ภาษาไทยทดสอบการตัดคำในข้อความยาวต่อเนื่องโดยไม่มีช่องว่างหรือเครื่องหมายวรรคตอนเลย";
  int32_t w20 = 0, w40 = 0, w80 = 0, wt40 = 0, we = 0;
  double t20 = scan_mb_word_at("CJK-20k", repeat_to_len(cjk, 20000), &w20);
  double t40 = scan_mb_word_at("CJK-40k", repeat_to_len(cjk, 40000), &w40);
  double t80 = scan_mb_word_at("CJK-80k", repeat_to_len(cjk, 80000), &w80);
  (void)t20; (void)t40;
  scan_mb_word_at("Thai-40k", repeat_to_len(thai, 40000), &wt40);
  CHECK(t80 < 500.0, "CJK-80k scan too slow: %.1f ms (expected < 500 ms)", t80);

  // Continuous CJK with surrogate-pair emoji placed right across window edges (4094/4096/etc.).
  NSMutableString *emo = [NSMutableString stringWithCapacity:12000];
  for (int i = 0; i < 6000; i++) {
    [emo appendString:(i % 7 == 0) ? @"😀" : @"中"];
  }
  scan_mb_word_at("CJK-Emoji-cross-window", emo, &we);

  // Explicit surrogate pair landing right at raw window boundary (index 4093..4095).
  NSMutableString *edge = [NSMutableString stringWithCapacity:9000];
  for (int i = 0; i < 4093; i++) [edge appendString:@"中"];
  [edge appendString:@"😀"];
  while (edge.length < 9000) [edge appendString:@"国"];
  int32_t wedge = 0;
  scan_mb_word_at("CJK-Emoji-exact-edge", edge, &wedge);

  // Verify cache does not false-hit a different string with identical content at a shifted prefix.
  NSString *a = [repeat_to_len(@"人工智能", 4096) stringByAppendingString:@"发展迅速"];
  NSString *b = [repeat_to_len(@"科技创新", 4096) stringByAppendingString:@"发展迅速"];
  double ra = call_mb_word_at(a, 10);
  double rb = call_mb_word_at(b, 10);
  CHECK(ra == ref_word_at(a, 10) && rb == ref_word_at(b, 10), "distinct >4096 strings must not collide");

  // Verify window transition parity against ref_word_at on an 8192-unit continuous CJK string.
  NSString *cjk8k = repeat_to_len(cjk, 8192);
  for (int32_t off = 3820; off <= 3860; off++) {
    double got = call_mb_word_at(cjk8k, off);
    double exp = ref_word_at(cjk8k, off);
    CHECK(got == exp, "window-edge parity mismatch at off=%d got=%.0f exp=%.0f", off, got, exp);
  }
  printf("word_at_long_cjk_linear: ok\n");
}

// Bytes laid out as the host's are (their length in the header just before them: Moonbit_array_length), `n` of them.
static uint8_t *host_bytes(int n, int fill) {
  uint32_t *mem = calloc(1, 8 + (size_t)n + 1);
  mem[0] = (uint32_t)n;
  memset(mem + 2, fill, (size_t)n);
  return (uint8_t *)(mem + 2);
}

// A halo's cover (A8) put where it lies in the words' atlas, in order with the glyphs; none where it lies outside the
// pages the atlas has or its bytes are short. A glyph's picture given back as RGBA, its cover in all four.
// A frame of the window keeping r: the glyph k drawn and put, its queue refusing it or not.
static void two_windows_frame(mb_text_refusals *r, int32_t k, int refuse) {
  double o[8] = {0};
  mb_text_window(r);
  mb_text_set_scale(text_scale);
  mb_host_glyph(k, o);
  up_refuse = refuse;
  mb_host_glyph_put(k, 0, 0);
  up_refuse = 0;
  mb_text_window(NULL);
}

static void atlas_put_and_picture(void) {
  int side = MB_ATLAS_SIDE;
  uint8_t *px = host_bytes(24, 0);
  for (int i = 0; i < 24; i++) px[i] = (uint8_t)(10 + i);
  pages_now = 2;
  up_n = 0;
  CHECK(mb_host_atlas_put(5, side + 7, 6, 4, px) == 1, "a cover on page 1 of 2 not put");
  CHECK(up_n == 1 && up_color == 0 && up_x == 5 && up_y == side + 7 && up_w == 6 && up_h == 4, "put as %d %d %d,%d",
        up_n, up_color, up_x, up_y);
  CHECK(up_first == 10 && up_last == 33, "its bytes as given: %d..%d", up_first, up_last);
  up_n = 0;
  CHECK(mb_host_atlas_put(5, 2 * side, 6, 4, px) == 0, "a cover on page 2 of 2 put");
  CHECK(mb_host_atlas_put(side - 5, 0, 6, 4, px) == 0, "a cover past the page's right put");
  CHECK(mb_host_atlas_put(0, side - 3, 6, 4, px) == 0, "a cover across two pages put");
  CHECK(mb_host_atlas_put(-1, 0, 6, 4, px) == 0, "a cover left of the atlas put");
  CHECK(mb_host_atlas_put(INT_MAX - 2, 0, 6, 4, px) == 0, "a cover at x near INT_MAX put");
  CHECK(mb_host_atlas_put(0, side - 2, 6, INT_MAX - 1, px) == 0, "a cover INT_MAX tall put");
  CHECK(mb_host_atlas_put(0, 0, INT_MAX, 4, px) == 0, "a cover INT_MAX wide put");
  CHECK(mb_host_atlas_put(0, INT_MAX - 2, 6, 4, px) == 0, "a cover at y near INT_MAX put");
  CHECK(mb_host_atlas_put(0, 0, 6, 5, px) == 0, "a cover of 30 pixels put from 24 bytes");
  CHECK(up_n == 0, "%d refused covers put all the same", up_n);
  pages_now = 1;

  int k = key_of(@"W", 24.0, 0);
  double out[8] = {0};
  mb_host_glyph(k, out);
  CHECK(held_key == k && held.px && !held.color && held.pw > 2 && held.ph > 2, "glyph %d not held as a mask", k);
  if (held.px) {
    int n = held.pw * held.ph, cover = 0, same = 1;
    uint8_t *pic = host_bytes(n * 4, 7);
    CHECK(mb_host_glyph_picture(k, pic) == 1, "the held glyph's picture not given");
    for (int i = 0; i < n; i++) {
      cover += held.px[i] > 0;
      for (int c = 0; c < 4; c++) same &= pic[i * 4 + c] == held.px[i];
    }
    CHECK(cover > 20 && same, "picture not its cover in all four (%d covered, same %d)", cover, same);
    CHECK(mb_host_glyph_picture(k, host_bytes(n * 4 - 1, 0)) == 0, "a picture given into too few bytes");
    CHECK(mb_host_glyph_picture(k + 1, pic) == 0, "a picture given for a glyph not held");
  }
  // (a glyph the queue could not take: the generation moves on, so it is drawn and put again, and a frame is asked for
  // to do it: once however many are refused in a frame; none where that frame is refused too, till a frame goes by
  // with none refused; one it takes moves nothing)
  mb_text_set_scale(text_scale);  // (a frame begins)
  int gen0 = mb_host_atlas_generation();
  int asked0 = frames_asked;
  for (int i = 0; i < 2; i++) {
    mb_host_glyph(k, out);
    up_refuse = 1;
    mb_host_glyph_put(k, 0, 0);
    up_refuse = 0;
  }
  int gen1 = mb_host_atlas_generation();
  CHECK(gen1 == gen0 + 1, "two refused in a frame advanced generation by %d", gen1 - gen0);
  CHECK(frames_asked == asked0 + 1, "two refused in a frame asked %d frames", frames_asked - asked0);
  // (the frame asked for, refused too: nothing more asked; unrelated clean frames do not drop unrecovered state)
  mb_text_set_scale(text_scale);
  mb_host_glyph(k, out);
  up_refuse = 1;
  mb_host_glyph_put(k, 0, 0);
  up_refuse = 0;
  CHECK(frames_asked == asked0 + 1, "the frame drawn to put them back, refused too, asked %d more",
        frames_asked - asked0 - 1);
  // (an immediate unrelated frame with no generation bump or rearm keeps the refusal armed)
  mb_text_set_scale(text_scale);
  int gen2 = mb_host_atlas_generation();
  CHECK(gen2 == gen1, "the refused retry advanced the generation");
  mb_host_glyph(k, out);
  up_n = 0;
  mb_host_glyph_put(k, 0, 0);
  CHECK(up_n == 1 && mb_host_atlas_generation() == gen2, "a glyph put again: %d puts", up_n);
  CHECK(frames_asked == asked0 + 1, "a glyph taken asked a frame");
  mb_text_set_scale(text_scale);
  mb_host_glyph(k, out);
  up_refuse = 1;
  mb_host_glyph_put(k, 0, 0);
  up_refuse = 0;
  CHECK(frames_asked == asked0 + 1 && mb_host_atlas_generation() == gen2,
        "an unrelated clean frame prematurely rearmed an unrecovered refusal");
  // (after the bounded backoff elapses, a replay that finishes clean clears unrecovered state)
  usleep(520 * 1000);
  mb_text_set_scale(text_scale);
  int gen3 = mb_host_atlas_generation();
  CHECK(gen3 == gen2 + 1, "bounded backoff did not advance generation");
  mb_host_glyph(k, out);
  up_n = 0;
  mb_host_glyph_put(k, 0, 0);
  CHECK(up_n == 1 && mb_host_atlas_generation() == gen3, "backoff replay put failed: %d", up_n);
  mb_text_set_scale(text_scale);
  mb_host_glyph(k, out);
  up_refuse = 1;
  mb_host_glyph_put(k, 0, 0);
  up_refuse = 0;
  CHECK(frames_asked == asked0 + 2, "refused after a clean backoff replay asked %d frames",
        frames_asked - asked0 - 1);
  CHECK(mb_host_atlas_generation() == gen3 + 1, "a clean backoff replay did not rearm the generation");
  mb_text_set_scale(text_scale);
  mb_text_set_scale(text_scale);
  // (two windows, each its own: one refused on frame after frame while the other's frames go by with none refused asks
  // once; each one's first refusal asked for, though the other's is waiting)
  mb_text_refusals a = {0}, b = {0};
  asked0 = frames_asked;
  gen0 = mb_host_atlas_generation();
  for (int round = 0; round < 8; round++) {
    two_windows_frame(&a, k, 1);
    two_windows_frame(&b, k, 0);
    CHECK(mb_host_atlas_generation() == gen0 + 1, "generation after refused frame %d", round + 1);
  }
  CHECK(frames_asked == asked0 + 1, "one window refused 8 frames between another's asked %d frames",
        frames_asked - asked0);
  mb_text_window(&a);
  int resets = atlas_reset_calls;
  fake_atlas_lost_bumps++;
  CHECK(mb_host_atlas_generation() == gen0 + 2 && atlas_reset_calls == resets + 1,
        "a refused retry hid a renderer reset");
  two_windows_frame(&a, k, 1);
  CHECK(mb_host_atlas_generation() == gen0 + 3 && frames_asked == asked0 + 2,
        "a replacement atlas has its own retry");
  // (cross-window rearm: a rearm observed while window b is active also rearms window a)
  two_windows_frame(&a, k, 1);
  CHECK(mb_host_atlas_generation() == gen0 + 3 && frames_asked == asked0 + 2,
        "window a retried early before rearm");
  mb_text_window(&b);
  fake_atlas_rearm_bumps++;
  CHECK(mb_host_atlas_generation() == gen0 + 4, "growth rearm did not advance generation");
  two_windows_frame(&a, k, 1);
  CHECK(mb_host_atlas_generation() == gen0 + 5 && frames_asked == asked0 + 3,
        "cross-window rearm did not rearm window a");
  mb_text_refusals c = {0}, d = {0};
  asked0 = frames_asked;
  two_windows_frame(&c, k, 1);
  two_windows_frame(&d, k, 1);
  CHECK(frames_asked == asked0 + 2, "two windows' first refusals asked %d frames", frames_asked - asked0);
  // (two glyphs refused in the first frame must not arm unrecovered backoff; a clean retry clears asked)
  mb_text_refusals e = {0};
  mb_text_window(&e);
  mb_text_set_scale(text_scale);
  int gen_e = mb_host_atlas_generation();
  asked0 = frames_asked;
  mb_host_glyph(k, out);
  up_refuse = 1;
  mb_host_glyph_put(k, 0, 0);
  mb_host_glyph(k, out);
  mb_host_glyph_put(k, 0, 0);
  up_refuse = 0;
  CHECK(frames_asked == asked0 + 1 && mb_host_atlas_generation() == gen_e + 1,
        "two first-frame refusals asked %d frames", frames_asked - asked0);
  mb_text_set_scale(text_scale);  // clean retry frame (in_frame == 0)
  mb_text_set_scale(text_scale);  // clears asked because unrecovered was not armed
  CHECK(e.asked == 0, "asked remained set after a clean retry following two first-frame refusals");
  usleep(520 * 1000);
  CHECK(mb_host_atlas_generation() == gen_e + 1,
        "generation spuriously advanced after clean retry of two first-frame refusals");
  mb_text_window(NULL);
  mb_text_set_scale(text_scale);
  mb_text_set_scale(text_scale);
}

// Right-to-left words whose shaper sets marks apart from their letters (an Arabic letter's dots and vowel signs, Hebrew
// points: each set off its letter and listed before it as the line is seen): each character's advance the room its
// glyphs take as the pen walks them (each glyph's place less its offset, CTRunGetBaseAdvancesAndOrigins' origin), not
// the step from one glyph's place to the next. Every word's advances add up to the word set on its own, every space to
// a space (Noto Sans Arabic's فتح الدرج lost its space to a mark's offset, اكتب its first letter past its end; the
// system's face a letter's room to its neighbour); in the system's Arabic and Hebrew faces, and in Noto Sans Arabic
// where MB_TEST_NOTO_ARABIC names its file.
// (`s` set on a line of its own in the face of `style`: how wide)
static double alone_w(NSString *s, int style) {
  CTLineRef line = make_line(s, font_for(15.0, 400, style), style);
  double w = CTLineGetTypographicBounds(line, NULL, NULL, NULL);
  CFRelease(line);
  return w;
}

static void rtl_marks_in(int style, const char *face) {
  int f0 = failed;
  NSArray *lines = @[
    @"فتح الدرج", @"اكتب تعليقًا...", @"0 من 5 صف(وف) محدد.", @"أضف أي تعليقات إضافية", @"عرض المقاييس الرئيسية",
    @"שָׁלוֹם עוֹלָם"
  ];
  double space = alone_w(@" ", style);
  for (NSString *s in lines) {
    unichar buf[128];
    NSUInteger n = s.length;
    [s getCharacters:buf range:NSMakeRange(0, n)];
    double out[4 * 64];
    int k = shape_line((moonbit_string_t)buf, (int32_t)n, 15.0, 400, style, out, 64);
    CTLineRef line = make_line(s, font_for(15.0, 400, style), style);
    // (each character's room as the pen walks its glyphs: from one glyph's place less its offset to the next one's)
    double pen[128] = {0};
    CFArrayRef runs = CTLineGetGlyphRuns(line);
    for (CFIndex r = 0; r < CFArrayGetCount(runs); r++) {
      CTRunRef run = CFArrayGetValueAtIndex(runs, r);
      CFIndex gc = CTRunGetGlyphCount(run);
      if (gc <= 0 || gc > 128) continue;
      CFIndex idx[128];
      CGPoint pos[128], org[128];
      CTRunGetStringIndices(run, CFRangeMake(0, 0), idx);
      CTRunGetPositions(run, CFRangeMake(0, 0), pos);
      CTRunGetBaseAdvancesAndOrigins(run, CFRangeMake(0, 0), NULL, org);
      double end = pos[0].x - org[0].x + CTRunGetTypographicBounds(run, CFRangeMake(0, 0), NULL, NULL, NULL);
      for (CFIndex g = 0; g < gc; g++) {
        double next = g + 1 < gc ? pos[g + 1].x - org[g + 1].x : end;
        if (idx[g] >= 0 && idx[g] < (CFIndex)n) pen[idx[g]] += next - (pos[g].x - org[g].x);
      }
    }
    double sum = 0, word = 0;
    int word_from = 0;
    for (int c = 0; c <= k; c++) {
      NSUInteger a = c < k ? (NSUInteger)out[c * 4] : n;
      unichar ca = c < k ? [s characterAtIndex:a] : ' ';
      if (ca == ' ') {
        // (a word: its clusters' advances, the word set on its own)
        if (c > word_from) {
          NSUInteger w0 = (NSUInteger)out[word_from * 4];
          NSString *w = [s substringWithRange:NSMakeRange(w0, a - w0)];
          double alone = alone_w(w, style);
          CHECK(fabs(word - alone) < 0.05, "%s '%s' word '%s': advances %.3f, set alone %.3f", face, s.UTF8String,
                w.UTF8String, word, alone);
        }
        if (c < k)
          CHECK(fabs(out[c * 4 + 2] - space) < 1e-3, "%s '%s' space at %lu: %.3f, a space %.3f", face, s.UTF8String,
                (unsigned long)a, out[c * 4 + 2], space);
        word = 0;
        word_from = c + 1;
      } else {
        word += out[c * 4 + 2];
      }
      if (c == k) break;
      sum += out[c * 4 + 2];
      CHECK(out[c * 4 + 2] > 0, "%s '%s' cluster %d has no room", face, s.UTF8String, c);
      double want = 0;
      for (NSUInteger j = a; j < a + (NSUInteger)out[c * 4 + 1]; j++) want += pen[j];
      CHECK(fabs(out[c * 4 + 2] - want) < 1e-3, "%s '%s' cluster %d (U+%04X): advance %.3f, the pen walks %.3f", face,
            s.UTF8String, c, ca, out[c * 4 + 2], want);
    }
    double w = CTLineGetTypographicBounds(line, NULL, NULL, NULL);
    CHECK(fabs(sum - w) < 1e-3, "%s '%s': advances %.3f, the line %.3f", face, s.UTF8String, sum, w);
    CFRelease(line);
  }
  if (failed == f0) printf("rtl_marks (%s): ok\n", face);
}

static void rtl_marks(void) {
  rtl_marks_in(0, "system");
  const char *noto = getenv("MB_TEST_NOTO_ARABIC");
  if (!noto || !*noto) return;
  NSString *path = [NSString stringWithUTF8String:noto];
  uint32_t mem[2 + 1024] = {0};
  NSUInteger n = path.length < 2048 ? path.length : 2048;
  mem[0] = (uint32_t)n;
  [path getCharacters:(unichar *)(mem + 2) range:NSMakeRange(0, n)];
  CHECK(mb_host_face_add(7, (moonbit_string_t)(mem + 2), 400), "Noto Sans Arabic at %s", noto);
  rtl_marks_in(7 << 8, "Noto Sans Arabic");
  mb_host_face_clear(7);
}

// mb_host_font_metrics as it was measured before the fonts' table kept it: the font's ascent and descent, its line,
// and its Han fallback's.
static void metrics_of(CTFontRef f, double size, double *out) {
  out[0] = CTFontGetAscent(f);
  out[1] = CTFontGetDescent(f);
  out[2] = round(size * 1.42);
  CTFontRef han = CTFontCreateForString(f, CFSTR("国"), CFRangeMake(0, 1));
  out[3] = han ? CTFontGetAscent(han) : out[0];
  out[4] = han ? CTFontGetDescent(han) : out[1];
  if (han) CFRelease(han);
  out[5] = 0;
}

static BOOL attrs_as_flags(CFDictionaryRef a, CTFontRef f, int flags) {
  NSDictionary *d = (__bridge NSDictionary *)a;
  if (d[(__bridge id)kCTFontAttributeName] != (__bridge id)f) return NO;
  if (![d[(__bridge id)kCTForegroundColorFromContextAttributeName] isEqual:@YES]) return NO;
  BOOL lig = [d[(__bridge id)kCTLigatureAttributeName] isEqual:@0];
  BOOL en = [d[(__bridge id)kCTLanguageAttributeName] isEqual:@"en"];
  return lig == ((flags & 1) != 0) && en == ((flags & 2) != 0) && d.count == 2u + lig + en;
}

// The fonts' table (font_entry_for): styles asked in turn each find their own font, metrics and line attributes again
// (the same pointers, the metrics to the bit as Core Text measures them), shaped and drawn as without it; a face or the
// autospacing changing empties it, the next asked made in the new face; and mb_text_trim neither touches it nor, with
// only fonts asked since it last ran, moves the generation.
static void font_table(void) {
  int f0 = failed;
  mb_host_atlas_generation();
  static const double sz[4] = {14, 14, 12, 11};
  static const int wt[4] = {400, 600, 400, 400}, st[4] = {0, 0, 0, 2};
  NSArray *labels = @[ @"Settings 设置", @"今天 Agenda", @"Invoice #2047", @"let x = f(y);" ];
  CTFontRef fonts[4];
  CFDictionaryRef attrs[4] = {NULL};
  double first[4][4 * 32];
  int first_n[4];
  int n0 = main_ctx.n_fonts;
  for (int round_ = 0; round_ < 3; round_++) {
    for (int i = 0; i < 4; i++) {
      CTFontRef f = font_for(sz[i], wt[i], st[i]);
      if (round_ == 0) fonts[i] = f;
      CHECK(f == fonts[i], "style %d: font made again (round %d)", i, round_);
      double m[6], want[6];
      mb_host_font_metrics(sz[i], wt[i], st[i], m);
      metrics_of(f, sz[i], want);
      CHECK(memcmp(m, want, sizeof m) == 0, "style %d: metrics not to the bit (%a %a %a, want %a %a %a)", i, m[0], m[1],
            m[3], want[0], want[1], want[3]);
      double out[4 * 32];
      int k = shape_at(labels[i], sz[i], wt[i], st[i], out, 32);
      font_entry *fe = font_entry_for(sz[i], wt[i], st[i]);
      CHECK(fe->font == f && fe->metrics_ready, "style %d: entry not kept", i);
      int fl = line_flags(st[i]);
      if (round_ == 0) {
        attrs[i] = fe->line_attrs[fl];
        first_n[i] = k;
        memcpy(first[i], out, sizeof out);
        CHECK(attrs[i] && attrs_as_flags(attrs[i], f, fl), "style %d: line attributes unlike make_line's", i);
      }
      CHECK(fe->line_attrs[fl] == attrs[i], "style %d: line attributes built again (round %d)", i, round_);
      CHECK(k == first_n[i] && memcmp(out, first[i], sizeof(double) * 4 * (size_t)k) == 0,
            "style %d: shaped otherwise in turn (round %d)", i, round_);
      MBDrawn *d = draw_cluster_cached(@"国", sz[i], wt[i], st[i], 0, sub_dx(round_), text_scale);
      MBDrawn *r = draw_cluster(@"国", f, st[i], 0, sub_dx(round_), text_scale);
      CHECK(d.px && drawn_eq(d, r), "style %d: drawn otherwise from the kept attributes (round %d)", i, round_);
      CHECK(fe->line_attrs[fl] == attrs[i], "style %d: attributes built again to draw", i);
    }
  }
  CHECK(fonts[0] != fonts[1] && fonts[0] != fonts[2] && fonts[0] != fonts[3] && fonts[2] != fonts[3],
        "styles share a font");
  CHECK(main_ctx.n_fonts <= n0 + 4, "%d fonts made for 4 styles", main_ctx.n_fonts - n0);

  // the autospacing changed: the table emptied, the next asked made again, set with what it now says
  // (the system's font let go as the table empties: what is compared with it later taken now)
  double sys[6];
  metrics_of(fonts[0], 14, sys);
  NSString *sys_ps = CFBridgingRelease(CTFontCopyPostScriptName(fonts[0]));
  int env_said = getenv("INVAR_AUTOSPACE") && *getenv("INVAR_AUTOSPACE");
  mb_host_set_host_autospace(0);
  CHECK(main_ctx.n_fonts == 0 && main_ctx.last_font_idx == -1, "autospace off left %d fonts", main_ctx.n_fonts);
  for (int i = 0; i < 4; i++) {
    double m[6], want[6];
    mb_host_font_metrics(sz[i], wt[i], st[i], m);
    metrics_of(font_for(sz[i], wt[i], st[i]), sz[i], want);
    CHECK(memcmp(m, want, sizeof m) == 0, "style %d: metrics after autospace off", i);
    double out[4 * 32];
    shape_at(labels[i], sz[i], wt[i], st[i], out, 32);
    font_entry *fe = font_entry_for(sz[i], wt[i], st[i]);
    if (!env_said) CHECK(line_flags(st[i]) & 2, "autospace off: not said to be English");
    int fl = line_flags(st[i]);
    CHECK(fe->line_attrs[fl] && attrs_as_flags(fe->line_attrs[fl], fe->font, fl),
          "style %d: attributes after autospace off", i);
  }
  mb_host_set_host_autospace(1);
  CHECK(main_ctx.n_fonts == 0, "autospace on left %d fonts", main_ctx.n_fonts);

  // a face given and taken away: the table emptied each time, the font and its metrics those of the face now
  if (face_family(1, @"Times New Roman") || face_family(1, @"Helvetica")) {
    CHECK(main_ctx.n_fonts == 0, "a face given left %d fonts", main_ctx.n_fonts);
    CTFontRef f = font_for(14, 400, 0);
    NSString *fam = CFBridgingRelease(CTFontCopyFamilyName(f));
    CHECK([fam isEqual:@"Times New Roman"] || [fam isEqual:@"Helvetica"], "font in the given face: %s", fam.UTF8String);
    double m[6], want[6];
    mb_host_font_metrics(14, 400, 0, m);
    // (its Han's ascent and descent those of what it fell back to before its Han was drawn as the system's)
    CTFontRef plain = face_font(1, 14, 400, false, false, false, false, false);
    metrics_of(plain, 14, want);
    want[0] = CTFontGetAscent(f), want[1] = CTFontGetDescent(f);
    CFRelease(plain);
    CHECK(memcmp(m, want, sizeof m) == 0 && m[0] != sys[0], "metrics in the given face %a (its own %a, system's %a)",
          m[0], want[0], sys[0]);
    mb_host_face_clear(1);
    CHECK(main_ctx.n_fonts == 0, "a face cleared left %d fonts", main_ctx.n_fonts);
    CTFontRef g = font_for(14, 400, 0);
    NSString *a = CFBridgingRelease(CTFontCopyPostScriptName(g));
    CHECK([a isEqual:sys_ps], "font after the face was cleared: %s, not %s", a.UTF8String, sys_ps.UTF8String);
    mb_host_font_metrics(14, 400, 0, m);
    CHECK(memcmp(m, sys, sizeof m) == 0, "metrics after the face was cleared");
  } else {
    CHECK(0, "no face for slot 1");
  }

  // mb_text_trim: fonts asked since it last let go make no keys for it to let go (the generation as it is); the fonts
  // and their Core Text tables are let go of all the same (no window shown), made again as asked
  mb_host_atlas_generation();
  mb_text_trim();
  int g0 = mb_host_atlas_generation();
  for (int i = 0; i < 4; i++) {
    double m[6];
    mb_host_font_metrics(sz[i], wt[i], st[i], m);
    font_for(sz[i], wt[i], st[i]);
  }
  int kept = main_ctx.n_fonts;
  mb_text_trim();
  CHECK(mb_host_atlas_generation() == g0, "mb_text_trim moved the generation after only fonts were asked");
  CHECK(main_ctx.n_bmp == 0 && main_ctx.bmp_cache == NULL,
        "mb_text_trim: paged keys made by fonts alone (%d)", main_ctx.n_bmp);
  CHECK(kept >= 4 && main_ctx.n_fonts == 0 && main_ctx.font_cache == NULL && main_ctx.last_font_idx == -1,
        "mb_text_trim kept %d of %d fonts", main_ctx.n_fonts, kept);
  if (failed == f0) printf("font_table: ok\n");
}

// A face given that has no Han (a variable one: New York, or $MB_TEST_VARIABLE_FACE, e.g. InterVariable) draws its
// Chinese in the face the system's font draws it in at the same weight, at that weight itself where that face varies
// by weight (400 / 450 / 500 / 600 / 700: Core Text's own fallback was PingFang SC's static files, Regular at 450,
// Semibold at 700), its own words as before; its lines measured as before (the Han's ascent and descent of what it
// fell back to then); the fonts made let go of (no retains kept).
static void han_weight(void) {
  int f0 = failed;
  const char *env = getenv("MB_TEST_VARIABLE_FACE");
  NSString *path = env && *env ? [NSString stringWithUTF8String:env] : @"/System/Library/Fonts/NewYork.ttf";
  if (![[NSFileManager defaultManager] fileExistsAtPath:path]) {
    printf("han_weight: skipped (no %s)\n", path.UTF8String);
    return;
  }
  uint32_t mem[2 + 1024] = {0};
  NSUInteger n = path.length < 2048 ? path.length : 2048;
  mem[0] = (uint32_t)n;
  [path getCharacters:(unichar *)(mem + 2) range:NSMakeRange(0, n)];
  CHECK(mb_host_face_add(1, (moonbit_string_t)(mem + 2), 0), "variable face at %s", path.UTF8String);
  static const int ws[5] = {400, 450, 500, 600, 700};
  for (int i = 0; i < 5; i++) {
    int w = ws[i];
    CTFontRef f = font_for(15, w, 0);
    CTFontRef got = CTFontCreateForString(f, CFSTR("国"), CFRangeMake(0, 1));
    CTFontRef sys = mb_platform_font(15, w, 0);
    CTFontRef want = CTFontCreateForString(sys, CFSTR("国"), CFRangeMake(0, 1));
    NSString *gf = CFBridgingRelease(CTFontCopyFamilyName(got)), *wf = CFBridgingRelease(CTFontCopyFamilyName(want));
    CHECK([gf isEqual:wf], "w=%d: Han in %s, the system's font in %s", w, gf.UTF8String, wf.UTF8String);
    NSArray *axes = CFBridgingRelease(CTFontCopyVariationAxes(want));
    BOOL varies = NO;
    for (NSDictionary *ax in axes)
      if ([ax[(__bridge id)kCTFontVariationAxisIdentifierKey] longValue] == 0x77676874) varies = YES;
    NSDictionary *gv = CFBridgingRelease(CTFontCopyVariation(got));
    NSNumber *gw = gv[@(0x77676874)];
    if (varies) {
      CHECK(gw && fabs(gw.doubleValue - w) < 0.5, "w=%d: Han at wght %s", w, gw.description.UTF8String);
    } else {
      NSDictionary *wt = CFBridgingRelease(CTFontCopyTraits(want)), *gt = CFBridgingRelease(CTFontCopyTraits(got));
      CHECK([wt[(__bridge id)kCTFontWeightTrait] isEqual:gt[(__bridge id)kCTFontWeightTrait]],
            "w=%d: Han's weight trait", w);
    }
    // its own words in itself, at the weight asked
    CTFontRef lat = CTFontCreateForString(f, CFSTR("a"), CFRangeMake(0, 1));
    NSDictionary *lv = CFBridgingRelease(CTFontCopyVariation(lat));
    NSString *lf = CFBridgingRelease(CTFontCopyFamilyName(lat)), *ff = CFBridgingRelease(CTFontCopyFamilyName(f));
    NSNumber *lw = lv[@(0x77676874)];
    CHECK([lf isEqual:ff] && (lw ? fabs(lw.doubleValue - w) < 0.5 : w == 400), "w=%d: Latin in %s at %s", w,
          lf.UTF8String, lw.description.UTF8String);
    // lines as tall as before
    double m[6];
    mb_host_font_metrics(15, w, 0, m);
    CTFontRef plain = face_font(1, 15, w, false, false, false, false, false);
    CTFontRef old = CTFontCreateForString(plain, CFSTR("国"), CFRangeMake(0, 1));
    CHECK(m[3] == CTFontGetAscent(old) && m[4] == CTFontGetDescent(old), "w=%d: Han metrics %g %g, before %g %g", w,
          m[3], m[4], CTFontGetAscent(old), CTFontGetDescent(old));
    // the font made alone held by its maker only
    CTFontRef fresh = face_font(1, 15, w, true, false, false, false, true);
    CHECK(CFGetRetainCount(fresh) == 1, "w=%d: face_font's font retained %ld times", w, (long)CFGetRetainCount(fresh));
    CFRelease(fresh);
    CFRelease(old);
    CFRelease(plain);
    CFRelease(lat);
    CFRelease(want);
    CFRelease(sys);
    CFRelease(got);
  }
  // the code face (monospaced) falls back as the system's monospaced font does
  CHECK(mb_host_face_add(3, (moonbit_string_t)(mem + 2), 0), "variable code face");
  {
    CTFontRef f = font_for(13, 450, 2);
    CTFontRef got = CTFontCreateForString(f, CFSTR("国"), CFRangeMake(0, 1));
    CTFontRef sys = mb_platform_font(13, 450, 1);
    CTFontRef want = CTFontCreateForString(sys, CFSTR("国"), CFRangeMake(0, 1));
    NSString *gf = CFBridgingRelease(CTFontCopyFamilyName(got)), *wf = CFBridgingRelease(CTFontCopyFamilyName(want));
    CHECK([gf isEqual:wf], "code face: Han in %s, the system's monospaced font in %s", gf.UTF8String, wf.UTF8String);
    CFRelease(want);
    CFRelease(sys);
    CFRelease(got);
  }
  mb_host_face_clear(3);
  mb_host_face_clear(1);
  if (failed == f0) printf("han_weight: ok\n");
}

// A glyph's cover is its bare outline's by default (no font smoothing: smoothed, every stem of every face and weight
// was widened about a fifth, words drawn heavier than asked), to the byte as drawn in white on nothing; on the Mac
// INVAR_FONT_SMOOTHING=1 (any value but "0") draws it with the system's font smoothing (its stems widened as AppKit
// draws them): more ink than its bare cover, the same picture drawn again, none of it at the bitmap's edge (the pixel
// of room around it holds); a color glyph as before. Asked where drawn: no state kept between.
static void smoothed_cover(void) {
  int f0 = failed;
  const char *was_env = getenv("INVAR_FONT_SMOOTHING");
  char *was = was_env ? strdup(was_env) : NULL;
  unsetenv("INVAR_FONT_SMOOTHING");
  CHECK(!mac_smooths_fonts(), "smoothing on by default");
  setenv("INVAR_FONT_SMOOTHING", "0", 1);
  CHECK(!mac_smooths_fonts(), "smoothing on with INVAR_FONT_SMOOTHING=0");
  setenv("INVAR_FONT_SMOOTHING", "", 1);
  CHECK(!mac_smooths_fonts(), "smoothing on with INVAR_FONT_SMOOTHING empty");
  setenv("INVAR_FONT_SMOOTHING", "1", 1);
  CHECK(mac_smooths_fonts(), "smoothing off with INVAR_FONT_SMOOTHING=1");
  static const double sizes[4] = {11, 15, 28, 64};
  for (int q = 0; q < 8; q++)
  for (int k = 0; k < 3; k++) {
    NSString *c = k == 2 ? @"W" : k ? @"国" : @"a";
    double size = sizes[q % 4];
    int weight = q < 4 ? 400 : 700;
    for (double sc = 1; sc <= 3; sc++) {
      CTFontRef f = font_for(size, weight, 0);
      MBDrawn *d = draw_cluster(c, f, 0, 0, 0, sc), *again = draw_cluster(c, f, 0, 0, 0, sc);
      CHECK(d.px && !d.color, "%s at %gx: no cover", c.UTF8String, sc);
      if (!d.px) continue;
      CHECK(again.pw == d.pw && again.ph == d.ph && memcmp(again.px, d.px, (size_t)d.pw * d.ph) == 0,
            "%s at %gx: drawn again unlike", c.UTF8String, sc);
      double ink = 0, edge = 0;
      for (int y = 0; y < d.ph; y++)
        for (int x = 0; x < d.pw; x++) {
          double a = d.px[y * d.pw + x] / 255.0;
          ink += a;
          if (x == 0 || y == 0 || x == d.pw - 1 || y == d.ph - 1) edge += a;
        }
      // the bare cover: white on nothing, no smoothing, the same placement
      uint8_t *raw = calloc((size_t)d.pw * d.ph * 4, 1);
      CGContextRef ctx = CGBitmapContextCreate(raw, d.pw, d.ph, 8, (size_t)d.pw * 4, device_rgb_cs(),
                                               (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
      CGContextScaleCTM(ctx, sc, sc);
      CGContextSetRGBFillColor(ctx, 1, 1, 1, 1);
      CGContextSetShouldSmoothFonts(ctx, false);
      CGContextSetShouldSubpixelPositionFonts(ctx, true);
      CGContextSetShouldSubpixelQuantizeFonts(ctx, false);
      CGContextSetTextPosition(ctx, -d.b.origin.x, -d.b.origin.y);
      CTLineRef line = make_line_attrs_of(c, line_attrs_for(font_entry_for(size, weight, 0), line_flags(0)));
      CTLineDraw(line, ctx);
      CFRelease(line);
      CGContextRelease(ctx);
      double bare = 0;
      for (int i = 0; i < d.pw * d.ph; i++) bare += raw[i * 4 + 3] / 255.0;
      free(raw);
      CHECK(ink > bare * 1.02 && ink < bare * 1.6, "%s %g/%d at %gx: ink %.1f, bare %.1f", c.UTF8String, size, weight,
            sc, ink, bare);
      // (by default: the bare cover itself, placed as it is with its own pixel of room)
      unsetenv("INVAR_FONT_SMOOTHING");
      MBDrawn *plain = draw_cluster(c, f, 0, 0, 0, sc);
      setenv("INVAR_FONT_SMOOTHING", "1", 1);
      double plain_ink = 0;
      for (int i = 0; plain.px && i < plain.pw * plain.ph; i++) plain_ink += plain.px[i] / 255.0;
      CHECK(plain.px && !plain.color && fabs(plain_ink - bare) < 1e-6, "%s %g/%d at %gx: default ink %.1f, bare %.1f",
            c.UTF8String, size, weight, sc, plain_ink, bare);
      CHECK(edge == 0, "%s %g/%d at %gx: %.2f of ink at the bitmap's edge", c.UTF8String, size, weight, sc, edge);
      if (getenv("MB_TEST_SMOOTH_VERBOSE"))
        printf("  %s %g/%d @%gx ink/bare %.3f\n", c.UTF8String, size, weight, sc, ink / bare);
    }
  }
  MBDrawn *e = draw_cluster(@"😀", font_for(15, 400, 0), 0, 0, 0, 2);
  CHECK(e.color, "emoji not drawn in color");
  // (as the run was asked: the tests after drawn that way)
  if (was) setenv("INVAR_FONT_SMOOTHING", was, 1);
  else unsetenv("INVAR_FONT_SMOOTHING");
  free(was);
  if (failed == f0) printf("smoothed_cover: ok\n");
}

// mb_host_font_cap_height: the font's own cap height (Core Text's, to the bit), as high as an H's ink reaches over the
// baseline, kept with its font (asked again: the same number, the font not made again), at every size, weight and
// style asked; and asked again once the fonts' table is cleared (a face changed), the same.
static void cap_heights(void) {
  int f0 = failed;
  static const double sz[5] = {11, 14, 16, 17, 32};
  static const int wt[5] = {600, 400, 400, 700, 400}, st[5] = {0, 0, 0, 0, 2};
  for (int round_ = 0; round_ < 2; round_++) {
    for (int i = 0; i < 5; i++) {
      double cap = mb_host_font_cap_height(sz[i], wt[i], st[i]);
      CTFontRef f = font_for(sz[i], wt[i], st[i]);
      double want = CTFontGetCapHeight(f);
      CHECK(cap == want, "%gpt w%d s%d: cap height %a, Core Text's %a", sz[i], wt[i], st[i], cap, want);
      CHECK(cap > 0.6 * sz[i] && cap < 0.8 * sz[i], "%gpt w%d s%d: cap height %g not 0.6..0.8 em", sz[i], wt[i], st[i],
            cap);
      UniChar h = 'H';
      CGGlyph g = 0;
      CHECK(CTFontGetGlyphsForCharacters(f, &h, &g, 1), "%gpt: no H", sz[i]);
      CGRect b = CTFontGetBoundingRectsForGlyphs(f, kCTFontOrientationHorizontal, &g, NULL, 1);
      double top = b.origin.y + b.size.height;
      CHECK(fabs(top - cap) < 0.03 * sz[i],
            "%gpt w%d s%d: H's ink top %g, cap height %g", sz[i], wt[i], st[i], top, cap);
      int n = main_ctx.n_fonts;
      CHECK(mb_host_font_cap_height(sz[i], wt[i], st[i]) == cap && main_ctx.n_fonts == n,
            "%gpt: asked again, made again",
            sz[i]);
    }
    font_cache_clear();
  }
  if (failed == f0) printf("cap_heights: ok\n");
}

// A glyph's picture trimmed to its ink (glyph_trim.h): exactly a pixel of room on each side however Core Text's
// rounding and smoothing left it, so its middle is its ink's (ui's View::words_optical_ink: "1" in a badge was a pixel
// off); none of its ink lost and none moved: the same cluster drawn again with room to spare, where the trimmed
// picture says it is, has the same bytes there and nothing round them. A cluster with no ink has no picture. Color
// glyphs are compared in all four channels, including any ink outside their reported bounds.
static void trimmed_room(void) {
  int f0 = failed;
  NSArray<NSString *> *clusters = @[ @"1", @"7", @"周", @"显示", @"g", @"W", @"—", @"·", @"😀" ];
  static const double sizes[7] = {9.8, 11, 12.2, 13, 16, 17, 24};
  static const int weights[2] = {400, 600};
  bool smooth = mac_smooths_fonts();
  int n = 0;
  for (NSString *c in clusters)
    for (int si = 0; si < 7; si++)
      for (int wi = 0; wi < 2; wi++)
        for (double sc = 2; sc <= 3; sc++)
          for (int sub = 0; sub < 4; sub++) {
            double size = sizes[si];
            int weight = weights[wi];
            MBDrawn *d = draw_cluster_cached(c, size, weight, 0, 0, sub_dx(sub), sc);
            CHECK(d.px && d.pw > 2 && d.ph > 2, "%s %g/%d @%gx phase %d: no picture", c.UTF8String, size, weight, sc,
                  sub);
            if (!d.px || d.pw <= 2 || d.ph <= 2) continue;
            int bpp = d.color ? 4 : 1, ao = d.color ? 3 : 0, w = d.pw, h = d.ph;
#define TR_A(x, y) d.px[((size_t)(y) * w + (x)) * bpp + ao]
            int edge = 0, top = 0, bot = 0, lft = 0, rgt = 0;
            for (int x = 0; x < w; x++) {
              edge += TR_A(x, 0) + TR_A(x, h - 1);
              top |= TR_A(x, 1), bot |= TR_A(x, h - 2);
            }
            for (int y = 0; y < h; y++) {
              edge += TR_A(0, y) + TR_A(w - 1, y);
              lft |= TR_A(1, y), rgt |= TR_A(w - 2, y);
            }
#undef TR_A
            CHECK(edge == 0 && top && bot && lft && rgt,
                  "%s %g/%d @%gx phase %d: room not a pixel each side (edge %d, ink at top %d bottom %d left %d right %d)",
                  c.UTF8String, size, weight, sc, sub, edge, top, bot, lft, rgt);
            // drawn again as draw_cluster_with_attrs draws it, 6 pixels more room each side, its corner where the
            // trimmed picture's is less those 6
            const int m = 6;
            int rw = w + 2 * m, rh = h + 2 * m;
            uint8_t *ref = calloc((size_t)rw * rh * 4, 1);
            CGContextRef ctx = CGBitmapContextCreate(ref, rw, rh, 8, (size_t)rw * 4, device_rgb_cs(),
                                                     (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
            CGContextScaleCTM(ctx, sc, sc);
            bool sm = smooth && !d.color;
            CGContextSetRGBFillColor(ctx, 1, 1, 1, 1);
            if (sm) {
              CGContextFillRect(ctx, CGRectMake(0, 0, rw / sc, rh / sc));
              CGContextSetRGBFillColor(ctx, 0, 0, 0, 1);
            }
            CGContextSetAllowsFontSmoothing(ctx, sm);
            CGContextSetShouldSmoothFonts(ctx, sm);
            CGContextSetShouldSubpixelPositionFonts(ctx, true);
            CGContextSetShouldSubpixelQuantizeFonts(ctx, false);
            CGContextSetTextPosition(ctx, -(d.b.origin.x - m / sc) + sub_dx(sub) / sc, -(d.b.origin.y - m / sc));
            CTLineRef line = make_line_attrs_of(c, line_attrs_for(font_entry_for(size, weight, 0), line_flags(0)));
            CTLineDraw(line, ctx);
            CFRelease(line);
            CGContextRelease(ctx);
            int lost = 0, unlike = 0;
            for (int y = 0; y < rh; y++)
              for (int x = 0; x < rw; x++) {
                const uint8_t *q = ref + ((size_t)y * rw + x) * 4;
                int a = d.color ? q[3] : sm ? 255 - q[0] : q[3];
                int ix = x - m, iy = y - m;
                if (ix < 0 || iy < 0 || ix >= w || iy >= h) {
                  if (a) lost++;
                } else if (d.color ? memcmp(q, d.px + ((size_t)iy * w + ix) * 4, 4) != 0
                                   : a != d.px[(size_t)iy * w + ix]) {
                  unlike++;
                }
              }
            free(ref);
            CHECK(lost == 0 && unlike == 0, "%s %g/%d @%gx phase %d: %d pixels of ink outside its picture, %d unlike",
                  c.UTF8String, size, weight, sc, sub, lost, unlike);
            n++;
          }
  MBDrawn *space = draw_cluster_cached(@" ", 13, 400, 0, 0, 0, 3);
  CHECK(!space.px && space.pw == 0 && space.ph == 0, "a space: a picture %dx%d", space.pw, space.ph);
  // glyph_trim.h itself: what is not empty kept where it was; ink at the edge kept whole; none, no ink
  uint8_t *a = calloc(7 * 5, 1);
  a[2 * 7 + 3] = 9, a[3 * 7 + 4] = 1;
  int pw = 7, ph = 5, dx = -1, dy = -1;
  CHECK(mb_glyph_trim(&a, &pw, &ph, 1, 0, 512, &dx, &dy) == 1 && pw == 4 && ph == 4 && dx == 2 && dy == 1 &&
            a[1 * 4 + 1] == 9 && a[2 * 4 + 2] == 1,
        "trim: %dx%d at %d,%d", pw, ph, dx, dy);
  free(a);
  a = calloc(3 * 3, 1);
  a[0] = 5;
  pw = ph = 3;
  CHECK(mb_glyph_trim(&a, &pw, &ph, 1, 0, 512, &dx, &dy) == 1 && pw == 3 && ph == 3 && dx == -1 && dy == -1 &&
            a[1 * 3 + 1] == 5 && a[0] + a[1] + a[2] + a[3] + a[5] + a[6] + a[7] + a[8] == 0,
        "ink at the edge: %dx%d at %d,%d", pw, ph, dx, dy);
  free(a);
  // (ink along a whole side and across: a pixel of room added each side, larger than it was; kept whole past `max`)
  a = calloc(4 * 2, 4);
  for (int i = 0; i < 8; i++) a[i * 4 + 3] = (uint8_t)(10 + i);
  pw = 4, ph = 2;
  CHECK(mb_glyph_trim(&a, &pw, &ph, 4, 3, 512, &dx, &dy) == 1 && pw == 6 && ph == 4 && dx == -1 && dy == -1 &&
            a[(1 * 6 + 1) * 4 + 3] == 10 && a[(2 * 6 + 4) * 4 + 3] == 17,
        "ink to every edge: %dx%d at %d,%d", pw, ph, dx, dy);
  free(a);
  a = calloc(4 * 2, 1);
  memset(a, 1, 8);
  pw = 4, ph = 2;
  CHECK(mb_glyph_trim(&a, &pw, &ph, 1, 0, 5, &dx, &dy) == 1 && pw == 4 && ph == 2 && dx == 0 && dy == 0,
        "past max: %dx%d", pw, ph);
  memset(a, 0, 8);
  CHECK(mb_glyph_trim(&a, &pw, &ph, 1, 0, 512, &dx, &dy) == 0 && pw == 4 && ph == 2, "no ink: a picture");
  free(a);
  if (failed == f0) printf("trimmed_room: ok (%d pictures)\n", n);
}

// The fonts' and the paged keys' tables are bounded (FONT_CACHE_CAP, BMP_CACHE_CAP): a scale between its ends asking
// a thousand passing sizes keeps no more than the caps, as many after 1000 sizes as after 300; a size let go and
// asked again is shaped, measured and drawn to the bit as it was first; a screen's sizes asked over and over are
// all kept (no font made again); mb_text_trim lets go of all three tables.
static void bounded_tables(void) {
  int f0 = failed;
  mb_host_atlas_generation();
  mb_text_trim();
  mb_host_atlas_generation();
  NSString *label = @"Preview 预览 0.96";
  // (the first size, shaped, measured and drawn before it is let go)
  double first_out[4 * 32], first_m[6];
  int first_k = shape_at(label, 13.0, 400, 0, first_out, 32);
  mb_host_font_metrics(13.0, 400, 0, first_m);
  double first_cap = mb_host_font_cap_height(13.0, 400, 0);
  MBDrawn *first_d = draw_cluster_cached(@"预", 13.0, 400, 0, 0, 0, text_scale);
  int at200_f = -1, at200_b = -1;
  for (int i = 1; i <= 1000; i++) {
    double sz = 13.0 + i * 0.003;
    double out[4 * 32], m[6];
    shape_at(label, sz, 400, 0, out, 32);
    mb_host_font_metrics(sz, 400, 0, m);
    mb_host_font_cap_height(sz, 400, 0);
    CHECK(main_ctx.n_fonts <= FONT_CACHE_CAP && main_ctx.n_bmp <= BMP_CACHE_CAP &&
              main_ctx.cap_fonts <= FONT_CACHE_CAP && main_ctx.cap_bmp <= BMP_CACHE_CAP,
          "size %d: %d fonts, %d paged (room %d, %d)", i, main_ctx.n_fonts, main_ctx.n_bmp, main_ctx.cap_fonts,
          main_ctx.cap_bmp);
    if (i == 300) at200_f = main_ctx.n_fonts, at200_b = main_ctx.n_bmp;
  }
  CHECK(at200_f == FONT_CACHE_CAP && at200_b == BMP_CACHE_CAP, "after 300 sizes: %d fonts, %d paged", at200_f, at200_b);
  CHECK(main_ctx.n_fonts == at200_f && main_ctx.n_bmp == at200_b,
        "grew past 300 sizes: %d fonts, %d paged", main_ctx.n_fonts, main_ctx.n_bmp);
  // (13pt long let go: made again, the same to the bit)
  int made = fonts_made;
  double again_out[4 * 32], again_m[6];
  int again_k = shape_at(label, 13.0, 400, 0, again_out, 32);
  CHECK(fonts_made == made + 1, "13pt made again %d times", fonts_made - made);
  mb_host_font_metrics(13.0, 400, 0, again_m);
  CHECK(again_k == first_k && memcmp(again_out, first_out, sizeof(double) * 4 * (size_t)first_k) == 0,
        "13pt shaped otherwise once let go");
  CHECK(memcmp(again_m, first_m, sizeof again_m) == 0, "13pt measured otherwise once let go");
  CHECK(mb_host_font_cap_height(13.0, 400, 0) == first_cap, "13pt cap height otherwise once let go");
  MBDrawn *again_d = draw_cluster_cached(@"预", 13.0, 400, 0, 0, 0, text_scale);
  CHECK(first_d.px && again_d.px && drawn_eq(first_d, again_d), "13pt drawn otherwise once let go");
  // a screen's 16 sizes asked over and over: every one kept, none made again, its paged keys the same
  static const double ui_sz[16] = {10, 11, 12, 13, 14, 15, 16, 17, 18, 20, 22, 24, 28, 32, 34, 40};
  int keys0[16];
  for (int i = 0; i < 16; i++) {
    double out[4 * 32];
    shape_at(@"Settings", ui_sz[i], i % 2 ? 600 : 400, 0, out, 32);
    keys0[i] = (int)out[3];
  }
  made = fonts_made;
  int bmp_made = main_ctx.n_bmp;
  for (int round_ = 0; round_ < 100; round_++) {
    for (int i = 0; i < 16; i++) {
      double out[4 * 32], m[6];
      shape_at(@"Settings", ui_sz[i], i % 2 ? 600 : 400, 0, out, 32);
      mb_host_font_metrics(ui_sz[i], i % 2 ? 600 : 400, 0, m);
      if ((int)out[3] != keys0[i]) {
        CHECK(0, "%gpt: key otherwise asked again (round %d)", ui_sz[i], round_);
        break;
      }
    }
  }
  CHECK(fonts_made == made, "a screen's 16 sizes: %d fonts made again", fonts_made - made);
  CHECK(main_ctx.n_bmp == bmp_made, "a screen's 16 sizes: paged keys grew %d", main_ctx.n_bmp - bmp_made);
  // no window shown: the fonts, the paged keys and the keys all let go of
  mb_text_trim();
  CHECK(main_ctx.n_fonts == 0 && main_ctx.n_bmp == 0 && n_entries == 0 && main_ctx.font_cache == NULL
        && main_ctx.bmp_cache == NULL,
        "mb_text_trim kept %d fonts, %d paged, %d keys", main_ctx.n_fonts, main_ctx.n_bmp, n_entries);
  mb_host_atlas_generation();
  if (failed == f0) printf("bounded_tables: ok\n");
}

// mb_host_font_metrics_base: the font's own metrics without its Han fallback's (that font not loaded: PingFang's
// tables, CTFontCreateForString), -1 for its ascent and descent until mb_host_font_metrics measures them; the rest to
// the bit as mb_host_font_metrics', both kept in the one entry (no font made again); after that, _base answers all six
// as mb_host_font_metrics does; a face or the autospacing changing, and mb_text_trim, forget the Han fallback's too.
static void lazy_han_metrics(void) {
  int f0 = failed;
  static const double sz[3] = {17, 17, 12.5};
  static const int wt[3] = {500, 700, 400}, st[3] = {0, 1, 2};
  mb_text_trim();
  for (int i = 0; i < 3; i++) {
    int made = fonts_made;
    double b[6], f[6], b2[6], want[6];
    mb_host_font_metrics_base(sz[i], wt[i], st[i], b);
    CHECK(fonts_made == made + 1, "style %d: _base made %d fonts", i, fonts_made - made);
    font_entry *fe = font_entry_for(sz[i], wt[i], st[i]);
    CHECK(fe->metrics_ready == 1, "style %d: _base measured Han (%d)", i, fe->metrics_ready);
    CHECK(b[3] == -1.0 && b[4] == -1.0, "style %d: _base said Han's %a %a", i, b[3], b[4]);
    mb_host_font_metrics(sz[i], wt[i], st[i], f);
    CHECK(fonts_made == made + 1, "style %d: font made again for Han (%d)", i, fonts_made - made);
    fe = font_entry_for(sz[i], wt[i], st[i]);
    CHECK(fe->metrics_ready == 3, "style %d: Han not kept (%d)", i, fe->metrics_ready);
    CHECK(memcmp(b, f, 3 * sizeof(double)) == 0 && memcmp(&b[5], &f[5], sizeof(double)) == 0,
          "style %d: _base's own metrics otherwise (%a %a %a, %a %a %a)", i, b[0], b[1], b[2], f[0], f[1], f[2]);
    metrics_of(fe->font, sz[i], want);
    CHECK(memcmp(f, want, sizeof f) == 0, "style %d: metrics not to the bit after _base (%a %a, want %a %a)", i, f[3],
          f[4], want[3], want[4]);
    mb_host_font_metrics_base(sz[i], wt[i], st[i], b2);
    CHECK(memcmp(b2, f, sizeof f) == 0, "style %d: _base after Han measured otherwise", i);
    CHECK(fonts_made == made + 1, "style %d: %d fonts made", i, fonts_made - made);
  }
  // the autospacing changed (as a face does: face_changed): the Han fallback's forgotten with its font
  mb_host_set_host_autospace(0);
  mb_host_set_host_autospace(1);
  CHECK(main_ctx.n_fonts == 0, "autospace left %d fonts", main_ctx.n_fonts);
  double b[6], f[6];
  mb_host_font_metrics_base(17, 500, 0, b);
  CHECK(b[3] == -1.0 && b[4] == -1.0 && font_entry_for(17, 500, 0)->metrics_ready == 1,
        "after the faces changed: Han's said %a %a", b[3], b[4]);
  mb_host_font_metrics(17, 500, 0, f);
  CHECK(f[3] > 0 && f[4] > 0 && memcmp(b, f, 3 * sizeof(double)) == 0, "after the faces changed: metrics otherwise");
  // no window shown (mb_text_trim): the same
  mb_text_trim();
  mb_host_font_metrics_base(17, 500, 0, b);
  CHECK(b[3] == -1.0 && b[4] == -1.0 && font_entry_for(17, 500, 0)->metrics_ready == 1,
        "after mb_text_trim: Han's said %a %a", b[3], b[4]);
  double f2[6];
  mb_host_font_metrics(17, 500, 0, f2);
  CHECK(memcmp(f, f2, sizeof f) == 0, "after mb_text_trim: metrics otherwise");
  mb_text_trim();
  mb_host_atlas_generation();
  if (failed == f0) printf("lazy_han_metrics: ok\n");
}

// Draw onto a fixed canvas around a known baseline so neither the reference pixels nor
// their atlas offsets depend on the font's reported bounds.
static void color_glyph_bounds(void) {
  const double sizes[] = {13, 14, 15, 15.5, 16}, scales[] = {1, 1.5, 2, 3};
  int mismatches = 0;
  for (NSString *glyph in @[@"🔴", @"🟢", @"🔥", @"✅", @"👍"])
    for (int weight = 400; weight <= 700; weight += 300)
      for (unsigned i = 0; i < sizeof sizes / sizeof *sizes; i++)
        for (unsigned j = 0; j < sizeof scales / sizeof *scales; j++)
          for (int phase = 0; phase < 4; phase++) @autoreleasepool {
            const int origin = 96;
            int w = origin * 2, h = w, dx, dy;
            double sc = scales[j], sub = phase / 4.0;
            CTFontRef font = font_for(sizes[i], weight, 0);
            MBDrawn *actual = draw_cluster(glyph, font, 0, 0, sub, sc);
            CTLineRef line = make_line(glyph, font, 0);
            uint8_t *px = calloc((size_t)w * h, 4);
            CGContextRef ctx = CGBitmapContextCreate(px, w, h, 8, w * 4, device_rgb_cs(), (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
            CGContextScaleCTM(ctx, sc, sc);
            CGContextSetRGBFillColor(ctx, 1, 1, 1, 1);
            CGContextSetAllowsFontSmoothing(ctx, false);
            CGContextSetShouldSmoothFonts(ctx, false);
            CGContextSetShouldSubpixelPositionFonts(ctx, true);
            CGContextSetShouldSubpixelQuantizeFonts(ctx, false);
            CGContextSetTextPosition(ctx, (origin + sub) / sc, origin / sc);
            CTLineDraw(line, ctx);
            CFRelease(line);
            CGContextRelease(ctx);
            bool ink = mb_glyph_trim(&px, &w, &h, 4, 3, 512, &dx, &dy);
            bool matches = ink && actual.color && actual.px && actual.pw == w && actual.ph == h &&
                  lround(CGRectGetMinX(actual.b) * sc) == dx - origin &&
                  lround(CGRectGetMaxY(actual.b) * sc) == origin - dy &&
                  memcmp(actual.px, px, (size_t)w * h * 4) == 0;
            if (!matches) mismatches++;
            CHECK(matches,
                  "%s %d %gpt @%gx phase %d: got %dx%d expected %dx%d", glyph.UTF8String, weight,
                  sizes[i], sc, phase, actual.pw, actual.ph, w, h);
            free(px);
          }
  printf("color_glyph_bounds: %d/800 mismatches\n", mismatches);
}

typedef struct {
  moonbit_string_t text;
  int32_t gen, count;
  double out[42];
} ink_case;

static void *ink_thread(void *arg) {
  ink_case *c = (ink_case *)arg;
  c->count = mb_host_glyph_ink_bbox_detached(c->text, 24, 400, 0, c->out, 42, c->gen);
  return 0;
}

// What `f` draws `s` as: each run's face (its PostScript name, size, wght, metrics), glyphs, string indices, positions
// and advances, the line's bounds, and its bytes drawn at 2x in gray (no smoothing) appended in `px`. Taken from a
// line laid out a second time (Core Text's first layout of a variable face may differ in a last bit of an advance).
static NSString *han_print(CTFontRef f, NSString *s, NSMutableData *px) {
  NSString *o = nil;
  for (int pass = 0; pass < 2; pass++) @autoreleasepool {
      NSDictionary *at = @{(__bridge id)kCTFontAttributeName : (__bridge id)f};
      NSAttributedString *as = [[NSAttributedString alloc] initWithString:s attributes:at];
      CTLineRef line = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)as);
      NSMutableString *m = [NSMutableString new];
      CGFloat a, d, l;
      double tw = CTLineGetTypographicBounds(line, &a, &d, &l);
      [m appendFormat:@"line %a %a %a %a\n", tw, a, d, l];
      for (id r_ in (__bridge NSArray *)CTLineGetGlyphRuns(line)) {
        CTRunRef r = (__bridge CTRunRef)r_;
        CTFontRef rf = CFDictionaryGetValue(CTRunGetAttributes(r), kCTFontAttributeName);
        NSString *ps = CFBridgingRelease(CTFontCopyPostScriptName(rf));
        NSDictionary *var = CFBridgingRelease(CTFontCopyVariation(rf));
        [m appendFormat:@"run %@ %a %@ %a %a %a %a %a\n", ps, CTFontGetSize(rf), var[@(0x77676874)],
                        CTFontGetAscent(rf), CTFontGetDescent(rf), CTFontGetLeading(rf), CTFontGetCapHeight(rf),
                        CTFontGetXHeight(rf)];
        CFIndex n = CTRunGetGlyphCount(r);
        CGGlyph *g = calloc((size_t)n + 1, sizeof *g);
        CGPoint *p = calloc((size_t)n + 1, sizeof *p);
        CGSize *ad = calloc((size_t)n + 1, sizeof *ad);
        CFIndex *ix = calloc((size_t)n + 1, sizeof *ix);
        CTRunGetGlyphs(r, CFRangeMake(0, n), g);
        CTRunGetPositions(r, CFRangeMake(0, n), p);
        CTRunGetAdvances(r, CFRangeMake(0, n), ad);
        CTRunGetStringIndices(r, CFRangeMake(0, n), ix);
        for (CFIndex i = 0; i < n; i++)
          [m appendFormat:@" %d@%ld:%a,%a+%a", g[i], (long)ix[i], p[i].x, p[i].y, ad[i].width];
        [m appendString:@"\n"];
        free(g), free(p), free(ad), free(ix);
      }
      int w = (int)ceil(tw * 2) + 8, h = (int)ceil((a + d) * 2) + 8;
      NSMutableData *bytes = [NSMutableData dataWithLength:(size_t)w * h];
      CGColorSpaceRef cs = CGColorSpaceCreateDeviceGray();
      CGContextRef ctx = CGBitmapContextCreate(bytes.mutableBytes, w, h, 8, w, cs, (CGBitmapInfo)kCGImageAlphaNone);
      CGContextScaleCTM(ctx, 2, 2);
      CGContextSetGrayFillColor(ctx, 1, 1);
      CGContextSetAllowsFontSmoothing(ctx, false);
      CGContextSetShouldSmoothFonts(ctx, false);
      CGContextSetTextPosition(ctx, 2, d + 2);
      CTLineDraw(line, ctx);
      CGContextRelease(ctx);
      CGColorSpaceRelease(cs);
      CFRelease(line);
      if (pass) {
        [m appendFormat:@"bitmap %dx%d\n", w, h];
        [px setData:bytes];
        o = m;
      }
    }
  return o;
}

// A face given's Han fallback (ctx_han_fallback) made once in a shaping table for every style and size the system's
// font falls back to one face for at one weight: 13pt's styles and 14pt's share 13pt's descriptor, 24pt (another face,
// .PingFangUIDisplaySC) one of its own; let go of and made again as the table is emptied; at most HAN_CACHE_CAP kept,
// each let go of as it leaves; none asked again where there is none; and every font made with it the same as one made
// without (no table), 120 of them (11 to 48pt, 450 and 500, styles 0, 8, 32, 40, 2 and 10, the code face too where
// there is one): each run's face, glyphs, positions, advances and metrics, and its pixels at 2x to the byte.
static void han_cache(void) {
  int f0 = failed;
  const char *env = getenv("MB_TEST_VARIABLE_FACE");
  NSString *path = env && *env ? [NSString stringWithUTF8String:env] : @"/System/Library/Fonts/NewYork.ttf";
  if (![[NSFileManager defaultManager] fileExistsAtPath:path]) {
    printf("han_cache: skipped (no %s)\n", path.UTF8String);
    return;
  }
  uint32_t mem[2 + 1024] = {0};
  mem[0] = (uint32_t)(path.length < 2048 ? path.length : 2048);
  [path getCharacters:(unichar *)(mem + 2) range:NSMakeRange(0, mem[0])];
  CHECK(mb_host_face_add(1, (moonbit_string_t)(mem + 2), 0), "variable face at %s", path.UTF8String);
  NSString *mono_path = @"/System/Library/Fonts/SFNSMono.ttf";
  uint32_t mono_mem[2 + 64] = {0};
  bool code = [[NSFileManager defaultManager] fileExistsAtPath:mono_path];
  if (code) {
    mono_mem[0] = (uint32_t)mono_path.length;
    [mono_path getCharacters:(unichar *)(mono_mem + 2) range:NSMakeRange(0, mono_path.length)];
    code = mb_host_face_add(3, (moonbit_string_t)(mono_mem + 2), 0);
  }
  shape_ctx sc = {.last_font_idx = -1, .last_bmp = -1};
#define HAN_MAKE(ctx, size, weight, style)                                                                   \
  ({                                                                                                       \
    NSArray *descs_ = nil, *fb_descs_ = nil;                                                               \
    NSArray<NSNumber *> *ws_ = nil, *fb_ws_ = nil;                                                         \
    NSArray<NSDictionary *> *feats_ = nil;                                                                 \
    font_snap fs_ = font_snap_of((style), &descs_, &ws_, &feats_, &fb_descs_, &fb_ws_, false);             \
    make_font_of((ctx), (size), (weight), (style), fs_.face, descs_, ws_, fs_.no_lig, fs_.feat_set,        \
                 feats_, fb_descs_, fb_ws_, fs_.fb_no_lig);                                                \
  })
  // one descriptor for 13pt's styles and 14pt
  int made = han_descs_made;
  static const int st3[3] = {0, 8, 32};
  for (int i = 0; i < 3; i++) CFRelease(HAN_MAKE(&sc, 13.0, 450, st3[i]));
  CHECK(han_descs_made == made + 1 && sc.n_han == 1, "13pt's styles: %d made, %d kept", han_descs_made - made,
        sc.n_han);
  CFRelease(HAN_MAKE(&sc, 14.0, 450, 0));
  CHECK(han_descs_made == made + 1 && sc.n_han == 2 && sc.han_cache[1].desc == sc.han_cache[0].desc,
        "14pt after 13pt: %d made, %d kept", han_descs_made - made, sc.n_han);
  int asked = atomic_load_explicit(&platform_fonts_asked, memory_order_relaxed);
  CFRelease(HAN_MAKE(&sc, 14.0, 450, 40));
  CHECK(atomic_load_explicit(&platform_fonts_asked, memory_order_relaxed) == asked,
        "14pt found by its size asked the system's font");
  CFRelease(HAN_MAKE(&sc, 24.0, 450, 0));
  CHECK(han_descs_made == made + 2 && sc.n_han == 3 && sc.han_cache[2].desc != sc.han_cache[0].desc,
        "24pt: %d made, %d kept", han_descs_made - made, sc.n_han);
  CFRelease(HAN_MAKE(&sc, 13.0, 500, 0));
  CHECK(han_descs_made == made + 3, "500 made its own (%d)", han_descs_made - made);
  // emptied with the fonts, made again
  CTFontDescriptorRef held = sc.han_cache[0].desc;
  CFRetain(held);
  CFIndex rc = CFGetRetainCount(held);
  ctx_font_cache_clear(&sc);
  CHECK(sc.n_han == 0 && CFGetRetainCount(held) < rc, "cleared: %d kept, held %ld (was %ld)", sc.n_han,
        (long)CFGetRetainCount(held), (long)rc);
  CFRelease(held);
  CFRelease(HAN_MAKE(&sc, 13.0, 450, 0));
  CHECK(han_descs_made == made + 4 && sc.n_han == 1, "made again once emptied (%d)", han_descs_made - made);
  // at most HAN_CACHE_CAP, the oldest let go
  ctx_font_cache_clear(&sc);
  for (int i = 0; i < HAN_CACHE_CAP * 3; i++) {
    CTFontDescriptorRef d = ctx_han_fallback(&sc, 12.0 + i * 0.01, 450, false);
    if (d) CFRelease(d);
    CHECK(sc.n_han <= HAN_CACHE_CAP, "%d kept", sc.n_han);
  }
  bool first_gone = true;
  for (int i = 0; i < sc.n_han; i++)
    if (same_size(sc.han_cache[i].size, 12.0)) first_gone = false;
  CHECK(sc.n_han == HAN_CACHE_CAP && first_gone, "full: %d kept, 12pt %s", sc.n_han, first_gone ? "gone" : "kept");
  // none to fall back to: no cascade, nothing kept, asked again; found once there is one, and kept
  ctx_font_cache_clear(&sc);
  platform_font_none = 1;
  CTFontRef bare = HAN_MAKE(&sc, 15.0, 450, 0);
  asked = atomic_load_explicit(&platform_fonts_asked, memory_order_relaxed);
  CTFontRef bare2 = HAN_MAKE(&sc, 15.0, 450, 8);
  int asked2 = atomic_load_explicit(&platform_fonts_asked, memory_order_relaxed);
  platform_font_none = 0;
  CHECK(bare && bare2 && sc.n_han == 0 && asked2 > asked, "no fallback: %d kept, asked %d more", sc.n_han,
        asked2 - asked);
  NSArray *cascade = CFBridgingRelease(CTFontCopyAttribute(bare, kCTFontCascadeListAttribute));
  CHECK(cascade.count == 0, "no fallback cascades to %lu", (unsigned long)cascade.count);
  CFRelease(bare);
  CFRelease(bare2);
  CTFontRef back = HAN_MAKE(&sc, 15.0, 450, 32), back16 = HAN_MAKE(&sc, 16.0, 450, 0);
  NSArray *back_cascade = CFBridgingRelease(CTFontCopyAttribute(back, kCTFontCascadeListAttribute));
  CHECK(back_cascade.count == 1 && sc.n_han == 2 && sc.han_cache[0].desc &&
            sc.han_cache[1].desc == sc.han_cache[0].desc,
        "fallback back: cascades to %lu, %d kept", (unsigned long)back_cascade.count, sc.n_han);
  CFRelease(back);
  CFRelease(back16);
  ctx_font_cache_free(&sc);
  CHECK(!sc.han_cache && sc.n_han == 0, "table let go of");
  made = han_descs_made;
  CTFontDescriptorRef none_a = ctx_han_fallback(NULL, 13.0, 450, false);
  CTFontDescriptorRef none_b = ctx_han_fallback(NULL, 13.0, 450, false);
  CHECK(none_a && none_b && none_a != none_b && CFEqual(none_a, none_b) && han_descs_made == made,
        "no table: made each time");
  if (none_a) CFRelease(none_a);
  if (none_b) CFRelease(none_b);
  // every font the same as one made without the table, sizes asked up and down
  static const double sizes[10] = {11, 12, 13, 14, 16, 18, 20, 24, 32, 48};
  static const int wts[2] = {450, 500}, styles[6] = {0, 8, 32, 40, 2, 10};
  NSString *text = @"Settings 设置 0.96 国际化 Preview 预览 123 你好，世界！fi ff 1/2";
  int same = 0, n = 0;
  for (int down = 0; down < 2; down++) {
    shape_ctx t = {.last_font_idx = -1, .last_bmp = -1};
    for (int si = 0; si < 6; si++)
      for (int wi = 0; wi < 2; wi++)
        for (int k = 0; k < 10; k++) @autoreleasepool {
            double z = sizes[down ? 9 - k : k];
            if (down && (si || wi)) continue;  // (down: style 0 at 450 only, the sizes in the other order)
            CTFontRef a = HAN_MAKE(NULL, z, wts[wi], styles[si]), b = HAN_MAKE(&t, z, wts[wi], styles[si]);
            NSMutableData *pa = [NSMutableData new], *pb = [NSMutableData new];
            NSString *fa = han_print(a, text, pa), *fb = han_print(b, text, pb);
            n++;
            if ([fa isEqual:fb] && [pa isEqual:pb]) same++;
            CHECK([fa isEqual:fb] && [pa isEqual:pb], "%gpt %d style %d: drawn otherwise with the table\n%s\n%s", z,
                  wts[wi], styles[si], fa.UTF8String, fb.UTF8String);
            CFRelease(a);
            CFRelease(b);
          }
    ctx_font_cache_free(&t);
  }
  printf("han_cache: %d/%d fonts the same%s\n", same, n, code ? "" : " (no code face)");
#undef HAN_MAKE
  if (code) mb_host_face_clear(3);
  mb_host_face_clear(1);
  if (failed == f0) printf("han_cache: ok\n");
}

// An ASCII letter is drawn at its cluster origin. Its ink there is the run glyph's own ink,
// even when Core Text puts an insertion caret partway through the pair adjustment.
static void kerned_ink(void) {
  for (NSString *s in @[@"Today", @"Type", @"AVATAR", @"「To」", @"“Type”", @"中\u0301To"]) {
    ink_case c = {0};
    uint32_t *base;
    c.text = mb_str(s, &base);
    c.gen = mb_host_atlas_generation();
    pthread_t thread;
    pthread_create(&thread, NULL, ink_thread, &c);
    pthread_join(thread, NULL);
    CTFontRef f = font_for(24, 400, 0);
    CTLineRef line = make_line(s, f, 0);
    CFArrayRef runs = CTLineGetGlyphRuns(line);
    CHECK(c.count > 0, "%s: no clusters", s.UTF8String);
    double pen = 0;
    int checked = 0;
    for (int i = 0; i < c.count; i++) {
      double *row = c.out + 7*i;
      CFIndex j = (CFIndex)row[0];
      // Compare ASCII pairs within a run. Leading punctuation can have its own offset and font.
      if ([s characterAtIndex:j] < 128 && (j == 0 || [s characterAtIndex:j-1] < 128)) {
        for (CFIndex r = 0; r < CFArrayGetCount(runs); r++) {
          CTRunRef run = CFArrayGetValueAtIndex(runs, r);
          CFRange span = CTRunGetStringRange(run);
          if (j < span.location || j >= span.location + span.length) continue;
          if (span.length != CTRunGetGlyphCount(run)) break;
          CFRange range = CFRangeMake(j - span.location, 1);
          CGGlyph glyph;
          CGPoint pos;
          CTRunGetGlyphs(run, range, &glyph);
          CTRunGetPositions(run, range, &pos);
          CTFontRef face = CFDictionaryGetValue(CTRunGetAttributes(run), kCTFontAttributeName);
          CGRect ink = CTFontGetBoundingRectsForGlyphs(face, kCTFontOrientationHorizontal, &glyph, NULL, 1);
          CHECK(fabs(row[3] - CGRectGetMinX(ink)) < 1e-5 && fabs(row[5] - CGRectGetMaxX(ink)) < 1e-5,
                "%s[%d] ink offset %g", s.UTF8String, i, row[3] - CGRectGetMinX(ink));
          CHECK(fabs(pen - pos.x) < 1e-5, "%s[%d] origin %g, glyph %g", s.UTF8String, i, pen, pos.x);
          checked++;
          break;
        }
      }
      pen += row[2];
    }
    CHECK(checked > 0, "%s: no pair checked", s.UTF8String);
    CHECK(fabs(pen - CTLineGetTypographicBounds(line, NULL, NULL, NULL)) < 1e-5, "%s width", s.UTF8String);
    CFRelease(line);
    free(base);
  }
}

static void glyph_ink_boxes(void) {
  ink_case c = {0};
  uint32_t *base;
  c.text = mb_str(@"Ag 「」。", &base);
  c.gen = mb_host_atlas_generation();
  double out[42];
  int n = mb_host_glyph_ink_bbox(c.text, 24, 400, 0, out, 42);
  CHECK(n == 6, "expected six ink boxes");
  if (n == 6) {
    CHECK(out[4] < 0 && out[13] > 0, "ascender and descender");
    CHECK(out[16] > 0 && out[17] == 0 && out[18] == 0 && out[19] == 0 && out[20] == 0, "space ink");
    CHECK(out[24] > out[23] - out[26], "opening bracket ink lies to the right");
    CHECK(out[30] - out[33] > out[31], "closing bracket ink lies to the left");
    CHECK(out[40] > out[38] && out[41] > out[39], "ideographic full stop has ink");
  }
  CHECK(mb_host_glyph_ink_bbox(c.text, 24, 400, 0, out, 7) == -1, "short capacity");
  CHECK(mb_host_glyph_ink_bbox_detached(NULL, 24, 400, 0, out, 7, c.gen+1) == -1, "stale empty text");
  CHECK(mb_host_glyph_ink_bbox_detached(NULL, 24, 400, 0, out, 7, c.gen) == 0, "empty text");
  n = mb_host_glyph_ink_bbox(c.text, 24, 400, 0, out, 42);
  pthread_t thread;
  pthread_create(&thread, NULL, ink_thread, &c);
  pthread_join(thread, NULL);
  CHECK(n == 6 && c.count == n && memcmp(c.out, out, sizeof out) == 0, "worker ink differs");
  free(base);
}

static void alloc_and_ref_guards(void) {
  int f0 = failed;
  // 1. draw_cluster_with_attrs: zero-copy CTRunGetPositionsPtr path with e_dx == 0, > 0, and < 0
  CTFontRef f = font_for(18.0, 400, 0);
  NSMutableDictionary *attrs = make_line_attrs(f, false, false);
  CFDictionaryRef cf_attrs = (__bridge CFDictionaryRef)attrs;
  NSArray<NSString *> *clusters = @[ @"A", @"中", @"e\u0301" ];
  const double sc = 2.0;
  int saw_zero_copy = 0;
  for (NSString *cluster in clusters) {
    CTLineRef line = make_line_attrs_of(cluster, cf_attrs);
    CFArrayRef runs = CTLineGetGlyphRuns(line);
    double ref_iso = NAN;
    for (CFIndex r = 0; r < CFArrayGetCount(runs); r++) {
      CTRunRef run = CFArrayGetValueAtIndex(runs, r);
      CFIndex gc = CTRunGetGlyphCount(run);
      if (gc <= 0) continue;
      if (CTRunGetPositionsPtr(run) != NULL) saw_zero_copy++;
      CGPoint *pos = malloc(sizeof(CGPoint) * (size_t)gc);
      CHECK(pos != NULL, "test pos malloc failed");
      if (!pos) continue;
      CTRunGetPositions(run, CFRangeMake(0, 0), pos);
      for (CFIndex g = 0; g < gc; g++)
        if (isnan(ref_iso) || pos[g].x < ref_iso) ref_iso = pos[g].x;
      free(pos);
    }
    CFRelease(line);
    double iso = isnan(ref_iso) ? 0.0 : ref_iso;

    MBDrawn *d0 = draw_cluster_with_attrs(cluster, cf_attrs, 0, 0.0, 0.0, sc);
    MBDrawn *dp = draw_cluster_with_attrs(cluster, cf_attrs, 0, 1.5, 0.0, sc);
    MBDrawn *dn = draw_cluster_with_attrs(cluster, cf_attrs, 0, -1.5, 0.0, sc);
    CHECK(d0.px != NULL && d0.pw > 0 && d0.ph > 0, "e_dx=0 empty bitmap for %s", cluster.UTF8String);
    CHECK(dp.px != NULL && dp.pw > 0 && dp.ph > 0, "e_dx=+1.5 empty bitmap for %s", cluster.UTF8String);
    CHECK(dn.px != NULL && dn.pw > 0 && dn.ph > 0, "e_dx=-1.5 empty bitmap for %s", cluster.UTF8String);
    if (d0.px && dp.px && dn.px) {
      double expect_p = 1.5 - iso;
      double expect_n = -1.5 - iso;
      CHECK(fabs((dp.b.origin.x - d0.b.origin.x) - expect_p) < 1e-6,
            "e_dx=+1.5 shift mismatch for %s: got %g want %g", cluster.UTF8String, dp.b.origin.x - d0.b.origin.x,
            expect_p);
      CHECK(fabs((dn.b.origin.x - d0.b.origin.x) - expect_n) < 1e-6,
            "e_dx=-1.5 shift mismatch for %s: got %g want %g", cluster.UTF8String, dn.b.origin.x - d0.b.origin.x,
            expect_n);
      CHECK(dp.pw == d0.pw && dp.ph == d0.ph && dn.pw == d0.pw && dn.ph == d0.ph,
            "whole-pixel e_dx changed dimensions for %s", cluster.UTF8String);
    }
  }
  CHECK(saw_zero_copy > 0, "expected CTRunGetPositionsPtr zero-copy path on at least one cluster");

  // 2. mb_host_ref_begin invalid/overflow inputs release prior valid canvas and leave ref_ctx/ref_px NULL
  uint32_t *tbase = NULL, *nbase = NULL;
  moonbit_string_t sample = mb_str(@"guard", &tbase);
  moonbit_string_t dummy_name = mb_str(@"unused_ref_guard", &nbase);
  const struct {
    double w, h, sc;
    const char *label;
  } bad_cases[] = {
      {0.0, 16.0, 2.0, "w=0"},
      {16.0, -10.0, 2.0, "h=-10"},
      {16.0, 16.0, 0.0, "scale=0"},
      {NAN, 16.0, 2.0, "w=NAN"},
      {16.0, INFINITY, 2.0, "h=INF"},
      {16.0, 16.0, NAN, "scale=NAN"},
      {20000.0, 16.0, 1.0, "pw>16384"},
      {16.0, 20000.0, 1.0, "ph>16384"},
      {1e300, 16.0, 1e300, "mul-overflow"},
  };
  for (size_t i = 0; i < sizeof(bad_cases) / sizeof(bad_cases[0]); i++) {
    mb_host_ref_begin(16, 16, 2.0, 0xffffff);
    CHECK(ref_ctx != NULL && ref_px != NULL, "pre-seed failed before %s", bad_cases[i].label);
    mb_host_ref_begin(bad_cases[i].w, bad_cases[i].h, bad_cases[i].sc, 0xffffff);
    CHECK(ref_ctx == NULL && ref_px == NULL && ref_h == 0 && ref_sc == 0,
          "invalid mb_host_ref_begin(%s) left non-null state", bad_cases[i].label);
    double out[5] = {1, 2, 3, 4, 5};
    mb_host_ref_text(sample, 14.0, 400, 0, 0.0, 12.0, 0x000000, out);
    CHECK(out[0] == 0 && out[1] == 0 && out[2] == 0 && out[3] == 0 && out[4] == 0,
          "mb_host_ref_text after %s did not zero out", bad_cases[i].label);
    CHECK(mb_host_ref_end(dummy_name) == 0, "mb_host_ref_end after %s did not return 0", bad_cases[i].label);
  }
  free(tbase);
  free(nbase);

  // 3. Valid mb_host_ref_begin, back-to-back replacement without leak, and clean teardown without writing PNG
  mb_host_ref_begin(16, 16, 2.0, 0xffffff);
  CHECK(ref_ctx != NULL && ref_px != NULL, "first valid mb_host_ref_begin failed");
  mb_host_ref_begin(16, 16, 2.0, 0x112233);
  CHECK(ref_ctx != NULL && ref_px != NULL, "second valid mb_host_ref_begin failed");
  mb_host_ref_begin(0, 0, 1.0, 0);
  CHECK(ref_ctx == NULL && ref_px == NULL && ref_h == 0 && ref_sc == 0, "teardown mb_host_ref_begin(0,0,1,0) failed");

  if (failed == f0) printf("alloc_and_ref_guards: ok\n");
}

// A punctuation mark can keep its character and take a different glyph between digits.
// Check the actual covers at all four phases, including the ones drawn ahead.
static void contextual_mark(NSString *s, int index, int style) {
  double size = 17;
  CTFontRef f = font_for(size, 400, style);
  CTLineRef line = make_line(s, f, style);
  NSString *mark = [s substringWithRange:NSMakeRange(index, 1)];
  CTLineRef single = make_line(mark, f, style);
  CGGlyph chosen = 0, alone = 0;
  CFArrayRef runs = CTLineGetGlyphRuns(line);
  for (CFIndex r = 0; r < CFArrayGetCount(runs); r++) {
    CTRunRef run = CFArrayGetValueAtIndex(runs, r);
    for (CFIndex g = 0; g < CTRunGetGlyphCount(run); g++) {
      CFIndex ci;
      CTRunGetStringIndices(run, CFRangeMake(g, 1), &ci);
      if (ci == index) CTRunGetGlyphs(run, CFRangeMake(g, 1), &chosen);
    }
  }
  CTRunGetGlyphs(CFArrayGetValueAtIndex(CTLineGetGlyphRuns(single), 0), CFRangeMake(0, 1), &alone);
  CFRelease(single);
  CFRelease(line);
  CHECK(chosen && alone, "%s: missing mark glyph", s.UTF8String);
  if (!chosen || !alone || chosen == alone) return;  // some system fonts have no alternate
  int isolated = key_of(mark, size, style);
  double out[128];
  int count = shape(s, size, style, out, 32);
  int row = 0;
  while (row < count && out[4*row] != index) row++;
  CHECK(row < count && out[4*row + 1] == 1, "%s: missing cluster at %d", s.UTF8String, index);
  if (row >= count) return;
  int k = (int)out[4*row + 3];
  CHECK(k >= 0 && k != isolated, "%s: glyph %u reused the key for %u", s.UTF8String, chosen, alone);
  if (k < 0 || k == isolated) return;
  CHECK(shape(s, size, style, out, 32) == count && out[4*row + 3] == k, "unstable contextual key");
  NSMutableDictionary *attrs = make_line_attrs(f, style_no_ligatures(style), unspaced() != 0);
  attrs[(__bridge id)kCTGlyphInfoAttributeName] = CFBridgingRelease(
      CTGlyphInfoCreateWithGlyph(chosen, f, (__bridge CFStringRef)mark));
  // Earlier cases can share this key. All of their phases have been taken.
  entry_at(k)->subs_queued = 0;
  mb_host_glyph(k, out);
  mb_text_flush_ahead();
  drain_ahead_queues();
  for (int sub = 0; sub < SUB_COUNT; sub++) {
    MBDrawn *want = draw_cluster_with_attrs(mark, (__bridge CFDictionaryRef)attrs, style, 0, sub_dx(sub), text_scale);
    CHECK(want.px && drawn_eq(sub ? drawn_ahead(k, sub) : held, want), "%s: wrong glyph at phase %d", s.UTF8String, sub);
  }
  CHECK(key_of(mark, size, style) == isolated, "standalone mark changed");
}

static void contextual_marks(void) {
  mb_host_atlas_generation();
  for (NSString *s in @[@"1:2", @"• 1:2", @"“1:2”", @"👨‍👩‍👧 1:2", @"a\u200B 1:2", @"الوقت 1:2",
                         @"שעה 1:2", @"e\u0301 1:2"]) {
    contextual_mark(s, (int)[s rangeOfString:@":"].location, 0);
  }
  contextual_mark(@"1:2", 1, 128);
  const char *path = getenv("MB_TEST_VARIABLE_FACE");
  if (path && *path) {
    uint32_t *base;
    CHECK(mb_host_face_add(6, mb_str([NSString stringWithUTF8String:path], &base), 0), "load variable face");
    free(base);
    contextual_mark(@"2 * 3 * 4 = 24", 2, 6 << 8);
    contextual_mark(@"2 * 3 * 4 = 24", 6, (6 << 8) | 32);
    mb_host_face_clear(6);
  }
}

static int arr_feat_val(NSArray<NSDictionary *> *fs, NSString *tag, bool *found) {
  *found = false;
  for (NSDictionary *item in fs) {
    if ([item[(__bridge id)kCTFontOpenTypeFeatureTag] isEqualToString:tag]) {
      *found = true;
      return [item[(__bridge id)kCTFontOpenTypeFeatureValue] intValue];
    }
  }
  return 0;
}

static void face_features(void) {
  int ok1 = face_family(1, @"Helvetica Neue"), ok17 = face_family(17, @"Georgia");
  CHECK(ok1 && ok17, "face_features: families not taken");
  if (!ok1 || !ok17) return;
  bool has = false;
  int v = 0;

  // Undeclared slots must leave style & 8 out of descriptor feature settings (main uses kCTLigatureAttributeName only),
  // across bare style & 8 and combinations with tabular (32), proportional (64), and fractions (128).
  for (int combo = 0; combo < 8; combo++) {
    bool tab = (combo & 1) != 0, prop = (combo & 2) != 0, frac = (combo & 4) != 0;
    NSArray<NSDictionary *> *fs1_u = build_face_feature_settings(1, false, true, false, nil, tab, prop, frac);
    (void)arr_feat_val(fs1_u, @"liga", &has);
    CHECK(!has, "undeclared slot 1 combo=%d must not emit liga in descriptor", combo);
    (void)arr_feat_val(fs1_u, @"clig", &has);
    CHECK(!has, "undeclared slot 1 combo=%d must not emit clig in descriptor", combo);
    CHECK(arr_feat_val(fs1_u, @"cv11", &has) == 1 && has, "undeclared slot 1 combo=%d keeps cv11", combo);
    CHECK(arr_feat_val(fs1_u, @"ss01", &has) == 1 && has, "undeclared slot 1 combo=%d keeps ss01", combo);

    NSArray<NSDictionary *> *fs17_u = build_face_feature_settings(17, false, true, false, nil, tab, prop, frac);
    (void)arr_feat_val(fs17_u, @"liga", &has);
    CHECK(!has, "undeclared slot 17 combo=%d must not emit liga in descriptor", combo);
    (void)arr_feat_val(fs17_u, @"clig", &has);
    CHECK(!has, "undeclared slot 17 combo=%d must not emit clig in descriptor", combo);
    if (combo == 0) CHECK(fs17_u.count == 0, "undeclared slot 17 bare style & 8 descriptor must be empty");

    // Verify real shaping matches reference descriptor (without liga/clig in font descriptor) + kCTLigatureAttributeName = @0
    // for slotted faces (1 and 17) and unslotted system face (0).
    int st_flags = 8 | (tab ? 32 : 0) | (prop ? 64 : 0) | (frac ? 128 : 0);
    NSString *sample = @"office fifty flaws 0123 1/2";
    unichar sbuf[64];
    NSUInteger sn = sample.length;
    [sample getCharacters:sbuf range:NSMakeRange(0, sn)];
    int test_styles[2] = {(1 << 8) | st_flags, (17 << 8) | st_flags};
    for (int ti = 0; ti < 2; ti++) {
      int st = test_styles[ti];
      int fid = face_id(st);
      NSMutableArray *rfs = [NSMutableArray new];
      if (fid == 1 || fid == 2) {
        [rfs addObject:@{(__bridge id)kCTFontOpenTypeFeatureTag : @"cv11", (__bridge id)kCTFontOpenTypeFeatureValue : @1}];
        [rfs addObject:@{(__bridge id)kCTFontOpenTypeFeatureTag : @"ss01", (__bridge id)kCTFontOpenTypeFeatureValue : @1}];
      }
      if (tab) [rfs addObjectsFromArray:tabular_figures()];
      if (prop) [rfs addObjectsFromArray:proportional_widths()];
      if (frac) [rfs addObjectsFromArray:diagonal_fractions()];
      NSMutableDictionary *rex = [NSMutableDictionary new];
      if (rfs.count) rex[(__bridge id)kCTFontFeatureSettingsAttribute] = rfs;
      CTFontDescriptorRef h = ctx_han_fallback(&main_ctx, 15.0, 400, false);
      if (h) rex[(__bridge id)kCTFontCascadeListAttribute] = @[CFBridgingRelease(h)];
      CTFontDescriptorRef base_d = (__bridge CTFontDescriptorRef)face_descs[fid][0];
      CTFontDescriptorRef fd = rex.count ? CTFontDescriptorCreateCopyWithAttributes(base_d, (__bridge CFDictionaryRef)rex)
                                         : (CTFontDescriptorRef)CFRetain(base_d);
      CTFontRef ref_f = CTFontCreateWithFontDescriptor(fd, 15.0, NULL);
      CFRelease(fd);
      double got_out[4 * 64], ref_out[4 * 64];
      int32_t kg = shape_line((moonbit_string_t)sbuf, (int32_t)sn, 15.0, 400, st, got_out, 64);
      int32_t kr = shape_line_with_font_ref(sbuf, (int32_t)sn, ref_f, 15.0, 400, st, ref_out, 64);
      CFRelease(ref_f);
      CHECK(kg == kr, "style & 8 parity fid=%d combo=%d clusters %d != %d", fid, combo, kg, kr);
      for (int32_t c = 0; c < kg && c < kr; c++) {
        CHECK(fabs(got_out[c * 4 + 2] - ref_out[c * 4 + 2]) < 1e-6, "style & 8 parity fid=%d combo=%d adv %d: %.6f != %.6f",
              fid, combo, c, got_out[c * 4 + 2], ref_out[c * 4 + 2]);
      }
    }
  }
  // Clear slot 1 to verify unslotted system face (face_id == 0) parity across style & 8 combinations.
  mb_host_face_clear(1);
  {
    NSString *sample = @"office fifty flaws 0123 1/2";
    unichar sbuf[64];
    NSUInteger sn = sample.length;
    [sample getCharacters:sbuf range:NSMakeRange(0, sn)];
    for (int combo = 0; combo < 8; combo++) {
      bool tab = (combo & 1) != 0, prop = (combo & 2) != 0, frac = (combo & 4) != 0;
      int st = 8 | (tab ? 32 : 0) | (prop ? 64 : 0) | (frac ? 128 : 0);
      CTFontRef ref_f = (tab && !prop && !frac) ? mb_platform_font(15.0, 400, 2) : mb_platform_font(15.0, 400, 0);
      if (ref_f && (prop || frac)) {
        NSMutableArray *rfs = [NSMutableArray new];
        if (tab) [rfs addObjectsFromArray:tabular_figures()];
        if (prop) [rfs addObjectsFromArray:proportional_widths()];
        if (frac) [rfs addObjectsFromArray:diagonal_fractions()];
        CTFontDescriptorRef rd = CTFontDescriptorCreateWithAttributes(
            (__bridge CFDictionaryRef)@{(__bridge id)kCTFontFeatureSettingsAttribute : rfs});
        CTFontRef rt = CTFontCreateCopyWithAttributes(ref_f, 0.0, NULL, rd);
        CFRelease(rd);
        if (rt) {
          CFRelease(ref_f);
          ref_f = rt;
        }
      }
      double got_out[4 * 64], ref_out[4 * 64];
      int32_t kg = shape_line((moonbit_string_t)sbuf, (int32_t)sn, 15.0, 400, st, got_out, 64);
      int32_t kr = shape_line_with_font_ref(sbuf, (int32_t)sn, ref_f, 15.0, 400, st, ref_out, 64);
      CFRelease(ref_f);
      CHECK(kg == kr, "unslotted style & 8 parity combo=%d clusters %d != %d", combo, kg, kr);
      for (int32_t c = 0; c < kg && c < kr; c++) {
        CHECK(fabs(got_out[c * 4 + 2] - ref_out[c * 4 + 2]) < 1e-6, "unslotted style & 8 parity combo=%d adv %d: %.6f != %.6f",
              combo, c, got_out[c * 4 + 2], ref_out[c * 4 + 2]);
      }
    }
    CHECK(face_family(1, @"Helvetica Neue"), "re-add slot 1");
  }

  // Undeclared slot 1 carries cv11=1 and ss01=1 defaults.
  NSArray<NSDictionary *> *fs1 =
      build_face_feature_settings(1, false, false, face_feat_set[1], face_feats[1], false, false, false);
  v = arr_feat_val(fs1, @"cv11", &has);
  CHECK(has && v == 1, "slot 1 undeclared cv11: has=%d v=%d", has, v);
  v = arr_feat_val(fs1, @"ss01", &has);
  CHECK(has && v == 1, "slot 1 undeclared ss01: has=%d v=%d", has, v);

  // Declared empty clears slot 1 defaults and invalidates caches.
  int gen = generation;
  uint32_t *sb = NULL;
  moonbit_string_t empty = mb_str(@"", &sb);
  mb_host_face_set_features(1, 1, empty);
  free(sb);
  CHECK(generation != gen, "slot 1 face_set_features must bump generation");
  fs1 = build_face_feature_settings(1, false, false, face_feat_set[1], face_feats[1], false, false, false);
  (void)arr_feat_val(fs1, @"cv11", &has);
  CHECK(!has, "slot 1 declared empty must clear cv11");
  (void)arr_feat_val(fs1, @"ss01", &has);
  CHECK(!has, "slot 1 declared empty must clear ss01");

  // Priority: declared liga=1/calt=1/tnum=0/kern=0 overridden by face_set_ligatures(false) and run style bits (8/32/64/128), while declared kern=0 is respected.
  int fg = face_gen[17];
  gen = generation;
  moonbit_string_t spec = mb_str(@"calt=1,clig=1,frac=0,kern=0,liga=1,pwid=0,tnum=0,zero=1", &sb);
  mb_host_face_set_features(17, 1, spec);
  free(sb);
  CHECK(generation == gen && face_gen[17] == fg + 1, "try slot 17 features must only bump face_gen[17]");
  NSArray<NSDictionary *> *fs17_run =
      build_face_feature_settings(17, false, true, face_feat_set[17], face_feats[17], true, true, true);
  CHECK(arr_feat_val(fs17_run, @"liga", &has) == 0 && has, "style & 8 overrides declared liga=1");
  CHECK(arr_feat_val(fs17_run, @"clig", &has) == 0 && has, "style & 8 overrides declared clig=1");
  CHECK(arr_feat_val(fs17_run, @"tnum", &has) == 1 && has, "style & 32 overrides declared tnum=0");
  CHECK(arr_feat_val(fs17_run, @"pwid", &has) == 1 && has, "style & 64 overrides declared pwid=0");
  CHECK(arr_feat_val(fs17_run, @"frac", &has) == 1 && has, "style & 128 overrides declared frac=0");
  CHECK(arr_feat_val(fs17_run, @"zero", &has) == 1 && has, "declared zero=1 preserved");
  CHECK(arr_feat_val(fs17_run, @"kern", &has) == 0 && has, "declared kern=0 preserved under pwid");

  mb_host_face_set_ligatures(17, 0);
  NSArray<NSDictionary *> *fs17_nl =
      build_face_feature_settings(17, face_no_lig[17], false, face_feat_set[17], face_feats[17], false, false, false);
  CHECK(arr_feat_val(fs17_nl, @"calt", &has) == 0 && has, "no_lig overrides declared calt=1");
  CHECK(arr_feat_val(fs17_nl, @"liga", &has) == 0 && has, "no_lig overrides declared liga=1");
  CHECK(arr_feat_val(fs17_nl, @"clig", &has) == 0 && has, "no_lig overrides declared clig=1");

  // End-to-end shaping check: declared liga=0 matches style & 8 on Georgia "office fifty flaws".
  mb_host_face_set_ligatures(17, 1);
  moonbit_string_t liga_off = mb_str(@"liga=0,clig=0", &sb);
  mb_host_face_set_features(17, 1, liga_off);
  free(sb);
  NSString *s = @"office fifty flaws";
  unichar buf[64];
  NSUInteger n = s.length;
  [s getCharacters:buf range:NSMakeRange(0, n)];
  double off[4 * 64], nolig[4 * 64];
  int32_t k_off = shape_line((moonbit_string_t)buf, (int32_t)n, 15.0, 400, 17 << 8, off, 64);
  int32_t k_8 = shape_line((moonbit_string_t)buf, (int32_t)n, 15.0, 400, (17 << 8) | 8, nolig, 64);
  CHECK(k_off == k_8, "declared liga=0 clusters %d != style & 8 clusters %d", k_off, k_8);
  for (int32_t c = 0; c < k_off && c < k_8; c++) {
    CHECK(fabs(off[c * 4 + 2] - nolig[c * 4 + 2]) < 1e-6, "declared liga=0 adv %d: %.6f != %.6f", c, off[c * 4 + 2],
          nolig[c * 4 + 2]);
  }

  // Declared frac=1 must bypass mono_ascii and tab_num probes just like style & 128; frac=0 must not.
  {
    NSString *frac_s = @"1/2";
    unichar fbuf[8];
    [frac_s getCharacters:fbuf range:NSMakeRange(0, frac_s.length)];
    double fout[4 * 8];
    moonbit_string_t frac_on_s = mb_str(@"frac=1", &sb);
    mb_host_face_set_features(17, 1, frac_on_s);
    free(sb);
    CHECK(face_feat_frac[17], "frac=1 sets face_feat_frac");
    int st_mono = (17 << 8) | 2;
    int st_tab = (17 << 8) | 32;
    shape_line((moonbit_string_t)fbuf, (int32_t)frac_s.length, 15.0, 400, st_mono, fout, 8);
    CHECK(ctx_font_entry_for(&main_ctx, 15.0, 400, st_mono)->feat_frac, "font_entry records feat_frac for mono");
    CHECK(ctx_bmp_for(&main_ctx, 15.0, 400, st_mono)->mono_ascii_state == 0,
          "declared frac=1 must skip probe_mono_ascii");
    shape_line((moonbit_string_t)fbuf, (int32_t)frac_s.length, 15.0, 400, st_tab, fout, 8);
    CHECK(ctx_font_entry_for(&main_ctx, 15.0, 400, st_tab)->feat_frac, "font_entry records feat_frac for tab");
    CHECK(ctx_bmp_for(&main_ctx, 15.0, 400, st_tab)->tab_num_state == 0,
          "declared frac=1 must skip probe_tab_num");
    moonbit_string_t frac_off_s = mb_str(@"frac=0", &sb);
    mb_host_face_set_features(17, 1, frac_off_s);
    free(sb);
    CHECK(!face_feat_frac[17], "frac=0 clears face_feat_frac");
    shape_line((moonbit_string_t)fbuf, (int32_t)frac_s.length, 15.0, 400, st_mono, fout, 8);
    CHECK(ctx_bmp_for(&main_ctx, 15.0, 400, st_mono)->mono_ascii_state != 0,
          "declared frac=0 allows probe_mono_ascii");
    shape_line((moonbit_string_t)fbuf, (int32_t)frac_s.length, 15.0, 400, st_tab, fout, 8);
    CHECK(ctx_bmp_for(&main_ctx, 15.0, 400, st_tab)->tab_num_state != 0,
          "declared frac=0 allows probe_tab_num");
  }

  mb_host_face_clear(17);
  mb_host_face_clear(1);
  CHECK(!face_feat_set[17] && !face_feat_set[1], "face_clear resets face_feat_set");
  CHECK(!face_feat_frac[17] && !face_feat_frac[1], "face_clear resets face_feat_frac");
  printf("face_features: ok\n");
}

static void system_design_families(void) {
  // CSS Fonts Level 4 system UI design names: "ui-rounded", "ui-serif", "ui-monospace", "ui-sans-serif"
  // (case-insensitive) populate 9 weights (100..900) and preserve optical sizing, OpenType features,
  // italic traits, Han fallback, and explicit fallback chains without altering apple.h or mb_platform_font.
  const int slot = 18;
  const int style = slot << 8;
  NSArray<NSString *> *names = @[ @"ui-rounded", @"ui-serif", @"ui-monospace", @"ui-sans-serif" ];
  NSArray<NSFontDescriptorSystemDesign> *designs = @[
    NSFontDescriptorSystemDesignRounded,
    NSFontDescriptorSystemDesignSerif,
    NSFontDescriptorSystemDesignMonospaced,
    NSFontDescriptorSystemDesignDefault,
  ];
  NSArray<NSString *> *expected_family = @[
    @".AppleSystemUIFontRounded",
    @".AppleSystemUIFontSerif",
    @".AppleSystemUIFontMonospaced",
    @".AppleSystemUIFont",
  ];

  // Unknown ui-* name still fails (returns 0).
  CHECK(!face_family(slot, @"ui-nonexistent"), "unknown ui- design must fail");

  // Case-insensitive lookup works.
  CHECK(face_family(slot, @"UI-Rounded"), "case-insensitive UI-Rounded accepted");
  CHECK(face_descs[slot].count == 9 && face_weights[slot].count == 9, "UI-Rounded populated 9 weights");

  for (NSUInteger di = 0; di < names.count; di++) {
    NSString *name = names[di];
    CHECK(face_family(slot, name), "%s accepted by mb_host_face_add_family", name.UTF8String);
    CHECK(face_descs[slot].count == 9 && face_weights[slot].count == 9, "%s has 9 weight entries", name.UTF8String);

    // 1) Check family name + optical sizing at 13pt vs 28pt against direct NSFontDescriptor.
    double sizes[2] = {13.0, 28.0};
    double line_w[2] = {0, 0};
    for (int si = 0; si < 2; si++) {
      double sz = sizes[si];
      CTFontRef got = font_for(sz, 400, style);
      CHECK(got != NULL, "%s %.0fpt font created", name.UTF8String, sz);
      CFStringRef fam = CTFontCopyFamilyName(got);
      CHECK(fam && [(__bridge NSString *)fam isEqualToString:expected_family[di]],
            "%s %.0fpt family %s != %s", name.UTF8String, sz,
            fam ? [(__bridge NSString *)fam UTF8String] : "(null)", expected_family[di].UTF8String);
      if (fam) CFRelease(fam);

      NSFontDescriptor *ref_desc =
          [[NSFont systemFontOfSize:sz weight:NSFontWeightRegular].fontDescriptor fontDescriptorWithDesign:designs[di]];
      NSFont *ref_nf = [NSFont fontWithDescriptor:ref_desc size:sz];
      CTFontRef ref = (__bridge CTFontRef)ref_nf;
      CHECK(fabs(CTFontGetAscent(got) - CTFontGetAscent(ref)) < 1e-4, "%s %.0fpt ascent parity", name.UTF8String, sz);
      CHECK(fabs(CTFontGetDescent(got) - CTFontGetDescent(ref)) < 1e-4, "%s %.0fpt descent parity", name.UTF8String,
            sz);
      CHECK(fabs(CTFontGetCapHeight(got) - CTFontGetCapHeight(ref)) < 1e-4, "%s %.0fpt capHeight parity",
            name.UTF8String, sz);

      UniChar chs[2] = {'H', 'o'};
      CGGlyph g_got[2] = {0}, g_ref[2] = {0};
      CGSize a_got[2] = {0}, a_ref[2] = {0};
      CTFontGetGlyphsForCharacters(got, chs, g_got, 2);
      CTFontGetGlyphsForCharacters(ref, chs, g_ref, 2);
      CTFontGetAdvancesForGlyphs(got, kCTFontOrientationHorizontal, g_got, a_got, 2);
      CTFontGetAdvancesForGlyphs(ref, kCTFontOrientationHorizontal, g_ref, a_ref, 2);
      CHECK(fabs(a_got[0].width - a_ref[0].width) < 1e-4, "%s %.0fpt 'H' advance parity (%.4f vs %.4f)",
            name.UTF8String, sz, a_got[0].width, a_ref[0].width);
      CHECK(fabs(a_got[1].width - a_ref[1].width) < 1e-4, "%s %.0fpt 'o' advance parity (%.4f vs %.4f)",
            name.UTF8String, sz, a_got[1].width, a_ref[1].width);

      double out[4 * 32];
      NSString *sample = @"Hello World 0123456789";
      int k = shape_at(sample, sz, 400, style, out, 32);
      CHECK(k == (int)sample.length, "%s %.0fpt shaped all chars", name.UTF8String, sz);
      double total = 0;
      for (int c = 0; c < k; c++) total += out[c * 4 + 2];
      line_w[si] = total;
      NSAttributedString *as = [[NSAttributedString alloc]
          initWithString:sample
              attributes:@{(__bridge id)kCTFontAttributeName : (__bridge id)ref}];
      CTLineRef ref_line = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)as);
      double ref_w = CTLineGetTypographicBounds(ref_line, NULL, NULL, NULL);
      CFRelease(ref_line);
      CHECK(fabs(total - ref_w) < 1e-3, "%s %.0fpt line width %.4f != ref %.4f", name.UTF8String, sz, total, ref_w);
    }
    // Optical sizing sanity: ui-rounded / ui-serif / ui-sans-serif tighten tracking at 28pt relative to 13pt.
    if (di != 2) {
      CHECK(line_w[1] / line_w[0] < (28.0 / 13.0) - 0.03,
            "%s optical tracking expected tighter at 28pt (ratio=%.4f)", name.UTF8String, line_w[1] / line_w[0]);
    }
  }

  // 2) Full chain on ui-rounded in slot 1 (face_ui): 9 weights (100..900), tabular, proportional, fractions,
  //    italic, ctx_han_fallback, and face_set_fallback.
  CHECK(face_family(1, @"ui-rounded"), "ui-rounded registered on face_ui (slot 1)");
  NSMutableSet<NSString *> *ps_names = [NSMutableSet new];
  for (int w = 100; w <= 900; w += 100) {
    CTFontRef fw = font_for(16.0, w, 1 << 8);
    CHECK(fw != NULL, "ui-rounded weight %d font created", w);
    CFStringRef ps = CTFontCopyPostScriptName(fw);
    CHECK(ps != NULL, "ui-rounded weight %d PostScript name", w);
    if (ps) {
      [ps_names addObject:(__bridge NSString *)ps];
      CFRelease(ps);
    }
  }
  CHECK(ps_names.count == 9, "ui-rounded distinguishes all 9 weights (got %lu)", (unsigned long)ps_names.count);

  // Tabular digits (style & 32): all digits 0..9 have identical advance width.
  {
    double out[4 * 16];
    int k = shape_at(@"0123456789", 16.0, 400, (1 << 8) | 32, out, 16);
    CHECK(k == 10, "ui-rounded tabular shaped 10 digits");
    for (int i = 1; i < k; i++) {
      CHECK(fabs(out[i * 4 + 2] - out[0 * 4 + 2]) < 1e-4, "ui-rounded tabular digit %d adv %.4f != %.4f", i,
            out[i * 4 + 2], out[0 * 4 + 2]);
    }
  }

  // Proportional CJK punctuation (style & 64) and diagonal fractions (style & 128).
  {
    double out_p[4 * 8], out_f[4 * 8];
    int kp = shape_at(@"A，B", 16.0, 400, (1 << 8) | 64, out_p, 8);
    CHECK(kp == 3 && out_p[4 + 2] > 0, "ui-rounded proportional CJK punctuation shaped");
    int kf = shape_at(@"1/2", 16.0, 400, (1 << 8) | 128, out_f, 8);
    CHECK(kf >= 1 && out_f[2] > 0, "ui-rounded diagonal fraction shaped");
  }

  // Italic (style & 1): check font_for produces a valid font (and preserves/slants cleanly).
  {
    CTFontRef fit = font_for(16.0, 400, (1 << 8) | 1);
    CHECK(fit != NULL, "ui-rounded italic font created");
    // ui-serif has true italic; verify kCTFontTraitItalic is set on ui-serif italic.
    CHECK(face_family(slot, @"ui-serif"), "ui-serif registered for italic check");
    CTFontRef serif_it = font_for(16.0, 400, (slot << 8) | 1);
    CHECK((CTFontGetSymbolicTraits(serif_it) & kCTFontTraitItalic) != 0, "ui-serif italic has kCTFontTraitItalic");
  }

  // ctx_han_fallback: Chinese "国" resolves to PingFang at matching weight (700 vs 400).
  {
    CTFontRef f400 = font_for(16.0, 400, 1 << 8);
    CTFontRef f700 = font_for(16.0, 700, 1 << 8);
    CTFontRef h400 = CTFontCreateForString(f400, CFSTR("\u56FD"), CFRangeMake(0, 1));
    CTFontRef h700 = CTFontCreateForString(f700, CFSTR("\u56FD"), CFRangeMake(0, 1));
    CHECK(h400 && h700, "ui-rounded Han fallback fonts resolved");
    CFStringRef ps400 = h400 ? CTFontCopyPostScriptName(h400) : NULL;
    CFStringRef ps700 = h700 ? CTFontCopyPostScriptName(h700) : NULL;
    CHECK(ps400 && [(__bridge NSString *)ps400 containsString:@"PingFang"], "ui-rounded Han 400 uses PingFang (%s)",
          ps400 ? [(__bridge NSString *)ps400 UTF8String] : "(null)");
    CHECK(ps700 && [(__bridge NSString *)ps700 containsString:@"PingFang"], "ui-rounded Han 700 uses PingFang (%s)",
          ps700 ? [(__bridge NSString *)ps700 UTF8String] : "(null)");
    if (ps400) CFRelease(ps400);
    if (ps700) CFRelease(ps700);
    if (h400) CFRelease(h400);
    if (h700) CFRelease(h700);
  }

  // face_set_fallback: explicit fallback slot takes effect on ui-rounded.
  {
    CHECK(face_family(slot, @"ui-serif"), "ui-serif registered in fallback slot");
    mb_host_face_set_fallback(1, slot);
    CTFontRef f_fb = font_for(16.0, 400, 1 << 8);
    CHECK(f_fb != NULL, "ui-rounded with explicit fallback created");
    CTFontDescriptorRef d_fb = CTFontCopyFontDescriptor(f_fb);
    CFArrayRef cl = d_fb ? CTFontDescriptorCopyAttribute(d_fb, kCTFontCascadeListAttribute) : NULL;
    CHECK(cl && CFArrayGetCount(cl) >= 2, "ui-rounded cascade list has explicit fallback + Han");
    if (cl) CFRelease(cl);
    if (d_fb) CFRelease(d_fb);
    mb_host_face_set_fallback(1, 0);
  }

  // Repeated registration on the same slot releases old descriptors cleanly and switches design.
  for (int rep = 0; rep < 4; rep++) {
    CHECK(face_family(1, rep % 2 == 0 ? @"ui-monospace" : @"ui-rounded"), "repeated re-register %d", rep);
  }
  CFStringRef final_fam = CTFontCopyFamilyName(font_for(16.0, 400, 1 << 8));
  CHECK(final_fam && [(__bridge NSString *)final_fam isEqualToString:@".AppleSystemUIFontRounded"],
        "final repeated registration is ui-rounded");
  if (final_fam) CFRelease(final_fam);

  mb_host_face_clear(slot);
  mb_host_face_clear(1);
  printf("system_design_families: ok\n");
}

int main(void) {
  signal(SIGALRM, stalled);
  alarm(120);
  @autoreleasepool {
    text_scale = 2.0;
    flush_batched();
    skip_mask();
    full_asked();
    evicted_have_not_requeued();
    bounded_width();
    scale_change();
    racing();
    shape_parity();
    shape_parity_fonts();
    unit_fastpath();
    named_face_fastpath();
    face_slots();
    face_features();
    system_design_families();
    face_fallback_chain();
    fractions();
    tabular_fastpath();
    ascii_nominal();
    atlas_reset_on_generation_change();
    word_at_parity();
    word_at_long_cjk_linear();
    rtl_marks();
    atlas_put_and_picture();
    font_table();
    lazy_han_metrics();
    han_weight();
    han_cache();
    color_glyph_bounds();
    smoothed_cover();
    trimmed_room();
    cap_heights();
    bounded_tables();
    detached_parity();
    detached_edges();
    detached_local_keys();
    detached_cold_warm();
    detached_stress();
    kerned_ink();
    contextual_marks();
    glyph_ink_boxes();
    alloc_and_ref_guards();
  }
  if (failed) return 1;
  printf("apple_text_test: ok\n");
  return 0;
}
