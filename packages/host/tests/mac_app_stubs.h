// Minimal runtime and renderer/views stubs for linking mac_app.m without the Pion runtime or GPU swapchain:
// included right after it.
moonbit_string_t moonbit_make_string_raw(int32_t size) {
  int32_t n = size > 0 ? size : 0;
  uint32_t *hdr = calloc(1, 2 * sizeof(uint32_t) + (size_t)(n + 1) * sizeof(uint16_t));
  hdr[0] = (uint32_t)n;
  hdr[1] = 1u;
  return (moonbit_string_t)(hdr + 2);
}

moonbit_string_t moonbit_make_string(int32_t size, uint16_t value) {
  moonbit_string_t s = moonbit_make_string_raw(size);
  for (int32_t i = 0; i < size; i++) s[i] = value;
  return s;
}

moonbit_bytes_t moonbit_make_bytes(int32_t size, int value) {
  int32_t n = size > 0 ? size : 0;
  uint32_t *hdr = calloc(1, 2 * sizeof(uint32_t) + (size_t)(n + 1));
  hdr[0] = (uint32_t)n;
  hdr[1] = 1u;
  moonbit_bytes_t b = (moonbit_bytes_t)(hdr + 2);
  if (n > 0) memset(b, value, (size_t)n);
  return b;
}

void moonbit_incref(void *p) { (void)p; }
void moonbit_decref(void *p) { (void)p; }

moonbit_string_t mb_string_from_ns(NSString *s) {
  if (!s.length) return moonbit_make_string_raw(0);
  NSUInteger len = s.length;
  moonbit_string_t out = moonbit_make_string_raw((int32_t)len);
  [s getCharacters:out range:NSMakeRange(0, len)];
  return out;
}

NSString *mb_ns_from_string(moonbit_string_t s) {
  if (!s) return @"";
  int32_t len = Moonbit_array_length(s);
  return len > 0 ? [NSString stringWithCharacters:s length:(NSUInteger)len] : @"";
}

void mb_render_init(CAMetalLayer *layer) { (void)layer; }
void mb_render_use(int wid) { (void)wid; }
void mb_render_forget(int wid) { (void)wid; }
void mb_render_set_size(double w, double h, double scale) { (void)w, (void)h, (void)scale; }
void mb_render_present(const float *inst, int32_t count, double r, double g, double b) {
  (void)inst, (void)count, (void)r, (void)g, (void)b;
}
void mb_render_skip_hidden(void) {}
int mb_render_present_frame(const float *inst, int32_t count, double r, double g, double b, uint64_t receipt,
                            int spin_changed) {
  (void)inst, (void)count, (void)r, (void)g, (void)b, (void)receipt, (void)spin_changed;
  return 1;
}
void mb_render_set_presented_hook(mb_render_presented_fn fn) { (void)fn; }
void (*mb_stub_retry_hook)(int wid);
void mb_render_set_retry_hook(void (*fn)(int wid)) { mb_stub_retry_hook = fn; }
int32_t mb_render_spin_pixels(const float *inst, int32_t count, int32_t pw, int32_t ph, double scale, uint8_t *bgra) {
  (void)inst, (void)count, (void)pw, (void)ph, (void)scale, (void)bgra;
  return 0;
}
uint64_t mb_render_spin_atlas_epoch(void) { return 0; }
int32_t mb_render_spin_ready(const float *inst, int32_t count) {
  (void)inst, (void)count;
  return 1;
}
void mb_render_trim(void) {}
void mb_render_trim_window(void) {}
void mb_render_after_present(void (*cb)(void *), void *ctx) {
  if (!cb) return;
  dispatch_async(dispatch_get_main_queue(), ^{ cb(ctx); });
}
int mb_render_try_trim_window(void) {
  mb_render_trim_window();
  return 1;
}
int mb_render_gpu_unhealthy(void) { return 0; }
void mb_render_set_clear(int wid, int on) { (void)wid, (void)on; }
int mb_render_set_window_screen_p3(int wid, int screen_p3) { (void)wid, (void)screen_p3; return 0; }
int32_t mb_host_surface_gamut(void) { return 0; }
void mb_render_set_bands(double top, double bottom, uint32_t ground) { (void)top, (void)bottom, (void)ground; }
static int g_present_busy;
int mb_render_adaptive_settling_of(int wid) { (void)wid; return 0; }
int mb_render_present_busy_of(int wid) { (void)wid; return g_present_busy; }
int mb_render_adaptive_step(int wid) { (void)wid; return 0; }
void mb_render_frame_motion(int wid, double period_s, double top_hz, int follows, int paced, int fallback,
                            MBFrameLink link) {
  (void)wid, (void)period_s, (void)top_hz, (void)follows, (void)paced, (void)fallback, (void)link;
}
void mb_render_frame_end(int wid) { (void)wid; }
void mb_render_said_windows(int windows, int screens) { (void)windows, (void)screens; }
int mb_render_snapshot(const char *path) { (void)path; return 1; }
int32_t mb_host_layer_supported(void) { return 0; }
int32_t mb_render_layer_upload_bgra(int32_t layer_id, int32_t phys_w, int32_t phys_h, const uint8_t *bgra,
                                    int32_t row_bytes) {
  (void)layer_id, (void)phys_w, (void)phys_h, (void)bgra, (void)row_bytes;
  return 0;
}
BOOL mb_render_capture_surface(int32_t layer, IOSurfaceRef surface, int w, int h, BOOL mips, void (^done)(BOOL)) {
  (void)layer, (void)surface, (void)w, (void)h, (void)mips, (void)done;
  return NO;
}
void mb_render_set_layer_destroy_hook(void (*fn)(int32_t)) { (void)fn; }
void mb_text_set_scale(double scale) { (void)scale; }
void mb_text_window(mb_text_refusals *r) { (void)r; }
void mb_text_trim(void) {}
NSView *mb_views_root(CGRect frame) { return [[NSView alloc] initWithFrame:NSRectFromCGRect(frame)]; }
NSView *mb_views_root_of(int wid, CGRect frame) {
  (void)wid;
  return [[NSView alloc] initWithFrame:NSRectFromCGRect(frame)];
}
void mb_views_use(int wid) { (void)wid; }
void mb_views_forget(int wid) { (void)wid; }
int mb_views_pass_through(double x, double y) { (void)x, (void)y; return 0; }
int mb_views_point_in_page(double x, double y) { (void)x, (void)y; return 0; }
int mb_views_page_tracking(id ta) { (void)ta; return 0; }
int mb_views_owns_view(id view) { (void)view; return 0; }
void mb_views_sync_hover(double x, double y, id event) { (void)x, (void)y, (void)event; }
void mb_views_clear_hover(id event) { (void)event; }
void mb_views_note_input(int wid, id event) { (void)wid, (void)event; }
void mb_views_set_window_visible(int wid, int visible) { (void)wid, (void)visible; }
void mb_views_set_app_hidden(int hidden) { (void)hidden; }
const char *mb_views_touch_at(double x, double y, double *slop) { (void)x, (void)y, (void)slop; return NULL; }
void mb_views_snap_all(void) {}
int mb_views_snapping(void) { return 0; }
int mb_views_count(void) { return 0; }
int mb_views_said_count(int32_t wid) { return (void)wid, 0; }
MBViewsFrame mb_views_frame_begin(int wid) { return (MBViewsFrame){.active = 1, .wid = wid, .present_attempted = 0}; }
int mb_views_tx_dirty(int wid) { return (void)wid, 0; }
void mb_views_on_present(int wid, int presented) { (void)wid, (void)presented; }
void mb_views_frame_end(MBViewsFrame outer) { (void)outer; }
