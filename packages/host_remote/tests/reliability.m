#include <assert.h>
#include "../native/remote.m"

extern int mb_atlas_upload(int, int, int, int, int, const void *);
extern void mb_render_atlas_reset(void);
static int glyphs;
static iv_gpu_lease last[3];
static int packets[3], reject, n;
static float scene[IV_MAX_UPDATES + 1][IV_INSTANCE_FLOATS];
static iv_frame received[3];
static iv_base bases[3];

void ivr_pointer(int a, int b, double x, double y, int c) {}
void ivr_wheel(int a, double x, double y, double u, double v, int c) {}
void ivr_key(int a, int b, int c) {}
void ivr_text(int a, int b, const char *p, int c, int d, int e) {}
void ivr_state(int a) {}
void ivr_outside(int a, int b, int c) {}
void ivr_frame(int wid, double w, double h, double scale, double ms) {
  assert(iv_remote_restart(epoch + 1) == IV_NO_SPACE);
  uint8_t mask = 255;
  for (int i = 0; i < glyphs; i++)
    if (!mb_atlas_upload(0, 256 * (i % 8), 256 * (i / 8), 1, 1, &mask)) break;
  ivr_present(*scene, wid == 1 ? n : 0, 0, 0, 0);
}
static void notify(void *ctx) {}
static int receive_packet(void *ctx, const iv_gpu_lease *l, const uint8_t *data, size_t len) {
  if (reject) return 0;
  int i = l->surface;
  iv_base *base = &bases[i];
  if (l->generation != base->generation) *base = (iv_base){l->epoch, l->generation, 0, i};
  iv_frame *f = &received[i];
  f->struct_size = sizeof(*f);
  static float rows[sizeof(scene) / sizeof(float)];
  assert(iv_wire_decode(data, len, base, f, rows, sizeof(rows) / sizeof(float)) == IV_OK);
  base->serial = f->serial;
  base->atlas_generation = f->atlas_generation;
  packets[i]++;
  last[i] = *l;
  return 1;
}

static void scanout(void) {
  iv_gpu_lease held[5];
  uint64_t ticket = iv_remote_request(1);
  for (int i = 0; i < 5; i++) {
    iv_remote_invalidate(1);
    assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == i + 1);
    held[i] = last[1];
    iv_remote_retire(&held[i], IV_RELEASED);
    assert(!iv_remote_take(1));
  }
  iv_remote_presented(&held[0]);
  assert(iv_remote_take(1) == ticket && !iv_remote_take(1));
  ticket = iv_remote_request(1);
  iv_remote_presented(&held[4]);
  assert(!iv_remote_take(1));
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  iv_remote_retire(&last[1], IV_RELEASED);
  iv_remote_cancel(1, ticket);
  iv_remote_presented(&last[1]);
  assert(!iv_remote_take(1));
}

static int starved, failed, image_failed;
static void diagnostic(void *ctx, int wid, int kind, int detail, double elapsed) {
  assert(wid == 1 && ctx == &failed);
  if (kind == IV_DIAG_SLOT_STARVATION) {
    assert(elapsed >= 100 && detail == IV_SLOTS);
    starved++;
  } else if (kind == IV_DIAG_IMAGE_FAILED) {
    assert(detail == IV_LIMIT);
    image_failed++;
  } else {
    assert(kind == IV_DIAG_ENCODE_FAILED && detail != IV_OK);
    failed++;
  }
}

static void pressure(void) {
  iv_gpu_lease busy[IV_SLOTS];
  for (int i = 0; i < IV_SLOTS; i++) {
    iv_remote_invalidate(1);
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    busy[i] = last[1];
  }
  iv_remote_invalidate(1);
  double start = ivr_now();
  assert(iv_remote_tick(start + 101) == IV_OK && starved == 1);
  assert(iv_remote_tick(start + 200) == IV_OK && starved == 1);
  assert(iv_remote_tick(start + 1102) == IV_OK && starved == 2);
  for (int i = 0; i < IV_SLOTS; i++) iv_remote_retire(&busy[i], IV_HIDDEN);
  assert(!surfaces[@1]->starved_since_ms && !surfaces[@1]->last_starved_diag_ms);
  reject = 1;
  assert(iv_remote_tick(ivr_now()) == IV_NO_SPACE && failed == 1);
  reject = 0;
  n = 1;
  scene[0][5] = 13;
  scene[0][12] = NAN;
  assert(iv_remote_tick(ivr_now()) == IV_INVALID && failed == 2);
  memset(scene, 0, sizeof(scene));
  n = 0;
}

static void draw_images(int count) {
  n = count;
  iv_remote_invalidate(1);
  int before = packets[1];
  assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == before + 1);
  iv_remote_retire(&last[1], IV_RELEASED);
}

static void await_image(int image) {
  dispatch_sync(decode_queue, ^{});
  double info[4];
  for (int i = 0; i < 100 && !ivr_image_info(image, info); i++)
    [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.001]];
  assert(ivr_image_info(image, info) == 1);
}

// Surface 1 has 256 resident images, but only two are still visible.
// A new text surface shares its atlas budget with the first surface.
static void atlas_pressure(void *parent, int wid) {
  IVSurface *owner = surfaces[@1];
  assert(owner->bound_images.count == 256);
  if (wid == 2) assert(ivr_attach(parent, 0, 0) == 2);
  else iv_remote_invalidate(1);
  IVSurface *requester = surfaces[@(wid)];
  int before = packets[wid], lost = mb_render_atlas_lost_bumps();
  glyphs = 68;
  n = 2;
  assert(iv_remote_tick(ivr_now()) == IV_LIMIT);
  assert(mb_render_atlas_lost_bumps() != lost && requester->pending && packets[wid] == before);
  assert(owner->bound_images.count == 2 && owner->bound_images[@2] && owner->bound_images[@259]);
  assert(failed == 2 && !image_failed);
  mb_render_atlas_reset();
  assert(iv_remote_tick(ivr_now()) == IV_OK && packets[wid] == before + 1);
  assert(received[wid].update_count == (wid == 1 ? 70 : 68) && !requester->pending);
  iv_remote_retire(&last[wid], IV_RELEASED);
  glyphs = 0;
  if (wid == 2) ivr_detach(2);
}

static void pictures(void *parent) {
  uint8_t blob[20] = "MBRAWPRE";
  blob[8] = blob[12] = 1;
  for (int i = 1; i <= 260; i++) assert(ivr_image_load(blob, sizeof(blob), 0) == i);
  await_image(260);
  assert(ivr_attach(parent, 0, 0) == 2);
  float row[IV_INSTANCE_FLOATS] = {[2]=10, [3]=10, [5]=4, [20]=1};
  double moves = 0;
  ivr_group_set(3, row, &moves, 1);
  scene[0][5] = 13;
  scene[0][12] = 3;
  scene[0][14] = 1;
  draw_images(1);
  assert(received[1].update_count == 1 && received[1].updates[0].id == 1);
  assert(packets[2] == 1 && !received[2].update_count);
  iv_remote_retire(&last[2], IV_RELEASED);
  ivr_group_drop(3);
  ivr_image_free(1);
  n = 0;
  assert(iv_remote_tick(ivr_now()) == IV_OK && packets[2] == 1);
  assert(received[1].updates[0].format == IV_DROP);
  iv_remote_retire(&last[1], IV_RELEASED);
  ivr_detach(2);
  for (int i = 0; i <= IV_MAX_UPDATES; i++) {
    memcpy(scene[i], row, sizeof(row));
    scene[i][20] = i + 2;
  }
  draw_images(IV_MAX_UPDATES);
  scene[1][20] = 259;
  uint64_t full_serial = last[1].serial;
  draw_images(2);
  assert(last[1].serial == full_serial + 2 && (received[1].flags & IV_FULL_RESOURCES));
  assert(surfaces[@1]->bound_images[@2] && surfaces[@1]->bound_images[@259]);
  // All 256 are pinned on the preceding frame. The refused frame itself
  // must refresh the working set before recovery can evict anything.
  draw_images(IV_MAX_UPDATES);
  atlas_pressure(parent, 1);
  assert(iv_remote_resize(1, 100, 100, 1) == IV_OK);
  draw_images(2);
  assert(received[1].update_count == 70);
  assert(iv_remote_restart(2) == IV_OK);
  glyphs = 68;
  draw_images(2);
  assert(received[1].update_count == 70 && !image_failed && failed == 2);
  glyphs = 0;
  mb_render_atlas_reset();
  draw_images(IV_MAX_UPDATES);
  draw_images(2);
  atlas_pressure(parent, 2);
  mb_render_atlas_reset();
  // A single draw larger than the atlas budget gets one retry, then stops.
  glyphs = 129;
  iv_remote_invalidate(1);
  assert(iv_remote_tick(ivr_now()) == IV_LIMIT && surfaces[@1]->pending && failed == 2);
  assert(iv_remote_tick(ivr_now()) == IV_LIMIT && !surfaces[@1]->pending && failed == 3);
  glyphs = 0;
  draw_images(2);
  n = IV_MAX_UPDATES + 1;
  iv_remote_invalidate(1);
  assert(iv_remote_tick(ivr_now()) == IV_LIMIT && image_failed == 1);
  for (int i = 2; i <= 260; i++) ivr_image_free(i);
  assert(!atomic_load(&decoded_bytes));
  glyphs = 0;
  draw_images(0);
  // Two 4 MiB images leave no room for the replay header.
  NSMutableData *large = [NSMutableData dataWithLength:16 + IV_MAX_BYTES / 2];
  uint8_t *raw = large.mutableBytes;
  memcpy(raw, "MBRAWPRE", 8);
  raw[9] = raw[13] = 4;
  for (int i = 0; i < 2; i++) {
    scene[i][20] = ivr_image_load(raw, (int)large.length, 0);
    await_image((int)scene[i][20]);
  }
  draw_images(1);
  assert(iv_remote_resize(1, 100, 100, 1) == IV_OK);
  n = 2;
  assert(iv_remote_tick(ivr_now()) == IV_LIMIT && image_failed == 2 && failed == 3);
  float first = scene[0][20];
  scene[0][20] = scene[1][20];
  draw_images(1);
  assert(surfaces[@1]->bound_images.count == 1 && !surfaces[@1]->bound_images[@((int)first)]);
  ivr_image_free((int)first);
  ivr_image_free((int)scene[0][20]);
  assert(!atomic_load(&decoded_bytes));

  // The image alone fits replay. The next frame's instances do not fit
  // alongside it, so encode must evict the unused image and retry.
  large = [NSMutableData dataWithLength:16 + 2048 * 1023 * 4];
  raw = large.mutableBytes;
  memcpy(raw, "MBRAWPRE", 8);
  raw[9] = 8;
  raw[12] = 255;
  raw[13] = 3;
  int huge = ivr_image_load(raw, (int)large.length, 0);
  await_image(huge);
  scene[0][20] = huge;
  draw_images(1);
  memset(scene, 0, sizeof(scene));
  assert(iv_remote_resize(1, 100, 100, 1) == IV_OK);
  draw_images(40);
  assert(!surfaces[@1]->bound_images.count && failed == 3 && image_failed == 2);
  ivr_image_free(huge);

  frame.backdrop = 77;
  scene[0][20] = frame.backdrop;
  assert(!pin_images(surfaces[@1], *scene, 1, YES).count);
  frame.backdrop = 0;
}

static void accessibility(void) {
  IVSurface *s = current = surfaces[@1];
  ax_children((__bridge void *)s);
  assert(ivr_ax_enabled());
  const char *tree = "T\0371\0370\nN\0370\037Root\037v\0370\0370\03780\03780\037\037\037\037\037\037\037\0370\0371\n"
                     "N\0371\037Button\037\0371\0371\03720\03720\037Old\037\037\037\037\037\037a\0371\037";
  ivr_ax_tree(tree, (int)strlen(tree));
  NSArray *roots = s->children;
  IVElement *e = s->elements[@1];
  assert(e && [e.accessibilityLabel isEqual:@"Old"]);
  const char *delta = "T\0370\0371\nN\0371\037Button\037s\0371\0371\03720\03720\037New\037V\037Help\0370\0373\0375\037ai\0371\037";
  ivr_ax_tree(delta, (int)strlen(delta));
  assert(s->children == roots && s->focus == e && [e.accessibilityLabel isEqual:@"New"]);
  assert([e.accessibilityValue isEqual:@3] && [e.accessibilityHelp isEqual:@"Help"] &&
         e.isAccessibilitySelected && [e.verbs isEqual:@"ai"]);
  ivr_ax_tree("T\0370\0371", 5);
  assert(s->children == roots && s->focus == e);
  assert([e accessibilityPerformPress]);
  s->ax_last_query_ms -= 11000;
  assert(ivr_ax_enabled() && ivr_ax_next());
  assert(!ivr_ax_enabled() && !s->elements && !s->children && !s->focus && !e.surface);
  s->pending = 0;
  ax_children((__bridge void *)s);
  assert(ivr_ax_enabled() && s->pending);
  current = nil;
}

int main(void) {
  @autoreleasepool {
    iv_remote_sink cfg = {sizeof(cfg), IV_WIRE_V1, NULL, notify, receive_packet};
    NSView *parent = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 100, 100)];
    assert(iv_remote_configure(&cfg, 1) == IV_OK);
    assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
    iv_remote_set_diagnostic(diagnostic, &failed);
    scanout();
    pressure();
    accessibility();
    pictures((__bridge void *)parent);
    iv_remote_set_diagnostic(NULL, NULL);
    ivr_detach(1);
    puts("delayed receipts, diagnostics, retained images, atlas and byte pressure, AX deltas and idle wake ok");
  }
}
