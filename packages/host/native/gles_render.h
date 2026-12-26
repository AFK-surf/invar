// The OpenGL ES 3 renderer of the hosts that draw with it, Android's (android_host.c) and Linux's (linux_render.c):
// the same instances and shader as Metal and WebGL2 (a program of it for each group of kinds: use_prog), glass's
// passes, the frame presented last kept to be drawn again, its pixels read back. Included once, by the file that has
// GLES 3's functions declared (Android's <GLES3/gl3.h>, Linux's epoxy) and, before it:
//   LOG(...)                          a line of the host's log, printf's way
//   static GLuint image_tex(int id);  the texture an instance's image (slot 20) is drawn from; 0: none (yet)
//   static void view_parts_in(int tid, int32_t start, int32_t end);  a native view's picture's run (draw_kept below);
//                                     it may change an instance's c2 as drawn with inst_patch_c2
//   MB_VIEW_TEX                       the first of a native view picture's image ids (packages/hostapi/src/host.pion)
//   MB_VIEWS_UNDER (optional)         the host keeps its native views under the surface (Linux's pages), not drawn in it
//                                     (Android's; Linux's players): a view's run for which the host's
//                                     static int view_under(int tid) is true takes the canvas away where it shows
//                                     (draw_kept below)
//   MB_HOST_THREADS (optional)        the app runs on another thread than draws (Android's): the host defines
//                                     mb_host_render_dirty (what a frame says differs goes with the frame, handed to
//                                     gl_dirty_add as it is drawn), mb_render_drawn_pixels and mb_render_pixels_of
//                                     (done on the drawing thread: gles_drawn_pixels, gles_pixels_of) itself
// What is drawn where is the host's to say: the frame's size in points and its scale (cur_w, cur_h, cur_scale), the
// surface's in pixels (fb_w, fb_h), the framebuffer drawn into (target_fb); gl_setup once its context is current.
#define MB_GLES_RENDER 1  // (frame_mail.h, included after it, keeps its frames in it: fm_keep)
#include <pthread.h>
#include <stdint.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "contained.h"
#include "invar_env.h"
#include "bands.h"
// the groups of instances the host keeps, drawn out as gl_present takes a frame
#include "groups.h"
#include "atlas_pages.h"
#include <stdatomic.h>

// Every framebuffer bound for drawing goes through gl_bind_fb (GPU time by stage, below): as glBindFramebuffer.
static void gl_bind_fb(GLenum target, GLuint fb);
static void gs_lost(void);

// the numbers of an instance (packages/ui/src/scene.pion)
#define MB_INST 64
#include "glass_damage.h"
#include "frame_snap_ids.h"
#ifndef MB_LAYER_TEX
#define MB_LAYER_TEX 12582912
#endif
#ifndef MB_GLES_WIDE_GAMUT
#define MB_GLES_WIDE_GAMUT 0
#endif
// the glyphs' atlases, square, what goes where in them the app's (hostapi's atlas.pion): the words' (a byte a texel,
// how much of it the glyph covers: drawn in the text's colour; as many bytes as one RGBA atlas half as wide) and colour
// glyphs' (RGBA: an emoji's own). A colour glyph's place across is MB_ATLAS_COLOR_U past its place in its atlas (what
// the app says of it, @hostapi.colour_atlas_u): the shader takes the atlas by it, as Apple's does.
#define MB_ATLAS 4096
#define MB_ATLAS_COLOR 1024
#define MB_ATLAS_COLOR_U 16384

// What the vertex shader (MB_VS_ADAPTIVE) and the bare words' state pass (VEIL_FS) both work out of what is behind bare
// adaptive words (packages/ui glass.pion bare_text_ink: one box a text, its centre in slots 21-22, its half size packed
// in 23): needs backdrop() and luma() defined before it. Every input is the instance's own: worked out once an instance,
// as the other hosts' vertex shaders do.
#define MB_BARE_INK_GLSL \
    "float mb_srgb_to_lin(float c) {\n" \
    "  return c <= 0.04045 ? (c / 12.92) : pow(max((c + 0.055) / 1.055, 0.0), 2.4);\n" \
    "}\n" \
    "float mb_wcag_luma(vec3 c) {\n" \
    "  return 0.2126 * mb_srgb_to_lin(c.r) + 0.7152 * mb_srgb_to_lin(c.g) + 0.0722 * mb_srgb_to_lin(c.b);\n" \
    "}\n" \
    "// (the trimmed mean of what is behind box c ± h, and the least and most of it, each but the one most apart)\n" \
    "vec3 mb_backdrop_wcag_range(vec2 c, vec2 h) {\n" \
    "  float sum = 0.0;\n" \
    "  float mx1 = -1.0, mx2 = -1.0;\n" \
    "  float mn1 = 2.0, mn2 = 2.0;\n" \
    "  for (int iy = -1; iy <= 1; iy++) {\n" \
    "    float py = c.y + float(iy) * (h.y * 0.60);\n" \
    "    for (int ix = -2; ix <= 2; ix++) {\n" \
    "      float px = c.x + float(ix) * (h.x * 0.38);\n" \
    "      float y = mb_wcag_luma(backdrop(vec2(px, py)));\n" \
    "      sum += y;\n" \
    "      if (y > mx1) { mx2 = mx1; mx1 = y; } else if (y > mx2) { mx2 = y; }\n" \
    "      if (y < mn1) { mn2 = mn1; mn1 = y; } else if (y < mn2) { mn2 = y; }\n" \
    "    }\n" \
    "  }\n" \
    "  return vec3((sum - mx1 - mx2 - mn1 - mn2) / 11.0, mn2, mx2);\n" \
    "}\n" \
    "float mb_backdrop_wcag_luma_rect(vec2 c, vec2 h) {\n" \
    "  return mb_backdrop_wcag_range(c, h).x;\n" \
    "}\n" \
    "float mb_lin_to_srgb(float y) {\n" \
    "  y = clamp(y, 0.0, 1.0);\n" \
    "  return y <= 0.0031308 ? (12.92 * y) : (1.055 * pow(max(y, 0.0), 1.0 / 2.4) - 0.055);\n" \
    "}\n" \
    "vec2 mb_bare_half(float v) {\n" \
    "  float w = floor(v / 4096.0);\n" \
    "  return vec2(w, v - w * 4096.0);\n" \
    "}\n" \
    "vec3 mb_bare_ink_for(vec3 rgb, float Lbg) {\n" \
    "  float ch = max(max(rgb.r, rgb.g), rgb.b) - min(min(rgb.r, rgb.g), rgb.b);\n" \
    "  if (ch > 0.08) return rgb;\n" \
    "  float origL = luma(rgb);\n" \
    "  float origY = mb_wcag_luma(rgb);\n" \
    "  float target = 4.65;\n" \
    "  float out_c;\n" \
    "  if (Lbg >= 0.1792) {\n" \
    "    float pref = origL < 0.5 ? origL : clamp(1.0 - origL, 0.02, 0.45);\n" \
    "    float y_pref = origL < 0.5 ? origY : mb_srgb_to_lin(pref);\n" \
    "    float y_max = max(0.0, (Lbg + 0.05) / target - 0.05);\n" \
    "    if (origL < 0.5 && origY <= y_max) return rgb;\n" \
    "    out_c = mb_lin_to_srgb(min(y_pref, y_max));\n" \
    "  } else {\n" \
    "    float pref = origL >= 0.5 ? origL : clamp(1.06 - origL, 0.55, 0.98);\n" \
    "    float y_pref = origL >= 0.5 ? origY : mb_srgb_to_lin(pref);\n" \
    "    float y_min = min(1.0, target * (Lbg + 0.05) - 0.05);\n" \
    "    if (origL >= 0.5 && origY >= y_min) return rgb;\n" \
    "    out_c = mb_lin_to_srgb(max(y_pref, y_min));\n" \
    "  }\n" \
    "  return vec3(out_c);\n" \
    "}\n" \
    "// (the ink bare words of ink rgb take over r, what is behind them: one ink by the trimmed mean r.x)\n" \
    "vec3 mb_bare_ink_pick(vec3 rgb, vec3 r) {\n" \
    "  return mb_bare_ink_for(rgb, r.x);\n" \
    "}\n"

// What is behind glass and words, as the fragment shader of glass and the vertex shader of adaptive ink both read it
// (u_bd, where in it u_map and u_uvc say), and how light
#define MB_BACKDROP_GLSL \
    "vec4 backdrop4(vec2 p) {\n" \
    "  return textureLod(u_bd, clamp(p * u_map.xy + u_map.zw, u_uvc.xy, u_uvc.zw), 0.0);\n" \
    "}\n" \
    "vec3 backdrop(vec2 p) {\n" \
    "  return backdrop4(p).rgb;\n" \
    "}\n" \
    "float luma(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }\n" \
    "float mb_ink_luma(vec3 c) { return dot(c * c, vec3(0.2126, 0.7152, 0.0722)); }\n" \
    "float mb_backdrop_luma_rect(vec2 c, vec2 h, float hole_y) {\n" \
    "  float sum = 0.0;\n" \
    "  float mx1 = -1.0, mx2 = -1.0;\n" \
    "  float mn1 = 2.0, mn2 = 2.0;\n" \
    "  for (int iy = -1; iy <= 1; iy++) {\n" \
    "    float py = c.y + float(iy) * (h.y * 0.60);\n" \
    "    for (int ix = -2; ix <= 2; ix++) {\n" \
    "      float px = c.x + float(ix) * (h.x * 0.38);\n" \
    "      vec4 smp = backdrop4(vec2(px, py));\n" \
    "      float a = (u_through > 0.5) ? clamp(smp.a, 0.0, 1.0) : 1.0;\n" \
    "      float y = mb_ink_luma(clamp(smp.rgb + vec3((1.0 - a) * hole_y), 0.0, 1.0));\n" \
    "      sum += y;\n" \
    "      if (y > mx1) { mx2 = mx1; mx1 = y; } else if (y > mx2) { mx2 = y; }\n" \
    "      if (y < mn1) { mn2 = mn1; mn1 = y; } else if (y < mn2) { mn2 = y; }\n" \
    "    }\n" \
    "  }\n" \
    "  return (sum - mx1 - mx2 - mn1 - mn2) / 11.0;\n" \
    "}\n" \
    "float mb_unpack16(vec2 rg) {\n" \
    "  float hi = floor(clamp(rg.x, 0.0, 1.0) * 255.0 + 0.5);\n" \
    "  float lo = floor(clamp(rg.y, 0.0, 1.0) * 255.0 + 0.5);\n" \
    "  return (hi * 256.0 + lo) / 65535.0;\n" \
    "}\n"

static const char *VS =
    "#version 300 es\n"
    "// (an instance's 16 vec4 a row of 16 texels of u_inst, 64 instances to a row, fetched as each vertex starts: the\n"
    "// one attribute the quad's corner and vertex, well within the 16 GLES 3.0 and WebGL2 promise)\n"
    "layout(location=0) in vec3 a_quad;\n"
    "uniform highp sampler2D u_inst;\n"
    "uniform int u_base_inst;\n"
    "vec4 a_rect, a_p, a_color, a_c2, a_clip, a_pad, a_rc, a_rs, a_rot, a_rr, a_oclip, a_orc, a_ors, a_fade, a_fadex, a_rclip;\n"
    "uniform vec2 u_vp;\n"
    "uniform float u_scale;\n"
    "uniform vec2 u_origin;\n"
    "uniform vec4 u_gb;\n"
    "#if MB_VS_ADAPTIVE\n"
    "// (adaptive ink / liquid glass state, worked out at the first and last vertex of each triangle: a flat varying is\n"
    "// the last one's in GLES, the first one's on ANGLE over a Vulkan without VK_EXT_provoking_vertex)\n"
    "uniform highp sampler2D u_bd;\n"
    "uniform vec4 u_map;\n"
    "uniform vec4 u_uvc;\n"
    "uniform float u_through;\n"
    "uniform highp sampler2D u_ad;\n"
    "uniform vec4 u_ad_box[16];\n"
    "uniform int u_ad_n;\n"
    "#if MB_VS_ADAPTIVE == 1\n"
    "uniform int u_ad_cur;\n"
    "uniform highp sampler2D u_veil;\n"
    "#endif\n"
    MB_BACKDROP_GLSL
    "#if MB_VS_ADAPTIVE == 1\n"
    "vec4 ad_sample_ink(vec2 ac, vec2 self_c, float fallback_r, bool prefer_dark) {\n"
    "  if (u_ad_n > 0) {\n"
    "    int best = -1, best_score = -1;\n"
    "    float best_d = 1e9;\n"
    "    vec4 best_px = vec4(0.0);\n"
    "    for (int i = 0; i < 16; i++) {\n"
    "      if (i >= u_ad_n) break;\n"
    "      vec4 box = u_ad_box[i];\n"
    "      float d = length(ac - box.xy);\n"
    "      if (d <= 2.0) {\n"
    "        vec4 px = texelFetch(u_ad, ivec2(i, 0), 0);\n"
    "        int code = int(floor(clamp(px.b, 0.0, 1.0) * 255.0 + 0.5));\n"
    "        bool slot_dark = (code >= 48 && code <= 95);\n"
    "        bool in_strict = (abs(self_c.x - box.x) <= box.z && abs(self_c.y - box.y) <= box.w);\n"
    "        bool in_box = (abs(self_c.x - box.x) <= box.z + 2.0 && abs(self_c.y - box.y) <= box.w + 2.0);\n"
    "        bool in_cur = ((u_ad_cur & (1 << i)) != 0);\n"
    "        int score = (in_strict ? 8 : (in_box ? 4 : 0)) + (in_cur ? 2 : 0) + (slot_dark == prefer_dark ? 1 : 0);\n"
    "        if (score > best_score || (score == best_score && d < best_d)) {\n"
    "          best = i; best_score = score; best_d = d; best_px = px;\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "    if (best < 0) {\n"
    "      best_score = -1;\n"
    "      best_d = 1e9;\n"
    "      for (int i = 0; i < 16; i++) {\n"
    "        if (i >= u_ad_n) break;\n"
    "        vec4 box = u_ad_box[i];\n"
    "        vec2 diff = abs(ac - box.xy);\n"
    "        if (diff.x <= box.z + 2.0 && diff.y <= box.w + 2.0) {\n"
    "          float d = length(diff);\n"
    "          vec4 px = texelFetch(u_ad, ivec2(i, 0), 0);\n"
    "          int code = int(floor(clamp(px.b, 0.0, 1.0) * 255.0 + 0.5));\n"
    "          bool slot_dark = (code >= 48 && code <= 95);\n"
    "          bool in_strict = (abs(self_c.x - box.x) <= box.z && abs(self_c.y - box.y) <= box.w);\n"
    "          bool in_box = (abs(self_c.x - box.x) <= box.z + 2.0 && abs(self_c.y - box.y) <= box.w + 2.0);\n"
    "          bool in_cur = ((u_ad_cur & (1 << i)) != 0);\n"
    "          int score = (in_strict ? 8 : (in_box ? 4 : 0)) + (in_cur ? 2 : 0) + (slot_dark == prefer_dark ? 1 : 0);\n"
    "          if (score > best_score || (score == best_score && d < best_d)) {\n"
    "            best = i; best_score = score; best_d = d; best_px = px;\n"
    "          }\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "    if (best >= 0) {\n"
    "      return vec4(mb_unpack16(best_px.rg), best_px.a, best_px.b, 1.0);\n"
    "    }\n"
    "  }\n"
    "  float bgL = mb_backdrop_luma_rect(ac, vec2(max(fallback_r, 1.0)), prefer_dark ? 0.0 : 1.0);\n"
    "  float fbLatch = prefer_dark ? (64.0 / 255.0) : 0.0;\n"
    "  return vec4(1.0 - smoothstep(0.06, 0.34, bgL), bgL, fbLatch, 0.0);\n"
    "}\n"
    "vec3 mb_adaptive_ink_at(vec3 rgb, vec2 ac, float fallback_r, vec4 rect) {\n"
    "  float ch = max(max(rgb.r, rgb.g), rgb.b) - min(min(rgb.r, rgb.g), rgb.b);\n"
    "  float origL = luma(rgb);\n"
    "  if (ch > 0.08) return rgb;\n"
    "  vec4 cap = ad_sample_ink(ac, rect.xy + rect.zw * 0.5, fallback_r, origL >= 0.5);\n"
    "  float capsuleDarkT = cap.x;\n"
    "  float capsuleBgL = cap.y;\n"
    "  float capsuleLatch = cap.z;\n"
    "  if (origL >= 0.5) {\n"
    "    if (cap.w < 0.5) return rgb;\n"
    "    int code = int(floor(clamp(capsuleLatch, 0.0, 1.0) * 255.0 + 0.5));\n"
    "    if (code < 48 || code > 95) return rgb;\n"
    "    float liftW = smoothstep(0.03, 0.08, capsuleBgL);\n"
    "    return mix(rgb, max(rgb, vec3(0.95)), liftW);\n"
    "  }\n"
    "  int code = int(floor(clamp(capsuleLatch, 0.0, 1.0) * 255.0 + 0.5));\n"
    "  if (code >= 160) {\n"
    "    float inkT = smoothstep(0.0, 1.0, capsuleDarkT);\n"
    "    float lightL = clamp(1.06 - origL, 0.68, 0.98);\n"
    "    return mix(rgb, vec3(lightL), inkT);\n"
    "  }\n"
    "  if (origL > 0.16) {\n"
    "    float darkT = smoothstep(0.0, 1.0, capsuleDarkT);\n"
    "    return mix(rgb, min(rgb, vec3(0.20)), darkT);\n"
    "  }\n"
    "  return rgb;\n"
    "}\n"
    MB_BARE_INK_GLSL
    "vec3 mb_bare_adaptive_ink_at(vec3 rgb, vec2 ac, vec2 h) {\n"
    "  return mb_bare_ink_pick(rgb, mb_backdrop_wcag_range(ac, max(h, vec2(1.0))));\n"
    "}\n"
    "// (bare words' ink, their box ac ± h: between their ink on the light side of grey and on the dark side as their state\n"
    "// says (st.g, eased over time: VEIL_FS), or picked now where they have none)\n"
    "vec3 mb_bare_ink_held(vec3 rgb, vec2 ac, vec2 h, vec4 st) {\n"
    "  if (st.a < 0.5) return mb_bare_adaptive_ink_at(rgb, ac, h);\n"
    "  float bg = mb_backdrop_wcag_luma_rect(ac, max(h, vec2(1.0)));\n"
    "  return mix(mb_bare_ink_for(rgb, min(bg, 0.1791)), mb_bare_ink_for(rgb, max(bg, 0.1792)), st.g);\n"
    "}\n"
    "// (the state of bare words whose slot the host put in p.z, as -(slot + 1); none: a = 0)\n"
    "vec4 mb_bare_state(float pz) {\n"
    "  return pz < 0.0 ? texelFetch(u_veil, ivec2(int(-pz + 0.5) - 1, 0), 0) : vec4(0.0);\n"
    "}\n"
    "#elif MB_VS_ADAPTIVE == 2\n"
    "vec2 ad_sample(vec2 ac, float fallback_r, bool is_dark_glass, float tint_a) {\n"
    "  if (u_ad_n > 0) {\n"
    "    int best = -1;\n"
    "    float best_d = 1e9;\n"
    "    vec4 best_px = vec4(0.0);\n"
    "    for (int i = 0; i < 16; i++) {\n"
    "      if (i >= u_ad_n) break;\n"
    "      float d = length(ac - u_ad_box[i].xy);\n"
    "      if (d <= 2.0 && d < best_d) {\n"
    "        vec4 px = texelFetch(u_ad, ivec2(i, 0), 0);\n"
    "        int code = int(floor(clamp(px.b, 0.0, 1.0) * 255.0 + 0.5));\n"
    "        bool slot_dark = (code >= 48 && code <= 95);\n"
    "        if (slot_dark != is_dark_glass) continue;\n"
    "        best = i; best_d = d; best_px = px;\n"
    "      }\n"
    "    }\n"
    "    if (best < 0) {\n"
    "      best_d = 1e9;\n"
    "      for (int i = 0; i < 16; i++) {\n"
    "        if (i >= u_ad_n) break;\n"
    "        vec2 diff = abs(ac - u_ad_box[i].xy);\n"
    "        if (diff.x <= u_ad_box[i].z + 2.0 && diff.y <= u_ad_box[i].w + 2.0) {\n"
    "          float d = length(diff);\n"
    "          if (d < best_d) {\n"
    "            vec4 px = texelFetch(u_ad, ivec2(i, 0), 0);\n"
    "            int code = int(floor(clamp(px.b, 0.0, 1.0) * 255.0 + 0.5));\n"
    "            bool slot_dark = (code >= 48 && code <= 95);\n"
    "            if (slot_dark != is_dark_glass) continue;\n"
    "            best = i; best_d = d; best_px = px;\n"
    "          }\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "    if (best >= 0) {\n"
    "      return vec2(mb_unpack16(best_px.rg), 1.0);\n"
    "    }\n"
    "  }\n"
    "  float bgL = mb_backdrop_luma_rect(ac, vec2(max(fallback_r, 1.0)), is_dark_glass ? 0.0 : 1.0);\n"
    "  float baseDens = mix(0.404, tint_a, smoothstep(0.405, 0.46, tint_a));\n"
    "  float extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);\n"
    "  if (is_dark_glass) return vec2(smoothstep(0.08, 0.42, bgL) * (1.0 - extra), 0.0);\n"
    "  float c_eq = mix(sqrt(max(bgL, 0.0)), 0.992, pow(extra, 1.35));\n"
    "  float effBgL = c_eq * c_eq;\n"
    "  return vec2((1.0 - smoothstep(0.06, 0.34, effBgL)) * (1.0 - extra), 0.0);\n"
    "}\n"
    "#endif\n"
    "#endif\n"
    "flat out vec4 v_rot;\n"
    "// (v_packed: p, its y the kind with the four fades' smoothstep flags 32 each above it: GLES 3.0 has 15 varyings)\n"
    "flat out vec4 v_rect; flat out vec4 v_packed; flat out vec4 v_color; flat out vec4 v_c2; flat out vec4 v_clip; flat out vec4 v_pad;\n"
    "flat out vec4 v_rc; flat out vec4 v_rr; flat out vec4 v_oclip; flat out vec4 v_orc;\n"
    "// (both rounded rects' corners' smoothness, -1 to 1, a corner's two in one: 14 varyings, gl_FragCoord the 15th)\n"
    "flat out uvec4 v_rs_ors;\n"
    "flat out vec4 v_rclip;\n"
    "// how far each pixel is into its fades (scene.pion 52-59: from its left, top, right, foot; 1 and past: whole), worked\n"
    "// out where it is drawn at its corners and taken across it as it goes straight\n"
    "out vec4 v_ramp;\n"
    "// A point c in pixels at scale s, quantized to a 64th of one (damage scroll_shift.pion shift_q64): moved whole pixels,\n"
    "// it moves by exactly those, however c rounded in Float32, so a pixel is cut, covered and sampled the same. Left c * s\n"
    "// where 64ths of it would leave Float32's whole numbers (past 200000 px) or s is out of reason (no clip's 1e9 bounds).\n"
    "// (highp: 64ths of 200000 px want all of Float32's 24 bits)\n"
    "highp float mb_qpx(highp float c, highp float s) {\n"
    "  highp float p = c * s;\n"
    "  if (!(s >= 1.0e-3 && s <= 1.0e4 && abs(p) <= 200000.0)) return p;\n"
    "  return floor(p * 64.0 + 0.5) / 64.0;\n"
    "}\n"
    "void main() {\n"
    "  int inst_i = u_base_inst + gl_InstanceID;\n"
    "  ivec2 inst_at = ivec2((inst_i & 63) << 4, inst_i >> 6);\n"
    "  a_rect = texelFetch(u_inst, inst_at, 0);\n"
    "  a_p = texelFetch(u_inst, inst_at + ivec2(1, 0), 0);\n"
    "  a_color = texelFetch(u_inst, inst_at + ivec2(2, 0), 0);\n"
    "  a_c2 = texelFetch(u_inst, inst_at + ivec2(3, 0), 0);\n"
    "  a_clip = texelFetch(u_inst, inst_at + ivec2(4, 0), 0);\n"
    "  a_pad = texelFetch(u_inst, inst_at + ivec2(5, 0), 0);\n"
    "  a_rc = texelFetch(u_inst, inst_at + ivec2(6, 0), 0);\n"
    "  a_rs = texelFetch(u_inst, inst_at + ivec2(7, 0), 0);\n"
    "  a_rot = texelFetch(u_inst, inst_at + ivec2(8, 0), 0);\n"
    "  a_rr = texelFetch(u_inst, inst_at + ivec2(9, 0), 0);\n"
    "  a_oclip = texelFetch(u_inst, inst_at + ivec2(10, 0), 0);\n"
    "  a_orc = texelFetch(u_inst, inst_at + ivec2(11, 0), 0);\n"
    "  a_ors = texelFetch(u_inst, inst_at + ivec2(12, 0), 0);\n"
    "  a_fade = texelFetch(u_inst, inst_at + ivec2(13, 0), 0);\n"
    "  a_fadex = texelFetch(u_inst, inst_at + ivec2(14, 0), 0);\n"
    "  a_rclip = texelFetch(u_inst, inst_at + ivec2(15, 0), 0);\n"
    "  vec4 v_p = a_p;\n"
    "  int vid = int(a_quad.z + 0.5);\n"
    "  vec2 corner = a_quad.xy;\n"
    "  int kind = int(a_p.y + 0.5);\n"
    "  bool merged_liquid = kind == 6 && a_pad.w > 0.0;\n"
    "  bool tail_05 = (kind == 0 || kind == 5) && a_pad.w < -0.5 && a_pad.y == 0.0 && a_pad.z == 0.0;\n"
    "  float grow = kind == 2 ? (a_p.w * 3.0 + (a_pad.x <= -2.5 ? 14.0 : 2.0)) : (kind == 6 && a_pad.w <= 0.0) ? ((a_pad.w <= -2.5) ? 14.0 : ((a_pad.w < -0.5) ? 9.0 : 2.0)) : (tail_05 ? ((a_pad.w <= -2.5) ? 14.0 : 9.0) : ((kind == 0 || kind == 4 || kind == 5 || kind == 8 || kind == 9 || kind == 16) ? 1.0 : 0.0));\n"
    "  vec2 pos = a_rect.xy - grow + corner * (a_rect.zw + 2.0 * grow);\n"
    "  if (merged_liquid) pos = mix(u_gb.xy, u_gb.zw, corner);\n"
    "  // turned (scene.pion 32-35): drawn turned about its point, everything of how in its own place (v_pos), its clip\n"
    "  // there too or (35: one from outside what turned) where it is drawn (v_cpos)\n"
    "  vec2 at = pos;\n"
    "  // Without rotation, carry the rounded pixel origin in the unused pivot (a 64th of a pixel, mb_qpx). The stage\n"
    "  // boundary prevents FMA.\n"
    "  vec4 vrot = vec4(0.0, 0.0, kind != 17 && !merged_liquid ? vec2(mb_qpx(a_rect.x, u_scale), mb_qpx(a_rect.y, u_scale)) : a_rect.xy * u_scale);\n"
    "  float pw = 1.0;\n"
    "  vec2 pq = vec2(0.0);\n"
    "  if (kind == 17) {\n"
    "    at = (vid == 0) ? a_rot.xy : ((vid == 1 || vid == 4) ? a_rot.zw : ((vid == 2 || vid == 3) ? a_rr.xy : a_rr.zw));\n"
    "    pw = max((vid == 0) ? a_fade.x : ((vid == 1 || vid == 4) ? a_fade.y : ((vid == 2 || vid == 3) ? a_fade.z : a_fade.w)), 1e-4);\n"
    "    float lpad = max(a_pad.y, 0.0);\n"
    "    pq = vec2(-lpad, -lpad) + corner * (a_p.zw + 2.0 * lpad);\n"
    "  } else if (a_rot.x != 0.0) {\n"
    "    float c = cos(a_rot.x), s = sin(a_rot.x);\n"
    "    vec2 d = pos - a_rot.yz;\n"
    "    at = a_rot.yz + vec2(c * d.x - s * d.y, s * d.x + c * d.y);\n"
    "    float k = a_rot.w > 0.5 ? 2.0 : 1.0;\n"
    "    vrot = vec4(c * k, s * k, a_rot.yz);\n"
    "  }\n"
    "  vec2 rel = at - u_origin;\n"
    "  vec2 ndc = vec2(rel.x / u_vp.x * 2.0 - 1.0, 1.0 - rel.y / u_vp.y * 2.0);\n"
    "  vec4 rc = a_rc;\n"
    "  vec4 orc = a_orc;\n"
    "  bool off_clip = false;\n"
    "  if (a_rot.x == 0.0 && kind != 17 && !merged_liquid) {\n"
    "    vec2 p0 = a_rect.xy - grow;\n"
    "    vec2 p1 = a_rect.xy + a_rect.zw + grow;\n"
    "    vec2 qlo = min(p0, p1);\n"
    "    vec2 qhi = max(p0, p1);\n"
    "    // (in pixels at least 1.5, past the 1/128 px mb_qpx moves a clip's edge at any scale; 1 / scale + 0.5 points at 1x and up)\n"
    "    float ep = max(1.5, 0.5 * u_scale + 1.0) / max(u_scale, 1.0e-6);\n"
    "    bool rc_pos = max(max(rc.x, rc.y), max(rc.z, rc.w)) > 0.0;\n"
    "    vec2 r_hi = max(a_rclip.zw, a_rclip.xy);\n"
    "    if (a_clip.z < a_clip.x || a_clip.w < a_clip.y ||\n"
    "        qhi.x < a_clip.x - ep || qlo.x > a_clip.z + ep ||\n"
    "        qhi.y < a_clip.y - ep || qlo.y > a_clip.w + ep ||\n"
    "        (rc_pos && (qhi.x < a_rclip.x - ep || qlo.x > r_hi.x + ep || qhi.y < a_rclip.y - ep || qlo.y > r_hi.y + ep))) {\n"
    "      off_clip = true;\n"
    "    } else {\n"
    "      if (rc_pos && !(kind == 4 && a_pad.z > 0.5) &&\n"
    "          qlo.x >= a_rclip.x + ep && qlo.y >= a_rclip.y + ep &&\n"
    "          qhi.x <= a_rclip.z - ep && qhi.y <= a_rclip.w - ep) {\n"
    "        vec4 lim = rc * mix(vec4(1.75), vec4(1.25), step(vec4(1.0), a_rs)) + 1.0;\n"
    "        if (!(qlo.x < a_rclip.x + lim.x && qlo.y < a_rclip.y + lim.x)) rc.x = 0.0;\n"
    "        if (!(qhi.x > a_rclip.z - lim.y && qlo.y < a_rclip.y + lim.y)) rc.y = 0.0;\n"
    "        if (!(qhi.x > a_rclip.z - lim.z && qhi.y > a_rclip.w - lim.z)) rc.z = 0.0;\n"
    "        if (!(qlo.x < a_rclip.x + lim.w && qhi.y > a_rclip.w - lim.w)) rc.w = 0.0;\n"
    "      }\n"
    "      if (min(min(orc.x, orc.y), min(orc.z, orc.w)) >= 0.0 &&\n"
    "          max(max(orc.x, orc.y), max(orc.z, orc.w)) > 0.0 &&\n"
    "          qlo.x >= a_oclip.x + ep && qlo.y >= a_oclip.y + ep &&\n"
    "          qhi.x <= a_oclip.z - ep && qhi.y <= a_oclip.w - ep) {\n"
    "        vec4 olim = orc * mix(vec4(1.75), vec4(1.25), step(vec4(1.0), a_ors)) + 1.0;\n"
    "        if (!(qlo.x < a_oclip.x + olim.x && qlo.y < a_oclip.y + olim.x)) orc.x = 0.0;\n"
    "        if (!(qhi.x > a_oclip.z - olim.y && qlo.y < a_oclip.y + olim.y)) orc.y = 0.0;\n"
    "        if (!(qhi.x > a_oclip.z - olim.z && qhi.y > a_oclip.w - olim.z)) orc.z = 0.0;\n"
    "        if (!(qlo.x < a_oclip.x + olim.w && qhi.y > a_oclip.w - olim.w)) orc.w = 0.0;\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  gl_Position = off_clip ? vec4(2.0, 2.0, 2.0, 1.0) : vec4(ndc * pw, 0.0, pw);\n"
    "  v_rot = vrot; v_rect = a_rect; v_color = a_color; v_c2 = a_c2; v_clip = a_clip; v_pad = a_pad; v_rc = rc; v_rr = a_rr;\n"
    "  v_rclip = a_rclip;\n"
    "#if MB_VS_ADAPTIVE == 1\n"
    "  if (vid % 3 != 1) {\n"
    "    if (kind == 7) {\n"
    "      // inked by how light what is under its glass is, looked at round the glass's middle and locally\n"
    "      // (bare, slot 23 below 0: one ink for the whole text, from its own box, held over time as its state says)\n"
    "      v_color.rgb = a_pad.w < 0.0 ? mb_bare_ink_held(a_color.rgb, a_pad.yz, mb_bare_half(-a_pad.w), mb_bare_state(a_p.z))\n"
    "                                  : mb_adaptive_ink_at(a_color.rgb, a_pad.yz, a_pad.w * 0.5, a_rect);\n"
    "    } else if (kind == 10 || kind == 11 || kind == 18) {\n"
    "      // (bare: inked by what is behind the line's or the shape's own middle (a shape's offset in p.zw), one ink for all of it)\n"
    "      if (a_pad.w > 0.0) v_color.rgb = mb_adaptive_ink_at(a_color.rgb, a_pad.yz, a_pad.w * 0.5, a_rect);\n"
    "      else if (a_pad.w < 0.0)\n"
    "        v_color.rgb = mb_bare_adaptive_ink_at(a_color.rgb, a_rect.xy + a_rect.zw * 0.5 + ((kind == 11 || kind == 18) ? a_p.zw : vec2(0.0)),\n"
    "                                              vec2(max(-a_pad.w * 0.5, 1.0)));\n"
    "    } else if (kind == 0 && a_pad.w < 0.0 && !tail_05) {\n"
    "      vec4 col = a_color;\n"
    "      float ch = max(max(col.r, col.g), col.b) - min(min(col.r, col.g), col.b);\n"
    "      vec4 cap = ad_sample_ink(a_pad.yz, a_rect.xy + a_rect.zw * 0.5, -a_pad.w * 0.5, false);\n"
    "      int code = int(floor(clamp(cap.z, 0.0, 1.0) * 255.0 + 0.5));\n"
    "      float darkT = (code >= 160) ? cap.x : 0.0;\n"
    "      if (ch <= 0.08 && luma(col.rgb) < 0.5) {\n"
    "        col.rgb = mix(col.rgb, vec3(1.0), darkT);\n"
    "        col.a = mix(col.a, (col.a >= 0.75) ? col.a : min(col.a * 1.45, 0.28), darkT);\n"
    "      } else if (ch > 0.08 && luma(col.rgb) < 0.35) {\n"
    "        col.rgb = mix(col.rgb, min(col.rgb * 1.65 + vec3(0.28, 0.20, 0.18), vec3(1.0)), darkT);\n"
    "        col.a = mix(col.a, (col.a >= 0.75) ? col.a : min(col.a * 1.45, 0.36), darkT);\n"
    "      }\n"
    "      v_color = col;\n"
    "    }\n"
    "  }\n"
    "#elif MB_VS_ADAPTIVE == 2\n"
    "  if (vid % 3 != 1 && kind == 6 && a_c2.z < -0.5) {\n"
    "    if (smoothstep(0.105, 0.305, a_color.a) > 0.0) {\n"
    "      bool is_dark_v = (luma(a_color.rgb) < 0.35);\n"
    "      bool merged_v = (a_pad.w > 0.0);\n"
    "      vec2 ac = merged_v ? ((u_gb.xy + u_gb.zw) * 0.5) : (a_rect.xy + a_rect.zw * 0.5);\n"
    "      float ar = (merged_v ? max(min(u_gb.z - u_gb.x, u_gb.w - u_gb.y) * 0.5, 1.0) : max(min(a_rect.z, a_rect.w) * 0.5, 1.0)) * 0.5;\n"
    "      vec2 ad = ad_sample(ac, ar, is_dark_v, a_color.a);\n"
    "      v_pad.x = ad.x;\n"
    "      v_p.y = 6.0 + ad.y * 0.25;\n"
    "    }\n"
    "  }\n"
    "#endif\n"
    "  if (kind == 4 && a_pad.z > 0.5) v_pad.x = a_rot.w;\n"
    "  // (a glyph's or shape tile's p.x: how it is turned, for its texels taken whole where it is not;\n"
    "  // for kind 1, preserve horizontal gradient flag a_p.x in v_p.w before overwriting v_p.x)\n"
    "  if (kind == 1) v_p.w = a_p.x;\n"
    "  if (kind == 1 || kind == 3 || kind == 7 || kind == 11) v_p.x = a_rot.x;\n"
    "  v_oclip = a_oclip; v_orc = orc;\n"
    "  v_rs_ors = uvec4(packSnorm2x16(vec2(a_rs.x, a_ors.x)), packSnorm2x16(vec2(a_rs.y, a_ors.y)),\n"
    "                   packSnorm2x16(vec2(a_rs.z, a_ors.z)), packSnorm2x16(vec2(a_rs.w, a_ors.w)));\n"
    "  // (only the distances interpolate, v_ramp; the signs select the curve per edge: four flags above the kind, kinds\n"
    "  // being below 32, after the adaptive rewrite, so even 6.25 stays exact)\n"
    "  float fade_mask = (a_fadex.y < 0.0 ? 1.0 : 0.0) + (a_fade.y < 0.0 ? 2.0 : 0.0)\n"
    "                  + (a_fadex.w < 0.0 ? 4.0 : 0.0) + (a_fade.w < 0.0 ? 8.0 : 0.0);\n"
    "  // (progressive glass unturned, faded top and foot alone: its fades themselves, the same at every vertex, and the\n"
    "  // ramps worked out of each pixel's own point (flag 16), as mode 4's are; interpolated, a ramp differs in its last\n"
    "  // bits with where the viewport sits (the lookahead chain's lv[0]), and with it what the glass lifts: kind 5)\n"
    "  bool fade_exact = kind == 5 && a_pad.z < -0.5 && a_rot.w <= 0.5 && a_fadex.y == 0.0 && a_fadex.w == 0.0;\n"
    "  if (fade_exact) fade_mask += 16.0;\n"
    "  v_packed = v_p;\n"
    "  v_packed.y += fade_mask * 32.0;\n"
    "  if (kind == 17) {\n"
    "    v_rr = a_fadex;\n"
    "    v_ramp = vec4(pq, 0.0, 0.0);\n"
    "  } else {\n"
    "    vec2 cq = a_rot.w > 0.5 ? at : pos;\n"
    "    if (fade_exact) v_ramp = a_fade; else\n"
    "    v_ramp = vec4(a_fadex.y != 0.0 ? (cq.x - a_fadex.x) / abs(a_fadex.y) : 2.0, a_fade.y != 0.0 ? (cq.y - a_fade.x) / abs(a_fade.y) : 2.0,\n"
    "      a_fadex.w != 0.0 ? (a_fadex.z - cq.x) / abs(a_fadex.w) : 2.0, a_fade.w != 0.0 ? (a_fade.z - cq.y) / abs(a_fade.w) : 2.0);\n"
    "  }\n"
    "}\n";

// (after its version, ONE_KIND: the kind of what the program draws, fixed (use_prog); -1 any, as the instance says)
static const char *FS =
    "#version 300 es\n"
    "precision highp float;\n"
    "precision highp int;\n"
    "// (its head says what it draws, prog_src_of: ONE_KIND the kind fixed (-1, -2: as the instance says), MB_HAS(k) the\n"
    "// kinds it can draw, MB_HAS_DROPLET whether it carries the droplet (the single liquid's alone: merged liquid,\n"
    "// ONE_KIND 6, is drawn only for a group, so its program carries neither the droplet nor the single shape))\n"
    "flat in vec4 v_rot;\n"
    "flat in vec4 v_rect; flat in vec4 v_packed; flat in vec4 v_color; flat in vec4 v_c2; flat in vec4 v_clip; flat in vec4 v_pad;\n"
    "flat in vec4 v_rc; flat in vec4 v_rr; flat in vec4 v_oclip; flat in vec4 v_orc;\n"
    "flat in uvec4 v_rs_ors;\n"
    "flat in vec4 v_rclip;\n"
    "in vec4 v_ramp;\n"
    "// (v_packed with its fades' flags taken off its y: main)\n"
    "vec4 v_p;\n"
    "float v_fade_mask;\n"
    "// (v_rs_ors taken apart: main)\n"
    "vec4 v_rs;\n"
    "vec4 v_ors;\n"
    "uniform float u_scale;\n"
    "uniform float u_top;\n"
    "uniform vec2 u_origin;\n"
    "// where the pixels drawn into sit in the surface's (0 but for glass composed off it: the lookahead chain)\n"
    "uniform vec3 u_fc; // xy: framebuffer offset, z: blur layer\n"
#if MB_GLES_WIDE_GAMUT
    "// 0 sRGB default, 1 Display P3 working space (GLES always passes 0 until wide-gamut surface is enabled)\n"
    "uniform float u_gamut;\n"
#endif
    "// the glyphs' atlases: arrays of square pages (atlas_pages.h)\n"
    "uniform highp sampler2DArray u_atlas;\n"
    "uniform highp sampler2DArray u_catlas;\n"
    "uniform sampler2D u_img;\n"
    "uniform int u_img_mips;\n"
    "// glass (packages/ui/src/glass.pion): the blurred copy under it and where a point is in it (uv = p * u_map.xy + u_map.zw, kept\n"
    "// in u_uvc), a liquid group's shapes and corners, how many\n"
    "uniform highp sampler2D u_bd;\n"
    "uniform vec4 u_map;\n"
    "uniform vec4 u_uvc;\n"
    "// a liquid group's bounds (as the vertex shader has them)\n"
    "uniform vec4 u_gb;\n"
    "uniform vec4 u_shape[8];\n"
    "uniform vec4 u_rad[8];\n"
    "uniform int u_n;\n"
    "uniform float u_through;\n"
    "// (1: the progressive blur shown kept half size (Grab.half), what is sharper than its box the surface beneath:\n"
    "// kind 5; gprog_half)\n"
    "uniform float u_prog_half;\n"
    "uniform vec2 u_glight;\n"
    "uniform highp sampler2D u_ad;\n"
    "uniform vec4 u_ad_box[16];\n"
    "uniform int u_ad_n;\n"
    "out vec4 o;\n"
    "#define float2 vec2\n"
    "#define float4 vec4\n"
#if MB_GLES_WIDE_GAMUT
    "vec3 mb_luma_weights(float gf) { return (int(gf + 0.5) & 1) != 0 ? vec3(0.2289746, 0.6917385, 0.0792869) : vec3(0.2126, 0.7152, 0.0722); }\n"
    "float mb_srgb_to_lin_1(float v) { return v <= 0.04045 ? v / 12.92 : pow(max((v + 0.055) / 1.055, 0.0), 2.4); }\n"
    "float mb_lin_to_srgb_1(float v) { float x = clamp(v, 0.0, 1.0); return x <= 0.0031308 ? x * 12.92 : 1.055 * pow(x, 1.0 / 2.4) - 0.055; }\n"
    "vec3 mb_srgb_to_p3(vec3 c) {\n"
    "  vec3 l = vec3(mb_srgb_to_lin_1(c.r), mb_srgb_to_lin_1(c.g), mb_srgb_to_lin_1(c.b));\n"
    "  vec3 p = vec3(0.8224619687 * l.r + 0.1775380313 * l.g, 0.0331941989 * l.r + 0.9668058011 * l.g, 0.0170826307 * l.r + 0.0723974407 * l.g + 0.9105199286 * l.b);\n"
    "  return vec3(mb_lin_to_srgb_1(p.r), mb_lin_to_srgb_1(p.g), mb_lin_to_srgb_1(p.b));\n"
    "}\n"
    "vec4 mb_srgb_premul_to_p3(vec4 p) {\n"
    "  if (p.a <= 1e-5) return p;\n"
    "  vec3 unp = clamp(p.rgb / p.a, 0.0, 1.0);\n"
    "  return vec4(mb_srgb_to_p3(unp) * p.a, p.a);\n"
    "}\n"
    "vec3 mb_p3_to_srgb(vec3 c) {\n"
    "  vec3 l = vec3(mb_srgb_to_lin_1(c.r), mb_srgb_to_lin_1(c.g), mb_srgb_to_lin_1(c.b));\n"
    "  vec3 s = vec3(1.2249401763 * l.r - 0.2249401763 * l.g, -0.0420569547 * l.r + 1.0420569547 * l.g, -0.0196375546 * l.r - 0.0786360456 * l.g + 1.0982736002 * l.b);\n"
    "  return vec3(mb_lin_to_srgb_1(s.r), mb_lin_to_srgb_1(s.g), mb_lin_to_srgb_1(s.b));\n"
    "}\n"
    "vec4 mb_p3_premul_to_srgb(vec4 p) {\n"
    "  if (p.a <= 1e-5) return p;\n"
    "  vec3 unp = clamp(p.rgb / p.a, 0.0, 1.0);\n"
    "  return vec4(mb_p3_to_srgb(unp) * p.a, p.a);\n"
    "}\n"
    "vec4 mb_convert_ext_tex(vec4 pic, float gf_f) {\n"
    "  int gf = int(gf_f + 0.5);\n"
    "  if ((gf & 2) != 0) return mb_p3_premul_to_srgb(pic);\n"
    "  if ((gf & 4) != 0) return mb_srgb_premul_to_p3(pic);\n"
    "  return pic;\n"
    "}\n"
#endif
    MB_CORNER_SL
    "#if MB_HAS(4)\n"
    "float mb_cr(float x) {\n"
    "  x = abs(x);\n"
    "  if (x >= 2.0) return 0.0;\n"
    "  if (x < 1.0) return (1.5 * x - 2.5) * x * x + 1.0;\n"
    "  return ((-0.5 * x + 2.5) * x - 4.0) * x + 2.0;\n"
    "}\n"
    "void mb_cr5v(float tc, float inv_sz, float s, out vec4 u03, out float u4, out vec4 w03, out float w4) {\n"
    "  float c = floor(tc), f = tc - c, is = 1.0 / s;\n"
    "  float k0 = mb_cr((-3.0 - f) * is), k1 = mb_cr((-2.0 - f) * is);\n"
    "  float k2 = mb_cr((-1.0 - f) * is), k3 = mb_cr(( 0.0 - f) * is);\n"
    "  float k4 = mb_cr(( 1.0 - f) * is), k5 = mb_cr(( 2.0 - f) * is);\n"
    "  float k6 = mb_cr(( 3.0 - f) * is), k7 = mb_cr(( 4.0 - f) * is);\n"
    "  float wA = k0 + k1, wC = k3 + k4, wE = k6 + k7;\n"
    "  float sum = wA + k2 + wC + k5 + wE;\n"
    "  float norm = sum > 1e-6 ? 1.0 / sum : 1.0;\n"
    "  u03 = vec4(\n"
    "    (c - 2.5 + (wA < -1e-6 ? k1 / wA : 0.0)) * inv_sz,\n"
    "    (c - 0.5) * inv_sz,\n"
    "    (c + 0.5 + (wC >  1e-6 ? k4 / wC : 0.0)) * inv_sz,\n"
    "    (c + 2.5) * inv_sz);\n"
    "  u4 = (c + 3.5 + (wE < -1e-6 ? k7 / wE : 0.0)) * inv_sz;\n"
    "  w03 = vec4(wA, k2, wC, k5) * norm;\n"
    "  w4 = wE * norm;\n"
    "}\n"
    "vec4 mb_cr5_row(vec4 ux03, float ux4, float uy, vec4 wx03, float wx4, float lv) {\n"
    "  return textureLod(u_img, vec2(ux03.x, uy), lv) * wx03.x +\n"
    "         textureLod(u_img, vec2(ux03.y, uy), lv) * wx03.y +\n"
    "         textureLod(u_img, vec2(ux03.z, uy), lv) * wx03.z +\n"
    "         textureLod(u_img, vec2(ux03.w, uy), lv) * wx03.w +\n"
    "         textureLod(u_img, vec2(ux4,    uy), lv) * wx4;\n"
    "}\n"
    "vec4 mb_sample_pic(vec2 uv, vec2 dudx, vec2 dudy) {\n"
    "  vec2 sz = vec2(textureSize(u_img, 0));\n"
    "  vec2 rate = vec2(length(dudx * sz), length(dudy * sz));\n"
    "  if (max(abs(rate.x - 1.0), abs(rate.y - 1.0)) < 0.005)\n"
    "    return textureLod(u_img, uv, 0.0);\n"
    "  if (max(rate.x, rate.y) <= 1.005) {\n"
    "    vec2 pos = uv * sz - 0.5;\n"
    "    vec2 tc = floor(pos), f = pos - tc;\n"
    "    vec2 f2 = f * f, f3 = f2 * f;\n"
    "    vec2 w0 = -0.5 * f3 + f2 - 0.5 * f;\n"
    "    vec2 w1 =  1.5 * f3 - 2.5 * f2 + 1.0;\n"
    "    vec2 w2 = -1.5 * f3 + 2.0 * f2 + 0.5 * f;\n"
    "    vec2 w3 =  0.5 * f3 - 0.5 * f2;\n"
    "    vec2 w12 = w1 + w2;\n"
    "    vec2 t0 = (tc - 0.5) / sz;\n"
    "    vec2 t12 = (tc + 0.5 + w2 / w12) / sz;\n"
    "    vec2 t3 = (tc + 2.5) / sz;\n"
    "    vec4 c =\n"
    "      (textureLod(u_img, vec2(t0.x,  t0.y),  0.0) * w0.x  +\n"
    "       textureLod(u_img, vec2(t12.x, t0.y),  0.0) * w12.x +\n"
    "       textureLod(u_img, vec2(t3.x,  t0.y),  0.0) * w3.x)  * w0.y +\n"
    "      (textureLod(u_img, vec2(t0.x,  t12.y), 0.0) * w0.x  +\n"
    "       textureLod(u_img, vec2(t12.x, t12.y), 0.0) * w12.x +\n"
    "       textureLod(u_img, vec2(t3.x,  t12.y), 0.0) * w3.x)  * w12.y +\n"
    "      (textureLod(u_img, vec2(t0.x,  t3.y),  0.0) * w0.x  +\n"
    "       textureLod(u_img, vec2(t12.x, t3.y),  0.0) * w12.x +\n"
    "       textureLod(u_img, vec2(t3.x,  t3.y),  0.0) * w3.x)  * w3.y;\n"
    "    c.a = clamp(c.a, 0.0, 1.0);\n"
    "    c.rgb = clamp(c.rgb, 0.0, c.a);\n"
    "    return c;\n"
    "  }\n"
    "  float rmin = min(rate.x, rate.y);\n"
    "  int mips = max(u_img_mips, 1);\n"
    "  int L = (mips > 1 && rmin > 2.0) ? min(int(max(0.0, ceil(log2(rmin)) - 1.0)), mips - 1) : 0;\n"
    "  vec2 msz = vec2(textureSize(u_img, L));\n"
    "  vec2 s = vec2(length(dudx * msz), length(dudy * msz));\n"
    "  if (max(s.x, s.y) > 2.05) return textureGrad(u_img, uv, dudx, dudy);\n"
    "  vec4 ux03, wx03, uy03, wy03;\n"
    "  float ux4, wx4, uy4, wy4;\n"
    "  mb_cr5v(uv.x * msz.x - 0.5, 1.0 / msz.x, max(s.x, 1.0), ux03, ux4, wx03, wx4);\n"
    "  mb_cr5v(uv.y * msz.y - 0.5, 1.0 / msz.y, max(s.y, 1.0), uy03, uy4, wy03, wy4);\n"
    "  float lv = float(L);\n"
    "  vec4 c = mb_cr5_row(ux03, ux4, uy03.x, wx03, wx4, lv) * wy03.x +\n"
    "           mb_cr5_row(ux03, ux4, uy03.y, wx03, wx4, lv) * wy03.y +\n"
    "           mb_cr5_row(ux03, ux4, uy03.z, wx03, wx4, lv) * wy03.z +\n"
    "           mb_cr5_row(ux03, ux4, uy03.w, wx03, wx4, lv) * wy03.w +\n"
    "           mb_cr5_row(ux03, ux4, uy4,    wx03, wx4, lv) * wy4;\n"
    "  c.a = clamp(c.a, 0.0, 1.0);\n"
    "  c.rgb = clamp(c.rgb, 0.0, c.a);\n"
    "  return c;\n"
    "}\n"
    "#else\n"
    "vec4 mb_sample_pic(vec2 uv, vec2 dudx, vec2 dudy) {\n"
    "  return textureGrad(u_img, uv, dudx, dudy);\n"
    "}\n"
    "#endif\n"
    "float sd_rr(vec2 p, vec4 r, vec4 rad) {\n"
    "  vec2 hs = r.zw * 0.5;\n"
    "  return mb_sd_box(p - r.xy - hs, hs, mb_corner_of(p - r.xy - hs, rad), 1e9);\n"
    "}\n"
    "// a notch cut into the top edge (scene.pion 21-23): a circle about the top's middle (pad.y below it, pad.z its radius),\n"
    "// met by the edge through fillets (pad.w): the rounded intersection with what is outside the circle\n"
    "float notch_cut(float d, vec2 p, vec4 r, vec4 pad) {\n"
    "  if (pad.z <= 0.0) return d;\n"
    "  float b = pad.z - length(p - vec2(r.x + r.z * 0.5, r.y + pad.y));\n"
    "  float f = max(pad.w, 0.0);\n"
    "  vec2 u = max(vec2(f + d, f + b), 0.0);\n"
    "  return min(-f, max(d, b)) + length(u);\n"
    "}\n"
    "float smin_k(float a, float b, float k) {\n"
    "  if (k <= 0.0) return min(a, b);\n"
    "  float h = max(k - abs(a - b), 0.0) / k;\n"
    "  return min(a, b) - h * h * k * 0.25;\n"
    "}\n"
    "vec2 mb_cbez_dw(vec2 q, vec2 p0, vec2 p1, vec2 p2, vec2 p3, int n) {\n"
    "  vec2 a = p0;\n"
    "  float d2 = 1e20;\n"
    "  float w = 0.0;\n"
    "  float inv_n = 1.0 / float(n);\n"
    "  for (int i = 1; i <= 12; i++) {\n"
    "    if (i > n) break;\n"
    "    float t = float(i) * inv_n;\n"
    "    float m = 1.0 - t;\n"
    "    float m2 = m * m, t2 = t * t;\n"
    "    vec2 b = (m2 * m) * p0 + (3.0 * m2 * t) * p1 + (3.0 * m * t2) * p2 + (t2 * t) * p3;\n"
    "    vec2 pa = q - a, ba = b - a;\n"
    "    float h = clamp(dot(pa, ba) / max(dot(ba, ba), 1e-8), 0.0, 1.0);\n"
    "    vec2 diff = pa - ba * h;\n"
    "    d2 = min(d2, dot(diff, diff));\n"
    "    if ((a.y > q.y) != (b.y > q.y)) {\n"
    "      if (q.x < a.x + (q.y - a.y) * (b.x - a.x) / (b.y - a.y)) w = 1.0 - w;\n"
    "    }\n"
    "    a = b;\n"
    "  }\n"
    "  return vec2(d2, w);\n"
    "}\n"
    "float sd_bubble_shape(vec2 p, vec4 r, vec4 rad, float pad_w) {\n"
    "  if (r.z <= 0.0 || r.w <= 0.0) return 1e6;\n"
    "  if (pad_w > -0.5) {\n"
    "    vec2 hs0 = r.zw * 0.5;\n"
    "    return mb_sd_box(p - r.xy - hs0, hs0, mb_corner_of(p - r.xy - hs0, rad), 1e9);\n"
    "  }\n"
    "  if (pad_w <= -2.5) {\n"
    "    vec2 hs0 = r.zw * 0.5;\n"
    "    float d_box = mb_sd_box(p - r.xy - hs0, hs0, mb_corner_of(p - r.xy - hs0, rad), 1e9);\n"
    "    float code = -pad_w - 3.0;\n"
    "    int side = int(floor(code / 4096.0));\n"
    "    float off = (code - float(side) * 4096.0) * 0.5;\n"
    "    float edge_len = (side < 2) ? r.z : r.w;\n"
    "    float cross_len = (side < 2) ? r.w : r.z;\n"
    "    float r_a = (side == 0) ? rad.x : ((side == 1) ? rad.w : ((side == 2) ? rad.x : rad.y));\n"
    "    float r_b = (side == 0) ? rad.y : ((side == 1) ? rad.z : ((side == 2) ? rad.w : rad.z));\n"
    "    float min_off = min(edge_len * 0.5, max(abs(r_a), 4.0) + 14.0);\n"
    "    float max_off = max(edge_len * 0.5, edge_len - max(abs(r_b), 4.0) - 14.0);\n"
    "    off = clamp(off, min_off, max_off);\n"
    "    vec2 q;\n"
    "    if (side == 0) q = vec2(p.x - (r.x + off), p.y - r.y);\n"
    "    else if (side == 1) q = vec2(p.x - (r.x + off), (r.y + r.w) - p.y);\n"
    "    else if (side == 2) q = vec2(p.y - (r.y + off), p.x - r.x);\n"
    "    else q = vec2(p.y - (r.y + off), (r.x + r.z) - p.x);\n"
    "    float edge_margin = min(off, edge_len - off);\n"
    "    float base_y = min(min(22.0, cross_len * 0.5), max(2.0, edge_margin - 15.0));\n"
    "    float apex_y = -7.5;\n"
    "    float tip_r = 2.5;\n"
    "    float half_b = base_y - apex_y;\n"
    "    vec2 u = vec2(abs(q.x), q.y);\n"
    "    vec2 v = u - vec2(0.0, apex_y);\n"
    "    vec2 e = vec2(half_b, half_b);\n"
    "    float t = clamp(dot(v, e) / max(dot(e, e), 1e-6), 0.0, 1.0);\n"
    "    vec2 w1 = v - e * t;\n"
    "    vec2 w2 = vec2(max(u.x - half_b, 0.0), u.y - base_y);\n"
    "    float d2 = min(dot(w1, w1), dot(w2, w2));\n"
    "    float s_in = max((v.x - v.y) * 0.70710678, u.y - base_y);\n"
    "    float d_tri = (s_in < 0.0 ? -sqrt(d2) : sqrt(d2)) - tip_r;\n"
    "    float h_sm = max(4.0 - abs(d_box - d_tri), 0.0) * 0.25;\n"
    "    return min(d_box, d_tri) - h_sm * h_sm;\n"
    "  }\n"
    "  float tail_side = (pad_w > -1.5) ? 1.0 : -1.0;\n"
    "  float w = r.z, h = r.w;\n"
    "  vec2 lp = vec2(tail_side > 0.0 ? (p.x - r.x) : (r.x + w - p.x), p.y - r.y);\n"
    "  float tl = tail_side > 0.0 ? rad.x : rad.y;\n"
    "  float tr = tail_side > 0.0 ? rad.y : rad.x;\n"
    "  float bl = tail_side > 0.0 ? rad.w : rad.z;\n"
    "  vec2 hs = vec2(w * 0.5, h * 0.5);\n"
    "  vec2 c = lp - hs;\n"
    "  float r_quad = (c.x < 0.0 && c.y < 0.0) ? tl : ((c.x >= 0.0 && c.y < 0.0) ? tr : ((c.x < 0.0 && c.y >= 0.0) ? bl : 0.0));\n"
    "  float d_smooth = mb_sd_box(c, hs, r_quad, 1e9);\n"
    "  float ts = clamp(min(w, h) / 36.0, 0.55, 1.0);\n"
    "  vec2 q = (lp - vec2(w, h)) / ts;\n"
    "  if (q.x <= -18.0 && d_smooth > 0.0) return d_smooth;\n"
    "  if (q.x <= -36.0 || q.y <= -30.0) return d_smooth;\n"
    "  if (d_smooth <= 0.0 && max(-18.0 - q.x, -11.5 - q.y) * ts >= -d_smooth) return d_smooth;\n"
    "  vec2 r0 = mb_cbez_dw(q, vec2(0.0, -11.5), vec2(0.0, -5.6), vec2(1.7, -2.2), vec2(4.45, -1.65), 12);\n"
    "  vec2 r1 = mb_cbez_dw(q, vec2(4.45, -1.65), vec2(5.48, -1.48), vec2(5.45, -0.15), vec2(4.05, 0.0), 6);\n"
    "  vec2 r2 = mb_cbez_dw(q, vec2(4.05, 0.0), vec2(0.8, 0.0), vec2(-4.2, -0.8), vec2(-7.5, -3.5), 10);\n"
    "  vec2 r3 = mb_cbez_dw(q, vec2(-7.5, -3.5), vec2(-10.5, -1.2), vec2(-13.8, 0.0), vec2(-18.0, 0.0), 10);\n"
    "  float ud_t = sqrt(min(min(r0.x, r1.x), min(r2.x, r3.x)));\n"
    "  if (q.x > -18.0 && q.y > -11.5) {\n"
    "    int wsum = int(r0.y + r1.y + r2.y + r3.y + 0.5);\n"
    "    bool in_core = (wsum == 1 || wsum == 3);\n"
    "    float d_tail = (in_core ? -ud_t : ud_t) * ts;\n"
    "    return max(d_tail, max(-lp.y, -lp.x));\n"
    "  }\n"
    "  if (d_smooth <= 0.0) {\n"
    "    return max(d_smooth, -ud_t * ts);\n"
    "  }\n"
    "  if (q.x > 0.0) {\n"
    "    return min(d_smooth, ud_t * ts);\n"
    "  }\n"
    "  return d_smooth;\n"
    "}\n"
    "float sd_group(vec2 p, float k) {\n"
    "  float d = 1e9;\n"
    "  for (int i = 0; i < 8; i++) {\n"
    "    if (i >= u_n) break;\n"
    "    d = smin_k(d, sd_rr(p, u_shape[i], u_rad[i]), k);\n"
    "  }\n"
    "  return d;\n"
    "}\n"
    "// Integral of linear ramp from 0 to w (contourOffset = 0, width w in device px)\n"
    "float mb_contour_int(float t, float w) {\n"
    "  float u = clamp(t, 0.0, w);\n"
    "  return u - u * u / (2.0 * w);\n"
    "}\n"
    "float mb_para_int(float t, float w) {\n"
    "  float u = clamp(t / max(w, 0.0001), 0.0, 1.0);\n"
    "  return w * (2.0 * u * u - (4.0 / 3.0) * u * u * u);\n"
    "}\n"
    "float mb_bevel_F(float t, float w0, float L) {\n"
    "  if (t <= w0) return t;\n"
    "  return w0 + L * (1.0 - exp(-(t - w0) / max(L, 0.0001)));\n"
    "}\n"
    "float mb_bevel_cov(float sd_px, float sc, float w0_pt, float L_pt) {\n"
    "  float invS = 1.0 / max(sc, 1.0);\n"
    "  float s0 = max(sd_px - 0.5, 0.0) * invS;\n"
    "  float s1 = max(sd_px + 0.5, 0.0) * invS;\n"
    "  if (s1 <= s0) return 0.0;\n"
    "  return max(sc * (mb_bevel_F(s1, w0_pt, L_pt) - mb_bevel_F(s0, w0_pt, L_pt)), 0.0);\n"
    "}\n"
    "#if MB_HAS_DROPLET\n"
    "float mb_snell_intersect(float s, float ior, float H_opt) {\n"
    "  float invLen = inversesqrt(1.0 + s * s);\n"
    "  float cosI = invLen;\n"
    "  float sinI = abs(s) * invLen;\n"
    "  float eta = 1.0 / ior;\n"
    "  float sinT = sinI * eta;\n"
    "  float cosT = sqrt(max(1.0 - sinT * sinT, 0.0001));\n"
    "  float k = eta * cosI - cosT;\n"
    "  float Tr = k * (s * invLen);\n"
    "  float Tz = -eta + k * invLen;\n"
    "  return H_opt * (Tr / max(-Tz, 0.0001));\n"
    "}\n"
    "vec2 mb_droplet_snell(float d, float rawAmount, float halfMinor, int role, float ior) {\n"
    "  float hs = clamp(halfMinor / 19.2, 0.72, 1.25);\n"
    "  float refScale = clamp(rawAmount / 9.0, 0.0, 2.0);\n"
    "  float medialTaper = 1.0 - smoothstep(0.68 * halfMinor, 0.96 * halfMinor, d);\n"
    "  float s_lip = 0.0;\n"
    "  float s_cap = 0.0;\n"
    "  float H_opt = 0.0;\n"
    "  if (role == 1) {\n"
    "    float r_lip = 5.0 * hs;\n"
    "    float L_lip = 1.15 * hs;\n"
    "    s_lip = 10.5 * exp(-d / L_lip) * (1.0 - smoothstep(0.55 * r_lip, r_lip, d)) * medialTaper;\n"
    "    H_opt = 9.4 * hs * refScale;\n"
    "  } else if (role == 2) {\n"
    "    float r_lip = 3.8 * hs;\n"
    "    float L_lip = 0.52 * hs;\n"
    "    s_lip = 6.3 * exp(-d / L_lip) * (1.0 - smoothstep(0.55 * r_lip, r_lip, d)) * medialTaper;\n"
    "    float u = max(d - 1.20 * hs, 0.0) / (2.80 * hs);\n"
    "    s_cap = 1.28 * 1.847264 * u * u * exp(-u) * medialTaper;\n"
    "    H_opt = 10.6 * hs * refScale;\n"
    "  } else if (role == 3) {\n"
    "    float r_lip = 2.15 * hs;\n"
    "    float L_lip = 0.42 * hs;\n"
    "    s_lip = 14.5 * exp(-d / L_lip) * (1.0 - smoothstep(0.45 * r_lip, r_lip, d)) * medialTaper;\n"
    "    float u = max(d - 1.95 * hs, 0.0) / (1.80 * hs);\n"
    "    float capCut = 1.0 - smoothstep(7.5 * hs, 10.5 * hs, d);\n"
    "    s_cap = 1.16 * 1.847264 * u * u * exp(-u) * capCut * medialTaper;\n"
    "    H_opt = 10.6 * hs * refScale;\n"
    "  } else if (role == 5) {\n"
    "    float r_lip = 12.0 * hs;\n"
    "    float L_lip = 4.6 * hs;\n"
    "    s_lip = 2.6 * exp(-d / L_lip) * (1.0 - smoothstep(0.45 * r_lip, r_lip, d)) * medialTaper;\n"
    "    H_opt = 5.4 * hs * min(refScale, 1.5);\n"
    "  } else {\n"
    "    float r_lip = 4.4 * hs;\n"
    "    float L_lip = 1.75 * hs;\n"
    "    s_lip = 1.45 * exp(-d / L_lip) * (1.0 - smoothstep(0.45 * r_lip, r_lip, d)) * medialTaper;\n"
    "    float u = max(d - 2.6 * hs, 0.0) / (2.4 * hs);\n"
    "    float capCut = 1.0 - smoothstep(8.5 * hs, 12.0 * hs, d);\n"
    "    s_cap = 0.55 * 1.847264 * u * u * exp(-u) * capCut * medialTaper;\n"
    "    H_opt = 3.2 * hs * min(refScale, 1.5);\n"
    "  }\n"
    "  return vec2(mb_snell_intersect(s_lip - s_cap, ior, H_opt), s_lip);\n"
    "}\n"
    "#endif\n"
    "#if MB_HAS(5) || MB_HAS(6) || MB_HAS(8)\n"
    MB_BACKDROP_GLSL
    "#endif\n"
    "// how much of the pixel at p its rounded clip keeps (r: the corners' radii, top left, then clockwise; s: how smooth\n"
    "// each is), its edge covered as a box's own (0.5 - d * scale), so what it cuts meets the ground of the box that cuts it\n"
    "float clip_cover(vec2 p, vec4 c, vec4 r, vec4 s, float scale) {\n"
    "  float d = mb_sd_clip(p, c, r, s, 1.0 + 2.0 / scale);\n"
    "  return clamp(0.5 - d * scale, 0.0, 1.0);\n"
    "}\n"
    "// A point c in pixels at scale s, quantized to a 64th of one (damage scroll_shift.pion shift_q64): moved whole pixels,\n"
    "// it moves by exactly those, however c rounded in Float32, so a pixel is cut, covered and sampled the same. Left c * s\n"
    "// where 64ths of it would leave Float32's whole numbers (past 200000 px) or s is out of reason (no clip's 1e9 bounds).\n"
    "// (highp: 64ths of 200000 px want all of Float32's 24 bits)\n"
    "highp float mb_qpx(highp float c, highp float s) {\n"
    "  highp float p = c * s;\n"
    "  if (!(s >= 1.0e-3 && s <= 1.0e4 && abs(p) <= 200000.0)) return p;\n"
    "  return floor(p * 64.0 + 0.5) / 64.0;\n"
    "}\n"
    "highp vec4 mb_qpx4(highp vec4 c, highp float s) { return vec4(mb_qpx(c.x, s), mb_qpx(c.y, s), mb_qpx(c.z, s), mb_qpx(c.w, s)); }\n"
    "// clip_cover of the pixel whose middle is fp (pixels), the clip cq in pixels (mb_qpx4): worked out from fp - cq.xy, the\n"
    "// same to the bit for a pixel and its clip moved whole pixels together\n"
    "float clip_cover_px(vec2 fp, vec4 cq, vec4 r, vec4 s, float scale) {\n"
    "  return clip_cover((fp - cq.xy) / scale, vec4(0.0, 0.0, (cq.zw - cq.xy) / scale), r, s, scale);\n"
    "}\n"
    "#if MB_HAS(10)\n"
    "float mb_sd_quad_bezier(vec2 pos, vec2 A, vec2 B, vec2 C) {\n"
    "  vec2 a = B - A;\n"
    "  vec2 b = A - 2.0 * B + C;\n"
    "  vec2 c = a * 2.0;\n"
    "  vec2 d = A - pos;\n"
    "  vec2 ac = C - A;\n"
    "  float bb = dot(b, b);\n"
    "  float t_lin = clamp(dot(pos - A, ac) / max(dot(ac, ac), 1e-12), 0.0, 1.0);\n"
    "  // Collinear fallback for normalized [0,1] coords (residual <= ~1.25e-6 * chord length)\n"
    "  if (bb <= 1e-10 * max(dot(a, a), 1e-8)) {\n"
    "    return length(pos - A - ac * t_lin);\n"
    "  }\n"
    "  vec2 vl = d + (c + b * t_lin) * t_lin;\n"
    "  float bestT = t_lin;\n"
    "  float res = dot(vl, vl);\n"
    "  float kk = 1.0 / bb;\n"
    "  float kx = kk * dot(a, b);\n"
    "  float ky = kk * (2.0 * dot(a, a) + dot(d, b)) / 3.0;\n"
    "  float kz = kk * dot(d, a);\n"
    "  float p = ky - kx * kx;\n"
    "  float p3 = p * p * p;\n"
    "  float q = kx * (2.0 * kx * kx - 3.0 * ky) + kz;\n"
    "  float h = q * q + 4.0 * p3;\n"
    "  if (h >= 0.0) {\n"
    "    float sh = sqrt(h);\n"
    "    vec2 x = (vec2(sh, -sh) - q) * 0.5;\n"
    "    vec2 uv = sign(x) * pow(max(abs(x), vec2(1e-20)), vec2(1.0 / 3.0));\n"
    "    float t = clamp(uv.x + uv.y - kx, 0.0, 1.0);\n"
    "    vec2 v = d + (c + b * t) * t;\n"
    "    float dd = dot(v, v);\n"
    "    if (dd < res) { res = dd; bestT = t; }\n"
    "  } else {\n"
    "    float z = sqrt(-p);\n"
    "    float denom = min(p * z * 2.0, -1e-12);\n"
    "    float ang = acos(clamp(q / denom, -1.0, 1.0)) / 3.0;\n"
    "    float m = cos(ang);\n"
    "    float n = sin(ang) * 1.732050808;\n"
    "    float t0 = clamp((m + m) * z - kx, 0.0, 1.0);\n"
    "    float t1 = clamp((-n - m) * z - kx, 0.0, 1.0);\n"
    "    float t2 = clamp((n - m) * z - kx, 0.0, 1.0);\n"
    "    vec2 v0 = d + (c + b * t0) * t0;\n"
    "    vec2 v1 = d + (c + b * t1) * t1;\n"
    "    vec2 v2 = d + (c + b * t2) * t2;\n"
    "    float d0 = dot(v0, v0), d1 = dot(v1, v1), d2 = dot(v2, v2);\n"
    "    if (d0 < res) { res = d0; bestT = t0; }\n"
    "    if (d1 < res) { res = d1; bestT = t1; }\n"
    "    if (d2 < res) { res = d2; bestT = t2; }\n"
    "  }\n"
    "  // 2 safeguarded Newton-Raphson steps eliminate float32 Cardano cancellation on shallow curves\n"
    "  for (int ni = 0; ni < 2; ni++) {\n"
    "    vec2 vn = d + (c + b * bestT) * bestT;\n"
    "    vec2 dp = c + 2.0 * b * bestT;\n"
    "    float fp = dot(dp, dp) + 2.0 * dot(vn, b);\n"
    "    if (fp > 1e-12) {\n"
    "      float nt = clamp(bestT - dot(vn, dp) / fp, 0.0, 1.0);\n"
    "      vec2 nv = d + (c + b * nt) * nt;\n"
    "      float nd = dot(nv, nv);\n"
    "      if (nd < res) { res = nd; bestT = nt; } else { break; }\n"
    "    } else { break; }\n"
    "  }\n"
    "  return sqrt(res);\n"
    "}\n"
    "#endif\n"
    "// what it shows at p, as if uncut\n"
    "void shade(vec2 p, float fade_r, float cover) {\n"
    "  bool axis_aligned = dot(v_rot.xy, v_rot.xy) == 0.0;\n"
    "  vec2 screen_px = vec2(gl_FragCoord.x + u_fc.x, u_top - (gl_FragCoord.y + u_fc.y)) + u_origin * u_scale;\n"
    "  vec2 local_px = screen_px - v_rot.zw, size_px = v_rect.zw * u_scale;\n"
    "  int kind = ONE_KIND == 13 ? 6 : (ONE_KIND >= 0 ? ONE_KIND : int(v_p.y + 0.5));\n"
    "  // where a native view shows: its picture (NativeViews.Picture), the part of it c2 says, cut to its corners\n"
    "#if MB_HAS(9)\n"
    "  // (its corners a box's own: mb_sd_box, smooth or circular, as the other hosts' holes)\n"
    "  if (kind == 9) { vec2 hh = v_rect.zw * 0.5; vec2 hq = p - v_rect.xy - hh; float a = clamp(0.5 - mb_sd_box(hq, hh, mb_corner_of(hq, v_rr), 1.0 + 2.0 / u_scale) * u_scale, 0.0, 1.0); if (a <= 0.0) discard; vec2 uv = v_c2.xy + clamp((p - v_rect.xy) / v_rect.zw, 0.0, 1.0) * v_c2.zw; if (uv.y < 0.0 || uv.y > 1.0) discard; o = texture(u_img, uv) * (a * v_color.a); return; }\n"
    "#endif\n"
    "  vec4 col = v_color;\n"
    "#if MB_HAS(18)\n"
    "  if (kind == 18) {\n"
    "    vec2 lp = p - v_rect.xy;\n"
    "    float a = mb_quad_cover(lp, v_c2.xy * v_rect.zw, v_c2.zw * v_rect.zw, v_rr.xy * v_rect.zw, v_rr.zw * v_rect.zw, int(v_p.x + 0.5), u_scale);\n"
    "    o = vec4(col.rgb, 1.0) * (col.a * a);\n"
    "    return;\n"
    "  }\n"
    "#endif\n"
    "#if MB_HAS(10)\n"
    "  if (kind == 10) {\n"
    "    // stroke type in p.z: segment (0), quadratic Bezier (1), circular arc (2)\n"
    "    vec2 lp = p - v_rect.xy;\n"
    "    float d;\n"
    "    if (v_p.z > 1.5) {\n"
    "      vec2 q0 = lp - v_rr.xy;\n"
    "      vec2 q = vec2(abs(-q0.x * v_c2.y + q0.y * v_c2.x), q0.x * v_c2.x + q0.y * v_c2.y);\n"
    "      vec2 sc = v_c2.zw;\n"
    "      float ra = v_rr.z;\n"
    "      bool cap = (sc.x <= 0.0 && sc.y > 0.0) || (sc.y * q.x > sc.x * q.y);\n"
    "      d = (cap ? length(q - sc * ra) : abs(length(q) - ra)) - v_p.x;\n"
    "    } else if (v_p.z > 0.5) {\n"
    "      float s = max(max(v_rect.z, v_rect.w), 1.0);\n"
    "      vec2 sz = v_rect.zw / s;\n"
    "      d = mb_sd_quad_bezier(lp / s, v_c2.xy * sz, v_rr.xy * sz, v_c2.zw * sz) * s - v_p.x;\n"
    "    } else\n"
    "    {\n"
    "      vec2 a = v_c2.xy * v_rect.zw, c = v_c2.zw * v_rect.zw;\n"
    "      vec2 ab = c - a;\n"
    "      float h = clamp(dot(lp - a, ab) / max(dot(ab, ab), 1e-8), 0.0, 1.0);\n"
    "      d = length(lp - a - ab * h) - v_p.x;\n"
    "    }\n"
    "    o = vec4(col.rgb, 1.0) * col.a * clamp(0.5 - d * u_scale, 0.0, 1.0);\n"
    "    return;\n"
    "  }\n"
    "#endif\n"
    "#if MB_HAS(1) || MB_HAS(3) || MB_HAS(7) || MB_HAS(11)\n"
    "  if (kind == 1 || kind == 3 || kind == 7 || kind == 11) {\n"
    "    // within its own cell (c2: where in the atlas, in texels; a colour glyph's 16384 across past its place in theirs),\n"
    "    // however its rect is stretched or turned: a sample past the cell's edge texels would blend in what lies beside\n"
    "    // it (another glyph, one left there before). The words' atlas has a glyph's cover alone: white, premultiplied, as\n"
    "    // the colour one would have it\n"
    "    bool colour = kind != 11 && v_c2.x >= 16384.0;\n"
    "    vec2 at = vec2(v_c2.x - (colour ? 16384.0 : 0.0), v_c2.y);\n"
    "    // (its page, a page's side of its atlas down for each)\n"
    "    float side = colour ? float(textureSize(u_catlas, 0).y) : float(textureSize(u_atlas, 0).y);\n"
    "    float layer = max(floor(at.y / side), 0.0);\n"
    "    at.y -= layer * side;\n"
    "    // One drawn as big as its picture, not turned, its corner on a pixel: each pixel its texel's centre, as\n"
    "    // win_render.cpp takes it (worked out of where it is across the rect, a float's division took a texel's\n"
    "    // neighbour in where its rounding fell, at 3, 2.625 and 1.5 pixels a point and far across)\n"
    "    vec2 off = abs(v_rect.zw * u_scale - v_c2.zw);\n"
    "    vec2 r0 = v_rect.xy * u_scale, r0i = floor(r0 + 0.5);\n"
    "    bool exact = v_p.x == 0.0 && max(off.x, off.y) <= 0.05 && max(abs(r0.x - r0i.x), abs(r0.y - r0i.y)) <= 0.05;\n"
    "    bool local_glyph = u_fc.z > 0.0 && axis_aligned && (kind == 1 || kind == 3);\n"
    "    vec2 tex = exact ? floor((local_glyph ? screen_px : p * u_scale) - r0i) + 0.5\n"
    "        : (local_glyph ? local_px / size_px : (p - v_rect.xy) / v_rect.zw) * v_c2.zw;\n"
    "    vec2 uv = clamp(at + tex, at + 0.5, at + v_c2.zw - 0.5);\n"
    "    vec4 t = colour ? textureLod(u_catlas, vec3(uv / side, layer), 0.0)\n"
    "                    : vec4(textureLod(u_atlas, vec3(uv / side, layer), 0.0).r);\n"
#if MB_GLES_WIDE_GAMUT
    "    if (colour && (int(u_gamut + 0.5) & 1) != 0) t = mb_srgb_premul_to_p3(t);\n"
#endif
    "    // (kind 7/11: its ink worked out once an instance, by the vertex shader: MB_VS_ADAPTIVE)\n"
    "    if (kind == 1 && v_p.w > 0.5) {\n"
    "      float gt = clamp(local_glyph ? local_px.x / max(size_px.x, 1e-6) : (p.x - v_rect.x) / max(v_rect.z, 1e-6), 0.0, 1.0);\n"
    "      vec4 c0 = vec4(col.rgb * col.a, col.a);\n"
    "      vec4 c1 = vec4(v_rr.rgb * v_rr.a, v_rr.a);\n"
    "      o = mix(c0, c1, gt) * t.a;\n"
    "      return;\n"
    "    }\n"
    "    if (kind == 11 && v_pad.w == 0.0 && (v_pad.y != 0.0 || v_pad.z != 0.0)) {\n"
    "      vec2 guv = (p - v_rect.xy) / max(v_rect.zw, vec2(1e-6));\n"
    "      float gt = clamp(v_pad.x + guv.x * v_pad.y + guv.y * v_pad.z, 0.0, 1.0);\n"
    "      vec4 c0 = vec4(col.rgb * col.a, col.a);\n"
    "      vec4 c1 = vec4(v_rr.rgb * v_rr.a, v_rr.a);\n"
    "      vec4 gf = mix(c0, c1, gt);\n"
    "      gf.rgb = clamp(gf.rgb + vec3(mb_dither(p * u_scale) * gf.a / 255.0), vec3(0.0), vec3(gf.a));\n"
    "      o = gf * t.a;\n"
    "      return;\n"
    "    }\n"
#if MB_GLES_WIDE_GAMUT
    "    if (kind == 3 && v_p.w > 0.0) t.rgb = mix(t.rgb, vec3(dot(t.rgb, mb_luma_weights(u_gamut))), v_p.w);\n"
#else
    "    if (kind == 3 && v_p.w > 0.0) t.rgb = mix(t.rgb, vec3(dot(t.rgb, vec3(0.2126, 0.7152, 0.0722))), v_p.w);\n"
#endif
    "    o = kind == 3 ? t * col.a : vec4(col.rgb, 1.0) * (t.a * col.a);\n"
    "    return;\n"
    "  }\n"
    "#endif\n"
    "#if MB_HAS(6)\n"
    "  if (kind == 6) {\n"
    "    // Copyright 2025, Tim Lehmann for whynotmake.it. Adapted from flutter_liquid_glass\n"
    "    // liquid_glass_final_render_core.glsl, Apache-2.0.\n"
    "    float k = v_pad.w;\n"
    "#if ONE_KIND != 6\n"
    "    vec4 s_rr = max(max(abs(v_rr.x), abs(v_rr.y)), max(abs(v_rr.z), abs(v_rr.w))) > 0.0 ? v_rr : vec4(v_p.x);\n"
    "#endif\n"
    "    float d;\n"
    "    float halfMinor = 1e9;\n"
    "    vec2 extSpineVec = vec2(0.0, 0.0);\n"
    "#if ONE_KIND == 13\n"
    "    vec2 hs = v_rect.zw * 0.5;\n"
    "    halfMinor = min(hs.x, hs.y);\n"
    "    vec2 ct = v_rect.xy + hs;\n"
    "    vec2 ch = max(hs - vec2(halfMinor, halfMinor), vec2(0.0, 0.0));\n"
    "    extSpineVec = p - clamp(p, ct - ch, ct + ch);\n"
    "    bool analytic_grad = false;\n"
    "    vec2 a_normal = vec2(0.0, 0.0);\n"
    "    if (v_pad.w >= -0.5 && v_rect.z > 0.0 && v_rect.w > 0.0) {\n"
    "      float rmax = min(max(max(s_rr.x, s_rr.y), max(s_rr.z, s_rr.w)), halfMinor);\n"
    "      float reach = ((rmax <= 0.8 * halfMinor) ? (rmax * 1.25) : min(rmax * 1.75, halfMinor * 1.4)) + 0.51;\n"
    "      vec2 rel = p - ct;\n"
    "      vec2 ap = abs(rel);\n"
    "      float dx = ap.x - hs.x;\n"
    "      float dy = ap.y - hs.y;\n"
    "      if (ap.x <= hs.x - reach && dy >= dx + 0.51 && ap.y >= 0.51) {\n"
    "        d = dy;\n"
    "        a_normal = vec2(0.0, rel.y >= 0.0 ? 1.0 : -1.0);\n"
    "        analytic_grad = true;\n"
    "      } else if (ap.y <= hs.y - reach && dx >= dy + 0.51 && ap.x >= 0.51) {\n"
    "        d = dx;\n"
    "        a_normal = vec2(rel.x >= 0.0 ? 1.0 : -1.0, 0.0);\n"
    "        analytic_grad = true;\n"
    "      } else if (ap.x <= hs.x - reach && ap.y <= hs.y - reach) {\n"
    "        d = max(dx, dy);\n"
    "      } else {\n"
    "        d = sd_bubble_shape(p, v_rect, s_rr, v_pad.w);\n"
    "      }\n"
    "    } else {\n"
    "      d = sd_bubble_shape(p, v_rect, s_rr, v_pad.w);\n"
    "    }\n"
    "#else\n"
    "#if ONE_KIND != 6\n"
    "    if (k <= 0.0) {\n"
    "      d = sd_bubble_shape(p, v_rect, s_rr, v_pad.w);\n"
    "      vec2 hs = v_rect.zw * 0.5;\n"
    "      halfMinor = min(hs.x, hs.y);\n"
    "      vec2 ct = v_rect.xy + hs;\n"
    "      vec2 ch = max(hs - vec2(halfMinor, halfMinor), vec2(0.0, 0.0));\n"
    "      extSpineVec = p - clamp(p, ct - ch, ct + ch);\n"
    "    } else\n"
    "#endif\n"
    "    {\n"
    "      d = 1e9;\n"
    "      for (int i = 0; i < 8; i++) {\n"
    "        if (i >= u_n) break;\n"
    "        float di = sd_rr(p, u_shape[i], u_rad[i]);\n"
    "        vec2 hsi = u_shape[i].zw * 0.5;\n"
    "        float hi = min(hsi.x, hsi.y);\n"
    "        vec2 cti = u_shape[i].xy + hsi;\n"
    "        vec2 chi = max(hsi - vec2(hi, hi), vec2(0.0, 0.0));\n"
    "        vec2 vi = p - clamp(p, cti - chi, cti + chi);\n"
    "        if (i == 0) {\n"
    "          d = di;\n"
    "          halfMinor = hi;\n"
    "          extSpineVec = vi;\n"
    "        } else {\n"
    "          float h = max(k - abs(d - di), 0.0) / k;\n"
    "          float w = d < di ? 0.5 * h : 1.0 - 0.5 * h;\n"
    "          d = min(d, di) - h * h * k * 0.25;\n"
    "          halfMinor = mix(halfMinor, hi, w);\n"
    "          extSpineVec = mix(extSpineVec, vi, w);\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "#endif\n"
    "    halfMinor = max(halfMinor, 1.0);\n"
    "    float sd_px = -d * u_scale;\n"
    "    float materialAlpha = clamp(sd_px + 0.5, 0.0, 1.0);\n"
    "    float edgeW = max(0.90 * u_scale, 2.6);\n"
    "    float outward = -sd_px;\n"
    "    float ext_cov = (outward > -0.5) ? (mb_contour_int(max(outward + 0.5, 0.0), edgeW)\n"
    "                  - mb_contour_int(max(outward - 0.5, 0.0), edgeW)) : 0.0;\n"
    "    if (materialAlpha < 0.01 && ext_cov < 0.01) discard;\n"
    "    float regMix = smoothstep(0.105, 0.305, col.a);\n"
    "    bool is_clear = (regMix <= 0.0);\n"
    "    bool is_adaptive = v_c2.z < -0.5;\n"
    "    float spot_raw = is_adaptive ? (-v_c2.z - 1.0) : v_c2.z;\n"
    "    bool is_dark = (!is_clear && luma(col.rgb) < 0.35);\n"
    "    float clearVeil = is_clear ? smoothstep(0.005, 0.102, col.a) : 0.0;\n"
    "#if MB_HAS_DROPLET\n"
    "    float droplet = is_clear ? (1.0 - clearVeil) : 0.0;\n"
    "#if ONE_KIND == 13\n"
    "    bool is_drop = (droplet > 0.001);\n"
    "#else\n"
    "    bool is_drop = (droplet > 0.001) && (k <= 0.0);\n"
    "#endif\n"
    "#endif\n"
    "    float inward = max(-d, 0.0);\n"
    "    // Negative bezel opts into whole-aperture medial-spine convex-dome minification;\n"
    "    // abs(v_c2.y) intentionally keeps |bezel| as the interior fog/bevel-shadow width.\n"
    "    bool convexDome = (v_c2.y < 0.0);\n"
    "    float rawBevel = abs(v_c2.y);\n"
    "    float rawAmount = max(v_pad.y, 0.0);\n"
    "    float colChroma = max(max(col.r, col.g), col.b) - min(min(col.r, col.g), col.b);\n"
    "    float solidFade = 1.0 - smoothstep(0.88, 0.99, col.a);\n"
    "    float lensScale = min(1.0, halfMinor / max(rawBevel, 0.001));\n"
    "    float clearBevel = min(rawBevel * lensScale, halfMinor * 0.72);\n"
    "    float clearAmount = min(rawAmount * lensScale, halfMinor * 0.58);\n"
    "    float regBevel = min(rawBevel * 0.90, 0.58 * halfMinor);\n"
    "    float regAmount = min(rawAmount * 0.96, 0.88 * halfMinor);\n"
    "    float bevel = mix(clearBevel, regBevel, regMix);\n"
    "    float amount = mix(clearAmount, regAmount, regMix);\n"
    "    vec2 surfaceNormal = vec2(0.0, 0.0);\n"
    "    float shortening = 0.0;\n"
    "    vec2 disp = vec2(0.0, 0.0);\n"
    "#if MB_HAS_DROPLET\n"
    "    bool need_grad = (inward < max(bevel, 23.0)) || (ext_cov > 0.0) || is_drop;\n"
    "#else\n"
    "    bool need_grad = (inward < max(bevel, 23.0)) || (ext_cov > 0.0);\n"
    "#endif\n"
    "    if (need_grad) {\n"
    "      float e = 0.5;\n"
    "#if ONE_KIND == 13\n"
    "      if (analytic_grad) {\n"
    "        surfaceNormal = a_normal;\n"
    "        shortening = 1.0;\n"
    "      } else {\n"
    "        vec2 grad = vec2(\n"
    "            sd_bubble_shape(p + vec2(e, 0.0), v_rect, s_rr, v_pad.w) - sd_bubble_shape(p - vec2(e, 0.0), v_rect, s_rr, v_pad.w),\n"
    "            sd_bubble_shape(p + vec2(0.0, e), v_rect, s_rr, v_pad.w) - sd_bubble_shape(p - vec2(0.0, e), v_rect, s_rr, v_pad.w)\n"
    "          ) / (2.0 * e);\n"
    "        float gradLen = length(grad);\n"
    "        surfaceNormal = gradLen > 0.0001 ? grad / gradLen : vec2(0.0, 0.0);\n"
    "        shortening = sqrt(clamp(gradLen, 0.0, 1.0));\n"
    "      }\n"
    "#elif ONE_KIND == 6\n"
    "      vec2 grad = vec2(\n"
    "          sd_group(p + vec2(e, 0.0), k) - sd_group(p - vec2(e, 0.0), k),\n"
    "          sd_group(p + vec2(0.0, e), k) - sd_group(p - vec2(0.0, e), k)\n"
    "        ) / (2.0 * e);\n"
    "#else\n"
    "      vec2 grad = k <= 0.0\n"
    "        ? vec2(\n"
    "            sd_bubble_shape(p + vec2(e, 0.0), v_rect, s_rr, v_pad.w) - sd_bubble_shape(p - vec2(e, 0.0), v_rect, s_rr, v_pad.w),\n"
    "            sd_bubble_shape(p + vec2(0.0, e), v_rect, s_rr, v_pad.w) - sd_bubble_shape(p - vec2(0.0, e), v_rect, s_rr, v_pad.w)\n"
    "          ) / (2.0 * e)\n"
    "        : vec2(\n"
    "            sd_group(p + vec2(e, 0.0), k) - sd_group(p - vec2(e, 0.0), k),\n"
    "            sd_group(p + vec2(0.0, e), k) - sd_group(p - vec2(0.0, e), k)\n"
    "          ) / (2.0 * e);\n"
    "#endif\n"
    "#if ONE_KIND != 13\n"
    "      float gradLen = length(grad);\n"
    "      surfaceNormal = gradLen > 0.0001 ? grad / gradLen : vec2(0.0, 0.0);\n"
    "      shortening = sqrt(clamp(gradLen, 0.0, 1.0));\n"
    "#endif\n"
    "      if (!convexDome && inward < bevel && bevel > 0.001 && amount > 0.0) {\n"
    "        float bevelX = 1.0 - clamp(inward / bevel, 0.0, 1.0);\n"
    "        // iOS 27.0 Glass::clear() inverted-refraction caustic spans ~73% of 14pt bevel (2.20x rawAmount).\n"
    "        float clearVeilR = smoothstep(0.005, 0.102, col.a) * (1.0 - smoothstep(0.001, 0.008, abs(v_p.w))) * (1.0 - regMix);\n"
    "        float clearBevelX = pow(bevelX, mix(1.0, 0.78, clearVeilR));\n"
    "        float clearAmt = amount * mix(1.0, 2.20, clearVeilR);\n"
    "        float clearMag = clearAmt * (1.0 - sqrt(max(1.0 - clearBevelX * clearBevelX, 0.0))) * shortening;\n"
    "        float regMag = amount * (1.0 - sqrt(max(1.0 - bevelX * bevelX, 0.0))) * shortening;\n"
    "        float mag = mix(clearMag, regMag, regMix);\n"
    "        disp = surfaceNormal * (-mag);\n"
    "      }\n"
    "    }\n"
    "    if (convexDome && rawAmount > 0.0) {\n"
    "      float domeR = max(halfMinor, 1.0);\n"
    "      float sl = length(extSpineVec);\n"
    "      float rFrac = clamp(sl / domeR, 0.0, 1.0);\n"
    "      vec2 domeDir = sl > 0.0001 ? (extSpineVec / sl) : vec2(0.0, 0.0);\n"
    "      disp = domeDir * min(rawAmount, domeR * 0.70) * (0.35 * rFrac + 0.65 * rFrac * rFrac);\n"
    "    }\n"
    "    int dropRole = (v_p.w <= -8.0) ? int(floor((-v_p.w + 4.0) / 16.0)) : 0;\n"
    "    float rawZoomDelta = (v_p.w <= -8.0) ? ((-v_p.w) - float(dropRole) * 16.0) : ((v_p.w < 0.0) ? (-v_p.w) : 0.0);\n"
    "    float lensZoom = clamp(1.0 + rawZoomDelta, 1.0, 3.0);\n"
    "    vec2 sampleBase = p;\n"
    "    if (lensZoom > 1.0001) {\n"
    "#if ONE_KIND == 13\n"
    "      vec2 zoomC = v_rect.xy + v_rect.zw * 0.5;\n"
    "#elif ONE_KIND == 6\n"
    "      vec2 zoomC = (u_gb.xy + u_gb.zw) * 0.5;\n"
    "#else\n"
    "      vec2 zoomC = (k <= 0.0) ? (v_rect.xy + v_rect.zw * 0.5) : ((u_gb.xy + u_gb.zw) * 0.5);\n"
    "#endif\n"
    "      float zoomMask = (dropRole == 4) ? smoothstep(0.22, 0.52, inward / halfMinor) : 1.0;\n"
    "      float invZoom = mix(1.0, 1.0 / lensZoom, zoomMask);\n"
    "      sampleBase = zoomC + (p - zoomC) * invZoom;\n"
    "    }\n"
    "#if MB_HAS_DROPLET\n"
    "    bool isRoleSlid = (dropRole == 1);\n"
    "    bool isRoleSw = (dropRole == 2);\n"
    "    bool isRoleSeg = (dropRole == 3);\n"
    "    bool isRoleTab = (dropRole == 4);\n"
    "    bool isRoleLoupe = (dropRole == 5);\n"
    "    bool isModernDrop = is_drop && (dropRole >= 1) && (dropRole <= 5);\n"
    "    float snellSLip = 0.0;\n"
    "    float snellDmag = 0.0;\n"
    "    float dropHairline = 0.0;\n"
    "    float pressAmt = 0.0;\n"
    "    float menAA = 0.0;\n"
    "    float tabRimS = 0.0;\n"
    "    if (is_drop) {\n"
    "      pressAmt = clamp(v_c2.x, 0.0, 1.0);\n"
    "      dropHairline = (1.0 - smoothstep(0.18, 0.62, inward)) * pressAmt;\n"
    "      if (isModernDrop) {\n"
    "        vec2 sn = mb_droplet_snell(inward, rawAmount, halfMinor, dropRole, 1.52);\n"
    "        snellSLip = sn.y;\n"
    "        snellDmag = clamp(sn.x * shortening, -halfMinor, halfMinor);\n"
    "        vec2 dropDisp = surfaceNormal * snellDmag;\n"
    "        if (isRoleSlid && snellSLip > 0.6 && pressAmt > 0.001) {\n"
    "          menAA = 0.35 * smoothstep(0.6, 2.0, snellSLip) * pressAmt * droplet;\n"
    "        }\n"
    "        disp = mix(disp, dropDisp, droplet);\n"
    "      } else {\n"
    "        float bevelX = (bevel > 0.001) ? (1.0 - clamp(inward / bevel, 0.0, 1.0)) : 0.0;\n"
    "        vec2 paraxialDisp = -surfaceNormal * (bevelX * bevelX * 3.6 * pressAmt);\n"
    "        vec2 dropDisp = mix(paraxialDisp, surfaceNormal * 0.85, dropHairline);\n"
    "        float dLen = length(dropDisp);\n"
    "        if (dLen > halfMinor) dropDisp *= (halfMinor / dLen);\n"
    "        disp = mix(disp, dropDisp, droplet);\n"
    "      }\n"
    "    }\n"
    "    vec3 refractColor;\n"
    "    if (isModernDrop) {\n"
    "      // Lifted tab-bar lens (role 4, chroma > 0.04), fitted directly to real iOS 27.0 _UILiquidLensView 3x captures:\n"
    "      // - Backdrop pass uses pure isotropic zero-at-boundary strictly-monotonic bell magBell (0 at rimD=0 -> +5.3pt\n"
    "      //   peak at rimD=7.8pt -> 0 at rimD=17.5pt; max slope < 1.0): guarantees C0 zero-gap upward/downward tab-bar\n"
    "      //   border junction and exact 0.000pt flat crystal interior (rimD >= 17.5pt). Active icons sit above in their\n"
    "      //   own content_lens (kind == 8) pass for pure outward contour magnification.\n"
    "      // - Refined subtle chromatic dispersion: silky pastel prism on top/bottom lips, whisper-light on curved sides.\n"
    "      float rimS = isRoleTab ? clamp((abs(v_pad.z) - 0.04) / 0.12, 0.0, 1.0) * droplet : 0.0;\n"
    "      tabRimS = rimS;\n"
    "      float rimW = (rimS > 0.0 && pressAmt > 0.001 && d < 0.25) ? 1.0 - smoothstep(-0.25, 0.25, d) : 0.0;\n"
    "      if (rimW > 0.0) {\n"
    "        float rimHs = halfMinor / 36.6;\n"
    "        float rimD = inward / max(rimHs, 0.001);\n"
    "#if ONE_KIND == 13\n"
    "        vec2 rimLo = v_rect.xy;\n"
    "        vec2 rimHi = v_rect.xy + v_rect.zw;\n"
    "#else\n"
    "        vec2 rimLo = (k <= 0.0) ? v_rect.xy : u_gb.xy;\n"
    "        vec2 rimHi = (k <= 0.0) ? (v_rect.xy + v_rect.zw) : u_gb.zw;\n"
    "#endif\n"
    "        vec2 rimOut = p - (rimLo + rimHi) * 0.5;\n"
    "        float rimOutL = length(rimOut);\n"
    "        vec2 rimNv = rimOutL > 0.001 ? normalize(mix(surfaceNormal, rimOut / rimOutL, 0.3)) : surfaceNormal;\n"
    "        vec2 rimT = vec2(rimNv.y, -rimNv.x);\n"
    "        float uRim = clamp(rimD / 17.5, 0.0, 1.0);\n"
    "        float magBell = (uRim > 0.0 && uRim < 1.0) ? (39.0 * pow(uRim, 1.30) * pow(1.0 - uRim, 1.60)) : 0.0;\n"
    "        vec2 rimDisp = rimNv * (magBell * rimHs * pressAmt);\n"
    "        float rimM = clamp(0.115 * rimD - 0.08, 0.0, 1.0);\n"
    "        vec2 rimQ0 = p + rimDisp;\n"
    "        vec3 rimMid = backdrop(mix(sampleBase + disp, rimQ0, rimS));\n"
    "        refractColor = rimMid;\n"
    "        if (rimM < 1.0) {\n"
    "          float sideScale = 0.20 + 0.80 * rimNv.y * rimNv.y;\n"
    "          float wR0 = 0.085; float wG0 = 0.380; float wB0 = 0.085;\n"
    "          vec3 rimAcc = rimMid * vec3(wR0, wG0, wB0);\n"
    "          float sumR = wR0; float sumG = wG0; float sumB = wB0;\n"
    "          for (int rk = 1; rk <= 6; rk++) {\n"
    "            float u = float(rk) / 6.0;\n"
    "            float wO = 0.05 + 0.36 * u;\n"
    "            float wG = max(0.0, 0.24 * (1.0 - u / 0.72));\n"
    "            float tOff = u * 4.9 * sideScale * rimHs * pressAmt;\n"
    "            float nOff = u * 0.42 * sideScale * rimHs * pressAmt;\n"
    "            vec2 qA = p + rimDisp + rimNv * nOff + rimT * tOff;\n"
    "            vec2 qB = p + rimDisp - rimNv * nOff - rimT * tOff;\n"
    "            vec3 cA = backdrop(mix(sampleBase + disp, qA, rimS));\n"
    "            vec3 cB = backdrop(mix(sampleBase + disp, qB, rimS));\n"
    "            rimAcc += vec3(cA.r * wO, (cA.g + cB.g) * wG, cB.b * wO);\n"
    "            sumR += wO; sumG += 2.0 * wG; sumB += wO;\n"
    "          }\n"
    "          rimAcc /= vec3(sumR, sumG, sumB);\n"
    "          refractColor = mix(rimAcc, rimMid, rimM);\n"
    "        }\n"
    "        if (rimW < 1.0) refractColor = mix(backdrop(sampleBase + disp), refractColor, rimW);\n"
    "      } else if (abs(v_pad.z) > 0.001 && snellSLip > (isRoleLoupe ? 0.05 : 0.15) && pressAmt > 0.001) {\n"
    "        float iorR = isRoleLoupe ? 1.38 : 1.47;\n"
    "        float iorB = isRoleLoupe ? 1.70 : 1.58;\n"
    "        float dispR = mb_droplet_snell(inward, rawAmount, halfMinor, dropRole, iorR).x * shortening;\n"
    "        float dispB = mb_droplet_snell(inward, rawAmount, halfMinor, dropRole, iorB).x * shortening;\n"
    "        float caW = (isRoleLoupe ? smoothstep(0.05, 0.40, snellSLip) : smoothstep(0.15, 1.20, snellSLip)) * clamp(abs(v_pad.z) / 0.04, 0.0, 1.0) * droplet;\n"
    "        float dR = clamp(mix(snellDmag, dispR, caW), -halfMinor, halfMinor);\n"
    "        float dB = clamp(mix(snellDmag, dispB, caW), -halfMinor, halfMinor);\n"
    "        vec2 dispR2 = mix(disp, surfaceNormal * dR, droplet);\n"
    "        vec2 dispB2 = mix(disp, surfaceNormal * dB, droplet);\n"
    "        refractColor = vec3(\n"
    "          backdrop(sampleBase + dispR2).r,\n"
    "          backdrop(sampleBase + disp).g,\n"
    "          backdrop(sampleBase + dispB2).b\n"
    "        );\n"
    "      } else {\n"
    "        refractColor = backdrop(sampleBase + disp);\n"
    "      }\n"
    "    } else if (inward >= bevel || abs(v_pad.z) * (1.0 - regMix) * amount * u_scale <= 0.25) {\n"
    "      refractColor = backdrop(sampleBase + disp);\n"
    "    } else {\n"
    "      float ds = v_pad.z * 0.5 * (1.0 - regMix);\n"
    "      refractColor = vec3(\n"
    "        backdrop(sampleBase + disp * (1.0 + ds)).r,\n"
    "        backdrop(sampleBase + disp).g,\n"
    "        backdrop(sampleBase + disp * (1.0 - ds)).b\n"
    "      );\n"
    "    }\n"
    "    if (menAA > 0.01) {\n"
    "      float aaOff = isModernDrop ? 0.25 : 0.35;\n"
    "      vec2 nOff = surfaceNormal * aaOff;\n"
    "      vec2 tOff = vec2(-surfaceNormal.y, surfaceNormal.x) * aaOff;\n"
    "      vec2 mc = sampleBase + disp;\n"
    "      vec3 menAvg = (backdrop(mc + nOff + tOff) + backdrop(mc + nOff - tOff)\n"
    "                   + backdrop(mc - nOff + tOff) + backdrop(mc - nOff - tOff)) * 0.25;\n"
    "      refractColor = mix(refractColor, menAvg, menAA);\n"
    "    }\n"
    "#else\n"
    "    vec3 refractColor;\n"
    "    if (inward >= bevel || abs(v_pad.z) * (1.0 - regMix) * amount * u_scale <= 0.25) {\n"
    "      refractColor = backdrop(sampleBase + disp);\n"
    "    } else {\n"
    "      float ds = v_pad.z * 0.5 * (1.0 - regMix);\n"
    "      refractColor = vec3(\n"
    "        backdrop(sampleBase + disp * (1.0 + ds)).r,\n"
    "        backdrop(sampleBase + disp).g,\n"
    "        backdrop(sampleBase + disp * (1.0 - ds)).b\n"
    "      );\n"
    "    }\n"
    "#endif\n"
    "    float bgA = (u_through > 0.5) ? clamp(backdrop4(sampleBase + disp).a, 0.0, 1.0) : 1.0;\n"
    "    vec3 emission;\n"
    "    float transmittance;\n"
    "    float lift;\n"
    "    float chromaGain;\n"
    "    float contourStr;\n"
    "    float contourDirAmt;\n"
    "    float bevelShadowStr;\n"
    "    float glintLum;\n"
    "    float glintFaceGain;\n"
    "    float glintVib;\n"
    "    float fogT = 0.0;\n"
    "    float darkAdGlareW = 0.0;\n"
    "    float darkMixSaved = 0.0;\n"
    "    float brightTSaved = 0.0;\n"
    "    float regExtra = 0.0;\n"
    "    if (is_clear) {\n"
    "      // iOS 27 clear liquid glass: col.a == 0.0 keeps crystal-clear zero-veil optical lens\n"
    "      // (lifted tab-bar / toggle / slider thumb & loupe), while Glass::clear() (col.a ~ 0.102)\n"
    "      // matches iOS 27.0 (+32/255 emission, 0.95 transmittance, 1.10 chroma, channel clamp).\n"
    "      emission = vec3(1.0, 1.0, 1.0) * (0.1255 * clearVeil);\n"
    "      transmittance = mix(1.0, 0.95, clearVeil);\n"
    "      lift = 0.0;\n"
    "      chromaGain = mix(1.08, 1.06, clearVeil);\n"
    "      contourStr = 0.0;\n"
    "      contourDirAmt = mix(0.32, 0.77, clearVeil);\n"
    "      bevelShadowStr = 0.0;\n"
    "      glintLum = mix(1.85, 1.35, clearVeil);\n"
    "      glintFaceGain = mix(0.14, 0.25, clearVeil);\n"
    "      glintVib = mix(2.4, 1.5, clearVeil);\n"
    "    } else if (is_adaptive) {\n"
    "      bool is_inverting = (v_p.z < 0.0);\n"
    "      float val = v_pad.x;\n"
    "      bool ad_slotted = (v_p.y > 6.1);\n"
    "      if (u_through > 0.5) val *= bgA;\n"
    "      float baseDens = mix(0.404, col.a, smoothstep(0.405, 0.46, col.a));\n"
    "      if (is_dark) {\n"
    "        float extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);\n"
    "        float denseT = val * solidFade;\n"
    "        fogT = denseT * 0.65;\n"
    "        brightTSaved = 0.0;\n"
    "        regExtra = extra;\n"
    "        float darkPow = pow(extra, 1.00);\n"
    "        float darkCPow = pow(extra, 1.05);\n"
    "        float darkBump = 3.5 * smoothstep(0.0, 0.16, extra) * (1.0 - smoothstep(0.22, 0.38, extra));\n"
    "        vec3 darkEm = mix(vec3((34.0 + darkBump) / 255.0), col.rgb, pow(extra, 1.5));\n"
    "        float darkTrans = mix(0.59, 0.0, darkPow);\n"
    "        float darkLift = mix(0.55, 0.0, extra);\n"
    "        float darkChroma = mix(1.05, 0.0, darkCPow);\n"
    "        emission = darkEm;\n"
    "        transmittance = mix(darkTrans, min(darkTrans, 0.24), denseT);\n"
    "        lift = mix(darkLift, 0.10, denseT);\n"
    "        chromaGain = mix(darkChroma, 0.55, denseT);\n"
    "        darkAdGlareW = (1.0 - extra);\n"
    "        contourStr = 0.88; contourDirAmt = 1.0; bevelShadowStr = 0.036;\n"
    "        glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;\n"
    "      } else if (is_inverting && ad_slotted) {\n"
    "        float darkMix = val * solidFade;\n"
    "        fogT = 0.0;\n"
    "        darkMixSaved = darkMix;\n"
    "        float extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);\n"
    "        float lightPow = pow(extra, 1.35);\n"
    "        float lightBaseDens = mix(0.525, 1.0, lightPow);\n"
    "        float darkDens = baseDens;\n"
    "        float darkExtra = clamp((darkDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);\n"
    "        regExtra = mix(extra, darkExtra, darkMix);\n"
    "        float darkPow = pow(darkExtra, 1.00);\n"
    "        float darkCPow = pow(darkExtra, 1.05);\n"
    "        float darkBump = 3.5 * smoothstep(0.0, 0.16, darkExtra) * (1.0 - smoothstep(0.22, 0.38, darkExtra));\n"
    "        vec3 lightEm = mix(vec3(253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0), col.rgb, extra) * lightBaseDens;\n"
    "        vec3 darkEm = mix(vec3((34.0 + darkBump) / 255.0), vec3(32.0 / 255.0), pow(darkExtra, 1.5));\n"
    "        float lightLift = mix(0.04, 0.14, smoothstep(0.0, 0.16, extra)) * (1.0 - smoothstep(0.40, 0.95, extra));\n"
    "        emission = mix(lightEm, darkEm, darkMix);\n"
    "        transmittance = mix(1.0 - lightBaseDens, mix(0.59, 0.0, darkPow), darkMix);\n"
    "        lift = mix(lightLift, mix(0.55, 0.0, darkExtra), darkMix);\n"
    "        chromaGain = mix(mix(1.00, 0.0, lightPow), mix(1.05, 0.0, darkCPow), darkMix);\n"
    "        contourStr = mix(0.43, 0.88, darkMix);\n"
    "        contourDirAmt = mix(0.77, 1.0, darkMix);\n"
    "        bevelShadowStr = 0.036;\n"
    "        glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;\n"
    "      } else {\n"
    "        float denseT = val * solidFade;\n"
    "        fogT = denseT * 0.60;\n"
    "        darkMixSaved = 0.0;\n"
    "        float extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);\n"
    "        regExtra = extra;\n"
    "        float lightPow = pow(extra, 1.35);\n"
    "        float lightBaseDens = mix(0.525, 1.0, lightPow);\n"
    "        float lightDens = mix(lightBaseDens, max(lightBaseDens, 0.74), denseT);\n"
    "        float lightLift = mix(0.04, 0.14, smoothstep(0.0, 0.16, extra)) * (1.0 - smoothstep(0.40, 0.95, extra));\n"
    "        emission = mix(vec3(253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0), col.rgb, extra) * lightDens;\n"
    "        transmittance = 1.0 - lightDens;\n"
    "        lift = lightLift * (1.0 - 0.5 * denseT);\n"
    "        chromaGain = mix(mix(1.00, 0.0, lightPow), 0.55, denseT);\n"
    "        contourStr = 0.43;\n"
    "        contourDirAmt = 0.77;\n"
    "        bevelShadowStr = 0.036;\n"
    "        glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;\n"
    "      }\n"
    "    } else if (is_dark) {\n"
    "      float darkDens = mix(0.404, col.a, smoothstep(0.405, 0.46, col.a));\n"
    "      float extra = clamp((darkDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);\n"
    "      regExtra = extra;\n"
    "      float darkPow = pow(extra, 1.00);\n"
    "      float darkCPow = pow(extra, 1.05);\n"
    "      float darkBump = 3.5 * smoothstep(0.0, 0.16, extra) * (1.0 - smoothstep(0.22, 0.38, extra));\n"
    "      emission = mix(vec3((34.0 + darkBump) / 255.0), col.rgb, pow(extra, 1.5));\n"
    "      transmittance = mix(0.59, 0.0, darkPow);\n"
    "      lift = mix(0.55, 0.0, extra);\n"
    "      chromaGain = mix(1.05, 0.0, darkCPow);\n"
    "      contourStr = 0.88; contourDirAmt = 1.0; bevelShadowStr = 0.036;\n"
    "      glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;\n"
    "    } else {\n"
    "      float baseDens = mix(0.404, col.a, smoothstep(0.405, 0.46, col.a));\n"
    "      float extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);\n"
    "      regExtra = extra;\n"
    "      float lightPow = pow(extra, 1.35);\n"
    "      float lightDens = mix(0.525, 1.0, lightPow);\n"
    "      emission = mix(vec3(253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0), col.rgb, extra) * lightDens;\n"
    "      transmittance = 1.0 - lightDens;\n"
    "      lift = mix(0.04, 0.14, smoothstep(0.0, 0.16, extra)) * (1.0 - smoothstep(0.40, 0.95, extra));\n"
    "      chromaGain = mix(1.00, 0.0, lightPow);\n"
    "      contourStr = 0.43; contourDirAmt = 0.77; bevelShadowStr = 0.036;\n"
    "      glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;\n"
    "    }\n"
    "    if (regMix > 0.001 && fogT > 0.001) {\n"
    "      vec2 fc = sampleBase + disp;\n"
    "      float rD = mix(3.2, 4.2, fogT);\n"
    "      vec3 s1 = backdrop(fc + vec2( rD,  rD));\n"
    "      vec3 s2 = backdrop(fc + vec2(-rD,  rD));\n"
    "      vec3 s3 = backdrop(fc + vec2( rD, -rD));\n"
    "      vec3 s4 = backdrop(fc + vec2(-rD, -rD));\n"
    "      vec3 lowC = (refractColor * 2.0 + s1 + s2 + s3 + s4) * (1.0 / 6.0);\n"
    "      float interior = (bevel > 0.001) ? smoothstep(0.30 * bevel, 0.85 * bevel, inward) : 1.0;\n"
    "      float dampW = interior * (fogT * 0.72) * regMix;\n"
    "      refractColor = mix(refractColor, lowC, dampW);\n"
    "    }\n"
    "    if (regMix > 0.0 && regMix < 1.0) {\n"
    "      emission = mix(vec3(0.1255, 0.1255, 0.1255), emission, regMix);\n"
    "      transmittance = mix(0.95, transmittance, regMix);\n"
    "      lift = mix(0.0, lift, regMix);\n"
    "      chromaGain = mix(1.06, chromaGain, regMix);\n"
    "      contourStr = mix(0.0, contourStr, regMix);\n"
    "      contourDirAmt = mix(0.77, contourDirAmt, regMix);\n"
    "      bevelShadowStr = mix(0.0, bevelShadowStr, regMix);\n"
    "      glintLum = mix(1.35, glintLum, regMix);\n"
    "      glintFaceGain = mix(0.25, glintFaceGain, regMix);\n"
    "      glintVib = mix(1.5, glintVib, regMix);\n"
    "    }\n"
    "    vec3 rawRefractColor = refractColor;\n"
    "    vec3 extRimEnv = refractColor;\n"
    "    float extRimValid = 0.0;\n"
    "    float extBlurT = 0.0;\n"
    "    float extDensFade = 1.0 - smoothstep(0.35, 0.85, regExtra);\n"
    "    float extRadLen = length(extSpineVec);\n"
    "    vec2 extRadDir = extRadLen > 0.001 ? extSpineVec / extRadLen : vec2(0.0, 1.0);\n"
    "    if (regMix > 0.001 && solidFade > 0.001 && extDensFade > 0.001 && colChroma < 0.16 && inward < 76.0) {\n"
    "      float extBlur = max(v_p.w, 0.0);\n"
    "      float extRefrSigned = min(v_pad.y, v_pad.y * (1.0 + abs(v_pad.z)));\n"
    "      float extRefrGate = smoothstep(-1.0, 0.0, v_pad.y);\n"
    "      float extMaxReach = max(3.0 * extBlur + extRefrSigned - 2.0, 0.0) * extRefrGate;\n"
    "      if (extMaxReach > 1.0) {\n"
    "        extBlurT = smoothstep(2.0, 10.0, extBlur);\n"
    "        float extBaseValid = smoothstep(1.0, 4.0, extMaxReach) * extDensFade * extRefrGate;\n"
    "        float extTintGate = 1.0 - smoothstep(0.08, 0.16, colChroma);\n"
    "        float diffTail = exp(-max(inward - 2.0, 0.0) / 30.0) * (1.0 - smoothstep(52.0, 76.0, inward));\n"
    "        float radCenterGate = smoothstep(0.18, 0.55, extRadLen / max(halfMinor, 1.0));\n"
    "        float wideGate = smoothstep(4.0, 10.0, extBlur) * smoothstep(24.0, 48.0, halfMinor) * diffTail * radCenterGate;\n"
    "        if (wideGate > 0.001) {\n"
    "          vec2 rDir = extRadDir;\n"
    "          vec2 tDir = vec2(-rDir.y, rDir.x);\n"
    "          float dOutNear = inward + min(mix(10.0, 22.0, extBlurT), extMaxReach * 0.60);\n"
    "          float dOutFar  = inward + min(mix(18.0, 40.0, extBlurT), extMaxReach * 0.88);\n"
    "          float spread   = min(14.0 + 0.36 * inward, extMaxReach * 0.45);\n"
    "          float dBack    = min(mix(10.0, 22.0, extBlurT), extMaxReach * 0.45);\n"
    "          vec3 wNear = backdrop(p + rDir * dOutNear);\n"
    "          vec3 wFarL = backdrop(p + rDir * dOutFar - tDir * spread);\n"
    "          vec3 wFarR = backdrop(p + rDir * dOutFar + tDir * spread);\n"
    "          vec3 wBack = backdrop(p - rDir * dBack);\n"
    "          vec3 wideAmb = wNear * 0.24 + (wFarL + wFarR) * 0.32 + wBack * 0.12;\n"
    "          float ambDelta = smoothstep(0.008, 0.052, length(wideAmb - refractColor));\n"
    "          float ambY = luma(wideAmb);\n"
    "          vec3 ambCh = wideAmb - vec3(ambY);\n"
    "          float ambChLen = length(ambCh);\n"
    "          float refY = luma(refractColor);\n"
    "          float refChLen = length(refractColor - vec3(refY));\n"
    "          float neutralRefGate = 1.0 - smoothstep(0.06, 0.16, refChLen);\n"
    "          float regDarkAmb = is_dark ? (1.0 - brightTSaved) : darkMixSaved;\n"
    "          float lightHeadroom = min(refY + 0.036 * diffTail * smoothstep(0.01, 0.08, ambChLen) * neutralRefGate, mix(0.995, 0.945, smoothstep(0.015, 0.08, ambChLen)));\n"
    "          float lightAmbY = clamp(lightHeadroom, 0.0, 0.995);\n"
    "          vec3 lightAmbD = ambCh * mix(1.00, 1.48, diffTail * neutralRefGate);\n"
    "          float sLA = 1.0;\n"
    "          if (lightAmbD.r > 0.0001) sLA = min(sLA, (1.0 - lightAmbY) / lightAmbD.r); else if (lightAmbD.r < -0.0001) sLA = min(sLA, lightAmbY / (-lightAmbD.r));\n"
    "          if (lightAmbD.g > 0.0001) sLA = min(sLA, (1.0 - lightAmbY) / lightAmbD.g); else if (lightAmbD.g < -0.0001) sLA = min(sLA, lightAmbY / (-lightAmbD.g));\n"
    "          if (lightAmbD.b > 0.0001) sLA = min(sLA, (1.0 - lightAmbY) / lightAmbD.b); else if (lightAmbD.b < -0.0001) sLA = min(sLA, lightAmbY / (-lightAmbD.b));\n"
    "          vec3 lightAmbTarget = clamp(vec3(lightAmbY) + lightAmbD * clamp(sLA, 0.0, 1.0), 0.0, 1.0);\n"
    "          float darkAmbY = clamp(mix(refY, ambY, 0.65) + 0.024 * diffTail * smoothstep(0.01, 0.08, ambChLen), 0.0, 0.995);\n"
    "          vec3 darkAmbD = ambCh * mix(0.90, 1.12, diffTail);\n"
    "          float sDA = 1.0;\n"
    "          if (darkAmbD.r > 0.0001) sDA = min(sDA, (1.0 - darkAmbY) / darkAmbD.r); else if (darkAmbD.r < -0.0001) sDA = min(sDA, darkAmbY / (-darkAmbD.r));\n"
    "          if (darkAmbD.g > 0.0001) sDA = min(sDA, (1.0 - darkAmbY) / darkAmbD.g); else if (darkAmbD.g < -0.0001) sDA = min(sDA, darkAmbY / (-darkAmbD.g));\n"
    "          if (darkAmbD.b > 0.0001) sDA = min(sDA, (1.0 - darkAmbY) / darkAmbD.b); else if (darkAmbD.b < -0.0001) sDA = min(sDA, darkAmbY / (-darkAmbD.b));\n"
    "          vec3 darkAmbTarget = clamp(vec3(darkAmbY) + darkAmbD * clamp(sDA, 0.0, 1.0), 0.0, 1.0);\n"
    "          vec3 ambTarget = mix(lightAmbTarget, darkAmbTarget, regDarkAmb);\n"
    "          float ambStr = mix(0.48, 0.30, regDarkAmb) * neutralRefGate;\n"
    "          float ambW = ambStr * wideGate * extBaseValid * extTintGate * solidFade * regMix * ambDelta * bgA;\n"
    "          refractColor = mix(refractColor, ambTarget, ambW);\n"
    "        }\n"
    "        if (need_grad && inward < 1.3) {\n"
    "          vec2 rimDirRaw = mix(surfaceNormal, extRadDir, 0.36 * extBlurT);\n"
    "          float rimDirLen = length(rimDirRaw);\n"
    "          vec2 rimDir = rimDirLen > 0.001 ? rimDirRaw / rimDirLen : surfaceNormal;\n"
    "          vec2 pEdge = p + surfaceNormal * inward;\n"
    "          float dRimNear = min(mix(6.5, 18.0, extBlurT), extMaxReach);\n"
    "          float dRimFar  = min(mix(10.0, 38.0, extBlurT), extMaxReach);\n"
    "          vec3 rNear = backdrop(pEdge + rimDir * dRimNear);\n"
    "          vec3 rFar  = backdrop(pEdge + rimDir * dRimFar);\n"
    "          extRimEnv = mix(rNear, rFar, mix(0.42, 0.72, extBlurT));\n"
    "          extRimValid = extBaseValid * shortening * bgA;\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "    float tintDarkEnv = (1.0 - smoothstep(0.18, 0.55, luma(refractColor))) * bgA;\n"
    "    float regDarkContour = tintDarkEnv * max(is_dark ? 1.0 : darkMixSaved, smoothstep(0.08, 0.16, colChroma));\n"
    "    float regExtContour = mix(0.34, 0.85, regDarkContour) * solidFade;\n"
    "    contourStr = mix(contourStr, regExtContour, regMix);\n"
    "    float Y = luma(refractColor);\n"
    "    float regDarkOpt = is_dark ? 1.0 : darkMixSaved;\n"
    "    float transLum = clamp(Y * (1.0 + lift * (1.0 - Y)), 0.0, 1.0);\n"
    "    float Lt = clamp(transLum * transmittance, 0.0, 1.0);\n"
    "    // Symmetric monotonic p=4 gentle-knee for non-adaptive Regular overlays (extra > 0.09, e.g. 0x80 Menu/Alert, 0xCC Sheet/Drawer):\n"
    "    // - Dark overlays (regDarkOpt=1): caps Lt at Lcap=0.295*(1-regExtra) (0x80 Lcap=0.247 -> pure white ~99/255, gray97 ~89/255 vs native 86) while softer chroma knee preserves vivid iOS 27.0 color bleed.\n"
    "    // - Light overlays (regDarkOpt=0): floors darkness D=max(transmittance-Lt,0) at Dcap=0.205 -> pure black ~202/255 with continuous grayscale translucency.\n"
    "    // Branchless C1 blend: strictly monotonic in Y and col.a, zero change to 0x67 controls (at frost=0, normal contrast) or adaptive glass.\n"
    "    float overlayKnee = smoothstep(0.09, 0.16, regExtra) * regMix * (is_adaptive ? 0.0 : 1.0);\n"
    "    float darkKneeW = overlayKnee * regDarkOpt;\n"
    "    float baseLum = Lt;\n"
    "    float kneeScale = 1.0;\n"
    "    if (overlayKnee > 0.0) {\n"
    "      float lightKneeW = overlayKnee * (1.0 - regDarkOpt) * bgA;\n"
    "      float kt = transLum * 2.0;\n"
    "      float kt2 = kt * kt;\n"
    "      float kDenom = 1.0 + kt2 * kt2;\n"
    "      float kInv = pow(kDenom, -0.25);\n"
    "      float Lc = Lt * kInv;\n"
    "      float D = max(transmittance - Lt, 0.0);\n"
    "      float dt = D / 0.205;\n"
    "      float dt2 = dt * dt;\n"
    "      float dInv = pow(1.0 + dt2 * dt2, -0.25);\n"
    "      float Dc = D * dInv;\n"
    "      baseLum = Lt + (Lc - Lt) * darkKneeW + (max(transmittance - Dc, 0.0) - Lt) * lightKneeW;\n"
    "      float darkKS = pow(kDenom, -0.075);\n"
    "      kneeScale = 1.0 + (darkKS - 1.0) * darkKneeW + (dInv - 1.0) * lightKneeW;\n"
    "    }\n"
    "    vec3 chromaVec = (refractColor - vec3(Y)) * (chromaGain * abs(v_p.z) * kneeScale);\n"
    "    if (darkAdGlareW > 0.001) {\n"
    "      if (baseLum > 0.18) {\n"
    "        float over = baseLum - 0.18;\n"
    "        float capped = 0.18 + 0.115 * (over / (over + 0.115));\n"
    "        float newLum = mix(baseLum, capped, darkAdGlareW);\n"
    "        chromaVec *= (newLum / max(baseLum, 0.0001));\n"
    "        baseLum = newLum;\n"
    "      }\n"
    "      vec3 testRaw = emission + vec3(baseLum) + chromaVec;\n"
    "      float peak = max(testRaw.r, max(testRaw.g, testRaw.b));\n"
    "      if (peak > 0.44) {\n"
    "        float lum0 = luma(emission) + baseLum;\n"
    "        float s = clamp((0.44 - lum0) / max(peak - lum0, 0.0001), 0.0, 1.0);\n"
    "        chromaVec *= mix(1.0, s, darkAdGlareW);\n"
    "      }\n"
    "    }\n"
    "    vec3 transmittedColor = vec3(baseLum) + chromaVec;\n"
    "    vec3 rawBase = emission + transmittedColor;\n"
    "    // Exact Wave 3 legacy mapping for zero-veil lenses (col.a == 0); channel-clamped saturation for Clear glass\n"
    "    float maxC = max(rawBase.r, max(rawBase.g, rawBase.b));\n"
    "    vec3 legacyBase = rawBase;\n"
    "    if (maxC > 1.0) {\n"
    "      float lumL = clamp(luma(emission) + baseLum, 0.0, 0.999);\n"
    "      float sL = clamp((1.0 - lumL) / max(maxC - lumL, 0.0001), 0.0, 1.0);\n"
    "      legacyBase = vec3(lumL) + (rawBase - vec3(lumL)) * sL;\n"
    "    }\n"
    "    legacyBase = clamp(legacyBase, 0.0, 1.0);\n"
    "    float clearClampW = smoothstep(0.005, 0.102, col.a);\n"
    "    vec3 baseColor = mix(legacyBase, clamp(rawBase, vec3(0.0), vec3(1.0)), clearClampW);\n"
    "    if (regMix > 0.001 && (maxC > 1.0 || min(rawBase.r, min(rawBase.g, rawBase.b)) < 0.0)) {\n"
    "      float lumR = clamp(luma(emission) + baseLum, 0.001, 0.999);\n"
    "      vec3 dC = rawBase - vec3(lumR);\n"
    "      float s = 1.0;\n"
    "      if (dC.r > 0.0001) s = min(s, (1.0 - lumR) / dC.r);\n"
    "      else if (dC.r < -0.0001) s = min(s, lumR / (-dC.r));\n"
    "      if (dC.g > 0.0001) s = min(s, (1.0 - lumR) / dC.g);\n"
    "      else if (dC.g < -0.0001) s = min(s, lumR / (-dC.g));\n"
    "      if (dC.b > 0.0001) s = min(s, (1.0 - lumR) / dC.b);\n"
    "      else if (dC.b < -0.0001) s = min(s, lumR / (-dC.b));\n"
    "      vec3 regProjected = clamp(vec3(lumR) + dC * clamp(s, 0.0, 1.0), 0.0, 1.0);\n"
    "      float projMix = mix(0.25, mix(0.08, 0.35, regDarkOpt), smoothstep(0.08, 0.16, regExtra));\n"
    "      vec3 regMapped = mix(clamp(rawBase, 0.0, 1.0), regProjected, projMix);\n"
    "      baseColor = mix(baseColor, regMapped, regMix);\n"
    "    }\n"
    "    float holeTrans = is_dark ? min(transmittance, mix(0.295, 0.247, darkKneeW)) : transmittance;\n"
    "    float ga = (u_through > 0.5) ? (1.0 - (1.0 - bgA) * clamp(holeTrans, 0.0, 1.0)) : 1.0;\n"
    "    // Honor explicit chromatic tints (non-neutral) if a caller requests colored liquid glass\n"
    "    bool isTailBubble = (v_pad.w < -0.5);\n"
    "    float prominentT = smoothstep(0.81, 0.85, col.a);\n"
    "    if (colChroma > 0.08 && col.a > 0.001) {\n"
    "      float tintW = col.a <= 0.40\n"
    "        ? col.a * 1.15\n"
    "        : mix(0.46, 0.98, smoothstep(0.40, 0.58, col.a));\n"
    "      vec3 prominentBase = mix(baseColor, col.rgb, tintW);\n"
    "      float prominentGa = mix(ga, 1.0, tintW);\n"
    "      if (isTailBubble && prominentT < 0.999) {\n"
    "        float tClear = 1.0 - smoothstep(0.54, 0.60, col.a);\n"
    "        vec3 refChroma = refractColor - vec3(Y);\n"
    "        vec3 clearGlass = clamp(col.rgb * (0.635 + 0.375 * clamp(Y, 0.0, 1.0)) + refChroma * 0.24, vec3(0.0), vec3(1.0));\n"
    "        float regTintW = (col.a <= 0.65)\n"
    "          ? clamp(col.a * (0.67 / 0.65), 0.0, 0.67)\n"
    "          : mix(0.67, 0.99, clamp((col.a - 0.65) / 0.15, 0.0, 1.0));\n"
    "        vec3 darkFrost = vec3(34.0 / 255.0) + refractColor * 0.59;\n"
    "        vec3 lightFrost = vec3(253.0 / 255.0) * 0.525 + refractColor * 0.475;\n"
    "        vec3 frostedBase = mix(darkFrost, lightFrost, smoothstep(0.20, 0.65, Y));\n"
    "        vec3 regGlass = clamp(mix(frostedBase, col.rgb, regTintW) + refChroma * mix(0.14, 0.06, clamp((col.a - 0.65) / 0.15, 0.0, 1.0)), vec3(0.0), vec3(1.0));\n"
    "        vec3 glassColor = mix(regGlass, clearGlass, tClear);\n"
    "        float glassGa = mix(ga, 1.0, clamp(mix(regTintW, col.a * 1.40, tClear), 0.0, 1.0));\n"
    "        baseColor = mix(glassColor, prominentBase, prominentT);\n"
    "        ga = mix(glassGa, prominentGa, prominentT);\n"
    "      } else {\n"
    "        baseColor = prominentBase;\n"
    "        ga = prominentGa;\n"
    "      }\n"
    "    }\n"
    "    float spot = 0.0;\n"
    "    if (spot_raw > 0.5) {\n"
    "      float q = spot_raw - 1.0;\n"
    "      float qx = floor(q * 0.000244140625);\n"
    "      float qy = q - qx * 4096.0;\n"
    "      vec2 gp = v_rect.xy + vec2(qx * 0.5 - 256.0, qy * 0.5 - 256.0);\n"
    "      float gr = max(min(v_rect.z, v_rect.w) * 1.5, 64.0);\n"
    "      spot = 1.0 - smoothstep(gr * 0.1, gr, length(p - gp));\n"
    "      float spotGain = (isTailBubble && colChroma > 0.08 && prominentT < 0.999) ? 0.16 : 0.08;\n"
    "      baseColor = clamp(baseColor + vec3(spotGain * spot), 0.0, 1.0);\n"
    "    }\n"
    "    vec2 rn = vec2(0.0, 0.0);\n"
    "    float tangency = 0.0;\n"
    "    if (need_grad) {\n"
    "      vec2 la = u_glight;\n"
    "      rn = vec2(\n"
    "        surfaceNormal.x * la.x + surfaceNormal.y * la.y,\n"
    "        -surfaceNormal.x * la.y + surfaceNormal.y * la.x\n"
    "      );\n"
    "      tangency = abs(rn.x);\n"
    "    }\n"
    "    vec3 result = baseColor;\n"
    "    // (a) Inner bevel shadow (subtracts only transmittedColor; lightFacing = -rn.y)\n"
    "    if (bevelShadowStr >= 0.001 && inward < 23.0) {\n"
    "      float lightFacing = -rn.y;\n"
    "      float shadowShift = 6.0 * lightFacing;\n"
    "      float penumbra = 2.0 * shadowShift;\n"
    "      float bevelLeading = penumbra > 0.001 ? smoothstep(0.0, penumbra, inward) : 1.0;\n"
    "      float bevelFalloff = 1.0 - smoothstep(0.0, 16.0, inward - shadowShift);\n"
    "      float wrappedFacing = smoothstep(0.0, 1.0, lightFacing * 0.5 + 0.5);\n"
    "      float bevelDir = mix(1.0, wrappedFacing, 0.5);\n"
    "      float bevelShadow = clamp(bevelLeading * bevelFalloff * bevelDir * bevelShadowStr, 0.0, 1.0);\n"
    "      result = max(result - transmittedColor * bevelShadow, vec3(0.0));\n"
    "    }\n"
    "    // (b) Glint (clear glass top/bottom specular rim + unified bevel wall for Glass::clear)\n"
    "    float clearVeilC = smoothstep(0.005, 0.102, col.a);\n"
    "    if (v_c2.x > 0.01 && inward < 6.0 && regMix < 0.999) {\n"
    "      float glintProfile = mix(\n"
    "                         clamp(1.0 - inward / 1.2, 0.0, 1.0) + 0.21 * clamp(1.0 - inward / 4.8, 0.0, 1.0),\n"
    "                         clamp(1.0 - inward / 1.35, 0.0, 1.0) + 0.24 * clamp(1.0 - inward / 5.5, 0.0, 1.0),\n"
    "                         clearVeilC);\n"
    "      float dirLobe = pow(max(1.0 - tangency, 0.0), mix(0.85, 1.35, clearVeilC));\n"
    "      float lobe = mix(mix(0.30, 0.08, clearVeilC), 1.0, dirLobe);\n"
    "#if MB_HAS_DROPLET\n"
    "      float tabRimAmt = droplet * (isRoleTab ? clamp((abs(v_pad.z) - 0.04) / 0.12, 0.0, 1.0) : 0.0);\n"
    "      float glintGain = max(0.58 * clearVeilC, 0.44 * tabRimAmt);\n"
    "#else\n"
    "      float glintGain = 0.58 * clearVeilC;\n"
    "#endif\n"
    "      float glint = clamp(v_c2.x * glintGain * lobe * glintProfile + spot * 0.08 * glintProfile, 0.0, 1.0) * (1.0 - regMix);\n"
    "      float resLum = luma(result);\n"
    "      vec3 glintTarget = vec3(glintLum) + result * glintFaceGain + (result - vec3(resLum)) * glintVib;\n"
    "      result = clamp(mix(result, glintTarget, glint), 0.0, 1.0);\n"
    "      ga = mix(ga, 1.0, glint);\n"
    "    }\n"
    "    float clrWallW = clearVeilC * (1.0 - regMix);\n"
    "    if (clrWallW > 0.001 && inward < 4.0) {\n"
    "      float clrAcross = pow(max(1.0 - rn.y * rn.y, 0.0), 1.8);\n"
    "      float clrInvS = 1.0 / max(u_scale, 1.0);\n"
    "      float clrW0 = mix(max(0.20, 0.50 * clrInvS), max(0.28, 0.75 * clrInvS), clrAcross);\n"
    "      float clrL  = mix(0.06, 0.12, clrAcross);\n"
    "      float clrCov = mb_bevel_cov(sd_px, u_scale, clrW0, clrL);\n"
    "      float clrHair = clamp(clrCov / max(materialAlpha, 0.001), 0.0, 1.0) * clrAcross * clrWallW;\n"
    "      if (clrHair > 0.001) {\n"
    "        vec3 clrEnv = backdrop(p + surfaceNormal * 1.2);\n"
    "        float clrBrightGate = smoothstep(0.55, 0.90, luma(clrEnv)) * 0.55;\n"
    "        vec3 clrWall = pow(max(clrEnv, vec3(1e-6)), vec3(1.75)) * 0.695;\n"
    "        result = mix(result, clrWall, clrHair * clrBrightGate);\n"
    "      }\n"
    "    }\n"
    "    if (regMix > 0.001) {\n"
    "      float regDark = is_dark ? 1.0 : darkMixSaved;\n"
    "      float regDarkRim = regDark * tintDarkEnv;\n"
    "      float tintChroma = smoothstep(0.08, 0.16, colChroma);\n"
    "      if (v_c2.x > 0.01 && inward < 12.0 && solidFade > 0.001) {\n"
    "        float along = -rn.y;\n"
    "        float lit = max(along, 0.0);\n"
    "        float opp = max(-along, 0.0);\n"
    "        float lit2 = lit * lit;\n"
    "        float opp2 = opp * opp;\n"
    "        float diagPos = max(rn.x * rn.y, 0.0) * 2.0;\n"
    "        float diagNeg = max(-rn.x * rn.y, 0.0) * 2.0;\n"
    "        float regLobe = 1.0 * (lit2 * lit2) + mix(0.96, 0.94, regDark) * (opp2 * opp2) + mix(0.22, 0.30, regDark) * (diagPos * diagPos) + mix(0.18, 0.24, regDark) * (diagNeg * diagNeg) + 0.06 * regDark;\n"
    "        float regCore = exp(-max(0.0, inward - 0.15) / 0.55);\n"
    "        float regTailLight = exp(-inward / 2.2);\n"
    "        float regTailDark  = exp(-inward / 3.8);\n"
    "        float regTail = mix(regTailLight, regTailDark, regDark);\n"
    "        float resY = luma(result);\n"
    "        float regEaseLight = 1.0 / max(1.0 - 0.75 * resY, 0.25);\n"
    "        float regEase = mix(regEaseLight, pow(max(1.0 - resY, 0.0), 0.25), regDarkRim);\n"
    "        float regRimGain = 1.0 * clamp(v_c2.x / 0.6, 0.0, 1.5);\n"
    "        float regCoreW = mix(0.21, 0.24, regDark) * (1.0 - tintChroma);\n"
    "        float regTailW = mix(0.030, 0.055, regDark) * (1.0 - tintChroma);\n"
    "        float lipY = resY;\n"
    "        if (inward < 3.0 && regDarkRim < 0.999 && tintChroma < 0.999) {\n"
    "          vec2 tang = vec2(-surfaceNormal.y, surfaceNormal.x) * 3.0;\n"
    "          vec3 lt1 = backdrop(sampleBase + disp + tang);\n"
    "          vec3 lt2 = backdrop(sampleBase + disp - tang);\n"
    "          float avgBgY = (Y + luma(lt1) + luma(lt2)) * (1.0 / 3.0);\n"
    "          lipY = clamp(luma(emission) + clamp(avgBgY * (1.0 + lift * (1.0 - avgBgY)) * transmittance, 0.0, 1.0), 0.0, 1.0);\n"
    "        }\n"
    "        float brightLip = smoothstep(0.77, 0.92, lipY) * (1.0 - regDarkRim) * (1.0 - tintChroma);\n"
    "        float lipProfile = exp(-max(0.0, inward - 0.70) / 0.55);\n"
    "        float tailShort = (v_pad.w < -0.5) ? shortening : 1.0;\n"
    "        float regRim = (regRimGain * regLobe * (regEase * (regCoreW * regCore + regTailW * regTail) + 0.72 * brightLip * lipProfile) + spot * 0.10 * regCore) * solidFade * regMix * tailShort;\n"
    "        float regDarkEff = is_dark ? (1.0 - brightTSaved) : darkMixSaved;\n"
    "        float extRimCoreMask = 1.0 - smoothstep(0.55, 0.95, inward);\n"
    "        vec3 rimSrc = mix(refractColor, extRimEnv, extRimValid * extRimCoreMask * (1.0 - tintChroma));\n"
    "        float rimSrcY = luma(rimSrc);\n"
    "        vec3 rimSrcChroma = rimSrc - vec3(rimSrcY);\n"
    "        float rimPeak = max(0.0, max(rimSrcChroma.r, max(rimSrcChroma.g, rimSrcChroma.b)));\n"
    "        float extRimW = extRimValid * extRimCoreMask * (1.0 - tintChroma);\n"
    "        vec3 rimTarget = clamp(vec3(1.0 - rimPeak * 0.25 * extRimW) + rimSrcChroma * mix(1.0, mix(1.12, 1.40, regDarkEff), extRimW), 0.0, 1.0);\n"
    "        vec3 neutralRimRes = mix(result, rimTarget, clamp(regRim, 0.0, 1.0));\n"
    "        float gaRim = mix(ga, 1.0, clamp(regRim, 0.0, 1.0));\n"
    "        if (extRimValid > 0.001 && inward < 1.2 && tintChroma < 0.999) {\n"
    "          float extRimGate = smoothstep(0.0, 0.6, v_c2.x);\n"
    "          float extDiff = smoothstep(0.02, 0.18, length(extRimEnv - rawRefractColor));\n"
    "          float extLip = exp(-inward / 0.28) * (1.0 - smoothstep(0.65, 1.05, inward));\n"
    "          float extDir = mix(0.62, 1.0, min(abs(rn.y) * 1.15, 1.0));\n"
    "          float extY = luma(extRimEnv);\n"
    "          vec3 extCh = extRimEnv - vec3(extY);\n"
    "          float lightLum = clamp(mix(0.985, extY, mix(0.24, 0.14, extBlurT)), 0.84, 0.985);\n"
    "          vec3 lightD = extCh * mix(0.95, 0.55, extBlurT);\n"
    "          float sL = 1.0;\n"
    "          if (lightD.r > 0.0001) sL = min(sL, (1.0 - lightLum) / lightD.r); else if (lightD.r < -0.0001) sL = min(sL, lightLum / (-lightD.r));\n"
    "          if (lightD.g > 0.0001) sL = min(sL, (1.0 - lightLum) / lightD.g); else if (lightD.g < -0.0001) sL = min(sL, lightLum / (-lightD.g));\n"
    "          if (lightD.b > 0.0001) sL = min(sL, (1.0 - lightLum) / lightD.b); else if (lightD.b < -0.0001) sL = min(sL, lightLum / (-lightD.b));\n"
    "          vec3 extReflLight = clamp(vec3(lightLum) + lightD * clamp(sL, 0.0, 1.0), 0.0, 1.0);\n"
    "          float darkLum = clamp(extY * 1.28 + 0.16, 0.0, 0.90);\n"
    "          vec3 darkD = extCh * mix(2.15, 2.75, extBlurT);\n"
    "          float sD = 1.0;\n"
    "          if (darkD.r > 0.0001) sD = min(sD, (1.0 - darkLum) / darkD.r); else if (darkD.r < -0.0001) sD = min(sD, darkLum / (-darkD.r));\n"
    "          if (darkD.g > 0.0001) sD = min(sD, (1.0 - darkLum) / darkD.g); else if (darkD.g < -0.0001) sD = min(sD, darkLum / (-darkD.g));\n"
    "          if (darkD.b > 0.0001) sD = min(sD, (1.0 - darkLum) / darkD.b); else if (darkD.b < -0.0001) sD = min(sD, darkLum / (-darkD.b));\n"
    "          vec3 extReflDark = clamp(vec3(darkLum) + darkD * clamp(sD, 0.0, 1.0), 0.0, 1.0);\n"
    "          vec3 extRefl = mix(extReflLight, extReflDark, regDarkEff);\n"
    "          float extMixW = clamp(mix(mix(0.65, 0.52, extBlurT), mix(0.88, 0.86, extBlurT), regDarkEff) * extRimGate * extDir * extLip * extDiff * extRimValid * solidFade * regMix * (1.0 - tintChroma), 0.0, 0.90);\n"
    "          neutralRimRes = mix(neutralRimRes, extRefl, extMixW);\n"
    "          gaRim = mix(gaRim, 1.0, extMixW);\n"
    "        }\n"
    "        if (tintChroma > 0.001) {\n"
    "          float stainedT = isTailBubble ? (1.0 - smoothstep(0.81, 0.85, col.a)) : 0.0;\n"
    "          float lightEnv = smoothstep(0.45, 0.85, Y) * stainedT;\n"
    "          float tintCore = exp(-inward / 0.80);\n"
    "          float tintTail = exp(-inward / 3.2);\n"
    "          float lightRimMask = mix(1.0, smoothstep(0.38, 0.65, inward) * 0.40, lightEnv);\n"
    "          float tintRimAmt = clamp(regRimGain * regLobe * (0.95 * tintCore + 0.12 * tintTail) * solidFade * regMix * tailShort * lightRimMask, 0.0, 1.0);\n"
    "          vec3 rLin = pow(max(result, vec3(0.0)), vec3(2.2));\n"
    "          float brightTint = smoothstep(0.40, 0.70, resY);\n"
    "          vec3 tintLit = pow(clamp(rLin * (1.0 + mix(1.05, 0.65, brightTint) * tintRimAmt) + vec3(mix(0.007, 0.002, brightTint) * tintRimAmt), vec3(0.0), vec3(1.0)), vec3(1.0 / 2.2));\n"
    "          if (stainedT > 0.001) {\n"
    "            float tReg = smoothstep(0.54, 0.62, col.a);\n"
    "            float outerDarkW = (1.0 - smoothstep(0.28, 0.58, inward)) * lightEnv * solidFade * regMix;\n"
    "            tintLit *= mix(1.0, 0.86, outerDarkW);\n"
    "            float tintPeak = smoothstep(0.38, 0.62, inward) * exp(-max(0.0, inward - 0.65) / 0.55);\n"
    "            float tintEdge = exp(-inward / 0.55);\n"
    "            float rimProfile = mix(tintEdge, tintPeak, lightEnv);\n"
    "            float rimStrength = mix(1.0, 0.82, lightEnv);\n"
    "            float rimAmt = clamp(regRimGain * (regLobe * 0.68 + 0.10) * rimProfile * rimStrength * solidFade * regMix * stainedT * tailShort, 0.0, 0.68);\n"
    "            vec3 specCol = clamp(col.rgb * mix(1.65, 1.45, tReg) + vec3(mix(0.24, 0.12, tReg)), vec3(0.0), vec3(1.0));\n"
    "            tintLit = mix(tintLit, specCol, rimAmt);\n"
    "          }\n"
    "          result = mix(neutralRimRes, tintLit, tintChroma);\n"
    "          ga = mix(gaRim, mix(ga, 1.0, tintRimAmt), tintChroma);\n"
    "        } else {\n"
    "          result = neutralRimRes;\n"
    "          ga = gaRim;\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "#if MB_HAS_DROPLET\n"
    "    if (isModernDrop) {\n"
    "      float backdropLuma = clamp(Y, 0.0, 1.0);\n"
    "      float brightBg = smoothstep(0.35, 0.75, backdropLuma);\n"
    "      float liftGain = isRoleLoupe ? 0.020 : (isRoleTab ? 0.025 : (isRoleSeg ? 0.014 : 0.098));\n"
    "      vec3 dropRes = clamp(refractColor + vec3(liftGain * pressAmt * (1.0 - backdropLuma)), 0.0, 1.0);\n"
    "      float domeScale = clamp(v_rect.w / 38.4, 0.80, 1.35);\n"
    "      float sizeGate = smoothstep(28.0, 36.0, v_rect.w);\n"
    "      float roleVol = isRoleLoupe ? 0.0 : (isRoleSeg ? 0.65 : (isRoleTab ? mix(0.32, 0.30, brightBg) : 1.0));\n"
    "      float upperFace = smoothstep(-0.15, 0.85, -surfaceNormal.y);\n"
    "      float qTop = (inward - 8.5 * domeScale) / (6.2 * domeScale);\n"
    "      float topEnv = exp(-qTop * qTop) * upperFace * smoothstep(0.55, 1.80, inward);\n"
    "      dropRes *= (1.0 - mix(0.20, 0.082, brightBg) * roleVol * sizeGate * pressAmt * topEnv);\n"
    "      float sideArc = pow(max(abs(surfaceNormal.x), 0.0), 1.6);\n"
    "      float sideEnv = exp(-max(inward - 1.5, 0.0) / 4.2) * smoothstep(0.25, 1.20, inward);\n"
    "      dropRes *= (1.0 - mix(0.16, 0.065, brightBg) * (isRoleLoupe ? 0.0 : (isRoleSeg ? 0.55 : (isRoleTab ? mix(0.25, 0.28, brightBg) : 1.0))) * sizeGate * pressAmt * sideArc * sideEnv);\n"
    "      float lowerFace = smoothstep(0.10, 0.85, surfaceNormal.y);\n"
    "      float lowEnv = exp(-max(inward - 2.0, 0.0) / 5.5) * smoothstep(0.50, 1.60, inward);\n"
    "      dropRes = clamp(dropRes + vec3(mix(0.032, 0.025, brightBg) * lowerFace * lowEnv * (isRoleLoupe ? mix(0.65, 0.45, brightBg) : (isRoleSeg ? 0.45 : (isRoleTab ? mix(0.30, 0.60, brightBg) : 1.0))) * sizeGate * pressAmt), 0.0, 1.0);\n"
    "      // iOS 27 3D crystal dome volume for lifted tab lens (1.4..13.5pt bevel wall + lower caustic; flat center >= 18pt)\n"
    "      if (isRoleTab && tabRimS > 0.001 && pressAmt > 0.001 && inward < 14.0) {\n"
    "        float wallBand = smoothstep(1.4, 4.2, inward) * (1.0 - smoothstep(8.2, 13.5, inward));\n"
    "        float dirShade = mix(0.38, 1.0, smoothstep(-0.55, 0.75, -surfaceNormal.y) * 0.62 + 0.38 * abs(surfaceNormal.x));\n"
    "        dropRes *= (1.0 - mix(0.14, 0.036, brightBg) * wallBand * dirShade * pressAmt * tabRimS);\n"
    "        float botGlow = smoothstep(0.15, 0.90, surfaceNormal.y) * smoothstep(0.8, 2.6, inward) * (1.0 - smoothstep(5.0, 11.0, inward));\n"
    "        dropRes = clamp(dropRes + vec3(mix(0.044, 0.026, brightBg) * botGlow * pressAmt * tabRimS), 0.0, 1.0);\n"
    "      }\n"
    "      // Stage A: Razor-thin inner 3D crystal specular rim (0.9pt crisp white crescent)\n"
    "      bool isThinLens = isRoleTab || isRoleLoupe;\n"
    "      if (pressAmt > 0.001 && inward < 12.0) {\n"
    "        float litTop = max(-surfaceNormal.y, 0.0);\n"
    "        float litBot = max(surfaceNormal.y, 0.0);\n"
    "        float lobeFloor = isRoleTab ? mix(0.10, 0.28, tabRimS) : (isRoleLoupe ? 0.14 : 0.05);\n"
    "        float dirLobe = 0.96 * (litTop * litTop * litTop) + 1.00 * (litBot * litBot * litBot) + lobeFloor;\n"
    "        float rimStart = isRoleSw ? 0.60 : 0.45;\n"
    "        float rimPeak  = isRoleSw ? 0.95 : 0.75;\n"
    "        float rimRise = smoothstep(rimStart, rimPeak, inward);\n"
    "        float rimInset = max(inward - rimPeak, 0.0);\n"
    "        float rimEnv = rimRise * (0.90 * exp(-rimInset / 0.36) + 0.12 * exp(-rimInset / 1.15));\n"
    "        float tabRimBoost = isRoleTab ? mix(0.28, 0.52, tabRimS) : (isRoleLoupe ? 0.34 : 0.24);\n"
    "        float tabRimBright = isRoleTab ? mix(0.34, 0.58, tabRimS) : (isRoleLoupe ? 0.34 : 0.14);\n"
    "        float rimStr = mix(tabRimBoost, tabRimBright, brightBg) * dirLobe * rimEnv * pressAmt;\n"
    "        dropRes = mix(dropRes, vec3(1.0), clamp(rimStr, 0.0, 1.0));\n"
    "      }\n"
    "      // Stage B: Slim Apple-exact closed-form analytic 3D bevel wall (precision pearl-silver lip Y~214 on light)\n"
    "      float across = pow(max(1.0 - surfaceNormal.y * surfaceNormal.y, 0.0), 1.35);\n"
    "      float invS = 1.0 / max(u_scale, 1.0);\n"
    "      float hsWall = clamp(halfMinor / 19.2, 0.72, 1.25);\n"
    "      float w0_top = (isRoleSw ? 0.30 : (isThinLens ? mix(0.18, 0.20, brightBg) : 0.24)) * hsWall;\n"
    "      float w0_side = isThinLens ? max(0.24 * hsWall, 0.95 * invS) : max(0.52 * hsWall, 1.55 * invS);\n"
    "      float w0_eff = mix(w0_top, w0_side, across);\n"
    "      float L_eff  = (isThinLens ? mix(mix(0.08, 0.13, across), mix(0.10, 0.13, across), brightBg) : mix(0.12, 0.42, across)) * hsWall;\n"
    "      float wallCov = mb_bevel_cov(sd_px, u_scale, w0_eff, L_eff);\n"
    "      float wallRaw = clamp(wallCov / max(materialAlpha, 0.001), 0.0, 1.0);\n"
    "      float wallBlend = wallRaw * (isThinLens ? 0.82 : 0.94) * pressAmt;\n"
    "      if (wallBlend > 0.001) {\n"
    "        vec3 envBg = backdrop(p + surfaceNormal * 1.2);\n"
    "        float envY = luma(envBg);\n"
    "        float envChroma = max(envBg.r, max(envBg.g, envBg.b)) - min(envBg.r, min(envBg.g, envBg.b));\n"
    "        float brightEnv = smoothstep(0.35, 0.75, envY);\n"
    "        float satEnv = smoothstep(0.10, 0.35, envChroma);\n"
    "        float wallMix = isThinLens ? (wallRaw * mix(mix(0.62, 0.56, tabRimS), mix(0.92, 0.76, tabRimS), brightEnv) * pressAmt) : wallBlend;\n"
    "        float tabMulDark = mix(0.50, 0.62, tabRimS);\n"
    "        float tabMulBright = mix(mix(0.79, 0.72, across), mix(0.84, 0.79, across), tabRimS);\n"
    "        float neutralMul = isThinLens ? mix(tabMulDark, tabMulBright, brightEnv) : mix(0.26, mix(0.80, 0.72, across), brightEnv);\n"
    "        vec3 neutralTint = envBg * neutralMul;\n"
    "        vec3 satTint = pow(max(envBg, vec3(0.0001)), vec3(1.25)) * mix(0.72, 0.84, isRoleTab ? tabRimS : 0.0);\n"
    "        dropRes = mix(dropRes, mix(neutralTint, satTint, satEnv), wallMix);\n"
    "      }\n"
    "      // Stage C: Segmented prismatic edge dispersion AFTER Stage B\n"
    "      if (!isRoleLoupe && pressAmt > 0.001 && inward < 12.0 && abs(v_pad.z) > 0.005) {\n"
    "        float chromaGate = smoothstep(0.005, 0.04, abs(v_pad.z));\n"
    "        float pBand = smoothstep(0.45, 0.75, inward) * (1.0 - smoothstep(1.35, 2.20, inward)) * pressAmt * chromaGate * (1.0 - tabRimS);\n"
    "        float hw = smoothstep(0.35, 0.85, abs(surfaceNormal.x));\n"
    "        vec3 pDark = mix(vec3(-0.025, 0.015, 0.045), vec3(0.048, 0.012, -0.032), hw);\n"
    "        vec3 pLight = mix(vec3(-0.085, 0.0, 0.0), vec3(-0.015, -0.075, -0.135), hw);\n"
    "        vec3 pAdd = mix(pDark, pLight, brightBg);\n"
    "        dropRes = clamp(dropRes + pAdd * pBand, 0.0, 1.0);\n"
    "      }\n"
    "      result = mix(result, dropRes, droplet);\n"
    "    } else if (is_drop) {\n"
    "      float backdropLuma = clamp(Y, 0.0, 1.0);\n"
    "      float brightBg = smoothstep(0.35, 0.75, backdropLuma);\n"
    "      float liftGain = isRoleTab ? 0.025 : (isRoleSeg ? 0.008 : 0.101);\n"
    "      float lensLift = liftGain * pressAmt * (1.0 - backdropLuma) * (1.0 - dropHairline);\n"
    "      result = clamp(result + vec3(lensLift), 0.0, 1.0);\n"
    "      float domeScale = clamp(v_rect.w / 38.0, 0.85, 1.35);\n"
    "      float sizeGate = smoothstep(28.0, 36.0, v_rect.w);\n"
    "      float upperFace = smoothstep(0.0, 0.75, -surfaceNormal.y);\n"
    "      float qDome = (inward - 9.2 * domeScale) / (5.6 * domeScale);\n"
    "      float domeEnv = exp(-qDome * qDome) * upperFace * smoothstep(0.65, 1.85, inward);\n"
    "      float domeStr = mix(0.196, 0.086, brightBg) * sizeGate;\n"
    "      result *= (1.0 - domeStr * domeEnv * pressAmt);\n"
    "      float lightSh = smoothstep(0.75, 1.80, inward) * (1.0 - smoothstep(4.5, 8.5, inward))\n"
    "                    * upperFace * brightBg * sizeGate;\n"
    "      result *= (1.0 - 0.032 * lightSh * pressAmt);\n"
    "      if (pressAmt > 0.001 && inward < 12.0) {\n"
    "        float along = surfaceNormal.y;\n"
    "        float lit = max(along, 0.0);\n"
    "        float opp = max(-along, 0.0);\n"
    "        float lobe = 1.0 * (lit * lit * lit) + 1.0 * (opp * opp * opp) + 0.14;\n"
    "        float insetPt = max(0.0, inward - 0.60);\n"
    "        float core = exp(-insetPt / 0.48);\n"
    "        float shoulder = exp(-insetPt / 1.8);\n"
    "        float ease = pow(max(1.0 - clamp(luma(result), 0.0, 1.0), 0.0), 0.30);\n"
    "        float rimGain = isRoleSeg ? 0.85 : (isRoleTab ? 0.75 : 1.0);\n"
    "        float rimLight = pressAmt * rimGain * lobe * ease * (0.205 * core + 0.025 * shoulder) * (1.0 - dropHairline);\n"
    "        result = mix(result, vec3(1.0), clamp(rimLight, 0.0, 1.0));\n"
    "      }\n"
    "      if (isRoleSeg && pressAmt > 0.01) {\n"
    "        float prismBand = smoothstep(0.40, 0.80, inward) * (1.0 - smoothstep(1.15, 1.85, inward))\n"
    "                        * (1.0 - dropHairline) * pressAmt;\n"
    "        if (prismBand > 0.001) {\n"
    "          float hW = smoothstep(0.35, 0.85, abs(surfaceNormal.x));\n"
    "          vec3 rawD = mix(vec3(-0.045, 0.015, 0.030), vec3(0.075, -0.015, -0.060), hW);\n"
    "          vec3 darkPrism = (rawD - vec3(luma(rawD))) * 0.60 * prismBand;\n"
    "          vec3 lightPrism = mix(vec3(-0.068, 0.0, 0.0), vec3(-0.055, -0.148, -0.188), hW) * prismBand;\n"
    "          vec3 pD = mix(darkPrism, lightPrism, brightBg);\n"
    "          float sP = 1.0;\n"
    "          if (pD.r > 0.0001) sP = min(sP, (1.0 - result.r) / pD.r); else if (pD.r < -0.0001) sP = min(sP, result.r / (-pD.r));\n"
    "          if (pD.g > 0.0001) sP = min(sP, (1.0 - result.g) / pD.g); else if (pD.g < -0.0001) sP = min(sP, result.g / (-pD.g));\n"
    "          if (pD.b > 0.0001) sP = min(sP, (1.0 - result.b) / pD.b); else if (pD.b < -0.0001) sP = min(sP, result.b / (-pD.b));\n"
    "          result = clamp(result + pD * clamp(sP, 0.0, 1.0), 0.0, 1.0);\n"
    "        }\n"
    "      }\n"
    "      if (dropHairline > 0.001) {\n"
    "        float across = pow(max(1.0 - surfaceNormal.y * surfaceNormal.y, 0.0), 1.75);\n"
    "        float shadeTB = mix(0.047, 0.161, brightBg);\n"
    "        float shadeEnds = mix(0.063, 0.239, brightBg);\n"
    "        float shade = mix(shadeTB, shadeEnds, across) * pressAmt;\n"
    "        result = max(result - vec3(shade * dropHairline), vec3(0.0));\n"
    "      }\n"
    "    }\n"
    "#endif\n"
    "    result = clamp(result + mb_dither(p * u_scale) / 255.0, 0.0, 1.0);\n"
    "    // (c) External dark contour (iOS 27.0: Regular controls place their bevel contour strictly outside the silhouette so circles keep full geometric width)\n"
    "    float extUseCov = ext_cov;\n"
    "    float contourDir = mix(1.0, tangency, contourDirAmt);\n"
    "    if (outward > -0.5 && regMix > 0.001 && solidFade > 0.001) {\n"
    "      float extAcross = pow(max(1.0 - rn.y * rn.y, 0.0), mix(1.6, 2.2, regDarkContour));\n"
    "      float extRegDir = mix(mix(0.30, 1.0, extAcross), extAcross, regDarkContour);\n"
    "      float extW0 = mix(0.28, 0.36, extAcross);\n"
    "      float extL  = mix(0.08, 0.14, extAcross);\n"
    "      float regExtCov = mb_bevel_cov(outward, u_scale, extW0, extL);\n"
    "      extUseCov = mix(ext_cov, regExtCov, regMix);\n"
    "      contourDir = mix(contourDir, extRegDir, regMix);\n"
    "    }\n"
    "    float extTintSuppress = isTailBubble ? mix(1.0 - smoothstep(0.08, 0.16, colChroma), 1.0, prominentT) : 1.0;\n"
    "    float extA = extUseCov * contourStr * contourDir * extTintSuppress * v_c2.w;\n"
    "    float visA = materialAlpha * v_c2.w;\n"
    "    if (u_through > 0.5) ga = max(ga, max(result.r, max(result.g, result.b)));\n"
    "    float outA = clamp(visA * ga + extA, 0.0, 1.0) * cover;\n"
    "    if (u_through > 1.5) {\n"
    "      float covA = clamp(visA + extA, 0.0, 1.0) * cover;\n"
    "      float eraseK = (1.0 - outA > 1e-4 && cover > 1e-4) ? clamp((covA - outA) / (1.0 - outA), 0.0, 1.0) / cover : 0.0;\n"
    "      o = vec4(0.0, 0.0, 0.0, eraseK);\n"
    "      return;\n"
    "    }\n"
    "    o = vec4(result * visA, clamp(visA * ga + extA, 0.0, 1.0));\n"
    "    return;\n"
    "  }\n"
    "#endif\n"
    "#if MB_HAS(8)\n"
    "  if (kind == 8) {\n"
    "    vec4 s_rr = max(max(abs(v_rr.x), abs(v_rr.y)), max(abs(v_rr.z), abs(v_rr.w))) > 0.0 ? v_rr : vec4(v_p.x);\n"
    "    float d = sd_rr(p, v_rect, s_rr);\n"
    "    float materialAlpha = clamp(0.5 - d * u_scale, 0.0, 1.0);\n"
    "    if (materialAlpha < 0.005) discard;\n"
    "    float halfMinor = max(min(v_rect.z, v_rect.w) * 0.5, 1.0);\n"
    "    float inward = max(-d, 0.0);\n"
    "    float rawBevel = max(v_c2.y, 0.0);\n"
    "    float rawAmount = max(v_c2.z, 0.0);\n"
    "    float lensScale = min(1.0, halfMinor / max(rawBevel, 0.001));\n"
    "    float bevel = rawBevel * lensScale;\n"
    "    float amount = rawAmount * lensScale;\n"
    "    vec2 disp = vec2(0.0, 0.0);\n"
    "    if (inward < bevel && bevel > 0.001 && amount > 0.001) {\n"
    "      float e = 0.5;\n"
    "      vec2 grad = vec2(\n"
    "        sd_rr(p + vec2(e, 0.0), v_rect, s_rr) - sd_rr(p - vec2(e, 0.0), v_rect, s_rr),\n"
    "        sd_rr(p + vec2(0.0, e), v_rect, s_rr) - sd_rr(p - vec2(0.0, e), v_rect, s_rr)\n"
    "      ) / (2.0 * e);\n"
    "      float gradLen = length(grad);\n"
    "      vec2 surfaceNormal = gradLen > 0.0001 ? grad / gradLen : vec2(0.0, 0.0);\n"
    "      float shortening = sqrt(clamp(gradLen, 0.0, 1.0));\n"
    "      float bevelX = 1.0 - clamp(inward / bevel, 0.0, 1.0);\n"
    "      float curve = (v_p.w <= 0.05) ? (bevelX * bevelX) : (1.0 - sqrt(max(1.0 - bevelX * bevelX, 0.0)));\n"
    "      float mag = amount * curve * shortening;\n"
    "      disp = surfaceNormal * (-mag);\n"
    "    }\n"
    "    vec2 uv = (p + disp) * u_map.xy + u_map.zw;\n"
    "    vec4 fg = vec4(0.0);\n"
    "    if (uv.x >= u_uvc.x && uv.x <= u_uvc.z && uv.y >= u_uvc.y && uv.y <= u_uvc.w) {\n"
    "      fg = texture(u_bd, uv);\n"
    "    }\n"
    "    o = fg * (materialAlpha * col.a);\n"
    "    return;\n"
    "  }\n"
    "#endif\n"
    "  vec2 hs = v_rect.zw * 0.5;\n"
    "  vec2 c = v_rect.xy + hs;\n"
    "  // worked out as near the curve as its cover, its edge or its blur reaches\n"
    "  float band = 1.0 + 2.0 / u_scale + (kind == 2 ? max(v_p.w, 0.5) : max(v_p.z, 0.0));\n"
    "  // (its corner by p: v_rr, each its own)\n"
    "  vec2 local_q = axis_aligned && (kind == 4 || (u_fc.z > 0.0 && (kind == 0 || kind == 2)))\n"
    "      ? local_px / u_scale - hs : p - c;\n"
    "  float rad = mb_corner_of(local_q, v_rr);\n"
    "  float d = mb_sd_box(local_q, hs, rad, band);\n"
    "  bool tail_05 = (kind == 0 || kind == 5) && v_pad.w < -0.5 && v_pad.y == 0.0 && v_pad.z == 0.0;\n"
    "  vec4 s_rr0 = max(max(abs(v_rr.x), abs(v_rr.y)), max(abs(v_rr.z), abs(v_rr.w))) > 0.0 ? v_rr : vec4(v_p.x);\n"
    "  if (tail_05) {\n"
    "    d = sd_bubble_shape(p, v_rect, s_rr0, v_pad.w);\n"
    "  } else if ((kind == 0 && v_pad.w >= 0.0) || kind == 5) {\n"
    "    d = notch_cut(d, p, v_rect, v_pad);\n"
    "  }\n"
    "#if MB_HAS(4)\n"
    "  if (kind == 4) {\n"
    "    vec2 uv = v_c2.xy + clamp(axis_aligned ? local_px / size_px : (p - v_rect.xy) / v_rect.zw, 0.0, 1.0) * v_c2.zw;\n"
    "    vec2 dudx = (axis_aligned ? dFdx(vec2(gl_FragCoord.x + u_fc.x, u_top - (gl_FragCoord.y + u_fc.y))) / max(size_px, 1e-6) : dFdx(p) / max(v_rect.zw, 1e-6)) * v_c2.zw;\n"
    "    vec2 dudy = (axis_aligned ? dFdy(vec2(gl_FragCoord.x + u_fc.x, u_top - (gl_FragCoord.y + u_fc.y))) / max(size_px, 1e-6) : dFdy(p) / max(v_rect.zw, 1e-6)) * v_c2.zw;\n"
    "    vec4 pic = mb_sample_pic(clamp(uv, 0.0, 1.0), dudx, dudy);\n"
#if MB_GLES_WIDE_GAMUT
    "    if (v_pad.z >= -0.5) pic = mb_convert_ext_tex(pic, u_gamut);\n"
#endif
    "    float edge = clamp(0.5 - d * u_scale, 0.0, 1.0);\n"
    "    if (v_pad.z > 0.5) {\n"
    "      // Only picture edges inside the frame cut it; the frame's clip covers shared edges once.\n"
    "      vec2 size = v_rect.zw / v_c2.zw, lo = v_rect.xy - v_c2.xy * size, hi = lo + size;\n"
    "      vec2 a = lo - p, b = p - hi;\n"
    "      if (axis_aligned) { a = -v_c2.xy * size - local_px / u_scale; b = local_px / u_scale - (1.0 - v_c2.xy) * size; }\n"
    "      if (v_c2.x >= 0.0) a.x = -1e9; if (v_c2.y >= 0.0) a.y = -1e9;\n"
    "      if (v_c2.x + v_c2.z <= 1.0) b.x = -1e9; if (v_c2.y + v_c2.w <= 1.0) b.y = -1e9;\n"
    "      vec2 q = max(a, b);\n"
    "      float pd = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0);\n"
    "      pic *= v_pad.w * clamp(0.5 - pd * u_scale, 0.0, 1.0);\n"
    "      pic += vec4(col.rgb * v_pad.y, v_pad.y) * (1.0 - pic.a);\n"
    "      if (v_pad.x < 0.5 && max(max(abs(v_rr.x), abs(v_rr.y)), max(abs(v_rr.z), abs(v_rr.w))) <= 0.0 &&\n"
    "          max(max(v_rc.x, v_rc.y), max(v_rc.z, v_rc.w)) > 0.0 &&\n"
    "          (axis_aligned\n"
    "              // (in pixels as its rect_px, the clip quantized: damage span_shift.pion span_pic_inside)\n"
    "              ? all(greaterThanEqual(mb_qpx4(v_rclip, u_scale).xy, v_rot.zw)) && all(lessThanEqual(mb_qpx4(v_rclip, u_scale).zw - v_rot.zw, size_px))\n"
    "              : all(greaterThanEqual(v_rclip.xy, v_rect.xy)) && all(lessThanEqual(v_rclip.zw, v_rect.xy + v_rect.zw)))) edge = 1.0;\n"
    "    } else if (v_pad.z < -0.5) {\n"
    "      // Template alpha-mask tint (matches pixels::tinted / SwiftUI .renderingMode(.template)).\n"
    "      pic = vec4(col.rgb * pic.a, pic.a);\n"
    "    } else if (v_p.z > 0.0) {\n"
    "      // the edge it took in (view_host.pion picture_take_ring: p.z its width, col.rgb its colour, pad.y its alpha):\n"
    "      // over it inside its box, both cut once by its one outer edge below, no a (1 - a) of it left at that edge\n"
    "      float inner = clamp(0.5 - (d + v_p.z) * u_scale, 0.0, 1.0);\n"
    "      vec4 bc = vec4(col.rgb, 1.0) * v_pad.y;\n"
    "      pic = mix(bc + pic * (1.0 - bc.a), pic, inner);\n"
    "    } else {\n"
    "      pic.rgb *= col.rgb;\n"
    "    }\n"
#if MB_GLES_WIDE_GAMUT
    "    if (v_p.w > 0.0) pic.rgb = mix(pic.rgb, vec3(dot(pic.rgb, mb_luma_weights(u_gamut))), v_p.w);\n"
#else
    "    if (v_p.w > 0.0) pic.rgb = mix(pic.rgb, vec3(dot(pic.rgb, vec3(0.2126, 0.7152, 0.0722))), v_p.w);\n"
#endif
    "    o = pic * (col.a * edge);\n"
    "    return;\n"
    "  }\n"
    "#endif\n"
    "#if MB_HAS(17)\n"
    "  if (kind == 17) {\n"
    "    vec2 lp = v_ramp.xy;\n"
    "    vec2 sz = max(v_p.zw, vec2(1e-6));\n"
    "    vec2 lhs = sz * 0.5;\n"
    "    vec2 lq = lp - lhs;\n"
    "    vec4 r4 = max(max(abs(v_rr.x), abs(v_rr.y)), max(abs(v_rr.z), abs(v_rr.w))) > 0.0 ? v_rr : vec4(v_p.x);\n"
    "    float kband = v_pad.z > 0.0 ? v_pad.z : 1e9;\n"
    "    float ld = mb_sd_box(lq, lhs, mb_corner_of(lq, r4), kband);\n"
    "    float fw = max(length(vec2(dFdx(ld), dFdy(ld))), 1e-4);\n"
    "    float edge = clamp(0.5 - ld / fw, 0.0, 1.0);\n"
    "    vec2 uv_raw = v_c2.xy + (lp / sz) * v_c2.zw;\n"
    "    vec2 uv = v_c2.xy + clamp(lp / sz, 0.0, 1.0) * v_c2.zw;\n"
    "    vec2 dudx = dFdx(uv_raw);\n"
    "    vec2 dudy = dFdy(uv_raw);\n"
    "    vec4 pic = textureGrad(u_img, clamp(uv, 0.0, 1.0), dudx, dudy);\n"
#if MB_GLES_WIDE_GAMUT
    "    pic = mb_convert_ext_tex(pic, u_gamut);\n"
#endif
    "    pic.rgb *= col.rgb;\n"
    "    o = pic * (col.a * edge);\n"
    "    return;\n"
    "  }\n"
    "#endif\n"
    "#if MB_HAS(2)\n"
    "  if (kind == 2) {\n"
#if MB_GLES_WIDE_GAMUT
    "    bool p3_dither = (int(u_gamut + 0.5) & 1) != 0;\n"
#endif
    "    // inside its box alone (c2.x below 0, CSS's inset box-shadow): what lies outside the hole its edge makes (moved\n"
    "    // by c2.yz, pulled in by c2.w, its corners less c2.w) inside the box, blurred by p.w (0: a sharp edge, the\n"
    "    // box's cover less the hole's, so an edge the hole shares with the box leaves nothing)\n"
    "    if (v_c2.x < -0.5) {\n"
    "      vec2 q = local_q - v_c2.yz;\n"
    "      vec2 hh = max(hs - vec2(v_c2.w), vec2(0.0));\n"
    "      float r0 = mb_corner_of(q, v_rr); float hr_abs = max(abs(r0) - v_c2.w, 0.0); float hr = r0 < 0.0 ? -hr_abs : hr_abs;\n"
    "      float inb = clamp(0.5 - d * u_scale, 0.0, 1.0);\n"
    "      float sa = v_p.w > 0.0 ? inb * (1.0 - mb_shadow(q, hh, hr, v_p.w))\n"
    "                             : max(inb - clamp(0.5 - mb_sd_box(q, hh, hr, band) * u_scale, 0.0, 1.0), 0.0);\n"
#if MB_GLES_WIDE_GAMUT
    "      float eff_a = col.a * sa;\n"
    "      if (p3_dither && eff_a > 0.0 && eff_a < 1.0) eff_a = clamp(eff_a + mb_dither(p * u_scale) / 255.0, 0.0, 1.0);\n"
    "      o = vec4(col.rgb, 1.0) * eff_a;\n"
#else
    "      o = vec4(col.rgb, 1.0) * col.a * sa;\n"
#endif
    "      return;\n"
    "    }\n"
    "    if (v_pad.x <= -2.5) {\n"
    "      float d_sh = sd_bubble_shape(p, v_rect, s_rr0, v_pad.x);\n"
    "      float sig = max(v_p.w, 0.25);\n"
    "      float a = 0.5 * (1.0 - mb_erf(d_sh / (sig * 1.41421356)));\n"
    "      if (v_c2.x > 0.5) {\n"
    "        float db = sd_bubble_shape(p + vec2(0.0, v_c2.y), v_rect, s_rr0, v_pad.x);\n"
    "        a *= clamp(0.5 + db * u_scale, 0.0, 1.0);\n"
    "      }\n"
#if MB_GLES_WIDE_GAMUT
    "      float eff_a = col.a * a;\n"
    "      if (p3_dither && eff_a > 0.0 && eff_a < 1.0) eff_a = clamp(eff_a + mb_dither(p * u_scale) / 255.0, 0.0, 1.0);\n"
    "      o = vec4(col.rgb, 1.0) * eff_a;\n"
#else
    "      o = vec4(col.rgb, 1.0) * col.a * a;\n"
#endif
    "      return;\n"
    "    }\n"
    "    // as Core Animation's: the shape blurred, sigma its radius (corner.sl mb_shadow)\n"
    "    float a = mb_shadow(local_q, hs, rad, max(v_p.w, 0.25));\n"
    "    // glass's: only outside its box (c2.y above it)\n"
    "    if (v_c2.x > 0.5) {\n"
    "      vec2 q = local_q + vec2(0.0, v_c2.y);\n"
    "      float db = mb_sd_box(q, hs, mb_corner_of(q, v_rr), band);\n"
    "      a *= clamp(0.5 + db * u_scale, 0.0, 1.0);\n"
    "    }\n"
#if MB_GLES_WIDE_GAMUT
    "    float eff_a = col.a * a;\n"
    "    if (p3_dither && eff_a > 0.0 && eff_a < 1.0) eff_a = clamp(eff_a + mb_dither(p * u_scale) / 255.0, 0.0, 1.0);\n"
    "    o = vec4(col.rgb, 1.0) * eff_a;\n"
#else
    "    o = vec4(col.rgb, 1.0) * col.a * a;\n"
#endif
    "    return;\n"
    "  }\n"
    "#endif\n"
    "  float a = clamp(0.5 - d * u_scale, 0.0, 1.0);\n"
    "#if MB_HAS(16)\n"
    "  if (kind == 16) {\n"
    "    // a linear gradient (CSS's): col at its start, c2 at its end, along pad.yz through its middle, as long as its\n"
    "    // corners need; mixed premultiplied, dithered as it is written to 8 bits (corner.sl mb_dither)\n"
    "    vec2 gd = v_pad.yz / max(length(v_pad.yz), 1e-6);\n"
    "    float gt = clamp(dot(p - c, gd) / max(abs(v_rect.z * gd.x) + abs(v_rect.w * gd.y), 1e-6) + 0.5, 0.0, 1.0);\n"
    "    vec4 gf = mix(vec4(col.rgb, 1.0) * col.a, vec4(v_c2.rgb, 1.0) * v_c2.a, gt);\n"
    "    gf.rgb = clamp(gf.rgb + vec3(mb_dither(p * u_scale) * gf.a / 255.0), vec3(0.0), vec3(gf.a));\n"
    "    o = gf * a;\n"
    "    return;\n"
    "  }\n"
    "#endif\n"
    "#if MB_HAS(5)\n"
    "  if (kind == 5) {\n"
    "    // frosted: the blurred copy, saturated, the tint over it; the rim (a hairline inside the edge, the top left lit,\n"
    "    // the foot and right less), 0.5 wide\n"
    "    bool prog_glass = (v_pad.z < -0.5);\n"
    "    if (prog_glass && u_through > 0.5) {\n"
    "      vec4 b4 = backdrop4(p);\n"
    "      vec3 g3 = b4.rgb;\n"
    "      float ga = b4.a;\n"
    "      float f_clamped = clamp(fade_r, 0.0, 1.0);\n"
    "      float s3 = f_clamped * f_clamped * (3.0 - 2.0 * f_clamped);\n"
    "      float s5 = f_clamped * f_clamped * f_clamped * (f_clamped * (f_clamped * 6.0 - 15.0) + 10.0);\n"
    "      float m_soft = 0.52 * s3 + 0.48 * s5;\n"
    "      float soft_w = pow(max(m_soft, 0.0), 0.92);\n"
    "      float ps = soft_w;\n"
    "      float sat = mix(1.0, v_p.z, ps);\n"
    "      g3 = max(mix(vec3(luma(g3)), g3, sat), vec3(0.0));\n"
    "      ga = min(max(ga, max(g3.r, max(g3.g, g3.b))), 1.0);\n"
    "      float ta = col.a * soft_w;\n"
    "      g3 = g3 * (1.0 - ta) + col.rgb * ta;\n"
    "      ga = ga * (1.0 - ta) + ta;\n"
    "      if (v_c2.x + v_c2.y + v_c2.z > 0.0) {\n"
    "        float edge = clamp(0.5 + (d + 0.5) * u_scale, 0.0, 1.0);\n"
    "        float lit = clamp(0.5 + (tail_05 ? sd_bubble_shape(p - 0.5, v_rect, s_rr0, v_pad.w) : notch_cut(sd_rr(p - 0.5, v_rect, v_rr), p - 0.5, v_rect, v_pad)) * u_scale, 0.0, 1.0);\n"
    "        float back = clamp(0.5 + (tail_05 ? sd_bubble_shape(p + 0.5, v_rect, s_rr0, v_pad.w) : notch_cut(sd_rr(p + 0.5, v_rect, v_rr), p + 0.5, v_rect, v_pad)) * u_scale, 0.0, 1.0);\n"
    "        vec4 w4 = vec4(g3, ga);\n"
    "        w4 = mix(w4, vec4(1.0), v_c2.x * edge);\n"
    "        w4 = mix(w4, vec4(1.0), v_c2.y * lit);\n"
    "        w4 = mix(w4, vec4(1.0), v_c2.z * back);\n"
    "        g3 = w4.rgb;\n"
    "        ga = w4.a;\n"
    "      }\n"
    "      float dn = mb_dither(p * u_scale) * ps / 255.0;\n"
    "      if (ga > 0.0 && ga < 1.0) ga = clamp(ga + dn, 0.0, 1.0);\n"
    "      g3 = clamp(g3 + dn, vec3(0.0), vec3(ga));\n"
    "      float edge_a = smoothstep(0.0, 0.04, fade_r);\n"
    "      float visA = a * v_c2.w * edge_a;\n"
    "      if (u_through > 1.5) {\n"
    "        float outA = clamp(visA * ga, 0.0, 1.0) * cover;\n"
    "        float covA = clamp(visA, 0.0, 1.0) * cover;\n"
    "        float eraseK = (1.0 - outA > 1e-4 && cover > 1e-4) ? clamp((covA - outA) / (1.0 - outA), 0.0, 1.0) / cover : 0.0;\n"
    "        o = vec4(0.0, 0.0, 0.0, eraseK);\n"
    "        return;\n"
    "      }\n"
    "      o = vec4(g3, ga) * visA;\n"
    "      return;\n"
    "    }\n"
    "    vec3 g3 = backdrop(p);\n"
    "    // UIScrollEdgeEffect.soft's veil and saturation follow its mask, Core Animation's easeInEaseOut\n"
    "    // (cubic-bezier(0.42, 0, 0.58, 1)) closed form within 1/255: 0.52 smoothstep + 0.48 smootherstep, to the 0.92\n"
    "    float f_clamped = clamp(fade_r, 0.0, 1.0);\n"
    "    float s3 = f_clamped * f_clamped * (3.0 - 2.0 * f_clamped);\n"
    "    float s5 = f_clamped * f_clamped * f_clamped * (f_clamped * (f_clamped * 6.0 - 15.0) + 10.0);\n"
    "    float m_soft = 0.52 * s3 + 0.48 * s5;\n"
    "    float soft_w = pow(max(m_soft, 0.0), 0.92);\n"
    "    float ps = prog_glass ? soft_w : 1.0;\n"
    "    float sat = prog_glass ? mix(1.0, v_p.z, ps) : v_p.z;\n"
    "    g3 = max(mix(vec3(luma(g3)), g3, sat), 0.0);\n"
    "    float ta = prog_glass ? (col.a * soft_w) : col.a;\n"
    "    // A progressive blur kept half size (u_prog_half; its levels as the host's grab_of: k >= 1) holds the capture\n"
    "    // halved (a box, about a pixel's deviation at whole size) where the blur wanted (target, as mode 4 has it) is\n"
    "    // under a pixel: there the glass lifts that over the sharp surface beneath by as much as a Gaussian of target\n"
    "    // takes of detail 3 pixels across (a point at 3x), 1 - exp(-2 pi^2 target^2 / 9), scaled to reach 1 at a pixel;\n"
    "    // 0 at the cut. The glass then premultiplied (c3, ca) over what is beneath: (1 - ta) of the lifted mix and ta\n"
    "    // of the tint, the rims over that; whole (lift 1) it is as before.\n"
    "    float lift = 1.0;\n"
    "    bool lifts = false;\n"
    "    if (prog_glass && u_prog_half > 0.5) {\n"
    "      // (halved at all, k >= 1, past half a pixel's deviation: grab_of)\n"
    "      float sp = abs(v_p.w) * u_scale;\n"
    "      if (sp > 0.5) {\n"
    "        lifts = true;\n"
    "        float sp1 = max(sp, 1.0);\n"
    "        // (mode 4's two Gaussians, each lifting as much as it takes of that detail, mixed as they are: the core\n"
    "        // 3.25/32 of the deviation, the halo the whole (a pixel's or more: lifts whole), 0.60 m of it; 0 at the cut)\n"
    "        float t_core = min(sp1 * 0.1015625 * m_soft, 1.0);\n"
    "        float w_halo = 0.60 * max(m_soft, 0.0);\n"
    "        float l_core = (1.0 - exp(-2.1932 * t_core * t_core)) / (1.0 - exp(-2.1932));\n"
    "        lift = mix(l_core, 1.0, w_halo);\n"
    "      }\n"
    "    }\n"
    "    vec3 c3 = g3 * ((1.0 - ta) * lift) + col.rgb * ta;\n"
    "    float ca = 1.0 - (1.0 - ta) * (1.0 - lift);\n"
    "    if (v_c2.x + v_c2.y + v_c2.z > 0.0) {\n"
    "      float edge = clamp(0.5 + (d + 0.5) * u_scale, 0.0, 1.0);\n"
    "      float lit = clamp(0.5 + (tail_05 ? sd_bubble_shape(p - 0.5, v_rect, s_rr0, v_pad.w) : notch_cut(sd_rr(p - 0.5, v_rect, v_rr), p - 0.5, v_rect, v_pad)) * u_scale, 0.0, 1.0);\n"
    "      float back = clamp(0.5 + (tail_05 ? sd_bubble_shape(p + 0.5, v_rect, s_rr0, v_pad.w) : notch_cut(sd_rr(p + 0.5, v_rect, v_rr), p + 0.5, v_rect, v_pad)) * u_scale, 0.0, 1.0);\n"
    "      float w0 = v_c2.x * edge, w1 = v_c2.y * lit, w2 = v_c2.z * back;\n"
    "      c3 = mix(c3, vec3(1.0), w0); ca = mix(ca, 1.0, w0);\n"
    "      c3 = mix(c3, vec3(1.0), w1); ca = mix(ca, 1.0, w1);\n"
    "      c3 = mix(c3, vec3(1.0), w2); ca = mix(ca, 1.0, w2);\n"
    "    }\n"
    "    // dithered as it is written to 8 bits, so its slopes do not band (corner.sl mb_dither)\n"
    "    c3 += mb_dither(p * u_scale) * ps / 255.0 * ca;\n"
    "    // (lifted, it is gone at the cut by itself: ta and lift both 0 there; a glass with rims is never lifted, its\n"
    "    // blur kept whole size: grab_of)\n"
    "    float edge_a = (prog_glass && !lifts) ? smoothstep(0.0, 0.04, fade_r) : 1.0;\n"
    "    o = vec4(c3, ca) * (a * v_c2.w * edge_a);\n"
    "    return;\n"
    "  }\n"
    "#endif\n"
    "  vec4 fill = vec4(col.rgb, 1.0) * col.a;\n"
    "  if (v_p.z > 0.0) {\n"
    "    float inner = clamp(0.5 - (d + v_p.z) * u_scale, 0.0, 1.0);\n"
    "    if (v_c2.a < 0.0) {\n"
    "      float ra = min(-v_c2.a, 1.0);\n"
    "      float denom = 1.0 - a * (1.0 - inner) * cover * ra;\n"
    "      o = (col.a > 0.0 && denom > 1e-4 && cover > 1e-4) ? fill * min((a * inner) / denom, 1.0 / cover) : vec4(0.0);\n"
    "      return;\n"
    "    }\n"
    "    vec4 bc = vec4(v_c2.rgb, 1.0) * v_c2.a;\n"
    "    fill = mix(bc, fill, inner);\n"
    "  }\n"
    "  o = fill * a;\n"
    "}\n"
    "// cut to its square, hard; then to its rounded rects, covered as edges are\n"
    "void main() {\n"
    "  v_p = v_packed;\n"
    "  v_fade_mask = floor(v_packed.y / 32.0);\n"
    "  v_p.y -= v_fade_mask * 32.0;\n"
    "  vec2 sm0 = unpackSnorm2x16(v_rs_ors.x), sm1 = unpackSnorm2x16(v_rs_ors.y);\n"
    "  vec2 sm2 = unpackSnorm2x16(v_rs_ors.z), sm3 = unpackSnorm2x16(v_rs_ors.w);\n"
    "  v_rs = vec4(sm0.x, sm1.x, sm2.x, sm3.x);\n"
    "  v_ors = vec4(sm0.y, sm1.y, sm2.y, sm3.y);\n"
    "  vec2 at_p = vec2(gl_FragCoord.x + u_fc.x, u_top - (gl_FragCoord.y + u_fc.y)) / u_scale + u_origin;\n"
    "  vec2 p = at_p, cp = at_p;\n"
    "  float rl = dot(v_rot.xy, v_rot.xy);\n"
    "  if (rl > 0.5) {\n"
    "    vec2 cs = rl > 2.0 ? v_rot.xy * 0.5 : v_rot.xy;\n"
    "    vec2 d = at_p - v_rot.zw;\n"
    "    p = v_rot.zw + vec2(cs.x * d.x + cs.y * d.y, -cs.y * d.x + cs.x * d.y);\n"
    "    cp = rl > 2.0 ? at_p : p;\n"
    "  }\n"
    "  // (where cp is the pixel itself: in pixels against the clips' edges quantized, mb_qpx, so a pixel moved whole pixels\n"
    "  // with them is cut and covered the same)\n"
    "  float cover = 1.0;\n"
    "  bool px_clip = rl <= 0.5 || rl > 2.0;\n"
    "  vec2 fpx = vec2(gl_FragCoord.x + u_fc.x, u_top - (gl_FragCoord.y + u_fc.y)) + u_origin * u_scale;\n"
    "  if (px_clip) {\n"
    "    vec4 cq = mb_qpx4(v_clip, u_scale);\n"
    "    if (fpx.x < cq.x || fpx.y < cq.y || fpx.x > cq.z || fpx.y > cq.w) discard;\n"
    "  } else if (cp.x < v_clip.x || cp.y < v_clip.y || cp.x > v_clip.z || cp.y > v_clip.w) discard;\n"
    "  if (max(max(v_rc.x, v_rc.y), max(v_rc.z, v_rc.w)) > 0.0) {\n"
    "    cover = px_clip ? clip_cover_px(fpx, mb_qpx4(v_rclip, u_scale), v_rc, v_rs, u_scale) : clip_cover(cp, v_rclip, v_rc, v_rs, u_scale);\n"
    "    if (cover <= 0.0) discard;\n"
    "  }\n"
    "  // and by the clip outside it, where it has one (positive orc: intersection; negative orc: rounded exclusion)\n"
    "  if (max(max(v_orc.x, v_orc.y), max(v_orc.z, v_orc.w)) > 0.0) {\n"
    "    cover *= px_clip ? clip_cover_px(fpx, mb_qpx4(v_oclip, u_scale), v_orc, v_ors, u_scale) : clip_cover(cp, v_oclip, v_orc, v_ors, u_scale);\n"
    "    if (cover <= 0.0) discard;\n"
    "  } else if (min(min(v_orc.x, v_orc.y), min(v_orc.z, v_orc.w)) < 0.0) {\n"
    "#if ONE_KIND < 0 || ONE_KIND == 4\n"
    "    if (v_ors.x < 0.0 && v_ors.x > -0.5) {\n"
    "      vec4 oq = mb_qpx4(v_oclip, u_scale);\n"
    "      vec2 from_c = px_clip ? (fpx - 0.5 * (oq.xy + oq.zw)) / u_scale : cp - 0.5 * (v_oclip.xy + v_oclip.zw);\n"
    "      float core_r = -v_orc.x;\n"
    "      float band_w = max(core_r * (-v_ors.x), 1.0 / u_scale);\n"
    "      float t = clamp((length(from_c) - core_r) / band_w, 0.0, 1.0);\n"
    "      float cov = t * t * (3.0 - 2.0 * t);\n"
    "      if (t > 0.0 && t < 1.0) {\n"
    "        vec2 px = at_p * u_scale;\n"
    "        float guard = min(2.0 * min(cov, 1.0 - cov), 2.0 / 255.0);\n"
    "        cov += mb_dither(px + floor(px.yx * 0.5)) * guard;\n"
    "      }\n"
    "      cover *= cov;\n"
    "    } else\n"
    "#endif\n"
    "    cover *= 1.0 - (px_clip ? clip_cover_px(fpx, mb_qpx4(v_oclip, u_scale), -v_orc, v_ors, u_scale) : clip_cover(cp, v_oclip, -v_orc, v_ors, u_scale));\n"
    "    if (cover <= 0.0) discard;\n"
    "  }\n"
    "  // and faded out towards a cut, each pixel by where it is (scene.pion 52-59)\n"
    "  int kind = ONE_KIND == 13 ? 6 : (ONE_KIND >= 0 ? ONE_KIND : int(v_p.y + 0.5));\n"
    "  bool prog_glass = (kind == 5 && v_pad.z < -0.5);\n"
    "  float fade_r = 1.0;\n"
    "  if (kind != 17) {\n"
    "    vec4 ramp = v_fade_mask >= 16.0\n"
    "        ? vec4(1.0, v_ramp.y != 0.0 ? clamp((p.y - v_ramp.x) / abs(v_ramp.y), 0.0, 1.0) : 1.0, 1.0,\n"
    "               v_ramp.w != 0.0 ? clamp((v_ramp.z - p.y) / abs(v_ramp.w), 0.0, 1.0) : 1.0)\n"
    "        : clamp(v_ramp, 0.0, 1.0);\n"
    "    bvec4 eased = notEqual(ivec4(int(v_fade_mask)) & ivec4(1, 2, 4, 8), ivec4(0));\n"
    "    bool in_smooth = false;\n"
    "    if (!prog_glass && any(eased)) {\n"
    "      // A zero ramp discards below. Ignore completed smooth edges beside a linear ramp.\n"
    "      in_smooth = any(lessThan(mix(vec4(1.0), ramp, eased), vec4(1.0)));\n"
    "      // 1 - u^3 (4 - 3u), u = 1 - t: flat to C2 where it leaves whole, steepest at t = 1/3, flat (C1) at the cut\n"
    "      vec4 rq = 1.0 - ramp;\n"
    "      ramp = mix(ramp, 1.0 - rq * rq * rq * (4.0 - 3.0 * rq), eased);\n"
    "    }\n"
    "    fade_r = ramp.x * ramp.y * ramp.z * ramp.w;\n"
    "    if (fade_r <= 0.0) discard;\n"
    "    // Cross the Bayer phases so each 16px row and column has zero mean in window pixels.\n"
    "    if ((kind == 0 || kind == 4) && in_smooth) {\n"
    "      vec2 px = at_p * u_scale;\n"
    "      float guard = min(2.0 * min(fade_r, 1.0 - fade_r), 2.0 / 255.0);\n"
    "      fade_r += mb_dither(px + floor(px.yx * 0.5)) * guard;\n"
    "    }\n"
    "    if (!prog_glass) {\n"
    "      cover *= fade_r;\n"
    "      if (cover <= 0.0) discard;\n"
    "    }\n"
    "  }\n"
    "  shade(p, fade_r, cover);\n"
    "  o *= cover;\n"
    "}\n";

// glass's passes over its copy of what is under it
// the flat pipeline: a ground's colour where it is covered whole, cut by straight clips alone (bands.h mb_pieces): what
// FS writes there, nothing worked out
static const char *FS_FLAT =
    "#version 300 es\n"
    "precision highp float;\n"
    "precision highp int;\n"
    "flat in vec4 v_color;\n"
    "out vec4 o;\n"
    "void main() { o = vec4(v_color.rgb, 1.0) * v_color.a; }\n";

// lossless fast path for unrotated axis-aligned solid/translucent rects (kind == 0, no radius/border/notch/rounded-clip/fade)
static const char *FS_RECT =
    "#version 300 es\n"
    "precision highp float;\n"
    "precision highp int;\n"
    "flat in vec4 v_rot;\n"
    "flat in vec4 v_rect;\n"
    "flat in vec4 v_color;\n"
    "flat in vec4 v_clip;\n"
    "uniform float u_scale;\n"
    "uniform float u_top;\n"
    "uniform vec2 u_origin;\n"
    "// (as the main programs': 0 but for a rect drawn off the surface by a lookahead chain)\n"
    "uniform vec3 u_fc; // xy: framebuffer offset, z: blur layer\n"
    "out vec4 o;\n"
    "// A point c in pixels at scale s, quantized to a 64th of one (damage scroll_shift.pion shift_q64): moved whole pixels,\n"
    "// it moves by exactly those, however c rounded in Float32, so a pixel is cut, covered and sampled the same. Left c * s\n"
    "// where 64ths of it would leave Float32's whole numbers (past 200000 px) or s is out of reason (no clip's 1e9 bounds).\n"
    "// (highp: 64ths of 200000 px want all of Float32's 24 bits)\n"
    "highp float mb_qpx(highp float c, highp float s) {\n"
    "  highp float p = c * s;\n"
    "  if (!(s >= 1.0e-3 && s <= 1.0e4 && abs(p) <= 200000.0)) return p;\n"
    "  return floor(p * 64.0 + 0.5) / 64.0;\n"
    "}\n"
    "void main() {\n"
    "  vec2 fp = vec2(gl_FragCoord.x + u_fc.x, u_top - (gl_FragCoord.y + u_fc.y));\n"
    "  vec2 p = fp / u_scale;\n"
    "  vec4 cq = vec4(mb_qpx(v_clip.x, u_scale), mb_qpx(v_clip.y, u_scale), mb_qpx(v_clip.z, u_scale), mb_qpx(v_clip.w, u_scale));\n"
    "  if (fp.x < cq.x || fp.y < cq.y || fp.x > cq.z || fp.y > cq.w) discard;\n"
    "  vec2 hs = v_rect.zw * 0.5;\n"
    "  vec2 q = abs(u_fc.z > 0.0 ? (vec2(gl_FragCoord.x + u_fc.x, u_top - (gl_FragCoord.y + u_fc.y)) - v_rot.zw) / u_scale - hs : p - (v_rect.xy + hs)) - hs;\n"
    "  float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0);\n"
    "  float a = clamp(0.5 - d * u_scale, 0.0, 1.0);\n"
    "  o = (vec4(v_color.rgb, 1.0) * v_color.a) * a;\n"
    "}\n";

// Lossless lean fast paths for axis-aligned linear gradients (kind 16), plain images/layers (kind 4), and outer box
// shadows (kind 2): each hoists quantized clip bounds and per-quad constants into a compact vertex shader so mobile
// tilers (Adreno/Mali) avoid MB_PROG_UI's 14-varying register-occupancy cliff.
static const char *VS_GRAD =
    "#version 300 es\n"
    "layout(location=0) in vec3 a_quad;\n"
    "uniform highp sampler2D u_inst;\n"
    "uniform int u_base_inst;\n"
    "uniform vec2 u_vp;\n"
    "uniform float u_scale;\n"
    "flat out vec4 v_box;\n"
    "flat out vec4 v_cq;\n"
    "flat out vec4 v_c0;\n"
    "flat out vec4 v_c1;\n"
    "flat out vec2 v_gd;\n"
    "highp float mb_qpx(highp float c, highp float s) {\n"
    "  highp float p = c * s;\n"
    "  if (!(s >= 1.0e-3 && s <= 1.0e4 && abs(p) <= 200000.0)) return p;\n"
    "  return floor(p * 64.0 + 0.5) / 64.0;\n"
    "}\n"
    "void main() {\n"
    "  int inst_i = u_base_inst + gl_InstanceID;\n"
    "  ivec2 inst_at = ivec2((inst_i & 63) << 4, inst_i >> 6);\n"
    "  vec4 a_rect = texelFetch(u_inst, inst_at, 0);\n"
    "  vec4 a_color = texelFetch(u_inst, inst_at + ivec2(2, 0), 0);\n"
    "  vec4 a_c2 = texelFetch(u_inst, inst_at + ivec2(3, 0), 0);\n"
    "  vec4 a_clip = texelFetch(u_inst, inst_at + ivec2(4, 0), 0);\n"
    "  vec4 a_pad = texelFetch(u_inst, inst_at + ivec2(5, 0), 0);\n"
    "  vec2 pos = a_rect.xy - 1.0 + a_quad.xy * (a_rect.zw + 2.0);\n"
    "  vec2 qlo = min(a_rect.xy - 1.0, a_rect.xy + a_rect.zw + 1.0);\n"
    "  vec2 qhi = max(a_rect.xy - 1.0, a_rect.xy + a_rect.zw + 1.0);\n"
    "  float ep = max(1.5, 0.5 * u_scale + 1.0) / max(u_scale, 1.0e-6);\n"
    "  bool off_clip = a_clip.z < a_clip.x || a_clip.w < a_clip.y ||\n"
    "                  qhi.x < a_clip.x - ep || qlo.x > a_clip.z + ep ||\n"
    "                  qhi.y < a_clip.y - ep || qlo.y > a_clip.w + ep;\n"
    "  vec2 ndc = vec2(pos.x / u_vp.x * 2.0 - 1.0, 1.0 - pos.y / u_vp.y * 2.0);\n"
    "  gl_Position = off_clip ? vec4(2.0, 2.0, 2.0, 1.0) : vec4(ndc, 0.0, 1.0);\n"
    "  vec2 hs = a_rect.zw * 0.5;\n"
    "  v_box = vec4(a_rect.xy + hs, hs);\n"
    "  v_cq = vec4(mb_qpx(a_clip.x, u_scale), mb_qpx(a_clip.y, u_scale), mb_qpx(a_clip.z, u_scale), mb_qpx(a_clip.w, u_scale));\n"
    "  v_c0 = vec4(a_color.rgb, 1.0) * a_color.a;\n"
    "  v_c1 = vec4(a_c2.rgb, 1.0) * a_c2.a;\n"
    "  vec2 gd = a_pad.yz / max(length(a_pad.yz), 1e-6);\n"
    "  v_gd = gd / max(abs(a_rect.z * gd.x) + abs(a_rect.w * gd.y), 1e-6);\n"
    "}\n";

static const char *FS_GRAD =
    "#version 300 es\n"
    "precision highp float;\n"
    "precision highp int;\n"
    "flat in vec4 v_box;\n"
    "flat in vec4 v_cq;\n"
    "flat in vec4 v_c0;\n"
    "flat in vec4 v_c1;\n"
    "flat in vec2 v_gd;\n"
    "uniform float u_scale;\n"
    "uniform float u_top;\n"
    "uniform vec3 u_fc;\n"
    "out vec4 o;\n"
    "void main() {\n"
    "  vec2 fp = vec2(gl_FragCoord.x + u_fc.x, u_top - (gl_FragCoord.y + u_fc.y));\n"
    "  if (fp.x < v_cq.x || fp.y < v_cq.y || fp.x > v_cq.z || fp.y > v_cq.w) discard;\n"
    "  vec2 p = fp / u_scale;\n"
    "  vec2 dp = p - v_box.xy;\n"
    "  vec2 q = abs(dp) - v_box.zw;\n"
    "  float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0);\n"
    "  float a = clamp(0.5 - d * u_scale, 0.0, 1.0);\n"
    "  float gt = clamp(dot(dp, v_gd) + 0.5, 0.0, 1.0);\n"
    "  vec4 gf = mix(v_c0, v_c1, gt);\n"
    "  vec2 px = p * u_scale;\n"
    "  int ix = int(floor(px.x)) & 7;\n"
    "  int iy = (int(floor(px.y)) & 7) ^ ix;\n"
    "  int bm = ((iy & 1) << 5) | ((ix & 1) << 4) | ((iy & 2) << 2) | ((ix & 2) << 1) | ((iy & 4) >> 1) | ((ix & 4) >> 2);\n"
    "  float dith = float(bm) / 64.0 - 63.0 / 128.0;\n"
    "  gf.rgb = clamp(gf.rgb + vec3(dith * gf.a / 255.0), vec3(0.0), vec3(gf.a));\n"
    "  o = gf * a;\n"
    "}\n";

static const char *VS_PIC =
    "#version 300 es\n"
    "layout(location=0) in vec3 a_quad;\n"
    "uniform highp sampler2D u_inst;\n"
    "uniform int u_base_inst;\n"
    "uniform vec2 u_vp;\n"
    "uniform float u_scale;\n"
    "flat out vec4 v_orig_rect;\n"
    "flat out vec4 v_cq;\n"
    "flat out vec4 v_c2;\n"
    "flat out vec4 v_col;\n"
    "flat out vec4 v_rr;\n"
    "flat out vec4 v_rc;\n"
    "flat out vec4 v_rclip_q;\n"
    "flat out uvec2 v_rs_pk;\n"
    "highp float mb_qpx(highp float c, highp float s) {\n"
    "  highp float p = c * s;\n"
    "  if (!(s >= 1.0e-3 && s <= 1.0e4 && abs(p) <= 200000.0)) return p;\n"
    "  return floor(p * 64.0 + 0.5) / 64.0;\n"
    "}\n"
    "void main() {\n"
    "  int inst_i = u_base_inst + gl_InstanceID;\n"
    "  ivec2 inst_at = ivec2((inst_i & 63) << 4, inst_i >> 6);\n"
    "  vec4 a_rect = texelFetch(u_inst, inst_at, 0);\n"
    "  vec4 a_color = texelFetch(u_inst, inst_at + ivec2(2, 0), 0);\n"
    "  vec4 a_c2 = texelFetch(u_inst, inst_at + ivec2(3, 0), 0);\n"
    "  vec4 a_clip = texelFetch(u_inst, inst_at + ivec2(4, 0), 0);\n"
    "  vec4 a_rc = texelFetch(u_inst, inst_at + ivec2(6, 0), 0);\n"
    "  vec4 a_rs = texelFetch(u_inst, inst_at + ivec2(7, 0), 0);\n"
    "  vec4 a_rr = texelFetch(u_inst, inst_at + ivec2(9, 0), 0);\n"
    "  vec4 a_rclip = texelFetch(u_inst, inst_at + ivec2(15, 0), 0);\n"
    "  vec2 pos = a_rect.xy - 1.0 + a_quad.xy * (a_rect.zw + 2.0);\n"
    "  vec2 qlo = min(a_rect.xy - 1.0, a_rect.xy + a_rect.zw + 1.0);\n"
    "  vec2 qhi = max(a_rect.xy - 1.0, a_rect.xy + a_rect.zw + 1.0);\n"
    "  float ep = max(1.5, 0.5 * u_scale + 1.0) / max(u_scale, 1.0e-6);\n"
    "  vec4 rc = a_rc;\n"
    "  bool rc_pos = max(max(rc.x, rc.y), max(rc.z, rc.w)) > 0.0;\n"
    "  vec2 r_hi = max(a_rclip.zw, a_rclip.xy);\n"
    "  bool off_clip = a_clip.z < a_clip.x || a_clip.w < a_clip.y ||\n"
    "                  qhi.x < a_clip.x - ep || qlo.x > a_clip.z + ep ||\n"
    "                  qhi.y < a_clip.y - ep || qlo.y > a_clip.w + ep ||\n"
    "                  (rc_pos && (qhi.x < a_rclip.x - ep || qlo.x > r_hi.x + ep || qhi.y < a_rclip.y - ep || qlo.y > r_hi.y + ep));\n"
    "  if (!off_clip && rc_pos &&\n"
    "      qlo.x >= a_rclip.x + ep && qlo.y >= a_rclip.y + ep &&\n"
    "      qhi.x <= a_rclip.z - ep && qhi.y <= a_rclip.w - ep) {\n"
    "    vec4 lim = rc * mix(vec4(1.75), vec4(1.25), step(vec4(1.0), a_rs)) + 1.0;\n"
    "    if (!(qlo.x < a_rclip.x + lim.x && qlo.y < a_rclip.y + lim.x)) rc.x = 0.0;\n"
    "    if (!(qhi.x > a_rclip.z - lim.y && qlo.y < a_rclip.y + lim.y)) rc.y = 0.0;\n"
    "    if (!(qhi.x > a_rclip.z - lim.z && qhi.y > a_rclip.w - lim.z)) rc.z = 0.0;\n"
    "    if (!(qlo.x < a_rclip.x + lim.w && qhi.y > a_rclip.w - lim.w)) rc.w = 0.0;\n"
    "  }\n"
    "  vec2 ndc = vec2(pos.x / u_vp.x * 2.0 - 1.0, 1.0 - pos.y / u_vp.y * 2.0);\n"
    "  gl_Position = off_clip ? vec4(2.0, 2.0, 2.0, 1.0) : vec4(ndc, 0.0, 1.0);\n"
    "  v_orig_rect = vec4(mb_qpx(a_rect.x, u_scale), mb_qpx(a_rect.y, u_scale), a_rect.zw);\n"
    "  v_cq = vec4(mb_qpx(a_clip.x, u_scale), mb_qpx(a_clip.y, u_scale), mb_qpx(a_clip.z, u_scale), mb_qpx(a_clip.w, u_scale));\n"
    "  v_c2 = a_c2;\n"
    "  v_col = a_color;\n"
    "  v_rr = a_rr;\n"
    "  v_rc = rc;\n"
    "  v_rclip_q = vec4(mb_qpx(a_rclip.x, u_scale), mb_qpx(a_rclip.y, u_scale), mb_qpx(a_rclip.z, u_scale), mb_qpx(a_rclip.w, u_scale));\n"
    "  v_rs_pk = uvec2(packSnorm2x16(a_rs.xy), packSnorm2x16(a_rs.zw));\n"
    "}\n";

static const char *FS_PIC =
    "#version 300 es\n"
    "precision highp float;\n"
    "precision highp int;\n"
    "flat in vec4 v_orig_rect;\n"
    "flat in vec4 v_cq;\n"
    "flat in vec4 v_c2;\n"
    "flat in vec4 v_col;\n"
    "flat in vec4 v_rr;\n"
    "flat in vec4 v_rc;\n"
    "flat in vec4 v_rclip_q;\n"
    "flat in uvec2 v_rs_pk;\n"
    "uniform float u_scale;\n"
    "uniform float u_top;\n"
    "uniform vec3 u_fc;\n"
    "uniform sampler2D u_img;\n"
    "out vec4 o;\n"
    "#define float2 vec2\n"
    "#define float4 vec4\n"
    MB_CORNER_SL
    "void main() {\n"
    "  vec2 fp = vec2(gl_FragCoord.x + u_fc.x, u_top - (gl_FragCoord.y + u_fc.y));\n"
    "  if (fp.x < v_cq.x || fp.y < v_cq.y || fp.x > v_cq.z || fp.y > v_cq.w) discard;\n"
    "  float cover = 1.0;\n"
    "  float rmax = max(max(v_rc.x, v_rc.y), max(v_rc.z, v_rc.w));\n"
    "  if (rmax > 0.0) {\n"
    "    vec2 cp = fp - v_rclip_q.xy;\n"
    "    vec2 csz = v_rclip_q.zw - v_rclip_q.xy;\n"
    "    float m = rmax * 1.75 * u_scale + 2.0;\n"
    "    if (cp.x < m || cp.x > csz.x - m || cp.y < m || cp.y > csz.y - m) {\n"
    "      vec4 rs = vec4(unpackSnorm2x16(v_rs_pk.x), unpackSnorm2x16(v_rs_pk.y));\n"
    "      float cd = mb_sd_clip(cp / u_scale, vec4(0.0, 0.0, csz / u_scale), v_rc, rs, 1.0 + 2.0 / u_scale);\n"
    "      cover = clamp(0.5 - cd * u_scale, 0.0, 1.0);\n"
    "      if (cover <= 0.0) discard;\n"
    "    }\n"
    "  }\n"
    "  vec2 local_px = fp - v_orig_rect.xy;\n"
    "  vec2 size_px = v_orig_rect.zw * u_scale;\n"
    "  vec2 inv_sz_px = 1.0 / max(size_px, vec2(1e-6));\n"
    "  vec2 uv = clamp(v_c2.xy + clamp(local_px * inv_sz_px, 0.0, 1.0) * v_c2.zw, 0.0, 1.0);\n"
    "  vec2 sz = vec2(textureSize(u_img, 0));\n"
    "  vec2 rate = abs(v_c2.zw) * inv_sz_px * sz;\n"
    "  vec4 pic;\n"
    "  if (max(abs(rate.x - 1.0), abs(rate.y - 1.0)) < 0.005) {\n"
    "    pic = textureLod(u_img, uv, 0.0);\n"
    "  } else {\n"
    "    vec2 inv_sz = 1.0 / sz;\n"
    "    vec2 pos = uv * sz - 0.5;\n"
    "    vec2 tc = floor(pos), f = pos - tc;\n"
    "    vec2 f2 = f * f, f3 = f2 * f;\n"
    "    vec2 w0 = -0.5 * f3 + f2 - 0.5 * f;\n"
    "    vec2 w1 =  1.5 * f3 - 2.5 * f2 + 1.0;\n"
    "    vec2 w2 = -1.5 * f3 + 2.0 * f2 + 0.5 * f;\n"
    "    vec2 w3 =  0.5 * f3 - 0.5 * f2;\n"
    "    vec2 w12 = w1 + w2;\n"
    "    vec2 t0 = (tc - 0.5) * inv_sz;\n"
    "    vec2 t12 = (tc + 0.5 + w2 / w12) * inv_sz;\n"
    "    vec2 t3 = (tc + 2.5) * inv_sz;\n"
    "    pic =\n"
    "      (textureLod(u_img, vec2(t0.x,  t0.y),  0.0) * w0.x  +\n"
    "       textureLod(u_img, vec2(t12.x, t0.y),  0.0) * w12.x +\n"
    "       textureLod(u_img, vec2(t3.x,  t0.y),  0.0) * w3.x)  * w0.y +\n"
    "      (textureLod(u_img, vec2(t0.x,  t12.y), 0.0) * w0.x  +\n"
    "       textureLod(u_img, vec2(t12.x, t12.y), 0.0) * w12.x +\n"
    "       textureLod(u_img, vec2(t3.x,  t12.y), 0.0) * w3.x)  * w12.y +\n"
    "      (textureLod(u_img, vec2(t0.x,  t3.y),  0.0) * w0.x  +\n"
    "       textureLod(u_img, vec2(t12.x, t3.y),  0.0) * w12.x +\n"
    "       textureLod(u_img, vec2(t3.x,  t3.y),  0.0) * w3.x)  * w3.y;\n"
    "    pic.a = clamp(pic.a, 0.0, 1.0);\n"
    "    pic.rgb = clamp(pic.rgb, 0.0, pic.a);\n"
    "  }\n"
    "  float edge = 1.0;\n"
    "  float rrmax = max(max(abs(v_rr.x), abs(v_rr.y)), max(abs(v_rr.z), abs(v_rr.w)));\n"
    "  float mr = rrmax * 1.75 * u_scale + 2.0;\n"
    "  if (local_px.x < mr || local_px.x > size_px.x - mr || local_px.y < mr || local_px.y > size_px.y - mr) {\n"
    "    vec2 hs = v_orig_rect.zw * 0.5;\n"
    "    vec2 local_q = local_px / u_scale - hs;\n"
    "    float d;\n"
    "    if (rrmax <= 0.0) {\n"
    "      vec2 q = abs(local_q) - hs;\n"
    "      d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0);\n"
    "    } else {\n"
    "      d = mb_sd_box(local_q, hs, mb_corner_of(local_q, v_rr), 1.0 + 2.0 / u_scale);\n"
    "    }\n"
    "    edge = clamp(0.5 - d * u_scale, 0.0, 1.0);\n"
    "  }\n"
    "  pic.rgb *= v_col.rgb;\n"
    "  o = pic * (v_col.a * edge) * cover;\n"
    "}\n";

static const char *VS_SHADOW =
    "#version 300 es\n"
    "layout(location=0) in vec3 a_quad;\n"
    "uniform highp sampler2D u_inst;\n"
    "uniform int u_base_inst;\n"
    "uniform vec2 u_vp;\n"
    "uniform float u_scale;\n"
    "flat out vec4 v_box;\n"
    "flat out vec4 v_cq;\n"
    "flat out vec4 v_col;\n"
    "flat out vec4 v_rr;\n"
    "flat out vec4 v_sp;\n"
    "flat out vec4 v_qcut;\n"
    "flat out vec4 v_rc;\n"
    "flat out vec4 v_rclip_q;\n"
    "flat out vec4 v_rs;\n"
    "highp float mb_qpx(highp float c, highp float s) {\n"
    "  highp float p = c * s;\n"
    "  if (!(s >= 1.0e-3 && s <= 1.0e4 && abs(p) <= 200000.0)) return p;\n"
    "  return floor(p * 64.0 + 0.5) / 64.0;\n"
    "}\n"
    "void main() {\n"
    "  int inst_i = u_base_inst + gl_InstanceID;\n"
    "  ivec2 inst_at = ivec2((inst_i & 63) << 4, inst_i >> 6);\n"
    "  vec4 a_rect = texelFetch(u_inst, inst_at, 0);\n"
    "  vec4 a_p = texelFetch(u_inst, inst_at + ivec2(1, 0), 0);\n"
    "  vec4 a_color = texelFetch(u_inst, inst_at + ivec2(2, 0), 0);\n"
    "  vec4 a_c2 = texelFetch(u_inst, inst_at + ivec2(3, 0), 0);\n"
    "  vec4 a_clip = texelFetch(u_inst, inst_at + ivec2(4, 0), 0);\n"
    "  vec4 a_rc = texelFetch(u_inst, inst_at + ivec2(6, 0), 0);\n"
    "  vec4 a_rs = texelFetch(u_inst, inst_at + ivec2(7, 0), 0);\n"
    "  vec4 a_rr = texelFetch(u_inst, inst_at + ivec2(9, 0), 0);\n"
    "  vec4 a_rclip = texelFetch(u_inst, inst_at + ivec2(15, 0), 0);\n"
    "  float grow = a_p.w * 3.0 + 2.0;\n"
    "  vec2 pos = a_rect.xy - grow + a_quad.xy * (a_rect.zw + 2.0 * grow);\n"
    "  vec2 qlo = min(a_rect.xy - grow, a_rect.xy + a_rect.zw + grow);\n"
    "  vec2 qhi = max(a_rect.xy - grow, a_rect.xy + a_rect.zw + grow);\n"
    "  float ep = max(1.5, 0.5 * u_scale + 1.0) / max(u_scale, 1.0e-6);\n"
    "  vec4 rc = a_rc;\n"
    "  bool rc_pos = max(max(rc.x, rc.y), max(rc.z, rc.w)) > 0.0;\n"
    "  vec2 r_hi = max(a_rclip.zw, a_rclip.xy);\n"
    "  bool off_clip = a_clip.z < a_clip.x || a_clip.w < a_clip.y ||\n"
    "                  qhi.x < a_clip.x - ep || qlo.x > a_clip.z + ep ||\n"
    "                  qhi.y < a_clip.y - ep || qlo.y > a_clip.w + ep ||\n"
    "                  (rc_pos && (qhi.x < a_rclip.x - ep || qlo.x > r_hi.x + ep || qhi.y < a_rclip.y - ep || qlo.y > r_hi.y + ep));\n"
    "  if (!off_clip && rc_pos &&\n"
    "      qlo.x >= a_rclip.x + ep && qlo.y >= a_rclip.y + ep &&\n"
    "      qhi.x <= a_rclip.z - ep && qhi.y <= a_rclip.w - ep) {\n"
    "    vec4 lim = rc * mix(vec4(1.75), vec4(1.25), step(vec4(1.0), a_rs)) + 1.0;\n"
    "    if (!(qlo.x < a_rclip.x + lim.x && qlo.y < a_rclip.y + lim.x)) rc.x = 0.0;\n"
    "    if (!(qhi.x > a_rclip.z - lim.y && qlo.y < a_rclip.y + lim.y)) rc.y = 0.0;\n"
    "    if (!(qhi.x > a_rclip.z - lim.z && qhi.y > a_rclip.w - lim.z)) rc.z = 0.0;\n"
    "    if (!(qlo.x < a_rclip.x + lim.w && qhi.y > a_rclip.w - lim.w)) rc.w = 0.0;\n"
    "  }\n"
    "  vec2 ndc = vec2(pos.x / u_vp.x * 2.0 - 1.0, 1.0 - pos.y / u_vp.y * 2.0);\n"
    "  gl_Position = off_clip ? vec4(2.0, 2.0, 2.0, 1.0) : vec4(ndc, 0.0, 1.0);\n"
    "  vec2 hs = a_rect.zw * 0.5;\n"
    "  v_box = vec4(a_rect.xy + hs, hs);\n"
    "  v_cq = vec4(mb_qpx(a_clip.x, u_scale), mb_qpx(a_clip.y, u_scale), mb_qpx(a_clip.z, u_scale), mb_qpx(a_clip.w, u_scale));\n"
    "  v_col = vec4(a_color.rgb, 1.0) * a_color.a;\n"
    "  v_rr = a_rr;\n"
    "  float sig = max(a_p.w, 0.25);\n"
    "  v_sp = vec4(sig, 0.5 / (sig * sig), 1.0 / (2.5066282746310002 * sig), 0.7071067811865476 / sig);\n"
    "  v_qcut = vec4(mb_qpx(a_rect.x, u_scale), mb_qpx(a_rect.y, u_scale), a_c2.x, a_c2.y);\n"
    "  v_rc = rc;\n"
    "  v_rclip_q = vec4(mb_qpx(a_rclip.x, u_scale), mb_qpx(a_rclip.y, u_scale), mb_qpx(a_rclip.z, u_scale), mb_qpx(a_rclip.w, u_scale));\n"
    "  v_rs = a_rs;\n"
    "}\n";

static const char *FS_SHADOW =
    "#version 300 es\n"
    "precision highp float;\n"
    "precision highp int;\n"
    "flat in vec4 v_box;\n"
    "flat in vec4 v_cq;\n"
    "flat in vec4 v_col;\n"
    "flat in vec4 v_rr;\n"
    "flat in vec4 v_sp;\n"
    "flat in vec4 v_qcut;\n"
    "flat in vec4 v_rc;\n"
    "flat in vec4 v_rclip_q;\n"
    "flat in vec4 v_rs;\n"
    "uniform float u_scale;\n"
    "uniform float u_top;\n"
    "uniform vec3 u_fc;\n"
    "out vec4 o;\n"
    "#define float2 vec2\n"
    "#define float4 vec4\n"
    MB_CORNER_SL
    "void main() {\n"
    "  vec2 fp = vec2(gl_FragCoord.x + u_fc.x, u_top - (gl_FragCoord.y + u_fc.y));\n"
    "  if (fp.x < v_cq.x || fp.y < v_cq.y || fp.x > v_cq.z || fp.y > v_cq.w) discard;\n"
    "  float cover = 1.0;\n"
    "  float rmax = max(max(v_rc.x, v_rc.y), max(v_rc.z, v_rc.w));\n"
    "  if (rmax > 0.0) {\n"
    "    vec2 cp = fp - v_rclip_q.xy;\n"
    "    vec2 csz = v_rclip_q.zw - v_rclip_q.xy;\n"
    "    float m = rmax * 1.75 * u_scale + 2.0;\n"
    "    if (cp.x < m || cp.x > csz.x - m || cp.y < m || cp.y > csz.y - m) {\n"
    "      float cd = mb_sd_clip(cp / u_scale, vec4(0.0, 0.0, csz / u_scale), v_rc, v_rs, 1.0 + 2.0 / u_scale);\n"
    "      cover = clamp(0.5 - cd * u_scale, 0.0, 1.0);\n"
    "      if (cover <= 0.0) discard;\n"
    "    }\n"
    "  }\n"
    "  vec2 hs = v_box.zw;\n"
    "  vec2 lq = u_fc.z > 0.0 ? (fp - v_qcut.xy) / u_scale - hs : fp / u_scale - v_box.xy;\n"
    "  float rr = min(abs(mb_corner_of(lq, v_rr)), min(hs.x, hs.y));\n"
    "  float sig3 = 3.0 * v_sp.x;\n"
    "  float lo = clamp(-sig3, lq.y - hs.y, lq.y + hs.y);\n"
    "  float hi = clamp( sig3, lq.y - hs.y, lq.y + hs.y);\n"
    "  float st = (hi - lo) * 0.25;\n"
    "  float y = lo + st * 0.5;\n"
    "  float v = 0.0;\n"
    "  float inv2s2 = v_sp.y;\n"
    "  float norm_st = v_sp.z * st;\n"
    "  float k = v_sp.w;\n"
    "  float r2 = rr * rr;\n"
    "  float hy_r = hs.y - rr;\n"
    "  float hx_r = hs.x - rr;\n"
    "  for (int i = 0; i < 4; i++) {\n"
    "    float dy = lq.y - y;\n"
    "    float delta = min(hy_r - abs(dy), 0.0);\n"
    "    float curved = hx_r + sqrt(max(0.0, r2 - delta * delta));\n"
    "    float row = 0.5 * (mb_erf((lq.x + curved) * k) - mb_erf((lq.x - curved) * k));\n"
    "    v += row * exp(-(y * y) * inv2s2) * norm_st;\n"
    "    y += st;\n"
    "  }\n"
    "  if (v_qcut.z > 0.5) {\n"
    "    vec2 q = lq + vec2(0.0, v_qcut.w);\n"
    "    float band = 1.0 + 2.0 / u_scale + max(v_sp.x, 0.5);\n"
    "    float db = mb_sd_box(q, hs, mb_corner_of(q, v_rr), band);\n"
    "    v *= clamp(0.5 + db * u_scale, 0.0, 1.0);\n"
    "  }\n"
    "  o = v_col * v * cover;\n"
    "}\n";

static const char *VS_ATLAS =
    "#version 300 es\n"
    "layout(location=0) in vec3 a_quad;\n"
    "uniform highp sampler2D u_inst;\n"
    "uniform int u_base_inst;\n"
    "uniform vec2 u_vp;\n"
    "uniform float u_scale;\n"
    "flat out vec4 v_rect;\n"
    "flat out vec4 v_cq;\n"
    "flat out vec4 v_col;\n"
    "flat out vec4 v_c2;\n"
    "flat out vec4 v_rr;\n"
    "flat out vec4 v_pad;\n"
    "flat out vec4 v_rc;\n"
    "flat out vec4 v_rclip_q;\n"
    "flat out uvec2 v_rs_pk;\n"
    "flat out vec2 v_qorig;\n"
    "highp float mb_qpx(highp float c, highp float s) {\n"
    "  highp float p = c * s;\n"
    "  if (!(s >= 1.0e-3 && s <= 1.0e4 && abs(p) <= 200000.0)) return p;\n"
    "  return floor(p * 64.0 + 0.5) / 64.0;\n"
    "}\n"
    "void main() {\n"
    "  int inst_i = u_base_inst + gl_InstanceID;\n"
    "  ivec2 inst_at = ivec2((inst_i & 63) << 4, inst_i >> 6);\n"
    "  vec4 a_rect = texelFetch(u_inst, inst_at, 0);\n"
    "  vec4 a_p = texelFetch(u_inst, inst_at + ivec2(1, 0), 0);\n"
    "  vec4 a_color = texelFetch(u_inst, inst_at + ivec2(2, 0), 0);\n"
    "  vec4 a_c2 = texelFetch(u_inst, inst_at + ivec2(3, 0), 0);\n"
    "  vec4 a_clip = texelFetch(u_inst, inst_at + ivec2(4, 0), 0);\n"
    "  vec4 a_pad = texelFetch(u_inst, inst_at + ivec2(5, 0), 0);\n"
    "  vec4 a_rc = texelFetch(u_inst, inst_at + ivec2(6, 0), 0);\n"
    "  vec4 a_rs = texelFetch(u_inst, inst_at + ivec2(7, 0), 0);\n"
    "  vec4 a_rr = texelFetch(u_inst, inst_at + ivec2(9, 0), 0);\n"
    "  vec4 a_rclip = texelFetch(u_inst, inst_at + ivec2(15, 0), 0);\n"
    "  vec2 pos = a_rect.xy + a_quad.xy * a_rect.zw;\n"
    "  vec2 qlo = min(a_rect.xy, a_rect.xy + a_rect.zw);\n"
    "  vec2 qhi = max(a_rect.xy, a_rect.xy + a_rect.zw);\n"
    "  float ep = max(1.5, 0.5 * u_scale + 1.0) / max(u_scale, 1.0e-6);\n"
    "  vec4 rc = a_rc;\n"
    "  bool rc_pos = max(max(rc.x, rc.y), max(rc.z, rc.w)) > 0.0;\n"
    "  vec2 r_hi = max(a_rclip.zw, a_rclip.xy);\n"
    "  bool off_clip = a_clip.z < a_clip.x || a_clip.w < a_clip.y ||\n"
    "                  qhi.x < a_clip.x - ep || qlo.x > a_clip.z + ep ||\n"
    "                  qhi.y < a_clip.y - ep || qlo.y > a_clip.w + ep ||\n"
    "                  (rc_pos && (qhi.x < a_rclip.x - ep || qlo.x > r_hi.x + ep || qhi.y < a_rclip.y - ep || qlo.y > r_hi.y + ep));\n"
    "  if (!off_clip && rc_pos &&\n"
    "      qlo.x >= a_rclip.x + ep && qlo.y >= a_rclip.y + ep &&\n"
    "      qhi.x <= a_rclip.z - ep && qhi.y <= a_rclip.w - ep) {\n"
    "    vec4 lim = rc * mix(vec4(1.75), vec4(1.25), step(vec4(1.0), a_rs)) + 1.0;\n"
    "    if (!(qlo.x < a_rclip.x + lim.x && qlo.y < a_rclip.y + lim.x)) rc.x = 0.0;\n"
    "    if (!(qhi.x > a_rclip.z - lim.y && qlo.y < a_rclip.y + lim.y)) rc.y = 0.0;\n"
    "    if (!(qhi.x > a_rclip.z - lim.z && qhi.y > a_rclip.w - lim.z)) rc.z = 0.0;\n"
    "    if (!(qlo.x < a_rclip.x + lim.w && qhi.y > a_rclip.w - lim.w)) rc.w = 0.0;\n"
    "  }\n"
    "  vec2 ndc = vec2(pos.x / u_vp.x * 2.0 - 1.0, 1.0 - pos.y / u_vp.y * 2.0);\n"
    "  gl_Position = off_clip ? vec4(2.0, 2.0, 2.0, 1.0) : vec4(ndc, 0.0, 1.0);\n"
    "  int kind = int(a_p.y + 0.5);\n"
    "  float mode = kind == 1 ? (a_p.x > 0.5 ? 2.0 : 1.0) : ((a_pad.y != 0.0 || a_pad.z != 0.0) ? -1.0 : 0.0);\n"
    "  v_rect = a_rect;\n"
    "  v_cq = vec4(mb_qpx(a_clip.x, u_scale), mb_qpx(a_clip.y, u_scale), mb_qpx(a_clip.z, u_scale), mb_qpx(a_clip.w, u_scale));\n"
    "  v_col = a_color;\n"
    "  v_c2 = a_c2;\n"
    "  v_rr = a_rr;\n"
    "  v_pad = vec4(a_pad.xyz, mode);\n"
    "  v_rc = rc;\n"
    "  v_rclip_q = vec4(mb_qpx(a_rclip.x, u_scale), mb_qpx(a_rclip.y, u_scale), mb_qpx(a_rclip.z, u_scale), mb_qpx(a_rclip.w, u_scale));\n"
    "  v_rs_pk = uvec2(packSnorm2x16(a_rs.xy), packSnorm2x16(a_rs.zw));\n"
    "  v_qorig = vec2(mb_qpx(a_rect.x, u_scale), mb_qpx(a_rect.y, u_scale));\n"
    "}\n";

static const char *FS_ATLAS =
    "#version 300 es\n"
    "precision highp float;\n"
    "precision highp int;\n"
    "flat in vec4 v_rect;\n"
    "flat in vec4 v_cq;\n"
    "flat in vec4 v_col;\n"
    "flat in vec4 v_c2;\n"
    "flat in vec4 v_rr;\n"
    "flat in vec4 v_pad;\n"
    "flat in vec4 v_rc;\n"
    "flat in vec4 v_rclip_q;\n"
    "flat in uvec2 v_rs_pk;\n"
    "flat in vec2 v_qorig;\n"
    "uniform float u_scale;\n"
    "uniform float u_top;\n"
    "uniform vec3 u_fc;\n"
    "uniform highp sampler2DArray u_atlas;\n"
    "out vec4 o;\n"
    "#define float2 vec2\n"
    "#define float4 vec4\n"
    MB_CORNER_SL
    "void main() {\n"
    "  vec2 fp = vec2(gl_FragCoord.x + u_fc.x, u_top - (gl_FragCoord.y + u_fc.y));\n"
    "  if (fp.x < v_cq.x || fp.y < v_cq.y || fp.x > v_cq.z || fp.y > v_cq.w) discard;\n"
    "  float cover = 1.0;\n"
    "  float rmax = max(max(v_rc.x, v_rc.y), max(v_rc.z, v_rc.w));\n"
    "  if (rmax > 0.0) {\n"
    "    vec2 cp = fp - v_rclip_q.xy;\n"
    "    vec2 csz = v_rclip_q.zw - v_rclip_q.xy;\n"
    "    float m = rmax * 1.75 * u_scale + 2.0;\n"
    "    if (cp.x < m || cp.x > csz.x - m || cp.y < m || cp.y > csz.y - m) {\n"
    "      vec4 rs = vec4(unpackSnorm2x16(v_rs_pk.x), unpackSnorm2x16(v_rs_pk.y));\n"
    "      float cd = mb_sd_clip(cp / u_scale, vec4(0.0, 0.0, csz / u_scale), v_rc, rs, 1.0 + 2.0 / u_scale);\n"
    "      cover = clamp(0.5 - cd * u_scale, 0.0, 1.0);\n"
    "      if (cover <= 0.0) discard;\n"
    "    }\n"
    "  }\n"
    "  float side = float(textureSize(u_atlas, 0).y);\n"
    "  float layer = max(floor(v_c2.y / side), 0.0);\n"
    "  vec2 at = vec2(v_c2.x, v_c2.y - layer * side);\n"
    "  vec2 off = abs(v_rect.zw * u_scale - v_c2.zw);\n"
    "  vec2 r0 = v_rect.xy * u_scale, r0i = floor(r0 + 0.5);\n"
    "  bool exact = max(off.x, off.y) <= 0.05 && max(abs(r0.x - r0i.x), abs(r0.y - r0i.y)) <= 0.05;\n"
    "  bool local_glyph = u_fc.z > 0.0 && v_pad.w > 0.5;\n"
    "  vec2 p = fp / u_scale;\n"
    "  vec2 tex = exact ? floor((local_glyph ? fp : p * u_scale) - r0i) + 0.5\n"
    "      : (local_glyph ? (fp - v_qorig) / (v_rect.zw * u_scale) : (p - v_rect.xy) / v_rect.zw) * v_c2.zw;\n"
    "  vec2 uv = clamp(at + tex, at + 0.5, at + v_c2.zw - 0.5);\n"
    "  float ta = textureLod(u_atlas, vec3(uv / side, layer), 0.0).r;\n"
    "  if (v_pad.w > 1.5) {\n"
    "    float gt = clamp(local_glyph ? (fp.x - v_qorig.x) / max(v_rect.z * u_scale, 1e-6) : (p.x - v_rect.x) / max(v_rect.z, 1e-6), 0.0, 1.0);\n"
    "    vec4 c0 = vec4(v_col.rgb * v_col.a, v_col.a);\n"
    "    vec4 c1 = vec4(v_rr.rgb * v_rr.a, v_rr.a);\n"
    "    o = mix(c0, c1, gt) * ta * cover;\n"
    "  } else if (v_pad.w < -0.5) {\n"
    "    vec2 guv = (p - v_rect.xy) / max(v_rect.zw, vec2(1e-6));\n"
    "    float gt = clamp(v_pad.x + guv.x * v_pad.y + guv.y * v_pad.z, 0.0, 1.0);\n"
    "    vec4 c0 = vec4(v_col.rgb * v_col.a, v_col.a);\n"
    "    vec4 c1 = vec4(v_rr.rgb * v_rr.a, v_rr.a);\n"
    "    vec4 gf = mix(c0, c1, gt);\n"
    "    gf.rgb = clamp(gf.rgb + vec3(mb_dither(p * u_scale) * gf.a / 255.0), vec3(0.0), vec3(gf.a));\n"
    "    o = gf * ta * cover;\n"
    "  } else {\n"
    "    o = vec4(v_col.rgb, 1.0) * (ta * v_col.a) * cover;\n"
    "  }\n"
    "}\n";

static const char *VS_LIQUID_FAST =
    "#version 300 es\n"
    "layout(location=0) in vec3 a_quad;\n"
    "uniform highp sampler2D u_inst;\n"
    "uniform int u_base_inst;\n"
    "uniform vec2 u_vp;\n"
    "uniform float u_scale;\n"
    "uniform highp sampler2D u_bd;\n"
    "uniform vec4 u_map;\n"
    "uniform vec4 u_uvc;\n"
    "uniform highp sampler2D u_ad;\n"
    "uniform vec4 u_ad_box[16];\n"
    "uniform int u_ad_n;\n"
    "const float u_through = 0.0;\n"
    MB_BACKDROP_GLSL
    "vec2 ad_sample(vec2 ac, float fallback_r, bool is_dark_glass, float tint_a) {\n"
    "  if (u_ad_n > 0) {\n"
    "    int best = -1;\n"
    "    float best_d = 1e9;\n"
    "    vec4 best_px = vec4(0.0);\n"
    "    for (int i = 0; i < 16; i++) {\n"
    "      if (i >= u_ad_n) break;\n"
    "      float d = length(ac - u_ad_box[i].xy);\n"
    "      if (d <= 2.0 && d < best_d) {\n"
    "        vec4 px = texelFetch(u_ad, ivec2(i, 0), 0);\n"
    "        int code = int(floor(clamp(px.b, 0.0, 1.0) * 255.0 + 0.5));\n"
    "        bool slot_dark = (code >= 48 && code <= 95);\n"
    "        if (slot_dark != is_dark_glass) continue;\n"
    "        best = i; best_d = d; best_px = px;\n"
    "      }\n"
    "    }\n"
    "    if (best < 0) {\n"
    "      best_d = 1e9;\n"
    "      for (int i = 0; i < 16; i++) {\n"
    "        if (i >= u_ad_n) break;\n"
    "        vec2 diff = abs(ac - u_ad_box[i].xy);\n"
    "        if (diff.x <= u_ad_box[i].z + 2.0 && diff.y <= u_ad_box[i].w + 2.0) {\n"
    "          float d = length(diff);\n"
    "          if (d < best_d) {\n"
    "            vec4 px = texelFetch(u_ad, ivec2(i, 0), 0);\n"
    "            int code = int(floor(clamp(px.b, 0.0, 1.0) * 255.0 + 0.5));\n"
    "            bool slot_dark = (code >= 48 && code <= 95);\n"
    "            if (slot_dark != is_dark_glass) continue;\n"
    "            best = i; best_d = d; best_px = px;\n"
    "          }\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "    if (best >= 0) return vec2(mb_unpack16(best_px.rg), 1.0);\n"
    "  }\n"
    "  float bgL = mb_backdrop_luma_rect(ac, vec2(max(fallback_r, 1.0)), is_dark_glass ? 0.0 : 1.0);\n"
    "  float baseDens = mix(0.404, tint_a, smoothstep(0.405, 0.46, tint_a));\n"
    "  float extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);\n"
    "  if (is_dark_glass) return vec2(smoothstep(0.08, 0.42, bgL) * (1.0 - extra), 0.0);\n"
    "  float c_eq = mix(sqrt(max(bgL, 0.0)), 0.992, pow(extra, 1.35));\n"
    "  float effBgL = c_eq * c_eq;\n"
    "  return vec2((1.0 - smoothstep(0.06, 0.34, effBgL)) * (1.0 - extra), 0.0);\n"
    "}\n"
    "flat out vec4 v_rect;\n"
    "flat out vec4 v_cq;\n"
    "flat out vec4 v_rr;\n"
    "flat out vec4 v_opt;\n"
    "flat out vec4 v_em_tr;\n"
    "flat out vec4 v_mat;\n"
    "flat out vec4 v_reg;\n"
    "flat out vec4 v_ext;\n"
    "flat out vec4 v_ext2;\n"
    "flat out vec4 v_misc;\n"
    "highp float mb_qpx(highp float c, highp float s) {\n"
    "  highp float p = c * s;\n"
    "  if (!(s >= 1.0e-3 && s <= 1.0e4 && abs(p) <= 200000.0)) return p;\n"
    "  return floor(p * 64.0 + 0.5) / 64.0;\n"
    "}\n"
    "void main() {\n"
    "  int inst_i = u_base_inst + gl_InstanceID;\n"
    "  ivec2 inst_at = ivec2((inst_i & 63) << 4, inst_i >> 6);\n"
    "  vec4 a_rect = texelFetch(u_inst, inst_at, 0);\n"
    "  vec4 a_p = texelFetch(u_inst, inst_at + ivec2(1, 0), 0);\n"
    "  vec4 a_color = texelFetch(u_inst, inst_at + ivec2(2, 0), 0);\n"
    "  vec4 a_c2 = texelFetch(u_inst, inst_at + ivec2(3, 0), 0);\n"
    "  vec4 a_clip = texelFetch(u_inst, inst_at + ivec2(4, 0), 0);\n"
    "  vec4 a_pad = texelFetch(u_inst, inst_at + ivec2(5, 0), 0);\n"
    "  vec4 a_rr = texelFetch(u_inst, inst_at + ivec2(9, 0), 0);\n"
    "  vec2 pos = a_rect.xy - 2.0 + a_quad.xy * (a_rect.zw + 4.0);\n"
    "  vec2 qlo = min(a_rect.xy - 2.0, a_rect.xy + a_rect.zw + 2.0);\n"
    "  vec2 qhi = max(a_rect.xy - 2.0, a_rect.xy + a_rect.zw + 2.0);\n"
    "  float ep = max(1.5, 0.5 * u_scale + 1.0) / max(u_scale, 1.0e-6);\n"
    "  bool off_clip = a_clip.z < a_clip.x || a_clip.w < a_clip.y ||\n"
    "                  qhi.x < a_clip.x - ep || qlo.x > a_clip.z + ep ||\n"
    "                  qhi.y < a_clip.y - ep || qlo.y > a_clip.w + ep;\n"
    "  vec2 ndc = vec2(pos.x / u_vp.x * 2.0 - 1.0, 1.0 - pos.y / u_vp.y * 2.0);\n"
    "  gl_Position = off_clip ? vec4(2.0, 2.0, 2.0, 1.0) : vec4(ndc, 0.0, 1.0);\n"
    "  v_rect = a_rect;\n"
    "  v_cq = vec4(mb_qpx(a_clip.x, u_scale), mb_qpx(a_clip.y, u_scale), mb_qpx(a_clip.z, u_scale), mb_qpx(a_clip.w, u_scale));\n"
    "  v_rr = max(max(abs(a_rr.x), abs(a_rr.y)), max(abs(a_rr.z), abs(a_rr.w))) > 0.0 ? a_rr : vec4(a_p.x);\n"
    "  v_opt = vec4(0.0); v_em_tr = vec4(0.0); v_mat = vec4(0.0);\n"
    "  v_reg = vec4(0.0); v_ext = vec4(0.0); v_ext2 = vec4(0.0); v_misc = vec4(0.0);\n"
    "  int vid = int(a_quad.z + 0.5);\n"
    "  if (vid % 3 != 1) {\n"
    "    float halfMinor = max(min(a_rect.z, a_rect.w) * 0.5, 1.0);\n"
    "    float regMix = smoothstep(0.105, 0.305, a_color.a);\n"
    "    bool is_clear = (regMix <= 0.0);\n"
    "    bool is_adaptive = (a_c2.z < -0.5);\n"
    "    bool is_dark = (!is_clear && luma(a_color.rgb) < 0.35);\n"
    "    float clearVeil = is_clear ? smoothstep(0.005, 0.102, a_color.a) : 0.0;\n"
    "    float solidFade = 1.0 - smoothstep(0.88, 0.99, a_color.a);\n"
    "    float rawBevel = abs(a_c2.y);\n"
    "    float rawAmount = max(a_pad.y, 0.0);\n"
    "    float lensScale = min(1.0, halfMinor / max(rawBevel, 0.001));\n"
    "    float bevel = mix(min(rawBevel * lensScale, halfMinor * 0.72), min(rawBevel * 0.90, 0.58 * halfMinor), regMix);\n"
    "    float amount = mix(min(rawAmount * lensScale, halfMinor * 0.58), min(rawAmount * 0.96, 0.88 * halfMinor), regMix);\n"
    "    vec2 ad = (is_adaptive && regMix > 0.0) ? ad_sample(a_rect.xy + a_rect.zw * 0.5, halfMinor * 0.5, is_dark, a_color.a) : vec2(0.0);\n"
    "    vec3 emission;\n"
    "    float transmittance, lift, chromaGain, contourStr, contourDirAmt, bevelShadowStr;\n"
    "    float fogT = 0.0, darkAdGlareW = 0.0, darkMixSaved = 0.0, regExtra = 0.0;\n"
    "    if (is_clear) {\n"
    "      emission = vec3(0.1255 * clearVeil);\n"
    "      transmittance = mix(1.0, 0.95, clearVeil);\n"
    "      lift = 0.0;\n"
    "      chromaGain = mix(1.08, 1.06, clearVeil);\n"
    "      contourStr = 0.0;\n"
    "      contourDirAmt = mix(0.32, 0.77, clearVeil);\n"
    "      bevelShadowStr = 0.0;\n"
    "    } else if (is_adaptive) {\n"
    "      bool is_inverting = (a_p.z < 0.0);\n"
    "      float val = ad.x;\n"
    "      bool ad_slotted = (ad.y > 0.5);\n"
    "      float baseDens = mix(0.404, a_color.a, smoothstep(0.405, 0.46, a_color.a));\n"
    "      if (is_dark) {\n"
    "        float extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);\n"
    "        float denseT = val * solidFade;\n"
    "        fogT = denseT * 0.65;\n"
    "        regExtra = extra;\n"
    "        float darkPow = pow(extra, 1.00);\n"
    "        float darkCPow = pow(extra, 1.05);\n"
    "        float darkBump = 3.5 * smoothstep(0.0, 0.16, extra) * (1.0 - smoothstep(0.22, 0.38, extra));\n"
    "        emission = mix(vec3((34.0 + darkBump) / 255.0), a_color.rgb, pow(extra, 1.5));\n"
    "        float darkTrans = mix(0.59, 0.0, darkPow);\n"
    "        transmittance = mix(darkTrans, min(darkTrans, 0.24), denseT);\n"
    "        lift = mix(mix(0.55, 0.0, extra), 0.10, denseT);\n"
    "        chromaGain = mix(mix(1.05, 0.0, darkCPow), 0.55, denseT);\n"
    "        darkAdGlareW = (1.0 - extra);\n"
    "        contourStr = 0.88; contourDirAmt = 1.0; bevelShadowStr = 0.036;\n"
    "      } else if (is_inverting && ad_slotted) {\n"
    "        float darkMix = val * solidFade;\n"
    "        darkMixSaved = darkMix;\n"
    "        float extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);\n"
    "        float lightPow = pow(extra, 1.35);\n"
    "        float lightBaseDens = mix(0.525, 1.0, lightPow);\n"
    "        regExtra = extra;\n"
    "        float darkPow = pow(extra, 1.00);\n"
    "        float darkCPow = pow(extra, 1.05);\n"
    "        float darkBump = 3.5 * smoothstep(0.0, 0.16, extra) * (1.0 - smoothstep(0.22, 0.38, extra));\n"
    "        vec3 lightEm = mix(vec3(253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0), a_color.rgb, extra) * lightBaseDens;\n"
    "        vec3 darkEm = mix(vec3((34.0 + darkBump) / 255.0), vec3(32.0 / 255.0), pow(extra, 1.5));\n"
    "        float lightLift = mix(0.04, 0.14, smoothstep(0.0, 0.16, extra)) * (1.0 - smoothstep(0.40, 0.95, extra));\n"
    "        emission = mix(lightEm, darkEm, darkMix);\n"
    "        transmittance = mix(1.0 - lightBaseDens, mix(0.59, 0.0, darkPow), darkMix);\n"
    "        lift = mix(lightLift, mix(0.55, 0.0, extra), darkMix);\n"
    "        chromaGain = mix(mix(1.00, 0.0, lightPow), mix(1.05, 0.0, darkCPow), darkMix);\n"
    "        contourStr = mix(0.43, 0.88, darkMix);\n"
    "        contourDirAmt = mix(0.77, 1.0, darkMix);\n"
    "        bevelShadowStr = 0.036;\n"
    "      } else {\n"
    "        float denseT = val * solidFade;\n"
    "        fogT = denseT * 0.60;\n"
    "        float extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);\n"
    "        regExtra = extra;\n"
    "        float lightPow = pow(extra, 1.35);\n"
    "        float lightBaseDens = mix(0.525, 1.0, lightPow);\n"
    "        float lightDens = mix(lightBaseDens, max(lightBaseDens, 0.74), denseT);\n"
    "        float lightLift = mix(0.04, 0.14, smoothstep(0.0, 0.16, extra)) * (1.0 - smoothstep(0.40, 0.95, extra));\n"
    "        emission = mix(vec3(253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0), a_color.rgb, extra) * lightDens;\n"
    "        transmittance = 1.0 - lightDens;\n"
    "        lift = lightLift * (1.0 - 0.5 * denseT);\n"
    "        chromaGain = mix(mix(1.00, 0.0, lightPow), 0.55, denseT);\n"
    "        contourStr = 0.43; contourDirAmt = 0.77; bevelShadowStr = 0.036;\n"
    "      }\n"
    "    } else if (is_dark) {\n"
    "      float darkDens = mix(0.404, a_color.a, smoothstep(0.405, 0.46, a_color.a));\n"
    "      float extra = clamp((darkDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);\n"
    "      regExtra = extra;\n"
    "      float darkPow = pow(extra, 1.00);\n"
    "      float darkCPow = pow(extra, 1.05);\n"
    "      float darkBump = 3.5 * smoothstep(0.0, 0.16, extra) * (1.0 - smoothstep(0.22, 0.38, extra));\n"
    "      emission = mix(vec3((34.0 + darkBump) / 255.0), a_color.rgb, pow(extra, 1.5));\n"
    "      transmittance = mix(0.59, 0.0, darkPow);\n"
    "      lift = mix(0.55, 0.0, extra);\n"
    "      chromaGain = mix(1.05, 0.0, darkCPow);\n"
    "      contourStr = 0.88; contourDirAmt = 1.0; bevelShadowStr = 0.036;\n"
    "    } else {\n"
    "      float baseDens = mix(0.404, a_color.a, smoothstep(0.405, 0.46, a_color.a));\n"
    "      float extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);\n"
    "      regExtra = extra;\n"
    "      float lightPow = pow(extra, 1.35);\n"
    "      float lightDens = mix(0.525, 1.0, lightPow);\n"
    "      emission = mix(vec3(253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0), a_color.rgb, extra) * lightDens;\n"
    "      transmittance = 1.0 - lightDens;\n"
    "      lift = mix(0.04, 0.14, smoothstep(0.0, 0.16, extra)) * (1.0 - smoothstep(0.40, 0.95, extra));\n"
    "      chromaGain = mix(1.00, 0.0, lightPow);\n"
    "      contourStr = 0.43; contourDirAmt = 0.77; bevelShadowStr = 0.036;\n"
    "    }\n"
    "    if (regMix > 0.0 && regMix < 1.0) {\n"
    "      emission = mix(vec3(0.1255), emission, regMix);\n"
    "      transmittance = mix(0.95, transmittance, regMix);\n"
    "      lift = mix(0.0, lift, regMix);\n"
    "      chromaGain = mix(1.06, chromaGain, regMix);\n"
    "      contourStr = mix(0.0, contourStr, regMix);\n"
    "      contourDirAmt = mix(0.77, contourDirAmt, regMix);\n"
    "      bevelShadowStr = mix(0.0, bevelShadowStr, regMix);\n"
    "    }\n"
    "    float regDark = is_dark ? 1.0 : darkMixSaved;\n"
    "    float overlayKnee = smoothstep(0.09, 0.16, regExtra) * regMix * (is_adaptive ? 0.0 : 1.0);\n"
    "    float extDensFade = 1.0 - smoothstep(0.35, 0.85, regExtra);\n"
    "    float extBlur = max(a_p.w, 0.0);\n"
    "    float extRefrSigned = min(a_pad.y, a_pad.y * (1.0 + abs(a_pad.z)));\n"
    "    float extRefrGate = smoothstep(-1.0, 0.0, a_pad.y);\n"
    "    float extMaxReach = (extDensFade > 0.001) ? (max(3.0 * extBlur + extRefrSigned - 2.0, 0.0) * extRefrGate) : 0.0;\n"
    "    float extBlurT = smoothstep(2.0, 10.0, extBlur);\n"
    "    float extBaseValid = smoothstep(1.0, 4.0, extMaxReach) * extDensFade * extRefrGate;\n"
    "    float clearClampW = smoothstep(0.005, 0.102, a_color.a);\n"
    "    float clearVeilR = clearClampW * (1.0 - smoothstep(0.001, 0.008, abs(a_p.w))) * (1.0 - regMix);\n"
    "    v_opt = vec4(a_c2.x, bevel, amount, a_c2.w);\n"
    "    v_em_tr = vec4(emission, transmittance);\n"
    "    v_mat = vec4(lift, chromaGain * abs(a_p.z), bevelShadowStr, contourStr);\n"
    "    v_reg = vec4(regMix, solidFade, fogT, darkAdGlareW);\n"
    "    v_ext = vec4(regDark, regExtra, overlayKnee, extMaxReach);\n"
    "    v_ext2 = vec4(extBlurT, extBaseValid, clearVeil, a_pad.z);\n"
    "    v_misc = vec4(extBlur, contourDirAmt, clearClampW, clearVeilR);\n"
    "  }\n"
    "}\n";

static const char *FS_LIQUID_FAST =
    "#version 300 es\n"
    "precision highp float;\n"
    "precision highp int;\n"
    "flat in vec4 v_rect;\n"
    "flat in vec4 v_cq;\n"
    "flat in vec4 v_rr;\n"
    "flat in vec4 v_opt;\n"
    "flat in vec4 v_em_tr;\n"
    "flat in vec4 v_mat;\n"
    "flat in vec4 v_reg;\n"
    "flat in vec4 v_ext;\n"
    "flat in vec4 v_ext2;\n"
    "flat in vec4 v_misc;\n"
    "uniform float u_scale;\n"
    "uniform float u_top;\n"
    "uniform vec3 u_fc;\n"
    "uniform highp sampler2D u_bd;\n"
    "uniform vec4 u_map;\n"
    "uniform vec4 u_uvc;\n"
    "uniform vec2 u_glight;\n"
    "out vec4 o;\n"
    "#define float2 vec2\n"
    "#define float4 vec4\n"
    MB_CORNER_SL
    "vec3 backdrop(vec2 p) {\n"
    "  return textureLod(u_bd, clamp(p * u_map.xy + u_map.zw, u_uvc.xy, u_uvc.zw), 0.0).rgb;\n"
    "}\n"
    "float luma(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }\n"
    "float sd_rr(vec2 p, vec4 r, vec4 rad) {\n"
    "  vec2 hs = r.zw * 0.5;\n"
    "  return mb_sd_box(p - r.xy - hs, hs, mb_corner_of(p - r.xy - hs, rad), 1e9);\n"
    "}\n"
    "float mb_contour_int(float t, float w) {\n"
    "  float u = clamp(t, 0.0, w);\n"
    "  return u - u * u / (2.0 * w);\n"
    "}\n"
    "float mb_bevel_F(float t, float w0, float L) {\n"
    "  if (t <= w0) return t;\n"
    "  return w0 + L * (1.0 - exp(-(t - w0) / max(L, 0.0001)));\n"
    "}\n"
    "float mb_bevel_cov(float sd_px, float sc, float w0_pt, float L_pt) {\n"
    "  float invS = 1.0 / max(sc, 1.0);\n"
    "  float s0 = max(sd_px - 0.5, 0.0) * invS;\n"
    "  float s1 = max(sd_px + 0.5, 0.0) * invS;\n"
    "  if (s1 <= s0) return 0.0;\n"
    "  return max(sc * (mb_bevel_F(s1, w0_pt, L_pt) - mb_bevel_F(s0, w0_pt, L_pt)), 0.0);\n"
    "}\n"
    "void main() {\n"
    "  vec2 fp = vec2(gl_FragCoord.x + u_fc.x, u_top - (gl_FragCoord.y + u_fc.y));\n"
    "  if (fp.x < v_cq.x || fp.y < v_cq.y || fp.x > v_cq.z || fp.y > v_cq.w) discard;\n"
    "  vec2 p = fp / u_scale;\n"
    "  vec2 hs = v_rect.zw * 0.5;\n"
    "  float halfMinor = max(min(hs.x, hs.y), 1.0);\n"
    "  vec2 ct = v_rect.xy + hs;\n"
    "  vec2 ch = max(hs - vec2(min(hs.x, hs.y)), vec2(0.0));\n"
    "  vec2 extSpineVec = p - clamp(p, ct - ch, ct + ch);\n"
    "  float d;\n"
    "  bool analytic_grad = false;\n"
    "  vec2 a_normal = vec2(0.0);\n"
    "  float hm0 = min(hs.x, hs.y);\n"
    "  float rmax = min(max(max(v_rr.x, v_rr.y), max(v_rr.z, v_rr.w)), hm0);\n"
    "  float reach = ((rmax <= 0.8 * hm0) ? (rmax * 1.25) : min(rmax * 1.75, hm0 * 1.4)) + 0.51;\n"
    "  vec2 rel = p - ct;\n"
    "  vec2 ap = abs(rel);\n"
    "  float dx = ap.x - hs.x;\n"
    "  float dy = ap.y - hs.y;\n"
    "  if (ap.x <= hs.x - reach && dy >= dx + 0.51 && ap.y >= 0.51) {\n"
    "    d = dy;\n"
    "    a_normal = vec2(0.0, rel.y >= 0.0 ? 1.0 : -1.0);\n"
    "    analytic_grad = true;\n"
    "  } else if (ap.y <= hs.y - reach && dx >= dy + 0.51 && ap.x >= 0.51) {\n"
    "    d = dx;\n"
    "    a_normal = vec2(rel.x >= 0.0 ? 1.0 : -1.0, 0.0);\n"
    "    analytic_grad = true;\n"
    "  } else if (ap.x <= hs.x - reach && ap.y <= hs.y - reach) {\n"
    "    d = max(dx, dy);\n"
    "  } else {\n"
    "    d = sd_rr(p, v_rect, v_rr);\n"
    "  }\n"
    "  float sd_px = -d * u_scale;\n"
    "  float materialAlpha = clamp(sd_px + 0.5, 0.0, 1.0);\n"
    "  float edgeW = max(0.90 * u_scale, 2.6);\n"
    "  float outward = -sd_px;\n"
    "  float ext_cov = (outward > -0.5) ? (mb_contour_int(max(outward + 0.5, 0.0), edgeW) - mb_contour_int(max(outward - 0.5, 0.0), edgeW)) : 0.0;\n"
    "  if (materialAlpha < 0.01 && ext_cov < 0.01) discard;\n"
    "  float inward = max(-d, 0.0);\n"
    "  float regMix = v_reg.x;\n"
    "  float solidFade = v_reg.y;\n"
    "  float fogT = v_reg.z;\n"
    "  float darkAdGlareW = v_reg.w;\n"
    "  float clearVeil = v_ext2.z;\n"
    "  float droplet = regMix <= 0.0 ? (1.0 - clearVeil) : 0.0;\n"
    "  bool is_drop = (droplet > 0.001);\n"
    "  float bevel = v_opt.y;\n"
    "  float amount = v_opt.z;\n"
    "  vec2 surfaceNormal = vec2(0.0);\n"
    "  float shortening = 0.0;\n"
    "  vec2 disp = vec2(0.0);\n"
    "  bool need_grad = (inward < max(bevel, 23.0)) || (ext_cov > 0.0) || is_drop;\n"
    "  if (need_grad) {\n"
    "    if (analytic_grad) {\n"
    "      surfaceNormal = a_normal;\n"
    "      shortening = 1.0;\n"
    "    } else {\n"
    "      vec2 grad = vec2(\n"
    "        sd_rr(p + vec2(0.5, 0.0), v_rect, v_rr) - sd_rr(p - vec2(0.5, 0.0), v_rect, v_rr),\n"
    "        sd_rr(p + vec2(0.0, 0.5), v_rect, v_rr) - sd_rr(p - vec2(0.0, 0.5), v_rect, v_rr)\n"
    "      );\n"
    "      float gradLen = length(grad);\n"
    "      surfaceNormal = gradLen > 0.0001 ? grad / gradLen : vec2(0.0);\n"
    "      shortening = sqrt(clamp(gradLen, 0.0, 1.0));\n"
    "    }\n"
    "    if (inward < bevel && bevel > 0.001 && amount > 0.0) {\n"
    "      float bevelX = 1.0 - clamp(inward / bevel, 0.0, 1.0);\n"
    "      float regMag = amount * (1.0 - sqrt(max(1.0 - bevelX * bevelX, 0.0))) * shortening;\n"
    "      float mag = regMag;\n"
    "      if (regMix < 1.0) {\n"
    "        float clearVeilR = v_misc.w;\n"
    "        float clearBevelX = pow(bevelX, mix(1.0, 0.78, clearVeilR));\n"
    "        float clearAmt = amount * mix(1.0, 2.20, clearVeilR);\n"
    "        float clearMag = clearAmt * (1.0 - sqrt(max(1.0 - clearBevelX * clearBevelX, 0.0))) * shortening;\n"
    "        mag = mix(clearMag, regMag, regMix);\n"
    "      }\n"
    "      disp = surfaceNormal * (-mag);\n"
    "    }\n"
    "  }\n"
    "  float pressAmt = 0.0;\n"
    "  float dropHairline = 0.0;\n"
    "  if (is_drop) {\n"
    "    pressAmt = clamp(v_opt.x, 0.0, 1.0);\n"
    "    dropHairline = (1.0 - smoothstep(0.18, 0.62, inward)) * pressAmt;\n"
    "    float bevelX = (bevel > 0.001) ? (1.0 - clamp(inward / bevel, 0.0, 1.0)) : 0.0;\n"
    "    vec2 paraxialDisp = -surfaceNormal * (bevelX * bevelX * 3.6 * pressAmt);\n"
    "    vec2 dropDisp = mix(paraxialDisp, surfaceNormal * 0.85, dropHairline);\n"
    "    float dLen = length(dropDisp);\n"
    "    if (dLen > halfMinor) dropDisp *= (halfMinor / dLen);\n"
    "    disp = mix(disp, dropDisp, droplet);\n"
    "  }\n"
    "  vec3 refractColor;\n"
    "  if (inward >= bevel || abs(v_ext2.w) * (1.0 - regMix) * amount * u_scale <= 0.25) {\n"
    "    refractColor = backdrop(p + disp);\n"
    "  } else {\n"
    "    float ds = v_ext2.w * 0.5 * (1.0 - regMix);\n"
    "    refractColor = vec3(backdrop(p + disp * (1.0 + ds)).r, backdrop(p + disp).g, backdrop(p + disp * (1.0 - ds)).b);\n"
    "  }\n"
    "  if (regMix > 0.001 && fogT > 0.001) {\n"
    "    vec2 fc = p + disp;\n"
    "    float rD = mix(3.2, 4.2, fogT);\n"
    "    vec3 lowC = (refractColor * 2.0 + backdrop(fc + vec2( rD,  rD)) + backdrop(fc + vec2(-rD,  rD)) + backdrop(fc + vec2( rD, -rD)) + backdrop(fc + vec2(-rD, -rD))) * (1.0 / 6.0);\n"
    "    float interior = (bevel > 0.001) ? smoothstep(0.30 * bevel, 0.85 * bevel, inward) : 1.0;\n"
    "    refractColor = mix(refractColor, lowC, interior * (fogT * 0.72) * regMix);\n"
    "  }\n"
    "  vec3 rawRefractColor = refractColor;\n"
    "  vec3 extRimEnv = refractColor;\n"
    "  float extRimValid = 0.0;\n"
    "  float regDark = v_ext.x;\n"
    "  float regExtra = v_ext.y;\n"
    "  float extMaxReach = v_ext.w;\n"
    "  float extBlurT = v_ext2.x;\n"
    "  float extBaseValid = v_ext2.y;\n"
    "  if (regMix > 0.001 && solidFade > 0.001 && extMaxReach > 1.0 && inward < 76.0) {\n"
    "    float extRadLen = length(extSpineVec);\n"
    "    vec2 extRadDir = extRadLen > 0.001 ? extSpineVec / extRadLen : vec2(0.0, 1.0);\n"
    "    float diffTail = exp(-max(inward - 2.0, 0.0) / 30.0) * (1.0 - smoothstep(52.0, 76.0, inward));\n"
    "    float radCenterGate = smoothstep(0.18, 0.55, extRadLen / halfMinor);\n"
    "    float wideGate = smoothstep(4.0, 10.0, v_misc.x) * smoothstep(24.0, 48.0, halfMinor) * diffTail * radCenterGate;\n"
    "    if (wideGate > 0.001) {\n"
    "      vec2 tDir = vec2(-extRadDir.y, extRadDir.x);\n"
    "      float dOutNear = inward + min(mix(10.0, 22.0, extBlurT), extMaxReach * 0.60);\n"
    "      float dOutFar  = inward + min(mix(18.0, 40.0, extBlurT), extMaxReach * 0.88);\n"
    "      float spread   = min(14.0 + 0.36 * inward, extMaxReach * 0.45);\n"
    "      float dBack    = min(mix(10.0, 22.0, extBlurT), extMaxReach * 0.45);\n"
    "      vec3 wideAmb = backdrop(p + extRadDir * dOutNear) * 0.24 + (backdrop(p + extRadDir * dOutFar - tDir * spread) + backdrop(p + extRadDir * dOutFar + tDir * spread)) * 0.32 + backdrop(p - extRadDir * dBack) * 0.12;\n"
    "      float ambDelta = smoothstep(0.008, 0.052, length(wideAmb - refractColor));\n"
    "      float ambY = luma(wideAmb);\n"
    "      vec3 ambCh = wideAmb - vec3(ambY);\n"
    "      float ambChLen = length(ambCh);\n"
    "      float refY = luma(refractColor);\n"
    "      float refChLen = length(refractColor - vec3(refY));\n"
    "      float neutralRefGate = 1.0 - smoothstep(0.06, 0.16, refChLen);\n"
    "      float lightHeadroom = min(refY + 0.036 * diffTail * smoothstep(0.01, 0.08, ambChLen) * neutralRefGate, mix(0.995, 0.945, smoothstep(0.015, 0.08, ambChLen)));\n"
    "      float lightAmbY = clamp(lightHeadroom, 0.0, 0.995);\n"
    "      vec3 lightAmbD = ambCh * mix(1.00, 1.48, diffTail * neutralRefGate);\n"
    "      float sLA = 1.0;\n"
    "      if (lightAmbD.r > 0.0001) sLA = min(sLA, (1.0 - lightAmbY) / lightAmbD.r); else if (lightAmbD.r < -0.0001) sLA = min(sLA, lightAmbY / (-lightAmbD.r));\n"
    "      if (lightAmbD.g > 0.0001) sLA = min(sLA, (1.0 - lightAmbY) / lightAmbD.g); else if (lightAmbD.g < -0.0001) sLA = min(sLA, lightAmbY / (-lightAmbD.g));\n"
    "      if (lightAmbD.b > 0.0001) sLA = min(sLA, (1.0 - lightAmbY) / lightAmbD.b); else if (lightAmbD.b < -0.0001) sLA = min(sLA, lightAmbY / (-lightAmbD.b));\n"
    "      vec3 lightAmbTarget = clamp(vec3(lightAmbY) + lightAmbD * clamp(sLA, 0.0, 1.0), 0.0, 1.0);\n"
    "      float darkAmbY = clamp(mix(refY, ambY, 0.65) + 0.024 * diffTail * smoothstep(0.01, 0.08, ambChLen), 0.0, 0.995);\n"
    "      vec3 darkAmbD = ambCh * mix(0.90, 1.12, diffTail);\n"
    "      float sDA = 1.0;\n"
    "      if (darkAmbD.r > 0.0001) sDA = min(sDA, (1.0 - darkAmbY) / darkAmbD.r); else if (darkAmbD.r < -0.0001) sDA = min(sDA, darkAmbY / (-darkAmbD.r));\n"
    "      if (darkAmbD.g > 0.0001) sDA = min(sDA, (1.0 - darkAmbY) / darkAmbD.g); else if (darkAmbD.g < -0.0001) sDA = min(sDA, darkAmbY / (-darkAmbD.g));\n"
    "      if (darkAmbD.b > 0.0001) sDA = min(sDA, (1.0 - darkAmbY) / darkAmbD.b); else if (darkAmbD.b < -0.0001) sDA = min(sDA, darkAmbY / (-darkAmbD.b));\n"
    "      vec3 darkAmbTarget = clamp(vec3(darkAmbY) + darkAmbD * clamp(sDA, 0.0, 1.0), 0.0, 1.0);\n"
    "      vec3 ambTarget = mix(lightAmbTarget, darkAmbTarget, regDark);\n"
    "      float ambStr = mix(0.48, 0.30, regDark) * neutralRefGate;\n"
    "      refractColor = mix(refractColor, ambTarget, ambStr * wideGate * extBaseValid * solidFade * regMix * ambDelta);\n"
    "    }\n"
    "    if (need_grad && inward < 1.3) {\n"
    "      vec2 rimDirRaw = mix(surfaceNormal, extRadDir, 0.36 * extBlurT);\n"
    "      float rimDirLen = length(rimDirRaw);\n"
    "      vec2 rimDir = rimDirLen > 0.001 ? rimDirRaw / rimDirLen : surfaceNormal;\n"
    "      vec2 pEdge = p + surfaceNormal * inward;\n"
    "      float dRimNear = min(mix(6.5, 18.0, extBlurT), extMaxReach);\n"
    "      float dRimFar  = min(mix(10.0, 38.0, extBlurT), extMaxReach);\n"
    "      extRimEnv = mix(backdrop(pEdge + rimDir * dRimNear), backdrop(pEdge + rimDir * dRimFar), mix(0.42, 0.72, extBlurT));\n"
    "      extRimValid = extBaseValid * shortening;\n"
    "    }\n"
    "  }\n"
    "  float Y = luma(refractColor);\n"
    "  float tintDarkEnv = 1.0 - smoothstep(0.18, 0.55, Y);\n"
    "  float regDarkContour = tintDarkEnv * regDark;\n"
    "  float contourStr = mix(v_mat.w, mix(0.34, 0.85, regDarkContour) * solidFade, regMix);\n"
    "  vec3 emission = v_em_tr.rgb;\n"
    "  float transmittance = v_em_tr.a;\n"
    "  float lift = v_mat.x;\n"
    "  float transLum = clamp(Y * (1.0 + lift * (1.0 - Y)), 0.0, 1.0);\n"
    "  float Lt = clamp(transLum * transmittance, 0.0, 1.0);\n"
    "  float overlayKnee = v_ext.z;\n"
    "  float baseLum = Lt;\n"
    "  float kneeScale = 1.0;\n"
    "  if (overlayKnee > 0.0) {\n"
    "    float darkKneeW = overlayKnee * regDark;\n"
    "    float lightKneeW = overlayKnee * (1.0 - regDark);\n"
    "    float kt = transLum * 2.0;\n"
    "    float kt2 = kt * kt;\n"
    "    float kDenom = 1.0 + kt2 * kt2;\n"
    "    float kInv = pow(kDenom, -0.25);\n"
    "    float Lc = Lt * kInv;\n"
    "    float D = max(transmittance - Lt, 0.0);\n"
    "    float dt = D / 0.205;\n"
    "    float dt2 = dt * dt;\n"
    "    float dInv = pow(1.0 + dt2 * dt2, -0.25);\n"
    "    float Dc = D * dInv;\n"
    "    baseLum = Lt + (Lc - Lt) * darkKneeW + (max(transmittance - Dc, 0.0) - Lt) * lightKneeW;\n"
    "    kneeScale = 1.0 + (pow(kDenom, -0.075) - 1.0) * darkKneeW + (dInv - 1.0) * lightKneeW;\n"
    "  }\n"
    "  vec3 chromaVec = (refractColor - vec3(Y)) * (v_mat.y * kneeScale);\n"
    "  if (darkAdGlareW > 0.001) {\n"
    "    if (baseLum > 0.18) {\n"
    "      float over = baseLum - 0.18;\n"
    "      float capped = 0.18 + 0.115 * (over / (over + 0.115));\n"
    "      float newLum = mix(baseLum, capped, darkAdGlareW);\n"
    "      chromaVec *= (newLum / max(baseLum, 0.0001));\n"
    "      baseLum = newLum;\n"
    "    }\n"
    "    vec3 testRaw = emission + vec3(baseLum) + chromaVec;\n"
    "    float peak = max(testRaw.r, max(testRaw.g, testRaw.b));\n"
    "    if (peak > 0.44) {\n"
    "      float lum0 = luma(emission) + baseLum;\n"
    "      float s = clamp((0.44 - lum0) / max(peak - lum0, 0.0001), 0.0, 1.0);\n"
    "      chromaVec *= mix(1.0, s, darkAdGlareW);\n"
    "    }\n"
    "  }\n"
    "  vec3 transmittedColor = vec3(baseLum) + chromaVec;\n"
    "  vec3 rawBase = emission + transmittedColor;\n"
    "  float maxC = max(rawBase.r, max(rawBase.g, rawBase.b));\n"
    "  vec3 baseColor;\n"
    "  if (v_misc.z >= 1.0) {\n"
    "    baseColor = clamp(rawBase, vec3(0.0), vec3(1.0));\n"
    "  } else {\n"
    "    vec3 legacyBase = rawBase;\n"
    "    if (maxC > 1.0) {\n"
    "      float lumL = clamp(luma(emission) + baseLum, 0.0, 0.999);\n"
    "      float sL = clamp((1.0 - lumL) / max(maxC - lumL, 0.0001), 0.0, 1.0);\n"
    "      legacyBase = vec3(lumL) + (rawBase - vec3(lumL)) * sL;\n"
    "    }\n"
    "    baseColor = mix(clamp(legacyBase, 0.0, 1.0), clamp(rawBase, vec3(0.0), vec3(1.0)), v_misc.z);\n"
    "  }\n"
    "  if (regMix > 0.001 && (maxC > 1.0 || min(rawBase.r, min(rawBase.g, rawBase.b)) < 0.0)) {\n"
    "    float lumR = clamp(luma(emission) + baseLum, 0.001, 0.999);\n"
    "    vec3 dC = rawBase - vec3(lumR);\n"
    "    float s = 1.0;\n"
    "    if (dC.r > 0.0001) s = min(s, (1.0 - lumR) / dC.r); else if (dC.r < -0.0001) s = min(s, lumR / (-dC.r));\n"
    "    if (dC.g > 0.0001) s = min(s, (1.0 - lumR) / dC.g); else if (dC.g < -0.0001) s = min(s, lumR / (-dC.g));\n"
    "    if (dC.b > 0.0001) s = min(s, (1.0 - lumR) / dC.b); else if (dC.b < -0.0001) s = min(s, lumR / (-dC.b));\n"
    "    vec3 regProjected = clamp(vec3(lumR) + dC * clamp(s, 0.0, 1.0), 0.0, 1.0);\n"
    "    float projMix = mix(0.25, mix(0.08, 0.35, regDark), smoothstep(0.08, 0.16, regExtra));\n"
    "    baseColor = mix(baseColor, mix(clamp(rawBase, 0.0, 1.0), regProjected, projMix), regMix);\n"
    "  }\n"
    "  vec2 rn = vec2(0.0);\n"
    "  float tangency = 0.0;\n"
    "  if (need_grad) {\n"
    "    vec2 la = u_glight;\n"
    "    rn = vec2(surfaceNormal.x * la.x + surfaceNormal.y * la.y, -surfaceNormal.x * la.y + surfaceNormal.y * la.x);\n"
    "    tangency = abs(rn.x);\n"
    "  }\n"
    "  vec3 result = baseColor;\n"
    "  if (v_mat.z >= 0.001 && inward < 23.0) {\n"
    "    float lightFacing = -rn.y;\n"
    "    float shadowShift = 6.0 * lightFacing;\n"
    "    float penumbra = 2.0 * shadowShift;\n"
    "    float bevelLeading = penumbra > 0.001 ? smoothstep(0.0, penumbra, inward) : 1.0;\n"
    "    float bevelFalloff = 1.0 - smoothstep(0.0, 16.0, inward - shadowShift);\n"
    "    float wrappedFacing = smoothstep(0.0, 1.0, lightFacing * 0.5 + 0.5);\n"
    "    float bevelDir = mix(1.0, wrappedFacing, 0.5);\n"
    "    result = max(result - transmittedColor * clamp(bevelLeading * bevelFalloff * bevelDir * v_mat.z, 0.0, 1.0), vec3(0.0));\n"
    "  }\n"
    "  if (regMix < 0.999) {\n"
    "    float clearVeilC = v_misc.z;\n"
    "    if (v_opt.x > 0.01 && inward < 6.0) {\n"
    "      float glintProfile = mix(\n"
    "        clamp(1.0 - inward / 1.2, 0.0, 1.0) + 0.21 * clamp(1.0 - inward / 4.8, 0.0, 1.0),\n"
    "        clamp(1.0 - inward / 1.35, 0.0, 1.0) + 0.24 * clamp(1.0 - inward / 5.5, 0.0, 1.0), clearVeilC);\n"
    "      float dirLobe = pow(max(1.0 - tangency, 0.0), mix(0.85, 1.35, clearVeilC));\n"
    "      float lobe = mix(mix(0.30, 0.08, clearVeilC), 1.0, dirLobe);\n"
    "      float glint = clamp(v_opt.x * (0.58 * clearVeilC) * lobe * glintProfile, 0.0, 1.0) * (1.0 - regMix);\n"
    "      float glintLum = (regMix <= 0.0) ? mix(1.85, 1.35, clearVeil) : mix(1.35, 1.6, regMix);\n"
    "      float glintFaceGain = (regMix <= 0.0) ? mix(0.14, 0.25, clearVeil) : mix(0.25, 0.0, regMix);\n"
    "      float glintVib = (regMix <= 0.0) ? mix(2.4, 1.5, clearVeil) : mix(1.5, 2.85, regMix);\n"
    "      float resLum = luma(result);\n"
    "      vec3 glintTarget = vec3(glintLum) + result * glintFaceGain + (result - vec3(resLum)) * glintVib;\n"
    "      result = clamp(mix(result, glintTarget, glint), 0.0, 1.0);\n"
    "    }\n"
    "    float clrWallW = clearVeilC * (1.0 - regMix);\n"
    "    if (clrWallW > 0.001 && inward < 4.0) {\n"
    "      float clrAcross = pow(max(1.0 - rn.y * rn.y, 0.0), 1.8);\n"
    "      float clrInvS = 1.0 / max(u_scale, 1.0);\n"
    "      float clrW0 = mix(max(0.20, 0.50 * clrInvS), max(0.28, 0.75 * clrInvS), clrAcross);\n"
    "      float clrL  = mix(0.06, 0.12, clrAcross);\n"
    "      float clrCov = mb_bevel_cov(sd_px, u_scale, clrW0, clrL);\n"
    "      float clrHair = clamp(clrCov / max(materialAlpha, 0.001), 0.0, 1.0) * clrAcross * clrWallW;\n"
    "      if (clrHair > 0.001) {\n"
    "        vec3 clrEnv = backdrop(p + surfaceNormal * 1.2);\n"
    "        float clrBrightGate = smoothstep(0.55, 0.90, luma(clrEnv)) * 0.55;\n"
    "        result = mix(result, pow(max(clrEnv, vec3(1e-6)), vec3(1.75)) * 0.695, clrHair * clrBrightGate);\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  if (regMix > 0.001 && v_opt.x > 0.01 && inward < 12.0 && solidFade > 0.001) {\n"
    "    float regDarkRim = regDark * tintDarkEnv;\n"
    "    float along = -rn.y;\n"
    "    float lit = max(along, 0.0), opp = max(-along, 0.0);\n"
    "    float lit2 = lit * lit, opp2 = opp * opp;\n"
    "    float diagPos = max(rn.x * rn.y, 0.0) * 2.0, diagNeg = max(-rn.x * rn.y, 0.0) * 2.0;\n"
    "    float regLobe = (lit2 * lit2) + mix(0.96, 0.94, regDark) * (opp2 * opp2) + mix(0.22, 0.30, regDark) * (diagPos * diagPos) + mix(0.18, 0.24, regDark) * (diagNeg * diagNeg) + 0.06 * regDark;\n"
    "    float regCore = exp(-max(0.0, inward - 0.15) / 0.55);\n"
    "    float regTail = mix(exp(-inward / 2.2), exp(-inward / 3.8), regDark);\n"
    "    float resY = luma(result);\n"
    "    float regEase = mix(1.0 / max(1.0 - 0.75 * resY, 0.25), pow(max(1.0 - resY, 0.0), 0.25), regDarkRim);\n"
    "    float regRimGain = clamp(v_opt.x / 0.6, 0.0, 1.5);\n"
    "    float regCoreW = mix(0.21, 0.24, regDark);\n"
    "    float regTailW = mix(0.030, 0.055, regDark);\n"
    "    float lipY = resY;\n"
    "    if (inward < 3.0 && regDarkRim < 0.999) {\n"
    "      vec2 tang = vec2(-surfaceNormal.y, surfaceNormal.x) * 3.0;\n"
    "      float avgBgY = (Y + luma(backdrop(p + disp + tang)) + luma(backdrop(p + disp - tang))) * (1.0 / 3.0);\n"
    "      lipY = clamp(luma(emission) + clamp(avgBgY * (1.0 + lift * (1.0 - avgBgY)) * transmittance, 0.0, 1.0), 0.0, 1.0);\n"
    "    }\n"
    "    float brightLip = smoothstep(0.77, 0.92, lipY) * (1.0 - regDarkRim);\n"
    "    float lipProfile = exp(-max(0.0, inward - 0.70) / 0.55);\n"
    "    float regRim = (regRimGain * regLobe * (regEase * (regCoreW * regCore + regTailW * regTail) + 0.72 * brightLip * lipProfile)) * solidFade * regMix;\n"
    "    float extRimCoreMask = 1.0 - smoothstep(0.55, 0.95, inward);\n"
    "    float extRimW = extRimValid * extRimCoreMask;\n"
    "    vec3 rimSrc = mix(refractColor, extRimEnv, extRimW);\n"
    "    float rimSrcY = luma(rimSrc);\n"
    "    vec3 rimSrcChroma = rimSrc - vec3(rimSrcY);\n"
    "    float rimPeak = max(0.0, max(rimSrcChroma.r, max(rimSrcChroma.g, rimSrcChroma.b)));\n"
    "    vec3 rimTarget = clamp(vec3(1.0 - rimPeak * 0.25 * extRimW) + rimSrcChroma * mix(1.0, mix(1.12, 1.40, regDark), extRimW), 0.0, 1.0);\n"
    "    result = mix(result, rimTarget, clamp(regRim, 0.0, 1.0));\n"
    "    if (extRimValid > 0.001 && inward < 1.2) {\n"
    "      float extRimGate = smoothstep(0.0, 0.6, v_opt.x);\n"
    "      float extDiff = smoothstep(0.02, 0.18, length(extRimEnv - rawRefractColor));\n"
    "      float extLip = exp(-inward / 0.28) * (1.0 - smoothstep(0.65, 1.05, inward));\n"
    "      float extDir = mix(0.62, 1.0, min(abs(rn.y) * 1.15, 1.0));\n"
    "      float extY = luma(extRimEnv);\n"
    "      vec3 extCh = extRimEnv - vec3(extY);\n"
    "      float lightLum = clamp(mix(0.985, extY, mix(0.24, 0.14, extBlurT)), 0.84, 0.985);\n"
    "      vec3 lightD = extCh * mix(0.95, 0.55, extBlurT);\n"
    "      float sL = 1.0;\n"
    "      if (lightD.r > 0.0001) sL = min(sL, (1.0 - lightLum) / lightD.r); else if (lightD.r < -0.0001) sL = min(sL, lightLum / (-lightD.r));\n"
    "      if (lightD.g > 0.0001) sL = min(sL, (1.0 - lightLum) / lightD.g); else if (lightD.g < -0.0001) sL = min(sL, lightLum / (-lightD.g));\n"
    "      if (lightD.b > 0.0001) sL = min(sL, (1.0 - lightLum) / lightD.b); else if (lightD.b < -0.0001) sL = min(sL, lightLum / (-lightD.b));\n"
    "      vec3 extReflLight = clamp(vec3(lightLum) + lightD * clamp(sL, 0.0, 1.0), 0.0, 1.0);\n"
    "      float darkLum = clamp(extY * 1.28 + 0.16, 0.0, 0.90);\n"
    "      vec3 darkD = extCh * mix(2.15, 2.75, extBlurT);\n"
    "      float sD = 1.0;\n"
    "      if (darkD.r > 0.0001) sD = min(sD, (1.0 - darkLum) / darkD.r); else if (darkD.r < -0.0001) sD = min(sD, darkLum / (-darkD.r));\n"
    "      if (darkD.g > 0.0001) sD = min(sD, (1.0 - darkLum) / darkD.g); else if (darkD.g < -0.0001) sD = min(sD, darkLum / (-darkD.g));\n"
    "      if (darkD.b > 0.0001) sD = min(sD, (1.0 - darkLum) / darkD.b); else if (darkD.b < -0.0001) sD = min(sD, darkLum / (-darkD.b));\n"
    "      vec3 extReflDark = clamp(vec3(darkLum) + darkD * clamp(sD, 0.0, 1.0), 0.0, 1.0);\n"
    "      vec3 extRefl = mix(extReflLight, extReflDark, regDark);\n"
    "      float extMixW = clamp(mix(mix(0.65, 0.52, extBlurT), mix(0.88, 0.86, extBlurT), regDark) * extRimGate * extDir * extLip * extDiff * extRimValid * solidFade * regMix, 0.0, 0.90);\n"
    "      result = mix(result, extRefl, extMixW);\n"
    "    }\n"
    "  }\n"
    "  if (is_drop) {\n"
    "    float backdropLuma = clamp(Y, 0.0, 1.0);\n"
    "    float brightBg = smoothstep(0.35, 0.75, backdropLuma);\n"
    "    result = clamp(result + vec3(0.101 * pressAmt * (1.0 - backdropLuma) * (1.0 - dropHairline)), 0.0, 1.0);\n"
    "    float domeScale = clamp(v_rect.w / 38.0, 0.85, 1.35);\n"
    "    float sizeGate = smoothstep(28.0, 36.0, v_rect.w);\n"
    "    float upperFace = smoothstep(0.0, 0.75, -surfaceNormal.y);\n"
    "    float qDome = (inward - 9.2 * domeScale) / (5.6 * domeScale);\n"
    "    float domeEnv = exp(-qDome * qDome) * upperFace * smoothstep(0.65, 1.85, inward);\n"
    "    result *= (1.0 - mix(0.196, 0.086, brightBg) * sizeGate * domeEnv * pressAmt);\n"
    "    float lightSh = smoothstep(0.75, 1.80, inward) * (1.0 - smoothstep(4.5, 8.5, inward)) * upperFace * brightBg * sizeGate;\n"
    "    result *= (1.0 - 0.032 * lightSh * pressAmt);\n"
    "    if (pressAmt > 0.001 && inward < 12.0) {\n"
    "      float lit = max(surfaceNormal.y, 0.0), opp = max(-surfaceNormal.y, 0.0);\n"
    "      float lobe = lit * lit * lit + opp * opp * opp + 0.14;\n"
    "      float insetPt = max(0.0, inward - 0.60);\n"
    "      float ease = pow(max(1.0 - clamp(luma(result), 0.0, 1.0), 0.0), 0.30);\n"
    "      float rimLight = pressAmt * lobe * ease * (0.205 * exp(-insetPt / 0.48) + 0.025 * exp(-insetPt / 1.8)) * (1.0 - dropHairline);\n"
    "      result = mix(result, vec3(1.0), clamp(rimLight, 0.0, 1.0));\n"
    "    }\n"
    "    if (dropHairline > 0.001) {\n"
    "      float across = pow(max(1.0 - surfaceNormal.y * surfaceNormal.y, 0.0), 1.75);\n"
    "      float shade = mix(mix(0.047, 0.161, brightBg), mix(0.063, 0.239, brightBg), across) * pressAmt;\n"
    "      result = max(result - vec3(shade * dropHairline), vec3(0.0));\n"
    "    }\n"
    "  }\n"
    "  result = clamp(result + mb_dither(p * u_scale) / 255.0, 0.0, 1.0);\n"
    "  float extUseCov = ext_cov;\n"
    "  float contourDir = mix(1.0, tangency, v_misc.y);\n"
    "  if (outward > -0.5 && regMix > 0.001 && solidFade > 0.001) {\n"
    "    float extAcross = pow(max(1.0 - rn.y * rn.y, 0.0), mix(1.6, 2.2, regDarkContour));\n"
    "    float extRegDir = mix(mix(0.30, 1.0, extAcross), extAcross, regDarkContour);\n"
    "    float regExtCov = mb_bevel_cov(outward, u_scale, mix(0.28, 0.36, extAcross), mix(0.08, 0.14, extAcross));\n"
    "    extUseCov = mix(ext_cov, regExtCov, regMix);\n"
    "    contourDir = mix(contourDir, extRegDir, regMix);\n"
    "  }\n"
    "  float extA = extUseCov * contourStr * contourDir * v_opt.w;\n"
    "  float visA = materialAlpha * v_opt.w;\n"
    "  o = vec4(result * visA, clamp(visA + extA, 0.0, 1.0));\n"
    "}\n";

static const char *PVS =
    "#version 300 es\n"
    "void main() {\n"
    "  gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0, 0.0, 1.0);\n"
    "}\n";

static const char *PFS =
    "#version 300 es\n"
    "precision highp float;\n"
    "precision highp int;\n"
    "#define float2 vec2\n"
    "#define float4 vec4\n"
    MB_CORNER_SL
    "// The backdrop's passes: u_a.xy the source's texel, u_a.z 1 halving (dual Kawase's down), 2 a Gaussian along u_b.zw\n"
    "// of deviation u_a.w (texels), 7 that Gaussian both ways at once, 8 two halvings at once; u_b.xy the last texel's\n"
    "// centre of what the source holds\n"
    "uniform highp sampler2D u_src;\n"
    "uniform highp sampler2D u_lv1;\n"
    "uniform highp sampler2D u_lv2;\n"
    "uniform highp sampler2D u_lv3;\n"
    "uniform vec4 u_a;\n"
    "uniform vec4 u_b;\n"
    "uniform vec4 u_c[9];\n"
    "out vec4 o;\n"
    "// Explicit taps avoid array constructors rejected by some Mali GLSL ES compilers.\n"
    "vec4 mb_prog_row(vec4 ux, float y, float p1, float p2) {\n"
    "  return texture(u_src, vec2(ux.x, y)) * p2\n"
    "       + texture(u_src, vec2(ux.y, y)) * p1\n"
    "       + texture(u_src, vec2(ux.z, y)) * p1\n"
    "       + texture(u_src, vec2(ux.w, y)) * p2;\n"
    "}\n"
    "// A progressive blur's look at deviation target_px (whole-size pixels) from its levels: u_src whole size, u_lv1..3\n"
    "// each Gaussian to sp^(j/k); under lv1's an exact 3x3 / 7x7 Gaussian of u_src going over to lv1, above it between\n"
    "// the levels by the log of the deviation, at sp or more the top level itself\n"
    "// (half, hf: under lv1's the capture halved, a box of about a pixel's deviation, going over to lv1 by the log of\n"
    "// the deviation; kind 5 lifts the surface beneath through what is sharper still)\n"
    "vec4 mb_prog_pyr(vec2 fc, vec4 m0, vec4 m1, vec4 m2, vec4 m3, float sp, float kf, float target_px, bool hf) {\n"
    "  int ki = int(kf + 0.5);\n"
    "  if (target_px >= sp) {\n"
    "    if (ki <= 1) return texture(u_lv1, clamp(fc * m1.xy, m1.xy * 1.0, m1.zw));\n"
    "    if (ki == 2) return texture(u_lv2, clamp(fc * m2.xy, m2.xy * 2.0, m2.zw));\n"
    "    return texture(u_lv3, clamp(fc * m3.xy, m3.xy * 4.0, m3.zw));\n"
    "  }\n"
    "  float sig1 = pow(sp, 1.0 / kf);\n"
    "  if (target_px <= sig1 || kf <= 1.05) {\n"
    "    if (hf) {\n"
    "      vec4 cb = texture(u_src, clamp(fc * 0.5 * m0.xy, m0.xy * 0.5, m0.zw));\n"
    "      if (target_px <= 1.0 || sig1 <= 1.0) return cb;\n"
    "      return mix(cb, texture(u_lv1, clamp(fc * m1.xy, m1.xy * 1.0, m1.zw)), log(target_px) / log(sig1));\n"
    "    }\n"
    "    vec2 uv0_min = m0.xy * 0.5, uv0_max = m0.zw;\n"
    "    vec2 c_uv = fc * m0.xy;\n"
    "    vec4 g_small;\n"
    "    if (target_px <= 0.01) {\n"
    "      g_small = texture(u_src, clamp(c_uv, uv0_min, uv0_max));\n"
    "    } else if (target_px <= 0.55) {\n"
    "      // Exact separable 3x3 Gaussian via 2x2 bilinear taps (center weight 0.5 split across +-o1)\n"
    "      float inv2 = -0.5 / (target_px * target_px);\n"
    "      float w1 = exp(inv2);\n"
    "      float o1 = w1 / (0.5 + w1);\n"
    "      vec2 ox = vec2(o1, 0.0) * m0.xy;\n"
    "      vec2 oy = vec2(0.0, o1) * m0.xy;\n"
    "      g_small = (texture(u_src, clamp(c_uv - ox - oy, uv0_min, uv0_max)) +\n"
    "                 texture(u_src, clamp(c_uv + ox - oy, uv0_min, uv0_max)) +\n"
    "                 texture(u_src, clamp(c_uv - ox + oy, uv0_min, uv0_max)) +\n"
    "                 texture(u_src, clamp(c_uv + ox + oy, uv0_min, uv0_max))) * 0.25;\n"
    "    } else {\n"
    "      // Exact separable 7x7 Gaussian via 4x4 bilinear taps (zero gaps, zero comb ghosting)\n"
    "      float inv2 = -0.5 / (target_px * target_px);\n"
    "      float w1 = exp(inv2);\n"
    "      float w2 = exp(4.0 * inv2);\n"
    "      float w3 = exp(9.0 * inv2);\n"
    "      float W1 = 0.5 + w1;\n"
    "      float W2 = w2 + w3;\n"
    "      float o1 = w1 / W1;\n"
    "      float o2 = (2.0 * w2 + 3.0 * w3) / max(W2, 1e-6);\n"
    "      float inv_sum = 0.5 / (W1 + W2);\n"
    "      float p1 = W1 * inv_sum;\n"
    "      float p2 = W2 * inv_sum;\n"
    "      vec4 offsets = vec4(-o2, -o1, o1, o2);\n"
    "      vec4 ux = clamp(vec4(c_uv.x) + offsets * m0.x, uv0_min.x, uv0_max.x);\n"
    "      vec4 uy = clamp(vec4(c_uv.y) + offsets * m0.y, uv0_min.y, uv0_max.y);\n"
    "      g_small = mb_prog_row(ux, uy.x, p1, p2) * p2\n"
    "              + mb_prog_row(ux, uy.y, p1, p2) * p1\n"
    "              + mb_prog_row(ux, uy.z, p1, p2) * p1\n"
    "              + mb_prog_row(ux, uy.w, p1, p2) * p2;\n"
    "    }\n"
    "    float blend_lo = min(1.1, sig1 * 0.45);\n"
    "    float bt = clamp((target_px - blend_lo) / max(sig1 - blend_lo, 1e-4), 0.0, 1.0);\n"
    "    float blend1 = bt > 0.0 ? pow(bt, 1.8) : 0.0;\n"
    "    if (blend1 > 0.0) return mix(g_small, texture(u_lv1, clamp(fc * m1.xy, m1.xy * 1.0, m1.zw)), blend1);\n"
    "    return g_small;\n"
    "  }\n"
    "  // three levels (k 3): lv2 at the soft core, 3.25 of 32 (mb_prog_level_px), between lv1 and lv3 by the log of the\n"
    "  // deviation, so a core of lv2 is a level itself, never lv1 mixed in\n"
    "  if (kf > 2.5) {\n"
    "    float sig2 = min(pow(sp, 2.0 / 3.0), max(sig1 * 1.35, sp * 0.1015625));\n"
    "    if (target_px <= sig2) {\n"
    "      return mix(texture(u_lv1, clamp(fc * m1.xy, m1.xy * 1.0, m1.zw)), texture(u_lv2, clamp(fc * m2.xy, m2.xy * 2.0, m2.zw)), clamp(log(target_px / sig1) / max(log(sig2 / sig1), 1e-4), 0.0, 1.0));\n"
    "    }\n"
    "    return mix(texture(u_lv2, clamp(fc * m2.xy, m2.xy * 2.0, m2.zw)), texture(u_lv3, clamp(fc * m3.xy, m3.xy * 4.0, m3.zw)), clamp(log(target_px / sig2) / max(log(sp / sig2), 1e-4), 0.0, 1.0));\n"
    "  }\n"
    "  float lv_u = clamp(1.0 + (kf - 1.0) * log(target_px / sig1) / max(log(sp / sig1), 1e-4), 1.0, kf);\n"
    "  int idx = min(int(floor(lv_u)), ki - 1);\n"
    "  if (idx < 0) idx = 0;\n"
    "  float f = lv_u - float(idx);\n"
    "  vec4 c0, c1;\n"
    "  if (idx == 0) {\n"
    "    c0 = texture(u_src, clamp(fc * m0.xy, m0.xy * 0.5, m0.zw));\n"
    "    c1 = texture(u_lv1, clamp(fc * m1.xy, m1.xy * 1.0, m1.zw));\n"
    "  } else if (idx == 1) {\n"
    "    c0 = texture(u_lv1, clamp(fc * m1.xy, m1.xy * 1.0, m1.zw));\n"
    "    c1 = texture(u_lv2, clamp(fc * m2.xy, m2.xy * 2.0, m2.zw));\n"
    "  } else {\n"
    "    c0 = texture(u_lv2, clamp(fc * m2.xy, m2.xy * 2.0, m2.zw));\n"
    "    c1 = texture(u_lv3, clamp(fc * m3.xy, m3.xy * 4.0, m3.zw));\n"
    "  }\n"
    "  return mix(c0, c1, f);\n"
    "}\n"
    "void main() {\n"
    "  vec2 ts = u_a.xy;\n"
    "  vec2 lo = ts * 0.5, hi = u_b.xy;\n"
    "  if (u_a.z > 7.5) {\n"
    "    // Two halvings at once, for a level a wide Gaussian follows: their kernel (8 texels each way, variance 3.75\n"
    "    // texels) as 4 x 4 bilinear looks, the two nearest texels each way one look, the next two the other, the look\n"
    "    // placed for the same variance\n"
    "    vec2 c = floor(gl_FragCoord.xy) * 4.0 + 2.0;\n"
    "    vec4 o4 = vec4(-3.0333333, -0.9545454, 0.9545454, 3.0333333);\n"
    "    vec4 w4 = vec4(0.15625, 0.34375, 0.34375, 0.15625);\n"
    "    vec4 acc = vec4(0.0);\n"
    "    for (int iy = 0; iy < 4; iy++) {\n"
    "      float uy = clamp((c.y + o4[iy]) * ts.y, lo.y, hi.y);\n"
    "      vec4 row = texture(u_src, vec2(clamp((c.x + o4.x) * ts.x, lo.x, hi.x), uy)) * w4.x +\n"
    "                 texture(u_src, vec2(clamp((c.x + o4.y) * ts.x, lo.x, hi.x), uy)) * w4.y +\n"
    "                 texture(u_src, vec2(clamp((c.x + o4.z) * ts.x, lo.x, hi.x), uy)) * w4.z +\n"
    "                 texture(u_src, vec2(clamp((c.x + o4.w) * ts.x, lo.x, hi.x), uy)) * w4.w;\n"
    "      acc += row * w4[iy];\n"
    "    }\n"
    "    o = acc;\n"
    "    return;\n"
    "  }\n"
    "  if (u_a.z > 6.5) {\n"
    "    // A Gaussian both ways at once, its looks worked out by the host (blur_2d_looks): u_c[4].x of them each way at\n"
    "    // offsets and weights u_c[0..3] ((offset, weight) pairs, the centre's first: mirrored but for it); u_c[4].y 1:\n"
    "    // 4 looks each way at u_c[0] offsets, u_c[1] weights, none mirrored\n"
    "    vec2 uv = gl_FragCoord.xy * ts;\n"
    "    int m = int(u_c[4].x + 0.5);\n"
    "    bool flat4 = u_c[4].y > 0.5;\n"
    "    int taps = flat4 ? 4 : 2 * m - 1;\n"
    "    vec4 acc = vec4(0.0);\n"
    "    float wsum = 0.0;\n"
    "    for (int b = 0; b < 13; b++) {\n"
    "      if (b >= taps) break;\n"
    "      int bi = flat4 ? b : (b + 1) / 2;\n"
    "      vec4 pb = u_c[bi / 2];\n"
    "      float oy = flat4 ? u_c[0][b] : ((bi & 1) == 0 ? pb.x : pb.z);\n"
    "      float wy = flat4 ? u_c[1][b] : ((bi & 1) == 0 ? pb.y : pb.w);\n"
    "      if (!flat4 && (b & 1) == 0 && b > 0) oy = -oy;\n"
    "      vec4 row = vec4(0.0);\n"
    "      float rs = 0.0;\n"
    "      for (int a = 0; a < 13; a++) {\n"
    "        if (a >= taps) break;\n"
    "        int ai = flat4 ? a : (a + 1) / 2;\n"
    "        vec4 pa = u_c[ai / 2];\n"
    "        float ox = flat4 ? u_c[0][a] : ((ai & 1) == 0 ? pa.x : pa.z);\n"
    "        float wx = flat4 ? u_c[1][a] : ((ai & 1) == 0 ? pa.y : pa.w);\n"
    "        if (!flat4 && (a & 1) == 0 && a > 0) ox = -ox;\n"
    "        row += texture(u_src, clamp(uv + vec2(ox, oy) * ts, lo, hi)) * wx;\n"
    "        rs += wx;\n"
    "      }\n"
    "      acc += row / rs * wy;\n"
    "      wsum += wy;\n"
    "    }\n"
    "    o = acc / wsum;\n"
    "    return;\n"
    "  }\n"
    "  if (u_a.z > 5.5) {\n"
    "    vec2 uv = gl_FragCoord.xy * ts;\n"
    "    vec2 dir = u_b.zw * ts;\n"
    "    float sg = u_a.w;\n"
    "    float k = -0.5 / (sg * sg);\n"
    "    vec4 c0 = texture(u_src, clamp(uv, lo, hi));\n"
    "    vec4 oS = c0;\n"
    "    vec3 oL = pow(max(c0.rgb, vec3(0.0)), vec3(2.2));\n"
    "    float wsum = 1.0;\n"
    "    int n = int(ceil(sg * 3.0));\n"
    "    for (int i = 1; i <= 64; i += 2) {\n"
    "      if (i > n) break;\n"
    "      float w1 = exp(float(i * i) * k), w2 = exp(float((i + 1) * (i + 1)) * k);\n"
    "      float w = w1 + w2;\n"
    "      float off = (float(i) * w1 + float(i + 1) * w2) / w;\n"
    "      vec4 cp = texture(u_src, clamp(uv + dir * off, lo, hi));\n"
    "      vec4 cm = texture(u_src, clamp(uv - dir * off, lo, hi));\n"
    "      oS += (cp + cm) * w;\n"
    "      oL += (pow(max(cp.rgb, vec3(0.0)), vec3(2.2)) + pow(max(cm.rgb, vec3(0.0)), vec3(2.2))) * w;\n"
    "      wsum += 2.0 * w;\n"
    "    }\n"
    "    vec4 outS = oS / wsum;\n"
    "    // Separable H+V bright-gated linear-light wide blur: exact for axis-aligned features, mildly directional on diagonals.\n"
    "    vec3 outL = pow(max(oL / wsum, vec3(0.0)), vec3(1.0 / 2.2));\n"
    "    float bw = smoothstep(0.55, 0.82, 0.2126 * outS.r + 0.7152 * outS.g + 0.0722 * outS.b);\n"
    "    o = vec4(mix(outS.rgb, outL, bw), outS.a);\n"
    "    return;\n"
    "  }\n"
    "  if (u_a.z > 4.5) {\n"
    "    vec4 cSharp;\n"
    "    float sg = u_a.w;\n"
    "    if (sg > 0.3) {\n"
    "      vec2 uv = gl_FragCoord.xy * ts;\n"
    "      vec2 dir = u_b.zw * ts;\n"
    "      float k = -0.5 / (sg * sg);\n"
    "      vec4 o_sum = texture(u_src, clamp(uv, lo, hi));\n"
    "      float wsum = 1.0;\n"
    "      int n = int(ceil(sg * 3.0));\n"
    "      for (int i = 1; i <= 64; i += 2) {\n"
    "        if (i > n) break;\n"
    "        float w1 = exp(float(i * i) * k), w2 = exp(float((i + 1) * (i + 1)) * k);\n"
    "        float w = w1 + w2;\n"
    "        float off = (float(i) * w1 + float(i + 1) * w2) / w;\n"
    "        o_sum += (texture(u_src, clamp(uv + dir * off, lo, hi)) + texture(u_src, clamp(uv - dir * off, lo, hi))) * w;\n"
    "        wsum += 2.0 * w;\n"
    "      }\n"
    "      cSharp = o_sum / wsum;\n"
    "    } else if (u_c[4].w > 0.001) {\n"
    "      vec2 uv = gl_FragCoord.xy * ts;\n"
    "      vec2 ox = vec2(u_c[4].w, 0.0) * ts;\n"
    "      vec2 oy = vec2(0.0, u_c[4].w) * ts;\n"
    "      cSharp = (texture(u_src, clamp(uv - ox - oy, lo, hi)) +\n"
    "                texture(u_src, clamp(uv + ox - oy, lo, hi)) +\n"
    "                texture(u_src, clamp(uv - ox + oy, lo, hi)) +\n"
    "                texture(u_src, clamp(uv + ox + oy, lo, hi))) * 0.25;\n"
    "    } else {\n"
    "      cSharp = texture(u_src, clamp(gl_FragCoord.xy * ts, lo, hi));\n"
    "    }\n"
    "    vec4 cWide = texture(u_lv3, clamp(gl_FragCoord.xy * u_c[5].xy, u_c[5].zw * 0.5, u_c[4].xy));\n"
    "    o = mix(cWide, cSharp, u_c[4].z);\n"
    "    return;\n"
    "  }\n"
    "  if (u_a.z > 3.5) {\n"
    "    // (half (u_c[3].z 2): the slot's texel two of the capture's pixels each way; under a pixel's deviation the box\n"
    "    // (u_src, the capture halved: about a pixel's, read back at whole size), the surface beneath the glass showing\n"
    "    // through what is sharper still (kind 5's lift); from it to lv[1] by the log of the deviation, as between levels)\n"
    "    bool hf = u_c[3].z > 1.5;\n"
    "    vec2 fc = gl_FragCoord.xy * (hf ? 2.0 : 1.0);\n"
    "    vec2 p = u_c[0].xy + fc * u_c[0].zw;\n"
    "    float ramp = 1.0;\n"
    "    if (u_c[1].y != 0.0) ramp *= clamp((p.y - u_c[1].x) / abs(u_c[1].y), 0.0, 1.0);\n"
    "    if (u_c[1].w != 0.0) ramp *= clamp((u_c[1].z - p.y) / abs(u_c[1].w), 0.0, 1.0);\n"
    "    if (u_c[2].y != 0.0) ramp *= clamp((p.x - u_c[2].x) / abs(u_c[2].y), 0.0, 1.0);\n"
    "    if (u_c[2].w != 0.0) ramp *= clamp((u_c[2].z - p.x) / abs(u_c[2].w), 0.0, 1.0);\n"
    "    float sp = max(u_c[3].x, 1.0);\n"
    "    float kf = u_c[3].y;\n"
    "    vec4 m0 = u_c[4], m1 = u_c[5], m2 = u_c[6], m3 = u_c[7];\n"
    "    if (kf < 0.5) { o = texture(u_src, clamp(fc * m0.xy, m0.xy * 0.5, m0.zw)); return; }\n"
    "    float r = clamp(ramp, 0.0, 1.0);\n"
    "    if (r <= 0.0) {\n"
    "      o = texture(u_src, clamp(fc * (hf ? 0.5 : 1.0) * m0.xy, m0.xy * 0.5, m0.zw));\n"
    "      return;\n"
    "    }\n"
    "    // UIScrollEdgeEffect.soft: the mask m, easeInEaseOut (0.52 smoothstep + 0.48 smootherstep, within 1/255), drives\n"
    "    // two Gaussians from the same levels, a core of 3.25/32 of the deviation (lv2 whole) under the whole deviation (lv3;\n"
    "    // with fewer levels sp sqrt(m)), the halo 0.60 m of it; whole (r 1) the core still shows: no seam where the ramp tops out\n"
    "    float s3 = r * r * (3.0 - 2.0 * r);\n"
    "    float s5 = r * r * r * (r * (r * 6.0 - 15.0) + 10.0);\n"
    "    float m = 0.52 * s3 + 0.48 * s5;\n"
    "    float core_px = sp * 0.1015625 * m;\n"
    "    float w_halo = 0.60 * m;\n"
    "    vec4 c_core = mb_prog_pyr(fc, m0, m1, m2, m3, sp, kf, core_px, hf);\n"
    "    vec4 c_halo = kf > 2.5 ? texture(u_lv3, clamp(fc * m3.xy, m3.xy * 4.0, m3.zw)) : mb_prog_pyr(fc, m0, m1, m2, m3, sp, kf, sp * sqrt(m), hf);\n"
    "    // (half: the frosted program lifts all of this over the sharp surface beneath by mix(l_core, 1, w_halo), l_core\n"
    "    // what a Gaussian of the core takes of detail 3 pixels across; the halo mixed in by w_halo over that lift, so that\n"
    "    // lifted it is w_halo of what shows, as at whole size)\n"
    "    float w_mix = w_halo;\n"
    "    if (hf) {\n"
    "      float t_core = min(sp * 0.1015625 * m, 1.0);\n"
    "      float l_core = (1.0 - exp(-2.1932 * t_core * t_core)) / (1.0 - exp(-2.1932));\n"
    "      float lift = mix(l_core, 1.0, w_halo);\n"
    "      w_mix = lift > 1e-6 ? clamp(w_halo / lift, 0.0, 1.0) : 0.0;\n"
    "    }\n"
    "    o = mix(c_core, c_halo, w_mix);\n"
    "    return;\n"
    "  }\n"
    "  if (u_a.z > 2.5) {\n"
    "    vec2 p = u_c[0].xy + gl_FragCoord.xy * u_c[0].zw;\n"
    "    p = mb_contained_point(p, u_c[1], u_c[2], u_c[3], u_c[4], u_c[5], u_c[6], u_c[7], u_c[8], u_c[0].z);\n"
    "    o = texture(u_src, clamp((p - u_c[0].xy) / u_c[0].zw * ts, lo, hi));\n"
    "    return;\n"
    "  }\n"
    "  if (u_a.z < 1.5) {\n"
    "    vec2 uv = gl_FragCoord.xy * 2.0 * ts;\n"
    "    vec4 s = texture(u_src, clamp(uv, lo, hi)) * 4.0;\n"
    "    s += texture(u_src, clamp(uv - ts, lo, hi));\n"
    "    s += texture(u_src, clamp(uv + ts, lo, hi));\n"
    "    s += texture(u_src, clamp(uv + vec2(ts.x, -ts.y), lo, hi));\n"
    "    s += texture(u_src, clamp(uv + vec2(-ts.x, ts.y), lo, hi));\n"
    "    o = s / 8.0;\n"
    "    return;\n"
    "  }\n"
    "  vec2 uv = gl_FragCoord.xy * ts;\n"
    "  vec2 dir = u_b.zw * ts;\n"
    "  float sg = u_a.w;\n"
    "  float k = -0.5 / (sg * sg);\n"
    "  vec4 s = texture(u_src, clamp(uv, lo, hi));\n"
    "  float wsum = 1.0;\n"
    "  int n = int(ceil(sg * 3.0));\n"
    "  for (int i = 1; i <= 64; i += 2) {\n"
    "    if (i > n) break;\n"
    "    float w1 = exp(float(i * i) * k), w2 = exp(float((i + 1) * (i + 1)) * k);\n"
    "    float w = w1 + w2;\n"
    "    float off = (float(i) * w1 + float(i + 1) * w2) / w;\n"
    "    s += (texture(u_src, clamp(uv + dir * off, lo, hi)) + texture(u_src, clamp(uv - dir * off, lo, hi))) * w;\n"
    "    wsum += 2.0 * w;\n"
    "  }\n"
    "  o = s / wsum;\n"
    "}\n";

static const char *AD_PEAK_FS =
    "#version 300 es\n"
    "precision highp float;\n"
    "precision highp int;\n"
    "uniform highp sampler2D u_bd;\n"
    "uniform vec4 u_map;\n"
    "uniform vec4 u_uvc;\n"
    "uniform vec4 u_box;\n"
    "out vec4 o;\n"
    "float mb_ink_luma(vec3 c) { return dot(c * c, vec3(0.2126, 0.7152, 0.0722)); }\n"
    "void main() {\n"
    "  int lx = int(gl_FragCoord.x);\n"
    "  vec2 c = u_box.xy, h = u_box.zw;\n"
    "  float peak = 0.0;\n"
    "  if (u_uvc.z > u_uvc.x && u_uvc.w > u_uvc.y) {\n"
    "    float rx = max(h.x - 4.0, 0.0);\n"
    "    float ry = max(h.y - 4.0, 0.0);\n"
    "    int nx = rx > 0.0 ? int(clamp(ceil(rx / 8.0), 1.0, 64.0)) : 0;\n"
    "    int ny = ry > 0.0 ? int(clamp(ceil(ry / 8.0), 1.0, 8.0)) : 0;\n"
    "    float sx = nx > 0 ? rx / float(nx) : 0.0;\n"
    "    float sy = ny > 0 ? ry / float(ny) : 0.0;\n"
    "    for (int iy = 0; iy <= 16; iy++) {\n"
    "      if (iy > ny * 2) break;\n"
    "      float py = c.y + float(iy - ny) * sy;\n"
    "      for (int ix = lx; ix <= 128; ix += 32) {\n"
    "        if (ix > nx * 2) break;\n"
    "        float px = c.x + float(ix - nx) * sx;\n"
    "        vec2 guv = vec2(px, py) * u_map.xy + u_map.zw;\n"
    "        if (guv.x >= u_uvc.x && guv.x <= u_uvc.z && guv.y >= u_uvc.y && guv.y <= u_uvc.w) {\n"
    "          float y = mb_ink_luma(clamp(texture(u_bd, guv).rgb, 0.0, 1.0));\n"
    "          if (y > peak) {\n"
    "            peak = y;\n"
    "            if (peak >= 0.08) break;\n"
    "          }\n"
    "        }\n"
    "      }\n"
    "      if (peak >= 0.08) break;\n"
    "    }\n"
    "  }\n"
    "  o = vec4(clamp(peak, 0.0, 1.0), 0.0, 0.0, 1.0);\n"
    "}\n";

static const char *AD_FS =
    "#version 300 es\n"
    "precision highp float;\n"
    "precision highp int;\n"
    "uniform highp sampler2D u_bd;\n"
    "uniform highp sampler2D u_prev;\n"
    "uniform highp sampler2D u_peak;\n"
    "uniform vec4 u_map;\n"
    "uniform vec4 u_uvc;\n"
    "uniform vec4 u_box;\n"
    "uniform vec4 u_param;\n"
    "out vec4 o;\n"
    "float luma(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }\n"
    "float mb_ink_luma(vec3 c) { return dot(c * c, vec3(0.2126, 0.7152, 0.0722)); }\n"
    "float mb_unpack16(vec2 rg) {\n"
    "  float hi = floor(clamp(rg.x, 0.0, 1.0) * 255.0 + 0.5);\n"
    "  float lo = floor(clamp(rg.y, 0.0, 1.0) * 255.0 + 0.5);\n"
    "  return (hi * 256.0 + lo) / 65535.0;\n"
    "}\n"
    "vec2 mb_pack16(float v) {\n"
    "  float q = floor(clamp(v, 0.0, 1.0) * 65535.0 + 0.5);\n"
    "  float hi = floor(q / 256.0);\n"
    "  float lo = q - hi * 256.0;\n"
    "  return vec2(hi / 255.0, lo / 255.0);\n"
    "}\n"
    "void main() {\n"
    "  float is_dark = u_param.x;\n"
    "  bool is_inverting = u_param.y > 3.5;\n"
    "  float p1 = u_param.y - (is_inverting ? 4.0 : 0.0);\n"
    "  bool is_through = p1 > 1.5;\n"
    "  float is_new = p1 - (is_through ? 2.0 : 0.0);\n"
    "  float dt = u_param.z;\n"
    "  float hole_y = (is_dark > 0.5) ? 0.0 : 1.0;\n"
    "  vec2 c = u_box.xy, h = u_box.zw;\n"
    "  float sum = 0.0, mx1 = -1.0, mx2 = -1.0, mn1 = 2.0, mn2 = 2.0;\n"
    "  for (int iy = -1; iy <= 1; iy++) {\n"
    "    float py = c.y + float(iy) * (h.y * 0.60);\n"
    "    for (int ix = -2; ix <= 2; ix++) {\n"
    "      float px = c.x + float(ix) * (h.x * 0.38);\n"
    "      vec2 uv = clamp(vec2(px, py) * u_map.xy + u_map.zw, u_uvc.xy, u_uvc.zw);\n"
    "      vec4 smp = texture(u_bd, uv);\n"
    "      float a = is_through ? clamp(smp.a, 0.0, 1.0) : 1.0;\n"
    "      float y = mb_ink_luma(clamp(smp.rgb + vec3((1.0 - a) * hole_y), 0.0, 1.0));\n"
    "      sum += y;\n"
    "      if (y > mx1) { mx2 = mx1; mx1 = y; } else if (y > mx2) { mx2 = y; }\n"
    "      if (y < mn1) { mn2 = mn1; mn1 = y; } else if (y < mn2) { mn2 = y; }\n"
    "    }\n"
    "  }\n"
    "  float bgL = (sum - mx1 - mx2 - mn1 - mn2) / 11.0;\n"
    "  int sid = int(u_param.w + 0.5);\n"
    "  vec4 prev = texelFetch(u_prev, ivec2(sid, 0), 0);\n"
    "  float prevT = mb_unpack16(prev.rg);\n"
    "  float latch, target;\n"
    "  float slot_tint_a = (is_dark > 0.5) ? max(is_dark - (is_dark > 1.5 ? 2.0 : 1.0), 0.0) : max(-is_dark, 0.0);\n"
    "  if (is_dark > 0.5) {\n"
    "    float baseDens = mix(0.404, slot_tint_a, smoothstep(0.405, 0.46, slot_tint_a));\n"
    "    float extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);\n"
    "    target = smoothstep(0.08, 0.42, bgL) * (1.0 - extra);\n"
    "    latch = 64.0 / 255.0;\n"
    "  } else {\n"
    "    float baseDens = mix(0.404, slot_tint_a, smoothstep(0.405, 0.46, slot_tint_a));\n"
    "    float extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);\n"
    "    float c_eq = mix(sqrt(max(bgL, 0.0)), 0.992, pow(extra, 1.35));\n"
    "    float effBgL = c_eq * c_eq;\n"
    "    float q = floor(extra * 46.0 + 0.5);\n"
    "    if (is_inverting) {\n"
    "      int pcode = int(floor(clamp(prev.b, 0.0, 1.0) * 255.0 + 0.5));\n"
    "      bool prev_dark = (is_new <= 0.5) && (pcode > 208);\n"
    "      bool on = prev_dark ? (effBgL <= 0.21) : (effBgL < 0.14);\n"
    "      target = on ? 1.0 : 0.0;\n"
    "      latch = on ? ((255.0 - q) / 255.0) : ((160.0 + q) / 255.0);\n"
    "    } else {\n"
    "      target = (1.0 - smoothstep(0.06, 0.34, effBgL)) * (1.0 - extra);\n"
    "      latch = q / 255.0;\n"
    "    }\n"
    "  }\n"
    "  float nextT;\n"
    "  if (is_new > 0.5 || dt >= 1.0 || slot_tint_a >= 0.88) nextT = target;\n"
    "  else if (dt <= 0.0) nextT = prevT;\n"
    "  else {\n"
    "    nextT = mix(prevT, target, 1.0 - exp(-dt / 0.070));\n"
    "    if (abs(nextT - target) < 0.003) nextT = target;\n"
    "  }\n"
    "  float outBgL = bgL;\n"
    "  if (is_dark > 0.5) {\n"
    "    outBgL = max(bgL, mx1);\n"
    "    if (outBgL < 0.08 && u_uvc.z > u_uvc.x && u_uvc.w > u_uvc.y) {\n"
    "      ivec2 psz = textureSize(u_peak, 0);\n"
    "      if (psz.x >= 32 && sid < psz.y) {\n"
    "        for (int lx = 0; lx < 32; lx++) {\n"
    "          float y = texelFetch(u_peak, ivec2(lx, sid), 0).r;\n"
    "          if (y > outBgL) {\n"
    "            outBgL = y;\n"
    "            if (outBgL >= 0.08) break;\n"
    "          }\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  o = vec4(mb_pack16(nextT), latch, clamp(outBgL, 0.0, 1.0));\n"
    "}\n";

// The state of bare adaptive words over time (veil_run_updates): each slot's texel tracks which side of grey its words
// sit on (g: 1 dark) and how far short of 4.5:1 what is behind them leaves them (r), eased towards what is behind them
// now over u_param.w seconds; a slot new takes it at once (a = 1: kept).
static const char *VEIL_FS =
    "#version 300 es\n"
    "precision highp float;\n"
    "precision highp int;\n"
    "uniform highp sampler2D u_bd;\n"
    "uniform highp sampler2D u_prev;\n"
    "uniform vec4 u_map;\n"
    "uniform vec4 u_uvc;\n"
    "uniform vec4 u_box;\n"
    "uniform vec4 u_ink;\n"
    "uniform vec4 u_param;\n"
    "out vec4 o;\n"
    "vec3 backdrop(vec2 p) {\n"
    "  return textureLod(u_bd, clamp(p * u_map.xy + u_map.zw, u_uvc.xy, u_uvc.zw), 0.0).rgb;\n"
    "}\n"
    "float luma(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }\n"
    MB_BARE_INK_GLSL
    "void main() {\n"
    "  vec3 r = mb_backdrop_wcag_range(u_box.xy, max(u_box.zw, vec2(1.0)));\n"
    "  vec3 ink = mb_bare_ink_pick(u_ink.rgb, r);\n"
    "  float yi = mb_wcag_luma(ink);\n"
    "  float cr = yi < r.x ? (r.y + 0.05) / (yi + 0.05) : (yi + 0.05) / (r.z + 0.05);\n"
    "  vec2 want = vec2(1.0 - smoothstep(2.0, 4.5, cr), luma(ink) < 0.5 ? 1.0 : 0.0);\n"
    "  vec4 prev = texelFetch(u_prev, ivec2(int(u_param.z + 0.5), 0), 0);\n"
    "  float k = (u_param.x > 0.5 || prev.a < 0.5) ? 1.0 : (u_param.y <= 0.0 ? 0.0 : 1.0 - exp(-u_param.y / u_param.w));\n"
    "  vec2 now = mix(prev.rg, want, k);\n"
    "  // (kept in 8 bits: a step under half of one is lost, so within three of where it goes it is there)\n"
    "  if (abs(now.x - want.x) < 0.013) now.x = want.x;\n"
    "  if (abs(now.y - want.y) < 0.013) now.y = want.y;\n"
    "  o = vec4(now, 0.0, 1.0);\n"
    "}\n";

// The main programs' one attribute, the quad's six vertices (corner x, y and the vertex's number: quad_vbo); their
// instances 16 RGBA32F texels each, 64 to a row of inst_tex (MB_INST_TEX_W wide, inst_tex_rows tall, on unit 7); a
// blur layer's composite drawn from one of bl_comp_ring (one instance) so inst_tex is written once a frame.
// Each frame writes the next of MB_INST_RING textures (inst_tex_ring, inst_tex the frame's), each composite the next of
// MB_BL_COMP_RING: a texture written again only that many frames (composites) later, so the frames still in flight on
// the GPU are, as a rule, done reading it by then and a driver neither waits for them nor copies the texture (a write
// after a read of an immutable texture in place). No fence: the ring defers reuse, it does not forbid it.
#define MB_INST_TEX_W 1024
#define MB_INST_RING 4
#define MB_BL_COMP_RING 8
_Static_assert(MB_INST == 64, "an instance is 16 texels of inst_tex");
_Static_assert((MB_INST_RING & (MB_INST_RING - 1)) == 0, "MB_INST_RING a power of two");
_Static_assert((MB_BL_COMP_RING & (MB_BL_COMP_RING - 1)) == 0, "MB_BL_COMP_RING a power of two");
static GLuint quad_vbo, inst_tex;
static int inst_tex_rows;
static GLuint inst_tex_ring[MB_INST_RING], bl_comp_ring[MB_BL_COMP_RING];
static int inst_tex_rows_ring[MB_INST_RING];
static int inst_tex_slot, bl_comp_slot;
static GLint gl_max_2d = 2048;
static GLuint vao, atlas, catlas, post, ad_prog, ad_peak_prog, veil_prog;
// (the bare words' state, ping-pong: veil_cur the one now)
static GLuint veil_tex[2], veil_fb[2];
static int veil_cur;
// how many pages each atlas has (the GL thread's: what its texture has, read by the app's thread too), what stands in a
// sampler2D unit nothing is bound to (an instance with no picture: 1 texel, clear), where pages fail to be made (the most
// there are then), and how many layers the context's arrays take (asked as it is made: gl_setup)
static _Atomic int gl_atlas_have[2] = {1, 1};
static _Atomic int gl_atlas_side[2] = {MB_ATLAS, MB_ATLAS_COLOR};
static GLuint stand_tex, stand_catlas;
static GLint gl_max_3d;
// Only the drawing thread needs the physical size. Page offsets always use gl_atlas_side.
static int gl_atlas_tex_side[2];
static uint64_t gl_atlas_written_plots[2][MB_ATLAS_PAGES_MOST];
static _Atomic int gl_atlas_fail_most[2];
static _Atomic int gl_atlas_layers_most = 256;

static inline int gl_atlas_side_for(int colour) {
  int s = gl_atlas_side[colour ? 1 : 0];
  return s > 0 ? s : (colour ? MB_ATLAS_COLOR : MB_ATLAS);
}
// a ground's flat middle (bands.h mb_pieces), and where its window's size goes
static GLuint prog_flat;
static GLint uf_vp, uf_base_inst = -1;
static GLuint prog_rect;
static GLint ur_vp = -1, ur_scale = -1, ur_top = -1, ur_fc = -1, ur_base_inst = -1;
static GLuint prog_grad;
static GLint ug_vp = -1, ug_scale = -1, ug_top = -1, ug_fc = -1, ug_base_inst = -1;
static GLuint prog_pic;
static GLint up_vp = -1, up_scale = -1, up_top = -1, up_fc = -1, up_base_inst = -1;
static GLuint prog_shadow;
static GLint us_vp = -1, us_scale = -1, us_top = -1, us_fc = -1, us_base_inst = -1;
static GLuint prog_atlas;
static GLint ua_vp = -1, ua_scale = -1, ua_top = -1, ua_fc = -1, ua_base_inst = -1;
static GLint pu_src, pu_lv1, pu_lv2, pu_lv3, pu_a, pu_b, pu_c;
static GLint adu_bd, adu_prev, adu_peak, adu_map, adu_uvc, adu_box, adu_param;
static GLint adpu_bd, adpu_map, adpu_uvc, adpu_box;
static GLint vlu_bd, vlu_prev, vlu_map, vlu_uvc, vlu_box, vlu_ink, vlu_param;

static int fast_rect_enabled(void) {
  static int enabled = -1;
  if (enabled < 0) {
    const char *e = invar_getenv("INVAR_FAST_RECT");
    enabled = (e && e[0] == '0' && e[1] == '\0') ? 0 : 1;
  }
  return enabled;
}

// Whether the box (x0, y0)-(x1, y1) keeps clear of the corners of the rounded clip `c` (radii `r`, squircle `s`) by
// `pad`, as the vertex shader's rc / orc zeroing finds it: each comparison put the way a NaN fails it, and a rounded
// clip with any edge, radius or squircle not finite not clear (the general program then drawing it as the shaders do).
static int mb_rect_avoids_clip_corners(float x0, float y0, float x1, float y1,
                                       const float *c, const float *r, const float *s, float pad) {
  if (!(isfinite(pad) && pad >= 0.0f)) return 0;
  if (r[0] <= 0.0f && r[1] <= 0.0f && r[2] <= 0.0f && r[3] <= 0.0f) return 1;
  if (!(x0 >= c[0] + pad && y0 >= c[1] + pad && x1 <= c[2] - pad && y1 <= c[3] - pad)) return 0;
  for (int k = 0; k < 4; k++)
    if (!(isfinite(c[k]) && isfinite(r[k]) && isfinite(s[k]))) return 0;
  for (int k = 0; k < 4; k++) {
    if (r[k] <= 0.0f) continue;
    float l = r[k] * (s[k] >= 1.0f ? 1.25f : 1.75f) + 1.0f;
    // (the corner's two sides: left (0, 3) or right (1, 2), top (0, 1) or bottom (2, 3))
    int clear_x = (k == 0 || k == 3) ? x0 >= c[0] + l : x1 <= c[2] - l;
    int clear_y = (k == 0 || k == 1) ? y0 >= c[1] + l : y1 <= c[3] - l;
    if (!(clear_x || clear_y)) return 0;
  }
  return 1;
}

// Whether slot 5 (the kind) of an instance is `kind` (not below 0) as (int)(b[5] + 0.5f) == kind finds it, the vertex
// shader's int(a_p.y + 0.5) too: the same single precision sum (0x1.fffffep-2f + 0.5f is 1.0f, a glyph), truncated
// toward 0 (-1.0f + 0.5f is a rect's), without that cast's undefined behaviour on a NaN, an infinity or one past int's
// range (none of those any kind).
static int mb_kind_is(float k5, int kind) {
  float v = k5 + 0.5f;
  return kind == 0 ? (v > -1.0f && v < 1.0f) : (v >= (float)kind && v < (float)(kind + 1));
}

// (a box with every edge a finite number: a NaN or an infinity not drawn by the plain programs)
static int mb_box_finite(const float *b) {
  return isfinite(b[0]) && isfinite(b[1]) && isfinite(b[2]) && isfinite(b[3]);
}

static int is_simple_rect(const float *f, int32_t i) {
  const float *b = f + (size_t)i * MB_INST;
  if (!(mb_kind_is(b[5], 0) && mb_box_finite(b) && b[2] >= 0.0f && b[3] >= 0.0f && b[6] <= 0.0f &&
        b[20] == 0.0f && b[21] == 0.0f && b[22] == 0.0f && b[23] == 0.0f &&
        b[32] == 0.0f && b[4] == 0.0f && b[36] == 0.0f && b[37] == 0.0f && b[38] == 0.0f && b[39] == 0.0f &&
        b[53] == 0.0f && b[55] == 0.0f && b[57] == 0.0f && b[59] == 0.0f)) return 0;
  if (!(b[44] >= 0.0f && b[45] >= 0.0f && b[46] >= 0.0f && b[47] >= 0.0f)) return 0;
  float qx0 = b[0] - 1.0f, qy0 = b[1] - 1.0f, qx1 = b[0] + b[2] + 1.0f, qy1 = b[1] + b[3] + 1.0f;
  float pad = 4.5f;
  if (!mb_rect_avoids_clip_corners(qx0, qy0, qx1, qy1, b + 60, b + 24, b + 28, pad)) return 0;
  if (!mb_rect_avoids_clip_corners(qx0, qy0, qx1, qy1, b + 40, b + 44, b + 48, pad)) return 0;
  return 1;
}

static int is_simple_grad(const float *f, int32_t i) {
  const float *b = f + (size_t)i * MB_INST;
  if (!(mb_kind_is(b[5], 16) && mb_box_finite(b) && b[2] >= 0.0f && b[3] >= 0.0f &&
        b[20] == 0.0f && b[23] == 0.0f &&
        b[32] == 0.0f && b[4] == 0.0f && b[36] == 0.0f && b[37] == 0.0f && b[38] == 0.0f && b[39] == 0.0f &&
        b[53] == 0.0f && b[55] == 0.0f && b[57] == 0.0f && b[59] == 0.0f &&
        isfinite(b[21]) && isfinite(b[22]))) return 0;
  if (!(b[44] >= 0.0f && b[45] >= 0.0f && b[46] >= 0.0f && b[47] >= 0.0f)) return 0;
  float qx0 = b[0] - 1.0f, qy0 = b[1] - 1.0f, qx1 = b[0] + b[2] + 1.0f, qy1 = b[1] + b[3] + 1.0f;
  float pad = 4.5f;
  if (!mb_rect_avoids_clip_corners(qx0, qy0, qx1, qy1, b + 60, b + 24, b + 28, pad)) return 0;
  if (!mb_rect_avoids_clip_corners(qx0, qy0, qx1, qy1, b + 40, b + 44, b + 48, pad)) return 0;
  return 1;
}

static int mb_inner_rclip_finite(const float *b) {
  if (b[24] <= 0.0f && b[25] <= 0.0f && b[26] <= 0.0f && b[27] <= 0.0f) return 1;
  for (int k = 0; k < 4; k++)
    if (!(isfinite(b[24 + k]) && isfinite(b[28 + k]) && isfinite(b[60 + k]))) return 0;
  return 1;
}

static double cur_scale;
static int mb_layer_gl_dims(int id, int *w, int *h);

static int pic_dims(int tid, int *w, int *h) {
  if (tid > MB_LAYER_TEX) return mb_layer_gl_dims(tid - MB_LAYER_TEX, w, h);
#ifdef MB_GL3D_IMAGE_DIMS
  if (tid > 0 && tid <= MB_STREAM_TEX) return MB_GL3D_IMAGE_DIMS(tid, w, h);
#endif
  return 0;
}

static int is_simple_pic(const float *f, int32_t i, int tid) {
#if MB_GLES_WIDE_GAMUT
  (void)f;
  (void)i;
  (void)tid;
  return 0;
#else
  if (tid <= 0 || !(cur_scale > 0.0)) return 0;
  const float *b = f + (size_t)i * MB_INST;
  if (!(mb_kind_is(b[5], 4) && mb_box_finite(b) && b[2] > 0.0f && b[3] > 0.0f &&
        b[32] == 0.0f && b[6] <= 0.0f && b[7] <= 0.0f && b[22] == 0.0f &&
        isfinite(b[12]) && isfinite(b[13]) && isfinite(b[14]) && isfinite(b[15]) &&
        isfinite(b[36]) && isfinite(b[37]) && isfinite(b[38]) && isfinite(b[39]) &&
        b[53] == 0.0f && b[55] == 0.0f && b[57] == 0.0f && b[59] == 0.0f)) return 0;
  int iw = 0, ih = 0;
  if (!pic_dims(tid, &iw, &ih) || iw <= 0 || ih <= 0) return 0;
  float rx = fabsf(b[14]) * (float)iw / fmaxf(b[2] * (float)cur_scale, 1.0e-6f);
  float ry = fabsf(b[15]) * (float)ih / fmaxf(b[3] * (float)cur_scale, 1.0e-6f);
  if (fmaxf(rx, ry) > 1.004f) return 0;
  if (!(b[44] >= 0.0f && b[45] >= 0.0f && b[46] >= 0.0f && b[47] >= 0.0f)) return 0;
  if (!mb_inner_rclip_finite(b)) return 0;
  float qx0 = b[0] - 1.0f, qy0 = b[1] - 1.0f, qx1 = b[0] + b[2] + 1.0f, qy1 = b[1] + b[3] + 1.0f;
  float pad = 4.5f;
  if (!mb_rect_avoids_clip_corners(qx0, qy0, qx1, qy1, b + 40, b + 44, b + 48, pad)) return 0;
  return 1;
#endif
}

static int is_simple_shadow(const float *f, int32_t i) {
#if MB_GLES_WIDE_GAMUT
  (void)f;
  (void)i;
  return 0;
#else
  const float *b = f + (size_t)i * MB_INST;
  if (!(mb_kind_is(b[5], 2) && mb_box_finite(b) && b[2] >= 0.0f && b[3] >= 0.0f &&
        isfinite(b[7]) && b[7] >= 0.0f && b[32] == 0.0f && b[20] == 0.0f && b[23] == 0.0f &&
        isfinite(b[12]) && isfinite(b[13]) && b[12] >= -0.5f &&
        isfinite(b[36]) && isfinite(b[37]) && isfinite(b[38]) && isfinite(b[39]) &&
        b[53] == 0.0f && b[55] == 0.0f && b[57] == 0.0f && b[59] == 0.0f)) return 0;
  if (!(b[44] >= 0.0f && b[45] >= 0.0f && b[46] >= 0.0f && b[47] >= 0.0f)) return 0;
  if (!mb_inner_rclip_finite(b)) return 0;
  float grow = b[7] * 3.0f + 2.0f;
  float qx0 = b[0] - grow, qy0 = b[1] - grow, qx1 = b[0] + b[2] + grow, qy1 = b[1] + b[3] + grow;
  float pad = 4.5f;
  if (!mb_rect_avoids_clip_corners(qx0, qy0, qx1, qy1, b + 40, b + 44, b + 48, pad)) return 0;
  return 1;
#endif
}

static int is_simple_atlas(const float *f, int32_t i, int kind) {
  const float *b = f + (size_t)i * MB_INST;
  if (!(mb_kind_is(b[5], kind) && mb_box_finite(b) && b[2] > 0.0f && b[3] > 0.0f &&
        b[32] == 0.0f && b[23] == 0.0f &&
        isfinite(b[12]) && isfinite(b[13]) && isfinite(b[14]) && isfinite(b[15]) &&
        b[53] == 0.0f && b[55] == 0.0f && b[57] == 0.0f && b[59] == 0.0f)) return 0;
  if (kind == 1 && b[12] >= 16384.0f) return 0;
  if (!(b[44] >= 0.0f && b[45] >= 0.0f && b[46] >= 0.0f && b[47] >= 0.0f)) return 0;
  if (!mb_inner_rclip_finite(b)) return 0;
  float qx0 = b[0], qy0 = b[1], qx1 = b[0] + b[2], qy1 = b[1] + b[3];
  float pad = 4.5f;
  if (!mb_rect_avoids_clip_corners(qx0, qy0, qx1, qy1, b + 40, b + 44, b + 48, pad)) return 0;
  return 1;
}

static int is_simple_liquid_fast(const float *f, int32_t i) {
#if MB_GLES_WIDE_GAMUT
  (void)f;
  (void)i;
  return 0;
#else
  const float *b = f + (size_t)i * MB_INST;
  if (!(mb_kind_is(b[5], 6) && mb_box_finite(b) && b[2] > 0.0f && b[3] > 0.0f &&
        b[23] == 0.0f && b[32] == 0.0f && b[13] >= 0.0f && b[7] >= 0.0f &&
        isfinite(b[4]) && isfinite(b[6]) && isfinite(b[7]) &&
        isfinite(b[8]) && isfinite(b[9]) && isfinite(b[10]) && isfinite(b[11]) &&
        isfinite(b[12]) && isfinite(b[13]) && isfinite(b[14]) && isfinite(b[15]) &&
        isfinite(b[21]) && isfinite(b[22]) &&
        isfinite(b[36]) && isfinite(b[37]) && isfinite(b[38]) && isfinite(b[39]) &&
        b[53] == 0.0f && b[55] == 0.0f && b[57] == 0.0f && b[59] == 0.0f)) return 0;
  float cmax = fmaxf(b[8], fmaxf(b[9], b[10]));
  float cmin = fminf(b[8], fminf(b[9], b[10]));
  if (cmax - cmin > 0.08f) return 0;
  float spot_raw = b[14] < -0.5f ? (-b[14] - 1.0f) : b[14];
  if (spot_raw > 0.5f) return 0;
  if (!(b[44] >= 0.0f && b[45] >= 0.0f && b[46] >= 0.0f && b[47] >= 0.0f)) return 0;
  float qx0 = b[0] - 2.0f, qy0 = b[1] - 2.0f, qx1 = b[0] + b[2] + 2.0f, qy1 = b[1] + b[3] + 2.0f;
  float pad = 4.5f;
  if (!mb_rect_avoids_clip_corners(qx0, qy0, qx1, qy1, b + 60, b + 24, b + 28, pad)) return 0;
  if (!mb_rect_avoids_clip_corners(qx0, qy0, qx1, qy1, b + 40, b + 44, b + 48, pad)) return 0;
  return 1;
#endif
}

enum {
  MB_FAST_NONE = 0,
  MB_FAST_RECT = 1,
  MB_FAST_GRAD = 2,
  MB_FAST_PIC = 3,
  MB_FAST_SHADOW = 4,
  MB_FAST_ATLAS = 5,
  MB_FAST_COUNT = 6,
};

static float cur_ox, cur_oy, cur_vpw, cur_vph;

static int fast_kind_of(const float *f, int32_t i, int tid, int kind) {
  if (!fast_rect_enabled() || cur_ox != 0.0f || cur_oy != 0.0f) return MB_FAST_NONE;
  if (tid == 0 && kind == 0 && is_simple_rect(f, i)) return MB_FAST_RECT;
  if (tid == 0 && kind == 16 && is_simple_grad(f, i)) return MB_FAST_GRAD;
  if (tid > 0 && kind == 4 && is_simple_pic(f, i, tid)) return MB_FAST_PIC;
  if (tid == 0 && kind == 2 && is_simple_shadow(f, i)) return MB_FAST_SHADOW;
  if (tid == 0 && (kind == 1 || kind == 11) && is_simple_atlas(f, i, kind)) return MB_FAST_ATLAS;
  return MB_FAST_NONE;
}

static int is_redundant_clear_rect(const float *f, int32_t i, float vw, float vh, float cr, float cg, float cb) {
  if (vw <= 0.0f || vh <= 0.0f || !is_simple_rect(f, i)) return 0;
  const float *b = f + (size_t)i * MB_INST;
  return b[0] <= 0.0f && b[1] <= 0.0f && b[0] + b[2] >= vw && b[1] + b[3] >= vh &&
         b[16] <= 0.0f && b[17] <= 0.0f && b[18] >= vw && b[19] >= vh &&
         fabsf(b[11] - 1.0f) <= 1e-6f &&
         fabsf(b[8] - cr) <= 1e-6f && fabsf(b[9] - cg) <= 1e-6f && fabsf(b[10] - cb) <= 1e-6f;
}

// The programs instances are drawn with, by group (prog_group_of): what a UI draws most (rounded rects, glyphs,
// shadows, colour glyphs, images, a native view's picture, lines) shares one lean program (no glass, no backdrop, no
// adaptive ink, no shapes' bands), so a run of them of mixed kinds is one draw; the same with adaptive ink (worked out
// once an instance in its vertex shader, MB_VS_ADAPTIVE: glass's words and marks, bare words, bubbles' tails); shapes'
// bands with and without it; and each glass (frosted, merged and single liquid, the lens) its own, its kind fixed
// (ONE_KIND), compiled to that branch alone; a single liquid that can carry no droplet (not clear: its tint's alpha
// past 0.105, where the shader's regMix is above 0 and so its droplet 0) in one without the droplet's code at all, the
// same to the byte, lighter (its registers and branches the droplet's alone). Each program's uniforms set as it is first used after they change
// (prog_gen); prog_now the one in use.
enum {
  MB_PROG_UI = 0,
  MB_PROG_UI_AD = 1,
  MB_PROG_FROSTED = 2,
  MB_PROG_LIQUID_MERGED = 3,
  MB_PROG_LIQUID_SINGLE = 4,
  MB_PROG_LENS = 5,
  MB_PROG_LIQUID_PLAIN = 6,
  MB_PROGS = 7
};

static int gl_liquid_plain_off;
static int gl_liquid_fast_off;
static int prog_group_of(int kind, float pad_w, float col_a) {
  if (kind == 5) return MB_PROG_FROSTED;
  // (a single liquid not clear, its alpha past the shader's smoothstep(0.105, ..) floor: never a droplet)
  if (kind == 6) return pad_w > 0.0f ? MB_PROG_LIQUID_MERGED : (col_a > 0.105f && !gl_liquid_plain_off ? MB_PROG_LIQUID_PLAIN : MB_PROG_LIQUID_SINGLE);
  if (kind == 13) return MB_PROG_LIQUID_SINGLE;
  if (kind == 8) return MB_PROG_LENS;
  if (kind == 7 || ((kind == 10 || kind == 11 || kind == 18) && pad_w != 0.0f) || ((kind == 0 || kind == 2) && pad_w < 0.0f)) return MB_PROG_UI_AD;
  return MB_PROG_UI;
}

// The program a run of glass [start, end) of one capture is drawn with, in one draw: its first's (prog_group_of), but
// the droplet's where it is the plain liquid's and any single liquid of the run can carry a droplet (one capture's
// single liquids, of one sharing and blur, need not be all clear or all not: the plain program would drop the clear
// ones' droplets)
static int glass_run_prog(const float *f, int32_t start, int32_t end) {
  const float *a = f + (size_t)start * MB_INST;
  int g = prog_group_of((int)(a[5] + 0.5f), a[23], a[11]);
  if (g != MB_PROG_LIQUID_PLAIN) return g;
  for (int32_t j = start + 1; j < end; j++) {
    const float *b = f + (size_t)j * MB_INST;
    if (prog_group_of((int)(b[5] + 0.5f), b[23], b[11]) == MB_PROG_LIQUID_SINGLE) return MB_PROG_LIQUID_SINGLE;
  }
  return g;
}
#ifndef MB_IMAGE_MIPS_DEFINED
static int image_mips(int id) {
  (void)id;
  return 1;
}
#endif

typedef struct {
  GLuint p;
  GLint vp, origin, scale, top, fc, map, uvc, gb, shape, rad, n, through, prog_half, glight, ad_box, ad_n, ad_cur, img_mips, base_inst;
  unsigned gen;
  uint32_t ad_cur_sent;
} kprog;
static kprog progs[MB_PROGS];
static kprog prog_liquid_fast;
// (tests: a run of instances broken where their kind changes, as if each kind had a program of its own: what the
// groups' runs must draw the same to the byte)
static int gl_batch_split_kinds;
static kprog *prog_cur;
static unsigned prog_gen;
static GLuint prog_now;
// (the program bound, as gl_use bound it; where its u_base_inst is, and what it was last set to: set_base_inst)
static GLuint gl_bound;
static GLuint base_loc_of_prog;
static GLint base_loc = -1;
static int32_t base_sent;
static int base_known;

static void gl_use(GLuint p) {
  glUseProgram(p);
  gl_bound = p;
  base_loc_of_prog = 0;
  base_known = 0;
}

// The first instance the draws that follow begin at, set on the program bound whichever it is (draw_banded binds
// prog_flat leaving prog_now as it was): GLES 3.0 has no base instance.
static void set_base_inst(int32_t first) {
  if (!gl_bound) return;
  if (base_loc_of_prog != gl_bound) {
    GLint loc = -2;
    if (gl_bound == prog_flat) loc = uf_base_inst;
    else if (gl_bound == prog_rect) loc = ur_base_inst;
    else if (gl_bound == prog_grad) loc = ug_base_inst;
    else if (gl_bound == prog_pic) loc = up_base_inst;
    else if (gl_bound == prog_shadow) loc = us_base_inst;
    else if (gl_bound == prog_atlas) loc = ua_base_inst;
    else if (gl_bound == prog_liquid_fast.p) loc = prog_liquid_fast.base_inst;
    else
      for (int i = 0; i < MB_PROGS; i++)
        if (progs[i].p == gl_bound) {
          loc = progs[i].base_inst;
          break;
        }
    if (loc == -2) loc = glGetUniformLocation(gl_bound, "u_base_inst");
    base_loc = loc;
    base_loc_of_prog = gl_bound;
    base_known = 0;
  }
  if (base_loc < 0 || (base_known && base_sent == first)) return;
  glUniform1i(base_loc, first);
  base_sent = first;
  base_known = 1;
}

// Program `p`'s u_inst on unit 7 (the program bound put back).
static void gl_inst_unit(GLuint p) {
  GLint loc = glGetUniformLocation(p, "u_inst");
  if (loc < 0) return;
  GLuint was = gl_bound;
  gl_use(p);
  glUniform1i(loc, 7);
  if (was != p) gl_use(was);
}

// (the rings forgotten, their textures gone with a context: inst_tex_free deletes them first)
static void inst_tex_forget(void) {
  memset(inst_tex_ring, 0, sizeof inst_tex_ring);
  memset(inst_tex_rows_ring, 0, sizeof inst_tex_rows_ring);
  memset(bl_comp_ring, 0, sizeof bl_comp_ring);
  inst_tex = 0;
  inst_tex_rows = 0;
  inst_tex_slot = bl_comp_slot = 0;
}

static void inst_tex_free(void) {
  for (int i = 0; i < MB_INST_RING; i++)
    if (inst_tex_ring[i]) glDeleteTextures(1, &inst_tex_ring[i]);
  for (int i = 0; i < MB_BL_COMP_RING; i++)
    if (bl_comp_ring[i]) glDeleteTextures(1, &bl_comp_ring[i]);
  inst_tex_forget();
}

static void gl_record_oom(void);
static void gl_drain_errors(void);

// A texture of RGBA32F texels w x h fetched exactly (no filtering, one level: complete in GLES 3.0), made on unit 7 and
// left bound there; 0 where it cannot be made (taken as out of memory: recorded). Whether its storage was made is read
// back as its state (GL_TEXTURE_IMMUTABLE_FORMAT), not with glGetError: a frame made cold syncs with the driver for none.
static GLuint inst_tex_make(int w, int h) {
  GLuint t = 0;
  glGenTextures(1, &t);
  glActiveTexture(GL_TEXTURE7);
  glBindTexture(GL_TEXTURE_2D, t);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
  glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA32F, w, h);
  GLint made = 0;
  glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_IMMUTABLE_FORMAT, &made);
  if (!made) {
    // (a failure's path alone reads GL's errors, and empties them: gl_drain_errors)
    gl_drain_errors();
    gl_record_oom();
    glDeleteTextures(1, &t);
    glActiveTexture(GL_TEXTURE0);
    return 0;
  }
  return t;
}

// The ring's slot now (inst_tex_slot) made able to hold `need` instances (rows of 64, twice as many as it had when it
// has to grow), inst_tex then it; 0 where it cannot be (taller than GL_MAX_TEXTURE_SIZE, or out of memory: recorded),
// the slot and inst_tex then none.
static int inst_tex_ensure(int32_t need) {
  int s = inst_tex_slot;
  int rows = (int)((need + 63) / 64);
  if (rows < 1) rows = 1;
  inst_tex = 0;
  inst_tex_rows = 0;
  if (inst_tex_ring[s] && rows <= inst_tex_rows_ring[s]) {
    inst_tex = inst_tex_ring[s];
    inst_tex_rows = inst_tex_rows_ring[s];
    return 1;
  }
  if (rows > gl_max_2d) {
    // (none left holding a frame it cannot hold all of)
    if (inst_tex_ring[s]) glDeleteTextures(1, &inst_tex_ring[s]);
    inst_tex_ring[s] = 0;
    inst_tex_rows_ring[s] = 0;
    gl_record_oom();
    return 0;
  }
  int want = inst_tex_rows_ring[s] > 0 ? inst_tex_rows_ring[s] : 16;
  while (want < rows) want *= 2;
  if (want > gl_max_2d) want = rows;
  if (inst_tex_ring[s]) glDeleteTextures(1, &inst_tex_ring[s]);
  inst_tex_ring[s] = 0;
  inst_tex_rows_ring[s] = 0;
  GLuint t = inst_tex_make(MB_INST_TEX_W, want);
  if (!t) return 0;
  inst_tex_ring[s] = inst_tex = t;
  inst_tex_rows_ring[s] = inst_tex_rows = want;
  return 1;
}

// The frame's instances 0 to `pieces` written into the ring's next texture, inst_tex then (with the ground of a frame
// drawn in part, `gr`, after them): its whole rows of 64 at once, then the rest of a row. 0 where it cannot hold them.
static int inst_upload(const float *f, int32_t pieces, const float *gr) {
  inst_tex_slot = (inst_tex_slot + 1) & (MB_INST_RING - 1);
  if (!inst_tex_ensure(pieces + (gr ? 1 : 0))) return 0;
  glActiveTexture(GL_TEXTURE7);
  glBindTexture(GL_TEXTURE_2D, inst_tex);
  // (rows read as they lie: nothing of a host's own uploads left set)
  glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
  glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
  glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
  int32_t full = pieces >> 6, rem = pieces & 63;
  if (full > 0) glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, MB_INST_TEX_W, full, GL_RGBA, GL_FLOAT, f);
  if (rem > 0)
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, full, rem * 16, 1, GL_RGBA, GL_FLOAT, f + (size_t)full * 64 * MB_INST);
  if (gr) glTexSubImage2D(GL_TEXTURE_2D, 0, rem * 16, full, 16, 1, GL_RGBA, GL_FLOAT, gr);
  glActiveTexture(GL_TEXTURE0);
  return 1;
}

// Instance `i`'s c2 (its numbers 12..15, texel 3 of its 16) as the frame's runs after now draw it made `in`, fbuf left
// as it is: a native view's part of its content (android_host.c view_parts_in).
static void inst_patch_c2(int32_t i, const float in[4]) {
  if (!inst_tex || i < 0 || (i >> 6) >= inst_tex_rows) return;
  glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
  glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
  glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
  glActiveTexture(GL_TEXTURE7);
  glBindTexture(GL_TEXTURE_2D, inst_tex);
  glTexSubImage2D(GL_TEXTURE_2D, 0, ((i & 63) << 4) + 3, i >> 6, 1, 1, GL_RGBA, GL_FLOAT, in);
  glActiveTexture(GL_TEXTURE0);
}

static void set_img_mips(int mips) {
  if (prog_cur && prog_cur->img_mips >= 0) glUniform1i(prog_cur->img_mips, mips > 0 ? mips : 1);
}
static float *fbuf;
static int gl_oom_seen, gl_glass_failed;
static int gl_oom_trim_pending;

static void gl_record_oom(void);
static void gl_finish_oom_trim(void);
static void gl_drain_errors(void);
int mb_render_take_gpu_error(void);
static size_t fcap;
static int fb_w, fb_h;
static double cur_w, cur_h, cur_scale;
// what is drawn into: the surface (0), or an offscreen render's framebuffer (mb_render_init_offscreen)
static GLuint target_fb;
// The surface's own framebuffer (0) found complete at fb_w x fb_h: checked once a surface (glCheckFramebufferStatus is
// a round trip to the driver, a stall frame after frame as a list scrolls), again as a host tells of a surface made,
// changed or let go (gl_surface_told: Android's Native.surfaceCreated / resize / trim, Linux's mb_render_target).
static int fb0_ok_w = -1, fb0_ok_h = -1;
// the parts of a frame that differ from the one before it (points: x, y, w, h), at most this many
#define MB_PARTS 8
// The surface's buffers a frame drawn straight onto it can repair in part (buffer age 1 to 8): what each of the frames
// swapped last changed against the one before it, the newest at `hist_head`. A record `partial` holds its parts; one
// `full` was drawn whole and only starts the run (what it changed is not known). `shown` records are good: those of
// the frames swapped since the run began, each against the same surface and ground (`key`). (8, not 4: 120 Hz EGL
// swapchains of 5 buffers and more say an age of 5 frame after frame, each then drawn whole were the run kept shorter.)
#define SURFACE_HIST_MAX 8
enum { SURFACE_HIST_NONE, SURFACE_HIST_PARTIAL, SURFACE_HIST_FULL };
typedef struct {
  int valid, n;
  double rects[MB_PARTS][4];
} surface_hist;
// An old view's GL thread can report its swap after another view has drawn.
// Count only swaps reported on the drawing thread. A missing report breaks the run.
static _Thread_local struct {
  int shown, pending, last_view;
  double key[9];
  int hist_head;
  surface_hist hist[SURFACE_HIST_MAX];
  // (the frame drawn, recorded as its swap is reported: `pend_reset` starts the run again at it, under `pend_key`)
  int pend_valid, pend_reset, pend_n;
  double pend_rects[MB_PARTS][4];
  double pend_key[9];
  int layer_written; // an offscreen layer written since the window's last frame (layer_changed)
} surface_run;

static void surface_forget(void) {
  surface_run.shown = surface_run.pending = 0;
  surface_run.pend_valid = surface_run.pend_reset = 0;
}
static inline void surface_swapped(void) {
  if (surface_run.pend_valid) {
    if (surface_run.pend_reset) {
      memcpy(surface_run.key, surface_run.pend_key, sizeof surface_run.key);
      surface_run.hist_head = 0;
    } else {
      surface_run.hist_head = (surface_run.hist_head + 1) % SURFACE_HIST_MAX;
    }
    surface_hist *h = &surface_run.hist[surface_run.hist_head];
    h->valid = surface_run.pend_valid;
    h->n = surface_run.pend_n;
    memcpy(h->rects, surface_run.pend_rects, sizeof h->rects);
  }
  surface_run.shown = surface_run.pending;
  surface_run.pending = surface_run.pend_valid = surface_run.pend_reset = 0;
}
static void gl_surface_told(void) {
  surface_forget();
  fb0_ok_w = fb0_ok_h = -1;
}

static void glass_lost(void);
static void canvas_lost(void);
static void blur_layers_lost(void);
static void blur_layers_free(void);
static void gl_layers_lost(void);
static void offscreen_lost(void);

// What the app does not paint left clear, what is under the surface showing (Android's over another app: OverActivity,
// Native.overOther).
static _Atomic int over_other;
static int in_layer_render;

// Programs: none compiled as a context is made (gl_setup), each made as it is first used, from what was linked before
// (the binary cache on disk, a host that says where: Android's, Native.setShaderCacheDir) or compiled then; a host that
// defines MB_PROGS_AHEAD (Android's) makes the rest on a thread of its own after the first frame (gl_progs_ahead). A
// context's first frame so waits only for the programs it draws with, never all of them (a large share of a second on
// a phone whose driver keeps none: an update's or a fresh install's first start, the system's splash gone before it).
// A slot each: the groups' programs (MB_PROG_*), then a ground's flat middle, the plain rect's, the glass's passes',
// the adaptive ink's and the bare words' state's.
#define MB_SLOT_FLAT MB_PROGS
#define MB_SLOT_RECT (MB_PROGS + 1)
#define MB_SLOT_POST (MB_PROGS + 2)
#define MB_SLOT_ADAPTIVE (MB_PROGS + 3)
#define MB_SLOT_VEIL (MB_PROGS + 4)
#define MB_SLOT_AD_PEAK (MB_PROGS + 5)
#define MB_SLOT_GRAD (MB_PROGS + 6)
#define MB_SLOT_PIC (MB_PROGS + 7)
#define MB_SLOT_SHADOW (MB_PROGS + 8)
#define MB_SLOT_ATLAS (MB_PROGS + 9)
#define MB_SLOT_LIQUID_FAST (MB_PROGS + 10)
#define MB_SLOTS (MB_PROGS + 11)
// (the vertex shaders the programs share, made as the first that needs each is: 0 VS, 1 VS with MB_VS_ADAPTIVE, 2 PVS,
// 3 VS with MB_VS_ADAPTIVE 2, 4 VS_GRAD, 5 VS_PIC, 6 VS_SHADOW, 7 VS_ATLAS, 8 VS_LIQUID_FAST)
static GLuint vs_main, vs_main_ad, vs_main_glass, vs_post, vs_grad, vs_pic, vs_shadow, vs_atlas, vs_liquid_fast;
// (GL thread) a slot that exhausted its source builds stays unavailable until trim or a new context.
static unsigned char prog_failed[MB_SLOTS];

// (every slot there is, as a mask: what the programs made ahead stop at)
static unsigned slots_all(void) { return (1u << MB_SLOTS) - 1u; }

// Optional on-disk GLES 3.0 program binary cache (glGetProgramBinary / glProgramBinary), keyed by driver strings,
// program group, and full VS/FS source SHA-256 so driver updates or shader edits invalidate automatically.
// (where it is: set on the GL thread as a surface is made, Native.setShaderCacheDir, and read there and on the thread
// making programs ahead, gl_progs_ahead: only through prog_cache_mu, each reader taking a copy of its own)
static pthread_mutex_t prog_cache_mu = PTHREAD_MUTEX_INITIALIZER;
static char prog_cache_dir[512];
static int prog_bin_checked;
static int prog_bin_ok;
// (GL thread) what the cache did: programs loaded from it, compiled for want of one, written to it
static int prog_cache_hits;
static int prog_cache_misses;
static int prog_cache_stores;

// The cache's directory said (NULL or "": none). The same again changes nothing; one too long for prog_cache_dir is
// none, not a shortened path (another directory than the one said).
static void gl_set_prog_cache_dir(const char *dir) {
  if (!dir) dir = "";
  size_t n = strlen(dir);
  if (n >= sizeof prog_cache_dir) {
    LOG("program cache directory too long (%zu bytes): none", n);
    dir = "";
    n = 0;
  }
  pthread_mutex_lock(&prog_cache_mu);
  if (strcmp(prog_cache_dir, dir) != 0) memcpy(prog_cache_dir, dir, n + 1);
  pthread_mutex_unlock(&prog_cache_mu);
}

// (any thread) the cache's directory now, copied into `out` (sizeof prog_cache_dir): 0 when there is none
static int prog_cache_dir_copy(char out[512]) {
  pthread_mutex_lock(&prog_cache_mu);
  memcpy(out, prog_cache_dir, sizeof prog_cache_dir);
  pthread_mutex_unlock(&prog_cache_mu);
  return out[0] != '\0';
}

static int prog_bin_capable(void) {
  if (!prog_bin_checked) {
    GLint nfmt = 0;
    glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &nfmt);
    prog_bin_ok = nfmt > 0;
    prog_bin_checked = 1;
  }
  return prog_bin_ok;
}

typedef struct {
  uint32_t h[8];
  uint64_t len;
  uint8_t buf[64];
  size_t fill;
} mb_sha256_ctx;

static uint32_t mb_rotr32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

static void mb_sha256_block(mb_sha256_ctx *c, const uint8_t b[64]) {
  static const uint32_t k[64] = {
      0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
      0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
      0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
      0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
      0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
      0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
      0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
      0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
  uint32_t w[64];
  for (int i = 0; i < 16; i++)
    w[i] = ((uint32_t)b[i * 4] << 24) | ((uint32_t)b[i * 4 + 1] << 16) | ((uint32_t)b[i * 4 + 2] << 8) | b[i * 4 + 3];
  for (int i = 16; i < 64; i++) {
    uint32_t s0 = mb_rotr32(w[i - 15], 7) ^ mb_rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
    uint32_t s1 = mb_rotr32(w[i - 2], 17) ^ mb_rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint32_t a = c->h[0], bb = c->h[1], cc = c->h[2], d = c->h[3];
  uint32_t e = c->h[4], f = c->h[5], g = c->h[6], hh = c->h[7];
  for (int i = 0; i < 64; i++) {
    uint32_t S1 = mb_rotr32(e, 6) ^ mb_rotr32(e, 11) ^ mb_rotr32(e, 25);
    uint32_t ch = (e & f) ^ ((~e) & g);
    uint32_t t1 = hh + S1 + ch + k[i] + w[i];
    uint32_t S0 = mb_rotr32(a, 2) ^ mb_rotr32(a, 13) ^ mb_rotr32(a, 22);
    uint32_t maj = (a & bb) ^ (a & cc) ^ (bb & cc);
    uint32_t t2 = S0 + maj;
    hh = g; g = f; f = e; e = d + t1;
    d = cc; cc = bb; bb = a; a = t1 + t2;
  }
  c->h[0] += a; c->h[1] += bb; c->h[2] += cc; c->h[3] += d;
  c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += hh;
}

static void mb_sha256_init(mb_sha256_ctx *c) {
  c->h[0] = 0x6a09e667u; c->h[1] = 0xbb67ae85u; c->h[2] = 0x3c6ef372u; c->h[3] = 0xa54ff53au;
  c->h[4] = 0x510e527fu; c->h[5] = 0x9b05688cu; c->h[6] = 0x1f83d9abu; c->h[7] = 0x5be0cd19u;
  c->len = 0;
  c->fill = 0;
}

static void mb_sha256_update(mb_sha256_ctx *c, const void *data, size_t n) {
  const uint8_t *p = (const uint8_t *)data;
  c->len += n;
  while (n > 0) {
    size_t take = 64 - c->fill;
    if (take > n) take = n;
    memcpy(c->buf + c->fill, p, take);
    c->fill += take;
    p += take;
    n -= take;
    if (c->fill == 64) {
      mb_sha256_block(c, c->buf);
      c->fill = 0;
    }
  }
}

static void mb_sha256_str(mb_sha256_ctx *c, const char *s) {
  if (!s) s = "";
  mb_sha256_update(c, s, strlen(s) + 1);
}

static void mb_sha256_hex(mb_sha256_ctx *c, char out[65]) {
  uint64_t bits = c->len * 8;
  uint8_t pad = 0x80;
  mb_sha256_update(c, &pad, 1);
  uint8_t zero = 0;
  while (c->fill != 56) mb_sha256_update(c, &zero, 1);
  uint8_t be[8];
  for (int i = 0; i < 8; i++) be[i] = (uint8_t)(bits >> (56 - i * 8));
  mb_sha256_update(c, be, 8);
  static const char hex[] = "0123456789abcdef";
  for (int i = 0; i < 8; i++) {
    for (int j = 0; j < 8; j++) out[i * 8 + j] = hex[(c->h[i] >> (28 - j * 4)) & 0xfu];
  }
  out[64] = '\0';
}

#define MB_GLBIN_MAGIC 0x4D424742u
#define MB_GLBIN_MAX_BYTES (16u * 1024u * 1024u)

static void prog_cache_path(char *out, size_t out_sz, const char *dir, const char *tag, const char *vs_head,
                            const char *vs_body, const char *fs_head, const char *fs_body) {
  mb_sha256_ctx ctx;
  mb_sha256_init(&ctx);
  mb_sha256_str(&ctx, "invar-glbin-v1");
  mb_sha256_str(&ctx, (const char *)glGetString(GL_VENDOR));
  mb_sha256_str(&ctx, (const char *)glGetString(GL_RENDERER));
  mb_sha256_str(&ctx, (const char *)glGetString(GL_VERSION));
  mb_sha256_str(&ctx, tag);
  mb_sha256_str(&ctx, vs_head);
  mb_sha256_str(&ctx, vs_body);
  mb_sha256_str(&ctx, fs_head);
  mb_sha256_str(&ctx, fs_body);
  char digest[65];
  mb_sha256_hex(&ctx, digest);
  snprintf(out, out_sz, "%s/%s.glbin", dir, digest);
}

static GLuint prog_cache_load(const char *path, const char *tag) {
  FILE *f = fopen(path, "rb");
  if (!f) return 0;
  uint32_t hdr[3] = {0, 0, 0};
  if (fread(hdr, sizeof(uint32_t), 3, f) != 3 || hdr[0] != MB_GLBIN_MAGIC || hdr[2] == 0 ||
      hdr[2] > MB_GLBIN_MAX_BYTES) {
    fclose(f);
    unlink(path);
    return 0;
  }
  uint8_t *buf = (uint8_t *)malloc(hdr[2]);
  if (!buf) {
    fclose(f);
    return 0;
  }
  size_t got = fread(buf, 1, hdr[2], f);
  int extra = fgetc(f);
  fclose(f);
  if (got != hdr[2] || extra != EOF) {
    free(buf);
    unlink(path);
    return 0;
  }
  GLuint p = glCreateProgram();
  if (!p) {
    LOG("program %s: create for binary failed", tag);
    free(buf);
    return 0;
  }
  glProgramBinary(p, (GLenum)hdr[1], buf, (GLsizei)hdr[2]);
  free(buf);
  GLint ok = 0;
  glGetProgramiv(p, GL_LINK_STATUS, &ok);
  for (int i = 0; i < 16 && glGetError() != GL_NO_ERROR; i++) {}
  if (ok != GL_TRUE) {
    LOG("program %s: binary link failed", tag);
    glDeleteProgram(p);
    unlink(path);
    return 0;
  }
  __atomic_fetch_add(&prog_cache_hits, 1, __ATOMIC_RELAXED);
  return p;
}

// (1: written)
static int prog_cache_save(const char *dir, const char *path, GLuint p) {
  GLint blen = 0;
  glGetProgramiv(p, GL_PROGRAM_BINARY_LENGTH, &blen);
  if (blen <= 0 || (uint32_t)blen > MB_GLBIN_MAX_BYTES) return 0;
  uint8_t *buf = (uint8_t *)malloc((size_t)blen);
  if (!buf) return 0;
  GLsizei got = 0;
  GLenum fmt = 0;
  glGetProgramBinary(p, blen, &got, &fmt, buf);
  if (got <= 0 || (uint32_t)got > MB_GLBIN_MAX_BYTES) {
    free(buf);
    return 0;
  }
  mkdir(dir, 0700);
  // (a name of its own: the GL thread and the one making programs ahead may write the same program's at once)
  static unsigned tmp_seq;
  char tmp[700];
  snprintf(tmp, sizeof tmp, "%s.%ld.%u.tmp", path, (long)getpid(), __atomic_fetch_add(&tmp_seq, 1, __ATOMIC_RELAXED));
  FILE *f = fopen(tmp, "wb");
  int saved = 0;
  if (f) {
    uint32_t hdr[3] = {MB_GLBIN_MAGIC, (uint32_t)fmt, (uint32_t)got};
    int ok = fwrite(hdr, sizeof(uint32_t), 3, f) == 3 && fwrite(buf, 1, (size_t)got, f) == (size_t)got;
    saved = fclose(f) == 0 && ok && rename(tmp, path) == 0;
    if (!saved) unlink(tmp);
  }
  free(buf);
  return saved;
}

static GLuint compile2(GLenum type, const char *head, const char *body, const char *label) {
  const char *stage = type == GL_VERTEX_SHADER ? "vertex" : "fragment";
  GLuint s = glCreateShader(type);
  if (!s) {
    LOG("program %s: create %s shader failed", label, stage);
    return 0;
  }
  if (head) {
    const char *srcs[2] = {head, body + strlen("#version 300 es\n")};
    glShaderSource(s, 2, srcs, NULL);
  } else {
    glShaderSource(s, 1, &body, NULL);
  }
  glCompileShader(s);
  GLint ok = 0;
  glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[2048] = {0};
    glGetShaderInfoLog(s, sizeof log, NULL, log);
    LOG("program %s: %s compile failed: %s", label, stage, log);
    glDeleteShader(s);
    return 0;
  }
  return s;
}

// What the program of a slot is made of: its vertex shader (vs: 0 vs_main, 1 vs_main_ad, 2 vs_post, the one shared by
// the programs that have the same) and its fragment shader, each a head (NULL: none, the body's own #version) and body.
typedef struct {
  const char *tag, *vs_head, *vs_body, *fs_head, *fs_body;
  int vs;
} prog_src;

// (the room a group's fragment shader's head takes: prog_src_of)
#define MB_FS_HEAD 256

static prog_src prog_src_of(int slot, char *fs_head, size_t fs_head_n) {
  // (the main vertex shader's heads: adaptive ink worked out in it or not)
  static const char *head_plain = "#version 300 es\n#define MB_VS_ADAPTIVE 0\n";
  static const char *head_ad = "#version 300 es\n#define MB_VS_ADAPTIVE 1\n";
  static const char *head_glass = "#version 300 es\n#define MB_VS_ADAPTIVE 2\n";
  switch (slot) {
    case MB_SLOT_FLAT: {
      prog_src f = {"flat", head_plain, VS, NULL, FS_FLAT, 0};
      return f;
    }
    case MB_SLOT_RECT: {
      prog_src f = {"rect", head_plain, VS, NULL, FS_RECT, 0};
      return f;
    }
    case MB_SLOT_GRAD: {
      prog_src f = {"grad", NULL, VS_GRAD, NULL, FS_GRAD, 4};
      return f;
    }
    case MB_SLOT_PIC: {
      prog_src f = {"pic", NULL, VS_PIC, NULL, FS_PIC, 5};
      return f;
    }
    case MB_SLOT_SHADOW: {
      prog_src f = {"shadow", NULL, VS_SHADOW, NULL, FS_SHADOW, 6};
      return f;
    }
    case MB_SLOT_ATLAS: {
      prog_src f = {"atlas", NULL, VS_ATLAS, NULL, FS_ATLAS, 7};
      return f;
    }
    case MB_SLOT_LIQUID_FAST: {
      prog_src f = {"liquid_fast", NULL, VS_LIQUID_FAST, NULL, FS_LIQUID_FAST, 8};
      return f;
    }
    case MB_SLOT_POST: {
      prog_src f = {"post", NULL, PVS, NULL, PFS, 2};
      return f;
    }
    case MB_SLOT_ADAPTIVE: {
      prog_src f = {"adaptive", NULL, PVS, NULL, AD_FS, 2};
      return f;
    }
    case MB_SLOT_AD_PEAK: {
      prog_src f = {"ad_peak", NULL, PVS, NULL, AD_PEAK_FS, 2};
      return f;
    }
    case MB_SLOT_VEIL: {
      prog_src f = {"veil", NULL, PVS, NULL, VEIL_FS, 2};
      return f;
    }
    default:
      break;
  }
  // a group's: the shader with its kind fixed (ONE_KIND; -1 and -2: as the instance says), the kinds it can draw
  // (MB_HAS), whether it carries the droplet
  static const struct {
    const char *tag;
    int one_kind, vs_ad, droplet;
    const char *has;
  } groups[MB_PROGS] = {
      [MB_PROG_UI] = {"ui", -1, 0, 0, "(K) == 0 || (K) == 1 || (K) == 2 || (K) == 3 || (K) == 4 || (K) == 9 || (K) == 10 || (K) == 11 || (K) == 16 || (K) == 17 || (K) == 18"},
      [MB_PROG_UI_AD] = {"ui_ad", -2, 1, 0, "(K) == 0 || (K) == 2 || (K) == 7 || (K) == 10 || (K) == 11 || (K) == 18"},
      [MB_PROG_FROSTED] = {"frosted", 5, 0, 0, "(K) == 5"},
      [MB_PROG_LIQUID_MERGED] = {"liquid_merged", 6, 2, 0, "(K) == 6"},
      [MB_PROG_LIQUID_SINGLE] = {"liquid_single", 13, 2, 1, "(K) == 6"},
      [MB_PROG_LENS] = {"lens", 8, 0, 0, "(K) == 8"},
      [MB_PROG_LIQUID_PLAIN] = {"liquid_plain", 13, 2, 0, "(K) == 6"},
  };
  int g = slot >= 0 && slot < MB_PROGS ? slot : MB_PROG_UI;
  snprintf(fs_head, fs_head_n, "#version 300 es\n#define ONE_KIND %d\n#define MB_HAS(K) (%s)\n#define MB_HAS_DROPLET %d\n",
           groups[g].one_kind, groups[g].has, groups[g].droplet);
  const char *vs_head = groups[g].vs_ad == 2 ? head_glass : (groups[g].vs_ad ? head_ad : head_plain);
  int vs_idx = groups[g].vs_ad == 2 ? 3 : (groups[g].vs_ad ? 1 : 0);
  prog_src f = {groups[g].tag, vs_head, VS, fs_head, FS, vs_idx};
  return f;
}

// Programs made ahead (a host that defines MB_PROGS_AHEAD: Android's). A new context draws its first frame, then the
// host starts a thread of its own with a context sharing this one's objects (progs_ahead_start), which links what the
// GL thread has none of yet (gl_progs_ahead below), the heavy glass first, and hands each over here as it is linked:
// a program the GL thread first needs (liquid glass bonding as it is first dragged, frosted glass as a panel first
// opens) is taken from here (ahead_take), not compiled in that frame, which a fresh install's or an update's first
// drag would wait a large share of a second for (the binary cache, prog_cache_load, keeps only what was linked before).
// A slot the GL thread made itself, or took, is claimed: the thread skips it, or lets go of what it made of it.
static pthread_mutex_t ahead_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ahead_cv;
static pthread_once_t ahead_cv_once = PTHREAD_ONCE_INIT;
// the context the programs are made ahead for (gl_setup's, counted), what of it was handed over, and claimed
static unsigned ahead_gen;
static GLuint ahead_progs[MB_SLOTS];
static unsigned ahead_claimed;
static unsigned ahead_compiling; // under ahead_mu, only links started by the current generation
// (under ahead_mu) foreground draw and animation deadlines for the background compiler
static int ahead_in_frame;
static uint64_t ahead_last_frame_end_ns;
static uint64_t ahead_busy_until_ns;
static uint64_t ahead_optional_until_ns;
// (GL thread) a new context's: the thread started after its first frame (gl_present_kept)
static int ahead_due;
// (any thread) the programs made ahead fenced off (gl_progs_ahead_fence): started again after the next frame drawn
static int ahead_rearm;

// Foreground-frame & active-animation yield thresholds for background shader precompilation.
#define MB_AHEAD_ANIM_GAP_NS 50000000ull        // 50 ms: adjacent frames < 50 ms apart (>= 20 fps) => active animation
#define MB_AHEAD_ANIM_COOLDOWN_NS 120000000ull  // 120 ms: hold off until foreground has been idle for 120 ms
#define MB_AHEAD_LIGHT_YIELD_NS 1500000ull      // 1.5 ms: essential programs between light startup frames
#define MB_AHEAD_IDLE_YIELD_NS 4000000ull       // 4 ms: brief yield after isolated frame (e.g. cold-start first frame)
#define MB_AHEAD_IN_FRAME_WAIT_NS 200000000ull  // 200 ms: safety cap while ahead_in_frame == 1 (fail-open vs deadlock)

#define MB_AHEAD_JOIN_WAIT_NS 5000000000ull // fall back to a foreground link if the worker stalls

#define MB_AHEAD_ESSENTIAL_MASK ((1u << MB_PROG_UI) | (1u << MB_SLOT_RECT) | (1u << MB_SLOT_FLAT) | \
                                 (1u << MB_SLOT_POST) | (1u << MB_PROG_FROSTED) | (1u << MB_PROG_UI_AD) | \
                                 (1u << MB_PROG_LIQUID_PLAIN) | (1u << MB_PROG_LIQUID_SINGLE))

// Compilation order for background pre-linking: universal first-screen & progressive-blur shaders (slots 0..4: UI,
// RECT, FLAT, POST, FROSTED) link before heavier Liquid Glass / adaptive-ink shaders (slots 5..7)
// so non-glass first screens never stall on unused glass links; already-compiled slots are marked in ahead_claimed
// and skipped in O(1).
static const int gl_progs_ahead_order[MB_SLOTS] = {
    MB_PROG_UI,       MB_SLOT_RECT,         MB_SLOT_FLAT,          MB_SLOT_POST,     MB_PROG_FROSTED,
    MB_PROG_UI_AD,    MB_PROG_LIQUID_PLAIN, MB_PROG_LIQUID_SINGLE, MB_SLOT_GRAD,     MB_SLOT_PIC,
    MB_SLOT_SHADOW,   MB_SLOT_ATLAS,        MB_SLOT_LIQUID_FAST,   MB_SLOT_VEIL,     MB_SLOT_ADAPTIVE,
    MB_SLOT_AD_PEAK,  MB_PROG_LENS,         MB_PROG_LIQUID_MERGED,
};
_Static_assert(sizeof gl_progs_ahead_order / sizeof gl_progs_ahead_order[0] == MB_SLOTS,
               "gl_progs_ahead_order must cover every MB_SLOTS entry");

static void ahead_cv_init(void) {
  pthread_condattr_t attr;
  pthread_condattr_init(&attr);
#if !defined(__APPLE__)
  pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
#endif
  pthread_cond_init(&ahead_cv, &attr);
  pthread_condattr_destroy(&attr);
}

static void ahead_cv_ensure(void) { pthread_once(&ahead_cv_once, ahead_cv_init); }

static uint64_t ahead_monotonic_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

// (caller holds ahead_mu) waits on ahead_cv until monotonic deadline `until_ns` or broadcast
static void ahead_cond_wait_until_ns(uint64_t until_ns, uint64_t now_ns) {
#if defined(__APPLE__)
  uint64_t rel_ns = until_ns > now_ns ? (until_ns - now_ns) : 0ull;
  struct timespec rel = {(time_t)(rel_ns / 1000000000ull), (long)(rel_ns % 1000000000ull)};
  pthread_cond_timedwait_relative_np(&ahead_cv, &ahead_mu, &rel);
#else
  (void)now_ns;
  struct timespec abs_ts = {(time_t)(until_ns / 1000000000ull), (long)(until_ns % 1000000000ull)};
  pthread_cond_timedwait(&ahead_cv, &ahead_mu, &abs_ts);
#endif
}

// (GL thread, foreground !offscreen frame start) marks foreground draw active so ahead worker pauses before next link
static uint64_t gl_progs_ahead_frame_begin(void) {
  ahead_cv_ensure();
  pthread_mutex_lock(&ahead_mu);
  ahead_in_frame = 1;
  pthread_mutex_unlock(&ahead_mu);
  return ahead_monotonic_ns();
}

// Under ahead_mu. Published programs count even before the foreground takes them.
static int ahead_essential_pending(void) {
  unsigned missing = MB_AHEAD_ESSENTIAL_MASK & ~ahead_claimed;
  for (int slot = 0; missing && slot < MB_SLOTS; slot++)
    if ((missing & (1u << slot)) && !ahead_progs[slot]) return 1;
  return 0;
}

// (GL thread, foreground !offscreen frame end; deterministic timestamp entrypoint for tests)
static void gl_progs_ahead_frame_end_at(uint64_t now_ns, int light_frame) {
  ahead_cv_ensure();
  pthread_mutex_lock(&ahead_mu);
  ahead_in_frame = 0;
  int animating = ahead_last_frame_end_ns && now_ns >= ahead_last_frame_end_ns &&
                  now_ns - ahead_last_frame_end_ns < MB_AHEAD_ANIM_GAP_NS;
  // The worker can finish the last essential link before the next frame. Keep the full
  // cooldown for subsequent slots even then, or if an essential link failed.
  ahead_optional_until_ns = now_ns + (animating ? MB_AHEAD_ANIM_COOLDOWN_NS : MB_AHEAD_IDLE_YIELD_NS);
  ahead_busy_until_ns = animating && light_frame && ahead_essential_pending()
                            ? now_ns + MB_AHEAD_LIGHT_YIELD_NS
                            : ahead_optional_until_ns;
  ahead_last_frame_end_ns = now_ns;
  pthread_cond_broadcast(&ahead_cv);
  pthread_mutex_unlock(&ahead_mu);
}

static int ahead_light_frame(uint64_t elapsed_ns, int32_t count, uint32_t flags, int drew_glass) {
  return elapsed_ns < 2000000ull && count <= 64 && !drew_glass &&
         !(flags & (MB_SCAN_GLASS | MB_SCAN_VEIL | MB_SCAN_BLUR_LAYER));
}

static void gl_progs_ahead_frame_end(uint64_t begin_ns, int32_t count, uint32_t flags, int drew_glass) {
  uint64_t now_ns = ahead_monotonic_ns();
  gl_progs_ahead_frame_end_at(now_ns, ahead_light_frame(now_ns - begin_ns, count, flags, drew_glass));
}

// Under ahead_mu. Only the first eight slots (the essential ones) may use the shorter deadline.
static uint64_t ahead_slot_deadline(int slot) {
  return (MB_AHEAD_ESSENTIAL_MASK & (1u << slot)) ? ahead_busy_until_ns : ahead_optional_until_ns;
}

// (background ahead thread) waits until foreground is outside a frame and past any active-animation cooldown.
// Returns 1 when ready to compile, or 0 immediately if `gen` was invalidated by ahead_reset() / gl_progs_ahead_fence().
static int gl_progs_ahead_wait_quiet(unsigned gen, int slot) {
  ahead_cv_ensure();
  pthread_mutex_lock(&ahead_mu);
  uint64_t in_frame_deadline = 0;
  for (;;) {
    if (ahead_gen != gen) {
      pthread_mutex_unlock(&ahead_mu);
      return 0;
    }
    uint64_t now_ns = ahead_monotonic_ns();
    if (ahead_in_frame) {
      if (!in_frame_deadline) in_frame_deadline = now_ns + MB_AHEAD_IN_FRAME_WAIT_NS;
      if (now_ns >= in_frame_deadline) {
        pthread_mutex_unlock(&ahead_mu);
        return 1;
      }
      ahead_cond_wait_until_ns(in_frame_deadline, now_ns);
      continue;
    }
    in_frame_deadline = 0;
    uint64_t until = ahead_slot_deadline(slot);
    if (now_ns < until) {
      ahead_cond_wait_until_ns(until, now_ns);
      continue;
    }
    pthread_mutex_unlock(&ahead_mu);
    return 1;
  }
}

#ifdef MB_PROGS_AHEAD
// The threads that make programs ahead. Each first waits for the one before it, whose programs are no longer wanted by
// then: one at a time is in the driver's compiler. A driver's own exit handlers take its compiler down, and a thread
// still in it crashes the process (seen with Mesa), so `exit` waits for them; at most this long, for the main thread
// must not be held by a slow compiler.
static uint64_t ahead_exit_wait_ns = 300000000ull;  // 300 ms (longer in a test)
typedef struct {
  void *(*run)(void *arg);
  void *arg;
  pthread_t before;
  int after_one;
} ahead_run;
static pthread_mutex_t ahead_thread_mu = PTHREAD_MUTEX_INITIALIZER;
// (all under ahead_thread_mu) the last one started, not joined yet; whether `exit` waits for them; none started after
static pthread_t ahead_thread;
static int ahead_thread_on, ahead_exit_told, ahead_exiting;
// (under ahead_mu) the threads not over; the code the process exits with, where the host said it (ahead_exit_with)
static int ahead_threads_n, ahead_exit_code, ahead_exit_code_known;

static void gl_progs_ahead_fence(void);

// (any thread, before `exit(code)`: an exit handler is not told the code) the first said is the one
static void ahead_exit_with(int code) {
  pthread_mutex_lock(&ahead_mu);
  if (!ahead_exit_code_known) ahead_exit_code = code, ahead_exit_code_known = 1;
  pthread_mutex_unlock(&ahead_mu);
}

static void *ahead_thread_main(void *p) {
  ahead_run r = *(ahead_run *)p;
  free(p);
  if (r.after_one) pthread_join(r.before, NULL);
  void *ret = r.run(r.arg);
  pthread_mutex_lock(&ahead_mu);
  ahead_threads_n--;
  pthread_cond_broadcast(&ahead_cv);
  pthread_mutex_unlock(&ahead_mu);
  return ret;
}

// The process ended with a thread in the driver, whose exit handlers are therefore not run: what `exit` had left to run
// of this library's (the app's own: registered before the first thread was started), what is printed written, and out.
static void ahead_exit_now(int code) {
  extern void *__dso_handle __attribute__((visibility("hidden")));
  extern void __cxa_finalize(void *);
  __cxa_finalize(&__dso_handle);
  fflush(NULL);
  _exit(code);
}

// (by `exit`) stopped before the next program; the one the driver is making is waited for, up to ahead_exit_wait_ns
static void ahead_threads_end(void) {
  pthread_mutex_lock(&ahead_thread_mu);
  ahead_exiting = 1;
  gl_progs_ahead_fence();
  pthread_mutex_lock(&ahead_mu);
  uint64_t t0 = ahead_monotonic_ns(), until = t0 + ahead_exit_wait_ns, now = t0;
  while (ahead_threads_n && now < until) {
    ahead_cond_wait_until_ns(until, now);
    now = ahead_monotonic_ns();
  }
  int left = ahead_threads_n, code = ahead_exit_code, known = ahead_exit_code_known;
  pthread_mutex_unlock(&ahead_mu);
  if (!left && ahead_thread_on) {
    pthread_join(ahead_thread, NULL);
    ahead_thread_on = 0;
  }
  pthread_mutex_unlock(&ahead_thread_mu);
  int ms = (int)((now - t0) / 1000000);
  if (left) {
    LOG("exit: a program is still being made ahead after %d ms, the driver's exit handlers %s", ms,
        known ? "left out" : "run all the same (exit code not known)");
    if (known) ahead_exit_now(code);
  } else if (ms >= 100) {
    LOG("exit waited %d ms for a program being made ahead", ms);
  }
}

// `run(arg)` on a thread of its own. 0: it will not run, and `arg` is still the caller's.
static int ahead_thread_start(void *(*run)(void *), void *arg) {
  ahead_run *r = (ahead_run *)malloc(sizeof *r);
  if (!r) return 0;
  ahead_cv_ensure();
  pthread_mutex_lock(&ahead_thread_mu);
  *r = (ahead_run){run, arg, ahead_thread, ahead_thread_on};
  // (the driver, loaded before, has its handlers called after this one)
  if (!ahead_exit_told) ahead_exit_told = atexit(ahead_threads_end) == 0;
  pthread_mutex_lock(&ahead_mu);
  pthread_t t;
  int ok = !ahead_exiting && pthread_create(&t, NULL, ahead_thread_main, r) == 0;
  if (ok) ahead_thread = t, ahead_thread_on = 1, ahead_threads_n++;
  pthread_mutex_unlock(&ahead_mu);
  pthread_mutex_unlock(&ahead_thread_mu);
  if (!ok) free(r);
  return ok;
}

// (the host's; GL thread, the context current) a thread started that makes the programs of `gen` ahead, in a context of
// its own sharing the current one's objects, by gl_progs_ahead
static void progs_ahead_start(unsigned gen);
#endif

// (GL thread) a new context's: what was handed over of the old one let go with it (made in the old context's objects)
static void ahead_reset(void) {
  ahead_cv_ensure();
  pthread_mutex_lock(&ahead_mu);
  ahead_gen++;
  ahead_compiling = 0;
  memset(ahead_progs, 0, sizeof ahead_progs);
  ahead_claimed = 0;
  ahead_in_frame = 0;
  ahead_last_frame_end_ns = 0;
  ahead_busy_until_ns = ahead_optional_until_ns = 0;
  pthread_cond_broadcast(&ahead_cv);
  pthread_mutex_unlock(&ahead_mu);
  ahead_due = 1;
}

// (any thread: Android's surfaceDestroyed, Native.surfaceGone) the thread making programs ahead stopped before its next
// program, what it has handed over kept (the context they are in may well be kept with the surface gone,
// setPreserveEGLContextOnPause; one made anew lets go of them, ahead_reset), the rest made ahead again once a frame is
// drawn on a surface again (gl_present_kept). A thread not yet in its own context makes none (gl_progs_ahead_live).
static void gl_progs_ahead_fence(void) {
  ahead_cv_ensure();
  pthread_mutex_lock(&ahead_mu);
  ahead_gen++;
  ahead_compiling = 0;
  pthread_cond_broadcast(&ahead_cv);
  pthread_mutex_unlock(&ahead_mu);
  __atomic_store_n(&ahead_rearm, 1, __ATOMIC_RELEASE);
}

// (any thread) whether programs made ahead for `gen` are still wanted
static int gl_progs_ahead_live(unsigned gen) {
  pthread_mutex_lock(&ahead_mu);
  int live = ahead_gen == gen;
  pthread_mutex_unlock(&ahead_mu);
  return live;
}

// A fenced worker must not clear the same slot in a newer generation.
static inline int ahead_finish(unsigned gen, int slot, GLuint p) {
  pthread_mutex_lock(&ahead_mu);
  int keep = p && ahead_gen == gen && !(ahead_claimed & (1u << slot));
  if (ahead_gen == gen) ahead_compiling &= ~(1u << slot);
  if (keep) ahead_progs[slot] = p;
  pthread_cond_broadcast(&ahead_cv);
  pthread_mutex_unlock(&ahead_mu);
  return keep;
}

// (GL thread) the program of `slot` made ahead, taken (0: none yet); the slot claimed either way
static GLuint ahead_take_locked(int slot) {
  GLuint p = ahead_progs[slot];
  ahead_progs[slot] = 0;
  ahead_claimed |= 1u << slot;
  return p;
}

static GLuint ahead_take(int slot) {
  pthread_mutex_lock(&ahead_mu);
  GLuint p = ahead_take_locked(slot);
  pthread_mutex_unlock(&ahead_mu);
  return p;
}

// Join only work past the frame gate: the worker never waits for this frame while its bit is set.
static GLuint ahead_take_wait(int slot) {
  ahead_cv_ensure();
  pthread_mutex_lock(&ahead_mu);
  uint64_t deadline = 0;
  while (!ahead_progs[slot] && (ahead_compiling & (1u << slot))) {
    uint64_t now = ahead_monotonic_ns();
    if (!deadline) deadline = now + MB_AHEAD_JOIN_WAIT_NS;
    if (now >= deadline) break;
    ahead_cond_wait_until_ns(deadline, now);
  }
  GLuint p = ahead_take_locked(slot);
  pthread_mutex_unlock(&ahead_mu);
  return p;
}

// (GL thread) the program of `slot` made ahead if already linked (0: not ready yet, slot left unclaimed)
static GLuint ahead_take_if_ready(int slot) {
  pthread_mutex_lock(&ahead_mu);
  GLuint p = ahead_progs[slot];
  if (p) {
    ahead_progs[slot] = 0;
    ahead_claimed |= 1u << slot;
  }
  pthread_mutex_unlock(&ahead_mu);
  return p;
}

// Both contexts publish only linked programs. Each owns its own set of shared vertex shaders.
static GLuint link_source(const prog_src *s, GLuint *vs, int retrievable) {
  if (!*vs) *vs = compile2(GL_VERTEX_SHADER, s->vs_head, s->vs_body, s->tag);
  if (!*vs) return 0;
  GLuint fs = compile2(GL_FRAGMENT_SHADER, s->fs_head, s->fs_body, s->tag);
  if (!fs) return 0;
  GLuint p = glCreateProgram();
  if (!p) {
    LOG("program %s: create failed", s->tag);
    glDeleteShader(fs);
    return 0;
  }
  if (retrievable) glProgramParameteri(p, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
  glAttachShader(p, *vs);
  glAttachShader(p, fs);
  glLinkProgram(p);
  glDeleteShader(fs);
  GLint ok = 0;
  glGetProgramiv(p, GL_LINK_STATUS, &ok);
  if (ok == GL_TRUE) return p;
  char log[2048] = {0};
  glGetProgramInfoLog(p, sizeof log, NULL, log);
  LOG("program %s: link failed: %s", s->tag, log);
  glDeleteProgram(p);
  return 0;
}

static GLuint link_prog_impl(const prog_src *s, GLuint *vs, int cache_only) {
  char path[640], dir[512];
  int use_cache = prog_cache_dir_copy(dir) && prog_bin_capable();
  if (use_cache) {
    prog_cache_path(path, sizeof path, dir, s->tag, s->vs_head, s->vs_body, s->fs_head, s->fs_body);
    GLuint cached = prog_cache_load(path, s->tag);
    if (cached) return cached;
    if (!cache_only) prog_cache_misses++;
  }
  if (cache_only) return 0;
  GLuint p = link_source(s, vs, use_cache);
  if (!p) {
    // One clean source build on the drawing thread only, without a binary hint or either old shader.
    if (*vs) glDeleteShader(*vs);
    *vs = 0;
    return link_source(s, vs, 0);
  }
  if (use_cache && prog_cache_save(dir, path, p)) prog_cache_stores++;
  return p;
}

// (GL thread) the program of `slot`:
// - mode 0: made ahead, else binary cache, else compiled now (claims slot)
// - mode 1 (gl_setup preload): binary cache only, never compiled
// - mode 2 (tiny-frame fast path): already-linked ahead program only (zero disk I/O, zero SHA-256)
static GLuint slot_prog(int slot, int mode) {
  if (prog_failed[slot]) return 0;
  if (mode == 2) {
    GLuint p = ahead_take_if_ready(slot);
    if (p) {
      char fs_head[MB_FS_HEAD];
      prog_src s = prog_src_of(slot, fs_head, sizeof fs_head);
      LOG("program %s taken as made ahead", s.tag);
    }
    return p;
  }
  char fs_head[MB_FS_HEAD];
  prog_src s = prog_src_of(slot, fs_head, sizeof fs_head);
  if (mode == 0) {
    GLuint p = ahead_take_wait(slot);
    if (p) {
      LOG("program %s taken as made ahead", s.tag);
      return p;
    }
  }
  GLuint *vs_slots[9] = {&vs_main, &vs_main_ad, &vs_post, &vs_main_glass, &vs_grad, &vs_pic, &vs_shadow, &vs_atlas, &vs_liquid_fast};
  struct timespec t0, t1;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  GLuint p = link_prog_impl(&s, vs_slots[s.vs], mode != 0);
  if (!p && mode == 0) prog_failed[slot] = 1;
  if (p && mode != 0) ahead_take(slot);
  // (what a frame waited for a program, in the host's log: a stall to be found there, not guessed at)
  if (p && mode == 0) {
    clock_gettime(CLOCK_MONOTONIC, &t1);
    LOG("program %s made on the GL thread in %.1f ms", s.tag,
        (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6);
  }
  return p;
}

// The program of group `slot` (MB_PROG_*), made (or loaded from the binary cache, or taken as made ahead) on first use,
// its textures' units set; none (p 0) on failure or a cache-only miss.
static kprog make_prog_impl(int slot, int cache_only) {
  GLuint p = slot_prog(slot, cache_only);
  if (!p) {
    kprog empty = {0};
    return empty;
  }
  kprog k = {.p = p};
  k.vp = glGetUniformLocation(k.p, "u_vp");
  k.origin = glGetUniformLocation(k.p, "u_origin");
  k.scale = glGetUniformLocation(k.p, "u_scale");
  k.top = glGetUniformLocation(k.p, "u_top");
  k.fc = glGetUniformLocation(k.p, "u_fc");
  k.map = glGetUniformLocation(k.p, "u_map");
  k.uvc = glGetUniformLocation(k.p, "u_uvc");
  k.gb = glGetUniformLocation(k.p, "u_gb");
  k.shape = glGetUniformLocation(k.p, "u_shape");
  k.rad = glGetUniformLocation(k.p, "u_rad");
  k.n = glGetUniformLocation(k.p, "u_n");
  k.through = glGetUniformLocation(k.p, "u_through");
  k.prog_half = glGetUniformLocation(k.p, "u_prog_half");
  k.glight = glGetUniformLocation(k.p, "u_glight");
  k.ad_box = glGetUniformLocation(k.p, "u_ad_box");
  k.ad_n = glGetUniformLocation(k.p, "u_ad_n");
  k.ad_cur = glGetUniformLocation(k.p, "u_ad_cur");
  k.img_mips = glGetUniformLocation(k.p, "u_img_mips");
  k.base_inst = glGetUniformLocation(k.p, "u_base_inst");
  // (its uniforms set as it is first used: use_prog)
  k.gen = prog_gen - 1;
  k.ad_cur_sent = ~0u;
  prog_now = k.p;
  gl_use(k.p);
  GLint loc;
  if ((loc = glGetUniformLocation(k.p, "u_atlas")) >= 0) glUniform1i(loc, 0);
  if ((loc = glGetUniformLocation(k.p, "u_img")) >= 0) glUniform1i(loc, 1);
  if ((loc = glGetUniformLocation(k.p, "u_bd")) >= 0) glUniform1i(loc, 2);
  if ((loc = glGetUniformLocation(k.p, "u_catlas")) >= 0) glUniform1i(loc, 4);
  if ((loc = glGetUniformLocation(k.p, "u_ad")) >= 0) glUniform1i(loc, 5);
  if ((loc = glGetUniformLocation(k.p, "u_veil")) >= 0) glUniform1i(loc, 6);
  if ((loc = glGetUniformLocation(k.p, "u_inst")) >= 0) glUniform1i(loc, 7);
#if MB_GLES_WIDE_GAMUT
  if ((loc = glGetUniformLocation(k.p, "u_gamut")) >= 0) glUniform1f(loc, 0.0f);
#endif
  if (k.img_mips >= 0) glUniform1i(k.img_mips, 1);
  return k;
}

static kprog make_prog(int slot) { return make_prog_impl(slot, 0); }

static void ensure_prog_flat_impl(int cache_only) {
  if (prog_flat) return;
  GLuint p = slot_prog(MB_SLOT_FLAT, cache_only);
  if (!p) return;
  prog_flat = p;
  uf_vp = glGetUniformLocation(prog_flat, "u_vp");
  uf_base_inst = glGetUniformLocation(prog_flat, "u_base_inst");
  gl_inst_unit(prog_flat);
}

static void ensure_prog_flat(void) { ensure_prog_flat_impl(0); }

static void ensure_prog_rect_impl(int cache_only) {
  if (prog_rect) return;
  GLuint p = slot_prog(MB_SLOT_RECT, cache_only);
  if (!p) return;
  prog_rect = p;
  ur_vp = glGetUniformLocation(prog_rect, "u_vp");
  ur_scale = glGetUniformLocation(prog_rect, "u_scale");
  ur_top = glGetUniformLocation(prog_rect, "u_top");
  ur_fc = glGetUniformLocation(prog_rect, "u_fc");
  ur_base_inst = glGetUniformLocation(prog_rect, "u_base_inst");
  gl_inst_unit(prog_rect);
}

static void ensure_prog_grad_impl(int cache_only) {
  if (prog_grad) return;
  GLuint p = slot_prog(MB_SLOT_GRAD, cache_only);
  if (!p) return;
  prog_grad = p;
  ug_vp = glGetUniformLocation(prog_grad, "u_vp");
  ug_scale = glGetUniformLocation(prog_grad, "u_scale");
  ug_top = glGetUniformLocation(prog_grad, "u_top");
  ug_fc = glGetUniformLocation(prog_grad, "u_fc");
  ug_base_inst = glGetUniformLocation(prog_grad, "u_base_inst");
  gl_inst_unit(prog_grad);
}

static void ensure_prog_pic_impl(int cache_only) {
  if (prog_pic) return;
  GLuint p = slot_prog(MB_SLOT_PIC, cache_only);
  if (!p) return;
  prog_pic = p;
  up_vp = glGetUniformLocation(prog_pic, "u_vp");
  up_scale = glGetUniformLocation(prog_pic, "u_scale");
  up_top = glGetUniformLocation(prog_pic, "u_top");
  up_fc = glGetUniformLocation(prog_pic, "u_fc");
  up_base_inst = glGetUniformLocation(prog_pic, "u_base_inst");
  GLuint was = gl_bound;
  gl_use(prog_pic);
  GLint loc;
  if ((loc = glGetUniformLocation(prog_pic, "u_img")) >= 0) glUniform1i(loc, 1);
  if ((loc = glGetUniformLocation(prog_pic, "u_inst")) >= 0) glUniform1i(loc, 7);
  if (was != prog_pic) gl_use(was);
}

static void ensure_prog_shadow_impl(int cache_only) {
  if (prog_shadow) return;
  GLuint p = slot_prog(MB_SLOT_SHADOW, cache_only);
  if (!p) return;
  prog_shadow = p;
  us_vp = glGetUniformLocation(prog_shadow, "u_vp");
  us_scale = glGetUniformLocation(prog_shadow, "u_scale");
  us_top = glGetUniformLocation(prog_shadow, "u_top");
  us_fc = glGetUniformLocation(prog_shadow, "u_fc");
  us_base_inst = glGetUniformLocation(prog_shadow, "u_base_inst");
  gl_inst_unit(prog_shadow);
}

static void ensure_prog_atlas_impl(int cache_only) {
  if (prog_atlas) return;
  GLuint p = slot_prog(MB_SLOT_ATLAS, cache_only);
  if (!p) return;
  prog_atlas = p;
  ua_vp = glGetUniformLocation(prog_atlas, "u_vp");
  ua_scale = glGetUniformLocation(prog_atlas, "u_scale");
  ua_top = glGetUniformLocation(prog_atlas, "u_top");
  ua_fc = glGetUniformLocation(prog_atlas, "u_fc");
  ua_base_inst = glGetUniformLocation(prog_atlas, "u_base_inst");
  GLuint was = gl_bound;
  gl_use(prog_atlas);
  GLint loc;
  if ((loc = glGetUniformLocation(prog_atlas, "u_atlas")) >= 0) glUniform1i(loc, 0);
  if ((loc = glGetUniformLocation(prog_atlas, "u_inst")) >= 0) glUniform1i(loc, 7);
  if (was != prog_atlas) gl_use(was);
}

static void ensure_prog_liquid_fast_impl(int cache_only) {
  if (prog_liquid_fast.p) return;
  prog_liquid_fast = make_prog_impl(MB_SLOT_LIQUID_FAST, cache_only);
}

// Cold-start Android splash frames emit 6 instances (1 ground + 5 mascot SDF rects; Starting->Stacked emits 8 before
// Home arrives). Frames with at most 16 instances reuse MB_PROG_UI instead of synchronously compiling auxiliary
// fast-path programs (prog_rect / prog_flat / prog_grad / prog_pic / prog_shadow / prog_atlas / prog_liquid_fast) on
// the GL thread; they still pick them up immediately if gl_setup() preloaded them from disk or gl_progs_ahead()
// finished linking them (mode 2: zero disk I/O or SHA-256 per frame).
#define MB_TINY_FRAME_PIECES 16

static int fast_slot_of(int fk) {
  switch (fk) {
    case MB_FAST_RECT: return MB_SLOT_RECT;
    case MB_FAST_GRAD: return MB_SLOT_GRAD;
    case MB_FAST_PIC: return MB_SLOT_PIC;
    case MB_FAST_SHADOW: return MB_SLOT_SHADOW;
    case MB_FAST_ATLAS: return MB_SLOT_ATLAS;
    default: return -1;
  }
}

static GLuint fast_prog_get(int fk) {
  switch (fk) {
    case MB_FAST_RECT: return prog_rect;
    case MB_FAST_GRAD: return prog_grad;
    case MB_FAST_PIC: return prog_pic;
    case MB_FAST_SHADOW: return prog_shadow;
    case MB_FAST_ATLAS: return prog_atlas;
    default: return 0;
  }
}

static int fast_prog_available(int fk, int allow_compile) {
  if (fk == MB_FAST_NONE) return 0;
  if (fast_prog_get(fk)) return 1;
  int sl = fast_slot_of(fk);
  return sl >= 0 && allow_compile && !prog_failed[sl];
}

// (GL thread) whether fast-path `fk` is ready to draw: taken from ahead if ready on tiny frames (mode 2), and
// compiled synchronously only when `allow_compile` (larger frames).
static int fast_prog_ready(int fk, int allow_compile) {
  int mode = allow_compile ? 0 : 2;
  switch (fk) {
    case MB_FAST_RECT: ensure_prog_rect_impl(mode); return prog_rect ? MB_FAST_RECT : MB_FAST_NONE;
    case MB_FAST_GRAD: ensure_prog_grad_impl(mode); return prog_grad ? MB_FAST_GRAD : MB_FAST_NONE;
    case MB_FAST_PIC: ensure_prog_pic_impl(mode); return prog_pic ? MB_FAST_PIC : MB_FAST_NONE;
    case MB_FAST_SHADOW: ensure_prog_shadow_impl(mode); return prog_shadow ? MB_FAST_SHADOW : MB_FAST_NONE;
    case MB_FAST_ATLAS: ensure_prog_atlas_impl(mode); return prog_atlas ? MB_FAST_ATLAS : MB_FAST_NONE;
    default: return MB_FAST_NONE;
  }
}

static int prog_rect_ready(int allow_compile) {
  return fast_prog_ready(MB_FAST_RECT, allow_compile) != MB_FAST_NONE;
}

static void ensure_post_impl(int cache_only) {
  if (post) return;
  GLuint p = slot_prog(MB_SLOT_POST, cache_only);
  if (!p) return;
  post = p;
  pu_src = glGetUniformLocation(post, "u_src");
  pu_lv1 = glGetUniformLocation(post, "u_lv1");
  pu_lv2 = glGetUniformLocation(post, "u_lv2");
  pu_lv3 = glGetUniformLocation(post, "u_lv3");
  pu_a = glGetUniformLocation(post, "u_a");
  pu_b = glGetUniformLocation(post, "u_b");
  pu_c = glGetUniformLocation(post, "u_c");
}

static int ensure_post(void) {
  ensure_post_impl(0);
  return post != 0;
}

static void ensure_ad_prog_impl(int cache_only) {
  if (ad_prog) return;
  GLuint p = slot_prog(MB_SLOT_ADAPTIVE, cache_only);
  if (!p) return;
  ad_prog = p;
  adu_bd = glGetUniformLocation(ad_prog, "u_bd");
  adu_prev = glGetUniformLocation(ad_prog, "u_prev");
  adu_peak = glGetUniformLocation(ad_prog, "u_peak");
  adu_map = glGetUniformLocation(ad_prog, "u_map");
  adu_uvc = glGetUniformLocation(ad_prog, "u_uvc");
  adu_box = glGetUniformLocation(ad_prog, "u_box");
  adu_param = glGetUniformLocation(ad_prog, "u_param");
}

static void ensure_ad_prog(void) { ensure_ad_prog_impl(0); }

static void ensure_ad_peak_prog_impl(int cache_only) {
  if (ad_peak_prog) return;
  GLuint p = slot_prog(MB_SLOT_AD_PEAK, cache_only);
  if (!p) return;
  ad_peak_prog = p;
  adpu_bd = glGetUniformLocation(ad_peak_prog, "u_bd");
  adpu_map = glGetUniformLocation(ad_peak_prog, "u_map");
  adpu_uvc = glGetUniformLocation(ad_peak_prog, "u_uvc");
  adpu_box = glGetUniformLocation(ad_peak_prog, "u_box");
}

static void ensure_ad_peak_prog(void) { ensure_ad_peak_prog_impl(0); }

static void ensure_veil_prog_impl(int cache_only) {
  if (veil_prog) return;
  GLuint p = slot_prog(MB_SLOT_VEIL, cache_only);
  if (!p) return;
  veil_prog = p;
  vlu_bd = glGetUniformLocation(veil_prog, "u_bd");
  vlu_prev = glGetUniformLocation(veil_prog, "u_prev");
  vlu_map = glGetUniformLocation(veil_prog, "u_map");
  vlu_uvc = glGetUniformLocation(veil_prog, "u_uvc");
  vlu_box = glGetUniformLocation(veil_prog, "u_box");
  vlu_ink = glGetUniformLocation(veil_prog, "u_ink");
  vlu_param = glGetUniformLocation(veil_prog, "u_param");
}

static void ensure_veil_prog(void) { ensure_veil_prog_impl(0); }

#ifdef MB_PROGS_AHEAD
// (the host's thread that makes programs ahead, its own context current, sharing the objects of the GL thread's of
// `gen`) the programs of the slots the GL thread has none of linked, prioritized for first-screen and transition paths
// and paused while the foreground GL thread is drawing or in an active animation, each loaded from or kept in the
// binary cache for the next start and handed over (ahead_progs) once fenced complete (another context draws with it):
// how many. Stops immediately when the GL thread's context is no longer `gen`'s.
static int gl_progs_ahead(unsigned gen) {
  GLint nfmt = 0;
  glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &nfmt);
  char dir[512];
  int use_cache = prog_cache_dir_copy(dir) && nfmt > 0;
  GLuint vs[9] = {0, 0, 0, 0, 0, 0, 0, 0, 0};
  int made = 0;
  for (size_t i = 0; i < sizeof gl_progs_ahead_order / sizeof gl_progs_ahead_order[0]; i++) {
    int slot = gl_progs_ahead_order[i];
    pthread_mutex_lock(&ahead_mu);
    int gone = ahead_gen != gen, claimed = (ahead_claimed >> slot) & 1;
    pthread_mutex_unlock(&ahead_mu);
    if (gone) break;
    if (claimed) continue;
    if (!gl_progs_ahead_wait_quiet(gen, slot)) break;
    pthread_mutex_lock(&ahead_mu);
    gone = ahead_gen != gen;
    claimed = (ahead_claimed >> slot) & 1;
    if (!gone && !claimed) ahead_compiling |= 1u << slot;
    pthread_mutex_unlock(&ahead_mu);
    if (gone) break;
    if (claimed) continue;
    char fs_head[MB_FS_HEAD];
    prog_src s = prog_src_of(slot, fs_head, sizeof fs_head);
    char path[640];
    GLuint p = 0;
    if (use_cache) {
      prog_cache_path(path, sizeof path, dir, s.tag, s.vs_head, s.vs_body, s.fs_head, s.fs_body);
      p = prog_cache_load(path, s.tag);
    }
    if (!p) {
      p = link_source(&s, &vs[s.vs], use_cache);
      if (!p) {
        ahead_finish(gen, slot, 0);
        continue;
      }
      if (use_cache) prog_cache_save(dir, path, p);
    }
    // Synchronize only this context's program-link commands via a fence (GLES 3.0 §5.3) instead of global glFinish(),
    // falling back to glFinish() if the fence cannot be created or does not signal within 2 s.
    GLsync sync = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (sync) {
      glFlush();
      GLenum wait_rc = glClientWaitSync(sync, GL_SYNC_FLUSH_COMMANDS_BIT, 2000000000ull);
      glDeleteSync(sync);
      if (wait_rc != GL_ALREADY_SIGNALED && wait_rc != GL_CONDITION_SATISFIED) {
        glFinish();
      }
    } else {
      glFinish();
    }
    if (ahead_finish(gen, slot, p)) made++;
    else glDeleteProgram(p);
    // Brief inter-slot yield (4 ms) on ahead_cv so back-to-back compilations do not starve the foreground GL thread,
    // while still waking immediately (< 1 ms) when gl_progs_ahead_fence() invalidates `gen`.
    ahead_cv_ensure();
    pthread_mutex_lock(&ahead_mu);
    if (ahead_gen == gen) {
      uint64_t now_ns = ahead_monotonic_ns();
      ahead_cond_wait_until_ns(now_ns + MB_AHEAD_IDLE_YIELD_NS, now_ns);
    }
    pthread_mutex_unlock(&ahead_mu);
  }
  for (int i = 0; i < 9; i++)
    if (vs[i]) glDeleteShader(vs[i]);
  return made;
}
#endif

// (gl_setup) the programs already in the binary cache loaded, none compiled.
static void gl_preload_cached_progs(void) {
  char dir[512];
  if (!prog_cache_dir_copy(dir) || !prog_bin_capable()) return;
  for (int g = 0; g < MB_PROGS; g++)
    if (!progs[g].p) progs[g] = make_prog_impl(g, 1);
  ensure_prog_flat_impl(1);
  ensure_prog_rect_impl(1);
  ensure_prog_grad_impl(1);
  ensure_prog_pic_impl(1);
  ensure_prog_shadow_impl(1);
  ensure_prog_atlas_impl(1);
  ensure_prog_liquid_fast_impl(1);
  ensure_post_impl(1);
  ensure_ad_prog_impl(1);
  ensure_ad_peak_prog_impl(1);
  ensure_veil_prog_impl(1);
  prog_now = 0;
  prog_cur = NULL;
  gl_use(0);
}

// An atlas of `pages` pages of `side` texels square (`colour`: colour glyphs', RGBA; else the words', a byte a texel):
// a texture array however many, as the shader takes it.
static GLuint gl_atlas_make_sized(int colour, int side, int pages) {
  GLuint t = 0;
  glGenTextures(1, &t);
  glBindTexture(GL_TEXTURE_2D_ARRAY, t);
  glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, colour ? GL_RGBA8 : GL_R8, side, side, pages > 0 ? pages : 1);
  glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  return t;
}

static int gl_atlas_initial_side(int colour) {
  int side = gl_atlas_side_for(colour);
  return colour ? 0 : (side < 1024 ? side : 1024);
}

static void gl_atlas_plots_forget(int c, int from) {
  for (int p = from; p < MB_ATLAS_PAGES_MOST; p++) gl_atlas_written_plots[c][p] = 0;
}

// Keep the logical page size unless even the first square needs a smaller allocation.
static GLuint gl_atlas_first(int c, int desired, int max_2d, int max_3d, int logical, int pages) {
  int side = mb_atlas_side_initial(desired, max_2d);
  int initial = side;
  GLenum first_err = GL_NO_ERROR;
  while (side > 0) {
    for (int i = 0; i < 16 && glGetError() != GL_NO_ERROR; i++) {}
    GLuint t = gl_atlas_make_sized(c, side, pages);
    GLenum err = glGetError();
    if (err == GL_NO_ERROR) {
      gl_atlas_tex_side[c] = side;
      gl_atlas_plots_forget(c, 0);
      gl_atlas_side[c] = side == initial ? logical : side;
      if (side != desired) {
        LOG("atlas[%d]: fallback side=%d (desired=%d first_err=0x%x max_2d=%d max_3d=%d)",
            c, side, desired, (unsigned)first_err, max_2d, max_3d);
      }
      return t;
    }
    if (err == GL_OUT_OF_MEMORY) gl_record_oom();
    if (first_err == GL_NO_ERROR) first_err = err;
    glDeleteTextures(1, &t);
    side = mb_atlas_side_fallback(side, max_3d);
  }
  LOG("atlas[%d]: failed to allocate storage at any side (desired=%d first_err=0x%x max_2d=%d max_3d=%d)",
      c, desired, (unsigned)first_err, max_2d, max_3d);
  return 0;
}

static GLuint gl_atlas_make_init(int colour, int max_2d, int max_3d) {
  int desired = colour ? MB_ATLAS_COLOR : MB_ATLAS;
  return gl_atlas_first(!!colour, desired, max_2d, max_3d, mb_atlas_side_initial(desired, max_2d), 1);
}

static int gl_atlas_ensure_color(void) {
  if (catlas) return 1;
  int side = gl_atlas_side_for(1);
  catlas = gl_atlas_make_init(1, gl_max_2d, gl_max_3d);
  // A smaller page invalidates the coordinates already queued for this frame.
  return catlas && side == gl_atlas_side_for(1);
}

// Fixed pitch even when a storage failure changes the logical side.
static int gl_atlas_plots_grid(int c) { return (c ? MB_ATLAS_COLOR : MB_ATLAS) >> 9; }

static void gl_atlas_plots_mark(int c, int page, int x, int y, int w, int h) {
  int grid = gl_atlas_plots_grid(c);
  for (int py = y >> 9; py <= (y + h - 1) >> 9; py++)
    for (int px = x >> 9; px <= (x + w - 1) >> 9; px++)
      gl_atlas_written_plots[c][page] |= 1ULL << (py * grid + px);
}

// The most pages an atlas may have: atlas_pages.h's, as many as the context's arrays take, as many as were made where
// one more failed to be.
static int gl_atlas_most(int colour) {
  int device_most = gl_atlas_layers_most;
  int side = gl_atlas_side_for(colour);
  int n = colour ? mb_atlas_pages_cap(side, 4, device_most) : mb_atlas_pages_cap(side, 1, device_most);
  int fail = gl_atlas_fail_most[colour ? 1 : 0];
  return fail > 0 && fail < n ? fail : n;
}

// Replace the array only after every retained plot has been copied successfully.
static int gl_atlas_resize(int c, int side, int n) {
  GLuint *tex = c ? &catlas : &atlas;
  for (int i = 0; i < 16 && glGetError() != GL_NO_ERROR; i++) {}
  GLuint t = gl_atlas_make_sized(c, side, n);
  GLenum make_err = glGetError();
  if (make_err != GL_NO_ERROR) {
    if (make_err == GL_OUT_OF_MEMORY) gl_record_oom();
    glDeleteTextures(1, &t);
    return 0;
  }
  int keep = n < gl_atlas_have[c] ? n : gl_atlas_have[c];
  int grid = gl_atlas_plots_grid(c);
  int copy_side = gl_atlas_tex_side[c] < side ? gl_atlas_tex_side[c] : side;
  int copied = 1;
  if (keep > 0 && *tex) {
    GLint read_was = 0, pack_pbo = 0, unpack_pbo = 0;
    GLint p_align = 4, p_row = 0, p_spx = 0, p_srow = 0;
    GLint u_align = 4, u_row = 0, u_spx = 0, u_srow = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_was);
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pack_pbo);
    glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &unpack_pbo);
    glGetIntegerv(GL_PACK_ALIGNMENT, &p_align);
    glGetIntegerv(GL_PACK_ROW_LENGTH, &p_row);
    glGetIntegerv(GL_PACK_SKIP_PIXELS, &p_spx);
    glGetIntegerv(GL_PACK_SKIP_ROWS, &p_srow);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &u_align);
    glGetIntegerv(GL_UNPACK_ROW_LENGTH, &u_row);
    glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &u_spx);
    glGetIntegerv(GL_UNPACK_SKIP_ROWS, &u_srow);
    if (pack_pbo) glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    if (unpack_pbo) glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    glPixelStorei(GL_PACK_SKIP_PIXELS, 0);
    glPixelStorei(GL_PACK_SKIP_ROWS, 0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
    GLuint fb = 0;
    glGenFramebuffers(1, &fb);
    gl_bind_fb(GL_READ_FRAMEBUFFER, fb);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glBindTexture(GL_TEXTURE_2D_ARRAY, t);
    // Mobile GLES3 drivers (e.g. Adreno 840) can silently alias or corrupt layer > 0 on GL_TEXTURE_2D_ARRAY
    // glCopyTexSubImage3D / glBlitFramebuffer for GL_R8; stage each dirty 512x512 plot via glReadPixels +
    // glTexSubImage3D (matching Apple Metal PR #154's CPU slice copy).
    uint8_t *buf = NULL;
    size_t buf_cap = 0;
    int read_r8_direct = -1;
    for (int i = 0; i < keep && copied; i++) {
      uint64_t mask = gl_atlas_written_plots[c][i];
      if (!mask) continue;
      glFramebufferTextureLayer(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, *tex, 0, i);
      // (a page a driver cannot read through a framebuffer: none copied, the atlas kept as it was, not one with pages
      // left blank that its glyphs are said to be on)
      if (glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        copied = 0;
        break;
      }
      if (!c && read_r8_direct < 0) {
        read_r8_direct = 0;
#ifdef GL_IMPLEMENTATION_COLOR_READ_FORMAT
        GLint rf = 0, rt = 0;
        glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_FORMAT, &rf);
        glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_TYPE, &rt);
        if (rf == GL_RED && rt == GL_UNSIGNED_BYTE) read_r8_direct = 1;
#endif
      }
      GLenum read_fmt = (!c && read_r8_direct == 1) ? GL_RED : GL_RGBA;
      size_t read_bpp = read_fmt == GL_RED ? 1u : 4u;
      for (int b = 0; mask; b++, mask >>= 1) {
        if (!(mask & 1)) continue;
        int x = (b % grid) << 9, y = (b / grid) << 9;
        if (x >= copy_side || y >= copy_side) continue;
        int w = copy_side - x < 512 ? copy_side - x : 512;
        int h = copy_side - y < 512 ? copy_side - y : 512;
        size_t px_n = (size_t)w * (size_t)h;
        size_t need = px_n * read_bpp;
        if (need > buf_cap) {
          uint8_t *nb = (uint8_t *)realloc(buf, need);
          if (!nb) {
            copied = 0;
            break;
          }
          buf = nb;
          buf_cap = need;
        }
        glReadPixels(x, y, w, h, read_fmt, GL_UNSIGNED_BYTE, buf);
        if (!c && read_fmt == GL_RGBA) {
          for (size_t j = 0; j < px_n; j++) buf[j] = buf[j * 4u];
        }
        glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, x, y, i, w, h, 1, c ? GL_RGBA : GL_RED, GL_UNSIGNED_BYTE, buf);
      }
    }
    free(buf);
    gl_bind_fb(GL_READ_FRAMEBUFFER, (GLuint)read_was);
    glDeleteFramebuffers(1, &fb);
    glPixelStorei(GL_PACK_ALIGNMENT, p_align);
    glPixelStorei(GL_PACK_ROW_LENGTH, p_row);
    glPixelStorei(GL_PACK_SKIP_PIXELS, p_spx);
    glPixelStorei(GL_PACK_SKIP_ROWS, p_srow);
    glPixelStorei(GL_UNPACK_ALIGNMENT, u_align);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, u_row);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, u_spx);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, u_srow);
    if (pack_pbo) glBindBuffer(GL_PIXEL_PACK_BUFFER, (GLuint)pack_pbo);
    if (unpack_pbo) glBindBuffer(GL_PIXEL_UNPACK_BUFFER, (GLuint)unpack_pbo);
  }
  GLenum copy_err = glGetError();
  if (!copied || copy_err != GL_NO_ERROR) {
    if (copy_err == GL_OUT_OF_MEMORY) gl_record_oom();
    if (!copied) LOG("atlas %d: page not readable, kept at %d pages", c, gl_atlas_have[c]);
    glDeleteTextures(1, &t);
    return 0;
  }
  if (*tex) glDeleteTextures(1, tex);
  *tex = t;
  gl_atlas_tex_side[c] = side;
  gl_atlas_have[c] = n;
  gl_atlas_plots_forget(c, n);
  return 1;
}

static int gl_atlas_pages(int colour, int n) {
  int c = !!colour;
  if (n < 1 || n > MB_ATLAS_PAGES_MOST) return 0;
  if (n == gl_atlas_have[c]) return 1;
  if (c && !catlas) {
    int side = gl_atlas_side_for(c);
    catlas = gl_atlas_first(c, side, gl_max_2d, gl_max_3d, side, n);
    if (!catlas) {
      gl_atlas_fail_most[c] = gl_atlas_have[c];
      return 0;
    }
    gl_atlas_have[c] = n;
    return side == gl_atlas_side_for(c);
  }
  // Once there is a second layer the shader's textureSize must equal the page stride.
  if (gl_atlas_resize(c, gl_atlas_side_for(c), n)) return 1;
  gl_atlas_fail_most[c] = gl_atlas_have[c];
  return 0;
}

static int gl_atlas_prepare_upload(int colour, int x, int y, int w, int h) {
  int c = !!colour, side = gl_atlas_side_for(c);
  if (x < 0 || y < 0 || w <= 0 || h <= 0 || x > side - w || y % side > side - h || y / side >= gl_atlas_have[c])
    return 0;
  if (c) return gl_atlas_ensure_color();
  int current = gl_atlas_tex_side[0];
  if (!atlas || !current) return 0;
  if (current == side || (x + w <= current && y + h <= current)) return 1;
  int next = current;
  while (next < x + w || next < y + h) next *= 2;
  if (gl_atlas_resize(0, next, 1)) return 1;
  // Keep a known-good square and ask the host to lay out again with the smaller stride.
  int fallback = mb_atlas_side_fallback(next, gl_max_3d);
  if (fallback > current) gl_atlas_resize(0, fallback, 1);
  gl_atlas_side[0] = gl_atlas_tex_side[0];
  return 0;
}

static int gl_atlas_sub(int colour, int x, int y, int w, int h, const void *px) {
  if (!gl_atlas_prepare_upload(colour, x, y, w, h)) return 0;
  int c = !!colour, side = gl_atlas_side_for(c);
  int page = y / side, ly = y % side;
  glBindTexture(GL_TEXTURE_2D_ARRAY, c ? catlas : atlas);
  glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, x, ly, page, w, h, 1, c ? GL_RGBA : GL_RED, GL_UNSIGNED_BYTE, px);
  gl_atlas_plots_mark(c, page, x, ly, w, h);
  return 1;
}

// The instances' buffer and the glyphs' atlases made in the context now current; programs are made on first use, or
// ahead (ahead_reset), or loaded from the binary cache (gl_preload_cached_progs) (a new context has none of the old: the
// host makes again what else it had in it).
static void gl_setup(void) {
  gs_lost();
  ahead_reset();
  gl_surface_told();
  vs_main = vs_main_ad = vs_main_glass = vs_post = vs_grad = vs_pic = vs_shadow = vs_atlas = vs_liquid_fast = 0;
  memset(progs, 0, sizeof progs);
  memset(&prog_liquid_fast, 0, sizeof prog_liquid_fast);
  prog_cur = NULL;
  prog_flat = 0;
  uf_vp = -1;
  prog_rect = 0;
  prog_grad = 0;
  prog_pic = 0;
  prog_shadow = 0;
  prog_atlas = 0;
  memset(prog_failed, 0, sizeof prog_failed);
  ur_vp = ur_scale = ur_top = ur_fc = -1;
  ug_vp = ug_scale = ug_top = ug_fc = -1;
  up_vp = up_scale = up_top = up_fc = -1;
  us_vp = us_scale = us_top = us_fc = -1;
  ua_vp = ua_scale = ua_top = ua_fc = -1;
  post = 0;
  ad_prog = 0;
  ad_peak_prog = 0;
  veil_prog = 0;
  prog_now = 0;
  prog_bin_checked = 0;
  prog_bin_ok = 0;
  prog_gen++;
  gl_oom_seen = gl_glass_failed = 0;
  gl_oom_trim_pending = 0;
  glass_lost();
  canvas_lost();
  // (a context made anew: its textures gone with the old one, made again as a frame needs them)
  inst_tex_forget();
  uf_base_inst = ur_base_inst = ug_base_inst = up_base_inst = us_base_inst = ua_base_inst = -1;
  gl_bound = base_loc_of_prog = 0;
  base_known = 0;
  glGenVertexArrays(1, &vao);
  glBindVertexArray(vao);
  // the quad's six vertices, the two triangles each instance is drawn as: corner x, y and the vertex's number
  static const float quad[6][3] = {{0, 0, 0}, {1, 0, 1}, {0, 1, 2}, {0, 1, 3}, {1, 0, 4}, {1, 1, 5}};
  glGenBuffers(1, &quad_vbo);
  glBindBuffer(GL_ARRAY_BUFFER, quad_vbo);
  glBufferData(GL_ARRAY_BUFFER, sizeof quad, quad, GL_STATIC_DRAW);
  glEnableVertexAttribArray(0);
  glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), (void *)0);
  glVertexAttribDivisor(0, 0);
  // the words' atlas a byte a texel, colour glyphs' four (MB_ATLAS above): a context made anew has them of one page,
  // stepped down automatically when GL_MAX_TEXTURE_SIZE or a driver's 3D/array storage cap rejects 4096.
  GLint layers = 0, max_2d = 0, max_3d = 0;
  glGetIntegerv(GL_MAX_ARRAY_TEXTURE_LAYERS, &layers);
  glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_2d);
  glGetIntegerv(GL_MAX_3D_TEXTURE_SIZE, &max_3d);
  gl_max_2d = max_2d >= 2048 ? max_2d : 2048;
  gl_atlas_layers_most = layers > 0 ? layers : 256;
  gl_max_3d = max_3d;
  memset(gl_atlas_written_plots, 0, sizeof gl_atlas_written_plots);
  gl_atlas_side[0] = mb_atlas_side_initial(MB_ATLAS, max_2d);
  gl_atlas_side[1] = mb_atlas_side_initial(MB_ATLAS_COLOR, max_2d);
  gl_atlas_tex_side[0] = gl_atlas_tex_side[1] = 0;
  atlas = gl_atlas_first(0, gl_atlas_initial_side(0), max_2d, max_3d, gl_atlas_side[0], 1);
  catlas = 0;
  static const uint32_t clear_texel = 0;
  stand_catlas = gl_atlas_make_sized(1, 1, 1);
  glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, 0, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &clear_texel);
  GLenum stand_err = glGetError();
  if (stand_err != GL_NO_ERROR) {
    if (stand_err == GL_OUT_OF_MEMORY) gl_record_oom();
    glDeleteTextures(1, &stand_catlas);
    stand_catlas = 0;
  }
  gl_atlas_have[0] = atlas ? 1 : 0;
  gl_atlas_have[1] = stand_catlas ? 1 : 0;
  gl_atlas_fail_most[0] = gl_atlas_fail_most[1] = 0;
  glGenTextures(1, &stand_tex);
  glBindTexture(GL_TEXTURE_2D, stand_tex);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &clear_texel);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glEnable(GL_BLEND);
  glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
  gl_preload_cached_progs();
}

// ---------------------------------------------------------------------------
// Glass (packages/ui/src/glass.pion): when the instances reach a run of glass (slot 20 negative: the capture it shares), what
// is drawn so far under it (its rects with room for the blur round them) is copied out of the surface, halved down
// to where the blur is a few texels wide (dual Kawase's downsample, at most 1/8), blurred there by a Gaussian of what
// deviation is left, and drawn through. Level j is 1/2^j of the largest capture yet (the glass and the blur's margin
// round it, not the surface: a composer's strip, not the screen), [4] a Gaussian's first half. Level 0, the
// copy, has 8 bits a channel as the surface has; what the passes write keeps 10 (RGB10_A2, in as many bytes): at 8 each
// pass rounds the frost's slow slopes into flat steps, a texel of the last level 8 pixels wide on the screen (a blur
// under 4 pixels, too narrow to halve, is written back into the copy: it leaves no slope that wide).

typedef struct { GLuint t, fb; int w, h; GLenum format; } level;
static level lv[5];
static int lv_w, lv_h;
static level lens_lv[4];
static int lens_w, lens_h, cur_lens_ph;
// (u_fc: the surface's pixel a level's (0, 0) is, while glass is drawn into lv[0] off the surface: lookahead_chain)
static float cur_fcx, cur_fcy;
static int lv_shrink_frames, lv_win_max_w, lv_win_max_h;
static int lv_frame_max_w, lv_frame_max_h;
static int levels_rebuilt, lens_levels_rebuilt;
static GLuint bd_tex;
static float gmap[4], guvc[4], ggb[4], gshape[32], grad[32];
static int gn;
static float gthrough;
// (1: the blur shown, bd_tex, a progressive one kept half size: show_blur, u_prog_half)
static float gprog_half;
// the app's part of the surface (MBView: the soft keyboard over the rest), in its pixels from the foot
static int vy0, vhp;

// the last capture's blur is kept to be shown again (capture, below)
static int kept_ok;
static void slots_invalidate(void);
static void slots_drop_textures(void);
static void glass_forget(void);

// After a failed retry, let the next frame try again, not each capture in this one.
static int level_failed;

static void drop_levels(level *a, int n) {
  for (int i = 0; i < n; i++) {
    if (a[i].fb) glDeleteFramebuffers(1, &a[i].fb);
    if (a[i].t) glDeleteTextures(1, &a[i].t);
    a[i] = (level){0};
  }
}

static level level_tex(GLenum format, int w, int h) {
  if (level_failed) return (level){0};
  for (int attempt = 0; attempt < 2; attempt++) {
    level l = {0, 0, w > 0 ? w : 1, h > 0 ? h : 1, format};
    glGenTextures(1, &l.t);
    if (l.t) {
      glBindTexture(GL_TEXTURE_2D, l.t);
      glTexStorage2D(GL_TEXTURE_2D, 1, format, l.w, l.h);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      glGenFramebuffers(1, &l.fb);
    }
    if (l.fb) {
      gl_bind_fb(GL_FRAMEBUFFER, l.fb);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, l.t, 0);
      // A name alone does not imply storage. Check only on creation, before clearing the padding.
      if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
        GLboolean sc_was = glIsEnabled(GL_SCISSOR_TEST);
        if (sc_was) glDisable(GL_SCISSOR_TEST);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        if (sc_was) glEnable(GL_SCISSOR_TEST);
        return l;
      }
    }
    gl_bind_fb(GL_FRAMEBUFFER, target_fb);
    drop_levels(&l, 1);
    gl_drain_errors();
    if (gl_oom_trim_pending) break;
  }
  level_failed = 1;
  return (level){0};
}

// The last level is full size. Publish dimensions only once every attachment is usable.
static int rebuild_levels(level *a, int n, int *aw, int *ah, int w, int h, GLenum format) {
  if (level_failed) return 0;
  drop_levels(a, n);
  *aw = *ah = 0;
  for (int j = 0; j < n; j++) {
    int k = j == n - 1 ? 0 : j;
    a[j] = level_tex(j ? format : GL_RGBA8, (w + (1 << k) - 1) >> k, (h + (1 << k) - 1) >> k);
    if (!a[j].t) {
      drop_levels(a, j);
      return 0;
    }
  }
  *aw = w;
  *ah = h;
  gl_bind_fb(GL_FRAMEBUFFER, target_fb);
  return 1;
}

static void level_target_size(int w, int h, int *out_w, int *out_h) {
  int nw = (w + 255) & ~255;
  int nh = (h + 255) & ~255;
  if (nw < 512) nw = 512;
  if (nh < 512) nh = 512;
  if (fb_w > 0 && nw > fb_w) nw = fb_w;
  if (fb_h > 0 && nh > fb_h) nh = fb_h;
  if (nw < w) nw = w;
  if (nh < h) nh = h;
  if (nw < 1) nw = 1;
  if (nh < 1) nh = 1;
  *out_w = nw;
  *out_h = nh;
}

static int ensure_levels(int w, int h) {
  if (lv[0].t && lv_w >= w && lv_h >= h) return 1;
  if (level_failed) return 0;
  int nw = 0, nh = 0;
  level_target_size(w, h, &nw, &nh);
  if (nw < lv_w) nw = lv_w;
  if (nh < lv_h) nh = lv_h;
  levels_rebuilt++;
  lv_shrink_frames = 0;
  lv_win_max_w = lv_win_max_h = 0;
  lv_frame_max_w = lv_frame_max_h = 0;
  // Each cached slot owns its own texture (`bt` + `bw`/`bh`) and `show_blur` reads `bw`/`bh` directly,
  // so growing the shared scratch pyramid must not invalidate cached glass slots.
  return rebuild_levels(lv, 5, &lv_w, &lv_h, nw, nh, GL_RGB10_A2);
}

static int ensure_lens_levels(int w, int h) {
  if (lens_lv[0].t && lens_w >= w && lens_h >= h) return 1;
  if (level_failed) return 0;
  int nw = (w + 255) & ~255;
  int nh = (h + 255) & ~255;
  int max_w = fb_w > 2048 ? fb_w : 2048;
  int max_h = fb_h > 2048 ? fb_h : 2048;
  if (nw > max_w) nw = max_w;
  if (nh > max_h) nh = max_h;
  if (nw < w) nw = w;
  if (nh < h) nh = h;
  if (nw < lens_w) nw = lens_w;
  if (nh < lens_h) nh = lens_h;
  lens_levels_rebuilt++;
  return rebuild_levels(lens_lv, 4, &lens_w, &lens_h, nw, nh, GL_RGBA8);
}

// The only two ways this renderer lets an attachment go before writing it (glInvalidateFramebuffer); `invar audit`
// (INVAR_E017_RAW_GLES_INVALIDATE) refuses the call anywhere else in packages/host/native. A tiler (Adreno, Mali)
// carries a discard on into whatever pass next writes the attachment: when that pass draws only part of it (scissored,
// a smaller viewport, blending over a copy), the rest comes back as the tiles' old contents, noise on the screen.
//
// gl_discard_for_full_pass: `att` of the framebuffer bound at `target` let go, only when the very next write to it is
// an unscissored draw or a glClear covering the whole attachment (post_pass_ex over all of dst, lens_lv[0]).
static inline void gl_discard_for_full_pass(GLenum target, GLenum att) {
#ifdef GL_ES_VERSION_3_0
  glInvalidateFramebuffer(target, 1, &att);
#else
  (void)target;
  (void)att;
#endif
}

// gl_blit_whole_final: src_fb's (sx0, sy0)-(sx1, sy1) blitted unscissored over all of dst_fb (0, 0)-(dst_w, dst_h),
// what dst_fb held let go first. Only for a final target, written whole by this blit and never drawn into again after
// it (sampled as a texture or swapped): blur_into's out->fb, the surface in canvas_shown when it is the default
// framebuffer. Never for one a later pass draws part of (canvas_fb / canvas_fb2, lv[0], ad_fb, veil_fb): copy into
// those with no discard. Leaves both framebuffers bound and the scissor off.
static inline void gl_blit_whole_final(GLuint src_fb, int sx0, int sy0, int sx1, int sy1, GLuint dst_fb, int dst_w,
                                       int dst_h, int is_default_fb) {
  glDisable(GL_SCISSOR_TEST);
  gl_bind_fb(GL_READ_FRAMEBUFFER, src_fb);
  gl_bind_fb(GL_DRAW_FRAMEBUFFER, dst_fb);
#ifdef GL_ES_VERSION_3_0
  const GLenum att = is_default_fb ? GL_COLOR : GL_COLOR_ATTACHMENT0;
  glInvalidateFramebuffer(GL_DRAW_FRAMEBUFFER, 1, &att);
#else
  (void)is_default_fb;
#endif
  glBlitFramebuffer(sx0, sy0, sx1, sy1, 0, 0, dst_w, dst_h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
}

static void post_pass_ex(level *src, int sw, int sh, level *dst, int w, int h, int mode, float sg, float dx, float dy,
                         int scissored, int preserve_dst) {
  gl_bind_fb(GL_FRAMEBUFFER, dst->fb);
#ifdef GL_ES_VERSION_3_0
  if (!preserve_dst) {
    // Only discard the whole color attachment when the pass overwrites the entire texture without scissor clipping:
    // whole-attachment invalidation before a partial-viewport or scissored write can trigger mobile TBDR
    // tile-compression (UBWC/AFBC) corruption bugs (#598). For partial or scissored writes into reusable oversized
    // scratch/slot FBOs, restrict glClear to the pass's exact write rectangle (either the caller's active scissor
    // or (0, 0, w, h)) so TBDR GPUs get hardware LOAD_OP_CLEAR on interior tiles without expanding renderArea to the
    // oversized backing texture.
    if (!scissored && w >= dst->w && h >= dst->h) {
      gl_discard_for_full_pass(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0);
    } else {
      if (!scissored) {
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, 0, w, h);
      }
      glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
      glClear(GL_COLOR_BUFFER_BIT);
      if (!scissored) glDisable(GL_SCISSOR_TEST);
    }
  }
#endif
  glViewport(0, 0, w, h);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, src->t);
  glUniform1i(pu_src, 0);
  glUniform4f(pu_a, 1.0f / src->w, 1.0f / src->h, (float)mode, sg);
  glUniform4f(pu_b, (sw - 0.5f) / src->w, (sh - 0.5f) / src->h, dx, dy);
  glDrawArrays(GL_TRIANGLES, 0, 3);
}

static void post_pass(level *src, int sw, int sh, level *dst, int w, int h, int mode, float sg, float dx, float dy) {
  post_pass_ex(src, sw, sh, dst, w, h, mode, sg, dx, dy, 0, 0);
}

// src (sw x sh) halved twice into dst (w x h) in one pass (mode 8: the two halvings' kernel, 16 looks): for a level
// nothing but the next halving reads (dual_scale's lv[2], a blur of k >= 2's lv[1]) under a Gaussian wide enough
// (MB_X4_SG) that the kernel's shape past its variance does not show.
#define MB_X4_SG 1.5f
static void post_pass_x4(level *src, int sw, int sh, level *dst, int w, int h) {
  post_pass(src, sw, sh, dst, w, h, 8, 0, 0, 0);
}

// The looks of a Gaussian of deviation sg (texels) both ways in one pass (mode 7) into u_c: up to 6 pairs of texels
// each way (sg up to MB_BLUR_2D_SG) as bilinear looks, the centre first, else (`flat4`) a 7 x 7 as 4 x 4 looks, the
// centre's weight split over the two nearest. Worked out here once a pass, not by each pixel.
#define MB_BLUR_2D_SG 3.5f
static void blur_2d_looks(float sg, int flat4) {
  float c[20] = {0};
  float k = -0.5f / (sg * sg);
  if (flat4) {
    float w1 = expf(k), w2 = expf(4.0f * k), w3 = expf(9.0f * k);
    float W1 = 0.5f + w1, W2 = w2 + w3;
    float o1 = w1 / W1, o2 = (2.0f * w2 + 3.0f * w3) / fmaxf(W2, 1e-6f);
    float inv = 0.5f / (W1 + W2);
    c[0] = -o2; c[1] = -o1; c[2] = o1; c[3] = o2;
    c[4] = W2 * inv; c[5] = W1 * inv; c[6] = W1 * inv; c[7] = W2 * inv;
    c[17] = 1.0f;
  } else {
    int n = (int)ceilf(sg * 3.0f), m = 1;
    c[0] = 0.0f;
    c[1] = 1.0f;
    for (int i = 1; i <= n && m < 7; i += 2, m++) {
      float w1 = expf((float)(i * i) * k), w2 = expf((float)((i + 1) * (i + 1)) * k);
      c[m * 2] = ((float)i * w1 + (float)(i + 1) * w2) / (w1 + w2);
      c[m * 2 + 1] = w1 + w2;
    }
    c[16] = (float)m;
  }
  glUniform4fv(pu_c, 5, c);
}

// The post program's other units (u_lv1..3) let go of the levels: a level still bound to an active sampler while a
// later pass draws into it is a feedback loop (GL_INVALID_OPERATION on WebGL2 and strict GLES 3, the draw dropped).
static void unbind_post_extra(void) {
  glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, 0);
  glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_2D, 0);
  glActiveTexture(GL_TEXTURE3); glBindTexture(GL_TEXTURE_2D, 0);
  glActiveTexture(GL_TEXTURE0);
}

// Partial redraw: the surface's frame is drawn into a canvas of its own (canvas_fb), kept
// across frames, and copied onto the surface (what the surface held is gone once shown); where the app says only some
// parts differ from the frame before (@hostapi.render_dirty), only those parts of the canvas are drawn again, each cut
// to it (the scissor, `cut`: x, y from the foot, w, h; while `cut_on`), the frame's ground over it first (the instance
// after the frame's, gl_present's), then every instance. Without the surface the offscreen framebuffer is the canvas.
static GLuint canvas_fb, canvas_tex;
static GLuint canvas_fb2, canvas_tex2;
static int canvas_w, canvas_h, canvas2_w, canvas2_h, offscreen;
// what the canvas (or the offscreen framebuffer) holds is the last frame given
static int canvas_ok;

static void canvas_invalidate(void) {
  surface_forget();
  canvas_ok = 0;
}

// the parts of the next frame that differ (points: x, y, w, h), all of it (`dirty_whole`), and whether any was said
static double dirty[MB_PARTS][4];
static int dirty_n, dirty_whole, dirty_told;
// optional pixel-aligned scroll shift of the kept canvas inside clip (points) by (dx_px, dy_px) top-left physical px
static int shift_has;
static double shift_cx, shift_cy, shift_cw, shift_ch;
static int32_t shift_dx_px, shift_dy_px;
// a picture the frame drawn last had none of yet (drawn without it): the next drawn whole
static int pictures_missing, encode_missing;
static int cut_on;
static int cut[4];
// (any: the parts a frame drawn in part draws in one go, each instance into each before the next
// (draw_into_rects), none meeting another; `cut` the one being drawn into. 0: `cut` alone)
static int cuts_n;
static int cuts[MB_PARTS][4];

// Whether pixels [px0, px1) x [pb0, pb1) (GL's way up) meet the part drawn: any of `cuts`, else `cut`; all when
// drawn whole.
static int px_meets_cut(int px0, int pb0, int px1, int pb1) {
  if (!cut_on) return 1;
  int n = cuts_n > 0 ? cuts_n : 1;
  for (int i = 0; i < n; i++) {
    const int *c = cuts_n > 0 ? cuts[i] : cut;
    if (px0 < c[0] + c[2] && c[0] < px1 && pb0 < c[1] + c[3] && c[1] < pb1) return 1;
  }
  return 0;
}

static void gl_dirty_add(double x, double y, double w, double h) {
  dirty_told = 1;
  if (w < 0 || h < 0) {
    dirty_whole = 1;
  } else {
    mb_dirty_part_add(dirty, &dirty_n, MB_PARTS, x, y, w, h);
  }
}

static void gl_shift_set(double cx, double cy, double cw, double ch, int32_t dx_px, int32_t dy_px) {
  if (dx_px == 0 && dy_px == 0) return;
  dirty_told = 1;
  if (shift_has) {
    dirty_whole = 1;
    shift_has = 0;
    return;
  }
  shift_has = 1;
  shift_cx = cx;
  shift_cy = cy;
  shift_cw = cw;
  shift_ch = ch;
  shift_dx_px = dx_px;
  shift_dy_px = dy_px;
}

static _Atomic float g_light_angle = 0.0f;
static void gl_set_glass_light_angle(double rad) { g_light_angle = (float)rad; }

#ifndef MB_HOST_THREADS
void mb_host_render_dirty(double x, double y, double w, double h) { gl_dirty_add(x, y, w, h); }
void mb_host_render_scroll_shift(double cx, double cy, double cw, double ch, int32_t dx_px, int32_t dy_px) {
  gl_shift_set(cx, cy, cw, ch, dx_px, dy_px);
}
void mb_host_glass_light_angle(double rad) { gl_set_glass_light_angle(rad); }
// (each frame drawn as it is made, on the app's thread: none dropped. A host whose app runs on another thread counts
// those a newer one took the place of: android_host.c)
int32_t mb_host_frames_dropped(void) { return 0; }
#endif

// The parts of the frame the next one draws, from what was said of them (taken: a frame nothing was said for is drawn
// whole), into `r` (as `cut`): how many (0 none), -1 all of it. `kept`: the target holds the frame before. In the
// surface's pixels, the app's top the surface's.
static int take_parts(int kept, int r[MB_PARTS][4]) {
  int told = dirty_told, whole = dirty_whole, n = dirty_n;
  dirty_told = dirty_whole = dirty_n = 0;
  if (!told || whole || !kept || pictures_missing) return -1;
  int k = 0;
  for (int i = 0; i < n; i++) {
    // (whole pixels round it, and one more)
    if (dirty[i][0] * cur_scale >= fb_w || dirty[i][1] * cur_scale >= fb_h ||
        (dirty[i][0] + dirty[i][2]) * cur_scale <= 0.0 || (dirty[i][1] + dirty[i][3]) * cur_scale <= 0.0) continue;
    int x0 = (int)floor(dirty[i][0] * cur_scale) - 1, y0 = (int)floor(dirty[i][1] * cur_scale) - 1;
    int x1 = (int)ceil((dirty[i][0] + dirty[i][2]) * cur_scale) + 1;
    int y1 = (int)ceil((dirty[i][1] + dirty[i][3]) * cur_scale) + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > fb_w) x1 = fb_w;
    if (y1 > fb_h) y1 = fb_h;
    if (x1 <= x0 || y1 <= y0) continue;
    r[k][0] = x0;
    r[k][1] = fb_h - y1;
    r[k][2] = x1 - x0;
    r[k][3] = y1 - y0;
    k++;
  }
  return k;
}

static void draw_into_rects(GLuint fb, const int (*rects)[4], int n_rects);
static void draw_into(GLuint fb, int part);

// The frame kept drawn into `fb`, only its parts that differ (take_parts) where it holds the frame before (`kept`),
// all of them in one go (draw_into_rects), else whole.
static void draw_parts(GLuint fb, int kept) {
  int parts[MB_PARTS][4];
  int n = take_parts(kept, parts);
  if (n == 0) return;
  if (n < 0) draw_into_rects(fb, NULL, -1);
  else draw_into_rects(fb, (const int (*)[4])parts, n);
  pictures_missing = encode_missing;
}

// Offscreen blur layers (kind == 14 PUSH_BLUR_LAYER / kind == 15 POP_BLUR_LAYER): lazily allocated
// GL_RGBA8 layer targets and an RGBA8 blur pyramid (full 8-bit alpha for smooth premultiplied edges).
#define MB_BLUR_LAYERS 4
static level bl_lv[MB_BLUR_LAYERS];
static int bl_w, bl_h;
static level bl_py[5];
static int bl_py_w, bl_py_h;

static void blur_layers_lost(void) {
  memset(bl_lv, 0, sizeof bl_lv);
  bl_w = bl_h = 0;
  memset(bl_py, 0, sizeof bl_py);
  bl_py_w = bl_py_h = 0;
}

static void blur_layers_free(void) {
  drop_levels(bl_lv, MB_BLUR_LAYERS);
  drop_levels(bl_py, 5);
  blur_layers_lost();
}

static int ensure_blur_layer(int depth, int tw, int th) {
  if (depth < 0 || depth >= MB_BLUR_LAYERS || tw <= 0 || th <= 0) return 0;
  if (bl_w != tw || bl_h != th) {
    drop_levels(bl_lv, MB_BLUR_LAYERS);
    bl_w = tw;
    bl_h = th;
  }
  if (!bl_lv[depth].t) bl_lv[depth] = level_tex(GL_RGBA8, tw, th);
  return bl_lv[depth].t != 0;
}

static int ensure_blur_py(int w, int h, float full_w, float full_h) {
  if (w <= 0 || h <= 0) return 0;
  if (bl_py[0].t && bl_py_w >= w && bl_py_h >= h) return 1;
  // A layer entering the viewport grows every frame. Reserve its full bounds once, allowing for
  // the two edges rounding outwards at fractional offsets. Keep all passes at the clipped size.
  if (w < full_w) w = (int)fminf(ceilf(full_w) + 1.0f, (float)fb_w);
  if (h < full_h) h = (int)fminf(ceilf(full_h) + 1.0f, (float)fb_h);
  if (w < bl_py_w) w = bl_py_w;
  if (h < bl_py_h) h = bl_py_h;
  return rebuild_levels(bl_py, 5, &bl_py_w, &bl_py_h, w, h, GL_RGBA8);
}

// The canvas gone with the context it was made in (a new one: gl_setup), nothing of it given back.
static void canvas_lost(void) {
  canvas_fb = canvas_tex = 0;
  canvas_fb2 = canvas_tex2 = 0;
  canvas_w = canvas_h = 0;
  canvas2_w = canvas2_h = 0;
  canvas_invalidate();
  shift_has = 0;
  blur_layers_lost();
  gl_layers_lost();
  offscreen_lost();
}

// The canvas the surface's frames are drawn into, its size: made again at another size (or once the context is new:
// gl_setup), what it held lost.
static void ensure_canvas(void) {
  if (canvas_fb && canvas_w == fb_w && canvas_h == fb_h) return;
  if (canvas_fb) {
    glDeleteFramebuffers(1, &canvas_fb);
    glDeleteTextures(1, &canvas_tex);
  }
  if (canvas_fb2) {
    glDeleteFramebuffers(1, &canvas_fb2);
    glDeleteTextures(1, &canvas_tex2);
  }
  canvas_fb = canvas_tex = 0;
  canvas_fb2 = canvas_tex2 = 0;
  canvas2_w = canvas2_h = 0;
  canvas_invalidate();
  canvas_w = fb_w;
  canvas_h = fb_h;
  if (fb_w <= 0 || fb_h <= 0) return;
  glGenTextures(1, &canvas_tex);
  glBindTexture(GL_TEXTURE_2D, canvas_tex);
  glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, fb_w, fb_h);
  glBindTexture(GL_TEXTURE_2D, 0);
  glGenFramebuffers(1, &canvas_fb);
  gl_bind_fb(GL_FRAMEBUFFER, canvas_fb);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, canvas_tex, 0);
  if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
    glDeleteFramebuffers(1, &canvas_fb);
    glDeleteTextures(1, &canvas_tex);
    canvas_fb = canvas_tex = 0;
    gl_drain_errors();
  }
}

// Second ping-pong canvas, lazily allocated only on the first ScrollShift frame.
static void ensure_canvas2(void) {
  if (canvas_fb2 && canvas2_w == fb_w && canvas2_h == fb_h) return;
  if (canvas_fb2) {
    glDeleteFramebuffers(1, &canvas_fb2);
    glDeleteTextures(1, &canvas_tex2);
  }
  canvas_fb2 = canvas_tex2 = 0;
  canvas2_w = fb_w;
  canvas2_h = fb_h;
  if (fb_w <= 0 || fb_h <= 0) return;
  glGenTextures(1, &canvas_tex2);
  glBindTexture(GL_TEXTURE_2D, canvas_tex2);
  glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, fb_w, fb_h);
  glBindTexture(GL_TEXTURE_2D, 0);
  glGenFramebuffers(1, &canvas_fb2);
  gl_bind_fb(GL_FRAMEBUFFER, canvas_fb2);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, canvas_tex2, 0);
  if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
    glDeleteFramebuffers(1, &canvas_fb2);
    glDeleteTextures(1, &canvas_tex2);
    canvas_fb2 = canvas_tex2 = 0;
    canvas2_w = canvas2_h = 0;
    gl_drain_errors();
  }
}

// The app occupies the top of the surface above the soft keyboard. Compute
// this before drawing as vhp still describes the preceding frame.
static int gl_view_height(void) {
  double height = cur_h * cur_scale;
  if (!(height >= 0.5 && height < (double)fb_h)) return fb_h;
  return (int)(height + 0.5);
}

static int shift_stretched(void) {
  return !(cur_w > 0.0) || !(cur_h > 0.0) || !(cur_scale > 0.0) ||
         fabs(cur_w * cur_scale - fb_w) >= 0.5 || fabs(cur_h * cur_scale - gl_view_height()) >= 0.5;
}

// One rectangle of a scroll-blit, destination [dx0, dx1) x [dy0, dy1) read from (dx + ox, dy + oy) (GL's way up), its
// ends that any of `cov` ([x0, y0, x1, y1), the parts the frame redraws right after) spans whole across taken off
// until none does, then copied if anything is left: what a redraw covers is never copied first.
static void shift_blit_trimmed(int dx0, int dy0, int dx1, int dy1, int ox, int oy, const int cov[][4], int n_cov) {
  for (int changed = 1; changed && dx1 > dx0 && dy1 > dy0;) {
    changed = 0;
    for (int j = 0; j < n_cov && dx1 > dx0 && dy1 > dy0; j++) {
      const int *c = cov[j];
      if (c[0] <= dx0 && c[2] >= dx1) {
        if (c[1] <= dy0 && c[3] > dy0) dy0 = c[3], changed = 1;
        if (c[3] >= dy1 && c[1] < dy1) dy1 = c[1], changed = 1;
      }
      if (dy1 > dy0 && c[1] <= dy0 && c[3] >= dy1) {
        if (c[0] <= dx0 && c[2] > dx0) dx0 = c[2], changed = 1;
        if (c[2] >= dx1 && c[0] < dx1) dx1 = c[0], changed = 1;
      }
    }
  }
  if (dx1 > dx0 && dy1 > dy0)
    glBlitFramebuffer(dx0 + ox, dy0 + oy, dx1 + ox, dy1 + oy, dx0, dy0, dx1, dy1, GL_COLOR_BUFFER_BIT, GL_NEAREST);
}

// Ping-pong scroll-blit: copy unchanged outer margins (up to 4 non-overlapping strips) plus the shifted interior of
// `clip` from `src_fb` to `dst_fb` (strictly <= 1x screen bandwidth, GL_NEAREST), less what the `n_parts` parts the
// frame redraws next (take_parts: draw_into_rects) cover whole across a strip's ends. Returns 1 on success, 0 to fall
// back to a whole-frame redraw.
static int canvas_shift_blit(GLuint src_fb, GLuint dst_fb, const int (*parts)[4], int n_parts) {
  if (fb_w <= 0 || fb_h <= 0 || shift_stretched()) return 0;
  int vh = gl_view_height(), yv0 = fb_h - vh;
  int bx0 = (int)ceil(shift_cx * cur_scale - 1.0e-6);
  int by0 = (int)ceil(shift_cy * cur_scale - 1.0e-6);
  int bx1 = (int)floor((shift_cx + shift_cw) * cur_scale + 1.0e-6);
  int by1 = (int)floor((shift_cy + shift_ch) * cur_scale + 1.0e-6);
  if (bx0 < 0) bx0 = 0;
  if (by0 < 0) by0 = 0;
  if (bx1 > fb_w) bx1 = fb_w;
  if (by1 > vh) by1 = vh;
  int bw = bx1 - bx0;
  int bh = by1 - by0;
  int64_t adx = llabs((long long)shift_dx_px), ady = llabs((long long)shift_dy_px);
  if (bw <= 0 || bh <= 0 || (adx == 0 && ady == 0) || adx >= bw || ady >= bh) return 0;
  // (the parts as edges, cut to the app's part of the surface: draw_into_rects redraws only within it (its viewport,
  // vy0 = yv0 once it runs; vy0 and vhp still the frame before's now), never under the soft keyboard)
  int cov[MB_PARTS][4], n_cov = 0;
  for (int j = 0; j < n_parts && j < MB_PARTS; j++) {
    int rx0 = parts[j][0], ry0 = parts[j][1], rx1 = parts[j][0] + parts[j][2], ry1 = parts[j][1] + parts[j][3];
    if (rx0 < 0) rx0 = 0;
    if (ry0 < yv0) ry0 = yv0;
    if (rx1 > fb_w) rx1 = fb_w;
    if (ry1 > fb_h) ry1 = fb_h;
    if (rx1 <= rx0 || ry1 <= ry0) continue;
    cov[n_cov][0] = rx0;
    cov[n_cov][1] = ry0;
    cov[n_cov][2] = rx1;
    cov[n_cov][3] = ry1;
    n_cov++;
  }
  int by0_gl = fb_h - by1;
  int by1_gl = fb_h - by0;
  int dx_gl = shift_dx_px;
  int dy_gl = -shift_dy_px;
  glDisable(GL_SCISSOR_TEST);
  gl_bind_fb(GL_READ_FRAMEBUFFER, src_fb);
  gl_bind_fb(GL_DRAW_FRAMEBUFFER, dst_fb);
  // Never discarded first (glInvalidateFramebuffer), though the blits below cover all of it but the newly exposed strip
  // and the parts redrawn: draw_into_rects(dst_fb, parts) follows with a scissored redraw of the damaged parts, and on
  // a tiler (Adreno and other mobile TBDR GPUs) a glBlitFramebuffer runs apart from the 3D pass (a 2D blitter) and does
  // not use up the discard, so that pass begins without a load and writes back its tiles as they were: the shifted
  // interior it did not redraw left undefined, a screen of noise as it scrolls (#849: a discard outlasts a copy; #598).
  // Up to 4 non-overlapping outer strips around the clip box
  if (by0_gl > 0) shift_blit_trimmed(0, 0, fb_w, by0_gl, 0, 0, (const int (*)[4])cov, n_cov);
  if (by1_gl < fb_h) shift_blit_trimmed(0, by1_gl, fb_w, fb_h, 0, 0, (const int (*)[4])cov, n_cov);
  if (bx0 > 0) shift_blit_trimmed(0, by0_gl, bx0, by1_gl, 0, 0, (const int (*)[4])cov, n_cov);
  if (bx1 < fb_w) shift_blit_trimmed(bx1, by0_gl, fb_w, by1_gl, 0, 0, (const int (*)[4])cov, n_cov);
  // Shifted interior inside the clip box
  int dx0 = bx0 + dx_gl > bx0 ? bx0 + dx_gl : bx0;
  int dx1 = bx1 + dx_gl < bx1 ? bx1 + dx_gl : bx1;
  int dy0 = by0_gl + dy_gl > by0_gl ? by0_gl + dy_gl : by0_gl;
  int dy1 = by1_gl + dy_gl < by1_gl ? by1_gl + dy_gl : by1_gl;
  if (dx1 > dx0 && dy1 > dy0) shift_blit_trimmed(dx0, dy0, dx1, dy1, -dx_gl, -dy_gl, (const int (*)[4])cov, n_cov);
  gl_bind_fb(GL_FRAMEBUFFER, dst_fb);
  return 1;
}

// What a capture of glass is of, worked out before any of the GPU's work: its rectangle in the surface's pixels from its
// foot (px0, pb0, w × h; the app's top, `top`), how many times it is halved (k, at most 3) and the Gaussian left after
// (sg), whether its edge is contained, and the glass's own numbers (its bounds, liquid's shapes). Zeroed whole first,
// so two of the same compare the same (as Metal's: apple_render.m Grab).
typedef struct {
  int px0, pb0, w, h, top, k, contained, progressive, dual_scale, n, through;
  // (half: a progressive blur kept at half size, from the capture halved (a box, about a pixel's deviation) down,
  // what is sharper left to the surface beneath: grab_slot_k, blur_into, kind 5's lift)
  int half;
  int vis_x, vis_y, vis_w, vis_h;
  float sg, sp, dual_w, dual_wsp;
  float fade[4], fadex[4];
  float gb[4], shape[32], rad[32];
  MBContained edge;
  // (shown from a slot kept of this glass where it stood before, everything under it moved with it: src_on, the slot's
  // capture (src_*) and how far it has moved since, in the surface's pixels (src_dx right, src_db up): slot_match_shifted.
  // 0 in a grab made of a frame: never part of what a slot keeps)
  int src_on, src_px0, src_pb0, src_w, src_h, src_vis_x, src_vis_y, src_vis_w, src_vis_h;
  float src_dx, src_db;
} Grab;

// (1: a progressive blur kept whole size, made from a whole size copy as before Grab.half: gles_render_test's, to
// compare; the frosted program's u_prog_half 0 with it)
static int prog_half_off;

static int inst_inked(const float *b);
static int inst_in_px_rect(const float *b, float sx, float sy, int rx0, int ry0, int rx1, int ry1);

// Whether nothing a capture of glass [start, end) (its own bounds x0, y0, x1, y1, points) is made for can show: the
// glass, its capture's glass further on, the adaptive ink after it up to the next glass (what it is inked by: the
// capture bound), and the bare words a donor of it serves, all outside the window (a tab bar of a page moved off it,
// under a page over it as it slides: a capture of the window's edge row, blurred, for nothing). Such glass is neither
// captured nor drawn (grab_of_with_donors: 0).
static int glass_unseen(const float *f, int32_t start, int32_t end, int32_t count, const int *donor_of, float x0,
                        float y0, float x1, float y1) {
  if (!(cur_w > 0.0) || !(cur_h > 0.0) || fb_w <= 0 || vhp <= 0) return 0;
  // (what liquid glass draws past its own bounds: its rim and droplet, 9 pt at most (inst_in_px_rect), and some)
  const float pad = 12.0f;
  float vw = (float)cur_w, vh = (float)cur_h;
  if (x1 + pad > 0.0f && x0 - pad < vw && y1 + pad > 0.0f && y0 - pad < vh) return 0;
  // (turned: its bounds are not where it is drawn)
  for (int32_t i = start; i < end; i++)
    if (f[(size_t)i * MB_INST + 32] != 0.0f) return 0;
  float sx = (float)fb_w / vw, sy = (float)vhp / vh;
  float tid = f[(size_t)start * MB_INST + 20];
  int other_glass = 0;
  for (int32_t i = end; i < count; i++) {
    const float *b = f + (size_t)i * MB_INST;
    int k = (int)(b[5] + 0.5f);
    if (k == 12) continue;
    if (mb_is_glass_capture(k, b[20]) && b[20] != tid) other_glass = 1;
    int reads = 0;
    if (mb_is_glass_capture(k, b[20]) && b[20] == tid) {
      // (its capture's glass again: its own bounds, as far out as liquid's merge reaches)
      float g = pad + fmaxf(b[23], 0.0f) + 8.0f;
      if (b[32] != 0.0f || (fmaxf(b[0], b[0] + b[2]) + g > 0.0f && fminf(b[0], b[0] + b[2]) - g < vw &&
                            fmaxf(b[1], b[1] + b[3]) + g > 0.0f && fminf(b[1], b[1] + b[3]) - g < vh))
        return 0;
      continue;
    }
    if (!other_glass && b[20] >= 0.0f && inst_inked(b)) reads = 1;
    if (donor_of && (float)donor_of[i] == tid) reads = 1;
    if (reads && inst_in_px_rect(b, sx, sy, 0, 0, fb_w, vhp)) return 0;
  }
  return 1;
}

// The capture the run [start, end) of glass makes, frosted glass of the same capture further on (glass.pion
// shares_capture) under it too, and the boxes the bare adaptive words after it (till the next glass) sample, but those a
// donor's capture serves (donor_of[i] below 0: compute_donor_plan); 0 when none of it shows, or it is outside the part
// drawn.
static int grab_of_with_donors(Grab *m, const float *f, int32_t start, int32_t end, int32_t count,
                               const int *donor_of) {
  memset(m, 0, sizeof *m);
  const float *a = f + start * MB_INST;
  // For frosted glass (kind 5), negative slot 7 is contained; for liquid glass (kind 6), negative slot 7 encodes clear-lens zoom.
  int kind = (int)(a[5] + 0.5f);
  int is_contained = (kind == 5 && a[7] < 0.0f);
  int is_progressive = (kind == 5 && a[22] < -0.5f);
  float raw_blur = (kind == 6 && a[7] < 0.0f) ? 0.0f : fabsf(a[7]);
  int is_clear_liq = (kind == 6 && a[7] >= -0.001f && a[7] <= 0.1f && a[11] < 0.12f);
  float col_ch = fmaxf(fmaxf(a[8], a[9]), a[10]) - fminf(fminf(a[8], a[9]), a[10]);
  float blur = (is_clear_liq && a[11] > 0.01f && raw_blur < 0.1f) ? 1.2f : raw_blur;
  float g_lo = fminf(fmaxf((a[11] - 0.02f) / 0.085f, 0.0f), 1.0f);
  g_lo = g_lo * g_lo * (3.0f - 2.0f * g_lo);
  float g_neu = fminf(fmaxf((a[11] - 0.405f) / 0.095f, 0.0f), 1.0f);
  g_neu = 1.0f - g_neu * g_neu * (3.0f - 2.0f * g_neu);
  float g_ch = fminf(fmaxf((col_ch - 0.08f) / 0.08f, 0.0f), 1.0f);
  g_ch = g_ch * g_ch * (3.0f - 2.0f * g_ch);
  float g_ta = fminf(fmaxf((a[11] - 0.72f) / 0.08f, 0.0f), 1.0f);
  g_ta = 1.0f - g_ta * g_ta * (3.0f - 2.0f * g_ta);
  float dual_b = fminf(fmaxf((blur - 0.2f) / 0.7f, 0.0f), 1.0f);
  dual_b = dual_b * dual_b * (3.0f - 2.0f * dual_b);
  float dual_hi = fminf(fmaxf((blur - 3.5f) / 1.0f, 0.0f), 1.0f);
  dual_hi = 1.0f - dual_hi * dual_hi * (3.0f - 2.0f * dual_hi);
  float min_dim = fminf(a[2], a[3]);
  float dual_sz = fminf(fmaxf((min_dim - 16.0f) / 12.0f, 0.0f), 1.0f);
  dual_sz = dual_sz * dual_sz * (3.0f - 2.0f * dual_sz);
  float tall_t = fminf(fmaxf((min_dim - 44.0f) / 18.0f, 0.0f), 1.0f);
  tall_t = tall_t * tall_t * (3.0f - 2.0f * tall_t);
  float dual_base = 0.68f + 0.18f * tall_t;
  float dual_w = (kind == 6 && !is_clear_liq) ? (dual_base * dual_b * dual_hi * dual_sz * g_lo * fmaxf(g_neu, g_ch * g_ta)) : 0.0f;
  int is_dual = (dual_w > 0.005f);
  int merged_liquid = (kind == 6 && a[23] > 0.0f);
  int unmerged_liquid = (kind == 6 && !merged_liquid);
  float clear_refract_scale = (kind == 6 && fabsf(a[7]) < 0.01f && a[11] > 0.005f && a[11] < 0.31f) ? 2.20f : 1.0f;
  float margin = (is_contained || is_progressive) ? 0.0f : 3.0f * blur + (kind == 6 ? a[21] * clear_refract_scale * (1.0f + fabsf(a[22])) + fmaxf(a[23], 0.0f) : 0.0f) + 2.0f;
  float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
  // (frosted glass with a rim lit, c2.xyz (kind 5's edge, lit and back): its blur kept whole size, Grab.half)
  int has_rim = 0;
  for (int32_t i = start; i < end; i++) {
    const float *b = f + i * MB_INST;
    if (kind == 5 && b[12] + b[13] + b[14] > 0.0f) has_rim = 1;
    float bx0 = b[0] > b[16] ? b[0] : b[16], by0 = b[1] > b[17] ? b[1] : b[17];
    float bx1 = b[0] + b[2] < b[18] ? b[0] + b[2] : b[18], by1 = b[1] + b[3] < b[19] ? b[1] + b[3] : b[19];
    if (kind == 6) {
      float m23 = fmaxf(unmerged_liquid ? b[23] : a[23], 0.0f) + ((unmerged_liquid && b[23] <= -2.5f) ? 13.0f : ((unmerged_liquid && b[23] < -0.5f) ? 8.0f : 0.0f));
      bx0 = b[0] - m23; by0 = b[1] - m23; bx1 = b[0] + b[2] + m23; by1 = b[1] + b[3] + m23;
      if (merged_liquid && m->n < 8) {
        for (int k = 0; k < 4; k++) m->shape[m->n * 4 + k] = b[k];
        if (fmaxf(fmaxf(fabsf(b[36]), fabsf(b[37])), fmaxf(fabsf(b[38]), fabsf(b[39]))) > 0.0f) {
          for (int k = 0; k < 4; k++) m->rad[m->n * 4 + k] = b[36 + k];
        } else {
          for (int k = 0; k < 4; k++) m->rad[m->n * 4 + k] = b[4];
        }
        m->n++;
      }
      if (unmerged_liquid) {
        float bm = 3.0f * blur + b[21] * clear_refract_scale * (1.0f + fabsf(b[22])) + fmaxf(b[23], 0.0f) + 2.0f;
        if (bm > margin) margin = bm;
      }
    } else if (kind == 5 && b[21] == 0.0f && b[22] == 0.0f && b[23] < -0.5f) {
      float tp = (b[23] <= -2.5f) ? 13.0f : 8.0f;
      bx0 = (b[0] - tp) > b[16] ? (b[0] - tp) : b[16];
      by0 = (b[1] - tp) > b[17] ? (b[1] - tp) : b[17];
      bx1 = (b[0] + b[2] + tp) < b[18] ? (b[0] + b[2] + tp) : b[18];
      by1 = (b[1] + b[3] + tp) < b[19] ? (b[1] + b[3] + tp) : b[19];
    }
    if (bx0 < x0) x0 = bx0;
    if (by0 < y0) y0 = by0;
    if (bx1 > x1) x1 = bx1;
    if (by1 > y1) y1 = by1;
  }
  for (int32_t i = end; (kind == 5 || unmerged_liquid) && i < count; i++) {
    const float *b = f + i * MB_INST;
    if (!mb_is_glass_capture((int)(b[5] + 0.5f), b[20]) || b[20] != a[20]) continue;
    if (kind == 5 && b[12] + b[13] + b[14] > 0.0f) has_rim = 1;
    float bx0, by0, bx1, by1;
    if (unmerged_liquid) {
      float m23 = fmaxf(b[23], 0.0f) + (b[23] <= -2.5f ? 13.0f : (b[23] < -0.5f ? 8.0f : 0.0f));
      bx0 = b[0] - m23; by0 = b[1] - m23; bx1 = b[0] + b[2] + m23; by1 = b[1] + b[3] + m23;
      {
        float bm = 3.0f * blur + b[21] * clear_refract_scale * (1.0f + fabsf(b[22])) + fmaxf(b[23], 0.0f) + 2.0f;
        if (bm > margin) margin = bm;
      }
    } else {
      float t5 = (b[21] == 0.0f && b[22] == 0.0f && b[23] < -0.5f) ? (b[23] <= -2.5f ? 13.0f : 8.0f) : 0.0f;
      bx0 = (b[0] - t5) > b[16] ? (b[0] - t5) : b[16]; by0 = (b[1] - t5) > b[17] ? (b[1] - t5) : b[17];
      bx1 = (b[0] + b[2] + t5) < b[18] ? (b[0] + b[2] + t5) : b[18]; by1 = (b[1] + b[3] + t5) < b[19] ? (b[1] + b[3] + t5) : b[19];
    }
    if (bx0 < x0) x0 = bx0;
    if (by0 < y0) y0 = by0;
    if (bx1 > x1) x1 = bx1;
    if (by1 > y1) y1 = by1;
  }
  if (x1 > x0 && y1 > y0 && glass_unseen(f, start, end, count, donor_of, x0, y0, x1, y1)) return 0;
  // (what bare adaptive words after it sample, behind their whole box (glass_damage.h mb_bare_text_box): in the capture
  // too, not clamped to its edge)
  float cap_x0 = x0, cap_y0 = y0, cap_x1 = x1, cap_y1 = y1;
  // (a progressive blur's capture past the edges it fades at, its halo's, from its own box before the bare words below
  // widen it, as glass_damage.h does: mb_prog_capture_reach)
  if (is_progressive) {
    double rx0 = cap_x0, ry0 = cap_y0, rx1 = cap_x1, ry1 = cap_y1;
    mb_prog_capture_reach(a, blur, &rx0, &ry0, &rx1, &ry1);
    cap_x0 = (float)rx0; cap_y0 = (float)ry0; cap_x1 = (float)rx1; cap_y1 = (float)ry1;
  }
  for (int32_t i = end; i < count; ) {
    const float *b = f + i * MB_INST;
    int bk = (int)(b[5] + 0.5f);
    if (bk == 8) {
      int32_t child_n = (int32_t)(b[12] + 0.5f);
      if (child_n < 0) child_n = 0;
      if (i + 1 + child_n > count) child_n = count - i - 1;
      i += 1 + child_n;
      continue;
    }
    if ((bk == 5 || bk == 6) && b[20] < 0.0f && b[20] != a[20]) break;
    if ((bk == 2 || bk == 7 || bk == 10 || bk == 11 || bk == 18) && b[23] < 0.0f && (!donor_of || donor_of[i] >= 0)) {
      float cx, cy, hx, hy;
      if (bk == 2 || bk == 7) {
        mb_bare_text_boxf(b, &cx, &cy, &hx, &hy);
      } else if (bk == 10) {
        cx = b[0] + b[2] * 0.5f; cy = b[1] + b[3] * 0.5f;
        hx = hy = fmaxf(-b[23] * 0.5f, 1.0f);
      } else {
        cx = b[0] + b[2] * 0.5f + b[6]; cy = b[1] + b[3] * 0.5f + b[7];
        hx = hy = fmaxf(-b[23] * 0.5f, 1.0f);
      }
      if (cx - hx < cap_x0) cap_x0 = cx - hx;
      if (cy - hy < cap_y0) cap_y0 = cy - hy;
      if (cx + hx > cap_x1) cap_x1 = cx + hx;
      if (cy + hy > cap_y1) cap_y1 = cy + hy;
    }
    i++;
  }
  m->gb[0] = x0 - 2; m->gb[1] = y0 - 2; m->gb[2] = x1 + 2; m->gb[3] = y1 + 2;
  float sc = (float)cur_scale;
  // in the surface's pixels, from its foot (GL's way up)
  int top = vy0 + vhp;
  int px0 = (int)floorf((cap_x0 - margin) * sc), px1 = (int)ceilf((cap_x1 + margin) * sc);
  int pb0 = top - (int)ceilf((cap_y1 + margin) * sc), pb1 = top - (int)floorf((cap_y0 - margin) * sc);
  if (px0 < 0) px0 = 0;
  if (px1 > fb_w) px1 = fb_w;
  if (pb0 < vy0) pb0 = vy0;
  if (pb1 > top) pb1 = top;
  if (px1 <= px0 || pb1 <= pb0 || x1 <= x0 || y1 <= y0) return 0;
  // (a capture outside the part drawn: neither copied nor drawn. One that meets it is in it whole: @damage)
  if (!px_meets_cut(px0, pb0, px1, pb1)) return 0;
  m->px0 = px0; m->pb0 = pb0; m->w = px1 - px0; m->h = pb1 - pb0; m->top = top;
  if ((kind == 6 || is_progressive) && over_other && !in_layer_render) m->through = 1;
#ifdef MB_VIEWS_UNDER
  // (a progressive frost too: a view's hole is nothing in the canvas, and frosted opaque it is a black band)
  if (kind == 6 || is_progressive) {
    float gx0 = cap_x0 - margin, gy0 = cap_y0 - margin, gx1 = cap_x1 + margin, gy1 = cap_y1 + margin;
    for (int32_t i = 0; i < start; i++) {
      const float *b = f + i * MB_INST;
      if ((int)(b[5] + 0.5f) != 9) continue;
      int btid = (int)b[20];
      if (btid <= MB_VIEW_TEX || btid > MB_LAYER_TEX || !view_under(btid)) continue;
      float hx0 = b[0] > b[16] ? b[0] : b[16], hy0 = b[1] > b[17] ? b[1] : b[17];
      float hx1 = b[0] + b[2] < b[18] ? b[0] + b[2] : b[18], hy1 = b[1] + b[3] < b[19] ? b[1] + b[3] : b[19];
      if (hx0 < hx1 && hy0 < hy1 && hx0 < gx1 && gx0 < hx1 && hy0 < gy1 && gy0 < hy1) {
        m->through = 1;
        break;
      }
    }
  }
#endif
  // (a progressive blur cut round contained too, its box its capture's: contained.h)
  const float cap_box[4] = {cap_x0, cap_y0, cap_x1, cap_y1};
  m->contained = (is_contained || is_progressive) ? mb_contained_make_in(&m->edge, a, px0 / sc, (top - pb0) / sc, 1.0f / sc, -1.0f / sc, cap_box) : 0;
  m->progressive = is_progressive;
  m->dual_scale = is_dual;
  m->dual_w = dual_w;
  m->dual_wsp = is_dual ? 14.0f : 0.0f;
  if (is_progressive) {
    for (int i = 0; i < 4; i++) {
      m->fade[i] = a[52 + i];
      m->fadex[i] = a[56 + i];
    }
    int vx0 = (int)floorf(x0 * sc) - px0 - 2;
    int vy0_v = (top - (int)ceilf(y1 * sc)) - pb0 - 2;
    int vx1 = (int)ceilf(x1 * sc) - px0 + 2;
    int vy1_v = (top - (int)floorf(y0 * sc)) - pb0 + 2;
    if (vx0 < 0) vx0 = 0;
    if (vy0_v < 0) vy0_v = 0;
    if (vx1 > m->w) vx1 = m->w;
    if (vy1_v > m->h) vy1_v = m->h;
    if (vx1 <= vx0) { vx0 = 0; vx1 = m->w; }
    if (vy1_v <= vy0_v) { vy0_v = 0; vy1_v = m->h; }
    m->vis_x = vx0; m->vis_y = vy0_v; m->vis_w = vx1 - vx0; m->vis_h = vy1_v - vy0_v;
  }
  float sharp_fade = fminf(fmaxf((blur - 1.5f) / 1.5f, 0.0f), 1.0f);
  sharp_fade = sharp_fade * sharp_fade * (3.0f - 2.0f * sharp_fade);
  float crisp = fminf(dual_w / 0.10f, 1.0f);
  float sp = blur * (1.0f - crisp * (1.0f - sharp_fade)) * sc;
  int k = 0;
  if (sp >= 2.4f) k = 1;
  while (k < 3 && sp / (float)(1 << (k + 1)) >= 2.0f) k++;
  if (is_dual && k == 0 && sc >= 2.0f) k = 1;
  m->sp = sp;
  if (is_progressive && k == 0 && sp > 0.5f) k = 1;
  if (is_progressive && sp >= 2.5f && k < 2) k = 2;
  // (half: k >= 1, and no rim: a rim is drawn whole over the blur, never lifted with it over the surface beneath)
  // (cut round, contained: whole size, its capture made over first, mode 3, before the levels: blur_into)
  m->half = is_progressive && !m->contained && k >= 1 && !has_rim && !prog_half_off && !m->through;
  // what is left of the deviation once the halvings' and the last look's (bilinear) spread are taken out
  float sk = sp / (float)(1 << k);
  float pre = k > 0 ? 0.75f * (1.0f - powf(0.25f, (float)k)) / 3.0f + 1.0f / 6.0f : 0.0f;
  m->k = k;
  if (k >= 3) { m->dual_scale = 0; m->dual_w = 0.0f; m->dual_wsp = 0.0f; }
  m->sg = sqrtf(fmaxf(sk * sk - pre, 0.0f));
  return 1;
}

static int grab_of(Grab *m, const float *f, int32_t start, int32_t end, int32_t count) {
  return grab_of_with_donors(m, f, start, end, count, NULL);
}

// The size of a grab's level j (its passes write each level's foot left)
static void grab_levels(const Grab *m, int lw[4], int lh[4]) {
  lw[0] = m->w; lh[0] = m->h;
  for (int j = 1; j <= 3; j++) {
    lw[j] = (lw[j - 1] + 1) / 2;
    lh[j] = (lh[j - 1] + 1) / 2;
  }
}

// The level a grab's slot holds its blur at: a progressive one's half size (Grab.half) or whole, any other's its last.
static int grab_slot_k(const Grab *m) {
  return m->progressive ? (m->half ? 1 : 0) : m->k;
}

// A half size progressive grab's visible box (vis_*) in its slot's texels, [v[0], v[2]) x [v[1], v[3]): grown by a
// texel each way, so the glass's bilinear look at the box's edge meets texels written, within the slot's (w+1)/2 x
// (h+1)/2. What blur_into writes of the slot and grab_map_uvc lets the glass read.
static void grab_vis_half(const Grab *m, int v[4]) {
  int hw = (m->w + 1) / 2, hh = (m->h + 1) / 2;
  v[0] = m->vis_x / 2 - 1;
  v[1] = m->vis_y / 2 - 1;
  v[2] = (m->vis_x + m->vis_w + 1) / 2 + 1;
  v[3] = (m->vis_y + m->vis_h + 1) / 2 + 1;
  if (v[0] < 0) v[0] = 0;
  if (v[1] < 0) v[1] = 0;
  if (v[2] > hw) v[2] = hw;
  if (v[3] > hh) v[3] = hh;
}

static void grab_map_uvc(const Grab *m, int bw, int bh, float map[4], float uvc[4]) {
  int lw[4], lh[4];
  Grab src;
  if (m->src_on) {
    // (a slot's capture shown moved: its own rectangle and visible box, where it now is)
    src = *m;
    src.w = m->src_w; src.h = m->src_h;
    src.vis_x = m->src_vis_x; src.vis_y = m->src_vis_y; src.vis_w = m->src_vis_w; src.vis_h = m->src_vis_h;
    m = &src;
  }
  grab_levels(m, lw, lh);
  int sk = grab_slot_k(m), top = m->top;
  float px0 = m->src_on ? (float)m->src_px0 + m->src_dx : (float)m->px0;
  float pb0 = m->src_on ? (float)m->src_pb0 + m->src_db : (float)m->pb0;
  float sc = (float)cur_scale;
  float d = (float)(1 << sk);
  map[0] = sc / d / bw; map[1] = -sc / d / bh;
  map[2] = -px0 / d / bw; map[3] = ((float)top - pb0) / d / bh;
  if (m->progressive && m->half) {
    int v[4];
    grab_vis_half(m, v);
    uvc[0] = ((float)v[0] + 0.5f) / bw; uvc[1] = ((float)v[1] + 0.5f) / bh;
    uvc[2] = ((float)v[2] - 0.5f) / bw; uvc[3] = ((float)v[3] - 0.5f) / bh;
  } else if (m->progressive) {
    uvc[0] = ((float)m->vis_x + 0.5f) / bw; uvc[1] = ((float)m->vis_y + 0.5f) / bh;
    uvc[2] = ((float)(m->vis_x + m->vis_w) - 0.5f) / bw; uvc[3] = ((float)(m->vis_y + m->vis_h) - 0.5f) / bh;
  } else {
    uvc[0] = 0.5f / bw; uvc[1] = 0.5f / bh; uvc[2] = (lw[sk] - 0.5f) / bw; uvc[3] = (lh[sk] - 0.5f) / bh;
  }
}

// What the glass shows of a grab's blur in texture `bt` (bw × bh, level k's place in it): bd_tex and the uniforms
// that say where in it it is.
static void show_blur(const Grab *m, GLuint bt, int bw, int bh) {
  memcpy(ggb, m->gb, sizeof ggb);
  memcpy(gshape, m->shape, sizeof gshape);
  memcpy(grad, m->rad, sizeof grad);
  gn = m->n;
  gthrough = m->through ? 1.0f : 0.0f;
  gprog_half = m->progressive && m->half ? 1.0f : 0.0f;
  bd_tex = bt;
  grab_map_uvc(m, bw, bh, gmap, guvc);
}

// The level a grab's blur is left in.
static level *grab_blurred(const Grab *m) {
  float dual_cut = m->k > 0 ? 0.55f : 0.3f;
  return (m->progressive || (m->dual_scale && m->sg <= dual_cut) || (m->contained && m->k == 0)) ? &lv[4] : &lv[m->k];
}

// A grab of target_fb blurred into the levels, with the final pass written directly into `out` (the chosen cache
// slot's framebuffer, eliminating the post-blur slot_fill blit).
// (how many: packages/host/tests/gles_render_test.c, a blur shown again as kept is none)
static int blurs_made;

// What is drawn over a capture's copy in lv[0] before it is blurred (the lookahead chain, in capture below): the
// instances of the frame between the capture made and this one (its glass first) that can write a pixel inside it, in
// the frame's order, as ops: glass whose own capture is made this frame (its run [start, end), the grab it shows and
// its blur, in bt, bw x bh; drawn, or only shown: bound as the frame binds it after its capture, for the adaptive ink
// after it), more of the glass bound (a run of the same capture further on, no other glass between: `drawn` with it, or
// only its adaptive mask advanced), and runs of other instances, each [start, end) a run the frame draws in one go
// (fast: by the rect program).
#define MB_CHAIN_MAX 16
#define MB_CHAIN_OPS_MAX 96
enum { MB_CHAIN_GLASS = 0, MB_CHAIN_SHOWN = 1, MB_CHAIN_RUN = 2, MB_CHAIN_MORE = 3 };
typedef struct {
  unsigned char type, fast, drawn;
  short g;
  int32_t start, end;
} gl_chain_op;
typedef struct {
  int n;  // (ops that draw: glass drawn, runs)
  int ops_n, ng, needs_ad, allow_fast;
  int32_t count;
  gl_chain_op op[MB_CHAIN_OPS_MAX];
  int32_t start[MB_CHAIN_MAX], end[MB_CHAIN_MAX];
  Grab grab[MB_CHAIN_MAX];
  GLuint bt[MB_CHAIN_MAX];
  int bw[MB_CHAIN_MAX], bh[MB_CHAIN_MAX];
} gl_chain_draw;
// (the next blur_into's, set around slot_blur by capture; NULL: the copy is target_fb's alone)
static const gl_chain_draw *blur_chain;
// (runs of instances other than glass drawn into lv[0] by chains, more of a capture bound so drawn, and instances drawn
// there in strips: chat_scroll_profile, plain_chain)
static int lookahead_chain_runs, lookahead_chain_more, lookahead_chain_bands;
static float drawing_blur_layer(void);
static int use_prog(int group);
static void draw_run(int32_t first, int32_t n);
static int use_glass_run_prog(const float *f, int32_t start, int32_t end, int allow_fast_compile);
static void draw_glass_run(int32_t start, int32_t count, int kind, int merged_liquid, int gs_merged);
static void draw_banded(int32_t start, int32_t end, int32_t count, int allow_flat_compile);
static void main_bindings(void);
static void ad_fill_uniforms(void);
static int ad_advance_cur_mask(const float *f, int32_t start, int32_t end, const float gb[4], uint64_t serial,
                               int reset);
static uint32_t ad_cur_mask;
static uint64_t ad_frame_serial;
// (draw_banded into lv[0] for a chain: its strips, the target's, moved by (-x, -y) and cut to [sx0, sx1) x [sy0, sy1),
// lv[0]'s scissor: the copy, and the part drawn where the frame is drawn in part)
static int band_lv_on, band_lv_x, band_lv_y, band_lv_sx0, band_lv_sy0, band_lv_sx1, band_lv_sy1;
#define MB_CULL_SPLIT_GAP 16

// The chain drawn into lv[0], which holds grab m's copy of target_fb (lv[0]'s (0, 0) the surface's (m->px0, m->pb0)):
// each op as the frame draws it into target_fb (glass: its capture shown, its adaptive mask advanced, its program, its
// instances; a run: its program, its picture, the adaptive state as it is then, the instances of it that can reach the
// copy, drawn as the frame draws them, rects by the rect program, strips by draw_banded), at the very pixel positions
// (the viewport moved by whole pixels, u_fc taking each fragment back to the surface's pixel, draw_banded's strips
// moved as well), so what lands in the copy is, to the byte, what target_fb would hold there had all of it been drawn
// into it first and the copy taken after. Where the frame is drawn in part (cut_on), only within the part (each of
// the parts drawn at once that meets the copy, chain_draw_into_lv0): target_fb holds the frame before outside it (that
// glass drawn there already), and the frame draws nothing there. This, within lv[0]'s [sx0, sx1) x [sy0, sy1).
static void use_fast_prog(int fk, unsigned *u_gen) {
  GLuint p = 0;
  GLint u_vp = -1, u_sc = -1, u_t = -1, u_f = -1;
  switch (fk) {
    case MB_FAST_RECT:   p = prog_rect;   u_vp = ur_vp; u_sc = ur_scale; u_t = ur_top; u_f = ur_fc; break;
    case MB_FAST_GRAD:   p = prog_grad;   u_vp = ug_vp; u_sc = ug_scale; u_t = ug_top; u_f = ug_fc; break;
    case MB_FAST_PIC:    p = prog_pic;    u_vp = up_vp; u_sc = up_scale; u_t = up_top; u_f = up_fc; break;
    case MB_FAST_SHADOW: p = prog_shadow; u_vp = us_vp; u_sc = us_scale; u_t = us_top; u_f = us_fc; break;
    case MB_FAST_ATLAS:  p = prog_atlas;  u_vp = ua_vp; u_sc = ua_scale; u_t = ua_top; u_f = ua_fc; break;
    default: return;
  }
  if (prog_now != p) {
    prog_now = p;
    prog_cur = NULL;
    gl_use(p);
  }
  if (!u_gen || *u_gen != prog_gen) {
    if (u_gen) *u_gen = prog_gen;
    if (u_vp >= 0) glUniform2f(u_vp, (float)cur_w, (float)cur_h);
    if (u_sc >= 0) glUniform1f(u_sc, (float)cur_scale);
    if (u_t >= 0) glUniform1f(u_t, (float)(vy0 + vhp));
    if (u_f >= 0) glUniform3f(u_f, cur_fcx, cur_fcy, drawing_blur_layer());
  }
}

static void chain_draw_part(const Grab *m, const gl_chain_draw *c, int sx0, int sy0, int sx1, int sy1) {
  int top = vy0 + vhp;
  // (the surface's pixels, top down, that instances are culled to)
  int rx0 = m->px0 + sx0, rx1 = m->px0 + sx1, ry0 = top - (m->pb0 + sy1), ry1 = top - (m->pb0 + sy0);
  gl_bind_fb(GL_FRAMEBUFFER, lv[0].fb);
  glViewport(-m->px0, vy0 - m->pb0, fb_w, vhp);
  glEnable(GL_SCISSOR_TEST);
  glScissor(sx0, sy0, sx1 - sx0, sy1 - sy0);
  main_bindings();
  // (no level on a 2D unit the programs sample: u_img's, unit 1)
  glActiveTexture(GL_TEXTURE1);
  glBindTexture(GL_TEXTURE_2D, stand_tex);
  GLuint was_bd = bd_tex;
  float was_map[4], was_uvc[4], was_gb[4], was_shape[32], was_rad[32];
  memcpy(was_map, gmap, sizeof gmap);
  memcpy(was_uvc, guvc, sizeof guvc);
  memcpy(was_gb, ggb, sizeof ggb);
  memcpy(was_shape, gshape, sizeof gshape);
  memcpy(was_rad, grad, sizeof grad);
  int was_n = gn;
  float was_through = gthrough, was_prog_half = gprog_half;
  uint32_t was_mask = ad_cur_mask;
  cur_fcx = (float)m->px0;
  cur_fcy = (float)m->pb0;
  prog_gen++;
  ad_fill_uniforms();
  float sx = cur_w > 0.0 ? (float)fb_w / (float)cur_w : (float)cur_scale;
  float sy = cur_h > 0.0 ? (float)vhp / (float)cur_h : (float)cur_scale;
  for (int i = 0; i < c->ops_n; i++) {
    const gl_chain_op *o = &c->op[i];
    const float *a = fbuf + (size_t)o->start * MB_INST;
    int kind = (int)(a[5] + 0.5f);
    if (o->type == MB_CHAIN_MORE) {
      // (as the frame draws a run of the capture bound again: no capture made, the mask advanced on)
      ad_advance_cur_mask(fbuf, o->start, o->end, ggb, ad_frame_serial, 0);
      if (o->drawn) {
        if (!use_glass_run_prog(fbuf, o->start, o->end, c->allow_fast)) continue;
        draw_glass_run(o->start, o->end - o->start, kind, kind == 6 && a[23] > 0.0f, 0);
        lookahead_chain_more++;
      }
      continue;
    }
    if (o->type != MB_CHAIN_RUN) {
      int g = o->g;
      int merged_liquid = kind == 6 && a[23] > 0.0f;
      show_blur(&c->grab[g], c->bt[g], c->bw[g], c->bh[g]);
      glActiveTexture(GL_TEXTURE2);
      glBindTexture(GL_TEXTURE_2D, bd_tex ? bd_tex : stand_tex);
      prog_gen++;
      ad_advance_cur_mask(fbuf, c->start[g], c->end[g], ggb, ad_frame_serial, 1);
      if (o->type == MB_CHAIN_GLASS) {
        if (!use_glass_run_prog(fbuf, c->start[g], c->end[g], c->allow_fast)) continue;
        draw_glass_run(c->start[g], c->end[g] - c->start[g], kind, merged_liquid, 0);
      }
      continue;
    }
    int tid = mb_inst_tid(kind, a[20]);
    GLuint t = tid ? image_tex(tid) : stand_tex;
    if (!t) continue;
    if (o->fast) {
      use_fast_prog(o->fast, NULL);
    } else {
      if (!use_prog(prog_group_of(kind, a[23], a[11]))) continue;
    }
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, t);
    if (!o->fast) set_img_mips(tid ? image_mips(tid) : 1);
    // (the instances that can reach the copy, split where MB_CULL_SPLIT_GAP in a row cannot: the part drawn's way)
    int32_t cur = o->start;
    while (cur < o->end) {
      while (cur < o->end && !inst_in_px_rect(fbuf + (size_t)cur * MB_INST, sx, sy, rx0, ry0, rx1, ry1)) cur++;
      if (cur >= o->end) break;
      int32_t a0 = cur, hi = cur + 1;
      int32_t j = hi;
      while (j < o->end) {
        if (inst_in_px_rect(fbuf + (size_t)j * MB_INST, sx, sy, rx0, ry0, rx1, ry1)) {
          hi = j + 1;
        } else if (j - hi + 1 >= MB_CULL_SPLIT_GAP) {
          break;
        }
        j++;
      }
      if (tid == 0) {
        band_lv_on = 1;
        band_lv_x = m->px0;
        band_lv_y = m->pb0;
        band_lv_sx0 = sx0;
        band_lv_sy0 = sy0;
        band_lv_sx1 = sx1;
        band_lv_sy1 = sy1;
        draw_banded(a0, hi, c->count, c->allow_fast);
        band_lv_on = 0;
      } else {
        draw_run(a0, hi - a0);
      }
      cur = j + 1;
    }
    lookahead_chain_runs++;
  }
  cur_fcx = cur_fcy = 0.0f;
  bd_tex = was_bd;
  memcpy(gmap, was_map, sizeof gmap);
  memcpy(guvc, was_uvc, sizeof guvc);
  memcpy(ggb, was_gb, sizeof ggb);
  memcpy(gshape, was_shape, sizeof gshape);
  memcpy(grad, was_rad, sizeof grad);
  gn = was_n;
  gthrough = was_through;
  gprog_half = was_prog_half;
  ad_cur_mask = was_mask;
  glActiveTexture(GL_TEXTURE1);
  glBindTexture(GL_TEXTURE_2D, stand_tex);
  glActiveTexture(GL_TEXTURE2);
  glBindTexture(GL_TEXTURE_2D, bd_tex ? bd_tex : stand_tex);
  prog_gen++;
  glDisable(GL_BLEND);
  glDisable(GL_SCISSOR_TEST);
}

static void chain_draw_into_lv0(const Grab *m, const gl_chain_draw *c) {
  if (!cut_on) {
    chain_draw_part(m, c, 0, 0, m->w, m->h);
    return;
  }
  // (each part that meets the copy, `cut` it while it is drawn: draw_banded's strips cut to it)
  int was_cut[4];
  memcpy(was_cut, cut, sizeof cut);
  int n = cuts_n > 0 ? cuts_n : 1;
  for (int i = 0; i < n; i++) {
    const int *p = cuts_n > 0 ? cuts[i] : was_cut;
    int sx0 = p[0] - m->px0 > 0 ? p[0] - m->px0 : 0, sy0 = p[1] - m->pb0 > 0 ? p[1] - m->pb0 : 0;
    int sx1 = p[0] + p[2] - m->px0 < m->w ? p[0] + p[2] - m->px0 : m->w;
    int sy1 = p[1] + p[3] - m->pb0 < m->h ? p[1] + p[3] - m->pb0 : m->h;
    if (sx1 <= sx0 || sy1 <= sy0) continue;
    memcpy(cut, p, sizeof cut);
    chain_draw_part(m, c, sx0, sy0, sx1, sy1);
  }
  memcpy(cut, was_cut, sizeof cut);
}

// A capture's w x h at (x0, y0) of src_fb (target_fb's at (px0, pb0); a chain's copy, lv[0]'s at (0, 0)) halved into
// dst's (0, 0) (w + 1) / 2 x (h + 1) / 2 by linear blits: each texel the mean of its 2 x 2 pixels (the blit's look at
// their shared corner), an odd last column or row its pixels' alone (a 1:1 blit that way), so no texel is stretched or
// reads past the capture. Its own rectangle cleared first, scissored to it, never the whole attachment (#605, #598);
// the blits cut by the same scissor.
static void blit_half_of(GLuint src_fb, int x0, int y0, int w, int h, level *dst) {
  int ew = w & ~1, eh = h & ~1, hw = (w + 1) / 2, hh = (h + 1) / 2;
  gl_bind_fb(GL_READ_FRAMEBUFFER, src_fb);
  gl_bind_fb(GL_DRAW_FRAMEBUFFER, dst->fb);
  glEnable(GL_SCISSOR_TEST);
  glScissor(0, 0, hw, hh);
#ifdef GL_ES_VERSION_3_0
  glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
  glClear(GL_COLOR_BUFFER_BIT);
#endif
  if (ew > 0 && eh > 0)
    glBlitFramebuffer(x0, y0, x0 + ew, y0 + eh, 0, 0, ew / 2, eh / 2, GL_COLOR_BUFFER_BIT, GL_LINEAR);
  if ((w & 1) && eh > 0)
    glBlitFramebuffer(x0 + ew, y0, x0 + w, y0 + eh, ew / 2, 0, hw, eh / 2, GL_COLOR_BUFFER_BIT, GL_LINEAR);
  if ((h & 1) && ew > 0)
    glBlitFramebuffer(x0, y0 + eh, x0 + ew, y0 + h, 0, eh / 2, ew / 2, hh, GL_COLOR_BUFFER_BIT, GL_LINEAR);
  if ((w & 1) && (h & 1))
    glBlitFramebuffer(x0 + ew, y0 + eh, x0 + w, y0 + h, ew / 2, eh / 2, hw, hh, GL_COLOR_BUFFER_BIT, GL_NEAREST);
  glDisable(GL_SCISSOR_TEST);
}

// A half size progressive grab's capture halved (blit_half_of): from target_fb where no copy was made, else from the
// chain's copy in lv[0].
static void blit_half_of_grab(const Grab *m, int from_target, level *dst) {
  if (from_target) blit_half_of(target_fb, m->px0, m->pb0, m->w, m->h, dst);
  else blit_half_of(lv[0].fb, 0, 0, m->w, m->h, dst);
}

// (a progressive level's Gaussian in one pass by bilinear pairs both ways up to this many texels; past it, as a 7 x 7 in
// 4 x 4 looks up to this deviation: blur_into)
#define MB_BLUR_2D_PX 32768
#define MB_BLUR_7X7_SG 1.45f
// (1: every level drawn and every Gaussian in two passes, as before modes 7 and 8: gles_render_test's, to compare)
static int blur_fused_off;
// (1: blur_into as if the post program could not be made, its fallback taken: gles_render_test's)
static int blur_post_fail;
static int blur_into(const Grab *m, level *out) {
  if (!out->fb || !lv[0].fb) return 0;
  blurs_made++;
  int w = m->w, h = m->h, k = m->k, contained = m->contained;
  glDisable(GL_BLEND);
  // (the copy and the passes whole, not cut to the part: a blit is cut by the scissor too)
  glDisable(GL_SCISSOR_TEST);
  int raw_copy = !m->dual_scale && !m->progressive && !contained && k == 0 && m->sg <= 0.3f;
  const gl_chain_draw *chain = blur_chain && blur_chain->n > 0 ? blur_chain : NULL;
  // (a half size progressive blur with no chain: no whole size copy, the capture halved straight from target_fb,
  // blit_half_of_grab; a chain is drawn into a whole size copy, lv[0], halved the same way)
  int from_target = m->progressive && m->half && !chain;
  level *blit_dst = raw_copy && !chain ? out : &lv[0];
  if (from_target) {
    // (nothing copied yet: the first level's halving below)
  } else if (!chain && blit_dst != &lv[0] && w >= blit_dst->w && h >= blit_dst->h) {
    // (blit_dst is out here: the raw copy, the slot's whole and last write)
    gl_blit_whole_final(target_fb, m->px0, m->pb0, m->px0 + w, m->pb0 + h, blit_dst->fb, w, h, 0);
  } else {
    gl_bind_fb(GL_READ_FRAMEBUFFER, target_fb);
    gl_bind_fb(GL_DRAW_FRAMEBUFFER, blit_dst->fb);
    int cleared = 0;
#ifdef GL_ES_VERSION_3_0
    // (a chain draws into lv[0] after the copy, blending over it: nothing discarded or cleared before the copy then,
    // a tiler (Adreno) carries a discard across the blit into the pass that draws, its tiles' old contents back. Nor
    // is lv[0] discarded when a capture fills it: a later capture of the frame may be chained, copied into lv[0] with
    // no discard or clear and drawn over, the discard carried across both copies into that pass (#849))
    if (!chain) {
      // A capture is most often smaller than lv[0] (sized to the largest yet, 512 at least): the copy's own rectangle
      // cleared first, scissored to it (#605: never the whole attachment before a partial write, #598), so a tiler
      // begins it with LOAD_OP_CLEAR rather than loading what the level held; the blit, cut by the same scissor,
      // writes all of it.
      glEnable(GL_SCISSOR_TEST);
      glScissor(0, 0, w, h);
      glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
      glClear(GL_COLOR_BUFFER_BIT);
      cleared = 1;
    }
#endif
    glBlitFramebuffer(m->px0, m->pb0, m->px0 + w, m->pb0 + h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    if (cleared) glDisable(GL_SCISSOR_TEST);
  }
  if (chain) {
    chain_draw_into_lv0(m, chain);
    if (raw_copy) {
      // (no blur: the copy as it is into the slot, nothing drawn into the slot after it)
      if (w >= out->w && h >= out->h) {
        gl_blit_whole_final(lv[0].fb, 0, 0, w, h, out->fb, w, h, 0);
      } else {
        gl_bind_fb(GL_READ_FRAMEBUFFER, lv[0].fb);
        gl_bind_fb(GL_DRAW_FRAMEBUFFER, out->fb);
#ifdef GL_ES_VERSION_3_0
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, 0, w, h);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT);
#endif
        glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
#ifdef GL_ES_VERSION_3_0
        glDisable(GL_SCISSOR_TEST);
#endif
      }
      return 1;
    }
  }
  if (raw_copy) return 1;
  if (blur_post_fail || !ensure_post()) {
    gl_glass_failed = 1;
    // Keep the unfiltered capture until recovery. The slot may be padded, and progressive
    // glass samples level zero even when the blur pyramid would have reached a smaller level.
    int lw[4], lh[4];
    grab_levels(m, lw, lh);
    int sk = grab_slot_k(m);
    if (m->half) {
      // (half size: the capture halved into the slot as the blur's own first step does, from target_fb or the chain's
      // copy alike)
      blit_half_of_grab(m, from_target, out);
      return 1;
    }
    gl_bind_fb(GL_READ_FRAMEBUFFER, lv[0].fb);
    gl_bind_fb(GL_DRAW_FRAMEBUFFER, out->fb);
    glBlitFramebuffer(0, 0, w, h, 0, 0, lw[sk], lh[sk], GL_COLOR_BUFFER_BIT, GL_NEAREST);
    return 1;
  }
  gl_use(post);
  prog_now = post;
  prog_cur = NULL;
  unbind_post_extra();
  int lw[4], lh[4];
  grab_levels(m, lw, lh);
  if (m->dual_scale) {
    post_pass(&lv[0], lw[0], lh[0], &lv[1], lw[1], lh[1], 1, 0, 0, 0);
    float wsp = (m->dual_wsp > 0.0f ? m->dual_wsp : 14.0f) * (float)cur_scale;
    float wsk = wsp / 8.0f;
    float wpre = 0.75f * (1.0f - 1.0f / 64.0f) / 3.0f + 1.0f / 6.0f;
    float wsg = sqrtf(fmaxf(wsk * wsk - wpre, 0.0f));
    if (k == 1 && wsg >= MB_X4_SG && !blur_fused_off) {
      // (lv[2] read by nothing but the halving into lv[3], under the wide blur: both at once)
      post_pass_x4(&lv[1], lw[1], lh[1], &lv[3], lw[3], lh[3]);
    } else {
      for (int j = 2; j <= 3; j++) post_pass(&lv[j - 1], lw[j - 1], lh[j - 1], &lv[j], lw[j], lh[j], 1, 0, 0, 0);
    }
    if (wsg > 0.3f) {
      post_pass(&lv[3], lw[3], lh[3], &lv[4], lw[3], lh[3], 6, wsg, 1, 0);
      post_pass(&lv[4], lw[3], lh[3], &lv[3], lw[3], lh[3], 6, wsg, 0, 1);
    }
    float dual[36] = {0};
    float d3 = (float)(1 << (3 - k));
    float tw3 = (float)lv[3].w, th3 = (float)lv[3].h;
    dual[16] = ((float)lw[3] - 0.5f) / tw3;
    dual[17] = ((float)lh[3] - 0.5f) / th3;
    dual[18] = 1.0f - m->dual_w;
    dual[19] = k > 0 ? 0.277f : 0.0f;
    dual[20] = 1.0f / (d3 * tw3); dual[21] = 1.0f / (d3 * th3);
    dual[22] = 1.0f / tw3;        dual[23] = 1.0f / th3;
    float dual_cut = k > 0 ? 0.55f : 0.3f;
    if (m->sg > dual_cut) {
      post_pass(&lv[k], lw[k], lh[k], &lv[4], lw[k], lh[k], 2, m->sg, 1, 0);
      glUniform4fv(pu_c, 9, dual);
      glActiveTexture(GL_TEXTURE3); glBindTexture(GL_TEXTURE_2D, lv[3].t); glUniform1i(pu_lv3, 3);
      post_pass(&lv[4], lw[k], lh[k], out, lw[k], lh[k], 5, m->sg, 0, 1);
    } else {
      glUniform4fv(pu_c, 9, dual);
      glActiveTexture(GL_TEXTURE3); glBindTexture(GL_TEXTURE_2D, lv[3].t); glUniform1i(pu_lv3, 3);
      post_pass(&lv[k], lw[k], lh[k], out, lw[k], lh[k], 5, 0.0f, 0, 0);
    }
    unbind_post_extra();
    return 1;
  }
  if (m->progressive) {
    level *py = (m->through && bl_py[0].fb) ? bl_py : lv;
    level *py0 = &lv[0];
    if (m->contained) {
      // (cut round, contained.h: the capture's pixels outside the cut taken from inside it first, mode 3, then back in
      // py0, which the levels and mode 4 read; py[4] the levels' scratch after)
      glUniform4fv(pu_c, 9, (const float *)&m->edge);
      post_pass(py0, w, h, &py[4], w, h, 3, 0, 0, 0);
      gl_bind_fb(GL_READ_FRAMEBUFFER, py[4].fb);
      gl_bind_fb(GL_DRAW_FRAMEBUFFER, py0->fb);
      glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }
    // (half size: the capture halved by blits into py[4], the box: from target_fb, or the chain's copy, the same
    // either way: blit_half_of_grab)
    if (m->half) blit_half_of_grab(m, from_target, &py[4]);
    float prev_var = 0.0f;
    for (int j = 1; j <= k; j++) {
      float target_px = mb_prog_level_px(m->sp, j, k);
      // (a half size grab's first level halved by a linear blit (from target_fb, or the chain's copy: the same either
      // way) is a 2 x 2 box, a quarter of a pixel's variance each way; a halving pass (mode 1, 1 3 3 1) three
      // quarters of the level's texel)
      int halved = j == 1 && m->half;
      float have_var = prev_var + (halved ? 0.25f : 0.75f * (float)(1 << (2 * j - 2)));
      float need_var = fmaxf(target_px * target_px - have_var, 0.0f);
      float sg_j = sqrtf(need_var) / (float)(1 << j);
      // Each level halved, then its Gaussian. Halved into py[4] and the Gaussian both ways at once into py[j] (mode 7),
      // 2 passes, not 3: by bilinear pairs on a small level up to MB_BLUR_2D_SG (as many looks as both passes'
      // product, on few texels); on a large one as a 7 x 7 in 4 x 4 looks where its deviation leaves next to nothing
      // past 3 texels (16 looks against the two passes' 14); else in two passes as before (the looks the pass saves
      // would cost more).
      int small = lw[j] * lh[j] <= MB_BLUR_2D_PX;
      // (the box's quarter less leaves the first level of a bar's usual blur, 8.5 at 3x (deviation 25.5 over 3 levels),
      // a hair past MB_BLUR_7X7_SG (1.4503): within 1% of it the 7 x 7 still holds all but nothing of it)
      float cap7 = halved ? MB_BLUR_7X7_SG * 1.01f : MB_BLUR_7X7_SG;
      int one_pass = !blur_fused_off && sg_j > 0.3f && (small ? sg_j <= MB_BLUR_2D_SG : sg_j <= cap7);
      // (half size: the box, the capture halved, kept in py[4] for mode 4 (the blur between none and py[1]'s), so
      // the slot itself, written only by mode 4 at the end, is each level's scratch in its place)
      level *scr = m->half ? out : &py[4];
      level *src_prev = (j == 1) ? py0 : &py[j - 1];
      if (halved) {
        // the box blurred into py[1]: in one pass, two, or none (a copy)
        if (one_pass) {
          blur_2d_looks(sg_j, !small);
          post_pass(&py[4], lw[j], lh[j], &py[j], lw[j], lh[j], 7, sg_j, 0, 0);
        } else if (sg_j > 0.3f) {
          post_pass(&py[4], lw[j], lh[j], scr, lw[j], lh[j], 2, sg_j, 1, 0);
          post_pass(scr, lw[j], lh[j], &py[j], lw[j], lh[j], 2, sg_j, 0, 1);
        } else {
          gl_bind_fb(GL_READ_FRAMEBUFFER, py[4].fb);
          gl_bind_fb(GL_DRAW_FRAMEBUFFER, py[j].fb);
          glBlitFramebuffer(0, 0, lw[j], lh[j], 0, 0, lw[j], lh[j], GL_COLOR_BUFFER_BIT, GL_NEAREST);
        }
      } else if (one_pass) {
        post_pass(src_prev, lw[j - 1], lh[j - 1], scr, lw[j], lh[j], 1, 0, 0, 0);
        blur_2d_looks(sg_j, !small);
        post_pass(scr, lw[j], lh[j], &py[j], lw[j], lh[j], 7, sg_j, 0, 0);
      } else {
        post_pass(src_prev, lw[j - 1], lh[j - 1], &py[j], lw[j], lh[j], 1, 0, 0, 0);
        if (sg_j > 0.3f) {
          post_pass(&py[j], lw[j], lh[j], scr, lw[j], lh[j], 2, sg_j, 1, 0);
          post_pass(scr, lw[j], lh[j], &py[j], lw[j], lh[j], 2, sg_j, 0, 1);
        }
      }
      prev_var = fmaxf(have_var, target_px * target_px);
    }
    float sc = (float)cur_scale;
    float prog[36] = {0};
    prog[0] = (float)m->px0 / sc; prog[1] = (float)(m->top - m->pb0) / sc;
    prog[2] = 1.0f / sc; prog[3] = -1.0f / sc;
    for (int i = 0; i < 4; i++) { prog[4 + i] = m->fade[i]; prog[8 + i] = m->fadex[i]; }
    prog[12] = m->sp; prog[13] = (float)k;
    // (half: the slot's texel two of the capture's pixels each way, its centre gl_FragCoord * 2 of them)
    prog[14] = m->half ? 2.0f : 1.0f;
    for (int j = 0; j < 4; j++) {
      level *lj = (j == 0) ? py0 : &py[j];
      float dj = (float)(1 << j), tw = (float)lj->w, th = (float)lj->h;
      prog[16 + j * 4 + 0] = 1.0f / (dj * tw);
      prog[16 + j * 4 + 1] = 1.0f / (dj * th);
      prog[16 + j * 4 + 2] = ((float)lw[j] - 0.5f) / tw;
      prog[16 + j * 4 + 3] = ((float)lh[j] - 0.5f) / th;
    }
    if (m->half) {
      // (the box in py[4], as large as lv[0], (w + 1) / 2 x (h + 1) / 2 of it: where mode 4 clamps its look)
      prog[18] = ((float)lw[1] - 0.5f) / (float)py[4].w;
      prog[19] = ((float)lh[1] - 0.5f) / (float)py[4].h;
    }
    glUniform4fv(pu_c, 9, prog);
    glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, py[1].t); glUniform1i(pu_lv1, 1);
    glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_2D, py[2].t); glUniform1i(pu_lv2, 2);
    glActiveTexture(GL_TEXTURE3); glBindTexture(GL_TEXTURE_2D, py[3].t); glUniform1i(pu_lv3, 3);
    // The slot written within what the glass shows of it: whole size, the visible box; half size, it in the slot's
    // texels grown by one (grab_vis_half), from the box (py[4]) and py[1] down, no whole size level read (mode 4's
    // half).
    int ow = m->half ? lw[1] : w, oh = m->half ? lh[1] : h;
    int vb[4] = {m->vis_x, m->vis_y, m->vis_x + m->vis_w, m->vis_y + m->vis_h};
    if (m->half) grab_vis_half(m, vb);
    int use_scissor = (vb[0] > 0 || vb[1] > 0 || vb[2] < ow || vb[3] < oh);
    if (use_scissor) {
      glEnable(GL_SCISSOR_TEST);
      glScissor(vb[0], vb[1], vb[2] - vb[0], vb[3] - vb[1]);
    }
    level *src0 = m->half ? &py[4] : py0;
    post_pass_ex(src0, ow, oh, out, ow, oh, 4, 0, 0, 0, use_scissor, 0);
    if (use_scissor) glDisable(GL_SCISSOR_TEST);
    unbind_post_extra();
    return 1;
  }
  if (contained) {
    glUniform4fv(pu_c, 9, (const float *)&m->edge);
    if (k == 0 && m->sg <= 0.3f) {
      post_pass(&lv[0], w, h, out, w, h, 3, 0, 0, 0);
      return 1;
    }
    post_pass(&lv[0], w, h, &lv[4], w, h, 3, 0, 0, 0);
  }
  if (k > 0) {
    if (m->sg <= 0.3f) {
      for (int j = 1; j < k; j++)
        post_pass(j == 1 && contained ? &lv[4] : &lv[j - 1], lw[j - 1], lh[j - 1], &lv[j], lw[j], lh[j], 1, 0, 0, 0);
      post_pass(k == 1 && contained ? &lv[4] : &lv[k - 1], lw[k - 1], lh[k - 1], out, lw[k], lh[k], 1, 0, 0, 0);
      return 1;
    }
    if (k >= 2 && !contained && (k >= 3 || m->sg >= MB_X4_SG) && !blur_fused_off) {
      // (lv[1] read by nothing but the halving into lv[2], a halving more or a wide Gaussian after: both at once)
      post_pass_x4(&lv[0], lw[0], lh[0], &lv[2], lw[2], lh[2]);
      for (int j = 3; j <= k; j++)
        post_pass(&lv[j - 1], lw[j - 1], lh[j - 1], &lv[j], lw[j], lh[j], 1, 0, 0, 0);
    } else {
      for (int j = 1; j <= k; j++)
        post_pass(j == 1 && contained ? &lv[4] : &lv[j - 1], lw[j - 1], lh[j - 1], &lv[j], lw[j], lh[j], 1, 0, 0, 0);
    }
    post_pass(&lv[k], lw[k], lh[k], &lv[4], lw[k], lh[k], 2, m->sg, 1, 0);
    post_pass(&lv[4], lw[k], lh[k], out, lw[k], lh[k], 2, m->sg, 0, 1);
  } else {
    level *from = contained ? &lv[4] : &lv[0];
    level *tmp = contained ? &lv[0] : &lv[4];
    post_pass(from, lw[0], lh[0], tmp, lw[0], lh[0], 2, m->sg, 1, 0);
    post_pass(tmp, lw[0], lh[0], out, lw[0], lh[0], 2, m->sg, 0, 1);
  }
  return 1;
}

// The blurs kept, a slot each, as many as a screen has groups of glass at once (a bar at the top, a composer and its
// ground at the foot, a sheet's, a page sliding over another: 2 to 6), the one least lately shown taken for a new one.
// A slot holds a capture's blur written directly into a compact 64-px-aligned texture (reused across frames when
// sized cleanly), and what it was of. What a capture copies is
// what the frame drew before it in the grab's rectangle (the instances up to the glass that reach into it, the pieces
// of the frame's shapes they are drawn by, the ground the frame cleared to) of a surface of that size: a frame that
// draws all that the same under the same glass (a caret blinking in a composer, a spinner turning, a button lit under
// the hand, over a list at rest) shows the blur as it is, with no copy and no passes, the framebuffer drawn into not
// left for them (apple_render.m's slots, Metal's); one where something moved under one group of glass makes that
// group's blur again, the others' kept. A stream or a native view's picture drawn into it (its pictures change under
// the same instances) is blurred anew each frame, as is a frame an image under it had no texture for yet.
#define MB_GLASS_SLOTS 32
#ifndef MB_GLASS_CACHE_MAX_BYTES
#ifdef __ANDROID__
#define MB_GLASS_CACHE_MAX_BYTES ((size_t)32 * 1024 * 1024)
#else
#define MB_GLASS_CACHE_MAX_BYTES ((size_t)64 * 1024 * 1024)
#endif
#endif
typedef struct {
  GLuint bt, bfb;
  int bw, bh;
  GLenum bf;
  float *under;
  size_t under_cap, under_n;
  int32_t whole, picked;
  uint64_t copies;
  Grab grab;
  double key[9];
  int valid;
  int tid;
  unsigned used;
  uint64_t gen;
  // (the first instance of the glass it was made for, and the pieces of the shapes' bands under it in the order they are
  // (kind 11: 4 numbers a piece): what slot_match_shifted compares where it has moved)
  float ginst[MB_INST];
} glass_slot;
static glass_slot slots[MB_GLASS_SLOTS];
static unsigned slots_clock;
static uint64_t slots_gen;

static size_t glass_tex_bytes(int w, int h) {
  if (w <= 0 || h <= 0) return 0;
  return (size_t)w * (size_t)h * 4;
}

static size_t slots_total_bytes(void) {
  size_t total = 0;
  for (int i = 0; i < MB_GLASS_SLOTS; i++) {
    if (slots[i].bt) total += glass_tex_bytes(slots[i].bw, slots[i].bh);
  }
  return total;
}

static void slot_drop_tex(glass_slot *s) {
  if (s->bt) {
    glDeleteFramebuffers(1, &s->bfb);
    glDeleteTextures(1, &s->bt);
    s->bt = s->bfb = 0;
    s->bw = s->bh = 0;
    s->bf = 0;
  }
  s->tid = 0;
}

static void slots_drop_textures(void) {
  for (int i = 0; i < MB_GLASS_SLOTS; i++) slot_drop_tex(&slots[i]);
}
// what the capture now is of (under_now), as a slot keeps it
static float *under_now;
static size_t under_now_cap, under_now_n;
static int32_t under_whole, under_picked;
static uint64_t under_copies;
static float under_dep[4];

#define MB_ADAPTIVE_MAX 16
#define MB_AD_PEAK_W 32
#define MB_AD_TAU 0.070
#define MB_AD_SETTLE_SEC 0.42
#define MB_AD_MATCH_DIST 64.0
#define MB_AD_RB_N 3
// How long a slot's backdrop must have held still before its update is read back to see whether it has settled
// (ad_rb_wanted): a scroll easing out moves it a pixel only every few frames, each of the frames between them still.
#define MB_AD_RB_HOLD_SEC 0.06
#define MB_AD_RB_MIN_DT 0.004

typedef struct {
  int active;
  float cx, cy, hx, hy;
  float bounds[4]; // union of the quads sharing this state, in screen points
  int is_dark;
  int is_inverting;
  int through;
  float tint_a;
  double settle_left;
  double since_change;
  uint64_t since_serial;
  uint64_t settle_serial;
  uint64_t cap_gen;
  int sample_valid;
  float sample_sx, sample_sy, sample_shx, sample_shy;
  uint64_t updated_serial;
  uint64_t seen_serial;
  // (floor_bury: 1 under a floor while easing, its easing paused, eased again once its glass is drawn; 2 taken for
  // glass first seen under a floor, nothing in it yet, made anew once its glass is drawn)
  int buried;
} mb_ad_slot;

typedef struct {
  GLuint pbo;
  GLsync fence;
  uint32_t mask;
  uint64_t serial;
  // (the window whose frame it was read back in, and that window's instance: gl_win_id, gl_win_gen as it was made)
  int wid;
  uint64_t gen;
} gl_ad_rb;

// The window whose frame is held now (a host of several windows in one context: linux_render.c's mb_render_use), and
// its instance (made anew as a window of that id is let go): what a read back is said of. 0 and 0 where there is one.
static int gl_win_id;
static uint64_t gl_win_gen;
// What a read back of another window's frame (or of one let go since) found settled: told to whoever keeps that
// window's state while it is not in place (its slot `slot`, as of frame `serial`), dropped where none is told.
static void (*gl_ad_conv_beside)(int wid, uint64_t gen, int slot, uint64_t serial);

static GLuint ad_tex[2], ad_fb[2], ad_peak_tex, ad_peak_fb;
static int ad_cur;
static gl_ad_rb ad_rb[MB_AD_RB_N];
static int ad_rb_i;
static int ad_rb_cur = -1;
static int ad_rb_prev_copied;
static uint32_t ad_track_mask;
static uint64_t ad_conv_serial[MB_ADAPTIVE_MAX];
static mb_ad_slot ad_slots[MB_ADAPTIVE_MAX];
static double ad_last_time, ad_fixed_dt;
static int ad_settling;
// 1 = update adaptive state, 0 = read-only, -1 = stateless
static int ad_mode = 1;
static double ad_cur_dt = 0.0;
static float gad_box[MB_ADAPTIVE_MAX * 4];
static int gad_n;

static void ad_forget(void) {
  memset(ad_slots, 0, sizeof ad_slots);
  memset(ad_conv_serial, 0, sizeof ad_conv_serial);
  // (its own read backs alone: another window's waiting fence and what it reads are that window's)
  for (int i = 0; i < MB_AD_RB_N; i++)
    if (ad_rb[i].wid == gl_win_id && ad_rb[i].gen == gl_win_gen) ad_rb[i].mask = 0;
  ad_track_mask = 0;
  ad_rb_prev_copied = 0;
  ad_rb_cur = -1;
  ad_last_time = 0.0;
  __atomic_store_n(&ad_settling, 0, __ATOMIC_RELEASE);
  gad_n = 0;
  ad_cur_mask = 0;
}

static void ensure_ad_tex(void) {
  if (!ad_tex[0]) {
    for (int i = 0; i < 2; i++) {
      glGenTextures(1, &ad_tex[i]);
      glBindTexture(GL_TEXTURE_2D, ad_tex[i]);
      glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, MB_ADAPTIVE_MAX, 1);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      glGenFramebuffers(1, &ad_fb[i]);
      gl_bind_fb(GL_FRAMEBUFFER, ad_fb[i]);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ad_tex[i], 0);
    }
    ad_cur = 0;
  }
  if (!ad_rb[0].pbo) {
    for (int i = 0; i < MB_AD_RB_N; i++) {
      glGenBuffers(1, &ad_rb[i].pbo);
      glBindBuffer(GL_PIXEL_PACK_BUFFER, ad_rb[i].pbo);
      glBufferData(GL_PIXEL_PACK_BUFFER, MB_ADAPTIVE_MAX * 4 * 2, NULL, GL_STREAM_READ);
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
  }
}

static void ensure_ad_peak_tex(void) {
  if (!ad_peak_tex) {
    glGenTextures(1, &ad_peak_tex);
    glBindTexture(GL_TEXTURE_2D, ad_peak_tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, MB_AD_PEAK_W, MB_ADAPTIVE_MAX);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &ad_peak_fb);
    gl_bind_fb(GL_FRAMEBUFFER, ad_peak_fb);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ad_peak_tex, 0);
  }
}

// (gles_render_test: the read backs taken that many polls late, as a GPU behind its frames gives them)
static int ad_rb_poll_late;

static void ad_poll_readbacks(void) {
  if (ad_rb_poll_late > 0) {
    ad_rb_poll_late--;
    return;
  }
  for (int i = 0; i < MB_AD_RB_N; i++) {
    if (!ad_rb[i].fence) continue;
    GLenum st = glClientWaitSync(ad_rb[i].fence, 0, 0);
    if (st == GL_ALREADY_SIGNALED || st == GL_CONDITION_SATISFIED) {
      if (ad_rb[i].pbo && ad_rb[i].mask) {
        glBindBuffer(GL_PIXEL_PACK_BUFFER, ad_rb[i].pbo);
        const uint8_t *p = (const uint8_t *)glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, MB_ADAPTIVE_MAX * 4 * 2,
                                                             GL_MAP_READ_BIT);
        if (p) {
          const uint8_t *prev = p;
          const uint8_t *next = p + MB_ADAPTIVE_MAX * 4;
          // (read in the frame of the window in place, this instance of it: its slots'; another window's told to
          // whoever keeps that one's, gl_ad_conv_beside, never said of the slot of the same number here)
          int here = ad_rb[i].wid == gl_win_id && ad_rb[i].gen == gl_win_gen;
          for (int s = 0; s < MB_ADAPTIVE_MAX; s++) {
            if (!(ad_rb[i].mask & (1u << s))) continue;
            int pt = prev[s * 4 + 0] * 256 + prev[s * 4 + 1];
            int nt = next[s * 4 + 0] * 256 + next[s * 4 + 1];
            if (abs(nt - pt) <= 1 && prev[s * 4 + 2] == next[s * 4 + 2]) {
              if (here) {
                if (ad_rb[i].serial > ad_conv_serial[s]) ad_conv_serial[s] = ad_rb[i].serial;
              } else if (gl_ad_conv_beside) {
                gl_ad_conv_beside(ad_rb[i].wid, ad_rb[i].gen, s, ad_rb[i].serial);
              }
            }
          }
          glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
        }
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
      }
      glDeleteSync(ad_rb[i].fence);
      ad_rb[i].fence = NULL;
      ad_rb[i].mask = 0;
    } else if (st == GL_WAIT_FAILED) {
      glDeleteSync(ad_rb[i].fence);
      ad_rb[i].fence = NULL;
      ad_rb[i].mask = 0;
    }
  }
}

static void ad_fill_uniforms(void) {
  if (ad_mode < 0) {
    gad_n = 0;
    return;
  }
  int max_active = 0;
  for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
    if (ad_slots[i].active) {
      gad_box[i * 4 + 0] = ad_slots[i].cx;
      gad_box[i * 4 + 1] = ad_slots[i].cy;
      gad_box[i * 4 + 2] = ad_slots[i].hx;
      gad_box[i * 4 + 3] = ad_slots[i].hy;
      max_active = i + 1;
    } else {
      gad_box[i * 4 + 0] = -1e9f;
      gad_box[i * 4 + 1] = -1e9f;
      gad_box[i * 4 + 2] = -1e9f;
      gad_box[i * 4 + 3] = -1e9f;
    }
  }
  gad_n = max_active;
}

typedef struct {
  int sid, is_new, is_dark, is_inverting, through, track_rb;
  float cx, cy, hx, hy, tint_a;
} gl_ad_pend;

// Whether a slot's update this frame is read back (glReadPixels into a PBO, a fence: ad_poll_readbacks), to see whether
// its state has stopped easing and end its settling early: only once what is behind it has held still
// MB_AD_RB_HOLD_SEC (its settle_left, counted down from MB_AD_SETTLE_SEC as the frame's dt is taken, `settle_left`
// after this frame's), never as it changes nor in the still frames between the moves of a scroll easing out (less than
// a pixel a frame: moved every few frames, each move setting it settling again), never a new slot or one too opaque to
// ease (tint_a 0.88 and past: settled at once), nor a frame that took no time, nor one past which it is settled by
// time anyway (settle_left 0: no update follows it to save).
static int ad_rb_wanted(int is_new, int slot_changed, float tint_a, double settle_left, double dt) {
  if (is_new || slot_changed || tint_a >= 0.88f || !(dt >= MB_AD_RB_MIN_DT)) return 0;
  return settle_left > 0.0 && settle_left <= MB_AD_SETTLE_SEC - MB_AD_RB_HOLD_SEC + 1e-9;
}

// Whether the update of a slot whose backdrop has just changed is read back too: where it eases to is then where it
// was (a spinner turning near it, the capture made again, the same blur under the slot), its settling ends as the
// read back comes, frames later, never waited for. Only a change after at least MB_AD_RB_HOLD_SEC since the slot last
// changed (`since_change`): a backdrop changing every frame or every few (a continuous animation, a scroll) resets
// `since_change` each time, even when a prior readback already ended settling, so its reads only fire once.
static int ad_rb_at_change(int is_new, int slot_changed, float tint_a, double dt, double since_change) {
  if (is_new || !slot_changed || tint_a >= 0.88f || !(dt >= MB_AD_RB_MIN_DT)) return 0;
  return since_change >= MB_AD_RB_HOLD_SEC - 1e-9;
}

// The adaptive states liquid glass of capture f[start]'s asks for (its instances of that capture from start up to
// count; a merged group one, round `gb`'s middle: its bounds, Grab's gb), at most MB_ADAPTIVE_MAX; how many.
typedef struct { float cx, cy, hx, hy; int is_dark; int is_inverting; float tint_a; const float *inst; } gl_ad_item;
static int ad_items_of(const float *f, int32_t start, int32_t count, const float gb[4], gl_ad_item *items) {
  const float *a = f + (size_t)start * MB_INST;
  if ((int)(a[5] + 0.5f) != 6) return 0;
  int merged_liquid = a[23] > 0.0f;
  int ni = 0;
  if (merged_liquid) {
    int is_clear = (a[7] <= 0.1f && a[11] < 0.12f);
    int is_adaptive = a[14] < -0.5f;
    if (is_adaptive && !is_clear && gb) {
      float lum = 0.2126f * a[8] + 0.7152f * a[9] + 0.0722f * a[10];
      items[ni].inst = a;
      items[ni].cx = (gb[0] + gb[2]) * 0.5f;
      items[ni].cy = (gb[1] + gb[3]) * 0.5f;
      items[ni].hx = fmaxf((gb[2] - gb[0]) * 0.5f, 1.0f);
      items[ni].hy = fmaxf((gb[3] - gb[1]) * 0.5f, 1.0f);
      items[ni].is_dark = (a[11] >= 0.05f && lum < 0.35f) ? (a[11] > 0.42f ? 2 : 1) : 0;
      items[ni].is_inverting = (a[6] < 0.0f) ? 1 : 0;
      items[ni].tint_a = fminf(fmaxf(a[11], 0.0f), 1.0f);
      ni++;
    }
  } else {
    float tid = a[20];
    for (int32_t i = start; i < count && ni < MB_ADAPTIVE_MAX; i++) {
      const float *b = f + (size_t)i * MB_INST;
      if (b[20] != tid) continue;
      if ((int)(b[5] + 0.5f) != 6 || b[23] > 0.0f) continue;
      int is_clear = (b[7] <= 0.1f && b[11] < 0.12f);
      int is_adaptive = b[14] < -0.5f;
      if (!is_adaptive || is_clear) continue;
      float lum = 0.2126f * b[8] + 0.7152f * b[9] + 0.0722f * b[10];
      items[ni].inst = b;
      items[ni].cx = b[0] + b[2] * 0.5f;
      items[ni].cy = b[1] + b[3] * 0.5f;
      items[ni].hx = fmaxf(b[2] * 0.5f, 1.0f);
      items[ni].hy = fmaxf(b[3] * 0.5f, 1.0f);
      items[ni].is_dark = (b[11] >= 0.05f && lum < 0.35f) ? (b[11] > 0.42f ? 2 : 1) : 0;
      items[ni].is_inverting = (b[6] < 0.0f) ? 1 : 0;
      items[ni].tint_a = fminf(fmaxf(b[11], 0.0f), 1.0f);
      ni++;
    }
  }
  return ni;
}

// The slot item `it` takes in the frame `serial` (ad_collect_and_match's: one it took already this frame within 2 pt,
// else the nearest of the rest within MB_AD_MATCH_DIST, both of its side of grey); -1: none, a new one made for it.
static int ad_slot_match(const gl_ad_item *it, uint64_t serial) {
  for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
    mb_ad_slot *s = &ad_slots[i];
    if (s->active && s->seen_serial == serial && ((s->is_dark > 0) == (it->is_dark > 0)) &&
        hypotf(it->cx - s->cx, it->cy - s->cy) <= 2.0f)
      return i;
  }
  int sid = -1;
  float best_d = (float)MB_AD_MATCH_DIST + 1e-3f;
  for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
    mb_ad_slot *s = &ad_slots[i];
    if (!s->active || s->seen_serial == serial || ((s->is_dark > 0) != (it->is_dark > 0))) continue;
    float d = hypotf(it->cx - s->cx, it->cy - s->cy);
    if (d <= best_d) { best_d = d; sid = i; }
  }
  return sid;
}

// The vertex shader draws merged liquid over gb and grows a speech tail by 9 pt.
// Rotate the entire quad about its pivot. Keep sampling and matching in local coordinates.
static void ad_include_quad(mb_ad_slot *s, const gl_ad_item *it, uint64_t serial) {
  const float *b = it->inst;
  float x = it->cx, y = it->cy;
  float pad = b[23] <= -2.5f ? 14.0f : (b[23] < -0.5f ? 9.0f : 4.0f);
  float w = it->hx + pad, h = it->hy + pad;
  if (b[32] != 0.0f) {
    float c = cosf(b[32]), sn = sinf(b[32]);
    float dx = x - b[33], dy = y - b[34];
    x = b[33] + c * dx - sn * dy;
    y = b[34] + sn * dx + c * dy;
    float rw = fabsf(c) * w + fabsf(sn) * h;
    h = fabsf(sn) * w + fabsf(c) * h;
    w = rw;
  }
  float *q = s->bounds;
  if (s->seen_serial != serial) {
    q[0] = x - w; q[1] = y - h; q[2] = x + w; q[3] = y + h;
  } else {
    q[0] = fminf(q[0], x - w); q[1] = fminf(q[1], y - h);
    q[2] = fmaxf(q[2], x + w); q[3] = fmaxf(q[3], y + h);
  }
}

static int ad_collect_and_match(const float *f, int32_t start, int32_t end, int32_t count, const Grab *m,
                                int backdrop_changed, uint64_t cap_gen, double dt, uint64_t serial,
                                gl_ad_pend out[MB_ADAPTIVE_MAX]) {
  (void)end;
  if (ad_mode <= 0 || dt < 0.0) return 0;
  gl_ad_item items[MB_ADAPTIVE_MAX];
  int ni = ad_items_of(f, start, count, m ? m->gb : NULL, items);
  int cur_through = (m && m->through) ? 1 : 0;
  int n_upd = 0;
  for (int k = 0; k < ni; k++) {
    int sid = -1, is_new = 0, mode_changed = 0;
    for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
      mb_ad_slot *s = &ad_slots[i];
      if (s->active && s->seen_serial == serial && ((s->is_dark > 0) == (items[k].is_dark > 0)) &&
          hypotf(items[k].cx - s->cx, items[k].cy - s->cy) <= 2.0f) {
        sid = i;
        if (s->is_dark != items[k].is_dark || s->is_inverting != items[k].is_inverting ||
            fabsf(s->tint_a - items[k].tint_a) > 0.002f || s->through != cur_through) {
          s->is_dark = items[k].is_dark;
          s->is_inverting = items[k].is_inverting;
          s->tint_a = items[k].tint_a;
          s->through = cur_through;
          mode_changed = 1;
        }
        break;
      }
    }
    if (sid < 0) {
      float best_d = (float)MB_AD_MATCH_DIST + 1e-3f;
      for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
        mb_ad_slot *s = &ad_slots[i];
        if (!s->active || s->seen_serial == serial || ((s->is_dark > 0) != (items[k].is_dark > 0))) continue;
        float d = hypotf(items[k].cx - s->cx, items[k].cy - s->cy);
        if (d <= best_d) { best_d = d; sid = i; }
      }
      if (sid < 0) {
        for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
          if (!ad_slots[i].active) { sid = i; break; }
        }
        if (sid < 0) {
          uint64_t oldest = UINT64_MAX;
          for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
            if (ad_slots[i].seen_serial != serial && ad_slots[i].seen_serial < oldest) {
              oldest = ad_slots[i].seen_serial;
              sid = i;
            }
          }
          if (sid < 0) sid = 0;
        }
        is_new = 1;
        memset(&ad_slots[sid], 0, sizeof ad_slots[sid]);
        ad_slots[sid].active = 1;
        ad_slots[sid].is_dark = items[k].is_dark;
        ad_slots[sid].is_inverting = items[k].is_inverting;
        ad_slots[sid].through = cur_through;
        ad_slots[sid].tint_a = items[k].tint_a;
      } else if (ad_slots[sid].is_dark != items[k].is_dark ||
                 ad_slots[sid].is_inverting != items[k].is_inverting ||
                 fabsf(ad_slots[sid].tint_a - items[k].tint_a) > 0.002f ||
                 ad_slots[sid].through != cur_through) {
        ad_slots[sid].is_dark = items[k].is_dark;
        ad_slots[sid].is_inverting = items[k].is_inverting;
        ad_slots[sid].through = cur_through;
        ad_slots[sid].tint_a = items[k].tint_a;
        mode_changed = 1;
      }
      ad_slots[sid].cx = items[k].cx;
      ad_slots[sid].cy = items[k].cy;
      ad_slots[sid].hx = items[k].hx;
      ad_slots[sid].hy = items[k].hy;
    }
    ad_include_quad(&ad_slots[sid], &items[k], serial);
    ad_slots[sid].seen_serial = serial;
    // (a slot kept for glass first seen under a floor (floor_bury, buried 2): nothing eased into it yet, made anew)
    if (!is_new && ad_slots[sid].buried == 2) {
      is_new = 1;
      ad_slots[sid].buried = 0;
    }
    mb_ad_slot *s = &ad_slots[sid];
    if (is_new) {
      s->since_change = MB_AD_RB_HOLD_SEC;
      s->since_serial = serial;
    } else if (s->since_serial != serial) {
      if (dt > 0.0) s->since_change = fmin(s->since_change + dt, 1.0);
      s->since_serial = serial;
    }
    if (!is_new && !mode_changed && s->updated_serial == serial) continue;
    int cap_changed = !is_new && cap_gen && s->cap_gen && s->cap_gen != cap_gen;
    if (cap_gen) s->cap_gen = cap_gen;
    // A shifted hit can keep showing the same blur even at rest. Compare the slot's box in capture
    // pixels (grab_map_uvc), also when it returns to an unshifted hit on the same capture.
    int sample_changed = 0;
    if (m) {
      float sc = (float)cur_scale;
      float px0 = m->src_on ? (float)m->src_px0 + m->src_dx : (float)m->px0;
      float pb0 = m->src_on ? (float)m->src_pb0 + m->src_db : (float)m->pb0;
      float sx = s->cx * sc - px0, sy = ((float)m->top - s->cy * sc) - pb0;
      float shx = s->hx * sc, shy = s->hy * sc;
      sample_changed = !is_new &&
                       (!s->sample_valid || fabsf(sx - s->sample_sx) > 0.01f || fabsf(sy - s->sample_sy) > 0.01f ||
                        fabsf(shx - s->sample_shx) > 0.01f || fabsf(shy - s->sample_shy) > 0.01f);
      s->sample_valid = 1;
      s->sample_sx = sx; s->sample_sy = sy; s->sample_shx = shx; s->sample_shy = shy;
    }
    // (its easing paused under a floor: eased on from where it stopped, as though what is behind it changed)
    int slot_changed = backdrop_changed || mode_changed || cap_changed || sample_changed || s->buried;
    s->buried = 0;
    double since = s->since_change;
    if (!is_new && slot_changed) s->since_change = 0.0;
    if (!is_new && !slot_changed && s->settle_left > 0.0 && ad_conv_serial[sid] >= s->settle_serial) {
      s->settle_left = 0.0;
    }
    int need = is_new || slot_changed || s->settle_left > 0.0;
    if (need) {
      if (is_new || s->tint_a >= 0.88f) {
        s->settle_left = 0.0;
        s->settle_serial = serial;
      } else if (slot_changed) {
        s->settle_left = MB_AD_SETTLE_SEC;
        s->settle_serial = serial;
      } else {
        s->settle_left -= dt;
        if (s->settle_left <= 0.0) s->settle_left = 0.0;
      }
      int track_rb = ad_rb_wanted(is_new, slot_changed, s->tint_a, s->settle_left, dt) ||
                     ad_rb_at_change(is_new, slot_changed, s->tint_a, dt, since);
      s->updated_serial = serial;
      out[n_upd++] = (gl_ad_pend){sid, is_new, s->is_dark, s->is_inverting, s->through, track_rb, s->cx, s->cy, s->hx, s->hy, s->tint_a};
    }
  }
  return n_upd;
}

static int ad_advance_cur_mask(const float *f, int32_t start, int32_t end, const float gb[4], uint64_t serial,
                               int reset) {
  uint32_t mask = reset ? 0u : ad_cur_mask;
  if (ad_mode >= 0 && start < end) {
    const float *a = f + (size_t)start * MB_INST;
    if ((int)(a[5] + 0.5f) == 6) {
      int merged_liquid = a[23] > 0.0f;
      int32_t lim = merged_liquid ? (start + 1) : end;
      for (int32_t i = start; i < lim; i++) {
        const float *b = f + (size_t)i * MB_INST;
        if ((int)(b[5] + 0.5f) != 6) continue;
        if (!merged_liquid && b[23] > 0.0f) continue;
        int is_clear = (b[7] <= 0.1f && b[11] < 0.12f);
        if (b[14] >= -0.5f || is_clear) continue;
        float lum = 0.2126f * b[8] + 0.7152f * b[9] + 0.0722f * b[10];
        int is_dark = (b[11] >= 0.05f && lum < 0.35f) ? (b[11] > 0.42f ? 2 : 1) : 0;
        float cx = merged_liquid ? (gb[0] + gb[2]) * 0.5f : (b[0] + b[2] * 0.5f);
        float cy = merged_liquid ? (gb[1] + gb[3]) * 0.5f : (b[1] + b[3] * 0.5f);
        int sid = -1;
        for (int s = 0; s < MB_ADAPTIVE_MAX; s++) {
          if (ad_slots[s].active && (ad_mode == 0 || ad_slots[s].seen_serial == serial) &&
              ((ad_slots[s].is_dark > 0) == (is_dark > 0)) &&
              hypotf(cx - ad_slots[s].cx, cy - ad_slots[s].cy) <= 2.0f) {
            sid = s;
            break;
          }
        }
        if (sid >= 0) {
          for (int p = 0; p < MB_ADAPTIVE_MAX; p++) {
            if ((mask & (1u << p)) && ad_slots[p].active &&
                hypotf(cx - ad_slots[p].cx, cy - ad_slots[p].cy) <= 2.0f) {
              mask &= ~(1u << p);
            }
          }
          mask |= (1u << sid);
        }
      }
    }
  }
  if (mask != ad_cur_mask) {
    ad_cur_mask = mask;
    return 1;
  }
  return 0;
}

typedef struct {
  gl_ad_pend p;
  GLuint bt;
  float map[4];
  float uvc[4];
} gl_ad_batch;

static void ad_run_updates_batch(const gl_ad_batch *items, int n_upd, double dt) {
  if (n_upd <= 0) return;
  ensure_ad_prog();
  if (!ad_prog) return;
  ensure_ad_tex();
  int cur = ad_cur, nxt = 1 - cur;
  uint32_t batch_mask = 0;
  int has_dark = 0;
  for (int i = 0; i < n_upd; i++) {
    if (items[i].p.track_rb) batch_mask |= (1u << items[i].p.sid);
    if (items[i].bt && items[i].p.is_dark > 0) has_dark = 1;
  }
  glDisable(GL_BLEND);
  glDisable(GL_SCISSOR_TEST);
  if (has_dark) {
    ensure_ad_peak_prog();
    if (ad_peak_prog) {
      ensure_ad_peak_tex();
      glActiveTexture(GL_TEXTURE2);
      glBindTexture(GL_TEXTURE_2D, stand_tex);
      gl_bind_fb(GL_FRAMEBUFFER, ad_peak_fb);
      glViewport(0, 0, MB_AD_PEAK_W, MB_ADAPTIVE_MAX);
      glEnable(GL_SCISSOR_TEST);
      gl_use(ad_peak_prog);
      prog_now = ad_peak_prog;
      prog_cur = NULL;
      glActiveTexture(GL_TEXTURE0);
      glUniform1i(adpu_bd, 0);
      glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
      for (int i = 0; i < n_upd; i++) {
        if (!items[i].bt || items[i].p.is_dark <= 0) continue;
        glBindTexture(GL_TEXTURE_2D, items[i].bt);
        glUniform4fv(adpu_map, 1, items[i].map);
        glUniform4fv(adpu_uvc, 1, items[i].uvc);
        glUniform4f(adpu_box, items[i].p.cx, items[i].p.cy, items[i].p.hx, items[i].p.hy);
        glScissor(0, items[i].p.sid, MB_AD_PEAK_W, 1);
        // (the slot's row cleared before it is drawn whole: the pass begins with a clear, not a load of what it held;
        // the other slots' rows, still read, kept)
        glClear(GL_COLOR_BUFFER_BIT);
        glDrawArrays(GL_TRIANGLES, 0, 3);
      }
      glDisable(GL_SCISSOR_TEST);
    }
  }
  if (batch_mask && !ad_rb_prev_copied) {
    int slot = -1;
    for (int k = 0; k < MB_AD_RB_N; k++) {
      int idx = (ad_rb_i + k) % MB_AD_RB_N;
      if (!ad_rb[idx].fence && ad_rb[idx].pbo) { slot = idx; break; }
    }
    if (slot >= 0) {
      gl_bind_fb(GL_READ_FRAMEBUFFER, ad_fb[cur]);
      glPixelStorei(GL_PACK_ALIGNMENT, 1);
      glBindBuffer(GL_PIXEL_PACK_BUFFER, ad_rb[slot].pbo);
      glReadPixels(0, 0, MB_ADAPTIVE_MAX, 1, GL_RGBA, GL_UNSIGNED_BYTE, (void *)0);
      glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
      ad_rb_cur = slot;
      ad_rb_prev_copied = 1;
    }
  }
  ad_track_mask |= batch_mask;
  gl_bind_fb(GL_READ_FRAMEBUFFER, ad_fb[cur]);
  gl_bind_fb(GL_DRAW_FRAMEBUFFER, ad_fb[nxt]);
  // Never discarded first (glInvalidateFramebuffer), whole though the copy is: the slots this pass does not draw keep
  // their state by the copy alone, and a tiler that copies outside the pass after it begins that pass, drawn a slot at
  // a time under the scissor, without loading what was discarded, so they read what its tiles last held (a light page:
  // light ink on light glass, a frame at a time). 16 texels: no load worth saving.
  glBlitFramebuffer(0, 0, MB_ADAPTIVE_MAX, 1, 0, 0, MB_ADAPTIVE_MAX, 1, GL_COLOR_BUFFER_BIT, GL_NEAREST);
  gl_bind_fb(GL_FRAMEBUFFER, ad_fb[nxt]);
  glViewport(0, 0, MB_ADAPTIVE_MAX, 1);
  glEnable(GL_SCISSOR_TEST);
  gl_use(ad_prog);
  prog_now = ad_prog;
  prog_cur = NULL;
  glActiveTexture(GL_TEXTURE1);
  glBindTexture(GL_TEXTURE_2D, ad_tex[cur]);
  glUniform1i(adu_prev, 1);
  glActiveTexture(GL_TEXTURE2);
  glBindTexture(GL_TEXTURE_2D, (has_dark && ad_peak_prog && ad_peak_tex) ? ad_peak_tex : stand_tex);
  glUniform1i(adu_peak, 2);
  glActiveTexture(GL_TEXTURE0);
  glUniform1i(adu_bd, 0);
  for (int i = 0; i < n_upd; i++) {
    if (!items[i].bt) continue;
    glBindTexture(GL_TEXTURE_2D, items[i].bt);
    glUniform4fv(adu_map, 1, items[i].map);
    glUniform4fv(adu_uvc, 1, items[i].uvc);
    glScissor(items[i].p.sid, 0, 1, 1);
    glUniform4f(adu_box, items[i].p.cx, items[i].p.cy, items[i].p.hx, items[i].p.hy);
    glUniform4f(adu_param, (items[i].p.is_dark > 0) ? ((float)items[i].p.is_dark + items[i].p.tint_a) : -items[i].p.tint_a, (float)items[i].p.is_new + (items[i].p.through ? 2.0f : 0.0f) + (items[i].p.is_inverting ? 4.0f : 0.0f), (float)dt, (float)items[i].p.sid);
    glDrawArrays(GL_TRIANGLES, 0, 3);
  }
  glActiveTexture(GL_TEXTURE2);
  glBindTexture(GL_TEXTURE_2D, stand_tex);
  glActiveTexture(GL_TEXTURE0);
  ad_cur = nxt;
}

static void ad_rb_finish(uint64_t serial) {
  if (ad_rb_prev_copied && ad_rb_cur >= 0 && ad_track_mask && ad_fb[ad_cur] && ad_rb[ad_rb_cur].pbo) {
    gl_bind_fb(GL_READ_FRAMEBUFFER, ad_fb[ad_cur]);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, ad_rb[ad_rb_cur].pbo);
    glReadPixels(0, 0, MB_ADAPTIVE_MAX, 1, GL_RGBA, GL_UNSIGNED_BYTE, (void *)(uintptr_t)(MB_ADAPTIVE_MAX * 4));
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    ad_rb[ad_rb_cur].fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    ad_rb[ad_rb_cur].mask = ad_track_mask;
    ad_rb[ad_rb_cur].serial = serial;
    ad_rb[ad_rb_cur].wid = gl_win_id;
    ad_rb[ad_rb_cur].gen = gl_win_gen;
    ad_rb_i = (ad_rb_cur + 1) % MB_AD_RB_N;
    gl_bind_fb(GL_READ_FRAMEBUFFER, target_fb);
  }
  ad_rb_prev_copied = 0;
  ad_track_mask = 0;
  ad_rb_cur = -1;
}

static void ad_run_updates(const gl_ad_pend *pend, int n_upd, double dt) {
  if (n_upd <= 0 || !bd_tex) return;
  ensure_ad_prog();
  if (!ad_prog) return;
  gl_ad_batch items[MB_ADAPTIVE_MAX];
  int m = n_upd > MB_ADAPTIVE_MAX ? MB_ADAPTIVE_MAX : n_upd;
  for (int i = 0; i < m; i++) {
    items[i].p = pend[i];
    items[i].bt = bd_tex;
    memcpy(items[i].map, gmap, sizeof items[i].map);
    memcpy(items[i].uvc, guvc, sizeof items[i].uvc);
  }
  ad_run_updates_batch(items, m, dt);
}

static double ad_next_dt(void) {
  if (ad_fixed_dt > 0.0) return ad_fixed_dt;
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  double now = (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
  double dt = ad_last_time > 0.0 ? (now - ad_last_time) : (1.0 / 60.0);
  ad_last_time = now;
  if (dt < 0.0) dt = 0.0;
  if (dt > 0.1) dt = 0.1;
  return dt;
}

// (the read backs come since: a slot whose state was read back not moving since its settling began settled now, and
// whether any still settles said again, before the frame's damage asks it)
static void ad_settle_read(void) {
  if (!__atomic_load_n(&ad_settling, __ATOMIC_ACQUIRE)) return;
  int settling = 0;
  for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
    mb_ad_slot *s = &ad_slots[i];
    if (!s->active || s->settle_left <= 0.0) continue;
    if (ad_conv_serial[i] >= s->settle_serial) s->settle_left = 0.0;
    else settling = 1;
  }
  if (!settling) __atomic_store_n(&ad_settling, 0, __ATOMIC_RELEASE);
}

static void ad_finalize_frame(int whole_frame, uint64_t serial) {
  int settling = 0;
  for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
    mb_ad_slot *s = &ad_slots[i];
    if (!s->active) continue;
    if (whole_frame && s->seen_serial != serial) {
      s->active = 0;
      s->settle_left = 0.0;
      continue;
    }
    if (s->settle_left > 0.0 && ad_conv_serial[i] >= s->settle_serial) s->settle_left = 0.0;
    if (s->settle_left > 0.0) settling = 1;
  }
  __atomic_store_n(&ad_settling, settling, __ATOMIC_RELEASE);
}

static void gl_set_fixed_dt(double dt) { ad_fixed_dt = dt > 0.0 ? dt : 0.0; }
static void veil_forget(void);
static void gl_adaptive_reset(void) {
  ad_forget();
  veil_forget();
}
static int veil_settling_now(void);
static int gl_adaptive_settling(void) {
  return __atomic_load_n(&ad_settling, __ATOMIC_ACQUIRE) || veil_settling_now();
}
// Poll pending adaptive readback fences on the GL thread without drawing or swapping.
// Returns 1 if any adaptive or veil slot still needs settling after polling, 0 if all settled.
static int gl_poll_adaptive_settling(void) {
  ad_poll_readbacks();
  ad_settle_read();
  return gl_adaptive_settling();
}

// ---- bare adaptive words' state over time (packages/ui glass.pion bare_text_who): a slot each, its texel in veil_tex
// (VEIL_FS), which side of grey their one ink is on eased (tau 90 ms) as what is behind them changes, not flipped
#define MB_VEIL_MAX 32
#define MB_VEIL_TAU 0.09
#define MB_VEIL_SETTLE_SEC 0.5

typedef struct {
  float who;
  int is_new;
  uint64_t seen_serial, updated_serial;
  double settle_left;
  float cx, cy, hx, hy;
  uint64_t cap_gen;
  int sample_valid;
  float sample_u, sample_v, sample_uh, sample_vh, sample_uvc[4];
  // (under a floor while easing, its easing paused (floor_bury): eased again once it is next updated)
  int buried;
} mb_veil_slot;

static mb_veil_slot veil_slots[MB_VEIL_MAX];
static int veil_settling;
// (how many slots' states were eased by a pass of VEIL_FS, all told: what the tests see of it)
static int veil_updates;

static void veil_forget(void) {
  memset(veil_slots, 0, sizeof veil_slots);
  __atomic_store_n(&veil_settling, 0, __ATOMIC_RELEASE);
}

// What a window keeps of its glass's state over time while another window's frame is held (a host of several windows
// in one context: linux_render.c's RenderWin): which of its adaptive slots a read back found settled, and its bare
// words' state (its textures, which of them is now, its slots, whether any still eases). None of it one window's for
// another's slot of the same number.
typedef struct {
  uint64_t ad_conv_serial[MB_ADAPTIVE_MAX];
  GLuint veil_tex[2], veil_fb[2];
  int veil_cur;
  mb_veil_slot veil_slots[MB_VEIL_MAX];
  int veil_settling;
} gl_win_glass;

static void gl_win_glass_take(gl_win_glass *w) {
  memcpy(w->ad_conv_serial, ad_conv_serial, sizeof ad_conv_serial);
  memcpy(w->veil_tex, veil_tex, sizeof veil_tex);
  memcpy(w->veil_fb, veil_fb, sizeof veil_fb);
  w->veil_cur = veil_cur;
  memcpy(w->veil_slots, veil_slots, sizeof veil_slots);
  w->veil_settling = __atomic_load_n(&veil_settling, __ATOMIC_ACQUIRE);
}

static void gl_win_glass_put(const gl_win_glass *w) {
  memcpy(ad_conv_serial, w->ad_conv_serial, sizeof ad_conv_serial);
  memcpy(veil_tex, w->veil_tex, sizeof veil_tex);
  memcpy(veil_fb, w->veil_fb, sizeof veil_fb);
  veil_cur = w->veil_cur;
  memcpy(veil_slots, w->veil_slots, sizeof veil_slots);
  __atomic_store_n(&veil_settling, w->veil_settling, __ATOMIC_RELEASE);
}

// The bare words' textures of the window in place given back (the context current), as that window is let go.
static void gl_win_glass_free_here(void) {
  for (int i = 0; i < 2; i++) {
    if (veil_fb[i]) glDeleteFramebuffers(1, &veil_fb[i]);
    if (veil_tex[i]) glDeleteTextures(1, &veil_tex[i]);
    veil_fb[i] = veil_tex[i] = 0;
  }
  veil_cur = 0;
}

static void ensure_veil_tex(void) {
  if (veil_tex[0]) return;
  for (int i = 0; i < 2; i++) {
    glGenTextures(1, &veil_tex[i]);
    glBindTexture(GL_TEXTURE_2D, veil_tex[i]);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, MB_VEIL_MAX, 1);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glGenFramebuffers(1, &veil_fb[i]);
    gl_bind_fb(GL_FRAMEBUFFER, veil_fb[i]);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, veil_tex[i], 0);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
  }
  veil_cur = 0;
  gl_bind_fb(GL_FRAMEBUFFER, target_fb);
}

// (each bare word's whose (slot 6, above 0) given its slot in its place, -(slot + 1), the slots they no longer take let
// go; a slot new cleared, no state till its pass, VEIL_FS)
static void veil_assign(float *f, int32_t count, uint64_t serial) {
  if (ad_mode < 0) return;
  // (read only: each its slot where it has one, as the frame on screen drew it, none made, none marked seen)
  if (ad_mode == 0) {
    for (int32_t i = 0; i < count; i++) {
      float *a = f + (size_t)i * MB_INST;
      int kind = (int)(a[5] + 0.5f);
      if ((kind != 2 && kind != 7) || a[23] >= 0.0f || a[6] <= 0.0f) continue;
      for (int k = 0; k < MB_VEIL_MAX; k++)
        if (veil_slots[k].who == a[6]) {
          a[6] = -(float)(k + 1);
          break;
        }
    }
    return;
  }
  int any = 0;
  for (int32_t i = 0; i < count; i++) {
    float *a = f + (size_t)i * MB_INST;
    int kind = (int)(a[5] + 0.5f);
    if ((kind != 2 && kind != 7) || a[23] >= 0.0f || a[6] == 0.0f) continue;
    if (a[6] < 0.0f) {
      int sl = (int)(-a[6] + 0.5f) - 1;
      if (sl >= 0 && sl < MB_VEIL_MAX) veil_slots[sl].seen_serial = serial;
      continue;
    }
    any = 1;
    float who = a[6];
    int sl = -1;
    for (int k = 0; k < MB_VEIL_MAX; k++)
      if (veil_slots[k].who == who) { sl = k; break; }
    if (sl < 0) {
      uint64_t oldest = UINT64_MAX;
      for (int k = 0; k < MB_VEIL_MAX; k++) {
        if (veil_slots[k].who == 0.0f) { sl = k; break; }
        if (veil_slots[k].seen_serial != serial && veil_slots[k].seen_serial < oldest) {
          oldest = veil_slots[k].seen_serial;
          sl = k;
        }
      }
      if (sl < 0) continue;
      memset(&veil_slots[sl], 0, sizeof veil_slots[sl]);
      veil_slots[sl].who = who;
      veil_slots[sl].is_new = 1;
    }
    veil_slots[sl].seen_serial = serial;
    a[6] = -(float)(sl + 1);
  }
  if (any) ensure_veil_tex();
}

// The state of the bare words after the glass run [start, end) (till the next glass), seen through its capture (bt, as
// map and uvc place it), eased by dt: once a frame each, and their frames asked for while what is behind them moved
// lately (backdrop_changed) or they are new. 1 when a pass ran (the main programs' state to be set again).
static int veil_run_updates(const float *f, int32_t start, int32_t end, int32_t count, GLuint bt, const float map[4],
                            const float uvc[4], int backdrop_changed, uint64_t cap_gen, double dt,
                            uint64_t serial, const int *donor_of) {
  if (ad_mode <= 0 || !bt || !veil_tex[0]) return 0;
  float tid = f[(size_t)start * MB_INST + 20];
  int ran = 0, past = 0;
  for (int32_t i = end; i < count; i++) {
    const float *b = f + (size_t)i * MB_INST;
    int bk = (int)(b[5] + 0.5f);
    if ((bk == 5 || bk == 6) && b[20] < 0.0f && b[20] != tid) {
      // (past the next glass: only the words this capture serves as their donor, compute_donor_plan)
      if (!donor_of) break;
      past = 1;
      continue;
    }
    if (bk != 7 || b[23] >= 0.0f || b[6] >= 0.0f) continue;
    // (words a donor serves eased through its capture, as they are inked: not through the glass they follow, whose
    // capture leaves them out, grab_of_with_donors)
    int served = donor_of ? donor_of[i] : 0;
    if (past ? served != (int)tid : served < 0) continue;
    int sl = (int)(-b[6] + 0.5f) - 1;
    if (sl < 0 || sl >= MB_VEIL_MAX) continue;
    mb_veil_slot *v = &veil_slots[sl];
    if (v->updated_serial == serial) continue;
    if (!ran) {
      ensure_veil_prog();
      if (!veil_prog) return 0;
      glDisable(GL_BLEND);
      glDisable(GL_SCISSOR_TEST);
      gl_bind_fb(GL_READ_FRAMEBUFFER, veil_fb[veil_cur]);
      gl_bind_fb(GL_DRAW_FRAMEBUFFER, veil_fb[1 - veil_cur]);
      // (never discarded first: the words this pass does not draw keep their state by the copy alone, as
      // ad_run_updates_batch's slots)
      glBlitFramebuffer(0, 0, MB_VEIL_MAX, 1, 0, 0, MB_VEIL_MAX, 1, GL_COLOR_BUFFER_BIT, GL_NEAREST);
      gl_bind_fb(GL_FRAMEBUFFER, veil_fb[1 - veil_cur]);
      glViewport(0, 0, MB_VEIL_MAX, 1);
      glEnable(GL_SCISSOR_TEST);
      gl_use(veil_prog);
      prog_now = veil_prog;
      prog_cur = NULL;
      // (the state now drawn into off unit 6, where the main programs take it: a feedback loop to a strict driver)
      glActiveTexture(GL_TEXTURE6);
      glBindTexture(GL_TEXTURE_2D, stand_tex);
      glActiveTexture(GL_TEXTURE1);
      glBindTexture(GL_TEXTURE_2D, veil_tex[veil_cur]);
      glUniform1i(vlu_prev, 1);
      glActiveTexture(GL_TEXTURE0);
      glBindTexture(GL_TEXTURE_2D, bt);
      glUniform1i(vlu_bd, 0);
      glUniform4fv(vlu_map, 1, map);
      glUniform4fv(vlu_uvc, 1, uvc);
      ran = 1;
    }
    float cx, cy, hx, hy;
    mb_bare_text_boxf(b, &cx, &cy, &hx, &hy);
    glScissor(sl, 0, 1, 1);
    glUniform4f(vlu_box, cx, cy, hx, hy);
    glUniform4f(vlu_ink, b[8], b[9], b[10], 1.0f);
    glUniform4f(vlu_param, v->is_new ? 1.0f : 0.0f, (float)dt, (float)sl, (float)MB_VEIL_TAU);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    veil_updates++;
    // Words can move independently of their donor. Track the UV box and the clamp used by VEIL_FS.
    float su = cx * map[0] + map[2], sv = cy * map[1] + map[3];
    float suh = hx * fabsf(map[0]), svh = hy * fabsf(map[1]);
    int cap_changed = !v->is_new && cap_gen && v->cap_gen && v->cap_gen != cap_gen;
    int sample_changed = 0;
    if (!v->is_new) {
      sample_changed = !v->sample_valid || fabsf(su - v->sample_u) > 1e-5f || fabsf(sv - v->sample_v) > 1e-5f ||
                       fabsf(suh - v->sample_uh) > 1e-5f || fabsf(svh - v->sample_vh) > 1e-5f;
      for (int j = 0; j < 4; j++)
        if (fabsf(uvc[j] - v->sample_uvc[j]) > 1e-5f) sample_changed = 1;
    }
    if (cap_gen) v->cap_gen = cap_gen;
    v->sample_valid = 1;
    v->sample_u = su; v->sample_v = sv; v->sample_uh = suh; v->sample_vh = svh;
    memcpy(v->sample_uvc, uvc, sizeof v->sample_uvc);
    if (v->is_new) v->settle_left = 0.0;
    else if (backdrop_changed || cap_changed || sample_changed || v->buried) v->settle_left = MB_VEIL_SETTLE_SEC;
    else v->settle_left = v->settle_left > dt ? v->settle_left - dt : 0.0;
    v->is_new = 0;
    v->buried = 0;
    v->updated_serial = serial;
    v->cx = cx; v->cy = cy; v->hx = hx; v->hy = hy;
  }
  if (ran) veil_cur = 1 - veil_cur;
  return ran;
}

static int veil_settling_now(void) { return __atomic_load_n(&veil_settling, __ATOMIC_ACQUIRE); }

// (the slots of a whole frame no bare words took let go; whether any eases on, its frames asked for: gl_adaptive_step)
static void veil_finalize_frame(int whole_frame, uint64_t serial) {
  int settling = 0;
  for (int k = 0; k < MB_VEIL_MAX; k++) {
    mb_veil_slot *v = &veil_slots[k];
    if (v->who == 0.0f) continue;
    if (whole_frame && v->seen_serial != serial) {
      memset(v, 0, sizeof *v);
      continue;
    }
    if (v->settle_left > 0.0) settling = 1;
  }
  __atomic_store_n(&veil_settling, settling, __ATOMIC_RELEASE);
}

static void slots_invalidate(void) {
  for (int i = 0; i < MB_GLASS_SLOTS; i++) slots[i].valid = 0;
  kept_ok = 0;
}

static int slot_uses_tid(const glass_slot *s, int32_t target_tid) {
  if (!s->valid || !s->under || s->picked <= 0) return 0;
  float target = (float)target_tid;
  for (int32_t p = 0; p < s->picked; p++) {
    if (s->under[(size_t)p * MB_INST + 20] == target) return 1;
  }
  return 0;
}

static void slots_invalidate_layer(int32_t layer_id) {
  int32_t target_tid = MB_LAYER_TEX + layer_id;
  int any = 0;
  for (int i = 0; i < MB_GLASS_SLOTS; i++) {
    if (slot_uses_tid(&slots[i], target_tid)) {
      slots[i].valid = 0;
      any = 1;
    }
  }
  if (any) kept_ok = 0;
}

static void glass_forget(void) {
  slots_invalidate();
  ad_forget();
  veil_forget();
}

// a new context has none of the old textures
static void glass_lost(void) {
  level_failed = 0;
  memset(lv, 0, sizeof lv);
  lv_w = lv_h = 0;
  memset(lens_lv, 0, sizeof lens_lv);
  lens_w = lens_h = 0;
  lv_shrink_frames = lv_win_max_w = lv_win_max_h = 0;
  lv_frame_max_w = lv_frame_max_h = 0;
  for (int i = 0; i < MB_GLASS_SLOTS; i++) {
    glass_slot *s = &slots[i];
    s->bt = s->bfb = 0;
    s->bw = s->bh = 0;
    s->bf = 0;
  }
  ad_tex[0] = ad_tex[1] = 0;
  ad_fb[0] = ad_fb[1] = 0;
  ad_peak_tex = ad_peak_fb = 0;
  ad_cur = 0;
  veil_tex[0] = veil_tex[1] = 0;
  veil_fb[0] = veil_fb[1] = 0;
  veil_cur = 0;
  memset(ad_rb, 0, sizeof ad_rb);
  ad_rb_i = 0;
  ad_rb_cur = -1;
  glass_forget();
}

static void shrink_levels(int w, int h) {
  if (level_failed) return;
  levels_rebuilt++;
  if (!rebuild_levels(lv, 5, &lv_w, &lv_h, w, h, GL_RGB10_A2)) return;
  for (int i = 0; i < MB_GLASS_SLOTS; i++) {
    glass_slot *s = &slots[i];
    if (!s->bt) continue;
    int sk = grab_slot_k(&s->grab);
    int max_sw = (lv_w + (1 << sk) - 1) >> sk;
    int max_sh = (lv_h + (1 << sk) - 1) >> sk;
    if (!s->valid || s->bw > max_sw || s->bh > max_sh) {
      slot_drop_tex(s);
      s->valid = 0;
    }
  }
}

// The glass's own textures given back, in the context they were made in (current): the levels, the slots' copies and
// what each slot was of. The next capture makes what it needs again at its size (ensure_levels, slot_blur), its blur
// the same to the byte (a blur is of what is drawn under it, not of what was kept).
static void under_scratch_free(void);
static void glass_free(void) {
  drop_levels(lv, 5);
  drop_levels(lens_lv, 4);
  for (int i = 0; i < MB_GLASS_SLOTS; i++) {
    glass_slot *s = &slots[i];
    if (s->bt) {
      glDeleteFramebuffers(1, &s->bfb);
      glDeleteTextures(1, &s->bt);
    }
    free(s->under);
    s->under = NULL;
    s->under_cap = s->under_n = 0;
  }
  under_scratch_free();
  for (int i = 0; i < 2; i++) {
    if (ad_fb[i]) glDeleteFramebuffers(1, &ad_fb[i]);
    if (ad_tex[i]) glDeleteTextures(1, &ad_tex[i]);
  }
  if (ad_peak_fb) glDeleteFramebuffers(1, &ad_peak_fb);
  if (ad_peak_tex) glDeleteTextures(1, &ad_peak_tex);
  for (int i = 0; i < 2; i++) {
    if (veil_fb[i]) glDeleteFramebuffers(1, &veil_fb[i]);
    if (veil_tex[i]) glDeleteTextures(1, &veil_tex[i]);
  }
  for (int i = 0; i < MB_AD_RB_N; i++) {
    if (ad_rb[i].fence) glDeleteSync(ad_rb[i].fence);
    if (ad_rb[i].pbo) glDeleteBuffers(1, &ad_rb[i].pbo);
  }
  bd_tex = 0;
  glass_lost();
}

// Glass's textures (its levels as big as the largest capture yet, a copy a slot) are given back once this many frames
// in a row drew no glass (a sheet closed, the composer gone): held on, they are tens of MB at a screen's size.
#define MB_GLASS_IDLE 180
static int glass_idle_frames;
static int glass_drawn;  // the frame drawing now reached glass (draw_into)

static void glass_idle_tick(void) {
  if (glass_drawn) {
    glass_idle_frames = 0;
    if (lv_w > 0 && lv_h > 0 && lv_frame_max_w > 0 && lv_frame_max_h > 0) {
      if (lv_frame_max_w > lv_win_max_w) lv_win_max_w = lv_frame_max_w;
      if (lv_frame_max_h > lv_win_max_h) lv_win_max_h = lv_frame_max_h;
      if (++lv_shrink_frames >= MB_GLASS_IDLE) {
        int tw = 0, th = 0;
        level_target_size(lv_win_max_w, lv_win_max_h, &tw, &th);
        if ((size_t)tw * (size_t)th * 2 < (size_t)lv_w * (size_t)lv_h) {
          shrink_levels(tw, th);
          // This allocation runs after gl_present_drawn has already handled any OOM from drawing.
          gl_finish_oom_trim();
        }
        lv_shrink_frames = 0;
        lv_win_max_w = lv_win_max_h = 0;
      }
    }
    lv_frame_max_w = lv_frame_max_h = 0;
  } else {
    lv_frame_max_w = lv_frame_max_h = 0;
    if (glass_idle_frames < MB_GLASS_IDLE && ++glass_idle_frames == MB_GLASS_IDLE && lv_w > 0) glass_free();
  }
  glass_drawn = 0;
}

// Whether instance i (its run of glass starting at `run`) draws anything in g (x0, y0, x1, y1, points): its quad as
// the vertex shader makes it (VS: grown round its rect, liquid glass over its group's bounds, rotated when turned).
static int reaches(const float *f, int32_t i, int32_t run, const float g[4]) {
  const float *b = f + (size_t)i * MB_INST;
  int kind = (int)(b[5] + 0.5f);
  if (b[32] != 0.0f && kind == 6 && (b[23] > 0.0f || f[(size_t)run * MB_INST + 23] > 0.0f)) return 1;
  float e = kind == 2 ? (fabsf(b[7]) * 3.0f + (b[20] <= -2.5f ? 14.0f : 2.0f)) : 1.0f;
  if (kind == 14 || kind == 15) e = fabsf(b[7]) * 3.0f + 2.0f;
  // (liquid: its group's bounds, each shape and the first's reach round it, 2 more: grab_of; bubble tails: +9pt; popover arrows: +14pt)
  int tail_05 = (kind == 0 || kind == 5) && b[21] == 0.0f && b[22] == 0.0f && b[23] < -0.5f;
  if (kind == 6) e = fmaxf(fmaxf(b[23], f[(size_t)run * MB_INST + 23]), 0.0f) + ((b[23] <= -2.5f) ? 14.0f : ((b[23] < -0.5f) ? 9.0f : 2.0f));
  else if (tail_05) e = (b[23] <= -2.5f) ? 14.0f : 9.0f;
  e += 1.0f;
  float rx0 = fminf(b[0], b[0] + b[2]) - e, rx1 = fmaxf(b[0], b[0] + b[2]) + e;
  float ry0 = fminf(b[1], b[1] + b[3]) - e, ry1 = fmaxf(b[1], b[1] + b[3]) + e;
  float x0 = rx0, x1 = rx1, y0 = ry0, y1 = ry1;
  if (kind != 17 && b[32] != 0.0f) {
    float c = cosf(b[32]), s = sinf(b[32]);
    float ox = b[33], oy = b[34];
    float px[4] = {rx0, rx1, rx0, rx1};
    float py[4] = {ry0, ry0, ry1, ry1};
    x0 = x1 = ox + c * (px[0] - ox) - s * (py[0] - oy);
    y0 = y1 = oy + s * (px[0] - ox) + c * (py[0] - oy);
    for (int k = 1; k < 4; k++) {
      float ax = ox + c * (px[k] - ox) - s * (py[k] - oy);
      float ay = oy + s * (px[k] - ox) + c * (py[k] - oy);
      if (ax < x0) x0 = ax;
      if (ax > x1) x1 = ax;
      if (ay < y0) y0 = ay;
      if (ay > y1) y1 = ay;
    }
    x0 -= 1.0f; x1 += 1.0f;
    y0 -= 1.0f; y1 += 1.0f;
  }
  if (kind != 14 && kind != 15 && (kind == 17 || b[32] == 0.0f || b[35] > 0.5f)) {
    const float *cb = (kind == 6 && (b[23] > 0.0f || f[(size_t)run * MB_INST + 23] > 0.0f))
                          ? (f + (size_t)run * MB_INST)
                          : b;
    if (cb[16] > x0) x0 = cb[16];
    if (cb[17] > y0) y0 = cb[17];
    if (cb[18] < x1) x1 = cb[18];
    if (cb[19] < y1) y1 = cb[19];
    mb_inst_round_box(cb, &x0, &y0, &x1, &y1);
    if (cb[44] > 0.0f || cb[45] > 0.0f || cb[46] > 0.0f || cb[47] > 0.0f) {
      if (cb[40] - 1.0f > x0) x0 = cb[40] - 1.0f;
      if (cb[41] - 1.0f > y0) y0 = cb[41] - 1.0f;
      if (cb[42] + 1.0f < x1) x1 = cb[42] + 1.0f;
      if (cb[43] + 1.0f < y1) y1 = cb[43] + 1.0f;
    }
    if (x1 <= x0 || y1 <= y0) return 0;
  }
  return x1 > g[0] && x0 < g[2] && y1 > g[1] && y0 < g[3];
}

// Exact spatial dependency box of every instance before `start` whose pixels (directly, or transitively through an
// earlier glass capture or adaptive ink sample) reach into `m`'s grab rectangle.
static const int *active_donor_of(void);
static GLuint mb_layer_gl_tex(int id);

// The last instance before `start` that wholly covers dep (points) with opaque paint, overwriting every pixel of it whatever
// was drawn there before: a plain rect (is_simple_rect: no image, border, notch, turn, fade, rounded corner or clip corner
// within its reach) of whole alpha, its rect and clip (and outer clip) over all of dep but `slack` (points) at each side;
// none inside a blur layer (drawn into the layer's own target) or a lens (into the lens's); 0: none. What is drawn before
// it is no part of what a capture within dep copies, unless something drawn after it shows a capture made before it (a
// glass of the same capture id, bare words a donor drawn before it serves): then 0 (under_floor_ok).
static int32_t under_floor_of(const float *f, int32_t start, const float dep[4], float slack) {
  float e = 0.002f / (float)cur_scale;
  float x0 = dep[0] + slack + e, y0 = dep[1] + slack + e, x1 = dep[2] - slack - e, y1 = dep[3] - slack - e;
  // (dep no wider than its slack: nothing taken as covering it)
  if (x0 >= x1 || y0 >= y1) return 0;
  int32_t fl = 0;
  int in_blur = 0;
  for (int32_t i = 0; i < start; i++) {
    const float *b = f + (size_t)i * MB_INST;
    int k = (int)(b[5] + 0.5f);
    if (k == 8) {
      int32_t cn = (int32_t)(b[12] + 0.5f);
      if (cn < 0) cn = 0;
      if (i + 1 + cn > start) cn = start - i - 1;
      i += cn;
      continue;
    }
    if (k == 14) { in_blur++; continue; }
    if (k == 15) { if (in_blur > 0) in_blur--; continue; }
    if (in_blur > 0 || k != 0 || b[11] < 1.0f) continue;
    if (b[0] > x0 || b[1] > y0 || b[0] + b[2] < x1 || b[1] + b[3] < y1) continue;
    if (b[16] > x0 || b[17] > y0 || b[18] < x1 || b[19] < y1) continue;
    if ((b[44] > 0.0f || b[45] > 0.0f || b[46] > 0.0f || b[47] > 0.0f) &&
        (b[40] > x0 || b[41] > y0 || b[42] < x1 || b[43] < y1)) continue;
    if (!is_simple_rect(f, i)) continue;
    fl = i;
  }
  return fl;
}

// Whether an instance is inked by what is behind it (adaptive ink: the backdrop bound, the adaptive states (u_ad, all of
// the frame's so far) and bare words' states (u_veil)): kind 7, and lines, shapes' bands, glyphs, rects and shadows with
// slot 23 said (prog_group_of's adaptive programs), bubbles' tails apart.
static int inst_inked(const float *b) {
  int k = (int)(b[5] + 0.5f);
  if (k == 7) return 1;
  if (b[23] == 0.0f) return 0;
  if ((k == 0 || k == 5) && b[21] == 0.0f && b[22] == 0.0f && b[23] < -0.5f && b[23] > -2.5f) return 0;
  return k == 0 || k == 1 || k == 2 || k == 3 || k == 10 || k == 11 || k == 18;
}

// The bounds (points) of the merged liquid glass of capture id tid in [from, to) (its group's, m->gb's: each capsule
// as far out as the merge reaches, 2 pt more round all), as ad_item_boxes and ad_sample take them.
static void merged_bounds(const float *f, int32_t from, int32_t to, float tid, float out[4]) {
  out[0] = out[1] = 1e9f;
  out[2] = out[3] = -1e9f;
  for (int32_t i = from; i < to; i++) {
    const float *b = f + (size_t)i * MB_INST;
    if (b[20] != tid || (int)(b[5] + 0.5f) != 6) continue;
    float g = fmaxf(b[23], 0.0f) + 2.0f;
    out[0] = fminf(out[0], fminf(b[0], b[0] + b[2]) - g);
    out[1] = fminf(out[1], fminf(b[1], b[1] + b[3]) - g);
    out[2] = fmaxf(out[2], fmaxf(b[0], b[0] + b[2]) + g);
    out[3] = fmaxf(out[3], fmaxf(b[1], b[1] + b[3]) + g);
  }
}

// The boxes (x0, y0, x1, y1, points) of the adaptive states liquid glass drawn before fl updates (ad_item_boxes': each
// adaptive instance's own, a merged group's one, its bounds), at most max into out; how many, -1 more.
static int floor_early_ad_boxes(const float *f, int32_t fl, float *out, int max) {
  int n = 0;
  float done[MB_ADAPTIVE_MAX];
  int nd = 0;
  for (int32_t i = 0; i < fl; i++) {
    const float *b = f + (size_t)i * MB_INST;
    if ((int)(b[5] + 0.5f) != 6 || b[20] >= 0.0f || b[14] >= -0.5f || (b[7] <= 0.1f && b[11] < 0.12f)) continue;
    if (n >= max) return -1;
    if (b[23] > 0.0f) {
      int seen = 0;
      for (int q = 0; q < nd; q++) seen |= done[q] == b[20];
      if (seen) continue;
      done[nd++] = b[20];
      merged_bounds(f, 0, fl, b[20], out + n * 4);
    } else {
      out[n * 4 + 0] = fminf(b[0], b[0] + b[2]);
      out[n * 4 + 1] = fminf(b[1], b[1] + b[3]);
      out[n * 4 + 2] = fmaxf(b[0], b[0] + b[2]);
      out[n * 4 + 3] = fmaxf(b[1], b[1] + b[3]);
    }
    n++;
  }
  return n;
}

// Whether glass b drawn after a floor binds its own capture for what is drawn after it (the backdrop bound, u_bd): it
// shows, not cut to nothing, in the window, not inside a blur layer or a lens (`nested`), the frame not drawn in a part
// (cut_on: glass outside the part not captured). Not sure: not.
static int floor_glass_binds(const float *b, int nested) {
  if (nested || cut_on || !(cur_w > 0.0) || !(cur_h > 0.0)) return 0;
  float x0 = fmaxf(fminf(b[0], b[0] + b[2]), b[16]), y0 = fmaxf(fminf(b[1], b[1] + b[3]), b[17]);
  float x1 = fminf(fmaxf(b[0], b[0] + b[2]), b[18]), y1 = fminf(fmaxf(b[1], b[1] + b[3]), b[19]);
  if (b[32] != 0.0f || !(x1 > x0) || !(y1 > y0)) return 0;
  return x1 > 0.0f && x0 < (float)cur_w && y1 > 0.0f && y0 < (float)cur_h;
}

// Whether instance i of f, drawn after a floor with glass before it, may read what that glass left: its adaptive
// states (`early`, early_n: floor_early_ad_boxes'), or the backdrop bound (none bound since the floor: `glass_since` 0).
// Ink (inst_inked) reads the backdrop bound and the state within 2 pt of where it samples (ad_sample_ink: slot 21, 22)
// or whose box holds it; bare words their eased state too (u_veil, of what was behind them before: always); liquid
// glass with adaptive tint the states round its middle (ad_sample: a merged group's, its bounds' middle, [fl, start)
// its group's run).
static int floor_reads_before(const float *f, int32_t fl, int32_t start, int32_t i, int glass_since,
                              const float *early, int early_n) {
  const float *b = f + (size_t)i * MB_INST;
  int k = (int)(b[5] + 0.5f);
  float x, y;
  if (inst_inked(b)) {
    if (k == 7 && b[23] < 0.0f) return 1;
    if (!glass_since) return 1;
    if ((k == 10 || k == 11 || k == 18) && b[23] < 0.0f) return 0;
    x = b[21];
    y = b[22];
  } else if (k == 6 && b[20] < 0.0f && b[14] < -0.5f) {
    if (b[23] > 0.0f) {
      float gb[4];
      merged_bounds(f, fl, start, b[20], gb);
      x = (gb[0] + gb[2]) * 0.5f;
      y = (gb[1] + gb[3]) * 0.5f;
    } else {
      x = b[0] + b[2] * 0.5f;
      y = b[1] + b[3] * 0.5f;
    }
  } else {
    return 0;
  }
  if (early_n < 0) return 1;
  for (int q = 0; q < early_n; q++) {
    const float *e = early + q * 4;
    if (x >= e[0] - 2.5f && x <= e[2] + 2.5f && y >= e[1] - 2.5f && y <= e[3] + 2.5f) return 1;
  }
  return 0;
}

// Whether nothing in [fl, start) shows a capture made before fl: no glass of a capture id drawn before fl too (glass.pion
// shares_capture), no bare words a donor drawn before fl serves, and, where glass is drawn before fl, nothing that may
// read what it left (floor_reads_before: adaptive ink before any glass since the floor binds its own capture, ink or
// adaptive glass where one of its adaptive states is, bare words' eased state), and no more adaptive states before and
// after it than the frame keeps (MB_ADAPTIVE_MAX).
static int under_floor_ok(const float *f, int32_t fl, int32_t start, const int *donor_of) {
  if (fl <= 0) return 1;
  int glass_before = 0;
  for (int32_t i = 0; i < fl && !glass_before; i++) {
    const float *bi = f + (size_t)i * MB_INST;
    glass_before = mb_is_glass_capture((int)(bi[5] + 0.5f), bi[20]);
  }
  float early[MB_ADAPTIVE_MAX * 4];
  int early_n = glass_before ? floor_early_ad_boxes(f, fl, early, MB_ADAPTIVE_MAX) : 0;
  int glass_since = 0, in_blur = 0, later_ad = 0;
  int32_t lens_end = -1;
  float tids[64];
  int nt = 0;
  for (int32_t i = fl; i < start; i++) {
    const float *bi = f + (size_t)i * MB_INST;
    int ki = (int)(bi[5] + 0.5f);
    if (glass_before && floor_reads_before(f, fl, start, i, glass_since, early, early_n)) return 0;
    // (adaptive states after the floor: with the early ones more than the frame keeps, one may take the other's slot)
    if (glass_before && ki == 6 && bi[20] < 0.0f && bi[14] < -0.5f && !(bi[7] <= 0.1f && bi[11] < 0.12f) &&
        (bi[23] <= 0.0f || i == fl || f[(size_t)(i - 1) * MB_INST + 20] != bi[20]) &&
        ++later_ad + (early_n < 0 ? MB_ADAPTIVE_MAX : early_n) > MB_ADAPTIVE_MAX)
      return 0;
    if (ki == 14) in_blur++;
    else if (ki == 15 && in_blur > 0) in_blur--;
    else if (ki == 8 && i >= lens_end) lens_end = i + 1 + (int32_t)fmaxf(bi[12] + 0.5f, 0.0f);
    else if (mb_is_glass_capture(ki, bi[20]) && floor_glass_binds(bi, in_blur > 0 || i < lens_end)) glass_since = 1;
    float t = mb_is_glass_capture(ki, bi[20]) ? bi[20] : 0.0f;
    float dt = (donor_of && donor_of[i] < 0) ? (float)donor_of[i] : 0.0f;
    for (int q = 0; q < 2; q++) {
      float v = q == 0 ? t : dt;
      if (v >= 0.0f) continue;
      int seen = 0;
      for (int u = 0; u < nt; u++) {
        if (tids[u] == v) { seen = 1; break; }
      }
      if (seen) continue;
      if (nt >= 64) return 0;
      tids[nt++] = v;
    }
  }
  if (nt == 0) return 1;
  for (int32_t i = 0; i < fl; i++) {
    const float *bi = f + (size_t)i * MB_INST;
    float t = bi[20];
    if (!mb_is_glass_capture((int)(bi[5] + 0.5f), t)) continue;
    for (int u = 0; u < nt; u++) {
      if (tids[u] == t) return 0;
    }
  }
  return 1;
}

// (0: under_floor_of not used, all the frame before a capture looked at, as before it was: gles_render_test's)
static int under_floor_off;

// (1: the surface's pass draws every instance, those under its floor too, the floor itself drawn, the frame cleared to
// its ground: main_floor_of not used, as before it was: gles_render_test's)
static int main_floor_off;
// (gles_render_test's: passes begun at a floor, floors folded into the clear)
static long main_floor_passes, main_floor_folds;
static uint32_t main_floor_skipped, clear_skipped;

// Whether instance b, under a floor (main_floor_of), can be left undrawn with nothing but its pixels left out, all of
// them the floor's: no glass (its capture, slot, adaptive states and lookahead are the frame's state, kept for frames
// after), lens, blur layer, native view's picture or shape's band, no adaptive ink (u_ad, u_veil), no bare words a
// donor serves (`donor`, donor_of's), nothing drawn from a stream's, a view's or a layer's picture (told shown, made as
// it is drawn), no decoded image not there yet (its draw says the frame is missing it, encode_missing: drawn whole
// again once it is): what draws its own pixels alone, from the atlas or a decoded image it has.
static int floor_inert(const float *b, int donor) {
  int k = (int)(b[5] + 0.5f);
  if (k == 5 || k == 6 || k == 8 || k == 9 || k == 12 || k == 13 || k == 14 || k == 15) return 0;
  int tid = mb_inst_tid(k, b[20]);
  if (tid < 0 || tid > MB_STREAM_TEX || donor != 0) return 0;
  // (a decoded image's texture looked up, nothing made: image_tex at or below MB_STREAM_TEX)
  if (tid > 0 && !image_tex(tid)) return 0;
  return !inst_inked(b);
}

static int floor_prog_ready(const float *f, int32_t i, int compile) {
  const float *b = f + (size_t)i * MB_INST;
  int k = (int)(b[5] + 0.5f);
  int tid = mb_inst_tid(k, b[20]);
  if (mb_band_kind(f, i) && !prog_flat && compile && !prog_failed[MB_SLOT_FLAT]) return 0;
  int fk = fast_kind_of(f, i, tid, k);
  if (fk) {
    if (fast_prog_get(fk)) return 1;
    if (compile && !prog_failed[fast_slot_of(fk)]) return 0;
  }
  if (k == 6 && fast_rect_enabled() && !gl_liquid_plain_off && !gl_liquid_fast_off &&
      gthrough <= 0.5f && cur_ox == 0.0f && cur_oy == 0.0f && is_simple_liquid_fast(f, i)) {
    if (prog_liquid_fast.p) return 1;
    if (compile && !prog_failed[MB_SLOT_LIQUID_FAST]) return 0;
  }
  return progs[prog_group_of(k, b[23], b[11])].p != 0;
}

// The points (x0, y0, x1, y1) the main programs can take the surface's pixels [px0, px1) x [py0, py1) (GL's way up,
// within the app's part of it, vy0..vy0 + vhp) as: where a fragment's shader puts them (gl_FragCoord over cur_scale
// from the part's top: FS_RECT's p) and where the vertex shader's quads reach them (the part as cur_w x cur_h), each
// pixel's edges, both taken (they differ where the surface is stretched).
static void floor_dep_of_px(int px0, int py0, int px1, int py1, float dep[4]) {
  int top = vy0 + vhp;
  double s = cur_scale, kx = (double)cur_w / (double)fb_w, ky = (double)cur_h / (double)vhp;
  dep[0] = (float)fmin(px0 / s, px0 * kx);
  dep[1] = (float)fmin((top - py1) / s, (top - py1) * ky);
  dep[2] = (float)fmax(px1 / s, px1 * kx);
  dep[3] = (float)fmax((top - py0) / s, (top - py0) * ky);
}

// Whether instance b, under a floor (main_floor_of), must be drawn all the same, nothing after it ever a floor: a native
// view's picture (kind 9: told shown as it is drawn) or a group's head, anything drawn from a stream's, a view's or a
// layer's picture (made as it is drawn), a decoded image not there yet (its draw says the frame is missing it,
// encode_missing: drawn whole again once it is). Glass, lenses, blur layers, adaptive ink and words a donor serves are
// not: their pixels are all the floor's, what they leave the frame (captures, slots, the backdrop bound, adaptive
// states) is the frame's to use only where something after the floor shows it (under_floor_ok), and what they leave
// frames after (adaptive states) kept as it was (floor_bury). A vector shape's table rows (kind 12) are data, nothing
// drawn.
static int floor_bars(const float *b) {
  int k = (int)(b[5] + 0.5f);
  if (k == 12) return 0;
  int tid = mb_inst_tid(k, b[20]);
  if (k == 9 || k == 13 || tid > MB_STREAM_TEX) return 1;
  // (a decoded image's texture looked up, nothing made: image_tex at or below MB_STREAM_TEX)
  return tid > 0 && !image_tex(tid);
}

// The surface's pass's floor within dep (floor_dep_of_px's): the last instance whose own pixels cover every pixel of
// dep wholly with one opaque colour, whatever was drawn there before: a plain rect (is_simple_rect) of kind 0, alpha 1
// or more, its rect, clip and outer clip over all of dep with no slack (its edge on a pixel's edge: that pixel's middle
// half a pixel inside, FS_RECT's coverage 0.5 - d whole), outside any blur layer or lens, nothing before it that must be
// drawn (floor_bars) or drawn by a program not made yet (floor_prog_ready: the first such ends the search, what is
// before it left drawn, as is what a program not made yet would draw, or fail to), nothing after it showing a capture
// made before it (under_floor_ok). Of those the last that holds, tried from the last back (MF_TRIES of them, then the
// one every instance before which is floor_inert, the floor as it was first taken).
// The pass begins at it, what is before it never drawn. -1: none.
#define MF_TRIES 6
static int32_t main_floor_of(const float *f, int32_t pieces, const float dep[4], const int *donor_of) {
  if (main_floor_off || !(dep[2] > dep[0]) || !(dep[3] > dep[1]) || !(cur_scale > 0.0) || !(cur_w > 0.0) ||
      !(cur_h > 0.0) || fb_w <= 0 || vhp <= 0)
    return -1;
  int compile = pieces > MB_TINY_FRAME_PIECES;
  // (the last MF_TRIES floors found, a ring; the last one with only floor_inert before it)
  int32_t cand[MF_TRIES];
  int nc = 0, inert = 1, in_blur = 0;
  int32_t inert_fl = -1, lens_end = -1;
  for (int32_t i = 0; i < pieces; i++) {
    const float *b = f + (size_t)i * MB_INST;
    int k = (int)(b[5] + 0.5f);
    if (k == 12) continue;
    if (floor_bars(b) || !floor_prog_ready(f, i, compile)) break;
    if (inert && !floor_inert(b, donor_of ? donor_of[i] : 0)) inert = 0;
    // (a lens's children drawn into its own levels; a blur layer's into its own target: none a floor)
    if (i < lens_end) continue;
    if (k == 8) {
      int32_t cn = (int32_t)(b[12] + 0.5f);
      if (cn < 0) cn = 0;
      lens_end = i + 1 + cn;
      continue;
    }
    if (k == 14) { in_blur++; continue; }
    if (k == 15) { if (in_blur > 0) in_blur--; continue; }
    if (in_blur > 0 || k != 0 || !(b[11] >= 1.0f)) continue;
    if (!(b[0] <= dep[0] && b[1] <= dep[1] && b[0] + b[2] >= dep[2] && b[1] + b[3] >= dep[3])) continue;
    if (!(b[16] <= dep[0] && b[17] <= dep[1] && b[18] >= dep[2] && b[19] >= dep[3])) continue;
    if ((b[44] > 0.0f || b[45] > 0.0f || b[46] > 0.0f || b[47] > 0.0f) &&
        !(b[40] <= dep[0] && b[41] <= dep[1] && b[42] >= dep[2] && b[43] >= dep[3]))
      continue;
    if (!is_simple_rect(f, i)) continue;
    cand[nc % MF_TRIES] = i;
    nc++;
    if (inert) inert_fl = i;
  }
  int tried_inert = 0;
  for (int t = nc - 1; t >= 0 && t >= nc - MF_TRIES; t--) {
    int32_t fl = cand[t % MF_TRIES];
    tried_inert |= fl == inert_fl;
    if (fl == 0 || under_floor_ok(f, fl, pieces, donor_of)) return fl;
  }
  if (inert_fl == 0 || (inert_fl > 0 && !tried_inert && under_floor_ok(f, inert_fl, pieces, donor_of)))
    return inert_fl;
  return -1;
}

// (gles_render_test's: liquid glass groups the frame's pre-scan looked at, all told)
static long glass_prescan_groups;

// Whether box (x0, y0, x1, y1, points), cut to the window (vp), shows and all that shows is within dep.
static int floor_box_buried(float x0, float y0, float x1, float y1, const float vp[4], const float dep[4]) {
  float vx0 = fmaxf(x0, vp[0]), vy0 = fmaxf(y0, vp[1]), vx1 = fminf(x1, vp[2]), vy1 = fminf(y1, vp[3]);
  return vx1 > vx0 && vy1 > vy0 && vx0 >= dep[0] && vx1 <= dep[2] && vy0 >= dep[1] && vy1 <= dep[3];
}

// What a floor (main_floor_of: fl) leaves undrawn of the adaptive states, within dep (the points it covers): the slots
// liquid glass under it takes, as ad_collect_and_match matches them (ad_slot_match, MB_AD_MATCH_DIST round, in the
// frame's order), kept for the frames after; theirs and bare words' easing paused (settle_left 0: no frame asked for
// what nothing draws; `buried` 1: eased again, from where it stopped, once the glass or the words are next drawn).
// Drawn whole (`keep`, dep the window): each capture's glass the frame would capture (grab_of_with_donors, its run and
// count's, as the pre-scan takes it: glass_unseen's reach) has all its states taken as ad_collect_and_match takes them,
// marked seen where they are, so neither let go of nor taken by glass after the floor, as the frame drawn with it
// would have them; one it would make new made, empty (buried 2: made anew once its glass is drawn); and all bare
// words paused (eased only by the glass before them, under the floor). Drawn in part, only glass states and words all
// of whose part in the window is within dep, the slot's own box too (floor_box_buried: one that shows beyond it, there
// drawn as it was, never paused), none taken. Shown again, the glass is captured anew.
static void floor_bury(const float *f, int32_t fl, int32_t count, const float dep[4], int keep, const int *donor_of) {
  if (ad_mode <= 0 || fl <= 0) return;
  float vp[4];
  floor_dep_of_px(0, vy0, fb_w, vy0 + vhp, vp);
  float tids[64];
  int nt = 0;
  int32_t lens_end = -1;
  for (int32_t i = 0; i < fl; i++) {
    const float *b = f + (size_t)i * MB_INST;
    int k = (int)(b[5] + 0.5f);
    // (glass in a lens never drawn, never captured)
    if (i < lens_end) continue;
    if (k == 8) {
      lens_end = i + 1 + (int32_t)fmaxf(b[12] + 0.5f, 0.0f);
      continue;
    }
    if ((k == 2 || k == 7) && b[23] < 0.0f && b[6] < 0.0f) {
      int sl = (int)(-b[6] + 0.5f) - 1;
      if (sl < 0 || sl >= MB_VEIL_MAX) continue;
      float cx, cy, hx, hy;
      mb_bare_text_boxf(b, &cx, &cy, &hx, &hy);
      mb_veil_slot *v = &veil_slots[sl];
      if ((keep || floor_box_buried(cx - hx, cy - hy, cx + hx, cy + hy, vp, dep)) && v->settle_left > 0.0) {
        v->settle_left = 0.0;
        v->buried = 1;
      }
      continue;
    }
    if (k != 6 || b[20] >= 0.0f) continue;
    // (each capture's glass once, from its first instance: ad_collect_and_match's run of it)
    int seen = 0;
    for (int q = 0; q < nt && !seen; q++) seen = tids[q] == b[20];
    if (seen) continue;
    if (nt < 64) tids[nt++] = b[20];
    float gb[4];
    if (keep) {
      // (its run, as the pre-scan takes it; a capture the frame would not make: its states not taken, as drawn with it)
      int32_t e = i + 1;
      while (e < fl && f[(size_t)e * MB_INST + 20] == b[20]) {
        int ek = (int)(f[(size_t)e * MB_INST + 5] + 0.5f);
        if (ek == 8 || ek == 14 || ek == 15) break;
        e++;
      }
      Grab gm;
      if (!grab_of_with_donors(&gm, f, i, e, count, donor_of)) continue;
      memcpy(gb, gm.gb, sizeof gb);
    } else {
      merged_bounds(f, 0, fl, b[20], gb);
    }
    gl_ad_item items[MB_ADAPTIVE_MAX];
    int ni = ad_items_of(f, i, fl, gb, items);
    for (int q = 0; q < ni; q++) {
      gl_ad_item *it = &items[q];
      if (!keep && !floor_box_buried(it->cx - it->hx, it->cy - it->hy, it->cx + it->hx, it->cy + it->hy, vp, dep))
        continue;
      int sid = ad_slot_match(it, ad_frame_serial);
      if (sid < 0 && keep) {
        // (as ad_collect_and_match makes one: a free slot, else the one seen longest ago not this frame)
        uint64_t oldest = UINT64_MAX;
        for (int s2 = 0; s2 < MB_ADAPTIVE_MAX && sid < 0; s2++)
          if (!ad_slots[s2].active) sid = s2;
        for (int s2 = 0; sid < 0 && s2 < MB_ADAPTIVE_MAX; s2++) {
          if (ad_slots[s2].seen_serial != ad_frame_serial && ad_slots[s2].seen_serial < oldest) {
            oldest = ad_slots[s2].seen_serial;
          }
        }
        if (sid < 0) {
          for (int s2 = 0; s2 < MB_ADAPTIVE_MAX; s2++)
            if (ad_slots[s2].seen_serial != ad_frame_serial && ad_slots[s2].seen_serial == oldest) { sid = s2; break; }
        }
        if (sid < 0) sid = 0;
        memset(&ad_slots[sid], 0, sizeof ad_slots[sid]);
        ad_slots[sid].active = 1;
        ad_slots[sid].is_dark = it->is_dark;
        ad_slots[sid].is_inverting = it->is_inverting;
        ad_slots[sid].tint_a = it->tint_a;
        ad_slots[sid].buried = 2;
      }
      if (sid < 0) continue;
      mb_ad_slot *sl = &ad_slots[sid];
      if (!keep && !floor_box_buried(sl->cx - sl->hx, sl->cy - sl->hy, sl->cx + sl->hx, sl->cy + sl->hy, vp, dep))
        continue;
      if (keep) {
        sl->seen_serial = ad_frame_serial;
        sl->cx = it->cx;
        sl->cy = it->cy;
        sl->hx = it->hx;
        sl->hy = it->hy;
      }
      if (sl->settle_left > 0.0) {
        sl->settle_left = 0.0;
        if (sl->buried != 2) sl->buried = 1;
      }
    }
  }
}

// Whether floor b can be a clear instead of drawn: its colour as FS_RECT writes it (rgb times alpha, alpha 1) one a
// clear writes the same, its alpha 1 and each channel within 0..1.
static int floor_clears(const float *b) {
  return b[11] == 1.0f && b[8] >= 0.0f && b[8] <= 1.0f && b[9] >= 0.0f && b[9] <= 1.0f && b[10] >= 0.0f &&
         b[10] <= 1.0f;
}

static int under_dep_rect(const float *f, int32_t start, int32_t count, const Grab *m, float dep[4], float slack,
                          int32_t *floor_out) {
  float sc = (float)cur_scale;
  dep[0] = (float)m->px0 / sc;
  dep[1] = (float)(m->top - (m->pb0 + m->h)) / sc;
  dep[2] = (float)(m->px0 + m->w) / sc;
  dep[3] = (float)(m->top - m->pb0) / sc;
  const int *donor_of = active_donor_of();
  float seen_tids[32];
  int seen_n = 0;
  int converged = 0;
  // (the floor taken again each pass as dep grows: never later than before, as a larger dep has no more rects covering
  // it; converged when a pass from it adds nothing, dep then what it covers, all that reaches dep from it on looked at)
  int32_t fl = 0;
  for (int pass = 0; pass < 32; pass++) {
    int grew = 0;
    int fwd = (pass & 1) != 0;
    if (!under_floor_off) {
      int32_t nf = under_floor_of(f, start, dep, slack);
      if (nf < fl || pass == 0) fl = nf;
      if (fl > 0 && !under_floor_ok(f, fl, start, donor_of)) fl = 0;
    }
    for (int32_t i = fwd ? fl : start - 1; fwd ? (i < start) : (i >= fl); i += fwd ? 1 : -1) {
      const float *bi = f + (size_t)i * MB_INST;
      float tid = bi[20];
      int k = (int)(bi[5] + 0.5f);
      if (k == 8) {
        int32_t cn = (int32_t)(bi[12] + 0.5f);
        if (cn < 0) cn = 0;
        if (i + 1 + cn > start) cn = start - i - 1;
        if (reaches(f, i, i, dep)) {
          for (int32_t j = i + 1; j <= i + cn; j++) {
            const float *bj = f + (size_t)j * MB_INST;
            int kj = (int)(bj[5] + 0.5f);
            int jad = kj == 7 || ((kj == 10 || kj == 11 || kj == 18) && bj[23] > 0.0f);
            if (!jad) continue;
            float ex0, ey0, ex1, ey1;
            if (kj == 7 && bj[23] < 0.0f) {
              float cx, cy, hx, hy;
              mb_bare_text_boxf(bj, &cx, &cy, &hx, &hy);
              ex0 = cx - hx; ey0 = cy - hy; ex1 = cx + hx; ey1 = cy + hy;
            } else {
              float rad = bj[23] + 4.0f;
              ex0 = bj[21] - rad; ey0 = bj[22] - rad; ex1 = bj[21] + rad; ey1 = bj[22] + rad;
            }
            if (ex0 < dep[0]) { dep[0] = ex0; grew = 1; }
            if (ey0 < dep[1]) { dep[1] = ey0; grew = 1; }
            if (ex1 > dep[2]) { dep[2] = ex1; grew = 1; }
            if (ey1 > dep[3]) { dep[3] = ey1; grew = 1; }
          }
        }
        continue;
      }
      int is_glass = mb_is_glass_capture(k, tid);
      int is_ad = k == 7 || ((k == 10 || k == 11 || k == 18) && bi[23] > 0.0f);
      if (!is_glass && !is_ad) continue;
      int32_t run = i;
      if (is_glass) {
        while (run > 0) {
          const float *pr = f + (size_t)(run - 1) * MB_INST;
          if (!mb_is_glass_capture((int)(pr[5] + 0.5f), pr[20]) || pr[20] != tid) break;
          run--;
        }
      }
      if (!reaches(f, i, run, dep)) continue;
      if (is_glass) {
        int already = 0;
        for (int s = 0; s < seen_n; s++) {
          if (seen_tids[s] == tid) { already = 1; break; }
        }
        if (already) continue;
        if (seen_n >= 32) return 0;
        seen_tids[seen_n++] = tid;
        int32_t first_i = run;
        for (int32_t j = 0; j < run; j++) {
          const float *bj = f + (size_t)j * MB_INST;
          if (mb_is_glass_capture((int)(bj[5] + 0.5f), bj[20]) && bj[20] == tid) { first_i = j; break; }
        }
        int32_t run_end = first_i + 1;
        while (run_end < count) {
          const float *be = f + (size_t)run_end * MB_INST;
          int ek = (int)(be[5] + 0.5f);
          if (!mb_is_glass_capture(ek, be[20]) || be[20] != tid) break;
          run_end++;
        }
        int saved_cut = cut_on;
        cut_on = 0;
        Grab gm;
        int gok = grab_of_with_donors(&gm, f, first_i, run_end, count, donor_of);
        cut_on = saved_cut;
        if (gok) {
          float ex0 = (float)gm.px0 / sc;
          float ey0 = (float)(gm.top - (gm.pb0 + gm.h)) / sc;
          float ex1 = (float)(gm.px0 + gm.w) / sc;
          float ey1 = (float)(gm.top - gm.pb0) / sc;
          if (ex0 < dep[0]) { dep[0] = ex0; grew = 1; }
          if (ey0 < dep[1]) { dep[1] = ey0; grew = 1; }
          if (ex1 > dep[2]) { dep[2] = ex1; grew = 1; }
          if (ey1 > dep[3]) { dep[3] = ey1; grew = 1; }
        }
      } else if (k == 7 && bi[23] < 0.0f) {
        float cx, cy, hx, hy;
        mb_bare_text_boxf(bi, &cx, &cy, &hx, &hy);
        if (cx - hx < dep[0]) { dep[0] = cx - hx; grew = 1; }
        if (cy - hy < dep[1]) { dep[1] = cy - hy; grew = 1; }
        if (cx + hx > dep[2]) { dep[2] = cx + hx; grew = 1; }
        if (cy + hy > dep[3]) { dep[3] = cy + hy; grew = 1; }
      } else {
        float rad = bi[23] + 4.0f;
        float ex0 = bi[21] - rad, ey0 = bi[22] - rad;
        float ex1 = bi[21] + rad, ey1 = bi[22] + rad;
        if (ex0 < dep[0]) { dep[0] = ex0; grew = 1; }
        if (ey0 < dep[1]) { dep[1] = ey0; grew = 1; }
        if (ex1 > dep[2]) { dep[2] = ex1; grew = 1; }
        if (ey1 > dep[3]) { dep[3] = ey1; grew = 1; }
      }
    }
    if (!grew) { converged = 1; break; }
  }
  if (floor_out) *floor_out = fl;
  return converged;
}

// What the capture of the run at start is of (under_now): exact spatial dependency closure of every instance before
// start whose pixels (directly, or transitively through an earlier glass capture or adaptive ink sample) reach into
// the capture's rectangle (from the floor on: under_floor_of, `slack` its); where it is of (under_dep). 0 when a
// stream or a native view's picture is among them.
static int under_take(const float *f, int32_t start, int32_t count, int32_t pieces, const Grab *m, float slack) {
  (void)pieces;
  float dep[4];
  int32_t fl = 0;
  if (!under_dep_rect(f, start, count, m, dep, slack, &fl)) return 0;
  memcpy(under_dep, dep, sizeof dep);
  size_t need_base = (size_t)start * MB_INST;
  if (under_now_cap < need_base) {
    under_now_cap = need_base;
    under_now = (float *)realloc(under_now, under_now_cap * sizeof(float));
  }
  float *o = under_now;
  MBGlassCopies copies = {0};
  int in_blur = 0, blur_hit = 0;
  int32_t picked = 0, run = fl;
  for (int32_t i = fl; i < start; i++) {
    float tid = f[(size_t)i * MB_INST + 20];
    if (i > 0 && tid != f[(size_t)(i - 1) * MB_INST + 20]) run = i;
    int k = (int)(f[(size_t)i * MB_INST + 5] + 0.5f);
    mb_glass_copy_step(&copies, k, tid, picked);
    if (k == 8) {
      int32_t cn = (int32_t)(f[(size_t)i * MB_INST + 12] + 0.5f);
      if (cn < 0) cn = 0;
      if (i + 1 + cn > start) cn = start - i - 1;
      int lhit = (in_blur > 0 && blur_hit) || reaches(f, i, run, dep);
      if (lhit) {
        for (int32_t j = i; j <= i + cn; j++) {
          const float *bj = f + (size_t)j * MB_INST;
          int32_t jtid = mb_inst_tid((int)(bj[5] + 0.5f), bj[20]);
          if (jtid > MB_LAYER_TEX) {
            if (!mb_layer_gl_tex(jtid - MB_LAYER_TEX)) return 0;
          } else if (jtid > MB_STREAM_TEX) return 0;
          memcpy(o, bj, MB_INST * sizeof(float));
          o += MB_INST;
          picked++;
        }
      }
      i += cn;
      run = i + 1;
      continue;
    }
    int take = 0;
    if (k == 14) {
      if (in_blur == 0) blur_hit = reaches(f, i, run, dep);
      in_blur++;
      take = blur_hit;
    } else if (k == 15) {
      take = blur_hit;
      if (in_blur > 0) {
        in_blur--;
        if (in_blur == 0) blur_hit = 0;
      }
    } else {
      take = (in_blur > 0 && blur_hit) || reaches(f, i, run, dep);
    }
    if (!take) continue;
    mb_glass_copy_taken_kind(&copies, k, tid, picked);
    int32_t itid = mb_inst_tid(k, tid);
    if (itid > MB_LAYER_TEX) {
      if (!mb_layer_gl_tex(itid - MB_LAYER_TEX)) return 0;
    } else if (itid > MB_STREAM_TEX) return 0;
    const float *bi = f + (size_t)i * MB_INST;
    memcpy(o, bi, MB_INST * sizeof(float));
    o += MB_INST;
    picked++;
  }
  under_now_n = (size_t)(o - under_now);
  under_whole = 0;
  under_picked = picked;
  under_copies = copies.said;
  return 1;
}

static int bits_eq(float u, float v) { return memcmp(&u, &v, sizeof u) == 0; }

// Whether u (an instance under a capture, its first) paints the whole of the box (points) one colour whatever was drawn
// before it: a plain rect (is_simple_rect: no image, border, notch, turn, fade or rounded corner or clip corner within
// its reach) of whole alpha whose rect and clip (and outer clip) hold all of it, as under_floor_of takes a floor.
static int under_fills_box(const float *u, const float box[4]) {
  float e = 0.002f / (float)cur_scale;
  float x0 = box[0] + e, y0 = box[1] + e, x1 = box[2] - e, y1 = box[3] - e;
  if (!(u[11] >= 1.0f) || !is_simple_rect(u, 0)) return 0;
  if (u[0] > x0 || u[1] > y0 || u[0] + u[2] < x1 || u[1] + u[3] < y1) return 0;
  if (u[16] > x0 || u[17] > y0 || u[18] < x1 || u[19] < y1) return 0;
  if ((u[44] > 0.0f || u[45] > 0.0f || u[46] > 0.0f || u[47] > 0.0f) &&
      (u[40] > x0 || u[41] > y0 || u[42] < x1 || u[43] < y1)) return 0;
  return 1;
}

// Top-down equivalence of two Grabs: grab_map_uvc, m->contained and m->vis_y depend only on (top - pb0), so a surface
// height change (fb_h) that leaves top - pb0 and w x h unchanged reuses the cached blur without recapture.
static int grab_same_topdown(const Grab *a, const Grab *b) {
  return a->px0 == b->px0 && a->w == b->w && a->h == b->h && (a->top - a->pb0) == (b->top - b->pb0) &&
         a->k == b->k && a->contained == b->contained && a->progressive == b->progressive && a->half == b->half &&
         a->dual_scale == b->dual_scale && a->n == b->n && a->through == b->through &&
         a->vis_x == b->vis_x && a->vis_y == b->vis_y && a->vis_w == b->vis_w && a->vis_h == b->vis_h &&
         bits_eq(a->sg, b->sg) && bits_eq(a->sp, b->sp) && bits_eq(a->dual_w, b->dual_w) &&
         bits_eq(a->dual_wsp, b->dual_wsp) && memcmp(a->fade, b->fade, sizeof a->fade) == 0 &&
         memcmp(a->fadex, b->fadex, sizeof a->fadex) == 0 && memcmp(a->gb, b->gb, sizeof a->gb) == 0 &&
         memcmp(a->shape, b->shape, sizeof a->shape) == 0 && memcmp(a->rad, b->rad, sizeof a->rad) == 0 &&
         memcmp(&a->edge, &b->edge, sizeof a->edge) == 0 && a->src_on == b->src_on && a->src_px0 == b->src_px0 &&
         a->src_pb0 == b->src_pb0 && a->src_w == b->src_w && a->src_h == b->src_h &&
         a->src_vis_x == b->src_vis_x && a->src_vis_y == b->src_vis_y && a->src_vis_w == b->src_vis_w &&
         a->src_vis_h == b->src_vis_h && bits_eq(a->src_dx, b->src_dx) && bits_eq(a->src_db, b->src_db);
}

// key[9] = {fb_w, fb_h, cur_scale, r, g, b, over_other, stretch_w, stretch_h}.
// Only key[1] (fb_h) may differ, and only when stretch_h == 0 (key[8] == 0.0, unstretched vertically).
static int glass_key_same(const double a[9], const double b[9]) {
  if (memcmp(a, b, sizeof(double)) != 0) return 0;
  if (memcmp(a + 2, b + 2, 7 * sizeof(double)) != 0) return 0;
  if (a[8] != 0.0 && memcmp(a + 1, b + 1, sizeof(double)) != 0) return 0;
  return 1;
}

// Whether two clip rects (inner 16..19 or active outer 40..43) produce identical pixels inside `dep` (with matching
// corner radii `r[0..3]`): every edge is bit-identical, or (when not strict) both edges lie past `dep` beyond corner
// reach plus 1 px AA margin so neither clips anything in `dep`.
static int under_clip_eq(const float *u, const float *sv, const float *r, const float dep[4], int strict) {
  float max_r = 0.0f;
  for (int i = 0; i < 4; i++) {
    if (r[i] < 0.0f) strict = 1;
    if (r[i] > max_r) max_r = r[i];
  }
  if (strict) return memcmp(u, sv, 4 * sizeof(float)) == 0;
  float pad = (max_r > 0.0f ? 1.75f * max_r + 1.0f : 0.0f) + 1.0f / (float)cur_scale;
  for (int q = 0; q < 4; q++) {
    if (bits_eq(u[q], sv[q])) continue;
    if (q < 2) {
      if (!(u[q] <= dep[q] - pad && sv[q] <= dep[q] - pad)) return 0;
    } else {
      if (!(u[q] >= dep[q] + pad && sv[q] >= dep[q] + pad)) return 0;
    }
  }
  return 1;
}

// Fast-path bit-identical check with semantic fallback for stationary glass under viewport/IME height changes:
// (1) matched == 0 opaque solid-color floor rect covering `dep` with identical RGBA, or
// (2) ordinary instance identical outside clip edges (16..19, active outer 40..43) that lie strictly past `dep`.
static int under_inst_same(const float *u, const float *sv, const float dep[4], int is_floor_slot) {
  if (memcmp(u, sv, MB_INST * sizeof(float)) == 0) return 1;
  if (is_floor_slot && under_fills_box(u, dep) && under_fills_box(sv, dep) &&
      memcmp(u + 8, sv + 8, 4 * sizeof(float)) == 0) {
    return 1;
  }
  if (!bits_eq(u[5], sv[5])) return 0;
  int kind = (int)(u[5] + 0.5f);
  if (kind == 14 || kind == 15 || kind == 17) return 0;
  if (memcmp(u, sv, 16 * sizeof(float)) != 0) return 0;
  if (memcmp(u + 20, sv + 20, 20 * sizeof(float)) != 0) return 0;
  if (memcmp(u + 44, sv + 44, 16 * sizeof(float)) != 0) return 0;
  int local_clip = u[32] != 0.0f && u[35] <= 0.5f;
  if (memcmp(u + 16, sv + 16, 4 * sizeof(float)) != 0 &&
      !under_clip_eq(u + 16, sv + 16, u + 24, dep, local_clip)) {
    return 0;
  }
  if (memcmp(u + 40, sv + 40, 4 * sizeof(float)) != 0) {
    int outer_on = u[44] != 0.0f || u[45] != 0.0f || u[46] != 0.0f || u[47] != 0.0f;
    if (!outer_on || !under_clip_eq(u + 40, sv + 40, u + 44, dep, local_clip)) return 0;
  }
  return 1;
}

// Zero-copy fast-reject match of what is under [0, start) against existing valid slots with matching grab and key
// (and slot->gen > min_gen). Exits on the first differing reaching instance on scroll misses without copying into under_now.
static glass_slot *slot_match_under(const float *f, int32_t start, int32_t count, int32_t pieces, const Grab *m,
                                    const double key[9], uint64_t min_gen) {
  (void)pieces;
  glass_slot *cands[MB_GLASS_SLOTS];
  int cand_n = 0;
  for (int i = 0; i < MB_GLASS_SLOTS; i++) {
    glass_slot *s = &slots[i];
    if (s->valid && s->bt && s->whole == 0 && (min_gen == 0 || s->gen > min_gen) &&
        grab_same_topdown(&s->grab, m) && glass_key_same(s->key, key)) {
      cands[cand_n++] = s;
    }
  }
  if (cand_n == 0) return NULL;
  float dep[4];
  int32_t fl = 0;
  if (!under_dep_rect(f, start, count, m, dep, 0.0f, &fl)) return NULL;
  uint32_t alive = (cand_n == 32) ? ~0u : ((1u << cand_n) - 1u);
  MBGlassCopies copies = {0};
  int in_blur = 0, blur_hit = 0;
  int32_t matched = 0, run = fl;
  for (int32_t i = fl; i < start; i++) {
    float tid = f[(size_t)i * MB_INST + 20];
    if (i > 0 && tid != f[(size_t)(i - 1) * MB_INST + 20]) run = i;
    int k = (int)(f[(size_t)i * MB_INST + 5] + 0.5f);
    mb_glass_copy_step(&copies, k, tid, matched);
    if (k == 8) {
      int32_t cn = (int32_t)(f[(size_t)i * MB_INST + 12] + 0.5f);
      if (cn < 0) cn = 0;
      if (i + 1 + cn > start) cn = start - i - 1;
      int lhit = (in_blur > 0 && blur_hit) || reaches(f, i, run, dep);
      if (lhit) {
        for (int32_t j = i; j <= i + cn; j++) {
          const float *bj = f + (size_t)j * MB_INST;
          int32_t jtid = mb_inst_tid((int)(bj[5] + 0.5f), bj[20]);
          if (jtid > MB_LAYER_TEX) {
            if (!mb_layer_gl_tex(jtid - MB_LAYER_TEX)) return NULL;
          } else if (jtid > MB_STREAM_TEX) return NULL;
          for (int c = 0; c < cand_n; c++) {
            if (!(alive & (1u << c))) continue;
            glass_slot *s = cands[c];
            if (matched >= s->picked ||
                !under_inst_same(bj, s->under + (size_t)matched * MB_INST, dep, 0)) {
              alive &= ~(1u << c);
            }
          }
          if (!alive) return NULL;
          matched++;
        }
      }
      i += cn;
      run = i + 1;
      continue;
    }
    int take = 0;
    if (k == 14) {
      if (in_blur == 0) blur_hit = reaches(f, i, run, dep);
      in_blur++;
      take = blur_hit;
    } else if (k == 15) {
      take = blur_hit;
      if (in_blur > 0) {
        in_blur--;
        if (in_blur == 0) blur_hit = 0;
      }
    } else {
      take = (in_blur > 0 && blur_hit) || reaches(f, i, run, dep);
    }
    if (!take) continue;
    mb_glass_copy_taken_kind(&copies, k, tid, matched);
    int32_t itid = mb_inst_tid(k, tid);
    if (itid > MB_LAYER_TEX) {
      if (!mb_layer_gl_tex(itid - MB_LAYER_TEX)) return NULL;
    } else if (itid > MB_STREAM_TEX) return NULL;
    const float *bi = f + (size_t)i * MB_INST;
    int is_floor_slot = (matched == 0 && !in_blur);
    for (int c = 0; c < cand_n; c++) {
      if (!(alive & (1u << c))) continue;
      glass_slot *s = cands[c];
      if (matched >= s->picked ||
          !under_inst_same(bi, s->under + (size_t)matched * MB_INST, dep, is_floor_slot)) {
        alive &= ~(1u << c);
      }
    }
    if (!alive) return NULL;
    matched++;
  }
  size_t expect_n = (size_t)matched * MB_INST;
  for (int c = 0; c < cand_n; c++) {
    if (!(alive & (1u << c))) continue;
    glass_slot *s = cands[c];
    if (s->picked != matched || s->under_n != expect_n || s->copies != copies.said) alive &= ~(1u << c);
  }
  if (!alive) return NULL;
  for (int c = 0; c < cand_n; c++) {
    if (alive & (1u << c)) return cands[c];
  }
  return NULL;
}

// A capture shown from a slot kept of the same glass where it stood before, where it and everything under it have moved
// the same way (a page sliding in or out, a pushed page's parallax: nav_view.pion): slot_match_shifted, 0 off
// (gles_render_test's); how many captures it has spared.
static int glass_shift_off;
static int glass_shift_hits;
// What moves a slot may be shown by: MB_SHIFT_ANY (the default) any, a fraction of a pixel sampled between the slot's
// (bilinear) as a blur made now draws what is under it at that fraction (a step of up to some 20 of 255 at sharp edges
// where a progressive blur is still sharp, gles_render_test's nav_exit_slide_profile), but not for glass that has come
// to rest on whole pixels: a fraction of a pixel's move from a slot is not taken there, the glass blurred anew as sharp
// as it is; MB_SHIFT_TEXELS only whole pixels, its capture's rectangle moved by the same, so the capture holds the same
// pixels at the same places and its blur is the same but at the capture's own edges (where one made now clamps).
enum { MB_SHIFT_TEXELS = 0, MB_SHIFT_ANY = 1 };
#ifndef MB_GLASS_SHIFT_DEFAULT
#define MB_GLASS_SHIFT_DEFAULT MB_SHIFT_ANY
#endif
static int glass_shift_mode = MB_GLASS_SHIFT_DEFAULT;

#define MB_SHIFT_TOL 0.002f

static int shift_near(float u, float v) { return fabsf(u - v) <= MB_SHIFT_TOL; }

// One edge of a clip (or an outer clip) where both have moved by d: moved with it, or both past the region `dep` (shrunk
// by `slack` points: the pixel the capture's edge only partly takes) by more than its corners' radii, cutting nothing
// in it either way. `lo`: an edge on dep's low side (x0, y0).
static int shift_edge_eq(float u, float s, float d, float dep_edge, float slack, float r, int lo, int strict) {
  if (shift_near(u, s + d)) return 1;
  if (strict) return 0;
  if (lo) return u <= dep_edge + slack - r && s + d <= dep_edge + slack - r;
  return u >= dep_edge - slack + r && s + d >= dep_edge - slack + r;
}

// A clip (16-19, its corners' radii and smoothness 24-31; or an outer one, 40-51) where both have moved: its edges moved,
// or past dep either way by as far as its corners reach in along it (a smooth corner's 1.75 r + 1, as
// mb_rect_avoids_clip_corners); every edge moved where the clip is in the turned instance's own space (32 turned, 35
// not said), where a radius is below 0 (an outer clip cut out: what it does not cover is drawn) or where dep is no wider
// than its slack.
static int shift_clip_eq(const float *u, const float *s, const float *ur, const float *sr, float dx, float dy,
                         const float dep[4], float slack, int strict) {
  float r = 0.0f;
  for (int i = 0; i < 4; i++) {
    if (!bits_eq(ur[i], sr[i])) return 0;
    if (ur[i] < 0.0f) strict = 1;
    if (ur[i] > r) r = ur[i];
  }
  if (dep[2] - dep[0] <= 2.0f * slack + 2.0f * MB_SHIFT_TOL || dep[3] - dep[1] <= 2.0f * slack + 2.0f * MB_SHIFT_TOL)
    strict = 1;
  float reach = r > 0.0f ? 1.75f * r + 1.0f : 0.0f;
  return shift_edge_eq(u[0], s[0], dx, dep[0], slack, reach, 1, strict) &&
         shift_edge_eq(u[1], s[1], dy, dep[1], slack, reach, 1, strict) &&
         shift_edge_eq(u[2], s[2], dx, dep[2], slack, reach, 0, strict) &&
         shift_edge_eq(u[3], s[3], dy, dep[3], slack, reach, 0, strict);
}

typedef struct {
  float from[32], to[32];
  int n;
} shift_tid_map;

// Whether instance u (the frame's) is s (a slot's) moved by dx, dy as far as anything in `dep` shows: its rect moved; its
// clips moved, or cutting nothing in dep either way; the numbers that are a place where they are one (a turn's middle, a
// fade's start, bare words' or ink's middle) as they were or moved; a glass's capture id one for one with the slot's; a
// shape band's pieces (compared apart) where they are among the frame's; all else the same to the bit.
static int inst_shift_eq(const float *u, const float *s, float dx, float dy, const float dep[4], float slack,
                         shift_tid_map *tm) {
  int kind = (int)(u[5] + 0.5f);
  if (!bits_eq(u[5], s[5])) return 0;
  // (kind 17, a picture's quad in perspective: its numbers are not where it is as others' are; never taken as moved)
  if (kind == 17) return 0;
  // (a clip in the turned instance's own space: every edge moved with it)
  int local_clip = u[32] != 0.0f && u[35] <= 0.5f;
  int inked = inst_inked(u);
  for (int i = 0; i < MB_INST; i++) {
    switch (i) {
      case 0: if (!shift_near(u[0], s[0] + dx)) return 0; break;
      case 1: if (!shift_near(u[1], s[1] + dy)) return 0; break;
      case 16: if (!shift_clip_eq(u + 16, s + 16, u + 24, s + 24, dx, dy, dep, slack, local_clip)) return 0; break;
      case 17: case 18: case 19: break;
      case 40: {
        int u_on = u[44] != 0.0f || u[45] != 0.0f || u[46] != 0.0f || u[47] != 0.0f;
        int s_on = s[44] != 0.0f || s[45] != 0.0f || s[46] != 0.0f || s[47] != 0.0f;
        if (u_on != s_on) return 0;
        if (u_on) {
          if (!shift_clip_eq(u + 40, s + 40, u + 44, s + 44, dx, dy, dep, slack, local_clip)) return 0;
        } else {
          for (int q = 0; q < 4; q++) {
            float d = (q & 1) ? dy : dx;
            if (!bits_eq(u[40 + q], s[40 + q]) && !shift_near(u[40 + q], s[40 + q] + d)) return 0;
          }
        }
        break;
      }
      case 41: case 42: case 43: break;
      case 20:
        if (mb_is_glass_capture(kind, u[20]) && mb_is_glass_capture(kind, s[20])) {
          int found = 0;
          for (int q = 0; q < tm->n; q++) {
            if (bits_eq(tm->from[q], s[20]) || bits_eq(tm->to[q], u[20])) {
              if (!bits_eq(tm->from[q], s[20]) || !bits_eq(tm->to[q], u[20])) return 0;
              found = 1;
              break;
            }
          }
          if (!found) {
            if (tm->n >= 32) return 0;
            tm->from[tm->n] = s[20];
            tm->to[tm->n] = u[20];
            tm->n++;
          }
        } else if (!bits_eq(u[20], s[20])) {
          return 0;
        }
        break;
      case 12:
        if (kind == 11) break;
        if (!bits_eq(u[12], s[12])) return 0;
        break;
      case 33: case 34: {
        float d = i == 33 ? dx : dy;
        if (u[32] != 0.0f) {
          if (!shift_near(u[i], s[i] + d)) return 0;
        } else if (!bits_eq(u[i], s[i]) && !shift_near(u[i], s[i] + d)) {
          return 0;
        }
        break;
      }
      case 21: case 22: {
        // (where adaptive ink is sampled, in the window: moved with it; a notch's, a refraction's, a gradient's way and
        // all else of these: as they were)
        float d = i == 21 ? dx : dy;
        if (inked ? !shift_near(u[i], s[i] + d) : !bits_eq(u[i], s[i])) return 0;
        break;
      }
      case 52: case 54: case 56: case 58: {
        // (where a fade starts, in the window: moved with it where it fades; as it was where it does not)
        float d = (i == 56 || i == 58) ? dx : dy;
        if (u[i + 1] != 0.0f || s[i + 1] != 0.0f ? !shift_near(u[i], s[i] + d) : !bits_eq(u[i], s[i])) return 0;
        break;
      }
      default:
        if (!bits_eq(u[i], s[i])) return 0;
    }
  }
  return 1;
}

static float *shift_t;
static size_t shift_t_cap;
static int32_t *shift_pick;
static size_t shift_pick_cap;

// (what working out captures keeps between them given back: glass_free)
static void under_scratch_free(void) {
  free(shift_t);
  shift_t = NULL;
  shift_t_cap = 0;
  free(shift_pick);
  shift_pick = NULL;
  shift_pick_cap = 0;
}

// What a capture of glass at `start` would show, kept: a slot made for the same glass (the same blur, its first instance
// the same where it has moved by dx, dy, every number else as it was) whose capture holds the whole of this one where it
// was before, and whose instances under it, moved by dx, dy, are what is under this one now: every one in the slot that,
// moved, reaches what this capture is of (the same selection as under_take: the floor, lenses, blur layers whole), one for
// one with this capture's own (inst_shift_eq), the pieces of their shapes the same. Then what this glass shows of the
// slot's blur is where it was (`show`: the grab with src_*), not blurred again: the same pixels as a blur made now but
// where the capture's edge has moved (a blur made now clamps at its own edge; the slot's has what was past it) and to the
// sampling of a blur moved by a fraction of its pixels. NULL when none: the capture blurred anew. Its under_now is this
// capture's (taken with a pixel's slack at the floor: the pixel a page's edge takes partly).
static glass_slot *slot_match_shifted(const float *f, int32_t start, int32_t count, int32_t pieces, const Grab *m,
                                      const double key[9], uint64_t min_gen, Grab *show) {
  if (glass_shift_off || m->contained || m->src_on) return NULL;
  const float *a = f + (size_t)start * MB_INST;
  float sc = (float)cur_scale;
  // (where any move is taken, a pixel's slack for where the capture and the slot's were rounded to pixels; none where
  // only whole pixels are, the capture's rectangle moved by them)
  float ptol = glass_shift_mode == MB_SHIFT_ANY ? 1.0f : 0.0f;
  glass_slot *cands[MB_GLASS_SLOTS];
  float cdx[MB_GLASS_SLOTS], cdy[MB_GLASS_SLOTS], cpx[MB_GLASS_SLOTS], cpb[MB_GLASS_SLOTS];
  int cand_n = 0;
  for (int i = 0; i < MB_GLASS_SLOTS; i++) {
    glass_slot *s = &slots[i];
    if (!s->valid || !s->bt || s->whole != 0 || (min_gen != 0 && s->gen <= min_gen)) continue;
    if (!glass_key_same(s->key, key)) continue;
    const Grab *g = &s->grab;
    if (g->contained || g->src_on || g->k != m->k || g->progressive != m->progressive || g->half != m->half ||
        g->dual_scale != m->dual_scale || g->through != m->through || !bits_eq(g->sg, m->sg) ||
        !bits_eq(g->sp, m->sp) || !bits_eq(g->dual_w, m->dual_w) || !bits_eq(g->dual_wsp, m->dual_wsp))
      continue;
    int g_pb0 = m->top - (g->top - g->pb0);
    const float *gi = s->ginst;
    if (!bits_eq(gi[5], a[5]) || !bits_eq(gi[2], a[2]) || !bits_eq(gi[3], a[3])) continue;
    float dx = a[0] - gi[0], dy = a[1] - gi[1];
    // (a glass that has not moved: slot_match_under's alone, none of this looked at frame after frame as a list scrolls
    // under it)
    if (fabsf(dx) <= MB_SHIFT_TOL && fabsf(dy) <= MB_SHIFT_TOL) continue;
    // (the capture now, where it was before, within the slot's: a pixel's slack for where each was rounded to pixels)
    float dpx = dx * sc, dpb = -dy * sc;
    if (glass_shift_mode == MB_SHIFT_TEXELS) {
      float rx = roundf(dpx), rb = roundf(dpb);
      if (fabsf(dpx - rx) > 1.0f / 256.0f || fabsf(dpb - rb) > 1.0f / 256.0f || m->px0 - g->px0 != (int)rx ||
          m->pb0 - g_pb0 != (int)rb)
        continue;
      dpx = rx;
      dpb = rb;
    } else if ((fabsf(dpx - roundf(dpx)) > 1.0f / 256.0f || fabsf(dpb - roundf(dpb)) > 1.0f / 256.0f) &&
               fabsf(a[0] * sc - roundf(a[0] * sc)) <= 1.0f / 256.0f &&
               fabsf(a[1] * sc - roundf(a[1] * sc)) <= 1.0f / 256.0f) {
      // (a glass come to rest on whole pixels not shown from a slot a fraction of a pixel off: blurred anew, as sharp as
      // it is, and kept as it is from then on, slot_match_under's)
      continue;
    }
    if ((float)m->px0 - dpx < (float)g->px0 - ptol || (float)(m->px0 + m->w) - dpx > (float)(g->px0 + g->w) + ptol ||
        (float)m->pb0 - dpb < (float)g_pb0 - ptol || (float)(m->pb0 + m->h) - dpb > (float)(g_pb0 + g->h) + ptol)
      continue;
    if (m->progressive) {
      // (what it shows of its blur, within what the slot's shows; its fades moved with it, the blur made by them)
      if ((float)(m->px0 + m->vis_x) - dpx < (float)(g->px0 + g->vis_x) - ptol ||
          (float)(m->px0 + m->vis_x + m->vis_w) - dpx > (float)(g->px0 + g->vis_x + g->vis_w) + ptol ||
          (float)(m->pb0 + m->vis_y) - dpb < (float)(g_pb0 + g->vis_y) - ptol ||
          (float)(m->pb0 + m->vis_y + m->vis_h) - dpb > (float)(g_pb0 + g->vis_y + g->vis_h) + ptol)
        continue;
      int fades_ok = 1;
      for (int q = 0; q < 4 && fades_ok; q += 2) {
        if (!bits_eq(m->fade[q + 1], g->fade[q + 1]) || !bits_eq(m->fadex[q + 1], g->fadex[q + 1])) fades_ok = 0;
        else if (m->fade[q + 1] != 0.0f && !shift_near(m->fade[q], g->fade[q] + dy)) fades_ok = 0;
        else if (m->fade[q + 1] == 0.0f && !bits_eq(m->fade[q], g->fade[q])) fades_ok = 0;
        else if (m->fadex[q + 1] != 0.0f && !shift_near(m->fadex[q], g->fadex[q] + dx)) fades_ok = 0;
        else if (m->fadex[q + 1] == 0.0f && !bits_eq(m->fadex[q], g->fadex[q])) fades_ok = 0;
      }
      if (!fades_ok) continue;
    }
    cands[cand_n] = s;
    cdx[cand_n] = dx;
    cdy[cand_n] = dy;
    cpx[cand_n] = dpx;
    cpb[cand_n] = dpb;
    cand_n++;
  }
  if (cand_n == 0) return NULL;
  // (where any move is taken, a pixel's slack at the floor: a page's edge at a fraction of a pixel takes the capture's
  // first column partly, what was under it there then in it in part, as it never was in the slot's)
  float slack = glass_shift_mode == MB_SHIFT_ANY ? 1.0f / sc : 0.0f;
  if (!under_take(f, start, count, pieces, m, slack)) return NULL;
  const float *dep = under_dep;
  int32_t un = under_picked;
  // (the first instance under it a ground of one colour over all of dep: the same, not moved, over all the slot's
  // capture and all of dep where it was before (what the slot's capture depended on, moved back: what glass under it
  // read past the capture), it paints the same in both, and is taken as it is (`still`), the rest moved)
  int ground = un > 0 && under_fills_box(under_now, dep);
  for (int c = 0; c < cand_n; c++) {
    glass_slot *s = cands[c];
    if (s->copies != under_copies) continue;
    float dx = cdx[c], dy = cdy[c];
    int still = 0;
    if (ground && s->picked > 0 && memcmp(s->under, under_now, MB_INST * sizeof(float)) == 0) {
      const Grab *g = &s->grab;
      float gbox[4] = {(float)g->px0 / sc, (float)(g->top - (g->pb0 + g->h)) / sc, (float)(g->px0 + g->w) / sc,
                       (float)(g->top - g->pb0) / sc};
      float sdep[4] = {dep[0] - dx, dep[1] - dy, dep[2] - dx, dep[3] - dy};
      still = under_fills_box(s->under, gbox) && under_fills_box(s->under, sdep);
    }
    shift_tid_map tm;
    tm.n = 0;
    if (!inst_shift_eq(a, s->ginst, dx, dy, dep, slack, &tm)) continue;
    int32_t tn = s->picked;
    size_t need = (size_t)tn * MB_INST;
    if (need > shift_t_cap) {
      float *nt = (float *)realloc(shift_t, need * 2 * sizeof(float));
      if (!nt) return NULL;
      shift_t = nt;
      shift_t_cap = need * 2;
    }
    if ((size_t)tn > shift_pick_cap) {
      int32_t *np = (int32_t *)realloc(shift_pick, (size_t)tn * 2 * sizeof(int32_t));
      if (!np) return NULL;
      shift_pick = np;
      shift_pick_cap = (size_t)tn * 2;
    }
    if (tn > 0 && (!shift_t || !shift_pick)) return NULL;
    // (the slot's instances moved: where they are and what cuts them, so the same selection reaches what it reached)
    int has17 = 0;
    for (int32_t i = 0; i < tn && !has17; i++) has17 = (int)(s->under[(size_t)i * MB_INST + 5] + 0.5f) == 17;
    if (has17) continue;
    for (int32_t i = 0; i < tn; i++) {
      float *t = shift_t + (size_t)i * MB_INST;
      memcpy(t, s->under + (size_t)i * MB_INST, MB_INST * sizeof(float));
      if (!(still && i == 0)) {
        t[0] += dx; t[1] += dy;
        t[16] += dx; t[17] += dy; t[18] += dx; t[19] += dy;
        t[40] += dx; t[41] += dy; t[42] += dx; t[43] += dy;
        if (t[32] != 0.0f) { t[33] += dx; t[34] += dy; }
      }
    }
    // (the same selection as under_take's, of the slot's instances moved, against what this capture is of)
    int32_t fl = under_floor_off ? 0 : under_floor_of(shift_t, tn, dep, slack);
    if (fl > 0 && !under_floor_ok(shift_t, fl, tn, NULL)) fl = 0;
    int32_t pn = 0;
    int in_blur = 0, blur_hit = 0, ok = 1;
    int32_t run = fl;
    for (int32_t i = fl; i < tn && ok; i++) {
      const float *bi = shift_t + (size_t)i * MB_INST;
      if (i > 0 && bi[20] != bi[20 - MB_INST]) run = i;
      int k = (int)(bi[5] + 0.5f);
      if (k == 8) {
        int32_t cn = (int32_t)(bi[12] + 0.5f);
        if (cn < 0) cn = 0;
        if (i + 1 + cn > tn) cn = tn - i - 1;
        if ((in_blur > 0 && blur_hit) || reaches(shift_t, i, run, dep)) {
          for (int32_t j = i; j <= i + cn; j++) {
            if (pn >= un) { ok = 0; break; }
            shift_pick[pn++] = j;
          }
        }
        i += cn;
        run = i + 1;
        continue;
      }
      int take;
      if (k == 14) {
        if (in_blur == 0) blur_hit = reaches(shift_t, i, run, dep);
        in_blur++;
        take = blur_hit;
      } else if (k == 15) {
        take = blur_hit;
        if (in_blur > 0) {
          in_blur--;
          if (in_blur == 0) blur_hit = 0;
        }
      } else {
        take = (in_blur > 0 && blur_hit) || reaches(shift_t, i, run, dep);
      }
      if (!take) continue;
      if (pn >= un) { ok = 0; break; }
      shift_pick[pn++] = i;
    }
    if (!ok || pn != un) continue;
    for (int32_t j = 0; j < un && ok; j++) {
      int32_t i = shift_pick[j];
      const float *u = under_now + (size_t)j * MB_INST;
      const float *sv = s->under + (size_t)i * MB_INST;
      if (!(still && j == 0 && i == 0) && !inst_shift_eq(u, sv, dx, dy, dep, slack, &tm)) { ok = 0; break; }
    }
    if (!ok) continue;
    *show = *m;
    show->src_on = 1;
    show->src_px0 = s->grab.px0;
    show->src_pb0 = m->top - (s->grab.top - s->grab.pb0);
    show->src_w = s->grab.w;
    show->src_h = s->grab.h;
    show->src_vis_x = s->grab.vis_x;
    show->src_vis_y = s->grab.vis_y;
    show->src_vis_w = s->grab.vis_w;
    show->src_vis_h = s->grab.vis_h;
    show->src_dx = cpx[c];
    show->src_db = cpb[c];
    glass_shift_hits++;
    return s;
  }
  return NULL;
}

// A slot to show for the capture at `start`: one of what is under it now (slot_match_under), or one of the same
// moved with it (slot_match_shifted). `show`: the grab to show it by (m, or m with where the slot's capture now is).
static glass_slot *slot_find(const float *f, int32_t start, int32_t count, int32_t pieces, const Grab *m,
                             const double key[9], uint64_t min_gen, Grab *show) {
  glass_slot *s = slot_match_under(f, start, count, pieces, m, key, min_gen);
  if (s) {
    *show = *m;
    return s;
  }
  return slot_match_shifted(f, start, count, pieces, m, key, min_gen, show);
}

static uint32_t lookahead_slot_mask;
static int lookahead_force_off;
// (1: the parts said to differ drawn as said, not closed over the captures they reach (mb_glass_damage_plan): glass
// whose capture crosses a part's edge, captured within it, as gles_render_test compares)
static int damage_close_off;
static int lookahead_batched;

// Donors (pure progressive frosted glass, a scroll edge's): bare adaptive words drawn after a liquid capsule whose own
// capture they would otherwise widen to their whole box (grab_of_with_donors) take what is behind them from the capture
// of a donor drawn before that capsule, wholly unoccluded since, whose visible box holds both their rect and the box
// they sample (compute_donor_plan, once a frame: donor_of[i] the donor's capture id, 0 none); its slot kept pinned while
// they draw (donor_slot_mask) so 32 captures more do not evict it.
#define MB_MAX_DONORS 16

typedef struct {
  int32_t idx;
  int tid;
  float vx0, vy0, vx1, vy1;
} mb_donor_cand;

typedef struct {
  int tid;
  int slot_idx;
  GLuint bt;
  float map[4];
  float uvc[4];
} mb_donor_live;

static int *donor_of_buf;
static size_t donor_of_cap;
static int donor_elig_tids[MB_MAX_DONORS];
static int donor_elig_n;
static int donor_delegated_count;
static int donor_plan_ready;
static int donor_plan_ok;
static int donor_force_off;
static int donor_occ_scans;
static uint32_t donor_slot_mask;
static MBGlassDamagePins damage_pins;
static glass_slot *last_captured_slot;

static const int *active_donor_of(void) {
  return (donor_plan_ok && donor_delegated_count > 0) ? donor_of_buf : NULL;
}

static int is_donor_elig_tid(int tid) {
  for (int i = 0; i < donor_elig_n; i++) {
    if (donor_elig_tids[i] == tid) return 1;
  }
  return 0;
}

static int compute_donor_plan(const float *f, int32_t count, float vp_w, float vp_h, float sc) {
  donor_plan_ok = 0;
  donor_elig_n = 0;
  donor_delegated_count = 0;
  donor_occ_scans = 0;
  if (count <= 0 || !f) return 0;
  if (donor_force_off) return 0;
  // Cap at 256 distinct negative tids; >256 safely falls back to no delegation (unlike Web's unbounded Map).
  int neg_tids[256];
  int neg_cnts[256];
  int neg_n = 0;
  int neg_overflow = 0;
  int has_elig_cand = 0;
  for (int32_t k = 0; k < count; ) {
    const float *pk = f + (size_t)k * MB_INST;
    int kk = (int)(pk[5] + 0.5f);
    if (kk == 8) {
      int32_t cn = (int32_t)(pk[12] + 0.5f);
      if (cn < 0) cn = 0;
      if (k + 1 + cn > count) cn = count - k - 1;
      k += 1 + cn;
      continue;
    }
    int t = mb_inst_tid(kk, pk[20]);
    if (t < 0) {
      if (kk == 5 && pk[22] < -0.5f && pk[11] <= 0.001f) has_elig_cand = 1;
      int found = 0;
      for (int u = 0; u < neg_n; u++) {
        if (neg_tids[u] == t) {
          neg_cnts[u]++;
          found = 1;
          break;
        }
      }
      if (!found) {
        if (neg_n < 256) {
          neg_tids[neg_n] = t;
          neg_cnts[neg_n] = 1;
          neg_n++;
        } else {
          neg_overflow = 1;
          break;
        }
      }
    }
    k++;
  }
  if (neg_overflow) return 0;
  if (!has_elig_cand) {
    donor_plan_ok = 1;
    return 0;
  }
  if ((size_t)count > donor_of_cap) {
    int *nb = (int *)realloc(donor_of_buf, (size_t)count * sizeof(int));
    if (!nb) return 0;
    donor_of_buf = nb;
    donor_of_cap = (size_t)count;
  }
  if (!donor_of_buf) return 0;
  memset(donor_of_buf, 0, (size_t)count * sizeof(int));
  mb_donor_cand elig[MB_MAX_DONORS];
  int n_elig = 0;
  // Cache exact occlusion results per (donor idx, glass start, occ_sr): bare adaptive text glyphs share one box.
  struct {
    int32_t d_idx;
    int32_t glass_start;
    float occ_sr[4];
    int occluded;
  } occ_cache[16];
  int occ_cache_n = 0, occ_cache_next = 0;
  int32_t cur_glass_start = -1;
  int cur_glass_kind = 0, cur_glass_tid = 0;
  float cur_glass_margin = 0.0f;
  float pad = 1.0f / (sc > 0.0f ? sc : 1.0f);
  for (int32_t i = 0; i < count; ) {
    const float *p = f + (size_t)i * MB_INST;
    int kind = (int)(p[5] + 0.5f);
    if (kind == 8) {
      int32_t child_n = (int32_t)(p[12] + 0.5f);
      if (child_n < 0) child_n = 0;
      if (i + 1 + child_n > count) child_n = count - i - 1;
      i += 1 + child_n;
      continue;
    }
    int tid = mb_inst_tid(kind, p[20]);
    if (tid < 0 && kind == 5 && p[22] < -0.5f && n_elig < MB_MAX_DONORS &&
        p[11] <= 0.001f && p[15] >= 0.999f && fabsf(p[6] - 1.0f) <= 0.001f &&
        p[12] == 0.0f && p[13] == 0.0f && p[14] == 0.0f && p[32] == 0.0f &&
        p[24] == 0.0f && p[25] == 0.0f && p[26] == 0.0f && p[27] == 0.0f &&
        p[44] == 0.0f && p[45] == 0.0f && p[46] == 0.0f && p[47] == 0.0f &&
        p[4] == 0.0f && p[36] == 0.0f && p[37] == 0.0f && p[38] == 0.0f && p[39] == 0.0f) {
      float vx0 = fmaxf(p[0], p[16]), vy0 = fmaxf(p[1], p[17]);
      float vx1 = fminf(p[0] + p[2], p[18]), vy1 = fminf(p[1] + p[3], p[19]);
      if (vx1 > vx0 && vy1 > vy0) {
        int occ = 0;
        for (int u = 0; u < neg_n; u++) {
          if (neg_tids[u] == tid) { occ = neg_cnts[u]; break; }
        }
        if (occ == 1) {
          elig[n_elig].idx = i;
          elig[n_elig].tid = tid;
          elig[n_elig].vx0 = vx0;
          elig[n_elig].vy0 = vy0;
          elig[n_elig].vx1 = vx1;
          elig[n_elig].vy1 = vy1;
          donor_elig_tids[n_elig] = tid;
          n_elig++;
        }
      }
    }
    if ((kind == 5 || kind == 6) && tid < 0) {
      float g_margin = 0.0f;
      if (kind == 6) {
        float raw_blur = p[7] < 0.0f ? 0.0f : fabsf(p[7]);
        int is_clear_liq = (p[7] >= -0.001f && p[7] <= 0.1f && p[11] < 0.12f);
        float blur = (is_clear_liq && p[11] > 0.01f && raw_blur < 0.1f) ? 1.2f : raw_blur;
        float clear_rs = (fabsf(p[7]) < 0.01f && p[11] > 0.005f && p[11] < 0.31f) ? 2.20f : 1.0f;
        g_margin = 3.0f * blur + p[21] * clear_rs * (1.0f + fabsf(p[22])) + fmaxf(p[23], 0.0f) + 2.0f;
      }
      if (tid != cur_glass_tid) {
        cur_glass_start = i;
        cur_glass_kind = kind;
        cur_glass_tid = tid;
        cur_glass_margin = g_margin;
      } else if (kind == 6 && g_margin > cur_glass_margin) {
        cur_glass_margin = g_margin;
      }
    } else if ((kind == 2 || kind == 7 || kind == 10 || kind == 11 || kind == 18) && p[23] < 0.0f && p[32] == 0.0f &&
               cur_glass_kind == 6 && n_elig > 0) {
      float dr[4] = {fmaxf(p[0], 0.0f), fmaxf(p[1], 0.0f),
                     fminf(p[0] + p[2], vp_w), fminf(p[1] + p[3], vp_h)};
      if (dr[2] > dr[0] && dr[3] > dr[1]) {
        float cx, cy, hx, hy;
        if (kind == 2 || kind == 7) {
          mb_bare_text_boxf(p, &cx, &cy, &hx, &hy);
        } else if (kind == 10) {
          cx = p[0] + p[2] * 0.5f; cy = p[1] + p[3] * 0.5f;
          hx = hy = fmaxf(-p[23] * 0.5f, 1.0f);
        } else {
          cx = p[0] + p[2] * 0.5f + p[6]; cy = p[1] + p[3] * 0.5f + p[7];
          hx = hy = fmaxf(-p[23] * 0.5f, 1.0f);
        }
        float sr[4] = {fmaxf(cx - 0.76f * hx - pad, 0.0f), fmaxf(cy - 0.60f * hy - pad, 0.0f),
                       fminf(cx + 0.76f * hx + pad, vp_w), fminf(cy + 0.60f * hy + pad, vp_h)};
        if (sr[2] > sr[0] && sr[3] > sr[1]) {
          float req[4] = {fminf(dr[0], sr[0]), fminf(dr[1], sr[1]),
                          fmaxf(dr[2], sr[2]), fmaxf(dr[3], sr[3])};
          float occ_sr[4] = {sr[0] - cur_glass_margin, sr[1] - cur_glass_margin,
                             sr[2] + cur_glass_margin, sr[3] + cur_glass_margin};
          for (int di = n_elig - 1; di >= 0; di--) {
            const mb_donor_cand *d = &elig[di];
            if (d->idx >= cur_glass_start) continue;
            if (d->vx0 <= req[0] && d->vy0 <= req[1] && d->vx1 >= req[2] && d->vy1 >= req[3]) {
              int occluded = 0;
              int occ_hit = 0;
              for (int ci = 0; ci < occ_cache_n; ci++) {
                if (occ_cache[ci].d_idx == d->idx && occ_cache[ci].glass_start == cur_glass_start &&
                    occ_cache[ci].occ_sr[0] == occ_sr[0] && occ_cache[ci].occ_sr[1] == occ_sr[1] &&
                    occ_cache[ci].occ_sr[2] == occ_sr[2] && occ_cache[ci].occ_sr[3] == occ_sr[3]) {
                  occluded = occ_cache[ci].occluded;
                  occ_hit = 1;
                  break;
                }
              }
              if (!occ_hit) {
                donor_occ_scans++;
                int32_t run_j = d->idx + 1;
                float prev_tid_j = 0.0f;
                int has_prev_tid = 0;
                for (int32_t j = d->idx + 1; j < cur_glass_start; ) {
                  const float *bj = f + (size_t)j * MB_INST;
                  int kj = (int)(bj[5] + 0.5f);
                  if (kj == 12) { has_prev_tid = 0; j++; continue; }
                  if (kj == 8) {
                    int32_t cn = (int32_t)(bj[12] + 0.5f);
                    if (cn < 0) cn = 0;
                    if (j + 1 + cn > count) cn = count - j - 1;
                    if (bj[32] != 0.0f) { occluded = 1; break; }
                    float lm = fmaxf(bj[7], 0.0f) * 3.0f + fmaxf(bj[14], 0.0f) + 4.0f;
                    float lx0 = bj[0], ly0 = bj[1], lx1 = bj[0] + bj[2], ly1 = bj[1] + bj[3];
                    for (int32_t ci = j + 1; ci < j + 1 + cn; ci++) {
                      const float *cb = f + (size_t)ci * MB_INST;
                      int ck = (int)(cb[5] + 0.5f);
                      if (ck == 12 || cb[2] <= 0.0f || cb[3] <= 0.0f) continue;
                      if (cb[0] < lx0) lx0 = cb[0];
                      if (cb[1] < ly0) ly0 = cb[1];
                      if (cb[0] + cb[2] > lx1) lx1 = cb[0] + cb[2];
                      if (cb[1] + cb[3] > ly1) ly1 = cb[1] + cb[3];
                    }
                    if (lx1 + lm > occ_sr[0] && lx0 - lm < occ_sr[2] && ly1 + lm > occ_sr[1] && ly0 - lm < occ_sr[3]) {
                      occluded = 1;
                      break;
                    }
                    has_prev_tid = 0;
                    j += 1 + cn;
                    continue;
                  }
                  if (kj == 9) {
                    if (reaches(f, j, j, occ_sr)) { occluded = 1; break; }
                    has_prev_tid = 0;
                    j++;
                    continue;
                  }
                  float tid_j = bj[20];
                  if (mb_is_glass_capture(kj, tid_j)) {
                    if (!has_prev_tid || tid_j != prev_tid_j) {
                      run_j = j;
                      prev_tid_j = tid_j;
                      has_prev_tid = 1;
                    }
                  } else {
                    run_j = j;
                    has_prev_tid = 0;
                  }
                  if (reaches(f, j, run_j, occ_sr)) { occluded = 1; break; }
                  j++;
                }
                occ_cache[occ_cache_next].d_idx = d->idx;
                occ_cache[occ_cache_next].glass_start = cur_glass_start;
                memcpy(occ_cache[occ_cache_next].occ_sr, occ_sr, sizeof occ_sr);
                occ_cache[occ_cache_next].occluded = occluded;
                occ_cache_next = (occ_cache_next + 1) & 15;
                if (occ_cache_n < 16) occ_cache_n++;
              }
              if (!occluded) {
                donor_of_buf[i] = d->tid;
                donor_delegated_count++;
              }
              break;
            }
          }
        }
      }
    }
    i++;
  }
  donor_elig_n = n_elig;
  donor_plan_ok = 1;
  return donor_delegated_count;
}


static void slots_evict_budget(int keep_idx, unsigned frame_clock, int allow_frame_slots) {
  while (slots_total_bytes() > MB_GLASS_CACHE_MAX_BYTES) {
    int victim = -1;
    for (int j = 0; j < MB_GLASS_SLOTS; j++) {
      if (j == keep_idx || !slots[j].bt) continue;
      if ((damage_pins.mask | donor_slot_mask | lookahead_slot_mask) & (1u << j)) continue;
      if (!allow_frame_slots && slots[j].used > frame_clock) continue;
      if (victim < 0 || (!slots[j].valid && slots[victim].valid) ||
          (slots[j].valid == slots[victim].valid && slots[j].used < slots[victim].used)) {
        victim = j;
      }
    }
    if (victim < 0) break;
    slot_drop_tex(&slots[victim]);
    slots[victim].valid = 0;
  }
}

// Picks and prepares the cache slot least lately shown (reusing a compact 128-px-aligned texture when sized cleanly;
// GLES3 uses 128px buckets rather than Metal/D3D11's 64px to avoid mid-spring FBO reallocations on Android GPUs)
// and blurs `m` directly into that slot's framebuffer (zero extra post-blur blit or level swap churn).
static glass_slot *slot_blur(const Grab *m, unsigned frame_clock, int tid) {
  if (!ensure_levels(m->w, m->h)) return NULL;
  if (m->progressive && m->through && !ensure_blur_py(m->w, m->h, (float)m->w, (float)m->h)) return NULL;
  level *L = grab_blurred(m);
  int lw[4], lh[4];
  grab_levels(m, lw, lh);
  int sk = grab_slot_k(m);
  int gw = lw[sk] > 0 ? lw[sk] : 1;
  int gh = lh[sk] > 0 ? lh[sk] : 1;
  int max_w = lv[sk].w, max_h = lv[sk].h;
  int bw = (gw + 127) & ~127;
  int bh = (gh + 127) & ~127;
  if (bw > max_w) bw = max_w;
  if (bh > max_h) bh = max_h;
  if (bw < 1) bw = 1;
  if (bh < 1) bh = 1;
  size_t b_area = (size_t)bw * (size_t)bh;
  GLenum fmt = (m->progressive && m->through) ? GL_RGBA8 : L->format;
  int t0 = -1, t1 = -1, t2 = -1, t3 = -1, t4 = -1, fallback = -1;
  int t_same = -1, t_same_any = -1, same_tid_cnt = 0;
  for (int i = 0; i < MB_GLASS_SLOTS; i++) {
    glass_slot *s = &slots[i];
    int has_bt = s->bt != 0;
    if (tid != 0 && s->valid && has_bt && s->tid == tid) same_tid_cnt++;
    if ((damage_pins.mask | donor_slot_mask | lookahead_slot_mask) & (1u << i)) continue;
    if (fallback < 0 || s->used < slots[fallback].used) fallback = i;
    if (s->used > frame_clock) continue;
    int reuse_tex = has_bt && s->bf == fmt && s->bw >= gw && s->bh >= gh &&
                    (size_t)s->bw * (size_t)s->bh <= 2 * b_area;
    if (!s->valid) {
      if (reuse_tex) {
        if (t0 < 0) t0 = i;
      } else if (!has_bt) {
        if (t1 < 0) t1 = i;
      } else {
        if (t3 < 0) t3 = i;
      }
    } else {
      if (reuse_tex) {
        if (t2 < 0 || s->used < slots[t2].used) t2 = i;
        if (tid != 0 && s->tid == tid && (t_same < 0 || s->used < slots[t_same].used)) t_same = i;
      }
      if (tid != 0 && s->tid == tid && (t_same_any < 0 || s->used < slots[t_same_any].used)) t_same_any = i;
    }
    if (t4 < 0 || s->used < slots[t4].used) t4 = i;
  }
  // Keep at most 3 cached textures per capture-order tid: preserves A->B->C->A tab/page cache hits while eliminating
  // per-frame glTexStorage2D/FBO allocation storms during continuous scroll or slide animations.
  // When allocating a fresh texture for an empty slot (t1) would exceed the byte budget and trigger immediate
  // eviction, reuse the LRU matching texture (t2) instead of thrashing glTexStorage2D/glDeleteTextures every frame.
  int over_budget = slots_total_bytes() + glass_tex_bytes(bw, bh) > MB_GLASS_CACHE_MAX_BYTES;
  int idx = t0 >= 0 ? t0
          : (same_tid_cnt >= 3 && t_same >= 0) ? t_same
          : (over_budget && t2 >= 0) ? t2
          : (same_tid_cnt >= 3 && t_same_any >= 0) ? t_same_any
          : t1 >= 0 ? t1
          : t2 >= 0 ? t2
          : t3 >= 0 ? t3
          : t4 >= 0 ? t4
          : fallback;
  if (idx < 0) {
    // (unreachable under the MB_GLASS_SLOTS - MB_MAX_DONORS - 1 lookahead pin cap: a guard, a donor's slot kept)
    for (int i = 0; i < MB_GLASS_SLOTS; i++) {
      if ((damage_pins.mask | donor_slot_mask) & (1u << i)) continue;
      if (idx < 0 || slots[i].used < slots[idx].used) idx = i;
    }
    if (idx < 0) idx = 0;
  }
  glass_slot *s = &slots[idx];
  s->valid = 0;
  s->gen = ++slots_gen;
  if (!(s->bt != 0 && s->bf == fmt && s->bw >= gw && s->bh >= gh &&
        (size_t)s->bw * (size_t)s->bh <= 2 * b_area)) {
    slot_drop_tex(s);
    level nl = level_tex(fmt, bw, bh);
    if (!nl.t) return NULL;
    s->bt = nl.t;
    s->bfb = nl.fb;
    s->bw = nl.w;
    s->bh = nl.h;
    s->bf = nl.format;
  }
  s->tid = tid;
  level out = {s->bt, s->bfb, s->bw, s->bh, s->bf};
  if (!blur_into(m, &out)) return NULL;
  slots_evict_budget(idx, frame_clock, 0);
  return s;
}

static void slot_show(const Grab *m, glass_slot *s) {
  s->used = ++slots_clock;
  show_blur(m, s->bt, s->bw, s->bh);
}

static void slot_keep(glass_slot *s, const Grab *m, const double key[9], const float *ginst) {
  memcpy(s->ginst, ginst, sizeof s->ginst);
  if (s->under_cap < under_now_n) {
    float *nu = (float *)realloc(s->under, under_now_n * sizeof(float));
    if (!nu) return;
    s->under = nu;
    s->under_cap = under_now_n;
  }
  memcpy(s->under, under_now, under_now_n * sizeof(float));
  s->under_n = under_now_n;
  s->whole = under_whole;
  s->picked = under_picked;
  s->copies = under_copies;
  s->grab = *m;
  memcpy(s->key, key, sizeof s->key);
  s->valid = 1;
}

static void main_state(void);

#define MB_GLASS_GROUPS_MAX 32
#define MB_LOOKAHEAD_MAX 8

typedef struct {
  int32_t start, end;
  int tid, skind;
  int has_grab, in_any_rect, pre_missed;
  Grab gm;
} gl_glass_group;

typedef struct {
  int tid;
  int32_t start;
  glass_slot *slot;
  uint64_t gen;
  Grab grab;
  int ad_done;
  int veil_done;
  int reblurred;
} gl_pre_hit;

static int mb_popcount32(uint32_t x) {
  int n = 0;
  while (x) { x &= x - 1u; n++; }
  return n;
}

// Whether a grab's rectangle meets pixel rect r (GL's way up: x, y, w, h).
static int grab_in_rect(const Grab *m, const int r[4]) {
  return m->px0 < r[0] + r[2] && r[0] < m->px0 + m->w && m->pb0 < r[1] + r[3] && r[1] < m->pb0 + m->h;
}

static int grab_in_cut(const Grab *m) { return px_meets_cut(m->px0, m->pb0, m->px0 + m->w, m->pb0 + m->h); }

static int grab_in_any_rect(const Grab *m, const int (*rects)[4], int n_rects) {
  if (!rects || n_rects < 0) return 1;
  for (int i = 0; i < n_rects; i++)
    if (grab_in_rect(m, rects[i])) return 1;
  return 0;
}

// Conservative CPU scissor test for non-glass instance `b` against top-down pixel rect [rx0, ry0, rx1, ry1): as far as
// the vertex shader grows it (kind 2 a shadow's blur, kinds 0/4/5/8/9/16 1pt of edge, a tail's or a droplet's reach),
// within its clip (16..19) and its outer clip (40..43, where 44..47 say it has one), every turned one (32) kept, 2px
// spare.
static int inst_in_px_rect(const float *b, float sx, float sy, int rx0, int ry0, int rx1, int ry1) {
  int kind = (int)(b[5] + 0.5f);
  if (kind == 12) return 0;
  // (a square clip turned inside out cuts all of it, on every host, before any edge is given room below)
  if (b[18] < b[16] || b[19] < b[17]) return 0;
  if (kind != 17 && b[32] != 0.0f) return 1;
  int tail_05 = (kind == 0 || kind == 5) && b[21] == 0.0f && b[22] == 0.0f && b[23] < -0.5f;
  float grow = kind == 2 ? (fabsf(b[7]) * 3.0f + (b[20] <= -2.5f ? 14.0f : 2.0f))
             : (kind == 6 && b[23] <= 0.0f) ? ((b[23] <= -2.5f) ? 14.0f : ((b[23] < -0.5f) ? 9.0f : 2.0f))
             : tail_05 ? ((b[23] <= -2.5f) ? 14.0f : 9.0f)
             : ((kind == 0 || kind == 4 || kind == 5 || kind == 8 || kind == 9 || kind == 16) ? 1.0f : 0.0f);
  float x0 = fminf(b[0], b[0] + b[2]) - grow;
  float x1 = fmaxf(b[0], b[0] + b[2]) + grow;
  float y0 = fminf(b[1], b[1] + b[3]) - grow;
  float y1 = fmaxf(b[1], b[1] + b[3]) + grow;
  if (b[16] > x0) x0 = b[16];
  if (b[17] > y0) y0 = b[17];
  if (b[18] < x1) x1 = b[18];
  if (b[19] < y1) y1 = b[19];
  // (a rounded clip's covered edge reaches half a pixel past it, and a 128th more quantized, mb_qpx: a point or more)
  const float rpad = fmaxf(1.0f, 0.5f / fmaxf(fminf(sx, sy), 1e-6f) + 1.0f / (64.0f * fmaxf(fminf(sx, sy), 1e-6f)));
  mb_inst_round_box_pad(b, &x0, &y0, &x1, &y1, rpad);
  if (b[44] > 0.0f || b[45] > 0.0f || b[46] > 0.0f || b[47] > 0.0f) {
    float ox0 = b[40] - rpad, oy0 = b[41] - rpad, ox1 = b[42] + rpad, oy1 = b[43] + rpad;
    if (ox0 > x0) x0 = ox0;
    if (oy0 > y0) y0 = oy0;
    if (ox1 < x1) x1 = ox1;
    if (oy1 < y1) y1 = oy1;
  }
  // (a clip's edge drawn quantized to a 64th of a pixel, mb_qpx: up to a 128th past where it is in points)
  if (x1 + 1.0f / (64.0f * sx) <= x0 || y1 + 1.0f / (64.0f * sy) <= y0) return 0;
  float px0 = x0 * sx - 2.0f, py0 = y0 * sy - 2.0f;
  float px1 = x1 * sx + 2.0f, py1 = y1 * sy + 2.0f;
  return px1 > (float)rx0 && px0 < (float)rx1 && py1 > (float)ry0 && py0 < (float)ry1;
}

// Conservative exact check: returns 1 iff no drawn instance in [from, to) can write any pixel inside `box` (points).
static int region_untouched_in_range(const float *f, int32_t from, int32_t to, int32_t count, const float box[4]) {
  int32_t run_j = -1;
  float run_tid = 0.0f;
  for (int32_t j = from; j < to; ) {
    const float *b = f + (size_t)j * MB_INST;
    int kind = (int)(b[5] + 0.5f);
    if (kind == 12) { j++; continue; }
    if (kind == 14 || kind == 15) return 0;
    if (kind == 8) {
      int32_t cn = (int32_t)(b[12] + 0.5f);
      if (cn < 0) cn = 0;
      if (j + 1 + cn > count) cn = count - j - 1;
      if (b[32] != 0.0f) return 0;
      float lm = fmaxf(b[7], 0.0f) * 3.0f + fmaxf(b[14], 0.0f) + 5.0f;
      float lx0 = b[0], ly0 = b[1], lx1 = b[0] + b[2], ly1 = b[1] + b[3];
      for (int32_t ci = j + 1; ci < j + 1 + cn; ci++) {
        const float *cb = f + (size_t)ci * MB_INST;
        int ck = (int)(cb[5] + 0.5f);
        if (ck == 12 || cb[2] <= 0.0f || cb[3] <= 0.0f) continue;
        if (cb[0] < lx0) lx0 = cb[0];
        if (cb[1] < ly0) ly0 = cb[1];
        if (cb[0] + cb[2] > lx1) lx1 = cb[0] + cb[2];
        if (cb[1] + cb[3] > ly1) ly1 = cb[1] + cb[3];
      }
      if (lx1 + lm > box[0] && lx0 - lm < box[2] && ly1 + lm > box[1] && ly0 - lm < box[3]) return 0;
      run_j = -1;
      j += 1 + cn;
      continue;
    }
    if (kind == 6 && b[23] > 0.0f) {
      float tid = b[20];
      int32_t run_end = j + 1;
      while (run_end < count && f[(size_t)run_end * MB_INST + 20] == tid &&
             (int)(f[(size_t)run_end * MB_INST + 5] + 0.5f) == 6) run_end++;
      float m23 = fmaxf(b[23], 0.0f) + 3.0f;
      float ux0 = 1e9f, uy0 = 1e9f, ux1 = -1e9f, uy1 = -1e9f;
      for (int32_t k = j; k < run_end; k++) {
        const float *bk = f + (size_t)k * MB_INST;
        if (bk[32] != 0.0f) return 0;
        float bx0 = fminf(bk[0], bk[0] + bk[2]) - m23, bx1 = fmaxf(bk[0], bk[0] + bk[2]) + m23;
        float by0 = fminf(bk[1], bk[1] + bk[3]) - m23, by1 = fmaxf(bk[1], bk[1] + bk[3]) + m23;
        if (bx0 < ux0) ux0 = bx0;
        if (by0 < uy0) uy0 = by0;
        if (bx1 > ux1) ux1 = bx1;
        if (by1 > uy1) uy1 = by1;
      }
      if (b[16] > ux0) ux0 = b[16];
      if (b[17] > uy0) uy0 = b[17];
      if (b[18] < ux1) ux1 = b[18];
      if (b[19] < uy1) uy1 = b[19];
      mb_inst_round_box(b, &ux0, &uy0, &ux1, &uy1);
      if (b[44] > 0.0f || b[45] > 0.0f || b[46] > 0.0f || b[47] > 0.0f) {
        if (b[40] - 1.0f > ux0) ux0 = b[40] - 1.0f;
        if (b[41] - 1.0f > uy0) uy0 = b[41] - 1.0f;
        if (b[42] + 1.0f < ux1) ux1 = b[42] + 1.0f;
        if (b[43] + 1.0f < uy1) uy1 = b[43] + 1.0f;
      }
      if (ux1 > ux0 && uy1 > uy0 && ux1 > box[0] && ux0 < box[2] && uy1 > box[1] && uy0 < box[3]) return 0;
      run_j = -1;
      j = run_end < to ? run_end : to;
      continue;
    }
    int32_t rj = j;
    if (mb_is_glass_capture(kind, b[20])) {
      if (run_j < 0 || b[20] != run_tid || j == 0 ||
          !mb_is_glass_capture((int)(f[(size_t)(j - 1) * MB_INST + 5] + 0.5f), f[(size_t)(j - 1) * MB_INST + 20]) ||
          f[(size_t)(j - 1) * MB_INST + 20] != b[20]) {
        run_j = j;
        while (run_j > 0) {
          const float *pr = f + (size_t)(run_j - 1) * MB_INST;
          if (!mb_is_glass_capture((int)(pr[5] + 0.5f), pr[20]) || pr[20] != b[20]) break;
          run_j--;
        }
        run_tid = b[20];
      }
      rj = run_j;
    } else {
      run_j = -1;
    }
    if (reaches(f, j, rj, box)) return 0;
    j++;
  }
  return 1;
}

// Glass whose capture is made this frame (its blur and, for liquid glass, its adaptive state's update done), as a
// lookahead chain draws it off target_fb (capture, below).
typedef struct {
  int tid;
  int32_t start, end;
  glass_slot *slot;
  Grab grab;
} gl_chain_src;
// (captures a lookahead made off target_fb, the glass drawn under them composed into lv[0]: chat_scroll_profile;
// lookahead_chain_off: never, the way before, for tests to compare)
static int lookahead_chained;
static int lookahead_chain_off;

// Whether [start, end) is glass of one program: all frosted (kind 5), or all liquid (6), all merged or none.
static int run_all_glass(const float *f, int32_t start, int32_t end) {
  if (end <= start) return 0;
  const float *a = f + (size_t)start * MB_INST;
  int k0 = (int)(a[5] + 0.5f);
  if (k0 != 5 && k0 != 6) return 0;
  for (int32_t j = start + 1; j < end; j++) {
    const float *b = f + (size_t)j * MB_INST;
    if ((int)(b[5] + 0.5f) != k0 || (b[23] > 0.0f) != (a[23] > 0.0f)) return 0;
  }
  return 1;
}

// The boxes (x0, y0, x1, y1, points) of the adaptive states liquid glass [start, ...) of grab m updates
// (ad_collect_and_match's items: merged, the group's bounds; else each adaptive instance of its capture), at most max,
// into out; how many (max when there may be more).
static int ad_item_boxes(const float *f, int32_t start, int32_t count, const Grab *m, float *out, int max) {
  const float *a = f + (size_t)start * MB_INST;
  if ((int)(a[5] + 0.5f) != 6 || max <= 0) return 0;
  int n = 0;
  if (a[23] > 0.0f) {
    if (a[14] < -0.5f && !(a[7] <= 0.1f && a[11] < 0.12f)) {
      memcpy(out, m->gb, 4 * sizeof(float));
      n = 1;
    }
    return n;
  }
  for (int32_t i = start; i < count; i++) {
    const float *b = f + (size_t)i * MB_INST;
    if (b[20] != a[20] || (int)(b[5] + 0.5f) != 6 || b[23] > 0.0f) continue;
    if (b[14] >= -0.5f || (b[7] <= 0.1f && b[11] < 0.12f)) continue;
    if (n >= max) return max;
    out[n * 4 + 0] = fminf(b[0], b[0] + b[2]);
    out[n * 4 + 1] = fminf(b[1], b[1] + b[3]);
    out[n * 4 + 2] = fmaxf(b[0], b[0] + b[2]);
    out[n * 4 + 3] = fmaxf(b[1], b[1] + b[3]);
    n++;
  }
  return n;
}

// Whether box g (points) reaches any of `later` (2.5 pt round each: a state within 2 pt, or whose box holds it).
static int chain_reaches_later(const float *g, const float *later, int later_n) {
  // (-1: more than were listed)
  if (later_n < 0) return 1;
  for (int i = 0; i < later_n; i++) {
    const float *l = later + i * 4;
    if (g[2] >= l[0] - 2.5f && g[0] <= l[2] + 2.5f && g[3] >= l[1] - 2.5f && g[1] <= l[3] + 2.5f) return 1;
  }
  return 0;
}

// Whether any adaptive state of src[w]'s glass (ad_item_boxes) has its centre where `later` reaches (a state updated
// after it within 2 pt: what its glass reads, ad_sample, and the mask after it, ad_advance_cur_mask, may be that
// one), or it has more than can be listed.
static int chain_own_reach_later(const float *f, int32_t count, const gl_chain_src *src, int w, const float *later,
                                 int later_n) {
  float own[MB_ADAPTIVE_MAX * 4];
  int on = ad_item_boxes(f, src[w].start, count, &src[w].grab, own, MB_ADAPTIVE_MAX);
  if (on >= MB_ADAPTIVE_MAX) return 1;
  for (int k = 0; k < on; k++) {
    float cx = (own[k * 4] + own[k * 4 + 2]) * 0.5f, cy = (own[k * 4 + 1] + own[k * 4 + 3]) * 0.5f;
    float oc[4] = {cx, cy, cx, cy};
    if (chain_reaches_later(oc, later, later_n)) return 1;
  }
  return 0;
}

// An op put in c ([start, end), `type`; w: the glass of src it shows, else -1): 0 when it holds no more.
static int chain_push(gl_chain_draw *c, int type, int fast, int drawn, int32_t start, int32_t end,
                      const gl_chain_src *src, int w) {
  if (c->ops_n >= MB_CHAIN_OPS_MAX || (w >= 0 && c->ng >= MB_CHAIN_MAX)) return 0;
  gl_chain_op *o = &c->op[c->ops_n++];
  o->type = (unsigned char)type;
  o->fast = (unsigned char)fast;
  o->drawn = (unsigned char)drawn;
  o->g = -1;
  o->start = start;
  o->end = end;
  if (w >= 0) {
    o->g = (short)c->ng;
    c->start[c->ng] = src[w].start;
    c->end[c->ng] = src[w].end;
    c->grab[c->ng] = src[w].grab;
    c->bt[c->ng] = src[w].slot->bt;
    c->bw[c->ng] = src[w].slot->bw;
    c->bh[c->ng] = src[w].slot->bh;
    c->ng++;
  }
  return 1;
}

// What a capture of `box` (points) needs drawn over target_fb as it is at `from` (a capture made there, its glass's run
// first) for it to be what target_fb holds at `to`, into *c (its ops, in the frame's order): of [from, to), the glass
// of `src` (glass whose captures are made this frame, its adaptive update done) and more of the capture bound (a run of
// the same capture id further on, no other glass between: the frame draws it with that capture) that can write a pixel
// inside box, drawn; the runs of other instances the frame draws there, any of whose instances can
// (region_untouched_in_range), drawn too; where one of them is inked by what is behind it (adaptive ink), the glass
// before it shown first. How many ops draw, or -1 when it cannot be so drawn: glass whose capture is not made, a lens
// that can reach box, a blur layer, a native view, a stream's or view's picture, an image with no texture yet, bare
// adaptive words (their eased state is made after the captures: veil_run_updates), words a donor serves, ink after
// glass whose capture is not made (what it is inked by not yet known), ink that adaptive states updated after this
// capture can reach (`later`, `later_n`: the boxes of the adaptive states the lookahead may update from here on, before
// the frame draws the ink, -1 more than listed; what the ink reads, ad_sample_ink: a state within 2 pt of its centre or
// whose box holds it, and the mask it is drawn with, ad_advance_cur_mask: states within 2 pt of its glass's, the same
// only where none can reach), or more ops than it holds.
static int chain_plan(const float *f, int32_t from, int32_t to, int32_t count, int32_t pieces, const float box[4],
                      const gl_chain_src *src, int src_n, const int *donor_of, const float *later, int later_n,
                      gl_chain_draw *c) {
  c->n = c->ops_n = c->ng = c->needs_ad = 0;
  int allow = pieces > MB_TINY_FRAME_PIECES;
  c->allow_fast = allow;
  c->count = count;
  // (the glass bound as the frame draws: its capture made (known), src[state]; `shown`: its op not put in yet (-1:
  // drawn or shown already); `bound`: its capture id, as the frame's)
  int known = 0, shown = -1, bound = 0, state = -1;
  for (int32_t j = from; j < to;) {
    const float *b = f + (size_t)j * MB_INST;
    int kind = (int)(b[5] + 0.5f);
    if (kind == 12) {
      j++;
      continue;
    }
    if (kind == 14 || kind == 15) return -1;
    if (kind == 8) {
      int32_t cn = (int32_t)(b[12] + 0.5f);
      if (cn < 0) cn = 0;
      if (j + 1 + cn > count) cn = count - j - 1;
      if (!region_untouched_in_range(f, j, j + 1 + cn, count, box)) return -1;
      // (a lens drawn leaves its backdrop's map bound, and glass after it captured anew: the frame's `bound` 0)
      known = 0;
      shown = -1;
      bound = 0;
      j += 1 + cn;
      continue;
    }
    int tid = mb_inst_tid(kind, b[20]);
    if (tid < 0) {
      int32_t e = j + 1;
      while (e < to) {
        int ek = (int)(f[(size_t)e * MB_INST + 5] + 0.5f);
        if (ek == 8 || ek == 14 || ek == 15 || mb_inst_tid(ek, f[(size_t)e * MB_INST + 20]) != tid) break;
        e++;
      }
      int touches = !region_untouched_in_range(f, j, e, count, box);
      int w = -1;
      if (tid == bound) {
        // more of the capture bound (no capture made: the frame's `bound`), drawn with it, the adaptive mask on
        if (!known || src[state].tid != tid) {
          if (touches) return -1;
          known = 0;
          shown = -1;
          j = e;
          continue;
        }
        // (drawn as the frame draws it: one program, its adaptive states its capture's own, none updated after)
        if (touches && (!run_all_glass(f, j, e) ||
                        (kind == 6 && chain_own_reach_later(f, count, src, state, later, later_n))))
          return -1;
        if (shown >= 0 && !chain_push(c, MB_CHAIN_SHOWN, 0, 0, src[shown].start, src[shown].end, src, shown)) return -1;
        shown = -1;
        if (!chain_push(c, MB_CHAIN_MORE, 0, touches, j, e, src, -1)) return -1;
      } else {
        for (int si = 0; si < src_n; si++) {
          if (tid == src[si].tid && j == src[si].start && src[si].end == e) {
            w = si;
            break;
          }
        }
        bound = tid;
        if (w < 0) {
          if (touches) return -1;
          known = 0;
          shown = -1;
          j = e;
          continue;
        }
        known = 1;
        state = shown = w;
        if (touches) {
          if (kind == 6 && chain_own_reach_later(f, count, src, w, later, later_n)) return -1;
          if (!chain_push(c, MB_CHAIN_GLASS, 0, 1, j, e, src, w)) return -1;
          shown = -1;
        }
      }
      if (touches) {
        c->n++;
        if (kind == 6) c->needs_ad = 1;
      }
      j = e;
      continue;
    }
    // a run as the frame draws it (draw_into_rects): one picture, one program, one donor, rects by the rect program or
    // not
    int grp = prog_group_of(kind, b[23], b[11]);
    int fk_want = fast_kind_of(f, j, tid, kind);
    int fast = fk_want ? fast_prog_ready(fk_want, allow) : MB_FAST_NONE;
    int run_donor = donor_of ? donor_of[j] : 0;
    int32_t e = j + 1;
    while (e < pieces) {
      int k = (int)(f[(size_t)e * MB_INST + 5] + 0.5f);
      if (k == 8 || k == 14 || k == 15 || mb_inst_tid(k, f[(size_t)e * MB_INST + 20]) != tid) break;
      if (prog_group_of(k, f[(size_t)e * MB_INST + 23], f[(size_t)e * MB_INST + 11]) != grp || (gl_batch_split_kinds && k != kind)) break;
      int ek_want = fast_kind_of(f, e, tid, k);
      int ek_fast = (ek_want && fast_prog_available(ek_want, allow)) ? ek_want : MB_FAST_NONE;
      if (ek_fast != fast) break;
      if ((donor_of ? donor_of[e] : 0) != run_donor) break;
      e++;
    }
    if (e > to) return -1;
    int any = 0, inked = 0;
    for (int32_t i = j; i < e; i++) {
      const float *bi = f + (size_t)i * MB_INST;
      if (region_untouched_in_range(f, i, i + 1, count, box)) continue;
      int ki = (int)(bi[5] + 0.5f);
      if (ki == 9) return -1;
      if (inst_inked(bi)) {
        // (its adaptive centre: slots 21, 22)
        float ac[4] = {bi[21], bi[22], bi[21], bi[22]};
        if ((ki == 7 && bi[23] < 0.0f) || !known || chain_reaches_later(ac, later, later_n)) return -1;
        inked = 1;
      }
      any = 1;
    }
    if (any) {
      if (run_donor < 0 || tid > MB_STREAM_TEX || (tid > 0 && !image_tex(tid))) return -1;
      // (the adaptive mask it is drawn with: its glass's states, each the one within 2 pt of its centre)
      if (inked && chain_own_reach_later(f, count, src, state, later, later_n)) return -1;
      // (a tiny frame's rect and strip programs only where made already: the frame's choice the same then)
      if (tid == 0 && !allow && (!prog_rect || !prog_flat)) return -1;
      if (inked) {
        if (shown >= 0 && !chain_push(c, MB_CHAIN_SHOWN, 0, 0, src[shown].start, src[shown].end, src, shown)) return -1;
        shown = -1;
        c->needs_ad = 1;
      }
      if (!chain_push(c, MB_CHAIN_RUN, fast, 1, j, e, src, -1)) return -1;
      c->n++;
    }
    j = e;
  }
  return c->n;
}

// What the run [start, end) of glass sees (`pieces`: where the frame's shapes' pieces start, `r`, `g`, `b` the ground it
// was cleared to), blurred anew or as a slot keeps it; 0 when none of it shows. On a cache miss that resolves target_fb,
// also lookahead-captures subsequent spatially-independent glass groups in the same offscreen phase (batching their
// adaptive updates) so tile-based GPUs avoid extra full-screen resolves and reloads. Leaves the main programs' state.
static int capture(const float *f, int32_t start, int32_t end, int32_t count, int32_t pieces, double r, double g,
                   double b, unsigned frame_clock, const gl_pre_hit *pre_hits, int pre_hits_n, gl_pre_hit *la_hits,
                   int *la_hits_n, const gl_glass_group *groups, int groups_n, uint64_t pre_slots_gen,
                   const int *donor_of) {
  Grab m;
  int tid = (int)f[start * MB_INST + 20];
  int shows = 0;
  glass_slot *s = NULL;
  int ad_done = 0, veil_done = 0, reblurred = 0;
  last_captured_slot = NULL;
  for (int h = 0; h < pre_hits_n; h++) {
    if (pre_hits[h].tid == tid && pre_hits[h].start == start) {
      glass_slot *hs = pre_hits[h].slot;
      if (hs && hs->valid && hs->bt && hs->gen == pre_hits[h].gen) {
        m = pre_hits[h].grab;
        shows = 1;
        s = hs;
      }
      break;
    }
  }
  if (!s && la_hits && la_hits_n && *la_hits_n > 0) {
    for (int h = 0; h < *la_hits_n; h++) {
      if (la_hits[h].tid == tid && la_hits[h].start == start) {
        glass_slot *hs = la_hits[h].slot;
        if (hs && hs->bt && hs->gen == la_hits[h].gen) {
          m = la_hits[h].grab;
          shows = 1;
          s = hs;
          ad_done = la_hits[h].ad_done;
          veil_done = la_hits[h].veil_done;
          reblurred = la_hits[h].reblurred;
        }
        break;
      }
    }
  }
  int g_idx = -1;
  for (int gi = 0; gi < groups_n; gi++) {
    if (groups[gi].tid == tid && groups[gi].start == start) { g_idx = gi; break; }
  }
  double stretch_w = (floor(cur_w * cur_scale + 0.5) != fb_w) ? cur_w : 0.0;
  double stretch_h = (vhp == fb_h && floor(cur_h * cur_scale + 0.5) != fb_h) ? cur_h : 0.0;
  double key[9] = {fb_w, fb_h, cur_scale, r, g, b, over_other, stretch_w, stretch_h};
  int switched = 0;
  if (!s) {
    if (g_idx >= 0) {
      shows = groups[g_idx].has_grab;
      if (shows) m = groups[g_idx].gm;
    } else {
      shows = grab_of_with_donors(&m, f, start, end, count, donor_of);
    }
  }
  if (shows) {
    if (!s) {
      uint64_t min_gen = (g_idx >= 0 && groups[g_idx].pre_missed) ? pre_slots_gen : 0ull;
      Grab mshow;
      int pinned = mb_damage_slot(&damage_pins, start);
      if (pinned >= 0) {
        s = &slots[pinned];
        mshow = m;
      } else {
        s = slot_find(f, start, count, pieces, &m, key, min_gen, &mshow);
      }
      if (s && tid != 0) s->tid = tid;
      if (s && mshow.src_on) m = mshow;
      if (!s) {
        reblurred = 1;
        switched = 1;
        uint32_t pre_pins = 0u;
        for (int h = 0; h < pre_hits_n; h++) {
          if (pre_hits[h].start > start && pre_hits[h].slot) {
            int pi = (int)(pre_hits[h].slot - slots);
            if (pi >= 0 && pi < MB_GLASS_SLOTS) pre_pins |= (1u << pi);
          }
        }
        uint32_t prev_pre_mask = lookahead_slot_mask;
        lookahead_slot_mask |= pre_pins;
        s = slot_blur(&m, frame_clock, tid);
        if (!s) {
          lookahead_slot_mask = prev_pre_mask;
          // A speculative miss alone need not affect the frame. Only report a missing visible capture.
          if (!gl_oom_trim_pending) gl_glass_failed = 1;
          encode_missing = 1;
          kept_ok = 0;
          bd_tex = 0;
          main_state();
          return 0;
        }
        int known = !encode_missing ? under_take(f, start, count, pieces, &m, 0.0f) : 0;
        // (an image drawn under it that had no texture yet: it comes under the same instances, so this blur is not kept
        // to be shown again as theirs)
        if (known && !encode_missing) slot_keep(s, &m, key, f + (size_t)start * MB_INST);
        s->used = ++slots_clock;
        // Lookahead-capture subsequent spatially-independent glass groups while target_fb is already resolved.
        gl_ad_batch la_ad_batch[MB_ADAPTIVE_MAX];
        int la_ad_n = 0;
        // (the bare words' states eased through each capture made here, after the adaptive passes: veil_run_updates)
        typedef struct {
          int32_t st, en;
          GLuint bt;
          float map[4], uvc[4];
          int rebl;
          uint64_t cap_gen;
        } la_veil_item;
        la_veil_item la_veils[MB_LOOKAHEAD_MAX + 1];
        int la_veil_n = 0;
        {
          float map0[4], uvc0[4];
          grab_map_uvc(&m, s->bw, s->bh, map0, uvc0);
          gl_ad_pend ad_pend[MB_ADAPTIVE_MAX];
          int nu = ad_collect_and_match(f, start, end, count, &m, 1, s->gen, ad_cur_dt, ad_frame_serial, ad_pend);
          for (int k = 0; k < nu && la_ad_n < MB_ADAPTIVE_MAX; k++) {
            la_ad_batch[la_ad_n].p = ad_pend[k];
            la_ad_batch[la_ad_n].bt = s->bt;
            memcpy(la_ad_batch[la_ad_n].map, map0, sizeof map0);
            memcpy(la_ad_batch[la_ad_n].uvc, uvc0, sizeof uvc0);
            la_ad_n++;
          }
          ad_done = 1;
          if (ad_mode > 0 && veil_tex[0]) {
            la_veils[la_veil_n].st = start; la_veils[la_veil_n].en = end;
            la_veils[la_veil_n].bt = s->bt;
            memcpy(la_veils[la_veil_n].map, map0, sizeof map0);
            memcpy(la_veils[la_veil_n].uvc, uvc0, sizeof uvc0);
            la_veils[la_veil_n].rebl = 1;
            la_veils[la_veil_n].cap_gen = s->gen;
            la_veil_n++;
            veil_done = 1;
          }
        }
        uint32_t new_la_pins = 0u;
        if (!lookahead_force_off && g_idx >= 0 && la_hits && la_hits_n && groups_n > g_idx + 1) {
          int s0_idx = (int)(s - slots);
          uint32_t s0_bit = (s0_idx >= 0 && s0_idx < MB_GLASS_SLOTS) ? (1u << s0_idx) : 0u;
          uint32_t prev_la_mask = lookahead_slot_mask;
          lookahead_slot_mask |= s0_bit;
          int ad_barrier = 0;
          int la_added = 0;
          float sc = (float)cur_scale;
          // Lookahead chain: a later group's capture that glass drawn since reaches (a scroll edge's progressive blur
          // under the bar's capsules, a capsule floating over the composer) is made here too, off target_fb: its copy
          // taken now, that glass (whose captures are made: this one's, the lookahead's, its adaptive update done)
          // drawn over it in lv[0], then blurred, so the frame goes back to target_fb once rather than once more for
          // each such capture (a full-screen load and store each on a tiler). (Liquid glass so drawn reads its own
          // adaptive slot, made before: one a later capture updates after is another's, unless two glasses share a
          // centre within 2 pt.)
          gl_chain_src chain_src[MB_GLASS_GROUPS_MAX];
          int chain_src_n = 0;
          if (s->bt && run_all_glass(f, start, end)) {
            chain_src[chain_src_n].tid = tid;
            chain_src[chain_src_n].start = start;
            chain_src[chain_src_n].end = end;
            chain_src[chain_src_n].slot = s;
            chain_src[chain_src_n].grab = m;
            chain_src_n++;
          }
          for (int gj = g_idx + 1; gj < groups_n; gj++) {
            const gl_glass_group *gg = &groups[gj];
            if (!gg->has_grab || (cut_on && !grab_in_cut(&gg->gm))) continue;
            int already = 0;
            for (int h = 0; h < pre_hits_n; h++) {
              if (pre_hits[h].tid == gg->tid && pre_hits[h].start == gg->start) { already = 1; break; }
            }
            if (!already) {
              for (int h = 0; h < *la_hits_n; h++) {
                if (la_hits[h].tid == gg->tid && la_hits[h].start == gg->start) {
                  already = 1;
                  if (gg->skind == 6 && !la_hits[h].ad_done) ad_barrier = 1;
                  // (glass an earlier lookahead captured, its blur still there, its adaptive update done: drawn in a
                  // chain too)
                  glass_slot *hs = la_hits[h].slot;
                  if (la_hits[h].ad_done && hs && hs->bt && hs->gen == la_hits[h].gen &&
                      chain_src_n < MB_GLASS_GROUPS_MAX && run_all_glass(f, gg->start, gg->end)) {
                    int hi = (int)(hs - slots);
                    if (hi >= 0 && hi < MB_GLASS_SLOTS && ((lookahead_slot_mask | donor_slot_mask) & (1u << hi))) {
                      chain_src[chain_src_n].tid = gg->tid;
                      chain_src[chain_src_n].start = gg->start;
                      chain_src[chain_src_n].end = gg->end;
                      chain_src[chain_src_n].slot = hs;
                      chain_src[chain_src_n].grab = la_hits[h].grab;
                      chain_src_n++;
                    }
                  }
                  break;
                }
              }
            }
            if (already) continue;
            if (*la_hits_n >= MB_GLASS_GROUPS_MAX || la_added >= MB_LOOKAHEAD_MAX ||
                mb_popcount32(damage_pins.mask | donor_slot_mask | lookahead_slot_mask) >= MB_GLASS_SLOTS - MB_MAX_DONORS - 1) break;
            float box[4] = {(float)gg->gm.px0 / sc, (float)(gg->gm.top - (gg->gm.pb0 + gg->gm.h)) / sc,
                            (float)(gg->gm.px0 + gg->gm.w) / sc, (float)(gg->gm.top - gg->gm.pb0) / sc};
            gl_chain_draw chain;
            chain.n = chain.ops_n = chain.needs_ad = 0;
            if (!region_untouched_in_range(f, start, gg->start, count, box)) {
              // (the adaptive states of liquid glass the lookahead may update from here on, before the frame draws
              // what the chain would: its own, the groups' after it; each where ad_collect_and_match puts it)
              float later[MB_GLASS_GROUPS_MAX * 4];
              int later_n = 0;
              for (int gl = gj; gl < groups_n && later_n >= 0; gl++) {
                if (groups[gl].skind != 6 || !groups[gl].has_grab) continue;
                int room = MB_GLASS_GROUPS_MAX - later_n;
                int got = ad_item_boxes(f, groups[gl].start, count, &groups[gl].gm, later + later_n * 4, room);
                later_n = got >= room ? -1 : later_n + got;
              }
              // (in a part drawn again (cut_on) too: the chain drawn within the part alone, chain_draw_into_lv0; and
              // with no glass to show (src_n 0: chain_plan reads none of src then, the glass it meets left out))
              int cn = !lookahead_chain_off
                           ? chain_plan(f, start, gg->start, count, pieces, box, chain_src, chain_src_n, donor_of,
                                        later, later_n, &chain)
                           : -1;
              if (cn <= 0) {
                if (gg->skind == 6) ad_barrier = 1;
                continue;
              }
            }
            uint64_t mg = gg->pre_missed ? pre_slots_gen : 0ull;
            Grab gshow;
            glass_slot *sj = slot_find(f, gg->start, count, pieces, &gg->gm, key, mg, &gshow);
            if (sj && gg->tid != 0) sj->tid = gg->tid;
            int sj_rebl = 0;
            if (!sj) gshow = gg->gm;
            if (!sj) {
              sj_rebl = 1;
              // (liquid glass and adaptive ink drawn in the chain read the adaptive state: the updates gathered so far,
              // the glass's own among them, made first; each slot's row is its own, so the batch split is the same as
              // one)
              if (chain.n > 0 && chain.needs_ad && la_ad_n > 0) {
                ad_run_updates_batch(la_ad_batch, la_ad_n, ad_cur_dt);
                la_ad_n = 0;
              }
              blur_chain = chain.n > 0 ? &chain : NULL;
              sj = slot_blur(&gg->gm, frame_clock, gg->tid);
              blur_chain = NULL;
              if (!sj) break;  // leave this group to capture in draw order, releasing temporary pins below
              if (chain.n > 0) lookahead_chained++;
              int knownj = !encode_missing ? under_take(f, gg->start, count, pieces, &gg->gm, 0.0f) : 0;
              if (knownj && !encode_missing) slot_keep(sj, &gg->gm, key, f + (size_t)gg->start * MB_INST);
              sj->used = ++slots_clock;
              lookahead_batched++;
            }
            int sj_idx = (int)(sj - slots);
            if (sj_idx >= 0 && sj_idx < MB_GLASS_SLOTS) {
              uint32_t sj_bit = (1u << sj_idx);
              lookahead_slot_mask |= sj_bit;
              new_la_pins |= sj_bit;
            }
            int sj_ad_done = 0, sj_veil_done = 0;
            float mapj[4], uvcj[4];
            grab_map_uvc(&gshow, sj->bw, sj->bh, mapj, uvcj);
            if (gg->skind == 6 && !ad_barrier && ad_mode > 0 && ad_cur_dt >= 0.0) {
              int ad_used = 0;
              for (int ai = 0; ai < MB_ADAPTIVE_MAX; ai++) {
                if (ad_slots[ai].active && ad_slots[ai].seen_serial == ad_frame_serial) ad_used++;
              }
              const float *ga = f + (size_t)gg->start * MB_INST;
              int gg_ad_need = 0;
              if (ga[23] > 0.0f) {
                if (ga[14] < -0.5f && !(ga[7] <= 0.1f && ga[11] < 0.12f)) gg_ad_need = 1;
              } else {
                for (int32_t ii = gg->start; ii < count && gg_ad_need < MB_ADAPTIVE_MAX; ii++) {
                  const float *bi = f + (size_t)ii * MB_INST;
                  if (bi[20] != ga[20]) continue;
                  if ((int)(bi[5] + 0.5f) != 6 || bi[23] > 0.0f) continue;
                  if (bi[14] < -0.5f && !(bi[7] <= 0.1f && bi[11] < 0.12f)) gg_ad_need++;
                }
              }
              if (ad_used + gg_ad_need <= MB_ADAPTIVE_MAX) {
                gl_ad_pend tmp[MB_ADAPTIVE_MAX];
                int nu = ad_collect_and_match(f, gg->start, gg->end, count, &gshow, sj_rebl, sj->gen, ad_cur_dt, ad_frame_serial, tmp);
                if (nu > 0) {
                  int sid_clash = (la_ad_n + nu > MB_ADAPTIVE_MAX);
                  for (int k = 0; k < nu && !sid_clash; k++) {
                    for (int p = 0; p < la_ad_n; p++) {
                      if (la_ad_batch[p].p.sid == tmp[k].sid) { sid_clash = 1; break; }
                    }
                  }
                  if (sid_clash && la_ad_n > 0) {
                    ad_run_updates_batch(la_ad_batch, la_ad_n, ad_cur_dt);
                    la_ad_n = 0;
                  }
                  for (int k = 0; k < nu && la_ad_n < MB_ADAPTIVE_MAX; k++) {
                    la_ad_batch[la_ad_n].p = tmp[k];
                    la_ad_batch[la_ad_n].bt = sj->bt;
                    memcpy(la_ad_batch[la_ad_n].map, mapj, sizeof mapj);
                    memcpy(la_ad_batch[la_ad_n].uvc, uvcj, sizeof uvcj);
                    la_ad_n++;
                  }
                }
                sj_ad_done = 1;
              } else {
                ad_barrier = 1;
              }
            } else if (gg->skind == 5) {
              sj_ad_done = 1;
            }
            if (ad_mode > 0 && veil_tex[0] && la_veil_n <= MB_LOOKAHEAD_MAX) {
              la_veils[la_veil_n].st = gg->start; la_veils[la_veil_n].en = gg->end;
              la_veils[la_veil_n].bt = sj->bt;
              memcpy(la_veils[la_veil_n].map, mapj, sizeof mapj);
              memcpy(la_veils[la_veil_n].uvc, uvcj, sizeof uvcj);
              la_veils[la_veil_n].rebl = sj_rebl;
              la_veils[la_veil_n].cap_gen = sj->gen;
              la_veil_n++;
              sj_veil_done = 1;
            }
            gl_pre_hit *lh = &la_hits[(*la_hits_n)++];
            lh->tid = gg->tid;
            lh->start = gg->start;
            lh->slot = sj;
            lh->gen = sj->gen;
            lh->grab = gshow;
            lh->ad_done = sj_ad_done;
            lh->veil_done = sj_veil_done;
            lh->reblurred = sj_rebl;
            la_added++;
            if (sj_ad_done && sj->bt && chain_src_n < MB_GLASS_GROUPS_MAX && run_all_glass(f, gg->start, gg->end)) {
              chain_src[chain_src_n].tid = gg->tid;
              chain_src[chain_src_n].start = gg->start;
              chain_src[chain_src_n].end = gg->end;
              chain_src[chain_src_n].slot = sj;
              chain_src[chain_src_n].grab = lh->grab;
              chain_src_n++;
            }
          }
          // Release temporary pin on s0 (keep any pins that were already set + new lookahead pins).
          lookahead_slot_mask = (lookahead_slot_mask & ~s0_bit) | ((prev_la_mask | new_la_pins) & s0_bit);
        }
        lookahead_slot_mask = (lookahead_slot_mask & ~pre_pins) | ((prev_pre_mask | new_la_pins) & pre_pins);
        if (la_ad_n > 0) ad_run_updates_batch(la_ad_batch, la_ad_n, ad_cur_dt);
        for (int vi = 0; vi < la_veil_n; vi++) {
          veil_run_updates(f, la_veils[vi].st, la_veils[vi].en, count, la_veils[vi].bt, la_veils[vi].map,
                           la_veils[vi].uvc, la_veils[vi].rebl, la_veils[vi].cap_gen,
                           ad_cur_dt, ad_frame_serial, donor_of);
        }
      }
    }
    last_captured_slot = s;
    kept_ok = s->valid;
    slot_show(&m, s);
    if (!ad_done) {
      gl_ad_pend ad_pend[MB_ADAPTIVE_MAX];
      int ad_n_upd = ad_collect_and_match(f, start, end, count, &m, reblurred, s->gen, ad_cur_dt, ad_frame_serial, ad_pend);
      if (ad_n_upd > 0) {
        switched = 1;
        ad_run_updates(ad_pend, ad_n_upd, ad_cur_dt);
      }
    }
    if (!veil_done) {
      if (veil_run_updates(f, start, end, count, bd_tex, gmap, guvc, reblurred, s->gen, ad_cur_dt,
                           ad_frame_serial, donor_of))
        switched = 1;
    }
    ad_fill_uniforms();
  }
  if (switched) {
    main_state();
  } else if (shows) {
    glActiveTexture(GL_TEXTURE5);
    glBindTexture(GL_TEXTURE_2D, ad_tex[ad_cur] ? ad_tex[ad_cur] : stand_tex);
    glActiveTexture(GL_TEXTURE6);
    glBindTexture(GL_TEXTURE_2D, veil_tex[veil_cur] ? veil_tex[veil_cur] : stand_tex);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, bd_tex ? bd_tex : stand_tex);
    prog_gen++;
  }
  return shows;
}

// The program of `group` (MB_PROG_*: prog_group_of) used, made on first use, its uniforms set if they changed since it
// was last.
static float drawing_blur_layer(void) {
  if (target_fb) for (int i = 0; i < MB_BLUR_LAYERS; i++) if (bl_lv[i].fb == target_fb) return 1.0f;
  return 0.0f;
}

static int use_kprog(kprog *k) {
  prog_cur = k;
  int need_all = (k->gen != prog_gen);
  int need_ad_cur = (k->ad_cur >= 0 && k->ad_cur_sent != ad_cur_mask);
  if (prog_now == k->p && !need_all && !need_ad_cur) return 1;
  if (prog_now != k->p) {
    prog_now = k->p;
    gl_use(k->p);
  }
  if (!need_all) {
    if (need_ad_cur) {
      k->ad_cur_sent = ad_cur_mask;
      glUniform1i(k->ad_cur, (int)ad_cur_mask);
    }
    return 1;
  }
  k->gen = prog_gen;
  if (k->vp >= 0) glUniform2f(k->vp, cur_vpw > 0.0f ? cur_vpw : (float)cur_w, cur_vph > 0.0f ? cur_vph : (float)cur_h);
  if (k->origin >= 0) glUniform2f(k->origin, cur_ox, cur_oy);
  if (k->scale >= 0) glUniform1f(k->scale, (float)cur_scale);
  if (k->top >= 0) glUniform1f(k->top, cur_lens_ph > 0 ? (float)cur_lens_ph : (float)(vy0 + vhp));
  if (k->fc >= 0) glUniform3f(k->fc, cur_fcx, cur_fcy, drawing_blur_layer());
  if (k->map >= 0) glUniform4fv(k->map, 1, gmap);
  if (k->uvc >= 0) glUniform4fv(k->uvc, 1, guvc);
  if (k->gb >= 0) glUniform4fv(k->gb, 1, ggb);
  if (k->shape >= 0) glUniform4fv(k->shape, 8, gshape);
  if (k->rad >= 0) glUniform4fv(k->rad, 8, grad);
  if (k->n >= 0) glUniform1i(k->n, gn);
  if (k->through >= 0) glUniform1f(k->through, gthrough);
  if (k->prog_half >= 0) glUniform1f(k->prog_half, gprog_half);
  if (k->glight >= 0) {
    float a = g_light_angle;
    glUniform2f(k->glight, cosf(a), sinf(a));
  }
  if (k->ad_box >= 0) glUniform4fv(k->ad_box, MB_ADAPTIVE_MAX, gad_box);
  if (k->ad_n >= 0) glUniform1i(k->ad_n, gad_n);
  if (k->ad_cur >= 0) {
    k->ad_cur_sent = ad_cur_mask;
    glUniform1i(k->ad_cur, (int)ad_cur_mask);
  }
  return 1;
}

static int use_prog(int group) {
  int g = group >= 0 && group < MB_PROGS ? group : MB_PROG_UI;
  kprog *k = &progs[g];
  // (made on first use: gl_setup compiles none)
  if (!k->p) {
    *k = make_prog(g);
    if (!k->p && g == MB_PROG_LIQUID_PLAIN) {
      // The general single-liquid program also draws every non-droplet.
      k = &progs[MB_PROG_LIQUID_SINGLE];
      if (!k->p) *k = make_prog(MB_PROG_LIQUID_SINGLE);
    }
    if (!k->p) {
      if (g == MB_PROG_FROSTED || g == MB_PROG_LIQUID_MERGED || g == MB_PROG_LIQUID_SINGLE ||
          g == MB_PROG_LIQUID_PLAIN) gl_glass_failed = 1;
      encode_missing = 1;
      return 0;
    }
  }
  return use_kprog(k);
}

static int use_glass_run_prog(const float *f, int32_t start, int32_t end, int allow_fast_compile) {
  if (fast_rect_enabled() && !gl_liquid_plain_off && !gl_liquid_fast_off &&
      gthrough <= 0.5f && cur_ox == 0.0f && cur_oy == 0.0f && !prog_failed[MB_SLOT_LIQUID_FAST]) {
    int ok = 1;
    for (int32_t j = start; j < end; j++) {
      if (!is_simple_liquid_fast(f, j)) { ok = 0; break; }
    }
    if (ok) {
      ensure_prog_liquid_fast_impl(allow_fast_compile ? 0 : 2);
      if (prog_liquid_fast.p) return use_kprog(&prog_liquid_fast);
    }
  }
  return use_prog(glass_run_prog(f, start, end));
}

static void main_bindings(void);

// the main programs' state (after the passes)
static void main_state(void) {
  gl_bind_fb(GL_FRAMEBUFFER, target_fb);
  glViewport(0, vy0, fb_w, vhp);
  if (cut_on) {
    glEnable(GL_SCISSOR_TEST);
    glScissor(cut[0], cut[1], cut[2], cut[3]);
  } else {
    glDisable(GL_SCISSOR_TEST);
  }
  main_bindings();
}

// what the main programs draw with, whichever framebuffer they draw into: blending, the instances, the textures
static void main_bindings(void) {
  glEnable(GL_BLEND);
  glBindVertexArray(vao);
  glActiveTexture(GL_TEXTURE7);
  glBindTexture(GL_TEXTURE_2D, inst_tex ? inst_tex : stand_tex);
  glActiveTexture(GL_TEXTURE5);
  glBindTexture(GL_TEXTURE_2D, ad_tex[ad_cur] ? ad_tex[ad_cur] : stand_tex);
  glActiveTexture(GL_TEXTURE6);
  glBindTexture(GL_TEXTURE_2D, veil_tex[veil_cur] ? veil_tex[veil_cur] : stand_tex);
  glActiveTexture(GL_TEXTURE4);
  glBindTexture(GL_TEXTURE_2D_ARRAY, catlas ? catlas : stand_catlas);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D_ARRAY, atlas);
  glActiveTexture(GL_TEXTURE2);
  glBindTexture(GL_TEXTURE_2D, bd_tex ? bd_tex : stand_tex);
  // (the programs' uniforms as they are now: each set again as it is next used; none made here: each run uses its own
  // program first, so a frame never compiles one it does not draw with)
  prog_gen++;
  prog_cur = NULL;
  prog_now = 0;
  gl_use(0);
}

// The frame presented last, kept (in fbuf): its instances and its ground, drawn again as a native view's picture
// changes (Android's Native.redraw), the app not asked.
static int32_t kept_count;
// The summary belongs to the kept buffer. Direct draws of other buffers have no summary.
static uint32_t kept_scan_flags = ~0u;
static uint32_t active_scan_flags = ~0u;
static double kept_r, kept_g, kept_b;
static void draw_kept(void);

static void canvas_shown(void);

// Whether the frame kept draws a native view's picture into the canvas (Android's views, Linux's players): what it
// shows changes under the same instances, so the frame is drawn whole.
static int views_drawn_in(void) {
  if (!(active_scan_flags & MB_SCAN_POS_TEX)) return 0;
  for (int32_t i = 0; i < kept_count; i++) {
    int k = (int)(fbuf[i * MB_INST + 5] + 0.5f);
    int tid = mb_inst_tid(k, fbuf[i * MB_INST + 20]);
    if (tid <= MB_VIEW_TEX || tid > MB_LAYER_TEX) continue;
#ifdef MB_VIEWS_UNDER
    if (view_under(tid)) continue;
#endif
    return 1;
  }
  return 0;
}

// Physical-pixel offscreen tile layers (MB_LAYER_TEX + id): lazily allocated GL_RGBA8 texture + FBO.
typedef struct {
  int32_t id;
  GLuint tex;
  GLuint fb;
  int pw, ph;
  int is_f16, mipmaps;
  int f16_oom, top_down;
} MBOffLayer;
static MBOffLayer *gl_layers;
static int gl_layers_n, gl_layers_cap;

typedef struct {
  int32_t id;
  char *src;
  GLuint prog;
  GLint u_res, u_data, u_flip, u_tex[4];
} MBGlCustomShader;
static MBGlCustomShader *gl_shaders;
static int gl_shaders_n, gl_shaders_cap;
static GLuint gl_shader_vao;
static int gl_f16_rt_ok = -1;
static GLuint gl_mesh_prog;
static GLuint gl_mesh_vao, gl_mesh_vbo, gl_mesh_ibo;
static GLint gl_mesh_u_view = -1, gl_mesh_u_sel1 = -1, gl_mesh_u_sel2 = -1;
static GLint gl_mesh_u_tint = -1, gl_mesh_u_params = -1, gl_mesh_u_flip = -1;
static GLint gl_mesh_u_t0 = -1, gl_mesh_u_t1 = -1;

static MBOffLayer *gl_layer_find(int id) {
  for (int i = 0; i < gl_layers_n; i++)
    if (gl_layers[i].id == id) return &gl_layers[i];
  return NULL;
}

static GLuint mb_layer_gl_tex(int id) {
  MBOffLayer *l = gl_layer_find(id);
  return l ? l->tex : 0;
}

static int mb_layer_gl_dims(int id, int *w, int *h) {
  MBOffLayer *l = gl_layer_find(id);
  if (!l || !l->tex || l->pw <= 0 || l->ph <= 0) return 0;
  *w = l->pw;
  *h = l->ph;
  return 1;
}

static int flip_layer_instances(float *buf, int32_t count, int only_tid);
#ifdef MB_HOST_THREADS
#define MB_GL3D_SYNC gl_sync
#endif
#ifdef MB_GL3D_SYNC
static int kept_layer_uvs_flipped;
#endif
// Offscreen layer `id`'s pixels changed (or may have, where a write failed midway): every path that writes one ends
// here. What was drawn from it is of no use any more, the kept canvas and the run of surface_part, which draws in part
// over a layer only while this is so.
static void layer_changed(int32_t id) {
  slots_invalidate_layer(id);
  canvas_invalidate();
  surface_run.layer_written = 1;
#ifdef MB_LAYER_CHANGED_OTHER_WINDOWS
  MB_LAYER_CHANGED_OTHER_WINDOWS();
#endif
}

#include "gles_gpu3d.h"

static void gl_layers_lost(void) {
  if (gl3d_top_count) {
    for (int i = 0; i < gl_layers_n; i++) gl3d_rows(&gl_layers[i], 0);
  }
  gl3d_lost();
  free(gl_layers);
  gl_layers = NULL;
  gl_layers_n = gl_layers_cap = 0;
  for (int i = 0; i < gl_shaders_n; i++) {
    gl_shaders[i].prog = 0;
  }
  gl_shader_vao = 0;
  gl_f16_rt_ok = -1;
  gl_mesh_prog = 0;
  gl_mesh_vao = gl_mesh_vbo = gl_mesh_ibo = 0;
}

static void gl_layer_destroy(int32_t id) {
  for (int i = 0; i < gl_layers_n; i++) {
    if (gl_layers[i].id != id) continue;
    gl3d_layer_written_2d(&gl_layers[i]);
    if (gl_layers[i].fb) glDeleteFramebuffers(1, &gl_layers[i].fb);
    if (gl_layers[i].tex) glDeleteTextures(1, &gl_layers[i].tex);
    gl_layers[i] = gl_layers[--gl_layers_n];
    layer_changed(id);
    return;
  }
}

static int32_t gl_layer_read_rgba(int32_t id, uint8_t *out, int32_t max_len) {
  if (id <= 0 || !out || max_len <= 0) return 0;
  MBOffLayer *L = NULL;
  for (int i = 0; i < gl_layers_n; i++) {
    if (gl_layers[i].id == id) {
      L = &gl_layers[i];
      break;
    }
  }
  if (!L || !L->fb || L->pw <= 0 || L->ph <= 0) return 0;
  int w = L->pw, h = L->ph;
  if ((size_t)w > (size_t)INT32_MAX / 4u / (size_t)h) return 0;
  size_t row_bytes = (size_t)w * 4u;
  size_t need = row_bytes * (size_t)h;
  if ((size_t)max_len < need) return 0;

  GLint prev_rfb = 0, prev_align = 4;
  glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prev_rfb);
  glGetIntegerv(GL_PACK_ALIGNMENT, &prev_align);
  gl_bind_fb(GL_READ_FRAMEBUFFER, L->fb);
  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  gl_drain_errors();

  int ok = 0;
  if (L->is_f16) {
    float *tmp = (float *)malloc(need * sizeof(float));
    if (tmp) {
      glReadPixels(0, 0, w, h, GL_RGBA, GL_FLOAT, tmp);
      GLenum rerr = glGetError();
      if (rerr == GL_NO_ERROR) {
        for (int y = 0; y < h; y++) {
          const float *s = tmp + (size_t)(L->top_down ? y : h - 1 - y) * row_bytes;
          uint8_t *d = out + (size_t)y * row_bytes;
          for (size_t i = 0; i < row_bytes; i++) {
            float v = s[i];
            d[i] = !(v > 0.0f) ? 0 : (v >= 1.0f ? 255 : (uint8_t)(v * 255.0f + 0.5f));
          }
        }
        ok = 1;
      } else if (rerr == GL_OUT_OF_MEMORY) {
        gl_record_oom();
      }
      free(tmp);
    }
  } else {
    uint8_t *tmp = (uint8_t *)malloc(need);
    if (tmp) {
      glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, tmp);
      GLenum rerr = glGetError();
      if (rerr == GL_NO_ERROR) {
        for (int y = 0; y < h; y++) {
          memcpy(out + (size_t)y * row_bytes, tmp + (size_t)(L->top_down ? y : h - 1 - y) * row_bytes, row_bytes);
        }
        ok = 1;
      } else if (rerr == GL_OUT_OF_MEMORY) {
        gl_record_oom();
      }
      free(tmp);
    }
  }
  glPixelStorei(GL_PACK_ALIGNMENT, prev_align > 0 ? prev_align : 4);
  gl_bind_fb(GL_READ_FRAMEBUFFER, (GLuint)prev_rfb);
  return ok ? (int32_t)need : 0;
}

#ifdef MB_GLES_TEST_HOOKS
// (gl_layer_upload_rgba's next `n` new layer textures refused, as a driver out of memory would)
static int gl_test_fail_layer_alloc;
#endif
// Uploads `pw` x `ph` top-down, tightly packed RGBA8 pixels (premultiplied alpha, as the layer's samplers and
// gl_layer_read_rgba take them) into layer `id`, made or remade as a GL_RGBA8 texture + FBO of that size; a float16
// layer is refused. A layer of the same size with a mip chain keeps it, made again from the pixels. GL keeps row 0 at
// the bottom (as a layer drawn into its FBO has it), so the rows go in bottom-up; gl_layer_read_rgba flips them back.
static int32_t gl_layer_upload_rgba(int32_t id, int32_t pw, int32_t ph, const uint8_t *rgba, int32_t len) {
  if (id <= 0 || pw <= 0 || ph <= 0 || pw > 16384 || ph > 16384 || !rgba || len <= 0) return 0;
  size_t row_bytes = (size_t)pw * 4u;
  size_t need = row_bytes * (size_t)ph;
  if ((size_t)len < need) return 0;
  MBOffLayer *L = NULL;
  for (int i = 0; i < gl_layers_n; i++) {
    if (gl_layers[i].id == id) {
      L = &gl_layers[i];
      break;
    }
  }
  if (L && L->tex && L->is_f16) return 0;
  int same = L && L->fb && L->tex && L->pw == pw && L->ph == ph;
  if (!same) {
    GLint max_tex = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_tex);
    if (max_tex <= 0 || pw > max_tex || ph > max_tex) return 0;
  }
  uint8_t *flipped = (uint8_t *)malloc(need);
  if (!flipped) return 0;
  for (int32_t y = 0; y < ph; y++) {
    memcpy(flipped + (size_t)y * row_bytes, rgba + (size_t)(ph - 1 - y) * row_bytes, row_bytes);
  }
  GLint prev_draw_fb = 0, prev_tex = 0, prev_unpack_buf = 0, prev_align = 4, prev_row_len = 0, prev_skip_rows = 0,
        prev_skip_px = 0;
  glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prev_draw_fb);
  glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
  glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &prev_unpack_buf);
  glGetIntegerv(GL_UNPACK_ALIGNMENT, &prev_align);
  glGetIntegerv(GL_UNPACK_ROW_LENGTH, &prev_row_len);
  glGetIntegerv(GL_UNPACK_SKIP_ROWS, &prev_skip_rows);
  glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &prev_skip_px);
  gl_drain_errors();
  glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
  glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
  glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
  int ok = 1;
  GLuint ntex = 0, nfb = 0;
  if (same) {
    glBindTexture(GL_TEXTURE_2D, L->tex);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, pw, ph, GL_RGBA, GL_UNSIGNED_BYTE, flipped);
    if (L->mipmaps) glGenerateMipmap(GL_TEXTURE_2D);
  } else {
    // (the new texture + FBO are made, filled and checked before the layer's entry changes: a refused one leaves the
    // layer as it was)
#ifdef MB_GLES_TEST_HOOKS
    if (gl_test_fail_layer_alloc > 0) {
      gl_test_fail_layer_alloc--;
      ok = 0;
    }
#endif
    if (ok) {
      glGenTextures(1, &ntex);
      glBindTexture(GL_TEXTURE_2D, ntex);
      glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, pw, ph);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, pw, ph, GL_RGBA, GL_UNSIGNED_BYTE, flipped);
      glGenFramebuffers(1, &nfb);
      gl_bind_fb(GL_DRAW_FRAMEBUFFER, nfb);
      glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ntex, 0);
      if (glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) ok = 0;
      gl_bind_fb(GL_DRAW_FRAMEBUFFER, (GLuint)prev_draw_fb);
    }
  }
  GLenum err = glGetError();
  if (err != GL_NO_ERROR) {
    if (err == GL_OUT_OF_MEMORY) gl_record_oom();
    gl_drain_errors();
    ok = 0;
  }
  glPixelStorei(GL_UNPACK_ALIGNMENT, prev_align > 0 ? prev_align : 4);
  glPixelStorei(GL_UNPACK_ROW_LENGTH, prev_row_len);
  glPixelStorei(GL_UNPACK_SKIP_ROWS, prev_skip_rows);
  glPixelStorei(GL_UNPACK_SKIP_PIXELS, prev_skip_px);
  glBindBuffer(GL_PIXEL_UNPACK_BUFFER, (GLuint)prev_unpack_buf);
  free(flipped);
  if (!same) {
    if (ok && !L) {
      if (gl_layers_n == gl_layers_cap) {
        int ncap = gl_layers_cap ? gl_layers_cap * 2 : 16;
        MBOffLayer *grown = (MBOffLayer *)realloc(gl_layers, (size_t)ncap * sizeof(MBOffLayer));
        if (grown) {
          gl_layers = grown;
          gl_layers_cap = ncap;
        } else {
          ok = 0;
        }
      }
      if (ok) {
        L = &gl_layers[gl_layers_n++];
        memset(L, 0, sizeof *L);
        L->id = id;
      }
    }
    if (!ok) {
      if (nfb) glDeleteFramebuffers(1, &nfb);
      if (ntex) glDeleteTextures(1, &ntex);
      if ((GLuint)prev_tex == ntex) prev_tex = 0;
    } else {
      gl3d_layer_written_2d(L);
      if ((GLuint)prev_tex == L->tex) prev_tex = 0;
      if (L->fb) glDeleteFramebuffers(1, &L->fb);
      if (L->tex) glDeleteTextures(1, &L->tex);
      L->fb = nfb;
      L->tex = ntex;
      L->pw = pw;
      L->ph = ph;
      L->is_f16 = L->mipmaps = 0;
    }
  }
  glBindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);
  if (!ok) {
    if (same) layer_changed(id); // (its own texture, taken in part perhaps)
    return 0;
  }
  gl3d_layer_written_2d(L);
  layer_changed(id);
  return 1;
}

// GLES3 FBOs have Y=0 at the bottom, whereas callers supply top-down UV coordinates for kind == 4 / 17 layer samples.
// A new list uses each layer's current row order. A kept list already has
// those flips applied, so toggle only the layer whose orientation changed.
static int flip_layer_instances(float *buf, int32_t count, int only_tid) {
  int changed = 0;
  for (int32_t i = 0; i < count; i++) {
    size_t b = (size_t)i * MB_INST;
    int k = (int)(buf[b + 5] + 0.5f);
    if (k != 4 && k != 17) continue;
    int tid = (int)buf[b + 20];
    if (only_tid ? tid == only_tid : gl_layer_flip(tid)) {
      buf[b + 13] = 1.0f - buf[b + 13];
      buf[b + 15] = -buf[b + 15];
      changed = 1;
    }
  }
  return changed;
}

static void flip_layer_uvs(float *buf, int32_t count) {
  if (gl_layers_n) flip_layer_instances(buf, count, 0);
}

// A frame presented (the host's mb_host_present, its glyphs in the atlases first): kept as floats, its groups' headers
// drawn out (groups.h), and drawn. A frame drawn whole (nothing said of its parts, all of it said, a picture missing
// from the last, a native view's picture in it) goes straight onto target_fb: through the canvas it would be drawn
// whole there and blitted again, every pixel read and written twice more (45 MB a frame of a fold's screen as a list
// scrolls), and a tiler's frame drawn whole on its chip is written out once. Glass reads what is drawn under it out of
// target_fb as well (capture: the surface's own framebuffer is read as GLES 3 reads any, its rows and the app's part,
// vy0 and vhp, the same). The canvas then holds no frame (canvas_ok): the first frame drawn in part after it is drawn
// whole into the canvas and shown, those after only the parts that differ.
static void gl_present_kept(int32_t count, double r, double g, double b);

// The floats a frame of `count` instances needs (`fbuf`'s room): its instances, its ground after them, and a row of
// the shapes' pieces more (segs_upload reads whole rows).
static size_t gl_frame_floats(int32_t count) {
  return (size_t)(count > 0 ? count : 0) * MB_INST + 2 * MB_INST;
}

static void gl_present(const float *buf, int32_t count, double r, double g, double b) {
  size_t n = gl_frame_floats(count);
  if (fcap < n) {
    fcap = n * 2;
    fbuf = (float *)realloc(fbuf, fcap * sizeof(float));
  }
  count = mb_groups_floats_scan(fbuf, buf, count, mb_groups_cull_at(cur_scale), &kept_scan_flags);
  if (kept_scan_flags & MB_SCAN_POS_TEX) flip_layer_uvs(fbuf, count);
  gl_present_kept(count, r, g, b);
}

static int32_t gl_layer_render(int32_t id, int32_t pw, int32_t ph, double scale, const float *inst, int32_t count) {
  if (id <= 0 || pw <= 0 || ph <= 0 || !(scale > 0) || count < 0 || (count > 0 && !inst)) return 0;
  MBOffLayer *L = NULL;
  for (int i = 0; i < gl_layers_n; i++) {
    if (gl_layers[i].id == id) {
      L = &gl_layers[i];
      break;
    }
  }
  if (!L) {
    if (gl_layers_n == gl_layers_cap) {
      int ncap = gl_layers_cap ? gl_layers_cap * 2 : 16;
      MBOffLayer *grown = (MBOffLayer *)realloc(gl_layers, (size_t)ncap * sizeof(MBOffLayer));
      if (!grown) return 0;
      gl_layers = grown;
      gl_layers_cap = ncap;
    }
    L = &gl_layers[gl_layers_n++];
    memset(L, 0, sizeof *L);
    L->id = id;
  }
  // (before the layer is touched: refused, it stays as it was)
  size_t need = gl_frame_floats(count);
  float *lf = (float *)malloc(need * sizeof(float));
  if (!lf) return 0;
  GLint prev_fb = 0;
  glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fb);
  if (!L->fb || L->pw != pw || L->ph != ph || L->is_f16 != 0 || L->mipmaps) {
    gl3d_layer_written_2d(L);
    if (L->fb) glDeleteFramebuffers(1, &L->fb);
    if (L->tex) glDeleteTextures(1, &L->tex);
    L->fb = L->tex = 0;
    L->mipmaps = 0;
    L->f16_oom = 0;
    L->pw = L->ph = 0;
    L->is_f16 = 0;
    glGenTextures(1, &L->tex);
    glBindTexture(GL_TEXTURE_2D, L->tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, pw, ph);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &L->fb);
    gl_bind_fb(GL_FRAMEBUFFER, L->fb);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, L->tex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      glDeleteFramebuffers(1, &L->fb);
      glDeleteTextures(1, &L->tex);
      L->fb = L->tex = 0;
      gl_bind_fb(GL_FRAMEBUFFER, (GLuint)prev_fb);
      gl_drain_errors();
      free(lf);
      layer_changed(id);
      return 0;
    }
    L->pw = pw;
    L->ph = ph;
  }
  uint32_t layer_sf = 0;
  if (count > 0) {
    count = mb_groups_floats_scan(lf, inst, count, mb_groups_cull_at(scale), &layer_sf);
    if (layer_sf & MB_SCAN_POS_TEX) flip_layer_uvs(lf, count);
  }
  gl3d_layer_written_2d(L);
  float *kf = fbuf;
  size_t kc = fcap;
  int32_t kn = kept_count;
  uint32_t saved_kept = kept_scan_flags, saved_active = active_scan_flags;
  double kr = kept_r, kg = kept_g, kb = kept_b;
  int kfw = fb_w, kfh = fb_h;
  double kw = cur_w, kh = cur_h, ks = cur_scale;
  int prev_over = over_other;
  int prev_in_layer = in_layer_render;
  fbuf = lf;
  fcap = need;
  kept_count = count;
  kept_scan_flags = active_scan_flags = layer_sf;
  kept_r = kept_g = kept_b = 0.0;
  fb_w = pw;
  fb_h = ph;
  cur_scale = scale;
  cur_w = (double)pw / scale;
  cur_h = (double)ph / scale;
  over_other = 1;
  in_layer_render = 1;
  int prev_ad_mode = ad_mode;
  // (a picture of the window's frame shown, at its size and scale: its adaptive glass and bare words as the window's
  // state has them now, read only; any other layer stateless, a subtree's of the same size too)
  int whole_window = id >= MB_FRAME_SNAP_ID_MIN && id <= MB_FRAME_SNAP_ID_MAX && pw == kfw && ph == kfh &&
                     fabs(scale - ks) < 1e-3 && prev_ad_mode >= 0;
  ad_mode = whole_window ? 0 : -1;
  if (whole_window && (layer_sf & MB_SCAN_VEIL)) veil_assign(fbuf, count, ad_frame_serial);
  draw_into(L->fb, 0);
  ad_mode = prev_ad_mode;
  in_layer_render = prev_in_layer;
  over_other = prev_over;
  fbuf = kf;
  fcap = kc;
  kept_count = kn;
  kept_scan_flags = saved_kept;
  active_scan_flags = saved_active;
  kept_r = kr;
  kept_g = kg;
  kept_b = kb;
  fb_w = kfw;
  fb_h = kfh;
  cur_w = kw;
  cur_h = kh;
  cur_scale = ks;
  free(lf);
  gl_bind_fb(GL_FRAMEBUFFER, (GLuint)prev_fb);
  layer_changed(id);
  return 1;
}

static GLuint gl_custom_compile(GLenum type, const char *src) {
  GLuint s = glCreateShader(type);
  if (!s) return 0;
  glShaderSource(s, 1, &src, NULL);
  glCompileShader(s);
  GLint ok = 0;
  glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[512];
    GLsizei len = 0;
    glGetShaderInfoLog(s, (GLsizei)sizeof log, &len, log);
    fprintf(stderr, "invar custom shader compile failed: %.*s\n", (int)len, log);
    glDeleteShader(s);
    return 0;
  }
  return s;
}

static int gl_custom_build_prog(MBGlCustomShader *sh) {
  if (!sh || !sh->src || !sh->src[0]) return 0;
  static const char *kVS =
      "#version 300 es\n"
      "void main() {\n"
      "  gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? -3.0 : 1.0, 0.0, 1.0);\n"
      "}\n";
  static const char *kFSPre =
      "#version 300 es\n"
      "precision highp float;\n"
      "precision highp int;\n"
      "uniform vec2 invar_res;\n"
      "uniform vec4 u_data[16];\n"
      "uniform vec4 u_flip;\n"
      "uniform sampler2D u_tex0;\n"
      "uniform sampler2D u_tex1;\n"
      "uniform sampler2D u_tex2;\n"
      "uniform sampler2D u_tex3;\n"
      "vec4 invar_u(int i) { return u_data[clamp(i, 0, 15)]; }\n"
      "vec2 _iv_uv(vec2 uv, float fl) { return vec2(uv.x, mix(uv.y, 1.0 - uv.y, fl)); }\n"
      "vec4 invar_tex0(vec2 uv) { return textureLod(u_tex0, _iv_uv(uv, u_flip.x), 0.0); }\n"
      "vec4 invar_tex0_lod(vec2 uv, float lod) { return textureLod(u_tex0, _iv_uv(uv, u_flip.x), lod); }\n"
      "vec4 invar_tex1(vec2 uv) { return textureLod(u_tex1, _iv_uv(uv, u_flip.y), 0.0); }\n"
      "vec4 invar_tex1_lod(vec2 uv, float lod) { return textureLod(u_tex1, _iv_uv(uv, u_flip.y), lod); }\n"
      "vec4 invar_tex2(vec2 uv) { return textureLod(u_tex2, _iv_uv(uv, u_flip.z), 0.0); }\n"
      "vec4 invar_tex2_lod(vec2 uv, float lod) { return textureLod(u_tex2, _iv_uv(uv, u_flip.z), lod); }\n"
      "vec4 invar_tex3(vec2 uv) { return textureLod(u_tex3, _iv_uv(uv, u_flip.w), 0.0); }\n"
      "vec4 invar_tex3_lod(vec2 uv, float lod) { return textureLod(u_tex3, _iv_uv(uv, u_flip.w), lod); }\n";
  static const char *kFSSuf =
      "\nout vec4 _invar_out;\n"
      "void main() {\n"
      "  vec2 uv = vec2(gl_FragCoord.x / invar_res.x, 1.0 - gl_FragCoord.y / invar_res.y);\n"
      "  _invar_out = invar_frag(uv);\n"
      "}\n";
  size_t npre = strlen(kFSPre), nbody = strlen(sh->src), nsuf = strlen(kFSSuf);
  char *fs_src = (char *)malloc(npre + nbody + nsuf + 1);
  if (!fs_src) return 0;
  memcpy(fs_src, kFSPre, npre);
  memcpy(fs_src + npre, sh->src, nbody);
  memcpy(fs_src + npre + nbody, kFSSuf, nsuf + 1);
  GLuint vs = gl_custom_compile(GL_VERTEX_SHADER, kVS);
  GLuint fs = vs ? gl_custom_compile(GL_FRAGMENT_SHADER, fs_src) : 0;
  free(fs_src);
  if (!vs || !fs) {
    if (vs) glDeleteShader(vs);
    if (fs) glDeleteShader(fs);
    return 0;
  }
  GLuint p = glCreateProgram();
  glAttachShader(p, vs);
  glAttachShader(p, fs);
  glLinkProgram(p);
  glDeleteShader(vs);
  glDeleteShader(fs);
  GLint ok = 0;
  glGetProgramiv(p, GL_LINK_STATUS, &ok);
  if (!ok) {
    char log[512];
    GLsizei len = 0;
    glGetProgramInfoLog(p, (GLsizei)sizeof log, &len, log);
    fprintf(stderr, "invar custom shader link failed: %.*s\n", (int)len, log);
    glDeleteProgram(p);
    return 0;
  }
  if (sh->prog) glDeleteProgram(sh->prog);
  sh->prog = p;
  sh->u_res = glGetUniformLocation(p, "invar_res");
  sh->u_data = glGetUniformLocation(p, "u_data");
  sh->u_flip = glGetUniformLocation(p, "u_flip");
  sh->u_tex[0] = glGetUniformLocation(p, "u_tex0");
  sh->u_tex[1] = glGetUniformLocation(p, "u_tex1");
  sh->u_tex[2] = glGetUniformLocation(p, "u_tex2");
  sh->u_tex[3] = glGetUniformLocation(p, "u_tex3");
  return 1;
}

static int32_t gl_shader_create(int32_t id, const char *glsl) {
  if (id <= 0 || !glsl || !glsl[0]) return 0;
  MBGlCustomShader tmp;
  memset(&tmp, 0, sizeof tmp);
  tmp.id = id;
  size_t len = strlen(glsl);
  tmp.src = (char *)malloc(len + 1);
  if (!tmp.src) return 0;
  memcpy(tmp.src, glsl, len + 1);
  if (!gl_custom_build_prog(&tmp)) {
    free(tmp.src);
    return 0;
  }
  for (int i = 0; i < gl_shaders_n; i++) {
    if (gl_shaders[i].id == id) {
      if (gl_shaders[i].prog) glDeleteProgram(gl_shaders[i].prog);
      free(gl_shaders[i].src);
      gl_shaders[i] = tmp;
      return 1;
    }
  }
  if (gl_shaders_n == gl_shaders_cap) {
    int ncap = gl_shaders_cap ? gl_shaders_cap * 2 : 16;
    MBGlCustomShader *grown = (MBGlCustomShader *)realloc(gl_shaders, (size_t)ncap * sizeof(MBGlCustomShader));
    if (!grown) {
      if (tmp.prog) glDeleteProgram(tmp.prog);
      free(tmp.src);
      return 0;
    }
    gl_shaders = grown;
    gl_shaders_cap = ncap;
  }
  gl_shaders[gl_shaders_n++] = tmp;
  return 1;
}

static void gl_shader_destroy(int32_t id) {
  if (id <= 0) return;
  for (int i = 0; i < gl_shaders_n; i++) {
    if (gl_shaders[i].id != id) continue;
    if (gl_shaders[i].prog) glDeleteProgram(gl_shaders[i].prog);
    free(gl_shaders[i].src);
    gl_shaders[i] = gl_shaders[--gl_shaders_n];
    return;
  }
}

static int32_t gl_shader_run(int32_t shader_id, int32_t target_layer_id, int32_t pw, int32_t ph,
                             const double *uniforms, int32_t n_uniforms, const int32_t *tex_ids, int32_t n_tex,
                             int32_t flags) {
  if (shader_id <= 0 || target_layer_id <= 0 || pw <= 0 || ph <= 0) return 0;
  if (n_uniforms < 0 || (n_uniforms > 0 && !uniforms)) return 0;
  if (n_tex < 0 || (n_tex > 0 && !tex_ids)) return 0;
  int32_t nt = n_tex > 4 ? 4 : n_tex;
  int32_t target_tid = MB_LAYER_TEX + target_layer_id;
  for (int32_t i = 0; i < nt; i++) {
    if (tex_ids[i] == target_tid) return 0;
  }
  MBGlCustomShader *sh = NULL;
  for (int i = 0; i < gl_shaders_n; i++) {
    if (gl_shaders[i].id == shader_id) {
      sh = &gl_shaders[i];
      break;
    }
  }
  if (!sh) return 0;
  if (!sh->prog && !gl_custom_build_prog(sh)) return 0;

  MBOffLayer *L = NULL;
  for (int i = 0; i < gl_layers_n; i++) {
    if (gl_layers[i].id == target_layer_id) {
      L = &gl_layers[i];
      break;
    }
  }
  if (!L) {
    if (gl_layers_n == gl_layers_cap) {
      int ncap = gl_layers_cap ? gl_layers_cap * 2 : 16;
      MBOffLayer *grown = (MBOffLayer *)realloc(gl_layers, (size_t)ncap * sizeof(MBOffLayer));
      if (!grown) return 0;
      gl_layers = grown;
      gl_layers_cap = ncap;
    }
    L = &gl_layers[gl_layers_n++];
    memset(L, 0, sizeof *L);
    L->id = target_layer_id;
  }

  // Reset per-layer transient f16 OOM flag on resize so a shrunk or resized target retries RGBA16F once.
  if (L->pw != pw || L->ph != ph) L->f16_oom = 0;
  int want_f16 = ((flags & 1) != 0 && gl_f16_rt_ok != 0 && !L->f16_oom) ? 1 : 0;
  // A fragment discarded by a custom shader retains the old destination.
  if (L->top_down && L->pw == pw && L->ph == ph && L->is_f16 == want_f16 &&
      L->mipmaps == !!(flags & 2) && !gl3d_orient(L, 0)) return 0;
  GLint prev_fb = 0;
  GLint prev_vp[4] = {0, 0, 0, 0};
  glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fb);
  glGetIntegerv(GL_VIEWPORT, prev_vp);

  int mips = (flags & 2) != 0;
  if (!L->fb || L->pw != pw || L->ph != ph || L->is_f16 != want_f16 || L->mipmaps != mips) {
    int levels = 1;
    if (mips) {
      for (int d = pw > ph ? pw : ph; d > 1; d >>= 1) levels++;
    }
    L->mipmaps = mips;
    gl3d_layer_written_2d(L);
    if (L->fb) glDeleteFramebuffers(1, &L->fb);
    if (L->tex) glDeleteTextures(1, &L->tex);
    L->fb = L->tex = 0;
    L->pw = L->ph = 0;
    L->is_f16 = 0;
    int got_ok = 0;
    if (want_f16) {
      gl_drain_errors();
      glGenTextures(1, &L->tex);
      glBindTexture(GL_TEXTURE_2D, L->tex);
      glTexStorage2D(GL_TEXTURE_2D, levels, GL_RGBA16F, pw, ph);
      int f16_saw_oom = 0;
      int f16_saw_err = 0;
      GLenum e;
      while ((e = glGetError()) != GL_NO_ERROR) {
        if (e == GL_OUT_OF_MEMORY) f16_saw_oom = 1;
        else f16_saw_err = 1;
      }
      GLenum f16_status = GL_FRAMEBUFFER_UNSUPPORTED;
      if (!f16_saw_oom && !f16_saw_err) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, mips ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glGenFramebuffers(1, &L->fb);
        gl_bind_fb(GL_FRAMEBUFFER, L->fb);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, L->tex, 0);
        while ((e = glGetError()) != GL_NO_ERROR) {
          if (e == GL_OUT_OF_MEMORY) f16_saw_oom = 1;
          else f16_saw_err = 1;
        }
        if (!f16_saw_oom && !f16_saw_err) {
          f16_status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        }
      }
      if (!f16_saw_oom && !f16_saw_err && f16_status == GL_FRAMEBUFFER_COMPLETE) {
        gl_f16_rt_ok = 1;
        L->is_f16 = 1;
        L->f16_oom = 0;
        got_ok = 1;
      } else {
        // Transient GL_OUT_OF_MEMORY sticks per-layer until resize (preventing per-frame realloc thrashing)
        // without globally poisoning RGBA16F for other layers; permanent format errors disable gl_f16_rt_ok.
        if (f16_saw_oom && !f16_saw_err) {
          L->f16_oom = 1;
        } else {
          gl_f16_rt_ok = 0;
        }
        if (L->fb) glDeleteFramebuffers(1, &L->fb);
        if (L->tex) glDeleteTextures(1, &L->tex);
        L->fb = L->tex = 0;
        if (f16_saw_oom) gl_record_oom();
        gl_drain_errors();
      }
    }
    if (!got_ok) {
      glGenTextures(1, &L->tex);
      glBindTexture(GL_TEXTURE_2D, L->tex);
      glTexStorage2D(GL_TEXTURE_2D, levels, GL_RGBA8, pw, ph);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, mips ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      glGenFramebuffers(1, &L->fb);
      gl_bind_fb(GL_FRAMEBUFFER, L->fb);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, L->tex, 0);
      if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        glDeleteFramebuffers(1, &L->fb);
        glDeleteTextures(1, &L->tex);
        L->fb = L->tex = 0;
        gl_bind_fb(GL_FRAMEBUFFER, (GLuint)prev_fb);
        gl_drain_errors();
        layer_changed(target_layer_id);
        return 0;
      }
      L->is_f16 = 0;
    }
    L->pw = pw;
    L->ph = ph;
  }

  if (!gl_shader_vao) glGenVertexArrays(1, &gl_shader_vao);
  float udata[64];
  memset(udata, 0, sizeof udata);
  int32_t nu = n_uniforms > 64 ? 64 : n_uniforms;
  for (int32_t i = 0; i < nu; i++) udata[i] = (float)uniforms[i];
  float flip[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  GLuint in_tex[4] = {stand_tex, stand_tex, stand_tex, stand_tex};
  for (int32_t i = 0; i < nt; i++) {
    int32_t tid = tex_ids[i];
    if (tid <= 0) continue;
    GLuint t = image_tex(tid);
    if (t) {
      in_tex[i] = t;
      if (gl_layer_flip(tid)) flip[i] = 1.0f;
    }
  }

  gl3d_layer_written_2d(L);
  gl_bind_fb(GL_FRAMEBUFFER, L->fb);
  glViewport(0, 0, pw, ph);
  glDisable(GL_SCISSOR_TEST);
  glDisable(GL_BLEND);
  gl_use(sh->prog);
  if (sh->u_res >= 0) glUniform2f(sh->u_res, (float)pw, (float)ph);
  if (sh->u_data >= 0) glUniform4fv(sh->u_data, 16, udata);
  if (sh->u_flip >= 0) glUniform4fv(sh->u_flip, 1, flip);
  for (int i = 0; i < 4; i++) {
    glActiveTexture(GL_TEXTURE0 + (GLenum)i);
    glBindTexture(GL_TEXTURE_2D, in_tex[i]);
    if (sh->u_tex[i] >= 0) glUniform1i(sh->u_tex[i], i);
  }
  glBindVertexArray(gl_shader_vao);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  if (mips) {
    glBindTexture(GL_TEXTURE_2D, L->tex);
    glGenerateMipmap(GL_TEXTURE_2D);
  }
  for (int i = 0; i < 4; i++) {
    glActiveTexture(GL_TEXTURE0 + (GLenum)i);
    glBindTexture(GL_TEXTURE_2D, stand_tex);
  }
  glActiveTexture(GL_TEXTURE0);
  glBindVertexArray(0);
  gl_use(0);
  glEnable(GL_BLEND);
  glViewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
  gl_bind_fb(GL_FRAMEBUFFER, (GLuint)prev_fb);
  prog_now = 0;
  prog_cur = NULL;
  layer_changed(target_layer_id);
  return 1;
}

static int gl_mesh_ensure_prog(void) {
  if (gl_mesh_prog && gl_mesh_vao && gl_mesh_vbo && gl_mesh_ibo) return 1;
  static const char *kVS =
      "#version 300 es\n"
      "precision highp float;\n"
      "layout(location=0) in vec2 a_pos;\n"
      "layout(location=1) in vec2 a_uv;\n"
      "uniform vec4 u_view;\n"
      "out vec2 v_uv;\n"
      "out vec2 v_ndc;\n"
      "void main() {\n"
      "  vec2 p = vec2((a_pos.x - u_view.x) * u_view.z, -(a_pos.y - u_view.y) * u_view.w);\n"
      "  gl_Position = vec4(p, 0.0, 1.0);\n"
      "  v_uv = a_uv;\n"
      "  v_ndc = p;\n"
      "}\n";
  static const char *kFS =
      "#version 300 es\n"
      "precision highp float;\n"
      "in vec2 v_uv;\n"
      "in vec2 v_ndc;\n"
      "uniform vec4 u_sel1;\n"
      "uniform vec4 u_sel2;\n"
      "uniform vec4 u_tint;\n"
      "uniform vec4 u_params;\n"
      "uniform vec2 u_flip;\n"
      "uniform sampler2D u_t0;\n"
      "uniform sampler2D u_t1;\n"
      "out vec4 o_col;\n"
      "void main() {\n"
      "  vec2 uv0 = vec2(v_uv.x, u_flip.x > 0.5 ? (1.0 - v_uv.y) : v_uv.y);\n"
      "  vec4 c = u_params.y > 0.5 ? texture(u_t0, uv0) : vec4(1.0);\n"
      "  c = vec4(c.rgb * u_tint.rgb, c.a);\n"
      "  float mode = u_params.x;\n"
      "  float alpha = u_tint.a;\n"
      "  if (mode > 1.5) {\n"
      "    float a = c.a * alpha;\n"
      "    o_col = vec4(a, a, a, a);\n"
      "    return;\n"
      "  }\n"
      "  float f = 1.0;\n"
      "  float s1 = dot(u_sel1, vec4(1.0));\n"
      "  float s2 = dot(u_sel2, vec4(1.0));\n"
      "  if (s1 > 0.5 || s2 > 0.5) {\n"
      "    vec2 scr = vec2(v_ndc.x * 0.5 + 0.5, u_flip.y > 0.5 ? (v_ndc.y * 0.5 + 0.5) : (0.5 - v_ndc.y * 0.5));\n"
      "    vec4 m = texture(u_t1, clamp(scr, vec2(0.0), vec2(1.0)));\n"
      "    if (s1 > 0.5) f *= dot(m, u_sel1);\n"
      "    if (s2 > 0.5) f *= dot(m, u_sel2);\n"
      "  }\n"
      "  c *= alpha * f;\n"
      "  if (mode > 0.5) {\n"
      "    o_col = vec4(vec3(1.0 - c.a) + c.rgb, 1.0);\n"
      "    return;\n"
      "  }\n"
      "  o_col = c;\n"
      "}\n";
  GLuint vs = glCreateShader(GL_VERTEX_SHADER);
  glShaderSource(vs, 1, &kVS, NULL);
  glCompileShader(vs);
  GLint ok = 0;
  glGetShaderiv(vs, GL_COMPILE_STATUS, &ok);
  if (!ok) { glDeleteShader(vs); return 0; }
  GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
  glShaderSource(fs, 1, &kFS, NULL);
  glCompileShader(fs);
  glGetShaderiv(fs, GL_COMPILE_STATUS, &ok);
  if (!ok) { glDeleteShader(vs); glDeleteShader(fs); return 0; }
  GLuint p = glCreateProgram();
  glAttachShader(p, vs);
  glAttachShader(p, fs);
  glLinkProgram(p);
  glDeleteShader(vs);
  glDeleteShader(fs);
  glGetProgramiv(p, GL_LINK_STATUS, &ok);
  if (!ok) { glDeleteProgram(p); return 0; }
  if (gl_mesh_prog) glDeleteProgram(gl_mesh_prog);
  gl_mesh_prog = p;
  gl_mesh_u_view = glGetUniformLocation(p, "u_view");
  gl_mesh_u_sel1 = glGetUniformLocation(p, "u_sel1");
  gl_mesh_u_sel2 = glGetUniformLocation(p, "u_sel2");
  gl_mesh_u_tint = glGetUniformLocation(p, "u_tint");
  gl_mesh_u_params = glGetUniformLocation(p, "u_params");
  gl_mesh_u_flip = glGetUniformLocation(p, "u_flip");
  gl_mesh_u_t0 = glGetUniformLocation(p, "u_t0");
  gl_mesh_u_t1 = glGetUniformLocation(p, "u_t1");
  if (!gl_mesh_vao) glGenVertexArrays(1, &gl_mesh_vao);
  if (!gl_mesh_vbo) glGenBuffers(1, &gl_mesh_vbo);
  if (!gl_mesh_ibo) glGenBuffers(1, &gl_mesh_ibo);
  return 1;
}

static int gl_mesh_f32_exact_int(float f, int32_t *out) {
  if (!(f == f) || f < -16777216.0f || f > 16777216.0f) return 0;
  int32_t v = (int32_t)f;
  if ((float)v != f) return 0;
  *out = v;
  return 1;
}

static int32_t gl_mesh_draw_batch(int32_t target_layer_id, int32_t pw, int32_t ph, int32_t clear,
                                  const float *verts, int32_t n_verts,
                                  const int32_t *indices, int32_t n_indices,
                                  const float *cmds, int32_t n_cmds) {
  if (target_layer_id <= 0 || pw <= 0 || ph <= 0) return 0;
  if (n_verts < 0 || n_indices < 0 || n_cmds < 0) return 0;
  if (n_verts > 0 && !verts) return 0;
  if (n_indices > 0 && !indices) return 0;
  if (n_cmds > 0 && !cmds) return 0;
  int32_t target_tid = MB_LAYER_TEX + target_layer_id;
  for (int32_t i = 0; i < n_cmds; i++) {
    const float *c = cmds + (size_t)i * 24;
    int32_t io = 0, ic = 0, bv = 0, t0 = 0, t1 = 0, bm = 0, sm = 0;
    if (!gl_mesh_f32_exact_int(c[0], &io) || !gl_mesh_f32_exact_int(c[1], &ic) ||
        !gl_mesh_f32_exact_int(c[2], &bv) || !gl_mesh_f32_exact_int(c[3], &t0) ||
        !gl_mesh_f32_exact_int(c[4], &t1) || !gl_mesh_f32_exact_int(c[5], &bm) ||
        !gl_mesh_f32_exact_int(c[6], &sm)) return 0;
    if (t0 == target_tid || t1 == target_tid) return 0;
    if (bm < 0 || bm > 6 || sm < 0 || sm > 2) return 0;
    if (ic < 3 || io < 0 || ic > n_indices - io || bv < 0 || bv >= n_verts) return 0;
    int32_t max_rel = n_verts - bv;
    for (int32_t k = 0; k < ic; k++) {
      int32_t idx = indices[io + k];
      if (idx < 0 || idx >= max_rel) return 0;
    }
  }
  if (!gl_mesh_ensure_prog()) return 0;

  MBOffLayer *L = NULL;
  for (int i = 0; i < gl_layers_n; i++) {
    if (gl_layers[i].id == target_layer_id) { L = &gl_layers[i]; break; }
  }
  if (L && L->tex && L->is_f16 != 0) return 0;
  if (!L) {
    if (gl_layers_n == gl_layers_cap) {
      int ncap = gl_layers_cap ? gl_layers_cap * 2 : 16;
      MBOffLayer *grown = (MBOffLayer *)realloc(gl_layers, (size_t)ncap * sizeof(MBOffLayer));
      if (!grown) return 0;
      gl_layers = grown;
      gl_layers_cap = ncap;
    }
    L = &gl_layers[gl_layers_n++];
    memset(L, 0, sizeof *L);
    L->id = target_layer_id;
  }

  if (L->top_down && !clear && L->pw == pw && L->ph == ph && !gl3d_orient(L, 0)) return 0;
  GLint prev_fb = 0;
  GLint prev_vp[4] = {0, 0, 0, 0};
  glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fb);
  glGetIntegerv(GL_VIEWPORT, prev_vp);

  int fresh = 0;
  if (!L->fb || L->pw != pw || L->ph != ph) {
    fresh = 1;
    gl3d_layer_written_2d(L);
    if (L->fb) glDeleteFramebuffers(1, &L->fb);
    if (L->tex) glDeleteTextures(1, &L->tex);
    L->fb = L->tex = 0; L->pw = L->ph = 0; L->is_f16 = L->mipmaps = 0;
    glGenTextures(1, &L->tex);
    glBindTexture(GL_TEXTURE_2D, L->tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, pw, ph);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &L->fb);
    gl_bind_fb(GL_FRAMEBUFFER, L->fb);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, L->tex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      glDeleteFramebuffers(1, &L->fb);
      glDeleteTextures(1, &L->tex);
      L->fb = L->tex = 0;
      gl_bind_fb(GL_FRAMEBUFFER, (GLuint)prev_fb);
      layer_changed(target_layer_id);
      return 0;
    }
    L->pw = pw; L->ph = ph; L->is_f16 = 0;
  }

  gl3d_layer_written_2d(L);
  gl_bind_fb(GL_FRAMEBUFFER, L->fb);
  glViewport(0, 0, pw, ph);
  glDisable(GL_SCISSOR_TEST);
  glDisable(GL_CULL_FACE);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  if (clear || fresh) {
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
  }
  if (n_cmds > 0 && n_verts > 0 && n_indices > 0) {
    glEnable(GL_BLEND);
    gl_use(gl_mesh_prog);
    glBindVertexArray(gl_mesh_vao);
    glBindBuffer(GL_ARRAY_BUFFER, gl_mesh_vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)((size_t)n_verts * 4 * sizeof(float)), verts, GL_STREAM_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, gl_mesh_ibo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)((size_t)n_indices * sizeof(int32_t)), indices, GL_STREAM_DRAW);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    if (gl_mesh_u_t0 >= 0) glUniform1i(gl_mesh_u_t0, 0);
    if (gl_mesh_u_t1 >= 0) glUniform1i(gl_mesh_u_t1, 1);
    int cur_bm = -1;
    int32_t cur_bv = -1;
    for (int32_t i = 0; i < n_cmds; i++) {
      const float *c = cmds + (size_t)i * 24;
      int32_t io = (int32_t)c[0];
      int32_t ic = (int32_t)c[1];
      int32_t bv = (int32_t)c[2];
      if (ic < 3 || io < 0 || io + ic > n_indices || bv < 0 || bv >= n_verts) continue;
      int32_t t0 = (int32_t)c[3];
      int32_t t1 = (int32_t)c[4];
      int32_t bm = (int32_t)c[5];
      if (bm < 0 || bm > 6) bm = 0;
      if (bm != cur_bm) {
        if (bm == 0) {
          glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
          glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
          glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        } else if (bm == 1) {
          glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
          glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
          glBlendFuncSeparate(GL_DST_COLOR, GL_ZERO, GL_ZERO, GL_ONE);
        } else if (bm == 2) {
          glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
          glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
          glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ONE, GL_ONE);
        } else {
          glColorMask(bm == 3 ? GL_TRUE : GL_FALSE, bm == 4 ? GL_TRUE : GL_FALSE,
                      bm == 5 ? GL_TRUE : GL_FALSE, bm == 6 ? GL_TRUE : GL_FALSE);
          glBlendEquationSeparate(GL_MAX, GL_MAX);
          glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ONE, GL_ONE);
        }
        cur_bm = bm;
      }
      if (bv != cur_bv) {
        uintptr_t base_off = (uintptr_t)bv * 16u;
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (const void *)base_off);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (const void *)(base_off + 8u));
        cur_bv = bv;
      }
      if (gl_mesh_u_view >= 0) glUniform4f(gl_mesh_u_view, c[8], c[9], c[10], c[11]);
      if (gl_mesh_u_sel1 >= 0) glUniform4f(gl_mesh_u_sel1, c[12], c[13], c[14], c[15]);
      if (gl_mesh_u_sel2 >= 0) glUniform4f(gl_mesh_u_sel2, c[16], c[17], c[18], c[19]);
      if (gl_mesh_u_tint >= 0) glUniform4f(gl_mesh_u_tint, c[20], c[21], c[22], c[7]);
      if (gl_mesh_u_params >= 0) glUniform4f(gl_mesh_u_params, c[6], t0 > 0 ? 1.0f : 0.0f, 0.0f, 0.0f);
      if (gl_mesh_u_flip >= 0) glUniform2f(gl_mesh_u_flip, gl_layer_flip(t0), gl_layer_flip(t1));
      GLuint t0_gl = 0;
      if (t0 > MB_LAYER_TEX) t0_gl = mb_layer_gl_tex(t0 - MB_LAYER_TEX);
      else if (t0 > 0) t0_gl = image_tex(t0);
      GLuint t1_gl = 0;
      if (t1 > MB_LAYER_TEX) t1_gl = mb_layer_gl_tex(t1 - MB_LAYER_TEX);
      else if (t1 > 0) t1_gl = image_tex(t1);
      GLuint tex0 = t0_gl ? t0_gl : stand_tex;
      GLuint tex1 = t1_gl ? t1_gl : stand_tex;
      glActiveTexture(GL_TEXTURE0);
      glBindTexture(GL_TEXTURE_2D, tex0);
      glActiveTexture(GL_TEXTURE1);
      glBindTexture(GL_TEXTURE_2D, tex1);
      glDrawElements(GL_TRIANGLES, ic, GL_UNSIGNED_INT, (const void *)((uintptr_t)io * sizeof(uint32_t)));
    }
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, stand_tex);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, stand_tex);
    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    gl_use(0);
  }
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
  glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
  glEnable(GL_BLEND);
  glViewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
  gl_bind_fb(GL_FRAMEBUFFER, (GLuint)prev_fb);
  prog_now = 0;
  prog_cur = NULL;
  layer_changed(target_layer_id);
  return 1;
}

// The frame in fbuf (`count` instances as floats, its groups drawn out: gl_present's, or Android's made on the app's
// thread and handed over) kept and drawn, as gl_present says.
static void gl_present_drawn(double r, double g, double b, const int (*direct)[4], int direct_n,
                             void (*set_damage)(const int (*)[4], int));
// Exact union area (in points^2) of dirty[0..n) clamped to [0, cw] x [0, ch], for MB_PARTS <= 8.
static double gl_dirty_union_area(const double r[][4], int n, double cw, double ch) {
  if (n <= 0 || !(cw > 0.0) || !(ch > 0.0)) return 0.0;
  double xs[MB_PARTS * 2], rx0[MB_PARTS], ry0[MB_PARTS], rx1[MB_PARTS], ry1[MB_PARTS];
  int m = 0, xn = 0;
  for (int i = 0; i < n && i < MB_PARTS; i++) {
    double x0 = r[i][0] < 0.0 ? 0.0 : r[i][0];
    double y0 = r[i][1] < 0.0 ? 0.0 : r[i][1];
    double x1 = r[i][0] + r[i][2];
    double y1 = r[i][1] + r[i][3];
    if (x1 > cw) x1 = cw;
    if (y1 > ch) y1 = ch;
    if (x1 <= x0 || y1 <= y0) continue;
    rx0[m] = x0; ry0[m] = y0; rx1[m] = x1; ry1[m] = y1; m++;
    xs[xn++] = x0; xs[xn++] = x1;
  }
  if (m == 0) return 0.0;
  for (int i = 1; i < xn; i++) {
    double v = xs[i];
    int j = i - 1;
    while (j >= 0 && xs[j] > v) { xs[j + 1] = xs[j]; j--; }
    xs[j + 1] = v;
  }
  double area = 0.0;
  for (int xi = 0; xi + 1 < xn; xi++) {
    double dx = xs[xi + 1] - xs[xi];
    if (dx <= 0.0) continue;
    double xm = 0.5 * (xs[xi] + xs[xi + 1]);
    double y0s[MB_PARTS], y1s[MB_PARTS];
    int yn = 0;
    for (int i = 0; i < m; i++) {
      if (rx0[i] <= xm && xm <= rx1[i]) {
        y0s[yn] = ry0[i]; y1s[yn] = ry1[i]; yn++;
      }
    }
    if (yn == 0) continue;
    for (int i = 1; i < yn; i++) {
      double a0 = y0s[i], a1 = y1s[i];
      int j = i - 1;
      while (j >= 0 && y0s[j] > a0) { y0s[j + 1] = y0s[j]; y1s[j + 1] = y1s[j]; j--; }
      y0s[j + 1] = a0; y1s[j + 1] = a1;
    }
    double cy0 = y0s[0], cy1 = y1s[0], ylen = 0.0;
    for (int i = 1; i < yn; i++) {
      if (y0s[i] <= cy1) {
        if (y1s[i] > cy1) cy1 = y1s[i];
      } else {
        ylen += cy1 - cy0;
        cy0 = y0s[i]; cy1 = y1s[i];
      }
    }
    ylen += cy1 - cy0;
    area += dx * ylen;
  }
  return area;
}

// On a tiler draw straight onto the surface, whole unless surface_part can repair it.
// Keeping a canvas would load and store it and then copy the whole frame (another read and write).
// On desktop GPUs and llvmpipe the canvas saves more drawing than its copy costs.
#ifdef __ANDROID__
static int gl_parts_whole = 1;
#else
static int gl_parts_whole = 0;
#endif


// GPU time by stage (gl_gpu_stages_*): where a frame's GPU time goes, timed with GL_EXT_disjoint_timer_query by the
// render passes the renderer makes anyway. On a tiler (Android's GPUs) the draws of one pass are binned and run tile by
// tile, so no timing within a pass means anything (and a query begun in one may split it): each query here begins and
// ends only where the frame binds another framebuffer to draw into, of another stage than the one before, and the
// stage is what that framebuffer is: the surface or the canvas (main: the ground, the instances, glass drawn), lv[0]
// (capture: the surface's copy for glass, resolved, and what a lookahead chain draws into it), the blur levels and the
// slots' (blur), the adaptive states' (adaptive), the blur layers' and offscreen layers' (layer), any other (other); and
// where the host has a place right after the surface's swap (gl_gpu_stages_swapped: Android's MBView.finishSwap), from
// the frame's drawing ended to the swap returned (swap: what of the surface's pass a tiler runs only as it is swapped,
// and the frame's last bookkeeping); without one that stage is unknown.
// Queries follow one another, never nested; a frame is timed every `every` frames drawn (gl_present_kept), its results
// taken as they come, frames later (never waited for: no glFinish), all of them let go where the GPU says its timer
// was disjoint, and a frame that would need more than MB_GS_QUERIES of them is not timed at all. Off until the host
// asks (gl_gpu_stages_enable); without the extension it never begins, and what it says is unknown, never 0.
enum { MB_GS_MAIN, MB_GS_CAPTURE, MB_GS_BLUR, MB_GS_ADAPTIVE, MB_GS_LAYER, MB_GS_OTHER, MB_GS_SWAP, MB_GS_N };
#define MB_GS_QUERIES 48
// (the most a pass of a frame takes, believed: 10 s; past it the result is the driver's fault, not the frame's)
#define MB_GS_MOST_NS 10000000000ull
#define MB_GS_RING 4
#ifndef GL_TIME_ELAPSED_EXT
#define GL_TIME_ELAPSED_EXT 0x88BF
#endif
#ifndef GL_GPU_DISJOINT_EXT
#define GL_GPU_DISJOINT_EXT 0x8FBB
#endif
#ifndef GL_QUERY_RESULT_AVAILABLE_EXT
#define GL_QUERY_RESULT_AVAILABLE_EXT 0x8867
#endif
#ifndef GL_QUERY_RESULT_EXT
#define GL_QUERY_RESULT_EXT 0x8866
#endif
typedef void (*mb_gs_gen_fn)(GLsizei, GLuint *);
typedef void (*mb_gs_del_fn)(GLsizei, const GLuint *);
typedef void (*mb_gs_begin_fn)(GLenum, GLuint);
typedef void (*mb_gs_end_fn)(GLenum);
typedef void (*mb_gs_getuiv_fn)(GLuint, GLenum, GLuint *);
typedef void (*mb_gs_getui64v_fn)(GLuint, GLenum, GLuint64 *);
static struct {
  // asked by the host (and every how many frames drawn, whether it says when the surface is swapped), its functions
  // found in the context now, the queries made; the swap stage's query open (till gl_gpu_stages_swapped)
  int on, every, ok, swap_hook, swap_open;
  void *(*proc)(const char *);
  mb_gs_gen_fn gen;
  mb_gs_del_fn del;
  mb_gs_begin_fn begin;
  mb_gs_end_fn end;
  mb_gs_getuiv_fn getuiv;
  mb_gs_getui64v_fn getui64v;
  // frames drawn since enabled; the frame being drawn timed, the stage whose query is open (-1 none), its ring slot
  unsigned count;
  int timing, cur, slot;
  GLuint q[MB_GS_RING][MB_GS_QUERIES];
  unsigned char stage[MB_GS_RING][MB_GS_QUERIES];
  int n[MB_GS_RING];
  // each slot: 0 free, 1 its results to take, 2 its queries in flight for a frame not counted (freed once done)
  int pending[MB_GS_RING];
  // GL calls of the timing in this context (gles_render_test bounds them)
  long calls;
  long absurd;  // (frames let go for a pass said to take more than MB_GS_MOST_NS)
  // the pixels the frame being timed draws into the surface's pass (gs_cover: glass, the rest; Mpx), and each ring
  // slot's, taken with its results
  double cover_g, cover_u, slot_g[MB_GS_RING], slot_u[MB_GS_RING];
  // the CPU's time working them out, all told (ns, built with MB_GS_COVER_TIMED: gles_render_test's); drawing an
  // instance's bands (draw_banded: counted by its strips, gs_cover_strip, not again as a whole)
  double cover_ns;
  int banding;
} gs;
// what was timed since the host last took it (the drawing thread adds, the host's takes): frames, each stage's ms and
// a frame's most, the frames' whole (the stages summed) and most, the queries (passes switched) and a frame's most
static pthread_mutex_t gs_mu = PTHREAD_MUTEX_INITIALIZER;
static double gs_ms[MB_GS_N], gs_worst[MB_GS_N], gs_total, gs_total_worst, gs_passes, gs_passes_worst;
static int gs_frames;
// and the pixels of the frames timed that the surface's pass drew (gs_cover, Mpx): glass's, the rest's; one frame in
// how many is timed, as the host last said
static double gs_cover_g, gs_cover_u;
static int gs_every_said, gs_swap_said;
// (the frame drawn last was timed: gl_gpu_stages_timed_last)
static int gs_last_timed;
// (the drawing thread's) the GPU time of the frame whose results were taken last (its stages summed, ms), -1 none since
// read: gl_gpu_stages_take_last_ms
static double gs_last_frame_ms = -1.0;

// (the host, the drawing thread, its context current) time the frames' stages, one frame drawn in `every`, with the
// extension's functions as `proc` finds them (eglGetProcAddress); 0 turns it off
static void gl_gpu_stages_enable(int every, void *(*proc)(const char *)) {
  gs.every = every > 0 ? every : 0;
  gs.proc = proc;
  gs_last_frame_ms = -1.0;
  pthread_mutex_lock(&gs_mu);
  gs_every_said = gs.every;
  pthread_mutex_unlock(&gs_mu);
  __atomic_store_n(&gs.on, every > 0 && proc != NULL, __ATOMIC_RELEASE);
}

// (the host, as gl_gpu_stages_enable) whether it calls gl_gpu_stages_swapped right after each swap, its context current
static void gl_gpu_stages_swap_said(int on) {
  gs.swap_hook = on ? 1 : 0;
  pthread_mutex_lock(&gs_mu);
  gs_swap_said = gs.swap_hook;
  pthread_mutex_unlock(&gs_mu);
}

// (the context gone or made anew: gl_setup) its queries and what was waiting forgotten, made again as needed
static void gs_lost(void) {
  // (a query open in a context gone is gone with it: never ended)
  gs.swap_open = 0;
  __atomic_store_n(&gs.ok, 0, __ATOMIC_RELEASE);
  gs.timing = 0;
  gs.cur = -1;
  memset(gs.pending, 0, sizeof gs.pending);
  memset(gs.n, 0, sizeof gs.n);
  gs_last_frame_ms = -1.0;
}

typedef void (*mb_gs_getqiv_fn)(GLenum, GLenum, GLint *);
#ifndef GL_QUERY_COUNTER_BITS_EXT
#define GL_QUERY_COUNTER_BITS_EXT 0x8864
#endif

// (the drawing thread) whether the context times: the extension there, its functions found, its timer with bits (a
// driver whose timer has none would say 0 ms for everything: not timing, unknown), the queries made
static int gs_ready(void) {
  if (gs.ok) return gs.ok > 0;
  __atomic_store_n(&gs.ok, -1, __ATOMIC_RELEASE);
  const char *ext = (const char *)glGetString(GL_EXTENSIONS);
  if (!gs.proc || !ext || !strstr(ext, "GL_EXT_disjoint_timer_query")) return 0;
  gs.gen = (mb_gs_gen_fn)gs.proc("glGenQueriesEXT");
  gs.del = (mb_gs_del_fn)gs.proc("glDeleteQueriesEXT");
  gs.begin = (mb_gs_begin_fn)gs.proc("glBeginQueryEXT");
  gs.end = (mb_gs_end_fn)gs.proc("glEndQueryEXT");
  gs.getuiv = (mb_gs_getuiv_fn)gs.proc("glGetQueryObjectuivEXT");
  gs.getui64v = (mb_gs_getui64v_fn)gs.proc("glGetQueryObjectui64vEXT");
  mb_gs_getqiv_fn getqiv = (mb_gs_getqiv_fn)gs.proc("glGetQueryivEXT");
  if (!gs.gen || !gs.begin || !gs.end || !gs.getuiv || !gs.getui64v || !getqiv) return 0;
  GLint bits = 0;
  getqiv(GL_TIME_ELAPSED_EXT, GL_QUERY_COUNTER_BITS_EXT, &bits);
  if (bits <= 0) return 0;
  for (int r = 0; r < MB_GS_RING; r++) gs.gen(MB_GS_QUERIES, gs.q[r]);
  gs.calls += MB_GS_RING;
  GLint disjoint = 0;
  glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);  // (cleared as it is read)
  __atomic_store_n(&gs.ok, 1, __ATOMIC_RELEASE);
  return 1;
}

// The stage of drawing into framebuffer `fb`.
static int gs_stage_of(GLuint fb) {
  // (what is drawn into apart from the surface first: a blur layer's frame is target_fb while its content is drawn)
  if (lv[0].fb && fb == lv[0].fb) return MB_GS_CAPTURE;
  for (int j = 1; j < 5; j++)
    if (lv[j].fb && fb == lv[j].fb) return MB_GS_BLUR;
  for (int j = 0; j < 4; j++)
    if (lens_lv[j].fb && fb == lens_lv[j].fb) return MB_GS_BLUR;
  for (int j = 0; j < MB_GLASS_SLOTS; j++)
    if (slots[j].bfb && fb == slots[j].bfb) return MB_GS_BLUR;
  if ((ad_fb[0] && fb == ad_fb[0]) || (ad_fb[1] && fb == ad_fb[1]) || (ad_peak_fb && fb == ad_peak_fb) ||
      (veil_fb[0] && fb == veil_fb[0]) || (veil_fb[1] && fb == veil_fb[1]))
    return MB_GS_ADAPTIVE;
  for (int j = 0; j < MB_BLUR_LAYERS; j++)
    if (bl_lv[j].fb && fb == bl_lv[j].fb) return MB_GS_LAYER;
  for (int j = 0; j < 5; j++)
    if (bl_py[j].fb && fb == bl_py[j].fb) return MB_GS_LAYER;
  for (int j = 0; j < gl_layers_n; j++)
    if (gl_layers[j].fb && fb == gl_layers[j].fb) return MB_GS_LAYER;
  if (fb == target_fb || (canvas_fb && fb == canvas_fb) || (canvas_fb2 && fb == canvas_fb2)) return MB_GS_MAIN;
  return MB_GS_OTHER;
}

// (drawing into the surface's pass, a frame being timed) the pixels an instance `b` can write there, worked out on the
// CPU (no GL call): its rect (a shadow's with its blur round it), cut to its clip, to what of the surface the app draws
// in and to the part drawn (cut), added to the glass's (`glass`) or the rest's. Corners and what a fragment discards
// not taken off: a stable over-count. An instance drawn in strips is counted by its strips instead (gs_cover_strip).
static void gs_cover_inst(const float *b, int glass) {
  if (!gs.timing || gs.banding || gs.cur != MB_GS_MAIN || !(cur_scale > 0.0)) return;
#ifdef MB_GS_COVER_TIMED
  struct timespec t0, t1;
  clock_gettime(CLOCK_MONOTONIC, &t0);
#endif
  int kind = (int)(b[5] + 0.5f);
  if (kind != 12 && kind != 13 && kind != 14 && kind != 15) {
    double s = cur_scale, wx0 = 0.0, wy0 = 0.0, wx1 = fb_w / s, wy1 = vhp / s;
    if (cut_on) {
      int top = vy0 + vhp;
      wx0 = cut[0] / s;
      wx1 = (cut[0] + cut[2]) / s;
      wy0 = (top - (cut[1] + cut[3])) / s;
      wy1 = (top - cut[1]) / s;
    }
    double x0 = b[0], y0 = b[1], x1 = (double)b[0] + b[2], y1 = (double)b[1] + b[3];
    if (kind == 2) {
      // (a shadow's quad grown as the vertex shader grows it: 3 deviations of its blur and 2 pt; b[4], its corners'
      // radius, none of it: a capsule's 999 would make it the screen)
      double e = fabs(b[7]) * 3.0 + 2.0;
      x0 -= e; y0 -= e; x1 += e; y1 += e;
    }
    if (b[16] > x0) x0 = b[16];
    if (b[17] > y0) y0 = b[17];
    if (b[18] < x1) x1 = b[18];
    if (b[19] < y1) y1 = b[19];
    if (wx0 > x0) x0 = wx0;
    if (wy0 > y0) y0 = wy0;
    if (wx1 < x1) x1 = wx1;
    if (wy1 < y1) y1 = wy1;
    if (x1 > x0 && y1 > y0) {
      double a = (x1 - x0) * (y1 - y0) * s * s / 1e6;
      if (glass) gs.cover_g += a;
      else gs.cover_u += a;
    }
  }
#ifdef MB_GS_COVER_TIMED
  clock_gettime(CLOCK_MONOTONIC, &t1);
  gs.cover_ns += (t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec);
#endif
}

// (as gs_cover_inst, the rest's) a strip an instance drawn in strips is drawn in (draw_banded), its scissor's pixels:
// what the strip can write there, the instance's own cut already done (bands.h: to its quad, its clip and the part)
static void gs_cover_strip(int x0, int y0, int x1, int y1) {
  if (!gs.timing || gs.cur != MB_GS_MAIN || x1 <= x0 || y1 <= y0) return;
  gs.cover_u += (double)(x1 - x0) * (double)(y1 - y0) / 1e6;
}

// (as gs_cover_inst) instances `first`..`first + n` of the frame kept, the frame's own alone (fbuf's first kept_count:
// what a pass draws from past them, a blur layer's composite or the ground of a part, is in the instance buffer alone
// and told by its caller, gs_cover_inst)
static void gs_cover(int32_t first, int32_t n, int glass) {
  if (!gs.timing || gs.banding || gs.cur != MB_GS_MAIN || !fbuf || n <= 0) return;
  int32_t end = first + n < kept_count ? first + n : kept_count;
  for (int32_t i = first; i < end; i++) gs_cover_inst(fbuf + (size_t)i * MB_INST, glass);
}

static void gl_bind_fb(GLenum target, GLuint fb) {
  glBindFramebuffer(target, fb);
  if (!gs.timing || target == GL_READ_FRAMEBUFFER) return;
  int st = gs_stage_of(fb);
  if (st == gs.cur) return;
  int r = gs.slot;
  if (gs.cur >= 0) {
    gs.end(GL_TIME_ELAPSED_EXT);
    gs.calls++;
  }
  if (gs.n[r] >= MB_GS_QUERIES) {
    // (more passes than it has queries for: the frame not timed, its queries let be till the GPU is done with them,
    // the next frame timed in another slot)
    gs.timing = 0;
    gs.cur = -1;
    gs.pending[r] = 2;
    gs.slot = (r + 1) % MB_GS_RING;
    return;
  }
  gs.stage[r][gs.n[r]] = (unsigned char)st;
  gs.begin(GL_TIME_ELAPSED_EXT, gs.q[r][gs.n[r]++]);
  gs.calls++;
  gs.cur = st;
}

// (a frame being timed) the stage open ended, none then: what follows till the next framebuffer bound timed in none,
// that bind opening its stage anew (main's too). Nothing where none is open or nothing is timed.
static void gs_stage_close(void) {
  if (!gs.timing || gs.cur < 0) return;
  gs.end(GL_TIME_ELAPSED_EXT);
  gs.calls++;
  gs.cur = -1;
}

// The results of the frames timed before taken where the GPU has them (never waited for), oldest first.
static void gs_poll(void) {
  if (!gs.on || gs.ok <= 0) return;
  int any = 0;
  for (int r = 0; r < MB_GS_RING; r++) any |= gs.pending[r];
  if (any) {
    GLint disjoint = 0;
    glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);
    gs.calls++;
    if (disjoint) {
      memset(gs.pending, 0, sizeof gs.pending);
    } else {
      for (int k = 0; k < MB_GS_RING; k++) {
        int r = (gs.slot + k) % MB_GS_RING;  // (oldest first: the slot next written is the one written longest ago)
        if (!gs.pending[r]) continue;
        GLuint avail = 0;
        gs.getuiv(gs.q[r][gs.n[r] - 1], GL_QUERY_RESULT_AVAILABLE_EXT, &avail);
        gs.calls++;
        if (!avail) break;
        if (gs.pending[r] == 2) {
          // (a frame not timed for its passes: its queries done with, the slot free)
          gs.pending[r] = 0;
          continue;
        }
        double ms[MB_GS_N] = {0}, whole = 0.0;
        int absurd = 0;
        for (int i = 0; i < gs.n[r]; i++) {
          GLuint64 ns = 0;
          gs.getui64v(gs.q[r][i], GL_QUERY_RESULT_EXT, &ns);
          gs.calls++;
          // (a pass said to have taken more than MB_GS_MOST_NS: no frame does, a driver's result gone wrong, or a
          // negative one read unsigned; the frame not counted, as one whose timer was disjoint)
          if (ns > MB_GS_MOST_NS) absurd = 1;
          ms[gs.stage[r][i]] += (double)ns / 1e6;
          whole += (double)ns / 1e6;
        }
        if (absurd) {
          gs.absurd++;
          gs.pending[r] = 0;
          continue;
        }
        // (the timer disjoint while they were read: these let go with the rest)
        glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);
        gs.calls++;
        if (disjoint) {
          memset(gs.pending, 0, sizeof gs.pending);
          break;
        }
        pthread_mutex_lock(&gs_mu);
        gs_cover_g += gs.slot_g[r];
        gs_cover_u += gs.slot_u[r];
        for (int st = 0; st < MB_GS_N; st++) {
          gs_ms[st] += ms[st];
          if (ms[st] > gs_worst[st]) gs_worst[st] = ms[st];
        }
        gs_total += whole;
        if (whole > gs_total_worst) gs_total_worst = whole;
        // (the passes: the queries but the swap's)
        int passes = 0;
        for (int i = 0; i < gs.n[r]; i++) passes += gs.stage[r][i] != MB_GS_SWAP;
        gs_passes += passes;
        if (passes > gs_passes_worst) gs_passes_worst = passes;
        gs_frames++;
        pthread_mutex_unlock(&gs_mu);
        gs_last_frame_ms = whole;
        gs.pending[r] = 0;
      }
    }
  }
}

// (the host, its drawing thread, its context current, a frame drawn and finished: glFinish) that frame's GPU time, its
// stages summed (ms), as a benchmark takes each frame's: the results the GPU has taken first; -1 where none is known
// (the stages not timed, no timer, the frame not timed or let go, or read already: a second read says -1)
static inline double gl_gpu_stages_take_last_ms(void) {
  if (__atomic_load_n(&gs.on, __ATOMIC_ACQUIRE) && gs_ready()) gs_poll();
  double ms = gs_last_frame_ms;
  gs_last_frame_ms = -1.0;
  return ms;
}

// (as a frame is begun, gl_present_kept) what came of the frames timed before taken; this one timed if it is its turn
// and a slot is free
static void gs_frame_begin(void) {
  gs_last_timed = 0;
  if (!gs.on || !gs_ready()) return;
  if (gs.swap_open) {
    // (the frame before never told swapped: a pause, a surface gone; its swap query ended, the frame not counted, its
    // queries let be till the GPU is done with them)
    gs.end(GL_TIME_ELAPSED_EXT);
    gs.calls++;
    gs.swap_open = 0;
    gs.pending[gs.slot] = 2;
    gs.slot = (gs.slot + 1) % MB_GS_RING;
  }
  gs_poll();
  gs.count++;
  gs.timing = 0;
  gs.cur = -1;
  if (gs.count % (unsigned)gs.every != 0 || gs.pending[gs.slot]) return;
  gs.n[gs.slot] = 0;
  gs.cover_g = gs.cover_u = 0.0;
  gs.timing = 1;
  gs_last_timed = 1;
}

// (the host, its drawing thread, right after a frame drawn) whether that frame was timed by stage: its true GPU time
// summed apart (Android's present sample, timed_true_gpu_ms), a timed frame's against its neighbours'. Read once: a
// second read, or one after a turn that drew no frame, says 0, never the frame before's
static int gl_gpu_stages_timed_last(void) {
  int t = gs_last_timed;
  gs_last_timed = 0;
  return t;
}

// (as the frame's GL work ends, gl_present_kept) its last stage's query ended; where the host says the swap, the swap
// stage's begun (a tiler that runs the surface's pass only as it is swapped has that work there, not in main), else
// its results to be taken
static void gs_frame_end(void) {
  if (!gs.timing) return;
  if (gs.cur >= 0) {
    gs.end(GL_TIME_ELAPSED_EXT);
    gs.calls++;
  }
  gs.timing = 0;
  gs.cur = -1;
  if (gs.n[gs.slot] <= 0) return;
  gs.slot_g[gs.slot] = gs.cover_g;
  gs.slot_u[gs.slot] = gs.cover_u;
  if (gs.swap_hook && gs.n[gs.slot] < MB_GS_QUERIES) {
    // (what follows to the swap timed apart, ended as the host says the surface is swapped)
    gs.stage[gs.slot][gs.n[gs.slot]] = MB_GS_SWAP;
    gs.begin(GL_TIME_ELAPSED_EXT, gs.q[gs.slot][gs.n[gs.slot]++]);
    gs.calls++;
    gs.swap_open = 1;
    return;
  }
  if (gs.swap_hook) {
    // (no query left for the swap: the frame not counted, its stages short of a part; its queries let be till the GPU
    // is done with them)
    gs.pending[gs.slot] = 2;
    gs.slot = (gs.slot + 1) % MB_GS_RING;
    return;
  }
  gs.pending[gs.slot] = 1;
  gs.slot = (gs.slot + 1) % MB_GS_RING;
}

// (the host, its drawing thread, right after the surface's swap returned, its context current) the frame timed's swap
// stage ended, its results to be taken; nothing where no frame was timed
static void gl_gpu_stages_swapped(void) {
  if (!gs.swap_open) return;
  gs.end(GL_TIME_ELAPSED_EXT);
  gs.calls++;
  gs.swap_open = 0;
  gs.pending[gs.slot] = 1;
  gs.slot = (gs.slot + 1) % MB_GS_RING;
}

// What was timed since last taken, put back to none (any thread): `out` (22): frames timed, one in how many, then each
// stage's ms and a frame's most (main, capture, blur, adaptive, layer, other, swap: -1 where the host says no swap), the
// stages summed and a frame's most, the
// queries (passes switched) and a frame's most, the pixels the surface's pass drew of glass and of the rest (Mpx,
// summed). Whether it times at all (0: unknown, `out` left alone).
static int gl_gpu_stages_take(double *out) {
  if (!__atomic_load_n(&gs.on, __ATOMIC_ACQUIRE) || __atomic_load_n(&gs.ok, __ATOMIC_ACQUIRE) <= 0) return 0;
  pthread_mutex_lock(&gs_mu);
  out[0] = gs_frames;
  out[1] = gs_every_said;
  for (int st = 0; st < MB_GS_N; st++) {
    out[2 + st * 2] = gs_ms[st];
    out[3 + st * 2] = gs_worst[st];
  }
  if (!gs_swap_said) out[2 + MB_GS_SWAP * 2] = out[3 + MB_GS_SWAP * 2] = -1.0;
  out[16] = gs_total;
  out[17] = gs_total_worst;
  out[18] = gs_passes;
  out[19] = gs_passes_worst;
  out[20] = gs_cover_g;
  out[21] = gs_cover_u;
  gs_cover_g = gs_cover_u = 0.0;
  memset(gs_ms, 0, sizeof gs_ms);
  memset(gs_worst, 0, sizeof gs_worst);
  gs_total = gs_total_worst = gs_passes = gs_passes_worst = 0.0;
  gs_frames = 0;
  pthread_mutex_unlock(&gs_mu);
  return 1;
}

// Lightweight thread-local diagnostics for surface_part() hit/miss attribution.
enum {
  MB_SP_HIT = 0,
  MB_SP_PRECOND = 1,
  MB_SP_BAD_RECT = 2,
  MB_SP_INST_KIND = 3,
  MB_SP_CUR_AREA = 4,
  MB_SP_GLASS_PLAN = 5,
  MB_SP_RUN_KEY = 6,
  MB_SP_AGE_FAIL = 7,
  MB_SP_AGE_RANGE = 8,
  MB_SP_HIST_INVALID = 9,
  MB_SP_UNION_AREA = 10,
};

enum {
  MB_SP_PRE_DIRTY_TOLD = 1u << 0,
  MB_SP_PRE_DIRTY_WHOLE = 1u << 1,
  MB_SP_PRE_DIRTY_N = 1u << 2,
  MB_SP_PRE_SHIFT_WARM = 1u << 3,  // (retired: a tiler's scroll no longer keeps a canvas warm; the bit kept unused)
  MB_SP_PRE_CANVAS_OK = 1u << 4,
  MB_SP_PRE_PICTURES = 1u << 5,
  MB_SP_PRE_CUT_ON = 1u << 6,
  MB_SP_PRE_OVER_OTHER = 1u << 7,
  MB_SP_PRE_SETTLING = 1u << 8,
  MB_SP_PRE_OOM = 1u << 9,
  MB_SP_PRE_GLASS_FAIL = 1u << 10,
  MB_SP_PRE_VIEWS = 1u << 11,
  MB_SP_PRE_SIZE = 1u << 12,
  MB_SP_PRE_VHP = 1u << 13,
  MB_SP_PRE_STRETCHED = 1u << 14,
  MB_SP_PRE_NO_AGE = 1u << 15,
  MB_SP_PRE_PARTS_WHOLE = 1u << 16,
};

typedef struct {
  uint32_t hits;
  uint32_t misses;
  int last_reason;
  uint32_t last_sub;
  int last_age;
  int last_shown;
  // (the misses by reason, MB_SP_PRECOND..MB_SP_UNION_AREA; [MB_SP_HIT] stays 0)
  uint32_t miss_by_reason[11];
  uint32_t pre_bits[17]; // One miss may fail several preconditions.
  // Instances omitted per surface pass: the clear-coloured prefix, then any further instances
  // hidden by the floor (including the floor itself where folded into the clear).
  uint32_t red_start, main_floor_skipped;
  uint32_t cur_area_shift, cur_area_non_shift;
  uint32_t cur_area_buckets[4]; // Misses up to 45%, 70%, 90%, then the rest. Bucket 0 is (25%, 45%] by default.
  // Of the frames after an offscreen layer was written (layer_changed): the misses seen at the run (MB_SP_RUN_KEY), or
  // at vhp alone (MB_SP_PRECOND). Not that the write was the only cause: another (a new ground, too large a change) may
  // have had the frame drawn whole without it. Of the hits: those showing an offscreen layer.
  uint32_t miss_layer_written, hits_with_layer;
} MBGlSurfacePartDiag;

// Set once when Android loads the host, before drawing. Tests switch between frames.
enum {
  MB_SP_AB_AREA_45 = 1u << 0,
  MB_SP_AB_ADAPTIVE_SHIFT = 1u << 1,
  MB_SP_AB_KEEP_HISTORY = 1u << 2,
  MB_SP_AB_ALL = 7u,
  MB_SP_AB_DEFAULT = MB_SP_AB_ADAPTIVE_SHIFT | MB_SP_AB_KEEP_HISTORY,
};
static uint32_t gl_sp_ab_mask = MB_SP_AB_DEFAULT;
static inline void gl_surface_part_set_ab(uint32_t mask) { gl_sp_ab_mask = mask & MB_SP_AB_ALL; }
static inline uint32_t gl_surface_part_ab_mask(void) { return gl_sp_ab_mask; }

// The last hit's sub, age and shown, kept apart from sp_diag's last_* (which keep the last miss once there is one):
// what a span of hits alone says of its last frame (android_sp_present.h).
typedef struct {
  uint32_t sub;
  int age;
  int shown;
} MBGlSurfacePartHit;

static MBGlSurfacePartDiag sp_diag;
static MBGlSurfacePartHit sp_last_hit;
static uint32_t sp_glass_fail_sub;

static inline void gl_surface_part_diag_take(MBGlSurfacePartDiag *out) {
  if (out) *out = sp_diag;
}

static inline void gl_surface_part_diag_take_hit(MBGlSurfacePartHit *out) {
  if (out) *out = sp_last_hit;
}

// A frame's outcome counted. last_* say the last miss once any is counted (a hit after it never covers why frames
// were drawn whole), else the last hit; the last hit itself always in sp_last_hit.
static inline void sp_diag_record(int reason, uint32_t sub, int age, int shown) {
  if (reason == MB_SP_HIT) {
    sp_diag.hits++;
    sp_last_hit.sub = sub;
    sp_last_hit.age = age;
    sp_last_hit.shown = shown;
    if (sp_diag.misses) return;
  } else {
    sp_diag.misses++;
    if (reason == MB_SP_PRECOND) {
      for (int b = 0; b < 17; b++)
        if (sub & (1u << b)) sp_diag.pre_bits[b]++;
    }
    if (reason > 0 && reason < 11) sp_diag.miss_by_reason[reason]++;
  }
  sp_diag.last_reason = reason;
  sp_diag.last_sub = sub;
  sp_diag.last_age = age;
  sp_diag.last_shown = shown;
}

// (a benchmark or a replay, as it begins measuring) surface_part's counts and last reason put back to none
static inline void gl_surface_part_diag_reset(void) {
  memset(&sp_diag, 0, sizeof sp_diag);
  memset(&sp_last_hit, 0, sizeof sp_last_hit);
}

// (the same) the lookahead counts since last taken (`out`: batched, chained, chain runs), put back to 0; read only
// where asked, the counters themselves bumped as before
static inline void gl_lookahead_diag_take(int out[3]) {
  out[0] = lookahead_batched;
  out[1] = lookahead_chained;
  out[2] = lookahead_chain_runs;
  lookahead_batched = lookahead_chained = lookahead_chain_runs = 0;
}

// A benchmark's diagnostics in one (mb_render_gpu_diag_take), `out` (cap >= 32): [0..21] gl_gpu_stages_take's (-1 each
// where it times none), [22..27] surface_part's hits, misses, last reason, sub, age and shown, [28..30] lookahead's
// batched, chained and chain runs (taken: back to 0), [31] 1 where the stages were timed, else 0. 32, or 0 (`out` left
// alone) where `cap` is less. (The drawing thread, its context current: the frames timed and finished since the last
// one drawn polled first, so the last frame's results are not left for a next frame that never comes.)
static inline int32_t gl_bench_diag_take(double *out, int32_t cap) {
  if (!out || cap < 32) return 0;
  for (int i = 0; i < 32; i++) out[i] = 0.0;
  if (__atomic_load_n(&gs.on, __ATOMIC_ACQUIRE) && gs_ready()) gs_poll();
  if (gl_gpu_stages_take(out)) {
    out[31] = 1.0;
  } else {
    for (int i = 0; i < 22; i++) out[i] = -1.0;
    out[31] = 0.0;
  }
  MBGlSurfacePartDiag sp;
  gl_surface_part_diag_take(&sp);
  out[22] = sp.hits;
  out[23] = sp.misses;
  out[24] = sp.last_reason;
  out[25] = sp.last_sub;
  out[26] = sp.last_age;
  out[27] = sp.last_shown;
  int la[3];
  gl_lookahead_diag_take(la);
  out[28] = la[0];
  out[29] = la[1];
  out[30] = la[2];
  return 32;
}

static int damage_capture(const float *f, int32_t start, int32_t end, int32_t count, int32_t pieces,
                            const double *key, double *bounds) {
  Grab m;
  if (cut_on || !grab_of_with_donors(&m, f, start, end, count, active_donor_of())) return 0;
  if (bounds) {
    bounds[0] = m.px0 / cur_scale; bounds[1] = (m.top - m.pb0 - m.h) / cur_scale;
    bounds[2] = (m.px0 + m.w) / cur_scale; bounds[3] = (m.top - m.pb0) / cur_scale;
    return 1;
  }
  glass_slot *s = slot_match_under(f, start, count, pieces, &m, key, 0);
  int ok = s && mb_damage_pin(&damage_pins, start, (int)(s - slots), MB_GLASS_SLOTS - MB_MAX_DONORS - 1);
  if (!ok) {
    const float *fa = f + (size_t)start * MB_INST;
    int fk = (int)(fa[5] + 0.5f), ftid = (int)fa[20];
    sp_glass_fail_sub = (s ? 0x01000000u : 0u) | ((uint32_t)(fk & 0xff) << 16) | ((uint32_t)((-ftid) & 0xffff));
  }
  return ok;
}

// Easing changes pixels even when the app sent no damage. A slot that failed to advance last
// frame (e.g. its glass went away during a partial draw) needs a whole pass to retire it.
static int gl_add_adaptive_settling_dirty(uint64_t previous, uint64_t seen) {
  int glass = 0, words = 0;
  for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
    const mb_ad_slot *s = &ad_slots[i];
    if (!s->active || s->settle_left <= 0.0) continue;
    if (s->buried || s->updated_serial != previous ||
        !isfinite(s->cx) || !isfinite(s->cy) || !isfinite(s->hx) || !isfinite(s->hy) ||
        !(s->hx > 0 && s->hy > 0)) return 0;
    const float *q = s->bounds;
    if (!isfinite(q[0]) || !isfinite(q[1]) || !isfinite(q[2]) || !isfinite(q[3]) ||
        !(q[2] > q[0] && q[3] > q[1])) return 0;
    gl_dirty_add(q[0], q[1], (double)q[2] - q[0], (double)q[3] - q[1]);
    glass = 1;
  }
  for (int k = 0; k < MB_VEIL_MAX; k++) {
    const mb_veil_slot *v = &veil_slots[k];
    if (v->who == 0.0f || v->settle_left <= 0.0) continue;
    if (v->is_new || v->updated_serial != previous || v->seen_serial != seen ||
        !isfinite(v->cx) || !isfinite(v->cy) || !isfinite(v->hx) || !isfinite(v->hy) ||
        !(v->hx > 0 && v->hy > 0)) return 0;
    gl_dirty_add(v->cx - (double)v->hx - 2, v->cy - (double)v->hy - 2, v->hx * 2.0 + 4, v->hy * 2.0 + 4);
    words = 1;
  }
  return (glass || words) && (glass || !__atomic_load_n(&ad_settling, __ATOMIC_ACQUIRE)) &&
         (words || !veil_settling_now());
}

static int surface_area_ok(double cur[][4], int n, double most, int shift_folded) {
  double cur_area = gl_dirty_union_area(cur, n, cur_w, cur_h);
  if (cur_area > most) {
    if (shift_folded) sp_diag.cur_area_shift++;
    else sp_diag.cur_area_non_shift++;
    double ratio = cur_area / (cur_w * cur_h);
    sp_diag.cur_area_buckets[ratio <= 0.45 ? 0 : ratio <= 0.70 ? 1 : ratio <= 0.90 ? 2 : 3]++;
    sp_diag_record(MB_SP_CUR_AREA, (uint32_t)(cur_area * 1000.0 / (cur_w * cur_h)), -1, surface_run.shown);
    return 0;
  }
  return 1;
}

// Where the frame drawn straight onto the surface can repair only the parts the buffer it is given lacks: their pixels
// (GL's way up, as `cut`) into `parts`, how many (0: drawn whole). Age a means the buffer holds frame t-a: what differs
// from it is what this frame changed and what each frame swapped after t-a did, all known only while those frames
// (and t-a itself) belong to the run (surface_run). Never assume a fixed rotation. `inc` (its count in `*inc_n`, 0: not
// known) is what this frame changes against the frame swapped last, recorded once it is swapped (gl_present_surface),
// whether or not it is drawn in part. All it checks without the run (the glass's captures too) before the age is asked.
// An age below 0 (`*age_failed`): the surface could not say, or is not the one the run was drawn on: nothing recorded.
// Both current damage and total repairs are limited to 25% of the view by default.
// MB_SP_AB_AREA_45 opts into the higher limit for paired replays.
#define SURFACE_PART_MAX_AREA 0.45
static int surface_part(int (*age)(void), int32_t count, double r, double g, double b, const double state[9],
                        double inc[MB_PARTS][4], int *inc_n, int parts[MB_PARTS][4], int *age_failed, int unsafe_settling,
                        int shift_folded) {
  *inc_n = 0;
  *age_failed = 0;
  if (!dirty_told || dirty_whole || dirty_n <= 0 || dirty_n > MB_PARTS || canvas_ok ||
      pictures_missing || cut_on || over_other || unsafe_settling || gl_oom_seen || gl_glass_failed ||
      views_drawn_in() || fb_w <= 0 || fb_h <= 0 || vhp != gl_view_height() || vy0 != fb_h - vhp ||
      !isfinite(cur_scale) || !(cur_scale > 0.0) || !(cur_w > 0.0) || !(cur_h > 0.0)) {
    uint32_t pre = 0;
    if (!dirty_told) pre |= MB_SP_PRE_DIRTY_TOLD;
    if (dirty_whole) pre |= MB_SP_PRE_DIRTY_WHOLE;
    if (dirty_n <= 0 || dirty_n > MB_PARTS) pre |= MB_SP_PRE_DIRTY_N;
    if (canvas_ok) pre |= MB_SP_PRE_CANVAS_OK;
    if (pictures_missing) pre |= MB_SP_PRE_PICTURES;
    if (cut_on) pre |= MB_SP_PRE_CUT_ON;
    if (over_other) pre |= MB_SP_PRE_OVER_OTHER;
    if (unsafe_settling) pre |= MB_SP_PRE_SETTLING;
    if (gl_oom_seen) pre |= MB_SP_PRE_OOM;
    if (gl_glass_failed) pre |= MB_SP_PRE_GLASS_FAIL;
    if (views_drawn_in()) pre |= MB_SP_PRE_VIEWS;
    if (fb_w <= 0 || fb_h <= 0 || !isfinite(cur_scale) || !(cur_scale > 0.0) || !(cur_w > 0.0) || !(cur_h > 0.0))
      pre |= MB_SP_PRE_SIZE;
    if (vhp != gl_view_height() || vy0 != fb_h - vhp) pre |= MB_SP_PRE_VHP;
    // (a layer rendered leaves its own height in vhp until the frame is drawn; what else would refuse it is not asked)
    if (pre == MB_SP_PRE_VHP && surface_run.layer_written) sp_diag.miss_layer_written++;
    sp_diag_record(MB_SP_PRECOND, pre, -1, surface_run.shown);
    return 0;
  }
  double cur[MB_PARTS][4];
  memset(cur, 0, sizeof cur);
  int cur_n = 0;
  for (int i = 0; i < dirty_n; i++) {
    const double *d = dirty[i];
    if (!isfinite(d[0]) || !isfinite(d[1]) || !isfinite(d[2]) || !isfinite(d[3]) || !(d[2] > 0.0) || !(d[3] > 0.0)) {
      sp_diag_record(MB_SP_BAD_RECT, (uint32_t)(i + 1), -1, surface_run.shown);
      return 0;
    }
    double x0 = d[0] < 0.0 ? 0.0 : d[0];
    double y0 = d[1] < 0.0 ? 0.0 : d[1];
    double x1 = d[0] + d[2];
    double y1 = d[1] + d[3];
    if (!isfinite(x1) || !isfinite(y1)) {
      sp_diag_record(MB_SP_BAD_RECT, (uint32_t)(i + 1), -1, surface_run.shown);
      return 0;
    }
    if (x1 > cur_w) x1 = cur_w;
    if (y1 > cur_h) y1 = cur_h;
    if (x1 <= x0 || y1 <= y0) continue;
    cur[cur_n][0] = x0;
    cur[cur_n][1] = y0;
    cur[cur_n][2] = x1 - x0;
    cur[cur_n][3] = y1 - y0;
    cur_n++;
  }
  if (cur_n <= 0) {
    sp_diag_record(MB_SP_BAD_RECT, 0x100u | (uint32_t)dirty_n, -1, surface_run.shown);
    return 0;
  }
  int layer_shown = 0;
  if (active_scan_flags & (MB_SCAN_BLUR_LAYER | MB_SCAN_HOLE | MB_SCAN_POS_TEX)) {
    for (int32_t i = 0; i < count; i++) {
      const float *a = fbuf + (size_t)i * MB_INST;
      int k = (int)(a[5] + 0.5f), tid = mb_inst_tid(k, a[20]);
      if (k == 12) continue;
      // (an offscreen layer there, above MB_LAYER_TEX, is a picture as any: this rests on every write to one having
      // called canvas_invalidate, layer_changed, so the run holds only frames that showed it as it is now)
      if (k == 14 || k == 15 || k == 9 || (tid > MB_STREAM_TEX && tid <= MB_LAYER_TEX) || (tid > 0 && !image_tex(tid))) {
        uint32_t sub = ((uint32_t)(k & 0xff)) | (((uint32_t)(tid & 0xffffff)) << 8);
        sp_diag_record(MB_SP_INST_KIND, sub, -1, surface_run.shown);
        return 0;
      }
      if (tid > MB_LAYER_TEX) layer_shown = 1;
    }
  }
  const double limit = (gl_surface_part_ab_mask() & MB_SP_AB_AREA_45) ? SURFACE_PART_MAX_AREA : 0.25;
  const double most = limit * cur_w * cur_h;
  if (!surface_area_ok(cur, cur_n, most, shift_folded)) return 0;
  // Repair the full capture before reading an uncached backdrop from this buffer.
  const double vis_h = (double)vhp / cur_scale;
  double key[9] = {fb_w, fb_h, cur_scale, r, g, b, 0, 0, 0};
  MBGlassDamage scratch[MB_GLASS_GROUPS_MAX];
  sp_glass_fail_sub = 0;
  // Even without glass the planner clips damage to the framebuffer.
  int32_t scan_count = (active_scan_flags & MB_SCAN_GLASS) ? count : 0;
  if (!mb_glass_damage_plan_ex(fbuf, scan_count, cur, &cur_n, fb_w / cur_scale, vis_h, cur_scale,
                               active_donor_of(), damage_capture, key, NULL, scratch, MB_GLASS_GROUPS_MAX, 0) ||
      cur_n <= 0) {
    uint32_t fail_sub = sp_glass_fail_sub;
    if (!fail_sub) {
      if (cur_n <= 0) {
        fail_sub = 0x20000000u;
      } else {
        int total_glass = 0;
        for (int32_t i = 0; i < count; i++) {
          const float *gi = fbuf + (size_t)i * MB_INST;
          if (mb_is_glass_capture((int)(gi[5] + 0.5f), gi[20])) total_glass++;
        }
        fail_sub = total_glass > MB_GLASS_GROUPS_MAX ? (0x10000000u | (uint32_t)total_glass) : 0x30000000u;
      }
    }
    sp_diag_record(MB_SP_GLASS_PLAN, fail_sub, -1, surface_run.shown);
    return 0;
  }
  if (scan_count && !surface_area_ok(cur, cur_n, most, shift_folded)) return 0;
  int shown = surface_run.shown;
  if (shown <= 0 || memcmp(state, surface_run.key, sizeof surface_run.key)) {
    if (surface_run.layer_written) sp_diag.miss_layer_written++;
    sp_diag_record(MB_SP_RUN_KEY, shown <= 0 ? 0u : 1u, -1, shown);
    return 0;
  }
  memcpy(inc, cur, sizeof cur);
  *inc_n = cur_n;
  int a = age();
  if (a < 0) {
    *age_failed = 1;
    *inc_n = 0;
    sp_diag_record(MB_SP_AGE_FAIL, 0u, a, shown);
    return 0;
  }
  if (a < 1 || a > SURFACE_HIST_MAX || a > shown) {
    sp_diag_record(MB_SP_AGE_RANGE, (uint32_t)a, a, shown);
    return 0;
  }
  // (frame t-a, what the buffer holds, any record; those after it what each changed)
  double u[MB_PARTS][4];
  int u_n = cur_n;
  memcpy(u, cur, sizeof u);
  for (int o = 0; o < a; o++) {
    const surface_hist *h = &surface_run.hist[(surface_run.hist_head - o + SURFACE_HIST_MAX) % SURFACE_HIST_MAX];
    if (o == a - 1 ? h->valid == SURFACE_HIST_NONE : h->valid != SURFACE_HIST_PARTIAL) {
      sp_diag_record(MB_SP_HIST_INVALID, (uint32_t)o, a, shown);
      return 0;
    }
    if (o == a - 1) break;
    for (int i = 0; i < h->n; i++) mb_dirty_part_add(u, &u_n, MB_PARTS, h->rects[i][0], h->rects[i][1],
                                                     h->rects[i][2], h->rects[i][3]);
  }
  // Older damage can reach captures missed by this frame. Pin for the actual
  // repair, keeping only this frame's increment in the swap history.
  if (a > 1 && scan_count > 0) {
    damage_pins.mask = 0;
    sp_glass_fail_sub = 0;
    if (!mb_glass_damage_plan_ex(fbuf, scan_count, u, &u_n, fb_w / cur_scale, vis_h, cur_scale,
                                 active_donor_of(), damage_capture, key, NULL, scratch, MB_GLASS_GROUPS_MAX, 0)) {
      sp_diag_record(MB_SP_GLASS_PLAN, sp_glass_fail_sub, a, shown);
      return 0;
    }
  }
  if (gl_dirty_union_area(u, u_n, cur_w, cur_h) > most) {
    sp_diag_record(MB_SP_UNION_AREA, 1u, a, shown);
    return 0;
  }
  // (parts that overlap merged where little is wasted: each is a pass drawing the scene again within it)
  for (int i = 0; i < u_n; i++) {
    u[i][2] += u[i][0];
    u[i][3] += u[i][1];
  }
  for (int merged = 1; merged;) {
    merged = 0;
    for (int i = 0; i < u_n && !merged; i++) {
      for (int j = i + 1; j < u_n; j++) {
        if (!mb_damage_mergeable(u[i], u[j])) continue;
        u[i][0] = fmin(u[i][0], u[j][0]);
        u[i][1] = fmin(u[i][1], u[j][1]);
        u[i][2] = fmax(u[i][2], u[j][2]);
        u[i][3] = fmax(u[i][3], u[j][3]);
        memmove(u[j], u[j + 1], sizeof u[0] * (size_t)(u_n - j - 1));
        u_n--;
        merged = 1;
        break;
      }
    }
  }
  for (int i = 0; i < u_n; i++) {
    u[i][2] -= u[i][0];
    u[i][3] -= u[i][1];
  }
  // (as take_parts: whole pixels round it, and one more; never under the soft keyboard)
  int n = 0;
  double drawn = 0.0;
  for (int i = 0; i < u_n; i++) {
    if (u[i][0] * cur_scale >= fb_w || u[i][1] * cur_scale >= vhp ||
        (u[i][0] + u[i][2]) * cur_scale <= 0.0 || (u[i][1] + u[i][3]) * cur_scale <= 0.0) continue;
    if ((u[i][1] + u[i][3]) * cur_scale > vhp + 0.5) {
      sp_diag_record(MB_SP_UNION_AREA, 2u, a, shown);
      return 0;
    }
    int x0 = (int)floor(u[i][0] * cur_scale) - 1, y0 = (int)floor(u[i][1] * cur_scale) - 1;
    int x1 = (int)ceil((u[i][0] + u[i][2]) * cur_scale) + 1;
    int y1 = (int)ceil((u[i][1] + u[i][3]) * cur_scale) + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > fb_w) x1 = fb_w;
    if (y1 > vhp) y1 = vhp;
    if (x1 <= x0 || y1 <= y0) continue;
    parts[n][0] = x0;
    parts[n][1] = fb_h - y1;
    parts[n][2] = x1 - x0;
    parts[n][3] = y1 - y0;
    drawn += (double)parts[n][2] * parts[n][3];
    n++;
  }
  // (what the passes write all told, overlaps counted each time, held to the same share of what shows with room for
  // the pixel added round each part)
  if (n <= 0 || drawn > (limit + 0.05) * fb_w * vhp) {
    sp_diag_record(MB_SP_UNION_AREA, 3u, a, shown);
    return 0;
  }
  sp_diag.hits_with_layer += layer_shown;
  sp_diag_record(MB_SP_HIT, (uint32_t)n, a, shown);
  return n;
}

static void frame_donor_plan(int32_t count) {
  if (!(active_scan_flags & MB_SCAN_GLASS)) {
    donor_plan_ok = count > 0 && fbuf && !donor_force_off;
    donor_elig_n = donor_delegated_count = donor_occ_scans = 0;
    return;
  }
  compute_donor_plan(fbuf, count, (float)(cur_w > 0.0 ? cur_w : fb_w / (cur_scale > 0.0 ? cur_scale : 1.0)),
                     (float)(cur_h > 0.0 ? cur_h : fb_h / (cur_scale > 0.0 ? cur_scale : 1.0)), (float)cur_scale);
}

// `age` (NULL: no buffer of the surface's is known) as surface_part asks it; `set_damage` (NULL: none) told the parts a
// frame drawn in part repairs before anything is drawn onto the surface (EGL_KHR_partial_update), never for one whole.
static void gl_present_surface(int32_t count, double r, double g, double b, int (*age)(void),
                               void (*set_damage)(const int (*)[4], int)) {
  kept_count = count;
  kept_scan_flags = active_scan_flags;
  int ahead_fg = !offscreen;
  uint64_t begin_ns = ahead_fg ? gl_progs_ahead_frame_begin() : 0;
  gs_frame_begin();
  ad_poll_readbacks();
  ad_settle_read();
  glass_drawn = 0;
  ad_mode = 1;
  ad_cur_dt = ad_next_dt();
  ad_frame_serial++;
  for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
    mb_ad_slot *s = &ad_slots[i];
    if (!s->active || s->since_serial == ad_frame_serial) continue;
    if (ad_cur_dt > 0.0) s->since_change = fmin(s->since_change + ad_cur_dt, 1.0);
    s->since_serial = ad_frame_serial;
  }
  // (the bare words' slots in their place, and the frame's donors, once a frame: the damage closed over them below and
  // every pass drawing it, draw_into_rects, use the same)
  if (active_scan_flags & MB_SCAN_VEIL) veil_assign(fbuf, count, ad_frame_serial);
  frame_donor_plan(count);
  donor_plan_ready = 1;
  // A tiler keeps no canvas to shift. Redraw the entire scroll clip along with any other damage.
  int stretched = shift_stretched();
  int parts_whole_now = gl_parts_whole;
  int adaptive_shift = (gl_surface_part_ab_mask() & MB_SP_AB_ADAPTIVE_SHIFT) != 0;
  int shift_folded = 0;
  if (shift_has && !offscreen && parts_whole_now) {
    shift_has = 0;
    if (adaptive_shift && isfinite(shift_cx) && isfinite(shift_cy) && isfinite(shift_cw) && isfinite(shift_ch) &&
        isfinite(shift_cx + shift_cw) && isfinite(shift_cy + shift_ch) && shift_cw > 0 && shift_ch > 0) {
      gl_dirty_add(shift_cx, shift_cy, shift_cw, shift_ch);
      shift_folded = 1;
    } else
      dirty_whole = 1;
  }
  int shift_warm = shift_has && !offscreen && !canvas_ok && !stretched;
  if (shift_has && !shift_warm &&
      (!canvas_ok || (!offscreen && (!canvas_fb || canvas_w != fb_w || canvas_h != fb_h)) || stretched)) {
    shift_has = 0;
    dirty_whole = 1;
  }
  int whole = !dirty_told || dirty_whole || pictures_missing || views_drawn_in() || (!offscreen && parts_whole_now);
  if (whole) shift_has = 0;
  int try_surface = age && !offscreen && parts_whole_now && !stretched;
  int unsafe_settling = 0;
  if (gl_adaptive_settling() && (!whole || try_surface))
    unsafe_settling = !adaptive_shift || !dirty_told || dirty_whole ||
                      !gl_add_adaptive_settling_dirty(ad_frame_serial - 1, ad_frame_serial);
  if (!whole && unsafe_settling) dirty_whole = 1;
  damage_pins.mask = 0;
  // (read before surface_forget: a swap not reported after this frame leaves nothing of the run to the next)
  const int prev_shown = surface_run.shown;
  const double state[9] = {fb_w, fb_h, cur_w, cur_h, cur_scale, r, g, b, g_light_angle};
  double inc[MB_PARTS][4];
  int inc_n = 0, direct_parts[MB_PARTS][4], age_failed = 0;
  int direct = 0;
  if (try_surface) {
    direct = surface_part(age, count, r, g, b, state, inc, &inc_n, direct_parts, &age_failed, unsafe_settling, shift_folded);
  } else if (!offscreen) {
    uint32_t pre = 0;
    if (!age) pre |= MB_SP_PRE_NO_AGE;
    if (!parts_whole_now) pre |= MB_SP_PRE_PARTS_WHOLE;
    if (stretched) pre |= MB_SP_PRE_STRETCHED;
    sp_diag_record(MB_SP_PRECOND, pre, -1, prev_shown);
  }
  if (!direct) damage_pins.mask = 0;
  surface_forget();
  if (!whole && !dirty_whole && dirty_n && !damage_close_off) {
    int height = gl_view_height();
    double stretch_w = floor(cur_w * cur_scale + 0.5) != fb_w ? cur_w : 0.0;
    double stretch_h = height == fb_h && floor(cur_h * cur_scale + 0.5) != fb_h ? cur_h : 0.0;
    double key[9] = {fb_w, fb_h, cur_scale, r, g, b, over_other, stretch_w, stretch_h};
    int probe = !cut_on && vhp == height && vy0 == fb_h - height && !gl_adaptive_settling();
    int32_t scan_count = (active_scan_flags & MB_SCAN_GLASS) ? count : 0;
    if (!mb_glass_damage_plan(fbuf, scan_count, dirty, &dirty_n, fb_w / cur_scale, fb_h / cur_scale,
                                                 cur_scale, active_donor_of(), probe ? damage_capture : NULL, key, NULL))
      dirty_whole = 1;
  }
  if (!offscreen && !whole && dirty_told && !dirty_whole && dirty_n > 0 && cur_w > 0.0 && cur_h > 0.0) {
    if (gl_dirty_union_area(dirty, dirty_n, cur_w, cur_h) >= 0.65 * cur_w * cur_h) dirty_whole = 1;
  }
  if (dirty_whole) {
    whole = 1;
    shift_has = 0;
  }
  if (direct) whole = 0;
  // Only the passes for this present. Layers and readbacks also call draw_into_rects.
  uint32_t floor_before = main_floor_skipped, clear_before = clear_skipped;
  gl_present_drawn(r, g, b, (const int (*)[4])direct_parts, direct, set_damage);
  sp_diag.main_floor_skipped += main_floor_skipped - floor_before;
  sp_diag.red_start += clear_skipped - clear_before;
  gs_frame_end();
  damage_pins.mask = 0;
  donor_plan_ready = 0;
  ad_rb_finish(ad_frame_serial);
  ad_finalize_frame(whole, ad_frame_serial);
  veil_finalize_frame(whole, ad_frame_serial);
  int drew_glass = glass_drawn;
  if (!offscreen) surface_run.layer_written = 0;
  glass_idle_tick();
  // A validated increment includes easing boxes even if the buffer was too old to repair.
  // Without it (e.g. a capture changed), restart the run from the complete buffer.
  if (age && !age_failed && !offscreen && parts_whole_now && !stretched && !encode_missing && !level_failed && !gl_oom_seen &&
      !gl_glass_failed && !over_other && !views_drawn_in() && !cut_on &&
      !canvas_ok && !pictures_missing && fb_w > 0 && fb_h > 0 && vhp == gl_view_height() && vy0 == fb_h - vhp &&
      isfinite(cur_scale) && g_light_angle == state[8]) {
    if (inc_n > 0) {
      surface_run.pend_valid = SURFACE_HIST_PARTIAL;
      surface_run.pend_reset = 0;
      surface_run.pend_n = inc_n;
      memcpy(surface_run.pend_rects, inc, sizeof inc);
      surface_run.pending = prev_shown < SURFACE_HIST_MAX ? prev_shown + 1 : SURFACE_HIST_MAX;
    } else {
      surface_run.pend_valid = SURFACE_HIST_FULL;
      surface_run.pend_reset = 1;
      surface_run.pend_n = 0;
      memcpy(surface_run.pend_key, state, sizeof state);
      surface_run.pending = 1;
    }
  }
  if (ahead_fg) gl_progs_ahead_frame_end(begin_ns, count, active_scan_flags, drew_glass);
  // (the surface's context's first frame drawn: what it has no program of yet made ahead, not in a frame that first
  // needs it; never offscreen, which has no binary cache set: an offscreen renderer's draws stay all on its thread)
  if (!offscreen && __atomic_exchange_n(&ahead_rearm, 0, __ATOMIC_ACQ_REL)) ahead_due = 1;
  char ahead_dir[512];
  if (ahead_due && !offscreen && prog_cache_dir_copy(ahead_dir)) {
    ahead_due = 0;
#ifdef MB_PROGS_AHEAD
    pthread_mutex_lock(&ahead_mu);
    unsigned gen = ahead_gen, all = (ahead_claimed & slots_all()) == slots_all();
    pthread_mutex_unlock(&ahead_mu);
    if (!all) progs_ahead_start(gen);
#endif
  }
}

static void gl_present_kept(int32_t count, double r, double g, double b) {
  uint32_t saved = active_scan_flags;
  active_scan_flags = kept_scan_flags;
  gl_present_surface(count, r, g, b, NULL, NULL);
  active_scan_flags = saved;
}

// An inactive view's skipped draw still swaps. The view generation changes even if the same
// window returns with its context intact. Zero means the frame must also service a redraw.
// `set_damage` (NULL: the surface has no EGL_KHR_partial_update) as gl_present_surface tells it.
static inline void gl_present_window_damage(int view_gen, int (*age)(void),
                                            void (*set_damage)(const int (*)[4], int)) {
  if (surface_run.last_view != view_gen) surface_forget();
  surface_run.last_view = view_gen;
  uint32_t saved = active_scan_flags;
  active_scan_flags = kept_scan_flags;
  gl_present_surface(kept_count, kept_r, kept_g, kept_b, view_gen ? age : NULL, view_gen ? set_damage : NULL);
  active_scan_flags = saved;
}
static inline void gl_present_window(int view_gen, int (*age)(void)) { gl_present_window_damage(view_gen, age, NULL); }

static int gl_adaptive_step_window_damage(int view_gen, int (*age)(void),
                                           void (*set_damage)(const int (*)[4], int)) {
  if (!gl_adaptive_settling() || kept_count <= 0 || !fbuf) return 0;
  int window = view_gen && age && gl_parts_whole && !offscreen;
  if (window) {
    // Even the swap on which the last readback arrives must repair an old backbuffer.
    // Keep the final boxes before either poll clears them. Identical parts coalesce.
    dirty_told = 1;
    dirty_whole = dirty_n = shift_has = 0;
    if (!gl_add_adaptive_settling_dirty(ad_frame_serial, ad_frame_serial)) dirty_whole = 1;
  }
  int need = gl_poll_adaptive_settling();
  if (window) {
    gl_present_window_damage(view_gen, age, set_damage);
  } else if (need) {
    dirty_told = 1;
    dirty_whole = dirty_n = shift_has = 0;
    gl_present_kept(kept_count, kept_r, kept_g, kept_b);
  } else if (!offscreen) {
    surface_forget();
    if (canvas_ok && canvas_fb) canvas_shown();
    else draw_kept();
  }
  return need;
}

static int gl_adaptive_step(void) { return gl_adaptive_step_window_damage(0, NULL, NULL); }

// `direct_n` > 0: the frame drawn straight onto the surface only within `direct` (surface_part), the surface told of
// them first (`set_damage`, NULL: not).
static void gl_present_drawn(double r, double g, double b, const int (*direct)[4], int direct_n,
                             void (*set_damage)(const int (*)[4], int)) {
  kept_r = r;
  kept_g = g;
  kept_b = b;
  int do_shift = shift_has;
  shift_has = 0;
  if (views_drawn_in()) {
    canvas_invalidate();
    dirty_told = 0;
    do_shift = 0;
  }
  if (offscreen) {
    if (do_shift && canvas_ok && dirty_told && !dirty_whole && !pictures_missing) {
      // (the parts taken first: the blit leaves out what they redraw)
      int parts[MB_PARTS][4];
      int n_parts = take_parts(1, parts);
      if (n_parts >= 0) ensure_canvas2();
      if (n_parts >= 0 && canvas_fb2 && canvas_shift_blit(target_fb, canvas_fb2, (const int (*)[4])parts, n_parts)) {
        if (n_parts > 0) {
          draw_into_rects(canvas_fb2, (const int (*)[4])parts, n_parts);
          pictures_missing = encode_missing;
        }
        glDisable(GL_SCISSOR_TEST);
        gl_bind_fb(GL_READ_FRAMEBUFFER, canvas_fb2);
        gl_bind_fb(GL_DRAW_FRAMEBUFFER, target_fb);
        glBlitFramebuffer(0, 0, fb_w, fb_h, 0, 0, fb_w, fb_h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        gl_bind_fb(GL_FRAMEBUFFER, target_fb);
      } else {
        draw_into_rects(target_fb, NULL, -1);
        pictures_missing = encode_missing;
      }
    } else {
      draw_parts(target_fb, canvas_ok);
    }
    canvas_ok = 1;
  } else if (!dirty_told || dirty_whole || pictures_missing || gl_parts_whole) {
    dirty_told = dirty_whole = dirty_n = 0;
    // (straight onto the surface, without a canvas)
    if (direct_n > 0) {
      // (the buffer holds the frame it was swapped with, never discarded nor copied over whole: #1114, #1118)
      canvas_invalidate();
      if (set_damage) set_damage(direct, direct_n);
      draw_into_rects(target_fb, direct, direct_n);
      pictures_missing = encode_missing;
    } else {
      canvas_invalidate();
      draw_into(target_fb, 0);
      pictures_missing = encode_missing;
    }
  } else {
    ensure_canvas();
    if (!canvas_fb) {
      dirty_told = dirty_whole = dirty_n = 0;
      draw_into(target_fb, 0);
      pictures_missing = encode_missing;
    } else if (do_shift && canvas_ok) {
      // (the parts taken first: the blit leaves out what they redraw)
      int parts[MB_PARTS][4];
      int n_parts = take_parts(1, parts);
      if (n_parts >= 0) ensure_canvas2();
      if (n_parts >= 0 && canvas_fb2 && canvas_shift_blit(canvas_fb, canvas_fb2, (const int (*)[4])parts, n_parts)) {
        if (n_parts > 0) {
          draw_into_rects(canvas_fb2, (const int (*)[4])parts, n_parts);
          pictures_missing = encode_missing;
        }
        GLuint tmp_fb = canvas_fb, tmp_tex = canvas_tex;
        canvas_fb = canvas_fb2;
        canvas_tex = canvas_tex2;
        canvas_fb2 = tmp_fb;
        canvas_tex2 = tmp_tex;
      } else {
        draw_into_rects(canvas_fb, NULL, -1);
        pictures_missing = encode_missing;
      }
    } else {
      draw_parts(canvas_fb, canvas_ok);
    }
    if (canvas_fb) {
      canvas_ok = 1;
      canvas_shown();
    }
  }
  if (pictures_missing) canvas_invalidate();
  gl_finish_oom_trim();
}

// The canvas onto the surface (target_fb), whole.
static void canvas_shown(void) {
  // (the surface's own, fb_w x fb_h as it was told, written whole by the blit, unscissored: what it held let go first,
  // so a tiler does not load the surface into its tiles only to cover them; the whole attachment overwritten, #598's
  // partial write is not. A framebuffer of the caller's (target_fb != 0) is kept: it may be drawn over after)
  if (target_fb == 0) {
    gl_blit_whole_final(canvas_fb, 0, 0, fb_w, fb_h, target_fb, fb_w, fb_h, 1);
  } else {
    glDisable(GL_SCISSOR_TEST);
    gl_bind_fb(GL_READ_FRAMEBUFFER, canvas_fb);
    gl_bind_fb(GL_DRAW_FRAMEBUFFER, target_fb);
    glBlitFramebuffer(0, 0, fb_w, fb_h, 0, 0, fb_w, fb_h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
  }
  gl_bind_fb(GL_FRAMEBUFFER, target_fb);
}

// The frame presented last, drawn again into a framebuffer of its own the surface's size (as on the surface: what the
// surface holds is gone once it is shown): read_fb, bound as it returns.
static GLuint read_fb, read_tex;
static int read_w, read_h;

static void draw_kept_read(void) {
  if (!read_fb || read_w != fb_w || read_h != fb_h) {
    if (read_fb) {
      glDeleteFramebuffers(1, &read_fb);
      glDeleteTextures(1, &read_tex);
    }
    glGenTextures(1, &read_tex);
    glBindTexture(GL_TEXTURE_2D, read_tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, fb_w, fb_h);
    glGenFramebuffers(1, &read_fb);
    gl_bind_fb(GL_FRAMEBUFFER, read_fb);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, read_tex, 0);
    read_w = fb_w;
    read_h = fb_h;
  }
  int prev_ad_mode = ad_mode;
  if (ad_mode > 0) ad_mode = 0;
  draw_into(read_fb, 0);
  ad_mode = prev_ad_mode;
  gl_bind_fb(GL_FRAMEBUFFER, read_fb);
}

// Records sticky GL_OUT_OF_MEMORY; actual VRAM eviction is deferred to frame boundary (gl_finish_oom_trim)
// so a mid-frame allocation failure never deletes an active outer blur-layer FBO or glass texture in flight.
static void gl_record_oom(void) {
  gl_oom_seen = 1;
  gl_oom_trim_pending = 1;
}

static void gl_finish_oom_trim(void) {
  if (!gl_oom_trim_pending) return;
  gl_oom_trim_pending = 0;
  glass_free();
  blur_layers_free();
  inst_tex_free();
  glass_idle_frames = 0;
  if (canvas_fb2) {
    glDeleteFramebuffers(1, &canvas_fb2);
    glDeleteTextures(1, &canvas_tex2);
    canvas_fb2 = canvas_tex2 = 0;
    canvas2_w = canvas2_h = 0;
  }
  canvas_invalidate();
  shift_has = 0;
}

// Drains GLES error queue on allocation/FBO failure paths only (never called on healthy per-frame draws, keeping
// scroll_blur at 0 glGetError driver syncs) and captures GL_OUT_OF_MEMORY.
static void gl_drain_errors(void) {
  int saw_oom = 0;
  for (int i = 0; i < 16; i++) {
    GLenum err = glGetError();
    if (err == GL_NO_ERROR) break;
    if (err == GL_OUT_OF_MEMORY) saw_oom = 1;
  }
  if (saw_oom) gl_record_oom();
}

// Sticky, independent flags: an actual GL_OUT_OF_MEMORY (1), or no usable glass after recovery (2).
int mb_render_take_gpu_error(void) {
  gl_finish_oom_trim();
  int flags = (gl_oom_seen ? 1 : 0) | (gl_glass_failed ? 2 : 0);
  gl_oom_seen = gl_glass_failed = 0;
  return flags;
}

// GL thread only. The host also reads this deadline when choosing solid glass for the app frame.
// Repeated glass failures while drawing a queued frame must not move the deadline.
static int64_t gl_solid_step(int64_t until, int64_t now, int flags) {
  if (until > now) return until;
  if (flags) return now + 15000000000LL;
  if (until) {
    prog_failed[MB_SLOT_POST] = 0;
    prog_failed[MB_PROG_FROSTED] = 0;
    prog_failed[MB_PROG_LIQUID_PLAIN] = 0;
    prog_failed[MB_PROG_LIQUID_SINGLE] = 0;
    prog_failed[MB_PROG_LIQUID_MERGED] = 0;
    prog_failed[MB_SLOT_LIQUID_FAST] = 0;
    slots_invalidate();
    canvas_invalidate();
    pictures_missing = 1;
  }
  return 0;
}

// What drawing holds beyond what frames need given back (the window hidden, the app put away; its context current):
// glass's textures and the read back's framebuffer. A frame after makes what it needs again as it draws.
void mb_render_trim(void) {
  gl_oom_trim_pending = 0;
  gl_surface_told();
  // Allow a fresh attempt after dropping all fallback captures. Redraw even an offscreen canvas in full.
  for (int i = 0; i < MB_SLOTS; i++) {
    if (prog_failed[i]) canvas_invalidate();
    prog_failed[i] = 0;
  }
  glass_free();
  blur_layers_free();
  glass_idle_frames = 0;
  if (read_fb) {
    glDeleteFramebuffers(1, &read_fb);
    glDeleteTextures(1, &read_tex);
    read_fb = read_tex = 0;
    read_w = read_h = 0;
  }
  if (canvas_fb2) {
    glDeleteFramebuffers(1, &canvas_fb2);
    glDeleteTextures(1, &canvas_tex2);
    canvas_fb2 = canvas_tex2 = 0;
    canvas2_w = canvas2_h = 0;
  }
  shift_has = 0;
  if (!offscreen) {
    if (canvas_fb) {
      glDeleteFramebuffers(1, &canvas_fb);
      glDeleteTextures(1, &canvas_tex);
    }
    canvas_fb = canvas_tex = 0;
    canvas_w = canvas_h = 0;
    canvas_invalidate();
    dirty_told = dirty_whole = dirty_n = 0;
  }
  inst_tex_free();
  glFlush();
}

// That frame's pixels in the rectangle x, y, w × h (from the top left) into `out` as RGBA, premultiplied, rows from
// the top (host_native.pion drawn_pixels; on the thread the app runs on, its context current): 1 when read, 0 where the
// rectangle is not all in the frame.
static int32_t gles_drawn_pixels(int32_t x, int32_t y, int32_t w, int32_t h, uint8_t *out) {
  if (!out || kept_count <= 0 || fb_w <= 0 || fb_h <= 0 || w <= 0 || h <= 0 || x < 0 || y < 0 || x + w > fb_w ||
      y + h > fb_h)
    return 0;
  GLuint was = target_fb;
  draw_kept_read();
  size_t row = (size_t)w * 4;
  unsigned char *px = malloc(row * h);
  gl_bind_fb(GL_READ_FRAMEBUFFER, read_fb);
  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  // (GL's rows from the foot: the app's top is the surface's)
  glReadPixels(x, fb_h - y - h, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
  for (int r = 0; r < h; r++) memcpy(out + row * r, px + row * (h - 1 - r), row);
  free(px);
  gl_bind_fb(GL_FRAMEBUFFER, was);
  return 1;
}

// Instances never presented (a shot's, packages/ui/src/shot.pion) drawn as a frame is, but `scale` pixels a point into a
// picture of their own w × h (their 0, 0 its top left), on the ground r, g, b, and its pixels into `out` as
// mb_render_drawn_pixels gives the frame's: the frame kept, and the size frames are drawn at, set aside while they are
// drawn in its place, then put back (what a native view's picture redraws is the frame as it was). 1 when read.
static int32_t gles_pixels_of(const float *inst, int32_t count, double r, double g, double b, double scale,
                              int32_t w, int32_t h, uint8_t *out) {
  if (!out || count <= 0 || !(scale > 0) || w <= 0 || h <= 0) return 0;
#ifdef GL_ATLAS_FLUSH
  GL_ATLAS_FLUSH();
#endif
  float *kf = fbuf;
  size_t kc = fcap;
  int32_t kn = kept_count;
  uint32_t saved_kept = kept_scan_flags, saved_active = active_scan_flags;
  double kr = kept_r, kg = kept_g, kb = kept_b;
  int kfw = fb_w, kfh = fb_h;
  double kw = cur_w, kh = cur_h, ks = cur_scale;
  size_t n = (size_t)count * MB_INST;
  // (two extra slots for ground + blur-layer composite, plus a row of the shapes' pieces: segs_upload reads whole rows)
  fcap = n + 2 * MB_INST;
  fbuf = malloc(fcap * sizeof(float));
  memcpy(fbuf, inst, n * sizeof(float));
  kept_count = count;
  kept_scan_flags = active_scan_flags = ~0u;
  kept_r = r;
  kept_g = g;
  kept_b = b;
  fb_w = w;
  fb_h = h;
  cur_scale = scale;
  cur_w = w / scale;
  cur_h = h / scale;
  int prev_ad_mode = ad_mode;
  ad_mode = -1;
  int32_t ok = gles_drawn_pixels(0, 0, w, h, out);
  ad_mode = prev_ad_mode;
  free(fbuf);
  fbuf = kf;
  fcap = kc;
  kept_count = kn;
  kept_scan_flags = saved_kept;
  active_scan_flags = saved_active;
  kept_r = kr;
  kept_g = kg;
  kept_b = kb;
  fb_w = kfw;
  fb_h = kfh;
  cur_w = kw;
  cur_h = kh;
  cur_scale = ks;
  return ok;
}

#ifndef MB_HOST_THREADS
int32_t mb_render_drawn_pixels(int32_t x, int32_t y, int32_t w, int32_t h, moonbit_bytes_t out) {
  if (!out || w <= 0 || h <= 0 || (size_t)w > SIZE_MAX / 4u / (size_t)h) return 0;
  if ((size_t)Moonbit_array_length(out) < (size_t)w * (size_t)h * 4u) return 0;
  return gles_drawn_pixels(x, y, w, h, out);
}

int32_t mb_render_pixels_of(const float *inst, int32_t count, double r, double g, double b, double scale, int32_t w,
                            int32_t h, moonbit_bytes_t out) {
  if (!out || w <= 0 || h <= 0 || (size_t)w > SIZE_MAX / 4u / (size_t)h) return 0;
  if ((size_t)Moonbit_array_length(out) < (size_t)w * (size_t)h * 4u) return 0;
  return gles_pixels_of(inst, count, r, g, b, scale, w, h, out);
}
#endif

// The frame kept drawn whole onto the surface again (a native view's picture changed: Android's Native.redraw),
// straight onto it as a frame presented whole is (gl_present): the canvas then holds no frame.
static void draw_kept(void) {
  int ahead_fg = !offscreen;
  uint64_t begin_ns = ahead_fg ? gl_progs_ahead_frame_begin() : 0;
  uint32_t saved = active_scan_flags;
  active_scan_flags = kept_scan_flags;
  draw_into(target_fb, 0);
  active_scan_flags = saved;
  if (!offscreen) canvas_invalidate();
  if (ahead_fg) gl_progs_ahead_frame_end(begin_ns, kept_count, kept_scan_flags, glass_drawn);
}

// The frame kept drawn into framebuffer `fb` (the surface's size): `part` 1, only the part `cut` over what it holds
// (the frame's ground there first), else all of it, cleared to the ground. Whether a picture was missing in
// encode_missing.
// Instances first to first + n drawn (GLES has no base instance: u_base_inst says where they start in inst_tex).
static void draw_run(int32_t first, int32_t n) {
  gs_cover(first, n, 0);
  set_base_inst(first);
  glDrawArraysInstanced(GL_TRIANGLES, 0, 6, n);
}

static void draw_glass_run(int32_t start, int32_t count, int kind, int merged_liquid, int gs_merged) {
  int is_prog = (kind == 5 && fbuf[start * MB_INST + 22] < -0.5f);
  if ((kind == 6 || is_prog) && gthrough > 0.5f && prog_cur && prog_cur->through >= 0) {
    int32_t n = merged_liquid ? 1 : count;
    float saved = gthrough;
    for (int32_t i = 0; i < n; i++) {
      int32_t j = start + i;
      int keep_merged = merged_liquid && gs_merged;
      gs_cover(keep_merged ? start : j, keep_merged ? count : 1, keep_merged ? 1 : 0);
      set_base_inst(j);
      gthrough = 2.0f;
      glUniform1f(prog_cur->through, 2.0f);
      glBlendFunc(GL_ZERO, GL_ONE_MINUS_SRC_ALPHA);
      glDrawArraysInstanced(GL_TRIANGLES, 0, 6, 1);
      gthrough = saved;
      glUniform1f(prog_cur->through, saved);
      glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
      glDrawArraysInstanced(GL_TRIANGLES, 0, 6, 1);
    }
    return;
  }
  if (gs_merged) {
    gs_cover(start, count, 1);
    set_base_inst(start);
    glDrawArraysInstanced(GL_TRIANGLES, 0, 6, merged_liquid ? 1 : count);
    return;
  }
  draw_run(start, merged_liquid ? 1 : count);
}

// A blur layer's composite, one instance `comp`, drawn from the next of bl_comp_ring on unit 7 (inst_tex, the frame's,
// put back after): inst_tex never written while the frame draws from it, a composite's texture written again only
// MB_BL_COMP_RING composites later (reuse deferred past the draws likely in flight). (gs_first: the instance its pixels
// are counted as)
static void draw_comp(const float *comp, int32_t gs_first) {
  bl_comp_slot = (bl_comp_slot + 1) & (MB_BL_COMP_RING - 1);
  GLuint *ct = &bl_comp_ring[bl_comp_slot];
  if (!*ct) {
    *ct = inst_tex_make(16, 1);
    if (!*ct) {
      // (the layer not drawn back: the frame not kept as whole)
      encode_missing = 1;
      glActiveTexture(GL_TEXTURE7);
      glBindTexture(GL_TEXTURE_2D, inst_tex ? inst_tex : stand_tex);
      return;
    }
  }
  glActiveTexture(GL_TEXTURE7);
  glBindTexture(GL_TEXTURE_2D, *ct);
  // (one row read as it lies: nothing of a host's own uploads left set)
  glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
  glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
  glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
  glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 16, 1, GL_RGBA, GL_FLOAT, comp);
  gs_cover(gs_first, 1, 0);
  set_base_inst(0);
  glDrawArraysInstanced(GL_TRIANGLES, 0, 6, 1);
  glBindTexture(GL_TEXTURE_2D, inst_tex ? inst_tex : stand_tex);
}

// Instances start to end drawn, each that pays for it in strips (bands.h), the
// rest as they come.
static void draw_banded(int32_t start, int32_t end, int32_t count, int allow_flat_compile) {
  int top = vy0 + vhp;
  MBStrip to = cut_on ? mb_strip(cut[0], top - (cut[1] + cut[3]), cut[0] + cut[2], top - cut[1]) : mb_strip(0, 0, fb_w, vhp);
  MBStrip st[MB_STRIPS];
  int32_t s = start;
  for (int32_t i = start; i < end; i++) {
    if (!mb_band_kind(fbuf, i)) continue;
    int n = mb_bands(fbuf, i, count, (float)cur_scale, to, st);
    if (n < 0) continue;
    int has_flat = 0;
    for (int k = 0; k < n; k++)
      if (st[k].flat) {
        has_flat = 1;
        break;
      }
    if (has_flat && !prog_flat) {
      ensure_prog_flat_impl(allow_flat_compile ? 0 : 2);
      if (!prog_flat) continue;
    }
    if (i > s) draw_run(s, i - s);
    glEnable(GL_SCISSOR_TEST);
    // (its pixels those of its strips, each as its scissor cuts it: gs_cover_strip, not again as a whole by draw_run)
    gs.banding = 1;
    for (int k = 0; k < n; k++) {
      if (k == 0 || st[k].flat != st[k - 1].flat) {
        gl_use(st[k].flat ? prog_flat : prog_now);
        if (st[k].flat) glUniform2f(uf_vp, (float)cur_w, (float)cur_h);
      }
      if (band_lv_on) {
        // (into lv[0] for a lookahead chain: the strip moved to where the copy is, cut to it)
        if (k == 0) lookahead_chain_bands++;
        int x0 = st[k].x0 - band_lv_x, y0 = top - st[k].y1 - band_lv_y;
        int x1 = st[k].x1 - band_lv_x, y1 = top - st[k].y0 - band_lv_y;
        if (x0 < band_lv_sx0) x0 = band_lv_sx0;
        if (y0 < band_lv_sy0) y0 = band_lv_sy0;
        if (x1 > band_lv_sx1) x1 = band_lv_sx1;
        if (y1 > band_lv_sy1) y1 = band_lv_sy1;
        if (x1 <= x0 || y1 <= y0) continue;
        glScissor(x0, y0, x1 - x0, y1 - y0);
        gs_cover_strip(x0, y0, x1, y1);
      } else {
        glScissor(st[k].x0, top - st[k].y1, st[k].x1 - st[k].x0, st[k].y1 - st[k].y0);
        gs_cover_strip(st[k].x0, st[k].y0, st[k].x1, st[k].y1);
      }
      draw_run(i, 1);
    }
    gs.banding = 0;
    if (n > 0 && st[n - 1].flat) gl_use(prog_now);
    if (band_lv_on) glScissor(band_lv_sx0, band_lv_sy0, band_lv_sx1 - band_lv_sx0, band_lv_sy1 - band_lv_sy0);
    else if (cut_on) glScissor(cut[0], cut[1], cut[2], cut[3]);
    else glDisable(GL_SCISSOR_TEST);
    s = i + 1;
  }
  if (end > s) draw_run(s, end - s);
}

// A blur layer's pyramid level bound and cleared over (0, 0, w + 1, h + 1), left scissored to it (the caller's pass
// written within it; it turns the scissor off after).
static void bl_py_clear(const level *l, int w, int h) {
  gl_bind_fb(GL_FRAMEBUFFER, l->fb);
  glEnable(GL_SCISSOR_TEST);
  glScissor(0, 0, w + 1 < l->w ? w + 1 : l->w, h + 1 < l->h ? h + 1 : l->h);
  glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
  glClear(GL_COLOR_BUFFER_BIT);
}

// (1: the parts of a frame drawn in part each drawn on its own, one after another, as before: gles_render_test's)
static int rects_sync_off;
// (frames whose parts were drawn at once: gles_render_test's)
static int rects_synced;

// Rect j of `r` (*n of them) cut by rect i, which it meets, where i spans j's whole extent across one axis: the end of
// j inside i along the other cut off (j wholly inside i let go of). 0 where it cannot be (j reaching past i both ways
// along that axis, or past it across both).
static int rect_cut_by(int (*r)[4], int *n, int i, int j) {
  for (int ax = 0; ax < 2; ax++) {
    int o = 1 - ax;
    if (r[j][o] < r[i][o] || r[j][o] + r[j][o + 2] > r[i][o] + r[i][o + 2]) continue;
    int a = r[j][ax], b = r[j][ax] + r[j][ax + 2], c = r[i][ax], d = r[i][ax] + r[i][ax + 2];
    if (a >= c && b <= d) {
      for (int k = j + 1; k < *n; k++) memcpy(r[k - 1], r[k], sizeof r[k]);
      (*n)--;
    } else if (a < c && b <= d) {
      r[j][ax + 2] = c - a;
    } else if (a >= c && b > d) {
      r[j][ax] = d;
      r[j][ax + 2] = b - d;
    } else {
      continue;
    }
    return 1;
  }
  return 0;
}

// Rects `r` (x, y, w, h; *n of them) made to meet none of each other, covering what they covered: where two meet and
// one lies across the other's width (or height), the end of it inside the other cut off it (one wholly inside another
// let go of), whichever of the two comes first. 0 where two meet otherwise (a cross, a corner: cutting would leave two
// pieces).
static int rects_part_disjoint(int (*r)[4], int *n) {
  for (int changed = 1; changed;) {
    changed = 0;
    for (int i = 0; i < *n && !changed; i++) {
      for (int j = i + 1; j < *n && !changed; j++) {
        if (!(r[i][0] < r[j][0] + r[j][2] && r[j][0] < r[i][0] + r[i][2] && r[i][1] < r[j][1] + r[j][3] &&
              r[j][1] < r[i][1] + r[i][3]))
          continue;
        changed = rect_cut_by(r, n, i, j) || rect_cut_by(r, n, j, i);
        if (!changed) return 0;
      }
    }
  }
  return 1;
}

// (drawing in parts at once: `cut` part i of `cuts`, the scissor cut to it)
static void cut_to_part(int i) {
  memcpy(cut, cuts[i], sizeof cut);
  glScissor(cut[0], cut[1], cut[2], cut[3]);
}

// The frame kept drawn into `fb`: whole (rects NULL), or only within each of `n_rects` rectangles of the surface's
// pixels (GL's way up, as `cut`) where `fb` holds the frame before, in one go: its glass sized and its adaptive passes
// batched once (pre-scan), its instances uploaded once, then a pass a rectangle, each scissored to it, the instances
// none of whose pixels can fall in it not drawn (inst_in_px_rect), glass whose capture is outside it not captured.
static void draw_into_rects(GLuint fb, const int (*rects)[4], int n_rects) {
  int32_t count = kept_count;
  double r = kept_r, g = kept_g, b = kept_b;
  int is_partial = rects != NULL && n_rects > 0;
  if (rects != NULL && n_rects == 0) return;
  GLuint was = target_fb;
  target_fb = fb;
  encode_missing = 0;
  level_failed = 0;
  cut_on = 0;
  // Validate external/default targets once pre-pass (before any draws) instead of per-blur mid-pass in blur_into;
  // canvas_fb and offscreen FBOs are already verified complete at creation time, the surface's own (0) once a surface
  // at its size (fb0_ok_w).
  if (fb == 0 ? (fb0_ok_w != fb_w || fb0_ok_h != fb_h)
              : (fb != canvas_fb && fb != canvas_fb2 && !(offscreen && fb == was))) {
    gl_bind_fb(GL_FRAMEBUFFER, fb);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      encode_missing = 1;
      target_fb = was;
      return;
    }
    if (fb == 0) {
      fb0_ok_w = fb_w;
      fb0_ok_h = fb_h;
    }
  }
  // the app drawn in the surface's top part, as tall as it was told (the soft keyboard over the rest)
  vhp = gl_view_height();
  vy0 = fb_h - vhp;
  // (where the pieces of the frame's shapes start: what a capture is of, with what is before it)
  int32_t pieces = count;
  while (pieces > 0 && (int)(fbuf[(pieces - 1) * MB_INST + 5] + 0.5f) == 12) pieces--;
  // (the frame's donors, worked out once a frame: gl_present_kept's, else now)
  if (!donor_plan_ready) frame_donor_plan(count);
  const int *donor_of = active_donor_of();
  // Pre-scan glass captures once a frame (all the rectangles drawn in, when in part) before binding target_fb: size
  // blur levels once, record group grabs for lookahead batching, and batch adaptive updates for blur-cache-hit liquid
  // glass groups into a single pass.
  // The frame drawn whole: its floor (main_floor_of, over the app's part of the surface), the pass begun at it; where
  // the app has all of an opaque surface, the floor its clear (a tiler's clear costs no fragment), the pass begun
  // after it. Taken before the pre-scan, which begins at it: glass under it neither sized for, looked up nor updated
  // (its states kept after the pre-scan: floor_bury below).
  int32_t floor_i = -1;
  int floor_fold = 0;
  // (the leading rects the ground's own colour, within is_redundant_clear_rect's tolerance, left undrawn on an opaque
  // surface: the clear is theirs; a floor among them stays the ground's colour, never folded)
  int32_t red_start = 0;
  if (!over_other) {
    float cw = (float)cur_w, ch = (float)cur_h, cr = (float)r, cg = (float)g, cb = (float)b;
    while (red_start < pieces && is_redundant_clear_rect(fbuf, red_start, cw, ch, cr, cg, cb)) red_start++;
  }
  if (!is_partial && pieces > 0) {
    float dep[4];
    floor_dep_of_px(0, vy0, fb_w, vy0 + vhp, dep);
    floor_i = main_floor_of(fbuf, pieces, dep, donor_of);
    floor_fold = floor_i >= red_start && !over_other && vy0 == 0 && vhp == fb_h &&
                 floor_clears(fbuf + (size_t)floor_i * MB_INST);
  }
  int levels_sized = 0;
  gl_glass_group groups[MB_GLASS_GROUPS_MAX];
  int groups_n = 0;
  gl_pre_hit pre_hits[MB_GLASS_GROUPS_MAX];
  int pre_hits_n = 0;
  uint64_t pre_slots_gen = slots_gen;
  if (pieces > 0 && (active_scan_flags & MB_SCAN_GLASS)) {
    int max_w = 0, max_h = 0, all_max_w = 0, all_max_h = 0, scan_bound = 0, any_glass = 0, scan_bd = 0;
    for (int32_t s0 = floor_i > 0 ? floor_i : 0; s0 < pieces;) {
      int sk = (int)(fbuf[s0 * MB_INST + 5] + 0.5f);
      if (sk == 14) { scan_bd++; s0++; continue; }
      if (sk == 15) { if (scan_bd > 0) scan_bd--; s0++; continue; }
      if (sk == 8) {
        int32_t cn = (int32_t)(fbuf[s0 * MB_INST + 12] + 0.5f);
        if (cn < 0) cn = 0;
        if (s0 + 1 + cn > pieces) cn = pieces - s0 - 1;
        s0 += 1 + cn;
        continue;
      }
      int stid = mb_inst_tid(sk, fbuf[s0 * MB_INST + 20]);
      int32_t e0 = s0 + 1;
      if (scan_bd == 0 && stid < 0) {
        any_glass = 1;
        while (e0 < pieces) {
          int ek = (int)(fbuf[e0 * MB_INST + 5] + 0.5f);
          if (ek == 8 || ek == 14 || ek == 15 || mb_inst_tid(ek, fbuf[e0 * MB_INST + 20]) != stid) break;
          e0++;
        }
        if (stid != scan_bound) {
          scan_bound = stid;
          Grab gm;
          int has_g = grab_of_with_donors(&gm, fbuf, s0, e0, count, donor_of);
          int in_any = has_g && (!is_partial || grab_in_any_rect(&gm, rects, n_rects));
          if (has_g) {
            if (gm.w > all_max_w) all_max_w = gm.w;
            if (gm.h > all_max_h) all_max_h = gm.h;
            if (in_any) {
              if (gm.w > max_w) max_w = gm.w;
              if (gm.h > max_h) max_h = gm.h;
            }
          }
          if ((sk == 5 || sk == 6) && groups_n < MB_GLASS_GROUPS_MAX) {
            int dup = 0;
            for (int gi = 0; gi < groups_n; gi++) {
              if (groups[gi].tid == stid) { dup = 1; break; }
            }
            if (!dup) {
              gl_glass_group *gg = &groups[groups_n++];
              glass_prescan_groups++;
              gg->start = s0;
              gg->end = e0;
              gg->tid = stid;
              gg->skind = sk;
              gg->has_grab = has_g;
              gg->in_any_rect = in_any;
              gg->pre_missed = 0;
              if (has_g) gg->gm = gm;
            }
          }
        }
      }
      s0 = e0;
    }
    if (any_glass) {
      levels_sized = 1;
      if (max_w > lv_w || max_h > lv_h) {
        ensure_levels(max_w, max_h);
      } else if (ad_mode > 0 && lv[0].t && all_max_w > 0 && all_max_h > 0) {
        if (all_max_w > lv_frame_max_w) lv_frame_max_w = all_max_w;
        if (all_max_h > lv_frame_max_h) lv_frame_max_h = all_max_h;
      }
      if (ad_mode > 0 && ad_cur_dt >= 0.0 && groups_n > 0) {
        gl_ad_batch pre_batch[MB_ADAPTIVE_MAX];
        int pre_n = 0;
        double stretch_w = (floor(cur_w * cur_scale + 0.5) != fb_w) ? cur_w : 0.0;
        double stretch_h = (vhp == fb_h && floor(cur_h * cur_scale + 0.5) != fb_h) ? cur_h : 0.0;
        double key[9] = {fb_w, fb_h, cur_scale, r, g, b, over_other, stretch_w, stretch_h};
        for (int gi = 0; gi < groups_n; gi++) {
          gl_glass_group *gg = &groups[gi];
          if (gg->skind != 6 || !gg->in_any_rect) continue;
          Grab gshow;
          glass_slot *sl = slot_find(fbuf, gg->start, count, pieces, &gg->gm, key, 0ull, &gshow);
          if (sl && gg->tid != 0) sl->tid = gg->tid;
          if (sl && sl->bt) {
            if (pre_hits_n < MB_GLASS_GROUPS_MAX) {
              gl_pre_hit *ph = &pre_hits[pre_hits_n++];
              ph->tid = gg->tid;
              ph->start = gg->start;
              ph->slot = sl;
              ph->gen = sl->gen;
              ph->grab = gshow;
              ph->ad_done = 0;
              ph->veil_done = 0;
              ph->reblurred = 0;
            }
            if (pre_n < MB_ADAPTIVE_MAX) {
              gl_ad_pend tmp[MB_ADAPTIVE_MAX];
              int nu = ad_collect_and_match(fbuf, gg->start, gg->end, count, &gshow, 0, sl->gen, ad_cur_dt, ad_frame_serial, tmp);
              if (nu > 0) {
                float map[4], uvc[4];
                grab_map_uvc(&gshow, sl->bw, sl->bh, map, uvc);
                for (int i = 0; i < nu && pre_n < MB_ADAPTIVE_MAX; i++) {
                  pre_batch[pre_n].p = tmp[i];
                  pre_batch[pre_n].bt = sl->bt;
                  memcpy(pre_batch[pre_n].map, map, sizeof map);
                  memcpy(pre_batch[pre_n].uvc, uvc, sizeof uvc);
                  pre_n++;
                }
              }
            }
          } else {
            gg->pre_missed = 1;
          }
        }
        pre_slots_gen = slots_gen;
        if (pre_n > 0) {
          ad_run_updates_batch(pre_batch, pre_n, ad_cur_dt);
        }
      }
    }
  }
  // (the states of the glass under the floor kept after the pre-scan: glass after it shown from a kept capture keeps
  // its own states first, those under the floor then kept, so glass after it captured anew takes none of them; never
  // the other way about: glass the floor hides takes no state of glass that shows, as the frame drawn with all of it
  // may where the hidden glass is shown from a kept capture and changed its side of grey)
  if (!is_partial && floor_i > 0 && (active_scan_flags & (MB_SCAN_GLASS | MB_SCAN_VEIL))) {
    float dep[4];
    floor_dep_of_px(0, vy0, fb_w, vy0 + vhp, dep);
    floor_bury(fbuf, floor_i, count, dep, 1, donor_of);
  }
  // the frame's instances into the ring's next texture once (the ground of a frame drawn in part after them, instance
  // `pieces`), before the target's pass begins: no upload inside it, into the texture written MB_INST_RING frames ago
  // (reuse deferred past the frames likely in flight); the upload timed in no stage (a stage the validation of the
  // target or a scroll's copy opened ended first: gl_bind_fb then opens main anew)
  if (pieces > 0 || is_partial) {
    gs_stage_close();
    float gr[MB_INST];
    if (is_partial) {
      memset(gr, 0, sizeof gr);
      gr[0] = -16.0f; gr[1] = -16.0f; gr[2] = (float)cur_w + 32.0f; gr[3] = (float)cur_h + 32.0f;
      if (!over_other) {
        gr[8] = (float)r; gr[9] = (float)g; gr[10] = (float)b; gr[11] = 1.0f;
      }
      gr[16] = -1e9f; gr[17] = -1e9f; gr[18] = 1e9f; gr[19] = 1e9f;
    }
    if (!inst_upload(fbuf, pieces, is_partial ? gr : NULL)) {
      // (no room for them: nothing drawn from a texture not written, the frame drawn again once memory is given back;
      // cleared to the ground, as when nothing is folded into the clear)
      gl_bind_fb(GL_FRAMEBUFFER, target_fb);
      glViewport(0, 0, fb_w, fb_h);
      if (!is_partial) {
        glDisable(GL_SCISSOR_TEST);
        if (over_other && !floor_fold) glClearColor(0, 0, 0, 0);
        else glClearColor((float)r, (float)g, (float)b, 1);
        glClear(GL_COLOR_BUFFER_BIT);
      }
      glViewport(0, vy0, fb_w, vhp);
      encode_missing = 1;
      target_fb = was;
      return;
    }
  }
  gl_bind_fb(GL_FRAMEBUFFER, target_fb);
  glViewport(0, 0, fb_w, fb_h);
  if (!is_partial) {
    glDisable(GL_SCISSOR_TEST);
    if (floor_fold) {
      const float *fb_fl = fbuf + (size_t)floor_i * MB_INST;
      glClearColor(fb_fl[8], fb_fl[9], fb_fl[10], 1);
    } else if (over_other) {
      glClearColor(0, 0, 0, 0);
    } else {
      glClearColor((float)r, (float)g, (float)b, 1);
    }
    glClear(GL_COLOR_BUFFER_BIT);
  }
  glViewport(0, vy0, fb_w, vhp);
  if (count <= 0 && !is_partial) {
    target_fb = was;
    return;
  }
  glBindVertexArray(vao);
  unsigned frame_clock = slots_clock;
  int top = vy0 + vhp;
  float sx = cur_w > 0.0 ? (float)fb_w / (float)cur_w : (float)cur_scale;
  float sy = cur_h > 0.0 ? (float)vhp / (float)cur_h : (float)cur_scale;
  // Parts that meet none of each other, in a frame with no blur layer (which cuts what it draws to a part of its own),
  // drawn in one go: each run of instances into each part before the next run (cuts), so a capture made in one part
  // finds the others drawn as far as it too, and the captures it looks ahead to there are made with it (capture's
  // lookahead, chain_draw_into_lv0); a lens drawn into its levels and blurred once, put into each part it is not
  // culled from; each pixel in one part alone, drawn what it was drawn one part after another. Else each part on its
  // own, one after another.
  // (parts that meet only along an end of one of them, a scroll bar's strip and the bands it reaches into, cut so as
  // to meet none: rects_part_disjoint)
  int sync = is_partial && n_rects > 1 && n_rects <= MB_PARTS && !rects_sync_off;
  for (int32_t i = 0; sync && (active_scan_flags & MB_SCAN_BLUR_LAYER) && i < pieces; i++) {
    int k = (int)(fbuf[(size_t)i * MB_INST + 5] + 0.5f);
    if (k == 14 || k == 15) sync = 0;
  }
  int sync_n = n_rects;
  if (sync) {
    memcpy(cuts, rects, (size_t)n_rects * sizeof cuts[0]);
    sync = rects_part_disjoint(cuts, &sync_n);
  }
  cuts_n = sync ? sync_n : 0;
  rects_synced += sync;
  int parts_n = sync ? sync_n : 1;
  int pass_n = is_partial && !sync ? n_rects : 1;
  for (int pi = 0; pi < pass_n; pi++) {
    target_fb = fb;
    cut_on = is_partial;
    if (is_partial) memcpy(cut, sync ? cuts[0] : rects[pi], sizeof cut);
    bd_tex = 0;
    memset(gmap, 0, sizeof gmap);
    memset(guvc, 0, sizeof guvc);
    memset(ggb, 0, sizeof ggb);
    gn = 0;
    gthrough = 0.0f;
    gprog_half = 0.0f;
    ad_cur_mask = 0;
    ad_fill_uniforms();
    main_state();
    if (cut_on) {
      // (the floor of the parts drawn in this pass, over all of them as main_floor_of takes it: the pass begun at it;
      // on an opaque surface the parts cleared to it rather than to the ground, the pass begun after it)
      float pdep[4] = {1e9f, 1e9f, -1e9f, -1e9f};
      for (int ri = 0; ri < parts_n; ri++) {
        const int *c = sync ? cuts[ri] : cut;
        int cx0 = c[0] > 0 ? c[0] : 0, cy0 = c[1] > vy0 ? c[1] : vy0;
        int cx1 = c[0] + c[2] < fb_w ? c[0] + c[2] : fb_w;
        int cy1 = c[1] + c[3] < vy0 + vhp ? c[1] + c[3] : vy0 + vhp;
        if (cx1 <= cx0 || cy1 <= cy0) continue;
        float d[4];
        floor_dep_of_px(cx0, cy0, cx1, cy1, d);
        pdep[0] = fminf(pdep[0], d[0]);
        pdep[1] = fminf(pdep[1], d[1]);
        pdep[2] = fmaxf(pdep[2], d[2]);
        pdep[3] = fmaxf(pdep[3], d[3]);
      }
      floor_i = pieces > 0 ? main_floor_of(fbuf, pieces, pdep, donor_of) : -1;
      floor_fold = floor_i >= red_start && !over_other && floor_clears(fbuf + (size_t)floor_i * MB_INST);
      if (active_scan_flags & (MB_SCAN_GLASS | MB_SCAN_VEIL))
        floor_bury(fbuf, floor_i, count, pdep, 0, donor_of);
      // (the ground a rect: the UI program's; without it, cleared to the ground within the app's part of the surface,
      // the rect's pass not drawn: what canvas_shift_blit left out for it never shown as it was)
      if (!use_prog(MB_PROG_UI)) {
        for (int ri = 0; ri < parts_n; ri++) {
          const int *c = sync ? cuts[ri] : cut;
          int cx0 = c[0], cy0 = c[1] > vy0 ? c[1] : vy0;
          int cx1 = c[0] + c[2] < fb_w ? c[0] + c[2] : fb_w;
          int cy1 = c[1] + c[3] < vy0 + vhp ? c[1] + c[3] : vy0 + vhp;
          if (cx0 < 0) cx0 = 0;
          if (cx1 > cx0 && cy1 > cy0) {
            glEnable(GL_SCISSOR_TEST);
            glScissor(cx0, cy0, cx1 - cx0, cy1 - cy0);
            if (over_other) glClearColor(0, 0, 0, 0);
            else glClearColor((float)r, (float)g, (float)b, 1);
            glClear(GL_COLOR_BUFFER_BIT);
          }
        }
        continue;
      }
      if (floor_fold) {
        // (each part cleared to the floor where the ground would be drawn: within the app's part of the surface)
        const float *fb_fl = fbuf + (size_t)floor_i * MB_INST;
        glClearColor(fb_fl[8], fb_fl[9], fb_fl[10], 1);
        for (int ri = 0; ri < parts_n; ri++) {
          if (sync) cut_to_part(ri);
          int cx0 = cut[0] > 0 ? cut[0] : 0, cy0 = cut[1] > vy0 ? cut[1] : vy0;
          int cx1 = cut[0] + cut[2] < fb_w ? cut[0] + cut[2] : fb_w;
          int cy1 = cut[1] + cut[3] < vy0 + vhp ? cut[1] + cut[3] : vy0 + vhp;
          if (cx1 <= cx0 || cy1 <= cy0) continue;
          glScissor(cx0, cy0, cx1 - cx0, cy1 - cy0);
          glClear(GL_COLOR_BUFFER_BIT);
        }
        glScissor(cut[0], cut[1], cut[2], cut[3]);
      } else {
        set_base_inst(pieces);
        glDisable(GL_BLEND);
        for (int ri = 0; ri < parts_n; ri++) {
          if (sync) cut_to_part(ri);
          glDrawArraysInstanced(GL_TRIANGLES, 0, 6, 1);
        }
        glEnable(GL_BLEND);
      }
    }
    // one draw per run of instances showing the same image (slot 20; 0: none, the atlas stands in; a native view's
    // picture where it shows, kind 9: nothing until it has one) of one kind (its program: use_prog), or sharing one
    // capture of glass (negative); GLES has no base instance, so u_base_inst says where the run starts
    typedef struct {
      int px0, pb0, w, h, top, active;
      float sigma, full_w, full_h;
      GLuint prev_fb;
      int prev_cut_on;
      int prev_cut[4];
    } BlurLayer;
    BlurLayer bstack[MB_BLUR_LAYERS];
    int bdepth = 0, bover = 0;
    clear_skipped += (uint32_t)red_start;
    int32_t start = red_start;
    if (floor_i >= 0) {
      int32_t fs = floor_fold ? floor_i + 1 : floor_i;
      main_floor_passes++;
      main_floor_folds += floor_fold;
      if (fs > start) {
        main_floor_skipped += (uint32_t)(fs - start);
        start = fs;
      }
    }
    int bound = 0, shows = 0;
    mb_donor_live donors[MB_MAX_DONORS];
    int n_donors = 0;
    gl_pre_hit la_hits[MB_GLASS_GROUPS_MAX];
    int la_hits_n = 0;
    donor_slot_mask = 0;
    lookahead_slot_mask = 0;
    unsigned fast_u_gen[MB_FAST_COUNT];
    for (int fi = 0; fi < MB_FAST_COUNT; fi++) fast_u_gen[fi] = prog_gen - 1;
    GLuint tex1_now = 0;
    while (start < pieces) {
      int kind = (int)(fbuf[start * MB_INST + 5] + 0.5f);
      int tid = mb_inst_tid(kind, fbuf[start * MB_INST + 20]);
      // Only carry a binding across ordinary runs. Captures, lenses, layers and
      // external picture callbacks may all change texture units, even on a skipped run.
      if (tid < 0 || tid > MB_STREAM_TEX || mb_glass_binding_boundary(kind)) tex1_now = 0;
      if (mb_glass_binding_boundary(kind)) bound = 0;
      if (kind == 14) {
        if (bdepth >= MB_BLUR_LAYERS) {
          bover++;
          start++;
          continue;
        }
        const float *a = fbuf + (size_t)start * MB_INST;
        float sc = (float)cur_scale;
        float sigma = fabsf(a[7]);
        int passthrough = (sigma <= 0.0f && a[6] > 0.5f);
        float margin = sigma > 0.0f ? ceilf(3.0f * sigma) + 2.0f : 0.0f;
        int top = vy0 + vhp;
        float x0 = a[0] * sc, y0 = a[1] * sc, mp = margin * sc;
        float wm = (a[2] + margin) * sc, hm = (a[3] + margin) * sc;
        int px0 = (int)floor((double)x0 - mp), px1 = (int)ceil((double)x0 + wm);
        int py0 = (int)floor((double)y0 - mp), py1 = (int)ceil((double)y0 + hm);
        int pb0 = top - py1, pb1 = top - py0;
        if (px0 < 0) px0 = 0;
        if (px1 > fb_w) px1 = fb_w;
        if (pb0 < vy0) pb0 = vy0;
        if (pb1 > top) pb1 = top;
        int bw = px1 - px0, bh = pb1 - pb0;
        BlurLayer L = {px0, pb0, bw, bh, top, 0, passthrough ? -1.0f : sigma,
                       (a[2] + 2 * margin) * sc, (a[3] + 2 * margin) * sc,
                       target_fb, cut_on, {cut[0], cut[1], cut[2], cut[3]}};
        int visible = (passthrough || sigma > 0.0f) && bw > 0 && bh > 0;
        if (visible && ensure_blur_layer(bdepth, fb_w, fb_h)) {
          L.active = 1;
          target_fb = bl_lv[bdepth].fb;
          // A push binds its framebuffer directly. Refresh u_fc.z even when
          // the first child uses the same program as the previous screen run.
          prog_gen++;
          cut_on = 1;
          cut[0] = px0; cut[1] = pb0; cut[2] = bw; cut[3] = bh;
          gl_bind_fb(GL_FRAMEBUFFER, target_fb);
          glViewport(0, vy0, fb_w, vhp);
          // (all of it, as in the other hosts: glass in the layer reads past the layer's box, where an earlier frame's
          // layer was)
          glDisable(GL_SCISSOR_TEST);
          glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
          glClear(GL_COLOR_BUFFER_BIT);
          glEnable(GL_SCISSOR_TEST);
          glScissor(px0, pb0, bw, bh);
        } else {
          if (visible) {
            encode_missing = 1;
            main_state();
          }
          cut_on = 1;
          cut[0] = 0; cut[1] = 0; cut[2] = 0; cut[3] = 0;
          glEnable(GL_SCISSOR_TEST);
          glScissor(0, 0, 0, 0);
        }
        bstack[bdepth++] = L;
        start++;
        continue;
      }
      if (kind == 15) {
        if (bover > 0) {
          bover--;
          start++;
          continue;
        }
        if (bdepth <= 0) {
          start++;
          continue;
        }
        BlurLayer L = bstack[--bdepth];
        if (!L.active) {
          target_fb = L.prev_fb;
          cut_on = L.prev_cut_on;
          memcpy(cut, L.prev_cut, sizeof cut);
          main_state();
          start++;
          continue;
        }
        int blur = L.sigma >= 0.0f && ensure_post();
        if (blur && !ensure_blur_py(L.w, L.h, L.full_w, L.full_h)) {
          encode_missing = 1;
          blur = 0;
        }
        if (!blur) {
          float sc = (float)cur_scale;
          target_fb = L.prev_fb;
          cut_on = L.prev_cut_on;
          memcpy(cut, L.prev_cut, sizeof cut);
          main_state();
          float comp[MB_INST];
          memcpy(comp, fbuf + (size_t)start * MB_INST, MB_INST * sizeof(float));
          comp[0] = (float)L.px0 / sc;
          comp[1] = (float)(L.top - (L.pb0 + L.h)) / sc;
          comp[2] = (float)L.w / sc;
          comp[3] = (float)L.h / sc;
          comp[4] = 0.0f;
          comp[5] = 4.0f;
          comp[6] = 0.0f;
          comp[7] = 0.0f;
          comp[8] = 1.0f;
          comp[9] = 1.0f;
          comp[10] = 1.0f;
          float W = (float)bl_lv[bdepth].w, H = (float)bl_lv[bdepth].h;
          comp[12] = (float)L.px0 / W;
          comp[13] = (float)(L.pb0 + L.h) / H;
          comp[14] = (float)L.w / W;
          comp[15] = -(float)L.h / H;
          comp[20] = 0.0f; comp[21] = 0.0f; comp[22] = 0.0f; comp[23] = 0.0f;
          comp[32] = 0.0f; comp[33] = 0.0f; comp[34] = 0.0f; comp[35] = 0.0f;
          comp[36] = 0.0f; comp[37] = 0.0f; comp[38] = 0.0f; comp[39] = 0.0f;
          if (!use_prog(MB_PROG_UI)) { start++; continue; }
          set_img_mips(1);
          glActiveTexture(GL_TEXTURE1);
          glBindTexture(GL_TEXTURE_2D, bl_lv[bdepth].t);
          gs_cover_inst(comp, 0);
          draw_comp(comp, pieces + 1);
          glActiveTexture(GL_TEXTURE1);
          glBindTexture(GL_TEXTURE_2D, stand_tex);
        } else {
          glDisable(GL_BLEND);
          // Each level cleared only where it is written and the texel past it (the layer drawn back samples a level
          // halved k times with LINEAR across its last texel: that column and row stay clear, as the whole level was),
          // scissored (#605): a tiler clears those tiles rather than all of a level sized to the largest layer yet.
          bl_py_clear(&bl_py[0], L.w, L.h);
          gl_bind_fb(GL_READ_FRAMEBUFFER, bl_lv[bdepth].fb);
          gl_bind_fb(GL_DRAW_FRAMEBUFFER, bl_py[0].fb);
          glBlitFramebuffer(L.px0, L.pb0, L.px0 + L.w, L.pb0 + L.h, 0, 0, L.w, L.h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
          glDisable(GL_SCISSOR_TEST);
          float sc = (float)cur_scale;
          float sp = L.sigma * sc;
          int k = 0;
          while (k < 3 && sp / (float)(1 << (k + 1)) >= 2.0f) k++;
          float sk = sp / (float)(1 << k);
          float pre = k > 0 ? 0.75f * (1.0f - powf(0.25f, (float)k)) / 3.0f + 1.0f / 6.0f : 0.0f;
          float sg = sqrtf(sk * sk - pre > 0.0f ? sk * sk - pre : 0.0f);
          int lw[4] = {L.w, 0, 0, 0}, lh[4] = {L.h, 0, 0, 0};
          for (int j = 1; j <= 3; j++) {
            lw[j] = (lw[j - 1] + 1) / 2;
            lh[j] = (lh[j - 1] + 1) / 2;
          }
          gl_use(post);
          prog_now = post;
          prog_cur = NULL;
          // (its other units let go of what a run left bound there, which a level may be: a feedback loop)
          unbind_post_extra();
          for (int j = 1; j <= k; j++) {
            bl_py_clear(&bl_py[j], lw[j], lh[j]);
            post_pass_ex(&bl_py[j - 1], lw[j - 1], lh[j - 1], &bl_py[j], lw[j], lh[j], 1, 0, 0, 0, 1, 1);
            glDisable(GL_SCISSOR_TEST);
          }
          if (sg > 0.3f) {
            bl_py_clear(&bl_py[4], lw[k], lh[k]);
            post_pass_ex(&bl_py[k], lw[k], lh[k], &bl_py[4], lw[k], lh[k], 2, sg, 1, 0, 1, 1);
            glDisable(GL_SCISSOR_TEST);
            bl_py_clear(&bl_py[k], lw[k], lh[k]);
            post_pass_ex(&bl_py[4], lw[k], lh[k], &bl_py[k], lw[k], lh[k], 2, sg, 0, 1, 1, 1);
            glDisable(GL_SCISSOR_TEST);
          }
          target_fb = L.prev_fb;
          cut_on = L.prev_cut_on;
          memcpy(cut, L.prev_cut, sizeof cut);
          main_state();
          float comp[MB_INST];
          memcpy(comp, fbuf + (size_t)start * MB_INST, MB_INST * sizeof(float));
          float d = (float)(1 << k);
          comp[0] = (float)L.px0 / sc;
          comp[1] = (float)(L.top - (L.pb0 + L.h)) / sc;
          comp[2] = (float)L.w / sc;
          comp[3] = (float)L.h / sc;
          comp[4] = 0.0f;
          comp[5] = 4.0f;
          comp[6] = 0.0f;
          comp[7] = 0.0f;
          comp[8] = 1.0f;
          comp[9] = 1.0f;
          comp[10] = 1.0f;
          comp[12] = 0.0f;
          comp[13] = (float)L.h / (d * (float)bl_py[k].h);
          comp[14] = (float)L.w / (d * (float)bl_py[k].w);
          comp[15] = -(float)L.h / (d * (float)bl_py[k].h);
          comp[20] = 0.0f; comp[21] = 0.0f; comp[22] = 0.0f; comp[23] = 0.0f;
          comp[32] = 0.0f; comp[33] = 0.0f; comp[34] = 0.0f; comp[35] = 0.0f;
          comp[36] = 0.0f; comp[37] = 0.0f; comp[38] = 0.0f; comp[39] = 0.0f;
          if (!use_prog(MB_PROG_UI)) { start++; continue; }
          set_img_mips(1);
          glActiveTexture(GL_TEXTURE1);
          glBindTexture(GL_TEXTURE_2D, bl_py[k].t);
          gs_cover_inst(comp, 0);
          draw_comp(comp, pieces + 1);
          glActiveTexture(GL_TEXTURE1);
          glBindTexture(GL_TEXTURE_2D, stand_tex);
        }
        start++;
        continue;
      }
      if (kind == 8) {
        int32_t child_n = (int32_t)(fbuf[start * MB_INST + 12] + 0.5f);
        if (child_n < 0) child_n = 0;
        if (start + 1 + child_n > count) child_n = count - start - 1;
        const float *hb = fbuf + (size_t)start * MB_INST;
        if (child_n <= 0 || hb[11] <= 0.001f || hb[2] <= 0.0f || hb[3] <= 0.0f) {
          start += 1 + child_n;
          continue;
        }
        glass_drawn = 1;
        float sc_f = (float)cur_scale;
        float blur_pt = fmaxf(hb[7], 0.0f);
        float refr_pt = fmaxf(hb[14], 0.0f);
        float margin = blur_pt * 3.0f + refr_pt + 4.0f;
        float x0 = hb[0], y0 = hb[1], x1 = hb[0] + hb[2], y1 = hb[1] + hb[3];
        float cx0 = 1e9f, cy0 = 1e9f, cx1 = -1e9f, cy1 = -1e9f;
        int c_has_rot = 0, c_any = 0;
        for (int32_t ci = start + 1; ci < start + 1 + child_n; ci++) {
          const float *cb_f = fbuf + (size_t)ci * MB_INST;
          int ck = (int)(cb_f[5] + 0.5f);
          if (ck == 12 || cb_f[2] <= 0.0f || cb_f[3] <= 0.0f) continue;
          if (cb_f[32] != 0.0f) c_has_rot = 1;
          int has_tail = (ck == 0 && cb_f[23] < -0.5f && cb_f[21] == 0.0f && cb_f[22] == 0.0f);
          float grow = (ck == 2) ? (fabsf(cb_f[7]) * 3.0f + (cb_f[20] <= -2.5f ? 14.0f : 2.0f)) : (has_tail ? (cb_f[23] <= -2.5f ? 14.0f : 9.0f) : 1.0f);
          float bx0 = cb_f[0] - grow, by0 = cb_f[1] - grow;
          float bx1 = cb_f[0] + cb_f[2] + grow, by1 = cb_f[1] + cb_f[3] + grow;
          if (bx0 < x0) x0 = bx0;
          if (by0 < y0) y0 = by0;
          if (bx1 > x1) x1 = bx1;
          if (by1 > y1) y1 = by1;
          if (bx0 < cx0) cx0 = bx0;
          if (by0 < cy0) cy0 = by0;
          if (bx1 > cx1) cx1 = bx1;
          if (by1 > cy1) cy1 = by1;
          c_any = 1;
        }
        if (!c_any) {
          start += 1 + child_n;
          continue;
        }
        float bx0_lim = hb[0] - margin, by0_lim = hb[1] - margin;
        float bx1_lim = hb[0] + hb[2] + margin, by1_lim = hb[1] + hb[3] + margin;
        if (!c_has_rot && hb[32] == 0.0f) {
          float bpad = blur_pt * 3.0f + 2.0f;
          bx0_lim = fmaxf(bx0_lim, cx0 - bpad);
          by0_lim = fmaxf(by0_lim, cy0 - bpad);
          bx1_lim = fminf(bx1_lim, cx1 + bpad);
          by1_lim = fminf(by1_lim, cy1 + bpad);
          if (bx1_lim <= bx0_lim || by1_lim <= by0_lim) {
            start += 1 + child_n;
            continue;
          }
        } else {
          bx0_lim = x0 - margin; by0_lim = y0 - margin;
          bx1_lim = x1 + margin; by1_lim = y1 + margin;
        }
        float ox = floorf(bx0_lim * sc_f) / sc_f;
        float oy = floorf(by0_lim * sc_f) / sc_f;
        int pw = (int)ceilf((bx1_lim - ox) * sc_f);
        int ph = (int)ceilf((by1_lim - oy) * sc_f);
        int max_w = fb_w > 2048 ? fb_w : 2048;
        int max_h = fb_h > 2048 ? fb_h : 2048;
        if (pw < 1) pw = 1;
        if (ph < 1) ph = 1;
        if (pw > max_w) pw = max_w;
        if (ph > max_h) ph = max_h;
        // (a lens wholly outside the part drawn, by its own box, which shows what its children draw elsewhere too, by
        // its refraction: not drawn, its children neither; parts drawn at once (sync): put only into those it is not
        // culled from, each told as it is told drawn on its own, drawn and blurred once if any; lens_parts, bit i part i)
        unsigned lens_parts = (1u << parts_n) - 1u;
        if (cut_on) {
          lens_parts = 0u;
          for (int ri = 0; ri < parts_n; ri++) {
            const int *pc = sync ? cuts[ri] : cut;
            int rx0 = pc[0], rx1 = pc[0] + pc[2], ry0 = top - (pc[1] + pc[3]), ry1 = top - pc[1];
            int can_cull = !inst_in_px_rect(hb, sx, sy, rx0, ry0, rx1, ry1);
            // (but not when adaptive ink or bare adaptive words after it, before the next glass, can reach the part: a
            // lens drawn leaves its backdrop's map (gmap, guvc) set, which they read, as the frame drawn whole has them;
            // past a blur layer, whose part differs, kept as well: apple_render.m's guard, #824)
            int cut_changed = 0;
            for (int32_t j = start + 1 + child_n; can_cull && j < pieces; j++) {
              const float *jb = fbuf + (size_t)j * MB_INST;
              int jk = (int)(jb[5] + 0.5f);
              if (mb_is_glass_capture(jk, jb[20])) break;
              if (jk == 8) {
                int32_t cn = (int32_t)(jb[12] + 0.5f);
                if (cn < 0) cn = 0;
                if (j + 1 + cn > pieces) cn = pieces - j - 1;
                j += cn;
                continue;
              }
              if (jk == 14 || jk == 15) {
                cut_changed = 1;
                continue;
              }
              if ((jk == 7 || ((jk == 0 || jk == 1 || jk == 3 || jk == 10 || jk == 11 || jk == 18) && jb[23] != 0.0f)) &&
                  (cut_changed || inst_in_px_rect(jb, sx, sy, rx0, ry0, rx1, ry1)))
                can_cull = 0;
            }
            if (!can_cull) lens_parts |= 1u << ri;
          }
          if (!lens_parts) {
            // (an image among its children with no texture yet: the frame is not kept as drawn whole, as when the
            // lens is drawn: apple_render.m's culled lens)
            for (int32_t ci = start + 1; ci < start + 1 + child_n; ci++) {
              int ck = (int)(fbuf[ci * MB_INST + 5] + 0.5f);
              int ctid = mb_inst_tid(ck, fbuf[ci * MB_INST + 20]);
              if (ck == 5 || ck == 6 || ck == 8 || ck == 9 || ck == 12 || ck == 14 || ck == 15 || ctid <= 0 ||
                  ctid > MB_STREAM_TEX)
                continue;
              if (!image_tex(ctid)) encode_missing = 1;
            }
            start += 1 + child_n;
            continue;
          }
        }
        if (!ensure_lens_levels(pw, ph)) {
          encode_missing = 1;
          main_state();
          start += 1 + child_n;
          continue;
        }
        GLuint prev_bd = bd_tex;
        // Pass 1: render children into lens_lv[0]
        gl_bind_fb(GL_FRAMEBUFFER, lens_lv[0].fb);
#ifdef GL_ES_VERSION_3_0
        if (pw >= lens_lv[0].w && ph >= lens_lv[0].h) gl_discard_for_full_pass(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0);
#endif
        // (u_bd off any lens level: one bound there by a lens before is drawn into now)
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, stand_tex);
        glViewport(0, 0, pw, ph);
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, 0, pw, ph);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glDisable(GL_SCISSOR_TEST);
        glEnable(GL_BLEND);
        cur_ox = ox; cur_oy = oy; cur_vpw = (float)pw / sc_f; cur_vph = (float)ph / sc_f; cur_lens_ph = ph;
        prog_gen++;
        int32_t cs = start + 1, cend_all = start + 1 + child_n;
        while (cs < cend_all) {
          int ck = (int)(fbuf[cs * MB_INST + 5] + 0.5f);
          int ctid = mb_inst_tid(ck, fbuf[cs * MB_INST + 20]);
          if (ck == 5 || ck == 6 || ck == 8 || ck == 9 || ck == 12 || ck == 14 || ck == 15 || ctid < 0) {
            cs++;
            continue;
          }
          int cgrp = prog_group_of(ck, fbuf[cs * MB_INST + 23], fbuf[cs * MB_INST + 11]);
          int32_t ce = cs + 1;
          while (ce < cend_all) {
            int kk = (int)(fbuf[ce * MB_INST + 5] + 0.5f);
            if (kk == 5 || kk == 6 || kk == 8 || kk == 9 || kk == 12 || kk == 14 || kk == 15) break;
            if (mb_inst_tid(kk, fbuf[ce * MB_INST + 20]) != ctid) break;
            if (prog_group_of(kk, fbuf[ce * MB_INST + 23], fbuf[ce * MB_INST + 11]) != cgrp || (gl_batch_split_kinds && kk != ck)) break;
            ce++;
          }
          GLuint ct = ctid ? image_tex(ctid) : stand_tex;
          if (ctid > MB_STREAM_TEX && !ct) { cs = ce; continue; }
          if (ctid > 0 && ctid <= MB_STREAM_TEX && !ct) encode_missing = 1;
          glActiveTexture(GL_TEXTURE1);
          glBindTexture(GL_TEXTURE_2D, ct ? ct : stand_tex);
          if (!use_prog(cgrp)) { cs = ce; continue; }
          set_img_mips(ct ? image_mips(ctid) : 1);
          draw_run(cs, ce - cs);
          cs = ce;
        }
        // Pass 2: optional downsample + separable Gaussian blur in RGBA8 (matching apple_render.m)
        int lw[3], lh[3];
        lw[0] = pw; lh[0] = ph;
        for (int j = 1; j <= 2; j++) { lw[j] = (lw[j - 1] + 1) / 2; lh[j] = (lh[j - 1] + 1) / 2; }
        float sp = blur_pt * sc_f;
        int lk = 0;
        if (sp >= 2.4f) lk = 1;
        while (lk < 2 && sp / (float)(1 << (lk + 1)) >= 2.0f) lk++;
        float sk_f = sp / (float)(1 << lk);
        float pre = lk > 0 ? 0.75f * (1.0f - powf(0.25f, (float)lk)) / 3.0f + 1.0f / 6.0f : 0.0f;
        float sg = sqrtf(fmaxf(sk_f * sk_f - pre, 0.0f));
        if (sp > 0.25f && ensure_post()) {
          glDisable(GL_BLEND);
          gl_use(post);
          prog_now = post;
          prog_cur = NULL;
          unbind_post_extra();
          for (int j = 1; j <= lk; j++) {
            post_pass(&lens_lv[j - 1], lw[j - 1], lh[j - 1], &lens_lv[j], lw[j], lh[j], 1, 0.0f, 0.0f, 0.0f);
          }
          if (sg > 0.3f) {
            post_pass(&lens_lv[lk], lw[lk], lh[lk], &lens_lv[3], lw[lk], lh[lk], 2, sg, 1.0f, 0.0f);
            post_pass(&lens_lv[3], lw[lk], lh[lk], &lens_lv[lk], lw[lk], lh[lk], 2, sg, 0.0f, 1.0f);
          }
        } else {
          lk = 0;
        }
        // Pass 3: composite refracted & SDF-clipped foreground lens onto target
        cur_ox = 0.0f; cur_oy = 0.0f; cur_vpw = 0.0f; cur_vph = 0.0f; cur_lens_ph = 0;
        bd_tex = lens_lv[lk].t;
        float W = (float)lens_lv[lk].w, H = (float)lens_lv[lk].h, d_lv = (float)(1 << lk);
        gmap[0] = sc_f / d_lv / W; gmap[1] = -sc_f / d_lv / H;
        gmap[2] = -(ox * sc_f) / d_lv / W; gmap[3] = ((float)ph + oy * sc_f) / d_lv / H;
        guvc[0] = 0.5f / W; guvc[1] = 0.5f / H;
        guvc[2] = ((float)lw[lk] - 0.5f) / W; guvc[3] = ((float)lh[lk] - 0.5f) / H;
        main_state();
        if (use_prog(MB_PROG_LENS)) {
          if (!sync) {
            draw_run(start, 1);
          } else {
            // (into each part drawn at once it reaches, as each drawn on its own: its levels drawn and blurred once)
            for (int ri = 0; ri < parts_n; ri++) {
              if (!(lens_parts & (1u << ri))) continue;
              cut_to_part(ri);
              draw_run(start, 1);
            }
          }
        }
        bd_tex = prev_bd;
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, bd_tex ? bd_tex : stand_tex);
        start += 1 + child_n;
        continue;
      }
      // (a run: the instances after it of the same picture (or capture) drawn by the same program, whatever their kind)
      int grp = prog_group_of(kind, fbuf[start * MB_INST + 23], fbuf[start * MB_INST + 11]);
      int allow_fast_compile = pieces > MB_TINY_FRAME_PIECES;
      int fk_want = fast_kind_of(fbuf, start, tid, kind);
      int fast_mode = fk_want ? fast_prog_ready(fk_want, allow_fast_compile) : MB_FAST_NONE;
      // (bare adaptive words a donor serves (donor_of below 0) a run of their own, drawn over its capture)
      int run_donor = (donor_of && tid >= 0) ? donor_of[start] : 0;
      int has_band = kind == 0 || kind == 2;
      int32_t end = start + 1;
      while (end < pieces) {
        int k = (int)(fbuf[end * MB_INST + 5] + 0.5f);
        if (k == 8 || k == 14 || k == 15 || mb_inst_tid(k, fbuf[end * MB_INST + 20]) != tid) break;
        if (tid >= 0 && (prog_group_of(k, fbuf[end * MB_INST + 23], fbuf[end * MB_INST + 11]) != grp || (gl_batch_split_kinds && k != kind))) break;
        if (tid >= 0) {
          int ek_want = fast_kind_of(fbuf, end, tid, k);
          int ek_fast = (ek_want && fast_prog_available(ek_want, allow_fast_compile)) ? ek_want : MB_FAST_NONE;
          if (ek_fast != fast_mode) break;
        }
        if (tid >= 0 && (donor_of ? donor_of[end] : 0) != run_donor) break;
        if (k == 0 || k == 2) has_band = 1;
        end++;
      }
      if (tid < 0) {
        int new_capture = (tid != bound);
        glass_drawn = 1;
        if (!levels_sized) {
          levels_sized = 1;
          int max_w = 0, max_h = 0, scan_bound = 0;
          for (int32_t s0 = start; s0 < pieces;) {
            int sk0 = (int)(fbuf[s0 * MB_INST + 5] + 0.5f);
            int stid = mb_inst_tid(sk0, fbuf[s0 * MB_INST + 20]);
            int32_t e0 = s0 + 1;
            if (stid < 0) {
              while (e0 < pieces && mb_inst_tid((int)(fbuf[e0 * MB_INST + 5] + 0.5f), fbuf[e0 * MB_INST + 20]) == stid) e0++;
              if (stid != scan_bound) {
                scan_bound = stid;
                Grab gm;
                if (grab_of_with_donors(&gm, fbuf, s0, e0, count, donor_of) &&
                    (!is_partial || grab_in_any_rect(&gm, rects, n_rects))) {
                  if (gm.w > max_w) max_w = gm.w;
                  if (gm.h > max_h) max_h = gm.h;
                }
              }
            }
            s0 = e0;
          }
          if (max_w > lv_w || max_h > lv_h) {
            ensure_levels(max_w, max_h);
            main_state();
          }
        }
        if (tid != bound) {
          int in_cut = 1;
          if (cut_on && bdepth == 0) {
            Grab gm;
            int found = 0;
            for (int h = 0; h < pre_hits_n; h++) {
              if (pre_hits[h].tid == tid && pre_hits[h].start == start) {
                gm = pre_hits[h].grab;
                found = 1;
                break;
              }
            }
            if (!found) {
              for (int h = 0; h < la_hits_n; h++) {
                if (la_hits[h].tid == tid && la_hits[h].start == start) {
                  gm = la_hits[h].grab;
                  found = 1;
                  break;
                }
              }
            }
            if (!found) {
              for (int gi = 0; gi < groups_n; gi++) {
                if (groups[gi].tid == tid && groups[gi].start == start) {
                  found = groups[gi].has_grab;
                  if (found) gm = groups[gi].gm;
                  break;
                }
              }
            }
            if (!found) found = grab_of_with_donors(&gm, fbuf, start, end, count, donor_of);
            in_cut = found && grab_in_cut(&gm);
          }
          shows = in_cut ? capture(fbuf, start, end, count, pieces, r, g, b, frame_clock,
                                   bdepth == 0 ? pre_hits : NULL, bdepth == 0 ? pre_hits_n : 0,
                                   bdepth == 0 ? la_hits : NULL, bdepth == 0 ? &la_hits_n : NULL,
                                   bdepth == 0 ? groups : NULL, bdepth == 0 ? groups_n : 0, pre_slots_gen, donor_of)
                         : 0;
          bound = tid;
          // (a donor's capture kept for the bare words it serves further on, its slot pinned till the pass is done)
          if (shows && bdepth == 0 && last_captured_slot && is_donor_elig_tid(tid) && n_donors < MB_MAX_DONORS) {
            int slot_idx = (int)(last_captured_slot - slots);
            if (slot_idx >= 0 && slot_idx < MB_GLASS_SLOTS) {
              donor_slot_mask |= (1u << slot_idx);
              donors[n_donors].tid = tid;
              donors[n_donors].slot_idx = slot_idx;
              donors[n_donors].bt = last_captured_slot->bt;
              memcpy(donors[n_donors].map, gmap, sizeof gmap);
              memcpy(donors[n_donors].uvc, guvc, sizeof guvc);
              n_donors++;
            }
          }
        }
        if (shows) {
          if (bdepth == 0) ad_advance_cur_mask(fbuf, start, end, ggb, ad_frame_serial, new_capture);
          // merged liquid (merge > 0): the group as one shape, drawn once; unmerged liquid and frosted: each instance
          int merged_liquid = kind == 6 && fbuf[start * MB_INST + 23] > 0.0f;
          if (!use_glass_run_prog(fbuf, start, end, allow_fast_compile)) { start = end; continue; }
          set_base_inst(start);
          // (a merged group drawn as one: its pieces' rects, what it covers; into each part drawn at once)
          for (int ri = 0; ri < parts_n; ri++) {
            if (sync) cut_to_part(ri);
            draw_glass_run(start, end - start, kind, merged_liquid, 1);
          }
        }
        start = end;
        continue;
      }
      GLuint t = tid ? image_tex(tid) : stand_tex;
      if (!t && tid > 0 && tid <= MB_STREAM_TEX) encode_missing = 1;
      if (t) {  // 0: lost with the context, decoding again; a stream's or a view's with no picture yet
        int is_view = tid > MB_VIEW_TEX && tid <= MB_LAYER_TEX;
        // (in the part drawn: the first instance of the run that can reach it, none: nothing drawn, the program unmade)
        int32_t lo = start;
        if (cut_on && !is_view) {
          lo = end;
          for (int ri = 0; ri < parts_n; ri++) {
            const int *c = sync ? cuts[ri] : cut;
            int rx0 = c[0], rx1 = c[0] + c[2], ry0 = top - (c[1] + c[3]), ry1 = top - c[1];
            int32_t l = start;
            while (l < lo && !inst_in_px_rect(fbuf + (size_t)l * MB_INST, sx, sy, rx0, ry0, rx1, ry1)) l++;
            if (l < lo) lo = l;
          }
        }
        if (lo < end) {
          // (bare words a donor serves: drawn over its capture, the one bound put back after)
          int swapped_donor = 0;
          GLuint prev_bd_d = 0;
          float prev_gmap_d[4], prev_guvc_d[4];
          if (run_donor < 0) {
            for (int di = 0; di < n_donors; di++) {
              if (donors[di].tid != run_donor) continue;
              prev_bd_d = bd_tex;
              memcpy(prev_gmap_d, gmap, sizeof gmap);
              memcpy(prev_guvc_d, guvc, sizeof guvc);
              bd_tex = donors[di].bt;
              memcpy(gmap, donors[di].map, sizeof gmap);
              memcpy(guvc, donors[di].uvc, sizeof guvc);
              glActiveTexture(GL_TEXTURE2);
              glBindTexture(GL_TEXTURE_2D, bd_tex ? bd_tex : stand_tex);
              prog_gen++;
              swapped_donor = 1;
              break;
            }
          }
          if (fast_mode) {
            use_fast_prog(fast_mode, &fast_u_gen[fast_mode]);
          } else if (!use_prog(grp)) {
            goto restore_donor;
          }
          if (is_view) view_parts_in(tid, start, end);
          if (tex1_now != t) {
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, t);
            tex1_now = t;
          }
          if (!fast_mode) set_img_mips(tid ? image_mips(tid) : 1);
#ifdef MB_VIEWS_UNDER
          // (a view under the surface: its picture a white texel, so what kind 9 draws is how much of each pixel it
          // covers, and that much of the canvas is taken away there: a hole the view shows through, its round edge as
          // soft as a drawn one's; what is drawn after it draws over it)
          int under = is_view && view_under(tid);
          if (under) glBlendFunc(GL_ZERO, GL_ONE_MINUS_SRC_ALPHA);
#endif
          if (!cut_on || (is_view && !sync)) {
            if (tid == 0 && has_band) draw_banded(start, end, count, allow_fast_compile);
            else draw_run(start, end - start);
          } else if (is_view) {
            for (int ri = 0; ri < parts_n; ri++) {
              cut_to_part(ri);
              draw_run(start, end - start);
            }
          } else for (int ri = 0; ri < parts_n; ri++) {
            // (runs of the instances that can reach the part drawn, split where MB_CULL_SPLIT_GAP in a row cannot)
            if (sync) cut_to_part(ri);
            int rx0 = cut[0], rx1 = cut[0] + cut[2], ry0 = top - (cut[1] + cut[3]), ry1 = top - cut[1];
            int32_t cur = lo;
            while (cur < end) {
              while (cur < end && !inst_in_px_rect(fbuf + (size_t)cur * MB_INST, sx, sy, rx0, ry0, rx1, ry1)) cur++;
              if (cur >= end) break;
              int32_t a0 = cur, hi = cur + 1;
              int32_t j = hi;
              while (j < end) {
                if (inst_in_px_rect(fbuf + (size_t)j * MB_INST, sx, sy, rx0, ry0, rx1, ry1)) {
                  hi = j + 1;
                } else if (j - hi + 1 >= MB_CULL_SPLIT_GAP) {
                  break;
                }
                j++;
              }
              if (tid == 0 && has_band) draw_banded(a0, hi, count, allow_fast_compile);
              else draw_run(a0, hi - a0);
              cur = j + 1;
            }
          }
#ifdef MB_VIEWS_UNDER
          if (under) glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
#endif
        restore_donor:
          if (swapped_donor) {
            bd_tex = prev_bd_d;
            memcpy(gmap, prev_gmap_d, sizeof gmap);
            memcpy(guvc, prev_guvc_d, sizeof guvc);
            glActiveTexture(GL_TEXTURE2);
            glBindTexture(GL_TEXTURE_2D, bd_tex ? bd_tex : stand_tex);
            prog_gen++;
            tex1_now = 0;
          }
        }
      }
      start = end;
    }
    donor_slot_mask = 0;
    lookahead_slot_mask = 0;
  }
  if (levels_sized && slots_total_bytes() > MB_GLASS_CACHE_MAX_BYTES) slots_evict_budget(-1, frame_clock, 1);
  if (cut_on) glDisable(GL_SCISSOR_TEST);
  cut_on = 0;
  cuts_n = 0;
  target_fb = was;
}

// The frame kept drawn into `fb`, whole (part 0) or only within `cut` (part 1).
static void draw_into(GLuint fb, int part) {
  if (part == 1) {
    int one[1][4];
    memcpy(one[0], cut, sizeof cut);
    draw_into_rects(fb, (const int (*)[4])one, 1);
  } else {
    draw_into_rects(fb, NULL, -1);
  }
}

// ---------------------------------------------------------------------------
// Without the surface (an offscreen render: a frame drawn as on the surface, read back as a PNG): a framebuffer of
// its own the size the surface would be, drawn into.

static GLuint off_tex, off_fb;
static int off_pw, off_ph;

static void offscreen_lost(void) {
  off_tex = off_fb = 0;
  off_pw = off_ph = 0;
  read_fb = read_tex = 0;
  read_w = read_h = 0;
}

// Draw into a framebuffer of our own of w x h points at scale; 0 when the driver cannot make a complete one (nothing
// kept of it, so the next call at the same size tries again).
static int gl_offscreen(double w, double h, double scale) {
  offscreen = 1;
  cur_w = w;
  cur_h = h;
  cur_scale = scale;
  int pw = (int)floor(w * scale + 0.5);
  int ph = (int)floor(h * scale + 0.5);
  if (pw <= 0) pw = 1;
  if (ph <= 0) ph = 1;
  fb_w = pw;
  fb_h = ph;
  canvas_invalidate();
  slots_invalidate();
  gl_adaptive_reset();
  if (!off_fb || pw != off_pw || ph != off_ph) {
    if (off_fb) {
      glDeleteFramebuffers(1, &off_fb);
      glDeleteTextures(1, &off_tex);
      off_fb = off_tex = 0;
    }
    glGenTextures(1, &off_tex);
    glBindTexture(GL_TEXTURE_2D, off_tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, pw, ph);
    glGenFramebuffers(1, &off_fb);
    gl_bind_fb(GL_FRAMEBUFFER, off_fb);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, off_tex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      LOG("offscreen render: no framebuffer (%dx%d)", pw, ph);
      gl_bind_fb(GL_FRAMEBUFFER, 0);
      glDeleteFramebuffers(1, &off_fb);
      glDeleteTextures(1, &off_tex);
      off_fb = off_tex = 0;
      off_pw = off_ph = 0;
      target_fb = 0;
      gl_drain_errors();
      return 0;
    }
    off_pw = pw;
    off_ph = ph;
  }
  target_fb = off_fb;
  gl_bind_fb(GL_FRAMEBUFFER, target_fb);
  return 1;
}

// The offscreen framebuffer as its frames left it (not the last frame drawn again: what drawing only the parts that
// differ made of it, an offscreen render's INVAR_DL_FROM), as a PNG.
static int gl_png(const char *path, GLuint fb);

int mb_render_snapshot_drawn(const char *path) { return offscreen && target_fb ? gl_png(path, target_fb) : 0; }

static void png_chunk(FILE *f, const char *type, const unsigned char *data, uint32_t n) {
  unsigned char be[4] = {n >> 24, n >> 16, n >> 8, n};
  fwrite(be, 1, 4, f);
  fwrite(type, 1, 4, f);
  if (n) fwrite(data, 1, n, f);
  uLong c = crc32(0, (const Bytef *)type, 4);
  if (n) c = crc32(c, data, n);
  unsigned char cb[4] = {c >> 24, c >> 16, c >> 8, c};
  fwrite(cb, 1, 4, f);
}

// What framebuffer `fb` holds (the surface's size) as a PNG (8-bit RGBA, top row first, zlib's level 6): 1 when
// written.
static int gl_png(const char *path, GLuint fb) {
  if (fb_w <= 0 || fb_h <= 0) return 0;
  size_t row = (size_t)fb_w * 4;
  unsigned char *px = malloc(row * fb_h), *raw = malloc((row + 1) * fb_h);
  gl_bind_fb(GL_READ_FRAMEBUFFER, fb);
  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  glReadPixels(0, 0, fb_w, fb_h, GL_RGBA, GL_UNSIGNED_BYTE, px);
  // GL's rows are from the foot up
  for (int y = 0; y < fb_h; y++) {
    raw[(row + 1) * y] = 0;
    memcpy(raw + (row + 1) * y + 1, px + row * (fb_h - 1 - y), row);
  }
  uLongf zn = compressBound((uLong)((row + 1) * fb_h));
  unsigned char *z = malloc(zn);
  int ok = compress2(z, &zn, raw, (uLong)((row + 1) * fb_h), 6) == Z_OK;
  FILE *f = ok ? fopen(path, "wb") : NULL;
  if (f) {
    static const unsigned char sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    unsigned char ihdr[13] = {fb_w >> 24, fb_w >> 16, fb_w >> 8, fb_w, fb_h >> 24, fb_h >> 16, fb_h >> 8, fb_h,
                              8, 6, 0, 0, 0};
    fwrite(sig, 1, 8, f);
    png_chunk(f, "IHDR", ihdr, 13);
    png_chunk(f, "IDAT", z, (uint32_t)zn);
    png_chunk(f, "IEND", NULL, 0);
    ok = fclose(f) == 0;
  } else {
    ok = 0;
  }
  free(z);
  free(raw);
  free(px);
  return ok;
}
