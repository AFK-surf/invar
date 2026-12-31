// Linux host: a GTK 4 window (Wayland or X11, as GTK finds the session) whose canvas is a GtkGLArea the app draws in
// with OpenGL ES 3 (linux_render.c), over the native views (linux_views.c: web pages, shown through it); frames from GTK's frame clock, asked for only while the app has something to
// draw; input from the area's events, and the input method (IBus, Fcitx: GTK's) through a GtkIMContext while a field
// has the focus. The window keeps the system's title bar (GTK's own on GNOME's Wayland, the window manager's where it
// draws them): none of its buttons in the app's top row. A program that is an app (INVAR_APP_ID) runs once for its
// person, put away to its icon among the desktop's as its window closes (linux_life.h).
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <sys/resource.h>
#include <sys/stat.h>
#include <dlfcn.h>
#include <epoxy/gl.h>
#include <gtk/gtk.h>
#ifdef GDK_WINDOWING_X11
#include <gdk/x11/gdkx.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "linux.h"
#include "invar_env.h"
#include "linux_spawn_env.h"  // the software-rendering fallback: whether on it, and what a spawned program gets
#include "wake_slots.h"  // each window's wake its own (@hostapi.wake_after)
#include "role_size.h"
#include "window_place.h"
#include "start_marks.h"  // INVAR_START_MARKS: a start's stages said (on mb_now_ms's clock)
#include "linux_launch.h"
#include "locale_parse.h"
#include "scroll_phase.h"
#include "linux_frame_math.h"
#include "linux_wayland_layer.h"
#include "non_mod_keys.h"
#include "late_event.h"  // an event of a window that has closed: dropped; a window's key
#include "url_parts.h"  // what the log says of an address (mb_url_said)
#include "frame_pace.h"
#include "post.h"
#include "term.h"
#include "app_calls.h"  // the app's own calls
#include "done_watch.h"
#include "keep_stage.h"  // a keep's part file, made exclusively
#include "pointer_kinds.h"  // what pointing devices the machine has, judged as Chromium does
#include "hit_rects.h"
#include "linux_display_watch.h"
#include "linux_page_keys.h"
static void lx_pointer_kinds_reread(void);

mb_callbacks mb_cb;

// Back (host_native.pion `set_back`): a mouse's back button and Alt+Left, while the app takes it.
static mb_back_fn back_cb;
static int go_back(void);

// each window's wake (@hostapi.wake_after, mb_now_ms()'s clock), and the run's own where no window is in place
static MBWakeSlots wakes;  // (none asked as made: zero, wake_slots.h)
_Static_assert(MB_WINS <= MB_WAKE_SLOTS, "each window its own wake: MB_WAKE_SLOTS at least MB_WINS");
static double building_for = -1.0;  // mb_now_ms() of the frame currently building, or -1

// ---- the windows of one run (@hostapi.windows_in_process: mb_host_windows) ----
// Each window the app opens beside its first is a window of this run: its own GtkWindow, its canvas (drawn with the
// first canvas's GL context, into pictures of its own: canvas_snapshot), its native views' GtkFixed (linux_views.c: a
// view is the window's it is placed in), its input method, its events; drawn by the same program, the same context,
// atlases, pictures, streams and players. The window drawn or handing input now is put in place for it (win_use: `ws`,
// and the renderer's frame kept, linux_render.c mb_render_use) and the first put back after: what the app asks of the
// window then (its size, its scale, a frame, its input method, a drag) is that window's, and the app is told which it
// is (mb_host_windows' 4). Closed by the person, the app is told (an outside event, MB_OUTSIDE_WINDOW) and the run goes
// on; the first put away (hidden), the windows beside it stay, their context kept for the first's again (canvas_context).
typedef struct WinSlot {
  // the window, its canvas, the native views' GtkFixed under it (NULL win: no window of that number)
  GtkWidget *win, *area, *under;
  GtkIMContext *im;
  GtkEventController *keys;
  int want_frame;
  int oom_retry;  // its last frame ran out of GPU memory: asked again by linux_oom_retry_cb
  int ad_stepping;
  guint tick_id;
  int in_snapshot;
  int defer_hide;
  guint defer_hide_id;
  int defer_remap;
  guint defer_remap_id;
  double scale;
  int fb_pw, fb_ph;         // the area's framebuffer in pixels, as GTK last sized it
  double frame_w, frame_h;  // the last frame's size in points
  int ime_active;
  int32_t ime_field_session;
  int ime_focus_recovery_pending;
  guint space_keycode;  // Match release by physical key even if modifiers changed its symbol.
  // Hardware keycode -> exact framework key code dispatched to mb_cb.key on key-pressed (paired for MB_OUTSIDE_KEY_UP).
  MBLinuxHeldKeys held_keys;
  MBNonModKeys phys_non_mod_keys;
  int ime_action;       // the kind of field taking the keys (hostapi ime_action_*, linux_device.h mb_host_ime_action)
  int key_catching;     // a key catcher's focus in this window (linux_device.h mb_host_key_catch)
  int key_physical;     // …which asks for the keys as the keyboard has them (linux_key_physical.h), those told down
  MBNonModKeys phys_told;
  double caret[4];  // x, y, w, h in points, from set_ime
  char *ime_words;  // the field's words (UTF-8) and its selection's ends in them, for the input method
  int ime_sel_a, ime_sel_b;
  int marked_len;
  int ime_resetting;
  int right_down, left_down, middle_down;  // whether the right (left, middle) button is down
  // the last press, for a move of the window it starts (mb_host_window_drag), in the surface's coordinates
  GdkDevice *press_device;
  double press_x, press_y;
  guint32 press_time;
  int press_button;
  // the last valid pointer position in the surface's coordinates, as a fallback for events without coordinates
  double ptr_x, ptr_y;
  int ptr_valid;
  // the last press that moved the window: when and where, for the second of a double click there
  guint32 drag_time;
  double drag_x, drag_y;
  // what the app opened it as (mb_host_windows' 1, its spec; the first's, window_setup): its role (its size kept under
  // it as it closes), when it opened, its least size (points) and whether its top row is the app's (an inset window)
  MbRoleSize size_role;
#ifdef GDK_WINDOWING_X11
  int normal_scale, shadow_w, shadow_h, pending_w, pending_h;
#endif
  int place_has_pos;
  int place_fw, place_fh;  // its outer frame's size as last seen normal (X11, logical): kept with its place
  int place_pos_pending;
  int place_x, place_y;
  int primary_w, primary_h;
  int primary_maximized;
  int primary_maximize_pending;
  int opened;
  double min_w, min_h;
  int inset;
  int panel;
  int borderless;
  int desired_level;
  int level_requested;
  int no_activate;
  int ignores_mouse;
  MbHitRects hit_rects;
  int back_on;
  // Pending window frame in logical points (one-shot: cleared once applied to a mapped X11 surface
  // so subsequent hide/show cycles never overwrite user drags or resizes).
  int frame_pending;
  int frame_has_coords;
  int frame_move_only;  // the place chosen for it (window_place.h), not the app's: moved, never sized
  MbPlaceRect place_work;  // the work area it was placed in (role_place_on): its frame checked against it once mapped
  int place_check;
  guint place_check_id;  // its check's timer (linux_place_verify), removed where the app places it itself
  int layer_blur_sent;
  double frame_x, frame_y, frame_req_w, frame_req_h;
  // mb_now_ms() of this window's next paced frame (-1: none)
  double paced_at;
  // the system's own hover tip over its canvas (@hostapi.system_tip): its words (UTF-8, NULL none) and its box in the
  // canvas's points (x, y, w, h), what GTK's query-tooltip is answered with (on_query_tip)
  char *tip_text;
  double tip_box[4];
  // what its frames asked for glyphs refused (mb_text_window)
  mb_text_refusals refusals;
  // which opening of this slot it is (win_key): each window opened beside the first takes the next of win_gen_next,
  // kept past its closing (win_closed), so a handler or a callback of a window that has closed never meets the window
  // opened after it in the same slot; the first's 0, it opens once
  unsigned gen;
  int closing;
  int close_tell_pending;
  unsigned close_tell_gen;
} WinSlot;
static WinSlot win_slots[MB_WINS] = {{.scale = 1, .paced_at = -1.0}};
static WinSlot *ws = &win_slots[0];
static int win_active;  // the window in place (0, the first, between frames and input)
static int go_back(void) {
  if (!back_cb || !ws || !ws->back_on) return 0;
  back_cb(win_active, 2, 0, 1, 0);
  return 1;
}
static int win_of_area(GtkWidget *a) {
  for (int k = 0; k < MB_WINS; k++)
    if (a && win_slots[k].area == a) return k;
  return -1;
}
// Window `wid` put in place: its slot and its frame's drawing.
static void win_use(int wid) {
  if (wid == win_active || wid < 0 || wid >= MB_WINS || (wid > 0 && !win_slots[wid].win)) return;
  win_active = wid;
  ws = &win_slots[wid];
  mb_render_use(wid);
}
// The window in place before put back (the first where it has closed meanwhile).
static void win_put_back(int wid) {
  if (wid > 0 && !win_slots[wid].win) wid = 0;
  win_use(wid);
}
// A window's key (mb_win_key, late_event.h): its number and which opening of its slot it is, what every handler of its
// widgets and every callback for it is given as its data, never its number alone. The window it names now: its number
// where that slot is open with the same opening, else -1 (closed, or another window opened since in its slot).
_Static_assert(MB_WINS <= (1 << MB_WIN_KEY_WID_BITS), "a window's number fits its key");
static unsigned win_gen_next = 1;
static unsigned win_close_gen_next = 1;
static gpointer win_key(int wid) {
  return GINT_TO_POINTER(mb_win_key(wid, wid >= 0 && wid < MB_WINS ? win_slots[wid].gen : 0));
}
static int win_of_key(gpointer data) {
  int wid = mb_win_key_wid(GPOINTER_TO_INT(data));
  int open = wid < MB_WINS && win_slots[wid].win != NULL && win_slots[wid].gen == mb_win_key_gen(GPOINTER_TO_INT(data));
  return mb_event_window(wid, open);
}
// The one way in for what a window's handler or callback hands the app (its data: the window's key): that window put in
// place, the one before given back to put back; -1 where it has closed or its slot is another's now: the handler hands
// the app nothing, never as the first window's nor as the one opened after it (late_event.h). No static check holds a
// new handler to it: review does.
static int win_in(gpointer data) {
  int wid = win_of_key(data);
  if (wid < 0) return -1;
  int back = win_active;
  win_use(wid);
  return back;
}
static int context_asked, context_new;  // the canvas's context asked anew, and made so (mb_host_drive 10, 11)
static const char *script;
static const char *shot_dir;
// the window as the app asks for it (@hostapi.window_setup)
static double setup_w, setup_h, setup_min_w, setup_min_h;
static int frames_drawn;
static mb_outside_fn outside_cb;  // who is told as what the host does for the app is done (mb_host_set_outside)
static void (*state_cb)(int32_t);  // the app in front or not (@hostapi.set_app_state)
// an inset window (@hostapi.window_setup's inset): no title bar of the system's, the app's top row is it
static int setup_inset;

double mb_now_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}

static moonbit_string_t mstr(const char *s) {
  glong n = 0;
  gunichar2 *u = s ? g_utf8_to_utf16(s, -1, NULL, &n, NULL) : NULL;
  moonbit_string_t out = moonbit_make_string_raw(u ? (int32_t)n : 0);
  if (u && n) memcpy(out, u, (size_t)n * 2);
  g_free(u);
  return out;
}

// MoonBit's words as UTF-8 appended to `o`, every one of them (a U+0000 too; a lone surrogate as U+FFFD)
static void utf8_append(GString *o, moonbit_string_t s) {
  int32_t n = Moonbit_array_length(s);
  for (int32_t i = 0; i < n; i++) {
    gunichar c = s[i];
    if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000)
      c = 0x10000 + ((c - 0xD800) << 10) + (s[++i] - 0xDC00);
    else if (c >= 0xD800 && c < 0xE000)
      c = 0xFFFD;
    g_string_append_unichar(o, c);
  }
}

// MoonBit's words as UTF-8 (a lone surrogate as U+FFFD)
static char *utf8(moonbit_string_t s) {
  GString *o = g_string_sized_new((gsize)Moonbit_array_length(s) * 3 + 1);
  utf8_append(o, s);
  return g_string_free(o, FALSE);
}

static void send_text(int kind, const char *s, int a, int b) { mb_cb.text(win_active, kind, mstr(s), a, b); }

static void run_script_step(int step);
double mb_host_mem_bytes(void);

// ---- frames: GTK's frame clock ticks while one is wanted, and each tick has the area drawn ----

static void canvas_queue_render(GtkWidget *w);
static void schedule_all(void);
int mb_linux_stream_tick(int *wake_out);

// (each window's frame clock its own: data, the window's number)
// (the streams ticked once a frame time: windows whose clocks tick at the same time take the answer of the first, so
// none stops ticking while the streams still want ticks)
static gint64 last_stream_tick_ft;
static int last_stream_more;
static gboolean on_tick(GtkWidget *w, GdkFrameClock *clock, gpointer data) {
  (void)w;
  // (a clock of a window that has closed, or of one before it in its slot: stopped)
  int wid = win_of_key(data);
  if (wid < 0) return G_SOURCE_REMOVE;
  WinSlot *o = &win_slots[wid];
  if (wid > 0 && (!o->win || o->defer_hide || !gtk_widget_get_visible(o->win))) {
    o->want_frame = 0;
    o->tick_id = 0;
    return G_SOURCE_REMOVE;
  }
  gint64 ft = clock ? gdk_frame_clock_get_frame_time(clock) : 0;
  int stream_more = 0;
  if (!ft || ft != last_stream_tick_ft) {
    last_stream_tick_ft = ft;
    int stream_wake = 0;
    stream_more = mb_linux_stream_tick(&stream_wake);
    last_stream_more = stream_more;
    if (stream_wake) schedule_all();
  } else {
    stream_more = last_stream_more;
  }
  if (o->want_frame) {
    canvas_queue_render(o->area);
    return G_SOURCE_CONTINUE;
  }
  if (stream_more) return G_SOURCE_CONTINUE;
  o->tick_id = 0;
  return G_SOURCE_REMOVE;
}

// The window held out of sight as it opens (@hostapi.window_hold, said before mb_host_run): realized, not shown (its
// canvas's context made, nothing of it on the screen), its frames drawn meanwhile into the canvas's picture at the size
// it is to have (held_w × held_h points: held_frame, as each is asked), till the app shows it (mb_host_window_show): then it is presented
// as that frame ends, its first picture on the screen the app's page drawn (at its size as laid out: drawn again in the
// snapshot where that is another), not its ground for the page's first moments.
static int window_held, window_shown, window_to_show;
static int window_hidden = 0;  // (also said in linux_life.h, whose bring_back clears it)
typedef int32_t (*mb_window_close_fn)(int32_t wid);
static mb_window_close_fn window_close_cb = NULL;
static int dark_pending = -1;
static int held_w, held_h;
static guint held_source;
static gboolean held_frame(gpointer data);
static void primary_place_apply_maximize(void);
// (a frame asked of the first window while it is held: no frame clock ticks for a window not shown, so it is drawn by
// a timer of its own, once however often it was asked, as a shown window's clock would draw it: the first at once, the
// rest a display's refresh apart (the first monitor's, else 60 a second). Drawn as the loop was next idle, a held window
// drew a frame a millisecond while it waited for its first page, and what moved then (a scripted run's steps, taken by
// these frames) went by no display's frames)
static gint64 held_drawn_us = -1;
static double held_refresh_hz(void) {
  GdkDisplay *d = gdk_display_get_default();
  GListModel *ms = d ? gdk_display_get_monitors(d) : NULL;
  GdkMonitor *m = ms && g_list_model_get_n_items(ms) ? g_list_model_get_item(ms, 0) : NULL;
  int mhz = m ? gdk_monitor_get_refresh_rate(m) : 0;
  if (m) g_object_unref(m);
  // (a rate under 10 a second, as a virtual display may say, taken for none)
  return mhz >= 10000 ? mhz / 1000.0 : 60.0;
}
static void held_tick(void) {
  if (!window_held || window_shown || held_source) return;
  gint64 now = g_get_monotonic_time();
  gint64 due = held_drawn_us < 0 ? now : held_drawn_us + (gint64)(1e6 / held_refresh_hz());
  if (due <= now) {
    held_source = g_idle_add(held_frame, NULL);
  } else {
    held_source = g_timeout_add_full(G_PRIORITY_DEFAULT, (guint)((due - now + 999) / 1000), held_frame, NULL, NULL);
  }
}

// A frame of the window in place asked for.
static void schedule(void) {
  ws->want_frame = 1;
  if (!ws->tick_id && ws->area)
    ws->tick_id = gtk_widget_add_tick_callback(ws->area, on_tick, win_key(win_active), NULL);
  if (win_active == 0) held_tick();
}

// A frame of every window of the run asked for (what changed may be any's: each draws only what changed of its own).
static void schedule_all(void) {
  int back = win_active;
  for (int k = 0; k < MB_WINS; k++)
    if (win_slots[k].win && (k == 0 || (!win_slots[k].defer_hide && gtk_widget_get_visible(win_slots[k].win)))) {
      win_use(k);
      schedule();
    }
  win_put_back(back);
}

// asked for from any thread (an image decoded, a message posted): its frame on the main thread
static gint waking;
static gint posting;  // a told of what was posted asked of the main loop, not yet run (mb_post_wake)
static void update_commit_health_once(void);
// A frame being built (on_render's, away_frame's): an away frame asked meanwhile (a nested main loop's: a system
// dialog the frame opened) is built once that frame is done (away_owed), never inside it.
static int building;
static int away_owed;
static void away_frame_soon(void);
static gboolean wake_idle(gpointer data) {
  (void)data;
  g_atomic_int_set(&waking, 0);
  schedule_all();
  // (come from outside: built while no window is on the screen too, away_frame)
  away_frame_soon();
  if (window_hidden) update_commit_health_once();
  return G_SOURCE_REMOVE;
}

void mb_app_wake(void) {
  if (g_atomic_int_compare_and_exchange(&waking, 0, 1)) g_idle_add_full(G_PRIORITY_HIGH_IDLE, wake_idle, NULL, NULL);
}

// A message posted from outside the frames (post.h), on whatever thread: the app told on the main loop, between frames
// (MB_OUTSIDE_POSTED, ui's messages_between), as the Mac's host tells it (mac_app.m): it takes what changes only
// signals then and asks for a frame only where something is left for one. Never taken as a frame begins: there the
// frame has read what it does again before what came is taken, and a change only the window's tree reads went unseen
// till something else built the frame whole (the web and Linux, 2026-11-11).
static gboolean posted_idle(gpointer data) {
  (void)data;
  g_atomic_int_set(&posting, 0);
  // (a frame asked for in the telling, where something is left for one: built while no window is on the screen too,
  // away_frame; one the first window had asked of itself before is not, as win_app.c's told_between)
  WinSlot *o = &win_slots[0];
  int was = o->want_frame;
  o->want_frame = 0;
  if (outside_cb) outside_cb(MB_OUTSIDE_POSTED, 0, 0);
  else mb_app_wake();
  if (o->want_frame) away_frame_soon();
  o->want_frame |= was;
  return G_SOURCE_REMOVE;
}

static void mb_post_wake(void) {
  if (g_atomic_int_compare_and_exchange(&posting, 0, 1)) g_idle_add_full(G_PRIORITY_HIGH_IDLE, posted_idle, NULL, NULL);
}

double mb_app_scale(void) { return ws->scale; }

void *mb_app_under(void) { return ws->under; }
void *mb_app_under_of(int wid) { return wid >= 0 && wid < MB_WINS ? win_slots[wid].under : NULL; }
int mb_app_wid(void) { return win_active; }

// the app's widgets for the system's accessibility (@hostapi.a11y_on, a11y_tree): accessibles under the canvas
#include "linux_a11y.h"

// The canvas: a GtkGLArea that holds no press where a native view shows (linux_views.c): the view under it has it.
// Drawn at the window's own scale, a fractional one too (GNOME's 125%, 150%, at which GTK draws the window:
// gdk_surface_get_scale): GtkGLArea makes its picture at the whole scale above that (2 for 1.25), which GTK then
// shrinks as it draws the window, softer than the rest of it and over twice the pixels. So the area's GL context is
// kept, but its picture is the canvas's own: a texture of the surface's scale drawn into through a framebuffer of its
// own (on_render), handed to GTK as a GdkGLTexture, which it draws pixel for pixel; upside down as GL draws, flipped
// back as GtkGLArea does. A texture GTK still holds is not drawn into; the last one drawn is drawn again when the
// window is drawn for something else.
typedef struct {
  GLuint id;
  int w, h;
  int held;     // GTK has it (its GdkTexture not released yet)
  GLsync sync;  // the fence GTK waited on for it, let go as it is drawn into again
} CanvasTex;

typedef struct {
  GtkGLArea parent;
  GLuint fbo;
  GPtrArray *texs;    // CanvasTex, made as needed, kept for drawing into again
  GdkTexture *last;   // the picture drawn last
  int needs_render;   // a frame asked for (canvas_queue_render), or none drawn yet
} Canvas;
typedef struct {
  GtkGLAreaClass parent;
} CanvasClass;
G_DEFINE_TYPE_WITH_CODE(Canvas, canvas, GTK_TYPE_GL_AREA,
                        G_IMPLEMENT_INTERFACE(GTK_TYPE_ACCESSIBLE, canvas_accessible_init))

static gboolean on_render(GtkGLArea *a, GdkGLContext *c, gpointer data);
static void canvas_resized(int pw, int ph);

static gboolean canvas_contains(GtkWidget *w, double x, double y) {
  return !mb_views_pass_through(x, y) && GTK_WIDGET_CLASS(canvas_parent_class)->contains(w, x, y);
}

// a frame of the canvas asked for: drawn as GTK next draws the window
static void canvas_queue_render(GtkWidget *w) {
  ((Canvas *)w)->needs_render = 1;
  gtk_widget_queue_draw(w);
}

static void canvas_tex_released(gpointer data) { ((CanvasTex *)data)->held = 0; }

// the window's scale now, fractional ones too
static double canvas_scale(GtkWidget *w) {
  GtkNative *n = gtk_widget_get_native(w);
  GdkSurface *s = n ? gtk_native_get_surface(n) : NULL;
  double k = s ? gdk_surface_get_scale(s) : 0;
  return k > 0 ? k : gtk_widget_get_scale_factor(w);
}

// The size the frame being drawn is drawn at (points), the area's as GTK lays it out, or the window's as it is to be
// while it is held out of sight (held_frame: not laid out yet)
static int draw_lw, draw_lh;

// A frame of canvas `w` drawn (its window in place) at lw × lh points, k pixels a point, into a texture of its own:
// the picture GTK is handed (c->last). 0 where it could not be.
static int canvas_draw(GtkWidget *w, int lw, int lh, double k) {
  Canvas *c = (Canvas *)w;
  GdkGLContext *ctx = gtk_gl_area_get_context(GTK_GL_AREA(w));
  int pw = (int)lround(lw * k), ph = (int)lround(lh * k);
  gtk_gl_area_make_current(GTK_GL_AREA(w));
  CanvasTex *t = NULL;
  for (guint i = 0; i < c->texs->len && !t; i++) {
    CanvasTex *u = g_ptr_array_index(c->texs, i);
    if (!u->held) t = u;
  }
  if (!t) {
    t = g_new0(CanvasTex, 1);
    glGenTextures(1, &t->id);
    g_ptr_array_add(c->texs, t);
  }
  if (t->sync) glDeleteSync(t->sync), t->sync = NULL;
  glBindTexture(GL_TEXTURE_2D, t->id);
  if (t->w != pw || t->h != ph) {
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, pw, ph, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    t->w = pw, t->h = ph;
  }
  if (!c->fbo) glGenFramebuffers(1, &c->fbo);
  glBindFramebuffer(GL_FRAMEBUFFER, c->fbo);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->id, 0);
  if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
    fprintf(stderr, "invar: the canvas's framebuffer is not complete (%dx%d)\n", pw, ph);
    return 0;
  }
  canvas_resized(pw, ph);
  c->needs_render = 0;
  draw_lw = lw, draw_lh = lh;
  int drawn = on_render(GTK_GL_AREA(w), ctx, NULL);
  glBindFramebuffer(GL_FRAMEBUFFER, c->fbo);
  // This FBO targets a free texture, not the one in GTK's last snapshot. Keep that snapshot on atlas loss.
  if (!drawn) return c->last != NULL;
  GdkGLTextureBuilder *b = gdk_gl_texture_builder_new();
  gdk_gl_texture_builder_set_context(b, ctx);
  gdk_gl_texture_builder_set_id(b, t->id);
  gdk_gl_texture_builder_set_width(b, pw);
  gdk_gl_texture_builder_set_height(b, ph);
  gdk_gl_texture_builder_set_format(b, GDK_MEMORY_R8G8B8A8_PREMULTIPLIED);
  // (GTK draws it once GL is done with it: a fence, which OpenGL ES 3 has)
  t->sync = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
  gdk_gl_texture_builder_set_sync(b, t->sync);
  t->held = 1;
  g_clear_object(&c->last);
  c->last = gdk_gl_texture_builder_build(b, canvas_tex_released, t);
  g_object_unref(b);
  return 1;
}

// Drawn as GTK draws the window: the frame asked for drawn now, in the snapshot (so a window's first picture on the
// screen is the app's: a window of the run beside the first comes up with its page), else the last drawn again.
static void canvas_snapshot_here(GtkWidget *w, GtkSnapshot *snap) {
  Canvas *c = (Canvas *)w;
  GdkGLContext *ctx = gtk_gl_area_get_context(GTK_GL_AREA(w));
  int lw = gtk_widget_get_width(w), lh = gtk_widget_get_height(w);
  if (!ctx || gtk_gl_area_get_error(GTK_GL_AREA(w))) {
    GTK_WIDGET_CLASS(canvas_parent_class)->snapshot(w, snap);
    return;
  }
  if (lw <= 0 || lh <= 0) return;
  double k = canvas_scale(w);
  int pw = (int)lround(lw * k), ph = (int)lround(lh * k);
  if (c->last && (gdk_texture_get_width(c->last) != pw || gdk_texture_get_height(c->last) != ph)) c->needs_render = 1;
  if ((c->needs_render || !c->last) && !canvas_draw(w, lw, lh, k)) return;
  if (!c->last) return;
  gtk_snapshot_save(snap);
  gtk_snapshot_translate(snap, &GRAPHENE_POINT_INIT(0, lh));
  gtk_snapshot_scale(snap, 1, -1);
  gtk_snapshot_append_texture(snap, c->last, &GRAPHENE_RECT_INIT(0, 0, lw, lh));
  gtk_snapshot_restore(snap);
}

// (with its window in place)
static void canvas_snapshot(GtkWidget *w, GtkSnapshot *snap) {
  int k = win_of_area(w);
  if (k < 0) return;
  int back = win_active;
  win_use(k);
  win_slots[k].in_snapshot++;
  canvas_snapshot_here(w, snap);
  win_slots[k].in_snapshot--;
  win_put_back(back);
}

// its scale changing (to another monitor's, the desktop's setting changed): drawn anew at it
static void canvas_on_scale(GObject *o, GParamSpec *p, gpointer data) {
  (void)o, (void)p;
  canvas_queue_render(data);
}

static void canvas_realize(GtkWidget *w) {
  GTK_WIDGET_CLASS(canvas_parent_class)->realize(w);
  GdkSurface *s = gtk_native_get_surface(gtk_widget_get_native(w));
  if (s) g_signal_connect_object(s, "notify::scale", G_CALLBACK(canvas_on_scale), w, 0);
  ((Canvas *)w)->needs_render = 1;
}

static void linux_apply_input_region(int wid);

static void canvas_size_allocate(GtkWidget *w, int width, int height, int baseline) {
  GTK_WIDGET_CLASS(canvas_parent_class)->size_allocate(w, width, height, baseline);
  int k = win_of_area(w);
  if (k >= 0 && win_slots[k].hit_rects.active) linux_apply_input_region(k);
}

// its context let go: what was made in it with it (a texture GTK holds yet is left to GTK's release of it)
static void canvas_unrealize(GtkWidget *w) {
  Canvas *c = (Canvas *)w;
  if (gtk_gl_area_get_context(GTK_GL_AREA(w))) {
    gtk_gl_area_make_current(GTK_GL_AREA(w));
    if (c->fbo) glDeleteFramebuffers(1, &c->fbo);
    for (guint i = 0; i < c->texs->len; i++) {
      CanvasTex *t = g_ptr_array_index(c->texs, i);
      glDeleteTextures(1, &t->id);
      if (t->sync) glDeleteSync(t->sync);
    }
  }
  c->fbo = 0;
  g_clear_object(&c->last);
  g_ptr_array_set_size(c->texs, 0);
  GTK_WIDGET_CLASS(canvas_parent_class)->unrealize(w);
}

static void canvas_class_init(CanvasClass *k) {
  GTK_WIDGET_CLASS(k)->contains = canvas_contains;
  GTK_WIDGET_CLASS(k)->snapshot = canvas_snapshot;
  GTK_WIDGET_CLASS(k)->realize = canvas_realize;
  GTK_WIDGET_CLASS(k)->unrealize = canvas_unrealize;
  GTK_WIDGET_CLASS(k)->size_allocate = canvas_size_allocate;
}

static void canvas_init(Canvas *c) { c->texs = g_ptr_array_new(); }

static void device_tell(mb_outside_fn tell);  // linux_device.h: the clipboard's reads done
static void pick_tell(mb_outside_fn tell);    // the files picked
static void drop_start(void);                 // what is let go on the window in place taken
static int drop_drive(const char *text);      // a scripted run's drop
static void update_tell(mb_outside_fn tell);  // linux_update.h: how an update goes
static void update_on_quit(void);
void mb_host_set_cursor(int32_t kind);

// The area's context made current again for what is drawn: once WebKit is in the process (linux_views.c), its own GL
// can leave another context current, or none, behind GDK's back, and GDK's make_current, which goes by the one it made
// current last, would do nothing.
static GtkWidget *area_with_context(int but);
static void gl_current(void) {
  if (!mb_views_webkit()) return;
  gdk_gl_context_clear_current();
  // (the window in place's: every window's canvas has the one context, the first's realized or not)
  GtkWidget *a = ws->area && gtk_widget_get_realized(ws->area) ? ws->area : area_with_context(-1);
  if (a) gtk_gl_area_make_current(GTK_GL_AREA(a));
}

static int64_t linux_solid_until_ns = 0;
static guint linux_solid_timer_id = 0;
static guint linux_oom_retry_timer_id = 0;

static int64_t linux_monotonic_ns(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
  return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

static gboolean linux_solid_expiry_cb(gpointer data) {
  (void)data;
  linux_solid_timer_id = 0;
  // Another window may already have reopened the shared programs. Wake the others as well.
  schedule_all();
  return G_SOURCE_REMOVE;
}

static gboolean linux_oom_retry_cb(gpointer data) {
  (void)data;
  linux_oom_retry_timer_id = 0;
  int back = win_active;
  for (int k = 0; k < MB_WINS; k++) {
    if (!win_slots[k].oom_retry) continue;
    win_slots[k].oom_retry = 0;
    // (closed since, its slot cleared; one not on the screen draws its own as it is shown)
    if (!win_slots[k].win || (k > 0 && (win_slots[k].defer_hide || !gtk_widget_get_visible(win_slots[k].win)))) continue;
    win_use(k);
    schedule();
  }
  win_put_back(back);
  return G_SOURCE_REMOVE;
}

// The run's first frame done, the first window's: a view opened before or during it (in the app's first tree or first
// frame) is made once that frame is done (linux_views.c mb_views_after_first_frame), on the main loop after it, not
// inside GL's drawing of it; one opened after is made at once, as always.
static int first_frame_done;
int mb_app_first_frame_done(void) { return first_frame_done; }
static gboolean after_first_frame_idle(gpointer data) {
  (void)data;
  mb_views_after_first_frame();
  return G_SOURCE_REMOVE;
}
static void after_first_frame(void) {
  if (first_frame_done || win_active != 0) return;
  first_frame_done = 1;
  g_idle_add(after_first_frame_idle, NULL);
}

// What went wrong drawing the frame of the window in place: that window alone draws again. What the others show is
// theirs still (canvas_draw's picture of each); each draws its glass solid at its next frame, and all of them draw as
// the solid ground ends (linux_solid_expiry_cb).
static void linux_gpu_errors(void) {
  int flags = mb_render_take_gpu_error();
  if (!flags) return;
  int64_t now = linux_monotonic_ns();
  int already_solid = linux_solid_until_ns > now;
  linux_solid_until_ns = mb_render_solid_step(linux_solid_until_ns, now, flags);
  if (flags & 1) mb_render_trim();
  if (!already_solid) {
    if (linux_solid_timer_id) g_source_remove(linux_solid_timer_id);
    linux_solid_timer_id = g_timeout_add(15050, linux_solid_expiry_cb, NULL);
    schedule();
  } else if (flags & 1) {
    // Back off on persistent OOM. Repeated glass failures need no additional frames.
    ws->oom_retry = 1;
    if (!linux_oom_retry_timer_id) linux_oom_retry_timer_id = g_timeout_add(250, linux_oom_retry_cb, NULL);
  }
}

static gboolean on_render(GtkGLArea *a, GdkGLContext *c, gpointer data) {
  (void)c, (void)data;
  int app_wanted = ws->want_frame;
  ws->want_frame = 0;
  gl_current();
  if (linux_solid_until_ns) {
    linux_solid_until_ns = mb_render_solid_step(linux_solid_until_ns, linux_monotonic_ns(), 0);
    if (!linux_solid_until_ns) app_wanted = 1;
  }
  if (!app_wanted && ws->ad_stepping) {
    ws->ad_stepping = 0;
    int w = draw_lw, h = draw_lh;
    if (w > 0 && h > 0 && ws->fb_pw > 0 && ws->fb_ph > 0) {
      mb_render_target(ws->fb_pw, ws->fb_ph, w, h, ws->scale);
      if (mb_render_adaptive_step() && mb_render_adaptive_settling()) {
        ws->ad_stepping = 1;
        gtk_gl_area_queue_render(a);
      }
      linux_gpu_errors();
    }
    return TRUE;
  }
  ws->ad_stepping = 0;
  // what was decoded meanwhile made textures, then told: the app finds them ready
  mb_images_upload();
  mb_streams_upload();
  mb_players_upload();
  mb_images_tell(outside_cb);
  mb_marks_tell(outside_cb);
  device_tell(outside_cb);
  update_tell(outside_cb);
  mb_views_tell(outside_cb);
  mb_mic_tell(outside_cb);
  mb_midi_tell(outside_cb);
  int w = draw_lw, h = draw_lh;
  if (w <= 0 || h <= 0 || ws->fb_pw <= 0 || ws->fb_ph <= 0) return TRUE;
  double was = ws->scale;
  ws->scale = ws->fb_pw / (double)w;
  if (ws->scale != was) mb_views_rescale();
  ws->frame_w = w;
  ws->frame_h = h;
  mb_text_window(&ws->refusals);
  mb_text_set_scale(ws->scale);
  mb_render_target(ws->fb_pw, ws->fb_ph, w, h, ws->scale);
  GdkFrameClock *clock = gtk_widget_get_frame_clock(GTK_WIDGET(a));
  double now = clock ? gdk_frame_clock_get_frame_time(clock) / 1000.0 : mb_now_ms();
  ws->paced_at = -1.0;
  // (its frame asks again for each moment it still waits on: the wake its frame before asked let go of, its alone)
  mb_wake_slots_frame_begun(&wakes, win_active);
  double prev_building = building_for;
  building_for = mb_now_ms();
  building++;
  mb_cb.frame(win_active, w, h, ws->scale, now);
  building--;
  building_for = prev_building;
  after_first_frame();
  if (!building && away_owed) {
    away_owed = 0;
    away_frame_soon();
  }
  linux_gpu_errors();
  // (a scripted run's steps go by the first window's frames)
  if (win_active == 0) {
    frames_drawn++;
    if (script) run_script_step(frames_drawn);
    // (shown, as the frame it was shown in ends: presented, its picture that frame's)
    if (window_to_show && !window_shown) {
      window_to_show = 0;
      window_shown = 1;
      primary_place_apply_maximize();
      gtk_window_present(GTK_WINDOW(ws->win));
    }
    update_commit_health_once();
  }
  if (ws->want_frame) schedule();
  else if (!ws->refusals.upload_lost && mb_render_adaptive_settling()) {
    ws->ad_stepping = 1;
    gtk_gl_area_queue_render(a);
  }
  // (its frame over: what begins a frame outside a window (a film's, an offscreen one) keeps the text's own)
  mb_text_window(NULL);
  return !ws->refusals.upload_lost;
}

// While no window of the run is on the screen (minimized, unmapped, hidden, put away; one the compositor suspended), no
// frame clock ticks, and a frame asked for from outside (a worker's wake, what was posted, a page's word, a picture
// decoded) waited till a window was shown again, what it brought with it. Built here instead, as win_app.c's
// draw_frame builds one asked from outside (outside_asked) and the Mac's away_frame: the first window's, at its last
// size, nothing presented (presenting 0: hostapi::frame_unpresented, which the app builds and lays out by and draws
// nothing of), once for what comes in one turn of the main loop. What the frame asks of itself (a motion's frames, its
// timers) is kept asked for (want_frame, its tick callback) and drawn as the window is shown again.
static int presenting = 1;
static guint away_source;
// Frames built while no window was on the screen, none drawn since: the first window shown again draws one at once
// (away_back), whatever said it is shown (mapped, no longer minimized or suspended), not only a change of what the app
// is told of it (app_state's), which a compositor's suspension leaves alone.
static int away_built;
static int win_state_bits(GtkWidget *w);
static int looked_at_run(void);
static int run_away(void) {
  for (int k = 0; k < MB_WINS; k++) {
    GtkWidget *w = win_slots[k].win;
    if (!w || !(win_state_bits(w) & 1)) continue;
#if GTK_CHECK_VERSION(4, 12, 0)
    GdkSurface *surf = gtk_native_get_surface(GTK_NATIVE(w));
    if (surf && GDK_IS_TOPLEVEL(surf) && (gdk_toplevel_get_state(GDK_TOPLEVEL(surf)) & GDK_TOPLEVEL_STATE_SUSPENDED))
      continue;
#endif
    return 0;
  }
  return 1;
}
static void away_frame_soon(void);
static double first_monitor_scale(void) {
  GdkDisplay *d = gdk_display_get_default();
  GListModel *ms = d ? gdk_display_get_monitors(d) : NULL;
  GdkMonitor *m = ms && g_list_model_get_n_items(ms) ? g_list_model_get_item(ms, 0) : NULL;
  double k = m ? gdk_monitor_get_scale(m) : 1;
  if (m) g_object_unref(m);
  return k > 0 ? k : 1;
}
static gboolean away_frame(gpointer data) {
  (void)data;
  away_source = 0;
  if (building) {
    away_owed = 1;
    return G_SOURCE_REMOVE;
  }
  WinSlot *o = &win_slots[0];
  if (!mb_cb.frame || !o->want_frame || !o->area || !gtk_widget_get_realized(o->area)) return G_SOURCE_REMOVE;
  // (a window held as it opens is held_frame's; a scripted or recorded run's frames are its own)
  if ((window_held && !window_shown) || looked_at_run() || !run_away()) return G_SOURCE_REMOVE;
  // (none drawn yet, the first window kept hidden from the start (window_hidden): at the size it is to have, the
  // display's first monitor's scale; else nothing to build at)
  int first = o->frame_w <= 0 || o->frame_h <= 0;
  if (first) {
    if (!window_hidden || held_w <= 0 || held_h <= 0) return G_SOURCE_REMOVE;
    o->frame_w = held_w;
    o->frame_h = held_h;
    o->scale = first_monitor_scale();
  }
  int back = win_active;
  win_use(0);
  gtk_gl_area_make_current(GTK_GL_AREA(o->area));
  gl_current();
  if (!gtk_gl_area_get_error(GTK_GL_AREA(o->area))) {
    o->want_frame = 0;
    building++;
    // (painted, where its native views are is read from what it paints, and put on no screen: its words at its scale)
    if (first) {
      mb_text_window(&o->refusals);
      mb_text_set_scale(o->scale);
    }
    // (what came meanwhile made ready and told as any frame tells it, on_render)
    mb_images_upload();
    mb_streams_upload();
    mb_players_upload();
    mb_images_tell(outside_cb);
    mb_marks_tell(outside_cb);
    device_tell(outside_cb);
    update_tell(outside_cb);
    mb_views_tell(outside_cb);
    mb_mic_tell(outside_cb);
    mb_midi_tell(outside_cb);
    int was_presenting = presenting;
    presenting = 0;
    double prev_building = building_for;
    building_for = mb_now_ms();
    // (built out of sight, a frame as any: the wake its frame before asked let go of, asked again for what it waits on)
    mb_wake_slots_frame_begun(&wakes, 0);
    mb_cb.frame(0, o->frame_w, o->frame_h, o->scale, building_for);
    building_for = prev_building;
    presenting = was_presenting;
    if (first) mb_text_window(NULL);
    after_first_frame();
    away_built = 1;
    building--;
  }
  win_put_back(back);
  if (!building && away_owed) {
    away_owed = 0;
    away_frame_soon();
  }
  return G_SOURCE_REMOVE;
}
static void away_frame_soon(void) {
  if (!away_source) away_source = g_idle_add(away_frame, NULL);
}
// A window of the run on the screen again after frames were built out of sight: a frame of every window asked for, the
// first drawing whole what those frames owe it (hostapi::frame_unpresented's: painted by the first frame presented).
static void away_back(void) {
  if (!away_built || run_away()) return;
  away_built = 0;
  schedule_all();
}

void mb_app_outside_frame(void) {
  schedule_all();
  away_frame_soon();
}

// the framebuffer's size in pixels (the canvas's, at the window's scale), as it changes
static void canvas_resized(int pw, int ph) {
  if (pw == ws->fb_pw && ph == ws->fb_ph) return;
  ws->fb_pw = pw;
  ws->fb_ph = ph;
  if (ws->hit_rects.active) linux_apply_input_region(win_active);
  schedule();
}

// Re-execs the process once with Mesa software GLES3 (llvmpipe) if initial hardware GLES3 context creation fails.
static void linux_try_software_reexec(const char *reason) {
  if (mb_linux_sw_fallback()) return;
  const char *sw = getenv("LIBGL_ALWAYS_SOFTWARE");
  if (sw && strcmp(sw, "1") == 0) return;
  FILE *f = fopen("/proc/self/cmdline", "rb");
  if (!f) return;
  static char buf[65536];
  size_t n = fread(buf, 1, sizeof(buf), f);
  fclose(f);
  // Abort fallback if cmdline filled the whole buffer (possibly truncated) instead of exec'ing with mangled argv.
  if (n == 0 || n >= sizeof(buf)) return;
  buf[n] = '\0';
  char *argv[256];
  int argc = 0;
  for (size_t i = 0; i < n;) {
    if (argc >= 255) return;
    argv[argc++] = buf + i;
    while (i < n && buf[i] != '\0') i++;
    i++;
  }
  if (argc <= 0) return;
  argv[argc] = NULL;
  fprintf(stderr, "invar: hardware GLES3 context unavailable (%s); retrying with Mesa software renderer (llvmpipe)\n",
          reason ? reason : "unknown");
  fflush(stderr);
  setenv("LIBGL_ALWAYS_SOFTWARE", "1", 1);
  setenv("LP_NUM_THREADS", "1", 0);
  setenv("INVAR_SW_FALLBACK", "1", 1);
  execv("/proc/self/exe", argv);
}

static int context_kept;  // the first's canvas given the context the windows beside it kept (canvas_context)
static void on_realize(GtkWidget *w, gpointer data) {
  (void)data;
  // (the first's canvas, whichever window is in place as it is realized: shown again from a window beside it)
  int back = win_active;
  win_use(0);
  gtk_gl_area_make_current(GTK_GL_AREA(w));
  GError *e = gtk_gl_area_get_error(GTK_GL_AREA(w));
  static int gl_ever_setup = 0;
  if (e) {
    if (!gl_ever_setup) {
      linux_try_software_reexec(e->message);
      fprintf(stderr, "invar: no OpenGL ES 3 context: %s\n", e->message);
      exit(1);
    }
    fprintf(stderr, "invar: OpenGL ES 3 context unavailable on re-realize: %s\n", e->message);
    win_put_back(back);
    return;
  }
  // (the first's canvas realized again on the context the windows beside it kept: what was made in it stands)
  if (!context_kept) {
    mb_render_setup();
    if (gl_ever_setup && outside_cb) outside_cb(MB_OUTSIDE_GPU_RESET, 0, 0);
    gl_ever_setup = 1;
  }
  context_kept = 0;
  if (context_asked) context_asked = 0, context_new = 1;
  schedule();
  win_put_back(back);
}

// maximized or back, full screen or back: the app's top row and its buttons as it now is
static void on_window_state_here(GObject *o, GParamSpec *p, gpointer data) {
  (void)o, (void)p, (void)data;
  schedule();
}

// ---- the input method ----

static void ime_place(void) {
  if (!ws->ime_active) return;
  GdkRectangle r = {(int)lround(ws->caret[0]), (int)lround(ws->caret[1]), (int)lround(ws->caret[2] > 1 ? ws->caret[2] : 1),
                    (int)lround(ws->caret[3])};
  gtk_im_context_set_cursor_location(ws->im, &r);
}

static void on_commit_here(GtkIMContext *c, const char *s, gpointer data) {
  (void)c, (void)data;
  if (ws->ime_resetting) {
    ws->marked_len = 0;
    return;
  }
  ws->marked_len = 0;
  if (!ws->ime_active) return;
  // control characters come as keys (Enter, Backspace) or shortcuts
  if ((unsigned char)s[0] < 0x20 && !s[1]) return;
  send_text(0, s, 0, 0);
}

static void on_preedit_here(GtkIMContext *c, gpointer data) {
  (void)data;
  if (ws->ime_resetting) {
    ws->marked_len = 0;
    return;
  }
  char *s = NULL;
  int cursor = 0;
  gtk_im_context_get_preedit_string(c, &s, NULL, &cursor);
  // the cursor in the composition: characters there, UTF-16 units here
  glong n = 0, at = 0;
  gunichar2 *u = g_utf8_to_utf16(s, -1, NULL, &n, NULL);
  const char *p = s;
  for (int i = 0; i < cursor && *p; i++, p = g_utf8_next_char(p)) at += g_utf8_get_char(p) >= 0x10000 ? 2 : 1;
  g_free(u);
  ws->marked_len = (int)n;
  send_text(1, s, (int)at, 0);
  g_free(s);
  ime_place();
}

static void on_preedit_end_here(GtkIMContext *c, gpointer data) {
  (void)c, (void)data;
  if (ws->ime_resetting) {
    ws->marked_len = 0;
    return;
  }
  if (ws->marked_len) send_text(1, "", 0, 0);
  ws->marked_len = 0;
}

static gboolean on_surrounding_here(GtkIMContext *c, gpointer data) {
  (void)data;
  const char *w = ws->ime_words ? ws->ime_words : "";
  gtk_im_context_set_surrounding_with_selection(c, w, -1, ws->ime_sel_b, ws->ime_sel_a);
  return TRUE;
}

// the input method deleting round the caret (n characters from `offset`): the field's Backspace or Delete
static gboolean on_delete_surrounding_here(GtkIMContext *c, int offset, int n, gpointer data) {
  (void)c, (void)data;
  int before = offset < 0 ? -offset : 0, after = offset + n > 0 ? offset + n : 0;
  if (before > n) before = n;
  mb_cb.text(win_active, 4, moonbit_make_string_raw(0), before, after);
  return TRUE;
}

// ---- the clipboard ----

static void paste_done_here(GObject *src, GAsyncResult *res, gpointer data);
static void paste_done(GObject *src, GAsyncResult *res, gpointer data) {
  int back = win_in(data);
  if (back < 0) {
    // (the window it was asked for closed meanwhile: read, nothing put in)
    g_free(gdk_clipboard_read_text_finish(GDK_CLIPBOARD(src), res, NULL));
    return;
  }
  paste_done_here(src, res, data);
  win_put_back(back);
}
static void paste_done_here(GObject *src, GAsyncResult *res, gpointer data) {
  (void)data;
  char *s = gdk_clipboard_read_text_finish(GDK_CLIPBOARD(src), res, NULL);
  if (s && *s) {
    GString *t = g_string_new(NULL);
    for (const char *p = s; *p; p++)
      if (!(p[0] == '\r' && p[1] == '\n')) g_string_append_c(t, *p);
    send_text(8, t->str, 0, 0);  // put in as typed, a step of its own to undo
    g_string_free(t, TRUE);
  }
  g_free(s);
}

static int mods_of(GdkModifierType m) {
  return ((m & GDK_SHIFT_MASK) ? 1 : 0) | ((m & GDK_CONTROL_MASK) ? 2 : 0) | ((m & GDK_ALT_MASK) ? 4 : 0) |
         ((m & GDK_SUPER_MASK) ? 8 : 0);
}
int32_t mb_host_mods_held(void);

// the device beyond the window (device.pion): a key catcher's keys, the clipboard read
#include "linux_device.h"

// ---- keys ----

static void linux_held_record_flag(guint keycode, int32_t code, int taken) {
  mb_linux_held_record(&ws->held_keys, (uint32_t)keycode, code, taken);
}

static void linux_held_record(guint keycode, int32_t code) {
  linux_held_record_flag(keycode, code, 1);
}

static int32_t linux_held_take(guint keycode) {
  return mb_linux_held_take(&ws->held_keys, (uint32_t)keycode);
}

#include "linux_key_physical.h"

static void linux_held_release_all(void) {
  linux_phys_all_up();
  mb_non_mod_keys_clear(&ws->phys_non_mod_keys);
  int32_t codes[MB_LINUX_HELD_CAP];
  int n = mb_linux_held_release_all(&ws->held_keys, codes);
  if (outside_cb) {
    for (int i = 0; i < n; i++) outside_cb(MB_OUTSIDE_KEY_UP, codes[i], 0);
  }
}

static int linux_held_has(guint keycode) {
  return mb_linux_held_has(&ws->held_keys, (uint32_t)keycode);
}

static void linux_emit_key(guint keycode, int32_t code, int32_t mods) {
  int is_repeat = code != 0 && linux_held_has(keycode);
  if (code != 0) linux_held_record(keycode, code);
  if (is_repeat) mods |= MB_KEY_REPEAT;
  mb_cb.key(win_active, code, mods);
}

static mb_window_key_fn window_key;

static int linux_page_key_code(guint keyval, int mods) {
  int named = named_key(keyval);
  if (mods & (2 | 8)) return named ? named : (key_char(keyval) ? 1000 + key_char(keyval) : 0);
  return (named >= 3 && named <= 6) || named == 8 || named == 9 || (named >= 15 && named <= 17) ||
                 (named >= 42 && named <= 53)
             ? named
             : 0;
}

int32_t mb_host_page_key(int32_t wid, uint32_t keyval, uint32_t keycode, uint32_t state) {
  if (!window_key || wid < 0 || wid >= MB_WINS || (wid > 0 && !win_slots[wid].win)) return 0;
  int mods = mods_of((GdkModifierType)state);
  int code = linux_page_key_code(keyval, mods);
  if (!code) return 0;
  int back = win_active;
  unsigned gen = win_slots[wid].gen;
  win_use(wid);
  int is_repeat = linux_held_has(keycode);
  linux_held_record_flag(keycode, code, 0);
  int32_t ask_mods = mods | (is_repeat ? MB_KEY_REPEAT : 0);
  int32_t taken = window_key(wid, code, ask_mods);
  int alive = win_slots[wid].gen == gen && (wid == 0 || win_slots[wid].win != NULL);
  if (!taken && window_key && alive) {
    taken = window_key(wid, code, ask_mods | MB_KEY_LEFT_OVER);
    alive = win_slots[wid].gen == gen && (wid == 0 || win_slots[wid].win != NULL);
  }
  if (taken && alive) linux_held_record_flag(keycode, code, 1);
  win_put_back(back);
  return taken != 0;
}

int32_t mb_host_page_key_up(int32_t wid, uint32_t keycode, uint32_t state) {
  if (wid < 0 || wid >= MB_WINS || (wid > 0 && !win_slots[wid].win)) return 0;
  int back = win_active;
  win_use(wid);
  int32_t code = linux_held_take(keycode);
  if (code && outside_cb) outside_cb(MB_OUTSIDE_KEY_UP, code, mods_of((GdkModifierType)state));
  win_put_back(back);
  return code != 0;
}

static gboolean on_key_here(GtkEventControllerKey *k, guint keyval, guint keycode, GdkModifierType state, gpointer data) {
  (void)k, (void)data;
  int mods = mods_of(state);
  // a key catcher's focus (linux_device.h): its keys (a composition under way keeps them)
  if (ws->key_catching && ws->ime_active && ws->marked_len == 0) {
    int caught = catch_key_code(keyval, mods);
    if (caught) {
      int is_repeat = linux_held_has(keycode);
      linux_held_record(keycode, caught);
      mb_cb.key(win_active, caught, mods | (is_repeat ? MB_KEY_REPEAT : 0));
      return TRUE;
    }
  }
  if ((mods & 4) && !(mods & 2) && keyval == GDK_KEY_Left) {
    return go_back() ? TRUE : FALSE;
  }
  // Alt+Right: forward, the app's key (key_forward)
  if ((mods & 4) && !(mods & 2) && keyval == GDK_KEY_Right) {
    linux_emit_key(keycode, 40, 0);
    return TRUE;
  }
  if (mods & 2) {
    int ch = key_char(keyval);
    switch (ch) {
      case 'a': linux_emit_key(keycode, 12, mods); return TRUE;
      case 'c': linux_emit_key(keycode, 13, mods); return TRUE;
      case 'x': linux_emit_key(keycode, 14, mods); return TRUE;
      case 'v': {
        // files or a picture on it: the app's Ctrl+V (1000 + v), which reads the clipboard for it (@hostapi.clip_read),
        // as a page's paste takes them as files; so is HTML with Ctrl+V alone in a document that takes it; else its words
        GdkContentFormats *f = clip_formats();
        int app = (ws->ime_active && ws->ime_action == IME_ACTION_RICH && mods == 2 && clip_html_mime(f)) ||
                  gdk_content_formats_contain_gtype(f, GDK_TYPE_FILE_LIST) ||
                  gdk_content_formats_contain_gtype(f, GDK_TYPE_TEXTURE);
        gdk_content_formats_unref(f);
        if (app) linux_emit_key(keycode, 1000 + 'v', mods);
        else gdk_clipboard_read_text_async(gtk_widget_get_clipboard(ws->area), NULL, paste_done, win_key(win_active));
        return TRUE;
      }
    }
    // any other Ctrl key with a character: the app's shortcut (1000 + the character, lower case)
    if (ch && !named_key(keyval)) {
      linux_emit_key(keycode, 1000 + ch, mods);
      return TRUE;
    }
  }
  int code = named_key(keyval);
  // without a field to type in, these scroll the list under the pointer
  if ((code == 15 || code == 16) && ws->ime_active) code = 0;
  if (code) {
    linux_emit_key(keycode, code, mods);
    return TRUE;
  }
  // a character with no field to take it (Space, a letter): the app's, as 1000 + it
  if (!ws->ime_active) {
    int ch = key_char(keyval);
    if (ch) {
      linux_emit_key(keycode, 1000 + ch, mods);
      return TRUE;
    }
  }
  return FALSE;
}

// ---- the pointer ----

// an event's place in the area's points
static void area_point(GdkEvent *ev, double *x, double *y) {
  double sx = 0, sy = 0, nx = 0, ny = 0;
  GtkNative *native = gtk_widget_get_native(ws->area);
  if (gdk_event_get_position(ev, &sx, &sy) && isfinite(sx) && isfinite(sy)) {
    ws->ptr_x = sx;
    ws->ptr_y = sy;
    ws->ptr_valid = 1;
  } else {
    // GTK 4 scroll events carry no coordinates (gdk_event_get_position returns FALSE and writes NaN);
    // query the seat pointer on the event's surface, falling back to the last valid surface position.
    GdkSurface *surf = gdk_event_get_surface(ev);
    if (!surf && native) surf = gtk_native_get_surface(native);
    GdkSeat *seat = gdk_event_get_seat(ev);
    if (!seat && surf) {
      GdkDisplay *disp = gdk_surface_get_display(surf);
      if (disp) seat = gdk_display_get_default_seat(disp);
    }
    GdkDevice *ptr = seat ? gdk_seat_get_pointer(seat) : NULL;
    GdkModifierType mask = 0;
    if (surf && ptr && gdk_surface_get_device_position(surf, ptr, &sx, &sy, &mask) && isfinite(sx) && isfinite(sy)) {
      ws->ptr_x = sx;
      ws->ptr_y = sy;
      ws->ptr_valid = 1;
    } else if (ws->ptr_valid) {
      sx = ws->ptr_x;
      sy = ws->ptr_y;
    } else {
      sx = 0;
      sy = 0;
    }
  }
  if (!native) {
    *x = sx;
    *y = sy;
    return;
  }
  gtk_native_get_surface_transform(native, &nx, &ny);
  graphene_point_t p = GRAPHENE_POINT_INIT((float)(sx - nx), (float)(sy - ny)), out;
  if (gtk_widget_compute_point(GTK_WIDGET(native), ws->area, &p, &out)) {
    *x = out.x;
    *y = out.y;
  } else {
    *x = sx - nx;
    *y = sy - ny;
  }
}

// A wheel's notch: 53 points, as a browser on Linux scrolls by one (Chromium's three lines), eased in by the app
// (phase 4); a touchpad's as it comes, in the surface's points (phase 1, the fingers on it; 2 as they lift); another
// smooth source's (a TrackPoint's) so too, saying nothing of its ends (phase 0).
#define NOTCH 53.333

static void scroll(GdkEvent *ev, double x, double y) {
  int mods = mods_of(gdk_event_get_modifier_state(ev));
  GdkScrollDirection d = gdk_scroll_event_get_direction(ev);
  double dx = 0, dy = 0;
  int phase = 4;
  if (d == GDK_SCROLL_SMOOTH) {
    gdk_scroll_event_get_deltas(ev, &dx, &dy);
    if (gdk_scroll_event_get_unit(ev) == GDK_SCROLL_UNIT_SURFACE) {
      // (a touchpad's fingers moving, phase 1, as only a touchpad is sure to say their lift: a stop with no delta of its
      // own, phase 2; another smooth source (a TrackPoint, a continuous wheel) may never say one: phase 0, its end the
      // wheel resting)
      GdkDevice *dev = gdk_event_get_device(ev);
      int touchpad = dev && gdk_device_get_source(dev) == GDK_SOURCE_TOUCHPAD;
      phase = mb_scroll_phase(gdk_scroll_event_is_stop(ev), touchpad);
    } else {
      dx *= NOTCH;
      dy *= NOTCH;
    }
  } else {
    dy = d == GDK_SCROLL_UP ? -NOTCH : d == GDK_SCROLL_DOWN ? NOTCH : 0;
    dx = d == GDK_SCROLL_LEFT ? -NOTCH : d == GDK_SCROLL_RIGHT ? NOTCH : 0;
  }
  // Shift turns a mouse's wheel sideways, as the system's own widgets do
  if (phase == 4 && (mods & 1) && dx == 0) {
    dx = dy;
    dy = 0;
  }
  if (dx != 0 || dy != 0 || phase == 2) mb_cb.wheel(win_active, x, y, dx, dy, phase | (mods << 4));
}

// The touches, each by its sequence (the same from its begin to its end), given an id of its own while it lasts (its
// whole pointer kept, never cut to an int): handed on as they come (pointer kinds 10 begun, 11 moved, 12 ended, 13
// called off, the id where a button goes), what they come to the app's to work out (touches.pion: two of them its, the
// first let go the second the first, one called off all of it).
//
// Its time not said: GDK gives an event's (gdk_event_get_time) as ms on the display server's clock, 32 bits, wrapping,
// GDK_CURRENT_TIME (0) where it has none; neither GDK nor Wayland's or X's protocol says how that clock lines up with
// this process's (mb_now_ms), and nothing here has checked a backend that does. So no time of its own is said for it
// (mb_host_event_time -1): it is at the moment it is handled, as this host's other events are; what it did is kept on
// the tape at that moment and given again so. (Saying its own would need a backend's clock known to be this one.)
static GHashTable *touch_ids;          // a sequence's id, by its pointer
static int32_t touch_next = 1;
static void touch(GdkEvent *ev, GdkEventType t, double x, double y) {
  GdkEventSequence *s = gdk_event_get_event_sequence(ev);
  int kind = t == GDK_TOUCH_BEGIN ? 10 : t == GDK_TOUCH_UPDATE ? 11 : t == GDK_TOUCH_END ? 12 : 13;
  if (!touch_ids) touch_ids = g_hash_table_new(g_direct_hash, g_direct_equal);
  gpointer got = g_hash_table_lookup(touch_ids, s);
  int32_t id;
  if (got) {
    id = GPOINTER_TO_INT(got);
  } else {
    // (a sequence not begun here, its begin not seen: none of the app's)
    if (kind != 10) return;
    id = touch_next++;
    if (touch_next <= 0) touch_next = 1;
    g_hash_table_insert(touch_ids, s, GINT_TO_POINTER(id));
  }
  if (kind == 10) gtk_widget_grab_focus(ws->area);
  mb_cb.pointer(win_active, kind, x, y, id);
  if (kind == 12 || kind == 13) g_hash_table_remove(touch_ids, s);
}

// (with the window it came to in place: a view's, of whichever window it is in)
void mb_app_scroll(void *event) {
  GdkSurface *at = gdk_event_get_surface(event);
  int k = -1;
  for (int i = 0; i < MB_WINS; i++)
    if (win_slots[i].win && at && gtk_native_get_surface(GTK_NATIVE(win_slots[i].win)) == at) k = i;
  // (of no open window's surface: a window that has closed, its view's last wheel; never the first's)
  if (k < 0) return;
  int back = win_active;
  win_use(k);
  double x = 0, y = 0;
  area_point(event, &x, &y);
  scroll(event, x, y);
  win_put_back(back);
}

// GDK borrows the device from the event. Restrict drag initiation to a live
// pointer callback and cancel the app gesture after that callback unwinds.
typedef struct {
  GdkEvent *event;
  int wid, started;
} FileDragPress;
static FileDragPress *file_drag_press;

static void drag_pointer(GdkEvent *event, int kind, double x, double y, int button) {
  FileDragPress press = {event, win_active, 0}, *previous = file_drag_press;
  file_drag_press = &press;
  mb_cb.pointer(press.wid, kind, x, y, button);
  file_drag_press = previous;
  if (press.started) mb_cb.pointer(press.wid, 3, -1, -1, press.started == 1 ? 0 : 2);
}

static gboolean on_event_here(GtkEventControllerLegacy *c, GdkEvent *ev, gpointer data) {
  (void)c, (void)data;
  GdkEventType t = gdk_event_get_event_type(ev);
  // a pointer the system made of a touch: the touch is had already
  int pointer = t == GDK_BUTTON_PRESS || t == GDK_BUTTON_RELEASE || t == GDK_MOTION_NOTIFY;
  if (pointer && gdk_event_get_pointer_emulated(ev)) return TRUE;
  // (and its leaving: told, it would say the hand is a mouse, event_finger; let on to GTK as a leave always is)
  // Likely Wayland's alone: on X11 a crossing event (XI2 Enter/Leave) carries no "made of a touch" flag, so GDK has
  // none to say here and such a leave passes as a mouse's.
  if (t == GDK_LEAVE_NOTIFY && gdk_event_get_pointer_emulated(ev)) return FALSE;
  double x = 0, y = 0;
  switch (t) {
    case GDK_BUTTON_PRESS: {
      area_point(ev, &x, &y);
      guint b = gdk_button_event_get_button(ev);
      ws->press_device = gdk_event_get_device(ev);
      gdk_event_get_position(ev, &ws->press_x, &ws->press_y);
      ws->press_time = gdk_event_get_time(ev);
      ws->press_button = (int)b;
      gtk_widget_grab_focus(ws->area);
      if (b == 1) {
        ws->left_down = 1;
        drag_pointer(ev, 0, x, y, 0);
      } else if (b == 2) {
        ws->middle_down = 1;
        mb_cb.pointer(win_active, 0, x, y, 3);
      } else if (b == 3) {
        ws->right_down = 1;
        drag_pointer(ev, 0, x, y, 2);
      }
      return TRUE;
    }
    case GDK_BUTTON_RELEASE: {
      area_point(ev, &x, &y);
      guint b = gdk_button_event_get_button(ev);
      if (b == 1 && ws->left_down) {
        ws->left_down = 0;
        mb_cb.pointer(win_active, 2, x, y, 0);
      } else if (b == 2 && ws->middle_down) {
        ws->middle_down = 0;
        mb_cb.pointer(win_active, 2, x, y, 3);
      } else if (b == 3 && ws->right_down) {
        ws->right_down = 0;
        mb_cb.pointer(win_active, 2, x, y, 2);
      } else if (b == 8) {
        return go_back() ? TRUE : FALSE;
      } else if (b == 9) {
        mb_cb.key(win_active, 40, 0);
      }
      return TRUE;
    }
    case GDK_MOTION_NOTIFY:
      area_point(ev, &x, &y);
      drag_pointer(ev, 1, x, y, 0);
      return TRUE;
    case GDK_LEAVE_NOTIFY:
      if (!ws->left_down && !ws->middle_down) mb_cb.pointer(win_active, 7, -1, -1, 0);
      return FALSE;
    case GDK_SCROLL:
      area_point(ev, &x, &y);
      scroll(ev, x, y);
      return TRUE;
    case GDK_TOUCH_BEGIN:
    case GDK_TOUCH_UPDATE:
    case GDK_TOUCH_END:
    case GDK_TOUCH_CANCEL:
      area_point(ev, &x, &y);
      touch(ev, t, x, y);
      return TRUE;
    default:
      return FALSE;
  }
}

static void on_focus_in_here(GtkEventControllerFocus *f, gpointer data) {
  (void)f, (void)data;
  if (ws->ime_active) gtk_im_context_focus_in(ws->im);
}

static void on_focus_out_here(GtkEventControllerFocus *f, gpointer data) {
  (void)f, (void)data;
  if (ws->ime_active) gtk_im_context_focus_out(ws->im);
}


// ---- each window's handlers: what they handle done with their window in place (their data: its number) ----

static void on_window_state(GObject *o, GParamSpec *p, gpointer data) {
  int back = win_in(data);
  if (back < 0) return;
  on_window_state_here(o, p, data);
  win_put_back(back);
}
static void on_commit(GtkIMContext *c, const char *s, gpointer data) {
  int back = win_in(data);
  if (back < 0) return;
  on_commit_here(c, s, data);
  win_put_back(back);
}
static void on_preedit(GtkIMContext *c, gpointer data) {
  int back = win_in(data);
  if (back < 0) return;
  on_preedit_here(c, data);
  win_put_back(back);
}
static void on_preedit_end(GtkIMContext *c, gpointer data) {
  int back = win_in(data);
  if (back < 0) return;
  on_preedit_end_here(c, data);
  win_put_back(back);
}
static gboolean on_surrounding(GtkIMContext *c, gpointer data) {
  int back = win_in(data);
  // (its field gone: no words round the caret to give; FALSE, as where none are known)
  if (back < 0) return FALSE;
  gboolean r = on_surrounding_here(c, data);
  win_put_back(back);
  return r;
}
static gboolean on_delete_surrounding(GtkIMContext *c, int offset, int n, gpointer data) {
  int back = win_in(data);
  // (nothing deleted: FALSE, so the input method does not take the words as gone)
  if (back < 0) return FALSE;
  gboolean r = on_delete_surrounding_here(c, offset, n, data);
  win_put_back(back);
  return r;
}
static gboolean on_key(GtkEventControllerKey *k, guint keyval, guint keycode, GdkModifierType state, gpointer data) {
  int back = win_in(data);
  // (not the app's: FALSE, the key not taken)
  if (back < 0) return FALSE;
  gboolean r = on_key_here(k, keyval, keycode, state, data);
  win_put_back(back);
  return r;
}
static void release_space(void) {
  if (!ws->space_keycode) return;
  ws->space_keycode = 0;
  if (outside_cb) outside_cb(MB_OUTSIDE_SPACE, 0, 0);
}
static uint32_t linux_non_mod_key_down_seq;

// Observe the hardware edges before a focused input method can consume the release.
static gboolean on_space_event(GtkEventControllerLegacy *controller, GdkEvent *event, gpointer data) {
  (void)controller;
  GdkEventType type = gdk_event_get_event_type(event);
  if (type != GDK_KEY_PRESS && type != GDK_KEY_RELEASE) return FALSE;
  int back = win_in(data);
  if (back < 0) return FALSE;
  linux_phys_event(event, type == GDK_KEY_PRESS);
  guint keycode = gdk_key_event_get_keycode(event);
  if (type == GDK_KEY_RELEASE) {
    mb_non_mod_keys_up(&ws->phys_non_mod_keys, (uint32_t)keycode);
    if (ws->space_keycode == keycode) release_space();
    int32_t code = linux_held_take(keycode);
    if (code && outside_cb) {
      int mods = mods_of(gdk_event_get_modifier_state(event));
      outside_cb(MB_OUTSIDE_KEY_UP, code, mods);
    }
  } else if (type == GDK_KEY_PRESS) {
    guint kv = gdk_key_event_get_keyval(event);
    if (!gdk_key_event_is_modifier(event) && kv != GDK_KEY_Caps_Lock && kv != GDK_KEY_Shift_Lock &&
        kv != GDK_KEY_Num_Lock && kv != GDK_KEY_Scroll_Lock) {
      mb_non_mod_keys_down(&ws->phys_non_mod_keys, (uint32_t)keycode);
      (void)mb_non_mod_seq_bump(&linux_non_mod_key_down_seq);
    }
    if (outside_cb && !ws->ime_active && !ws->space_keycode && kv == GDK_KEY_space) {
      ws->space_keycode = keycode;
      outside_cb(MB_OUTSIDE_SPACE, 0, 1);
    }
  }
  win_put_back(back);
  return FALSE;
}
static gboolean on_modifiers(GtkEventControllerKey *k, GdkModifierType state, gpointer data) {
  (void)k;
  int back = win_in(data);
  if (back < 0) return FALSE;
  mb_cb.key(win_active, 0, mods_of(state));
  win_put_back(back);
  return FALSE;
}
static gboolean on_event(GtkEventControllerLegacy *c, GdkEvent *ev, gpointer data) {
  int back = win_in(data);
  // (not the app's: FALSE, the event not taken)
  if (back < 0) return FALSE;
  gboolean r = on_event_here(c, ev, data);
  win_put_back(back);
  return r;
}
static void on_focus_in(GtkEventControllerFocus *f, gpointer data) {
  int back = win_in(data);
  if (back < 0) return;
  mb_cb.key(win_active, 0, mb_host_mods_held());
  on_focus_in_here(f, data);
  win_put_back(back);
}
static void on_focus_out(GtkEventControllerFocus *f, gpointer data) {
  int back = win_in(data);
  // (what it held went with it: late_event.h)
  if (back < 0) return;
  release_space();
  linux_held_release_all();
  mb_cb.key(win_active, 0, 0);
  on_focus_out_here(f, data);
  win_put_back(back);
}

// What the app is told of window `w` of the run (mb_host_windows' 8, app_state): 1 while it is shown (mapped, not
// minimized), | 2 while it is also the active window (the one the keys go to).
static int win_state_bits(GtkWidget *w) {
  if (!w || !gtk_widget_get_mapped(w)) return 0;
  GdkSurface *surf = gtk_native_get_surface(GTK_NATIVE(w));
  if (surf && GDK_IS_TOPLEVEL(surf) && (gdk_toplevel_get_state(GDK_TOPLEVEL(surf)) & GDK_TOPLEVEL_STATE_MINIMIZED))
    return 0;
  return 1 | (gtk_window_is_active(GTK_WINDOW(w)) ? 2 : 0);
}

// (whether the first was closed by its person and put away: linux_life.h's put_away_at, op 8's | 4)
static int first_put_away(void);

// the window shown and in front (is-active) or not: 1 while shown, | 2 while in front
static void app_state(void) {
  away_back();
  GtkWidget *first = win_slots[0].win;
  if (!state_cb || !first) return;
  // (shown: any window of the run's, the first put away and another open among them)
  // (each as win_state_bits has it: mapped and not minimized, as the Mac's and Windows' say a window is shown)
  int shown = 0, front = 0;
  for (int k = 0; k < MB_WINS; k++) {
    int b = win_slots[k].win ? win_state_bits(win_slots[k].win) : 0;
    if (b & 1) shown = 1;
    if (b & 2) front = 1;
  }
  // (told only as it changes: the same said again tells the app nothing, and draws nothing)
  static int told = -1;
  static unsigned long long told_each = ~0ull;
  static int told_put_away = -1;
  int s = (shown ? 1 : 0) | (front ? 2 : 0);
  // (and as which of its windows is shown or in front changes, the app's the same: each window's own, op 8)
  unsigned long long each = 0;
  for (int k = 0; k < MB_WINS; k++)
    if (win_slots[k].win) each |= (unsigned long long)win_state_bits(win_slots[k].win) << (2 * k);
  // (and as the first is put away or brought back, op 8's | 4)
  int put_away = first_put_away();
  if (s == told && each == told_each && put_away == told_put_away) return;
  told_each = each;
  told_put_away = put_away;
  // (no window of the run's on the screen any more: what drawing holds beyond its frames given back, in the run's
  // context, made again as a frame is drawn: mb_render_trim)
  if (!shown && told > 0 && (told & 1)) {
    GtkWidget *a = area_with_context(-1);
    if (a) {
      gdk_gl_context_clear_current();
      gtk_gl_area_make_current(GTK_GL_AREA(a));
      if (!gtk_gl_area_get_error(GTK_GL_AREA(a))) mb_render_trim();
    }
  }
  told = s;
  state_cb(s);
  schedule();
}

static void linux_emit_window_blur(int wid) {
  if (wid <= 0 || wid >= MB_WINS) return;
  WinSlot *slot = &win_slots[wid];
  if (!slot->win || !gtk_widget_get_visible(slot->win)) return;
  if (slot->layer_blur_sent || mb_linux_wayland_layer_is_remapping(wid)) return;
  slot->layer_blur_sent = 1;
  char b[64];
  int bn = snprintf(b, sizeof b, "{\"window_blur\":%d}", wid);
  if (bn > 0 && (size_t)bn < sizeof b) mb_post("system", b, (size_t)bn, NULL, 0);
}

static void on_win_focus_enter(GtkEventControllerFocus *ctrl, gpointer data) {
  (void)ctrl;
  int wid = win_of_key(data);
  if (wid > 0) {
    win_slots[wid].layer_blur_sent = 0;
    mb_linux_wayland_layer_on_focus(wid, 1);
  }
}

static void on_win_focus_leave(GtkEventControllerFocus *ctrl, gpointer data) {
  (void)ctrl;
  int wid = win_of_key(data);
  if (wid <= 0) return;
  mb_linux_wayland_layer_on_focus(wid, 0);
  if (!mb_linux_wayland_layer_has_surface(wid) || mb_linux_wayland_layer_is_remapping(wid)) return;
  linux_emit_window_blur(wid);
  int back = win_in(data);
  if (back < 0) return;
  release_space();
  linux_held_release_all();
  win_put_back(back);
}

static void linux_attach_focus_blur(GtkWidget *win, int wid) {
  if (!win || wid <= 0) return;
  GtkEventController *fc = gtk_event_controller_focus_new();
  g_signal_connect(fc, "enter", G_CALLBACK(on_win_focus_enter), win_key(wid));
  g_signal_connect(fc, "leave", G_CALLBACK(on_win_focus_leave), win_key(wid));
  gtk_widget_add_controller(win, fc);
}

// Hide to tray (@hostapi.set_hide_to_tray): the first window minimized goes to the app's icon among the desktop's
// (its StatusNotifierItem) instead, hidden; only while that icon is shown (linux_can_hide_to_tray, linux_life.h).
static int hide_to_tray_enabled = 0;
static guint minimize_to_tray_id = 0;
static gboolean minimize_to_tray_cb(gpointer data);

// whether the first window's surface is minimized now
static int first_minimized(void) {
  GtkWidget *w = win_slots[0].win;
  GdkSurface *surf = w ? gtk_native_get_surface(GTK_NATIVE(w)) : NULL;
  return surf && GDK_IS_TOPLEVEL(surf) && (gdk_toplevel_get_state(GDK_TOPLEVEL(surf)) & GDK_TOPLEVEL_STATE_MINIMIZED);
}

// (a window's is-active or visible changed, data its number: o the GtkWindow; or its surface's state, o the
// GdkSurface: minimized or back)
static void on_active(GObject *o, GParamSpec *p, gpointer data) {
  // (a window that has closed, or one before it in its slot: nothing of it said; what is shown of the run told as
  // that window's closing tells it, win_closed_told)
  int wid = win_of_key(data);
  if (wid < 0) return;
  // (the first minimized by the desktop while the app hides to the tray: to its icon, once this notification is done)
  if (!GTK_IS_WINDOW(o) && wid == 0 && hide_to_tray_enabled && !minimize_to_tray_id && first_minimized())
    minimize_to_tray_id = g_idle_add_full(G_PRIORITY_HIGH_IDLE, minimize_to_tray_cb, NULL, NULL);
  if (GTK_IS_WINDOW(o)) {
    if (gtk_window_is_active(GTK_WINDOW(o))) {
      // (the app in front again: what pointing devices it has read again, a device may have come while it was away)
      if (p && !strcmp(p->name, "is-active")) lx_pointer_kinds_reread();
      if (wid > 0 && wid < MB_WINS) {
        win_slots[wid].layer_blur_sent = 0;
        if (p && !strcmp(p->name, "is-active")) mb_linux_wayland_layer_on_focus(wid, 1);
      }
    } else {
      if (wid > 0 && p && !strcmp(p->name, "is-active")) {
        mb_linux_wayland_layer_on_focus(wid, 0);
        linux_emit_window_blur(wid);
      }
      int back = win_in(data);
      if (back >= 0) {
        release_space();
        linux_held_release_all();
        win_put_back(back);
      }
    }
  }
  app_state();
}

#ifdef GDK_WINDOWING_X11
typedef struct {
  int tried;
  int (*move_window)(Display *, Window, int, int);
  int (*move_resize)(Display *, Window, int, int, unsigned int, unsigned int);
  Status (*get_normal_hints)(Display *, Window, XSizeHints *, long *);
  void (*set_normal_hints)(Display *, Window, XSizeHints *);
  Bool (*translate_coords)(Display *, Window, Window, int, int, int *, int *, Window *);
  int (*get_window_property)(Display *, Window, Atom, long, long, Bool, Atom, Atom *, int *,
                             unsigned long *, unsigned long *, unsigned char **);
  int (*xfree)(void *);
  Atom (*intern_atom)(Display *, const char *, Bool);
  Status (*send_event)(Display *, Window, Bool, long, XEvent *);
  int (*flush)(Display *);
  int (*move)(Display *, Window, int, int);
  int (*get_property)(Display *, Window, Atom, long, long, Bool, Atom, Atom *, int *, unsigned long *, unsigned long *,
                      unsigned char **);
  int (*free)(void *);
  Bool (*translate)(Display *, Window, Window, int, int, int *, int *, Window *);
} LinuxX11Api;

static LinuxX11Api *linux_x11_api(void) {
  static LinuxX11Api api;
  if (!api.tried) {
    api.tried = 1;
    void *h = dlopen("libX11.so.6", RTLD_LAZY | RTLD_LOCAL);
    if (!h) h = dlopen("libX11.so", RTLD_LAZY | RTLD_LOCAL);
    if (h) {
      *(void **)&api.move_window = dlsym(h, "XMoveWindow");
      *(void **)&api.move_resize = dlsym(h, "XMoveResizeWindow");
      *(void **)&api.get_normal_hints = dlsym(h, "XGetWMNormalHints");
      *(void **)&api.set_normal_hints = dlsym(h, "XSetWMNormalHints");
      *(void **)&api.translate_coords = dlsym(h, "XTranslateCoordinates");
      *(void **)&api.get_window_property = dlsym(h, "XGetWindowProperty");
      *(void **)&api.xfree = dlsym(h, "XFree");
      *(void **)&api.intern_atom = dlsym(h, "XInternAtom");
      *(void **)&api.send_event = dlsym(h, "XSendEvent");
      *(void **)&api.flush = dlsym(h, "XFlush");
      *(void **)&api.move = dlsym(h, "XMoveWindow");
      *(void **)&api.get_property = dlsym(h, "XGetWindowProperty");
      *(void **)&api.free = dlsym(h, "XFree");
      *(void **)&api.translate = dlsym(h, "XTranslateCoordinates");
    }
  }
  return &api;
}
#endif

G_GNUC_BEGIN_IGNORE_DEPRECATIONS
static int linux_level_supported(GdkDisplay *display) {
#ifdef GDK_WINDOWING_X11
  if (!display || !GDK_IS_X11_DISPLAY(display) || gdk_display_is_closed(display)) return 0;
  LinuxX11Api *x11 = linux_x11_api();
  GdkX11Screen *screen = gdk_x11_display_get_screen(display);
  return x11->send_event && x11->flush && screen &&
         gdk_x11_screen_supports_net_wm_hint(screen, "_NET_WM_STATE") &&
         gdk_x11_screen_supports_net_wm_hint(screen, "_NET_WM_STATE_ABOVE");
#else
  (void)display;
  return 0;
#endif
}

// Ask the WM to change only ABOVE. A hidden window gets the last request on its next map.
static void linux_apply_x11_level(WinSlot *o) {
#ifdef GDK_WINDOWING_X11
  if ((!o->desired_level && !o->level_requested) || o->closing || !o->win || !gtk_widget_get_mapped(o->win)) return;
  GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(o->win));
  if (!surface || !GDK_IS_X11_SURFACE(surface) || gdk_surface_is_destroyed(surface)) return;
  GdkDisplay *display = gdk_surface_get_display(surface);
  if (!linux_level_supported(display)) return;
  Display *d = gdk_x11_display_get_xdisplay(display);
  Window root = gdk_x11_display_get_xrootwindow(display);
  Window xid = gdk_x11_surface_get_xid(surface);
  if (!d || !root || !xid) return;
  XEvent event = {0};
  event.xclient.type = ClientMessage;
  event.xclient.window = xid;
  event.xclient.message_type = gdk_x11_get_xatom_by_name_for_display(display, "_NET_WM_STATE");
  event.xclient.format = 32;
  event.xclient.data.l[0] = o->desired_level > 0 ? 1 : 0;  // ADD or REMOVE, never TOGGLE
  event.xclient.data.l[1] = gdk_x11_get_xatom_by_name_for_display(display, "_NET_WM_STATE_ABOVE");
  event.xclient.data.l[3] = 1;  // application
  LinuxX11Api *x11 = linux_x11_api();
  x11->send_event(d, root, False, SubstructureRedirectMask | SubstructureNotifyMask, &event);
  x11->flush(d);
#else
  (void)o;
#endif
}
G_GNUC_END_IGNORE_DEPRECATIONS

static void linux_apply_x11_frame(int wid) {
#ifdef GDK_WINDOWING_X11
  if (wid < 0 || wid >= MB_WINS) return;
  WinSlot *o = &win_slots[wid];
  if (!o->win || !o->frame_pending || !GTK_IS_NATIVE(o->win)) return;
  GdkSurface *surf = gtk_native_get_surface(GTK_NATIVE(o->win));
  if (!surf || !GDK_IS_X11_SURFACE(surf)) return;
  GdkDisplay *disp = gdk_surface_get_display(surf);
  if (!disp || !GDK_IS_X11_DISPLAY(disp)) return;
  G_GNUC_BEGIN_IGNORE_DEPRECATIONS
  Display *xdisp = gdk_x11_display_get_xdisplay(disp);
  Window xid = gdk_x11_surface_get_xid(surf);
  G_GNUC_END_IGNORE_DEPRECATIONS
  if (!xdisp || !xid) return;
  LinuxX11Api *x11 = linux_x11_api();
  if (!x11->move_resize) return;
  int scale = gdk_surface_get_scale_factor(surf);
  if (scale < 1) scale = 1;
  int px = 0, py = 0;
  unsigned int pw = 1, ph = 1;
  mb_linux_frame_to_x11_px(o->frame_x, o->frame_y, o->frame_req_w, o->frame_req_h, scale, &px, &py, &pw, &ph);
  if (x11->set_normal_hints) {
    XSizeHints hints;
    memset(&hints, 0, sizeof hints);
    long supplied = 0;
    if (x11->get_normal_hints) {
      x11->get_normal_hints(xdisp, xid, &hints, &supplied);
    }
    hints.flags |= USPosition | PPosition;
    hints.x = px;
    hints.y = py;
    x11->set_normal_hints(xdisp, xid, &hints);
  }
  // (placed where the app gave no place, window_place.h: moved only, its size the window's own)
  if (o->frame_move_only && x11->move) x11->move(xdisp, xid, px, py);
  else x11->move_resize(xdisp, xid, px, py, pw, ph);
  if (x11->flush) x11->flush(xdisp);
  // Clear once applied to a mapped window so future hide/show cycles without a new set_frame
  // preserve any user-driven drag or resize (matching macOS setFrame one-shot semantics).
  if (gtk_widget_get_mapped(o->win)) {
    o->frame_pending = 0;
  }
#else
  (void)wid;
#endif
}

static int win_slot_wants_wayland_layer(const WinSlot *o, int wid) {
  // Only opt explicit floating/overlay windows into zwlr_layer_shell_v1 so normal decorated
  // level=normal secondary windows always stay xdg_toplevel (taskbar, Alt-Tab, minimize, move).
  return wid > 0 && o && (o->panel || o->borderless || o->desired_level > 0);
}

static void linux_apply_window_frame(int wid);

static gboolean deferred_remap_cb(gpointer data) {
  int wid = win_of_key(data);
  if (wid <= 0) return G_SOURCE_REMOVE;
  WinSlot *o = &win_slots[wid];
  o->defer_remap_id = 0;
  if (!o->defer_remap || !o->win || o->defer_hide || !gtk_widget_get_visible(o->win)) {
    o->defer_remap = 0;
    return G_SOURCE_REMOVE;
  }
  if (o->in_snapshot) {
    o->defer_remap_id = g_idle_add_full(G_PRIORITY_HIGH_IDLE, deferred_remap_cb, data, NULL);
    return G_SOURCE_REMOVE;
  }
  o->defer_remap = 0;
  linux_apply_window_frame(wid);
  return G_SOURCE_REMOVE;
}

static void linux_apply_window_frame(int wid) {
  if (wid < 0 || wid >= MB_WINS) return;
  WinSlot *o = &win_slots[wid];
  if (!o->win) return;
  int rc = mb_linux_wayland_layer_sync(
      wid, o->win, win_slot_wants_wayland_layer(o, wid), o->no_activate, o->frame_has_coords,
      o->frame_x, o->frame_y, o->frame_req_w, o->frame_req_h, o->in_snapshot > 0);
  if (rc == 2) {
    o->defer_remap = 1;
    if (!o->defer_remap_id) {
      o->defer_remap_id = g_idle_add_full(G_PRIORITY_HIGH_IDLE, deferred_remap_cb, win_key(wid), NULL);
    }
  }
  linux_apply_x11_frame(wid);
}

static void linux_apply_input_region(int wid) {
  if (wid < 0 || wid >= MB_WINS) return;
  WinSlot *o = &win_slots[wid];
  if (!o->win) return;
  GdkSurface *surf = gtk_native_get_surface(GTK_NATIVE(o->win));
  if (!surf) return;
  if (o->ignores_mouse) {
    cairo_region_t *empty = cairo_region_create();
    gdk_surface_set_input_region(surf, empty);
    cairo_region_destroy(empty);
    return;
  }
  if (o->hit_rects.active) {
    double nx = 0.0, ny = 0.0;
    gtk_native_get_surface_transform(GTK_NATIVE(o->win), &nx, &ny);
    double ox = nx, oy = ny;
    if (o->area) {
      graphene_point_t zero = GRAPHENE_POINT_INIT(0.0f, 0.0f), origin;
      if (gtk_widget_compute_point(o->area, o->win, &zero, &origin)) {
        ox = nx + (double)origin.x;
        oy = ny + (double)origin.y;
      }
    }
    cairo_region_t *reg = cairo_region_create();
    for (int i = 0; i < o->hit_rects.n; i++) {
      const double *r = o->hit_rects.rects + (size_t)i * 4;
      cairo_rectangle_int_t cr;
      if (mb_hit_rect_to_int_bounds(r[0] + ox, r[1] + oy, r[2], r[3], &cr.x, &cr.y, &cr.width, &cr.height)) {
        cairo_region_union_rectangle(reg, &cr);
      }
    }
    gdk_surface_set_input_region(surf, reg);
    cairo_region_destroy(reg);
    return;
  }
  gdk_surface_set_input_region(surf, NULL);
}

static void linux_apply_x11_place_pos(int wid);

#ifdef GDK_WINDOWING_X11
static gboolean linux_place_verify(gpointer data);
#endif
static void on_win_map(GtkWidget *w, gpointer data) {
  (void)w;
  int wid = win_of_key(data);
  if (wid < 0) return;
  linux_apply_window_frame(wid);
  linux_apply_x11_place_pos(wid);
#ifdef GDK_WINDOWING_X11
  // (placed where the app gave no place: its frame checked once the window manager has framed it)
  if (win_slots[wid].place_check && !win_slots[wid].place_check_id)
    win_slots[wid].place_check_id = g_timeout_add(120, linux_place_verify, win_key(wid));
#endif
  linux_apply_x11_level(&win_slots[wid]);
  linux_apply_input_region(wid);
  away_back();
}

static void role_watch(GdkSurface *surface, gpointer key);
static int primary_place_enabled(void);

static void on_win_realize(GtkWidget *w, gpointer data) {
  int wid = win_of_key(data);
  if (wid < 0) return;
  GdkSurface *surf = gtk_native_get_surface(GTK_NATIVE(w));
  if (surf && GDK_IS_TOPLEVEL(surf)) {
    if ((wid > 0 && mb_role_set(&win_slots[wid].size_role)) || (wid == 0 && primary_place_enabled()))
      role_watch(surf, data);
    g_signal_connect(surf, "notify::state", G_CALLBACK(on_active), data);
  }
  linux_apply_window_frame(wid);
  linux_apply_x11_place_pos(wid);
  linux_apply_input_region(wid);
  on_active(G_OBJECT(w), NULL, data);
}

// the app's life: once for its person, put away to its icon, links, the network, sleep; and its updates
static void roles_on_quit(void);
static void primary_place_keep(int quitting);
#include "linux_life.h"
#include "linux_update.h"

// ---- what the app is and where it keeps its data (@hostapi.data_root, preferred_languages, app_version_string; the
// web view's runtime: linux_views.c) ----
// Strings handed on malloc'd, UTF-8 (host_native.pion frees them): NULL is "".

static char *linux_dup(const char *s) {
  size_t n = s ? strlen(s) : 0;
  char *out = (char *)malloc(n + 1);
  if (!out) return NULL;
  if (n) memcpy(out, s, n);
  out[n] = 0;
  return out;
}

// The app's data folder, the updater's own (linux_update.h update_root_dir: $XDG_DATA_HOME/<id>, else
// ~/.local/share/<id>), found once, its path alone and never made here (whoever writes in it makes it, on a thread of
// its own); none for a program that is no app (no INVAR_APP_ID) or whose id is no folder's name.
char *mb_host_data_root(void) {
  static gsize once;
  static char *root;
  if (g_once_init_enter(&once)) {
    const char *id = app_id();
    if (*id && !strchr(id, '/') && id[0] != '.') root = update_root_dir();
    g_once_init_leave(&once, 1);
  }
  return linux_dup(root);
}

// POSIX locale names usually omit the script (zh-Hans-CN -> zh_CN.UTF-8).
static locale_t linux_collation(const char *locale, size_t len) {
  char tag[MB_LOCALE_TAG_MOST + 1], name[sizeof tag + sizeof ".UTF-8"];
  if (!mb_locale_tag(locale, len, tag, sizeof tag)) return (locale_t)0;
  char *region = strchr(tag, '-');
  if (region) {
    *region++ = 0;
    if (strcspn(region, "-") == 4 && region[4] == '-') region += 5;
    region[strcspn(region, "-")] = 0;
    if (strlen(region) != 2 && strlen(region) != 3) region = NULL;
  }
  snprintf(name, sizeof name, "%s%s%s.UTF-8", tag, region ? "_" : "", region ? region : "");
  return newlocale(LC_COLLATE_MASK, name, (locale_t)0);
}

int32_t mb_host_locale_compare(const char *a, int64_t al, const char *b, int64_t bl,
                               const char *locale, int64_t len) {
  locale_t loc = len ? linux_collation(locale, len) : (locale_t)0;
  char *sa = g_malloc(al + 1), *sb = g_malloc(bl + 1);
  if (al) memcpy(sa, a, al);
  if (bl) memcpy(sb, b, bl);
  sa[al] = sb[bl] = 0;
  // Both APIs take C strings. Compare successive fields so a NUL never hides a suffix.
  const char *x = sa, *y = sb;
  int order;
  for (;;) {
    order = loc ? strcoll_l(x, y, loc) : g_utf8_collate(x, y);
    if (order) break;
    x += strlen(x);
    y += strlen(y);
    if (x == sa + al || y == sb + bl) {
      order = (x != sa + al) - (y != sb + bl);
      break;
    }
    x++;
    y++;
  }
  g_free(sa);
  g_free(sb);
  if (loc) freelocale(loc);
  return (order > 0) - (order < 0);
}

// The person's languages, as gettext reads them (LANGUAGE's list where the locale of messages is one, LC_ALL's, else
// LC_MESSAGES's, else LANG's), as BCP-47 tags one a line (locale_parse.h).
char *mb_host_preferred_languages(void) {
  char list[MB_LOCALE_LIST_MOST];
  mb_locale_posix(getenv("LANGUAGE"), getenv("LC_ALL"), getenv("LC_MESSAGES"), getenv("LANG"), list, sizeof list);
  return linux_dup(list);
}

// The version people read: INVAR_APP_VERSION where the program says one (as INVAR_APP_ID is said), else "".
char *mb_host_app_version_string(void) {
  const char *v = invar_getenv("INVAR_APP_VERSION");
  return linux_dup(v ? v : "");
}
// the system's idle seconds (hostapi::system_idle_seconds)
#include "linux_idle.h"

void mb_host_window_hide(void);

// What is on its way to hide the first window, called off as it is brought back (linux_life.h bring_back): a hide put
// off past a snapshot (deferred_hide_cb), a minimize on its way to the tray (minimize_to_tray_cb); else either would
// hide it again right after.
static void first_hides_called_off(void) {
  if (win_slots[0].defer_hide_id) {
    g_source_remove(win_slots[0].defer_hide_id);
    win_slots[0].defer_hide_id = 0;
  }
  win_slots[0].defer_hide = 0;
  if (minimize_to_tray_id) {
    g_source_remove(minimize_to_tray_id);
    minimize_to_tray_id = 0;
  }
}
static void (*life_before_bring_back)(void) = first_hides_called_off;
static void primary_place_keep_before_hide(void) { primary_place_keep(0); }
static void (*life_before_present)(void) = primary_place_apply_maximize;
static void (*life_before_put_away)(void) = primary_place_keep_before_hide;

// The first window minimized while the app hides to the tray: hidden to its icon instead (1, back as it was, not
// minimized, once shown again); else 0, minimized as before (no icon to come back by: never out of reach).
static int linux_minimize_to_tray(void) {
  if (!win_slots[0].win || !mb_tray_minimize_to_tray(hide_to_tray_enabled, linux_can_hide_to_tray(), 1)) return 0;
  fprintf(stdout, "linux: minimized, to its icon\n");
  fflush(stdout);
  if (first_minimized()) gtk_window_unminimize(GTK_WINDOW(win_slots[0].win));
  mb_host_window_hide();
  // (put away, not hidden by the app: its icon or the app brings it back, as put_away's; tray_hidden marked by it)
  window_hidden = 0;
  return 1;
}

static gboolean minimize_to_tray_cb(gpointer data) {
  (void)data;
  minimize_to_tray_id = 0;
  if (first_minimized() && gtk_widget_get_visible(win_slots[0].win)) linux_minimize_to_tray();
  return G_SOURCE_REMOVE;
}

// Whether the first window minimized goes to the app's icon (@hostapi.set_hide_to_tray): turned on, one already
// minimized goes to it now; turned off, one hidden there stays till the icon (or the app) brings it back.
void mb_host_set_hide_to_tray(int32_t enabled) {
  hide_to_tray_enabled = enabled ? 1 : 0;
  if (enabled && win_slots[0].win && gtk_widget_get_visible(win_slots[0].win) && first_minimized())
    linux_minimize_to_tray();
}

// ---- the system's settings: its colours, its words' size and face, its animations ----

static int portal_dark = -1;     // the desktop portal's color-scheme: 1 dark, 0 not, -1 unknown
static int portal_contrast = 0;  // its contrast: 1 higher, 0 not, or none said

// What the portal says of its appearance's `key` kept (color-scheme 1: dark; contrast 1: higher), `v` let go.
static void appearance_is(const char *key, GVariant *v) {
  while (v && g_variant_is_of_type(v, G_VARIANT_TYPE_VARIANT)) {
    GVariant *in = g_variant_get_variant(v);
    g_variant_unref(v);
    v = in;
  }
  if (v && g_variant_is_of_type(v, G_VARIANT_TYPE_UINT32)) {
    int on = g_variant_get_uint32(v) == 1;
    if (!strcmp(key, "color-scheme")) portal_dark = on;
    else if (!strcmp(key, "contrast")) portal_contrast = on;
  }
  if (v) g_variant_unref(v);
}

static void on_setting_changed(GDBusConnection *c, const char *sender, const char *path, const char *iface,
                               const char *signal, GVariant *params, gpointer data) {
  (void)c, (void)sender, (void)path, (void)iface, (void)signal, (void)data;
  const char *ns = NULL, *key = NULL;
  GVariant *v = NULL;
  g_variant_get(params, "(&s&sv)", &ns, &key, &v);
  if (!strcmp(ns, "org.freedesktop.appearance")) appearance_is(key, v);
  else if (v) g_variant_unref(v);
  schedule_all();  // (every window's: the first may be hidden while others are seen)
}

// The portal asked for its appearance's `key` now (by `method`; NULL as it does not answer).
static GVariant *appearance_ask(GDBusConnection *bus, const char *method, const char *key) {
  return g_dbus_connection_call_sync(bus, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                                     "org.freedesktop.portal.Settings", method,
                                     g_variant_new("(ss)", "org.freedesktop.appearance", key), NULL,
                                     G_DBUS_CALL_FLAGS_NONE, 500, NULL, NULL);
}

static void settings_watch(void) {
  GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
  if (!bus) return;
  const char *method = "ReadOne";
  GVariant *r = appearance_ask(bus, method, "color-scheme");
  if (!r) r = appearance_ask(bus, method = "Read", "color-scheme");  // (a portal before ReadOne)
  // (no portal there: not waited for again)
  GVariant *more = r ? appearance_ask(bus, method, "contrast") : NULL;
  GVariant *v = NULL;
  if (r) {
    g_variant_get(r, "(v)", &v);
    appearance_is("color-scheme", v);
    g_variant_unref(r);
  }
  if (more) {
    g_variant_get(more, "(v)", &v);
    appearance_is("contrast", v);
    g_variant_unref(more);
  }
  g_dbus_connection_signal_subscribe(bus, "org.freedesktop.portal.Desktop", "org.freedesktop.portal.Settings",
                                     "SettingChanged", "/org/freedesktop/portal/desktop", NULL,
                                     G_DBUS_SIGNAL_FLAGS_NONE, on_setting_changed, NULL, NULL);
}

static void on_font_name(GObject *o, GParamSpec *p, gpointer data) {
  (void)p, (void)data;
  char *name = NULL;
  g_object_get(o, "gtk-font-name", &name, NULL);
  PangoFontDescription *d = name ? pango_font_description_from_string(name) : NULL;
  if (d && pango_font_description_get_family(d)) mb_text_set_family(pango_font_description_get_family(d));
  if (d) pango_font_description_free(d);
  g_free(name);
  schedule_all();
}

// ---------------------------------------------------------------------------
// Scripted runs (INVAR_SCRIPT=ime|shot): drive the same paths an input method takes and save snapshots, as the macOS
// and Windows hosts do.

static void shot(const char *name) {
  if (!shot_dir) return;
  char p[1024];
  snprintf(p, sizeof p, "%s/%s.png", shot_dir, name);
  int ok = mb_render_snapshot(p);
  fprintf(stdout, "SHOT %s %s\n", p, ok ? "ok" : "failed");
  fflush(stdout);
}

static void run_script_step(int step) {
  double h = ws->frame_h;
  if (strcmp(script, "ime") == 0) {
    switch (step) {
      case 20: shot("01-start"); break;
      case 21:  // click the composer
        mb_cb.pointer(win_active, 0, 120, h - 30, 0);
        mb_cb.pointer(win_active, 2, 120, h - 30, 0);
        break;
      case 30: ws->marked_len = 6; send_text(1, "ni'hao", 6, 0); break;
      case 40: shot("02-composing"); break;
      case 41: ws->marked_len = 0; send_text(0, "\xe4\xbd\xa0\xe5\xa5\xbd", 0, 0); break;  // 你好
      case 42: send_text(0, "\xef\xbc\x8cMoonBit ", 0, 0); break;                     // ，MoonBit
      case 43: ws->marked_len = 7; send_text(1, "shi'jie", 3, 0); break;
      case 50: shot("03-composing-2"); break;
      case 51: ws->marked_len = 0; send_text(0, "\xe4\xb8\x96\xe7\x95\x8c \xf0\x9f\x91\x8b", 0, 0); break;  // 世界 👋
      case 60: shot("04-typed"); break;
      case 61: mb_cb.key(win_active, 7, 0); break;
      case 100: shot("05-sent"); break;
      case 101:
        for (int i = 0; i < 40; i++) mb_cb.wheel(win_active, 300, 300, 0, 120, 0);
        break;
      case 140: shot("06-scrolled"); break;
      case 141: exit(0);
    }
    ws->want_frame = 1;
  } else if (strcmp(script, "shot") == 0) {
    // from the 30th frame
    static int done;
    if (step >= 30 && !done) {
      shot(invar_getenv("INVAR_SHOT_NAME") ? invar_getenv("INVAR_SHOT_NAME") : "main");
      done = step;
    } else if (done && step > done) {
      exit(0);
    }
    ws->want_frame = 1;
  }
}

// GLib's loop, run here: its sources (GTK's events, its frame clock, what other threads ask for) as they come, and the
// app's wake (@hostapi.wake_after) as the longest it waits for them, as Windows' loop waits (win_app.c): no timer.
// The app's wake met: a frame of every window asked for, drawn as its frame clock next ticks (none while no window is on
// the screen: drawn as one is shown again, not built out of sight, as away_frame builds only what comes from outside).
static void wake_met(int k, void *ctx) {
  (void)ctx;
  if (k == MB_WAKE_LOOSE) {
    schedule_all();
    return;
  }
  // (a window gone meanwhile: its wake with it)
  if (k >= MB_WINS || !win_slots[k].win) return;
  int back = win_active;
  win_use(k);
  schedule();
  win_put_back(back);
}

static void wake_due(double now) {
  mb_wake_slots_due(&wakes, now, wake_met, NULL);
}

static void run_loop(void) {
  GMainContext *ctx = g_main_context_default();
  g_main_context_acquire(ctx);
  GPollFD *fds = NULL;
  gint alloc = 0;
  for (;;) {
    double now = mb_now_ms();
    wake_due(now);
    for (int k = 0; k < MB_WINS; k++) {
      if (win_slots[k].win && win_slots[k].paced_at >= 0.0 && now >= win_slots[k].paced_at) {
        win_slots[k].paced_at = -1.0;
        int back = win_active;
        win_use(k);
        schedule();
        win_put_back(back);
      }
    }
    gint prio = 0, timeout = -1, n;
    g_main_context_prepare(ctx, &prio);
    while ((n = g_main_context_query(ctx, prio, &timeout, fds, alloc)) > alloc) {
      alloc = n;
      fds = g_renew(GPollFD, fds, alloc);
    }
    double next_wake = mb_wake_slots_next(&wakes);
    for (int k = 0; k < MB_WINS; k++) {
      if (win_slots[k].win && win_slots[k].paced_at >= 0.0 &&
          (next_wake < 0.0 || win_slots[k].paced_at < next_wake))
        next_wake = win_slots[k].paced_at;
    }
    if (next_wake >= 0.0) {
      double clamped = mb_frame_pace_clamp_wait_ms(next_wake - mb_now_ms(), (double)G_MAXINT);
      double c = ceil(clamped);
      gint ms = c >= (double)G_MAXINT ? G_MAXINT : (gint)c;
      if (ms < 0) ms = 0;
      if (timeout < 0 || ms < timeout) timeout = ms;
    }
    g_main_context_get_poll_func(ctx)(fds, n, timeout);
    g_main_context_check(ctx, prio, fds, n);
    g_main_context_dispatch(ctx);
  }
}

// ---------------------------------------------------------------------------
// The host API the app calls

// The window in place's parts (its GtkWindow made): an inset window's title bar of nothing, its canvas (the first's
// GL context its, every window's: canvas_context), its input method and events (their data its number), its native
// views' GtkFixed under the canvas.
// A realized canvas of the run's but window `but`'s (-1: any), whose context is the run's one: NULL where none is.
static GtkWidget *area_with_context(int but) {
  for (int k = 0; k < MB_WINS; k++)
    if (k != but && win_slots[k].area && gtk_widget_get_realized(win_slots[k].area) &&
        gtk_gl_area_get_context(GTK_GL_AREA(win_slots[k].area)))
      return win_slots[k].area;
  return NULL;
}
// The run's GL context made current, where a window has one (what is done in it between frames: an atlas's pages
// given back as the app rests): whether it is.
int mb_app_gl_current(void) {
  GtkWidget *a = area_with_context(-1);
  if (!a) return 0;
  // A foreign EGL user can change the native context without updating GDK.
  gdk_gl_context_clear_current();
  gtk_gl_area_make_current(GTK_GL_AREA(a));
  return gtk_gl_area_get_error(GTK_GL_AREA(a)) == NULL;
}
// The context a canvas is made with: the run's one, any realized canvas's (the first's, or, the first hidden and
// realized again, that of a window beside it: what drawing made in it stands, context_kept); none, GTK's own made.
static GdkGLContext *canvas_context(GtkGLArea *a, gpointer data) {
  (void)data;
  GtkWidget *with = area_with_context(win_of_area(GTK_WIDGET(a)));
  GdkGLContext *c = with ? gtk_gl_area_get_context(GTK_GL_AREA(with)) : NULL;
  if (c && GTK_WIDGET(a) == win_slots[0].area) context_kept = 1;
  return c ? g_object_ref(c) : NULL;
}
// The system's own hover tip (@hostapi.system_tip, HTML's `title`): GTK's tooltip of the window's canvas. GTK asks
// as the pointer rests over it (query-tooltip, the canvas's has-tooltip on); answered with the words said and their
// box as the tip's area (gtk_tooltip_set_tip_area: GTK takes the tip away as the pointer leaves it), or nothing (FALSE:
// none shown). Its delay, place, look and going are GTK's own. Said anew, GTK asks again at once
// (gtk_widget_trigger_tooltip_query): a box moved to or words changed under a still pointer shown as GTK shows any.
// Checked shown over a real X11 window (linux_frame_sni_test); never run on Wayland here.
static gboolean on_query_tip(GtkWidget *w, int x, int y, gboolean keyboard, GtkTooltip *tip, gpointer data) {
  (void)w;
  int k = win_of_key(data);
  if (keyboard || k < 0 || !win_slots[k].tip_text) return FALSE;
  WinSlot *s = &win_slots[k];
  // (asked for a point outside the box said: none there)
  if (x < s->tip_box[0] || y < s->tip_box[1] || x >= s->tip_box[0] + s->tip_box[2] || y >= s->tip_box[1] + s->tip_box[3])
    return FALSE;
  gtk_tooltip_set_text(tip, s->tip_text);
  GdkRectangle r = {(int)floor(s->tip_box[0]), (int)floor(s->tip_box[1]),
                    (int)ceil(s->tip_box[0] + s->tip_box[2]) - (int)floor(s->tip_box[0]),
                    (int)ceil(s->tip_box[1] + s->tip_box[3]) - (int)floor(s->tip_box[1])};
  gtk_tooltip_set_tip_area(tip, &r);
  return TRUE;
}

void mb_host_system_tip(const char *text, int64_t len, double x, double y, double w, double h) {
  WinSlot *s = ws;
  int none = !text || len <= 0 || w <= 0 || h <= 0;
  if (none && !s->tip_text) return;
  if (!none && s->tip_text && strlen(s->tip_text) == (size_t)len && memcmp(s->tip_text, text, (size_t)len) == 0 &&
      s->tip_box[0] == x && s->tip_box[1] == y && s->tip_box[2] == w && s->tip_box[3] == h)
    return;
  g_free(s->tip_text);
  s->tip_text = none ? NULL : g_strndup(text, (gsize)len);
  s->tip_box[0] = x, s->tip_box[1] = y, s->tip_box[2] = w, s->tip_box[3] = h;
  if (s->area) gtk_widget_trigger_tooltip_query(s->area);
}

// (a test's: the words and box told the window's canvas tip, and the canvas made to answer GTK's asking for it)
const char *mb_linux_test_tip(int32_t wid, double *box4) {
  if (wid < 0 || wid >= MB_WINS) return NULL;
  if (box4) memcpy(box4, win_slots[wid].tip_box, sizeof win_slots[wid].tip_box);
  return win_slots[wid].tip_text;
}
void mb_linux_test_tip_canvas(int32_t wid, GtkWidget *area) {
  if (wid < 0 || wid >= MB_WINS) return;
  win_slots[wid].area = area;
  if (!area) return;
  gtk_widget_set_has_tooltip(area, TRUE);
  g_signal_connect(area, "query-tooltip", G_CALLBACK(on_query_tip), win_key(wid));
}

static void win_parts(void) {
  gpointer wid = win_key(win_active);
  // an inset window: its decorations GTK's own (its shadow and the edges it is resized by), a title bar of nothing,
  // the app's top row its title bar and its buttons the app's (@ui.window_keys_own), as Windows' is
  if (ws->inset) {
    GtkWidget *none = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_visible(none, FALSE);
    gtk_window_set_titlebar(GTK_WINDOW(ws->win), none);
  }
  g_signal_connect(ws->win, "notify::maximized", G_CALLBACK(on_window_state), wid);
  g_signal_connect(ws->win, "notify::fullscreened", G_CALLBACK(on_window_state), wid);
  ws->area = g_object_new(canvas_get_type(), NULL);
  g_signal_connect(ws->area, "create-context", G_CALLBACK(canvas_context), NULL);
  gtk_gl_area_set_allowed_apis(GTK_GL_AREA(ws->area), GDK_GL_API_GLES);
  gtk_gl_area_set_required_version(GTK_GL_AREA(ws->area), 3, 0);
  gtk_gl_area_set_auto_render(GTK_GL_AREA(ws->area), FALSE);
  gtk_gl_area_set_has_depth_buffer(GTK_GL_AREA(ws->area), FALSE);
  gtk_gl_area_set_has_stencil_buffer(GTK_GL_AREA(ws->area), FALSE);
  gtk_widget_set_focusable(ws->area, TRUE);
  gtk_widget_set_has_tooltip(ws->area, TRUE);
  g_signal_connect(ws->area, "query-tooltip", G_CALLBACK(on_query_tip), wid);
  gtk_widget_set_hexpand(ws->area, TRUE);
  gtk_widget_set_vexpand(ws->area, TRUE);
  if (ws->min_w > 0 || ws->min_h > 0)
    gtk_widget_set_size_request(ws->area, (int)lround(ws->min_w), (int)lround(ws->min_h));

  ws->im = gtk_im_multicontext_new();
  gtk_im_context_set_client_widget(ws->im, ws->area);
  gtk_im_context_set_use_preedit(ws->im, TRUE);
  g_signal_connect(ws->im, "commit", G_CALLBACK(on_commit), wid);
  g_signal_connect(ws->im, "preedit-changed", G_CALLBACK(on_preedit), wid);
  g_signal_connect(ws->im, "preedit-end", G_CALLBACK(on_preedit_end), wid);
  g_signal_connect(ws->im, "retrieve-surrounding", G_CALLBACK(on_surrounding), wid);
  g_signal_connect(ws->im, "delete-surrounding", G_CALLBACK(on_delete_surrounding), wid);

  GtkEventController *events = gtk_event_controller_legacy_new();
  g_signal_connect(events, "event", G_CALLBACK(on_event), wid);
  gtk_widget_add_controller(ws->area, events);
  ws->keys = gtk_event_controller_key_new();
  g_signal_connect(ws->keys, "key-pressed", G_CALLBACK(on_key), wid);
  g_signal_connect(ws->keys, "modifiers", G_CALLBACK(on_modifiers), wid);
  gtk_widget_add_controller(ws->area, ws->keys);
  GtkEventController *space = gtk_event_controller_legacy_new();
  gtk_event_controller_set_propagation_phase(space, GTK_PHASE_CAPTURE);
  g_signal_connect(space, "event", G_CALLBACK(on_space_event), wid);
  gtk_widget_add_controller(ws->area, space);
  GtkEventController *focus = gtk_event_controller_focus_new();
  g_signal_connect(focus, "enter", G_CALLBACK(on_focus_in), wid);
  g_signal_connect(focus, "leave", G_CALLBACK(on_focus_out), wid);
  gtk_widget_add_controller(ws->area, focus);

  // the native views under the canvas (linux_views.c): the overlay's child, the canvas over it, as big as the canvas
  ws->under = gtk_fixed_new();
  GtkWidget *overlay = gtk_overlay_new();
  gtk_overlay_set_child(GTK_OVERLAY(overlay), ws->under);
  gtk_overlay_add_overlay(GTK_OVERLAY(overlay), ws->area);
  gtk_overlay_set_measure_overlay(GTK_OVERLAY(overlay), ws->area, TRUE);
  gtk_window_set_child(GTK_WINDOW(ws->win), overlay);
}

// The window in place sized for its area (the canvas) to be w × h points, as macOS's content and Windows' client
// area are: GTK's default size is the window's, its title bar (GTK's own, or an inset window's of nothing) and the
// border and padding of its decorations in it (their shadow not), so it is measured with the area asked that size for
// the moment, the area's own minimum (the app's, ws->min_w × ws->min_h) given back after: the person can still make
// it smaller. Realized first: GTK makes its own title bar as the window is realized.
static void win_size_area(int w, int h) {
  GtkWidget *win = ws->win, *area = ws->area;
  if (!win || !area || w <= 0 || h <= 0) return;
  if (!gtk_widget_get_realized(win)) gtk_widget_realize(win);
  int rw, rh, ww, wh;
  gtk_widget_get_size_request(area, &rw, &rh);
  gtk_widget_set_size_request(area, w, h);
  gtk_widget_measure(win, GTK_ORIENTATION_HORIZONTAL, -1, &ww, NULL, NULL, NULL);
  gtk_widget_measure(win, GTK_ORIENTATION_VERTICAL, ww, &wh, NULL, NULL, NULL);
  gtk_widget_set_size_request(area, rw, rh);
  gtk_window_set_default_size(GTK_WINDOW(win), ww, wh);
}

static MbLinuxDisplayWatch linux_display_watch;

static void linux_emit_display_changed(void *ctx) {
  (void)ctx;
  static const char k_msg[] = "{\"display_changed\":true}";
  mb_post("system", k_msg, sizeof(k_msg) - 1, NULL, 0);
}

static void linux_display_watch_init(void) {
  GdkDisplay *disp = gdk_display_get_default();
  GListModel *ms = disp ? gdk_display_get_monitors(disp) : NULL;
  if (ms) mb_linux_display_watch_start(&linux_display_watch, ms, linux_emit_display_changed, NULL);
}

static void linux_display_watch_cleanup(void) {
  mb_linux_display_watch_stop(&linux_display_watch);
}

static void roles_begin(void);
static int primary_place_restore(int defer);
static void primary_place_watch_win(GtkWidget *win);
static void primary_place_keep(int quitting);
// ---- where a window opens (window_place.h), X11 only: a Wayland toplevel's place is the compositor's ----

// What a window opens on: the target monitor's bounds and work area (GDK's logical coordinates), the window it opens
// beside there (`has_anchor`), and the frame around a window's default size (its decorations and shadow: margin_*).
typedef struct {
  MbPlaceRect bounds, work, anchor;
  int has_anchor;
  int saved_matched;
  double margin_w, margin_h;
} LinuxPlaceTarget;
static int linux_place_target(int back, int at_cursor, int from_wid, LinuxPlaceTarget *t);
static int linux_place_target_saved(const WinSlot *o, int at_cursor, int restore_screen, int fallback_w,
                                    int fallback_h, LinuxPlaceTarget *t);
static void linux_hold_least(WinSlot *o, const MbPlaceRect *area);
static void linux_place_track_frame(WinSlot *o);
// The host's check of a window it placed (linux_place_verify) called off: the app places the window itself.
static void linux_place_cancel(WinSlot *o) {
  o->place_check = 0;
  if (o->place_check_id) g_source_remove(o->place_check_id);
  o->place_check_id = 0;
}
// Window `o` (`*w` x `*h`, its default size) placed on `t` (window_place.h): cascaded from the newest of its role on the
// target, else its role's place this run where that was on the target, else (not a panel or borderless window)
// cascaded from the window the app acts from, else centred; its frame held inside the work area, its default size
// made what was held (applied before it is shown), its place moved to as it maps (linux_apply_x11_frame).
static void role_place_on(WinSlot *o, int wid, const LinuxPlaceTarget *t, int beside_ok, const MbPlaceRect *saved,
                          const MbPlaceRect *saved_was, int *w, int *h);

void mb_host_run(moonbit_string_t title, mb_frame_fn frame, mb_pointer_fn pointer_fn, mb_wheel_fn wheel_fn,
                 mb_key_fn key, mb_text_fn text) {
  mb_cb = (mb_callbacks){frame, pointer_fn, wheel_fn, key, text};
  script = invar_getenv("INVAR_SCRIPT");
  shot_dir = invar_getenv("INVAR_SHOT_DIR");
  // this machine's name (INVAR_MACHINE, @ui.env): what a station added from here is called (sfbase local_machine_name)
  if (!invar_getenv("INVAR_MACHINE")) setenv("INVAR_MACHINE", g_get_host_name(), 0);
  setlocale(LC_ALL, "");
  // its icon's name its id (INVAR_APP_ID, as its desktop entry runs it: the Linux install script), which the
  // desktop knows its window by too (life_begin); when INVAR_SINGLE_INSTANCE=gui deferred registration, run it now.
  life_ensure_single();
  roles_begin();
  gtk_init();
  if (*app_id()) gtk_window_set_default_icon_name(app_id());
  GtkSettings *gs = gtk_settings_get_default();
  if (gs) {
    if (dark_pending >= 0) g_object_set(gs, "gtk-application-prefer-dark-theme", dark_pending ? TRUE : FALSE, NULL);
    on_font_name(G_OBJECT(gs), NULL, NULL);
    g_signal_connect(gs, "notify::gtk-font-name", G_CALLBACK(on_font_name), NULL);
  }
  settings_watch();
  linux_display_watch_init();

  ws->inset = setup_inset;
  ws->min_w = setup_min_w;
  ws->min_h = setup_min_h;
  ws->win = gtk_window_new();
  window_front_listen();
  char *t = utf8(title);
  gtk_window_set_title(GTK_WINDOW(ws->win), t);
  // INVAR_FRAME=none: the main window without the system's frame (no title bar, no shadow, no resize edges: GTK's
  // decorations off), the app's content the whole window; a kiosk's, or a benchmark's that reads the window's pixels.
  const char *frame_kind = invar_getenv("INVAR_FRAME");
  if (frame_kind && strcmp(frame_kind, "none") == 0) gtk_window_set_decorated(GTK_WINDOW(ws->win), FALSE);
  // INVAR_WIN=<w>x<h>: the area's size in points (a phone's, for the narrow layouts); else the app's own
  // (@hostapi.window_setup); 900 x 720 by default. The window's size for it is set once its parts are made (below).
  double ww = setup_w > 0 ? setup_w : 900, wh = setup_h > 0 ? setup_h : 720;
  const char *size = invar_getenv("INVAR_WIN");
  if (size) sscanf(size, "%lfx%lf", &ww, &wh);
  held_w = (int)lround(ww), held_h = (int)lround(wh);
  g_signal_connect(ws->win, "notify::is-active", G_CALLBACK(on_active), NULL);
  g_signal_connect(ws->win, "notify::visible", G_CALLBACK(on_active), NULL);
  g_signal_connect_after(ws->win, "realize", G_CALLBACK(on_win_realize), NULL);
  g_signal_connect_after(ws->win, "map", G_CALLBACK(on_win_map), NULL);
  life_start(t);
  auto_launch_heal();
  g_free(t);
  win_parts();
  g_signal_connect(ws->area, "realize", G_CALLBACK(on_realize), NULL);
  // (a kept place put back as it was; else, X11, on the pointer's monitor, centred: at the size kept for it where only
  // that is usable (kept on Wayland, or its place on a monitor no longer there), maximized there where it was, else at
  // its own; its size and minimum held to that monitor's work area; a run nobody looks at where the window manager
  // puts it, as ever)
  LinuxPlaceTarget first_target;
  int can_place = !looked_at_run() && linux_place_target(-1, 1, -1, &first_target);
  int restored_primary = primary_place_restore(can_place);
  int first_placing = can_place && !ws->place_pos_pending;
  if (first_placing) {
    MbPlaceRect inner = first_target.work;
    inner.w = MAX(1.0, inner.w - first_target.margin_w);
    inner.h = MAX(1.0, inner.h - first_target.margin_h);
    linux_hold_least(ws, &inner);
  }
  int kept_w = 0, kept_h = 0;
  if (restored_primary) gtk_window_get_default_size(GTK_WINDOW(ws->win), &kept_w, &kept_h);
  else win_size_area(held_w, held_h);
  if (first_placing) {
    int made_w = 0, made_h = 0;
    gtk_window_get_default_size(GTK_WINDOW(ws->win), &made_w, &made_h);
    double sw = 0, sh = 0;
    mb_place_first_size(restored_primary, kept_w, kept_h, made_w, made_h, &sw, &sh);
    int fw = (int)lround(sw), fh = (int)lround(sh);
    if (fw > 0 && fh > 0) {
      role_place_on(ws, 0, &first_target, 0, NULL, NULL, &fw, &fh);
      if (fw != made_w || fh != made_h) gtk_window_set_default_size(GTK_WINDOW(ws->win), fw, fh);
      // (the kept size, held once to the pointer's monitor: what the first window is kept at from now)
      if (restored_primary) ws->primary_w = fw, ws->primary_h = fh, held_w = fw, held_h = fh;
    }
  }
  primary_place_watch_win(ws->win);
  mb_start_mark("window made");
  drop_start();
  // (held: out of sight till the app shows it, its frames drawn meanwhile: held_frame)
  if (window_held && !window_shown) {
    gtk_widget_realize(ws->area);
  } else if (window_hidden) {
    window_shown = 1;
    gtk_widget_realize(ws->area);
  } else {
    window_shown = 1;
    primary_place_apply_maximize();
    gtk_window_present(GTK_WINDOW(ws->win));
  }
  mb_start_mark(window_shown && !window_hidden ? "shown" : "kept out of sight");
  // (a first window kept hidden from the start draws no frame till it is shown: the views its tree opened made as the
  // loop begins instead)
  if (window_hidden) after_first_frame();
  gtk_widget_grab_focus(ws->area);
  schedule();
  run_loop();
  roles_on_quit();
  linux_display_watch_cleanup();
  update_on_quit();
}

// The first window's frame while it is held (held_tick): drawn as GTK would draw it, at the size it is to have, its
// scale the display's first monitor's, the window not laid out yet.
static gboolean held_frame(gpointer data) {
  (void)data;
  held_source = 0;
  WinSlot *o = &win_slots[0];
  if (window_shown || !o->want_frame || !o->area || !gtk_widget_get_realized(o->area)) return G_SOURCE_REMOVE;
  int back = win_active;
  win_use(0);
  held_drawn_us = g_get_monotonic_time();
  canvas_draw(o->area, held_w, held_h, first_monitor_scale());
  win_put_back(back);
  return G_SOURCE_REMOVE;
}

// ---- the windows of one run (win_use, above) ----

// Window `wid` gone (closed by the person, or by the app: mb_host_windows' 3; its GtkWindow destroyed): its views taken
// off it, what it drew let go of (in the canvases' context), the app told between frames (MB_OUTSIDE_WINDOW; one the
// app closed itself it knows of already).
// Defer both close and notification, but run them before redraws so continuous painting cannot starve them.
static gboolean win_closed_told(gpointer data) {
  int key = GPOINTER_TO_INT(data);
  int wid = mb_win_key_wid(key);
  unsigned gen = mb_win_key_gen(key);
  if (wid > 0 && wid < MB_WINS &&
      mb_win_close_tell_valid(wid, gen, win_slots[wid].win != NULL,
                              win_slots[wid].close_tell_pending, win_slots[wid].close_tell_gen)) {
    win_slots[wid].close_tell_pending = 0;
    if (outside_cb) outside_cb(MB_OUTSIDE_WINDOW, wid, -1);
  }
  // (a run whose first was hidden as it closed, with no icon to put it away to, ends as the last window beside it
  // closes: none is left to be seen)
  int beside = 0;
  for (int k = 1; k < MB_WINS; k++)
    if (win_slots[k].win) beside = 1;
  if (first_hidden_bare && !beside && !gtk_widget_get_visible(win_slots[0].win)) {
    roles_on_quit();
    linux_display_watch_cleanup();
    update_on_quit();
    exit(0);
  }
  app_state();
  return G_SOURCE_REMOVE;
}

// Read once, before any frame. A missing state directory is made only by the writer.
static char role_path[4096];
static char places_path[4096];
static void role_write_file(const char *path, const void *buf, size_t len) {
  char *dir = g_path_get_dirname(path);
  int made = g_mkdir_with_parents(dir, 0700);
  g_free(dir);
  if (made != 0) return;
  // Quit waits only briefly. Publish a complete cache without waiting for a disk flush.
  char *tmp = g_strconcat(path, ".XXXXXX", NULL);
  int fd = g_mkstemp_full(tmp, O_WRONLY | O_CLOEXEC, 0600);
  if (fd >= 0) {
    size_t done = 0;
    while (done < len) {
      ssize_t n = write(fd, (const char *)buf + done, len - done);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      done += (size_t)n;
    }
    if (close(fd) != 0 || done != len || rename(tmp, path) != 0) unlink(tmp);
  }
  g_free(tmp);
}
static void role_write(const MbRoleSizes *sizes) { role_write_file(role_path, sizes, sizeof *sizes); }
#include "role_store.h"
#include "linux_place.h"

static MbLinuxPlaces places_kept, places_pending;
static int places_writing, places_dirty, places_changed;
static GMutex places_lock;
static GCond places_done;

static gpointer places_writer(gpointer arg) {
  (void)arg;
  g_mutex_lock(&places_lock);
  while (places_dirty) {
    MbLinuxPlaces next = places_pending;
    places_dirty = 0;
    g_mutex_unlock(&places_lock);
    mb_linux_places_seal(&next);
    role_write_file(places_path, &next, sizeof next);
    g_mutex_lock(&places_lock);
  }
  places_writing = 0;
  g_cond_signal(&places_done);
  g_mutex_unlock(&places_lock);
  return 0;
}

static void places_save(int quitting) {
  if (!places_path[0]) return;
  g_mutex_lock(&places_lock);
  if (places_changed) {
    places_pending = places_kept;
    places_dirty = 1;
    places_changed = 0;
  }
  if (places_dirty && !places_writing) {
    GThread *thread = g_thread_try_new("window-places", places_writer, NULL, NULL);
    places_writing = thread != NULL;
    if (thread) g_thread_unref(thread);
  }
  if (quitting && places_writing) {
    gint64 until = g_get_monotonic_time() + MB_ROLE_QUIT_WAIT_MS * G_TIME_SPAN_MILLISECOND;
    while (places_writing && g_cond_wait_until(&places_done, &places_lock, until)) {}
  }
  g_mutex_unlock(&places_lock);
}

static int primary_place_enabled(void) {
  if (!places_path[0]) return 0;
  if (invar_getenv("INVAR_WIN")) return 0;
  const char *frame_kind = invar_getenv("INVAR_FRAME");
  if (frame_kind && strcmp(frame_kind, "none") == 0) return 0;
  return 1;
}

static int linux_x11_read_frame_pos(GtkWidget *win, int *out_x, int *out_y) {
#ifdef GDK_WINDOWING_X11
  if (!win || !GTK_IS_NATIVE(win) || !gtk_widget_get_mapped(win)) return 0;
  GdkSurface *surf = gtk_native_get_surface(GTK_NATIVE(win));
  if (!surf || !GDK_IS_X11_SURFACE(surf) || gdk_surface_is_destroyed(surf)) return 0;
  GdkDisplay *disp = gdk_surface_get_display(surf);
  if (!disp || !GDK_IS_X11_DISPLAY(disp) || gdk_display_is_closed(disp)) return 0;
  LinuxX11Api *x11 = linux_x11_api();
  if (!x11->translate_coords) return 0;
  G_GNUC_BEGIN_IGNORE_DEPRECATIONS
  Display *xdisp = gdk_x11_display_get_xdisplay(disp);
  Window root = gdk_x11_display_get_xrootwindow(disp);
  Window xid = gdk_x11_surface_get_xid(surf);
  G_GNUC_END_IGNORE_DEPRECATIONS
  if (!xdisp || !root || !xid) return 0;
  int rx = 0, ry = 0;
  Window child = 0;
  if (!x11->translate_coords(xdisp, xid, root, 0, 0, &rx, &ry, &child)) return 0;
  int frame_left = 0, frame_top = 0;
  if (x11->get_window_property && x11->xfree && x11->intern_atom) {
    Atom prop = x11->intern_atom(xdisp, "_NET_FRAME_EXTENTS", True);
    if (prop) {
      Atom type = 0;
      int fmt = 0;
      unsigned long nitems = 0, after = 0;
      unsigned char *data = NULL;
      if (x11->get_window_property(xdisp, xid, prop, 0, 4, False, 6 /* XA_CARDINAL */, &type, &fmt, &nitems, &after,
                                   &data) == 0 &&
          data) {
        if (fmt == 32 && nitems >= 4) {
          const long *ext = (const long *)data;
          if (ext[0] > 0 && ext[0] < 4096) frame_left = (int)ext[0];
          if (ext[2] > 0 && ext[2] < 4096) frame_top = (int)ext[2];
        }
        x11->xfree(data);
      }
    }
  }
  int scale = gdk_surface_get_scale_factor(surf);
  if (scale < 1) scale = 1;
  mb_linux_x11_client_to_logical_frame_pos(rx, ry, frame_left, frame_top, scale, out_x, out_y);
  return 1;
#else
  (void)win;
  (void)out_x;
  (void)out_y;
  return 0;
#endif
}

static void linux_apply_x11_place_pos(int wid) {
#ifdef GDK_WINDOWING_X11
  if (wid < 0 || wid >= MB_WINS) return;
  WinSlot *o = &win_slots[wid];
  if (!o->win || !o->place_pos_pending || o->frame_pending || !GTK_IS_NATIVE(o->win)) return;
  GdkSurface *surf = gtk_native_get_surface(GTK_NATIVE(o->win));
  if (!surf || !GDK_IS_X11_SURFACE(surf) || gdk_surface_is_destroyed(surf)) return;
  GdkDisplay *disp = gdk_surface_get_display(surf);
  if (!disp || !GDK_IS_X11_DISPLAY(disp) || gdk_display_is_closed(disp)) return;
  G_GNUC_BEGIN_IGNORE_DEPRECATIONS
  Display *xdisp = gdk_x11_display_get_xdisplay(disp);
  Window xid = gdk_x11_surface_get_xid(surf);
  G_GNUC_END_IGNORE_DEPRECATIONS
  if (!xdisp || !xid) return;
  LinuxX11Api *x11 = linux_x11_api();
  if (!x11->move_window) return;
  int scale = gdk_surface_get_scale_factor(surf);
  if (scale < 1) scale = 1;
  int px = 0, py = 0;
  unsigned int pw = 1, ph = 1;
  mb_linux_frame_to_x11_px((double)o->place_x, (double)o->place_y, 1.0, 1.0, scale, &px, &py, &pw, &ph);
  if (x11->set_normal_hints) {
    XSizeHints hints;
    memset(&hints, 0, sizeof hints);
    long supplied = 0;
    if (x11->get_normal_hints) x11->get_normal_hints(xdisp, xid, &hints, &supplied);
    hints.flags |= USPosition | PPosition;
    hints.x = px;
    hints.y = py;
    x11->set_normal_hints(xdisp, xid, &hints);
  }
  x11->move_window(xdisp, xid, px, py);
  if (x11->flush) x11->flush(xdisp);
  if (gtk_widget_get_mapped(o->win)) o->place_pos_pending = 0;
#else
  (void)wid;
#endif
}

static int linux_place_validate_pos(int x, int y, int w, int h, double out_work[4]) {
  GdkDisplay *disp = gdk_display_get_default();
  if (!disp) return 0;
  GListModel *ms = gdk_display_get_monitors(disp);
  if (!ms) return 0;
  guint n = g_list_model_get_n_items(ms);
  if (n == 0) return 0;
  double stack_work[16 * 4];
  double *works = n <= 16 ? stack_work : (double *)malloc((size_t)n * 4 * sizeof(double));
  if (!works) return 0;
  for (guint i = 0; i < n; i++) {
    GdkMonitor *m = GDK_MONITOR(g_list_model_get_item(ms, i));
    GdkRectangle rect = {0, 0, 0, 0};
    if (m) {
      mb_linux_monitor_rect(m, 1, &rect);
      g_object_unref(m);
    }
    works[i * 4 + 0] = (double)rect.x;
    works[i * 4 + 1] = (double)rect.y;
    works[i * 4 + 2] = (double)rect.width;
    works[i * 4 + 3] = (double)rect.height;
  }
  int idx = mb_linux_place_match_monitor(x, y, w, h, works, (int)n);
  if (idx >= 0 && out_work) {
    out_work[0] = works[idx * 4 + 0];
    out_work[1] = works[idx * 4 + 1];
    out_work[2] = works[idx * 4 + 2];
    out_work[3] = works[idx * 4 + 3];
  }
  if (works != stack_work) free(works);
  return idx >= 0;
}

static void roles_begin(void) {
  if (looked_at_run() || window_run() || !g_application_id_is_valid(app_id())) return;
  const char *root = g_get_user_state_dir();
  if (!g_path_is_absolute(root)) return;
  int n = g_snprintf(role_path, sizeof role_path, "%s/%s/window-sizes", root, app_id());
  if (n < 0 || (size_t)n >= sizeof role_path) {
    role_path[0] = 0;
    return;
  }
  int fd = open(role_path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
  if (fd >= 0) {
    struct stat st;
    MbRoleSizes file;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size == (off_t)sizeof file &&
        read(fd, &file, sizeof file) == (ssize_t)sizeof file)
      mb_role_load(&roles_kept, &file);
    close(fd);
  }
  int pn = g_snprintf(places_path, sizeof places_path, "%s/%s/window-places", root, app_id());
  if (pn < 0 || (size_t)pn >= sizeof places_path) {
    places_path[0] = 0;
    return;
  }
  int pfd = open(places_path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
  if (pfd >= 0) {
    struct stat st;
    MbLinuxPlaces pfile;
    // (version 2, or a version 1 file of the origins alone: mb_linux_places_parse)
    if (!fstat(pfd, &st) && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= (off_t)sizeof pfile) {
      ssize_t got = read(pfd, &pfile, (size_t)st.st_size);
      if (got == (ssize_t)st.st_size) mb_linux_places_parse(&pfile, (size_t)got, &places_kept);
    }
    close(pfd);
  }
}

// ---- where a window opens (window_place.h), X11 only: a Wayland toplevel's place is the compositor's ----

#ifdef GDK_WINDOWING_X11
// Window `o`'s frame on an X11 screen, in GDK's logical coordinates (its surface's top-left and size).
static int linux_x11_window_rect(const WinSlot *o, MbPlaceRect *out) {
  if (!o->win || !gtk_widget_get_mapped(o->win) || !GTK_IS_NATIVE(o->win)) return 0;
  GdkSurface *surf = gtk_native_get_surface(GTK_NATIVE(o->win));
  if (!surf || !GDK_IS_X11_SURFACE(surf)) return 0;
  GdkDisplay *disp = gdk_surface_get_display(surf);
  LinuxX11Api *x11 = linux_x11_api();
  if (!disp || !GDK_IS_X11_DISPLAY(disp) || !x11->translate) return 0;
  G_GNUC_BEGIN_IGNORE_DEPRECATIONS
  Display *xd = gdk_x11_display_get_xdisplay(disp);
  Window xid = gdk_x11_surface_get_xid(surf), root = gdk_x11_display_get_xrootwindow(disp);
  G_GNUC_END_IGNORE_DEPRECATIONS
  Window child = 0;
  int rx = 0, ry = 0;
  if (!xd || !xid || !root || !x11->translate(xd, xid, root, 0, 0, &rx, &ry, &child)) return 0;
  int scale = gdk_surface_get_scale_factor(surf);
  if (scale < 1) scale = 1;
  out->x = rx / (double)scale, out->y = ry / (double)scale;
  out->w = gdk_surface_get_width(surf), out->h = gdk_surface_get_height(surf);
  return mb_place_rect_ok(*out);
}

// Window `o`'s place as places_kept keeps it (its frame's top-left, the window manager's frame included, as an X11 move
// places it) and its surface's size: what a kept place, an anchor and a window of the same role are compared in.
static void linux_frame_extents(const WinSlot *o, double ext[4]);
static int linux_x11_place_rect(const WinSlot *o, MbPlaceRect *out) {
  if (!linux_x11_window_rect(o, out)) return 0;
  // (its whole frame: the window manager's edges around its surface, its top-left the frame's, as places_kept keeps it)
  double ext[4];
  linux_frame_extents(o, ext);
  out->x -= ext[0], out->y -= ext[2];
  out->w += ext[0] + ext[1], out->h += ext[2] + ext[3];
  int px = 0, py = 0;
  if (linux_x11_read_frame_pos(o->win, &px, &py)) out->x = px, out->y = py;
  return 1;
}

// The size of window `o`'s whole frame, as it is now, kept with its place (places_kept frame_w x frame_h).
static void linux_place_track_frame(WinSlot *o) {
  MbPlaceRect r;
  if (linux_x11_place_rect(o, &r)) o->place_fw = (int)lround(r.w), o->place_fh = (int)lround(r.h);
}

// Shown: mapped, visible, not minimized, not held out of sight (window_hold), not closing.
static int linux_place_anchor_ok(int k) {
  const WinSlot *o = &win_slots[k];
  if (!o->win || o->closing || !gtk_widget_get_visible(o->win) || !gtk_widget_get_mapped(o->win)) return 0;
  if (k == 0 && window_held && !window_shown) return 0;
  GdkSurface *surf = gtk_native_get_surface(GTK_NATIVE(o->win));
  return surf && !(GDK_IS_TOPLEVEL(surf) && (gdk_toplevel_get_state(GDK_TOPLEVEL(surf)) & GDK_TOPLEVEL_STATE_MINIMIZED));
}

// The frame a window's surface adds around its default size (GTK's decorations and shadow), as window `k` has it: only
// an ordinary decorated window's (a panel's or a borderless one's has none to lend).
static int linux_place_margin(int k, double *mw, double *mh) {
  const WinSlot *o = &win_slots[k];
  if (!o->win || o->panel || o->borderless || !gtk_window_get_decorated(GTK_WINDOW(o->win))) return 0;
  if (o->normal_scale > 0) {
    *mw = o->shadow_w, *mh = o->shadow_h;
    return 1;
  }
  MbPlaceRect r;
  int w = 0, h = 0;
  if (!linux_x11_window_rect(o, &r)) return 0;
  gtk_window_get_default_size(GTK_WINDOW(o->win), &w, &h);
  if (w <= 0 || h <= 0 || r.w < w || r.h < h) return 0;
  *mw = r.w - w, *mh = r.h - h;
  return 1;
}

// The margin a decorated window opens with: the window the app acts from's, else another decorated window's of the
// app's; 0 where none is on the screen yet (checked once it maps: linux_place_verify).
static void linux_place_margin_any(int first_try, double *mw, double *mh) {
  *mw = *mh = 0;
  if (first_try >= 0 && first_try < MB_WINS && linux_place_margin(first_try, mw, mh)) return;
  for (int k = 0; k < MB_WINS; k++)
    if (k != first_try && linux_place_margin(k, mw, mh)) return;
  *mw = *mh = 0;
}

// The frame the window manager draws around window `o` (_NET_FRAME_EXTENTS: left, right, top, bottom), 0 where none.
static void linux_frame_extents(const WinSlot *o, double ext[4]) {
  ext[0] = ext[1] = ext[2] = ext[3] = 0;
  GdkSurface *surf = o->win && GTK_IS_NATIVE(o->win) ? gtk_native_get_surface(GTK_NATIVE(o->win)) : NULL;
  if (!surf || !GDK_IS_X11_SURFACE(surf)) return;
  GdkDisplay *disp = gdk_surface_get_display(surf);
  LinuxX11Api *x11 = linux_x11_api();
  if (!disp || !GDK_IS_X11_DISPLAY(disp) || !x11->get_property) return;
  G_GNUC_BEGIN_IGNORE_DEPRECATIONS
  Display *xd = gdk_x11_display_get_xdisplay(disp);
  Window xid = gdk_x11_surface_get_xid(surf);
  Atom prop = gdk_x11_get_xatom_by_name_for_display(disp, "_NET_FRAME_EXTENTS");
  G_GNUC_END_IGNORE_DEPRECATIONS
  Atom type = 0;
  int format = 0;
  unsigned long n = 0, after = 0;
  unsigned char *data = NULL;
  if (x11->get_property(xd, xid, prop, 0, 4, False, XA_CARDINAL, &type, &format, &n, &after, &data) == Success &&
      data && type == XA_CARDINAL && format == 32 && n == 4) {
    const long *v = (const long *)data;
    int scale = gdk_surface_get_scale_factor(surf);
    if (scale < 1) scale = 1;
    for (int i = 0; i < 4; i++) ext[i] = v[i] > 0 ? v[i] / (double)scale : 0;
  }
  if (data && x11->free) x11->free(data);
}

// Once a window placed by role_place_on has mapped: its whole frame (its surface and the window manager's frame around
// it) checked against the work area it was placed in, and moved and sized inside it once where it reaches out of it
// (a frame larger than the one it was placed with); never again, so it moves freely after.
static gboolean linux_place_verify(gpointer data) {
  int wid = win_of_key(data);
  if (wid < 0) return G_SOURCE_REMOVE;
  WinSlot *o = &win_slots[wid];
  o->place_check_id = 0;
  if (!o->place_check) return G_SOURCE_REMOVE;
  o->place_check = 0;
  MbPlaceRect r;
  if (!linux_x11_window_rect(o, &r)) return G_SOURCE_REMOVE;
  double ext[4];
  linux_frame_extents(o, ext);
  MbPlaceRect outer = {r.x - ext[0], r.y - ext[2], r.w + ext[0] + ext[1], r.h + ext[2] + ext[3]};
  MbPlaceRect held = mb_place_hold(outer, o->place_work, 0, 0);
  if (held.x == outer.x && held.y == outer.y && held.w == outer.w && held.h == outer.h) return G_SOURCE_REMOVE;
  // (its hard minimum first held to the room the real frame leaves, the window manager's and its own shadow taken off:
  // else GTK and the window manager hold it at the size it was estimated at)
  int dw = 0, dh = 0;
  gtk_window_get_default_size(GTK_WINDOW(o->win), &dw, &dh);
  double margin_w = dw > 0 && r.w > dw ? r.w - dw : 0, margin_h = dh > 0 && r.h > dh ? r.h - dh : 0;
  MbPlaceRect room = mb_place_client_room(o->place_work, ext, margin_w, margin_h);
  linux_hold_least(o, &room);
  GdkSurface *surf = gtk_native_get_surface(GTK_NATIVE(o->win));
  LinuxX11Api *x11 = linux_x11_api();
  if (!surf || !x11->move_resize) return G_SOURCE_REMOVE;
  G_GNUC_BEGIN_IGNORE_DEPRECATIONS
  Display *xd = gdk_x11_display_get_xdisplay(gdk_surface_get_display(surf));
  Window xid = gdk_x11_surface_get_xid(surf);
  G_GNUC_END_IGNORE_DEPRECATIONS
  // (the window manager's own hints, read once: how it reads a position, StaticGravity or the default NorthWestGravity,
  // and the least size it holds the window to)
  XSizeHints hints;
  memset(&hints, 0, sizeof hints);
  long supplied = 0;
  int got = x11->get_normal_hints && x11->get_normal_hints(xd, xid, &hints, &supplied) != 0;
  int static_gravity = got && (hints.flags & PWinGravity) && hints.win_gravity == StaticGravity;
  double move[4];
  mb_place_x11_move(held, ext, static_gravity, move);
  int px = 0, py = 0;
  unsigned int pw = 1, ph = 1;
  mb_linux_frame_to_x11_px(move[0], move[1], move[2], move[3], gdk_surface_get_scale_factor(surf), &px, &py, &pw, &ph);
  // (its least size lowered first, on the same connection: the window manager reads the new WM_NORMAL_HINTS before the
  // resize, never GTK's earlier, larger minimum, which follows only at its next layout; every other hint as it was)
  if (x11->set_normal_hints &&
      mb_place_lower_min_hints(got, (hints.flags & PMinSize) != 0, &hints.min_width, &hints.min_height, (int)pw, (int)ph))
    x11->set_normal_hints(xd, xid, &hints);
  int content_w = (int)lround(move[2] - margin_w), content_h = (int)lround(move[3] - margin_h);
  if (content_w > 0 && content_h > 0) gtk_window_set_default_size(GTK_WINDOW(o->win), content_w, content_h);
  x11->move_resize(xd, xid, px, py, pw, ph);
  if (x11->flush) x11->flush(xd);
  return G_SOURCE_REMOVE;
}

// Its size request (GTK's hard minimum: the canvas's) held so the window's measured minimum fits `area` (the work area
// less its frame): a minimum wider than the screen never props the window out past it. Its minimum in points with it.
static void linux_hold_least(WinSlot *o, const MbPlaceRect *area) {
  if (!o->win || !o->area || (o->min_w <= 0 && o->min_h <= 0)) return;
  o->min_w = mb_place_hold_least(o->min_w, area->w, 0, 1.0);
  o->min_h = mb_place_hold_least(o->min_h, area->h, 0, 1.0);
  if (!gtk_widget_get_realized(o->win)) gtk_widget_realize(o->win);
  int mw, mh, cw, ch;
  gtk_widget_get_size_request(o->area, &cw, &ch);
  gtk_widget_measure(o->win, GTK_ORIENTATION_HORIZONTAL, -1, &mw, NULL, NULL, NULL);
  gtk_widget_measure(o->win, GTK_ORIENTATION_VERTICAL, -1, &mh, NULL, NULL, NULL);
  int nw = cw, nh = ch;
  if (cw > 0 && mw > area->w) nw = MAX(1, cw - (mw - (int)area->w));
  if (ch > 0 && mh > area->h) nh = MAX(1, ch - (mh - (int)area->h));
  if (nw != cw || nh != ch) gtk_widget_set_size_request(o->area, nw, nh);
}

// The monitor a window opens on where the app gives no place (X11): the one of the window the app acts from (the one it
// names, `from_wid`, else `back`, in place as it asked, else the active one, else the first, else another: mb_place_pick_anchor) while one of the app's
// is active, else the pointer's (`at_cursor`: always); a run nobody looks at, beside its windows as though active, else
// on the first window's monitor (else the first monitor), never where the person running it left the pointer.
static int linux_place_target(int back, int at_cursor, int from_wid, LinuxPlaceTarget *t) {
  memset(t, 0, sizeof *t);
  GdkDisplay *disp = gdk_display_get_default();
  if (!disp || !GDK_IS_X11_DISPLAY(disp)) return 0;
  unsigned char ok[MB_WINS];
  int active = -1;
  for (int k = 0; k < MB_WINS; k++) {
    ok[k] = (unsigned char)linux_place_anchor_ok(k);
    if (active < 0 && win_slots[k].win && !win_slots[k].closing && gtk_window_is_active(GTK_WINDOW(win_slots[k].win)))
      active = k;
  }
  int anchor = mb_place_pick_anchor_from(active >= 0 || looked_at_run(), at_cursor, from_wid, ok, MB_WINS, back, active);
  if (anchor >= 0 && !linux_x11_place_rect(&win_slots[anchor], &t->anchor)) anchor = -1;
  GdkMonitor *mon = NULL;
  if (anchor >= 0) {
    mon = gdk_display_get_monitor_at_surface(disp, gtk_native_get_surface(GTK_NATIVE(win_slots[anchor].win)));
    if (mon) g_object_ref(mon);
  }
  double rx = 0.0, ry = 0.0;
  if (!mon && !at_cursor && looked_at_run() && win_slots[0].win && gtk_widget_get_realized(win_slots[0].win)) {
    mon = gdk_display_get_monitor_at_surface(disp, gtk_native_get_surface(GTK_NATIVE(win_slots[0].win)));
    if (mon) g_object_ref(mon);
  }
  if (!mon && (at_cursor || !looked_at_run()) && mb_linux_x11_query_root_pointer(disp, &rx, &ry))
    mon = mb_linux_monitor_at_point(disp, rx, ry, 1, NULL, NULL);
  if (!mon) {
    GListModel *ms = gdk_display_get_monitors(disp);
    if (ms && g_list_model_get_n_items(ms) > 0) mon = GDK_MONITOR(g_list_model_get_item(ms, 0));
  }
  if (!mon) return 0;
  GdkRectangle bounds, work;
  int ok_rect = mb_linux_monitor_rect(mon, 0, &bounds) && mb_linux_monitor_rect(mon, 1, &work);
  g_object_unref(mon);
  if (!ok_rect) return 0;
  t->bounds = (MbPlaceRect){bounds.x, bounds.y, bounds.width, bounds.height};
  t->work = (MbPlaceRect){work.x, work.y, work.width, work.height};
  t->has_anchor = anchor >= 0;
  linux_place_margin_any(anchor >= 0 ? anchor : 0, &t->margin_w, &t->margin_h);
  return 1;
}

static int linux_place_target_saved(const WinSlot *o, int at_cursor, int restore_screen, int fallback_w,
                                    int fallback_h, LinuxPlaceTarget *t) {
  memset(t, 0, sizeof *t);
  if (!o || at_cursor || !restore_screen || !mb_role_set(&o->size_role) || role_same(o)) return 0;
  GdkDisplay *disp = gdk_display_get_default();
  if (!disp || !GDK_IS_X11_DISPLAY(disp)) return 0;
  int px = 0, py = 0, fw = 0, fh = 0;
  if (!mb_linux_places_find_role_frame(&places_kept, o->size_role.key, &px, &py, &fw, &fh)) return 0;
  double margin_w = 0.0, margin_h = 0.0;
  linux_place_margin_any(0, &margin_w, &margin_h);
  int decorated = !o->panel && !o->borderless;
  double mw = decorated ? margin_w : 0.0, mh = decorated ? margin_h : 0.0;
  MbPlaceRect saved_was;
  if (fw > 0 && fh > 0) {
    saved_was = (MbPlaceRect){(double)px, (double)py, (double)fw, (double)fh};
  } else {
    int cw = fallback_w, ch = fallback_h;
    int at = mb_role_index(&roles_kept, &o->size_role);
    if (at >= 0 && mb_role_valid(roles_kept.sizes[at].w, roles_kept.sizes[at].h)) {
      cw = roles_kept.sizes[at].w;
      ch = roles_kept.sizes[at].h;
    }
    if (cw <= 0 || ch <= 0) return 0;
    saved_was = (MbPlaceRect){(double)px, (double)py, (double)cw + mw, (double)ch + mh};
  }
  GListModel *ms = gdk_display_get_monitors(disp);
  if (!ms) return 0;
  guint n_items = g_list_model_get_n_items(ms);
  if (n_items == 0 || n_items > (guint)G_MAXINT) return 0;
  MbPlaceRect stack_b[16], stack_w[16];
  MbPlaceRect *bounds = n_items <= 16 ? stack_b : (MbPlaceRect *)g_try_malloc_n(n_items, sizeof *bounds);
  MbPlaceRect *works = n_items <= 16 ? stack_w : (MbPlaceRect *)g_try_malloc_n(n_items, sizeof *works);
  if (!bounds || !works) {
    if (bounds && bounds != stack_b) g_free(bounds);
    if (works && works != stack_w) g_free(works);
    return 0;
  }
  int count = 0;
  for (guint i = 0; i < n_items; i++) {
    GdkMonitor *mon = GDK_MONITOR(g_list_model_get_item(ms, i));
    if (!mon) continue;
    GdkRectangle b, wk;
    if (mb_linux_monitor_rect(mon, 0, &b) && mb_linux_monitor_rect(mon, 1, &wk)) {
      bounds[count] = (MbPlaceRect){b.x, b.y, b.width, b.height};
      works[count] = (MbPlaceRect){wk.x, wk.y, wk.width, wk.height};
      count++;
    }
    g_object_unref(mon);
  }
  int matched = 0;
  int idx = mb_place_pick_secondary_screen(at_cursor, restore_screen, 0, 1, saved_was, bounds, works, count, -1,
                                           &matched);
  int ok = 0;
  if (matched && idx >= 0 && idx < count) {
    t->bounds = bounds[idx];
    t->work = works[idx];
    t->has_anchor = 0;
    t->saved_matched = 1;
    t->margin_w = margin_w;
    t->margin_h = margin_h;
    ok = 1;
  }
  if (bounds != stack_b) g_free(bounds);
  if (works != stack_w) g_free(works);
  return ok;
}
#else
static int linux_place_target(int back, int at_cursor, int from_wid, LinuxPlaceTarget *t) {
  (void)back, (void)at_cursor, (void)from_wid;
  memset(t, 0, sizeof *t);
  return 0;
}
static int linux_place_target_saved(const WinSlot *o, int at_cursor, int restore_screen, int fallback_w,
                                    int fallback_h, LinuxPlaceTarget *t) {
  (void)o, (void)at_cursor, (void)restore_screen, (void)fallback_w, (void)fallback_h;
  memset(t, 0, sizeof *t);
  return 0;
}
static void linux_hold_least(WinSlot *o, const MbPlaceRect *area) { (void)o, (void)area; }
static void linux_place_track_frame(WinSlot *o) { (void)o; }
#endif

// Match GTK's should_remember_size. In particular, tiling can affect just one edge.
static int role_normal(const WinSlot *o, GdkSurface *surf) {
  return !o->closing && gtk_widget_get_mapped(o->win) && surf && GDK_IS_TOPLEVEL(surf) &&
         !(gdk_toplevel_get_state(GDK_TOPLEVEL(surf)) &
           (GDK_TOPLEVEL_STATE_MAXIMIZED | GDK_TOPLEVEL_STATE_FULLSCREEN | GDK_TOPLEVEL_STATE_MINIMIZED |
            GDK_TOPLEVEL_STATE_TILED | GDK_TOPLEVEL_STATE_LEFT_TILED | GDK_TOPLEVEL_STATE_RIGHT_TILED |
            GDK_TOPLEVEL_STATE_TOP_TILED | GDK_TOPLEVEL_STATE_BOTTOM_TILED));
}

// GTK's default size follows normal resizes. Capture it while mapped, before teardown.
static void role_resized(GtkWindow *win, GParamSpec *prop, gpointer data) {
  (void)prop;
  int wid = win_of_key(data);
  if (wid < 0 || !role_normal(&win_slots[wid], gtk_native_get_surface(GTK_NATIVE(win)))) return;
  int w, h;
  gtk_window_get_default_size(win, &w, &h);
  if (wid == 0) {
    if (mb_role_valid(w, h)) win_slots[0].primary_w = w, win_slots[0].primary_h = h;
    int px = 0, py = 0;
    if (linux_x11_read_frame_pos(win_slots[0].win, &px, &py)) {
      win_slots[0].place_x = px;
      win_slots[0].place_y = py;
      win_slots[0].place_has_pos = 1;
    }
    return;
  }
  MbRoleSize *s = &win_slots[wid].size_role;
  if (mb_role_valid(w, h)) s->w = w, s->h = h;
}

#ifdef GDK_WINDOWING_X11
// X11 can deliver ConfigureNotify and WM_DELETE_WINDOW before GTK's next layout.
// Keep the uncommitted size separate: a subsequent state change may invalidate it.
static gboolean role_configure(GdkDisplay *display, XEvent *e, gpointer unused) {
  (void)unused;
  if (e->type != ConfigureNotify || e->xconfigure.event != e->xconfigure.window) return FALSE;
  G_GNUC_BEGIN_IGNORE_DEPRECATIONS
  GdkSurface *surf = gdk_x11_surface_lookup_for_display(display, e->xconfigure.window);
  G_GNUC_END_IGNORE_DEPRECATIONS
  if (!surf || !g_object_get_data(G_OBJECT(surf), "mb-role-watched")) return FALSE;
  int wid = win_of_key(g_object_get_data(G_OBJECT(surf), "mb-role-window"));
  if (wid < 0) return FALSE;
  WinSlot *o = &win_slots[wid];
  if (role_normal(o, surf) && surf == gtk_native_get_surface(GTK_NATIVE(o->win))) {
    int scale = o->normal_scale;
    if (scale > 0 && scale == gdk_surface_get_scale_factor(surf)) {
      o->pending_w = (e->xconfigure.width + scale - 1) / scale - o->shadow_w;
      o->pending_h = (e->xconfigure.height + scale - 1) / scale - o->shadow_h;
    }
    int px = 0, py = 0;
    if (linux_x11_read_frame_pos(o->win, &px, &py)) {
      o->place_x = px;
      o->place_y = py;
      o->place_has_pos = 1;
      linux_place_track_frame(o);
    }
  }
  return FALSE;
}

static void role_layout(GdkSurface *surf, int width, int height, gpointer data) {
  int wid = win_of_key(data);
  if (wid < 0) return;
  WinSlot *o = &win_slots[wid];
  o->pending_w = o->normal_scale = 0;
  if (!role_normal(o, surf)) return;
  // Only a committed, normal layout gives a matching surface and GTK default size.
  int w, h;
  gtk_window_get_default_size(GTK_WINDOW(o->win), &w, &h);
  if (!mb_role_valid(w, h) || w > width || h > height) return;
  o->shadow_w = width - w;
  o->shadow_h = height - h;
  o->normal_scale = gdk_surface_get_scale_factor(surf);
  if (wid == 0) o->primary_w = w, o->primary_h = h;
  int px = 0, py = 0;
  if (linux_x11_read_frame_pos(o->win, &px, &py)) {
    o->place_x = px;
    o->place_y = py;
    o->place_has_pos = 1;
    linux_place_track_frame(o);
  }
}

static void role_state(GdkSurface *surf, GParamSpec *prop, gpointer data) {
  (void)prop;
  int wid = win_of_key(data);
  if (wid < 0) return;
  WinSlot *o = &win_slots[wid];
  if (wid == 0 && o->win && gtk_widget_get_mapped(o->win) && GDK_IS_TOPLEVEL(surf)) {
    GdkToplevelState st = gdk_toplevel_get_state(GDK_TOPLEVEL(surf));
    if (!(st & GDK_TOPLEVEL_STATE_MINIMIZED)) {
      o->primary_maximized = (st & GDK_TOPLEVEL_STATE_MAXIMIZED) ? 1 : 0;
    }
  }
  if (!role_normal(o, surf)) o->pending_w = o->normal_scale = 0;
}
#endif

static void primary_state_wayland(GdkSurface *surf, GParamSpec *prop, gpointer data) {
  (void)prop;
  (void)data;
  WinSlot *o = &win_slots[0];
  if (!o->win || !gtk_widget_get_mapped(o->win) || !GDK_IS_TOPLEVEL(surf)) return;
  GdkToplevelState st = gdk_toplevel_get_state(GDK_TOPLEVEL(surf));
  if (!(st & GDK_TOPLEVEL_STATE_MINIMIZED)) {
    o->primary_maximized = (st & GDK_TOPLEVEL_STATE_MAXIMIZED) ? 1 : 0;
  }
}

static void role_watch(GdkSurface *surf, gpointer key) {
#ifdef GDK_WINDOWING_X11
  if (GDK_IS_X11_SURFACE(surf)) {
    GdkDisplay *display = gdk_surface_get_display(surf);
    if (!g_signal_handler_find(display, G_SIGNAL_MATCH_FUNC, 0, 0, NULL, G_CALLBACK(role_configure), NULL))
      g_signal_connect(display, "xevent", G_CALLBACK(role_configure), NULL);
    g_object_set_data(G_OBJECT(surf), "mb-role-watched", GINT_TO_POINTER(1));
    g_object_set_data(G_OBJECT(surf), "mb-role-window", key);
    g_signal_connect_after(surf, "layout", G_CALLBACK(role_layout), key);
    g_signal_connect(surf, "notify::state", G_CALLBACK(role_state), key);
    return;
  }
#endif
  if (win_of_key(key) == 0) {
    g_signal_connect(surf, "notify::state", G_CALLBACK(primary_state_wayland), NULL);
  }
}

static MbRoleSize role_now(const WinSlot *o) {
  MbRoleSize size = o->size_role;
#ifdef GDK_WINDOWING_X11
  if (mb_role_valid(o->pending_w, o->pending_h) && role_normal(o, gtk_native_get_surface(GTK_NATIVE(o->win))))
    size.w = o->pending_w, size.h = o->pending_h;
#endif
  return size;
}

// a window beside the first about to close by its person (gtk_window_destroy, the app's own close, asks nobody)
static gboolean beside_close(GtkWindow *win, gpointer data) {
  (void)win;
  int back = win_in(data);
  if (back < 0) return FALSE;
  int kept = window_close_cb && !window_close_cb(win_active);
  win_put_back(back);
  return kept;
}

static gboolean role_close(GtkWindow *win, gpointer data) {
  (void)win;
  int wid = win_of_key(data);
  if (wid == 0) {
    primary_place_keep(0);
    return FALSE;
  }
  if (wid > 0) {
    WinSlot *o = &win_slots[wid];
    o->size_role = role_now(o);
    if (role_normal(o, gtk_native_get_surface(GTK_NATIVE(o->win)))) {
      int px = 0, py = 0;
      if (linux_x11_read_frame_pos(o->win, &px, &py)) {
        o->place_x = px;
        o->place_y = py;
        o->place_has_pos = 1;
        linux_place_track_frame(o);
      }
    }
  }
  return FALSE;
}

static void primary_place_watch_win(GtkWidget *win) {
  if (!win || !primary_place_enabled()) return;
  g_signal_connect(win, "close-request", G_CALLBACK(role_close), win_key(0));
  g_signal_connect(win, "notify::default-width", G_CALLBACK(role_resized), win_key(0));
  g_signal_connect(win, "notify::default-height", G_CALLBACK(role_resized), win_key(0));
}

static void primary_place_keep(int quitting) {
  if (!primary_place_enabled()) return;
  WinSlot *o = &win_slots[0];
  if (!o->win) return;
  GdkSurface *surf = gtk_native_get_surface(GTK_NATIVE(o->win));
  if (role_normal(o, surf)) {
    int w = 0, h = 0;
    gtk_window_get_default_size(GTK_WINDOW(o->win), &w, &h);
#ifdef GDK_WINDOWING_X11
    if (mb_role_valid(o->pending_w, o->pending_h)) w = o->pending_w, h = o->pending_h;
#endif
    if (mb_role_valid(w, h)) o->primary_w = w, o->primary_h = h;
    int px = 0, py = 0;
    if (linux_x11_read_frame_pos(o->win, &px, &py)) {
      o->place_x = px;
      o->place_y = py;
      o->place_has_pos = 1;
    }
    o->primary_maximized = 0;
  } else if (gtk_widget_get_mapped(o->win) && surf && GDK_IS_TOPLEVEL(surf)) {
    GdkToplevelState st = gdk_toplevel_get_state(GDK_TOPLEVEL(surf));
    if (!(st & GDK_TOPLEVEL_STATE_MINIMIZED)) {
      o->primary_maximized = (st & GDK_TOPLEVEL_STATE_MAXIMIZED) ? 1 : 0;
    }
  }
  if (!mb_role_valid(o->primary_w, o->primary_h)) return;
  if (mb_linux_places_keep_primary(&places_kept, o->primary_w, o->primary_h, o->place_has_pos, o->place_x, o->place_y,
                                   o->primary_maximized) > 0) {
    places_changed = 1;
    if (!quitting) places_save(0);
  }
}

static int32_t linux_monitor_bounds(int32_t wid, int work_area, double *out4);

static void primary_place_apply_maximize(void) {
  WinSlot *o = &win_slots[0];
  if (o->win && o->primary_maximize_pending) {
    o->primary_maximize_pending = 0;
    gtk_window_maximize(GTK_WINDOW(o->win));
  }
}

// The first window's kept size (and place, maximized state) put on it. `defer`: where its place is not usable (none
// kept, or on a monitor no longer there), its size left as kept, for the pointer's monitor to hold it (mb_host_run),
// never held first to another monitor's work area.
static int primary_place_restore(int defer) {
  if (!primary_place_enabled() || !places_kept.primary.valid) return 0;
  WinSlot *o = &win_slots[0];
  if (!o->win || !mb_role_valid(places_kept.primary.w, places_kept.primary.h)) return 0;
  int w = places_kept.primary.w;
  int h = places_kept.primary.h;
  double area[4] = {0, 0, 0, 0};
  int have_area = 0;
  if (places_kept.primary.has_pos &&
      linux_place_validate_pos(places_kept.primary.x, places_kept.primary.y, w, h, area)) {
    have_area = 1;
    o->place_pos_pending = 1;
    o->place_has_pos = 1;
    o->place_x = places_kept.primary.x;
    o->place_y = places_kept.primary.y;
  } else {
    have_area = defer ? 0 : linux_monitor_bounds(0, 1, area);
  }
  if (have_area && area[2] > 0.0 && area[3] > 0.0) {
    if (o->min_w > 0 || o->min_h > 0) {
      gtk_widget_realize(o->win);
      int mw = 0, mh = 0, cw = 0, ch = 0;
      gtk_widget_get_size_request(o->area, &cw, &ch);
      gtk_widget_measure(o->win, GTK_ORIENTATION_HORIZONTAL, -1, &mw, NULL, NULL, NULL);
      gtk_widget_measure(o->win, GTK_ORIENTATION_VERTICAL, -1, &mh, NULL, NULL, NULL);
      if (mw > area[2]) cw = MAX(1, cw - (mw - (int)area[2]));
      if (mh > area[3]) ch = MAX(1, ch - (mh - (int)area[3]));
      gtk_widget_set_size_request(o->area, cw, ch);
      w = MAX(w, mw);
      h = MAX(h, mh);
    }
    if (w > area[2]) w = (int)area[2];
    if (h > area[3]) h = (int)area[3];
  }
  if (o->place_pos_pending && !linux_place_validate_pos(o->place_x, o->place_y, w, h, NULL)) {
    o->place_pos_pending = 0;
    o->place_has_pos = 0;
  }
  gtk_window_set_default_size(GTK_WINDOW(o->win), w, h);
  held_w = w;
  held_h = h;
  o->primary_w = w;
  o->primary_h = h;
  o->primary_maximized = (int)places_kept.primary.maximized;
  o->primary_maximize_pending = o->primary_maximized;
  return 1;
}

static void role_keep(const WinSlot *o, int quitting) {
  if (!o->win || o->closing || !mb_role_set(&o->size_role)) return;
  const WinSlot *same = role_same(o);
  if (same && (!quitting || same->opened > o->opened)) return;
  MbRoleSize size = role_now(o);
  if (mb_role_keep(&roles_kept, &size) >= 0) {
    roles_changed = 1;
    if (!quitting) role_save(0);
  }
  if (o->place_has_pos &&
      mb_linux_places_keep_role_frame(&places_kept, o->size_role.key, o->place_x, o->place_y, o->place_fw,
                                      o->place_fh) > 0) {
    places_changed = 1;
    if (!quitting) places_save(0);
  }
}

static void roles_on_quit(void) {
  primary_place_keep(1);
  for (int k = 1; k < MB_WINS; k++) role_keep(&win_slots[k], 1);
  role_save(1);
  places_save(1);
}

static int32_t linux_monitor_bounds(int32_t wid, int work_area, double *out4);
// The size a window of a role opens at: the newest of the role's (wherever it is), else the role's kept size; held to
// `work` (the target monitor's work area, less the window's frame) where one is given, else the first window's
// monitor's. Its role's kept place (places_kept: its frame's top-left, kept across runs) in `saved` where no other of
// the role is open: role_place_on takes it again only where it was on the target monitor (window_place.h).
static void role_kept(WinSlot *o, int *w, int *h, const MbPlaceRect *work, MbPlaceRect *saved,
                      MbPlaceRect *saved_was) {
  const WinSlot *same = role_same(o);
  int at = same ? -1 : mb_role_index(&roles_kept, &o->size_role);
  if (same || at >= 0) {
    MbRoleSize size = same ? role_now(same) : roles_kept.sizes[at];
    if (mb_role_valid(size.w, size.h)) {
      *w = size.w;
      *h = size.h;
    }
  }
  int px = 0, py = 0, fw = 0, fh = 0;
  if (saved && !same && !o->frame_pending &&
      mb_linux_places_find_role_frame(&places_kept, o->size_role.key, &px, &py, &fw, &fh)) {
    saved->x = px, saved->y = py;
    saved->w = *w, saved->h = *h;
    // (its whole frame as it was, where it was kept with it: which monitor it was on, as a live window's is told)
    if (saved_was && fw > 0 && fh > 0) saved_was->x = px, saved_was->y = py, saved_was->w = fw, saved_was->h = fh;
  }
  if (!same && at < 0) return;
  double area[4];
  if (work) area[0] = work->x, area[1] = work->y, area[2] = work->w, area[3] = work->h;
  if (work || linux_monitor_bounds(same ? (int)(same - win_slots) : 0, 1, area)) {
    // GTK enforces the canvas minimum plus theme padding even when the
    // default fits. Reduce only a request that cannot fit this work area.
    if (o->min_w > 0 || o->min_h > 0) {
      gtk_widget_realize(o->win);
      int mw, mh, cw, ch;
      gtk_widget_get_size_request(o->area, &cw, &ch);
      gtk_widget_measure(o->win, GTK_ORIENTATION_HORIZONTAL, -1, &mw, NULL, NULL, NULL);
      gtk_widget_measure(o->win, GTK_ORIENTATION_VERTICAL, -1, &mh, NULL, NULL, NULL);
      if (mw > area[2]) cw = MAX(1, cw - (mw - (int)area[2]));
      if (mh > area[3]) ch = MAX(1, ch - (mh - (int)area[3]));
      gtk_widget_set_size_request(o->area, cw, ch);
      *w = MAX(*w, mw);
      *h = MAX(*h, mh);
    }
    if (*w > area[2]) *w = (int)area[2];
    if (*h > area[3]) *h = (int)area[3];
  }
}

static void role_place_on(WinSlot *o, int wid, const LinuxPlaceTarget *t, int beside_ok, const MbPlaceRect *saved,
                          const MbPlaceRect *saved_was, int *w, int *h) {
  // (a panel or a borderless window: no decorations of its own, no margin)
  int decorated = o->win && !o->panel && !o->borderless && gtk_window_get_decorated(GTK_WINDOW(o->win));
  double margin_w = decorated ? t->margin_w : 0, margin_h = decorated ? t->margin_h : 0;
  MbPlaceIn in;
  memset(&in, 0, sizeof in);
  in.bounds = t->bounds;
  in.work = t->work;
  in.want_w = *w + margin_w, in.want_h = *h + margin_h;
  in.least_w = o->min_w > 0 ? o->min_w + margin_w : 0;
  in.least_h = o->min_h > 0 ? o->min_h + margin_h : 0;
  in.same_step = 28;
  in.anchor_step = mb_place_anchor_step(wid, 1.0);
#ifdef GDK_WINDOWING_X11
  // (the newest live window of its role on the target: the one it cascades from)
  const WinSlot *beside = NULL;
  if (mb_role_set(&o->size_role))
    for (int k = 1; k < MB_WINS; k++) {
      const WinSlot *other = &win_slots[k];
      MbPlaceRect r;
      if (other == o || !other->win || other->closing || !mb_role_same(&o->size_role, &other->size_role)) continue;
      if ((beside && other->opened <= beside->opened) || !linux_x11_place_rect(other, &r)) continue;
      if (mb_place_on_target(in.bounds, r)) beside = other, in.same = r;
    }
  in.has_same = beside != NULL;
#endif
  if (saved && mb_place_rect_ok(*saved)) {
    in.has_saved = 1;
    in.saved = (MbPlaceRect){saved->x, saved->y, in.want_w, in.want_h};
    // (its frame as it was kept, else, kept before frames were (version 1), its size with this window's margin)
    in.saved_was = saved_was && mb_place_rect_ok(*saved_was)
                       ? *saved_was
                       : (MbPlaceRect){saved->x, saved->y, saved->w + margin_w, saved->h + margin_h};
    in.saved_matched = t->saved_matched;
  }
  if (beside_ok && t->has_anchor) in.has_anchor = 1, in.anchor = t->anchor;
  MbPlaceRect at;
  mb_place_window(&in, &at);
  // (its default size what its frame was held to: GTK makes the surface at it, so only its place is moved to)
  *w = MAX(1, (int)lround(at.w - margin_w));
  *h = MAX(1, (int)lround(at.h - margin_h));
  o->place_work = t->work;
  o->place_check = 1;
  o->frame_pending = 1;
  o->frame_has_coords = 1;
  o->frame_move_only = 1;
  o->frame_x = round(at.x);
  o->frame_y = round(at.y);
  o->frame_req_w = at.w;
  o->frame_req_h = at.h;
}

static void win_closed(GtkWidget *w, gpointer data) {
  (void)w;
  int wid = win_of_key(data);
  if (wid <= 0) return;
  if (win_active == wid) win_use(0);
  mb_views_forget(wid);
  WinSlot *o = &win_slots[wid];
  role_keep(o, 0);
  linux_place_cancel(o);
  // (in the run's context: the first's canvas, or, the first hidden, another window's, else its own yet)
  GtkWidget *with = area_with_context(wid);
  if (!with && o->area && gtk_widget_get_realized(o->area) && gtk_gl_area_get_context(GTK_GL_AREA(o->area)))
    with = o->area;
  if (with) {
    gtk_gl_area_make_current(GTK_GL_AREA(with));
    mb_render_forget(wid);
  }
  if (o->defer_hide_id) {
    g_source_remove(o->defer_hide_id);
    o->defer_hide_id = 0;
  }
  if (o->defer_remap_id) {
    g_source_remove(o->defer_remap_id);
    o->defer_remap_id = 0;
  }
  mb_linux_wayland_layer_unregister_slot(wid);
  g_free(o->ime_words);
  g_free(o->tip_text);
  mb_hit_rects_free(&o->hit_rects);
  if (o->im) g_object_unref(o->im);
  unsigned gen = o->gen;
  int was_app_closing = o->closing;
  memset(o, 0, sizeof *o);
  o->gen = gen;  // (kept: what still comes keyed by this opening meets a closed slot, then the next opening's number)
  o->scale = 1;
  o->paced_at = -1.0;
  mb_wake_slots_drop(&wakes, (int)(o - win_slots));
  if (mb_win_close_should_tell(was_app_closing)) {
    unsigned cgen = mb_win_gen_next(&win_close_gen_next);
    o->close_tell_pending = 1;
    o->close_tell_gen = cgen;
    g_idle_add_full(G_PRIORITY_HIGH_IDLE, win_closed_told, GINT_TO_POINTER(mb_win_key(wid, cgen)), NULL);
  } else {
    g_idle_add_full(G_PRIORITY_HIGH_IDLE, win_closed_told, GINT_TO_POINTER(0), NULL);
  }
}

// A window of this run (@hostapi.window_open_id): its id, 0 where none. `what` a spec (a JSON object: role, title, w,
// h, minW, minH, inset, each left out as the first's), else the app's words for what it shows. As large as the first
// is now, its title the first's, its top row the app's as the first's, but for what the spec says; one of a role as
// large as the last of the role was as it closed (roles_kept: GTK 4 places no window itself, the desktop places it, so
// a second of a role is set where the desktop sets it, not down and to the right of the one before). Its first
// picture on the screen its first frame (canvas_snapshot, drawn in the snapshot of the window's first frame).
static int parse_linux_window_level(const jv *v, int def) {
  if (!v) return def;
  if (v->kind == 'n') {
    int lv = (int)lround(v->n);
    if (lv < 0) lv = 0;
    if (lv > 3) lv = 3;
    return lv;
  }
  if (v->kind == 's' && v->s) {
    if (!strcmp(v->s, "normal")) return 0;
    if (!strcmp(v->s, "floating")) return 1;
    if (!strcmp(v->s, "main_menu")) return 2;
    if (!strcmp(v->s, "status") || !strcmp(v->s, "popUpMenu") || !strcmp(v->s, "screenSaver")) return 3;
  }
  return def;
}

static int win_open(moonbit_string_t what) {
  WinSlot *first = &win_slots[0];
  // (the run's context made: the first's canvas realized, or, the first hidden, another window's)
  if (!first->win || !area_with_context(-1)) return 0;
  int wid = 0;
  for (int k = 1; k < MB_WINS; k++)
    if (mb_win_slot_can_open(win_slots[k].win != NULL, win_slots[k].close_tell_pending)) {
      wid = k;
      break;
    }
  if (!wid) return 0;
  // (its spec, where `what` is one)
  char *u = what ? utf8(what) : NULL;
  jv spec;
  memset(&spec, 0, sizeof spec);
  const char *at = u;
  if (u && u[0] == '{' && !jparse(&at, &spec, 0)) {
    jv_free(&spec);
    memset(&spec, 0, sizeof spec);
  }
  const jv *overlay_v = jget(&spec, "overlay");
  if (overlay_v && overlay_v->kind == 't') {
    jv_free(&spec);
    g_free(u);
    return 0;
  }
  const jv *inset_v = jget(&spec, "inset");
  int back = win_active;
  WinSlot *o = &win_slots[wid];
  memset(o, 0, sizeof *o);
  o->gen = mb_win_gen_next(&win_gen_next);  // (this opening's: its handlers keyed by it, win_key)
  o->scale = first->scale;
  o->paced_at = -1.0;
  mb_wake_slots_drop(&wakes, wid);
  o->min_w = jnum(&spec, "minW", 0) > 0 ? jnum(&spec, "minW", 0) : setup_min_w;
  o->min_h = jnum(&spec, "minH", 0) > 0 ? jnum(&spec, "minH", 0) : setup_min_h;
  const jv *panel_v = jget(&spec, "panel");
  int panel = panel_v && panel_v->kind == 't';
  const jv *borderless_v = jget(&spec, "borderless");
  int borderless = !panel && borderless_v && borderless_v->kind == 't';
  int desired_level = parse_linux_window_level(jget(&spec, "level"), panel ? 3 : 0);
  const jv *no_act_v = jget(&spec, "noActivate");
  int no_activate = (no_act_v && no_act_v->kind == 't') ? 1 : 0;
  const jv *ign_v = jget(&spec, "ignoresMouseEvents");
  int ignores_mouse = (ign_v && ign_v->kind == 't') ? 1 : 0;
  const jv *vis_v = jget(&spec, "visible");
  int want_visible = !(vis_v && vis_v->kind == 'f');
  o->inset = (panel || borderless)
                 ? 0
                 : (inset_v && (inset_v->kind == 't' || inset_v->kind == 'f') ? inset_v->kind == 't' : setup_inset);
  o->panel = panel;
  o->borderless = borderless;
  o->desired_level = desired_level;
  o->no_activate = no_activate;
  o->ignores_mouse = ignores_mouse;
  static int opened;
  o->opened = ++opened;
  o->refusals = (mb_text_refusals){0};
  o->win = gtk_window_new();
  if (panel || borderless) gtk_window_set_decorated(GTK_WINDOW(o->win), FALSE);
  win_use(wid);
  const char *title = jtext(&spec, "title");
  gtk_window_set_title(GTK_WINDOW(o->win), *title ? title : gtk_window_get_title(GTK_WINDOW(first->win)));
  int w = gtk_widget_get_width(first->win), h = gtk_widget_get_height(first->win);
  if (w <= 0) w = held_w;
  if (h <= 0) h = held_h;
  double spec_w = jnum(&spec, "w", 0), spec_h = jnum(&spec, "h", 0);
  if (spec_w > 0) w = (int)lround(spec_w);
  if (spec_h > 0) h = (int)lround(spec_h);
  double spec_x = jnum(&spec, "x", NAN), spec_y = jnum(&spec, "y", NAN);
  int place_given = isfinite(spec_x) || isfinite(spec_y);
  const jv *at_cursor_v = jget(&spec, "atCursor");
  int at_cursor = at_cursor_v && at_cursor_v->kind == 't';
  const jv *rs_v = jget(&spec, "restoreScreen");
  int restore_screen = rs_v && rs_v->kind == 't';
  const jv *from_v = jget(&spec, "fromWindow");
  int from_wid = from_v && from_v->kind == 'n' ? mb_place_from_wid(jnum(&spec, "fromWindow", -1.0)) : -1;
  mb_role_init(&o->size_role, jtext(&spec, "role"), panel, borderless, isfinite(spec_x) || isfinite(spec_y));
  // (first: one the app keeps is not to have its place kept as if it went)
  g_signal_connect(o->win, "close-request", G_CALLBACK(beside_close), win_key(wid));
  if (mb_role_set(&o->size_role)) {
    g_signal_connect(o->win, "close-request", G_CALLBACK(role_close), win_key(wid));
    g_signal_connect(o->win, "notify::default-width", G_CALLBACK(role_resized), win_key(wid));
    g_signal_connect(o->win, "notify::default-height", G_CALLBACK(role_resized), win_key(wid));
  }
  if (isfinite(spec_x) && isfinite(spec_y) && w > 0 && h > 0) {
    o->frame_pending = 1;
    o->frame_has_coords = 1;
    o->frame_x = spec_x;
    o->frame_y = spec_y;
    o->frame_req_w = (double)w;
    o->frame_req_h = (double)h;
  }
  gtk_window_set_default_size(GTK_WINDOW(o->win), w, h);
  jv_free(&spec);
  g_free(u);
  if (life_app) gtk_window_set_application(GTK_WINDOW(o->win), life_app);
  g_signal_connect(o->win, "notify::is-active", G_CALLBACK(on_active), win_key(wid));
  g_signal_connect(o->win, "notify::visible", G_CALLBACK(on_active), win_key(wid));
  g_signal_connect_after(o->win, "realize", G_CALLBACK(on_win_realize), win_key(wid));
  g_signal_connect_after(o->win, "map", G_CALLBACK(on_win_map), win_key(wid));
  g_signal_connect(o->win, "destroy", G_CALLBACK(win_closed), win_key(wid));
  linux_attach_focus_blur(o->win, wid);
  win_parts();
  // (where it opens, X11: the target monitor first, its size held to that monitor, then its place: window_place.h)
  LinuxPlaceTarget target;
  int placing = !place_given &&
                (linux_place_target_saved(o, at_cursor, restore_screen, w, h, &target) ||
                 linux_place_target(back, at_cursor, from_wid, &target));
  MbPlaceRect inner = {0, 0, 0, 0}, saved = {0, 0, 0, 0}, saved_was = {0, 0, 0, 0};
  if (placing) {
    inner = target.work;
    inner.w = MAX(1.0, inner.w - target.margin_w);
    inner.h = MAX(1.0, inner.h - target.margin_h);
  }
  if (placing) linux_hold_least(o, &inner);
  if (mb_role_set(&o->size_role)) role_kept(o, &w, &h, placing ? &inner : NULL, &saved, &saved_was);
  if (placing) role_place_on(o, wid, &target, !panel && !borderless, &saved, &saved_was, &w, &h);
  if (mb_role_set(&o->size_role) || placing) {
    gtk_window_set_default_size(GTK_WINDOW(o->win), w, h);
    if (mb_role_set(&o->size_role)) o->size_role.w = w, o->size_role.h = h;
  }
  drop_start();
  if (want_visible) {
    linux_apply_window_frame(wid);
    gtk_window_present(GTK_WINDOW(o->win));
    linux_apply_window_frame(wid);
    gtk_widget_grab_focus(o->area);
  } else {
    gtk_widget_realize(o->area);
    linux_apply_window_frame(wid);
  }
  schedule();
  win_put_back(back);
  return wid;
}

// The windows of this run (host_native.pion's `windows`): 0 whether they open in it (yes, but in a window that is a run
// of its own, INVAR_WINDOW), 1 one opened, 2 one to the front, 3 one closed by the app, 4 the window in place now, 5 a
// window's title set to `what` (`wid` -1: the window in place's). 2 with `wid` 0 brings the first back (put away or
// hidden: bring_back).
static gboolean win_close_later(gpointer data) {
  // (the window it was asked of, never one opened in its slot meanwhile)
  int wid = win_of_key(data);
  if (wid > 0) gtk_window_destroy(GTK_WINDOW(win_slots[wid].win));
  return G_SOURCE_REMOVE;
}
int32_t mb_host_windows(int32_t op, int32_t wid, moonbit_string_t what) {
  GtkWidget *w = wid > 0 && wid < MB_WINS ? win_slots[wid].win : NULL;
  switch (op) {
    case 0: return !window_run();
    case 1: return win_open(what);
    case 2:
      if (wid == 0) {
        if (!win_slots[0].win) return 0;
        notice_front_seq++;
        bring_back();
        return 1;
      }
      if (!w) return 0;
      notice_front_seq++;
      gtk_window_unminimize(GTK_WINDOW(w));
      gtk_window_present(GTK_WINDOW(w));
      mb_linux_wayland_layer_request_focus(wid);
      return 1;
    // (closed after the frame the app asked it in: never in the middle of drawing it)
    case 3:
      if (w && !win_slots[wid].closing) {
        role_keep(&win_slots[wid], 0);
        win_slots[wid].closing = 1;
        g_idle_add_full(G_PRIORITY_HIGH_IDLE, win_close_later, win_key(wid), NULL);
      } else if (!w && wid > 0 && wid < MB_WINS && win_slots[wid].close_tell_pending) {
        win_slots[wid].close_tell_pending = 0;
      }
      return 0;
    case 4: return win_active;
    case 5: {
      int target = wid < 0 ? win_active : wid;
      GtkWidget *t = target >= 0 && target < MB_WINS ? win_slots[target].win : NULL;
      if (!t) return 0;
      char *title = utf8(what);
      gtk_window_set_title(GTK_WINDOW(t), title);
      g_free(title);
      return 1;
    }
    case 6:
      schedule();
      return 1;
    // (what window `wid` is now: 8 | win_state_bits, 0 none such)
    case 8: {
      // (| 4: the first closed by its person and put away, the app going on: hostapi::window_state_id)
      GtkWidget *t = wid >= 0 && wid < MB_WINS ? win_slots[wid].win : NULL;
      if (!t) return 0;
      int bits = win_state_bits(t);
      return 8 | bits | (wid == 0 && first_put_away() && !(bits & 1) ? 4 : 0);
    }
    // (the frame being built is put on no screen: one built while no window is shown, away_frame)
    case 11: return !presenting;
    // (the app run again: @hostapi.relaunch, linux_update.h)
    case 14: return relaunch();
    case 18: return linux_level_supported(gdk_display_get_default());
    case 9:
      if (!w) return 0;
      gtk_window_unminimize(GTK_WINDOW(w));
      gtk_window_present(GTK_WINDOW(w));
      mb_linux_wayland_layer_request_focus(wid);
      return 1;
    default: return 0;
  }
}

double mb_host_now(void) { return mb_now_ms(); }

double mb_host_wall_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_REALTIME, &t);
  return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}

// how far local time is ahead of UTC then, in minutes (@hostapi.utc_offset_min)
int32_t mb_host_utc_offset_min(double at_ms) {
  time_t s = (time_t)(at_ms / 1000.0);
  struct tm local;
  if (!localtime_r(&s, &local)) return 0;
  return (int32_t)(local.tm_gmtoff / 60);
}

double mb_host_event_time(void) { return -1; }

// What a pointer's event came from (@hostapi.event_finger): a touch screen's fingers come as touches (kinds 10-14,
// on_event_here), the pointer GTK makes of a touch dropped there, so every pointer's event is a mouse's, a
// touchpad's or a pen's.
int32_t mb_host_event_finger(void) { return 0; }
int32_t mb_host_event_stylus(double *out, int32_t len) {
  (void)out;
  (void)len;
  return 0;
}

// (how late the frame before reached the screen: not told here)
double mb_host_frame_late(void) { return 0; }

int32_t mb_host_platform(void) { return 5; }

// A frame asked for: of every window of the run where there are several, else the one.
void mb_host_request_frame(void) { schedule_all(); }

void mb_host_wake_now(void) { mb_app_wake(); }

double mb_host_display_hz(void);

// Scripted, driven, benched, recorded, or shot-taking runs stay unpaced so every frame advances deterministically.
// (INVAR_SCRIPT read here too, as win_app.c does: `script` is set only as the window runs, and the answer is kept from
// the first time it is asked, which may be before.)
static int looked_at_run(void) {
  static int cached = -1;
  if (cached >= 0) return cached;
  cached = (script || shot_dir || invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_BENCH") || invar_getenv("INVAR_DRIVE") ||
            invar_getenv("INVAR_DRIVE_B64") || invar_getenv("INVAR_SHOT_DIR") || invar_getenv("INVAR_WIN") || invar_getenv("INVAR_RECORD"))
               ? 1
               : 0;
  return cached;
}

// A frame for what moves on by the clock that needs fewer (@hostapi.frames_paced): wakes this window half a
// refresh before the target GTK frame-clock slot when display refresh is known, else schedules the next tick.
void mb_host_frames_paced(double hz) {
  if (ws->want_frame) return;
  if (looked_at_run() || building_for < 0.0) {
    schedule();
    return;
  }
  double top = mb_host_display_hz();
  int every = mb_frame_pace_every(top, hz);
  if (every <= 1) {
    schedule();
    return;
  }
  double wake_ms = mb_frame_pace_tick_wake_ms(1000.0 / top, every);
  double target = building_for + wake_ms;
  if (!isfinite(target)) {
    schedule();
    return;
  }
  if (ws->paced_at < 0.0 || target < ws->paced_at) ws->paced_at = target;
}

// (the loop waits no longer than it: run_loop)
void mb_host_wake_after(double ms) {
  if (!isfinite(ms)) return;
  if (ms < 0.0) ms = 0.0;
  double base = building_for >= 0.0 ? building_for : mb_now_ms();
  // (the window in place's, else the run's own)
  mb_wake_slots_ask(&wakes, ws && ws->win ? win_active : MB_WAKE_LOOSE, base + ms);
}

// (the frame as the app gave it, its groups' headers drawn out by the renderer as it takes it: groups.h)
void mb_host_present(float *buf, int32_t count, double r, double g, double b) {
  if (!presenting) return;  // (built while no window is on the screen: away_frame)
  gl_current();  // (the frame may have opened a web view)
  mb_render_present(buf, count, r, g, b);
  static int presented_first;
  if (!presented_first && win_active == 0 && !ws->refusals.upload_lost) {
    presented_first = 1;
    mb_start_mark("first frame presented");
  }
}

// What the input method was composing let go by the field itself (ime_let_go):
// reset the active GTK IM context while suppressing any synchronous reset callbacks.
void mb_host_ime_let_go(void) {
  if (!ws || !ws->im) return;
  if (!ws->ime_active && !ws->marked_len) return;
  ws->ime_resetting++;
  gtk_im_context_reset(ws->im);
  ws->ime_resetting--;
  ws->marked_len = 0;
}

void mb_host_ime_field_session(int32_t session) {
  if (!ws || ws->ime_field_session == session) return;
  ws->ime_field_session = session;
  ws->ime_focus_recovery_pending = session > 0;
  mb_host_ime_let_go();
}

void mb_host_set_ime(int32_t active, double x, double y, double w, double h, moonbit_string_t text, int32_t a,
                     int32_t b) {
  int was = ws->ime_active;
  ws->ime_active = active != 0;
  ws->caret[0] = x;
  ws->caret[1] = y;
  ws->caret[2] = w;
  ws->caret[3] = h;
  // the field's words and its selection, in UTF-8's bytes, for the input method's surrounding text
  g_free(ws->ime_words);
  ws->ime_words = utf8(text);
  int32_t n = Moonbit_array_length(text);
  ws->ime_sel_a = ws->ime_sel_b = 0;
  const char *p = ws->ime_words;
  for (int32_t i = 0; i < n && *p; p = g_utf8_next_char(p)) {
    if (i < a) ws->ime_sel_a = (int)(g_utf8_next_char(p) - ws->ime_words);
    if (i < b) ws->ime_sel_b = (int)(g_utf8_next_char(p) - ws->ime_words);
    i += g_utf8_get_char(p) >= 0x10000 ? 2 : 1;
  }
  int recover_focus = ws->ime_active && (!was || ws->ime_focus_recovery_pending);
  ws->ime_focus_recovery_pending = 0;
  if (recover_focus && ws->win && ws->area && gtk_window_is_active(GTK_WINDOW(ws->win))) {
    GtkWidget *fw = gtk_window_get_focus(GTK_WINDOW(ws->win));
    if (fw && fw != ws->area && mb_views_owns_focus(win_active, fw)) {
      gtk_widget_grab_focus(ws->area);
    }
  }
  if (ws->ime_active && !was) {
    gtk_event_controller_key_set_im_context(GTK_EVENT_CONTROLLER_KEY(ws->keys), ws->im);
    if (gtk_widget_has_focus(ws->area)) gtk_im_context_focus_in(ws->im);
  } else if (!ws->ime_active && was) {
    ws->ime_resetting++;
    gtk_im_context_reset(ws->im);
    ws->ime_resetting--;
    gtk_im_context_focus_out(ws->im);
    gtk_event_controller_key_set_im_context(GTK_EVENT_CONTROLLER_KEY(ws->keys), NULL);
    ws->marked_len = 0;
  }
  ime_place();
}

// no floating text menu of the system's here (the field's own keys and shortcuts do what it would)
void mb_host_text_menu(int32_t shown, double x, double y, double w, double h, int32_t can) {
  (void)shown, (void)x, (void)y, (void)w, (void)h, (void)can;
}

// the app's own items of a floating text menu (@hostapi.text_menu_own): no such menu here
void mb_host_text_menu_own(moonbit_string_t words) { (void)words; }

// no menu bar of the app's here
void mb_host_edit_can(int32_t can) { (void)can; }
void mb_host_selected_text(moonbit_string_t text) { (void)text; }

// whether the clipboard's words are the last secret this app copied, to be taken off (while the clipboard is the
// app's still: gdk_clipboard_is_local)
static GdkContentProvider *secret_prov = NULL;

int32_t mb_host_clipboard_files_supported(void) { return 1; }

static int64_t clipboard_generation;

static void clipboard_changed(GdkClipboard *cb, gpointer data) {
  (void)cb; (void)data;
  ++clipboard_generation;
}

static GdkClipboard *files_clipboard(void) {
  GdkDisplay *display = gdk_display_get_default();
  GdkClipboard *cb = display ? gdk_display_get_clipboard(display) : NULL;
  if (cb && !g_object_get_data(G_OBJECT(cb), "invar-clipboard-changed")) {
    g_signal_connect(cb, "changed", G_CALLBACK(clipboard_changed), NULL);
    g_object_set_data(G_OBJECT(cb), "invar-clipboard-changed", GINT_TO_POINTER(1));
    ++clipboard_generation;
  }
  return cb;
}

int64_t mb_host_clipboard_gen(void) {
  return files_clipboard() ? clipboard_generation : -1;
}

typedef struct {
  GPtrArray *files;
  GString *uris, *gnome;
} linux_clip_files;

void mb_host_clipboard_files_free(void *prepared) {
  linux_clip_files *list = prepared;
  g_ptr_array_unref(list->files);
  g_string_free(list->uris, TRUE);
  g_string_free(list->gnome, TRUE);
  g_free(list);
}

void *mb_host_clipboard_files_prepare(const char *paths) {
  if (!*paths) return NULL;
  linux_clip_files *list = g_new0(linux_clip_files, 1);
  list->files = g_ptr_array_new_with_free_func(g_object_unref);
  list->uris = g_string_new(NULL);
  list->gnome = g_string_new("copy");
  for (const char *p = paths; *p; p += strlen(p) + 1) {
    char *path = realpath(p, NULL);
    struct stat info;
    char *uri = path && !stat(path, &info) && S_ISREG(info.st_mode) ? g_filename_to_uri(path, NULL, NULL) : NULL;
    if (!uri) {
      free(path);
      mb_host_clipboard_files_free(list);
      return NULL;
    }
    g_ptr_array_add(list->files, g_file_new_for_path(path));
    g_string_append_printf(list->uris, "%s\r\n", uri);
    g_string_append_printf(list->gnome, "\n%s", uri);
    free(path);
    g_free(uri);
  }
  return list;
}

static GdkContentProvider *clipboard_bytes(const char *mime, GString *data) {
  GBytes *bytes = g_bytes_new(data->str, data->len);
  GdkContentProvider *provider = gdk_content_provider_new_for_bytes(mime, bytes);
  g_bytes_unref(bytes);
  return provider;
}

#include "file_drag_parse.h"

int32_t mb_host_start_file_drag(const uint8_t *paths_nul, int32_t paths_len, int32_t count,
                                const uint8_t *icon_png, int32_t icon_len) {
  FileDragPress *press = file_drag_press;
  if (!press || press->started || press->wid != win_active || !ws->win ||
      !mb_drag_paths_valid(paths_nul, paths_len, count)) return 0;
  GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(ws->win));
  GdkDevice *device = gdk_event_get_device(press->event);
  int button = ws->press_button;
  if (!surface || !device || device != ws->press_device ||
      !((button == 1 && ws->left_down) || (button == 3 && ws->right_down))) return 0;
  if (gdk_event_get_event_type(press->event) == GDK_MOTION_NOTIFY &&
      !(gdk_event_get_modifier_state(press->event) & (button == 1 ? GDK_BUTTON1_MASK : GDK_BUTTON3_MASK))) return 0;

  GPtrArray *files = g_ptr_array_new_with_free_func(g_object_unref);
  GString *uris = g_string_new(NULL);
  const char *p = (const char *)paths_nul;
  for (int32_t i = 0; i < count; ++i, p += strlen(p) + 1) {
    if (!g_path_is_absolute(p) || !g_file_test(p, G_FILE_TEST_EXISTS)) continue;
    GFile *file = g_file_new_for_path(p);
    g_ptr_array_add(files, file);
    char *uri = g_file_get_uri(file);
    g_string_append_printf(uris, "%s\r\n", uri);
    g_free(uri);
  }
  GdkDrag *drag = NULL;
  if (files->len) {
    GdkContentProvider *providers[2];
    size_t n = 0;
    providers[n++] = clipboard_bytes("text/uri-list", uris);
#if GTK_CHECK_VERSION(4, 8, 0)
    GdkFileList *list = gdk_file_list_new_from_array((GFile **)files->pdata, files->len);
    providers[n++] = gdk_content_provider_new_typed(GDK_TYPE_FILE_LIST, list);
    g_boxed_free(GDK_TYPE_FILE_LIST, list);
#endif
    GdkContentProvider *content = gdk_content_provider_new_union(providers, n);
    double x = ws->press_x, y = ws->press_y;
    gdk_event_get_position(press->event, &x, &y);
    drag = gdk_drag_begin(surface, device, content, GDK_ACTION_COPY, ws->press_x - x, ws->press_y - y);
    g_object_unref(content);
  }
  g_ptr_array_unref(files);
  g_string_free(uris, TRUE);
  if (!drag) return 0;
  press->started = button;
  if (button == 1) ws->left_down = 0;
  else ws->right_down = 0;
  if (icon_png && icon_len > 0) {
    GBytes *bytes = g_bytes_new(icon_png, (gsize)icon_len);
    GdkTexture *texture = gdk_texture_new_from_bytes(bytes, NULL);
    g_bytes_unref(bytes);
    if (texture) {
      gtk_drag_icon_set_from_paintable(drag, GDK_PAINTABLE(texture),
                                      gdk_texture_get_width(texture) / 2, gdk_texture_get_height(texture) / 2);
      g_object_unref(texture);
    }
  }
  g_object_unref(drag);
  return 1;
}

#ifdef GDK_WINDOWING_WAYLAND
// While unfocused, GTK can miss another client's selection and accept a local
// provider even when the compositor rejects our old input serial. An embedded
// host's active window need not be one of the framework's window slots.
static gboolean clipboard_has_active_window(GdkDisplay *display) {
  GListModel *windows = gtk_window_get_toplevels();
  for (guint i = 0, n = g_list_model_get_n_items(windows); i < n; ++i) {
    GtkWindow *window = g_list_model_get_item(windows, i);
    gboolean active = gtk_widget_get_display(GTK_WIDGET(window)) == display && gtk_window_is_active(window);
    g_object_unref(window);
    if (active) return TRUE;
  }
  return FALSE;
}
#endif

int32_t mb_host_clipboard_files_publish(void *prepared, int64_t expected) {
#ifdef GDK_WINDOWING_WAYLAND
  GdkDisplay *display = gdk_display_get_default();
  if (display && GDK_IS_WAYLAND_DISPLAY(display) && !clipboard_has_active_window(display)) return 0;
#endif
  GdkClipboard *cb = files_clipboard();
  if (!cb || !prepared) return 0;
  linux_clip_files *list = prepared;
  GdkContentProvider *providers[3];
  size_t count = 0;
  providers[count++] = clipboard_bytes("text/uri-list", list->uris);
  providers[count++] = clipboard_bytes("x-special/gnome-copied-files", list->gnome);
#if GTK_CHECK_VERSION(4, 8, 0)
  // Supply the native type for same-process Ctrl+V. GTK 4.6 only has the URI deserializer.
  GdkFileList *files = gdk_file_list_new_from_array((GFile **)list->files->pdata, list->files->len);
  providers[count++] = gdk_content_provider_new_typed(GDK_TYPE_FILE_LIST, files);
  g_boxed_free(GDK_TYPE_FILE_LIST, files);
#endif
  GdkContentProvider *provider = gdk_content_provider_new_union(providers, count);
  gboolean ok = (expected < 0 || expected == clipboard_generation) && gdk_clipboard_set_content(cb, provider);
  g_object_unref(provider);
  if (ok) g_clear_object(&secret_prov);
  return ok;
}

// Words on the clipboard, and whether GTK's clipboard claim succeeded (@hostapi.clipboard_set_then): 0 with no
// window's clipboard yet or if gdk_clipboard_set_content refused the claim (prior content and secret_prov preserved).
static int32_t clipboard_set_text_checked(moonbit_string_t s, int set_secret, double clear_ms) {
  GdkClipboard *cb = ws && ws->area ? gtk_widget_get_clipboard(ws->area) : NULL;
  if (!cb) return 0;
  char *u = utf8(s);
  if (!u) return 0;
  GdkContentProvider *prov = gdk_content_provider_new_typed(G_TYPE_STRING, u);
  g_free(u);
  if (!prov) return 0;
  gboolean ok = gdk_clipboard_set_content(cb, prov);
  if (!ok) {
    g_object_unref(prov);
    return 0;
  }
  g_clear_object(&secret_prov);
  if (set_secret && clear_ms > 0) {
    secret_prov = prov;
  } else {
    g_object_unref(prov);
  }
  return 1;
}

int32_t mb_host_clipboard_set_result(moonbit_string_t s) {
  return clipboard_set_text_checked(s, 0, 0.0);
}

void mb_host_clipboard_set(moonbit_string_t s) { (void)mb_host_clipboard_set_result(s); }

// Words on the clipboard with their HTML (@hostapi.clipboard_set_html / clipboard_set_html_then): one claim offering
// the plain text and/or text/html (a union provider); 1 claimed, 0 with both empty, no window's clipboard yet or if
// gdk_clipboard_set_content refused the claim (prior content and secret_prov preserved).
int32_t mb_host_clipboard_set_html_result(moonbit_string_t text, moonbit_string_t html) {
  gboolean has_text = Moonbit_array_length(text) > 0, has_html = Moonbit_array_length(html) > 0;
  GdkClipboard *cb = ws && ws->area ? gtk_widget_get_clipboard(ws->area) : NULL;
  if ((!has_text && !has_html) || !cb) return 0;
  GdkContentProvider *providers[2];
  size_t count = 0;
  if (has_text) {
    char *u = utf8(text);
    if (!u) return 0;
    providers[count++] = gdk_content_provider_new_typed(G_TYPE_STRING, u);
    g_free(u);
  }
  if (has_html) {
    // (its bytes as many as it has: a U+0000 in it does not end it)
    GString *page = g_string_sized_new((gsize)Moonbit_array_length(html) * 3 + 24);
    g_string_append(page, "<meta charset=\"utf-8\">");
    utf8_append(page, html);
    providers[count++] = clipboard_bytes("text/html", page);
    g_string_free(page, TRUE);
  }
  // (the union takes the providers it is given)
  GdkContentProvider *prov = count == 1 ? providers[0] : gdk_content_provider_new_union(providers, count);
  gboolean ok = gdk_clipboard_set_content(cb, prov);
  g_object_unref(prov);
  if (!ok) return 0;
  g_clear_object(&secret_prov);
  return 1;
}

void mb_host_clipboard_set_html(moonbit_string_t text, moonbit_string_t html) {
  (void)mb_host_clipboard_set_html_result(text, html);
}

// A secret on the clipboard (@hostapi.clipboard_set_secret / clipboard_set_secret_then): as any words here (no
// sensitive mark); 1 if claimed, 0 with no window's clipboard or if GTK refused the claim.
int32_t mb_host_clipboard_secret_result(moonbit_string_t s, double clear_ms) {
  return clipboard_set_text_checked(s, 1, clear_ms);
}

void mb_host_clipboard_secret(moonbit_string_t s, double clear_ms) {
  (void)mb_host_clipboard_secret_result(s, clear_ms);
}

// The last secret copied taken off (@hostapi.clipboard_secret_off), only if the clipboard still holds the exact
// GdkContentProvider we published (never wipes a newer local or remote provider).
void mb_host_clipboard_secret_off(void) {
  GdkClipboard *cb = ws && ws->area ? gtk_widget_get_clipboard(ws->area) : NULL;
  if (cb && secret_prov && gdk_clipboard_get_content(cb) == secret_prov) {
    gdk_clipboard_set_content(cb, NULL);
  }
  g_clear_object(&secret_prov);
}

// A picture on the clipboard (@hostapi.clipboard_set_image / clipboard_set_image_then): a PNG's, as a picture GTK
// offers in the formats other programs paste (image/png first); what is not a picture is put nowhere. 1 claimed, 0
// with no bytes, no window's clipboard yet, bytes GDK cannot read, or if gdk_clipboard_set_content refused the claim
// (prior content and secret_prov preserved).
int32_t mb_host_clipboard_image_result(moonbit_bytes_t data) {
  size_t len = data ? (size_t)Moonbit_array_length(data) : 0;
  if (!len) return 0;
  GdkClipboard *cb = ws && ws->area ? gtk_widget_get_clipboard(ws->area) : NULL;
  if (!cb) return 0;
  GBytes *b = g_bytes_new(data, len);
  GdkTexture *t = gdk_texture_new_from_bytes(b, NULL);
  g_bytes_unref(b);
  if (!t) return 0;
  GdkContentProvider *prov = gdk_content_provider_new_typed(GDK_TYPE_TEXTURE, t);
  g_object_unref(t);
  if (!prov) return 0;
  gboolean ok = gdk_clipboard_set_content(cb, prov);
  g_object_unref(prov);
  if (!ok) return 0;
  g_clear_object(&secret_prov);
  return 1;
}

void mb_host_clipboard_image(moonbit_bytes_t data) { (void)mb_host_clipboard_image_result(data); }

void mb_host_log(moonbit_string_t s) {
  char *u = utf8(s);
  fprintf(stdout, "%s\n", u);
  fflush(stdout);
  g_free(u);
}

// The app over another app done (@hostapi.over_done): it never is here.
void mb_host_over_done(int32_t open_app) { (void)open_app; }

GAppLaunchContext *mb_linux_launch_context(void) {
  GtkWidget *w = ws && ws->win ? ws->win : (ws ? ws->area : NULL);
  GdkDisplay *display = w ? gtk_widget_get_display(w) : NULL;
  GAppLaunchContext *lctx = display ? G_APP_LAUNCH_CONTEXT(gdk_display_get_app_launch_context(display)) : NULL;
  // (no window yet: a plain context on the fallback, so what it starts still goes without the fallback's variables)
  if (!lctx && mb_linux_sw_fallback()) lctx = g_app_launch_context_new();
  if (lctx && mb_linux_sw_fallback()) {
    const char *vars[3];
    int n = mb_linux_sw_fallback_vars(vars);
    for (int i = 0; i < n; i++) g_app_launch_context_unsetenv(lctx, vars[i]);
  }
  return lctx;
}

static int mb_linux_file_exists_gio(const char *path) {
  return g_file_test(path, G_FILE_TEST_EXISTS) ? 1 : 0;
}

static int mb_linux_has_scheme_handler_gio(const char *scheme) {
  GAppInfo *app = g_app_info_get_default_for_uri_scheme(scheme);
  if (!app) return 0;
  g_object_unref(app);
  return 1;
}

static void on_open_url_done(GObject *source, GAsyncResult *res, gpointer data) {
  (void)source;
  (void)data;
  GError *err = NULL;
  if (!g_app_info_launch_default_for_uri_finish(res, &err)) {
    char msg[160];
    mb_linux_format_launch_error(msg, sizeof msg, "open-url", err ? g_quark_to_string(err->domain) : "unknown",
                                 err ? err->code : 0);
    fputs(msg, stderr);
    fflush(stderr);
    g_clear_error(&err);
  }
}

// A URL handed to the system (@hostapi.open_url): the default browser or the app that takes it (GIO's, through the
// desktop portal where there is one), launched asynchronously so the GTK main loop never blocks; only http, https
// and mailto.
int32_t mb_host_open_url(moonbit_string_t s) {
  char *u = utf8(s);
  int ok = 0;
  const char *scheme = NULL;
  if (!g_ascii_strncasecmp(u, "http://", 7)) scheme = "http";
  else if (!g_ascii_strncasecmp(u, "https://", 8)) scheme = "https";
  else if (!g_ascii_strncasecmp(u, "mailto:", 7)) scheme = "mailto";
  if (scheme) {
    // (its scheme and host alone on the log: its path, query and fragment may carry a code or a token)
    char said[320];
    fprintf(stdout, "open-url: %s\n", mb_url_said(u, said, sizeof said));
    fflush(stdout);
    if (mb_linux_scripted(g_getenv)) {
      ok = 1;
    } else if (mb_linux_can_launch_uri(scheme, mb_linux_has_scheme_handler_gio, mb_linux_file_exists_gio, g_getenv)) {
      GAppLaunchContext *lctx = mb_linux_launch_context();
      g_app_info_launch_default_for_uri_async(u, lctx, NULL, on_open_url_done, NULL);
      if (lctx) g_object_unref(lctx);
      ok = 1;
    }
  }
  g_free(u);
  return ok;
}

// A page in a browser's tab over the app (@hostapi.open_tab): the default browser, as open_url.
int32_t mb_host_open_tab(moonbit_string_t s) { return mb_host_open_url(s); }
void mb_host_close_tab(void) {}

// What holds the app up while it listens for a browser (@hostapi.hold_words): nothing here, the app runs on.
void mb_host_hold_words(moonbit_string_t channel, moonbit_string_t title, moonbit_string_t body) {
  (void)channel, (void)title, (void)body;
}

// The word around an offset (@hostapi.word_at): none from the host here (the app's own rule, words.pion).
double mb_host_word_at(moonbit_string_t text, int32_t off) {
  (void)text, (void)off;
  return -1;
}

// Whether the run is on its own clock (host_native.pion's own_clock): no run here is yet.
int32_t mb_host_own_clock(void) { return 0; }

// the system's animations off (GNOME's "Reduce animation" sets GTK's gtk-enable-animations)
int32_t mb_host_reduce_motion(void) {
  gboolean on = TRUE;
  GtkSettings *s = gtk_settings_get_default();
  if (s) g_object_get(s, "gtk-enable-animations", &on, NULL);
  return on ? 0 : 1;
}

// What the host did for the app is done (host_native.pion's set_outside): an image decoded (linux_image.c), the
// clipboard read (linux_device.h); told as each frame begins, on this thread.
int32_t mb_host_set_outside(mb_outside_fn f) {
  outside_cb = f;
  return 1;
}

// How many of the app's asks are not answered yet (host_native.pion's frame_awaiting): nothing here waits on it yet.
void mb_host_frame_awaiting(int32_t awaiting, moonbit_string_t what) { (void)awaiting, (void)what; }

int32_t mb_host_bench_mode(void) {
  const char *b = invar_getenv("INVAR_BENCH");
  return b ? atoi(b) : 0;
}

void mb_host_exit(int32_t code) {
  life_cancel_quit_fallback();
  life_quitting = 1;
  roles_on_quit();
  linux_display_watch_cleanup();
  if (code == 0) update_on_quit();
  exit(code);
}

void mb_host_set_back(mb_back_fn f) { back_cb = f; }
void mb_host_back_enabled(int32_t on) { if (ws) ws->back_on = on ? 1 : 0; }
void mb_host_back_enabled_for(int32_t wid, int32_t on) {
  if (wid >= 0 && wid < MB_WINS && (wid == 0 || win_slots[wid].opened)) {
    win_slots[wid].back_on = on ? 1 : 0;
  }
}

void mb_host_set_app_state(void (*f)(int32_t)) {
  state_cb = f;
  app_state();
}

// Whether the system is set to dark (@hostapi.system_dark): the desktop portal's color-scheme, else GTK's own
// preference.
int32_t mb_host_system_dark(void) {
  if (portal_dark >= 0) return portal_dark;
  gboolean dark = FALSE;
  GtkSettings *s = gtk_settings_get_default();
  if (s) g_object_get(s, "gtk-application-prefer-dark-theme", &dark, NULL);
  return dark ? 1 : 0;
}

void mb_host_set_window_zoom(double zoom) { (void)zoom; }
void mb_host_set_window_key(mb_window_key_fn f) { window_key = f; }
void mb_host_set_key_physical(mb_key_physical_fn f) { key_physical = f; }
void mb_host_set_pinch(mb_pinch_fn f) { (void)f; }

// Words as the app sizes them (@hostapi.font_scale): the system's text scale (GNOME's "Large Text", its scaling
// factor), as Xft's DPI over 96.
double mb_host_font_scale(void) {
  int dpi = 0;
  GtkSettings *s = gtk_settings_get_default();
  if (s) g_object_get(s, "gtk-xft-dpi", &dpi, NULL);
  return dpi > 0 ? dpi / 1024.0 / 96.0 : 1.0;
}

// What the app was started to be used with (@hostapi.native_pointing): keyboard and mouse.
int32_t mb_host_native_pointing(void) { return 2; }

// What pointing devices the machine has (@hostapi.pointer_kinds, @hostapi.hover_kinds), as Chromium tells the CSS
// `any-pointer` and `any-hover` (pointer_kinds.h, pointer_device_linux.cc): the default seat's devices by their source,
// a touch screen coarse, a mouse, a touchpad or a pointing stick fine (the seat's capabilities where it lists none of
// them); read as first asked, again as a device comes or goes (the seat's device-added, device-removed) and as a
// window comes to the front, a frame asked where it changed.
static int lx_pointer_kinds = 0, lx_hover_kinds = 0, lx_seat_watched = 0;
static void lx_seat_devices_changed(GdkSeat *seat, GdkDevice *dev, gpointer u) {
  (void)seat; (void)dev; (void)u;
  lx_pointer_kinds_reread();
}
static void lx_pointer_kinds_reread(void) {
  GdkDisplay *d = gdk_display_get_default();
  GdkSeat *seat = d ? gdk_display_get_default_seat(d) : NULL;
  int touch = 0, mice = 0;
  if (seat) {
    if (!lx_seat_watched) {
      lx_seat_watched = 1;
      g_signal_connect(seat, "device-added", G_CALLBACK(lx_seat_devices_changed), NULL);
      g_signal_connect(seat, "device-removed", G_CALLBACK(lx_seat_devices_changed), NULL);
    }
    GList *devs = gdk_seat_get_devices(seat, GDK_SEAT_CAPABILITY_ALL_POINTING);
    for (GList *l = devs; l; l = l->next) {
      switch (gdk_device_get_source(GDK_DEVICE(l->data))) {
        case GDK_SOURCE_TOUCHSCREEN: touch++; break;
        case GDK_SOURCE_MOUSE:
        case GDK_SOURCE_TOUCHPAD:
        case GDK_SOURCE_TRACKPOINT: mice++; break;
        default: break;
      }
    }
    g_list_free(devs);
    if (!touch && !mice) {
      GdkSeatCapabilities caps = gdk_seat_get_capabilities(seat);
      touch = (caps & GDK_SEAT_CAPABILITY_TOUCH) != 0;
      mice = (caps & GDK_SEAT_CAPABILITY_POINTER) != 0;
    }
  }
  int pointer = 0, hover = 0;
  // (no seat yet: nothing said, nothing kept; read and watched once there is one)
  if (!mb_linux_pointer_kinds(seat != NULL, touch, mice, &pointer, &hover)) return;
  int first = lx_pointer_kinds == 0;
  if (pointer == lx_pointer_kinds && hover == lx_hover_kinds) return;
  fprintf(stderr, "linux: pointer kinds touch_screens=%d mice=%d -> pointer=%d hover=%d\n", touch, mice, pointer, hover);
  lx_pointer_kinds = pointer;
  lx_hover_kinds = hover;
  if (!first) mb_host_request_frame();
}
int32_t mb_host_pointer_kinds(void) {
  if (!lx_pointer_kinds) lx_pointer_kinds_reread();
  return lx_pointer_kinds ? lx_pointer_kinds : -1;
}
int32_t mb_host_hover_kinds(void) {
  if (!lx_pointer_kinds) lx_pointer_kinds_reread();
  return lx_pointer_kinds ? lx_hover_kinds : -1;
}
// Whether a keyboard is at hand (@hostapi.keyboard): a computer's, always.
int32_t mb_host_keyboard(void) { return 1; }

// Sharing (@hostapi.share, @hostapi.shared_in): no share sheet on Linux; nothing comes in.
int32_t mb_host_share(moonbit_string_t text, moonbit_string_t name, moonbit_string_t mime, moonbit_bytes_t data) {
  (void)text, (void)name, (void)mime, (void)data;
  return 0;
}
moonbit_string_t mb_host_shared_in(void) { return moonbit_make_string_raw(0); }
moonbit_bytes_t mb_host_shared_in_file(int32_t i) {
  (void)i;
  return moonbit_make_bytes(0, 0);
}

// A package for the system's installer (@hostapi.install_package): none here, said on the system channel (system.pion):
// its name, escaped for JSON.
void mb_host_install_package(moonbit_string_t name, moonbit_bytes_t data) {
  (void)data;
  char *u = utf8(name);
  GString *out = g_string_new("{\"install\":{\"name\":\"");
  json_put(out, u);
  g_string_append(out, "\",\"error\":\"unsupported\"}}");
  mb_post("system", out->str, out->len, NULL, 0);
  g_string_free(out, TRUE);
  g_free(u);
}
int32_t mb_host_install_package_begin(moonbit_string_t name) {
  mb_host_install_package(name, NULL);
  return 0;
}
int32_t mb_host_install_package_append(int32_t handle, moonbit_bytes_t data) {
  (void)handle; (void)data; return 0;
}
void mb_host_install_package_finish(int32_t handle) { (void)handle; }
void mb_host_install_package_end(int32_t handle) { (void)handle; }

int32_t mb_host_share_begin(moonbit_string_t name, moonbit_string_t mime) {
  (void)name; (void)mime; return 0;
}
int32_t mb_host_share_append(int32_t handle, moonbit_bytes_t data) {
  (void)handle; (void)data; return 0;
}
int32_t mb_host_share_finish(int32_t handle) { (void)handle; return 0; }
void mb_host_share_end(int32_t handle) { (void)handle; }



// Turned sideways for a film (@hostapi.set_sideways): a window does not turn.
void mb_host_set_sideways(int32_t on) { (void)on; }
// Let turn as held (@hostapi.set_turnable): a window does not turn, and is not held upright.
int32_t mb_host_set_turnable(int32_t on) { (void)on; return 0; }
// Explicit system-bar hiding (@hostapi.set_system_bars_hidden): iOS-only.
void mb_host_set_system_bars_hidden(int32_t hidden) { (void)hidden; }

// The performance record (@hostapi.perf_state): none kept here (iOS keeps one, ios_app.m).
int32_t mb_host_perf_state(void) { return -1; }
void mb_host_set_perf(int32_t on) { (void)on; }
void mb_host_perf_line(moonbit_string_t line) { (void)line; }
moonbit_string_t mb_host_perf_where(void) { return moonbit_make_string_raw(0); }
int32_t mb_host_perf_open(int32_t go) { (void)go; return 0; }

typedef struct {
  char *uri;
  char *dir_uri;
  GAppLaunchContext *lctx;
} LinuxRevealCtx;

static void linux_reveal_ctx_free(LinuxRevealCtx *rctx) {
  if (!rctx) return;
  g_free(rctx->uri);
  g_free(rctx->dir_uri);
  if (rctx->lctx) g_object_unref(rctx->lctx);
  g_free(rctx);
}

static void on_reveal_fallback_done(GObject *source, GAsyncResult *res, gpointer data) {
  (void)source;
  LinuxRevealCtx *rctx = (LinuxRevealCtx *)data;
  GError *err = NULL;
  if (!g_app_info_launch_default_for_uri_finish(res, &err)) {
    char msg[160];
    mb_linux_format_launch_error(msg, sizeof msg, "reveal-file fallback",
                                 err ? g_quark_to_string(err->domain) : "unknown", err ? err->code : 0);
    fputs(msg, stderr);
    fflush(stderr);
    g_clear_error(&err);
  }
  linux_reveal_ctx_free(rctx);
}

static void linux_reveal_fallback(LinuxRevealCtx *rctx) {
  if (rctx->dir_uri) {
    g_app_info_launch_default_for_uri_async(rctx->dir_uri, rctx->lctx, NULL, on_reveal_fallback_done, rctx);
  } else {
    linux_reveal_ctx_free(rctx);
  }
}

static void on_reveal_dbus_done(GObject *source, GAsyncResult *res, gpointer data) {
  LinuxRevealCtx *rctx = (LinuxRevealCtx *)data;
  GError *err = NULL;
  GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), res, &err);
  if (reply) {
    g_variant_unref(reply);
    linux_reveal_ctx_free(rctx);
    return;
  }
  g_clear_error(&err);
  linux_reveal_fallback(rctx);
}

static void on_reveal_bus(GObject *source, GAsyncResult *res, gpointer data) {
  (void)source;
  LinuxRevealCtx *rctx = (LinuxRevealCtx *)data;
  GError *err = NULL;
  GDBusConnection *bus = g_bus_get_finish(res, &err);
  if (!bus) {
    g_clear_error(&err);
    linux_reveal_fallback(rctx);
    return;
  }
  const char *items[] = {rctx->uri, NULL};
  g_dbus_connection_call(bus, "org.freedesktop.FileManager1", "/org/freedesktop/FileManager1",
                         "org.freedesktop.FileManager1", "ShowItems", g_variant_new("(^ass)", items, ""),
                         G_VARIANT_TYPE_UNIT, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, on_reveal_dbus_done, rctx);
  g_object_unref(bus);
}

// A file shown chosen in its folder in the desktop's file manager (@hostapi.reveal_file: 在文件夹中显示), or whether
// that can be done here (go 0): it can. Asked asynchronously of the file manager over D-Bus
// (org.freedesktop.FileManager1's ShowItems, which Nautilus, Dolphin, Nemo and others serve); where none answers, its
// folder opened asynchronously as any folder is. Only a file that is there. A scripted run (mb_linux_scripted) says it
// on the log alone (reveal-file: <path>); any other says how long its path is (reveal-file: path=<n>, UTF-8 bytes): a
// file's name is the person's.
int32_t mb_host_reveal_file(moonbit_string_t s, int32_t go) {
  if (!go) return 1;
  char *path = utf8(s);
  int ok = 0;
  if (path[0] && g_file_test(path, G_FILE_TEST_EXISTS)) {
    if (mb_linux_scripted(g_getenv)) fprintf(stdout, "reveal-file: %s\n", path);
    else fprintf(stdout, "reveal-file: path=%lu\n", (unsigned long)strlen(path));
    fflush(stdout);
    if (mb_linux_scripted(g_getenv)) {
      ok = 1;
    } else {
      char *uri = g_filename_to_uri(path, NULL, NULL);
      if (uri) {
        char *dir = g_path_get_dirname(path);
        char *dir_uri = g_filename_to_uri(dir, NULL, NULL);
        g_free(dir);
        LinuxRevealCtx *rctx = g_new0(LinuxRevealCtx, 1);
        rctx->uri = uri;
        rctx->dir_uri = dir_uri;
        rctx->lctx = mb_linux_launch_context();
        g_bus_get(G_BUS_TYPE_SESSION, NULL, on_reveal_bus, rctx);
        ok = 1;
      }
    }
  }
  g_free(path);
  return ok;
}
double mb_host_perf_size(void) { return 0; }
moonbit_bytes_t mb_host_perf_read(void) { return moonbit_make_bytes(0, 0); }

// The app drawn dark (@hostapi.set_dark): GTK's own parts (the title bar) drawn as dark.
void mb_host_set_dark(int32_t dark) {
  dark_pending = dark ? 1 : 0;
  GtkSettings *s = gtk_settings_get_default();
  if (s) g_object_set(s, "gtk-application-prefer-dark-theme", dark ? TRUE : FALSE, NULL);
}

// The canvas's GL context made anew (@hostapi.drive 10), as a context is lost: the canvas taken out of the window and
// put back, between frames (not inside the render that asked), unrealized with its context and realized with a new
// one (on_realize: mb_render_setup, what the old one held made again); `context_new` once it is (as GTK realizes it
// again, which comes after it is put back: its next layout's)
static gboolean context_again(gpointer data) {
  (void)data;
  GtkWidget *overlay = gtk_widget_get_parent(ws->area);
  g_object_ref(ws->area);
  gtk_overlay_remove_overlay(GTK_OVERLAY(overlay), ws->area);
  gtk_overlay_add_overlay(GTK_OVERLAY(overlay), ws->area);
  gtk_overlay_set_measure_overlay(GTK_OVERLAY(overlay), ws->area, TRUE);
  g_object_unref(ws->area);
  gtk_widget_grab_focus(ws->area);
  schedule();
  return G_SOURCE_REMOVE;
}

// Scripted runs' input given to the host (packages/ui/src/drive.pion): the window's picture saved (4), a notification clicked
// (6) or looked for (7) by its words (linux_life.h), the window resized to "<w>x<h>" points (8), the runner's directory
// watched (9), the canvas's context made anew (10), and whether it has been since (11), files let go on the window
// (13: drop_drive); the rest is sent to the app itself.
int32_t mb_host_drive(int32_t kind, moonbit_string_t text) {
  if (kind == 9) return mb_done_watch(text);
  if (kind == 10) {
    context_new = 0;
    context_asked = 1;
    g_idle_add(context_again, NULL);
    return 1;
  }
  if (kind == 11) return context_new;
  char *u = utf8(text);
  int done = 0;
  if (kind == 6 || kind == 7) {
    done = notice_drive(kind == 6, u);
  } else if (kind == 13) {
    done = drop_drive(u);
  } else if (kind == 4) {
    int ok = mb_render_snapshot(u);
    fprintf(stdout, "SHOT %s %s\n", u, ok ? "ok" : "failed");
    fflush(stdout);
    done = 1;
  } else if (kind == 8) {
    double cw = 0, ch = 0;
    if (sscanf(u, "%lfx%lf", &cw, &ch) == 2 && cw > 0 && ch > 0) {
      win_size_area((int)lround(cw), (int)lround(ch));
      fprintf(stdout, "RESIZED %.0fx%.0f\n", cw, ch);
      fflush(stdout);
      schedule();
      done = 1;
    }
  }
  g_free(u);
  return done;
}

void mb_host_window_hold(void) { window_held = 1; }

void mb_host_window_center(void) {}

static gboolean deferred_hide_cb(gpointer data);

void mb_host_window_hide(void) {
  primary_place_keep(0);
  if (hide_to_tray_enabled && win_slots[0].win && !window_run()) {
    int how = mb_tray_hide_on_hide(1, linux_can_hide_to_tray(), gtk_widget_get_visible(win_slots[0].win));
    // (no icon to come back by: minimized instead, never out of reach; mb_host_window_show restores it)
    if (how == MB_TRAY_HIDE_MINIMIZE) {
      fprintf(stdout, "linux: hidden with no icon to come back by, minimized\n");
      fflush(stdout);
      window_hidden = 0;
      gtk_window_minimize(GTK_WINDOW(win_slots[0].win));
      return;
    }
    if (how == MB_TRAY_HIDE_TO_TRAY) tray_hidden = 1;
  }
  window_hidden = 1;
  mb_non_mod_keys_clear(&win_slots[0].phys_non_mod_keys);
  if (win_slots[0].win) {
    if (win_slots[0].in_snapshot > 0) {
      // Unmapping the primary xdg_toplevel inside GtkWidget::snapshot lets end_frame attach a buffer
      // to the role-less wl_surface, causing Error 71 ("xdg_surface must not have a buffer at creation")
      // on the next mb_host_window_show(). Defer to high-priority idle right after end_frame completes.
      win_slots[0].defer_hide = 1;
      if (!win_slots[0].defer_hide_id) {
        win_slots[0].defer_hide_id =
            g_idle_add_full(G_PRIORITY_HIGH_IDLE, deferred_hide_cb, win_key(0), NULL);
      }
      return;
    }
    if (win_slots[0].defer_hide_id) {
      g_source_remove(win_slots[0].defer_hide_id);
      win_slots[0].defer_hide_id = 0;
    }
    win_slots[0].defer_hide = 0;
    gtk_widget_set_visible(win_slots[0].win, FALSE);
  }
}

void mb_host_window_show(void) {
  if (win_slots[0].defer_hide_id) {
    g_source_remove(win_slots[0].defer_hide_id);
    win_slots[0].defer_hide_id = 0;
  }
  win_slots[0].defer_hide = 0;
  if (window_held && !window_shown && !window_hidden) {
    window_to_show = 1;
    return;
  }
  int was_hidden = window_hidden;
  window_hidden = 0;
  int minimized = win_slots[0].win && first_minimized();
  if (win_slots[0].win && (was_hidden || !gtk_widget_get_visible(win_slots[0].win) || minimized)) {
    if (window_held && !window_shown) {
      window_to_show = 0;
      window_shown = 1;
    }
    if (minimized) gtk_window_unminimize(GTK_WINDOW(win_slots[0].win));
    bring_back();
    linux_apply_x11_frame(0);
  }
}

void mb_host_window_set_frame(int32_t wid, double x, double y, double w, double h) {
  if (wid < 0 || wid >= MB_WINS || !win_slots[wid].win) return;
  if (!isfinite(x) || !isfinite(y) || !isfinite(w) || !isfinite(h) || w <= 0 || h <= 0) return;
  WinSlot *o = &win_slots[wid];
  o->place_pos_pending = 0;
  // (placed by the app now: the host's own check of where it placed it never moves it back)
  linux_place_cancel(o);
  o->frame_pending = 1;
  o->frame_has_coords = 1;
  o->frame_move_only = 0;
  o->frame_x = x;
  o->frame_y = y;
  o->frame_req_w = w;
  o->frame_req_h = h;
  gtk_window_set_default_size(GTK_WINDOW(o->win), (int)lround(w), (int)lround(h));
  linux_apply_window_frame(wid);
  schedule_all();
}

static gboolean deferred_hide_cb(gpointer data) {
  int wid = win_of_key(data);
  if (wid < 0) return G_SOURCE_REMOVE;
  WinSlot *o = &win_slots[wid];
  o->defer_hide_id = 0;
  if (!o->defer_hide || !o->win) return G_SOURCE_REMOVE;
  if (o->in_snapshot) {
    o->defer_hide_id = g_idle_add_full(G_PRIORITY_HIGH_IDLE, deferred_hide_cb, data, NULL);
    return G_SOURCE_REMOVE;
  }
  o->defer_hide = 0;
  if (wid > 0) mb_linux_wayland_layer_on_hide(wid);
  gtk_widget_set_visible(o->win, FALSE);
  return G_SOURCE_REMOVE;
}

void mb_host_window_set_visible(int32_t wid, int32_t visible) {
  if (wid == 0) {
    if (visible) mb_host_window_show();
    else mb_host_window_hide();
    return;
  }
  if (wid < 0 || wid >= MB_WINS || !win_slots[wid].win) return;
  GtkWidget *w = win_slots[wid].win;
  if (!visible) {
    if (win_slots[wid].defer_remap_id) {
      g_source_remove(win_slots[wid].defer_remap_id);
      win_slots[wid].defer_remap_id = 0;
    }
    win_slots[wid].defer_remap = 0;
    win_slots[wid].want_frame = 0;
    if (win_slots[wid].tick_id && win_slots[wid].area) {
      gtk_widget_remove_tick_callback(win_slots[wid].area, win_slots[wid].tick_id);
      win_slots[wid].tick_id = 0;
    }
    mb_non_mod_keys_clear(&win_slots[wid].phys_non_mod_keys);
    if (win_slots[wid].in_snapshot > 0) {
      // Unmapping a GtkWindow synchronously inside GtkWidget::snapshot lets GTK4 finish
      // gdk_wayland_surface_end_frame on a role-less surface, sending an orphaned wl_surface.frame
      // (freezing GdkFrameClock across the next reopen) and attaching a stale buffer. Defer hide
      // to the immediate high-priority idle right after end_frame completes cleanly.
      win_slots[wid].defer_hide = 1;
      if (!win_slots[wid].defer_hide_id) {
        win_slots[wid].defer_hide_id =
            g_idle_add_full(G_PRIORITY_HIGH_IDLE, deferred_hide_cb, win_key(wid), NULL);
      }
      return;
    }
    if (win_slots[wid].defer_hide_id) {
      g_source_remove(win_slots[wid].defer_hide_id);
      win_slots[wid].defer_hide_id = 0;
    }
    win_slots[wid].defer_hide = 0;
    mb_linux_wayland_layer_on_hide(wid);
    gtk_widget_set_visible(w, FALSE);
    return;
  }
  if (win_slots[wid].defer_hide_id) {
    g_source_remove(win_slots[wid].defer_hide_id);
    win_slots[wid].defer_hide_id = 0;
  }
  win_slots[wid].defer_hide = 0;
  win_slots[wid].layer_blur_sent = 0;
  if (win_slots[wid].area) ((Canvas *)win_slots[wid].area)->needs_render = 1;
  int was_mapped = gtk_widget_get_mapped(w) ? 1 : 0;
  linux_apply_window_frame(wid);
  gtk_widget_set_visible(w, TRUE);
  gtk_window_present(GTK_WINDOW(w));
  if (was_mapped) mb_linux_wayland_layer_request_focus(wid);
  linux_apply_window_frame(wid);
  if (win_slots[wid].area) gtk_widget_grab_focus(win_slots[wid].area);
  schedule_all();
}

static int32_t linux_monitor_bounds(int32_t wid, int work_area, double *out4) {
  if (wid < 0 || wid >= MB_WINS || !out4) return 0;
  if (wid > 0 && !win_slots[wid].win) return 0;
  GdkDisplay *disp = gdk_display_get_default();
  if (!disp) return 0;
  GdkMonitor *mon = NULL;
  int unref_mon = 0;
  GtkWidget *w = win_slots[wid].win ? win_slots[wid].win : win_slots[0].win;
  if (w && GTK_IS_NATIVE(w)) {
    GdkSurface *surf = gtk_native_get_surface(GTK_NATIVE(w));
    if (surf) mon = gdk_display_get_monitor_at_surface(disp, surf);
  }
  if (!mon) {
    GListModel *ms = gdk_display_get_monitors(disp);
    if (ms && g_list_model_get_n_items(ms) > 0) {
      mon = GDK_MONITOR(g_list_model_get_item(ms, 0));
      unref_mon = 1;
    }
  }
  if (!mon) return 0;
  GdkRectangle geom;
  int ok = mb_linux_monitor_rect(mon, work_area, &geom);
  if (unref_mon) g_object_unref(mon);
  if (!ok) return 0;
  out4[0] = (double)geom.x;
  out4[1] = (double)geom.y;
  out4[2] = (double)geom.width;
  out4[3] = (double)geom.height;
  return 1;
}

static int32_t linux_monitor_bounds_at_cursor(int work_area, double *out4) {
  if (!out4) return 0;
  GdkDisplay *disp = gdk_display_get_default();
  double rx = 0.0, ry = 0.0;
  if (disp && mb_linux_x11_query_root_pointer(disp, &rx, &ry)) {
    GdkMonitor *mon = mb_linux_monitor_at_point(disp, rx, ry, 1, NULL, NULL);
    if (mon) {
      GdkRectangle geom;
      int ok = mb_linux_monitor_rect(mon, work_area, &geom);
      g_object_unref(mon);
      if (ok) {
        out4[0] = (double)geom.x;
        out4[1] = (double)geom.y;
        out4[2] = (double)geom.width;
        out4[3] = (double)geom.height;
        return 1;
      }
    }
  }
  int target = (win_active >= 0 && win_active < MB_WINS && win_slots[win_active].win) ? win_active : 0;
  return linux_monitor_bounds(target, work_area, out4);
}

int32_t mb_host_screen_work_area(int32_t wid, double *out4) {
  return linux_monitor_bounds(wid, 1, out4);
}

int32_t mb_host_screen_full_bounds(int32_t wid, double *out4) {
  return linux_monitor_bounds(wid, 0, out4);
}

int32_t mb_host_screen_work_area_at_cursor(double *out4) {
  return linux_monitor_bounds_at_cursor(1, out4);
}

int32_t mb_host_screen_full_bounds_at_cursor(double *out4) {
  return linux_monitor_bounds_at_cursor(0, out4);
}

// Test hooks used by packages/host/tests/linux_frame_sni_test.c and linux_wayland_layer_test.c to
// exercise production mb_host_window_set_frame / realize / map / set_visible on a real GTK4 GtkWindow.
void mb_linux_test_bind_window_slot_opts(
    int32_t wid, GtkWidget *win, int32_t panel, int32_t borderless, int32_t level, int32_t no_activate) {
  if (wid < 0 || wid >= MB_WINS) return;
  if (win_slots[wid].defer_hide_id) {
    g_source_remove(win_slots[wid].defer_hide_id);
    win_slots[wid].defer_hide_id = 0;
  }
  if (win_slots[wid].defer_remap_id) {
    g_source_remove(win_slots[wid].defer_remap_id);
    win_slots[wid].defer_remap_id = 0;
  }
  mb_linux_wayland_layer_unregister_slot(wid);
  WinSlot *o = &win_slots[wid];
  memset(o, 0, sizeof *o);
  if (wid > 0) o->gen = mb_win_gen_next(&win_gen_next);
  o->scale = 1;
  o->paced_at = -1.0;
  o->win = win;
  if (win) {
    o->panel = panel ? 1 : 0;
    o->borderless = (!panel && borderless) ? 1 : 0;
    o->desired_level = level;
    o->no_activate = no_activate ? 1 : 0;
    g_signal_connect(win, "notify::is-active", G_CALLBACK(on_active), win_key(wid));
    g_signal_connect_after(win, "realize", G_CALLBACK(on_win_realize), win_key(wid));
    g_signal_connect_after(win, "map", G_CALLBACK(on_win_map), win_key(wid));
    linux_attach_focus_blur(win, wid);
  }
}

// (a test's: window `wid`'s check of where the host placed it, armed as on_win_map arms it where `arm`; what is left of
// it, 1 armed | 2 its timer pending)
int32_t mb_linux_test_place_check(int32_t wid, int32_t arm) {
  if (wid < 0 || wid >= MB_WINS) return 0;
  WinSlot *o = &win_slots[wid];
#ifdef GDK_WINDOWING_X11
  if (arm) {
    o->place_check = 1;
    if (!o->place_check_id) o->place_check_id = g_timeout_add(120, linux_place_verify, win_key(wid));
  }
#endif
  return (o->place_check ? 1 : 0) | (o->place_check_id ? 2 : 0);
}

void mb_linux_test_bind_window_slot(int32_t wid, GtkWidget *win) {
  int borderless = (wid > 0 && win && !gtk_window_get_decorated(GTK_WINDOW(win))) ? 1 : 0;
  mb_linux_test_bind_window_slot_opts(wid, win, 0, borderless, 0, 0);
}

// (a test's: window `wid`'s canvas made as win_parts makes it, its GL context GLES 3, and the size its last frame was
// built at, for packages/host/tests/linux_away_test.c)
GtkWidget *mb_linux_test_canvas(int32_t wid, double w, double h) {
  if (wid < 0 || wid >= MB_WINS) return NULL;
  WinSlot *o = &win_slots[wid];
  o->area = g_object_new(canvas_get_type(), NULL);
  g_signal_connect(o->area, "create-context", G_CALLBACK(canvas_context), NULL);
  gtk_gl_area_set_allowed_apis(GTK_GL_AREA(o->area), GDK_GL_API_GLES);
  gtk_gl_area_set_required_version(GTK_GL_AREA(o->area), 3, 0);
  gtk_gl_area_set_auto_render(GTK_GL_AREA(o->area), FALSE);
  o->scale = 1.0;
  o->frame_w = w;
  o->frame_h = h;
  return o->area;
}

// (a test's: the first window as one kept hidden from the start is, none of its frames drawn, `w` x `h` the size it is
// to have; `hidden` 0: as before)
void mb_linux_test_start_hidden(int hidden, int w, int h) {
  window_hidden = hidden;
  held_w = w, held_h = h;
  if (hidden) win_slots[0].frame_w = win_slots[0].frame_h = 0;
}

// (a test's: the app's wake met as the run's loop meets it; what window `wid` is owed, 1 a frame asked for, | 2 its
// frame clock asked to tick for it)
void mb_linux_test_wake_due(void) { wake_due(mb_now_ms()); }
int32_t mb_linux_test_owed(int32_t wid) {
  if (wid < 0 || wid >= MB_WINS) return 0;
  return (win_slots[wid].want_frame ? 1 : 0) | (win_slots[wid].tick_id ? 2 : 0);
}
// (a test's: the frame window `wid` was asked for dropped, as if drawn)
void mb_linux_test_drop_owed(int32_t wid) {
  if (wid >= 0 && wid < MB_WINS) win_slots[wid].want_frame = 0;
}

void mb_linux_test_set_in_snapshot(int32_t wid, int32_t depth) {
  if (wid < 0 || wid >= MB_WINS) return;
  win_slots[wid].in_snapshot = depth > 0 ? depth : 0;
}
void mb_linux_test_trigger_quit(void) { quit(); }
void mb_linux_test_trigger_relaunch_quit(void) { relaunch_quit(NULL); }
void mb_linux_test_set_before_quit_timeout_ms(uint32_t ms) { life_before_quit_timeout_ms = ms; }
int32_t mb_linux_test_quit_deferred(void) { return life_quit_deferred; }

void mb_host_window_set_level(int32_t wid, int32_t level) {
  if (wid < 0 || wid >= MB_WINS || level < 0 || level > 3) return;
  WinSlot *o = &win_slots[wid];
  if (o->closing || (wid && !o->win)) return;
  // Keep the opening spec intact on Wayland: it determines the surface role.
  if (o->win && !linux_level_supported(gtk_widget_get_display(o->win))) return;
  o->desired_level = level;
  o->level_requested = 1;
  linux_apply_x11_level(o);
}

void mb_host_window_set_ignores_mouse(int32_t wid, int32_t ignores) {
  if (wid < 0 || wid >= MB_WINS) return;
  if (wid > 0 && !win_slots[wid].win) return;
  win_slots[wid].ignores_mouse = ignores ? 1 : 0;
  linux_apply_input_region(wid);
}

// (no capture a window can be kept out of on GTK4, X11's or Wayland's: done, never)
int32_t mb_host_window_set_exclude_from_capture(int32_t wid, int32_t exclude) {
  (void)wid;
  (void)exclude;
  return 0;
}

void mb_host_window_set_hit_rects(int32_t wid, const double *rects, int32_t count) {
  if (wid < 0 || wid >= MB_WINS) return;
  if (wid > 0 && !win_slots[wid].win) return;
  (void)mb_hit_rects_set(&win_slots[wid].hit_rects, rects, count);
  linux_apply_input_region(wid);
}

int32_t mb_host_display_capture(int32_t wid, int32_t layer_id, int32_t max_dim) {
  (void)wid;
  (void)layer_id;
  (void)max_dim;
  return 0;
}

int32_t mb_host_display_capture_at_cursor(int32_t layer_id, int32_t max_dim) {
  (void)layer_id;
  (void)max_dim;
  return 0;
}

void mb_host_set_dock_visible(int32_t visible) { (void)visible; }
int32_t mb_host_permission_status(int32_t kind, moonbit_string_t target) {
  (void)kind;
  (void)target;
  return 0;
}
int32_t mb_host_permission_request(int32_t kind, moonbit_string_t target) {
  (void)kind;
  (void)target;
  return 0;
}
int32_t mb_host_permission_open_settings(int32_t kind) {
  (void)kind;
  return 0;
}

void mb_host_set_window_close(mb_window_close_fn f) { window_close_cb = f; }
void mb_host_set_before_quit(mb_before_quit_fn f) { before_quit_cb = f; }

// The window as the app wants it, asked before `run` (@hostapi.window_setup): with `inset`, no title bar of the
// system's, the app's top row is it, its buttons the app's.
void mb_host_window_setup(double min_w, double min_h, double w, double h, int32_t inset) {
  setup_inset = inset != 0;
  setup_min_w = min_w;
  setup_min_h = min_h;
  win_slots[0].inset = setup_inset;
  win_slots[0].min_w = min_w;
  win_slots[0].min_h = min_h;
  setup_w = w;
  setup_h = h;
}

// Whether the window in place's buttons are in the app's top row now: an inset window, not full screen.
int32_t mb_host_window_inset(void) { return ws->inset && !(ws->win && gtk_window_is_fullscreen(GTK_WINDOW(ws->win))); }

// A window filling the screen (@hostapi.full_screen).
int32_t mb_host_full_screen(void) { return ws->win && gtk_window_is_fullscreen(GTK_WINDOW(ws->win)) ? 1 : 0; }
void mb_host_set_full_screen(int32_t on) {
  if (!ws->win) return;
  if (on) gtk_window_fullscreen(GTK_WINDOW(ws->win));
  else gtk_window_unfullscreen(GTK_WINDOW(ws->win));
}

// The app's own top row draws Linux's buttons (window_keys_own): nothing of the system's to move.
void mb_host_window_buttons_down(double by, double ms) { (void)by; (void)ms; }
void mb_host_window_buttons_down_for(int32_t wid, double by, double ms) { (void)wid; (void)by; (void)ms; }

// How round the system draws the window's corners (@hostapi.window_corner): its content's are square under the title
// bar.
double mb_host_window_corner(void) { return 0; }
double mb_host_window_corner_at(int k) { (void)k; return 0; }
// The display's corner `k` where the window reaches it (@hostapi.display_corner_at): the window's.
double mb_host_display_corner_at(int k) { return mb_host_window_corner_at(k); }
int32_t mb_host_window_backdrop_supported(void) { return 0; }
int32_t mb_host_system_glass_supported(void) { return 0; }
int32_t mb_host_set_window_backdrop(int32_t kind) { return kind <= 0 ? 1 : 0; }
int32_t mb_host_set_window_backdrop_rect(double x, double y, double w, double h, double radius) {
  (void)radius;
  if (x - x != 0.0 || y - y != 0.0 || w - w != 0.0 || h - h != 0.0) return 0;
  return !(w > 0.0 && h > 0.0) ? 1 : 0;
}
int32_t mb_host_set_window_backdrop_appearance(int32_t code) {
  (void)code;
  return 0;
}
int32_t mb_host_set_window_backdrop_opacity(double opacity) {
  (void)opacity;
  return 0;
}

void mb_host_window_act(int32_t what);

// The press under way moves the window (the app's top row), as the title bar's would; the second press of a double
// click there (the desktop's own time and distance for one), what the title bar's double click does: maximized, or
// back as it was.
void mb_host_window_drag(void) {
  GdkSurface *s = ws->win ? gtk_native_get_surface(GTK_NATIVE(ws->win)) : NULL;
  if (!s || !GDK_IS_TOPLEVEL(s) || !ws->press_device) return;
  ws->left_down = 0;
  int dt = 400, dd = 5;
  GtkSettings *gs = gtk_settings_get_default();
  if (gs) g_object_get(gs, "gtk-double-click-time", &dt, "gtk-double-click-distance", &dd, NULL);
  if (ws->drag_time && ws->press_time - ws->drag_time <= (guint32)dt && fabs(ws->press_x - ws->drag_x) <= dd && fabs(ws->press_y - ws->drag_y) <= dd) {
    ws->drag_time = 0;
    mb_host_window_act(2);
    return;
  }
  ws->drag_time = ws->press_time, ws->drag_x = ws->press_x, ws->drag_y = ws->press_y;
  gdk_toplevel_begin_move(GDK_TOPLEVEL(s), ws->press_device, ws->press_button, ws->press_x, ws->press_y, ws->press_time);
}

// The window's own buttons, the app's in an inset window (@hostapi.window_act, window_zoomed): minimized, maximized or
// back as it was, closed as the system's close button closes it (put away to its icon among the desktop's:
// linux_life.h); no Snap Layouts here (window_snap, window_snap_state: Windows').
void mb_host_window_act(int32_t what) {
  if (!ws->win) return;
  if (what == 1 && win_active == 0 && linux_minimize_to_tray()) return;
  if (what == 1) gtk_window_minimize(GTK_WINDOW(ws->win));
  else if (what == 2 && gtk_window_is_maximized(GTK_WINDOW(ws->win))) gtk_window_unmaximize(GTK_WINDOW(ws->win));
  else if (what == 2) gtk_window_maximize(GTK_WINDOW(ws->win));
  else if (what == 3) gtk_window_close(GTK_WINDOW(ws->win));
}
int32_t mb_host_window_zoomed(void) { return ws->win && gtk_window_is_maximized(GTK_WINDOW(ws->win)) ? 1 : 0; }
void mb_host_window_snap(double x, double y, double w, double h) { (void)x, (void)y, (void)w, (void)h; }
int32_t mb_host_window_snap_state(void) { return 0; }

// (the number on the app's icon: linux_life.h)

// The keys held now (@hostapi.mods_held), as a key's are told.
int32_t mb_host_mods_held(void) {
  GdkDisplay *d = gdk_display_get_default();
  GdkSeat *seat = d ? gdk_display_get_default_seat(d) : NULL;
  GdkDevice *kb = seat ? gdk_seat_get_keyboard(seat) : NULL;
  return kb ? mods_of(gdk_device_get_modifier_state(kb)) : 0;
}

// Physical non-modifier keys currently held down (@hostapi.non_mod_keys_held), independent of IME text consumption.
int32_t mb_host_non_mod_keys_held(void) {
  int32_t total = 0;
  for (int k = 0; k < MB_WINS; k++) {
    if (win_slots[k].win) total += mb_non_mod_keys_count(&win_slots[k].phys_non_mod_keys);
  }
  return total;
}

// Monotonic physical non-modifier key-down counter (@hostapi.non_mod_key_down_seq).
int32_t mb_host_non_mod_key_down_seq(void) {
  return mb_non_mod_seq_get(&linux_non_mod_key_down_seq);
}

// The pointer held by the window and game controllers (@hostapi.set_pointer_lock, gamepads): none here.
void mb_host_pointer_lock(int32_t on) { (void)on; }
int32_t mb_host_pointer_locked(void) { return 0; }
void mb_host_pointer_delta(double *out) { out[0] = 0; out[1] = 0; }
int32_t mb_host_gamepads(double *out) { (void)out; return 0; }

// The pointer's shape (@hostapi.set_cursor): CSS's names, as GTK takes them.
void mb_host_set_cursor(int32_t kind) {
  if (!ws->area) return;
  static const char *names[] = {"default", "pointer", "text", "ew-resize", "ns-resize", "grab", "grabbing",
                                "crosshair", "not-allowed", "nwse-resize", "nesw-resize"};
  int count = (int)(sizeof names / sizeof names[0]);
  gtk_widget_set_cursor_from_name(ws->area, names[kind >= 0 && kind < count ? kind : 0]);
}

moonbit_string_t mb_host_env(moonbit_string_t name) {
  char *k = utf8(name);
  moonbit_string_t out = mstr(invar_getenv(k));
  g_free(k);
  return out;
}

int32_t mb_host_reduce_transparency(void) { return 0; }
// The desktop asks for higher contrast (GNOME's High Contrast, by the desktop portal: settings_watch)
int32_t mb_host_increase_contrast(void) { return portal_contrast; }
// Bit 3 when running on emergency software GLES3 fallback (INVAR_SW_FALLBACK=1) or during 15s GPU recovery
// so glass switches immediately to solid fill (zero effect on normal hardware or CI llvmpipe renders).
int32_t mb_host_thermal_cause(void) {
  return (mb_linux_sw_fallback() || (linux_solid_until_ns > 0 && linux_monotonic_ns() < linux_solid_until_ns)) ? 8 : 0;
}

int32_t mb_host_thermal_throttled(void) { return mb_host_thermal_cause() != 0 ? 1 : 0; }

double mb_host_gpu_ms(void) { return -1; }

int32_t mb_host_gpu_sample(double *out) {
  out[0] = -1.0;
  out[1] = 0.0;
  out[2] = 2.0;
  return 0;
}

// what the process keeps in memory (its resident pages)
// The CPU's time the whole process has had, every thread's (@hostapi.cpu_ms: INVAR_PROBE's share of a CPU), in ms.
double mb_host_cpu_ms(void) {
  struct rusage u;
  if (getrusage(RUSAGE_SELF, &u) != 0) return -1;
  return (u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1000.0 + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1000.0;
}

// The CPU time of the calling thread (@hostapi.thread_cpu_ms), in ms (-1: unsupported).
double mb_host_thread_cpu_ms(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0)
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
  return -1.0;
}

// The calling thread's voluntary and involuntary context switches and major page faults so far into out[0..2], and
// (when cap >= 4) minor page faults into out[3] (@hostapi.thread_rusage); 0: unsupported or invalid buffer.
int mb_host_thread_rusage_n(double *out, int32_t cap) {
  if (!out || cap < 3) return 0;
  struct rusage u;
  if (getrusage(RUSAGE_THREAD, &u) != 0) return 0;
  out[0] = (double)u.ru_nvcsw;
  out[1] = (double)u.ru_nivcsw;
  out[2] = (double)u.ru_majflt;
  if (cap >= 4) out[3] = (double)u.ru_minflt;
  return 1;
}

// Legacy 3-slot C ABI wrapper (@hostapi.thread_rusage).
int mb_host_thread_rusage(double *out) { return mb_host_thread_rusage_n(out, 3); }

// The second field of /proc/<tid>/schedstat (Documentation/scheduler/sched-stats.rst: "<run_ns> <wait_ns>
// <timeslices>"), the time the thread has waited on a runqueue, into *out_ms; 0 where buf[0..n) is not that.
static int parse_schedstat_wait_ms(const char *buf, size_t n, double *out_ms) {
  size_t i = 0;
  while (i < n && (buf[i] == ' ' || buf[i] == '\t')) i++;
  size_t run_from = i;
  while (i < n && buf[i] >= '0' && buf[i] <= '9') i++;
  if (i == run_from) return 0;
  size_t gap_from = i;
  while (i < n && (buf[i] == ' ' || buf[i] == '\t')) i++;
  if (i == gap_from) return 0;
  size_t wait_from = i;
  uint64_t ns = 0;
  while (i < n && buf[i] >= '0' && buf[i] <= '9') {
    uint64_t d = (uint64_t)(buf[i] - '0');
    if (ns > (UINT64_MAX - d) / 10) return 0;
    ns = ns * 10 + d;
    i++;
  }
  if (i == wait_from) return 0;
  // (a separator must follow: a field cut by the buffer's end is not read short)
  if (i >= n || (buf[i] != ' ' && buf[i] != '\t' && buf[i] != '\n' && buf[i] != '\r')) return 0;
  *out_ms = (double)ns / 1e6;
  return 1;
}

// The calling thread's time waiting on a runqueue so far (@hostapi.thread_run_delay_ms), in ms (-1: unsupported). A
// kernel without schedstats or a sandbox refusing the file is not asked again.
double mb_host_thread_run_delay_ms(void) {
  static int schedstat_disabled = 0;
  if (__atomic_load_n(&schedstat_disabled, __ATOMIC_RELAXED)) return -1.0;
  int fd = -1;
  for (int tries = 0; tries < 4; tries++) {
    fd = open("/proc/thread-self/schedstat", O_RDONLY | O_CLOEXEC);
    if (fd >= 0 || errno != EINTR) break;
  }
  if (fd < 0) {
    if (errno == ENOENT || errno == EACCES || errno == EPERM) __atomic_store_n(&schedstat_disabled, 1, __ATOMIC_RELAXED);
    return -1.0;
  }
  // (at most 4 reads, EINTR's counted; procfs gives the whole line at once, so one read where it ends in '\n')
  char buf[128];
  size_t got = 0;
  for (int reads = 0; reads < 4 && got < sizeof(buf) - 1; reads++) {
    ssize_t r = read(fd, buf + got, sizeof(buf) - 1 - got);
    if (r < 0) {
      if (errno == EINTR) continue;
      close(fd);
      return -1.0;
    }
    if (r == 0) break;
    got += (size_t)r;
    if (memchr(buf, '\n', got) != NULL) break;
  }
  close(fd);
  buf[got] = '\0';
  double ms = -1.0;
  return parse_schedstat_wait_ms(buf, got, &ms) ? ms : -1.0;
}

// The display's refresh rate in Hz (display_hz; 0: unknown).
double mb_host_display_hz(void) {
  if (!ws || !ws->win) return 0.0;
  GtkNative *nat = gtk_widget_get_native(ws->win);
  if (!nat) return 0.0;
  GdkSurface *surf = gtk_native_get_surface(nat);
  if (!surf) return 0.0;
  GdkDisplay *disp = gdk_surface_get_display(surf);
  if (!disp) return 0.0;
  GdkMonitor *mon = gdk_display_get_monitor_at_surface(disp, surf);
  if (!mon) return 0.0;
  int mhz = gdk_monitor_get_refresh_rate(mon);
  return mhz > 0 ? (double)mhz / 1000.0 : 0.0;
}

// (the system's idle seconds: hostapi::system_idle_seconds, any thread; linux_idle.h)
double mb_host_system_idle_seconds(void) { return mb_linux_system_idle_seconds(); }

double mb_host_mem_bytes(void) {
  long pages = 0, resident = 0;
  FILE *f = fopen("/proc/self/statm", "r");
  if (!f) return 0;
  int n = fscanf(f, "%ld %ld", &pages, &resident);
  fclose(f);
  return n == 2 ? (double)resident * sysconf(_SC_PAGESIZE) : 0;
}

// Files picked (pick.pion): GTK's file dialog (the desktop portal's chooser where there is one), more than one; pictures
// for the photo picker, anything for the file picker, no camera. Each read whole as the dialog answers unless by_path=1
// (`kind & 32`), told then on the main loop, between frames (picks_wake: never left for a frame to take as it
// begins). Non-local GVFS GFiles under by_path=1 stage off the main thread with GCancellable cancellation: held in a
// disk-backed immediately-unlinked fd under g_get_user_cache_dir()/invar/picked (<= 1 GiB/file, <= 2 GiB total,
// readable via mb_host_picked_read / mb_host_picked_release) when hold=1 (`kind & 16`), or read into bytes up to
// 16 MiB when hold=0. INVAR_PICK_FILES="<path>|<path>…" answers every ask with those files, no dialog (scripted runs;
// host_contract.sh linux picked), told so too.
#define LINUX_PICK_FILE_MOST (1ull << 30)
#define LINUX_PICK_HELD_TOTAL_MAX (2ull << 30)
#define LINUX_PICK_NONLOCAL_FALLBACK_MAX (16ull << 20)

typedef struct {
  int fd;
  uint64_t size;
} linux_held_file;

static GMutex held_mu;
static GHashTable *held_files;  // key: GINT_TO_POINTER(hid), value: linux_held_file *
static int32_t next_held = 1;
static uint64_t held_total_bytes = 0;

static const char *linux_held_dir(void) {
  static gsize once = 0;
  static char *dir = NULL;
  if (g_once_init_enter(&once)) {
    const char *base = g_get_user_cache_dir();
    char *p = (base && *base) ? g_build_filename(base, "invar", "picked", NULL)
                              : g_strdup_printf("%s/invar-picked-%lu", g_get_tmp_dir(), (unsigned long)geteuid());
    if (p && g_mkdir_with_parents(p, 0700) == 0) {
      struct stat st;
      if (lstat(p, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == geteuid()) {
        chmod(p, 0700);
        dir = p;
      } else {
        g_free(p);
      }
    } else {
      g_free(p);
    }
    g_once_init_leave(&once, 1);
  }
  return dir;
}

static int linux_held_try_reserve(uint64_t delta) {
  g_mutex_lock(&held_mu);
  int ok = (delta <= LINUX_PICK_HELD_TOTAL_MAX && held_total_bytes <= LINUX_PICK_HELD_TOTAL_MAX - delta);
  if (ok) held_total_bytes += delta;
  g_mutex_unlock(&held_mu);
  return ok;
}

static void linux_held_unreserve(uint64_t delta) {
  if (delta == 0) return;
  g_mutex_lock(&held_mu);
  held_total_bytes = (delta >= held_total_bytes) ? 0 : (held_total_bytes - delta);
  g_mutex_unlock(&held_mu);
}

static int linux_held_open_unlinked_fd(void) {
  const char *dir = linux_held_dir();
  if (!dir) return -1;
  static gint stage_seq = 0;
  for (int attempt = 0; attempt < 8; attempt++) {
    gint seq = g_atomic_int_add(&stage_seq, 1) + 1;
    char *tmp_path = g_strdup_printf("%s/held-%lu-%d-%u", dir, (unsigned long)getpid(), (int)seq,
                                     (unsigned)g_random_int());
    int flags = O_CREAT | O_EXCL | O_RDWR;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
    int fd = open(tmp_path, flags, 0600);
    if (fd >= 0) {
      // Unlink immediately so process exit or SIGKILL leaves zero residual files on disk.
      unlink(tmp_path);
      g_free(tmp_path);
      return fd;
    }
    int err = errno;
    g_free(tmp_path);
    if (err != EEXIST) return -1;
  }
  return -1;
}

// Registers an already-reserved unlinked fd into held_files. Takes ownership of `fd` and `size` reservation on success.
static int32_t linux_held_register_fd(int fd, uint64_t size) {
  if (fd < 0) return 0;
  g_mutex_lock(&held_mu);
  if (!held_files) held_files = g_hash_table_new(g_direct_hash, g_direct_equal);
  int32_t hid = next_held;
  do {
    hid = next_held++;
    if (next_held <= 0) next_held = 1;
  } while (hid <= 0 || g_hash_table_contains(held_files, GINT_TO_POINTER(hid)));
  linux_held_file *hf = g_new0(linux_held_file, 1);
  hf->fd = fd;
  hf->size = size;
  g_hash_table_insert(held_files, GINT_TO_POINTER(hid), hf);
  g_mutex_unlock(&held_mu);
  return hid;
}

int mb_host_picked_read(int32_t file, int64_t start, int64_t end, uint8_t **out, size_t *out_len) {
  if (!out || !out_len || file <= 0 || start < 0 || end < start) return -1;
  *out = NULL;
  *out_len = 0;
  int rfd = -1;
  uint64_t fsize = 0;
  int found = 0;
  g_mutex_lock(&held_mu);
  if (held_files) {
    linux_held_file *hf = g_hash_table_lookup(held_files, GINT_TO_POINTER(file));
    if (hf && hf->fd >= 0) {
      found = 1;
      fsize = hf->size;
      if ((uint64_t)start < fsize && (uint64_t)end > (uint64_t)start) {
#ifdef F_DUPFD_CLOEXEC
        rfd = fcntl(hf->fd, F_DUPFD_CLOEXEC, 0);
#else
        rfd = dup(hf->fd);
#endif
      }
    }
  }
  g_mutex_unlock(&held_mu);
  if (!found) return -1;
  uint64_t ustart = (uint64_t)start;
  uint64_t uend = (uint64_t)end;
  if (ustart >= fsize) return 0;
  if (uend > fsize) uend = fsize;
  uint64_t want = uend - ustart;
  if (want == 0) return 0;
  if (rfd < 0) return -1;
  if (want > (uint64_t)SIZE_MAX) {
    close(rfd);
    return -1;
  }
  uint8_t *buf = (uint8_t *)malloc((size_t)want);
  if (!buf) {
    close(rfd);
    return -1;
  }
  size_t got = 0;
  while (got < (size_t)want) {
    ssize_t r = pread(rfd, buf + got, (size_t)want - got, (off_t)(ustart + got));
    if (r < 0) {
      if (errno == EINTR) continue;
      free(buf);
      close(rfd);
      return -1;
    }
    if (r == 0) break;
    got += (size_t)r;
  }
  close(rfd);
  *out = buf;
  *out_len = got;
  return 0;
}

void mb_host_picked_release(int32_t file) {
  if (file <= 0) return;
  linux_held_file *hf = NULL;
  g_mutex_lock(&held_mu);
  if (held_files) {
    hf = g_hash_table_lookup(held_files, GINT_TO_POINTER(file));
    if (hf) {
      g_hash_table_steal(held_files, GINT_TO_POINTER(file));
      held_total_bytes = (hf->size >= held_total_bytes) ? 0 : (held_total_bytes - hf->size);
    }
  }
  g_mutex_unlock(&held_mu);
  if (hf) {
    if (hf->fd >= 0) close(hf->fd);
    g_free(hf);
  }
}

typedef struct {
  int32_t id;
  int state;    // 0 asking, 1 answered, -1 called off or failed
  int told;
  int by_path;  // 1: zero-copy metadata + local path via pk_info (kind & 32); 0: read whole (capped at 1 GiB)
  int hold;     // 1: non-local GVFS files under by_path=1 may be staged as held files (kind & 16)
  int taken;    // 1: caller queried pk_info at state == 1, transferring ownership of held_ids
  GCancellable *cancellable;
  GPtrArray *names;    // char *
  GPtrArray *bytes;    // GBytes *
  GPtrArray *infos;    // char *: "<held>\t<size>\t<path_or_uri>" when by_path=1 (NULL otherwise)
  GArray *held_ids;    // int32_t: held handles staged for this pick
  GPtrArray *dropped;  // GFile *: a drop's (drop_pick), read only once the app asks how it goes (mb_host_pick_state)
} pick;
static GHashTable *picks;  // key: GINT_TO_POINTER(id), value: pick *
static int32_t next_pick = 1;  // monotonic ids from 1

static void pick_free(gpointer p) {
  pick *k = p;
  if (!k) return;
  if (k->cancellable) {
    g_cancellable_cancel(k->cancellable);
    g_clear_object(&k->cancellable);
  }
  if (!k->taken && k->held_ids) {
    for (guint i = 0; i < k->held_ids->len; i++) {
      mb_host_picked_release(g_array_index(k->held_ids, int32_t, i));
    }
  }
  g_clear_pointer(&k->dropped, g_ptr_array_unref);
  g_clear_pointer(&k->names, g_ptr_array_unref);
  g_clear_pointer(&k->bytes, g_ptr_array_unref);
  g_clear_pointer(&k->infos, g_ptr_array_unref);
  g_clear_pointer(&k->held_ids, g_array_unref);
  g_free(k);
}

static pick *pick_of(int32_t id) {
  return (id > 0 && picks) ? g_hash_table_lookup(picks, GINT_TO_POINTER(id)) : NULL;
}

static pick *pick_new(int by_path, int hold, GPtrArray *dropped) {
  if (!picks) picks = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, pick_free);
  int32_t id = next_pick;
  do {
    id = next_pick++;
    if (next_pick <= 0) next_pick = 1;
  } while (id <= 0 || g_hash_table_contains(picks, GINT_TO_POINTER(id)));
  pick *k = g_new0(pick, 1);
  k->id = id;
  k->state = 0;
  k->told = 0;
  k->by_path = by_path;
  k->hold = hold;
  k->taken = 0;
  k->cancellable = g_cancellable_new();
  k->names = g_ptr_array_new_with_free_func(g_free);
  k->bytes = g_ptr_array_new_with_free_func((GDestroyNotify)g_bytes_unref);
  k->infos = by_path ? g_ptr_array_new_with_free_func(g_free) : NULL;
  k->held_ids = g_array_new(FALSE, FALSE, sizeof(int32_t));
  k->dropped = dropped;
  g_hash_table_insert(picks, GINT_TO_POINTER(id), k);
  return k;
}

static void drop_read_start(int32_t id, GPtrArray *files);  // a drop's files read (below)

static void linux_pick_add_path_into(GPtrArray *names, GPtrArray *bytes, GPtrArray *infos, const char *path,
                                     const char *basename_opt) {
  if (!names || !bytes || !infos || !path || !*path) return;
  struct stat st;
  if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || access(path, R_OK) != 0) return;
  char *name = basename_opt && *basename_opt ? g_strdup(basename_opt) : g_path_get_basename(path);
  if (!name) return;
  g_ptr_array_add(names, name);
  g_ptr_array_add(bytes, g_bytes_new(NULL, 0));
  g_ptr_array_add(infos, g_strdup_printf("0\t%llu\t%s", (unsigned long long)st.st_size, path));
}

static void linux_pick_add_path(pick *k, const char *path, const char *basename_opt) {
  if (!k) return;
  linux_pick_add_path_into(k->names, k->bytes, k->infos, path, basename_opt);
}

static char *linux_trim_dir_path(const char *path) {
  if (!path || !*path) return NULL;
  char *clean = g_strdup(path);
  if (!clean) return NULL;
  size_t len = strlen(clean);
  while (len > 1 && clean[len - 1] == '/') {
    clean[--len] = '\0';
  }
  return clean;
}

static void linux_pick_add_dir_path(pick *k, const char *raw_path) {
  if (!k || !k->infos || !raw_path || !*raw_path) return;
  char *clean = linux_trim_dir_path(raw_path);
  if (!clean) return;
  struct stat st;
  if (stat(clean, &st) != 0 || !S_ISDIR(st.st_mode) || access(clean, R_OK | X_OK) != 0) {
    g_free(clean);
    return;
  }
  char *name = g_path_get_basename(clean);
  if (!name) {
    g_free(clean);
    return;
  }
  g_ptr_array_add(k->names, name);
  g_ptr_array_add(k->bytes, g_bytes_new(NULL, 0));
  g_ptr_array_add(k->infos, g_strdup_printf("0\t0\t%s", clean));
  g_free(clean);
}

// Stage a non-local GFile stream under by_path=1:
// - hold=1: stream in 64 KiB chunks into an immediately-unlinked disk-backed fd under user cache dir (capped at
//   LINUX_PICK_FILE_MOST per file and LINUX_PICK_HELD_TOTAL_MAX across all active held files) and expose via
//   held_files (`<hid>\t<size>\t<uri>`), readable via mb_host_picked_read / released via mb_host_picked_release.
// - hold=0: budget-capped (<= 16 MiB) whole-file read into bytes (`0\t<size>\t`) with a stderr warning if skipped.
static void linux_pick_stage_stream_into(GInputStream *in, const char *name_in, const char *uri_in, uint64_t known_size,
                                         int hold, GCancellable *cancellable, GPtrArray *names, GPtrArray *bytes,
                                         GPtrArray *infos, GArray *held_ids) {
  if (!in || !names || !bytes || !infos) return;
  if (cancellable && g_cancellable_is_cancelled(cancellable)) return;
  const char *name = (name_in && *name_in) ? name_in : "file";
  const char *uri = uri_in ? uri_in : "";
  uint64_t limit = hold ? LINUX_PICK_FILE_MOST : LINUX_PICK_NONLOCAL_FALLBACK_MAX;
  if (known_size > limit) {
    // (of a file the person chose, how long its name is: the name is theirs)
    fprintf(stderr, "invar pick: skipping a non-local file (name of %lu) (%llu bytes exceeds %llu-byte limit)\n",
            (unsigned long)strlen(name), (unsigned long long)known_size, (unsigned long long)limit);
    return;
  }
  uint8_t buf[65536];
  if (hold) {
    int fd = linux_held_open_unlinked_fd();
    if (fd < 0) {
      fprintf(stderr, "invar pick: cannot open unlinked staging fd for a file (name of %lu): %s\n",
              (unsigned long)strlen(name), strerror(errno));
      return;
    }
    uint64_t total = 0;
    int ok = 1;
    for (;;) {
      if (cancellable && g_cancellable_is_cancelled(cancellable)) {
        ok = 0;
        break;
      }
      gssize r = g_input_stream_read(in, buf, sizeof buf, cancellable, NULL);
      if (r < 0) {
        ok = 0;
        break;
      }
      if (r == 0) break;
      if (total + (uint64_t)r > limit || !linux_held_try_reserve((uint64_t)r)) {
        fprintf(stderr, "invar pick: a non-local file (name of %lu) exceeded staging budget\n",
                (unsigned long)strlen(name));
        ok = 0;
        break;
      }
      total += (uint64_t)r;
      size_t off = 0;
      while (off < (size_t)r) {
        ssize_t w = write(fd, buf + off, (size_t)r - off);
        if (w < 0) {
          if (errno == EINTR) continue;
          ok = 0;
          break;
        }
        off += (size_t)w;
      }
      if (!ok) break;
    }
    if (!ok) {
      linux_held_unreserve(total);
      close(fd);
      return;
    }
    int32_t hid = linux_held_register_fd(fd, total);
    if (hid <= 0) {
      linux_held_unreserve(total);
      close(fd);
      return;
    }
    g_ptr_array_add(names, g_strdup(name));
    g_ptr_array_add(bytes, g_bytes_new(NULL, 0));
    g_ptr_array_add(infos, g_strdup_printf("%d\t%llu\t%s", (int)hid, (unsigned long long)total, uri));
    if (held_ids) g_array_append_val(held_ids, hid);
  } else {
    GByteArray *acc = g_byte_array_new();
    int ok = 1;
    for (;;) {
      if (cancellable && g_cancellable_is_cancelled(cancellable)) {
        ok = 0;
        break;
      }
      gssize r = g_input_stream_read(in, buf, sizeof buf, cancellable, NULL);
      if (r < 0) {
        ok = 0;
        break;
      }
      if (r == 0) break;
      if ((uint64_t)acc->len + (uint64_t)r > limit) {
        fprintf(stderr, "invar pick: a non-local file (name of %lu) exceeded %llu-byte hold=false fallback limit\n",
                (unsigned long)strlen(name), (unsigned long long)limit);
        ok = 0;
        break;
      }
      g_byte_array_append(acc, buf, (guint)r);
    }
    if (!ok) {
      g_byte_array_unref(acc);
      return;
    }
    gsize total = acc->len;
    GBytes *gb = g_byte_array_free_to_bytes(acc);
    g_ptr_array_add(names, g_strdup(name));
    g_ptr_array_add(bytes, gb);
    g_ptr_array_add(infos, g_strdup_printf("0\t%llu\t", (unsigned long long)total));
  }
}

static void linux_pick_stage_gfile_into(GFile *f, int hold, GCancellable *cancellable, GPtrArray *names,
                                        GPtrArray *bytes, GPtrArray *infos, GArray *held_ids) {
  if (!f || (cancellable && g_cancellable_is_cancelled(cancellable))) return;
  char *path = g_file_get_path(f);
  if (path) {
    char *base = g_file_get_basename(f);
    linux_pick_add_path_into(names, bytes, infos, path, base);
    g_free(base);
    g_free(path);
    return;
  }
  GFileInfo *fi = g_file_query_info(
      f, G_FILE_ATTRIBUTE_STANDARD_SIZE "," G_FILE_ATTRIBUTE_STANDARD_TYPE "," G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME,
      G_FILE_QUERY_INFO_NONE, cancellable, NULL);
  if (!fi) {
    if (!cancellable || !g_cancellable_is_cancelled(cancellable)) {
      char *uri = g_file_get_uri(f);
      fprintf(stderr, "invar pick: a non-local file (address of %lu) is unreadable\n",
              (unsigned long)(uri ? strlen(uri) : 0));
      g_free(uri);
    }
    return;
  }
  GFileType ftype = g_file_info_get_file_type(fi);
  goffset fsize = g_file_info_get_size(fi);
  const char *dname = g_file_info_get_display_name(fi);
  char *name = (dname && *dname) ? g_strdup(dname) : g_file_get_basename(f);
  g_object_unref(fi);
  if (ftype != G_FILE_TYPE_REGULAR) {
    g_free(name);
    return;
  }
  GFileInputStream *in = g_file_read(f, cancellable, NULL);
  char *uri = g_file_get_uri(f);
  if (in) {
    uint64_t known = fsize > 0 ? (uint64_t)fsize : 0;
    linux_pick_stage_stream_into(G_INPUT_STREAM(in), name, uri, known, hold, cancellable, names, bytes, infos,
                                 held_ids);
    g_input_stream_close(G_INPUT_STREAM(in), NULL, NULL);
    g_object_unref(in);
  } else if (!cancellable || !g_cancellable_is_cancelled(cancellable)) {
    fprintf(stderr, "invar pick: cannot open a non-local file (address of %lu)\n",
            (unsigned long)(uri ? strlen(uri) : 0));
  }
  g_free(uri);
  g_free(name);
}

// The picks answered since the app was last told, told now, between frames (pick_tell): what was picked taken into
// what reads it as it comes (ui's outside_take), a frame asked for only where something reads it.
static int picks_telling;
static gboolean picks_idle(gpointer data) {
  (void)data;
  picks_telling = 0;
  // (a frame asked for in the telling built while no window is on the screen too, as posted_idle's)
  WinSlot *o = &win_slots[0];
  int was = o->want_frame;
  o->want_frame = 0;
  if (outside_cb) pick_tell(outside_cb);
  else schedule();
  if (o->want_frame) away_frame_soon();
  o->want_frame |= was;
  return G_SOURCE_REMOVE;
}
static void picks_wake(void) {
  if (picks_telling) return;
  picks_telling = 1;
  g_idle_add_full(G_PRIORITY_HIGH_IDLE, picks_idle, NULL, NULL);
}

typedef struct {
  int32_t id;
  int hold;
  GCancellable *cancellable;
  GPtrArray *files;   // GFile * (when staging GFiles)
  GInputStream *stream;  // optional test stream for async staging path
  char *stream_name;
  char *stream_uri;
  uint64_t stream_known_size;
  GPtrArray *names;
  GPtrArray *bytes;
  GPtrArray *infos;
  GArray *held_ids;
} pick_stage_job;

static gboolean pick_stage_done(gpointer data) {
  pick_stage_job *j = data;
  pick *k = pick_of(j->id);
  if (k && k->state == 0 && k->infos && (!j->cancellable || !g_cancellable_is_cancelled(j->cancellable))) {
    g_ptr_array_extend_and_steal(k->names, g_steal_pointer(&j->names));
    g_ptr_array_extend_and_steal(k->bytes, g_steal_pointer(&j->bytes));
    g_ptr_array_extend_and_steal(k->infos, g_steal_pointer(&j->infos));
    for (guint i = 0; i < j->held_ids->len; i++) {
      int32_t hid = g_array_index(j->held_ids, int32_t, i);
      g_array_append_val(k->held_ids, hid);
    }
    k->state = k->names->len > 0 ? 1 : -1;
    picks_wake();
  } else if (j->held_ids) {
    for (guint i = 0; i < j->held_ids->len; i++) {
      mb_host_picked_release(g_array_index(j->held_ids, int32_t, i));
    }
  }
  g_clear_object(&j->cancellable);
  g_clear_object(&j->stream);
  g_free(j->stream_name);
  g_free(j->stream_uri);
  g_clear_pointer(&j->names, g_ptr_array_unref);
  g_clear_pointer(&j->bytes, g_ptr_array_unref);
  g_clear_pointer(&j->infos, g_ptr_array_unref);
  g_clear_pointer(&j->held_ids, g_array_unref);
  g_clear_pointer(&j->files, g_ptr_array_unref);
  g_free(j);
  return G_SOURCE_REMOVE;
}

static gpointer pick_stage_run(gpointer data) {
  pick_stage_job *j = data;
  if (j->stream) {
    linux_pick_stage_stream_into(j->stream, j->stream_name, j->stream_uri, j->stream_known_size, j->hold,
                                 j->cancellable, j->names, j->bytes, j->infos, j->held_ids);
  } else if (j->files) {
    for (guint i = 0; i < j->files->len; i++) {
      if (j->cancellable && g_cancellable_is_cancelled(j->cancellable)) break;
      GFile *f = g_ptr_array_index(j->files, i);
      linux_pick_stage_gfile_into(f, j->hold, j->cancellable, j->names, j->bytes, j->infos, j->held_ids);
    }
  }
  g_idle_add_full(G_PRIORITY_HIGH_IDLE, pick_stage_done, j, NULL);
  return NULL;
}

static void pick_done_files(int32_t id, GObject *src, GListModel *files) {
  pick *k = pick_of(id);
  if (k && k->state == 0) {
    int has_nonlocal = 0;
    guint n_items = files ? g_list_model_get_n_items(files) : 0;
    if (k->by_path) {
      for (guint i = 0; i < n_items; i++) {
        GFile *f = g_list_model_get_item(files, i);
        char *p = g_file_get_path(f);
        if (!p) has_nonlocal = 1;
        g_free(p);
        g_object_unref(f);
        if (has_nonlocal) break;
      }
    }
    if (k->by_path && has_nonlocal) {
      pick_stage_job *j = g_new0(pick_stage_job, 1);
      j->id = id;
      j->hold = k->hold;
      j->cancellable = k->cancellable ? g_object_ref(k->cancellable) : NULL;
      j->files = g_ptr_array_new_with_free_func(g_object_unref);
      j->names = g_ptr_array_new_with_free_func(g_free);
      j->bytes = g_ptr_array_new_with_free_func((GDestroyNotify)g_bytes_unref);
      j->infos = g_ptr_array_new_with_free_func(g_free);
      j->held_ids = g_array_new(FALSE, FALSE, sizeof(int32_t));
      for (guint i = 0; i < n_items; i++) {
        g_ptr_array_add(j->files, g_list_model_get_item(files, i));
      }
      if (files) g_object_unref(files);
      g_object_unref(src);
      g_thread_unref(g_thread_new("invar-pick-stage", pick_stage_run, j));
      return;
    }
    for (guint i = 0; i < n_items; i++) {
      GFile *f = g_list_model_get_item(files, i);
      if (k->by_path) {
        char *path = g_file_get_path(f);
        if (path) {
          char *base = g_file_get_basename(f);
          linux_pick_add_path(k, path, base);
          g_free(base);
          g_free(path);
        }
      } else {
        GFileInfo *fi = g_file_query_info(f, G_FILE_ATTRIBUTE_STANDARD_SIZE "," G_FILE_ATTRIBUTE_STANDARD_TYPE,
                                          G_FILE_QUERY_INFO_NONE, NULL, NULL);
        int ok_size = fi && g_file_info_get_file_type(fi) == G_FILE_TYPE_REGULAR &&
                      (uint64_t)g_file_info_get_size(fi) <= LINUX_PICK_FILE_MOST;
        if (fi) g_object_unref(fi);
        if (ok_size) {
          char *data_ = NULL;
          gsize n = 0;
          if (g_file_load_contents(f, NULL, &data_, &n, NULL, NULL)) {
            if ((uint64_t)n <= LINUX_PICK_FILE_MOST) {
              g_ptr_array_add(k->names, g_file_get_basename(f));
              g_ptr_array_add(k->bytes, g_bytes_new_take(data_, n));
            } else {
              g_free(data_);
            }
          }
        }
      }
      g_object_unref(f);
    }
    k->state = (files && k->names->len > 0) ? 1 : -1;
  }
  if (files) g_object_unref(files);
  g_object_unref(src);
  picks_wake();
}

static void pick_done(GObject *src, GAsyncResult *res, gpointer data) {
  int32_t id = (int32_t)GPOINTER_TO_INT(data);
  GListModel *files = gtk_file_dialog_open_multiple_finish(GTK_FILE_DIALOG(src), res, NULL);
  pick_done_files(id, src, files);
}

static void pick_single_done(GObject *src, GAsyncResult *res, gpointer data) {
  int32_t id = (int32_t)GPOINTER_TO_INT(data);
  GFile *f = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(src), res, NULL);
  GListStore *store = NULL;
  if (f) {
    store = g_list_store_new(G_TYPE_FILE);
    g_list_store_append(store, f);
    g_object_unref(f);
  }
  pick_done_files(id, src, store ? G_LIST_MODEL(store) : NULL);
}

static void pick_folder_done(GObject *src, GAsyncResult *res, gpointer data) {
  int32_t id = (int32_t)GPOINTER_TO_INT(data);
  pick *k = pick_of(id);
  GFile *f = gtk_file_dialog_select_folder_finish(GTK_FILE_DIALOG(src), res, NULL);
  if (k && k->state == 0) {
    if (f) {
      char *path = g_file_get_path(f);
      if (path) {
        linux_pick_add_dir_path(k, path);
        g_free(path);
      } else {
        char *uri = g_file_get_uri(f);
        fprintf(stderr, "invar pick: a non-local folder (address of %lu) has no local path\n",
                (unsigned long)(uri ? strlen(uri) : 0));
        g_free(uri);
      }
      k->state = k->names->len > 0 ? 1 : -1;
    } else {
      k->state = -1;
    }
  }
  if (f) g_object_unref(f);
  g_object_unref(src);
  picks_wake();
}

int32_t mb_host_pick_start(int32_t kind) {
  int by_path = (kind & 32) != 0;      // 32: zero-copy metadata + path via pk_info
  int hold = (kind & 16) != 0;         // 16: allow staging non-local GVFS files as held handles under by_path=1
  int single = (kind & 64) != 0;       // 64: single-file selection
  int images_only = (kind & 128) != 0; // 128: filter to image/*
  int what = kind & 15;
  if (what != 1 && what != 2 && what != 4) return 0;
  const char *canned = invar_getenv("INVAR_PICK_FILES");
  if ((!canned || !*canned) && (!ws || !ws->win)) return 0;
  // PickKind::Folder (4) always returns O(1) directory metadata + path in k->infos (zero recursive walk).
  pick *k = pick_new(by_path || what == 4, hold, NULL);
  int32_t id = k->id;
  if (canned && *canned) {
    char **paths = g_strsplit(canned, "|", -1);
    if (what == 4) {
      for (int i = 0; paths[i]; i++) {
        linux_pick_add_dir_path(k, paths[i]);
      }
      g_strfreev(paths);
      k->state = k->names->len > 0 ? 1 : -1;
      picks_wake();
      return id;
    }
    for (int i = 0; paths[i]; i++) {
      if (by_path) {
        linux_pick_add_path(k, paths[i], NULL);
      } else {
        struct stat st;
        if (*paths[i] && stat(paths[i], &st) == 0 && S_ISREG(st.st_mode) &&
            (uint64_t)st.st_size <= LINUX_PICK_FILE_MOST) {
          char *data_ = NULL;
          gsize n = 0;
          if (g_file_get_contents(paths[i], &data_, &n, NULL)) {
            if ((uint64_t)n <= LINUX_PICK_FILE_MOST) {
              g_ptr_array_add(k->names, g_path_get_basename(paths[i]));
              g_ptr_array_add(k->bytes, g_bytes_new_take(data_, n));
            } else {
              g_free(data_);
            }
          }
        }
      }
    }
    g_strfreev(paths);
    k->state = k->names->len > 0 ? 1 : -1;
    picks_wake();
    return id;
  }
  GtkFileDialog *d = gtk_file_dialog_new();
  if (what == 4) {
    gtk_file_dialog_select_folder(d, GTK_WINDOW(ws->win), k->cancellable, pick_folder_done, GINT_TO_POINTER(id));
    return id;
  }
  if (what == 1 || (what == 2 && images_only)) {
    GtkFileFilter *f = gtk_file_filter_new();
    gtk_file_filter_add_mime_type(f, "image/*");
    GListStore *filters = g_list_store_new(GTK_TYPE_FILE_FILTER);
    g_list_store_append(filters, f);
    gtk_file_dialog_set_filters(d, G_LIST_MODEL(filters));
    gtk_file_dialog_set_default_filter(d, f);
    g_object_unref(filters);
    g_object_unref(f);
  }
  if (single) {
    gtk_file_dialog_open(d, GTK_WINDOW(ws->win), k->cancellable, pick_single_done, GINT_TO_POINTER(id));
  } else {
    gtk_file_dialog_open_multiple(d, GTK_WINDOW(ws->win), k->cancellable, pick_done, GINT_TO_POINTER(id));
  }
  return id;
}

typedef struct {
  int32_t id;
  int32_t state;
} pick_notice;

// The picks answered since the app was last told, told it (picks_idle).
// Snapshot ready notices before invoking `tell` because the callback may synchronously call mb_host_pick_end().
static void pick_tell(mb_outside_fn tell) {
  if (!picks) return;
  GArray *ready = g_array_new(FALSE, FALSE, sizeof(pick_notice));
  GHashTableIter it;
  gpointer key = NULL, val = NULL;
  g_hash_table_iter_init(&it, picks);
  while (g_hash_table_iter_next(&it, &key, &val)) {
    pick *k = val;
    if (k && k->state != 0 && !k->told) {
      k->told = 1;
      pick_notice n = {k->id, k->state};
      g_array_append_val(ready, n);
    }
  }
  if (tell) {
    for (guint i = 0; i < ready->len; i++) {
      pick_notice n = g_array_index(ready, pick_notice, i);
      tell(MB_OUTSIDE_PICK, n.id, n.state);
    }
  }
  g_array_unref(ready);
}

int32_t mb_host_pick_state(int32_t id) {
  pick *k = pick_of(id);
  if (!k) return -1;
  // (a drop's files, asked for: read from now, drop_pick)
  if (k->dropped) drop_read_start(id, g_steal_pointer(&k->dropped));
  return k->state;
}
int32_t mb_host_pick_count(int32_t id) {
  pick *k = pick_of(id);
  return k && k->state == 1 ? (int32_t)k->names->len : 0;
}
moonbit_string_t mb_host_pick_name(int32_t id, int32_t i) {
  pick *k = pick_of(id);
  return k && i >= 0 && i < mb_host_pick_count(id) ? mstr(g_ptr_array_index(k->names, i)) : moonbit_make_string_raw(0);
}
moonbit_bytes_t mb_host_pick_bytes(int32_t id, int32_t i) {
  pick *k = pick_of(id);
  if (!k || i < 0 || i >= mb_host_pick_count(id)) return moonbit_make_bytes(0, 0);
  gsize n = 0;
  const void *p = g_bytes_get_data(g_ptr_array_index(k->bytes, i), &n);
  moonbit_bytes_t b = moonbit_make_bytes((int32_t)n, 0);
  if (n) memcpy(b, p, n);
  return b;
}
// zero-copy metadata + path ("0\t<size>\t<path>") or held non-local ("<hid>\t<size>\t<uri>") when started with by_path=true
moonbit_string_t mb_host_pick_info(int32_t id, int32_t i) {
  pick *k = pick_of(id);
  if (!k || k->state != 1) return moonbit_make_string_raw(0);
  k->taken = 1;
  return k->infos && i >= 0 && i < (int32_t)k->infos->len ? mstr(g_ptr_array_index(k->infos, i))
                                                           : moonbit_make_string_raw(0);
}
void mb_host_pick_end(int32_t id) {
  if (id > 0 && picks) g_hash_table_remove(picks, GINT_TO_POINTER(id));
}

// Test hooks for linux_pick_test.c (exercises exact async pick_stage_run -> pick_stage_done, GCancellable,
// unlinked-fd crash-safety, global staging budget, and live table reclamation without a GTK file dialog).
int32_t mb_linux_pick_stage_async_for_test(int32_t kind, GInputStream *in, const char *name, const char *uri,
                                           uint64_t known_size) {
  int by_path = (kind & 32) != 0;
  int hold = (kind & 16) != 0;
  if (!by_path || !in) return 0;
  pick *k = pick_new(1, hold, NULL);
  pick_stage_job *j = g_new0(pick_stage_job, 1);
  j->id = k->id;
  j->hold = hold;
  j->cancellable = k->cancellable ? g_object_ref(k->cancellable) : NULL;
  j->stream = g_object_ref(in);
  j->stream_name = g_strdup(name ? name : "file");
  j->stream_uri = g_strdup(uri ? uri : "");
  j->stream_known_size = known_size;
  j->names = g_ptr_array_new_with_free_func(g_free);
  j->bytes = g_ptr_array_new_with_free_func((GDestroyNotify)g_bytes_unref);
  j->infos = g_ptr_array_new_with_free_func(g_free);
  j->held_ids = g_array_new(FALSE, FALSE, sizeof(int32_t));
  g_thread_unref(g_thread_new("invar-pick-stage", pick_stage_run, j));
  return k->id;
}
int32_t mb_linux_pick_live_count_for_test(void) {
  return picks ? (int32_t)g_hash_table_size(picks) : 0;
}
int32_t mb_linux_held_live_count_for_test(void) {
  g_mutex_lock(&held_mu);
  int32_t n = held_files ? (int32_t)g_hash_table_size(held_files) : 0;
  g_mutex_unlock(&held_mu);
  return n;
}
uint64_t mb_linux_held_total_bytes_for_test(void) {
  g_mutex_lock(&held_mu);
  uint64_t n = held_total_bytes;
  g_mutex_unlock(&held_mu);
  return n;
}
const char *mb_linux_held_dir_for_test(void) { return linux_held_dir(); }

// ---- let go on the window ----

// Files dragged in from outside (a file manager) and let go on the window (packages/ui/src/drop.pion), as macOS's MBView takes them:
// where they are held, posted on `invar.drop` as they move ({"type":"over","x","y"}, {"type":"left"}), then let go, with
// where each is and the pick their reading is, read once the app takes them as files ({"type":"drop","x","y","pick",
// "paths":[{"path","dir","size"}]}: a field, or a chat as this station's files, takes them by their paths, unread).
// Only files of this machine's are taken (a browser's link comes as a list of files too, of its own scheme: none of
// them, so nothing let go, as macOS takes file URLs alone). Words dragged in (another app's text) are said only as
// they are let go, with what they say ({"type":"words","x","y","text"}). Either let go here, the window comes to the
// front with the keys, as a click on it would give them. GTK's drop target on the canvas, in its coordinates (points);
// a scripted run's drop (INVAR_DRIVE `drop`: mb_host_drive 13) goes the same way from the files it names.

static void drop_post(const char *json, size_t n) { mb_post("invar.drop", json, n, NULL, 0); }

// A drop's files read (a thread's, walked into where they were let go: a folder's by their way down from it, "照片/2026/a.jpg",
// each folder itself named with a "/" at its end and no bytes), then given to its pick on the main loop.
typedef struct {
  int id;
  GPtrArray *files;  // GFile *
  GPtrArray *names, *bytes;
} drop_read;

static void drop_read_one(drop_read *r, GFile *f, const char *name, int top, int depth) {
  GFileInfo *info = g_file_query_info(f, G_FILE_ATTRIBUTE_STANDARD_TYPE "," G_FILE_ATTRIBUTE_STANDARD_SIZE,
                                      top ? G_FILE_QUERY_INFO_NONE : G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, NULL);
  if (!info) return;
  GFileType type = g_file_info_get_file_type(info);
  if (type == G_FILE_TYPE_SYMBOLIC_LINK) {
    // (a link in a folder: the file it names read, a folder it names not walked into)
    g_object_unref(info);
    info = g_file_query_info(f, G_FILE_ATTRIBUTE_STANDARD_TYPE "," G_FILE_ATTRIBUTE_STANDARD_SIZE,
                             G_FILE_QUERY_INFO_NONE, NULL, NULL);
    if (!info) return;
    type = g_file_info_get_file_type(info);
    if (type == G_FILE_TYPE_DIRECTORY) type = G_FILE_TYPE_UNKNOWN;
  }
  goffset size = g_file_info_get_size(info);
  g_object_unref(info);
  if (type == G_FILE_TYPE_DIRECTORY) {
    g_ptr_array_add(r->names, g_strconcat(name, "/", NULL));
    g_ptr_array_add(r->bytes, g_bytes_new(NULL, 0));
    GFileEnumerator *e = depth < 64 ? g_file_enumerate_children(f, G_FILE_ATTRIBUTE_STANDARD_NAME,
                                                                G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, NULL)
                                    : NULL;
    GFileInfo *c;
    while (e && (c = g_file_enumerator_next_file(e, NULL, NULL))) {
      GFile *child = g_file_get_child(f, g_file_info_get_name(c));
      char *child_name = g_strconcat(name, "/", g_file_info_get_name(c), NULL);
      drop_read_one(r, child, child_name, 0, depth + 1);
      g_free(child_name);
      g_object_unref(child);
      g_object_unref(c);
    }
    if (e) g_object_unref(e);
    return;
  }
  if (type != G_FILE_TYPE_REGULAR || size > ((goffset)1 << 30)) return;
  char *data = NULL;
  gsize n = 0;
  if (!g_file_load_contents(f, NULL, &data, &n, NULL, NULL)) return;
  g_ptr_array_add(r->names, g_strdup(name));
  g_ptr_array_add(r->bytes, g_bytes_new_take(data, n));
}

static gboolean drop_read_done(gpointer data) {
  drop_read *r = data;
  pick *k = pick_of(r->id);
  // (a pick let go meanwhile, mb_host_pick_end: what was read let go too)
  if (k && k->state == 0) {
    g_ptr_array_extend_and_steal(k->names, g_steal_pointer(&r->names));
    g_ptr_array_extend_and_steal(k->bytes, g_steal_pointer(&r->bytes));
    k->state = k->names->len > 0 ? 1 : -1;
    picks_wake();
  }
  if (r->names) g_ptr_array_unref(r->names);
  if (r->bytes) g_ptr_array_unref(r->bytes);
  g_ptr_array_unref(r->files);
  g_free(r);
  return G_SOURCE_REMOVE;
}

static gpointer drop_read_run(gpointer data) {
  drop_read *r = data;
  for (guint i = 0; i < r->files->len; i++) {
    GFile *f = g_ptr_array_index(r->files, i);
    char *name = g_file_get_basename(f);
    drop_read_one(r, f, name ? name : "file", 1, 0);
    g_free(name);
  }
  g_idle_add_full(G_PRIORITY_HIGH_IDLE, drop_read_done, r, NULL);
  return NULL;
}

static void drop_read_start(int32_t id, GPtrArray *files) {
  drop_read *r = g_new0(drop_read, 1);
  r->id = id;
  r->files = files;
  r->names = g_ptr_array_new_with_free_func(g_free);
  r->bytes = g_ptr_array_new_with_free_func((GDestroyNotify)g_bytes_unref);
  g_thread_unref(g_thread_new("invar-drop", drop_read_run, r));
}

// A pick of the files let go (GFile *, its own refs), read once the app asks how it goes
static int32_t drop_pick(GPtrArray *files) {
  pick *k = pick_new(0, 0, files);
  return k->id;
}

// a drop's end with nothing let go, said of window `wid`
static void drop_left(int wid) {
  char b[48];
  int n = snprintf(b, sizeof b, "{\"type\":\"left\",\"wid\":%d}", wid);
  drop_post(b, (size_t)n);
}

// window `wid` brought to the front, its canvas given the keys (none where it has closed meanwhile: never the first in
// its place)
static void drop_front(int wid) {
  if (wid < 0 || wid >= MB_WINS || !win_slots[wid].win) return;
  WinSlot *o = &win_slots[wid];
  gtk_window_present(GTK_WINDOW(o->win));
  if (o->area) gtk_widget_grab_focus(o->area);
}

// files let go at (x, y) of window `wid`'s canvas: where each is said, their pick made, that window brought to the front
static void drop_files_at(int wid, GPtrArray *files, double x, double y) {
  if (!files->len) {
    g_ptr_array_unref(files);
    drop_left(wid);
    return;
  }
  GString *paths = g_string_new("");
  for (guint i = 0; i < files->len; i++) {
    GFile *f = g_ptr_array_index(files, i);
    char *path = g_file_get_path(f);
    if (!path) continue;
    GFileInfo *info = g_file_query_info(f, G_FILE_ATTRIBUTE_STANDARD_TYPE "," G_FILE_ATTRIBUTE_STANDARD_SIZE,
                                        G_FILE_QUERY_INFO_NONE, NULL, NULL);
    int dir = info && g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY;
    goffset size = info && !dir ? g_file_info_get_size(info) : 0;
    if (info) g_object_unref(info);
    g_string_append(paths, paths->len ? ",{\"path\":\"" : "{\"path\":\"");
    json_put(paths, path);
    g_string_append_printf(paths, "\",\"dir\":%s,\"size\":%" G_GINT64_FORMAT "}", dir ? "true" : "false", (gint64)size);
    g_free(path);
  }
  int id = drop_pick(files);
  GString *m = g_string_new("");
  g_string_printf(m, "{\"type\":\"drop\",\"x\":%.1f,\"y\":%.1f,\"pick\":%d,\"paths\":[%s],\"wid\":%d}", x, y, id,
                  paths->str, wid);
  drop_post(m->str, m->len);
  g_string_free(m, TRUE);
  g_string_free(paths, TRUE);
  drop_front(wid);
}

static int drag_has_files(GtkDropTarget *t) {
  GdkDrop *d = gtk_drop_target_get_current_drop(t);
  return d && gdk_content_formats_contain_gtype(gdk_drop_get_formats(d), GDK_TYPE_FILE_LIST);
}

// (each window's target its own: data, the window's number, said with what it posts)
static GdkDragAction on_drag_over(GtkDropTarget *t, double x, double y, gpointer data) {
  // (a window that has closed: nothing taken over it, nothing said)
  int wid = win_of_key(data);
  if (wid < 0) return 0;
  // (words: nothing said till they are let go, no files held over the window)
  if (!drag_has_files(t)) return GDK_ACTION_COPY;
  char b[128];
  int n = snprintf(b, sizeof b, "{\"type\":\"over\",\"x\":%.1f,\"y\":%.1f,\"wid\":%d}", x, y, wid);
  drop_post(b, (size_t)n);
  return GDK_ACTION_COPY;
}

static void on_drag_left(GtkDropTarget *t, gpointer data) {
  int wid = win_of_key(data);
  if (wid < 0) return;
  if (drag_has_files(t)) drop_left(wid);
}

static gboolean on_dropped(GtkDropTarget *t, const GValue *v, double x, double y, gpointer data) {
  (void)t;
  // (let go over a window that has closed: not taken)
  int wid = win_of_key(data);
  if (wid < 0) return FALSE;
  if (G_VALUE_HOLDS(v, GDK_TYPE_FILE_LIST)) {
    GPtrArray *files = g_ptr_array_new_with_free_func(g_object_unref);
    for (GSList *l = gdk_file_list_get_files(g_value_get_boxed(v)); l; l = l->next)
      if (g_file_is_native(l->data)) g_ptr_array_add(files, g_object_ref(l->data));
    drop_files_at(wid, files, x, y);
    return TRUE;
  }
  const char *words = G_VALUE_HOLDS_STRING(v) ? g_value_get_string(v) : NULL;
  if (!words || !*words) return FALSE;
  GString *m = g_string_new("");
  g_string_printf(m, "{\"type\":\"words\",\"x\":%.1f,\"y\":%.1f,\"wid\":%d,\"text\":\"", x, y, wid);
  json_put(m, words);
  g_string_append(m, "\"}");
  drop_post(m->str, m->len);
  g_string_free(m, TRUE);
  drop_front(wid);
  return TRUE;
}

// the canvas of the window in place takes what is let go on it: files first, else words
static void drop_start(void) {
  gpointer wid = win_key(win_active);
  GtkDropTarget *t = gtk_drop_target_new(G_TYPE_INVALID, GDK_ACTION_COPY);
  GType types[2] = {GDK_TYPE_FILE_LIST, G_TYPE_STRING};
  gtk_drop_target_set_gtypes(t, types, 2);
  g_signal_connect(t, "enter", G_CALLBACK(on_drag_over), wid);
  g_signal_connect(t, "motion", G_CALLBACK(on_drag_over), wid);
  g_signal_connect(t, "leave", G_CALLBACK(on_drag_left), wid);
  g_signal_connect(t, "drop", G_CALLBACK(on_dropped), wid);
  gtk_widget_add_controller(ws->area, GTK_EVENT_CONTROLLER(t));
}

// A scripted run's drop (mb_host_drive 13): "<x> <y> <path>|<path>…", the files let go there as a file manager's are.
static int drop_drive(const char *text) {
  double x = 0, y = 0;
  int at = 0;
  if (sscanf(text, "%lf %lf %n", &x, &y, &at) != 2 || !at) return 0;
  GPtrArray *files = g_ptr_array_new_with_free_func(g_object_unref);
  char **paths = g_strsplit(text + at, "|", -1);
  for (int i = 0; paths[i]; i++)
    if (*paths[i]) g_ptr_array_add(files, g_file_new_for_path(paths[i]));
  g_strfreev(paths);
  drop_files_at(win_active, files, x, y);
  return 1;
}

// The gallery (gallery.pion): none on this host; no photo of it picked.
int32_t mb_host_gallery_access(void) { return -1; }
void mb_host_gallery_ask(void) {}
int32_t mb_host_gallery_answers(void) { return 0; }
int32_t mb_host_gallery_read(void) { return 0; }
int32_t mb_host_gallery_read_state(int32_t id) {
  (void)id;
  return -1;
}
moonbit_string_t mb_host_gallery_read_rows(int32_t id) {
  (void)id;
  return moonbit_make_string_raw(0);
}
void mb_host_gallery_read_end(int32_t id) { (void)id; }
int32_t mb_host_pick_photo(moonbit_string_t src) {
  (void)src;
  return 0;
}

// Text in a legacy encoding (charset.pion): iconv's, by IANA's names (a byte with no mapping: U+FFFD).
int32_t mb_host_charset_known(moonbit_string_t charset) {
  char *c = utf8(charset);
  GIConv cd = g_iconv_open("UTF-8", c);
  g_free(c);
  if (cd == (GIConv)-1) return 0;
  g_iconv_close(cd);
  return 1;
}

moonbit_string_t mb_host_charset_decode(moonbit_bytes_t data, moonbit_string_t charset) {
  char *c = utf8(charset);
  gsize n = 0;
  char *u = g_convert_with_fallback((const char *)data, Moonbit_array_length(data), "UTF-8", c, "\xef\xbf\xbd", NULL,
                                    &n, NULL);
  g_free(c);
  moonbit_string_t s = mstr(u ? u : "");
  g_free(u);
  return s;
}

// ---------------------------------------------------------------------------
// Files kept (keep.pion) and saved (save_file): into the user's Downloads folder (XDG's; INVAR_DOWNLOADS_DIR instead,
// for scripted runs), either way (no save dialog yet); a name taken gets " (2)", " (3)"… before its extension.

static char *keep_dir(void) {
  const char *over = invar_getenv("INVAR_DOWNLOADS_DIR");
  const char *d = over && *over ? over : g_get_user_special_dir(G_USER_DIRECTORY_DOWNLOAD);
  char *dir = d ? g_strdup(d) : g_build_filename(g_get_home_dir(), "Downloads", NULL);
  g_mkdir_with_parents(dir, 0755);
  return dir;
}

// the app's name for a file made safe for a folder (no separator, never empty, ".", "..")
static char *keep_safe(moonbit_string_t name) {
  char *n = utf8(name);
  for (char *c = n; *c; c++)
    if (*c == '/' || (unsigned char)*c < 32) *c = '_';
  if (!*n || !strcmp(n, ".") || !strcmp(n, "..")) {
    g_free(n);
    n = g_strdup("file");
  }
  return n;
}

// the i-th name tried in `dir` for `n`: n, then "base (2).ext"…
static char *keep_name(const char *dir, const char *n, int i) {
  if (i == 1) return g_build_filename(dir, n, NULL);
  const char *dot = strrchr(n, '.');
  if (!dot || dot == n) dot = n + strlen(n);
  char *name = g_strdup_printf("%.*s (%d)%s", (int)(dot - n), n, i, dot);
  char *p = g_build_filename(dir, name, NULL);
  g_free(name);
  return p;
}

int32_t mb_host_save_file(moonbit_string_t name, moonbit_bytes_t data) {
  char *dir = keep_dir(), *n = keep_safe(name);
  int ok = 0;
  for (int i = 1; i < 10000 && !ok; i++) {
    char *path = keep_name(dir, n, i);
    FILE *f = fopen(path, "wbx");
    if (f) {
      size_t len = (size_t)Moonbit_array_length(data);
      ok = fwrite(data, 1, len, f) == len;
      ok = fclose(f) == 0 && ok;
      if (!ok) remove(path);
      g_free(path);
      break;
    }
    g_free(path);
  }
  g_free(n);
  g_free(dir);
  return ok;
}

// each keep: its state (0 keeping, 1 kept, 2 called off, -1 failed), its name, its part file while its bytes come,
// where it went; way 4's (pick_save_path) its dialog's cancellable while it asks, and no part file.
// Heap-allocated and refcounted so table growth never moves a node and all file I/O runs under per-keep `io_mu`
// outside `g_keep_mu` (never stalling render-thread `kept()` queries).
typedef struct {
  pthread_mutex_t io_mu;
  int refcount;
  int state;
  int finishing;
  int ended;
  int is_save_path;
  FILE *part;
  char *name, *tmp, *where;
  GCancellable *cancel;
} keep;
static pthread_mutex_t g_keep_mu = PTHREAD_MUTEX_INITIALIZER;
static keep **keeps;
static int nkeeps = 1;  // ids from 1

static keep *keep_of_locked(int32_t id) { return id > 0 && id < nkeeps ? keeps[id] : NULL; }

static keep *keep_retain_locked(int32_t id) {
  keep *k = keep_of_locked(id);
  if (k) k->refcount++;
  return k;
}

static void keep_release(keep *k) {
  if (!k) return;
  pthread_mutex_lock(&g_keep_mu);
  int dead = --k->refcount == 0;
  pthread_mutex_unlock(&g_keep_mu);
  if (!dead) return;
  if (k->part) fclose(k->part);
  if (k->tmp) remove(k->tmp);
  g_free(k->name);
  g_free(k->tmp);
  g_free(k->where);
  pthread_mutex_destroy(&k->io_mu);
  free(k);
}

// (only a part file this keep made itself is ever removed: `tmp` is NULL where none was made; called under `k->io_mu`)
static void keep_drop_io(keep *k) {
  if (k->part) fclose(k->part);
  k->part = NULL;
  if (k->tmp) remove(k->tmp);
  g_free(k->tmp);
  k->tmp = NULL;
}

// Way 4 (@hostapi.pick_save_path): only where to save, the path picked its answer; nothing made, opened or written
// there, no part file. The dialog's answer finds its keep again by id under `g_keep_mu`, and one let go of
// (state no longer 0) or cancelled is told no one; a place with no local path (a GVFS one) fails, closed.
static void keep_save_answer(int32_t id, GFile *f, const GError *err) {
  int notify = 0;
  GCancellable *cancel_drop = NULL;
  pthread_mutex_lock(&g_keep_mu);
  keep *k = keep_of_locked(id);
  if (k && !k->ended && k->state == 0) {
    char *path = f ? g_file_get_path(f) : NULL;
    if (path && *path) {
      k->where = path;
      path = NULL;
      k->state = 1;
    } else if (!f && g_error_matches(err, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_DISMISSED)) {
      k->state = 2;
    } else {
      if (f) fprintf(stderr, "invar keep: a place to save with no local path, refused\n");
      k->state = -1;
    }
    g_free(path);
    cancel_drop = k->cancel;
    k->cancel = NULL;
    notify = 1;
  }
  pthread_mutex_unlock(&g_keep_mu);
  if (cancel_drop) g_object_unref(cancel_drop);
  if (notify) schedule();
}

static void keep_save_done(GObject *src, GAsyncResult *res, gpointer data) {
  GError *err = NULL;
  GFile *f = gtk_file_dialog_save_finish(GTK_FILE_DIALOG(src), res, &err);
  keep_save_answer((int32_t)GPOINTER_TO_INT(data), f, err);
  if (err) g_error_free(err);
  if (f) g_object_unref(f);
  g_object_unref(src);
}

static void keep_save_path(keep *k, int32_t id) {
  const char *over = invar_getenv("INVAR_DOWNLOADS_DIR");
  if (over && *over) {
    pthread_mutex_lock(&g_keep_mu);
    k->where = g_build_filename(over, k->name, NULL);
    k->state = 1;
    pthread_mutex_unlock(&g_keep_mu);
    schedule();
    return;
  }
  if (!ws || !ws->win) {
    pthread_mutex_lock(&g_keep_mu);
    k->state = -1;
    pthread_mutex_unlock(&g_keep_mu);
    return;
  }
  GtkFileDialog *d = gtk_file_dialog_new();
  gtk_file_dialog_set_initial_name(d, k->name);
  const char *dl = g_get_user_special_dir(G_USER_DIRECTORY_DOWNLOAD);
  if (dl && g_file_test(dl, G_FILE_TEST_IS_DIR)) {
    GFile *folder = g_file_new_for_path(dl);
    gtk_file_dialog_set_initial_folder(d, folder);
    g_object_unref(folder);
  }
  GCancellable *c = g_cancellable_new();
  pthread_mutex_lock(&g_keep_mu);
  k->cancel = c;
  pthread_mutex_unlock(&g_keep_mu);
  gtk_file_dialog_save(d, GTK_WINDOW(ws->win), c, keep_save_done, GINT_TO_POINTER(id));
}

// (tests/linux_pick_test.c: a way 4 keep left asking as its dialog would, and the dialog's answer told it)
int32_t mb_linux_keep_save_asking_for_test(moonbit_string_t name);
void mb_linux_keep_save_answer_for_test(int32_t id, GFile *f, const GError *err);
int mb_linux_keep_save_has_cancel_for_test(int32_t id);

// a keep begun: its part file a new one of its own (keep_stage.h: never over, nor through, a file or link already at
// its name); 0 where there is no memory for it
int32_t mb_host_keep_begin(moonbit_string_t name, moonbit_string_t mime, int32_t way) {
  (void)mime;
  keep *k = calloc(1, sizeof *k);
  if (!k) return 0;
  pthread_mutex_init(&k->io_mu, NULL);
  k->refcount = 2;  // 1 for table, 1 for local init
  k->name = keep_safe(name);
  k->is_save_path = (way == 4);
  pthread_mutex_lock(&g_keep_mu);
  keep **grown = realloc(keeps, sizeof(keep *) * (size_t)(nkeeps + 1));
  if (!grown) {
    pthread_mutex_unlock(&g_keep_mu);
    k->refcount = 1;
    keep_release(k);
    return 0;
  }
  keeps = grown;
  int id = nkeeps++;
  keeps[id] = k;
  pthread_mutex_unlock(&g_keep_mu);
  if (way == 4) {
    keep_save_path(k, id);
    keep_release(k);
    return id;
  }
  pthread_mutex_lock(&k->io_mu);
  char *dir = keep_dir();
  char tmp[4096];
  k->part = mb_keep_stage_open(dir, (int)getpid(), id, tmp, sizeof tmp);
  g_free(dir);
  k->tmp = k->part ? g_strdup(tmp) : NULL;
  int opened = k->part != NULL;
  pthread_mutex_unlock(&k->io_mu);
  if (!opened) {
    pthread_mutex_lock(&g_keep_mu);
    if (k->state == 0) k->state = -1;
    pthread_mutex_unlock(&g_keep_mu);
  }
  keep_release(k);
  return id;
}

int32_t mb_host_keep_append(int32_t id, moonbit_bytes_t data) {
  pthread_mutex_lock(&g_keep_mu);
  keep *k = keep_retain_locked(id);
  int ok_state = k && !k->ended && !k->finishing && !k->is_save_path && k->state == 0;
  pthread_mutex_unlock(&g_keep_mu);
  if (!ok_state) {
    keep_release(k);
    return 0;
  }
  pthread_mutex_lock(&k->io_mu);
  int wrote = 0;
  if (k->part) {
    size_t n = (size_t)Moonbit_array_length(data);
    wrote = fwrite(data, 1, n, k->part) == n;
    if (!wrote) keep_drop_io(k);
  }
  pthread_mutex_unlock(&k->io_mu);
  if (!wrote) {
    pthread_mutex_lock(&g_keep_mu);
    if (k->state == 0) k->state = -1;
    pthread_mutex_unlock(&g_keep_mu);
  }
  keep_release(k);
  return wrote ? 1 : 0;
}

// finished: the part file named as asked, under a name not taken (all disk I/O under `k->io_mu`, outside `g_keep_mu`)
void mb_host_keep_finish(int32_t id) {
  pthread_mutex_lock(&g_keep_mu);
  keep *k = keep_retain_locked(id);
  if (!k || k->ended || k->finishing || k->is_save_path || k->state != 0) {
    pthread_mutex_unlock(&g_keep_mu);
    keep_release(k);
    return;
  }
  k->finishing = 1;
  pthread_mutex_unlock(&g_keep_mu);
  pthread_mutex_lock(&k->io_mu);
  char *kept_path = NULL;
  if (k->part) {
    int ok = fclose(k->part) == 0;
    k->part = NULL;
    char *dir = keep_dir();
    for (int i = 1; ok && k->tmp && i < 10000; i++) {
      char *path = keep_name(dir, k->name, i);
      // (link: fails when the name is taken, never over another's file)
      if (link(k->tmp, path) == 0) {
        remove(k->tmp);
        g_free(k->tmp);
        k->tmp = NULL;
        kept_path = path;
        break;
      }
      g_free(path);
    }
    g_free(dir);
  }
  if (!kept_path) keep_drop_io(k);
  pthread_mutex_unlock(&k->io_mu);
  pthread_mutex_lock(&g_keep_mu);
  int notify = !k->ended;
  if (notify) {
    if (kept_path) {
      k->where = kept_path;
      kept_path = NULL;
      k->state = 1;
    } else {
      k->state = -1;
    }
  }
  pthread_mutex_unlock(&g_keep_mu);
  g_free(kept_path);
  keep_release(k);
  if (notify) mb_host_wake_now();
}

int32_t mb_host_keep_state(int32_t id) {
  pthread_mutex_lock(&g_keep_mu);
  keep *k = keep_of_locked(id);
  int32_t st = k ? k->state : -1;
  pthread_mutex_unlock(&g_keep_mu);
  return st;
}

moonbit_string_t mb_host_keep_where(int32_t id) {
  pthread_mutex_lock(&g_keep_mu);
  keep *k = keep_of_locked(id);
  moonbit_string_t out = k && k->state == 1 && k->where ? mstr(k->where) : moonbit_make_string_raw(0);
  pthread_mutex_unlock(&g_keep_mu);
  return out;
}

int32_t mb_linux_keep_save_asking_for_test(moonbit_string_t name) {
  keep *k = calloc(1, sizeof *k);
  if (!k) return 0;
  pthread_mutex_init(&k->io_mu, NULL);
  k->refcount = 1;
  k->is_save_path = 1;
  k->name = keep_safe(name);
  k->cancel = g_cancellable_new();
  pthread_mutex_lock(&g_keep_mu);
  keep **grown = realloc(keeps, sizeof(keep *) * (size_t)(nkeeps + 1));
  if (!grown) {
    pthread_mutex_unlock(&g_keep_mu);
    g_clear_object(&k->cancel);
    keep_release(k);
    return 0;
  }
  keeps = grown;
  int id = nkeeps++;
  keeps[id] = k;
  pthread_mutex_unlock(&g_keep_mu);
  return id;
}

void mb_linux_keep_save_answer_for_test(int32_t id, GFile *f, const GError *err) { keep_save_answer(id, f, err); }

int mb_linux_keep_save_has_cancel_for_test(int32_t id) {
  pthread_mutex_lock(&g_keep_mu);
  keep *k = keep_of_locked(id);
  int has = k && k->cancel != NULL;
  pthread_mutex_unlock(&g_keep_mu);
  return has;
}

void mb_host_keep_end(int32_t id) {
  GCancellable *cancel_drop = NULL;
  int drop_now = 0;
  pthread_mutex_lock(&g_keep_mu);
  keep *k = keep_of_locked(id);
  if (k) {
    keeps[id] = NULL;  // transfer table reference to local `k`
    drop_now = !k->finishing;
    k->ended = 1;
    if (k->state == 0) k->state = -1;
    cancel_drop = k->cancel;
    k->cancel = NULL;
  }
  pthread_mutex_unlock(&g_keep_mu);
  // (a save dialog still asking closed: its answer, after, told no one)
  if (cancel_drop) {
    g_cancellable_cancel(cancel_drop);
    g_object_unref(cancel_drop);
  }
  if (k) {
    if (drop_now) {
      pthread_mutex_lock(&k->io_mu);
      keep_drop_io(k);
      pthread_mutex_unlock(&k->io_mu);
    }
    keep_release(k);
  }
}
