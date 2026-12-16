#import <AppKit/AppKit.h>
#import <ImageIO/ImageIO.h>
#include "iv_remote.h"
#include "../../host/remote/iv_layout.h"
#include "raw_premul.h"

extern void ivr_frame(int, double, double, double, double);
extern void ivr_pointer(int, int, double, double, int);
extern void ivr_wheel(int, double, double, double, double, int);
extern void ivr_key(int, int, int);
extern void ivr_text(int, int, const char *, int, int, int);
extern void ivr_outside(int, int, int);
extern void ivr_state(int);

@class IVElement;
@interface IVSurface : NSObject {
 @public
  int wid, clear, focused, pending, full;
  iv_host *host;
  double layout_w, layout_h;
  iv_bounds target_bounds;
  iv_gpu_lease slots[IV_SLOTS];
  BOOL discarded[IV_SLOTS];
  BOOL *dragRequest;
  BOOL lastDownDragged;
  void *view;
  NSMutableDictionary<NSNumber *, NSNumber *> *held;
  NSMutableDictionary<NSNumber *, NSArray<NSString *> *> *nodes;
  NSMutableDictionary<NSNumber *, IVElement *> *elements;
  NSMutableArray<NSString *> *actions;
  NSArray *children;
  id focus;
}
@end
@implementation IVSurface
@end

// iv_gpu_bind has 32 surface slots per device.
enum { MaxSurfaces = 32 };
static iv_remote_sink sink;
static uint64_t epoch, generation;
static NSMutableDictionary<NSNumber *, IVSurface *> *surfaces;
static IVSurface *current, *drawing;
static iv_frame frame;
static iv_result result;
static BOOL ticking, scheduled;
static double event_ms = -1;
static int modifiers;

double ivr_now(void) { return NSProcessInfo.processInfo.systemUptime * 1000; }
double ivr_wall(void) { return NSDate.date.timeIntervalSince1970 * 1000; }
double ivr_event_time(void) { return event_ms; }
int ivr_mods(void) { return modifiers; }
int ivr_current(void) { return current ? current->wid : 0; }
int ivr_window_state(int id) {
  IVSurface *s = surfaces[@(id)];
  return s ? 1 | (s->focused << 1) : 0;
}

static void schedule(IVSurface *s) {
  if (!s || !s->host) return;
  s->pending = 1;
  if (scheduled) return;
  for (unsigned i = 0; i < IV_SLOTS; i++) if (!s->slots[i].serial) {
    scheduled = YES;
    sink.wake(sink.context);
    return;
  }
}

void ivr_request_all(void) { for (IVSurface *s in surfaces.allValues) schedule(s); }
void ivr_request_here(void) { if (current) schedule(current); else ivr_request_all(); }
static void wake(void *unused) {
  dispatch_async(dispatch_get_main_queue(), ^{ ivr_request_all(); });
}
static void wake_now(void) { wake(NULL); }
void *ivr_wake_ptr(void) { return wake_now; }
void ivr_wake_after(double ms) {
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(fmin(fmax(ms, 0), 86400000) * NSEC_PER_MSEC)),
                 dispatch_get_main_queue(), ^{ ivr_request_all(); });
}

#include "accessibility.h"
#include "input.h"
#include "images.h"

iv_result iv_remote_configure(const iv_remote_sink *config, uint64_t start) {
  if (surfaces.count || ticking) return IV_NO_SPACE;
  if (!config || config->struct_size < sizeof(sink) || !config->packet || !config->wake || !start) return IV_INVALID;
  if (config->abi_version != IV_WIRE_V1) return IV_UNSUPPORTED;
  if (start < epoch) return IV_STALE;
  sink = *config;
  epoch = start;
  surfaces = [NSMutableDictionary new];
  iv_mac_frame_callback(wake, NULL);
  return IV_OK;
}

static iv_result rebind(IVSurface *s, uint64_t e) {
  iv_result rc = iv_host_bind(s->host, e, ++generation);
  if (rc == IV_OK) {
    memset(s->slots, 0, sizeof(s->slots));
    schedule(s);
  }
  return rc;
}

iv_result iv_remote_restart(uint64_t next) {
  if (!epoch || next <= epoch) return IV_STALE;
  if (ticking) return IV_NO_SPACE;
  for (IVSurface *s in surfaces.allValues) {
    iv_result rc = rebind(s, next);
    if (rc != IV_OK) return rc;
  }
  epoch = next;
  return IV_OK;
}

iv_result iv_remote_resize(int id, double w, double h, double scale) {
  return iv_remote_resize_with_target(id, w, h, scale, NULL);
}

iv_result iv_remote_resize_with_target(int id, double w, double h, double scale, const iv_bounds *target) {
  IVSurface *s = surfaces[@(id)];
  if (!s) return IV_STALE;
  if (ticking) return IV_NO_SPACE;
  iv_bounds b = {.width = w, .height = h, .scale = scale};
  if (!(b.width > 0 && b.height > 0 && b.scale > 0 && b.scale <= 16 &&
        (double)b.width * b.scale <= IV_MAX_SIDE && (double)b.height * b.scale <= IV_MAX_SIDE &&
        b.width <= 0x1p24 && b.height <= 0x1p24)) return IV_INVALID;
  if (target) {
    if (target->scale && target->scale != b.scale) return IV_INVALID;
    b = *target;
    b.scale = scale;
  }
  iv_extent e;
  iv_result rc = iv_layout_extent(&b, &e);
  if (rc != IV_OK) return rc;
  rc = rebind(s, epoch);
  if (rc != IV_OK) return rc;
  s->target_bounds = b;
  s->layout_w = target ? w : e.width;
  s->layout_h = target ? h : e.height;
  [(__bridge NSView *)s->view setFrameSize:NSMakeSize(w, h)];
  return IV_OK;
}

int ivr_attach(void *parent, int clear, int flags) {
  if (!surfaces || !parent || drawing || surfaces.count >= MaxSurfaces) return -1;
  int wid = 1;
  while (surfaces[@(wid)]) ++wid;
  IVSurface *s = [IVSurface new];
  s->wid = wid;
  s->clear = clear;
  s->held = [NSMutableDictionary new];
  if (iv_host_create(epoch, wid, ++generation, &s->host) != IV_OK) return -1;
  iv_mac_input input = {sizeof(input), IV_WIRE_V1, (__bridge void *)s, hit, event, text, focus,
                        ax_children, ax_focus, ax_hit};
  if (!load_images(s) || iv_mac_attach(parent, &input, flags, &s->view) != IV_OK) {
    iv_host_destroy(s->host);
    return -1;
  }
  NSView *v = (__bridge NSView *)s->view;
  s->target_bounds = (iv_bounds){.width = v.bounds.size.width, .height = v.bounds.size.height,
                                 .scale = v.window.backingScaleFactor ?: 1};
  iv_extent e;
  if (iv_layout_extent(&s->target_bounds, &e) == IV_OK) {
    s->layout_w = e.width;
    s->layout_h = e.height;
  }
  surfaces[@(wid)] = s;
  schedule(s);
  return wid;
}

void ivr_detach(int id) {
  IVSurface *s = surfaces[@(id)];
  if (!s) return;
  if (drawing == s) drawing = nil;
  if (s->focused) modifiers = 0;
  [surfaces removeObjectForKey:@(id)];
  iv_mac_detach(s->view);
  s->view = NULL;
  iv_host_destroy(s->host);
  s->host = NULL;
  if (!surfaces.count) scheduled = NO;
}

void *iv_remote_view(int id) {
  IVSurface *s = surfaces[@(id)];
  return s ? s->view : NULL;
}
void iv_remote_set_unhandled_key(int id, iv_mac_unhandled_key_fn callback) {
  iv_mac_set_unhandled_key(iv_remote_view(id), id, callback);
}

void iv_remote_flags(int id, int bits) { iv_mac_flags(iv_remote_view(id), bits); }

void iv_remote_invalidate(int id) { schedule(surfaces[@(id)]); }

uint64_t iv_remote_request(int id) {
  IVSurface *s = surfaces[@(id)];
  if (!s) return 0;
  uint64_t ticket = iv_host_request(s->host);
  schedule(s);
  return ticket;
}
void iv_remote_cancel(int id, uint64_t ticket) {
  IVSurface *s = surfaces[@(id)];
  if (s) iv_host_cancel(s->host, ticket);
}
uint64_t iv_remote_take(int id) {
  IVSurface *s = surfaces[@(id)];
  return s ? iv_host_take(s->host) : 0;
}
void iv_remote_presented(const iv_gpu_lease *l) {
  if (!l) return;
  IVSurface *s = surfaces[@(l->surface)];
  if (s && l->slot < IV_SLOTS && !s->discarded[l->slot]) iv_host_presented(s->host, l);
}
void iv_remote_retire(const iv_gpu_lease *l, int outcome) {
  if (!l || l->slot >= IV_SLOTS || outcome < IV_RELEASED || outcome > IV_CANCELED) return;
  IVSurface *s = surfaces[@(l->surface)];
  if (!s) return;
  iv_gpu_lease *slot = &s->slots[l->slot];
  if (!slot->serial || slot->epoch != l->epoch || slot->generation != l->generation || slot->serial != l->serial) return;
  if (outcome == IV_CANCELED && !s->discarded[l->slot]) {
    // No later delta built on a discarded packet may earn a receipt.
    for (unsigned i = 0; i < IV_SLOTS; i++)
      if (s->slots[i].serial > l->serial) s->discarded[i] = YES;
  } else if (s->discarded[l->slot]) outcome = IV_HIDDEN;
  iv_host_retire(s->host, l, outcome);
  slot->serial = 0;
  if (outcome == IV_CANCELED || s->pending) schedule(s);
}
void iv_remote_abort(int id) {
  if (drawing && drawing->wid == id) {
    iv_host_abort(drawing->host);
    drawing = nil;
  }
}

void ivr_dirty(double x, double y, double w, double h) {
  if (!drawing || drawing->full) return;
  if (w < 0 || frame.damage_count == IV_MAX_DAMAGE) {
    drawing->full = 1;
    frame.damage_count = 0;
    return;
  }
  x -= frame.origin_x;
  y -= frame.origin_y;
  double x0 = fmax(0, floor(x * frame.scale)), y0 = fmax(0, floor(y * frame.scale));
  double x1 = fmin(frame.width, ceil((x + w) * frame.scale)), y1 = fmin(frame.height, ceil((y + h) * frame.scale));
  if (x1 > x0 && y1 > y0)
    frame.damage[frame.damage_count++] = (iv_rect){x0, y0, x1 - x0, y1 - y0};
}

void ivr_present(const float *data, int count, double r, double g, double b) {
  IVSurface *s = drawing;
  if (!s || s != current) return;
  static uint8_t packet[IV_MAX_BYTES];
  size_t length;
  iv_gpu_lease lease;
  frame.instance_count = count;
  if (!s->clear) {
    frame.clear[0] = r;
    frame.clear[1] = g;
    frame.clear[2] = b;
    frame.clear[3] = 1;
  }
  size_t floats = (size_t)count * IV_INSTANCE_FLOATS;
  if (frame.origin_x || frame.origin_y)
    result = iv_layout_encode(s->host, &frame, data, floats, packet, sizeof(packet), &length, &lease);
  else
    result = iv_host_encode(s->host, &frame, data, floats, packet, sizeof(packet), &length, &lease);
  if (result != IV_OK) return;
  drawing = nil;
  s->slots[lease.slot] = lease;
  s->discarded[lease.slot] = NO;
  if (!sink.packet(sink.context, &lease, packet, length)) {
    iv_remote_retire(&lease, IV_CANCELED);
    result = IV_NO_SPACE;
  }
}

iv_result iv_remote_tick(double ms) {
  if (ticking || current) return IV_NO_SPACE;
  if (!surfaces || !isfinite(ms)) return IV_INVALID;
  ticking = YES;
  scheduled = NO;
  iv_result rc = IV_OK;
  for (IVSurface *s in surfaces.allValues) @autoreleasepool {
    if (!s->host || !s->pending) continue;
    unsigned slot = 0;
    while (slot < IV_SLOTS && s->slots[slot].serial) ++slot;
    if (slot == IV_SLOTS) continue;
    result = iv_host_begin(s->host, slot, &s->target_bounds, &frame);
    if (result == IV_OK) {
      current = drawing = s;
      s->full = s->pending = 0;
      ivr_frame(s->wid, s->layout_w, s->layout_h, frame.scale, ms);
      iv_remote_abort(s->wid);
      current = nil;
    }
    if (result != IV_OK) rc = result;
  }
  ticking = NO;
  return rc;
}
