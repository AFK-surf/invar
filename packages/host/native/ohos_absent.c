// What the HarmonyOS host does not have yet, answered as a host without it answers (Android's own "not here"): none, or
// not started, so the app goes on without it. One gained moves out of here to the file that has it.
#include <stdlib.h>
#include <string.h>
#include "linux.h"
#include "locale_parse.h"
#include "ohos.h"

// ---- pages and native views ----

int32_t mb_host_browser_caps(void) { return 0; }
int32_t mb_host_browser_cookies_for_url_supported(void) { return 0; }
int32_t mb_host_browser_delete_cookies(moonbit_string_t partition, int32_t persistent, moonbit_string_t json) {
  (void)partition, (void)persistent, (void)json;
  return 0;
}
void mb_host_browser_drop_partition(moonbit_string_t partition) { (void)partition; }
int32_t mb_host_browser_get_cookies(moonbit_string_t partition, int32_t persistent) {
  (void)partition, (void)persistent;
  return 0;
}
int32_t mb_host_browser_get_cookies_for_url(moonbit_string_t partition, int32_t persistent, moonbit_string_t url) {
  (void)partition, (void)persistent, (void)url;
  return 0;
}
moonbit_string_t mb_host_browser_login_back(int32_t id) { (void)id; return moonbit_make_string_raw(0); }
void mb_host_browser_login_end(int32_t id) { (void)id; }
int32_t mb_host_browser_login_open(int32_t id, moonbit_string_t url) { (void)id, (void)url; return 0; }
int32_t mb_host_browser_login_port(int32_t id) { (void)id; return 0; }
int32_t mb_host_browser_login_start(moonbit_string_t path, moonbit_string_t done) { (void)path, (void)done; return 0; }
void mb_host_browser_prewarm(moonbit_string_t partition, int32_t persistent) { (void)partition, (void)persistent; }
int32_t mb_host_browser_set_cookies(moonbit_string_t partition, int32_t persistent, moonbit_string_t json) {
  (void)partition, (void)persistent, (void)json;
  return 0;
}
int32_t mb_host_browser_set_cookies_async(moonbit_string_t partition, int32_t persistent, int32_t skip_existing,
                                          moonbit_string_t json) {
  (void)partition, (void)persistent, (void)skip_existing, (void)json;
  return 0;
}
void mb_host_set_browser_popup(mb_browser_popup_fn f) { (void)f; }
void mb_host_set_site_name(moonbit_string_t name) { (void)name; }
moonbit_bytes_t mb_host_view_site_body(int32_t id, int32_t req) {
  (void)id, (void)req;
  return moonbit_make_bytes(0, 0);
}
void mb_host_view_site_chunk(int32_t id, int32_t req, moonbit_bytes_t data) { (void)id, (void)req, (void)data; }
void mb_host_view_site_end(int32_t id, int32_t req, moonbit_string_t error) { (void)id, (void)req, (void)error; }
void mb_host_view_site_head(int32_t id, int32_t req, int32_t status, moonbit_string_t headers) {
  (void)id, (void)req, (void)status, (void)headers;
}
void mb_host_view_site_load(int32_t id, moonbit_string_t path) { (void)id, (void)path; }
moonbit_string_t mb_host_view_site_next(int32_t id) { (void)id; return moonbit_make_string_raw(0); }
moonbit_string_t mb_host_view_site_state(int32_t id) { (void)id; return moonbit_make_string_raw(0); }
int32_t mb_host_web_view_available(void) { return 0; }

// ---- video streams and players ----

int32_t mb_host_av1_here(void) { return 0; }
int32_t mb_host_h264_here(void) { return 0; }
int32_t mb_host_h265_here(void) { return 0; }
void mb_host_stream_audio(int32_t id, moonbit_bytes_t data) { (void)id, (void)data; }
int32_t mb_host_stream_audio_here(void) { return 0; }
double mb_host_stream_audio_played(int32_t id) { (void)id; return 0.0; }
double mb_host_stream_audio_queued(int32_t id) { (void)id; return 0.0; }
void mb_host_stream_audio_volume(int32_t id, double v) { (void)id, (void)v; }
double mb_host_stream_audio_wanted(int32_t id) { (void)id; return 0.0; }
void mb_host_stream_av1(int32_t id, moonbit_bytes_t av1c, int32_t w, int32_t h) {
  (void)id, (void)av1c, (void)w, (void)h;
}
void mb_host_stream_close(int32_t id) { (void)id; }
void mb_host_stream_codec(int32_t id, moonbit_string_t cmd, moonbit_bytes_t data) { (void)id, (void)cmd, (void)data; }
void mb_host_stream_direct(int32_t sid, double route, double after, int32_t what) {
  (void)sid, (void)route, (void)after, (void)what;
}
int32_t mb_host_stream_feeds(void) { return 0; }
void mb_host_stream_flush(int32_t id, int32_t drain) { (void)id, (void)drain; }
void mb_host_stream_frame(int32_t id, moonbit_bytes_t data, int32_t key, double ts) {
  (void)id, (void)data, (void)key, (void)ts;
}
int32_t mb_host_stream_frame_shown(int32_t id, moonbit_bytes_t data, int32_t key, double ts, int32_t show) {
  (void)id, (void)data, (void)key, (void)ts, (void)show;
  return 0;
}
void mb_host_stream_h264(int32_t id, moonbit_bytes_t avcc, int32_t w, int32_t h) {
  (void)id, (void)avcc, (void)w, (void)h;
}
void mb_host_stream_hevc(int32_t id, moonbit_bytes_t hvcc, int32_t w, int32_t h) {
  (void)id, (void)hvcc, (void)w, (void)h;
}
void mb_host_stream_jpeg(int32_t id, moonbit_bytes_t data, double ts) { (void)id, (void)data, (void)ts; }
int32_t mb_host_stream_layers(void) { return 0; }
moonbit_string_t mb_host_stream_next(int32_t id) { (void)id; return moonbit_make_string_raw(0); }
int32_t mb_host_stream_open(void) { return 0; }
int64_t mb_host_stream_pixels(int32_t id, int64_t px, double ts, int32_t turn, int32_t mirrored, double at) {
  (void)id, (void)px, (void)ts, (void)turn, (void)mirrored, (void)at;
  return 0;
}
void mb_host_stream_pointer(int32_t id, moonbit_bytes_t png, double w, double h, double hx, double hy) {
  (void)id, (void)png, (void)w, (void)h, (void)hx, (void)hy;
}
void mb_host_stream_pointer_at(int32_t id, double x, double y, int32_t shown) {
  (void)id, (void)x, (void)y, (void)shown;
}
void mb_host_stream_show(int32_t id, double ts) { (void)id, (void)ts; }
unsigned mb_stream_tex(int id) { (void)id; return 0; }
void mb_streams_lost(void) {}
void mb_streams_upload(void) {}

// ---- notices ----

void mb_host_hold_words(moonbit_string_t channel, moonbit_string_t title, moonbit_string_t body) {
  (void)channel, (void)title, (void)body;
}
void mb_host_notice_cancel(moonbit_string_t tag) { (void)tag; }
void mb_host_notice_show(moonbit_string_t channel, moonbit_string_t tag, moonbit_string_t title,
                         moonbit_string_t body, moonbit_string_t opens, int32_t silent) {
  (void)channel, (void)tag, (void)title, (void)body, (void)opens, (void)silent;
}
int32_t mb_host_notice_state(int32_t what) { (void)what; return 0; }
moonbit_string_t mb_host_notice_text(int32_t what) { (void)what; return moonbit_make_string_raw(0); }

// ---- the clipboard but for its words put on it ----

void mb_host_clip_end(int32_t id) { (void)id; }
moonbit_bytes_t mb_host_clip_file(int32_t id, int32_t i) { (void)id, (void)i; return moonbit_make_bytes(0, 0); }
moonbit_string_t mb_host_clip_file_name(int32_t id, int32_t i) { (void)id, (void)i; return moonbit_make_string_raw(0); }
int32_t mb_host_clip_files(int32_t id) { (void)id; return 0; }
moonbit_string_t mb_host_clip_folder(int32_t id, int32_t i) { (void)id, (void)i; return moonbit_make_string_raw(0); }
moonbit_string_t mb_host_clip_html(int32_t id) { (void)id; return moonbit_make_string_raw(0); }
int32_t mb_host_clip_picture(int32_t id) { (void)id; return 0; }
moonbit_bytes_t mb_host_clip_png(int32_t id) { (void)id; return moonbit_make_bytes(0, 0); }
int32_t mb_host_clip_read(void) { return 0; }
int32_t mb_host_clip_state(int32_t id) { (void)id; return 0; }
moonbit_string_t mb_host_clip_text(int32_t id) { (void)id; return moonbit_make_string_raw(0); }
int32_t mb_host_clipboard_files_supported(void) { return 0; }
int64_t mb_host_clipboard_gen(void) { return -1; }
void mb_host_clipboard_image(moonbit_bytes_t data) { (void)data; }
int32_t mb_host_clipboard_image_result(moonbit_bytes_t data) { (void)data; return 0; }
void mb_host_clipboard_secret(moonbit_string_t s, double clear_ms) { (void)s, (void)clear_ms; }
void mb_host_clipboard_secret_off(void) {}
int32_t mb_host_clipboard_secret_result(moonbit_string_t s, double clear_ms) { (void)s, (void)clear_ms; return 0; }

// ---- files, pictures and sharing ----

int32_t mb_host_gallery_access(void) { return 0; }
int32_t mb_host_gallery_answers(void) { return 0; }
void mb_host_gallery_ask(void) {}
int32_t mb_host_gallery_read(void) { return 0; }
void mb_host_gallery_read_end(int32_t id) { (void)id; }
moonbit_string_t mb_host_gallery_read_rows(int32_t id) { (void)id; return moonbit_make_string_raw(0); }
int32_t mb_host_gallery_read_state(int32_t id) { (void)id; return 0; }
void mb_host_install_package(moonbit_string_t name, moonbit_bytes_t data) { (void)name, (void)data; }
int32_t mb_host_install_package_append(int32_t handle, moonbit_bytes_t data) { (void)handle, (void)data; return 0; }
int32_t mb_host_install_package_begin(moonbit_string_t name) { (void)name; return 0; }
void mb_host_install_package_end(int32_t handle) { (void)handle; }
void mb_host_install_package_finish(int32_t handle) { (void)handle; }
int32_t mb_host_keep_append(int32_t id, moonbit_bytes_t data) { (void)id, (void)data; return 0; }
void mb_host_keep_awake(int32_t on) { (void)on; }
int32_t mb_host_keep_begin(moonbit_string_t name, moonbit_string_t mime, int32_t way) {
  (void)name, (void)mime, (void)way;
  return 0;
}
void mb_host_keep_end(int32_t id) { (void)id; }
void mb_host_keep_finish(int32_t id) { (void)id; }
int32_t mb_host_keep_state(int32_t id) { (void)id; return 0; }
moonbit_string_t mb_host_keep_where(int32_t id) { (void)id; return moonbit_make_string_raw(0); }
moonbit_bytes_t mb_host_pick_bytes(int32_t id, int32_t i) { (void)id, (void)i; return moonbit_make_bytes(0, 0); }
int32_t mb_host_pick_count(int32_t id) { (void)id; return 0; }
void mb_host_pick_end(int32_t id) { (void)id; }
moonbit_string_t mb_host_pick_info(int32_t id, int32_t i) { (void)id, (void)i; return moonbit_make_string_raw(0); }
moonbit_string_t mb_host_pick_name(int32_t id, int32_t i) { (void)id, (void)i; return moonbit_make_string_raw(0); }
int32_t mb_host_pick_photo(moonbit_string_t src) { (void)src; return 0; }
int32_t mb_host_pick_start(int32_t kind) { (void)kind; return 0; }
int32_t mb_host_pick_state(int32_t id) { (void)id; return 0; }
int mb_host_picked_read(int32_t file, int64_t start, int64_t end, uint8_t **out, size_t *out_len) {
  (void)file, (void)start, (void)end, (void)out, (void)out_len;
  return 0;
}
void mb_host_picked_release(int32_t file) { (void)file; }
int32_t mb_host_reveal_file(moonbit_string_t s, int32_t go) { (void)s, (void)go; return 0; }
int32_t mb_host_save_file(moonbit_string_t name, moonbit_bytes_t data) { (void)name, (void)data; return 0; }
int32_t mb_host_share(moonbit_string_t text, moonbit_string_t name, moonbit_string_t mime, moonbit_bytes_t data) {
  (void)text, (void)name, (void)mime, (void)data;
  return 0;
}
int32_t mb_host_share_append(int32_t handle, moonbit_bytes_t data) { (void)handle, (void)data; return 0; }
int32_t mb_host_share_begin(moonbit_string_t name, moonbit_string_t mime) { (void)name, (void)mime; return 0; }
void mb_host_share_end(int32_t handle) { (void)handle; }
int32_t mb_host_share_finish(int32_t handle) { (void)handle; return 0; }
moonbit_string_t mb_host_shared_in(void) { return moonbit_make_string_raw(0); }
moonbit_bytes_t mb_host_shared_in_file(int32_t i) { (void)i; return moonbit_make_bytes(0, 0); }

// ---- a desktop's windows ----

int32_t mb_host_display_capture(int32_t wid, int32_t layer_id, int32_t max_dim) {
  (void)wid, (void)layer_id, (void)max_dim;
  return 0;
}
int32_t mb_host_display_capture_at_cursor(int32_t layer_id, int32_t max_dim) {
  (void)layer_id, (void)max_dim;
  return 0;
}
double mb_host_display_corner_at(int k) { (void)k; return 0.0; }
int32_t mb_host_full_screen(void) { return 0; }
void mb_host_hotkey_clear(moonbit_string_t id) { (void)id; }
int32_t mb_host_hotkey_set(moonbit_string_t id, moonbit_string_t accel) { (void)id, (void)accel; return 0; }
void mb_host_menu_setup(moonbit_string_t json) { (void)json; }
int32_t mb_host_screen_full_bounds(int32_t wid, double *out4) { (void)wid, (void)out4; return 0; }
int32_t mb_host_screen_full_bounds_at_cursor(double *out4) { (void)out4; return 0; }
int32_t mb_host_screen_reader_on(void) { return 0; }
int32_t mb_host_screen_work_area(int32_t wid, double *out4) { (void)wid, (void)out4; return 0; }
int32_t mb_host_screen_work_area_at_cursor(double *out4) { (void)out4; return 0; }
void mb_host_set_cursor(int32_t kind) { (void)kind; }
void mb_host_set_dock_visible(int32_t visible) { (void)visible; }
void mb_host_set_full_screen(int32_t on) { (void)on; }
void mb_host_set_hide_to_tray(int32_t enabled) { (void)enabled; }
int32_t mb_host_set_window_backdrop(int32_t kind) { return kind <= 0 ? 1 : 0; }
int32_t mb_host_set_window_backdrop_appearance(int32_t code) { (void)code; return 0; }
int32_t mb_host_set_window_backdrop_opacity(double opacity) { (void)opacity; return 0; }
int32_t mb_host_set_window_backdrop_rect(double x, double y, double w, double h, double radius) {
  (void)x, (void)y, (void)w, (void)h, (void)radius;
  return 0;
}
void mb_host_set_window_close(int32_t (*f)(int32_t)) { (void)f; }
void mb_host_set_window_key(mb_window_key_fn f) { (void)f; }
void mb_host_set_window_zoom(double zoom) { (void)zoom; }
int32_t mb_host_start_file_drag(const uint8_t *paths_nul, int32_t paths_len, int32_t count, const uint8_t *icon_png,
                                int32_t icon_len) {
  (void)paths_nul, (void)paths_len, (void)count, (void)icon_png, (void)icon_len;
  return 0;
}
void mb_host_text_menu_own(moonbit_string_t words) { (void)words; }
moonbit_string_t mb_host_tray_place(void) { return moonbit_make_string_raw(0); }
int32_t mb_host_tray_update(const char *json, int64_t len) { (void)json, (void)len; return 0; }
void mb_host_window_act(int32_t what) { (void)what; }
int32_t mb_host_window_backdrop_supported(void) { return 0; }
void mb_host_window_buttons_down(double by, double ms) { (void)by, (void)ms; }
void mb_host_window_buttons_down_for(int32_t wid, double by, double ms) { (void)wid, (void)by, (void)ms; }
void mb_host_window_center(void) {}
double mb_host_window_corner(void) { return 0.0; }
double mb_host_window_corner_at(int k) { (void)k; return 0.0; }
void mb_host_window_drag(void) {}
int32_t mb_host_window_front(moonbit_string_t what) { (void)what; return 0; }
void mb_host_window_hide(void) {}
void mb_host_window_hold(void) {}
int32_t mb_host_window_inset(void) { return 0; }
int32_t mb_host_window_open(moonbit_string_t what) { (void)what; return 0; }
int32_t mb_host_window_opens(void) { return 0; }
int32_t mb_host_window_set_exclude_from_capture(int32_t wid, int32_t exclude) { (void)wid, (void)exclude; return 0; }
void mb_host_window_set_frame(int32_t wid, double x, double y, double w, double h) {
  (void)wid, (void)x, (void)y, (void)w, (void)h;
}
void mb_host_window_set_hit_rects(int32_t wid, const double *rects, int32_t count) {
  (void)wid, (void)rects, (void)count;
}
void mb_host_window_set_ignores_mouse(int32_t wid, int32_t ignores) { (void)wid, (void)ignores; }
void mb_host_window_set_level(int32_t wid, int32_t level) { (void)wid, (void)level; }
void mb_host_window_set_visible(int32_t wid, int32_t visible) { (void)wid, (void)visible; }
void mb_host_window_setup(double min_w, double min_h, double w, double h, int32_t inset) {
  (void)min_w, (void)min_h, (void)w, (void)h, (void)inset;
}
void mb_host_window_show(void) {}
void mb_host_window_snap(double x, double y, double w, double h) { (void)x, (void)y, (void)w, (void)h; }
int32_t mb_host_window_snap_state(void) { return 0; }
int32_t mb_host_window_zoomed(void) { return 0; }
int32_t mb_host_windows(int32_t op, int32_t wid, moonbit_string_t what) { (void)op, (void)wid, (void)what; return 0; }

// ---- sound and sensors ----

int32_t mb_host_gamepads(double *out) { (void)out; return 0; }
void mb_host_haptic(int32_t kind) { (void)kind; }
int32_t mb_host_mic_poll(double *out, int32_t max_len) { (void)out, (void)max_len; return 0; }
int32_t mb_host_mic_read_pcm(uint8_t *out, int32_t max_len) { (void)out, (void)max_len; return 0; }
int32_t mb_host_mic_start(int32_t bands) { (void)bands; return 0; }
void mb_host_mic_stop(void) {}
void mb_host_midi_close(int32_t handle) { (void)handle; }
char *mb_host_midi_inputs(void) { return strdup("[]"); }
int32_t mb_host_midi_open(const char *id) { (void)id; return 0; }
int32_t mb_host_midi_poll(double *out, int32_t max_len) { (void)out, (void)max_len; return 0; }
int32_t mb_host_midi_start(void) { return 0; }
void mb_host_midi_stop(void) {}
int32_t mb_host_tilt_poll(double *out, int32_t max_len) { (void)out, (void)max_len; return 0; }
int32_t mb_host_tilt_start(void) { return 0; }
void mb_host_tilt_stop(void) {}

// ---- sign-ins ----

int32_t mb_host_autofill_able(void) { return 0; }
int32_t mb_host_autofill_ask(moonbit_string_t host) { (void)host; return 0; }
void mb_host_autofill_end(void) {}
moonbit_string_t mb_host_autofill_take(void) { return moonbit_make_string_raw(0); }
void mb_host_close_tab(void) {}
int32_t mb_host_open_tab(moonbit_string_t url) { (void)url; return 0; }
int32_t mb_host_passkeys_able(void) { return 0; }
void mb_host_passkeys_end(int32_t id) { (void)id; }
int32_t mb_host_passkeys_get(moonbit_string_t ask) { (void)ask; return 0; }
moonbit_string_t mb_host_passkeys_out(int32_t id) { (void)id; return moonbit_make_string_raw(0); }
int32_t mb_host_passwords_able(void) { return 0; }
void mb_host_passwords_end(int32_t id) { (void)id; }
moonbit_string_t mb_host_passwords_out(int32_t id) { (void)id; return moonbit_make_string_raw(0); }
int32_t mb_host_passwords_run(moonbit_string_t args) { (void)args; return 0; }

// ---- updates ----

int32_t mb_host_app_version(void) { return 0; }
void mb_host_update_apply(moonbit_string_t said) { (void)said; }
void mb_host_update_fetch(moonbit_string_t url, moonbit_string_t sha256, double size, moonbit_string_t name,
                          int32_t now, moonbit_string_t delta) {
  (void)url, (void)sha256, (void)size, (void)name, (void)now, (void)delta;
}
void mb_host_update_mark_ready(void) {}
moonbit_string_t mb_host_update_state(void) { return moonbit_make_string_raw(0); }

// ---- the accessibility and the text menu ----

int32_t mb_host_a11y_on(void) { return 0; }
void mb_host_a11y_tree(moonbit_string_t s) { (void)s; }

// ---- measuring ----

int32_t mb_host_bench_mode(void) { return 0; }
void mb_host_frame_awaiting(int32_t awaiting, moonbit_string_t what) { (void)awaiting, (void)what; }
double mb_host_frame_late(void) { return 0.0; }
double mb_host_gpu_ms(void) { return -1.0; }
int32_t mb_host_gpu_sample(double *out) { (void)out; return 0; }
void mb_host_perf_line(moonbit_string_t line) { (void)line; }
int32_t mb_host_perf_open(int32_t go) { (void)go; return 0; }
moonbit_bytes_t mb_host_perf_read(void) { return moonbit_make_bytes(0, 0); }
double mb_host_perf_size(void) { return 0.0; }
int32_t mb_host_perf_state(void) { return -1; }
moonbit_string_t mb_host_perf_where(void) { return moonbit_make_string_raw(0); }
void mb_host_set_perf(int32_t on) { (void)on; }
int32_t mb_host_thermal_cause(void) { return 0; }
int32_t mb_host_thermal_throttled(void) { return 0; }
double mb_host_thread_run_delay_ms(void) { return -1.0; }
int mb_host_thread_rusage_n(double *out, int32_t cap) { (void)out, (void)cap; return 0; }

// ---- a PDF's pages and marks ----

moonbit_bytes_t mb_host_marks_png(int32_t id) { (void)id; return moonbit_make_bytes(0, 0); }
int32_t mb_host_marks_start(moonbit_bytes_t image, moonbit_string_t marks) { (void)image, (void)marks; return 0; }
int32_t mb_host_marks_state(int32_t id) { (void)id; return 0; }
void mb_host_pdf_close(int32_t doc) { (void)doc; }
int32_t mb_host_pdf_open(moonbit_bytes_t data) { (void)data; return 0; }
int32_t mb_host_pdf_page_load(int32_t doc, int32_t page, int32_t max_px) {
  (void)doc, (void)page, (void)max_px;
  return 0;
}
void mb_host_pdf_page_size(int32_t doc, int32_t page, double *out) { (void)doc, (void)page, (void)out; }
int32_t mb_host_pdf_pages(int32_t doc) { (void)doc; return 0; }
void mb_marks_tell(mb_outside_fn f) { (void)f; }

// ---- the rest ----

int32_t mb_host_auto_launch(void) { return 0; }
moonbit_string_t mb_host_charset_decode(moonbit_bytes_t data, moonbit_string_t charset) {
  (void)data, (void)charset;
  return moonbit_make_string_raw(0);
}
int32_t mb_host_charset_known(moonbit_string_t charset) { (void)charset; return 0; }
int32_t mb_host_copy_shown(void) { return 0; }
void mb_host_edit_can(int32_t can) { (void)can; }
double mb_host_ime_inset(void) { return 0.0; }
int32_t mb_host_increase_contrast(void) { return 0; }
int32_t mb_host_keyboard(void) { return 0; }
int32_t mb_host_locale_compare(const char *a, int64_t al, const char *b, int64_t bl, const char *locale, int64_t len) {
  (void)locale, (void)len;
  return mb_locale_bytes(a, (size_t)al, b, (size_t)bl);
}
int32_t mb_host_native_call(moonbit_string_t name, moonbit_string_t params) { (void)name, (void)params; return 0; }
void mb_host_native_end(int32_t id) { (void)id; }
int32_t mb_host_native_pointing(void) { return 0; }
moonbit_string_t mb_host_native_result(int32_t id) { (void)id; return moonbit_make_string_raw(0); }
int32_t mb_host_native_state(int32_t id) { (void)id; return 0; }
int32_t mb_host_nav_able(void) { return 0; }
int32_t mb_host_nav_bar(moonbit_string_t spec) { (void)spec; return 0; }
int32_t mb_host_non_mod_key_down_seq(void) { return 0; }
int32_t mb_host_non_mod_keys_held(void) { return 0; }
void mb_host_over_done(int32_t open_app) { (void)open_app; }
int32_t mb_host_own_clock(void) { return 0; }
int32_t mb_host_permission_open_settings(int32_t kind) { (void)kind; return 0; }
int32_t mb_host_permission_request(int32_t kind, moonbit_string_t target) { (void)kind, (void)target; return 0; }
int32_t mb_host_permission_status(int32_t kind, moonbit_string_t target) { (void)kind, (void)target; return 0; }
void mb_host_pointer_delta(double *out) { out[0] = out[1] = 0.0; }
void mb_host_pointer_lock(int32_t on) { (void)on; }
int32_t mb_host_pointer_locked(void) { return 0; }
int32_t mb_host_reduce_motion(void) { return 0; }
int32_t mb_host_reduce_transparency(void) { return 0; }
void mb_host_selected_text(moonbit_string_t text) { (void)text; }
int32_t mb_host_set_auto_launch(int32_t enabled) { (void)enabled; return 0; }
void mb_host_set_badge(int32_t n) { (void)n; }
void mb_host_set_before_quit(int32_t (*f)(void)) { (void)f; }
void mb_host_set_pinch(mb_pinch_fn f) { (void)f; }
void mb_host_set_sideways(int32_t on) { (void)on; }
void mb_host_set_system_bars_hidden(int32_t hidden) { (void)hidden; }
int32_t mb_host_set_turnable(int32_t on) { (void)on; return 0; }
int32_t mb_host_system_glass_supported(void) { return 0; }
double mb_host_system_idle_seconds(void) { return -1.0; }
void mb_host_system_tip(const char *text, int64_t len, double x, double y, double w, double h) {
  (void)text, (void)len, (void)x, (void)y, (void)w, (void)h;
}
void mb_host_view_close(int32_t id) { (void)id; }
void mb_host_view_control(int32_t id, int32_t op, double value) { (void)id, (void)op, (void)value; }
int32_t mb_host_view_info(int32_t id, double *out) { (void)id, (void)out; return 0; }
moonbit_bytes_t mb_host_view_luma(int32_t id, int32_t *out_dims) {
  (void)id, (void)out_dims;
  return moonbit_make_bytes(0, 0);
}
int32_t mb_host_view_open(int32_t kind, moonbit_string_t arg) { (void)kind, (void)arg; return 0; }
void mb_host_view_place(int32_t id, double x, double y, double w, double h, double cx0, double cy0, double cx1,
                        double cy1, double r0, double r1, double r2, double r3, int32_t shown) {
  (void)id, (void)x, (void)y, (void)w, (void)h, (void)cx0, (void)cy0, (void)cx1, (void)cy1, (void)r0, (void)r1, (void)r2, (void)r3, (void)shown;
}
void mb_host_view_read_answer(int32_t id, int32_t req, moonbit_bytes_t data, double total, int32_t more) {
  (void)id, (void)req, (void)data, (void)total, (void)more;
}
int32_t mb_host_view_read_next(int32_t id, double *out) { (void)id, (void)out; return 0; }
moonbit_bytes_t mb_host_view_still(int32_t id) { (void)id; return moonbit_make_bytes(0, 0); }
void mb_host_view_tell(int32_t id, int32_t what, moonbit_string_t text) { (void)id, (void)what, (void)text; }
moonbit_string_t mb_host_view_text(int32_t id, int32_t what) {
  (void)id, (void)what;
  return moonbit_make_string_raw(0);
}
int32_t mb_host_view_text_known(int32_t id, int32_t what) { (void)id, (void)what; return 0; }
double mb_host_word_at(moonbit_string_t text, int32_t off) { (void)text, (void)off; return -1.0; }
unsigned mb_player_tex(int vid) { (void)vid; return 0; }
void mb_players_lost(void) {}
void mb_players_upload(void) {}
int mb_view_is_player(int vid) { (void)vid; return 0; }
