// The Direct3D 11 renderer's shaders and the fixed state every target is drawn with (win_render.cpp's), made on a
// device it is given: the HLSL, the baked bytecode and the disk cache it is taken from, the kinds' own pixel shaders
// (made on a thread of the core's own), the instances' input layout, the constant buffers, the stand-in texture, the
// sampler and the blend and rasterizer states. Nothing of a window: no HWND, swap chain, composition or DXGI factory,
// none of a host's settings or folders but what WinD3DCoreOpts says (else the process's environment), and no state of
// its own outside a WinD3DCore, so cores on two devices stand side by side. A WinD3DCore is plain data, zeroed before
// its first init.
#ifndef INVAR_WIN_D3D_CORE_H
#define INVAR_WIN_D3D_CORE_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <new>
#include "corner_sl.h"
#include "contained.h"
#ifndef MB_UPDATE_DELTA_H
#ifndef UD_INFLATE_ONLY
#define UD_INFLATE_ONLY
#endif
#include "update_delta.h"
#endif

// the numbers of an instance (packages/ui/src/scene.pion)
#ifndef MB_INST
#define MB_INST 64
#endif

#define MB_ADAPTIVE_MAX 16
#define MB_AD_PEAK_W 32
#define MB_AD_TAU 0.070
#define MB_AD_SETTLE_SEC 0.42
#define MB_AD_MATCH_DIST 64.0
#define MB_VEIL_MAX 32
#define MB_VEIL_TAU 0.09
#define MB_VEIL_SETTLE_SEC 0.5
struct GU { float map[4]; float uvc[4]; float gb[4]; float shape[8][4]; float rad[8][4]; float misc[4]; float ad_box[MB_ADAPTIVE_MAX][4]; float ad_meta[4]; };

static const char *shader_src =
    "// the kind of what this pixel shader draws, fixed (kind_ps); -1 any, as the instance says\n"
    "// (ALL_KINDS avoids `#if ONE_KIND < 0`, which d3dcompiler_47 evaluates as false for -1)\n"
    "#ifndef ONE_KIND\n"
    "#define ONE_KIND -1\n"
    "#define ALL_KINDS 1\n"
    "#else\n"
    "#define ALL_KINDS 0\n"
    "#endif\n"
    "#define MB_SINGLE_LIQUID (ONE_KIND == 13 || ONE_KIND == 14 || ONE_KIND == 15)\n"
    "#define MB_HAS_DROPLET (ALL_KINDS || ONE_KIND == 13 || ONE_KIND == 15)\n"
    "#define MB_HAS_TAIL (ALL_KINDS || ONE_KIND == 13)\n"
    "#define MB_HAS_CLEAR_LIQUID (ALL_KINDS || ONE_KIND == 6 || ONE_KIND == 13 || ONE_KIND == 15)\n"
    "#define MB_HAS_REG_LIQUID (ALL_KINDS || ONE_KIND == 6 || ONE_KIND == 13 || ONE_KIND == 14)\n"
    "// (inv_atlas: 1 over a page's side, atlas_side; a glyph on page p is p * atlas_side down past its place in it)\n"
    "// (text_tuning: 1 with Windows text tuning on, mb_render_set_win_text_tuning; 0 off)\n"
    "// (gamut_flags: 0 sRGB default, 1 Display P3 working space — inside existing 48B cbuffer)\n"
    "cbuffer U : register(b0) { float2 vp; float scale; float inv_atlas; float2 origin; float atlas_side; float text_tuning; float blur_layer; float gamut_flags; float inv_atlas_y; };\n"
    "// glass (packages/ui/src/glass.pion): where a point is in the blurred copy under it (uv = p * gmap.xy + gmap.zw, kept in guvc),\n"
    "// a liquid group's bounds, shapes, corners (x of each), how many\n"
    "cbuffer G : register(b1) { float4 gmap; float4 guvc; float4 ggb; float4 gshape[8]; float4 grad[8]; float4 gmisc; float4 gad_box[16]; float4 gad_meta; };\n"
    "Texture2DArray atlas : register(t0);\n"
    "Texture2D img : register(t1);\n"
    "Texture2D bd : register(t2);\n"
    "Texture2D ad_tex : register(t5);\n"
    "// the state of bare adaptive words over time (fveil), a texel a slot: -(slot + 1) in their p.z; the pass easing it\n"
    "// reads the one before (prev_veil) and its words' box, ink and step (VeilU)\n"
    "Texture2D veil_tex : register(t6);\n"
    "Texture2D prev_veil : register(t7);\n"
    "cbuffer VeilU : register(b2) { float4 vbox; float4 vink; float4 vparam; };\n"
    "SamplerState samp : register(s0);\n"
    "struct VIn { float4 rect : INST0; float4 p : INST1; float4 color : INST2; float4 c2 : INST3;\n"
    "  float4 clip : INST4; float4 pd : INST5; float4 rc : INST6; uint4 rs_ors : INST7; float4 rot : INST8;\n"
    "  float4 rr : INST9; float4 oclip : INST10; float4 orc : INST11; float4 fade : INST12; float4 fadex : INST13;\n"
    "  float4 rclip : INST14;\n"
    "  uint vid : SV_VertexID; };\n"
    "struct VOut { float4 pos : SV_Position; nointerpolation float4 rot : ROT;\n"
    "  nointerpolation float4 rect : INST0; nointerpolation float4 prm : INST1;\n"
    "  nointerpolation float4 color : INST2; nointerpolation float4 c2 : INST3;\n"
    "  nointerpolation float4 clip : INST4; nointerpolation float4 pd : INST5; nointerpolation float4 rc : INST6;\n"
    "  nointerpolation uint4 rs_ors : INST7; nointerpolation float4 rr : INST8;\n"
    "  nointerpolation float4 oclip : INST9; nointerpolation float4 orc : INST10;\n"
    "  float4 ramp : INST11; nointerpolation float4 fade_lengths : INST12; nointerpolation float4 rclip : INST13; };\n"
    "// how smooth the corners of its first (rs) and second (ors) rounded rects are, two snorm16 a uint (win_pack_insts)\n"
    "float4 unpack_rs(uint4 p) { return clamp((float4)(((int4)(p << 16)) >> 16) / 32767.0, -1.0, 1.0); }\n"
    "float4 unpack_ors(uint4 p) { return clamp((float4)(((int4)p) >> 16) / 32767.0, -1.0, 1.0); }\n"
    "float4 backdrop4(float2 p) {\n"
    "  return bd.SampleLevel(samp, clamp(p * gmap.xy + gmap.zw, guvc.xy, guvc.zw), 0);\n"
    "}\n"
    "float3 backdrop(float2 p) {\n"
    "  return backdrop4(p).rgb;\n"
    "}\n"
    "float luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }\n"
    "float3 mb_luma_weights(float gf) { return (int(gf + 0.5) & 1) != 0 ? float3(0.2289746, 0.6917385, 0.0792869) : float3(0.2126, 0.7152, 0.0722); }\n"
    "#if ALL_KINDS || ONE_KIND == 3 || ONE_KIND == 4 || ONE_KIND == 17\n"
    "float3 mb_srgb_to_lin3(float3 c) {\n"
    "  float3 lo = c / 12.92;\n"
    "  float3 hi = pow(max((c + 0.055) / 1.055, float3(1e-12, 1e-12, 1e-12)), float3(2.4, 2.4, 2.4));\n"
    "  return lerp(hi, lo, step(c, float3(0.04045, 0.04045, 0.04045)));\n"
    "}\n"
    "float3 mb_lin_to_srgb3(float3 v) {\n"
    "  float3 x = saturate(v);\n"
    "  float3 lo = x * 12.92;\n"
    "  float3 hi = 1.055 * pow(max(x, float3(1e-12, 1e-12, 1e-12)), float3(1.0 / 2.4, 1.0 / 2.4, 1.0 / 2.4)) - 0.055;\n"
    "  return lerp(hi, lo, step(x, float3(0.0031308, 0.0031308, 0.0031308)));\n"
    "}\n"
    "float4 mb_convert_ext_tex(float4 p, float gf_f) {\n"
    "  int gf = int(gf_f + 0.5);\n"
    "  [branch] if ((gf & 6) != 0 && p.a > 1e-5) {\n"
    "    float3 l = mb_srgb_to_lin3(saturate(p.rgb / p.a));\n"
    "    float3 o = (gf & 2) != 0\n"
    "      ? float3(1.2249401763 * l.r - 0.2249401763 * l.g, -0.0420569547 * l.r + 1.0420569547 * l.g, -0.0196375546 * l.r - 0.0786360456 * l.g + 1.0982736002 * l.b)\n"
    "      : float3(0.8224619687 * l.r + 0.1775380313 * l.g, 0.0331941989 * l.r + 0.9668058011 * l.g, 0.0170826307 * l.r + 0.0723974407 * l.g + 0.9105199286 * l.b);\n"
    "    return float4(mb_lin_to_srgb3(o) * p.a, p.a);\n"
    "  }\n"
    "  return p;\n"
    "}\n"
    "#else\n"
    "float4 mb_convert_ext_tex(float4 p, float gf_f) { return p; }\n"
    "#endif\n"
    "static float mb_ink_luma(float3 c) { return dot(c * c, float3(0.2126, 0.7152, 0.0722)); }\n"
    "// A gray glyph's linear cover blended in sRGB gives a dark ink more light taken away than its outline covers and a\n"
    "// light ink less light added, the more so the more of its pixels are partly covered: the fewer pixels a point.\n"
    "// Polarity-aware gamma: a dark ink's partial cover through 1 - (1 - c)^(1/g), a light ink's through c^(1/g), by\n"
    "// the ink's luma between them; 0 and 1 kept. With text tuning on, g gives the light back as macOS draws it at 2x (the\n"
    "// light a line of text adds or takes away, measured against Apple's own drawing): 1.45 at 1x (and below), less by a\n"
    "// scale, 1 (as is) from 2x. Off, as before: 1.8 at 1x, 1 by 1.25x.\n"
    "float3 mb_text_gamma(float3 c, float3 ink) {\n"
    "  c = saturate(c);\n"
    "  float inv_g = text_tuning >= 0.5 ? 1.0 / (1.0 + 0.45 * saturate(2.0 - scale))\n"
    "                                   : lerp(1.0 / 1.8, 1.0, smoothstep(1.0, 1.25, scale));\n"
    "  float3 ed = lerp(1.0 - pow(max(1.0 - c, 1e-6), inv_g), 1.0, step(1.0 - 1e-6, c));\n"
    "  float3 el = pow(max(c, 1e-6), inv_g) * step(1e-6, c);\n"
    "  return lerp(ed, el, luma(ink));\n"
    "}\n"
    "float mb_backdrop_luma_rect(float2 c, float2 h, float hole_y) {\n"
    "  float sum = 0.0;\n"
    "  float mx1 = -1.0, mx2 = -1.0;\n"
    "  float mn1 = 2.0, mn2 = 2.0;\n"
    "  [unroll] for (int iy = -1; iy <= 1; iy++) {\n"
    "    float py = c.y + float(iy) * (h.y * 0.60);\n"
    "    [unroll] for (int ix = -2; ix <= 2; ix++) {\n"
    "      float px = c.x + float(ix) * (h.x * 0.38);\n"
    "      float4 smp = backdrop4(float2(px, py));\n"
    "      float a = (gmisc.y > 0.5) ? saturate(smp.a) : 1.0;\n"
    "      float y = mb_ink_luma(saturate(smp.rgb + (1.0 - a) * hole_y));\n"
    "      sum += y;\n"
    "      if (y > mx1) { mx2 = mx1; mx1 = y; } else if (y > mx2) { mx2 = y; }\n"
    "      if (y < mn1) { mn2 = mn1; mn1 = y; } else if (y < mn2) { mn2 = y; }\n"
    "    }\n"
    "  }\n"
    "  return (sum - mx1 - mx2 - mn1 - mn2) / 11.0;\n"
    "}\n"
    "float mb_unpack16(float2 rg) {\n"
    "  float hi = floor(saturate(rg.x) * 255.0 + 0.5);\n"
    "  float lo = floor(saturate(rg.y) * 255.0 + 0.5);\n"
    "  return (hi * 256.0 + lo) / 65535.0;\n"
    "}\n"
    "float2 ad_sample(float2 ac, float fallback_r, bool is_dark_glass, float tint_a) {\n"
    "  int ad_n = int(gad_meta.x + 0.5);\n"
    "  [branch] if (ad_n > 0) {\n"
    "    int best = -1;\n"
    "    float best_d = 1e9;\n"
    "    float4 best_px = float4(0.0, 0.0, 0.0, 0.0);\n"
    "    [loop] for (int i = 0; i < 16; i++) {\n"
    "      if (i >= ad_n) break;\n"
    "      float d = length(ac - gad_box[i].xy);\n"
    "      if (d <= 2.0 && d < best_d) {\n"
    "        float4 px = ad_tex.Load(int3(i, 0, 0));\n"
    "        int code = int(floor(saturate(px.b) * 255.0 + 0.5));\n"
    "        bool slot_dark = (code >= 48 && code <= 95);\n"
    "        if (slot_dark != is_dark_glass) continue;\n"
    "        best = i; best_d = d; best_px = px;\n"
    "      }\n"
    "    }\n"
    "    if (best < 0) {\n"
    "      best_d = 1e9;\n"
    "      [loop] for (int i = 0; i < 16; i++) {\n"
    "        if (i >= ad_n) break;\n"
    "        float2 diff = abs(ac - gad_box[i].xy);\n"
    "        if (diff.x <= gad_box[i].z + 2.0 && diff.y <= gad_box[i].w + 2.0) {\n"
    "          float d = length(diff);\n"
    "          if (d < best_d) {\n"
    "            float4 px = ad_tex.Load(int3(i, 0, 0));\n"
    "            int code = int(floor(saturate(px.b) * 255.0 + 0.5));\n"
    "            bool slot_dark = (code >= 48 && code <= 95);\n"
    "            if (slot_dark != is_dark_glass) continue;\n"
    "            best = i; best_d = d; best_px = px;\n"
    "          }\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "    if (best >= 0) {\n"
    "      return float2(mb_unpack16(best_px.rg), 1.0);\n"
    "    }\n"
    "  }\n"
    "  float bgL = mb_backdrop_luma_rect(ac, float2(max(fallback_r, 1.0), max(fallback_r, 1.0)), is_dark_glass ? 0.0 : 1.0);\n"
    "  float baseDens = lerp(0.404, tint_a, smoothstep(0.405, 0.46, tint_a));\n"
    "  float extra = saturate((baseDens - 0.404) / (1.0 - 0.404));\n"
    "  if (is_dark_glass) return float2(smoothstep(0.08, 0.42, bgL) * (1.0 - extra), 0.0);\n"
    "  float c_eq = lerp(sqrt(max(bgL, 0.0)), 0.992, pow(extra, 1.35));\n"
    "  float effBgL = c_eq * c_eq;\n"
    "  return float2((1.0 - smoothstep(0.06, 0.34, effBgL)) * (1.0 - extra), 0.0);\n"
    "}\n"
    "float4 ad_sample_ink(float2 ac, float2 self_c, float fallback_r, bool prefer_dark) {\n"
    "  int ad_n = int(gad_meta.x + 0.5);\n"
    "  int ad_cur = int(gad_meta.y + 0.5);\n"
    "  [branch] if (ad_n > 0) {\n"
    "    int best = -1, best_score = -1;\n"
    "    float best_d = 1e9;\n"
    "    float4 best_px = float4(0.0, 0.0, 0.0, 0.0);\n"
    "    [loop] for (int i = 0; i < 16; i++) {\n"
    "      if (i >= ad_n) break;\n"
    "      float4 box = gad_box[i];\n"
    "      float d = length(ac - box.xy);\n"
    "      if (d <= 2.0) {\n"
    "        float4 px = ad_tex.Load(int3(i, 0, 0));\n"
    "        int code = int(floor(saturate(px.b) * 255.0 + 0.5));\n"
    "        bool slot_dark = (code >= 48 && code <= 95);\n"
    "        bool in_strict = (abs(self_c.x - box.x) <= box.z && abs(self_c.y - box.y) <= box.w);\n"
    "        bool in_box = (abs(self_c.x - box.x) <= box.z + 2.0 && abs(self_c.y - box.y) <= box.w + 2.0);\n"
    "        bool in_cur = ((ad_cur & (1 << i)) != 0);\n"
    "        int score = (in_strict ? 8 : (in_box ? 4 : 0)) + (in_cur ? 2 : 0) + (slot_dark == prefer_dark ? 1 : 0);\n"
    "        if (score > best_score || (score == best_score && d < best_d)) {\n"
    "          best = i; best_score = score; best_d = d; best_px = px;\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "    if (best < 0) {\n"
    "      best_score = -1;\n"
    "      best_d = 1e9;\n"
    "      [loop] for (int i = 0; i < 16; i++) {\n"
    "        if (i >= ad_n) break;\n"
    "        float4 box = gad_box[i];\n"
    "        float2 diff = abs(ac - box.xy);\n"
    "        if (diff.x <= box.z + 2.0 && diff.y <= box.w + 2.0) {\n"
    "          float d = length(diff);\n"
    "          float4 px = ad_tex.Load(int3(i, 0, 0));\n"
    "          int code = int(floor(saturate(px.b) * 255.0 + 0.5));\n"
    "          bool slot_dark = (code >= 48 && code <= 95);\n"
    "          bool in_strict = (abs(self_c.x - box.x) <= box.z && abs(self_c.y - box.y) <= box.w);\n"
    "          bool in_box = (abs(self_c.x - box.x) <= box.z + 2.0 && abs(self_c.y - box.y) <= box.w + 2.0);\n"
    "          bool in_cur = ((ad_cur & (1 << i)) != 0);\n"
    "          int score = (in_strict ? 8 : (in_box ? 4 : 0)) + (in_cur ? 2 : 0) + (slot_dark == prefer_dark ? 1 : 0);\n"
    "          if (score > best_score || (score == best_score && d < best_d)) {\n"
    "            best = i; best_score = score; best_d = d; best_px = px;\n"
    "          }\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "    if (best >= 0) {\n"
    "      return float4(mb_unpack16(best_px.rg), best_px.a, best_px.b, 1.0);\n"
    "    }\n"
    "  }\n"
    "  float bgL = mb_backdrop_luma_rect(ac, float2(max(fallback_r, 1.0), max(fallback_r, 1.0)), prefer_dark ? 0.0 : 1.0);\n"
    "  float fbLatch = prefer_dark ? (64.0 / 255.0) : 0.0;\n"
    "  return float4(1.0 - smoothstep(0.06, 0.34, bgL), bgL, fbLatch, 0.0);\n"
    "}\n"
    "float3 mb_adaptive_ink_at(float3 rgb, float2 ac, float fallback_r, float4 rect) {\n"
    "  float ch = max(max(rgb.r, rgb.g), rgb.b) - min(min(rgb.r, rgb.g), rgb.b);\n"
    "  float origL = luma(rgb);\n"
    "  if (ch > 0.08) return rgb;\n"
    "  float4 cap = ad_sample_ink(ac, rect.xy + rect.zw * 0.5, fallback_r, origL >= 0.5);\n"
    "  float capsuleDarkT = cap.x;\n"
    "  float capsuleBgL = cap.y;\n"
    "  float capsuleLatch = cap.z;\n"
    "  if (origL >= 0.5) {\n"
    "    if (cap.w < 0.5) return rgb;\n"
    "    int code = int(floor(saturate(capsuleLatch) * 255.0 + 0.5));\n"
    "    if (code < 48 || code > 95) return rgb;\n"
    "    float liftW = smoothstep(0.03, 0.08, capsuleBgL);\n"
    "    return lerp(rgb, max(rgb, float3(0.95, 0.95, 0.95)), liftW);\n"
    "  }\n"
    "  int code = int(floor(saturate(capsuleLatch) * 255.0 + 0.5));\n"
    "  if (code >= 160) {\n"
    "    float inkT = smoothstep(0.0, 1.0, capsuleDarkT);\n"
    "    float lightL = clamp(1.06 - origL, 0.68, 0.98);\n"
    "    return lerp(rgb, float3(lightL, lightL, lightL), inkT);\n"
    "  }\n"
    "  if (origL > 0.16) {\n"
    "    float darkT = smoothstep(0.0, 1.0, capsuleDarkT);\n"
    "    return lerp(rgb, min(rgb, float3(0.20, 0.20, 0.20)), darkT);\n"
    "  }\n"
    "  return rgb;\n"
    "}\n"
    "float mb_srgb_to_lin(float c) {\n"
    "  return c <= 0.04045 ? (c / 12.92) : pow(max((c + 0.055) / 1.055, 0.0), 2.4);\n"
    "}\n"
    "float mb_wcag_luma(float3 c) {\n"
    "  return 0.2126 * mb_srgb_to_lin(c.r) + 0.7152 * mb_srgb_to_lin(c.g) + 0.0722 * mb_srgb_to_lin(c.b);\n"
    "}\n"
    "// (the trimmed mean of what is behind box c ± h, and the least and most of it, each but the one most apart)\n"
    "float3 mb_backdrop_wcag_range(float2 c, float2 h) {\n"
    "  float sum = 0.0;\n"
    "  float mx1 = -1.0, mx2 = -1.0;\n"
    "  float mn1 = 2.0, mn2 = 2.0;\n"
    "  [unroll] for (int iy = -1; iy <= 1; iy++) {\n"
    "    float py = c.y + float(iy) * (h.y * 0.60);\n"
    "    [unroll] for (int ix = -2; ix <= 2; ix++) {\n"
    "      float px = c.x + float(ix) * (h.x * 0.38);\n"
    "      float y = mb_wcag_luma(backdrop(float2(px, py)));\n"
    "      sum += y;\n"
    "      if (y > mx1) { mx2 = mx1; mx1 = y; } else if (y > mx2) { mx2 = y; }\n"
    "      if (y < mn1) { mn2 = mn1; mn1 = y; } else if (y < mn2) { mn2 = y; }\n"
    "    }\n"
    "  }\n"
    "  return float3((sum - mx1 - mx2 - mn1 - mn2) / 11.0, mn2, mx2);\n"
    "}\n"
    "float mb_backdrop_wcag_luma_rect(float2 c, float2 h) {\n"
    "  return mb_backdrop_wcag_range(c, h).x;\n"
    "}\n"
    "float mb_lin_to_srgb(float y) {\n"
    "  y = clamp(y, 0.0, 1.0);\n"
    "  return y <= 0.0031308 ? (12.92 * y) : (1.055 * pow(max(y, 0.0), 1.0 / 2.4) - 0.055);\n"
    "}\n"
    "float2 mb_bare_half(float v) {\n"
    "  float w = floor(v / 4096.0);\n"
    "  return float2(w, v - w * 4096.0);\n"
    "}\n"
    "float3 mb_bare_ink_for(float3 rgb, float Lbg) {\n"
    "  float ch = max(max(rgb.r, rgb.g), rgb.b) - min(min(rgb.r, rgb.g), rgb.b);\n"
    "  if (ch > 0.08) return rgb;\n"
    "  float origL = luma(rgb);\n"
    "  float origY = mb_wcag_luma(rgb);\n"
    "  float target = 4.65;\n"
    "  float out_c;\n"
    "  if (Lbg >= 0.1792) {\n"
    "    float pref = origL < 0.5 ? origL : clamp(1.0 - origL, 0.02, 0.45);\n"
    "    float y_pref = origL < 0.5 ? origY : mb_srgb_to_lin(pref);\n"
    "    float y_max = max(0.0, (Lbg + 0.05) / target - 0.05);\n"
    "    if (origL < 0.5 && origY <= y_max) return rgb;\n"
    "    out_c = mb_lin_to_srgb(min(y_pref, y_max));\n"
    "  } else {\n"
    "    float pref = origL >= 0.5 ? origL : clamp(1.06 - origL, 0.55, 0.98);\n"
    "    float y_pref = origL >= 0.5 ? origY : mb_srgb_to_lin(pref);\n"
    "    float y_min = min(1.0, target * (Lbg + 0.05) - 0.05);\n"
    "    if (origL >= 0.5 && origY >= y_min) return rgb;\n"
    "    out_c = mb_lin_to_srgb(max(y_pref, y_min));\n"
    "  }\n"
    "  return float3(out_c, out_c, out_c);\n"
    "}\n"
    "// (the ink bare words of ink rgb take over r, what is behind them: one ink by the trimmed mean r.x)\n"
    "float3 mb_bare_ink_pick(float3 rgb, float3 r) {\n"
    "  return mb_bare_ink_for(rgb, r.x);\n"
    "}\n"
    "float3 mb_bare_adaptive_ink_at(float3 rgb, float2 ac, float2 h) {\n"
    "  return mb_bare_ink_pick(rgb, mb_backdrop_wcag_range(ac, max(h, float2(1.0, 1.0))));\n"
    "}\n"
    "// (what bare words of ink rgb in box ac ± hh want of their state: how far short of 4.5:1 the worst of what is\n"
    "// behind them leaves them, from none there to all of it at 2:1; which side of grey they are, 1 dark)\n"
    "float2 mb_bare_want(float3 rgb, float2 ac, float2 hh) {\n"
    "  float3 r = mb_backdrop_wcag_range(ac, hh);\n"
    "  float3 ink = mb_bare_ink_pick(rgb, r);\n"
    "  float yi = mb_wcag_luma(ink);\n"
    "  float cr = yi < r.x ? (r.y + 0.05) / (yi + 0.05) : (yi + 0.05) / (r.z + 0.05);\n"
    "  return float2(1.0 - smoothstep(2.0, 4.5, cr), luma(ink) < 0.5 ? 1.0 : 0.0);\n"
    "}\n"
    "// (bare words' ink, their box ac ± h: between their ink on the light side of grey and on the dark side as their state\n"
    "// says (st.g, eased over time: fveil), or picked now where they have none)\n"
    "float3 mb_bare_ink_held(float3 rgb, float2 ac, float2 h, float4 st) {\n"
    "  if (st.a < 0.5) return mb_bare_adaptive_ink_at(rgb, ac, h);\n"
    "  float bg = mb_backdrop_wcag_luma_rect(ac, max(h, float2(1.0, 1.0)));\n"
    "  return lerp(mb_bare_ink_for(rgb, min(bg, 0.1791)), mb_bare_ink_for(rgb, max(bg, 0.1792)), st.g);\n"
    "}\n"
    "// (the state of bare words whose slot the host put in p.z, as -(slot + 1); none: a = 0)\n"
    "float4 mb_bare_state(float pz) {\n"
    "  return pz < 0.0 ? veil_tex.Load(int3((int)(-pz + 0.5) - 1, 0, 0)) : float4(0.0, 0.0, 0.0, 0.0);\n"
    "}\n"
    "// A point c in pixels at scale s, quantized to a 64th of one (damage scroll_shift.pion shift_q64): moved whole pixels,\n"
    "// it moves by exactly those, however c rounded in Float32, so a pixel is cut, covered and sampled the same. Left c * s\n"
    "// where 64ths of it would leave Float32's whole numbers (past 200000 px) or s is out of reason (no clip's 1e9 bounds).\n"
    "float mb_qpx(float c, float s) {\n"
    "  float p = c * s;\n"
    "  if (!(s >= 1.0e-3 && s <= 1.0e4 && abs(p) <= 200000.0)) return p;\n"
    "  return floor(p * 64.0 + 0.5) / 64.0;\n"
    "}\n"
    "float4 mb_qpx4(float4 c, float s) { return float4(mb_qpx(c.x, s), mb_qpx(c.y, s), mb_qpx(c.z, s), mb_qpx(c.w, s)); }\n"
    "VOut vmain(VIn I) {\n"
    "  uint vid = I.vid;\n"
    "  float2 corner = float2((vid == 1 || vid == 4 || vid == 5) ? 1.0 : 0.0,\n"
    "                         (vid == 2 || vid == 3 || vid == 5) ? 1.0 : 0.0);\n"
    "  int kind = int(I.p.y + 0.5);\n"
    "  bool merged_liquid = kind == 6 && I.pd.w > 0.0;\n"
    "  bool tail_05 = (kind == 0 || kind == 5) && I.pd.w < -0.5 && I.pd.y == 0.0 && I.pd.z == 0.0;\n"
    "  float grow = kind == 2 ? (I.p.w * 3.0 + (I.pd.x <= -2.5 ? 14.0 : 2.0)) : (kind == 6 && I.pd.w <= 0.0) ? ((I.pd.w <= -2.5) ? 14.0 : ((I.pd.w < -0.5) ? 9.0 : 2.0)) : (tail_05 ? ((I.pd.w <= -2.5) ? 14.0 : 9.0) : ((kind == 0 || kind == 4 || kind == 5 || kind == 8 || kind == 9 || kind == 16) ? 1.0 : 0.0));\n"
    "  float2 pos = I.rect.xy - grow + corner * (I.rect.zw + 2.0 * grow);\n"
    "  if (merged_liquid) pos = lerp(ggb.xy, ggb.zw, corner);\n"
    "  // turned (scene.pion 32-35): drawn turned about its point, everything of how in its own place (o.p), its clip\n"
    "  // there too or (35: one from outside what turned) where it is drawn (o.cp)\n"
    "  float2 at = pos;\n"
    "  // Without rotation, carry the rounded pixel origin in the unused pivot (a 64th of a pixel, mb_qpx). The stage\n"
    "  // boundary prevents FMA.\n"
    "  float4 vrot = float4(0.0, 0.0, kind != 17 && !merged_liquid ? float2(mb_qpx(I.rect.x, scale), mb_qpx(I.rect.y, scale)) : I.rect.xy * scale);\n"
    "  float pw = 1.0;\n"
    "  float2 pq = float2(0.0, 0.0);\n"
    "  if (kind == 17) {\n"
    "    at = (vid == 0u) ? I.rot.xy : ((vid == 1u || vid == 4u) ? I.rot.zw : ((vid == 2u || vid == 3u) ? I.rr.xy : I.rr.zw));\n"
    "    pw = max((vid == 0u) ? I.fade.x : ((vid == 1u || vid == 4u) ? I.fade.y : ((vid == 2u || vid == 3u) ? I.fade.z : I.fade.w)), 1e-4);\n"
    "    float lpad = max(I.pd.y, 0.0);\n"
    "    pq = float2(-lpad, -lpad) + corner * (I.p.zw + 2.0 * lpad);\n"
    "  } else if (I.rot.x != 0.0) {\n"
    "    float c = cos(I.rot.x), s = sin(I.rot.x);\n"
    "    float2 d = pos - I.rot.yz;\n"
    "    at = I.rot.yz + float2(c * d.x - s * d.y, s * d.x + c * d.y);\n"
    "    float k = I.rot.w > 0.5 ? 2.0 : 1.0;\n"
    "    vrot = float4(c * k, s * k, I.rot.yz);\n"
    "  }\n"
    "  float4 col = I.color;\n"
    "  float4 prm_out = I.p;\n"
    "  float4 pd_out = I.pd;\n"
    "  [branch] if (vid == 0u || vid == 3u) {\n"
    "    [branch] if (kind == 7) {\n"
    "      // inked by how light what is under its glass is, looked at round the glass's middle and locally\n"
    "      // (bare, slot 23 below 0: one ink for the whole text, from its own box, held over time as its state says)\n"
    "      col.rgb = I.pd.w < 0.0 ? mb_bare_ink_held(col.rgb, I.pd.yz, mb_bare_half(-I.pd.w), mb_bare_state(I.p.z))\n"
    "                             : mb_adaptive_ink_at(col.rgb, I.pd.yz, I.pd.w * 0.5, I.rect);\n"
    "    } else if (kind == 10 || kind == 11 || kind == 18) {\n"
    "      // (bare: inked by what is behind the line's or the shape's own middle (a shape's offset in p.zw), one ink for all of it)\n"
    "      [branch] if (I.pd.w > 0.0) col.rgb = mb_adaptive_ink_at(col.rgb, I.pd.yz, I.pd.w * 0.5, I.rect);\n"
    "      else if (I.pd.w < 0.0) col.rgb = mb_bare_adaptive_ink_at(col.rgb, I.rect.xy + I.rect.zw * 0.5 + ((kind == 11 || kind == 18) ? I.p.zw : float2(0.0, 0.0)), float2(max(-I.pd.w * 0.5, 1.0), max(-I.pd.w * 0.5, 1.0)));\n"
    "    } else if (kind == 0 && I.pd.w < 0.0 && !tail_05) {\n"
    "      float ch = max(max(col.r, col.g), col.b) - min(min(col.r, col.g), col.b);\n"
    "      float4 cap = ad_sample_ink(I.pd.yz, I.rect.xy + I.rect.zw * 0.5, -I.pd.w * 0.5, false);\n"
    "      int code = int(floor(saturate(cap.z) * 255.0 + 0.5));\n"
    "      float darkT = (code >= 160) ? cap.x : 0.0;\n"
    "      if (ch <= 0.08 && luma(col.rgb) < 0.5) {\n"
    "        col.rgb = lerp(col.rgb, float3(1.0, 1.0, 1.0), darkT);\n"
    "        col.a = lerp(col.a, (col.a >= 0.75) ? col.a : min(col.a * 1.45, 0.28), darkT);\n"
    "      } else if (ch > 0.08 && luma(col.rgb) < 0.35) {\n"
    "        col.rgb = lerp(col.rgb, min(col.rgb * 1.65 + float3(0.28, 0.20, 0.18), float3(1.0, 1.0, 1.0)), darkT);\n"
    "        col.a = lerp(col.a, (col.a >= 0.75) ? col.a : min(col.a * 1.45, 0.36), darkT);\n"
    "      }\n"
    "    } else if (kind == 6 && I.c2.z < -0.5) {\n"
    "      if (smoothstep(0.105, 0.305, col.a) > 0.0) {\n"
    "        bool is_dark_v = (luma(col.rgb) < 0.35);\n"
    "        float2 ac = merged_liquid ? ((ggb.xy + ggb.zw) * 0.5) : (I.rect.xy + I.rect.zw * 0.5);\n"
    "        float ar = (merged_liquid ? max(min(ggb.z - ggb.x, ggb.w - ggb.y) * 0.5, 1.0) : max(min(I.rect.z, I.rect.w) * 0.5, 1.0)) * 0.5;\n"
    "        float2 ad = ad_sample(ac, ar, is_dark_v, col.a);\n"
    "        pd_out.x = ad.x;\n"
    "        prm_out.y = 6.0 + ad.y * 0.25;\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  VOut o;\n"
    "  float2 rel = at - origin;\n"
    "  float2 ndc = float2(rel.x / vp.x * 2.0 - 1.0, 1.0 - rel.y / vp.y * 2.0);\n"
    "  float4 rc = I.rc;\n"
    "  float4 orc = I.orc;\n"
    "  bool off_clip = false;\n"
    "  if (I.rot.x == 0.0 && kind != 17 && !merged_liquid) {\n"
    "    float2 p0 = I.rect.xy - grow;\n"
    "    float2 p1 = I.rect.xy + I.rect.zw + grow;\n"
    "    float2 qlo = min(p0, p1);\n"
    "    float2 qhi = max(p0, p1);\n"
    "    // (in pixels at least 1.5, past the 1/128 px mb_qpx moves a clip's edge at any scale; 1 / scale + 0.5 points at 1x and up)\n"
    "    float ep = max(1.5, 0.5 * scale + 1.0) / max(scale, 1.0e-6);\n"
    "    bool rc_pos = max(max(rc.x, rc.y), max(rc.z, rc.w)) > 0.0;\n"
    "    float2 r_hi = max(I.rclip.zw, I.rclip.xy);\n"
    "    if (I.clip.z < I.clip.x || I.clip.w < I.clip.y ||\n"
    "        qhi.x < I.clip.x - ep || qlo.x > I.clip.z + ep ||\n"
    "        qhi.y < I.clip.y - ep || qlo.y > I.clip.w + ep ||\n"
    "        (rc_pos && (qhi.x < I.rclip.x - ep || qlo.x > r_hi.x + ep || qhi.y < I.rclip.y - ep || qlo.y > r_hi.y + ep))) {\n"
    "      off_clip = true;\n"
    "    } else {\n"
    "      if (rc_pos && !(kind == 4 && I.pd.z > 0.5) &&\n"
    "          qlo.x >= I.rclip.x + ep && qlo.y >= I.rclip.y + ep &&\n"
    "          qhi.x <= I.rclip.z - ep && qhi.y <= I.rclip.w - ep) {\n"
    "        float4 lim = rc * lerp(float4(1.75, 1.75, 1.75, 1.75), float4(1.25, 1.25, 1.25, 1.25), step(float4(1.0, 1.0, 1.0, 1.0), unpack_rs(I.rs_ors))) + 1.0;\n"
    "        if (!(qlo.x < I.rclip.x + lim.x && qlo.y < I.rclip.y + lim.x)) rc.x = 0.0;\n"
    "        if (!(qhi.x > I.rclip.z - lim.y && qlo.y < I.rclip.y + lim.y)) rc.y = 0.0;\n"
    "        if (!(qhi.x > I.rclip.z - lim.z && qhi.y > I.rclip.w - lim.z)) rc.z = 0.0;\n"
    "        if (!(qlo.x < I.rclip.x + lim.w && qhi.y > I.rclip.w - lim.w)) rc.w = 0.0;\n"
    "      }\n"
    "      if (min(min(orc.x, orc.y), min(orc.z, orc.w)) >= 0.0 &&\n"
    "          max(max(orc.x, orc.y), max(orc.z, orc.w)) > 0.0 &&\n"
    "          qlo.x >= I.oclip.x + ep && qlo.y >= I.oclip.y + ep &&\n"
    "          qhi.x <= I.oclip.z - ep && qhi.y <= I.oclip.w - ep) {\n"
    "        float4 olim = orc * lerp(float4(1.75, 1.75, 1.75, 1.75), float4(1.25, 1.25, 1.25, 1.25), step(float4(1.0, 1.0, 1.0, 1.0), unpack_ors(I.rs_ors))) + 1.0;\n"
    "        if (!(qlo.x < I.oclip.x + olim.x && qlo.y < I.oclip.y + olim.x)) orc.x = 0.0;\n"
    "        if (!(qhi.x > I.oclip.z - olim.y && qlo.y < I.oclip.y + olim.y)) orc.y = 0.0;\n"
    "        if (!(qhi.x > I.oclip.z - olim.z && qhi.y > I.oclip.w - olim.z)) orc.z = 0.0;\n"
    "        if (!(qlo.x < I.oclip.x + olim.w && qhi.y > I.oclip.w - olim.w)) orc.w = 0.0;\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  o.pos = off_clip ? float4(2.0, 2.0, 2.0, 1.0) : float4(ndc * pw, 0.0, pw);\n"
    "  o.rot = vrot; o.rect = I.rect; o.prm = prm_out; o.color = col; o.c2 = I.c2; o.clip = I.clip; o.pd = pd_out; o.rc = rc; o.rs_ors = I.rs_ors; o.rr = I.rr;\n"
    "  if (kind == 1) o.prm.w = I.p.x;\n"
    "  if (kind == 1 || kind == 11) o.prm.x = I.rot.x;\n"
    "  if (kind == 4 && I.pd.z > 0.5) o.pd.x = I.rot.w;\n"
    "  o.oclip = I.oclip; o.orc = orc;\n"
    "  o.fade_lengths = float4(I.fadex.y, I.fade.y, I.fadex.w, I.fade.w);\n"
    "  o.rclip = I.rclip;\n"
    "  if (kind == 17) {\n"
    "    o.rr = I.fadex;\n"
    "    o.ramp = float4(pq, 0.0, 0.0);\n"
    "  } else {\n"
    "    float2 cq = I.rot.w > 0.5 ? at : pos;\n"
    "    o.ramp = float4(\n"
    "      I.fadex.y != 0.0 ? (cq.x - I.fadex.x) / abs(I.fadex.y) : 2.0,\n"
    "      I.fade.y != 0.0 ? (cq.y - I.fade.x) / abs(I.fade.y) : 2.0,\n"
    "      I.fadex.w != 0.0 ? (I.fadex.z - cq.x) / abs(I.fadex.w) : 2.0,\n"
    "      I.fade.w != 0.0 ? (I.fade.z - cq.y) / abs(I.fade.w) : 2.0);\n"
    "  }\n"
    "  return o;\n"
    "}\n"
    MB_CORNER_SL
    "#if ONE_KIND == 4\n"
    "float mb_cr(float x) {\n"
    "  x = abs(x);\n"
    "  if (x >= 2.0) return 0.0;\n"
    "  if (x < 1.0) return (1.5 * x - 2.5) * x * x + 1.0;\n"
    "  return ((-0.5 * x + 2.5) * x - 4.0) * x + 2.0;\n"
    "}\n"
    "void mb_cr5(float tc, float inv_sz, float s, out float u[5], out float w[5]) {\n"
    "  float c = floor(tc), f = tc - c, is = 1.0 / s;\n"
    "  float k0 = mb_cr((-3.0 - f) * is), k1 = mb_cr((-2.0 - f) * is);\n"
    "  float k2 = mb_cr((-1.0 - f) * is), k3 = mb_cr(( 0.0 - f) * is);\n"
    "  float k4 = mb_cr(( 1.0 - f) * is), k5 = mb_cr(( 2.0 - f) * is);\n"
    "  float k6 = mb_cr(( 3.0 - f) * is), k7 = mb_cr(( 4.0 - f) * is);\n"
    "  float wA = k0 + k1, wC = k3 + k4, wE = k6 + k7;\n"
    "  float sum = wA + k2 + wC + k5 + wE;\n"
    "  float norm = sum > 1e-6 ? 1.0 / sum : 1.0;\n"
    "  u[0] = (c - 2.5 + (wA < -1e-6 ? k1 / wA : 0.0)) * inv_sz;\n"
    "  u[1] = (c - 0.5) * inv_sz;\n"
    "  u[2] = (c + 0.5 + (wC >  1e-6 ? k4 / wC : 0.0)) * inv_sz;\n"
    "  u[3] = (c + 2.5) * inv_sz;\n"
    "  u[4] = (c + 3.5 + (wE < -1e-6 ? k7 / wE : 0.0)) * inv_sz;\n"
    "  w[0] = wA * norm; w[1] = k2 * norm; w[2] = wC * norm; w[3] = k5 * norm; w[4] = wE * norm;\n"
    "}\n"
    "float4 mb_sample_pic(float2 uv, float2 dudx, float2 dudy) {\n"
    "  uint tw, th, mips;\n"
    "  img.GetDimensions(0, tw, th, mips);\n"
    "  float2 sz = float2(tw, th);\n"
    "  float2 rate = float2(length(dudx * sz), length(dudy * sz));\n"
    "  if (max(abs(rate.x - 1.0), abs(rate.y - 1.0)) < 0.005)\n"
    "    return img.SampleLevel(samp, uv, 0.0);\n"
    "  if (max(rate.x, rate.y) <= 1.005) {\n"
    "    float2 pos = uv * sz - 0.5;\n"
    "    float2 tc = floor(pos), f = pos - tc;\n"
    "    float2 f2 = f * f, f3 = f2 * f;\n"
    "    float2 w0 = -0.5 * f3 + f2 - 0.5 * f;\n"
    "    float2 w1 =  1.5 * f3 - 2.5 * f2 + 1.0;\n"
    "    float2 w2 = -1.5 * f3 + 2.0 * f2 + 0.5 * f;\n"
    "    float2 w3 =  0.5 * f3 - 0.5 * f2;\n"
    "    float2 w12 = w1 + w2;\n"
    "    float2 t0 = (tc - 0.5) / sz;\n"
    "    float2 t12 = (tc + 0.5 + w2 / w12) / sz;\n"
    "    float2 t3 = (tc + 2.5) / sz;\n"
    "    float4 c =\n"
    "      (img.SampleLevel(samp, float2(t0.x,  t0.y),  0.0) * w0.x  +\n"
    "       img.SampleLevel(samp, float2(t12.x, t0.y),  0.0) * w12.x +\n"
    "       img.SampleLevel(samp, float2(t3.x,  t0.y),  0.0) * w3.x)  * w0.y +\n"
    "      (img.SampleLevel(samp, float2(t0.x,  t12.y), 0.0) * w0.x  +\n"
    "       img.SampleLevel(samp, float2(t12.x, t12.y), 0.0) * w12.x +\n"
    "       img.SampleLevel(samp, float2(t3.x,  t12.y), 0.0) * w3.x)  * w12.y +\n"
    "      (img.SampleLevel(samp, float2(t0.x,  t3.y),  0.0) * w0.x  +\n"
    "       img.SampleLevel(samp, float2(t12.x, t3.y),  0.0) * w12.x +\n"
    "       img.SampleLevel(samp, float2(t3.x,  t3.y),  0.0) * w3.x)  * w3.y;\n"
    "    c.a = saturate(c.a);\n"
    "    c.rgb = clamp(c.rgb, 0.0, c.a);\n"
    "    return c;\n"
    "  }\n"
    "  float rmin = min(rate.x, rate.y);\n"
    "  uint L = (mips > 1 && rmin > 2.0) ? min((uint)max(0.0, ceil(log2(rmin)) - 1.0), mips - 1) : 0;\n"
    "  uint mw, mh, nl;\n"
    "  img.GetDimensions(L, mw, mh, nl);\n"
    "  float2 msz = float2(mw, mh);\n"
    "  float2 s = float2(length(dudx * msz), length(dudy * msz));\n"
    "  if (max(s.x, s.y) > 2.05) return img.SampleGrad(samp, uv, dudx, dudy);\n"
    "  float ux[5], wx[5], uy[5], wy[5];\n"
    "  mb_cr5(uv.x * msz.x - 0.5, 1.0 / msz.x, max(s.x, 1.0), ux, wx);\n"
    "  mb_cr5(uv.y * msz.y - 0.5, 1.0 / msz.y, max(s.y, 1.0), uy, wy);\n"
    "  float4 c = float4(0.0, 0.0, 0.0, 0.0);\n"
    "  float lv = (float)L;\n"
    "  [unroll] for (int j = 0; j < 5; j++) {\n"
    "    float4 row = float4(0.0, 0.0, 0.0, 0.0);\n"
    "    [unroll] for (int i = 0; i < 5; i++)\n"
    "      row += img.SampleLevel(samp, float2(ux[i], uy[j]), lv) * wx[i];\n"
    "    c += row * wy[j];\n"
    "  }\n"
    "  c.a = saturate(c.a);\n"
    "  c.rgb = clamp(c.rgb, 0.0, c.a);\n"
    "  return c;\n"
    "}\n"
    "#else\n"
    "float4 mb_sample_pic(float2 uv, float2 dudx, float2 dudy) {\n"
    "  return img.SampleGrad(samp, uv, dudx, dudy);\n"
    "}\n"
    "#endif\n"
    "float sd_rr(float2 p, float4 r, float4 rad) {\n"
    "  float2 hs = r.zw * 0.5;\n"
    "  return mb_sd_box(p - r.xy - hs, hs, mb_corner_of(p - r.xy - hs, rad), 1e9);\n"
    "}\n"
    "// a notch cut into the top edge (scene.pion 21-23): a circle about the top's middle (pad.y below it, pad.z its radius),\n"
    "// met by the edge through fillets (pad.w): the rounded intersection with what is outside the circle\n"
    "float notch_cut(float d, float2 p, float4 r, float4 pad) {\n"
    "  if (pad.z <= 0.0) return d;\n"
    "  float b = pad.z - length(p - float2(r.x + r.z * 0.5, r.y + pad.y));\n"
    "  float f = max(pad.w, 0.0);\n"
    "  float2 u = max(float2(f + d, f + b), 0.0);\n"
    "  return min(-f, max(d, b)) + length(u);\n"
    "}\n"
    "float smin_k(float a, float b, float k) {\n"
    "  if (k <= 0.0) return min(a, b);\n"
    "  float h = max(k - abs(a - b), 0.0) / k;\n"
    "  return min(a, b) - h * h * k * 0.25;\n"
    "}\n"
    "static const float2 mb_tail_pts[39] = {\n"
    "  float2(0.000000, -11.500000), float2(0.035041, -10.077286), float2(0.138657, -8.759954),\n"
    "  float2(0.308594, -7.549219), float2(0.542593, -6.446296), float2(0.838397, -5.452402),\n"
    "  float2(1.193750, -4.568750), float2(1.606395, -3.796557), float2(2.074074, -3.137037),\n"
    "  float2(2.594531, -2.591406), float2(3.165509, -2.160880), float2(3.784751, -1.846672),\n"
    "  float2(4.450000, -1.650000), float2(4.875231, -1.479167), float2(5.115185, -1.180000),\n"
    "  float2(5.161250, -0.817500), float2(5.004815, -0.456667), float2(4.637269, -0.162500),\n"
    "  float2(4.050000, 0.000000), float2(3.025950, -0.025100), float2(1.917600, -0.104800),\n"
    "  float2(0.745650, -0.245700), float2(-0.469200, -0.454400), float2(-1.706250, -0.737500),\n"
    "  float2(-2.944800, -1.101600), float2(-4.164150, -1.553300), float2(-5.343600, -2.099200),\n"
    "  float2(-6.462450, -2.745900), float2(-7.500000, -3.500000), float2(-8.409600, -2.843100),\n"
    "  float2(-9.340800, -2.252800), float2(-10.297200, -1.729700), float2(-11.282400, -1.274400),\n"
    "  float2(-12.300000, -0.887500), float2(-13.353600, -0.569600), float2(-14.446800, -0.321300),\n"
    "  float2(-15.583200, -0.143200), float2(-16.766400, -0.035900), float2(-18.000000, 0.000000)\n"
    "};\n"
    "float sd_popover_arrow(float2 p, float4 r, float4 rad, float pad_w) {\n"
    "  float d_box = sd_rr(p, r, rad);\n"
    "  float code = -pad_w - 3.0;\n"
    "  int side = int(floor(code / 4096.0));\n"
    "  float off = (code - float(side) * 4096.0) * 0.5;\n"
    "  float edge_len = (side < 2) ? r.z : r.w;\n"
    "  float cross_len = (side < 2) ? r.w : r.z;\n"
    "  float r_a = (side == 0) ? rad.x : ((side == 1) ? rad.w : ((side == 2) ? rad.x : rad.y));\n"
    "  float r_b = (side == 0) ? rad.y : ((side == 1) ? rad.z : ((side == 2) ? rad.w : rad.z));\n"
    "  float min_off = min(edge_len * 0.5, max(abs(r_a), 4.0) + 14.0);\n"
    "  float max_off = max(edge_len * 0.5, edge_len - max(abs(r_b), 4.0) - 14.0);\n"
    "  off = clamp(off, min_off, max_off);\n"
    "  float2 q;\n"
    "  if (side == 0) q = float2(p.x - (r.x + off), p.y - r.y);\n"
    "  else if (side == 1) q = float2(p.x - (r.x + off), (r.y + r.w) - p.y);\n"
    "  else if (side == 2) q = float2(p.y - (r.y + off), p.x - r.x);\n"
    "  else q = float2(p.y - (r.y + off), (r.x + r.z) - p.x);\n"
    "  float edge_margin = min(off, edge_len - off);\n"
    "  float base_y = min(min(22.0, cross_len * 0.5), max(2.0, edge_margin - 15.0));\n"
    "  float apex_y = -7.5;\n"
    "  float tip_r = 2.5;\n"
    "  float half_b = base_y - apex_y;\n"
    "  float2 u = float2(abs(q.x), q.y);\n"
    "  float2 v = u - float2(0.0, apex_y);\n"
    "  float2 e = float2(half_b, half_b);\n"
    "  float t = clamp(dot(v, e) / max(dot(e, e), 1e-6), 0.0, 1.0);\n"
    "  float2 w1 = v - e * t;\n"
    "  float2 w2 = float2(max(u.x - half_b, 0.0), u.y - base_y);\n"
    "  float d2 = min(dot(w1, w1), dot(w2, w2));\n"
    "  float s_in = max((v.x - v.y) * 0.70710678, u.y - base_y);\n"
    "  float d_tri = (s_in < 0.0 ? -sqrt(d2) : sqrt(d2)) - tip_r;\n"
    "  float h_sm = max(4.0 - abs(d_box - d_tri), 0.0) * 0.25;\n"
    "  return min(d_box, d_tri) - h_sm * h_sm;\n"
    "}\n"
    "float sd_bubble_shape(float2 p, float4 r, float4 rad, float pad_w) {\n"
    "  if (r.z <= 0.0 || r.w <= 0.0) return 1e6;\n"
    "  if (pad_w > -0.5) return sd_rr(p, r, rad);\n"
    "  if (pad_w <= -2.5) return sd_popover_arrow(p, r, rad, pad_w);\n"
    "  float tail_side = (pad_w > -1.5) ? 1.0 : -1.0;\n"
    "  float w = r.z, h = r.w;\n"
    "  float2 lp = float2(tail_side > 0.0 ? (p.x - r.x) : (r.x + w - p.x), p.y - r.y);\n"
    "  float tl = tail_side > 0.0 ? rad.x : rad.y;\n"
    "  float tr = tail_side > 0.0 ? rad.y : rad.x;\n"
    "  float bl = tail_side > 0.0 ? rad.w : rad.z;\n"
    "  float2 hs = float2(w * 0.5, h * 0.5);\n"
    "  float2 c = lp - hs;\n"
    "  float r_quad = (c.x < 0.0 && c.y < 0.0) ? tl : ((c.x >= 0.0 && c.y < 0.0) ? tr : ((c.x < 0.0 && c.y >= 0.0) ? bl : 0.0));\n"
    "  float d_smooth = mb_sd_box(c, hs, r_quad, 1e9);\n"
    "  float ts = clamp(min(w, h) / 36.0, 0.55, 1.0);\n"
    "  float2 q = (lp - float2(w, h)) / ts;\n"
    "  if (q.x <= -18.0 && d_smooth > 0.0) return d_smooth;\n"
    "  if (q.x <= -36.0 || q.y <= -30.0) return d_smooth;\n"
    "  if (d_smooth <= 0.0 && max(-18.0 - q.x, -11.5 - q.y) * ts >= -d_smooth) return d_smooth;\n"
    "  float d2 = 1e20;\n"
    "  float wind = 0.0;\n"
    "  [loop] for (int i = 0; i < 38; i++) {\n"
    "    float2 a = mb_tail_pts[i], b = mb_tail_pts[i + 1];\n"
    "    float2 pa = q - a, ba = b - a;\n"
    "    float seg_h = clamp(dot(pa, ba) / max(dot(ba, ba), 1e-8), 0.0, 1.0);\n"
    "    float2 diff = pa - ba * seg_h;\n"
    "    d2 = min(d2, dot(diff, diff));\n"
    "    if ((a.y > q.y) != (b.y > q.y)) {\n"
    "      if (q.x < a.x + (q.y - a.y) * (b.x - a.x) / (b.y - a.y)) wind = 1.0 - wind;\n"
    "    }\n"
    "  }\n"
    "  float ud_t = sqrt(d2);\n"
    "  if (q.x > -18.0 && q.y > -11.5) {\n"
    "    bool in_core = (wind > 0.5);\n"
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
    "float sd_liquid_single(float2 p, float4 r, float4 rad, float pad_w) {\n"
    "  return sd_bubble_shape(p, r, rad, pad_w);\n"
    "}\n"
    "float sd_group(float2 p, float k) {\n"
    "  float d = 1e9;\n"
    "  int n = int(gmisc.x + 0.5);\n"
    "  [loop] for (int i = 0; i < 8; i++) {\n"
    "    if (i >= n) break;\n"
    "    d = smin_k(d, sd_rr(p, gshape[i], grad[i]), k);\n"
    "  }\n"
    "  return d;\n"
    "}\n"
    "// Integral of linear ramp from 0 to w (contourOffset = 0, width w in device px)\n"
    "float mb_contour_int(float t, float w) {\n"
    "  float u = clamp(t, 0.0, w);\n"
    "  return u - u * u / (2.0 * w);\n"
    "}\n"
    "static float mb_para_int(float t, float w) {\n"
    "  float u = saturate(t / max(w, 0.0001));\n"
    "  return w * (2.0 * u * u - (4.0 / 3.0) * u * u * u);\n"
    "}\n"
    "static float mb_bevel_F(float t, float w0, float L) {\n"
    "  if (t <= w0) return t;\n"
    "  return w0 + L * (1.0 - exp(-(t - w0) / max(L, 0.0001)));\n"
    "}\n"
    "static float mb_bevel_cov(float sd_px, float sc, float w0_pt, float L_pt) {\n"
    "  float invS = 1.0 / max(sc, 1.0);\n"
    "  float s0 = max(sd_px - 0.5, 0.0) * invS;\n"
    "  float s1 = max(sd_px + 0.5, 0.0) * invS;\n"
    "  if (s1 <= s0) return 0.0;\n"
    "  return max(sc * (mb_bevel_F(s1, w0_pt, L_pt) - mb_bevel_F(s0, w0_pt, L_pt)), 0.0);\n"
    "}\n"
    "static float mb_snell_intersect(float s, float ior, float H_opt) {\n"
    "  float invLen = rsqrt(1.0 + s * s);\n"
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
    "static float2 mb_droplet_snell(float d, float rawAmount, float halfMinor, int role, float ior) {\n"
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
    "  return float2(mb_snell_intersect(s_lip - s_cap, ior, H_opt), s_lip);\n"
    "}\n"
    "// The state of bare adaptive words over time (veil_run_updates): each its slot's texel, easing which side of grey\n"
    "// its words are (g: 1 dark) towards what is behind them now (mb_bare_want) over vparam.w seconds; a slot new takes\n"
    "// it at once (a = 1: kept).\n"
    "float4 fveil(float4 pos : SV_Position) : SV_Target {\n"
    "  float2 want = mb_bare_want(vink.rgb, vbox.xy, max(vbox.zw, float2(1.0, 1.0)));\n"
    "  float4 prev = prev_veil.Load(int3((int)(vparam.z + 0.5), 0, 0));\n"
    "  float k = (vparam.x > 0.5 || prev.a < 0.5) ? 1.0 : (vparam.y <= 0.0 ? 0.0 : 1.0 - exp(-vparam.y / vparam.w));\n"
    "  float2 now = lerp(prev.rg, want, k);\n"
    "  // (kept in 8 bits: a step under half of one is lost, so within three of where it goes it is there)\n"
    "  if (abs(now.x - want.x) < 0.013) now.x = want.x;\n"
    "  if (abs(now.y - want.y) < 0.013) now.y = want.y;\n"
    "  return float4(now, 0.0, 1.0);\n"
    "}\n"
    "// how much of the pixel at p its rounded clip keeps (r: the corners' radii, top left, then clockwise; s: how smooth\n"
    "// each is), its edge covered as a box's own (0.5 - d * scale), so what it cuts meets the ground of the box that cuts\n"
    "// it\n"
    "float clip_cover(float2 p, float4 c, float4 r, float4 s, float sc) {\n"
    "  float d = mb_sd_clip(p, c, r, s, 1.0 + 2.0 / sc);\n"
    "  return saturate(0.5 - d * sc);\n"
    "}\n"
    "// clip_cover of the pixel whose middle is fp (pixels), the clip cq in pixels (mb_qpx4): worked out from fp - cq.xy, the\n"
    "// same to the bit for a pixel and its clip moved whole pixels together\n"
    "float clip_cover_px(float2 fp, float4 cq, float4 r, float4 s, float sc) {\n"
    "  return clip_cover((fp - cq.xy) / sc, float4(0.0, 0.0, (cq.zw - cq.xy) / sc), r, s, sc);\n"
    "}\n"
    "// Same signed distance and coverage as mb_sd_clip (corner_sl.h), using a rolled 4-corner loop so FXC inlines one\n"
    "// mb_clip_corner instead of 4 per call site (24 copies across inner/outer/exclusion clips).\n"
    "float clip_cover_loop(float2 p, float4 c, float4 r, float4 s, float sc) {\n"
    "  float band = 1.0 + 2.0 / sc;\n"
    "  float2 hs = max((c.zw - c.xy) * 0.5, float2(0.0, 0.0));\n"
    "  float2 q = abs(p - (c.xy + hs)) - hs;\n"
    "  float d = length(max(q, float2(0.0, 0.0))) + min(max(q.x, q.y), 0.0);\n"
    "  float2 tl = p - c.xy;\n"
    "  float2 br = c.zw - p;\n"
    "  [loop] for (int i = 0; i < 4; i++) {\n"
    "    float ri = (i == 0) ? r.x : ((i == 1) ? r.y : ((i == 2) ? r.z : r.w));\n"
    "    if (ri > 0.0) {\n"
    "      float si = (i == 0) ? s.x : ((i == 1) ? s.y : ((i == 2) ? s.z : s.w));\n"
    "      float2 delta = (i == 0) ? tl : ((i == 1) ? float2(br.x, tl.y) : ((i == 2) ? br : float2(tl.x, br.y)));\n"
    "      float li = ri * (si < 0.0 ? 1.0 : (si >= 1.0 ? 1.25 : 1.75));\n"
    "      if (delta.x < li && delta.y < li) {\n"
    "        float2 k = (i == 0) ? c.xy : ((i == 1) ? c.zy : ((i == 2) ? c.zw : c.xw));\n"
    "        float2 inward = (i == 0) ? float2(1.0, 1.0) : ((i == 1) ? float2(-1.0, 1.0) : ((i == 2) ? float2(-1.0, -1.0) : float2(1.0, -1.0)));\n"
    "        d = max(d, mb_clip_corner(p, k, inward, hs, ri, si, band));\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  return saturate(0.5 - d * sc);\n"
    "}\n"
    "#if ALL_KINDS || ONE_KIND == 10\n"
    "float mb_sd_quad_bezier(float2 pos, float2 A, float2 B, float2 C) {\n"
    "  float2 a = B - A;\n"
    "  float2 b = A - 2.0 * B + C;\n"
    "  float2 c = a * 2.0;\n"
    "  float2 d = A - pos;\n"
    "  float2 ac = C - A;\n"
    "  float bb = dot(b, b);\n"
    "  float t_lin = saturate(dot(pos - A, ac) / max(dot(ac, ac), 1e-12));\n"
    "  // Collinear fallback for normalized [0,1] coords (residual <= ~1.25e-6 * chord length)\n"
    "  if (bb <= 1e-10 * max(dot(a, a), 1e-8)) {\n"
    "    return length(pos - A - ac * t_lin);\n"
    "  }\n"
    "  float2 vl = d + (c + b * t_lin) * t_lin;\n"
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
    "    float2 x = (float2(sh, -sh) - q) * 0.5;\n"
    "    float2 uv = sign(x) * pow(max(abs(x), float2(1e-20, 1e-20)), float2(1.0 / 3.0, 1.0 / 3.0));\n"
    "    float t = saturate(uv.x + uv.y - kx);\n"
    "    float2 v = d + (c + b * t) * t;\n"
    "    float dd = dot(v, v);\n"
    "    if (dd < res) { res = dd; bestT = t; }\n"
    "  } else {\n"
    "    float z = sqrt(-p);\n"
    "    float denom = min(p * z * 2.0, -1e-12);\n"
    "    float ang = acos(clamp(q / denom, -1.0, 1.0)) / 3.0;\n"
    "    float m = cos(ang);\n"
    "    float n = sin(ang) * 1.732050808;\n"
    "    float t0 = saturate((m + m) * z - kx);\n"
    "    float t1 = saturate((-n - m) * z - kx);\n"
    "    float t2 = saturate((n - m) * z - kx);\n"
    "    float2 v0 = d + (c + b * t0) * t0;\n"
    "    float2 v1 = d + (c + b * t1) * t1;\n"
    "    float2 v2 = d + (c + b * t2) * t2;\n"
    "    float d0 = dot(v0, v0), d1 = dot(v1, v1), d2 = dot(v2, v2);\n"
    "    if (d0 < res) { res = d0; bestT = t0; }\n"
    "    if (d1 < res) { res = d1; bestT = t1; }\n"
    "    if (d2 < res) { res = d2; bestT = t2; }\n"
    "  }\n"
    "  // 2 safeguarded Newton-Raphson steps eliminate float32 Cardano cancellation on shallow curves\n"
    "  [unroll] for (int ni = 0; ni < 2; ni++) {\n"
    "    float2 vn = d + (c + b * bestT) * bestT;\n"
    "    float2 dp = c + 2.0 * b * bestT;\n"
    "    float fp = dot(dp, dp) + 2.0 * dot(vn, b);\n"
    "    if (fp > 1e-12) {\n"
    "      float nt = saturate(bestT - dot(vn, dp) / fp);\n"
    "      float2 nv = d + (c + b * nt) * nt;\n"
    "      float nd = dot(nv, nv);\n"
    "      if (nd < res) { res = nd; bestT = nt; } else { break; }\n"
    "    } else { break; }\n"
    "  }\n"
    "  return sqrt(res);\n"
    "}\n"
    "#endif\n"
    "// A glyph's coverage, a pixel's three stripes each its own (ClearType: win_text.cpp draw_layout), blended stripe by\n"
    "// stripe as the second source (the blend's INV_SRC1_COLOR); what else is drawn, by its alpha as before. Every\n"
    "// target is cleared opaque (encode), so the stripes always fall on a ground of the pixel's own.\n"
    "static float3 stripes;\n"
    "static bool striped;\n"
    "float4 fmain0(VOut I);\n"
    "float2 mb_unpack_pair(float pv) {\n"
    "  float p = floor(pv + 0.5);\n"
    "  float hi = floor(p / 2048.0);\n"
    "  return float2(hi / 2047.0, (p - hi * 2048.0) / 2047.0);\n"
    "}\n"
    "float mb_prog_bezier(float r, float4 cb) {\n"
    "  float x = 1.0 - saturate(r);\n"
    "  if (x <= 0.0) return 1.0;\n"
    "  if (x >= 1.0) return 0.0;\n"
    "  float ax = 3.0 * cb.x - 3.0 * cb.z + 1.0;\n"
    "  float bx = 3.0 * cb.z - 6.0 * cb.x;\n"
    "  float cx = 3.0 * cb.x;\n"
    "  float lo = 0.0, hi = 1.0, t = x, step = 1.0;\n"
    "  [loop] for (int i = 0; i < 24; i++) {\n"
    "    float fx = ((ax * t + bx) * t + cx) * t - x;\n"
    "    if (fx == 0.0) break;\n"
    "    if (fx < 0.0) lo = t; else hi = t;\n"
    "    if (hi - lo <= 2e-6) { t = 0.5 * (lo + hi); break; }\n"
    "    float dx = (3.0 * ax * t + 2.0 * bx) * t + cx;\n"
    "    if (dx > 1e-6 && abs(2.0 * fx) < step * dx) {\n"
    "      float dt = fx / dx;\n"
    "      float nt = t - dt;\n"
    "      if (nt > lo && nt < hi) {\n"
    "        if (abs(dt) <= 2e-6 && dx > 0.02) { t = nt; break; }\n"
    "        step = abs(dt);\n"
    "        t = nt;\n"
    "        continue;\n"
    "      }\n"
    "    }\n"
    "    step = 0.5 * (hi - lo);\n"
    "    t = 0.5 * (lo + hi);\n"
    "  }\n"
    "  float u = 1.0 - t;\n"
    "  float y = 3.0 * u * u * t * cb.y + 3.0 * u * t * t * cb.w + t * t * t;\n"
    "  return saturate(1.0 - y);\n"
    "}\n"
    "struct FOut { float4 c : SV_Target0; float4 w : SV_Target1; };\n"
    "FOut fmain(VOut I) {\n"
    "  striped = false;\n"
    "  FOut o;\n"
    "  o.c = fmain0(I);\n"
    "  o.w = striped ? float4(stripes, o.c.a) : o.c.aaaa;\n"
    "  return o;\n"
    "}\n"
    "float4 fmain0(VOut I) {\n"
    "  float2 at_p = I.pos.xy / scale + origin;\n"
    "  bool axis_aligned = dot(I.rot.xy, I.rot.xy) == 0.0;\n"
    "  float2 screen_px = I.pos.xy + origin * scale;\n"
    "  float2 local_px = screen_px - I.rot.zw, size_px = I.rect.zw * scale;\n"
    "  float2 p = at_p, cp = at_p;\n"
    "  float rl = dot(I.rot.xy, I.rot.xy);\n"
    "  if (rl > 0.5) {\n"
    "    float2 cs = rl > 2.0 ? I.rot.xy * 0.5 : I.rot.xy;\n"
    "    float2 d = at_p - I.rot.zw;\n"
    "    p = I.rot.zw + float2(cs.x * d.x + cs.y * d.y, -cs.y * d.x + cs.x * d.y);\n"
    "    cp = rl > 2.0 ? at_p : p;\n"
    "  }\n"
    "  // cut to its square, hard; then to its rounded rects, covered as edges are: where cp is the pixel itself, in pixels\n"
    "  // against the clips' edges quantized (mb_qpx), so a pixel moved whole pixels with them is cut and covered the same\n"
    "  float cover = 1.0;\n"
    "  bool px_clip = rl <= 0.5 || rl > 2.0;\n"
    "  if (px_clip) {\n"
    "    float4 cq = mb_qpx4(I.clip, scale);\n"
    "    if (screen_px.x < cq.x || screen_px.y < cq.y || screen_px.x > cq.z || screen_px.y > cq.w) discard;\n"
    "  } else if (cp.x < I.clip.x || cp.y < I.clip.y || cp.x > I.clip.z || cp.y > I.clip.w) discard;\n"
    "  bool has_rc = max(max(I.rc.x, I.rc.y), max(I.rc.z, I.rc.w)) > 0.0;\n"
    "  bool has_op = max(max(I.orc.x, I.orc.y), max(I.orc.z, I.orc.w)) > 0.0;\n"
    "  bool has_on = !has_op && min(min(I.orc.x, I.orc.y), min(I.orc.z, I.orc.w)) < 0.0;\n"
    "  float4 rs_u = unpack_rs(I.rs_ors);\n"
    "  float4 ors_u = unpack_ors(I.rs_ors);\n"
    "  bool soft_halo = false;\n"
    "#if ALL_KINDS || ONE_KIND == 4\n"
    "  if (has_on && ors_u.x < 0.0 && ors_u.x > -0.5) soft_halo = true;\n"
    "#endif\n"
    "  // Single rolled clip pass: ci=0 applies inner rclip, ci=1 applies outer intersection or rounded exclusion.\n"
    "  [loop] for (int ci = 0; ci < 2; ci++) {\n"
    "    bool do_rc = (ci == 0) && has_rc;\n"
    "    bool do_oc = (ci == 1) && (has_op || (has_on && !soft_halo));\n"
    "    if (do_rc || do_oc) {\n"
    "      float4 crect = (ci == 0) ? I.rclip : I.oclip;\n"
    "      float4 cr = (ci == 0) ? I.rc : (has_op ? I.orc : -I.orc);\n"
    "      float4 cs = (ci == 0) ? rs_u : ors_u;\n"
    "      float2 c_p = cp;\n"
    "      float4 c_r = crect;\n"
    "      if (px_clip) {\n"
    "        float4 cq = mb_qpx4(crect, scale);\n"
    "        c_p = (screen_px - cq.xy) / scale;\n"
    "        c_r = float4(0.0, 0.0, (cq.zw - cq.xy) / scale);\n"
    "      }\n"
    "      float cv = clip_cover_loop(c_p, c_r, cr, cs, scale);\n"
    "      if (ci == 0) cover = cv;\n"
    "      else cover *= has_op ? cv : (1.0 - cv);\n"
    "      if (cover <= 0.0) discard;\n"
    "    }\n"
    "#if ALL_KINDS || ONE_KIND == 4\n"
    "    if (ci == 0 && soft_halo) {\n"
    "      float4 oq = mb_qpx4(I.oclip, scale);\n"
    "      float2 from_c = px_clip ? (screen_px - 0.5 * (oq.xy + oq.zw)) / scale : cp - 0.5 * (I.oclip.xy + I.oclip.zw);\n"
    "      float core_r = -I.orc.x;\n"
    "      float band_w = max(core_r * (-ors_u.x), 1.0 / scale);\n"
    "      float t = clamp((length(from_c) - core_r) / band_w, 0.0, 1.0);\n"
    "      float cov = t * t * (3.0 - 2.0 * t);\n"
    "      if (t > 0.0 && t < 1.0) {\n"
    "        float2 px = at_p * scale;\n"
    "        float guard = min(2.0 * min(cov, 1.0 - cov), 2.0 / 255.0);\n"
    "        cov += mb_dither(px + floor(px.yx * 0.5)) * guard;\n"
    "      }\n"
    "      cover *= cov;\n"
    "      if (cover <= 0.0) discard;\n"
    "    }\n"
    "#endif\n"
    "  }\n"
    "  int kind = MB_SINGLE_LIQUID ? 6 : (ONE_KIND >= 0 ? ONE_KIND : int(I.prm.y + 0.5));\n"
    "  bool prog_glass = (kind == 5 && I.pd.z < -0.5);\n"
    "  // and faded out towards a cut, each pixel by where it is (scene.pion 52-59)\n"
    "  float fade_r = 1.0;\n"
    "  if (kind != 17) {\n"
    "    float4 rmp = saturate(I.ramp);\n"
    "    bool in_smooth = false;\n"
    "    if (!prog_glass && any(I.fade_lengths < 0.0)) {\n"
    "      // A zero ramp discards below. Ignore completed smooth edges beside a linear ramp.\n"
    "      in_smooth = any(((I.fade_lengths < 0.0) ? rmp : 1.0) < 1.0);\n"
    "      // 1 - u^3 (4 - 3u), u = 1 - t: flat to C2 where it leaves whole, steepest at t = 1/3, flat (C1) at the cut\n"
    "      float4 rq = 1.0 - rmp;\n"
    "      float4 eased = 1.0 - rq * rq * rq * (4.0 - 3.0 * rq);\n"
    "      rmp = (I.fade_lengths < 0.0) ? eased : rmp;\n"
    "    }\n"
    "    fade_r = rmp.x * rmp.y * rmp.z * rmp.w;\n"
    "    if (fade_r <= 0.0) discard;\n"
    "    // Cross the Bayer phases so each 16px row and column has zero mean in window pixels.\n"
    "    [branch] if ((kind == 0 || kind == 4) && in_smooth) {\n"
    "      float2 px = at_p * scale;\n"
    "      float guard = min(2.0 * min(fade_r, 1.0 - fade_r), 2.0 / 255.0);\n"
    "      fade_r += mb_dither(px + floor(px.yx * 0.5)) * guard;\n"
    "    }\n"
    "    if (!prog_glass) {\n"
    "      cover *= fade_r;\n"
    "      if (cover <= 0.0) discard;\n"
    "    }\n"
    "  }\n"
    "  // a native view's hole: covered as a box's own edge (mb_sd_box: its smooth or circular corners), erased by that\n"
    "  // cover (blend_hole: destination-out), so its edge meets the view under it without steps\n"
    "#if ALL_KINDS || ONE_KIND == 9\n"
    "  if (kind == 9) { float2 hh = I.rect.zw * 0.5; float2 hq = p - I.rect.xy - hh; float a = clamp(0.5 - mb_sd_box(hq, hh, mb_corner_of(hq, I.rr), 1.0 + 2.0 / scale) * scale, 0.0, 1.0); if (a <= 0.0) discard; return float4(0.0, 0.0, 0.0, a * I.color.a) * cover; }\n"
    "#endif\n"
    "  float4 col = I.color;\n"
    "#if ALL_KINDS || ONE_KIND == 18\n"
    "  if (kind == 18) {\n"
    "    float2 lp = p - I.rect.xy;\n"
    "    float a = mb_quad_cover(lp, I.c2.xy * I.rect.zw, I.c2.zw * I.rect.zw, I.rr.xy * I.rect.zw, I.rr.zw * I.rect.zw, int(I.prm.x + 0.5), scale);\n"
    "    return (float4(col.rgb, 1.0) * (col.a * a)) * cover;\n"
    "  }\n"
    "#endif\n"
    "#if ALL_KINDS || ONE_KIND == 10\n"
    "  if (kind == 10) {\n"
    "    // stroke type in prm.z: segment (0), quadratic Bezier (1), circular arc (2)\n"
    "    float2 lp = p - I.rect.xy;\n"
    "    float d;\n"
    // (mb_sd_quad_bezier is made only where kind 10 can be drawn: a shader of another fixed kind has none to call)
    "#if ALL_KINDS || ONE_KIND == 10\n"
    "    if (I.prm.z > 1.5) {\n"
    "      float2 q0 = lp - I.rr.xy;\n"
    "      float2 q = float2(abs(-q0.x * I.c2.y + q0.y * I.c2.x), q0.x * I.c2.x + q0.y * I.c2.y);\n"
    "      float2 sc = I.c2.zw;\n"
    "      float ra = I.rr.z;\n"
    "      bool cap = (sc.x <= 0.0 && sc.y > 0.0) || (sc.y * q.x > sc.x * q.y);\n"
    "      d = (cap ? length(q - sc * ra) : abs(length(q) - ra)) - I.prm.x;\n"
    "    } else if (I.prm.z > 0.5) {\n"
    "      float s = max(max(I.rect.z, I.rect.w), 1.0);\n"
    "      float2 sz = I.rect.zw / s;\n"
    "      d = mb_sd_quad_bezier(lp / s, I.c2.xy * sz, I.rr.xy * sz, I.c2.zw * sz) * s - I.prm.x;\n"
    "    } else\n"
    "#endif\n"
    "    {\n"
    "      float2 a = I.c2.xy * I.rect.zw, c = I.c2.zw * I.rect.zw;\n"
    "      float2 ab = c - a;\n"
    "      float h = saturate(dot(lp - a, ab) / max(dot(ab, ab), 1e-8));\n"
    "      d = length(lp - a - ab * h) - I.prm.x;\n"
    "    }\n"
    "    return (float4(col.rgb, 1.0) * col.a * saturate(0.5 - d * scale)) * cover;\n"
    "  }\n"
    "#endif\n"
    "#if ALL_KINDS || ONE_KIND == 1 || ONE_KIND == 3 || ONE_KIND == 7 || ONE_KIND == 11\n"
    "  if (kind == 1 || kind == 3 || kind == 7 || kind == 11) {\n"
    "    // within its own cell (c2: where in the atlas, in texels), however its rect is stretched or turned: a sample\n"
    "    // past the cell's edge texels would blend in what lies beside it (another glyph, one left from before the atlas\n"
    "    // started over); an unscaled, unrotated glyph snaps to exact texel centres so float32 rounding at 1.25x/1.5x\n"
    "    // never bleeds adjacent ClearType stripes.\n"
    "    float2 off = abs(I.rect.zw * scale - I.c2.zw);\n"
    "    // (exact only where its corner is on a pixel too: one half way between two had a row of its texels taken twice\n"
    "    // and the next not at all, where floor's step fell)\n"
    "    float2 r0 = I.rect.xy * scale, r0i = floor(r0 + 0.5);\n"
    "    bool exact = (kind == 1 || kind == 11) && max(off.x, off.y) <= 0.05 && max(abs(r0.x - r0i.x), abs(r0.y - r0i.y)) <= 0.05 && I.prm.x == 0.0;\n"
    "    bool local_glyph = blur_layer > 0.0 && axis_aligned && (kind == 1 || kind == 3);\n"
    "    float2 tex = exact ? floor((local_glyph ? screen_px : p * scale) - r0i) + 0.5\n"
    "        : (local_glyph ? local_px / size_px : (p - I.rect.xy) / I.rect.zw) * I.c2.zw;\n"
    "    // (its page, and where it is on it)\n"
    "    float layer = max(floor(I.c2.y * inv_atlas), 0.0);\n"
    "    float2 at = float2(I.c2.x, I.c2.y - layer * atlas_side);\n"
    "    float iy = inv_atlas_y > 0.0 ? inv_atlas_y : inv_atlas;\n"
    "    float2 uv = clamp(at + tex, at + 0.5, at + I.c2.zw - 0.5) * float2(inv_atlas, iy);\n"
    "    float4 t = atlas.SampleLevel(samp, float3(uv, layer), 0);\n"
    "    if (kind == 11) {\n"
    "      if (I.pd.w == 0.0 && (I.pd.y != 0.0 || I.pd.z != 0.0)) {\n"
    "        float2 guv = (p - I.rect.xy) / max(I.rect.zw, float2(1e-6, 1e-6));\n"
    "        float gt = saturate(I.pd.x + guv.x * I.pd.y + guv.y * I.pd.z);\n"
    "        float4 c0 = float4(col.rgb * col.a, col.a);\n"
    "        float4 c1 = float4(I.rr.rgb * I.rr.a, I.rr.a);\n"
    "        float4 gf = lerp(c0, c1, gt);\n"
    "        float gn = mb_dither(p * scale) * gf.a / 255.0;\n"
    "        gf.rgb = clamp(gf.rgb + float3(gn, gn, gn), float3(0.0, 0.0, 0.0), float3(gf.a, gf.a, gf.a));\n"
    "        return (gf * t.a) * cover;\n"
    "      }\n"
    "      return (float4(col.rgb, 1.0) * (t.a * col.a)) * cover;\n"
    "    }\n"
    "    if (kind == 1) {\n"
    "      float4 gc = col;\n"
    "      if (I.prm.w > 0.5) {\n"
    "        float gt = saturate(local_glyph ? local_px.x / max(size_px.x, 1e-6) : (p.x - I.rect.x) / max(I.rect.z, 1e-6));\n"
    "        float4 c0 = float4(col.rgb * col.a, col.a);\n"
    "        float4 c1 = float4(I.rr.rgb * I.rr.a, I.rr.a);\n"
    "        float4 cm = lerp(c0, c1, gt);\n"
    "        gc = float4(cm.a > 1e-6 ? cm.rgb / cm.a : float3(0.0, 0.0, 0.0), cm.a);\n"
    "      }\n"
    "      // (a mask drawn in gray has its three the same as its alpha: as before; a glyph drawn larger or smaller than\n"
    "      // its picture, its stripes no longer on the screen's: smoothly blend into gray so micro-scales do not snap;\n"
    "      // then polarity-aware gamma, mb_text_gamma: under 125% DPI, or at every scale with text tuning on)\n"
    "      float3 cov = lerp(t.rgb, t.aaa, smoothstep(0.05, 0.20, max(off.x, off.y)));\n"
    "      if (text_tuning >= 0.5 || scale < 1.25) cov = mb_text_gamma(cov, gc.rgb);\n"
    "      stripes = cov * (gc.a * cover);\n"
    "      striped = true;\n"
    "      return float4(gc.rgb * stripes, dot(stripes, float3(1.0, 1.0, 1.0) / 3.0));\n"
    "    }\n"
    "    if (kind == 7) {\n"
    "      // (inked by what is under it: with text tuning on, the same gamma by the ink it took)\n"
    "      float a7 = text_tuning >= 0.5 ? mb_text_gamma(t.aaa, col.rgb).x : t.a;\n"
    "      return (float4(col.rgb, 1.0) * (a7 * col.a)) * cover;\n"
    "    }\n"
    "    [branch] if ((int(gamut_flags + 0.5) & 1) != 0) t = mb_convert_ext_tex(t, 4.0);\n"
    "    if (I.prm.w > 0.0) { float g3 = dot(t.rgb, mb_luma_weights(gamut_flags)); t.rgb = lerp(t.rgb, float3(g3, g3, g3), I.prm.w); }\n"
    "    return (t * col.a) * cover;\n"
    "  }\n"
    "#endif\n"
    "#if ALL_KINDS || ONE_KIND == 6 || MB_SINGLE_LIQUID\n"
    "  if (kind == 6) {\n"
    "    // Copyright 2025, Tim Lehmann for whynotmake.it. Adapted from flutter_liquid_glass\n"
    "    // liquid_glass_final_render_core.glsl, Apache-2.0.\n"
    "    float k = I.pd.w;\n"
    "    float4 s_rr = max(max(abs(I.rr.x), abs(I.rr.y)), max(abs(I.rr.z), abs(I.rr.w))) > 0.0 ? I.rr : float4(I.prm.x, I.prm.x, I.prm.x, I.prm.x);\n"
    "    float d;\n"
    "    float halfMinor = 1e9;\n"
    "    float2 extSpineVec = float2(0.0, 0.0);\n"
    "    bool analytic_grad = false;\n"
    "    float2 a_normal = float2(0.0, 0.0);\n"
    "#if MB_SINGLE_LIQUID\n"
    "    float2 hs = I.rect.zw * 0.5;\n"
    "    halfMinor = min(hs.x, hs.y);\n"
    "    float2 ct = I.rect.xy + hs;\n"
    "    float2 ch = max(hs - float2(halfMinor, halfMinor), float2(0.0, 0.0));\n"
    "    extSpineVec = p - clamp(p, ct - ch, ct + ch);\n"
    "#if MB_HAS_TAIL\n"
    "    if (k >= -0.5 && I.rect.z > 0.0 && I.rect.w > 0.0) {\n"
    "#else\n"
    "    if (I.rect.z > 0.0 && I.rect.w > 0.0) {\n"
    "#endif\n"
    "      float rmax = min(max(max(s_rr.x, s_rr.y), max(s_rr.z, s_rr.w)), halfMinor);\n"
    "      float reach = ((rmax <= 0.8 * halfMinor) ? (rmax * 1.25) : min(rmax * 1.75, halfMinor * 1.4)) + 0.51;\n"
    "      float2 rel = p - ct;\n"
    "      float2 ap = abs(rel);\n"
    "      float dx = ap.x - hs.x;\n"
    "      float dy = ap.y - hs.y;\n"
    "      if (ap.x <= hs.x - reach && dy >= dx + 0.51 && ap.y >= 0.51) {\n"
    "        d = dy;\n"
    "        a_normal = float2(0.0, rel.y >= 0.0 ? 1.0 : -1.0);\n"
    "        analytic_grad = true;\n"
    "      } else if (ap.y <= hs.y - reach && dx >= dy + 0.51 && ap.x >= 0.51) {\n"
    "        d = dx;\n"
    "        a_normal = float2(rel.x >= 0.0 ? 1.0 : -1.0, 0.0);\n"
    "        analytic_grad = true;\n"
    "      } else if (ap.x <= hs.x - reach && ap.y <= hs.y - reach) {\n"
    "        d = max(dx, dy);\n"
    "      } else {\n"
    "#if MB_HAS_TAIL\n"
    "        d = sd_liquid_single(p, I.rect, s_rr, k);\n"
    "#else\n"
    "        d = sd_rr(p, I.rect, s_rr);\n"
    "#endif\n"
    "      }\n"
    "    } else {\n"
    "#if MB_HAS_TAIL\n"
    "      d = sd_liquid_single(p, I.rect, s_rr, k);\n"
    "#else\n"
    "      d = sd_rr(p, I.rect, s_rr);\n"
    "#endif\n"
    "    }\n"
    "#else\n"
    "    [branch] if (k <= 0.0) {\n"
    "      float2 hs = I.rect.zw * 0.5;\n"
    "      halfMinor = min(hs.x, hs.y);\n"
    "      float2 ct = I.rect.xy + hs;\n"
    "      float2 ch = max(hs - float2(halfMinor, halfMinor), float2(0.0, 0.0));\n"
    "      extSpineVec = p - clamp(p, ct - ch, ct + ch);\n"
    "      if (k >= -0.5 && I.rect.z > 0.0 && I.rect.w > 0.0) {\n"
    "        float rmax = min(max(max(s_rr.x, s_rr.y), max(s_rr.z, s_rr.w)), halfMinor);\n"
    "        float reach = ((rmax <= 0.8 * halfMinor) ? (rmax * 1.25) : min(rmax * 1.75, halfMinor * 1.4)) + 0.51;\n"
    "        float2 rel = p - ct;\n"
    "        float2 ap = abs(rel);\n"
    "        float dx = ap.x - hs.x;\n"
    "        float dy = ap.y - hs.y;\n"
    "        if (ap.x <= hs.x - reach && dy >= dx + 0.51 && ap.y >= 0.51) {\n"
    "          d = dy;\n"
    "          a_normal = float2(0.0, rel.y >= 0.0 ? 1.0 : -1.0);\n"
    "          analytic_grad = true;\n"
    "        } else if (ap.y <= hs.y - reach && dx >= dy + 0.51 && ap.x >= 0.51) {\n"
    "          d = dx;\n"
    "          a_normal = float2(rel.x >= 0.0 ? 1.0 : -1.0, 0.0);\n"
    "          analytic_grad = true;\n"
    "        } else if (ap.x <= hs.x - reach && ap.y <= hs.y - reach) {\n"
    "          d = max(dx, dy);\n"
    "        } else {\n"
    "          d = sd_liquid_single(p, I.rect, s_rr, k);\n"
    "        }\n"
    "      } else {\n"
    "        d = sd_liquid_single(p, I.rect, s_rr, k);\n"
    "      }\n"
    "    } else {\n"
    "      d = 1e9;\n"
    "      int n_sh = int(gmisc.x + 0.5);\n"
    "      [loop] for (int i = 0; i < 8; i++) {\n"
    "        if (i >= n_sh) break;\n"
    "        float di = sd_rr(p, gshape[i], grad[i]);\n"
    "        float2 hsi = gshape[i].zw * 0.5;\n"
    "        float hi = min(hsi.x, hsi.y);\n"
    "        float2 cti = gshape[i].xy + hsi;\n"
    "        float2 chi = max(hsi - float2(hi, hi), float2(0.0, 0.0));\n"
    "        float2 vi = p - clamp(p, cti - chi, cti + chi);\n"
    "        if (i == 0) {\n"
    "          d = di;\n"
    "          halfMinor = hi;\n"
    "          extSpineVec = vi;\n"
    "        } else {\n"
    "          float h = max(k - abs(d - di), 0.0) / k;\n"
    "          float w = d < di ? 0.5 * h : 1.0 - 0.5 * h;\n"
    "          d = min(d, di) - h * h * k * 0.25;\n"
    "          halfMinor = lerp(halfMinor, hi, w);\n"
    "          extSpineVec = lerp(extSpineVec, vi, w);\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "#endif\n"
    "    halfMinor = max(halfMinor, 1.0);\n"
    "    float sd_px = -d * scale;\n"
    "    float materialAlpha = saturate(sd_px + 0.5);\n"
    "    float edgeW = max(0.90 * scale, 2.6);\n"
    "    float outward = -sd_px;\n"
    "    float ext_cov = (outward > -0.5) ? (mb_contour_int(max(outward + 0.5, 0.0), edgeW)\n"
    "                  - mb_contour_int(max(outward - 0.5, 0.0), edgeW)) : 0.0;\n"
    "    if (materialAlpha < 0.01 && ext_cov < 0.01) discard;\n"
    "#if MB_HAS_REG_LIQUID\n"
    "    float regMix = smoothstep(0.105, 0.305, col.a);\n"
    "#else\n"
    "    float regMix = 0.0;\n"
    "#endif\n"
    "#if !MB_HAS_CLEAR_LIQUID\n"
    "    bool is_clear = false;\n"
    "#elif !MB_HAS_REG_LIQUID\n"
    "    bool is_clear = true;\n"
    "#else\n"
    "    bool is_clear = (regMix <= 0.0);\n"
    "#endif\n"
    "    float spot_raw = (I.c2.z < -0.5) ? (-I.c2.z - 1.0) : I.c2.z;\n"
    "#if MB_HAS_REG_LIQUID\n"
    "    bool is_adaptive = I.c2.z < -0.5;\n"
    "    bool is_dark = (!is_clear && luma(col.rgb) < 0.35);\n"
    "#else\n"
    "    bool is_adaptive = false;\n"
    "    bool is_dark = false;\n"
    "#endif\n"
    "#if MB_HAS_CLEAR_LIQUID\n"
    "    float clearVeil = is_clear ? smoothstep(0.005, 0.102, col.a) : 0.0;\n"
    "    float droplet = is_clear ? (1.0 - clearVeil) : 0.0;\n"
    "#else\n"
    "    float clearVeil = 0.0;\n"
    "#endif\n"
    "#if MB_HAS_DROPLET\n"
    "#if MB_SINGLE_LIQUID\n"
    "    bool is_drop = (droplet > 0.001);\n"
    "#else\n"
    "    bool is_drop = (droplet > 0.001) && (k <= 0.0);\n"
    "#endif\n"
    "#endif\n"
    "    float inward = max(-d, 0.0);\n"
    "    // Negative bezel opts into whole-aperture medial-spine convex-dome minification;\n"
    "    // abs(I.c2.y) intentionally keeps |bezel| as the interior fog/bevel-shadow width.\n"
    "    bool convexDome = (I.c2.y < 0.0);\n"
    "    float rawBevel = abs(I.c2.y);\n"
    "    float rawAmount = max(I.pd.y, 0.0);\n"
    "    float colChroma = max(max(col.r, col.g), col.b) - min(min(col.r, col.g), col.b);\n"
    "    float solidFade = 1.0 - smoothstep(0.88, 0.99, col.a);\n"
    "    float lensScale = min(1.0, halfMinor / max(rawBevel, 0.001));\n"
    "    float clearBevel = min(rawBevel * lensScale, halfMinor * 0.72);\n"
    "    float clearAmount = min(rawAmount * lensScale, halfMinor * 0.58);\n"
    "    float regBevel = min(rawBevel * 0.90, 0.58 * halfMinor);\n"
    "    float regAmount = min(rawAmount * 0.96, 0.88 * halfMinor);\n"
    "    float bevel = lerp(clearBevel, regBevel, regMix);\n"
    "    float amount = lerp(clearAmount, regAmount, regMix);\n"
    "    float2 surfaceNormal = float2(0.0, 0.0);\n"
    "    float shortening = 0.0;\n"
    "    float2 disp = float2(0.0, 0.0);\n"
    "#if MB_HAS_DROPLET\n"
    "    bool need_grad = (inward < max(bevel, 23.0)) || (ext_cov > 0.0) || is_drop;\n"
    "#else\n"
    "    bool need_grad = (inward < max(bevel, 23.0)) || (ext_cov > 0.0);\n"
    "#endif\n"
    "    [branch] if (need_grad) {\n"
    "      [branch] if (analytic_grad) {\n"
    "        surfaceNormal = a_normal;\n"
    "        shortening = 1.0;\n"
    "      } else {\n"
    "        float e = 0.5;\n"
    "#if MB_SINGLE_LIQUID\n"
    "        float2 sdfGrad = float2(0.0, 0.0);\n"
    "        [loop] for (int gi = 0; gi < 4; gi++) {\n"
    "          float2 dp = (gi == 0) ? float2(e, 0.0) : ((gi == 1) ? float2(-e, 0.0) : ((gi == 2) ? float2(0.0, e) : float2(0.0, -e)));\n"
    "#if MB_HAS_TAIL\n"
    "          float sv = sd_liquid_single(p + dp, I.rect, s_rr, k);\n"
    "#else\n"
    "          float sv = sd_rr(p + dp, I.rect, s_rr);\n"
    "#endif\n"
    "          sdfGrad += (gi == 0) ? float2(sv, 0.0) : ((gi == 1) ? float2(-sv, 0.0) : ((gi == 2) ? float2(0.0, sv) : float2(0.0, -sv)));\n"
    "        }\n"
    "        sdfGrad /= (2.0 * e);\n"
    "#else\n"
    "        float2 sdfGrad;\n"
    "        [branch] if (k <= 0.0) {\n"
    "          sdfGrad = float2(0.0, 0.0);\n"
    "          [loop] for (int gi = 0; gi < 4; gi++) {\n"
    "            float2 dp = (gi == 0) ? float2(e, 0.0) : ((gi == 1) ? float2(-e, 0.0) : ((gi == 2) ? float2(0.0, e) : float2(0.0, -e)));\n"
    "            float sv = sd_liquid_single(p + dp, I.rect, s_rr, k);\n"
    "            sdfGrad += (gi == 0) ? float2(sv, 0.0) : ((gi == 1) ? float2(-sv, 0.0) : ((gi == 2) ? float2(0.0, sv) : float2(0.0, -sv)));\n"
    "          }\n"
    "          sdfGrad /= (2.0 * e);\n"
    "        } else {\n"
    "          sdfGrad = float2(\n"
    "            sd_group(p + float2(e, 0.0), k) - sd_group(p - float2(e, 0.0), k),\n"
    "            sd_group(p + float2(0.0, e), k) - sd_group(p - float2(0.0, e), k)\n"
    "          ) / (2.0 * e);\n"
    "        }\n"
    "#endif\n"
    "        float gradLen = length(sdfGrad);\n"
    "        surfaceNormal = gradLen > 0.0001 ? sdfGrad / gradLen : float2(0.0, 0.0);\n"
    "        shortening = sqrt(saturate(gradLen));\n"
    "      }\n"
    "      if (!convexDome && inward < bevel && bevel > 0.001 && amount > 0.0) {\n"
    "        float bevelX = 1.0 - saturate(inward / bevel);\n"
    "        // iOS 27.0 Glass::clear() inverted-refraction caustic spans ~73% of 14pt bevel (2.20x rawAmount).\n"
    "        float clearVeilR = smoothstep(0.005, 0.102, col.a) * (1.0 - smoothstep(0.001, 0.008, abs(I.prm.w))) * (1.0 - regMix);\n"
    "        float clearBevelX = pow(bevelX, lerp(1.0, 0.78, clearVeilR));\n"
    "        float clearAmt = amount * lerp(1.0, 2.20, clearVeilR);\n"
    "        float clearMag = clearAmt * (1.0 - sqrt(max(1.0 - clearBevelX * clearBevelX, 0.0))) * shortening;\n"
    "        float regMag = amount * (1.0 - sqrt(max(1.0 - bevelX * bevelX, 0.0))) * shortening;\n"
    "        float mag = lerp(clearMag, regMag, regMix);\n"
    "        disp = surfaceNormal * (-mag);\n"
    "      }\n"
    "    }\n"
    "    if (convexDome && rawAmount > 0.0) {\n"
    "      float domeR = max(halfMinor, 1.0);\n"
    "      float sl = length(extSpineVec);\n"
    "      float rFrac = saturate(sl / domeR);\n"
    "      float2 domeDir = sl > 0.0001 ? (extSpineVec / sl) : float2(0.0, 0.0);\n"
    "      disp = domeDir * min(rawAmount, domeR * 0.70) * (0.35 * rFrac + 0.65 * rFrac * rFrac);\n"
    "    }\n"
    "    int dropRole = (I.prm.w <= -8.0) ? (int)floor((-I.prm.w + 4.0) / 16.0) : 0;\n"
    "    float rawZoomDelta = (I.prm.w <= -8.0) ? ((-I.prm.w) - (float)dropRole * 16.0) : ((I.prm.w < 0.0) ? (-I.prm.w) : 0.0);\n"
    "    float lensZoom = clamp(1.0 + rawZoomDelta, 1.0, 3.0);\n"
    "    float2 sampleBase = p;\n"
    "    if (lensZoom > 1.0001) {\n"
    "#if MB_SINGLE_LIQUID\n"
    "      float2 zoomC = I.rect.xy + I.rect.zw * 0.5;\n"
    "#else\n"
    "      float2 zoomC = (k <= 0.0) ? (I.rect.xy + I.rect.zw * 0.5) : ((ggb.xy + ggb.zw) * 0.5);\n"
    "#endif\n"
    "      float zoomMask = (dropRole == 4) ? smoothstep(0.22, 0.52, inward / halfMinor) : 1.0;\n"
    "      float invZoom = lerp(1.0, 1.0 / lensZoom, zoomMask);\n"
    "      sampleBase = zoomC + (p - zoomC) * invZoom;\n"
    "    }\n"
    "#if MB_HAS_CLEAR_LIQUID\n"
    "    bool isRoleTab = (dropRole == 4);\n"
    "#endif\n"
    "#if MB_HAS_DROPLET\n"
    "    bool isRoleSlid = (dropRole == 1);\n"
    "    bool isRoleSw = (dropRole == 2);\n"
    "    bool isRoleSeg = (dropRole == 3);\n"
    "    bool isRoleLoupe = (dropRole == 5);\n"
    "    bool isModernDrop = is_drop && (dropRole >= 1) && (dropRole <= 5);\n"
    "    float snellSLip = 0.0;\n"
    "    float snellDmag = 0.0;\n"
    "    float dropHairline = 0.0;\n"
    "    float pressAmt = 0.0;\n"
    "    float menAA = 0.0;\n"
    "    float tabRimS = 0.0;\n"
    "    if (is_drop) {\n"
    "      pressAmt = saturate(I.c2.x);\n"
    "      dropHairline = (1.0 - smoothstep(0.18, 0.62, inward)) * pressAmt;\n"
    "      if (isModernDrop) {\n"
    "        float2 sn = mb_droplet_snell(inward, rawAmount, halfMinor, dropRole, 1.52);\n"
    "        snellSLip = sn.y;\n"
    "        snellDmag = clamp(sn.x * shortening, -halfMinor, halfMinor);\n"
    "        float2 dropDisp = surfaceNormal * snellDmag;\n"
    "        if (isRoleSlid && snellSLip > 0.6 && pressAmt > 0.001) {\n"
    "          menAA = 0.35 * smoothstep(0.6, 2.0, snellSLip) * pressAmt * droplet;\n"
    "        }\n"
    "        disp = lerp(disp, dropDisp, droplet);\n"
    "      } else {\n"
    "        float bevelX = (bevel > 0.001) ? (1.0 - saturate(inward / bevel)) : 0.0;\n"
    "        float2 paraxialDisp = -surfaceNormal * (bevelX * bevelX * 3.6 * pressAmt);\n"
    "        float2 dropDisp = lerp(paraxialDisp, surfaceNormal * 0.85, dropHairline);\n"
    "        float dLen = length(dropDisp);\n"
    "        if (dLen > halfMinor) dropDisp *= (halfMinor / dLen);\n"
    "        disp = lerp(disp, dropDisp, droplet);\n"
    "      }\n"
    "    }\n"
    "    float3 refractColor;\n"
    "    if (isModernDrop) {\n"
    "      // Lifted tab-bar lens (role 4, chroma > 0.04), fitted directly to real iOS 27.0 _UILiquidLensView 3x captures:\n"
    "      // - Backdrop pass uses pure isotropic zero-at-boundary strictly-monotonic bell magBell (0 at rimD=0 -> +5.3pt\n"
    "      //   peak at rimD=7.8pt -> 0 at rimD=17.5pt; max slope < 1.0): guarantees C0 zero-gap upward/downward tab-bar\n"
    "      //   border junction and exact 0.000pt flat crystal interior (rimD >= 17.5pt). Active icons sit above in their\n"
    "      //   own content_lens (kind == 8) pass for pure outward contour magnification.\n"
    "      // - Refined subtle chromatic dispersion: silky pastel prism on top/bottom lips, whisper-light on curved sides.\n"
    "      float rimS = isRoleTab ? clamp((abs(I.pd.z) - 0.04) / 0.12, 0.0, 1.0) * droplet : 0.0;\n"
    "      tabRimS = rimS;\n"
    "      float rimW = (rimS > 0.0 && pressAmt > 0.001 && d < 0.25) ? 1.0 - smoothstep(-0.25, 0.25, d) : 0.0;\n"
    "      if (rimW > 0.0) {\n"
    "        float rimHs = halfMinor / 36.6;\n"
    "        float rimD = inward / max(rimHs, 0.001);\n"
    "#if MB_SINGLE_LIQUID\n"
    "        float2 rimLo = I.rect.xy;\n"
    "        float2 rimHi = I.rect.xy + I.rect.zw;\n"
    "#else\n"
    "        float2 rimLo = (k <= 0.0) ? I.rect.xy : ggb.xy;\n"
    "        float2 rimHi = (k <= 0.0) ? (I.rect.xy + I.rect.zw) : ggb.zw;\n"
    "#endif\n"
    "        float2 rimOut = p - (rimLo + rimHi) * 0.5;\n"
    "        float rimOutL = length(rimOut);\n"
    "        float2 rimNv = rimOutL > 0.001 ? normalize(lerp(surfaceNormal, rimOut / rimOutL, 0.3)) : surfaceNormal;\n"
    "        float2 rimT = float2(rimNv.y, -rimNv.x);\n"
    "        float uRim = clamp(rimD / 17.5, 0.0, 1.0);\n"
    "        float magBell = (uRim > 0.0 && uRim < 1.0) ? (39.0 * pow(uRim, 1.30) * pow(1.0 - uRim, 1.60)) : 0.0;\n"
    "        float2 rimDisp = rimNv * (magBell * rimHs * pressAmt);\n"
    "        float rimM = clamp(0.115 * rimD - 0.08, 0.0, 1.0);\n"
    "        float2 rimQ0 = p + rimDisp;\n"
    "        float3 rimMid = backdrop(lerp(sampleBase + disp, rimQ0, rimS));\n"
    "        refractColor = rimMid;\n"
    "        if (rimM < 1.0) {\n"
    "          float sideScale = 0.20 + 0.80 * rimNv.y * rimNv.y;\n"
    "          float wR0 = 0.085; float wG0 = 0.380; float wB0 = 0.085;\n"
    "          float3 rimAcc = rimMid * float3(wR0, wG0, wB0);\n"
    "          float sumR = wR0; float sumG = wG0; float sumB = wB0;\n"
    "          for (int rk = 1; rk <= 6; rk++) {\n"
    "            float u = float(rk) / 6.0;\n"
    "            float wO = 0.05 + 0.36 * u;\n"
    "            float wG = max(0.0, 0.24 * (1.0 - u / 0.72));\n"
    "            float tOff = u * 4.9 * sideScale * rimHs * pressAmt;\n"
    "            float nOff = u * 0.42 * sideScale * rimHs * pressAmt;\n"
    "            float2 qA = p + rimDisp + rimNv * nOff + rimT * tOff;\n"
    "            float2 qB = p + rimDisp - rimNv * nOff - rimT * tOff;\n"
    "            float3 cA = backdrop(lerp(sampleBase + disp, qA, rimS));\n"
    "            float3 cB = backdrop(lerp(sampleBase + disp, qB, rimS));\n"
    "            rimAcc += float3(cA.r * wO, (cA.g + cB.g) * wG, cB.b * wO);\n"
    "            sumR += wO; sumG += 2.0 * wG; sumB += wO;\n"
    "          }\n"
    "          rimAcc /= float3(sumR, sumG, sumB);\n"
    "          refractColor = lerp(rimAcc, rimMid, rimM);\n"
    "        }\n"
    "        if (rimW < 1.0) refractColor = lerp(backdrop(sampleBase + disp), refractColor, rimW);\n"
    "      } else if (abs(I.pd.z) > 0.001 && snellSLip > (isRoleLoupe ? 0.05 : 0.15) && pressAmt > 0.001) {\n"
    "        float iorR = isRoleLoupe ? 1.38 : 1.47;\n"
    "        float iorB = isRoleLoupe ? 1.70 : 1.58;\n"
    "        float dispR = mb_droplet_snell(inward, rawAmount, halfMinor, dropRole, iorR).x * shortening;\n"
    "        float dispB = mb_droplet_snell(inward, rawAmount, halfMinor, dropRole, iorB).x * shortening;\n"
    "        float caW = (isRoleLoupe ? smoothstep(0.05, 0.40, snellSLip) : smoothstep(0.15, 1.20, snellSLip)) * clamp(abs(I.pd.z) / 0.04, 0.0, 1.0) * droplet;\n"
    "        float dR = clamp(lerp(snellDmag, dispR, caW), -halfMinor, halfMinor);\n"
    "        float dB = clamp(lerp(snellDmag, dispB, caW), -halfMinor, halfMinor);\n"
    "        float2 dispR2 = lerp(disp, surfaceNormal * dR, droplet);\n"
    "        float2 dispB2 = lerp(disp, surfaceNormal * dB, droplet);\n"
    "        refractColor = float3(\n"
    "          backdrop(sampleBase + dispR2).r,\n"
    "          backdrop(sampleBase + disp).g,\n"
    "          backdrop(sampleBase + dispB2).b\n"
    "        );\n"
    "      } else {\n"
    "        refractColor = backdrop(sampleBase + disp);\n"
    "      }\n"
    "    } else if (inward >= bevel || abs(I.pd.z) * (1.0 - regMix) * amount * scale <= 0.25) {\n"
    "      refractColor = backdrop(sampleBase + disp);\n"
    "    } else {\n"
    "      float ds = I.pd.z * 0.5 * (1.0 - regMix);\n"
    "      refractColor = float3(\n"
    "        backdrop(sampleBase + disp * (1.0 + ds)).r,\n"
    "        backdrop(sampleBase + disp).g,\n"
    "        backdrop(sampleBase + disp * (1.0 - ds)).b\n"
    "      );\n"
    "    }\n"
    "    if (menAA > 0.01) {\n"
    "      float aaOff = isModernDrop ? 0.25 : 0.35;\n"
    "      float2 nOff = surfaceNormal * aaOff;\n"
    "      float2 tOff = float2(-surfaceNormal.y, surfaceNormal.x) * aaOff;\n"
    "      float2 mc = sampleBase + disp;\n"
    "      float3 menAvg = (backdrop(mc + nOff + tOff) + backdrop(mc + nOff - tOff)\n"
    "                     + backdrop(mc - nOff + tOff) + backdrop(mc - nOff - tOff)) * 0.25;\n"
    "      refractColor = lerp(refractColor, menAvg, menAA);\n"
    "    }\n"
    "#else\n"
    "    float3 refractColor;\n"
    "    if (inward >= bevel || abs(I.pd.z) * (1.0 - regMix) * amount * scale <= 0.25) {\n"
    "      refractColor = backdrop(sampleBase + disp);\n"
    "    } else {\n"
    "      float ds = I.pd.z * 0.5 * (1.0 - regMix);\n"
    "      refractColor = float3(\n"
    "        backdrop(sampleBase + disp * (1.0 + ds)).r,\n"
    "        backdrop(sampleBase + disp).g,\n"
    "        backdrop(sampleBase + disp * (1.0 - ds)).b\n"
    "      );\n"
    "    }\n"
    "#endif\n"
    "    float bgA = (gmisc.y > 0.5) ? saturate(backdrop4(sampleBase + disp).a) : 1.0;\n"
    "    float3 emission;\n"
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
    "#if MB_HAS_CLEAR_LIQUID\n"
    "#if MB_HAS_REG_LIQUID\n"
    "    if (is_clear) {\n"
    "#else\n"
    "    {\n"
    "#endif\n"
    "      // iOS 27 clear liquid glass: col.a == 0.0 keeps crystal-clear zero-veil optical lens\n"
    "      // (lifted tab-bar / toggle / slider thumb & loupe), while Glass::clear() (col.a ~ 0.102)\n"
    "      // matches iOS 27.0 (+32/255 emission, 0.95 transmittance, 1.10 chroma, channel clamp).\n"
    "      emission = float3(1.0, 1.0, 1.0) * (0.1255 * clearVeil);\n"
    "      transmittance = lerp(1.0, 0.95, clearVeil);\n"
    "      lift = 0.0;\n"
    "      chromaGain = lerp(1.08, 1.06, clearVeil);\n"
    "      contourStr = 0.0;\n"
    "      contourDirAmt = lerp(0.32, 0.77, clearVeil);\n"
    "      bevelShadowStr = 0.0;\n"
    "      glintLum = lerp(1.85, 1.35, clearVeil);\n"
    "      glintFaceGain = lerp(0.14, 0.25, clearVeil);\n"
    "      glintVib = lerp(2.4, 1.5, clearVeil);\n"
    "    }\n"
    "#endif\n"
    "#if MB_HAS_REG_LIQUID\n"
    "#if MB_HAS_CLEAR_LIQUID\n"
    "    else {\n"
    "#else\n"
    "    {\n"
    "#endif\n"
    "      [branch] if (is_adaptive) {\n"
    "        bool is_inverting = (I.prm.z < 0.0);\n"
    "        float val = I.pd.x;\n"
    "        bool ad_slotted = (I.prm.y > 6.1);\n"
    "        if (gmisc.y > 0.5) val *= bgA;\n"
    "        float baseDens = lerp(0.404, col.a, smoothstep(0.405, 0.46, col.a));\n"
    "        if (is_dark) {\n"
    "          float extra = saturate((baseDens - 0.404) / (1.0 - 0.404));\n"
    "          float denseT = val * solidFade;\n"
    "          fogT = denseT * 0.65;\n"
    "          brightTSaved = 0.0;\n"
    "          regExtra = extra;\n"
    "          float darkPow = pow(extra, 1.00);\n"
    "          float darkCPow = pow(extra, 1.05);\n"
    "          float darkBump = 3.5 * smoothstep(0.0, 0.16, extra) * (1.0 - smoothstep(0.22, 0.38, extra));\n"
    "          float emBase = (34.0 + darkBump) / 255.0;\n"
    "          float3 darkEm = lerp(float3(emBase, emBase, emBase), col.rgb, pow(extra, 1.5));\n"
    "          float darkTrans = lerp(0.59, 0.0, darkPow);\n"
    "          float darkLift = lerp(0.55, 0.0, extra);\n"
    "          float darkChroma = lerp(1.05, 0.0, darkCPow);\n"
    "          emission = darkEm;\n"
    "          transmittance = lerp(darkTrans, min(darkTrans, 0.24), denseT);\n"
    "          lift = lerp(darkLift, 0.10, denseT);\n"
    "          chromaGain = lerp(darkChroma, 0.55, denseT);\n"
    "          darkAdGlareW = (1.0 - extra);\n"
    "          contourStr = 0.88; contourDirAmt = 1.0; bevelShadowStr = 0.036;\n"
    "          glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;\n"
    "        } else if (is_inverting && ad_slotted) {\n"
    "          float darkMix = val * solidFade;\n"
    "          fogT = 0.0;\n"
    "          darkMixSaved = darkMix;\n"
    "          float extra = saturate((baseDens - 0.404) / (1.0 - 0.404));\n"
    "          float lightPow = pow(extra, 1.35);\n"
    "          float lightBaseDens = lerp(0.525, 1.0, lightPow);\n"
    "          float darkDens = baseDens;\n"
    "          float darkExtra = saturate((darkDens - 0.404) / (1.0 - 0.404));\n"
    "          regExtra = lerp(extra, darkExtra, darkMix);\n"
    "          float darkPow = pow(darkExtra, 1.00);\n"
    "          float darkCPow = pow(darkExtra, 1.05);\n"
    "          float darkBump = 3.5 * smoothstep(0.0, 0.16, darkExtra) * (1.0 - smoothstep(0.22, 0.38, darkExtra));\n"
    "          float darkEmBase = (34.0 + darkBump) / 255.0;\n"
    "          float3 lightEm = lerp(float3(253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0), col.rgb, extra) * lightBaseDens;\n"
    "          float3 darkEm = lerp(float3(darkEmBase, darkEmBase, darkEmBase), float3(32.0 / 255.0, 32.0 / 255.0, 32.0 / 255.0), pow(darkExtra, 1.5));\n"
    "          float lightLift = lerp(0.04, 0.14, smoothstep(0.0, 0.16, extra)) * (1.0 - smoothstep(0.40, 0.95, extra));\n"
    "          emission = lerp(lightEm, darkEm, darkMix);\n"
    "          transmittance = lerp(1.0 - lightBaseDens, lerp(0.59, 0.0, darkPow), darkMix);\n"
    "          lift = lerp(lightLift, lerp(0.55, 0.0, darkExtra), darkMix);\n"
    "          chromaGain = lerp(lerp(1.00, 0.0, lightPow), lerp(1.05, 0.0, darkCPow), darkMix);\n"
    "          contourStr = lerp(0.43, 0.88, darkMix);\n"
    "          contourDirAmt = lerp(0.77, 1.0, darkMix);\n"
    "          bevelShadowStr = 0.036;\n"
    "          glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;\n"
    "        } else {\n"
    "          float denseT = val * solidFade;\n"
    "          fogT = denseT * 0.60;\n"
    "          darkMixSaved = 0.0;\n"
    "          float extra = saturate((baseDens - 0.404) / (1.0 - 0.404));\n"
    "          regExtra = extra;\n"
    "          float lightPow = pow(extra, 1.35);\n"
    "          float lightBaseDens = lerp(0.525, 1.0, lightPow);\n"
    "          float lightDens = lerp(lightBaseDens, max(lightBaseDens, 0.74), denseT);\n"
    "          float lightLift = lerp(0.04, 0.14, smoothstep(0.0, 0.16, extra)) * (1.0 - smoothstep(0.40, 0.95, extra));\n"
    "          emission = lerp(float3(253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0), col.rgb, extra) * lightDens;\n"
    "          transmittance = 1.0 - lightDens;\n"
    "          lift = lightLift * (1.0 - 0.5 * denseT);\n"
    "          chromaGain = lerp(lerp(1.00, 0.0, lightPow), 0.55, denseT);\n"
    "          contourStr = 0.43;\n"
    "          contourDirAmt = 0.77;\n"
    "          bevelShadowStr = 0.036;\n"
    "          glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;\n"
    "        }\n"
    "      } else if (is_dark) {\n"
    "        float darkDens = lerp(0.404, col.a, smoothstep(0.405, 0.46, col.a));\n"
    "        float extra = saturate((darkDens - 0.404) / (1.0 - 0.404));\n"
    "        regExtra = extra;\n"
    "        float darkPow = pow(extra, 1.00);\n"
    "        float darkCPow = pow(extra, 1.05);\n"
    "        float darkBump = 3.5 * smoothstep(0.0, 0.16, extra) * (1.0 - smoothstep(0.22, 0.38, extra));\n"
    "        float emBase = (34.0 + darkBump) / 255.0;\n"
    "        emission = lerp(float3(emBase, emBase, emBase), col.rgb, pow(extra, 1.5));\n"
    "        transmittance = lerp(0.59, 0.0, darkPow);\n"
    "        lift = lerp(0.55, 0.0, extra);\n"
    "        chromaGain = lerp(1.05, 0.0, darkCPow);\n"
    "        contourStr = 0.88; contourDirAmt = 1.0; bevelShadowStr = 0.036;\n"
    "        glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;\n"
    "      } else {\n"
    "        float baseDens = lerp(0.404, col.a, smoothstep(0.405, 0.46, col.a));\n"
    "        float extra = saturate((baseDens - 0.404) / (1.0 - 0.404));\n"
    "        regExtra = extra;\n"
    "        float lightPow = pow(extra, 1.35);\n"
    "        float lightDens = lerp(0.525, 1.0, lightPow);\n"
    "        emission = lerp(float3(253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0), col.rgb, extra) * lightDens;\n"
    "        transmittance = 1.0 - lightDens;\n"
    "        lift = lerp(0.04, 0.14, smoothstep(0.0, 0.16, extra)) * (1.0 - smoothstep(0.40, 0.95, extra));\n"
    "        chromaGain = lerp(1.00, 0.0, lightPow);\n"
    "        contourStr = 0.43; contourDirAmt = 0.77; bevelShadowStr = 0.036;\n"
    "        glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;\n"
    "      }\n"
    "    }\n"
    "    [branch] if (regMix > 0.001 && fogT > 0.001) {\n"
    "      float2 fc = sampleBase + disp;\n"
    "      float rD = lerp(3.2, 4.2, fogT);\n"
    "      float3 s1 = backdrop(fc + float2( rD,  rD));\n"
    "      float3 s2 = backdrop(fc + float2(-rD,  rD));\n"
    "      float3 s3 = backdrop(fc + float2( rD, -rD));\n"
    "      float3 s4 = backdrop(fc + float2(-rD, -rD));\n"
    "      float3 lowC = (refractColor * 2.0 + s1 + s2 + s3 + s4) * (1.0 / 6.0);\n"
    "      float interior = (bevel > 0.001) ? smoothstep(0.30 * bevel, 0.85 * bevel, inward) : 1.0;\n"
    "      float dampW = interior * (fogT * 0.72) * regMix;\n"
    "      refractColor = lerp(refractColor, lowC, dampW);\n"
    "    }\n"
    "    if (regMix > 0.0 && regMix < 1.0) {\n"
    "      emission = lerp(float3(0.1255, 0.1255, 0.1255), emission, regMix);\n"
    "      transmittance = lerp(0.95, transmittance, regMix);\n"
    "      lift = lerp(0.0, lift, regMix);\n"
    "      chromaGain = lerp(1.06, chromaGain, regMix);\n"
    "      contourStr = lerp(0.0, contourStr, regMix);\n"
    "      contourDirAmt = lerp(0.77, contourDirAmt, regMix);\n"
    "      bevelShadowStr = lerp(0.0, bevelShadowStr, regMix);\n"
    "      glintLum = lerp(1.35, glintLum, regMix);\n"
    "      glintFaceGain = lerp(0.25, glintFaceGain, regMix);\n"
    "      glintVib = lerp(1.5, glintVib, regMix);\n"
    "    }\n"
    "    float3 rawRefractColor = refractColor;\n"
    "    float3 extRimEnv = refractColor;\n"
    "    float extRimValid = 0.0;\n"
    "    float extBlurT = 0.0;\n"
    "    float extDensFade = 1.0 - smoothstep(0.35, 0.85, regExtra);\n"
    "    float extRadLen = length(extSpineVec);\n"
    "    float2 extRadDir = extRadLen > 0.001 ? extSpineVec / extRadLen : float2(0.0, 1.0);\n"
    "    [branch] if (regMix > 0.001 && solidFade > 0.001 && extDensFade > 0.001 && colChroma < 0.16 && inward < 76.0) {\n"
    "      float extBlur = max(I.prm.w, 0.0);\n"
    "      float extRefrSigned = min(I.pd.y, I.pd.y * (1.0 + abs(I.pd.z)));\n"
    "      float extRefrGate = smoothstep(-1.0, 0.0, I.pd.y);\n"
    "      float extMaxReach = max(3.0 * extBlur + extRefrSigned - 2.0, 0.0) * extRefrGate;\n"
    "      [branch] if (extMaxReach > 1.0) {\n"
    "        extBlurT = smoothstep(2.0, 10.0, extBlur);\n"
    "        float extBaseValid = smoothstep(1.0, 4.0, extMaxReach) * extDensFade * extRefrGate;\n"
    "        float extTintGate = 1.0 - smoothstep(0.08, 0.16, colChroma);\n"
    "        float diffTail = exp(-max(inward - 2.0, 0.0) / 30.0) * (1.0 - smoothstep(52.0, 76.0, inward));\n"
    "        float radCenterGate = smoothstep(0.18, 0.55, extRadLen / max(halfMinor, 1.0));\n"
    "        float wideGate = smoothstep(4.0, 10.0, extBlur) * smoothstep(24.0, 48.0, halfMinor) * diffTail * radCenterGate;\n"
    "        [branch] if (wideGate > 0.001) {\n"
    "          float2 rDir = extRadDir;\n"
    "          float2 tDir = float2(-rDir.y, rDir.x);\n"
    "          float dOutNear = inward + min(lerp(10.0, 22.0, extBlurT), extMaxReach * 0.60);\n"
    "          float dOutFar  = inward + min(lerp(18.0, 40.0, extBlurT), extMaxReach * 0.88);\n"
    "          float spread   = min(14.0 + 0.36 * inward, extMaxReach * 0.45);\n"
    "          float dBack    = min(lerp(10.0, 22.0, extBlurT), extMaxReach * 0.45);\n"
    "          float3 wNear = backdrop(p + rDir * dOutNear);\n"
    "          float3 wFarL = backdrop(p + rDir * dOutFar - tDir * spread);\n"
    "          float3 wFarR = backdrop(p + rDir * dOutFar + tDir * spread);\n"
    "          float3 wBack = backdrop(p - rDir * dBack);\n"
    "          float3 wideAmb = wNear * 0.24 + (wFarL + wFarR) * 0.32 + wBack * 0.12;\n"
    "          float ambDelta = smoothstep(0.008, 0.052, length(wideAmb - refractColor));\n"
    "          float ambY = luma(wideAmb);\n"
    "          float3 ambCh = wideAmb - ambY.xxx;\n"
    "          float ambChLen = length(ambCh);\n"
    "          float refY = luma(refractColor);\n"
    "          float refChLen = length(refractColor - refY.xxx);\n"
    "          float neutralRefGate = 1.0 - smoothstep(0.06, 0.16, refChLen);\n"
    "          float regDarkAmb = is_dark ? (1.0 - brightTSaved) : darkMixSaved;\n"
    "          float lightHeadroom = min(refY + 0.036 * diffTail * smoothstep(0.01, 0.08, ambChLen) * neutralRefGate, lerp(0.995, 0.945, smoothstep(0.015, 0.08, ambChLen)));\n"
    "          float lightAmbY = clamp(lightHeadroom, 0.0, 0.995);\n"
    "          float3 lightAmbD = ambCh * lerp(1.00, 1.48, diffTail * neutralRefGate);\n"
    "          float sLA = 1.0;\n"
    "          if (lightAmbD.r > 0.0001) sLA = min(sLA, (1.0 - lightAmbY) / lightAmbD.r); else if (lightAmbD.r < -0.0001) sLA = min(sLA, lightAmbY / (-lightAmbD.r));\n"
    "          if (lightAmbD.g > 0.0001) sLA = min(sLA, (1.0 - lightAmbY) / lightAmbD.g); else if (lightAmbD.g < -0.0001) sLA = min(sLA, lightAmbY / (-lightAmbD.g));\n"
    "          if (lightAmbD.b > 0.0001) sLA = min(sLA, (1.0 - lightAmbY) / lightAmbD.b); else if (lightAmbD.b < -0.0001) sLA = min(sLA, lightAmbY / (-lightAmbD.b));\n"
    "          float3 lightAmbTarget = saturate(lightAmbY.xxx + lightAmbD * saturate(sLA));\n"
    "          float darkAmbY = clamp(lerp(refY, ambY, 0.65) + 0.024 * diffTail * smoothstep(0.01, 0.08, ambChLen), 0.0, 0.995);\n"
    "          float3 darkAmbD = ambCh * lerp(0.90, 1.12, diffTail);\n"
    "          float sDA = 1.0;\n"
    "          if (darkAmbD.r > 0.0001) sDA = min(sDA, (1.0 - darkAmbY) / darkAmbD.r); else if (darkAmbD.r < -0.0001) sDA = min(sDA, darkAmbY / (-darkAmbD.r));\n"
    "          if (darkAmbD.g > 0.0001) sDA = min(sDA, (1.0 - darkAmbY) / darkAmbD.g); else if (darkAmbD.g < -0.0001) sDA = min(sDA, darkAmbY / (-darkAmbD.g));\n"
    "          if (darkAmbD.b > 0.0001) sDA = min(sDA, (1.0 - darkAmbY) / darkAmbD.b); else if (darkAmbD.b < -0.0001) sDA = min(sDA, darkAmbY / (-darkAmbD.b));\n"
    "          float3 darkAmbTarget = saturate(darkAmbY.xxx + darkAmbD * saturate(sDA));\n"
    "          float3 ambTarget = lerp(lightAmbTarget, darkAmbTarget, regDarkAmb);\n"
    "          float ambStr = lerp(0.48, 0.30, regDarkAmb) * neutralRefGate;\n"
    "          float ambW = ambStr * wideGate * extBaseValid * extTintGate * solidFade * regMix * ambDelta * bgA;\n"
    "          refractColor = lerp(refractColor, ambTarget, ambW);\n"
    "        }\n"
    "        [branch] if (need_grad && inward < 1.3) {\n"
    "          float2 rimDirRaw = lerp(surfaceNormal, extRadDir, 0.36 * extBlurT);\n"
    "          float rimDirLen = length(rimDirRaw);\n"
    "          float2 rimDir = rimDirLen > 0.001 ? rimDirRaw / rimDirLen : surfaceNormal;\n"
    "          float2 pEdge = p + surfaceNormal * inward;\n"
    "          float dRimNear = min(lerp(6.5, 18.0, extBlurT), extMaxReach);\n"
    "          float dRimFar  = min(lerp(10.0, 38.0, extBlurT), extMaxReach);\n"
    "          float3 rNear = backdrop(pEdge + rimDir * dRimNear);\n"
    "          float3 rFar  = backdrop(pEdge + rimDir * dRimFar);\n"
    "          extRimEnv = lerp(rNear, rFar, lerp(0.42, 0.72, extBlurT));\n"
    "          extRimValid = extBaseValid * shortening * bgA;\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "    float tintDarkEnv = (1.0 - smoothstep(0.18, 0.55, luma(refractColor))) * bgA;\n"
    "    float regDarkContour = tintDarkEnv * max(is_dark ? 1.0 : darkMixSaved, smoothstep(0.08, 0.16, colChroma));\n"
    "    float regExtContour = lerp(0.34, 0.85, regDarkContour) * solidFade;\n"
    "    contourStr = lerp(contourStr, regExtContour, regMix);\n"
    "#endif\n"
    "    float Y = luma(refractColor);\n"
    "    float transLum = saturate(Y * (1.0 + lift * (1.0 - Y)));\n"
    "    float Lt = saturate(transLum * transmittance);\n"
    "    float darkKneeW = 0.0;\n"
    "    float baseLum = Lt;\n"
    "    float kneeScale = 1.0;\n"
    "#if MB_HAS_REG_LIQUID\n"
    "    float regDarkOpt = is_dark ? 1.0 : darkMixSaved;\n"
    "    // Symmetric monotonic p=4 gentle-knee for non-adaptive Regular overlays (extra > 0.09, e.g. 0x80 Menu/Alert, 0xCC Sheet/Drawer):\n"
    "    // - Dark overlays (regDarkOpt=1): caps Lt at Lcap=0.295*(1-regExtra) (0x80 Lcap=0.247 -> pure white ~99/255, gray97 ~89/255 vs native 86) while softer chroma knee preserves vivid iOS 27.0 color bleed.\n"
    "    // - Light overlays (regDarkOpt=0): floors darkness D=max(transmittance-Lt,0) at Dcap=0.205 -> pure black ~202/255 with continuous grayscale translucency.\n"
    "    // Branchless C1 blend: strictly monotonic in Y and col.a, zero change to 0x67 controls (at frost=0, normal contrast) or adaptive glass.\n"
    "    float overlayKnee = smoothstep(0.09, 0.16, regExtra) * regMix * (is_adaptive ? 0.0 : 1.0);\n"
    "    darkKneeW = overlayKnee * regDarkOpt;\n"
    "    [branch] if (overlayKnee > 0.0) {\n"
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
    "#endif\n"
    "    float3 chromaVec = (refractColor - Y.xxx) * (chromaGain * abs(I.prm.z) * kneeScale);\n"
    "#if MB_HAS_REG_LIQUID\n"
    "    if (darkAdGlareW > 0.001) {\n"
    "      if (baseLum > 0.18) {\n"
    "        float over = baseLum - 0.18;\n"
    "        float capped = 0.18 + 0.115 * (over / (over + 0.115));\n"
    "        float newLum = lerp(baseLum, capped, darkAdGlareW);\n"
    "        chromaVec *= (newLum / max(baseLum, 0.0001));\n"
    "        baseLum = newLum;\n"
    "      }\n"
    "      float3 testRaw = emission + baseLum.xxx + chromaVec;\n"
    "      float peak = max(testRaw.r, max(testRaw.g, testRaw.b));\n"
    "      if (peak > 0.44) {\n"
    "        float lum0 = luma(emission) + baseLum;\n"
    "        float s = saturate((0.44 - lum0) / max(peak - lum0, 0.0001));\n"
    "        chromaVec *= lerp(1.0, s, darkAdGlareW);\n"
    "      }\n"
    "    }\n"
    "#endif\n"
    "    float3 transmittedColor = baseLum.xxx + chromaVec;\n"
    "    float3 rawBase = emission + transmittedColor;\n"
    "    // Exact Wave 3 legacy mapping for zero-veil lenses (col.a == 0); channel-clamped saturation for Clear glass\n"
    "    float maxC = max(rawBase.r, max(rawBase.g, rawBase.b));\n"
    "    float3 legacyBase = rawBase;\n"
    "    if (maxC > 1.0) {\n"
    "      float lumL = clamp(luma(emission) + baseLum, 0.0, 0.999);\n"
    "      float sL = saturate((1.0 - lumL) / max(maxC - lumL, 0.0001));\n"
    "      legacyBase = lumL.xxx + (rawBase - lumL.xxx) * sL;\n"
    "    }\n"
    "    legacyBase = saturate(legacyBase);\n"
    "    float clearClampW = smoothstep(0.005, 0.102, col.a);\n"
    "    float3 baseColor = lerp(legacyBase, saturate(rawBase), clearClampW);\n"
    "#if MB_HAS_REG_LIQUID\n"
    "    if (regMix > 0.001 && (maxC > 1.0 || min(rawBase.r, min(rawBase.g, rawBase.b)) < 0.0)) {\n"
    "      float lumR = clamp(luma(emission) + baseLum, 0.001, 0.999);\n"
    "      float3 dC = rawBase - lumR.xxx;\n"
    "      float s = 1.0;\n"
    "      if (dC.r > 0.0001) s = min(s, (1.0 - lumR) / dC.r);\n"
    "      else if (dC.r < -0.0001) s = min(s, lumR / (-dC.r));\n"
    "      if (dC.g > 0.0001) s = min(s, (1.0 - lumR) / dC.g);\n"
    "      else if (dC.g < -0.0001) s = min(s, lumR / (-dC.g));\n"
    "      if (dC.b > 0.0001) s = min(s, (1.0 - lumR) / dC.b);\n"
    "      else if (dC.b < -0.0001) s = min(s, lumR / (-dC.b));\n"
    "      float3 regProjected = saturate(lumR.xxx + dC * saturate(s));\n"
    "      float projMix = lerp(0.25, lerp(0.08, 0.35, regDarkOpt), smoothstep(0.08, 0.16, regExtra));\n"
    "      float3 regMapped = lerp(saturate(rawBase), regProjected, projMix);\n"
    "      baseColor = lerp(baseColor, regMapped, regMix);\n"
    "    }\n"
    "#endif\n"
    "    float holeTrans = is_dark ? min(transmittance, lerp(0.295, 0.247, darkKneeW)) : transmittance;\n"
    "    float ga = (gmisc.y > 0.5) ? (1.0 - (1.0 - bgA) * saturate(holeTrans)) : 1.0;\n"
    "    // Honor explicit chromatic tints (non-neutral) if a caller requests colored liquid glass\n"
    "#if MB_HAS_TAIL\n"
    "    bool isTailBubble = (k < -0.5);\n"
    "#else\n"
    "    bool isTailBubble = false;\n"
    "#endif\n"
    "    float prominentT = smoothstep(0.81, 0.85, col.a);\n"
    "    if (colChroma > 0.08 && col.a > 0.001) {\n"
    "      float tintW = col.a <= 0.40\n"
    "        ? col.a * 1.15\n"
    "        : lerp(0.46, 0.98, smoothstep(0.40, 0.58, col.a));\n"
    "      float3 prominentBase = lerp(baseColor, col.rgb, tintW);\n"
    "      float prominentGa = lerp(ga, 1.0, tintW);\n"
    "#if MB_HAS_TAIL\n"
    "      if (isTailBubble && prominentT < 0.999) {\n"
    "        float tClear = 1.0 - smoothstep(0.54, 0.60, col.a);\n"
    "        float3 refChroma = refractColor - Y.xxx;\n"
    "        float3 clearGlass = saturate(col.rgb * (0.635 + 0.375 * saturate(Y)) + refChroma * 0.24);\n"
    "        float regTintW = (col.a <= 0.65)\n"
    "          ? clamp(col.a * (0.67 / 0.65), 0.0, 0.67)\n"
    "          : lerp(0.67, 0.99, saturate((col.a - 0.65) / 0.15));\n"
    "        float3 darkFrost = float3(34.0 / 255.0, 34.0 / 255.0, 34.0 / 255.0) + refractColor * 0.59;\n"
    "        float3 lightFrost = float3(253.0 / 255.0, 253.0 / 255.0, 253.0 / 255.0) * 0.525 + refractColor * 0.475;\n"
    "        float3 frostedBase = lerp(darkFrost, lightFrost, smoothstep(0.20, 0.65, Y));\n"
    "        float3 regGlass = saturate(lerp(frostedBase, col.rgb, regTintW) + refChroma * lerp(0.14, 0.06, saturate((col.a - 0.65) / 0.15)));\n"
    "        float3 glassColor = lerp(regGlass, clearGlass, tClear);\n"
    "        float glassGa = lerp(ga, 1.0, saturate(lerp(regTintW, col.a * 1.40, tClear)));\n"
    "        baseColor = lerp(glassColor, prominentBase, prominentT);\n"
    "        ga = lerp(glassGa, prominentGa, prominentT);\n"
    "      } else {\n"
    "        baseColor = prominentBase;\n"
    "        ga = prominentGa;\n"
    "      }\n"
    "#else\n"
    "      baseColor = prominentBase;\n"
    "      ga = prominentGa;\n"
    "#endif\n"
    "    }\n"
    "    float spot = 0.0;\n"
    "    if (spot_raw > 0.5) {\n"
    "      float q = spot_raw - 1.0;\n"
    "      float qx = floor(q * 0.000244140625);\n"
    "      float qy = q - qx * 4096.0;\n"
    "      float2 gp = I.rect.xy + float2(qx * 0.5 - 256.0, qy * 0.5 - 256.0);\n"
    "      float gr = max(min(I.rect.z, I.rect.w) * 1.5, 64.0);\n"
    "      spot = 1.0 - smoothstep(gr * 0.1, gr, length(p - gp));\n"
    "      float spotAmt = ((isTailBubble && colChroma > 0.08 && prominentT < 0.999) ? 0.16 : 0.08) * spot;\n"
    "      baseColor = saturate(baseColor + spotAmt.xxx);\n"
    "    }\n"
    "    float2 rn = float2(0.0, 0.0);\n"
    "    float tangency = 0.0;\n"
    "    [branch] if (need_grad) {\n"
    "      float2 la = gmisc.zw;\n"
    "      rn = float2(\n"
    "        surfaceNormal.x * la.x + surfaceNormal.y * la.y,\n"
    "        -surfaceNormal.x * la.y + surfaceNormal.y * la.x\n"
    "      );\n"
    "      tangency = abs(rn.x);\n"
    "    }\n"
    "    float3 result = baseColor;\n"
    "    // (a) Inner bevel shadow (subtracts only transmittedColor; lightFacing = -rn.y)\n"
    "    if (bevelShadowStr >= 0.001 && inward < 23.0) {\n"
    "      float lightFacing = -rn.y;\n"
    "      float shadowShift = 6.0 * lightFacing;\n"
    "      float penumbra = 2.0 * shadowShift;\n"
    "      float bevelLeading = penumbra > 0.001 ? smoothstep(0.0, penumbra, inward) : 1.0;\n"
    "      float bevelFalloff = 1.0 - smoothstep(0.0, 16.0, inward - shadowShift);\n"
    "      float wrappedFacing = smoothstep(0.0, 1.0, lightFacing * 0.5 + 0.5);\n"
    "      float bevelDir = lerp(1.0, wrappedFacing, 0.5);\n"
    "      float bevelShadow = saturate(bevelLeading * bevelFalloff * bevelDir * bevelShadowStr);\n"
    "      result = max(result - transmittedColor * bevelShadow, float3(0.0, 0.0, 0.0));\n"
    "    }\n"
    "    // (b) Glint (clear glass top/bottom specular rim + unified bevel wall for Glass::clear)\n"
    "    float clearVeilC = smoothstep(0.005, 0.102, col.a);\n"
    "    if (I.c2.x > 0.01 && inward < 6.0 && regMix < 0.999) {\n"
    "      float glintProfile = lerp(\n"
    "                         saturate(1.0 - inward / 1.2) + 0.21 * saturate(1.0 - inward / 4.8),\n"
    "                         saturate(1.0 - inward / 1.35) + 0.24 * saturate(1.0 - inward / 5.5),\n"
    "                         clearVeilC);\n"
    "      float dirLobe = pow(max(1.0 - tangency, 0.0), lerp(0.85, 1.35, clearVeilC));\n"
    "      float lobe = lerp(lerp(0.30, 0.08, clearVeilC), 1.0, dirLobe);\n"
    "#if MB_HAS_CLEAR_LIQUID\n"
    "      float tabRimAmt = droplet * (isRoleTab ? clamp((abs(I.pd.z) - 0.04) / 0.12, 0.0, 1.0) : 0.0);\n"
    "      float glintGain = max(0.58 * clearVeilC, 0.44 * tabRimAmt);\n"
    "#else\n"
    "      float glintGain = 0.58 * clearVeilC;\n"
    "#endif\n"
    "      float glint = saturate(I.c2.x * glintGain * lobe * glintProfile + spot * 0.08 * glintProfile) * (1.0 - regMix);\n"
    "      float resLum = luma(result);\n"
    "      float3 glintTarget = glintLum.xxx + result * glintFaceGain + (result - resLum.xxx) * glintVib;\n"
    "      result = saturate(lerp(result, glintTarget, glint));\n"
    "      ga = lerp(ga, 1.0, glint);\n"
    "    }\n"
    "    float clrWallW = clearVeilC * (1.0 - regMix);\n"
    "    if (clrWallW > 0.001 && inward < 4.0) {\n"
    "      float clrAcross = pow(max(1.0 - rn.y * rn.y, 0.0), 1.8);\n"
    "      float clrInvS = 1.0 / max(scale, 1.0);\n"
    "      float clrW0 = lerp(max(0.20, 0.50 * clrInvS), max(0.28, 0.75 * clrInvS), clrAcross);\n"
    "      float clrL  = lerp(0.06, 0.12, clrAcross);\n"
    "      float clrCov = mb_bevel_cov(sd_px, scale, clrW0, clrL);\n"
    "      float clrHair = saturate(clrCov / max(materialAlpha, 0.001)) * clrAcross * clrWallW;\n"
    "      if (clrHair > 0.001) {\n"
    "        float3 clrEnv = backdrop(p + surfaceNormal * 1.2);\n"
    "        float clrBrightGate = smoothstep(0.55, 0.90, luma(clrEnv)) * 0.55;\n"
    "        float3 clrWall = pow(max(clrEnv, float3(1e-6, 1e-6, 1e-6)), float3(1.75, 1.75, 1.75)) * 0.695;\n"
    "        result = lerp(result, clrWall, clrHair * clrBrightGate);\n"
    "      }\n"
    "    }\n"
    "#if MB_HAS_REG_LIQUID\n"
    "    if (regMix > 0.001) {\n"
    "      float regDark = is_dark ? 1.0 : darkMixSaved;\n"
    "      float regDarkRim = regDark * tintDarkEnv;\n"
    "      float tintChroma = smoothstep(0.08, 0.16, colChroma);\n"
    "      if (I.c2.x > 0.01 && inward < 12.0 && solidFade > 0.001) {\n"
    "        float along = -rn.y;\n"
    "        float lit = max(along, 0.0);\n"
    "        float opp = max(-along, 0.0);\n"
    "        float lit2 = lit * lit;\n"
    "        float opp2 = opp * opp;\n"
    "        float diagPos = max(rn.x * rn.y, 0.0) * 2.0;\n"
    "        float diagNeg = max(-rn.x * rn.y, 0.0) * 2.0;\n"
    "        float regLobe = 1.0 * (lit2 * lit2) + lerp(0.96, 0.94, regDark) * (opp2 * opp2) + lerp(0.22, 0.30, regDark) * (diagPos * diagPos) + lerp(0.18, 0.24, regDark) * (diagNeg * diagNeg) + 0.06 * regDark;\n"
    "        float regCore = exp(-max(0.0, inward - 0.15) / 0.55);\n"
    "        float regTailLight = exp(-inward / 2.2);\n"
    "        float regTailDark  = exp(-inward / 3.8);\n"
    "        float regTail = lerp(regTailLight, regTailDark, regDark);\n"
    "        float resY = luma(result);\n"
    "        float regEaseLight = 1.0 / max(1.0 - 0.75 * resY, 0.25);\n"
    "        float regEase = lerp(regEaseLight, pow(max(1.0 - resY, 0.0), 0.25), regDarkRim);\n"
    "        float regRimGain = 1.0 * clamp(I.c2.x / 0.6, 0.0, 1.5);\n"
    "        float regCoreW = lerp(0.21, 0.24, regDark) * (1.0 - tintChroma);\n"
    "        float regTailW = lerp(0.030, 0.055, regDark) * (1.0 - tintChroma);\n"
    "        float lipY = resY;\n"
    "        if (inward < 3.0 && regDarkRim < 0.999 && tintChroma < 0.999) {\n"
    "          float2 tang = float2(-surfaceNormal.y, surfaceNormal.x) * 3.0;\n"
    "          float3 lt1 = backdrop(sampleBase + disp + tang);\n"
    "          float3 lt2 = backdrop(sampleBase + disp - tang);\n"
    "          float avgBgY = (Y + luma(lt1) + luma(lt2)) * (1.0 / 3.0);\n"
    "          lipY = saturate(luma(emission) + saturate(avgBgY * (1.0 + lift * (1.0 - avgBgY)) * transmittance));\n"
    "        }\n"
    "        float brightLip = smoothstep(0.77, 0.92, lipY) * (1.0 - regDarkRim) * (1.0 - tintChroma);\n"
    "        float lipProfile = exp(-max(0.0, inward - 0.70) / 0.55);\n"
    "#if MB_HAS_TAIL\n"
    "        float tailShort = (k < -0.5) ? shortening : 1.0;\n"
    "#else\n"
    "        float tailShort = 1.0;\n"
    "#endif\n"
    "        float regRim = (regRimGain * regLobe * (regEase * (regCoreW * regCore + regTailW * regTail) + 0.72 * brightLip * lipProfile) + spot * 0.10 * regCore) * solidFade * regMix * tailShort;\n"
    "        float regDarkEff = is_dark ? (1.0 - brightTSaved) : darkMixSaved;\n"
    "        float extRimCoreMask = 1.0 - smoothstep(0.55, 0.95, inward);\n"
    "        float3 rimSrc = lerp(refractColor, extRimEnv, extRimValid * extRimCoreMask * (1.0 - tintChroma));\n"
    "        float rimSrcY = luma(rimSrc);\n"
    "        float3 rimSrcChroma = rimSrc - rimSrcY.xxx;\n"
    "        float rimPeak = max(0.0, max(rimSrcChroma.r, max(rimSrcChroma.g, rimSrcChroma.b)));\n"
    "        float extRimW = extRimValid * extRimCoreMask * (1.0 - tintChroma);\n"
    "        float3 rimTarget = saturate((1.0 - rimPeak * 0.25 * extRimW).xxx + rimSrcChroma * lerp(1.0, lerp(1.12, 1.40, regDarkEff), extRimW));\n"
    "        float3 neutralRimRes = lerp(result, rimTarget, saturate(regRim));\n"
    "        float gaRim = lerp(ga, 1.0, saturate(regRim));\n"
    "        if (extRimValid > 0.001 && inward < 1.2 && tintChroma < 0.999) {\n"
    "          float extRimGate = smoothstep(0.0, 0.6, I.c2.x);\n"
    "          float extDiff = smoothstep(0.02, 0.18, length(extRimEnv - rawRefractColor));\n"
    "          float extLip = exp(-inward / 0.28) * (1.0 - smoothstep(0.65, 1.05, inward));\n"
    "          float extDir = lerp(0.62, 1.0, min(abs(rn.y) * 1.15, 1.0));\n"
    "          float extY = luma(extRimEnv);\n"
    "          float3 extCh = extRimEnv - extY.xxx;\n"
    "          float lightLum = clamp(lerp(0.985, extY, lerp(0.24, 0.14, extBlurT)), 0.84, 0.985);\n"
    "          float3 lightD = extCh * lerp(0.95, 0.55, extBlurT);\n"
    "          float sL = 1.0;\n"
    "          if (lightD.r > 0.0001) sL = min(sL, (1.0 - lightLum) / lightD.r); else if (lightD.r < -0.0001) sL = min(sL, lightLum / (-lightD.r));\n"
    "          if (lightD.g > 0.0001) sL = min(sL, (1.0 - lightLum) / lightD.g); else if (lightD.g < -0.0001) sL = min(sL, lightLum / (-lightD.g));\n"
    "          if (lightD.b > 0.0001) sL = min(sL, (1.0 - lightLum) / lightD.b); else if (lightD.b < -0.0001) sL = min(sL, lightLum / (-lightD.b));\n"
    "          float3 extReflLight = saturate(lightLum.xxx + lightD * saturate(sL));\n"
    "          float darkLum = clamp(extY * 1.28 + 0.16, 0.0, 0.90);\n"
    "          float3 darkD = extCh * lerp(2.15, 2.75, extBlurT);\n"
    "          float sD = 1.0;\n"
    "          if (darkD.r > 0.0001) sD = min(sD, (1.0 - darkLum) / darkD.r); else if (darkD.r < -0.0001) sD = min(sD, darkLum / (-darkD.r));\n"
    "          if (darkD.g > 0.0001) sD = min(sD, (1.0 - darkLum) / darkD.g); else if (darkD.g < -0.0001) sD = min(sD, darkLum / (-darkD.g));\n"
    "          if (darkD.b > 0.0001) sD = min(sD, (1.0 - darkLum) / darkD.b); else if (darkD.b < -0.0001) sD = min(sD, darkLum / (-darkD.b));\n"
    "          float3 extReflDark = saturate(darkLum.xxx + darkD * saturate(sD));\n"
    "          float3 extRefl = lerp(extReflLight, extReflDark, regDarkEff);\n"
    "          float extMixW = clamp(lerp(lerp(0.65, 0.52, extBlurT), lerp(0.88, 0.86, extBlurT), regDarkEff) * extRimGate * extDir * extLip * extDiff * extRimValid * solidFade * regMix * (1.0 - tintChroma), 0.0, 0.90);\n"
    "          neutralRimRes = lerp(neutralRimRes, extRefl, extMixW);\n"
    "          gaRim = lerp(gaRim, 1.0, extMixW);\n"
    "        }\n"
    "        if (tintChroma > 0.001) {\n"
    "          float stainedT = isTailBubble ? (1.0 - smoothstep(0.81, 0.85, col.a)) : 0.0;\n"
    "          float lightEnv = smoothstep(0.45, 0.85, Y) * stainedT;\n"
    "          float tintCore = exp(-inward / 0.80);\n"
    "          float tintTail = exp(-inward / 3.2);\n"
    "          float lightRimMask = lerp(1.0, smoothstep(0.38, 0.65, inward) * 0.40, lightEnv);\n"
    "          float tintRimAmt = saturate(regRimGain * regLobe * (0.95 * tintCore + 0.12 * tintTail) * solidFade * regMix * tailShort * lightRimMask);\n"
    "          float3 rLin = pow(max(result, float3(0.0, 0.0, 0.0)), float3(2.2, 2.2, 2.2));\n"
    "          float brightTint = smoothstep(0.40, 0.70, resY);\n"
    "          float tintAdd = lerp(0.007, 0.002, brightTint) * tintRimAmt;\n"
    "          float3 tintLit = pow(saturate(rLin * (1.0 + lerp(1.05, 0.65, brightTint) * tintRimAmt) + tintAdd.xxx), float3(1.0 / 2.2, 1.0 / 2.2, 1.0 / 2.2));\n"
    "          if (stainedT > 0.001) {\n"
    "            float tReg = smoothstep(0.54, 0.62, col.a);\n"
    "            float outerDarkW = (1.0 - smoothstep(0.28, 0.58, inward)) * lightEnv * solidFade * regMix;\n"
    "            tintLit *= lerp(1.0, 0.86, outerDarkW);\n"
    "            float tintPeak = smoothstep(0.38, 0.62, inward) * exp(-max(0.0, inward - 0.65) / 0.55);\n"
    "            float tintEdge = exp(-inward / 0.55);\n"
    "            float rimProfile = lerp(tintEdge, tintPeak, lightEnv);\n"
    "            float rimStrength = lerp(1.0, 0.82, lightEnv);\n"
    "            float rimAmt = clamp(regRimGain * (regLobe * 0.68 + 0.10) * rimProfile * rimStrength * solidFade * regMix * stainedT * tailShort, 0.0, 0.68);\n"
    "            float specAdd = lerp(0.24, 0.12, tReg);\n"
    "            float3 specCol = saturate(col.rgb * lerp(1.65, 1.45, tReg) + specAdd.xxx);\n"
    "            tintLit = lerp(tintLit, specCol, rimAmt);\n"
    "          }\n"
    "          result = lerp(neutralRimRes, tintLit, tintChroma);\n"
    "          ga = lerp(gaRim, lerp(ga, 1.0, tintRimAmt), tintChroma);\n"
    "        } else {\n"
    "          result = neutralRimRes;\n"
    "          ga = gaRim;\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "#endif\n"
    "#if MB_HAS_DROPLET\n"
    "    if (isModernDrop) {\n"
    "      float backdropLuma = saturate(Y);\n"
    "      float brightBg = smoothstep(0.35, 0.75, backdropLuma);\n"
    "      float liftGain = isRoleLoupe ? 0.020 : (isRoleTab ? 0.025 : (isRoleSeg ? 0.014 : 0.098));\n"
    "      float liftAdd = liftGain * pressAmt * (1.0 - backdropLuma);\n"
    "      float3 dropRes = saturate(refractColor + liftAdd.xxx);\n"
    "      float domeScale = clamp(I.rect.w / 38.4, 0.80, 1.35);\n"
    "      float sizeGate = smoothstep(28.0, 36.0, I.rect.w);\n"
    "      float roleVol = isRoleLoupe ? 0.0 : (isRoleSeg ? 0.65 : (isRoleTab ? lerp(0.32, 0.30, brightBg) : 1.0));\n"
    "      float upperFace = smoothstep(-0.15, 0.85, -surfaceNormal.y);\n"
    "      float qTop = (inward - 8.5 * domeScale) / (6.2 * domeScale);\n"
    "      float topEnv = exp(-qTop * qTop) * upperFace * smoothstep(0.55, 1.80, inward);\n"
    "      dropRes *= (1.0 - lerp(0.20, 0.082, brightBg) * roleVol * sizeGate * pressAmt * topEnv);\n"
    "      float sideArc = pow(max(abs(surfaceNormal.x), 0.0), 1.6);\n"
    "      float sideEnv = exp(-max(inward - 1.5, 0.0) / 4.2) * smoothstep(0.25, 1.20, inward);\n"
    "      dropRes *= (1.0 - lerp(0.16, 0.065, brightBg) * (isRoleLoupe ? 0.0 : (isRoleSeg ? 0.55 : (isRoleTab ? lerp(0.25, 0.28, brightBg) : 1.0))) * sizeGate * pressAmt * sideArc * sideEnv);\n"
    "      float lowerFace = smoothstep(0.10, 0.85, surfaceNormal.y);\n"
    "      float lowEnv = exp(-max(inward - 2.0, 0.0) / 5.5) * smoothstep(0.50, 1.60, inward);\n"
    "      float lowAdd = lerp(0.032, 0.025, brightBg) * lowerFace * lowEnv * (isRoleLoupe ? lerp(0.65, 0.45, brightBg) : (isRoleSeg ? 0.45 : (isRoleTab ? lerp(0.30, 0.60, brightBg) : 1.0))) * sizeGate * pressAmt;\n"
    "      dropRes = saturate(dropRes + lowAdd.xxx);\n"
    "      // iOS 27 3D crystal dome volume for lifted tab lens (1.4..13.5pt bevel wall + lower caustic; flat center >= 18pt)\n"
    "      if (isRoleTab && tabRimS > 0.001 && pressAmt > 0.001 && inward < 14.0) {\n"
    "        float wallBand = smoothstep(1.4, 4.2, inward) * (1.0 - smoothstep(8.2, 13.5, inward));\n"
    "        float dirShade = lerp(0.38, 1.0, smoothstep(-0.55, 0.75, -surfaceNormal.y) * 0.62 + 0.38 * abs(surfaceNormal.x));\n"
    "        dropRes *= (1.0 - lerp(0.14, 0.036, brightBg) * wallBand * dirShade * pressAmt * tabRimS);\n"
    "        float botGlow = smoothstep(0.15, 0.90, surfaceNormal.y) * smoothstep(0.8, 2.6, inward) * (1.0 - smoothstep(5.0, 11.0, inward));\n"
    "        float botAdd = lerp(0.044, 0.026, brightBg) * botGlow * pressAmt * tabRimS;\n"
    "        dropRes = saturate(dropRes + botAdd.xxx);\n"
    "      }\n"
    "      // Stage A: Razor-thin inner 3D crystal specular rim (0.9pt crisp white crescent)\n"
    "      bool isThinLens = isRoleTab || isRoleLoupe;\n"
    "      if (pressAmt > 0.001 && inward < 12.0) {\n"
    "        float litTop = max(-surfaceNormal.y, 0.0);\n"
    "        float litBot = max(surfaceNormal.y, 0.0);\n"
    "        float lobeFloor = isRoleTab ? lerp(0.10, 0.28, tabRimS) : (isRoleLoupe ? 0.14 : 0.05);\n"
    "        float dirLobe = 0.96 * (litTop * litTop * litTop) + 1.00 * (litBot * litBot * litBot) + lobeFloor;\n"
    "        float rimStart = isRoleSw ? 0.60 : 0.45;\n"
    "        float rimPeak  = isRoleSw ? 0.95 : 0.75;\n"
    "        float rimRise = smoothstep(rimStart, rimPeak, inward);\n"
    "        float rimInset = max(inward - rimPeak, 0.0);\n"
    "        float rimEnv = rimRise * (0.90 * exp(-rimInset / 0.36) + 0.12 * exp(-rimInset / 1.15));\n"
    "        float tabRimBoost = isRoleTab ? lerp(0.28, 0.52, tabRimS) : (isRoleLoupe ? 0.34 : 0.24);\n"
    "        float tabRimBright = isRoleTab ? lerp(0.34, 0.58, tabRimS) : (isRoleLoupe ? 0.34 : 0.14);\n"
    "        float rimStr = lerp(tabRimBoost, tabRimBright, brightBg) * dirLobe * rimEnv * pressAmt;\n"
    "        dropRes = lerp(dropRes, float3(1.0, 1.0, 1.0), saturate(rimStr));\n"
    "      }\n"
    "      // Stage B: Slim Apple-exact closed-form analytic 3D bevel wall (precision pearl-silver lip Y~214 on light)\n"
    "      float across = pow(max(1.0 - surfaceNormal.y * surfaceNormal.y, 0.0), 1.35);\n"
    "      float invS = 1.0 / max(scale, 1.0);\n"
    "      float hsWall = clamp(halfMinor / 19.2, 0.72, 1.25);\n"
    "      float w0_top = (isRoleSw ? 0.30 : (isThinLens ? lerp(0.18, 0.20, brightBg) : 0.24)) * hsWall;\n"
    "      float w0_side = isThinLens ? max(0.24 * hsWall, 0.95 * invS) : max(0.52 * hsWall, 1.55 * invS);\n"
    "      float w0_eff = lerp(w0_top, w0_side, across);\n"
    "      float L_eff  = (isThinLens ? lerp(lerp(0.08, 0.13, across), lerp(0.10, 0.13, across), brightBg) : lerp(0.12, 0.42, across)) * hsWall;\n"
    "      float wallCov = mb_bevel_cov(sd_px, scale, w0_eff, L_eff);\n"
    "      float wallRaw = saturate(wallCov / max(materialAlpha, 0.001));\n"
    "      float wallBlend = wallRaw * (isThinLens ? 0.82 : 0.94) * pressAmt;\n"
    "      if (wallBlend > 0.001) {\n"
    "        float3 envBg = backdrop(p + surfaceNormal * 1.2);\n"
    "        float envY = luma(envBg);\n"
    "        float envChroma = max(envBg.r, max(envBg.g, envBg.b)) - min(envBg.r, min(envBg.g, envBg.b));\n"
    "        float brightEnv = smoothstep(0.35, 0.75, envY);\n"
    "        float satEnv = smoothstep(0.10, 0.35, envChroma);\n"
    "        float wallMix = isThinLens ? (wallRaw * lerp(lerp(0.62, 0.56, tabRimS), lerp(0.92, 0.76, tabRimS), brightEnv) * pressAmt) : wallBlend;\n"
    "        float tabMulDark = lerp(0.50, 0.62, tabRimS);\n"
    "        float tabMulBright = lerp(lerp(0.79, 0.72, across), lerp(0.84, 0.79, across), tabRimS);\n"
    "        float neutralMul = isThinLens ? lerp(tabMulDark, tabMulBright, brightEnv) : lerp(0.26, lerp(0.80, 0.72, across), brightEnv);\n"
    "        float3 neutralTint = envBg * neutralMul;\n"
    "        float3 satTint = pow(max(envBg, float3(0.0001, 0.0001, 0.0001)), float3(1.25, 1.25, 1.25)) * lerp(0.72, 0.84, isRoleTab ? tabRimS : 0.0);\n"
    "        dropRes = lerp(dropRes, lerp(neutralTint, satTint, satEnv), wallMix);\n"
    "      }\n"
    "      // Stage C: Segmented prismatic edge dispersion AFTER Stage B\n"
    "      if (!isRoleLoupe && pressAmt > 0.001 && inward < 12.0 && abs(I.pd.z) > 0.005) {\n"
    "        float chromaGate = smoothstep(0.005, 0.04, abs(I.pd.z));\n"
    "        float pBand = smoothstep(0.45, 0.75, inward) * (1.0 - smoothstep(1.35, 2.20, inward)) * pressAmt * chromaGate * (1.0 - tabRimS);\n"
    "        float hw = smoothstep(0.35, 0.85, abs(surfaceNormal.x));\n"
    "        float3 pDark = lerp(float3(-0.025, 0.015, 0.045), float3(0.048, 0.012, -0.032), hw);\n"
    "        float3 pLight = lerp(float3(-0.085, 0.0, 0.0), float3(-0.015, -0.075, -0.135), hw);\n"
    "        float3 pAdd = lerp(pDark, pLight, brightBg);\n"
    "        dropRes = saturate(dropRes + pAdd * pBand);\n"
    "      }\n"
    "      result = lerp(result, dropRes, droplet);\n"
    "    } else if (is_drop) {\n"
    "      float backdropLuma = saturate(Y);\n"
    "      float brightBg = smoothstep(0.35, 0.75, backdropLuma);\n"
    "      float liftGain = isRoleTab ? 0.025 : (isRoleSeg ? 0.008 : 0.101);\n"
    "      float lensLift = liftGain * pressAmt * (1.0 - backdropLuma) * (1.0 - dropHairline);\n"
    "      result = saturate(result + lensLift.xxx);\n"
    "      float domeScale = clamp(I.rect.w / 38.0, 0.85, 1.35);\n"
    "      float sizeGate = smoothstep(28.0, 36.0, I.rect.w);\n"
    "      float upperFace = smoothstep(0.0, 0.75, -surfaceNormal.y);\n"
    "      float qDome = (inward - 9.2 * domeScale) / (5.6 * domeScale);\n"
    "      float domeEnv = exp(-qDome * qDome) * upperFace * smoothstep(0.65, 1.85, inward);\n"
    "      float domeStr = lerp(0.196, 0.086, brightBg) * sizeGate;\n"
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
    "        float ease = pow(max(1.0 - saturate(luma(result)), 0.0), 0.30);\n"
    "        float rimGain = isRoleSeg ? 0.85 : (isRoleTab ? 0.75 : 1.0);\n"
    "        float rimLight = pressAmt * rimGain * lobe * ease * (0.205 * core + 0.025 * shoulder) * (1.0 - dropHairline);\n"
    "        result = lerp(result, float3(1.0, 1.0, 1.0), saturate(rimLight));\n"
    "      }\n"
    "      if (isRoleSeg && pressAmt > 0.01) {\n"
    "        float prismBand = smoothstep(0.40, 0.80, inward) * (1.0 - smoothstep(1.15, 1.85, inward))\n"
    "                        * (1.0 - dropHairline) * pressAmt;\n"
    "        if (prismBand > 0.001) {\n"
    "          float hW = smoothstep(0.35, 0.85, abs(surfaceNormal.x));\n"
    "          float3 rawD = lerp(float3(-0.045, 0.015, 0.030), float3(0.075, -0.015, -0.060), hW);\n"
    "          float rawDL = luma(rawD);\n"
    "          float3 darkPrism = (rawD - rawDL.xxx) * 0.60 * prismBand;\n"
    "          float3 lightPrism = lerp(float3(-0.068, 0.0, 0.0), float3(-0.055, -0.148, -0.188), hW) * prismBand;\n"
    "          float3 pD = lerp(darkPrism, lightPrism, brightBg);\n"
    "          float sP = 1.0;\n"
    "          if (pD.r > 0.0001) sP = min(sP, (1.0 - result.r) / pD.r); else if (pD.r < -0.0001) sP = min(sP, result.r / (-pD.r));\n"
    "          if (pD.g > 0.0001) sP = min(sP, (1.0 - result.g) / pD.g); else if (pD.g < -0.0001) sP = min(sP, result.g / (-pD.g));\n"
    "          if (pD.b > 0.0001) sP = min(sP, (1.0 - result.b) / pD.b); else if (pD.b < -0.0001) sP = min(sP, result.b / (-pD.b));\n"
    "          result = saturate(result + pD * saturate(sP));\n"
    "        }\n"
    "      }\n"
    "      if (dropHairline > 0.001) {\n"
    "        float across = pow(max(1.0 - surfaceNormal.y * surfaceNormal.y, 0.0), 1.75);\n"
    "        float shadeTB = lerp(0.047, 0.161, brightBg);\n"
    "        float shadeEnds = lerp(0.063, 0.239, brightBg);\n"
    "        float shade = lerp(shadeTB, shadeEnds, across) * pressAmt;\n"
    "        result = max(result - (shade * dropHairline).xxx, float3(0.0, 0.0, 0.0));\n"
    "      }\n"
    "    }\n"
    "#endif\n"
    "    result = saturate(result + mb_dither(p * scale) / 255.0);\n"
    "    // (c) External dark contour (iOS 27.0: Regular controls place their bevel contour strictly outside the silhouette so circles keep full geometric width)\n"
    "    float extUseCov = ext_cov;\n"
    "    float contourDir = lerp(1.0, tangency, contourDirAmt);\n"
    "#if MB_HAS_REG_LIQUID\n"
    "    if (outward > -0.5 && regMix > 0.001 && solidFade > 0.001) {\n"
    "      float extAcross = pow(max(1.0 - rn.y * rn.y, 0.0), lerp(1.6, 2.2, regDarkContour));\n"
    "      float extRegDir = lerp(lerp(0.30, 1.0, extAcross), extAcross, regDarkContour);\n"
    "      float extW0 = lerp(0.28, 0.36, extAcross);\n"
    "      float extL  = lerp(0.08, 0.14, extAcross);\n"
    "      float regExtCov = mb_bevel_cov(outward, scale, extW0, extL);\n"
    "      extUseCov = lerp(ext_cov, regExtCov, regMix);\n"
    "      contourDir = lerp(contourDir, extRegDir, regMix);\n"
    "    }\n"
    "#endif\n"
    "    float extTintSuppress = isTailBubble ? lerp(1.0 - smoothstep(0.08, 0.16, colChroma), 1.0, prominentT) : 1.0;\n"
    "    float extA = extUseCov * contourStr * contourDir * extTintSuppress * I.c2.w;\n"
    "    float visA = materialAlpha * I.c2.w;\n"
    "    if (gmisc.y > 0.5) ga = max(ga, max(result.r, max(result.g, result.b)));\n"
    "    float outA = saturate(visA * ga + extA) * cover;\n"
    "    if (gmisc.y > 1.5) {\n"
    "      float covA = saturate(visA + extA) * cover;\n"
    "      float eraseK = (1.0 - outA > 1e-4) ? saturate((covA - outA) / (1.0 - outA)) : 0.0;\n"
    "      return float4(0.0, 0.0, 0.0, eraseK);\n"
    "    }\n"
    "    return float4(result * (visA * cover), outA);\n"
    "  }\n"
    "#endif\n"
    "#if ALL_KINDS || ONE_KIND == 8\n"
    "  if (kind == 8) {\n"
    "    float4 s_rr = max(max(abs(I.rr.x), abs(I.rr.y)), max(abs(I.rr.z), abs(I.rr.w))) > 0.0 ? I.rr : I.prm.xxxx;\n"
    "    float d = sd_rr(p, I.rect, s_rr);\n"
    "    float materialAlpha = saturate(0.5 - d * scale);\n"
    "    if (materialAlpha < 0.005) discard;\n"
    "    float halfMinor = max(min(I.rect.z, I.rect.w) * 0.5, 1.0);\n"
    "    float inward = max(-d, 0.0);\n"
    "    float rawBevel = max(I.c2.y, 0.0);\n"
    "    float rawAmount = max(I.c2.z, 0.0);\n"
    "    float lensScale = min(1.0, halfMinor / max(rawBevel, 0.001));\n"
    "    float bevel = rawBevel * lensScale;\n"
    "    float amount = rawAmount * lensScale;\n"
    "    float2 disp = float2(0.0, 0.0);\n"
    "    if (inward < bevel && bevel > 0.001 && amount > 0.001) {\n"
    "      float e = 0.5;\n"
    "      float2 grad = float2(\n"
    "        sd_rr(p + float2(e, 0.0), I.rect, s_rr) - sd_rr(p - float2(e, 0.0), I.rect, s_rr),\n"
    "        sd_rr(p + float2(0.0, e), I.rect, s_rr) - sd_rr(p - float2(0.0, e), I.rect, s_rr)\n"
    "      ) / (2.0 * e);\n"
    "      float gradLen = length(grad);\n"
    "      float2 surfaceNormal = gradLen > 0.0001 ? grad / gradLen : float2(0.0, 0.0);\n"
    "      float shortening = sqrt(saturate(gradLen));\n"
    "      float bevelX = 1.0 - saturate(inward / bevel);\n"
    "      float curve = (I.prm.w <= 0.05) ? (bevelX * bevelX) : (1.0 - sqrt(max(1.0 - bevelX * bevelX, 0.0)));\n"
    "      float mag = amount * curve * shortening;\n"
    "      disp = surfaceNormal * (-mag);\n"
    "    }\n"
    "    float2 uv = (p + disp) * gmap.xy + gmap.zw;\n"
    "    float4 fg = float4(0.0, 0.0, 0.0, 0.0);\n"
    "    if (uv.x >= guvc.x && uv.x <= guvc.z && uv.y >= guvc.y && uv.y <= guvc.w) {\n"
    "      fg = bd.SampleLevel(samp, uv, 0);\n"
    "    }\n"
    "    return fg * (materialAlpha * col.a) * cover;\n"
    "  }\n"
    "#endif\n"
    "#if ALL_KINDS || ONE_KIND == 0 || ONE_KIND == 2 || ONE_KIND == 4 || ONE_KIND == 5 || ONE_KIND == 16\n"
    "  float2 hs = I.rect.zw * 0.5;\n"
    "  float2 c = I.rect.xy + hs;\n"
    "  // worked out as near the curve as its cover, its edge or its blur reaches\n"
    "  float band = 1.0 + 2.0 / scale + (kind == 2 ? max(I.prm.w, 0.5) : max(I.prm.z, 0.0));\n"
    "  // (its corner by p: rr, each its own)\n"
    "  float2 local_q = axis_aligned && (kind == 4 || (blur_layer > 0.0 && (kind == 0 || kind == 2)))\n"
    "      ? local_px / scale - hs : p - c;\n"
    "  float rad = mb_corner_of(local_q, I.rr);\n"
    "  float d = mb_sd_box(local_q, hs, rad, band);\n"
    "  bool tail_05 = (kind == 0 || kind == 5) && I.pd.w < -0.5 && I.pd.y == 0.0 && I.pd.z == 0.0;\n"
    "  float4 s_rr0 = max(max(abs(I.rr.x), abs(I.rr.y)), max(abs(I.rr.z), abs(I.rr.w))) > 0.0 ? I.rr : float4(I.prm.x, I.prm.x, I.prm.x, I.prm.x);\n"
    "  if (tail_05) {\n"
    "    d = sd_bubble_shape(p, I.rect, s_rr0, I.pd.w);\n"
    "  } else if ((kind == 0 && I.pd.w >= 0.0) || kind == 5) {\n"
    "    d = notch_cut(d, p, I.rect, I.pd);\n"
    "  }\n"
    "#if ALL_KINDS || ONE_KIND == 4\n"
    "  if (kind == 4) {\n"
    "    float2 uv = I.c2.xy + saturate(axis_aligned ? local_px / size_px : (p - I.rect.xy) / I.rect.zw) * I.c2.zw;\n"
    "    float2 dudx = (axis_aligned ? ddx(I.pos.xy) / max(size_px, 1e-6) : ddx(p) / max(I.rect.zw, 1e-6)) * I.c2.zw;\n"
    "    float2 dudy = (axis_aligned ? ddy(I.pos.xy) / max(size_px, 1e-6) : ddy(p) / max(I.rect.zw, 1e-6)) * I.c2.zw;\n"
    "    float4 pic = mb_sample_pic(saturate(uv), dudx, dudy);\n"
    "    [branch] if (I.pd.z >= -0.5) pic = mb_convert_ext_tex(pic, gamut_flags);\n"
    "    float edge = saturate(0.5 - d * scale);\n"
    "    if (I.pd.z > 0.5) {\n"
    "      // Only picture edges inside the frame cut it; the frame's clip covers shared edges once.\n"
    "      float2 size = I.rect.zw / I.c2.zw, lo = I.rect.xy - I.c2.xy * size, hi = lo + size;\n"
    "      float2 a = lo - p, b = p - hi;\n"
    "      if (axis_aligned) { a = -I.c2.xy * size - local_px / scale; b = local_px / scale - (1.0 - I.c2.xy) * size; }\n"
    "      if (I.c2.x >= 0.0) a.x = -1e9; if (I.c2.y >= 0.0) a.y = -1e9;\n"
    "      if (I.c2.x + I.c2.z <= 1.0) b.x = -1e9; if (I.c2.y + I.c2.w <= 1.0) b.y = -1e9;\n"
    "      float2 q = max(a, b);\n"
    "      float pd = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0);\n"
    "      pic *= I.pd.w * saturate(0.5 - pd * scale);\n"
    "      pic += float4(col.rgb * I.pd.y, I.pd.y) * (1.0 - pic.a);\n"
    "      if (I.pd.x < 0.5 && max(max(abs(I.rr.x), abs(I.rr.y)), max(abs(I.rr.z), abs(I.rr.w))) <= 0.0 &&\n"
    "          max(max(I.rc.x, I.rc.y), max(I.rc.z, I.rc.w)) > 0.0 &&\n"
    "          (axis_aligned\n"
    "              // (in pixels as its rect_px, the clip quantized: damage span_shift.pion span_pic_inside)\n"
    "              ? all(mb_qpx4(I.rclip, scale).xy >= I.rot.zw) && all(mb_qpx4(I.rclip, scale).zw - I.rot.zw <= size_px)\n"
    "              : all(I.rclip.xy >= I.rect.xy) && all(I.rclip.zw <= I.rect.xy + I.rect.zw))) edge = 1.0;\n"
    "    } else if (I.pd.z < -0.5) {\n"
    "      // Template alpha-mask tint (matches pixels::tinted / SwiftUI .renderingMode(.template)).\n"
    "      pic = float4(col.rgb * pic.a, pic.a);\n"
    "    } else if (I.prm.z > 0.0) {\n"
    "      // the edge it took in (view_host.pion picture_take_ring: p.z its width, col.rgb its colour, pad.y its alpha):\n"
    "      // over it inside its box, both cut once by its one outer edge below, no a (1 - a) of it left at that edge\n"
    "      float inner = saturate(0.5 - (d + I.prm.z) * scale);\n"
    "      float4 bc = float4(col.rgb, 1.0) * I.pd.y;\n"
    "      pic = lerp(bc + pic * (1.0 - bc.a), pic, inner);\n"
    "    } else {\n"
    "      pic.rgb *= col.rgb;\n"
    "    }\n"
    "    if (I.prm.w > 0.0) { float g4 = dot(pic.rgb, mb_luma_weights(gamut_flags)); pic.rgb = lerp(pic.rgb, float3(g4, g4, g4), I.prm.w); }\n"
    "    return (pic * (col.a * edge)) * cover;\n"
    "  }\n"
    "#endif\n"
    "#if ALL_KINDS\n"
    "  if (kind == 17) {\n"
    "    float2 lp = I.ramp.xy;\n"
    "    float2 sz = max(I.prm.zw, float2(1e-6, 1e-6));\n"
    "    float2 lhs = sz * 0.5;\n"
    "    float2 lq = lp - lhs;\n"
    "    float4 r4 = max(max(abs(I.rr.x), abs(I.rr.y)), max(abs(I.rr.z), abs(I.rr.w))) > 0.0 ? I.rr : float4(I.prm.x, I.prm.x, I.prm.x, I.prm.x);\n"
    "    float kband = I.pd.z > 0.0 ? I.pd.z : 1e9;\n"
    "    float ld = mb_sd_box(lq, lhs, mb_corner_of(lq, r4), kband);\n"
    "    float fw = max(length(float2(ddx(ld), ddy(ld))), 1e-4);\n"
    "    float edge = saturate(0.5 - ld / fw);\n"
    "    float2 uv_raw = I.c2.xy + (lp / sz) * I.c2.zw;\n"
    "    float2 uv = I.c2.xy + saturate(lp / sz) * I.c2.zw;\n"
    "    float2 dudx = ddx(uv_raw);\n"
    "    float2 dudy = ddy(uv_raw);\n"
    "    float4 pic = img.SampleGrad(samp, saturate(uv), dudx, dudy);\n"
    "    pic = mb_convert_ext_tex(pic, gamut_flags);\n"
    "    pic.rgb *= col.rgb;\n"
    "    return (pic * (col.a * edge)) * cover;\n"
    "  }\n"
    "#endif\n"
    "#if ALL_KINDS || ONE_KIND == 2\n"
    "  if (kind == 2) {\n"
    "    bool p3_dither = (int(gamut_flags + 0.5) & 1) != 0;\n"
    "    // inside its box alone (c2.x below 0, CSS's inset box-shadow): what lies outside the hole its edge makes (moved\n"
    "    // by c2.yz, pulled in by c2.w, its corners less c2.w) inside the box, blurred by p.w (0: a sharp edge, the\n"
    "    // box's cover less the hole's, so an edge the hole shares with the box leaves nothing)\n"
    "    if (I.c2.x < -0.5) {\n"
    "      float2 q = local_q - I.c2.yz;\n"
    "      float2 hh = max(hs - float2(I.c2.w, I.c2.w), float2(0.0, 0.0));\n"
    "      float r0 = mb_corner_of(q, I.rr); float hr_abs = max(abs(r0) - I.c2.w, 0.0); float hr = r0 < 0.0 ? -hr_abs : hr_abs;\n"
    "      float inb = saturate(0.5 - d * scale);\n"
    "      float sa = I.prm.w > 0.0 ? inb * (1.0 - mb_shadow(q, hh, hr, I.prm.w))\n"
    "                               : max(inb - saturate(0.5 - mb_sd_box(q, hh, hr, band) * scale), 0.0);\n"
    "      float eff_a = col.a * sa;\n"
    "      if (p3_dither && eff_a > 0.0 && eff_a < 1.0) eff_a = saturate(eff_a + mb_dither(p * scale) / 255.0);\n"
    "      return (float4(col.rgb, 1.0) * eff_a) * cover;\n"
    "    }\n"
    "    [branch] if (I.pd.x <= -2.5) {\n"
    "      float d_sh = sd_popover_arrow(p, I.rect, s_rr0, I.pd.x);\n"
    "      float sig = max(I.prm.w, 0.25);\n"
    "      float a = 0.5 * (1.0 - mb_erf(d_sh / (sig * 1.41421356)));\n"
    "      if (I.c2.x > 0.5) {\n"
    "        float db = sd_popover_arrow(p + float2(0.0, I.c2.y), I.rect, s_rr0, I.pd.x);\n"
    "        a *= saturate(0.5 + db * scale);\n"
    "      }\n"
    "      float eff_a = col.a * a;\n"
    "      if (p3_dither && eff_a > 0.0 && eff_a < 1.0) eff_a = saturate(eff_a + mb_dither(p * scale) / 255.0);\n"
    "      return (float4(col.rgb, 1.0) * eff_a) * cover;\n"
    "    }\n"
    "    // as Core Animation's: the shape blurred, sigma its radius (corner.sl mb_shadow)\n"
    "    float a = mb_shadow(local_q, hs, rad, max(I.prm.w, 0.25));\n"
    "    // glass's: only outside its box (c2.y above it)\n"
    "    if (I.c2.x > 0.5) {\n"
    "      float2 q = local_q + float2(0.0, I.c2.y);\n"
    "      float db = mb_sd_box(q, hs, mb_corner_of(q, I.rr), band);\n"
    "      a *= saturate(0.5 + db * scale);\n"
    "    }\n"
    "    float eff_a = col.a * a;\n"
    "    if (p3_dither && eff_a > 0.0 && eff_a < 1.0) eff_a = saturate(eff_a + mb_dither(p * scale) / 255.0);\n"
    "    return (float4(col.rgb, 1.0) * eff_a) * cover;\n"
    "  }\n"
    "#endif\n"
    "#if ALL_KINDS || ONE_KIND == 0 || ONE_KIND == 5 || ONE_KIND == 16\n"
    "  float a = clamp(0.5 - d * scale, 0.0, 1.0);\n"
    "#if ALL_KINDS || ONE_KIND == 16\n"
    "  if (kind == 16) {\n"
    "    // a linear gradient (CSS's): col at its start, c2 at its end, along pad.yz through its middle, as long as its\n"
    "    // corners need; mixed premultiplied, dithered as it is written to 8 bits (corner.sl mb_dither)\n"
    "    float2 gd = I.pd.yz / max(length(I.pd.yz), 1e-6);\n"
    "    float gt = saturate(dot(p - c, gd) / max(abs(I.rect.z * gd.x) + abs(I.rect.w * gd.y), 1e-6) + 0.5);\n"
    "    float4 gf = lerp(float4(col.rgb, 1.0) * col.a, float4(I.c2.rgb, 1.0) * I.c2.a, gt);\n"
    "    float gn = mb_dither(p * scale) * gf.a / 255.0;\n"
    "    gf.rgb = clamp(gf.rgb + float3(gn, gn, gn), float3(0.0, 0.0, 0.0), float3(gf.a, gf.a, gf.a));\n"
    "    return (gf * a) * cover;\n"
    "  }\n"
    "#endif\n"
    "#if ALL_KINDS || ONE_KIND == 5\n"
    "  if (kind == 5) {\n"
    "    // frosted: the blurred copy, saturated, the tint over it; the rim (a hairline inside the edge, the top left lit,\n"
    "    // the foot and right less), 0.5 wide\n"
    "    if (prog_glass && gmisc.y > 0.5) {\n"
    "      float4 b4 = backdrop4(p);\n"
    "      float3 g3 = b4.rgb;\n"
    "      float ga = b4.a;\n"
    "      float lg = luma(g3);\n"
    "      float f_clamped = saturate(fade_r);\n"
    "      float soft_w;\n"
    "      if (I.pd.z < -1.5) {\n"
    "        float2 p1 = mb_unpack_pair(I.pd.y);\n"
    "        float2 p2 = mb_unpack_pair(I.pd.w);\n"
    "        soft_w = mb_prog_bezier(f_clamped, float4(p1, p2));\n"
    "      } else {\n"
    "        float s3 = f_clamped * f_clamped * (3.0 - 2.0 * f_clamped);\n"
    "        float s5 = f_clamped * f_clamped * f_clamped * (f_clamped * (f_clamped * 6.0 - 15.0) + 10.0);\n"
    "        float m_soft = 0.52 * s3 + 0.48 * s5;\n"
    "        soft_w = pow(max(m_soft, 0.0), 0.92);\n"
    "      }\n"
    "      float ps = soft_w;\n"
    "      float sat = lerp(1.0, I.prm.z, ps);\n"
    "      g3 = max(lerp(float3(lg, lg, lg), g3, sat), float3(0.0, 0.0, 0.0));\n"
    "      ga = min(max(ga, max(g3.r, max(g3.g, g3.b))), 1.0);\n"
    "      float ta = col.a * soft_w;\n"
    "      g3 = g3 * (1.0 - ta) + col.rgb * ta;\n"
    "      ga = ga * (1.0 - ta) + ta;\n"
    "      if (I.c2.x + I.c2.y + I.c2.z > 0.0) {\n"
    "        float edge = saturate(0.5 + (d + 0.5) * scale);\n"
    "        float lit = 0.0, back = 0.0;\n"
    "        [loop] for (int ri = 0; ri < 2; ri++) {\n"
    "          float2 rp = (ri == 0) ? (p - 0.5) : (p + 0.5);\n"
    "          float rv = saturate(0.5 + (tail_05 ? sd_bubble_shape(rp, I.rect, s_rr0, I.pd.w) : notch_cut(sd_rr(rp, I.rect, I.rr), rp, I.rect, I.pd)) * scale);\n"
    "          if (ri == 0) lit = rv; else back = rv;\n"
    "        }\n"
    "        float4 w4 = float4(g3, ga);\n"
    "        w4 = lerp(w4, float4(1.0, 1.0, 1.0, 1.0), I.c2.x * edge);\n"
    "        w4 = lerp(w4, float4(1.0, 1.0, 1.0, 1.0), I.c2.y * lit);\n"
    "        w4 = lerp(w4, float4(1.0, 1.0, 1.0, 1.0), I.c2.z * back);\n"
    "        g3 = w4.rgb;\n"
    "        ga = w4.a;\n"
    "      }\n"
    "      float dn = mb_dither(p * scale) * ps / 255.0;\n"
    "      if (ga > 0.0 && ga < 1.0) ga = saturate(ga + dn);\n"
    "      g3 = clamp(g3 + dn, float3(0.0, 0.0, 0.0), float3(ga, ga, ga));\n"
    "      float edge_a = smoothstep(0.0, 0.04, fade_r);\n"
    "      float visA = a * I.c2.w * edge_a;\n"
    "      if (gmisc.y > 1.5) {\n"
    "        float outA = saturate(visA * ga) * cover;\n"
    "        float covA = saturate(visA) * cover;\n"
    "        float eraseK = (1.0 - outA > 1e-4) ? saturate((covA - outA) / (1.0 - outA)) : 0.0;\n"
    "        return float4(0.0, 0.0, 0.0, eraseK);\n"
    "      }\n"
    "      return (float4(g3, ga) * visA) * cover;\n"
    "    }\n"
    "    float3 g3 = backdrop(p);\n"
    "    float lg = luma(g3);\n"
    "    // UIScrollEdgeEffect.soft's veil and saturation follow its mask, Core Animation's easeInEaseOut\n"
    "    // (cubic-bezier(0.42, 0, 0.58, 1)) closed form within 1/255: 0.52 smoothstep + 0.48 smootherstep, to the 0.92\n"
    "    float f_clamped = saturate(fade_r);\n"
    "    float soft_w;\n"
    "    if (prog_glass && I.pd.z < -1.5) {\n"
    "      float2 p1 = mb_unpack_pair(I.pd.y);\n"
    "      float2 p2 = mb_unpack_pair(I.pd.w);\n"
    "      soft_w = mb_prog_bezier(f_clamped, float4(p1, p2));\n"
    "    } else {\n"
    "      float s3 = f_clamped * f_clamped * (3.0 - 2.0 * f_clamped);\n"
    "      float s5 = f_clamped * f_clamped * f_clamped * (f_clamped * (f_clamped * 6.0 - 15.0) + 10.0);\n"
    "      float m_soft = 0.52 * s3 + 0.48 * s5;\n"
    "      soft_w = pow(max(m_soft, 0.0), 0.92);\n"
    "    }\n"
    "    float ps = prog_glass ? soft_w : 1.0;\n"
    "    float sat = prog_glass ? lerp(1.0, I.prm.z, ps) : I.prm.z;\n"
    "    g3 = max(lerp(float3(lg, lg, lg), g3, sat), 0.0);\n"
    "    float ta = prog_glass ? (col.a * soft_w) : col.a;\n"
    "    g3 = g3 * (1.0 - ta) + col.rgb * ta;\n"
    "    if (I.c2.x + I.c2.y + I.c2.z > 0.0) {\n"
    "      float edge = saturate(0.5 + (d + 0.5) * scale);\n"
    "      float lit = 0.0, back = 0.0;\n"
    "      [loop] for (int ri = 0; ri < 2; ri++) {\n"
    "        float2 rp = (ri == 0) ? (p - 0.5) : (p + 0.5);\n"
    "        float rv = saturate(0.5 + (tail_05 ? sd_bubble_shape(rp, I.rect, s_rr0, I.pd.w) : notch_cut(sd_rr(rp, I.rect, I.rr), rp, I.rect, I.pd)) * scale);\n"
    "        if (ri == 0) lit = rv; else back = rv;\n"
    "      }\n"
    "      g3 = lerp(g3, float3(1.0, 1.0, 1.0), I.c2.x * edge);\n"
    "      g3 = lerp(g3, float3(1.0, 1.0, 1.0), I.c2.y * lit);\n"
    "      g3 = lerp(g3, float3(1.0, 1.0, 1.0), I.c2.z * back);\n"
    "    }\n"
    "    // dithered as it is written to 8 bits, so its slopes do not band (corner.sl mb_dither)\n"
    "    g3 += mb_dither(p * scale) * ps / 255.0;\n"
    "    float edge_a = prog_glass ? smoothstep(0.0, 0.04, fade_r) : 1.0;\n"
    "    return (float4(g3, 1.0) * (a * I.c2.w * edge_a)) * cover;\n"
    "  }\n"
    "#endif\n"
    "#if ALL_KINDS || ONE_KIND == 0\n"
    "  float4 fill = float4(col.rgb, 1.0) * col.a;\n"
    "  float bw = I.prm.z;\n"
    "  if (bw > 0.0) {\n"
    "    float inner = clamp(0.5 - (d + bw) * scale, 0.0, 1.0);\n"
    "    if (I.c2.a < 0.0) {\n"
    "      float ra = min(-I.c2.a, 1.0);\n"
    "      float denom = 1.0 - a * (1.0 - inner) * cover * ra;\n"
    "      return (col.a > 0.0 && denom > 1e-4) ? fill * clamp((a * inner * cover) / denom, 0.0, 1.0) : float4(0.0, 0.0, 0.0, 0.0);\n"
    "    }\n"
    "    float4 bc = float4(I.c2.rgb, 1.0) * I.c2.a;\n"
    "    fill = lerp(bc, fill, inner);\n"
    "  }\n"
    "  return (fill * a) * cover;\n"
    "#else\n"
    "  return float4(0.0, 0.0, 0.0, 0.0);\n"
    "#endif\n"
    "#else\n"
    "  return float4(0.0, 0.0, 0.0, 0.0);\n"
    "#endif\n"
    "#else\n"
    "  return float4(0.0, 0.0, 0.0, 0.0);\n"
    "#endif\n"
    "}\n"
    "// the flat pipeline: a ground's colour where it is covered whole, cut by straight clips alone (bands.h mb_pieces):\n"
    "// what fmain writes there, nothing worked out\n"
    "FOut fflat(VOut I) {\n"
    "  FOut o;\n"
    "  o.c = float4(I.color.rgb, 1.0) * I.color.a;\n"
    "  o.w = o.c.aaaa;\n"
    "  return o;\n"
    "}\n";

// glass's passes over its copy of what is under it
static const char *post_src =
    "// The backdrop's passes: pa.xy the source's texel, pa.z 1 halving (dual Kawase's down), 2 a Gaussian along pb.zw of\n"
    "// deviation pa.w (texels); pb.xy the last texel's centre of what the source holds\n"
    "cbuffer PU : register(b0) { float4 pa; float4 pb; float4 pc[9]; };\n"
    "Texture2D src : register(t0);\n"
    "SamplerState samp : register(s0);\n"
    "float4 vpost(uint vid : SV_VertexID) : SV_Position {\n"
    "  return float4(vid == 1 ? 3.0 : -1.0, vid == 2 ? -3.0 : 1.0, 0.0, 1.0);\n"
    "}\n"
    "float4 fpost(float4 pos : SV_Position) : SV_Target {\n"
    "  float2 ts = pa.xy;\n"
    "  float2 lo = ts * 0.5, hi = pb.xy;\n"
    "  if (pa.z > 5.5) {\n"
    "    float2 uv = pos.xy * ts;\n"
    "    float2 dir = pb.zw * ts;\n"
    "    float sg = pa.w;\n"
    "    float k = -0.5 / (sg * sg);\n"
    "    float4 c0 = src.SampleLevel(samp, clamp(uv, lo, hi), 0);\n"
    "    float4 oS = c0;\n"
    "    float3 oL = pow(max(c0.rgb, float3(0.0, 0.0, 0.0)), float3(2.2, 2.2, 2.2));\n"
    "    float wsum = 1.0;\n"
    "    int n = int(ceil(sg * 3.0));\n"
    "    [loop] for (int i = 1; i <= 64; i += 2) {\n"
    "      if (i > n) break;\n"
    "      float w1 = exp(float(i * i) * k), w2 = exp(float((i + 1) * (i + 1)) * k);\n"
    "      float w = w1 + w2;\n"
    "      float off = (float(i) * w1 + float(i + 1) * w2) / w;\n"
    "      float4 cp = src.SampleLevel(samp, clamp(uv + dir * off, lo, hi), 0);\n"
    "      float4 cm = src.SampleLevel(samp, clamp(uv - dir * off, lo, hi), 0);\n"
    "      oS += (cp + cm) * w;\n"
    "      oL += (pow(max(cp.rgb, float3(0.0, 0.0, 0.0)), float3(2.2, 2.2, 2.2)) + pow(max(cm.rgb, float3(0.0, 0.0, 0.0)), float3(2.2, 2.2, 2.2))) * w;\n"
    "      wsum += 2.0 * w;\n"
    "    }\n"
    "    float4 outS = oS / wsum;\n"
    "    // Separable H+V bright-gated linear-light wide blur: exact for axis-aligned features, mildly directional on diagonals.\n"
    "    float3 outL = pow(max(oL / wsum, float3(0.0, 0.0, 0.0)), float3(1.0 / 2.2, 1.0 / 2.2, 1.0 / 2.2));\n"
    "    float bw = smoothstep(0.55, 0.82, 0.2126 * outS.r + 0.7152 * outS.g + 0.0722 * outS.b);\n"
    "    return float4(lerp(outS.rgb, outL, bw), outS.a);\n"
    "  }\n"
    "  if (pa.z < 1.5) {\n"
    "    float2 uv = pos.xy * 2.0 * ts;\n"
    "    float4 s = src.SampleLevel(samp, clamp(uv, lo, hi), 0) * 4.0;\n"
    "    s += src.SampleLevel(samp, clamp(uv - ts, lo, hi), 0);\n"
    "    s += src.SampleLevel(samp, clamp(uv + ts, lo, hi), 0);\n"
    "    s += src.SampleLevel(samp, clamp(uv + float2(ts.x, -ts.y), lo, hi), 0);\n"
    "    s += src.SampleLevel(samp, clamp(uv + float2(-ts.x, ts.y), lo, hi), 0);\n"
    "    return s / 8.0;\n"
    "  }\n"
    "  float2 uv = pos.xy * ts;\n"
    "  float2 dir = pb.zw * ts;\n"
    "  float sg = pa.w;\n"
    "  float k = -0.5 / (sg * sg);\n"
    "  float4 s = src.SampleLevel(samp, clamp(uv, lo, hi), 0);\n"
    "  float wsum = 1.0;\n"
    "  int n = int(ceil(sg * 3.0));\n"
    "  [loop] for (int i = 1; i <= 64; i += 2) {\n"
    "    if (i > n) break;\n"
    "    float w1 = exp(float(i * i) * k), w2 = exp(float((i + 1) * (i + 1)) * k);\n"
    "    float w = w1 + w2;\n"
    "    float off = (float(i) * w1 + float(i + 1) * w2) / w;\n"
    "    s += (src.SampleLevel(samp, clamp(uv + dir * off, lo, hi), 0) + src.SampleLevel(samp, clamp(uv - dir * off, lo, hi), 0)) * w;\n"
    "    wsum += 2.0 * w;\n"
    "  }\n"
    "  return s / wsum;\n"
    "}\n";

static const char *ad_peak_src =
    "cbuffer AdU : register(b0) { float4 u_map; float4 u_uvc; float4 u_box; float4 u_param; };\n"
    "Texture2D bd : register(t0);\n"
    "SamplerState samp : register(s0);\n"
    "static float mb_ink_luma(float3 c) { return dot(c * c, float3(0.2126, 0.7152, 0.0722)); }\n"
    "float4 fad_peak(float4 pos : SV_Position) : SV_Target {\n"
    "  int lx = (int)pos.x;\n"
    "  float2 c = u_box.xy, h = u_box.zw;\n"
    "  float peak = 0.0;\n"
    "  [branch] if (u_uvc.z > u_uvc.x && u_uvc.w > u_uvc.y) {\n"
    "    float rx = max(h.x - 4.0, 0.0);\n"
    "    float ry = max(h.y - 4.0, 0.0);\n"
    "    int nx = rx > 0.0 ? (int)clamp(ceil(rx / 8.0), 1.0, 64.0) : 0;\n"
    "    int ny = ry > 0.0 ? (int)clamp(ceil(ry / 8.0), 1.0, 8.0) : 0;\n"
    "    float sx = nx > 0 ? rx / (float)nx : 0.0;\n"
    "    float sy = ny > 0 ? ry / (float)ny : 0.0;\n"
    "    [loop] for (int iy = 0; iy <= 16; iy++) {\n"
    "      if (iy > ny * 2) break;\n"
    "      float py = c.y + (float)(iy - ny) * sy;\n"
    "      [loop] for (int ix = lx; ix <= 128; ix += 32) {\n"
    "        if (ix > nx * 2) break;\n"
    "        float px = c.x + (float)(ix - nx) * sx;\n"
    "        float2 guv = float2(px, py) * u_map.xy + u_map.zw;\n"
    "        if (guv.x >= u_uvc.x && guv.x <= u_uvc.z && guv.y >= u_uvc.y && guv.y <= u_uvc.w) {\n"
    "          float y = mb_ink_luma(saturate(bd.SampleLevel(samp, guv, 0).rgb));\n"
    "          if (y > peak) {\n"
    "            peak = y;\n"
    "            if (peak >= 0.08) break;\n"
    "          }\n"
    "        }\n"
    "      }\n"
    "      if (peak >= 0.08) break;\n"
    "    }\n"
    "  }\n"
    "  return float4(saturate(peak), 0.0, 0.0, 1.0);\n"
    "}\n";

// The corner extension is a pass of its own, before the ordinary blur.
static const char *ad_src =
    "cbuffer AdU : register(b0) { float4 u_map; float4 u_uvc; float4 u_box; float4 u_param; };\n"
    "Texture2D bd : register(t0);\n"
    "Texture2D prev_ad : register(t1);\n"
    "Texture2D peak_ad : register(t2);\n"
    "SamplerState samp : register(s0);\n"
    "float luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }\n"
    "static float mb_ink_luma(float3 c) { return dot(c * c, float3(0.2126, 0.7152, 0.0722)); }\n"
    "float mb_unpack16(float2 rg) {\n"
    "  float hi = floor(saturate(rg.x) * 255.0 + 0.5);\n"
    "  float lo = floor(saturate(rg.y) * 255.0 + 0.5);\n"
    "  return (hi * 256.0 + lo) / 65535.0;\n"
    "}\n"
    "float2 mb_pack16(float v) {\n"
    "  float q = floor(saturate(v) * 65535.0 + 0.5);\n"
    "  float hi = floor(q / 256.0);\n"
    "  float lo = q - hi * 256.0;\n"
    "  return float2(hi / 255.0, lo / 255.0);\n"
    "}\n"
    "float4 fad(float4 pos : SV_Position) : SV_Target {\n"
    "  float is_dark = u_param.x;\n"
    "  bool is_inverting = u_param.y > 3.5;\n"
    "  float p1 = u_param.y - (is_inverting ? 4.0 : 0.0);\n"
    "  bool is_through = p1 > 1.5;\n"
    "  float is_new = p1 - (is_through ? 2.0 : 0.0);\n"
    "  float dt = u_param.z;\n"
    "  float hole_y = (is_dark > 0.5) ? 0.0 : 1.0;\n"
    "  float2 c = u_box.xy, h = u_box.zw;\n"
    "  float sum = 0.0, mx1 = -1.0, mx2 = -1.0, mn1 = 2.0, mn2 = 2.0;\n"
    "  [unroll] for (int iy = -1; iy <= 1; iy++) {\n"
    "    float py = c.y + float(iy) * (h.y * 0.60);\n"
    "    [unroll] for (int ix = -2; ix <= 2; ix++) {\n"
    "      float px = c.x + float(ix) * (h.x * 0.38);\n"
    "      float2 uv = clamp(float2(px, py) * u_map.xy + u_map.zw, u_uvc.xy, u_uvc.zw);\n"
    "      float4 smp = bd.SampleLevel(samp, uv, 0);\n"
    "      float a = is_through ? saturate(smp.a) : 1.0;\n"
    "      float y = mb_ink_luma(saturate(smp.rgb + (1.0 - a) * hole_y));\n"
    "      sum += y;\n"
    "      if (y > mx1) { mx2 = mx1; mx1 = y; } else if (y > mx2) { mx2 = y; }\n"
    "      if (y < mn1) { mn2 = mn1; mn1 = y; } else if (y < mn2) { mn2 = y; }\n"
    "    }\n"
    "  }\n"
    "  float bgL = (sum - mx1 - mx2 - mn1 - mn2) / 11.0;\n"
    "  int sid = int(u_param.w + 0.5);\n"
    "  float4 prev = prev_ad.Load(int3(sid, 0, 0));\n"
    "  float prevT = mb_unpack16(prev.rg);\n"
    "  float latch, target;\n"
    "  float slot_tint_a = (is_dark > 0.5) ? max(is_dark - (is_dark > 1.5 ? 2.0 : 1.0), 0.0) : max(-is_dark, 0.0);\n"
    "  if (is_dark > 0.5) {\n"
    "    float baseDens = lerp(0.404, slot_tint_a, smoothstep(0.405, 0.46, slot_tint_a));\n"
    "    float extra = saturate((baseDens - 0.404) / (1.0 - 0.404));\n"
    "    target = smoothstep(0.08, 0.42, bgL) * (1.0 - extra);\n"
    "    latch = 64.0 / 255.0;\n"
    "  } else {\n"
    "    float baseDens = lerp(0.404, slot_tint_a, smoothstep(0.405, 0.46, slot_tint_a));\n"
    "    float extra = saturate((baseDens - 0.404) / (1.0 - 0.404));\n"
    "    float c_eq = lerp(sqrt(max(bgL, 0.0)), 0.992, pow(extra, 1.35));\n"
    "    float effBgL = c_eq * c_eq;\n"
    "    float q = floor(extra * 46.0 + 0.5);\n"
    "    if (is_inverting) {\n"
    "      int pcode = int(floor(saturate(prev.b) * 255.0 + 0.5));\n"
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
    "    nextT = lerp(prevT, target, 1.0 - exp(-dt / 0.070));\n"
    "    if (abs(nextT - target) < 0.003) nextT = target;\n"
    "  }\n"
    "  float outBgL = bgL;\n"
    "  [branch] if (is_dark > 0.5) {\n"
    "    outBgL = max(bgL, mx1);\n"
    "    [branch] if (outBgL < 0.08 && u_uvc.z > u_uvc.x && u_uvc.w > u_uvc.y) {\n"
    "      uint pw, ph;\n"
    "      peak_ad.GetDimensions(pw, ph);\n"
    "      [branch] if (pw >= 32u && (uint)sid < ph) {\n"
    "        [loop] for (int lx = 0; lx < 32; lx++) {\n"
    "          float y = peak_ad.Load(int3(lx, sid, 0)).r;\n"
    "          if (y > outBgL) {\n"
    "            outBgL = y;\n"
    "            if (outBgL >= 0.08) break;\n"
    "          }\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  return float4(mb_pack16(nextT), latch, saturate(outBgL));\n"
    "}\n";

static const char *edge_src =
    "#define MB_CONTAINED_LOOP [loop]\n"
    MB_CORNER_SL
    "cbuffer PU : register(b0) { float4 pa; float4 pb; float4 pc[9]; };\n"
    "Texture2D src : register(t0);\n"
    "SamplerState samp : register(s0);\n"
    "float4 fedge(float4 pos : SV_Position) : SV_Target {\n"
    "  float2 ts = pa.xy;\n"
    "  float2 lo = ts * 0.5, hi = pb.xy;\n"
    "  float2 p = pc[0].xy + pos.xy * pc[0].zw;\n"
    "  p = mb_contained_point(p, pc[1], pc[2], pc[3], pc[4], pc[5], pc[6], pc[7], pc[8], pc[0].z);\n"
    "  return src.SampleLevel(samp, clamp((p - pc[0].xy) / pc[0].zw * ts, lo, hi), 0);\n"
    "}\n";

static const char *under_src =
    MB_CORNER_SL
    "cbuffer PU : register(b0) { float4 pa; float4 pb; float4 map; float4 box; float4 rr; float4 pad[6]; };\n"
    "Texture2D src : register(t0);\n"
    "SamplerState samp : register(s0);\n"
    "float4 funder(float4 pos : SV_Position) : SV_Target {\n"
    "  float2 p = (pos.xy + pa.xy) / pa.z;\n"
    "  float2 hh = box.zw * 0.5;\n"
    "  float r = min(abs(mb_corner_of(p - box.xy - hh, rr)), min(hh.x, hh.y));\n"
    "  float2 q = abs(p - box.xy - hh) - hh + r;\n"
    "  if (length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r > 0.0) discard;\n"
    "  float2 uv = map.xy + saturate((p - box.xy) / max(box.zw, float2(1e-4, 1e-4))) * map.zw;\n"
    "  return float4(src.SampleLevel(samp, uv, 0).rgb, 1.0);\n"
    "}\n";

static const char *prog_src =
    "cbuffer PU : register(b0) { float4 pa; float4 pb; float4 pc[9]; };\n"
    "Texture2D lv0 : register(t0); Texture2D lv1 : register(t1); Texture2D lv2 : register(t2); Texture2D lv3 : register(t3);\n"
    "SamplerState samp : register(s0);\n"
    "float mb_prog_bezier(float r, float4 cb) {\n"
    "  float x = 1.0 - saturate(r);\n"
    "  if (x <= 0.0) return 1.0;\n"
    "  if (x >= 1.0) return 0.0;\n"
    "  float ax = 3.0 * cb.x - 3.0 * cb.z + 1.0;\n"
    "  float bx = 3.0 * cb.z - 6.0 * cb.x;\n"
    "  float cx = 3.0 * cb.x;\n"
    "  float lo = 0.0, hi = 1.0, t = x, step = 1.0;\n"
    "  [loop] for (int i = 0; i < 24; i++) {\n"
    "    float fx = ((ax * t + bx) * t + cx) * t - x;\n"
    "    if (fx == 0.0) break;\n"
    "    if (fx < 0.0) lo = t; else hi = t;\n"
    "    if (hi - lo <= 2e-6) { t = 0.5 * (lo + hi); break; }\n"
    "    float dx = (3.0 * ax * t + 2.0 * bx) * t + cx;\n"
    "    if (dx > 1e-6 && abs(2.0 * fx) < step * dx) {\n"
    "      float dt = fx / dx;\n"
    "      float nt = t - dt;\n"
    "      if (nt > lo && nt < hi) {\n"
    "        if (abs(dt) <= 2e-6 && dx > 0.02) { t = nt; break; }\n"
    "        step = abs(dt);\n"
    "        t = nt;\n"
    "        continue;\n"
    "      }\n"
    "    }\n"
    "    step = 0.5 * (hi - lo);\n"
    "    t = 0.5 * (lo + hi);\n"
    "  }\n"
    "  float u = 1.0 - t;\n"
    "  float y = 3.0 * u * u * t * cb.y + 3.0 * u * t * t * cb.w + t * t * t;\n"
    "  return saturate(1.0 - y);\n"
    "}\n"
    "// A progressive blur's look at deviation target_px (whole-size pixels) from its levels: lv0 whole size, lv1..lv3\n"
    "// each Gaussian to sp^(j/k); under lv1's an exact 3x3 / 7x7 Gaussian of lv0 going over to lv1, above it between\n"
    "// the levels by the log of the deviation, at sp or more the top level itself\n"
    "float4 prog_pyr(float4 pos, float4 m0, float4 m1, float4 m2, float4 m3, float sp, float kf, float target_px) {\n"
    "  int ki = int(kf + 0.5);\n"
    "  if (target_px >= sp) {\n"
    "    if (ki <= 1) return lv1.SampleLevel(samp, clamp(pos.xy * m1.xy, m1.xy * 1.0, m1.zw), 0);\n"
    "    if (ki == 2) return lv2.SampleLevel(samp, clamp(pos.xy * m2.xy, m2.xy * 2.0, m2.zw), 0);\n"
    "    return lv3.SampleLevel(samp, clamp(pos.xy * m3.xy, m3.xy * 4.0, m3.zw), 0);\n"
    "  }\n"
    "  float sig1 = pow(sp, 1.0 / kf);\n"
    "  if (target_px <= sig1 || kf <= 1.05) {\n"
    "    float2 uv0_min = m0.xy * 0.5, uv0_max = m0.zw;\n"
    "    float2 c_uv = pos.xy * m0.xy;\n"
    "    float4 g_small;\n"
    "    if (target_px <= 0.01) {\n"
    "      g_small = lv0.SampleLevel(samp, clamp(c_uv, uv0_min, uv0_max), 0);\n"
    "    } else if (target_px <= 0.55) {\n"
    "      // Exact separable 3x3 Gaussian via 2x2 bilinear taps (center weight 0.5 split across +-o1)\n"
    "      float inv2 = -0.5 / (target_px * target_px);\n"
    "      float w1 = exp(inv2);\n"
    "      float o1 = w1 / (0.5 + w1);\n"
    "      float2 ox = float2(o1, 0.0) * m0.xy;\n"
    "      float2 oy = float2(0.0, o1) * m0.xy;\n"
    "      g_small = (lv0.SampleLevel(samp, clamp(c_uv - ox - oy, uv0_min, uv0_max), 0) +\n"
    "                 lv0.SampleLevel(samp, clamp(c_uv + ox - oy, uv0_min, uv0_max), 0) +\n"
    "                 lv0.SampleLevel(samp, clamp(c_uv - ox + oy, uv0_min, uv0_max), 0) +\n"
    "                 lv0.SampleLevel(samp, clamp(c_uv + ox + oy, uv0_min, uv0_max), 0)) * 0.25;\n"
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
    "      float ox[4] = {-o2, -o1, o1, o2};\n"
    "      float pw[4] = {p2, p1, p1, p2};\n"
    "      g_small = float4(0.0, 0.0, 0.0, 0.0);\n"
    "      [unroll] for (int iy = 0; iy < 4; iy++) {\n"
    "        float4 row = float4(0.0, 0.0, 0.0, 0.0);\n"
    "        float uy = clamp(c_uv.y + ox[iy] * m0.y, uv0_min.y, uv0_max.y);\n"
    "        [unroll] for (int ix = 0; ix < 4; ix++) {\n"
    "          float ux = clamp(c_uv.x + ox[ix] * m0.x, uv0_min.x, uv0_max.x);\n"
    "          row += lv0.SampleLevel(samp, float2(ux, uy), 0) * pw[ix];\n"
    "        }\n"
    "        g_small += row * pw[iy];\n"
    "      }\n"
    "    }\n"
    "    float blend_lo = min(1.1, sig1 * 0.45);\n"
    "    float bt = saturate((target_px - blend_lo) / max(sig1 - blend_lo, 1e-4));\n"
    "    float blend1 = bt > 0.0 ? pow(bt, 1.8) : 0.0;\n"
    "    if (blend1 > 0.0) {\n"
    "      float4 c_lv1 = lv1.SampleLevel(samp, clamp(pos.xy * m1.xy, m1.xy * 1.0, m1.zw), 0);\n"
    "      return lerp(g_small, c_lv1, blend1);\n"
    "    }\n"
    "    return g_small;\n"
    "  }\n"
    "  // three levels (k 3): lv2 at the soft core, 3.25 of 32 (mb_prog_level_px), between lv1 and lv3 by the log of the\n"
    "  // deviation, so a core of lv2 is a level itself, never lv1 mixed in\n"
    "  if (kf > 2.5) {\n"
    "    float sig2 = min(pow(sp, 2.0 / 3.0), max(sig1 * 1.35, sp * 0.1015625));\n"
    "    if (target_px <= sig2) {\n"
    "      return lerp(lv1.SampleLevel(samp, clamp(pos.xy * m1.xy, m1.xy * 1.0, m1.zw), 0), lv2.SampleLevel(samp, clamp(pos.xy * m2.xy, m2.xy * 2.0, m2.zw), 0), clamp(log(target_px / sig1) / max(log(sig2 / sig1), 1e-4), 0.0, 1.0));\n"
    "    }\n"
    "    return lerp(lv2.SampleLevel(samp, clamp(pos.xy * m2.xy, m2.xy * 2.0, m2.zw), 0), lv3.SampleLevel(samp, clamp(pos.xy * m3.xy, m3.xy * 4.0, m3.zw), 0), clamp(log(target_px / sig2) / max(log(sp / sig2), 1e-4), 0.0, 1.0));\n"
    "  }\n"
    "  float lv_u = clamp(1.0 + (kf - 1.0) * log(target_px / sig1) / max(log(sp / sig1), 1e-4), 1.0, kf);\n"
    "  int idx = min(int(floor(lv_u)), ki - 1);\n"
    "  if (idx < 0) idx = 0;\n"
    "  float f = lv_u - float(idx);\n"
    "  float4 c0, c1;\n"
    "  if (idx == 0) {\n"
    "    c0 = lv0.SampleLevel(samp, clamp(pos.xy * m0.xy, m0.xy * 0.5, m0.zw), 0);\n"
    "    c1 = lv1.SampleLevel(samp, clamp(pos.xy * m1.xy, m1.xy * 1.0, m1.zw), 0);\n"
    "  } else if (idx == 1) {\n"
    "    c0 = lv1.SampleLevel(samp, clamp(pos.xy * m1.xy, m1.xy * 1.0, m1.zw), 0);\n"
    "    c1 = lv2.SampleLevel(samp, clamp(pos.xy * m2.xy, m2.xy * 2.0, m2.zw), 0);\n"
    "  } else {\n"
    "    c0 = lv2.SampleLevel(samp, clamp(pos.xy * m2.xy, m2.xy * 2.0, m2.zw), 0);\n"
    "    c1 = lv3.SampleLevel(samp, clamp(pos.xy * m3.xy, m3.xy * 4.0, m3.zw), 0);\n"
    "  }\n"
    "  return lerp(c0, c1, f);\n"
    "}\n"
    "float4 fprog(float4 pos : SV_Position) : SV_Target {\n"
    "  if (pa.z > 4.5) {\n"
    "    float2 ts = pa.xy;\n"
    "    float2 lo = ts * 0.5, hi = pb.xy;\n"
    "    float4 cSharp;\n"
    "    float sg = pa.w;\n"
    "    if (sg > 0.3) {\n"
    "      float2 uv = pos.xy * ts;\n"
    "      float2 dir = pb.zw * ts;\n"
    "      float k = -0.5 / (sg * sg);\n"
    "      float4 o = lv0.SampleLevel(samp, clamp(uv, lo, hi), 0);\n"
    "      float wsum = 1.0;\n"
    "      int n = int(ceil(sg * 3.0));\n"
    "      [loop] for (int i = 1; i <= 64; i += 2) {\n"
    "        if (i > n) break;\n"
    "        float w1 = exp(float(i * i) * k), w2 = exp(float((i + 1) * (i + 1)) * k);\n"
    "        float w = w1 + w2;\n"
    "        float off = (float(i) * w1 + float(i + 1) * w2) / w;\n"
    "        o += (lv0.SampleLevel(samp, clamp(uv + dir * off, lo, hi), 0) + lv0.SampleLevel(samp, clamp(uv - dir * off, lo, hi), 0)) * w;\n"
    "        wsum += 2.0 * w;\n"
    "      }\n"
    "      cSharp = o / wsum;\n"
    "    } else if (pc[4].w > 0.001) {\n"
    "      float2 uv = pos.xy * ts;\n"
    "      float2 ox = float2(pc[4].w, 0.0) * ts;\n"
    "      float2 oy = float2(0.0, pc[4].w) * ts;\n"
    "      cSharp = (lv0.SampleLevel(samp, clamp(uv - ox - oy, lo, hi), 0) +\n"
    "                lv0.SampleLevel(samp, clamp(uv + ox - oy, lo, hi), 0) +\n"
    "                lv0.SampleLevel(samp, clamp(uv - ox + oy, lo, hi), 0) +\n"
    "                lv0.SampleLevel(samp, clamp(uv + ox + oy, lo, hi), 0)) * 0.25;\n"
    "    } else {\n"
    "      cSharp = lv0.SampleLevel(samp, clamp(pos.xy * ts, lo, hi), 0);\n"
    "    }\n"
    "    float4 cWide = lv3.SampleLevel(samp, clamp(pos.xy * pc[5].xy, pc[5].zw * 0.5, pc[4].xy), 0);\n"
    "    return lerp(cWide, cSharp, pc[4].z);\n"
    "  }\n"
    "  float2 p = pc[0].xy + pos.xy * pc[0].zw;\n"
    "  float ramp = 1.0;\n"
    "  if (pc[1].y != 0.0) ramp *= saturate((p.y - pc[1].x) / abs(pc[1].y));\n"
    "  if (pc[1].w != 0.0) ramp *= saturate((pc[1].z - p.y) / abs(pc[1].w));\n"
    "  if (pc[2].y != 0.0) ramp *= saturate((p.x - pc[2].x) / abs(pc[2].y));\n"
    "  if (pc[2].w != 0.0) ramp *= saturate((pc[2].z - p.x) / abs(pc[2].w));\n"
    "  float sp = max(pc[3].x, 1.0);\n"
    "  float kf = pc[3].y;\n"
    "  float4 m0 = pc[4], m1 = pc[5], m2 = pc[6], m3 = pc[7];\n"
    "  if (kf < 0.5) return lv0.SampleLevel(samp, clamp(pos.xy * m0.xy, m0.xy * 0.5, m0.zw), 0);\n"
    "  float r = saturate(ramp);\n"
    "  if (r <= 0.0) return lv0.SampleLevel(samp, clamp(pos.xy * m0.xy, m0.xy * 0.5, m0.zw), 0);\n"
    "  // UIScrollEdgeEffect.soft: the mask m, easeInEaseOut (0.52 smoothstep + 0.48 smootherstep, within 1/255), drives\n"
    "  // two Gaussians from the same levels, a core of 3.25/32 of the deviation (lv2 whole) under the whole deviation (lv3;\n"
    "  // with fewer levels sp sqrt(m)), the halo 0.60 m of it; whole (r 1) the core still shows: no seam where the ramp tops out\n"
    "  float m;\n"
    "  [branch] if (pc[3].z > 0.5) {\n"
    "    m = mb_prog_bezier(r, pc[8]);\n"
    "  } else {\n"
    "    float s3 = r * r * (3.0 - 2.0 * r);\n"
    "    float s5 = r * r * r * (r * (r * 6.0 - 15.0) + 10.0);\n"
    "    m = 0.52 * s3 + 0.48 * s5;\n"
    "  }\n"
    "  float core_px = sp * 0.1015625 * m;\n"
    "  float w_halo = 0.60 * m;\n"
    "  float4 c_core = prog_pyr(pos, m0, m1, m2, m3, sp, kf, core_px);\n"
    "  // (a branch, not ?:, which HLSL evaluates both sides of)\n"
    "  float4 c_halo;\n"
    "  [branch] if (kf > 2.5) c_halo = lv3.SampleLevel(samp, clamp(pos.xy * m3.xy, m3.xy * 4.0, m3.zw), 0);\n"
    "  else c_halo = prog_pyr(pos, m0, m1, m2, m3, sp, kf, sp * sqrt(m));\n"
    "  return lerp(c_core, c_halo, w_halo);\n"
    "}\n";

// Separate HLSL source for the lossless axis-aligned rect fast path (kept outside shader_src so baked shader keys stay intact).
static const char *rect_src =
    "cbuffer U : register(b0) { float2 vp; float scale; float inv_atlas; float2 origin; float2 _pad2; float blur_layer; float gamut_flags; };\n"
    "struct VOut { float4 pos : SV_Position; nointerpolation float4 rot : ROT;\n"
    "  nointerpolation float4 rect : INST0; nointerpolation float4 prm : INST1;\n"
    "  nointerpolation float4 color : INST2; nointerpolation float4 c2 : INST3;\n"
    "  nointerpolation float4 clip : INST4; nointerpolation float4 pd : INST5; nointerpolation float4 rc : INST6;\n"
    "  nointerpolation uint4 rs_ors : INST7; nointerpolation float4 rr : INST8;\n"
    "  nointerpolation float4 oclip : INST9; nointerpolation float4 orc : INST10;\n"
    "  float4 ramp : INST11; nointerpolation float4 fade_lengths : INST12; nointerpolation float4 rclip : INST13; };\n"
    "struct FOut { float4 c : SV_Target0; float4 w : SV_Target1; };\n"
    "// A point c in pixels at scale s, quantized to a 64th of one (damage scroll_shift.pion shift_q64): moved whole pixels,\n"
    "// it moves by exactly those, however c rounded in Float32, so a pixel is cut, covered and sampled the same. Left c * s\n"
    "// where 64ths of it would leave Float32's whole numbers (past 200000 px) or s is out of reason (no clip's 1e9 bounds).\n"
    "float mb_qpx(float c, float s) {\n"
    "  float p = c * s;\n"
    "  if (!(s >= 1.0e-3 && s <= 1.0e4 && abs(p) <= 200000.0)) return p;\n"
    "  return floor(p * 64.0 + 0.5) / 64.0;\n"
    "}\n"
    "FOut frect(VOut I) {\n"
    "  float2 p = I.pos.xy / scale + origin;\n"
    "  float2 fp = I.pos.xy + origin * scale;\n"
    "  float4 cq = float4(mb_qpx(I.clip.x, scale), mb_qpx(I.clip.y, scale), mb_qpx(I.clip.z, scale), mb_qpx(I.clip.w, scale));\n"
    "  if (fp.x < cq.x || fp.y < cq.y || fp.x > cq.z || fp.y > cq.w) discard;\n"
    "  float2 hs = I.rect.zw * 0.5;\n"
    "  float2 q = abs(blur_layer > 0.0 ? (I.pos.xy - I.rot.zw) / scale - hs : p - (I.rect.xy + hs)) - hs;\n"
    "  float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0);\n"
    "  float a = clamp(0.5 - d * scale, 0.0, 1.0);\n"
    "  FOut o;\n"
    "  o.c = (float4(I.color.rgb, 1.0) * I.color.a) * a;\n"
    "  o.w = o.c.aaaa;\n"
    "  return o;\n"
    "}\n";

// The kinds drawn by a pixel shader of their own: the shader with its kind fixed (ONE_KIND), so each is compiled to its
// kind's branch alone and a pixel of it is shaded with the registers that branch needs, not the most any kind's does
// (as Metal's: apple_render.m kind_pipe says what it saved there), what it draws the same to the byte. Compiled after
// the rest, on a thread of their own (WinD3DCore::kinds_thread), the device's own to make them on: until they are, the
// one for any kind draws every kind, the same pixels. Compiled cold (ignore_baked: baking them), they join the rest in
// one pool instead (win_d3d_core_init), so no batch waits on another's slowest shader.
#define MB_KIND_LIQUID_SINGLE 13
#define MB_KIND_LIQUID_REG 14
#define MB_KIND_LIQUID_CLEAR 15
#define MB_KINDS 16
static inline int has_own_ps(int kind) {
  return (kind >= 0 && kind <= 8) || kind == 10 || kind == 11 || kind == MB_KIND_LIQUID_SINGLE ||
         kind == MB_KIND_LIQUID_REG || kind == MB_KIND_LIQUID_CLEAR;
}
// Picks the narrowest single-liquid pixel shader for a homogeneous unmerged run [start, end):
// regular (all col.a >= 0.106, no bubble tail) -> MB_KIND_LIQUID_REG;
// clear   (all col.a <= 0.104, no bubble tail) -> MB_KIND_LIQUID_CLEAR;
// mixed, tail-bubble (pad_w < -0.5), or [0.104, 0.106] boundary -> MB_KIND_LIQUID_SINGLE.
static inline int liquid_single_kind(const float *f, int32_t start, int32_t end) {
  int all_reg = 1, all_clear = 1;
  for (int32_t j = start; j < end; j++) {
    const float *b = f + (size_t)j * MB_INST;
    if (b[23] < -0.5f) return MB_KIND_LIQUID_SINGLE;
    if (b[11] < 0.106f) all_reg = 0;
    if (b[11] > 0.104f) all_clear = 0;
    if (!all_reg && !all_clear) return MB_KIND_LIQUID_SINGLE;
  }
  return all_reg ? MB_KIND_LIQUID_REG : (all_clear ? MB_KIND_LIQUID_CLEAR : MB_KIND_LIQUID_SINGLE);
}
// The kinds with a pixel shader of their own, heaviest to compile first (the liquid ones and kind 6, then images'
// Catmull-Rom resampler, the light ones last): the order a pool of workers takes them in finishes soonest.
enum { KIND_PS_N = 14 };
static const int kind_ps_order[KIND_PS_N] = {6, MB_KIND_LIQUID_SINGLE, MB_KIND_LIQUID_REG, MB_KIND_LIQUID_CLEAR, 5, 8, 4,
                                             11, 10, 7, 3, 2, 1, 0};
static inline void kind_ps_defines(char (*ones)[8], D3D_SHADER_MACRO (*defines)[2]) {
  for (int i = 0; i < KIND_PS_N; i++) {
    snprintf(ones[i], sizeof ones[i], "%d", kind_ps_order[i]);
    defines[i][0] = {"ONE_KIND", ones[i]};
    defines[i][1] = {NULL, NULL};
  }
}

// Shaders taken from the baked table, from the disk cache and compiled at run time: a core's own, and a host's
// totals across the cores it has made (WinD3DCoreOpts::stats). A miss is a shader not baked where baked was required.
struct WinD3DShaderStats {
  volatile LONG baked_hits;
  volatile LONG disk_hits;
  volatile LONG runtime_compiles;
  volatile LONG baked_miss;
};

// What a core reads that is its host's to say. win_d3d_core_opts_from_env: as the process's environment says.
struct WinD3DCoreOpts {
  // The folder compiled bytecode is kept in ("": none). NULL: cache_dir_fn's, asked at the first shader not baked;
  // with neither, INVAR_SHADERS of the process's environment (%NAMES% in it expanded, its last folder made).
  const wchar_t *cache_dir;
  const wchar_t *(*cache_dir_fn)(void);
  // never take a shader from the baked table (INVAR_IGNORE_BAKED: baking them)
  bool ignore_baked;
  // a shader not baked is not compiled: counted as a miss (INVAR_REQUIRE_BAKED=1: the baked-only tests)
  bool require_baked;
  // true: the kinds' own pixel shaders made on the core's own thread after init returns (kinds_ready once they are);
  // false: made before init returns. Cold (ignore_baked) they are made with the rest in init either way.
  bool async_kinds;
  // counted into besides the core's own (NULL: none)
  WinD3DShaderStats *stats;
  // a host's own word to stop (non-zero: the kinds' pixel shaders made no further, and none started once it is said
  // before init ends), read atomically and never written: the host never touches the core from another thread to stop
  // it (NULL: none)
  const volatile LONG *external_stop;
};

struct WinD3DCore {
  // the device, held (AddRef'd) from init to release
  ID3D11Device *dev;
  ID3D11VertexShader *vs;
  ID3D11PixelShader *ps;
  // a ground's flat middle (bands.h mb_pieces)
  ID3D11PixelShader *ps_flat;
  // lossless fast path for axis-aligned solid/translucent rects (kind == 0)
  ID3D11PixelShader *rect_ps;
  // glass's passes over its copy of what is under it (packages/ui/src/glass.pion)
  ID3D11VertexShader *pvs;
  ID3D11PixelShader *pps, *edge_ps, *prog_ps, *ad_ps, *ad_peak_ps, *veil_ps, *under_ps;
  // the kinds' own pixel shaders (NULL: not made yet, or none: ps draws it); written by kinds_thread, read atomically
  ID3D11PixelShader *kps[MB_KINDS];
  HANDLE kinds_thread;
  volatile LONG kinds_stop;
  volatile LONG kinds_ready;
  ID3D11InputLayout *layout;
  ID3D11Buffer *ubuf, *pbuf, *gbuf, *ad_cb, *veil_cb;
  // what stands in a Texture2D slot nothing is bound to (an instance with no picture): 1 texel, clear
  ID3D11Texture2D *stand_tex;
  ID3D11ShaderResourceView *stand_srv;
  ID3D11SamplerState *sampler;
  ID3D11BlendState *blend, *blend_under, *blend_hole;
  ID3D11RasterizerState *raster, *raster_cut;
  volatile LONG baked_hits;
  volatile LONG disk_hits;
  volatile LONG runtime_compiles;
  volatile LONG baked_miss;
  // what the options said, the core's own copy (kinds_thread reads it after init has returned)
  bool ignore_baked;
  bool require_baked;
  WinD3DShaderStats *stats;
  const volatile LONG *external_stop;
  const wchar_t *(*cache_dir_fn)(void);
  bool cache_dir_env;
  INIT_ONCE cache_dir_once;
  wchar_t cache_dir[MAX_PATH * 2];
};

// Whether the kinds' pixel shaders are to be made no further: the core let go of, or its host said so.
static inline bool win_d3d_core_should_stop(WinD3DCore *c) {
  return InterlockedCompareExchange(&c->kinds_stop, 0, 0) != 0 ||
         (c->external_stop && InterlockedCompareExchange((volatile LONG *)c->external_stop, 0, 0) != 0);
}

enum { WIN_D3D_BAKED_HIT, WIN_D3D_DISK_HIT, WIN_D3D_RUNTIME_COMPILE, WIN_D3D_BAKED_MISS };

static inline void win_d3d_core_count(WinD3DCore *c, int what) {
  if (!c) return;
  volatile LONG *mine[4] = {&c->baked_hits, &c->disk_hits, &c->runtime_compiles, &c->baked_miss};
  InterlockedIncrement(mine[what]);
  if (c->stats) {
    volatile LONG *also[4] = {&c->stats->baked_hits, &c->stats->disk_hits, &c->stats->runtime_compiles,
                              &c->stats->baked_miss};
    InterlockedIncrement(also[what]);
  }
}

// `name` of the process's environment: its first character (0: unset or empty); *one: whether it is that alone.
static inline wchar_t win_d3d_core_env_first(const wchar_t *name, bool *one) {
  wchar_t v[2];
  DWORD n = GetEnvironmentVariableW(name, v, 2);
  if (one) *one = n == 1;
  if (n == 0) return 0;
  if (n == 1) return v[0];
  wchar_t *all = (wchar_t *)malloc((size_t)n * sizeof(wchar_t));
  if (!all) return 0;
  DWORD got = GetEnvironmentVariableW(name, all, n);
  wchar_t first = got > 0 && got < n ? all[0] : 0;
  free(all);
  return first;
}

// The options as the process's environment says them: INVAR_IGNORE_BAKED (set, not "0..."), INVAR_REQUIRE_BAKED
// ("1"), INVAR_SHADERS (the cache's folder); the kinds made on the core's own thread.
static inline void win_d3d_core_opts_from_env(WinD3DCoreOpts *o) {
  if (!o) return;
  memset(o, 0, sizeof *o);
  wchar_t ign = win_d3d_core_env_first(L"INVAR_IGNORE_BAKED", NULL);
  o->ignore_baked = ign != 0 && ign != L'0';
  bool one = false;
  o->require_baked = win_d3d_core_env_first(L"INVAR_REQUIRE_BAKED", &one) == L'1' && one;
  o->async_kinds = true;
}

// A shader's bytecode kept on disk once compiled (the core's cache_dir: an app's own folder, or the one its program
// says; a program that is neither, a demo, keeps none), so a run after the first takes it from there: compiling these
// at level 3 took 2.4 to 3.6 s of a window's start on a fast machine (measured on an RTX 5080's, 2026-11-13), all of it
// before the first frame. A file's name is of all it is compiled of (its source, entry, target, defines, the compiler's
// version and the level), so a changed shader, or another compiler, is compiled anew and kept beside the old, and
// programs that share a folder share what is the same. A file says how long its bytecode is and its hash before it:
// one cut short or damaged is deleted and compiled again, never handed to the device. One that cannot be read or
// written is compiled as before.
#include "win_shaders_baked.h"

struct ShaderKept {
  char magic[4];  // "MBSH"
  UINT32 size;
  UINT64 hash;
};

static inline UINT64 shader_fnv(const void *p, size_t n, UINT64 h) {
  const unsigned char *b = (const unsigned char *)p;
  for (size_t i = 0; i < n; i++) {
    h ^= b[i];
    h *= 1099511628211ULL;
  }
  return h;
}

static const UINT64 shader_fnv_start = 1469598103934665603ULL;

// The core's cache folder, found once, at its first shader not baked (the host's own, cache_dir_fn's, may make
// folders or read what a program says of itself: never asked of a core whose shaders are all baked).
static BOOL CALLBACK win_d3d_core_cache_dir_find(PINIT_ONCE, PVOID arg, PVOID *) {
  WinD3DCore *c = (WinD3DCore *)arg;
  wchar_t dir[MAX_PATH * 2] = L"";
  if (c->cache_dir_fn) {
    const wchar_t *got = c->cache_dir_fn();
    if (!got || !*got) return TRUE;
    size_t n = wcslen(got);
    if (n >= MAX_PATH * 2) return TRUE;
    memcpy(dir, got, (n + 1) * sizeof(wchar_t));
  } else if (c->cache_dir_env) {
    wchar_t said[MAX_PATH * 2];
    DWORD n = GetEnvironmentVariableW(L"INVAR_SHADERS", said, MAX_PATH * 2);
    if (n == 0 || n >= MAX_PATH * 2) return TRUE;
    n = ExpandEnvironmentStringsW(said, dir, MAX_PATH * 2);
    if (n == 0 || n > MAX_PATH * 2) return TRUE;
    // (its last folder made here; a said one's parents are the program's to have made)
    if (!CreateDirectoryW(dir, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) return TRUE;
  } else {
    return TRUE;
  }
  memcpy(c->cache_dir, dir, sizeof dir);
  return TRUE;
}

// Where the bytecode of `key` is kept (false: nowhere).
static inline bool shader_path(WinD3DCore *c, wchar_t *out, size_t cap, UINT64 key) {
  InitOnceExecuteOnce(&c->cache_dir_once, win_d3d_core_cache_dir_find, c, NULL);
  if (!*c->cache_dir) return false;
  int n = _snwprintf(out, cap, L"%ls\\%016llx.cso", c->cache_dir, (unsigned long long)key);
  return n > 0 && (size_t)n < cap;
}

// Local ID3DBlob for cached or baked bytecode so reading shaders never loads d3dcompiler_47.dll.
struct KeptBlob final : public ID3DBlob {
  LONG refs = 1;
  SIZE_T size = 0;
  void *bytes = NULL;
  static KeptBlob *made(SIZE_T n) {
    KeptBlob *b = new (std::nothrow) KeptBlob();
    if (!b) return NULL;
    b->bytes = malloc(n ? n : 1);
    if (!b->bytes) {
      delete b;
      return NULL;
    }
    b->size = n;
    return b;
  }
  ~KeptBlob() { free(bytes); }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void **out) override {
    if (!out) return E_POINTER;
    if (id == __uuidof(IUnknown) || id == __uuidof(ID3D10Blob)) {
      *out = static_cast<ID3DBlob *>(this);
      AddRef();
      return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs); }
  ULONG STDMETHODCALLTYPE Release() override {
    LONG n = InterlockedDecrement(&refs);
    if (!n) delete this;
    return (ULONG)n;
  }
  LPVOID STDMETHODCALLTYPE GetBufferPointer() override { return bytes; }
  SIZE_T STDMETHODCALLTYPE GetBufferSize() override { return size; }
};

// The bytecode kept at `path`, whole and as it was written; NULL (the file deleted where it is there and is not that).
static inline ID3DBlob *shader_kept(const wchar_t *path) {
  HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
  if (f == INVALID_HANDLE_VALUE) return NULL;
  ShaderKept head;
  LARGE_INTEGER size;
  ID3DBlob *blob = NULL;
  DWORD got = 0;
  bool ok = GetFileSizeEx(f, &size) && ReadFile(f, &head, sizeof head, &got, NULL) && got == sizeof head &&
            memcmp(head.magic, "MBSH", 4) == 0 && head.size > 0 && head.size < (64u << 20) &&
            size.QuadPart == (LONGLONG)sizeof head + (LONGLONG)head.size &&
            (blob = KeptBlob::made(head.size)) != NULL &&
            ReadFile(f, blob->GetBufferPointer(), head.size, &got, NULL) && got == head.size &&
            shader_fnv(blob->GetBufferPointer(), head.size, shader_fnv_start) == head.hash;
  CloseHandle(f);
  if (ok) return blob;
  if (blob) blob->Release();
  DeleteFileW(path);
  return NULL;
}

static inline void shader_keep(const wchar_t *path, ID3DBlob *code) {
  if (code->GetBufferSize() == 0 || code->GetBufferSize() >= (64u << 20)) return;
  // (written whole under another name and moved into place: a run reading it meanwhile reads none or all of it; the
  // name its thread's, the kinds' shaders being compiled on another: make_kinds)
  wchar_t part[MAX_PATH * 2 + 32];
  int n = _snwprintf(part, MAX_PATH * 2 + 32, L"%ls.%lu.%lu.part", path, GetCurrentProcessId(), GetCurrentThreadId());
  if (n < 0 || n >= MAX_PATH * 2 + 32) return;
  HANDLE f = CreateFileW(part, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
  if (f == INVALID_HANDLE_VALUE) return;
  ShaderKept head;
  memcpy(head.magic, "MBSH", 4);
  head.size = (UINT32)code->GetBufferSize();
  head.hash = shader_fnv(code->GetBufferPointer(), head.size, shader_fnv_start);
  DWORD put = 0;
  bool ok = WriteFile(f, &head, sizeof head, &put, NULL) && put == sizeof head &&
            WriteFile(f, code->GetBufferPointer(), head.size, &put, NULL) && put == head.size;
  CloseHandle(f);
  if (!ok || !MoveFileExW(part, path, MOVEFILE_REPLACE_EXISTING)) DeleteFileW(part);
}

static inline UINT64 shader_key(const char *entry, const char *target, const char *src, const D3D_SHADER_MACRO *defines) {
  UINT64 key = shader_fnv(src, strlen(src), shader_fnv_start);
  key = shader_fnv(entry, strlen(entry) + 1, key);
  key = shader_fnv(target, strlen(target) + 1, key);
  for (const D3D_SHADER_MACRO *d = defines; d && d->Name; d++) {
    key = shader_fnv(d->Name, strlen(d->Name) + 1, key);
    key = shader_fnv(d->Definition, strlen(d->Definition) + 1, key);
  }
  UINT32 made_by[2] = {D3D_COMPILER_VERSION, D3DCOMPILE_OPTIMIZATION_LEVEL3};
  return shader_fnv(made_by, sizeof made_by, key);
}

// The baked bytecode of `key` (NULL: none baked; counted as a baked hit of `c` where it is given).
static inline ID3DBlob *shader_from_baked(WinD3DCore *c, UINT64 key) {
  for (int i = 0; baked_shaders[i].code; i++) {
    if (baked_shaders[i].key != key) continue;
    ID3DBlob *blob = KeptBlob::made(baked_shaders[i].size);
    if (blob) {
      size_t made = 0, took = 0;
      const char *why = ud_inflate(
          baked_shaders[i].code, baked_shaders[i].zsize,
          (unsigned char *)blob->GetBufferPointer(), baked_shaders[i].size,
          &made, &took);
      if (!why && made == baked_shaders[i].size && took == baked_shaders[i].zsize) {
        win_d3d_core_count(c, WIN_D3D_BAKED_HIT);
        return blob;
      }
      fprintf(stderr, "baked shader %016llx: %s\n", (unsigned long long)key, why ? why : "size mismatch");
      blob->Release();
    }
  }
  return NULL;
}

static inline bool win_d3d_bake_log_timing(void) {
  wchar_t buf[8];
  DWORD n = GetEnvironmentVariableW(L"WIN_BAKE_LOG_TIMING", buf, 8);
  return n > 0 && n < 8 && buf[0] != L'0';
}

static inline ID3DBlob *compile_uncached(WinD3DCore *c, const char *entry, const char *target, const char *src,
                                         const D3D_SHADER_MACRO *defines, UINT64 key) {
  // (some specialized shaders are optional in the host: a baked-only run fails on those misses too)
  if (c->require_baked) {
    fprintf(stderr, "missing baked shader: %s %s key=%016llx\n", entry, target, (unsigned long long)key);
    win_d3d_core_count(c, WIN_D3D_BAKED_MISS);
    return NULL;
  }
  wchar_t path[MAX_PATH * 2 + 32];
  bool kept = shader_path(c, path, MAX_PATH * 2, key);
  if (kept) {
    ID3DBlob *was = shader_kept(path);
    if (was) {
      win_d3d_core_count(c, WIN_D3D_DISK_HIT);
      return was;
    }
  }
  bool log_timing = win_d3d_bake_log_timing();
  LARGE_INTEGER qpc_freq = {}, qpc_t0 = {}, qpc_t1 = {};
  if (log_timing) {
    QueryPerformanceFrequency(&qpc_freq);
    QueryPerformanceCounter(&qpc_t0);
  }
  ID3DBlob *code = NULL, *err = NULL;
  HRESULT hr = D3DCompile(src, strlen(src), "invar", defines, NULL, entry, target,
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
  if (log_timing) {
    QueryPerformanceCounter(&qpc_t1);
    double ms = qpc_freq.QuadPart > 0
                    ? (double)(qpc_t1.QuadPart - qpc_t0.QuadPart) * 1000.0 / (double)qpc_freq.QuadPart
                    : 0.0;
    const char *one_kind = "all";
    if (defines) {
      for (const D3D_SHADER_MACRO *m = defines; m->Name; m++) {
        if (strcmp(m->Name, "ONE_KIND") == 0 && m->Definition) {
          one_kind = m->Definition;
          break;
        }
      }
    }
    fprintf(stdout, "shader_timing entry=%s target=%s one_kind=%s key=%016llx ms=%.1f bytes=%zu\n",
            entry, target, one_kind, (unsigned long long)key, ms, code ? code->GetBufferSize() : (size_t)0);
    fflush(stdout);
  }
  if (FAILED(hr)) fprintf(stderr, "shader %s: %s\n", entry, err ? (char *)err->GetBufferPointer() : "?");
  if (err) err->Release();
  if (code) {
    win_d3d_core_count(c, WIN_D3D_RUNTIME_COMPILE);
    if (kept) shader_keep(path, code);
  }
  return code;
}

struct ShaderSpec {
  const char *entry;
  const char *target;
  const char *src;
  const D3D_SHADER_MACRO *defines;
};

struct ShaderBatch {
  WinD3DCore *c;
  const ShaderSpec *specs;
  const UINT64 *keys;
  ID3DBlob **out;
  int n;
  volatile LONG next;
};

static DWORD WINAPI compile_batch_worker(void *arg) {
  ShaderBatch *b = (ShaderBatch *)arg;
  for (;;) {
    LONG i = InterlockedIncrement(&b->next) - 1;
    if (i >= b->n) break;
    if (b->out[i]) continue;
    b->out[i] = compile_uncached(b->c, b->specs[i].entry, b->specs[i].target, b->specs[i].src,
                                 b->specs[i].defines, b->keys[i]);
  }
  return 0;
}

static inline int shader_compile_workers(int needed) {
  if (needed <= 1) return 1;
  SYSTEM_INFO si;
  GetSystemInfo(&si);
  int w = (int)si.dwNumberOfProcessors;
  if (w > 16) w = 16;
  if (w > needed) w = needed;
  return w < 1 ? 1 : w;
}

// Compile a batch of independent shaders: fast sequential lookup when all hit the baked table
// (zero thread overhead), or parallel D3DCompile across up to 16 CPU cores on cold misses, taken in the order given
// (heaviest first: the longest compile starts at once, the light ones fill the cores' tails).
static inline void compile_batch(WinD3DCore *c, const ShaderSpec *specs, ID3DBlob **out, int n) {
  enum { MAX_BATCH = 32 };
  for (int off = 0; off < n; off += MAX_BATCH) {
    int count = n - off;
    if (count > MAX_BATCH) count = MAX_BATCH;
    UINT64 keys[MAX_BATCH];
    int missing = 0;
    for (int i = 0; i < count; i++) {
      const ShaderSpec &sp = specs[off + i];
      keys[i] = shader_key(sp.entry, sp.target, sp.src, sp.defines);
      out[off + i] = c->ignore_baked ? NULL : shader_from_baked(c, keys[i]);
      if (!out[off + i]) missing++;
    }
    if (!missing) continue;
    // Resolve the cache folder once on the calling thread before spawning workers so the host's is never raced.
    InitOnceExecuteOnce(&c->cache_dir_once, win_d3d_core_cache_dir_find, c, NULL);
    int workers = shader_compile_workers(missing);
    ShaderBatch batch = {c, specs + off, keys, out + off, count, 0};
    HANDLE helpers[15];
    int spawned = 0;
    for (int w = 1; w < workers; w++) {
      HANDLE h = CreateThread(NULL, 0, compile_batch_worker, &batch, 0, NULL);
      if (h) helpers[spawned++] = h;
    }
    compile_batch_worker(&batch);
    if (spawned > 0) {
      WaitForMultipleObjects((DWORD)spawned, helpers, TRUE, INFINITE);
      for (int w = 0; w < spawned; w++) CloseHandle(helpers[w]);
    }
  }
}

struct KindsBatch {
  WinD3DCore *c;
  const int *order;
  const UINT64 *keys;
  const D3D_SHADER_MACRO (*defines)[2];
  int n;
  volatile LONG next;
  // a worker stopped before the batch was done (the kinds not all made: kinds_ready not said)
  volatile LONG stopped;
};

static inline void publish_kind_blob(WinD3DCore *c, int k, ID3DBlob *code) {
  if (!code) return;
  ID3D11PixelShader *s = NULL;
  if (SUCCEEDED(c->dev->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), NULL, &s)))
    InterlockedExchangePointer((PVOID *)&c->kps[k], s);
  code->Release();
}

static DWORD WINAPI make_kinds_worker(void *arg) {
  KindsBatch *b = (KindsBatch *)arg;
  WinD3DCore *c = b->c;
  for (;;) {
    if (win_d3d_core_should_stop(c)) {
      InterlockedExchange(&b->stopped, 1);
      break;
    }
    LONG i = InterlockedIncrement(&b->next) - 1;
    if (i >= b->n) break;
    int k = b->order[i];
    if (!has_own_ps(k)) continue;
    if (InterlockedCompareExchangePointer((PVOID *)&c->kps[k], NULL, NULL)) continue;
    ID3DBlob *code = compile_uncached(c, "fmain", "ps_4_0", shader_src, b->defines[i], b->keys[i]);
    if (win_d3d_core_should_stop(c)) {
      if (code) code->Release();
      InterlockedExchange(&b->stopped, 1);
      break;
    }
    publish_kind_blob(c, k, code);
  }
  return 0;
}

static DWORD WINAPI make_kinds(void *arg) {
  WinD3DCore *c = (WinD3DCore *)arg;
  // Heaviest first, each shader published as soon as it is ready.
  enum { N = KIND_PS_N };
  char ones[N][8];
  D3D_SHADER_MACRO defines[N][2];
  UINT64 keys[N];
  kind_ps_defines(ones, defines);
  int missing = 0;
  for (int i = 0; i < N; i++) {
    if (win_d3d_core_should_stop(c)) return 0;
    int k = kind_ps_order[i];
    keys[i] = shader_key("fmain", "ps_4_0", shader_src, defines[i]);
    if (!has_own_ps(k)) continue;
    ID3DBlob *blob = c->ignore_baked ? NULL : shader_from_baked(c, keys[i]);
    if (blob) {
      if (win_d3d_core_should_stop(c)) {
        blob->Release();
        return 0;
      }
      publish_kind_blob(c, k, blob);
    } else {
      missing++;
    }
  }
  if (win_d3d_core_should_stop(c)) return 0;
  if (missing > 0) {
    InitOnceExecuteOnce(&c->cache_dir_once, win_d3d_core_cache_dir_find, c, NULL);
    int workers = shader_compile_workers(missing);
    KindsBatch batch = {c, kind_ps_order, keys, defines, N, 0, 0};
    HANDLE helpers[15];
    int spawned = 0;
    for (int w = 1; w < workers; w++) {
      HANDLE h = CreateThread(NULL, 0, make_kinds_worker, &batch, 0, NULL);
      if (h) helpers[spawned++] = h;
    }
    make_kinds_worker(&batch);
    if (spawned > 0) {
      WaitForMultipleObjects((DWORD)spawned, helpers, TRUE, INFINITE);
      for (int w = 0; w < spawned; w++) CloseHandle(helpers[w]);
    }
    if (InterlockedCompareExchange(&batch.stopped, 0, 0)) return 0;
  }
  if (!win_d3d_core_should_stop(c)) InterlockedExchange(&c->kinds_ready, 1);
  return 0;
}

// The pixel shader that draws a run of instances of `kind` (the one for any kind until the kind's own is made).
static inline ID3D11PixelShader *win_d3d_core_kind_ps(WinD3DCore *c, int kind) {
  if (!has_own_ps(kind)) return c->ps;
  ID3D11PixelShader *s = (ID3D11PixelShader *)InterlockedCompareExchangePointer((PVOID *)&c->kps[kind], NULL, NULL);
  return s ? s : c->ps;
}

static const int CORE_SHADER_N = 12;
static inline const ShaderSpec *core_shader_specs(void) {
  static const ShaderSpec specs[CORE_SHADER_N] = {
      {"vmain", "vs_4_0", shader_src, NULL},
      {"fmain", "ps_4_0", shader_src, NULL},
      {"fflat", "ps_4_0", shader_src, NULL},
      {"vpost", "vs_4_0", post_src, NULL},
      {"fpost", "ps_4_0", post_src, NULL},
      {"fedge", "ps_4_0", edge_src, NULL},
      {"fprog", "ps_4_0", prog_src, NULL},
      {"fad", "ps_4_0", ad_src, NULL},
      {"fad_peak", "ps_4_0", ad_peak_src, NULL},
      {"fveil", "ps_4_0", shader_src, NULL},
      {"funder", "ps_4_0", under_src, NULL},
      {"frect", "ps_4_0", rect_src, NULL},
  };
  return specs;
}

static inline void win_d3d_core_dump_shader_inputs(FILE *f) {
  if (!f) return;
  fprintf(f, "invar-win-shader-inputs-v1\n");
  fprintf(f, "compiler=%u opt=%u kind_n=%d order=",
          (unsigned)D3D_COMPILER_VERSION,
          (unsigned)D3DCOMPILE_OPTIMIZATION_LEVEL3,
          (int)KIND_PS_N);
  for (int i = 0; i < KIND_PS_N; i++) {
    fprintf(f, "%s%d", i ? "," : "", kind_ps_order[i]);
  }
  fprintf(f, "\n");
  const ShaderSpec *specs = core_shader_specs();
  for (int i = 0; i < CORE_SHADER_N; i++) {
    size_t len = strlen(specs[i].src);
    UINT64 key = shader_key(specs[i].entry, specs[i].target, specs[i].src, specs[i].defines);
    fprintf(f, "core[%d] entry=%s target=%s key=%016llx len=%zu\n",
            i, specs[i].entry, specs[i].target, (unsigned long long)key, len);
    fwrite(specs[i].src, 1, len, f);
    fputc('\n', f);
  }
  char kind_ones[KIND_PS_N][8];
  D3D_SHADER_MACRO kind_defines[KIND_PS_N][2];
  kind_ps_defines(kind_ones, kind_defines);
  for (int i = 0; i < KIND_PS_N; i++) {
    UINT64 key = shader_key("fmain", "ps_4_0", shader_src, kind_defines[i]);
    fprintf(f, "kind[%d] kind=%d %s=%s key=%016llx\n",
            i, kind_ps_order[i],
            kind_defines[i][0].Name, kind_defines[i][0].Definition,
            (unsigned long long)key);
  }
}

// The kinds' thread stopped (the shader it is compiling let go of, none published after) and waited for.
static inline void win_d3d_core_join_kinds(WinD3DCore *c) {
  if (!c || !c->kinds_thread) return;
  InterlockedExchange(&c->kinds_stop, 1);
  WaitForSingleObject(c->kinds_thread, INFINITE);
  CloseHandle(c->kinds_thread);
  c->kinds_thread = NULL;
}

// The kinds' thread waited for to finish making them all (`close`: its handle let go of too).
static inline void win_d3d_core_wait_kinds(WinD3DCore *c, bool close) {
  if (!c || !c->kinds_thread) return;
  WaitForSingleObject(c->kinds_thread, INFINITE);
  if (close) {
    CloseHandle(c->kinds_thread);
    c->kinds_thread = NULL;
  }
}

#define WIN_D3D_CORE_LET_GO(x) \
  do {                         \
    if (x) {                   \
      (x)->Release();          \
      (x) = NULL;              \
    }                          \
  } while (0)

// Everything the core made let go of, the device last, after its kinds' thread is stopped and done; the core zeroed.
// Again, or on a core never made (zeroed), it does nothing.
static inline void win_d3d_core_release(WinD3DCore *c) {
  if (!c) return;
  win_d3d_core_join_kinds(c);
  for (int k = 0; k < MB_KINDS; k++) WIN_D3D_CORE_LET_GO(c->kps[k]);
  WIN_D3D_CORE_LET_GO(c->rect_ps);
  WIN_D3D_CORE_LET_GO(c->under_ps);
  WIN_D3D_CORE_LET_GO(c->prog_ps);
  WIN_D3D_CORE_LET_GO(c->ad_ps);
  WIN_D3D_CORE_LET_GO(c->ad_peak_ps);
  WIN_D3D_CORE_LET_GO(c->veil_ps);
  WIN_D3D_CORE_LET_GO(c->edge_ps);
  WIN_D3D_CORE_LET_GO(c->pps);
  WIN_D3D_CORE_LET_GO(c->pvs);
  WIN_D3D_CORE_LET_GO(c->raster_cut);
  WIN_D3D_CORE_LET_GO(c->raster);
  WIN_D3D_CORE_LET_GO(c->blend_under);
  WIN_D3D_CORE_LET_GO(c->blend_hole);
  WIN_D3D_CORE_LET_GO(c->blend);
  WIN_D3D_CORE_LET_GO(c->sampler);
  WIN_D3D_CORE_LET_GO(c->stand_srv);
  WIN_D3D_CORE_LET_GO(c->stand_tex);
  WIN_D3D_CORE_LET_GO(c->ad_cb);
  WIN_D3D_CORE_LET_GO(c->veil_cb);
  WIN_D3D_CORE_LET_GO(c->gbuf);
  WIN_D3D_CORE_LET_GO(c->pbuf);
  WIN_D3D_CORE_LET_GO(c->ubuf);
  WIN_D3D_CORE_LET_GO(c->layout);
  WIN_D3D_CORE_LET_GO(c->ps_flat);
  WIN_D3D_CORE_LET_GO(c->ps);
  WIN_D3D_CORE_LET_GO(c->vs);
  WIN_D3D_CORE_LET_GO(c->dev);
  memset((void *)c, 0, sizeof *c);
}

// A pixel shader of `code` made on the core's device (NULL: none made); `code` let go of.
static inline ID3D11PixelShader *win_d3d_core_ps_of(WinD3DCore *c, ID3DBlob *code) {
  if (!code) return NULL;
  ID3D11PixelShader *s = NULL;
  if (FAILED(c->dev->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), NULL, &s))) s = NULL;
  code->Release();
  return s;
}

// The shaders and states made on `dev` (held until win_d3d_core_release); `opts` NULL: as the environment says
// (win_d3d_core_opts_from_env). What `c` held before is let go of first (`dev` taken before, so it may be the one `c`
// held, however many else hold it). False: nothing is held (`dev` NULL, or a failure along the way, which lets go of
// what was made, the device too).
static inline bool win_d3d_core_init(WinD3DCore *c, ID3D11Device *dev, const WinD3DCoreOpts *opts) {
  if (!c) return false;
  if (dev) dev->AddRef();
  win_d3d_core_release(c);
  if (!dev) return false;
  c->dev = dev;
  WinD3DCoreOpts env;
  if (!opts) {
    win_d3d_core_opts_from_env(&env);
    opts = &env;
  }
  c->ignore_baked = opts->ignore_baked;
  c->require_baked = opts->require_baked;
  c->stats = opts->stats;
  c->external_stop = opts->external_stop;
  if (opts->cache_dir) {
    size_t n = wcslen(opts->cache_dir);
    if (n < MAX_PATH * 2) memcpy(c->cache_dir, opts->cache_dir, (n + 1) * sizeof(wchar_t));
  } else if (opts->cache_dir_fn) {
    c->cache_dir_fn = opts->cache_dir_fn;
  } else {
    c->cache_dir_env = true;
  }

  const ShaderSpec *specs = core_shader_specs();
  ID3DBlob *blobs[12] = {};
  // The kinds' own pixel shaders (kind_ps_order's), when compiled here; their defines live through compile_batch.
  ID3DBlob *kind_blobs[KIND_PS_N] = {};
  char kind_ones[KIND_PS_N][8];
  D3D_SHADER_MACRO kind_defines[KIND_PS_N][2];
  // Cold (ignore_baked, as baking them is): all 26 in one pool, heaviest first, so no batch waits on another's
  // slowest shader and every core stays busy to the end. Otherwise the 12 here (all baked: no thread at all) and the
  // kinds after (make_kinds).
  bool cold = c->ignore_baked;
  if (cold) {
    // < 12: specs[i]; else kind_ps_order[i - 12]'s
    static const signed char cold_order[12 + KIND_PS_N] = {
        1, 12 + 0, 12 + 1, 12 + 2, 12 + 3,   // fmain, kinds 6 and the three liquid ones
        2, 9, 12 + 4, 12 + 5, 12 + 6, 0,     // fflat, fveil, kinds 5, 8, 4, vmain
        12 + 7, 12 + 8, 12 + 9, 12 + 10,     // kinds 11, 10, 7, 3
        12 + 11, 12 + 12, 12 + 13,           // kinds 2, 1, 0
        4, 5, 6, 7, 8, 3, 10, 11,            // fpost, fedge, fprog, fad, fad_peak, vpost, funder, frect
    };
    enum { ALL = 12 + KIND_PS_N };
    kind_ps_defines(kind_ones, kind_defines);
    ShaderSpec all_specs[ALL];
    ID3DBlob *all_blobs[ALL] = {};
    for (int j = 0; j < ALL; j++) {
      int s = cold_order[j];
      if (s < 12) {
        all_specs[j] = specs[s];
      } else {
        ShaderSpec ks = {"fmain", "ps_4_0", shader_src, kind_defines[s - 12]};
        all_specs[j] = ks;
      }
    }
    compile_batch(c, all_specs, all_blobs, ALL);
    for (int j = 0; j < ALL; j++) {
      int s = cold_order[j];
      if (s < 12)
        blobs[s] = all_blobs[j];
      else
        kind_blobs[s - 12] = all_blobs[j];
    }
  } else {
    compile_batch(c, specs, blobs, 12);
  }
  ID3DBlob *vcode = blobs[0], *pcode = blobs[1], *fcode = blobs[2];
  if (!vcode || !pcode || !fcode) {
    fprintf(stderr, "win_render: core shader compile failed (vmain=%p fmain=%p fflat=%p)\n",
            (void *)vcode, (void *)pcode, (void *)fcode);
    for (int i = 0; i < 12; i++) {
      if (blobs[i]) blobs[i]->Release();
    }
    for (int i = 0; i < KIND_PS_N; i++) {
      if (kind_blobs[i]) kind_blobs[i]->Release();
    }
    win_d3d_core_release(c);
    return false;
  }
  HRESULT hr_vs = dev->CreateVertexShader(vcode->GetBufferPointer(), vcode->GetBufferSize(), NULL, &c->vs);
  HRESULT hr_ps = dev->CreatePixelShader(pcode->GetBufferPointer(), pcode->GetBufferSize(), NULL, &c->ps);
  HRESULT hr_pf = dev->CreatePixelShader(fcode->GetBufferPointer(), fcode->GetBufferSize(), NULL, &c->ps_flat);
  fcode->Release();
  // the instance's sixteen float4s (scene.pion): rect, p, color, c2, its square cut, pad, its rounded rect's corners'
  // radii, how smooth, how it is turned, a box's corners' radii, the second rounded rect's rect, corners' radii and how
  // smooth, how it fades down and across, its rounded rect's rect
  // (vs_4_0 takes 16 inputs, SV_VertexID one of them: the corners' smoothness of both rounded rects, 28-31 and 48-51,
  // ride packed in 28-31 as snorm16 pairs (win_pack_insts), 48-51 not read)
  D3D11_INPUT_ELEMENT_DESC el[15];
  for (UINT i = 0; i < 15; i++)
    el[i] = {"INST", i, i == 7 ? DXGI_FORMAT_R32G32B32A32_UINT : DXGI_FORMAT_R32G32B32A32_FLOAT, 0,
             (i < 12 ? i : i + 1) * 16, D3D11_INPUT_PER_INSTANCE_DATA, 1};
  HRESULT hr_il = dev->CreateInputLayout(el, 15, vcode->GetBufferPointer(), vcode->GetBufferSize(), &c->layout);
  vcode->Release();
  pcode->Release();
  if (FAILED(hr_vs) || !c->vs || FAILED(hr_ps) || !c->ps || FAILED(hr_pf) || !c->ps_flat || FAILED(hr_il) ||
      !c->layout) {
    fprintf(stderr, "win_render: core shader/input-layout creation failed (vs=0x%lx ps=0x%lx flat=0x%lx layout=0x%lx)\n",
            (unsigned long)hr_vs, (unsigned long)hr_ps, (unsigned long)hr_pf, (unsigned long)hr_il);
    for (int i = 3; i < 12; i++) {
      if (blobs[i]) blobs[i]->Release();
    }
    for (int i = 0; i < KIND_PS_N; i++) {
      if (kind_blobs[i]) kind_blobs[i]->Release();
    }
    win_d3d_core_release(c);
    return false;
  }
  // (each blob let go of as it is published: none left for a later failure to leak)
  for (int i = 0; i < KIND_PS_N; i++) {
    publish_kind_blob(c, kind_ps_order[i], kind_blobs[i]);
    kind_blobs[i] = NULL;
  }
  ID3DBlob *pv = blobs[3];
  if (pv) {
    if (FAILED(dev->CreateVertexShader(pv->GetBufferPointer(), pv->GetBufferSize(), NULL, &c->pvs)))
      c->pvs = NULL;
    pv->Release();
  } else {
    fprintf(stderr, "win_render: vpost shader compile failed\n");
  }
  if (!blobs[4]) fprintf(stderr, "win_render: fpost shader compile failed\n");
  c->pps = win_d3d_core_ps_of(c, blobs[4]);
  if (!blobs[5]) fprintf(stderr, "win_render: fedge shader compile failed\n");
  c->edge_ps = win_d3d_core_ps_of(c, blobs[5]);
  c->prog_ps = win_d3d_core_ps_of(c, blobs[6]);
  c->ad_ps = win_d3d_core_ps_of(c, blobs[7]);
  c->ad_peak_ps = win_d3d_core_ps_of(c, blobs[8]);
  // (none: bare adaptive words picked anew each frame, not eased, veil_run_updates)
  c->veil_ps = win_d3d_core_ps_of(c, blobs[9]);
  c->under_ps = win_d3d_core_ps_of(c, blobs[10]);
  c->rect_ps = win_d3d_core_ps_of(c, blobs[11]);

  D3D11_BUFFER_DESC ud = {48, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
  HRESULT hr_ub = dev->CreateBuffer(&ud, NULL, &c->ubuf);
  D3D11_BUFFER_DESC pd = {32 + sizeof(MBContained), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
  HRESULT hr_pb = dev->CreateBuffer(&pd, NULL, &c->pbuf);
  D3D11_BUFFER_DESC gd = {(UINT)sizeof(GU), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
  HRESULT hr_gb = dev->CreateBuffer(&gd, NULL, &c->gbuf);
  D3D11_BUFFER_DESC adbd = {64, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
  HRESULT hr_ab = dev->CreateBuffer(&adbd, NULL, &c->ad_cb);
  D3D11_BUFFER_DESC vlbd = {48, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
  if (FAILED(dev->CreateBuffer(&vlbd, NULL, &c->veil_cb))) c->veil_cb = NULL;
  if (FAILED(hr_ub) || !c->ubuf || FAILED(hr_pb) || !c->pbuf || FAILED(hr_gb) || !c->gbuf || FAILED(hr_ab) ||
      !c->ad_cb) {
    fprintf(stderr, "win_render: constant buffer creation failed\n");
    win_d3d_core_release(c);
    return false;
  }
  {
    D3D11_TEXTURE2D_DESC sd = {};
    sd.Width = sd.Height = 1;
    sd.MipLevels = sd.ArraySize = 1;
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.Usage = D3D11_USAGE_DEFAULT;
    sd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    static const uint32_t clear_texel = 0;
    D3D11_SUBRESOURCE_DATA init = {&clear_texel, 4, 4};
    HRESULT hr_st = dev->CreateTexture2D(&sd, &init, &c->stand_tex);
    HRESULT hr_ss =
        SUCCEEDED(hr_st) && c->stand_tex ? dev->CreateShaderResourceView(c->stand_tex, NULL, &c->stand_srv) : E_FAIL;
    if (FAILED(hr_st) || !c->stand_tex || FAILED(hr_ss) || !c->stand_srv) {
      fprintf(stderr, "win_render: stand-in texture/SRV creation failed\n");
      win_d3d_core_release(c);
      return false;
    }
  }

  D3D11_SAMPLER_DESC smp = {};
  smp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  smp.MaxLOD = D3D11_FLOAT32_MAX;
  HRESULT hr_smp = dev->CreateSamplerState(&smp, &c->sampler);

  // premultiplied alpha, as on Metal and GLES
  D3D11_BLEND_DESC bd = {};
  D3D11_RENDER_TARGET_BLEND_DESC &b = bd.RenderTarget[0];
  b.BlendEnable = TRUE;
  b.SrcBlend = b.SrcBlendAlpha = D3D11_BLEND_ONE;
  b.DestBlend = D3D11_BLEND_INV_SRC1_COLOR;
  b.DestBlendAlpha = D3D11_BLEND_INV_SRC1_ALPHA;
  b.BlendOp = b.BlendOpAlpha = D3D11_BLEND_OP_ADD;
  b.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  HRESULT hr_bl = dev->CreateBlendState(&bd, &c->blend);

  // Porter-Duff DST_OVER: fill transparent stream holes in glass captures without overwriting opaque UI.
  D3D11_BLEND_DESC bdu = {};
  D3D11_RENDER_TARGET_BLEND_DESC &bu = bdu.RenderTarget[0];
  bu.BlendEnable = TRUE;
  bu.SrcBlend = D3D11_BLEND_INV_DEST_ALPHA;
  bu.DestBlend = D3D11_BLEND_ONE;
  bu.BlendOp = D3D11_BLEND_OP_ADD;
  bu.SrcBlendAlpha = D3D11_BLEND_INV_DEST_ALPHA;
  bu.DestBlendAlpha = D3D11_BLEND_ONE;
  bu.BlendOpAlpha = D3D11_BLEND_OP_ADD;
  bu.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  if (FAILED(dev->CreateBlendState(&bdu, &c->blend_under))) c->blend_under = NULL;

  // Porter-Duff DST_OUT: a native view's hole (kind 9) takes its cover out of what is under it, its edge antialiased
  D3D11_BLEND_DESC bdh = {};
  D3D11_RENDER_TARGET_BLEND_DESC &bh = bdh.RenderTarget[0];
  bh.BlendEnable = TRUE;
  bh.SrcBlend = bh.SrcBlendAlpha = D3D11_BLEND_ZERO;
  bh.DestBlend = bh.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
  bh.BlendOp = bh.BlendOpAlpha = D3D11_BLEND_OP_ADD;
  bh.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  HRESULT hr_bh = dev->CreateBlendState(&bdh, &c->blend_hole);

  D3D11_RASTERIZER_DESC rd = {};
  rd.FillMode = D3D11_FILL_SOLID;
  rd.CullMode = D3D11_CULL_NONE;
  rd.DepthClipEnable = TRUE;
  HRESULT hr_rs = dev->CreateRasterizerState(&rd, &c->raster);
  // (a part drawn again: cut to it)
  rd.ScissorEnable = TRUE;
  HRESULT hr_rc = dev->CreateRasterizerState(&rd, &c->raster_cut);
  if (FAILED(hr_smp) || !c->sampler || FAILED(hr_bl) || !c->blend || FAILED(hr_bh) || !c->blend_hole ||
      FAILED(hr_rs) || !c->raster || FAILED(hr_rc) || !c->raster_cut) {
    fprintf(stderr, "win_render: sampler/blend/rasterizer state creation failed\n");
    win_d3d_core_release(c);
    return false;
  }
  InterlockedExchange(&c->kinds_stop, 0);
  // (told to stop before they were begun: none made, kinds_ready left 0, the one for any kind draws them)
  if (cold)
    InterlockedExchange(&c->kinds_ready, 1);
  else if (!win_d3d_core_should_stop(c) && opts->async_kinds)
    c->kinds_thread = CreateThread(NULL, 0, make_kinds, c, 0, NULL);
  else if (!win_d3d_core_should_stop(c))
    make_kinds(c);
  return true;
}

#endif  // INVAR_WIN_D3D_CORE_H
