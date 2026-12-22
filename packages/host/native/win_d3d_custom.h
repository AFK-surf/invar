// Shared stateless Direct3D 11 custom shader pass (source wrapping, D3DCompile,
// constant buffer creation, layer target texture description, and fullscreen draw).
// Holds no global or static mutable state: every device, context, and WinD3DCore
// is supplied by the caller.
#ifndef INVAR_WIN_D3D_CUSTOM_H
#define INVAR_WIN_D3D_CUSTOM_H

#include <d3d11.h>
#include <d3dcompiler.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "win_d3d_core.h"

typedef enum {
  WIN_D3D_CUSTOM_OK = 0,
  WIN_D3D_CUSTOM_ERR_ARG = 1,
  WIN_D3D_CUSTOM_ERR_ALLOC = 2,
  WIN_D3D_CUSTOM_ERR_COMPILE = 3,
  WIN_D3D_CUSTOM_ERR_CREATE_PS = 4,
} WinD3DCustomCompileStatus;

// Wraps raw HLSL source bytes (src, len) with the custom shader preamble and entry
// wrapper, compiles with D3DCompile (ps_4_0, D3DCOMPILE_OPTIMIZATION_LEVEL1), and
// creates the pixel shader on dev.
// The returned WinD3DCustomCompileStatus is the sole success/failure criterion.
// *hr_out remains S_OK when no D3D API was called; once a D3D API is called, *hr_out
// receives the raw HRESULT returned by the last API call (which may differ from S_OK
// even on success). ps_out and errors_out must point to empty (NULL) slots on entry
// (the caller manages and releases any previous shader); when *errors_out is non-NULL
// on WIN_D3D_CUSTOM_ERR_COMPILE, it is owned and must be released by the caller.
static inline WinD3DCustomCompileStatus win_d3d_custom_compile(ID3D11Device *dev, const char *src, size_t len,
                                                               ID3D11PixelShader **ps_out, HRESULT *hr_out,
                                                               ID3DBlob **errors_out) {
  if (ps_out) *ps_out = NULL;
  if (hr_out) *hr_out = S_OK;
  if (errors_out) *errors_out = NULL;
  if (!dev || !src || len == 0 || !ps_out) return WIN_D3D_CUSTOM_ERR_ARG;

  const char *kPre =
      "cbuffer _InvarU : register(b0) { float4 _invar_res; float4 _u[16]; };\n"
      "Texture2D _t0 : register(t0);\n"
      "Texture2D _t1 : register(t1);\n"
      "Texture2D _t2 : register(t2);\n"
      "Texture2D _t3 : register(t3);\n"
      "SamplerState _s : register(s0);\n"
      "#define invar_res (_invar_res.xy)\n"
      "float4 invar_u(int i) { return _u[clamp(i, 0, 15)]; }\n"
      "float4 invar_tex0(float2 uv) { return _t0.SampleLevel(_s, uv, 0); }\n"
      "float4 invar_tex0_lod(float2 uv, float lod) { return _t0.SampleLevel(_s, uv, lod); }\n"
      "float4 invar_tex1(float2 uv) { return _t1.SampleLevel(_s, uv, 0); }\n"
      "float4 invar_tex1_lod(float2 uv, float lod) { return _t1.SampleLevel(_s, uv, lod); }\n"
      "float4 invar_tex2(float2 uv) { return _t2.SampleLevel(_s, uv, 0); }\n"
      "float4 invar_tex2_lod(float2 uv, float lod) { return _t2.SampleLevel(_s, uv, lod); }\n"
      "float4 invar_tex3(float2 uv) { return _t3.SampleLevel(_s, uv, 0); }\n"
      "float4 invar_tex3_lod(float2 uv, float lod) { return _t3.SampleLevel(_s, uv, lod); }\n"
      "float2 _iv_v2(float x) { return float2(x, x); }\n"
      "float2 _iv_v2(float x, float y) { return float2(x, y); }\n"
      "float2 _iv_v2(float2 v) { return v; }\n"
      "float3 _iv_v3(float x) { return float3(x, x, x); }\n"
      "float3 _iv_v3(float x, float y, float z) { return float3(x, y, z); }\n"
      "float3 _iv_v3(float2 v, float z) { return float3(v, z); }\n"
      "float3 _iv_v3(float x, float2 v) { return float3(x, v); }\n"
      "float3 _iv_v3(float3 v) { return v; }\n"
      "float4 _iv_v4(float x) { return float4(x, x, x, x); }\n"
      "float4 _iv_v4(float x, float y, float z, float w) { return float4(x, y, z, w); }\n"
      "float4 _iv_v4(float2 v, float z, float w) { return float4(v, z, w); }\n"
      "float4 _iv_v4(float x, float2 v, float w) { return float4(x, v, w); }\n"
      "float4 _iv_v4(float x, float y, float2 v) { return float4(x, y, v); }\n"
      "float4 _iv_v4(float2 a, float2 b) { return float4(a, b); }\n"
      "float4 _iv_v4(float3 v, float w) { return float4(v, w); }\n"
      "float4 _iv_v4(float x, float3 v) { return float4(x, v); }\n"
      "float4 _iv_v4(float4 v) { return v; }\n"
      "float mix(float a, float b, float t) { return lerp(a, b, t); }\n"
      "float2 mix(float2 a, float2 b, float t) { return lerp(a, b, t); }\n"
      "float2 mix(float2 a, float2 b, float2 t) { return lerp(a, b, t); }\n"
      "float3 mix(float3 a, float3 b, float t) { return lerp(a, b, t); }\n"
      "float3 mix(float3 a, float3 b, float3 t) { return lerp(a, b, t); }\n"
      "float4 mix(float4 a, float4 b, float t) { return lerp(a, b, t); }\n"
      "float4 mix(float4 a, float4 b, float4 t) { return lerp(a, b, t); }\n"
      "float fract(float x) { return frac(x); }\n"
      "float2 fract(float2 x) { return frac(x); }\n"
      "float3 fract(float3 x) { return frac(x); }\n"
      "float4 fract(float4 x) { return frac(x); }\n"
      "float invar_mod(float x, float y) { return x - y * floor(x / y); }\n"
      "float2 invar_mod(float2 x, float y) { return x - y * floor(x / y); }\n"
      "float2 invar_mod(float2 x, float2 y) { return x - y * floor(x / y); }\n"
      "float3 invar_mod(float3 x, float y) { return x - y * floor(x / y); }\n"
      "float3 invar_mod(float3 x, float3 y) { return x - y * floor(x / y); }\n"
      "float4 invar_mod(float4 x, float y) { return x - y * floor(x / y); }\n"
      "float4 invar_mod(float4 x, float4 y) { return x - y * floor(x / y); }\n";
  const char *kSuf =
      "\nfloat4 _invar_fs(float4 pos : SV_Position) : SV_Target {\n"
      "  return invar_frag(pos.xy / invar_res);\n"
      "}\n";

  size_t npre = strlen(kPre);
  size_t nsuf = strlen(kSuf);
  if (len > SIZE_MAX - npre - nsuf - 1) return WIN_D3D_CUSTOM_ERR_ALLOC;
  char *full = (char *)malloc(npre + len + nsuf + 1);
  if (!full) return WIN_D3D_CUSTOM_ERR_ALLOC;
  memcpy(full, kPre, npre);
  memcpy(full + npre, src, len);
  memcpy(full + npre + len, kSuf, nsuf + 1);

  ID3DBlob *code = NULL, *err = NULL;
  HRESULT hr = D3DCompile(full, npre + len + nsuf, "invar_custom", NULL, NULL, "_invar_fs", "ps_4_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &code, &err);
  free(full);
  if (FAILED(hr) || !code) {
    if (hr_out) *hr_out = hr;
    if (errors_out) {
      *errors_out = err;
    } else if (err) {
      err->Release();
    }
    if (code) code->Release();
    return WIN_D3D_CUSTOM_ERR_COMPILE;
  }
  if (err) err->Release();

  ID3D11PixelShader *out_ps = NULL;
  hr = dev->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), NULL, &out_ps);
  code->Release();
  if (FAILED(hr) || !out_ps) {
    if (hr_out) *hr_out = hr;
    if (out_ps) out_ps->Release();
    return WIN_D3D_CUSTOM_ERR_CREATE_PS;
  }
  *ps_out = out_ps;
  if (hr_out) *hr_out = hr;
  return WIN_D3D_CUSTOM_OK;
}

// Creates the (4 + 64) * sizeof(float) constant buffer for custom shaders on dev.
// Returns E_INVALIDARG if dev or cb_out is NULL; if CreateBuffer returns a success
// HRESULT without producing a buffer object, returns E_FAIL.
static inline HRESULT win_d3d_custom_cb_create(ID3D11Device *dev, ID3D11Buffer **cb_out) {
  if (cb_out) *cb_out = NULL;
  if (!dev || !cb_out) return E_INVALIDARG;
  D3D11_BUFFER_DESC bd = {};
  bd.ByteWidth = (4 + 64) * sizeof(float);
  bd.Usage = D3D11_USAGE_DEFAULT;
  bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  HRESULT hr = dev->CreateBuffer(&bd, NULL, cb_out);
  if (FAILED(hr) || !*cb_out) {
    if (*cb_out) {
      (*cb_out)->Release();
      *cb_out = NULL;
    }
    return FAILED(hr) ? hr : E_FAIL;
  }
  return hr;
}

static inline void win_d3d_custom_target_desc(int pw, int ph, int f16, int mips, D3D11_TEXTURE2D_DESC *td) {
  if (!td) return;
  memset(td, 0, sizeof(*td));
  td->Width = (UINT)pw;
  td->Height = (UINT)ph;
  td->ArraySize = 1;
  td->MipLevels = mips ? 0 : 1;
  if (mips) td->MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
  td->Format = f16 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
  td->SampleDesc.Count = 1;
  td->Usage = D3D11_USAGE_DEFAULT;
  td->BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
}

static inline void win_d3d_custom_constants(ID3D11DeviceContext *ctx, ID3D11Buffer *cb, int pw, int ph,
                                            const float *uniforms, int n_uniforms) {
  float udata[4 + 64];
  memset(udata, 0, sizeof(udata));
  udata[0] = (float)pw;
  udata[1] = (float)ph;
  int nu = n_uniforms > 64 ? 64 : n_uniforms;
  if (uniforms && nu > 0) memcpy(udata + 4, uniforms, (size_t)nu * sizeof(float));
  ctx->UpdateSubresource(cb, 0, NULL, udata, 0, 0);
}

static inline void win_d3d_custom_draw(ID3D11DeviceContext *ctx, const WinD3DCore *core, ID3D11Buffer *cb,
                                       ID3D11PixelShader *ps, ID3D11RenderTargetView *rtv, int pw, int ph,
                                       ID3D11ShaderResourceView *const in_srv[4]) {
  D3D11_VIEWPORT vp = {0.0f, 0.0f, (float)pw, (float)ph, 0.0f, 1.0f};
  ID3D11ShaderResourceView *nulls[4] = {NULL, NULL, NULL, NULL};
  ctx->OMSetRenderTargets(1, &rtv, NULL);
  ctx->RSSetViewports(1, &vp);
  ctx->RSSetState(core->raster);
  ctx->OMSetBlendState(NULL, NULL, 0xffffffff);
  ctx->IASetInputLayout(NULL);
  ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  ctx->VSSetShader(core->pvs, NULL, 0);
  ctx->PSSetShader(ps, NULL, 0);
  ctx->PSSetConstantBuffers(0, 1, &cb);
  ctx->PSSetSamplers(0, 1, &core->sampler);
  ctx->PSSetShaderResources(0, 4, in_srv);
  ctx->Draw(3, 0);
  ctx->PSSetShaderResources(0, 4, nulls);
}

#endif
