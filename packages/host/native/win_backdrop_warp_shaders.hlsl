// HLSL sources for Windows compositor-backed desktop backdrop mesh warp (`win_backdrop_warp.h`).
// Compiled offline into `win_backdrop_warp_shaders_baked.h` via
// `packages/host/tools/bake_win_backdrop_warp_shaders.py --write` and verified byte-for-byte in CI.

Texture2D t_src : register(t0);
SamplerState s_lin : register(s0);

struct FsOut {
  float4 pos : SV_Position;
  float2 uv : TEXCOORD0;
};

FsOut bw_fs_vs(uint id : SV_VertexID) {
  FsOut o;
  float2 p = float2((id << 1) & 2, id & 2);
  o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0);
  o.uv = float2(p.x, 1.0 - p.y);
  return o;
}

cbuffer CopyCB : register(b0) {
  float4 u_gain;
};

float4 bw_copy_ps(FsOut i) : SV_Target {
  float3 c = saturate(t_src.Sample(s_lin, i.uv).rgb * u_gain.x);
  float3 lo = c * 12.92;
  float3 hi = 1.055 * pow(max(c, 0.0031308), 1.0 / 2.4) - 0.055;
  return float4(c < 0.0031308 ? lo : hi, 1.0);
}

cbuffer BlurCB : register(b0) {
  float4 u_step;
  float4 u_w0;
  float4 u_off;
  float4 u_w4;
};

float4 bw_blur_ps(FsOut i) : SV_Target {
  float2 d = u_step.xy;
  float3 acc = t_src.Sample(s_lin, i.uv).rgb * u_w0.x;
  if (u_w0.y > 0.0) {
    acc += (t_src.Sample(s_lin, i.uv + d * u_off.x).rgb +
            t_src.Sample(s_lin, i.uv - d * u_off.x).rgb) * u_w0.y;
  }
  if (u_w0.z > 0.0) {
    acc += (t_src.Sample(s_lin, i.uv + d * u_off.y).rgb +
            t_src.Sample(s_lin, i.uv - d * u_off.y).rgb) * u_w0.z;
  }
  if (u_w0.w > 0.0) {
    acc += (t_src.Sample(s_lin, i.uv + d * u_off.z).rgb +
            t_src.Sample(s_lin, i.uv - d * u_off.z).rgb) * u_w0.w;
  }
  if (u_w4.x > 0.0) {
    acc += (t_src.Sample(s_lin, i.uv + d * u_off.w).rgb +
            t_src.Sample(s_lin, i.uv - d * u_off.w).rgb) * u_w4.x;
  }
  return float4(acc, 1.0);
}

struct WarpIn {
  float2 pos : POSITION;
  float2 uv : TEXCOORD0;
};

FsOut bw_warp_vs(WarpIn i) {
  FsOut o;
  o.pos = float4(i.pos, 0.0, 1.0);
  o.uv = i.uv;
  return o;
}

cbuffer WarpCB : register(b0) {
  float4 u_params;
  float4 u_rgb_rg;
  float4 u_rgb_b;
};

float4 bw_warp_ps(FsOut i) : SV_Target {
  float2 mn = u_rgb_b.zw;
  float2 mx = 1.0 - mn;
  float3 col;
  if (u_params.z > 0.5) {
    col.r = t_src.Sample(s_lin, clamp(i.uv + u_rgb_rg.xy, mn, mx)).r;
    col.g = t_src.Sample(s_lin, clamp(i.uv + u_rgb_rg.zw, mn, mx)).g;
    col.b = t_src.Sample(s_lin, clamp(i.uv + u_rgb_b.xy, mn, mx)).b;
  } else {
    col = t_src.Sample(s_lin, clamp(i.uv, mn, mx)).rgb;
  }
  col *= (1.0 - u_params.x);
  float a = u_params.y;
  return float4(col * a, a);
}
