// Shared stateless Direct3D 11 2D indexed mesh batch pass (pipeline compilation,
// dynamic vertex/index buffer reservation and upload, and indexed draw loop).
// Holds no global or static mutable state: every device, context, sampler, and
// fallback SRV is supplied by the caller.
#ifndef INVAR_WIN_D3D_MESH_H
#define INVAR_WIN_D3D_MESH_H

#include <d3d11.h>
#include <d3dcompiler.h>
#include <stdint.h>
#include <string.h>
#include "win_d3d_core.h"

typedef struct WinD3DMeshPipe {
  ID3D11VertexShader *vs;
  ID3D11PixelShader *ps;
  ID3D11InputLayout *il;
  ID3D11Buffer *cb;
  ID3D11RasterizerState *rs;
  ID3D11BlendState *blend[7];
} WinD3DMeshPipe;

typedef void (*WinD3DMeshResolveFn)(void *user, int32_t cmd, int32_t t0, int32_t t1,
                                    ID3D11ShaderResourceView *srvs[2]);

static inline int win_d3d_mesh_pipe_ready(const WinD3DMeshPipe *p) {
  return p && p->vs && p->ps && p->il && p->cb && p->rs &&
         p->blend[0] && p->blend[1] && p->blend[2] && p->blend[3] &&
         p->blend[4] && p->blend[5] && p->blend[6];
}

static inline void win_d3d_mesh_pipe_release(WinD3DMeshPipe *p) {
  if (!p) return;
  if (p->vs) { p->vs->Release(); p->vs = NULL; }
  if (p->ps) { p->ps->Release(); p->ps = NULL; }
  if (p->il) { p->il->Release(); p->il = NULL; }
  if (p->cb) { p->cb->Release(); p->cb = NULL; }
  if (p->rs) { p->rs->Release(); p->rs = NULL; }
  for (int i = 0; i < 7; i++) {
    if (p->blend[i]) { p->blend[i]->Release(); p->blend[i] = NULL; }
  }
}

static inline UINT64 win_d3d_mesh_shader_key(const char *tag, size_t tag_n, const char *src, size_t src_n,
                                             const char *entry, size_t entry_n, const char *target, size_t target_n) {
  UINT32 made_by[2] = {D3D_COMPILER_VERSION, D3DCOMPILE_OPTIMIZATION_LEVEL1};
  UINT64 key = shader_fnv(tag, tag_n, shader_fnv_start);
  key = shader_fnv(src, src_n, key);
  key = shader_fnv(entry, entry_n, key);
  key = shader_fnv(target, target_n, key);
  return shader_fnv(made_by, sizeof(made_by), key);
}

// Checks core's disk bytecode cache for the inline mesh vertex/pixel shaders when core
// is non-NULL (unaffected by core->require_baked), compiles misses or corrupt/incompatible
// cached blobs (deleting the bad file) with D3DCompile, persists bytecode only after the
// corresponding GPU objects succeed (VS + InputLayout, PS), and creates all 12 pipeline
// objects on dev. All-or-nothing: on failure, releases any partial objects, leaves *out
// zeroed, and returns the failing HRESULT (or E_FAIL if a call succeeded with a NULL
// output). *out must not hold live pipeline objects on entry: it is zeroed directly
// without releasing.
static inline HRESULT win_d3d_mesh_pipe_create_cached(WinD3DCore *core, ID3D11Device *dev, WinD3DMeshPipe *out) {
  if (out) memset(out, 0, sizeof(*out));
  if (!dev || !out) return E_INVALIDARG;

  static const char kMeshHLSL[] =
      "cbuffer MeshU : register(b0) {\n"
      "  float4 u_view;\n"
      "  float4 u_sel1;\n"
      "  float4 u_sel2;\n"
      "  float4 u_tintAlpha;\n"
      "  float4 u_params;\n"
      "};\n"
      "Texture2D uTex : register(t0);\n"
      "Texture2D uMaskTex : register(t1);\n"
      "SamplerState uSampler : register(s0);\n"
      "struct VSIn { float2 pos : POSITION; float2 uv : TEXCOORD0; };\n"
      "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; float2 scr : TEXCOORD1; };\n"
      "VSOut vs_main(VSIn inp) {\n"
      "  float2 p = float2((inp.pos.x - u_view.x) * u_view.z, -(inp.pos.y - u_view.y) * u_view.w);\n"
      "  VSOut o;\n"
      "  o.pos = float4(p, 0.0, 1.0);\n"
      "  o.uv = inp.uv;\n"
      "  o.scr = float2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5);\n"
      "  return o;\n"
      "}\n"
      "float4 ps_main(VSOut inp) : SV_Target {\n"
      "  float4 c = u_params.y > 0.5 ? uTex.Sample(uSampler, inp.uv) : float4(1.0, 1.0, 1.0, 1.0);\n"
      "  c = float4(c.rgb * u_tintAlpha.rgb, c.a);\n"
      "  float mode = u_params.x;\n"
      "  float alpha = u_tintAlpha.a;\n"
      "  if (mode > 1.5) {\n"
      "    float a = c.a * alpha;\n"
      "    return float4(a, a, a, a);\n"
      "  }\n"
      "  float f = 1.0;\n"
      "  float s1 = dot(u_sel1, float4(1.0, 1.0, 1.0, 1.0));\n"
      "  float s2 = dot(u_sel2, float4(1.0, 1.0, 1.0, 1.0));\n"
      "  if (s1 > 0.5 || s2 > 0.5) {\n"
      "    float4 m = uMaskTex.Sample(uSampler, saturate(inp.scr));\n"
      "    if (s1 > 0.5) f *= dot(m, u_sel1);\n"
      "    if (s2 > 0.5) f *= dot(m, u_sel2);\n"
      "  }\n"
      "  c *= alpha * f;\n"
      "  if (mode > 0.5) {\n"
      "    return float4(float3(1.0 - c.a, 1.0 - c.a, 1.0 - c.a) + c.rgb, 1.0);\n"
      "  }\n"
      "  return c;\n"
      "}\n";
  static const char kVsTag[] = "invar_mesh_vs_v1";
  static const char kVsEntry[] = "vs_main";
  static const char kVsTarget[] = "vs_4_0";
  static const char kPsTag[] = "invar_mesh_ps_v1";
  static const char kPsEntry[] = "ps_main";
  static const char kPsTarget[] = "ps_4_0";
  const size_t nhlsl = sizeof(kMeshHLSL) - 1;
  const D3D11_INPUT_ELEMENT_DESC il_desc[2] = {
      {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
      {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
  };

  wchar_t vs_path[MAX_PATH * 2 + 32];
  wchar_t ps_path[MAX_PATH * 2 + 32];
  bool vs_kept = core && shader_path(core, vs_path, MAX_PATH * 2,
                                     win_d3d_mesh_shader_key(kVsTag, sizeof(kVsTag), kMeshHLSL, nhlsl,
                                                             kVsEntry, sizeof(kVsEntry),
                                                             kVsTarget, sizeof(kVsTarget)));
  bool ps_kept = core && shader_path(core, ps_path, MAX_PATH * 2,
                                     win_d3d_mesh_shader_key(kPsTag, sizeof(kPsTag), kMeshHLSL, nhlsl,
                                                             kPsEntry, sizeof(kPsEntry),
                                                             kPsTarget, sizeof(kPsTarget)));

  ID3DBlob *vsb = NULL, *psb = NULL, *err = NULL;
  ID3D11VertexShader *n_vs = NULL;
  ID3D11PixelShader *n_ps = NULL;
  ID3D11InputLayout *n_il = NULL;
  ID3D11Buffer *n_cb = NULL;
  ID3D11RasterizerState *n_rs = NULL;
  ID3D11BlendState *n_bl[7] = {NULL, NULL, NULL, NULL, NULL, NULL, NULL};
  HRESULT res = E_FAIL;
  int ok = 0;

  do {
    int vs_hit = 0;
    if (vs_kept) {
      ID3DBlob *cached = shader_kept(vs_path);
      if (cached) {
        HRESULT hr_vs = dev->CreateVertexShader(cached->GetBufferPointer(), cached->GetBufferSize(), NULL, &n_vs);
        HRESULT hr_il = E_FAIL;
        if (SUCCEEDED(hr_vs) && n_vs) {
          hr_il = dev->CreateInputLayout(il_desc, 2, cached->GetBufferPointer(), cached->GetBufferSize(), &n_il);
        }
        cached->Release();
        if (SUCCEEDED(hr_vs) && n_vs && SUCCEEDED(hr_il) && n_il) {
          win_d3d_core_count(core, WIN_D3D_DISK_HIT);
          vs_hit = 1;
        } else {
          if (n_il) { n_il->Release(); n_il = NULL; }
          if (n_vs) { n_vs->Release(); n_vs = NULL; }
          DeleteFileW(vs_path);
        }
      }
    }
    if (!vs_hit) {
      HRESULT hr = D3DCompile(kMeshHLSL, nhlsl, "invar_mesh", NULL, NULL, kVsEntry, kVsTarget,
                              D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &vsb, &err);
      if (err) { err->Release(); err = NULL; }
      if (FAILED(hr) || !vsb) { res = FAILED(hr) ? hr : E_FAIL; break; }
      hr = dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), NULL, &n_vs);
      if (FAILED(hr) || !n_vs) { res = FAILED(hr) ? hr : E_FAIL; break; }
      hr = dev->CreateInputLayout(il_desc, 2, vsb->GetBufferPointer(), vsb->GetBufferSize(), &n_il);
      if (FAILED(hr) || !n_il) { res = FAILED(hr) ? hr : E_FAIL; break; }
      win_d3d_core_count(core, WIN_D3D_RUNTIME_COMPILE);
      if (vs_kept) shader_keep(vs_path, vsb);
      vsb->Release();
      vsb = NULL;
    }

    int ps_hit = 0;
    if (ps_kept) {
      ID3DBlob *cached = shader_kept(ps_path);
      if (cached) {
        HRESULT hr_ps = dev->CreatePixelShader(cached->GetBufferPointer(), cached->GetBufferSize(), NULL, &n_ps);
        cached->Release();
        if (SUCCEEDED(hr_ps) && n_ps) {
          win_d3d_core_count(core, WIN_D3D_DISK_HIT);
          ps_hit = 1;
        } else {
          if (n_ps) { n_ps->Release(); n_ps = NULL; }
          DeleteFileW(ps_path);
        }
      }
    }
    if (!ps_hit) {
      HRESULT hr = D3DCompile(kMeshHLSL, nhlsl, "invar_mesh", NULL, NULL, kPsEntry, kPsTarget,
                              D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &psb, &err);
      if (err) { err->Release(); err = NULL; }
      if (FAILED(hr) || !psb) { res = FAILED(hr) ? hr : E_FAIL; break; }
      hr = dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), NULL, &n_ps);
      if (FAILED(hr) || !n_ps) { res = FAILED(hr) ? hr : E_FAIL; break; }
      win_d3d_core_count(core, WIN_D3D_RUNTIME_COMPILE);
      if (ps_kept) shader_keep(ps_path, psb);
      psb->Release();
      psb = NULL;
    }

    D3D11_BUFFER_DESC cbd;
    memset(&cbd, 0, sizeof(cbd));
    cbd.ByteWidth = (UINT)(20 * sizeof(float));
    cbd.Usage = D3D11_USAGE_DEFAULT;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    HRESULT hr = dev->CreateBuffer(&cbd, NULL, &n_cb);
    if (FAILED(hr) || !n_cb) { res = FAILED(hr) ? hr : E_FAIL; break; }

    D3D11_RASTERIZER_DESC rsd;
    memset(&rsd, 0, sizeof(rsd));
    rsd.FillMode = D3D11_FILL_SOLID;
    rsd.CullMode = D3D11_CULL_NONE;
    rsd.DepthClipEnable = TRUE;
    hr = dev->CreateRasterizerState(&rsd, &n_rs);
    if (FAILED(hr) || !n_rs) { res = FAILED(hr) ? hr : E_FAIL; break; }

    const uint8_t kMaskBits[4] = {
        D3D11_COLOR_WRITE_ENABLE_RED,
        D3D11_COLOR_WRITE_ENABLE_GREEN,
        D3D11_COLOR_WRITE_ENABLE_BLUE,
        D3D11_COLOR_WRITE_ENABLE_ALPHA,
    };
    int bl_ok = 1;
    for (int i = 0; i < 7; i++) {
      D3D11_BLEND_DESC bd;
      memset(&bd, 0, sizeof(bd));
      D3D11_RENDER_TARGET_BLEND_DESC &b = bd.RenderTarget[0];
      b.BlendEnable = TRUE;
      b.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
      if (i == 0) {
        b.SrcBlend = b.SrcBlendAlpha = D3D11_BLEND_ONE;
        b.DestBlend = b.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        b.BlendOp = b.BlendOpAlpha = D3D11_BLEND_OP_ADD;
      } else if (i == 1) {
        b.SrcBlend = D3D11_BLEND_DEST_COLOR;
        b.DestBlend = D3D11_BLEND_ZERO;
        b.BlendOp = D3D11_BLEND_OP_ADD;
        b.SrcBlendAlpha = D3D11_BLEND_ZERO;
        b.DestBlendAlpha = D3D11_BLEND_ONE;
        b.BlendOpAlpha = D3D11_BLEND_OP_ADD;
      } else if (i == 2) {
        b.SrcBlend = b.SrcBlendAlpha = D3D11_BLEND_ONE;
        b.DestBlend = b.DestBlendAlpha = D3D11_BLEND_ONE;
        b.BlendOp = b.BlendOpAlpha = D3D11_BLEND_OP_ADD;
      } else {
        b.SrcBlend = b.SrcBlendAlpha = D3D11_BLEND_ONE;
        b.DestBlend = b.DestBlendAlpha = D3D11_BLEND_ONE;
        b.BlendOp = b.BlendOpAlpha = D3D11_BLEND_OP_MAX;
        b.RenderTargetWriteMask = kMaskBits[i - 3];
      }
      hr = dev->CreateBlendState(&bd, &n_bl[i]);
      if (FAILED(hr) || !n_bl[i]) {
        res = FAILED(hr) ? hr : E_FAIL;
        bl_ok = 0;
        break;
      }
    }
    if (!bl_ok) break;
    ok = 1;
    res = S_OK;
  } while (0);

  if (vsb) vsb->Release();
  if (psb) psb->Release();
  if (!ok) {
    for (int i = 0; i < 7; i++) if (n_bl[i]) n_bl[i]->Release();
    if (n_rs) n_rs->Release();
    if (n_cb) n_cb->Release();
    if (n_il) n_il->Release();
    if (n_ps) n_ps->Release();
    if (n_vs) n_vs->Release();
    return res;
  }

  out->vs = n_vs;
  out->ps = n_ps;
  out->il = n_il;
  out->cb = n_cb;
  out->rs = n_rs;
  for (int i = 0; i < 7; i++) out->blend[i] = n_bl[i];
  return S_OK;
}

static inline HRESULT win_d3d_mesh_pipe_create(ID3D11Device *dev, WinD3DMeshPipe *out) {
  return win_d3d_mesh_pipe_create_cached(NULL, dev, out);
}

// Ensures *buf holds at least `bytes` bytes, growing by doubling from `*cap ? *cap : first_cap`.
// Caller must pass a positive `first_cap` (0 with positive `bytes` would not terminate the doubling
// loop) and enforce the upper bound on `bytes`; the buffer is created with ByteWidth = (UINT)ncap.
static inline HRESULT win_d3d_mesh_buf_reserve(ID3D11Device *dev, ID3D11Buffer **buf, size_t *cap,
                                               size_t first_cap, UINT bind, size_t bytes) {
  if (!dev || !buf || !cap) return E_INVALIDARG;
  if (*buf && bytes <= *cap) return S_OK;
  if (*buf) {
    (*buf)->Release();
    *buf = NULL;
  }
  size_t ncap = *cap ? *cap : first_cap;
  while (ncap < bytes) ncap *= 2;
  D3D11_BUFFER_DESC bd;
  memset(&bd, 0, sizeof(bd));
  bd.ByteWidth = (UINT)ncap;
  bd.Usage = D3D11_USAGE_DYNAMIC;
  bd.BindFlags = bind;
  bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  HRESULT hr = dev->CreateBuffer(&bd, NULL, buf);
  if (FAILED(hr) || !*buf) {
    if (*buf) {
      (*buf)->Release();
      *buf = NULL;
    }
    *cap = 0;
    return FAILED(hr) ? hr : E_FAIL;
  }
  *cap = ncap;
  return hr;
}

static inline HRESULT win_d3d_mesh_buf_write(ID3D11DeviceContext *ctx, ID3D11Buffer *buf,
                                             const void *data, size_t bytes) {
  if (!ctx || !buf || (bytes > 0 && !data)) return E_INVALIDARG;
  D3D11_MAPPED_SUBRESOURCE ms;
  memset(&ms, 0, sizeof(ms));
  HRESULT hr = ctx->Map(buf, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms);
  if (FAILED(hr)) return hr;
  memcpy(ms.pData, data, bytes);
  ctx->Unmap(buf, 0);
  return hr;
}

// Executes a 2D indexed mesh batch into `rtv`. Caller guarantees `pipe` is ready, `rtv` is
// non-NULL, and every referenced index value is in bounds for `vb` (`idx + bv < n_verts`); the
// loop only defensively re-checks each command's index slice (`io`/`ic` vs `n_indices`) and
// base-vertex (`bv` vs `n_verts`), not individual index values.
static inline void win_d3d_mesh_draw(ID3D11DeviceContext *ctx, const WinD3DMeshPipe *pipe,
                                     ID3D11SamplerState *sampler, ID3D11ShaderResourceView *stand_srv,
                                     ID3D11Buffer *vb, ID3D11Buffer *ib, ID3D11RenderTargetView *rtv,
                                     int32_t pw, int32_t ph, int32_t clear,
                                     const float *cmds, int32_t n_cmds, int32_t n_verts, int32_t n_indices,
                                     WinD3DMeshResolveFn resolve, void *user) {
  D3D11_VIEWPORT vp = {0.0f, 0.0f, (float)pw, (float)ph, 0.0f, 1.0f};
  ctx->OMSetRenderTargets(1, &rtv, NULL);
  ctx->RSSetViewports(1, &vp);
  ctx->RSSetState(pipe->rs);
  if (clear) {
    const float z[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    ctx->ClearRenderTargetView(rtv, z);
  }
  if (n_cmds > 0 && n_verts > 0 && n_indices > 0) {
    UINT stride = 16, offset = 0;
    ctx->IASetInputLayout(pipe->il);
    ctx->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
    ctx->IASetIndexBuffer(ib, DXGI_FORMAT_R32_UINT, 0);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(pipe->vs, NULL, 0);
    ctx->PSSetShader(pipe->ps, NULL, 0);
    ctx->VSSetConstantBuffers(0, 1, &pipe->cb);
    ctx->PSSetConstantBuffers(0, 1, &pipe->cb);
    ctx->PSSetSamplers(0, 1, &sampler);
    int cur_blend = -1;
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
      float u[20];
      u[0] = c[8];  u[1] = c[9];  u[2] = c[10]; u[3] = c[11];
      u[4] = c[12]; u[5] = c[13]; u[6] = c[14]; u[7] = c[15];
      u[8] = c[16]; u[9] = c[17]; u[10] = c[18]; u[11] = c[19];
      u[12] = c[20]; u[13] = c[21]; u[14] = c[22]; u[15] = c[7];
      u[16] = c[6]; u[17] = t0 > 0 ? 1.0f : 0.0f; u[18] = 0.0f; u[19] = 0.0f;
      ctx->UpdateSubresource(pipe->cb, 0, NULL, u, 0, 0);
      ID3D11ShaderResourceView *srvs[2] = {stand_srv, stand_srv};
      if (resolve) resolve(user, i, t0, t1, srvs);
      ctx->PSSetShaderResources(0, 2, srvs);
      if (bm != cur_blend) {
        ctx->OMSetBlendState(pipe->blend[bm], NULL, 0xffffffff);
        cur_blend = bm;
      }
      ctx->DrawIndexed((UINT)ic, (UINT)io, (INT)bv);
    }
    ID3D11Buffer *null_vb[1] = {NULL};
    UINT zs = 0, zo = 0;
    ctx->IASetVertexBuffers(0, 1, null_vb, &zs, &zo);
    ctx->IASetIndexBuffer(NULL, DXGI_FORMAT_R32_UINT, 0);
  }
}

#endif
