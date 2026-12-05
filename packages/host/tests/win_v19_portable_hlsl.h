// Shared portable GLSL -> HLSL fixture for win_render_test.cpp V19-Custom-Shader-PingPong.
// V19_PORTABLE_HLSL_1 and V19_PORTABLE_HLSL_2 are the exact byte-for-byte output of
// `ui::ShaderSource::portable(V19_PORTABLE_GLSL_{1,2}).hlsl()`, locked directly against
// this file on disk by `packages/film/src/film_test.pion` (which also compiles and renders
// both passes on Metal/GLES3; `packages/ui/src/shader_test.pion` carries a GPU-free copy).
#ifndef INVAR_WIN_V19_PORTABLE_HLSL_H
#define INVAR_WIN_V19_PORTABLE_HLSL_H

static const char *V19_PORTABLE_GLSL_1 =
// BEGIN V19_PORTABLE_GLSL_1
    "vec4 invar_frag(vec2 uv) {\n"
    "  vec2 z = vec2(uv.x, uv.y);\n"
    "  return vec4(-0.5, 0.25, z.x, z.y);\n"
    "}\n"
// END V19_PORTABLE_GLSL_1
;

static const char *V19_PORTABLE_HLSL_1 =
// BEGIN V19_PORTABLE_HLSL_1
    "float4 invar_frag(float2 uv) {\n"
    "  float2 z = _iv_v2(uv.x, uv.y);\n"
    "  return _iv_v4(-0.5, 0.25, z.x, z.y);\n"
    "}\n"
// END V19_PORTABLE_HLSL_1
;

static const char *V19_PORTABLE_GLSL_2 =
// BEGIN V19_PORTABLE_GLSL_2
    "const float H_BIAS = 1.0;\n"
    "float v19_wrap(float x) {\n"
    "  float m = mod(x + 2.0, 2.0);\n"
    "  return mix(m, fract(m), 0.0);\n"
    "}\n"
    "vec4 invar_frag(vec2 uv) {\n"
    "  vec4 p = invar_tex0(uv);\n"
    "  float unit_inv = inversesqrt(1.0);\n"
    "  float ang = atan(0.0, 1.0);\n"
    "  float g = uv.y < 0.5 ? (v19_wrap(p.g + invar_u(0).x) * unit_inv + ang) : p.a;\n"
    "  return vec4(p.r + H_BIAS, g, p.b, 1.0);\n"
    "}\n"
// END V19_PORTABLE_GLSL_2
;

static const char *V19_PORTABLE_HLSL_2 =
// BEGIN V19_PORTABLE_HLSL_2
    "static const float H_BIAS = 1.0;\n"
    "float v19_wrap(float x) {\n"
    "  float m = invar_mod(x + 2.0, 2.0);\n"
    "  return mix(m, fract(m), 0.0);\n"
    "}\n"
    "float4 invar_frag(float2 uv) {\n"
    "  float4 p = invar_tex0(uv);\n"
    "  float unit_inv = rsqrt(1.0);\n"
    "  float ang = atan2(0.0, 1.0);\n"
    "  float g = uv.y < 0.5 ? (v19_wrap(p.g + invar_u(0).x) * unit_inv + ang) : p.a;\n"
    "  return _iv_v4(p.r + H_BIAS, g, p.b, 1.0);\n"
    "}\n"
// END V19_PORTABLE_HLSL_2
;

#endif
