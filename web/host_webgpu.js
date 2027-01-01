// Lazy-loaded WebGPU backend companion module for web/host.js.
// Loaded by default on WebGPU-capable desktop browsers (or when ?INVAR_WEB_BACKEND=webgpu is explicitly requested);
// skipped on mobile/tablet and Safari/WebKit auto-fallback and when ?INVAR_WEB_BACKEND=webgl2 is set.
(() => {
  'use strict';
  const WGPU_MODULE_ABI = 5;

  function createWebGPUModule(B) {
    const {
      AD_MAX,
      AD_PEAK_W,
      ATLAS,
      BLUR_LAYERS,
      FRAME_SNAP_ID_MAX,
      FRAME_SNAP_ID_MIN,
      GLASS_SLOTS,
      H,
      INST,
      LAYER_TEX,
      LAYER_DEPTH_TEX,
      GPU3D_TEX_BASE,
      GPU3D_TEX_MAX_ID,
      GPU3D_CAP_SUPPORTED,
      GPU3D_CAP_MSAA_4X,
      GPU3D_CAP_FLOAT_TARGETS,
      GPU3D_CAP_FLOAT_MSAA,
      GPU3D_CAP_DEPTH_SAMPLE,
      GPU3D_CAP_DEPTH_RESOLVE_4X,
      GPU3D_TARGET_FLOAT16,
      GPU3D_TARGET_DEPTH,
      GPU3D_TARGET_MSAA_4X,
      GPU3D_TARGET_MIPMAPS,
      GPU3D_TARGET_DEPTH_ONLY,
      GPU3D_PASS_WAITS,
      GPU3D_MAX_BATCH_BYTES,
      parseGpu3dPipelineDesc,
      parseGpu3dBatchFrame,
      parseGpu3dPass,
      gpu3dTexFormatInfo,
      gpu3dValidateTexArgs,
      gpu3dBuildMipChain,
      gpu3dFailed,
      layerLost,
      MB_BLUR_2D_PX,
      MB_BLUR_2D_SG,
      MB_BLUR_7X7_SG,
      MB_WINS,
      MB_X4_SG,
      STREAM_TEX,
      VEIL_MAX,
      VEIL_SETTLE_SEC,
      VEIL_TAU,
      adAdvanceCurMask,
      adCollectAndMatch,
      adFillUniforms,
      adFinalizeFrame,
      adNextDt,
      bandOut,
      bareTextBox,
      blur2dLooks,
      blurDownsamplePlan,
      blurParams,
      boxHits,
      captureKeys,
      closeGlassParts,
      computeDonorPlan,
      customShaders,
      cut,
      damageBounds,
      damageHits,
      damagePinnedSlots,
      destroyDeviceOnce,
      donorEligTids,
      fallbackToWebGL2,
      finishPresent,
      frameBoxes,
      frameIndex,
      instTid,
      freeVideoPicture,
      gadBox,
      ggb,
      glassIdleTick,
      gmap,
      grabLevels,
      grabOf,
      grabSame,
      blurLayerBounds,
      blurBitsShiftEq,
      grabShiftSame,
      grad,
      gshape,
      guvc,
      images,
      inWin,
      invalidateWgpuSurfaces,
      isSimpleRect,
      isWgpuActive,
      layers,
      liquidKindFor,
      mbBands,
      meshExactInt,
      mipCount,
      outsideCut,
      plainBlurBits,
      progLevelPx,
      rememberCapture,
      resetsGlassBinding,
      rtH,
      rtScale,
      rtW,
      shiftStretched,
      shotAt,
      slotGone,
      slotsForget,
      slotsInvalidate,
      slotsInvalidateLayer,
      streams,
      rideNext,
      rideShown,
      takeParts,
      texSourceOf,
      underSame,
      underShiftSame,
      underTake,
      veilAssign,
      views,
      webglBackend,
      webglGlassLightAngle,
      webglRenderDirty,
      webglRenderScrollShift,
      wins,
      withVideoPictures,
      writeRefFrameDataUrl
    } = B;

  // ---- WebGPU core renderer & 4-class fallback state machine ----
  const WGPU_TEX_COPY_SRC = typeof GPUTextureUsage !== 'undefined' ? GPUTextureUsage.COPY_SRC : 0x01;
  const WGPU_TEX_COPY_DST = typeof GPUTextureUsage !== 'undefined' ? GPUTextureUsage.COPY_DST : 0x02;
  const WGPU_TEX_BINDING = typeof GPUTextureUsage !== 'undefined' ? GPUTextureUsage.TEXTURE_BINDING : 0x04;
  const WGPU_TEX_STORAGE = typeof GPUTextureUsage !== 'undefined' ? GPUTextureUsage.STORAGE_BINDING : 0x08;
  const WGPU_TEX_RENDER = typeof GPUTextureUsage !== 'undefined' ? GPUTextureUsage.RENDER_ATTACHMENT : 0x10;
  const WGPU_CS_BLUR_MAX_R = 32;
  const WGPU_BUF_MAP_READ = typeof GPUBufferUsage !== 'undefined' ? GPUBufferUsage.MAP_READ : 0x0001;
  const WGPU_BUF_COPY_DST = typeof GPUBufferUsage !== 'undefined' ? GPUBufferUsage.COPY_DST : 0x0008;
  const WGPU_BUF_UNIFORM = typeof GPUBufferUsage !== 'undefined' ? GPUBufferUsage.UNIFORM : 0x0040;
  const WGPU_BUF_STORAGE = typeof GPUBufferUsage !== 'undefined' ? GPUBufferUsage.STORAGE : 0x0080;
  const WGPU_BUF_INDIRECT = typeof GPUBufferUsage !== 'undefined' ? GPUBufferUsage.INDIRECT : 0x0100;
  const WGPU_MAP_READ = typeof GPUMapMode !== 'undefined' ? GPUMapMode.READ : 0x0001;
  const WGPU_CULL_BATCH_MIN = 1024;
  const WGPU_CULL_WG_SIZE = 256;
  const WGPU_CULL_SLICE_MAX = 65536;
  const WGPU_DIRECT_BLUR_CHILDREN = 8;
  // As far ahead as a layer outside the cut is looked through: a control and its words.
  const CULLED_LAYER_CHILDREN = 64;
  const WGPU_MIN_FLAT = 1024 * 1024;
  const WGPU_PIECE_COST = 16384;
  const WGPU_ZERO_RESCAN_MAX_DIRTY = 256;
  const typedArrayNameGet = Object.getOwnPropertyDescriptor(Object.getPrototypeOf(Uint8Array.prototype), Symbol.toStringTag)?.get || null;
  const getTypedArrayName = (v) => {
    if (!ArrayBuffer.isView(v)) return '';
    if (typedArrayNameGet) return typedArrayNameGet.call(v) || '';
    const s = Object.prototype.toString.call(v);
    return s.startsWith('[object ') ? s.slice(8, -1) : '';
  };
  const isGpuDrivenEnabled = () => H.env('INVAR_WEB_GPU_DRIVEN') !== '0';
  function invalidateInstShadow(st) {
    if (!st) return;
    st.instShadowValid = false;
    st.instShadowN = -1;
    st.instShadowWin = null;
    st.instShadowF32Ref = null;
    st.instShadowF32Gen = -1;
  }
  function invalidateUboShadow(st) {
    if (!st) return;
    st.uboShadowValid = false;
    st.uboShadowLen = 0;
    st.uboShadowWin = null;
  }
  function invalidateCullUboShadow(st) {
    if (!st) return;
    st.cullUboShadowValid = false;
    st.cullUboShadowLen = 0;
    st.cullUboShadowWin = null;
  }
  const WGPU_CORE_KINDS = [0, 1, 2, 3, 4, 7, 9, 10, 11, 16, 17, 18];
  const WGPU_BASIC_KINDS = [0, 1, 2, 3, 4, 11, 16];
  const WGPU_BASIC_KIND_SET = new Set(WGPU_BASIC_KINDS);
  const WGPU_FAST_START_KINDS = [0, 1, 2, 4, 11, 16];
  const WGPU_FAST_RUN_MIN = 64;
  // Glass (kind 5, and kind 6's own pipelines): the slowest to compile, by far.
  const WGPU_GLASS_KIND_SET = new Set([5, 6, 13, 20, 21]);
  const isBasicPipeKind = (k) => k === -1 || WGPU_BASIC_KIND_SET.has(k);
  const WGPU_ALL_INST_KIND_SET = new Set([0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14, 15, 16, 17, 18]);
  const WGPU_PIPELINE_CONCURRENCY = 8;

  const WGPU_CORNERS_WGSL = `
fn mb_smoothness(r: f32, room: f32) -> f32 {
  if (r <= 0.0) { return 0.0; }
  return clamp((room - r) / (0.25 * r), 0.0, 1.0);
}
fn mb_capsule_room(ha: f32, rr: f32) -> f32 {
  return min((ha - rr) / (0.4 * rr), 1.0);
}
fn mb_capsule_ease(u_in: f32, k: f32) -> f32 {
  let u0 = 1.0 - 0.675 * k;
  let u1 = 1.0 + 0.4 * k;
  if (k <= 0.0 || u_in <= u0 || u_in >= u1) { return 0.0; }
  let h = u1 - u0;
  let t = (u_in - u0) / h;
  let t2 = t * t;
  let t3 = t2 * t;
  let t4 = t3 * t;
  let m = 1.0 - t;
  let m2 = m * m;
  let s = sqrt(u0 * (2.0 - u0));
  let v = 1.0 - u0;
  let s3 = s * s * s;
  let c0 = 1.0 - s;
  let c1 = -v / s * h;
  let c2 = h * h / s3;
  let c3 = -3.0 * v * h * h * h / (s3 * s * s);
  let w0 = 1.0 - t4 * (35.0 - 84.0 * t + 70.0 * t2 - 20.0 * t3);
  let w1 = t - t4 * (20.0 - 45.0 * t + 36.0 * t2 - 10.0 * t3);
  let w2 = (t2 - t4 * (10.0 - 20.0 * t + 15.0 * t2 - 4.0 * t3)) / 2.0;
  let w3 = (t3 - t4 * (4.0 - 6.0 * t + 4.0 * t2 - t3)) / 6.0;
  let eased = c0 * w0 + c1 * w1 + c2 * w2 + c3 * w3 + k * k * sqrt(k) * t4 * m2 * m2;
  let circ = select(0.0, 1.0 - sqrt(u_in * (2.0 - u_in)), u_in < 1.0);
  return eased - circ;
}
fn mb_corner_shape(p: vec2<f32>, hs: vec2<f32>, r: f32, s: f32, band: f32) -> f32 {
  let R = min(r * (1.0 + 0.25 * s), min(hs.x, hs.y));
  let q = abs(p) - hs + vec2<f32>(R);
  let m = max(q, vec2<f32>(0.0));
  let l = length(m);
  if (s <= 0.0 || min(m.x, m.y) <= 0.0 || l <= R - band || l >= 1.107 * R + band) {
    return l + min(max(q.x, q.y), 0.0) - R;
  }
  let hi = max(m.x, m.y);
  let t = min(m.x, m.y) / hi;
  if (s >= 1.0) {
    let A = 1.0000098 + t * (-0.00106380035 + t * (0.0390446602 + t * (1.21491043 + t * (-1.49650831 + t * (1.90947795 + t * (-2.77580972 + t * (2.11536546 + t * -0.591224537)))))));
    let B = 1.00001404 + t * (-0.00136262193 + t * (0.039570688 + t * (0.648050719 + t * (-0.725922772 + t * (0.327888394 + t * (-0.914717465 + t * (1.13728689 + t * -0.403984265)))))));
    return hi * A - R * B;
  }
  let n = 2.0 + 0.8284271247461903 * s;
  let tn1 = pow(t, n - 1.0);
  let tn = tn1 * t;
  let uu = pow(1.0 + tn, 1.0 / n);
  return (hi * uu - R) * (1.0 + tn) / (uu * sqrt(1.0 + tn1 * tn1));
}
fn mb_capsule_tail(along: f32, across: f32, ha: f32, hc: f32, rr: f32) -> f32 {
  let k = mb_capsule_room(ha, rr);
  let tight = 1.0 - mb_smoothness(rr, hc);
  if (k <= 0.0 || tight <= 0.0) { return 0.0; }
  let e = mb_capsule_ease((ha - along) / rr, k);
  if (e == 0.0) { return 0.0; }
  let qa = along - ha + rr;
  let qc = across - hc + rr;
  let ma = max(qa, 0.0);
  let mc = max(qc, 0.0);
  let l = sqrt(ma * ma + mc * mc);
  let n = select(select(0.0, 1.0, qc >= qa), mc / l, l > 0.0);
  return tight * e * rr * n;
}
fn mb_sd_corner(p: vec2<f32>, hs: vec2<f32>, r: f32, s: f32, band: f32) -> f32 {
  if (s < 0.0) { return mb_corner_shape(p, hs, r, 0.0, band); }
  let d = mb_corner_shape(p, hs, r, s, band);
  let rr = min(r * (1.0 + 0.25 * s), min(hs.x, hs.y));
  if (s >= 1.0 || rr <= 0.0) { return d; }
  let a = abs(p);
  return d + (1.0 - s) * (mb_capsule_tail(a.x, a.y, hs.x, hs.y, rr) + mb_capsule_tail(a.y, a.x, hs.y, hs.x, rr));
}
fn mb_corner_of(p: vec2<f32>, r: vec4<f32>) -> f32 {
  return select(select(r.z, r.y, p.y < 0.0), select(r.w, r.x, p.y < 0.0), p.x < 0.0);
}
fn mb_clip_corner(p: vec2<f32>, k: vec2<f32>, inward: vec2<f32>, hs: vec2<f32>, r: f32, s: f32, band: f32) -> f32 {
  let R = r * (1.0 + 0.25 * max(s, 0.0));
  let hv = max(hs, vec2<f32>(R, R));
  return mb_sd_corner(max(hv - (p - k) * inward, vec2<f32>(0.0, 0.0)), hv, r, s, band);
}
fn mb_sd_clip(p: vec2<f32>, c: vec4<f32>, r: vec4<f32>, s: vec4<f32>, band: f32) -> f32 {
  let hs = max((c.zw - c.xy) * 0.5, vec2<f32>(0.0, 0.0));
  let q = abs(p - (c.xy + hs)) - hs;
  var d = length(max(q, vec2<f32>(0.0, 0.0))) + min(max(q.x, q.y), 0.0);
  let tl = p - c.xy;
  let br = c.zw - p;
  if (r.x > 0.0) {
    let lx = r.x * select(select(1.75, 1.25, s.x >= 1.0), 1.0, s.x < 0.0);
    if (tl.x < lx && tl.y < lx) { d = max(d, mb_clip_corner(p, c.xy, vec2<f32>(1.0, 1.0), hs, r.x, s.x, band)); }
  }
  if (r.y > 0.0) {
    let ly = r.y * select(select(1.75, 1.25, s.y >= 1.0), 1.0, s.y < 0.0);
    if (br.x < ly && tl.y < ly) { d = max(d, mb_clip_corner(p, c.zy, vec2<f32>(-1.0, 1.0), hs, r.y, s.y, band)); }
  }
  if (r.z > 0.0) {
    let lz = r.z * select(select(1.75, 1.25, s.z >= 1.0), 1.0, s.z < 0.0);
    if (br.x < lz && br.y < lz) { d = max(d, mb_clip_corner(p, c.zw, vec2<f32>(-1.0, -1.0), hs, r.z, s.z, band)); }
  }
  if (r.w > 0.0) {
    let lw = r.w * select(select(1.75, 1.25, s.w >= 1.0), 1.0, s.w < 0.0);
    if (tl.x < lw && br.y < lw) { d = max(d, mb_clip_corner(p, c.xw, vec2<f32>(1.0, -1.0), hs, r.w, s.w, band)); }
  }
  return d;
}
fn mb_sd_box(p: vec2<f32>, hs: vec2<f32>, r: f32, band: f32) -> f32 {
  let room = min(hs.x, hs.y);
  if (r < 0.0) { return mb_sd_corner(p, hs, min(-r, room), -1.0, band); }
  let rr = min(r, room);
  return mb_sd_corner(p, hs, rr, mb_smoothness(rr, room), band);
}
`;

  const WGPU_POST_WGSL = `
override POST_MODE: i32 = 0;

struct PostUniforms {
  u_a: vec4<f32>,
  u_b: vec4<f32>,
  u_c: array<vec4<f32>, 9>,
};

@group(0) @binding(0) var<uniform> pu: PostUniforms;
@group(0) @binding(1) var u_src: texture_2d<f32>;
@group(0) @binding(2) var u_lv1: texture_2d<f32>;
@group(0) @binding(3) var u_lv2: texture_2d<f32>;
@group(0) @binding(4) var u_lv3: texture_2d<f32>;
@group(0) @binding(5) var s_post: sampler;

${WGPU_CORNERS_WGSL}

fn mb_max4(v: vec4<f32>) -> f32 { return max(max(v.x, v.y), max(v.z, v.w)); }
fn mb_contained_rect_dist(p: vec2<f32>, c: vec4<f32>) -> f32 {
  let hs = (c.zw - c.xy) * 0.5;
  let q = abs(p - c.xy - hs) - hs;
  return length(max(q, vec2<f32>(0.0, 0.0))) + min(max(q.x, q.y), 0.0);
}
fn mb_contained_clip_dist(p: vec2<f32>, c: vec4<f32>, r: vec4<f32>, s: vec4<f32>) -> f32 {
  let hs = max((c.zw - c.xy) * 0.5, vec2<f32>(0.0, 0.0));
  let q = abs(p - (c.xy + hs)) - hs;
  var d = length(max(q, vec2<f32>(0.0, 0.0))) + min(max(q.x, q.y), 0.0);
  if (r.x > 0.0) { d = max(d, mb_clip_corner(p, vec2<f32>(c.x, c.y), vec2<f32>( 1.0,  1.0), hs, r.x, s.x, 1e9)); }
  if (r.y > 0.0) { d = max(d, mb_clip_corner(p, vec2<f32>(c.z, c.y), vec2<f32>(-1.0,  1.0), hs, r.y, s.y, 1e9)); }
  if (r.z > 0.0) { d = max(d, mb_clip_corner(p, vec2<f32>(c.z, c.w), vec2<f32>(-1.0, -1.0), hs, r.z, s.z, 1e9)); }
  if (r.w > 0.0) { d = max(d, mb_clip_corner(p, vec2<f32>(c.x, c.w), vec2<f32>( 1.0, -1.0), hs, r.w, s.w, 1e9)); }
  return d;
}
fn mb_contained_dist(p: vec2<f32>, box: vec4<f32>, rr: vec4<f32>, clip: vec4<f32>, rc: vec4<f32>, rs: vec4<f32>,
                     outer: vec4<f32>, orc: vec4<f32>, ors: vec4<f32>) -> f32 {
  let hs = (box.zw - box.xy) * 0.5;
  let q = p - box.xy - hs;
  var d = max(mb_sd_box(q, hs, mb_corner_of(q, rr), 1e9), mb_contained_clip_dist(p, clip, rc, rs));
  if (mb_max4(orc) > 0.0) { d = max(d, mb_contained_clip_dist(p, outer, orc, ors)); }
  return d;
}
fn mb_contained_corner(p: vec2<f32>, c: vec4<f32>, r: vec4<f32>, pad: f32) -> bool {
  let ar = abs(r);
  let R = ar * 2.5 + vec4<f32>(pad, pad, pad, pad);
  return (ar.x > 0.0 && p.x < c.x + R.x && p.y < c.y + R.x) ||
         (ar.y > 0.0 && p.x > c.z - R.y && p.y < c.y + R.y) ||
         (ar.z > 0.0 && p.x > c.z - R.z && p.y > c.w - R.z) ||
         (ar.w > 0.0 && p.x < c.x + R.w && p.y > c.w - R.w);
}
fn mb_contained_point(p: vec2<f32>, box: vec4<f32>, rr: vec4<f32>, clip: vec4<f32>, rc: vec4<f32>, rs: vec4<f32>,
                      outer: vec4<f32>, orc: vec4<f32>, ors: vec4<f32>, pixel: f32) -> vec2<f32> {
  let pad = 1.5 * pixel;
  if (!mb_contained_corner(p, box, rr, pad) && !mb_contained_corner(p, clip, rc, pad) &&
      !mb_contained_corner(p, outer, orc, pad)) { return p; }
  var lo = max(box.xy, clip.xy);
  var hi = min(box.zw, clip.zw);
  if (mb_max4(orc) > 0.0) { lo = max(lo, outer.xy); hi = min(hi, outer.zw); }
  var inside = (lo + hi) * 0.5;
  var outside = p;
  var id: f32 = 0.0;
  var inset: f32 = 0.0;
  for (var i = 0; i < 17; i = i + 1) {
    var probe = p;
    if (i == 1) { probe = (lo + hi) * 0.5; }
    else if (i == 2) { probe = clamp((clip.xy + clip.zw) * 0.5, lo, hi); }
    else if (i == 3) { probe = clamp((box.xy + box.zw) * 0.5, lo, hi); }
    else if (i == 4) { probe = select(inside, clamp((outer.xy + outer.zw) * 0.5, lo, hi), mb_max4(orc) > 0.0); }
    else if (i > 4) { probe = (outside + inside) * 0.5; }
    let d = mb_contained_dist(probe, box, rr, clip, rc, rs, outer, orc, ors);
    if (i == 0) {
      if (d <= -pad) { return p; }
      var straight = max(mb_contained_rect_dist(p, box), mb_contained_rect_dist(p, clip));
      if (mb_max4(orc) > 0.0) { straight = max(straight, mb_contained_rect_dist(p, outer)); }
      if (d <= straight + 0.001 * pixel) { return p; }
    } else if (i <= 4) {
      if (i == 1 || d < id) { inside = probe; id = d; }
      if (i == 4) {
        if (id >= 0.0) { return p; }
        inset = min(pad, -id * 0.5);
      }
    } else if (d > -inset) {
      outside = probe;
    } else {
      inside = probe;
    }
  }
  return inside;
}

@vertex
fn vs_post(@builtin(vertex_index) vid: u32) -> @builtin(position) vec4<f32> {
  var pts = array<vec2<f32>, 3>(
    vec2<f32>(-1.0, -1.0),
    vec2<f32>( 3.0, -1.0),
    vec2<f32>(-1.0,  3.0)
  );
  return vec4<f32>(pts[vid], 0.0, 1.0);
}

// A progressive blur's look at deviation target_px (whole-size pixels) from its levels: u_src whole size, u_lv1..3
// each Gaussian to sp^(j/k); under lv1's an exact 3x3 / 7x7 Gaussian of u_src going over to lv1, above it between
// the levels by the log of the deviation, at sp or more the top level itself
fn mb_prog_bezier(r: f32, cb: vec4<f32>) -> f32 {
  let x = 1.0 - clamp(r, 0.0, 1.0);
  if (x <= 0.0) { return 1.0; }
  if (x >= 1.0) { return 0.0; }
  let ax = 3.0 * cb.x - 3.0 * cb.z + 1.0;
  let bx = 3.0 * cb.z - 6.0 * cb.x;
  let cx = 3.0 * cb.x;
  var lo: f32 = 0.0;
  var hi: f32 = 1.0;
  var t: f32 = x;
  var step_sz: f32 = 1.0;
  for (var i: i32 = 0; i < 24; i = i + 1) {
    let fx = ((ax * t + bx) * t + cx) * t - x;
    if (fx == 0.0) { break; }
    if (fx < 0.0) { lo = t; } else { hi = t; }
    if (hi - lo <= 2e-6) { t = 0.5 * (lo + hi); break; }
    let dx = (3.0 * ax * t + 2.0 * bx) * t + cx;
    if (dx > 1e-6 && abs(2.0 * fx) < step_sz * dx) {
      let dt = fx / dx;
      let nt = t - dt;
      if (nt > lo && nt < hi) {
        if (abs(dt) <= 2e-6 && dx > 0.02) { t = nt; break; }
        step_sz = abs(dt);
        t = nt;
        continue;
      }
    }
    step_sz = 0.5 * (hi - lo);
    t = 0.5 * (lo + hi);
  }
  let u = 1.0 - t;
  let y = 3.0 * u * u * t * cb.y + 3.0 * u * t * t * cb.w + t * t * t;
  return clamp(1.0 - y, 0.0, 1.0);
}
fn mb_prog_pyr(fc: vec4<f32>, m0: vec4<f32>, m1: vec4<f32>, m2: vec4<f32>, m3: vec4<f32>, sp: f32, kf: f32, target_px: f32) -> vec4<f32> {
  let ki = i32(kf + 0.5);
  if (target_px >= sp) {
    if (ki <= 1) { return textureSampleLevel(u_lv1, s_post, clamp(fc.xy * m1.xy, m1.xy * 1.0, m1.zw), 0.0); }
    if (ki == 2) { return textureSampleLevel(u_lv2, s_post, clamp(fc.xy * m2.xy, m2.xy * 2.0, m2.zw), 0.0); }
    return textureSampleLevel(u_lv3, s_post, clamp(fc.xy * m3.xy, m3.xy * 4.0, m3.zw), 0.0);
  }
  let sig1 = pow(sp, 1.0 / kf);
  if (target_px <= sig1 || kf <= 1.05) {
    let uv0_min = m0.xy * 0.5;
    let uv0_max = m0.zw;
    let c_uv = fc.xy * m0.xy;
    var g_small: vec4<f32>;
    if (target_px <= 0.01) {
      g_small = textureSampleLevel(u_src, s_post, clamp(c_uv, uv0_min, uv0_max), 0.0);
    } else if (target_px <= 0.55) {
      let inv2 = -0.5 / (target_px * target_px);
      let w1 = exp(inv2);
      let o1 = w1 / (0.5 + w1);
      let ox = vec2<f32>(o1, 0.0) * m0.xy;
      let oy = vec2<f32>(0.0, o1) * m0.xy;
      g_small = (textureSampleLevel(u_src, s_post, clamp(c_uv - ox - oy, uv0_min, uv0_max), 0.0) +
                 textureSampleLevel(u_src, s_post, clamp(c_uv + ox - oy, uv0_min, uv0_max), 0.0) +
                 textureSampleLevel(u_src, s_post, clamp(c_uv - ox + oy, uv0_min, uv0_max), 0.0) +
                 textureSampleLevel(u_src, s_post, clamp(c_uv + ox + oy, uv0_min, uv0_max), 0.0)) * 0.25;
    } else {
      let inv2 = -0.5 / (target_px * target_px);
      let w1 = exp(inv2);
      let w2 = exp(4.0 * inv2);
      let w3 = exp(9.0 * inv2);
      let W1 = 0.5 + w1;
      let W2 = w2 + w3;
      let o1 = w1 / W1;
      let o2 = (2.0 * w2 + 3.0 * w3) / max(W2, 1e-6);
      let inv_sum = 0.5 / (W1 + W2);
      let p1 = W1 * inv_sum;
      let p2 = W2 * inv_sum;
      var ox = array<f32, 4>(-o2, -o1, o1, o2);
      var pw = array<f32, 4>(p2, p1, p1, p2);
      g_small = vec4<f32>(0.0);
      for (var iy = 0; iy < 4; iy = iy + 1) {
        var row = vec4<f32>(0.0);
        let uy = clamp(c_uv.y + ox[iy] * m0.y, uv0_min.y, uv0_max.y);
        for (var ix = 0; ix < 4; ix = ix + 1) {
          let ux = clamp(c_uv.x + ox[ix] * m0.x, uv0_min.x, uv0_max.x);
          row = row + textureSampleLevel(u_src, s_post, vec2<f32>(ux, uy), 0.0) * pw[ix];
        }
        g_small = g_small + row * pw[iy];
      }
    }
    let blend_lo = min(1.1, sig1 * 0.45);
    let bt = clamp((target_px - blend_lo) / max(sig1 - blend_lo, 1e-4), 0.0, 1.0);
    let blend1 = select(0.0, pow(bt, 1.8), bt > 0.0);
    if (blend1 > 0.0) {
      let c_lv1 = textureSampleLevel(u_lv1, s_post, clamp(fc.xy * m1.xy, m1.xy * 1.0, m1.zw), 0.0);
      return mix(g_small, c_lv1, blend1);
    }
    return g_small;
  }
  // three levels (k 3): lv2 at the soft core, 3.25 of 32 (mb_prog_level_px), between lv1 and lv3 by the log of the
  // deviation, so a core of lv2 is a level itself, never lv1 mixed in
  if (kf > 2.5) {
    let sig2 = min(pow(sp, 2.0 / 3.0), max(sig1 * 1.35, sp * 0.1015625));
    if (target_px <= sig2) {
      return mix(textureSampleLevel(u_lv1, s_post, clamp(fc.xy * m1.xy, m1.xy * 1.0, m1.zw), 0.0), textureSampleLevel(u_lv2, s_post, clamp(fc.xy * m2.xy, m2.xy * 2.0, m2.zw), 0.0), clamp(log(target_px / sig1) / max(log(sig2 / sig1), 1e-4), 0.0, 1.0));
    }
    return mix(textureSampleLevel(u_lv2, s_post, clamp(fc.xy * m2.xy, m2.xy * 2.0, m2.zw), 0.0), textureSampleLevel(u_lv3, s_post, clamp(fc.xy * m3.xy, m3.xy * 4.0, m3.zw), 0.0), clamp(log(target_px / sig2) / max(log(sp / sig2), 1e-4), 0.0, 1.0));
  }
  let lv_u = clamp(1.0 + (kf - 1.0) * log(target_px / sig1) / max(log(sp / sig1), 1e-4), 1.0, kf);
  var idx = min(i32(floor(lv_u)), ki - 1);
  if (idx < 0) { idx = 0; }
  let f = lv_u - f32(idx);
  var c0: vec4<f32>;
  var c1: vec4<f32>;
  if (idx == 0) {
    c0 = textureSampleLevel(u_src, s_post, clamp(fc.xy * m0.xy, m0.xy * 0.5, m0.zw), 0.0);
    c1 = textureSampleLevel(u_lv1, s_post, clamp(fc.xy * m1.xy, m1.xy * 1.0, m1.zw), 0.0);
  } else if (idx == 1) {
    c0 = textureSampleLevel(u_lv1, s_post, clamp(fc.xy * m1.xy, m1.xy * 1.0, m1.zw), 0.0);
    c1 = textureSampleLevel(u_lv2, s_post, clamp(fc.xy * m2.xy, m2.xy * 2.0, m2.zw), 0.0);
  } else {
    c0 = textureSampleLevel(u_lv2, s_post, clamp(fc.xy * m2.xy, m2.xy * 2.0, m2.zw), 0.0);
    c1 = textureSampleLevel(u_lv3, s_post, clamp(fc.xy * m3.xy, m3.xy * 4.0, m3.zw), 0.0);
  }
  return mix(c0, c1, f);
}

@fragment
fn fs_post(@builtin(position) fc: vec4<f32>) -> @location(0) vec4<f32> {
  let ts = pu.u_a.xy;
  let lo = ts * 0.5;
  let hi = pu.u_b.xy;
  if (POST_MODE == 8) {
    let c = floor(fc.xy) * 4.0 + vec2<f32>(2.0);
    let o4 = vec4<f32>(-3.0333333, -0.9545454, 0.9545454, 3.0333333);
    let w4 = vec4<f32>(0.15625, 0.34375, 0.34375, 0.15625);
    var acc = vec4<f32>(0.0);
    for (var iy = 0; iy < 4; iy = iy + 1) {
      let uy = clamp((c.y + o4[iy]) * ts.y, lo.y, hi.y);
      let row = textureSampleLevel(u_src, s_post, vec2<f32>(clamp((c.x + o4.x) * ts.x, lo.x, hi.x), uy), 0.0) * w4.x +
                textureSampleLevel(u_src, s_post, vec2<f32>(clamp((c.x + o4.y) * ts.x, lo.x, hi.x), uy), 0.0) * w4.y +
                textureSampleLevel(u_src, s_post, vec2<f32>(clamp((c.x + o4.z) * ts.x, lo.x, hi.x), uy), 0.0) * w4.z +
                textureSampleLevel(u_src, s_post, vec2<f32>(clamp((c.x + o4.w) * ts.x, lo.x, hi.x), uy), 0.0) * w4.w;
      acc = acc + row * w4[iy];
    }
    return acc;
  }
  if (POST_MODE == 7) {
    let uv = fc.xy * ts;
    let m = i32(pu.u_c[4].x + 0.5);
    let flat4 = pu.u_c[4].y > 0.5;
    let taps = select(2 * m - 1, 4, flat4);
    var acc = vec4<f32>(0.0);
    var wsum: f32 = 0.0;
    for (var b = 0; b < 13; b = b + 1) {
      if (b >= taps) { break; }
      let bi = select((b + 1) / 2, b, flat4);
      let pb = pu.u_c[bi / 2];
      var oy = select(select(pb.z, pb.x, (bi & 1) == 0), pu.u_c[0][b], flat4);
      let wy = select(select(pb.w, pb.y, (bi & 1) == 0), pu.u_c[1][b], flat4);
      if (!flat4 && (b & 1) == 0 && b > 0) { oy = -oy; }
      var row = vec4<f32>(0.0);
      var rs: f32 = 0.0;
      for (var a = 0; a < 13; a = a + 1) {
        if (a >= taps) { break; }
        let ai = select((a + 1) / 2, a, flat4);
        let pa = pu.u_c[ai / 2];
        var ox = select(select(pa.z, pa.x, (ai & 1) == 0), pu.u_c[0][a], flat4);
        let wx = select(select(pa.w, pa.y, (ai & 1) == 0), pu.u_c[1][a], flat4);
        if (!flat4 && (a & 1) == 0 && a > 0) { ox = -ox; }
        row = row + textureSampleLevel(u_src, s_post, clamp(uv + vec2<f32>(ox, oy) * ts, lo, hi), 0.0) * wx;
        rs = rs + wx;
      }
      acc = acc + (row / rs) * wy;
      wsum = wsum + wy;
    }
    return acc / wsum;
  }
  if (POST_MODE == 6) {
    let uv = fc.xy * ts;
    let dir = pu.u_b.zw * ts;
    let sg = pu.u_a.w;
    let k = -0.5 / (sg * sg);
    let c0 = textureSampleLevel(u_src, s_post, clamp(uv, lo, hi), 0.0);
    var oS = c0;
    var oL = pow(max(c0.rgb, vec3<f32>(0.0)), vec3<f32>(2.2));
    var wsum: f32 = 1.0;
    let n = i32(ceil(sg * 3.0));
    for (var i = 1; i <= 64; i = i + 2) {
      if (i > n) { break; }
      let fi = f32(i);
      let fi1 = f32(i + 1);
      let w1 = exp((fi * fi) * k);
      let w2 = exp((fi1 * fi1) * k);
      let w = w1 + w2;
      let off = (fi * w1 + fi1 * w2) / w;
      let cp = textureSampleLevel(u_src, s_post, clamp(uv + dir * off, lo, hi), 0.0);
      let cm = textureSampleLevel(u_src, s_post, clamp(uv - dir * off, lo, hi), 0.0);
      oS = oS + (cp + cm) * w;
      oL = oL + (pow(max(cp.rgb, vec3<f32>(0.0)), vec3<f32>(2.2)) + pow(max(cm.rgb, vec3<f32>(0.0)), vec3<f32>(2.2))) * w;
      wsum = wsum + 2.0 * w;
    }
    let outS = oS / wsum;
    let outL = pow(max(oL / wsum, vec3<f32>(0.0)), vec3<f32>(1.0 / 2.2));
    let bw = smoothstep(0.55, 0.82, 0.2126 * outS.r + 0.7152 * outS.g + 0.0722 * outS.b);
    return vec4<f32>(mix(outS.rgb, outL, bw), outS.a);
  }
  if (POST_MODE == 5) {
    var cSharp: vec4<f32>;
    let sg = pu.u_a.w;
    if (sg > 0.3) {
      let uv = fc.xy * ts;
      let dir = pu.u_b.zw * ts;
      let k = -0.5 / (sg * sg);
      var o_sum = textureSampleLevel(u_src, s_post, clamp(uv, lo, hi), 0.0);
      var wsum: f32 = 1.0;
      let n = i32(ceil(sg * 3.0));
      for (var i = 1; i <= 64; i = i + 2) {
        if (i > n) { break; }
        let fi = f32(i);
        let fi1 = f32(i + 1);
        let w1 = exp((fi * fi) * k);
        let w2 = exp((fi1 * fi1) * k);
        let w = w1 + w2;
        let off = (fi * w1 + fi1 * w2) / w;
        o_sum = o_sum + (textureSampleLevel(u_src, s_post, clamp(uv + dir * off, lo, hi), 0.0) +
                         textureSampleLevel(u_src, s_post, clamp(uv - dir * off, lo, hi), 0.0)) * w;
        wsum = wsum + 2.0 * w;
      }
      cSharp = o_sum / wsum;
    } else if (pu.u_c[4].w > 0.001) {
      let uv = fc.xy * ts;
      let ox = vec2<f32>(pu.u_c[4].w, 0.0) * ts;
      let oy = vec2<f32>(0.0, pu.u_c[4].w) * ts;
      cSharp = (textureSampleLevel(u_src, s_post, clamp(uv - ox - oy, lo, hi), 0.0) +
                textureSampleLevel(u_src, s_post, clamp(uv + ox - oy, lo, hi), 0.0) +
                textureSampleLevel(u_src, s_post, clamp(uv - ox + oy, lo, hi), 0.0) +
                textureSampleLevel(u_src, s_post, clamp(uv + ox + oy, lo, hi), 0.0)) * 0.25;
    } else {
      cSharp = textureSampleLevel(u_src, s_post, clamp(fc.xy * ts, lo, hi), 0.0);
    }
    let cWide = textureSampleLevel(u_lv3, s_post, clamp(fc.xy * pu.u_c[5].xy, pu.u_c[5].zw * 0.5, pu.u_c[4].xy), 0.0);
    return mix(cWide, cSharp, pu.u_c[4].z);
  }
  if (POST_MODE == 4) {
    let p = pu.u_c[0].xy + fc.xy * pu.u_c[0].zw;
    var ramp: f32 = 1.0;
    if (pu.u_c[1].y != 0.0) { ramp = ramp * clamp((p.y - pu.u_c[1].x) / abs(pu.u_c[1].y), 0.0, 1.0); }
    if (pu.u_c[1].w != 0.0) { ramp = ramp * clamp((pu.u_c[1].z - p.y) / abs(pu.u_c[1].w), 0.0, 1.0); }
    if (pu.u_c[2].y != 0.0) { ramp = ramp * clamp((p.x - pu.u_c[2].x) / abs(pu.u_c[2].y), 0.0, 1.0); }
    if (pu.u_c[2].w != 0.0) { ramp = ramp * clamp((pu.u_c[2].z - p.x) / abs(pu.u_c[2].w), 0.0, 1.0); }
    let sp = max(pu.u_c[3].x, 1.0);
    let kf = pu.u_c[3].y;
    let m0 = pu.u_c[4];
    let m1 = pu.u_c[5];
    let m2 = pu.u_c[6];
    let m3 = pu.u_c[7];
    if (kf < 0.5) { return textureSampleLevel(u_src, s_post, clamp(fc.xy * m0.xy, m0.xy * 0.5, m0.zw), 0.0); }
    let r = clamp(ramp, 0.0, 1.0);
    if (r <= 0.0) { return textureSampleLevel(u_src, s_post, clamp(fc.xy * m0.xy, m0.xy * 0.5, m0.zw), 0.0); }
    // UIScrollEdgeEffect.soft: the mask m, easeInEaseOut (0.52 smoothstep + 0.48 smootherstep, within 1/255), drives
    // two Gaussians from the same levels, a core of 3.25/32 of the deviation (lv2 whole) under the whole deviation (lv3;
    // with fewer levels sp sqrt(m)), the halo 0.60 m of it; whole (r 1) the core still shows: no seam where the ramp tops out
    var m: f32;
    if (pu.u_c[3].w > 0.5) {
      m = mb_prog_bezier(r, pu.u_c[8]);
    } else {
      let s3 = r * r * (3.0 - 2.0 * r);
      let s5 = r * r * r * (r * (r * 6.0 - 15.0) + 10.0);
      m = 0.52 * s3 + 0.48 * s5;
    }
    let core_px = sp * 0.1015625 * m;
    let w_halo = 0.60 * m;
    let c_core = mb_prog_pyr(fc, m0, m1, m2, m3, sp, kf, core_px);
    var c_halo: vec4<f32>;
    if (kf > 2.5) {
      c_halo = textureSampleLevel(u_lv3, s_post, clamp(fc.xy * m3.xy, m3.xy * 4.0, m3.zw), 0.0);
    } else {
      c_halo = mb_prog_pyr(fc, m0, m1, m2, m3, sp, kf, sp * sqrt(m));
    }
    return mix(c_core, c_halo, w_halo);
  }
  if (POST_MODE == 3) {
    var p = pu.u_c[0].xy + fc.xy * pu.u_c[0].zw;
    p = mb_contained_point(p, pu.u_c[1], pu.u_c[2], pu.u_c[3], pu.u_c[4], pu.u_c[5], pu.u_c[6], pu.u_c[7], pu.u_c[8], pu.u_c[0].z);
    return textureSampleLevel(u_src, s_post, clamp((p - pu.u_c[0].xy) / pu.u_c[0].zw * ts, lo, hi), 0.0);
  }
  if (POST_MODE == 1) {
    let uv = fc.xy * 2.0 * ts;
    var s = textureSampleLevel(u_src, s_post, clamp(uv, lo, hi), 0.0) * 4.0;
    s = s + textureSampleLevel(u_src, s_post, clamp(uv - ts, lo, hi), 0.0);
    s = s + textureSampleLevel(u_src, s_post, clamp(uv + ts, lo, hi), 0.0);
    s = s + textureSampleLevel(u_src, s_post, clamp(uv + vec2<f32>(ts.x, -ts.y), lo, hi), 0.0);
    s = s + textureSampleLevel(u_src, s_post, clamp(uv + vec2<f32>(-ts.x, ts.y), lo, hi), 0.0);
    return s / 8.0;
  }
  let uv = fc.xy * ts;
  let dir = pu.u_b.zw * ts;
  let sg = pu.u_a.w;
  let k = -0.5 / (sg * sg);
  var s = textureSampleLevel(u_src, s_post, clamp(uv, lo, hi), 0.0);
  var wsum: f32 = 1.0;
  let n = i32(ceil(sg * 3.0));
  for (var i = 1; i <= 64; i = i + 2) {
    if (i > n) { break; }
    let fi = f32(i);
    let fi1 = f32(i + 1);
    let w1 = exp((fi * fi) * k);
    let w2 = exp((fi1 * fi1) * k);
    let w = w1 + w2;
    let off = (fi * w1 + fi1 * w2) / w;
    s = s + (textureSampleLevel(u_src, s_post, clamp(uv + dir * off, lo, hi), 0.0) +
             textureSampleLevel(u_src, s_post, clamp(uv - dir * off, lo, hi), 0.0)) * w;
    wsum = wsum + 2.0 * w;
  }
  return s / wsum;
}
`;

  const WGPU_BLUR_COMPUTE_WGSL = `
struct BlurCsUniforms {
  dims: vec4<u32>,
  crop: vec4<f32>,
  params: vec4<f32>,
  lv3map: vec4<f32>,
  lv3lim: vec4<f32>,
};

@group(0) @binding(0) var<uniform> cu: BlurCsUniforms;
@group(0) @binding(1) var u_src: texture_2d<f32>;
@group(0) @binding(2) var u_lv3: texture_2d<f32>;
@group(0) @binding(3) var s_lin: sampler;
@group(0) @binding(4) var u_dst: texture_storage_2d<rgba8unorm, write>;

var<workgroup> cs_tile: array<u32, 512>;
var<workgroup> cs_w: array<f32, 33>;
var<workgroup> cs_hw: array<f32, 16>;
var<workgroup> cs_hoff: array<f32, 16>;

@compute @workgroup_size(16, 16, 1)
fn cs_down2_crop(@builtin(global_invocation_id) gid: vec3<u32>) {
  let gx = gid.x;
  let gy = gid.y;
  let dw = cu.dims.z;
  let dh = cu.dims.w;
  if (gx >= dw || gy >= dh) {
    if (cu.params.w > 0.5 && gx <= dw + 1u && gy <= dh + 1u) {
      let td = textureDimensions(u_dst);
      if (gx < td.x && gy < td.y) {
        textureStore(u_dst, vec2<i32>(i32(gx), i32(gy)), vec4<f32>(0.0));
      }
    }
    return;
  }
  let inv = cu.crop.zw;
  let lo = (cu.crop.xy + vec2<f32>(0.5)) * inv;
  let hi = (cu.crop.xy + vec2<f32>(f32(cu.dims.x), f32(cu.dims.y)) - vec2<f32>(0.5)) * inv;
  let uv = (cu.crop.xy + vec2<f32>(f32(gx) * 2.0 + 1.0, f32(gy) * 2.0 + 1.0)) * inv;
  var s = textureSampleLevel(u_src, s_lin, clamp(uv, lo, hi), 0.0) * 4.0;
  s = s + textureSampleLevel(u_src, s_lin, clamp(uv - inv, lo, hi), 0.0);
  s = s + textureSampleLevel(u_src, s_lin, clamp(uv + inv, lo, hi), 0.0);
  s = s + textureSampleLevel(u_src, s_lin, clamp(uv + vec2<f32>(inv.x, -inv.y), lo, hi), 0.0);
  s = s + textureSampleLevel(u_src, s_lin, clamp(uv + vec2<f32>(-inv.x, inv.y), lo, hi), 0.0);
  textureStore(u_dst, vec2<i32>(i32(gx), i32(gy)), s * 0.125);
}

@compute @workgroup_size(16, 16, 1)
fn cs_down4_crop(@builtin(global_invocation_id) gid: vec3<u32>) {
  let gx = gid.x;
  let gy = gid.y;
  let dw = cu.dims.z;
  let dh = cu.dims.w;
  if (gx >= dw || gy >= dh) {
    if (cu.params.w > 0.5 && gx <= dw + 1u && gy <= dh + 1u) {
      let td = textureDimensions(u_dst);
      if (gx < td.x && gy < td.y) {
        textureStore(u_dst, vec2<i32>(i32(gx), i32(gy)), vec4<f32>(0.0));
      }
    }
    return;
  }
  let inv = cu.crop.zw;
  let lo = (cu.crop.xy + vec2<f32>(0.5)) * inv;
  let hi = (cu.crop.xy + vec2<f32>(f32(cu.dims.x), f32(cu.dims.y)) - vec2<f32>(0.5)) * inv;
  let c = cu.crop.xy + vec2<f32>(f32(gx) * 4.0 + 2.0, f32(gy) * 4.0 + 2.0);
  let o4 = vec4<f32>(-3.0333333, -0.9545454, 0.9545454, 3.0333333);
  let w4 = vec4<f32>(0.15625, 0.34375, 0.34375, 0.15625);
  var acc = vec4<f32>(0.0);
  for (var iy = 0; iy < 4; iy = iy + 1) {
    let uy = clamp((c.y + o4[iy]) * inv.y, lo.y, hi.y);
    let row = textureSampleLevel(u_src, s_lin, vec2<f32>(clamp((c.x + o4.x) * inv.x, lo.x, hi.x), uy), 0.0) * w4.x +
              textureSampleLevel(u_src, s_lin, vec2<f32>(clamp((c.x + o4.y) * inv.x, lo.x, hi.x), uy), 0.0) * w4.y +
              textureSampleLevel(u_src, s_lin, vec2<f32>(clamp((c.x + o4.z) * inv.x, lo.x, hi.x), uy), 0.0) * w4.z +
              textureSampleLevel(u_src, s_lin, vec2<f32>(clamp((c.x + o4.w) * inv.x, lo.x, hi.x), uy), 0.0) * w4.w;
    acc = acc + row * w4[iy];
  }
  textureStore(u_dst, vec2<i32>(i32(gx), i32(gy)), acc);
}

@compute @workgroup_size(4, 64, 1)
fn cs_blur_hv(
  @builtin(global_invocation_id) gid: vec3<u32>,
  @builtin(local_invocation_id) lid: vec3<u32>,
  @builtin(workgroup_id) wgid: vec3<u32>
) {
  let sw = i32(cu.dims.x);
  let sh = i32(cu.dims.y);
  let dw = cu.dims.z;
  let dh = cu.dims.w;
  let sg = cu.params.x;
  let k = -0.5 / (sg * sg);
  let n = i32(ceil(sg * 3.0));
  let r = min(n + (n & 1), 32);
  let pairs = min((n + 1) >> 1, 16);
  let totalRows = 64 + 2 * r;
  if (lid.x == 0u && lid.y <= 32u) {
    let fi = f32(lid.y);
    cs_w[lid.y] = exp((fi * fi) * k);
  } else if (lid.x == 1u && lid.y < 16u) {
    let fi = f32(lid.y * 2u + 1u);
    let fi1 = fi + 1.0;
    let w1 = exp((fi * fi) * k);
    let w2 = exp((fi1 * fi1) * k);
    let w = w1 + w2;
    cs_hw[lid.y] = w;
    cs_hoff[lid.y] = (fi * w1 + fi1 * w2) / max(w, 1e-20);
  }
  workgroupBarrier();

  let inv = cu.crop.zw;
  let lo = (cu.crop.xy + vec2<f32>(0.5)) * inv;
  let hi = (cu.crop.xy + vec2<f32>(f32(sw), f32(sh)) - vec2<f32>(0.5)) * inv;
  let cx = clamp(i32(wgid.x) * 4 + i32(lid.x), 0, sw - 1);
  let ux = (cu.crop.x + f32(cx) + 0.5) * inv.x;
  let baseY = i32(wgid.y) * 64 - r;

  for (var row = i32(lid.y); row < totalRows; row = row + 64) {
    let cy = clamp(baseY + row, 0, sh - 1);
    let uy = (cu.crop.y + f32(cy) + 0.5) * inv.y;
    var s = textureSampleLevel(u_src, s_lin, clamp(vec2<f32>(ux, uy), lo, hi), 0.0);
    var wsum: f32 = 1.0;
    for (var pi = 0; pi < pairs; pi = pi + 1) {
      let w = cs_hw[u32(pi)];
      let off = cs_hoff[u32(pi)];
      s = s + (textureSampleLevel(u_src, s_lin, vec2<f32>(clamp(ux + inv.x * off, lo.x, hi.x), uy), 0.0) +
               textureSampleLevel(u_src, s_lin, vec2<f32>(clamp(ux - inv.x * off, lo.x, hi.x), uy), 0.0)) * w;
      wsum = wsum + 2.0 * w;
    }
    cs_tile[u32(row) * 4u + lid.x] = pack4x8unorm(s / wsum);
  }
  workgroupBarrier();

  let gx = gid.x;
  let gy = gid.y;
  if (gx >= dw || gy >= dh) {
    if (cu.params.w > 0.5 && gx <= dw + 1u && gy <= dh + 1u) {
      let td = textureDimensions(u_dst);
      if (gx < td.x && gy < td.y) {
        textureStore(u_dst, vec2<i32>(i32(gx), i32(gy)), vec4<f32>(0.0));
      }
    }
    return;
  }
  let centerRow = i32(lid.y) + r;
  var vs = unpack4x8unorm(cs_tile[u32(centerRow) * 4u + lid.x]);
  var vwsum: f32 = 1.0;
  for (var i = 1; i <= r; i = i + 1) {
    let w = cs_w[u32(i)];
    let cp = unpack4x8unorm(cs_tile[u32(centerRow + i) * 4u + lid.x]);
    let cm = unpack4x8unorm(cs_tile[u32(centerRow - i) * 4u + lid.x]);
    vs = vs + (cp + cm) * w;
    vwsum = vwsum + 2.0 * w;
  }
  textureStore(u_dst, vec2<i32>(i32(gx), i32(gy)), vs / vwsum);
}

@compute @workgroup_size(4, 64, 1)
fn cs_blur_hv_wide(
  @builtin(global_invocation_id) gid: vec3<u32>,
  @builtin(local_invocation_id) lid: vec3<u32>,
  @builtin(workgroup_id) wgid: vec3<u32>
) {
  let sw = i32(cu.dims.x);
  let sh = i32(cu.dims.y);
  let dw = cu.dims.z;
  let dh = cu.dims.w;
  let sg = cu.params.x;
  let k = -0.5 / (sg * sg);
  let n = i32(ceil(sg * 3.0));
  let r = min(n + (n & 1), 32);
  let pairs = min((n + 1) >> 1, 16);
  let totalRows = 64 + 2 * r;
  if (lid.x == 0u && lid.y < 16u) {
    let fi = f32(lid.y * 2u + 1u);
    let fi1 = fi + 1.0;
    let w1 = exp((fi * fi) * k);
    let w2 = exp((fi1 * fi1) * k);
    let w = w1 + w2;
    cs_hw[lid.y] = w;
    cs_hoff[lid.y] = (fi * w1 + fi1 * w2) / max(w, 1e-20);
  }
  workgroupBarrier();

  let inv = cu.crop.zw;
  let lo = (cu.crop.xy + vec2<f32>(0.5)) * inv;
  let hi = (cu.crop.xy + vec2<f32>(f32(sw), f32(sh)) - vec2<f32>(0.5)) * inv;
  let cx = clamp(i32(wgid.x) * 4 + i32(lid.x), 0, sw - 1);
  let ux = (cu.crop.x + f32(cx) + 0.5) * inv.x;
  let baseY = i32(wgid.y) * 64 - r;

  for (var row = i32(lid.y); row < totalRows; row = row + 64) {
    let cy = clamp(baseY + row, 0, sh - 1);
    let uy = (cu.crop.y + f32(cy) + 0.5) * inv.y;
    let c0 = textureSampleLevel(u_src, s_lin, clamp(vec2<f32>(ux, uy), lo, hi), 0.0);
    var oS = c0;
    var oL = pow(max(c0.rgb, vec3<f32>(0.0)), vec3<f32>(2.2));
    var wsum: f32 = 1.0;
    for (var pi = 0; pi < pairs; pi = pi + 1) {
      let w = cs_hw[u32(pi)];
      let off = cs_hoff[u32(pi)];
      let cp = textureSampleLevel(u_src, s_lin, vec2<f32>(clamp(ux + inv.x * off, lo.x, hi.x), uy), 0.0);
      let cm = textureSampleLevel(u_src, s_lin, vec2<f32>(clamp(ux - inv.x * off, lo.x, hi.x), uy), 0.0);
      oS = oS + (cp + cm) * w;
      oL = oL + (pow(max(cp.rgb, vec3<f32>(0.0)), vec3<f32>(2.2)) + pow(max(cm.rgb, vec3<f32>(0.0)), vec3<f32>(2.2))) * w;
      wsum = wsum + 2.0 * w;
    }
    let outS = oS / wsum;
    let outL = pow(max(oL / wsum, vec3<f32>(0.0)), vec3<f32>(1.0 / 2.2));
    let bw = smoothstep(0.55, 0.82, 0.2126 * outS.r + 0.7152 * outS.g + 0.0722 * outS.b);
    cs_tile[u32(row) * 4u + lid.x] = pack4x8unorm(vec4<f32>(mix(outS.rgb, outL, bw), outS.a));
  }
  workgroupBarrier();

  let gx = gid.x;
  let gy = gid.y;
  if (gx >= dw || gy >= dh) { return; }
  let centerRow = i32(lid.y) + r;
  let c0 = unpack4x8unorm(cs_tile[u32(centerRow) * 4u + lid.x]);
  var oS = c0;
  var oL = pow(max(c0.rgb, vec3<f32>(0.0)), vec3<f32>(2.2));
  var vwsum: f32 = 1.0;
  for (var pi = 0; pi < pairs; pi = pi + 1) {
    let w = cs_hw[u32(pi)];
    let off = cs_hoff[u32(pi)];
    let lo_i = pi * 2 + 1;
    let f = off - f32(lo_i);
    let cp = mix(
      unpack4x8unorm(cs_tile[u32(centerRow + lo_i) * 4u + lid.x]),
      unpack4x8unorm(cs_tile[u32(centerRow + lo_i + 1) * 4u + lid.x]),
      f
    );
    let cm = mix(
      unpack4x8unorm(cs_tile[u32(centerRow - lo_i) * 4u + lid.x]),
      unpack4x8unorm(cs_tile[u32(centerRow - lo_i - 1) * 4u + lid.x]),
      f
    );
    oS = oS + (cp + cm) * w;
    oL = oL + (pow(max(cp.rgb, vec3<f32>(0.0)), vec3<f32>(2.2)) + pow(max(cm.rgb, vec3<f32>(0.0)), vec3<f32>(2.2))) * w;
    vwsum = vwsum + 2.0 * w;
  }
  let outS = oS / vwsum;
  let outL = pow(max(oL / vwsum, vec3<f32>(0.0)), vec3<f32>(1.0 / 2.2));
  let bw = smoothstep(0.55, 0.82, 0.2126 * outS.r + 0.7152 * outS.g + 0.0722 * outS.b);
  textureStore(u_dst, vec2<i32>(i32(gx), i32(gy)), vec4<f32>(mix(outS.rgb, outL, bw), outS.a));
}

@compute @workgroup_size(4, 64, 1)
fn cs_blur_hv_dual(
  @builtin(global_invocation_id) gid: vec3<u32>,
  @builtin(local_invocation_id) lid: vec3<u32>,
  @builtin(workgroup_id) wgid: vec3<u32>
) {
  let sw = i32(cu.dims.x);
  let sh = i32(cu.dims.y);
  let dw = cu.dims.z;
  let dh = cu.dims.w;
  let sg = cu.params.x;
  let inv = cu.crop.zw;
  let lo = (cu.crop.xy + vec2<f32>(0.5)) * inv;
  let hi = (cu.crop.xy + vec2<f32>(f32(sw), f32(sh)) - vec2<f32>(0.5)) * inv;
  let gx = gid.x;
  let gy = gid.y;
  var cSharp: vec4<f32> = vec4<f32>(0.0);

  if (sg > 0.3) {
    let k = -0.5 / (sg * sg);
    let n = i32(ceil(sg * 3.0));
    let r = min(n + (n & 1), 32);
    let pairs = min((n + 1) >> 1, 16);
    let totalRows = 64 + 2 * r;
    if (lid.x == 0u && lid.y <= 32u) {
      let fi = f32(lid.y);
      cs_w[lid.y] = exp((fi * fi) * k);
    } else if (lid.x == 1u && lid.y < 16u) {
      let fi = f32(lid.y * 2u + 1u);
      let fi1 = fi + 1.0;
      let w1 = exp((fi * fi) * k);
      let w2 = exp((fi1 * fi1) * k);
      let w = w1 + w2;
      cs_hw[lid.y] = w;
      cs_hoff[lid.y] = (fi * w1 + fi1 * w2) / max(w, 1e-20);
    }
    workgroupBarrier();

    let cx = clamp(i32(wgid.x) * 4 + i32(lid.x), 0, sw - 1);
    let ux = (cu.crop.x + f32(cx) + 0.5) * inv.x;
    let baseY = i32(wgid.y) * 64 - r;

    for (var row = i32(lid.y); row < totalRows; row = row + 64) {
      let cy = clamp(baseY + row, 0, sh - 1);
      let uy = (cu.crop.y + f32(cy) + 0.5) * inv.y;
      var s = textureSampleLevel(u_src, s_lin, clamp(vec2<f32>(ux, uy), lo, hi), 0.0);
      var wsum: f32 = 1.0;
      for (var pi = 0; pi < pairs; pi = pi + 1) {
        let w = cs_hw[u32(pi)];
        let off = cs_hoff[u32(pi)];
        s = s + (textureSampleLevel(u_src, s_lin, vec2<f32>(clamp(ux + inv.x * off, lo.x, hi.x), uy), 0.0) +
                 textureSampleLevel(u_src, s_lin, vec2<f32>(clamp(ux - inv.x * off, lo.x, hi.x), uy), 0.0)) * w;
        wsum = wsum + 2.0 * w;
      }
      cs_tile[u32(row) * 4u + lid.x] = pack4x8unorm(s / wsum);
    }
    workgroupBarrier();

    if (gx >= dw || gy >= dh) { return; }
    let centerRow = i32(lid.y) + r;
    var vs = unpack4x8unorm(cs_tile[u32(centerRow) * 4u + lid.x]);
    var vwsum: f32 = 1.0;
    for (var i = 1; i <= r; i = i + 1) {
      let w = cs_w[u32(i)];
      let cp = unpack4x8unorm(cs_tile[u32(centerRow + i) * 4u + lid.x]);
      let cm = unpack4x8unorm(cs_tile[u32(centerRow - i) * 4u + lid.x]);
      vs = vs + (cp + cm) * w;
      vwsum = vwsum + 2.0 * w;
    }
    cSharp = vs / vwsum;
  } else {
    if (gx >= dw || gy >= dh) { return; }
    let fc = vec2<f32>(f32(gx) + 0.5, f32(gy) + 0.5);
    let uv = (cu.crop.xy + fc) * inv;
    if (cu.params.z > 0.001) {
      let ox = vec2<f32>(cu.params.z, 0.0) * inv;
      let oy = vec2<f32>(0.0, cu.params.z) * inv;
      cSharp = (textureSampleLevel(u_src, s_lin, clamp(uv - ox - oy, lo, hi), 0.0) +
                textureSampleLevel(u_src, s_lin, clamp(uv + ox - oy, lo, hi), 0.0) +
                textureSampleLevel(u_src, s_lin, clamp(uv - ox + oy, lo, hi), 0.0) +
                textureSampleLevel(u_src, s_lin, clamp(uv + ox + oy, lo, hi), 0.0)) * 0.25;
    } else {
      cSharp = textureSampleLevel(u_src, s_lin, clamp(uv, lo, hi), 0.0);
    }
  }
  let fc = vec2<f32>(f32(gx) + 0.5, f32(gy) + 0.5);
  let cWide = textureSampleLevel(u_lv3, s_lin, clamp(fc * cu.lv3map.xy, cu.lv3map.zw * 0.5, cu.lv3lim.xy), 0.0);
  textureStore(u_dst, vec2<i32>(i32(gx), i32(gy)), mix(cWide, cSharp, cu.params.y));
}
`;

  const WGPU_AD_WGSL = `
struct AdUniforms {
  u_map: vec4<f32>,
  u_uvc: vec4<f32>,
  u_box: vec4<f32>,
  u_param: vec4<f32>,
  u_ink: vec4<f32>,
};

@group(0) @binding(0) var<uniform> au: AdUniforms;
@group(0) @binding(1) var u_bd: texture_2d<f32>;
@group(0) @binding(2) var u_prev: texture_2d<f32>;
@group(0) @binding(3) var u_peak: texture_2d<f32>;
@group(0) @binding(4) var s_ad: sampler;

@vertex
fn vs_ad_quad(@builtin(vertex_index) vid: u32) -> @builtin(position) vec4<f32> {
  var pts = array<vec2<f32>, 3>(
    vec2<f32>(-1.0, -1.0),
    vec2<f32>( 3.0, -1.0),
    vec2<f32>(-1.0,  3.0)
  );
  return vec4<f32>(pts[vid], 0.0, 1.0);
}

fn ad_luma(c: vec3<f32>) -> f32 { return dot(c, vec3<f32>(0.2126, 0.7152, 0.0722)); }
fn ad_ink_luma(c: vec3<f32>) -> f32 { return dot(c * c, vec3<f32>(0.2126, 0.7152, 0.0722)); }
fn ad_unpack16(rg: vec2<f32>) -> f32 {
  let hi = floor(clamp(rg.x, 0.0, 1.0) * 255.0 + 0.5);
  let lo = floor(clamp(rg.y, 0.0, 1.0) * 255.0 + 0.5);
  return (hi * 256.0 + lo) / 65535.0;
}
fn ad_pack16(v: f32) -> vec2<f32> {
  let q = floor(clamp(v, 0.0, 1.0) * 65535.0 + 0.5);
  let hi = floor(q / 256.0);
  let lo = q - hi * 256.0;
  return vec2<f32>(hi / 255.0, lo / 255.0);
}
fn ad_srgb_to_lin(c: f32) -> f32 {
  return select(pow(max((c + 0.055) / 1.055, 0.0), 2.4), c / 12.92, c <= 0.04045);
}
fn ad_wcag_luma(c: vec3<f32>) -> f32 {
  return 0.2126 * ad_srgb_to_lin(c.r) + 0.7152 * ad_srgb_to_lin(c.g) + 0.0722 * ad_srgb_to_lin(c.b);
}
fn ad_lin_to_srgb(y_in: f32) -> f32 {
  let y = clamp(y_in, 0.0, 1.0);
  return select(1.055 * pow(max(y, 0.0), 1.0 / 2.4) - 0.055, 12.92 * y, y <= 0.0031308);
}
fn ad_bare_ink_for(rgb: vec3<f32>, Lbg: f32) -> vec3<f32> {
  let ch = max(max(rgb.r, rgb.g), rgb.b) - min(min(rgb.r, rgb.g), rgb.b);
  if (ch > 0.08) { return rgb; }
  let origL = ad_luma(rgb);
  let origY = ad_wcag_luma(rgb);
  let tgt = 4.65;
  var out_c: f32 = 0.0;
  if (Lbg >= 0.1792) {
    let pref = select(clamp(1.0 - origL, 0.02, 0.45), origL, origL < 0.5);
    let y_pref = select(ad_srgb_to_lin(pref), origY, origL < 0.5);
    let y_max = max(0.0, (Lbg + 0.05) / tgt - 0.05);
    if (origL < 0.5 && origY <= y_max) { return rgb; }
    out_c = ad_lin_to_srgb(min(y_pref, y_max));
  } else {
    let pref = select(clamp(1.06 - origL, 0.55, 0.98), origL, origL >= 0.5);
    let y_pref = select(ad_srgb_to_lin(pref), origY, origL >= 0.5);
    let y_min = min(1.0, tgt * (Lbg + 0.05) - 0.05);
    if (origL >= 0.5 && origY >= y_min) { return rgb; }
    out_c = ad_lin_to_srgb(max(y_pref, y_min));
  }
  return vec3<f32>(out_c);
}

@fragment
fn fs_ad_peak(@builtin(position) fc: vec4<f32>) -> @location(0) vec4<f32> {
  let lx = i32(fc.x);
  let c = au.u_box.xy;
  let h = au.u_box.zw;
  var peak: f32 = 0.0;
  if (au.u_uvc.z > au.u_uvc.x && au.u_uvc.w > au.u_uvc.y) {
    let rx = max(h.x - 4.0, 0.0);
    let ry = max(h.y - 4.0, 0.0);
    let nx = select(0, i32(clamp(ceil(rx / 8.0), 1.0, 64.0)), rx > 0.0);
    let ny = select(0, i32(clamp(ceil(ry / 8.0), 1.0, 8.0)), ry > 0.0);
    let sx = select(0.0, rx / f32(nx), nx > 0);
    let sy = select(0.0, ry / f32(ny), ny > 0);
    for (var iy = 0; iy <= 16; iy = iy + 1) {
      if (iy > ny * 2) { break; }
      let py = c.y + f32(iy - ny) * sy;
      for (var ix = lx; ix <= 128; ix = ix + 32) {
        if (ix > nx * 2) { break; }
        let px = c.x + f32(ix - nx) * sx;
        let guv = vec2<f32>(px, py) * au.u_map.xy + au.u_map.zw;
        if (guv.x >= au.u_uvc.x && guv.x <= au.u_uvc.z && guv.y >= au.u_uvc.y && guv.y <= au.u_uvc.w) {
          let y = ad_ink_luma(clamp(textureSampleLevel(u_bd, s_ad, guv, 0.0).rgb, vec3<f32>(0.0), vec3<f32>(1.0)));
          if (y > peak) {
            peak = y;
            if (peak >= 0.08) { break; }
          }
        }
      }
      if (peak >= 0.08) { break; }
    }
  }
  return vec4<f32>(clamp(peak, 0.0, 1.0), 0.0, 0.0, 1.0);
}

@fragment
fn fs_ad(@builtin(position) fc: vec4<f32>) -> @location(0) vec4<f32> {
  let is_dark = au.u_param.x;
  let is_inverting = au.u_param.y > 3.5;
  let p1 = au.u_param.y - select(0.0, 4.0, is_inverting);
  let is_through = p1 > 1.5;
  let is_new = p1 - select(0.0, 2.0, is_through);
  let dt = au.u_param.z;
  let hole_y = select(1.0, 0.0, is_dark > 0.5);
  let c = au.u_box.xy;
  let h = au.u_box.zw;
  var sum: f32 = 0.0;
  var mx1: f32 = -1.0;
  var mx2: f32 = -1.0;
  var mn1: f32 = 2.0;
  var mn2: f32 = 2.0;
  for (var iy = -1; iy <= 1; iy = iy + 1) {
    let py = c.y + f32(iy) * (h.y * 0.60);
    for (var ix = -2; ix <= 2; ix = ix + 1) {
      let px = c.x + f32(ix) * (h.x * 0.38);
      let uv = clamp(vec2<f32>(px, py) * au.u_map.xy + au.u_map.zw, au.u_uvc.xy, au.u_uvc.zw);
      let smp = textureSampleLevel(u_bd, s_ad, uv, 0.0);
      let a = select(1.0, clamp(smp.a, 0.0, 1.0), is_through);
      let y = ad_ink_luma(clamp(smp.rgb + vec3<f32>((1.0 - a) * hole_y), vec3<f32>(0.0), vec3<f32>(1.0)));
      sum = sum + y;
      if (y > mx1) { mx2 = mx1; mx1 = y; } else if (y > mx2) { mx2 = y; }
      if (y < mn1) { mn2 = mn1; mn1 = y; } else if (y < mn2) { mn2 = y; }
    }
  }
  let bgL = (sum - mx1 - mx2 - mn1 - mn2) / 11.0;
  let sid = i32(au.u_param.w + 0.5);
  let prev = textureLoad(u_prev, vec2<i32>(sid, 0), 0);
  let prevT = ad_unpack16(prev.rg);
  var latch: f32 = 0.0;
  var tgt: f32 = 0.0;
  let slot_tint_a = select(max(-is_dark, 0.0), max(is_dark - select(1.0, 2.0, is_dark > 1.5), 0.0), is_dark > 0.5);
  if (is_dark > 0.5) {
    let baseDens = mix(0.404, slot_tint_a, smoothstep(0.405, 0.46, slot_tint_a));
    let extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);
    tgt = smoothstep(0.08, 0.42, bgL) * (1.0 - extra);
    latch = 64.0 / 255.0;
  } else {
    let baseDens = mix(0.404, slot_tint_a, smoothstep(0.405, 0.46, slot_tint_a));
    let extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);
    let c_eq = mix(sqrt(max(bgL, 0.0)), 0.992, pow(extra, 1.35));
    let effBgL = c_eq * c_eq;
    let q = floor(extra * 46.0 + 0.5);
    if (is_inverting) {
      let pcode = i32(floor(clamp(prev.b, 0.0, 1.0) * 255.0 + 0.5));
      let prev_dark = (is_new <= 0.5) && (pcode > 208);
      let on = select(effBgL < 0.14, effBgL <= 0.21, prev_dark);
      tgt = select(0.0, 1.0, on);
      latch = select((160.0 + q) / 255.0, (255.0 - q) / 255.0, on);
    } else {
      tgt = (1.0 - smoothstep(0.06, 0.34, effBgL)) * (1.0 - extra);
      latch = q / 255.0;
    }
  }
  var nextT: f32 = prevT;
  if (is_new > 0.5 || dt >= 1.0 || slot_tint_a >= 0.88) {
    nextT = tgt;
  } else if (dt > 0.0) {
    nextT = mix(prevT, tgt, 1.0 - exp(-dt / 0.070));
    if (abs(nextT - tgt) < 0.003) { nextT = tgt; }
  }
  var outBgL = bgL;
  if (is_dark > 0.5) {
    outBgL = max(bgL, mx1);
    if (outBgL < 0.08 && au.u_uvc.z > au.u_uvc.x && au.u_uvc.w > au.u_uvc.y) {
      let psz = vec2<i32>(textureDimensions(u_peak, 0));
      if (psz.x >= 32 && sid < psz.y) {
        for (var lx = 0; lx < 32; lx = lx + 1) {
          let y = textureLoad(u_peak, vec2<i32>(lx, sid), 0).r;
          if (y > outBgL) {
            outBgL = y;
            if (outBgL >= 0.08) { break; }
          }
        }
      }
    }
  }
  return vec4<f32>(ad_pack16(nextT), latch, clamp(outBgL, 0.0, 1.0));
}

@fragment
fn fs_veil(@builtin(position) fc: vec4<f32>) -> @location(0) vec4<f32> {
  let c = au.u_box.xy;
  let h = max(au.u_box.zw, vec2<f32>(1.0));
  var sum: f32 = 0.0;
  var mx1: f32 = -1.0;
  var mx2: f32 = -1.0;
  var mn1: f32 = 2.0;
  var mn2: f32 = 2.0;
  for (var iy = -1; iy <= 1; iy = iy + 1) {
    let py = c.y + f32(iy) * (h.y * 0.60);
    for (var ix = -2; ix <= 2; ix = ix + 1) {
      let px = c.x + f32(ix) * (h.x * 0.38);
      let uv = clamp(vec2<f32>(px, py) * au.u_map.xy + au.u_map.zw, au.u_uvc.xy, au.u_uvc.zw);
      let y = ad_wcag_luma(textureSampleLevel(u_bd, s_ad, uv, 0.0).rgb);
      sum = sum + y;
      if (y > mx1) { mx2 = mx1; mx1 = y; } else if (y > mx2) { mx2 = y; }
      if (y < mn1) { mn2 = mn1; mn1 = y; } else if (y < mn2) { mn2 = y; }
    }
  }
  let r = vec3<f32>((sum - mx1 - mx2 - mn1 - mn2) / 11.0, mn2, mx2);
  let ink = ad_bare_ink_for(au.u_ink.rgb, r.x);
  let yi = ad_wcag_luma(ink);
  let cr = select((yi + 0.05) / (r.z + 0.05), (r.y + 0.05) / (yi + 0.05), yi < r.x);
  let want = vec2<f32>(1.0 - smoothstep(2.0, 4.5, cr), select(0.0, 1.0, ad_luma(ink) < 0.5));
  let prev = textureLoad(u_prev, vec2<i32>(i32(au.u_param.z + 0.5), 0), 0);
  let k = select(select(1.0 - exp(-au.u_param.y / au.u_param.w), 0.0, au.u_param.y <= 0.0), 1.0, au.u_param.x > 0.5 || prev.a < 0.5);
  var now = mix(prev.rg, want, k);
  if (abs(now.x - want.x) < 0.013) { now.x = want.x; }
  if (abs(now.y - want.y) < 0.013) { now.y = want.y; }
  return vec4<f32>(now, select(0.0, 1.0, now.x == want.x && now.y == want.y), 1.0);
}
`;

  const WGPU_MESH_WGSL = `
struct MeshUniforms {
  u_view: vec4<f32>,
  u_sel1: vec4<f32>,
  u_sel2: vec4<f32>,
  u_tint: vec4<f32>,
  u_params: vec4<f32>,
  u_flip: vec4<f32>,
};

@group(0) @binding(0) var<uniform> mu: MeshUniforms;
@group(0) @binding(1) var u_t0: texture_2d<f32>;
@group(0) @binding(2) var u_t1: texture_2d<f32>;
@group(0) @binding(3) var s_mesh: sampler;

struct MeshIn {
  @location(0) a_pos: vec2<f32>,
  @location(1) a_uv: vec2<f32>,
};

struct MeshOut {
  @builtin(position) pos: vec4<f32>,
  @location(0) v_uv: vec2<f32>,
  @location(1) v_ndc: vec2<f32>,
};

@vertex
fn vs_mesh(in: MeshIn) -> MeshOut {
  let p = vec2<f32>((in.a_pos.x - mu.u_view.x) * mu.u_view.z, -(in.a_pos.y - mu.u_view.y) * mu.u_view.w);
  var out: MeshOut;
  out.pos = vec4<f32>(p, 0.0, 1.0);
  out.v_uv = in.a_uv;
  out.v_ndc = p;
  return out;
}

@fragment
fn fs_mesh(in: MeshOut) -> @location(0) vec4<f32> {
  let uv0 = vec2<f32>(in.v_uv.x, select(in.v_uv.y, 1.0 - in.v_uv.y, mu.u_flip.x > 0.5));
  var c = select(vec4<f32>(1.0), textureSampleLevel(u_t0, s_mesh, uv0, 0.0), mu.u_params.y > 0.5);
  c = vec4<f32>(c.rgb * mu.u_tint.rgb, c.a);
  let mode = mu.u_params.x;
  let alpha = mu.u_tint.a;
  if (mode > 1.5) {
    let a = c.a * alpha;
    return vec4<f32>(a, a, a, a);
  }
  var f: f32 = 1.0;
  let s1 = dot(mu.u_sel1, vec4<f32>(1.0));
  let s2 = dot(mu.u_sel2, vec4<f32>(1.0));
  if (s1 > 0.5 || s2 > 0.5) {
    let scr = vec2<f32>(in.v_ndc.x * 0.5 + 0.5, select(0.5 - in.v_ndc.y * 0.5, in.v_ndc.y * 0.5 + 0.5, mu.u_flip.y > 0.5));
    let m = textureSampleLevel(u_t1, s_mesh, clamp(scr, vec2<f32>(0.0), vec2<f32>(1.0)), 0.0);
    if (s1 > 0.5) { f = f * dot(m, mu.u_sel1); }
    if (s2 > 0.5) { f = f * dot(m, mu.u_sel2); }
  }
  c = c * (alpha * f);
  if (mode > 0.5) {
    return vec4<f32>(vec3<f32>(1.0 - c.a) + c.rgb, 1.0);
  }
  return c;
}
`;

  const WGPU_MIP_WGSL = `
@group(0) @binding(0) var src_tex: texture_2d<f32>;
@group(0) @binding(1) var src_smp: sampler;

struct MipOut {
  @builtin(position) pos: vec4<f32>,
  @location(0) uv: vec2<f32>,
};

@vertex
fn vs_mip(@builtin(vertex_index) vid: u32) -> MipOut {
  var p = array<vec2<f32>, 3>(
    vec2<f32>(-1.0, -1.0),
    vec2<f32>( 3.0, -1.0),
    vec2<f32>(-1.0,  3.0)
  );
  let xy = p[vid];
  var out: MipOut;
  out.pos = vec4<f32>(xy, 0.0, 1.0);
  out.uv = vec2<f32>(xy.x * 0.5 + 0.5, 0.5 - xy.y * 0.5);
  return out;
}

@fragment
fn fs_mip(in: MipOut) -> @location(0) vec4<f32> {
  return textureSample(src_tex, src_smp, in.uv);
}
`;

  const WGPU_BLIT_WGSL = `
struct BlitUniforms {
  offset: vec2<i32>,
  _pad: vec2<i32>,
};
@group(0) @binding(0) var<uniform> bu: BlitUniforms;
@group(0) @binding(1) var u_src: texture_2d<f32>;

@vertex
fn vs_blit(@builtin(vertex_index) vid: u32) -> @builtin(position) vec4<f32> {
  var pts = array<vec2<f32>, 3>(
    vec2<f32>(-1.0, -1.0),
    vec2<f32>( 3.0, -1.0),
    vec2<f32>(-1.0,  3.0)
  );
  return vec4<f32>(pts[vid], 0.0, 1.0);
}

@fragment
fn fs_blit(@builtin(position) fc: vec4<f32>) -> @location(0) vec4<f32> {
  return textureLoad(u_src, vec2<i32>(fc.xy) + bu.offset, 0);
}
`;

  const WGPU_CULL_COMPUTE_WGSL = `
struct CullUniforms {
  first_inst: u32,
  count: u32,
  wg_count: u32,
  cull_base: u32,
  indirect_slot: u32,
  wg_base: u32,
  vp_w: f32,
  vp_h: f32,
  scale: f32,
  cut_x0: f32,
  cut_y0: f32,
  cut_x1: f32,
  cut_y1: f32,
  _pad0: u32,
  _pad1: u32,
  _pad2: u32,
};

struct CullInst {
  rect: vec4<f32>,
  p: vec4<f32>,
  color: vec4<f32>,
  c2: vec4<f32>,
  clip: vec4<f32>,
  pad: vec4<f32>,
  rc: vec4<f32>,
  rs: vec4<f32>,
  rot: vec4<f32>,
  rr: vec4<f32>,
  oclip: vec4<f32>,
  orc: vec4<f32>,
  ors: vec4<f32>,
  fade: vec4<f32>,
  fadex: vec4<f32>,
  rclip: vec4<f32>,
};

@group(0) @binding(0) var<uniform> u: CullUniforms;
@group(0) @binding(1) var<storage, read> insts: array<CullInst>;
@group(0) @binding(2) var<storage, read_write> wg_counts: array<u32>;
@group(0) @binding(3) var<storage, read_write> wg_offsets: array<u32>;
@group(0) @binding(4) var<storage, read_write> indirect_buf: array<u32>;
@group(0) @binding(5) var<storage, read_write> cull_idx: array<u32>;

var<workgroup> wg_scan: array<u32, 256>;

fn cull_rot_pt(pt: vec2<f32>, piv: vec2<f32>, cs: f32, sn: f32) -> vec2<f32> {
  let d = pt - piv;
  return piv + vec2<f32>(cs * d.x - sn * d.y, sn * d.x + cs * d.y);
}

fn cull_is_visible(inst: CullInst) -> bool {
  let kind = i32(floor(inst.p.y + 0.5));
  var grow: f32 = 2.0;
  if (kind == 2) {
    grow = abs(inst.p.w) * 3.0 + 4.0;
  } else if (kind != 0 && kind != 1 && kind != 3 && kind != 4 && kind != 11 && kind != 16) {
    return true;
  }
  let a_clip = inst.clip;
  if (a_clip.z < a_clip.x || a_clip.w < a_clip.y) {
    return false;
  }
  let rlo = min(inst.rect.xy, inst.rect.xy + inst.rect.zw);
  let rhi = max(inst.rect.xy, inst.rect.xy + inst.rect.zw);
  let p0 = rlo - vec2<f32>(grow);
  let p1 = rhi + vec2<f32>(grow);
  var qlo = p0;
  var qhi = p1;
  if (inst.rot.x != 0.0) {
    let cs = cos(inst.rot.x);
    let sn = sin(inst.rot.x);
    let piv = inst.rot.yz;
    let c0 = cull_rot_pt(vec2<f32>(p0.x, p0.y), piv, cs, sn);
    let c1 = cull_rot_pt(vec2<f32>(p1.x, p0.y), piv, cs, sn);
    let c2 = cull_rot_pt(vec2<f32>(p0.x, p1.y), piv, cs, sn);
    let c3 = cull_rot_pt(vec2<f32>(p1.x, p1.y), piv, cs, sn);
    qlo = min(min(c0, c1), min(c2, c3));
    qhi = max(max(c0, c1), max(c2, c3));
  }
  // (in pixels at least 1.5, past the 1/128 px mb_qpx moves a clip's edge at any scale; 1 / scale + 2 points at 1/4x and up)
  let ep = max(1.5, 2.0 * u.scale + 1.0) / max(u.scale, 1.0e-6);
  let use_screen_clip = inst.rot.x != 0.0 && inst.rot.w > 0.5;
  let clip_lo = select(p0, qlo, use_screen_clip);
  let clip_hi = select(p1, qhi, use_screen_clip);
  if (clip_hi.x < a_clip.x - ep || clip_lo.x > a_clip.z + ep ||
      clip_hi.y < a_clip.y - ep || clip_lo.y > a_clip.w + ep) {
    return false;
  }
  if (qhi.x < u.cut_x0 - ep || qlo.x > u.cut_x1 + ep ||
      qhi.y < u.cut_y0 - ep || qlo.y > u.cut_y1 + ep) {
    return false;
  }
  if (inst.rot.x == 0.0) {
    let rc = inst.rc;
    if (max(max(rc.x, rc.y), max(rc.z, rc.w)) > 0.0) {
      let r_hi = max(inst.rclip.zw, inst.rclip.xy);
      if (qhi.x < inst.rclip.x - ep || qlo.x > r_hi.x + ep ||
          qhi.y < inst.rclip.y - ep || qlo.y > r_hi.y + ep) {
        return false;
      }
    }
  }
  return true;
}

fn cull_wg_exclusive_scan(lid: u32, val: u32) -> u32 {
  wg_scan[lid] = val;
  workgroupBarrier();
  for (var step: u32 = 1u; step < 256u; step = step << 1u) {
    var add_val: u32 = 0u;
    if (lid >= step) {
      add_val = wg_scan[lid - step];
    }
    workgroupBarrier();
    wg_scan[lid] = wg_scan[lid] + add_val;
    workgroupBarrier();
  }
  return wg_scan[lid] - val;
}

@compute @workgroup_size(256, 1, 1)
fn cs_cull_count(
  @builtin(workgroup_id) wg_id: vec3<u32>,
  @builtin(local_invocation_id) lid: vec3<u32>
) {
  let gid = wg_id.x * 256u + lid.x;
  var vis: u32 = 0u;
  if (gid < u.count) {
    if (cull_is_visible(insts[u.first_inst + gid])) {
      vis = 1u;
    }
  }
  let _ex = cull_wg_exclusive_scan(lid.x, vis);
  if (lid.x == 255u) {
    wg_counts[u.wg_base + wg_id.x] = wg_scan[255u];
  }
}

@compute @workgroup_size(256, 1, 1)
fn cs_cull_scan(@builtin(local_invocation_id) lid: vec3<u32>) {
  var c: u32 = 0u;
  if (lid.x < u.wg_count) {
    c = wg_counts[u.wg_base + lid.x];
  }
  let ex = cull_wg_exclusive_scan(lid.x, c);
  if (lid.x < u.wg_count) {
    wg_offsets[u.wg_base + lid.x] = ex;
  }
  if (lid.x == 255u) {
    let base = u.indirect_slot * 4u;
    indirect_buf[base + 0u] = 6u;
    indirect_buf[base + 1u] = wg_scan[255u];
    indirect_buf[base + 2u] = 0u;
    indirect_buf[base + 3u] = 0u;
  }
}

@compute @workgroup_size(256, 1, 1)
fn cs_cull_scatter(
  @builtin(workgroup_id) wg_id: vec3<u32>,
  @builtin(local_invocation_id) lid: vec3<u32>
) {
  let gid = wg_id.x * 256u + lid.x;
  var vis: u32 = 0u;
  if (gid < u.count) {
    if (cull_is_visible(insts[u.first_inst + gid])) {
      vis = 1u;
    }
  }
  let local_off = cull_wg_exclusive_scan(lid.x, vis);
  if (vis != 0u) {
    let out_i = u.cull_base + wg_offsets[u.wg_base + wg_id.x] + local_off;
    cull_idx[out_i] = u.first_inst + gid;
  }
}
`;

  const WGPU_BASIC_WGSL = `
override ONE_KIND: i32 = -1;
override SHORT_CLIP: bool = false;
override USE_CULL_IDX: bool = false;

struct FrameUniforms {
  vp: vec2<f32>,
  scale: f32,
  img_mips: i32,
  origin: vec2<f32>,
  _pad: vec2<f32>,
  _pad1: vec4<f32>,
  _pad2: vec4<f32>,
  _pad3: vec4<f32>,
  opt_f: vec4<f32>,
  opt_i: vec4<u32>,
};

struct Inst {
  rect: vec4<f32>,
  p: vec4<f32>,
  color: vec4<f32>,
  c2: vec4<f32>,
  clip: vec4<f32>,
  pad: vec4<f32>,
  rc: vec4<f32>,
  rs: vec4<f32>,
  rot: vec4<f32>,
  rr: vec4<f32>,
  oclip: vec4<f32>,
  orc: vec4<f32>,
  ors: vec4<f32>,
  fade: vec4<f32>,
  fadex: vec4<f32>,
  rclip: vec4<f32>,
};

@group(0) @binding(0) var<uniform> u: FrameUniforms;
@group(0) @binding(1) var<storage, read> insts: array<Inst>;
@group(0) @binding(2) var u_atlas: texture_2d_array<f32>;
@group(0) @binding(3) var s_atlas: sampler;
@group(0) @binding(4) var<storage, read> cull_idx: array<u32>;

@group(1) @binding(0) var u_img: texture_2d<f32>;
@group(1) @binding(1) var s_img: sampler;

fn mb_luma_weights(gf: f32) -> vec3<f32> {
  return select(vec3<f32>(0.2126, 0.7152, 0.0722), vec3<f32>(0.2289746, 0.6917385, 0.0792869), (i32(gf + 0.5) & 1) != 0);
}
fn mb_srgb_to_lin_1(v: f32) -> f32 {
  return select(pow(max((v + 0.055) / 1.055, 0.0), 2.4), v / 12.92, v <= 0.04045);
}
fn mb_lin_to_srgb_1(v: f32) -> f32 {
  let x = clamp(v, 0.0, 1.0);
  return select(1.055 * pow(x, 1.0 / 2.4) - 0.055, x * 12.92, x <= 0.0031308);
}
fn mb_srgb_to_p3(c: vec3<f32>) -> vec3<f32> {
  let l = vec3<f32>(mb_srgb_to_lin_1(c.r), mb_srgb_to_lin_1(c.g), mb_srgb_to_lin_1(c.b));
  let p = vec3<f32>(
    0.8224619687 * l.r + 0.1775380313 * l.g,
    0.0331941989 * l.r + 0.9668058011 * l.g,
    0.0170826307 * l.r + 0.0723974407 * l.g + 0.9105199286 * l.b
  );
  return vec3<f32>(mb_lin_to_srgb_1(p.r), mb_lin_to_srgb_1(p.g), mb_lin_to_srgb_1(p.b));
}
fn mb_srgb_premul_to_p3(p: vec4<f32>) -> vec4<f32> {
  if (p.a <= 1e-5) { return p; }
  let unp = clamp(p.rgb / p.a, vec3<f32>(0.0), vec3<f32>(1.0));
  return vec4<f32>(mb_srgb_to_p3(unp) * p.a, p.a);
}
fn mb_p3_to_srgb(c: vec3<f32>) -> vec3<f32> {
  let l = vec3<f32>(mb_srgb_to_lin_1(c.r), mb_srgb_to_lin_1(c.g), mb_srgb_to_lin_1(c.b));
  let s = vec3<f32>(
    1.2249401763 * l.r - 0.2249401763 * l.g,
    -0.0420569547 * l.r + 1.0420569547 * l.g,
    -0.0196375546 * l.r - 0.0786360456 * l.g + 1.0982736002 * l.b
  );
  return vec3<f32>(mb_lin_to_srgb_1(s.r), mb_lin_to_srgb_1(s.g), mb_lin_to_srgb_1(s.b));
}
fn mb_p3_premul_to_srgb(p: vec4<f32>) -> vec4<f32> {
  if (p.a <= 1e-5) { return p; }
  let unp = clamp(p.rgb / p.a, vec3<f32>(0.0), vec3<f32>(1.0));
  return vec4<f32>(mb_p3_to_srgb(unp) * p.a, p.a);
}
fn mb_convert_ext_tex(pic: vec4<f32>, gf_f: f32) -> vec4<f32> {
  let gf = i32(gf_f + 0.5);
  if ((gf & 2) != 0) { return mb_p3_premul_to_srgb(pic); }
  if ((gf & 4) != 0) { return mb_srgb_premul_to_p3(pic); }
  return pic;
}

struct VsOut {
  @builtin(position) pos: vec4<f32>,
  @location(0) @interpolate(flat) v_rot: vec4<f32>,
  @location(1) @interpolate(flat) v_rect: vec4<f32>,
  @location(2) @interpolate(flat) v_packed: vec4<f32>,
  @location(3) @interpolate(flat) v_color: vec4<f32>,
  @location(4) @interpolate(flat) v_c2: vec4<f32>,
  @location(5) @interpolate(flat) v_clip: vec4<f32>,
  @location(6) @interpolate(flat) v_pad: vec4<f32>,
  @location(7) @interpolate(flat) v_rc: vec4<f32>,
  @location(8) @interpolate(flat) v_rr: vec4<f32>,
  @location(9) @interpolate(flat) v_oclip: vec4<f32>,
  @location(10) @interpolate(flat) v_orc: vec4<f32>,
  @location(11) @interpolate(flat) v_rs_ors: vec4<u32>,
  @location(12) @interpolate(flat) v_rclip: vec4<f32>,
  @location(13) v_ramp: vec4<f32>,
};

@vertex
fn vs_main(@builtin(vertex_index) vid: u32, @builtin(instance_index) inst_i: u32) -> VsOut {
  var corners = array<vec2<f32>, 6>(
    vec2<f32>(0.0, 0.0), vec2<f32>(1.0, 0.0), vec2<f32>(0.0, 1.0),
    vec2<f32>(0.0, 1.0), vec2<f32>(1.0, 0.0), vec2<f32>(1.0, 1.0)
  );
  let corner = corners[vid];
  var actual_i = inst_i;
  if (USE_CULL_IDX) {
    actual_i = cull_idx[u.opt_i.w + inst_i];
  }
  let inst = insts[actual_i];
  let a_rect = inst.rect;
  let a_p = inst.p;
  let a_color = inst.color;
  let a_c2 = inst.c2;
  let a_clip = inst.clip;
  let a_pad = inst.pad;
  let a_rc = inst.rc;
  let a_rs = inst.rs;
  let a_rot = inst.rot;
  let a_rr = inst.rr;
  let a_oclip = inst.oclip;
  let a_orc = inst.orc;
  let a_ors = inst.ors;
  let a_fade = inst.fade;
  let a_fadex = inst.fadex;
  let a_rclip = inst.rclip;

  let kind = i32(floor(a_p.y + 0.5));
  var grow: f32 = 0.0;
  if (kind == 2) {
    grow = a_p.w * 3.0 + 2.0;
  } else if (kind == 0 || kind == 4 || kind == 16) {
    grow = 1.0;
  }
  let pos = a_rect.xy - vec2<f32>(grow) + corner * (a_rect.zw + vec2<f32>(2.0 * grow));
  var at = pos;
  // The unused pivot carries the pixel origin (a 64th of a pixel, mb_qpx), rounded before fragment subtraction.
  var vrot = vec4<f32>(0.0, 0.0, mb_qpx(a_rect.x, u.scale), mb_qpx(a_rect.y, u.scale));
  if (a_rot.x != 0.0) {
    let cs = cos(a_rot.x);
    let sn = sin(a_rot.x);
    let d = pos - a_rot.yz;
    at = a_rot.yz + vec2<f32>(cs * d.x - sn * d.y, sn * d.x + cs * d.y);
    let k = select(1.0, 2.0, a_rot.w > 0.5);
    vrot = vec4<f32>(cs * k, sn * k, a_rot.y, a_rot.z);
  }
  let rel = at - u.origin;
  let ndc = vec2<f32>(rel.x / u.vp.x * 2.0 - 1.0, 1.0 - rel.y / u.vp.y * 2.0);
  var rc = a_rc;
  var orc = a_orc;
  var off_clip = false;
  if (a_rot.x == 0.0) {
    let p0 = a_rect.xy - vec2<f32>(grow);
    let p1 = a_rect.xy + a_rect.zw + vec2<f32>(grow);
    let qlo = min(p0, p1);
    let qhi = max(p0, p1);
    // (in pixels at least 1.5, past the 1/128 px mb_qpx moves a clip's edge at any scale; 1 / scale + 0.5 points at 1x and up)
    let ep = max(1.5, 0.5 * u.scale + 1.0) / max(u.scale, 1.0e-6);
    let rc_pos = max(max(rc.x, rc.y), max(rc.z, rc.w)) > 0.0;
    let r_hi = max(a_rclip.zw, a_rclip.xy);
    if (a_clip.z < a_clip.x || a_clip.w < a_clip.y ||
        qhi.x < a_clip.x - ep || qlo.x > a_clip.z + ep ||
        qhi.y < a_clip.y - ep || qlo.y > a_clip.w + ep ||
        (rc_pos && (qhi.x < a_rclip.x - ep || qlo.x > r_hi.x + ep || qhi.y < a_rclip.y - ep || qlo.y > r_hi.y + ep))) {
      off_clip = true;
    } else {
      if (rc_pos && !(kind == 4 && a_pad.z > 0.5) &&
          qlo.x >= a_rclip.x + ep && qlo.y >= a_rclip.y + ep &&
          qhi.x <= a_rclip.z - ep && qhi.y <= a_rclip.w - ep) {
        let lim = rc * mix(vec4<f32>(1.75), vec4<f32>(1.25), step(vec4<f32>(1.0), a_rs)) + vec4<f32>(1.0);
        if (!(qlo.x < a_rclip.x + lim.x && qlo.y < a_rclip.y + lim.x)) { rc.x = 0.0; }
        if (!(qhi.x > a_rclip.z - lim.y && qlo.y < a_rclip.y + lim.y)) { rc.y = 0.0; }
        if (!(qhi.x > a_rclip.z - lim.z && qhi.y > a_rclip.w - lim.z)) { rc.z = 0.0; }
        if (!(qlo.x < a_rclip.x + lim.w && qhi.y > a_rclip.w - lim.w)) { rc.w = 0.0; }
      }
      if (min(min(orc.x, orc.y), min(orc.z, orc.w)) >= 0.0 &&
          max(max(orc.x, orc.y), max(orc.z, orc.w)) > 0.0 &&
          qlo.x >= a_oclip.x + ep && qlo.y >= a_oclip.y + ep &&
          qhi.x <= a_oclip.z - ep && qhi.y <= a_oclip.w - ep) {
        let olim = orc * mix(vec4<f32>(1.75), vec4<f32>(1.25), step(vec4<f32>(1.0), a_ors)) + vec4<f32>(1.0);
        if (!(qlo.x < a_oclip.x + olim.x && qlo.y < a_oclip.y + olim.x)) { orc.x = 0.0; }
        if (!(qhi.x > a_oclip.z - olim.y && qlo.y < a_oclip.y + olim.y)) { orc.y = 0.0; }
        if (!(qhi.x > a_oclip.z - olim.z && qhi.y > a_oclip.w - olim.z)) { orc.z = 0.0; }
        if (!(qlo.x < a_oclip.x + olim.w && qhi.y > a_oclip.w - olim.w)) { orc.w = 0.0; }
      }
    }
  }

  var out: VsOut;
  out.pos = select(vec4<f32>(ndc, 0.0, 1.0), vec4<f32>(2.0, 2.0, 2.0, 1.0), off_clip);
  out.v_rot = vrot;
  var vp = a_p;
  var vpad = a_pad;
  if (kind == 1) { vp.w = a_p.x; }
  if (kind == 1 || kind == 3 || kind == 11) { vp.x = a_rot.x; }
  if (kind == 4 && a_pad.z > 0.5) { vpad.x = a_rot.w; }
  let fade_mask = select(0.0, 1.0, a_fadex.y < 0.0) + select(0.0, 2.0, a_fade.y < 0.0)
                + select(0.0, 4.0, a_fadex.w < 0.0) + select(0.0, 8.0, a_fade.w < 0.0);
  vp.y = vp.y + fade_mask * 32.0;

  out.v_rect = a_rect;
  out.v_packed = vp;
  out.v_color = a_color;
  out.v_c2 = a_c2;
  out.v_clip = a_clip;
  out.v_pad = vpad;
  out.v_rc = rc;
  out.v_oclip = a_oclip;
  out.v_orc = orc;
  out.v_rs_ors = vec4<u32>(
    pack2x16snorm(vec2<f32>(a_rs.x, a_ors.x)),
    pack2x16snorm(vec2<f32>(a_rs.y, a_ors.y)),
    pack2x16snorm(vec2<f32>(a_rs.z, a_ors.z)),
    pack2x16snorm(vec2<f32>(a_rs.w, a_ors.w))
  );
  out.v_rclip = a_rclip;
  out.v_rr = a_rr;
  let cq = select(pos, at, a_rot.w > 0.5);
  out.v_ramp = vec4<f32>(
    select(2.0, (cq.x - a_fadex.x) / abs(a_fadex.y), a_fadex.y != 0.0),
    select(2.0, (cq.y - a_fade.x) / abs(a_fade.y), a_fade.y != 0.0),
    select(2.0, (a_fadex.z - cq.x) / abs(a_fadex.w), a_fadex.w != 0.0),
    select(2.0, (a_fade.z - cq.y) / abs(a_fade.w), a_fade.w != 0.0)
  );
  return out;
}

${WGPU_CORNERS_WGSL}

fn clip_cover(p: vec2<f32>, c: vec4<f32>, r: vec4<f32>, s: vec4<f32>, sc: f32) -> f32 {
  let d = mb_sd_clip(p, c, r, s, 1.0 + 2.0 / sc);
  return clamp(0.5 - d * sc, 0.0, 1.0);
}

// A point c in pixels at scale s, quantized to a 64th of one (damage scroll_shift.pion shift_q64): moved whole pixels,
// it moves by exactly those, however c rounded in Float32, so a pixel is cut, covered and sampled the same. Left c * s
// where 64ths of it would leave Float32's whole numbers (past 200000 px) or s is out of reason (no clip's 1e9 bounds).
fn mb_qpx(c: f32, s: f32) -> f32 {
  let p = c * s;
  if (!(s >= 1.0e-3 && s <= 1.0e4 && abs(p) <= 200000.0)) { return p; }
  return floor(p * 64.0 + 0.5) / 64.0;
}

fn mb_qpx4(c: vec4<f32>, s: f32) -> vec4<f32> {
  return vec4<f32>(mb_qpx(c.x, s), mb_qpx(c.y, s), mb_qpx(c.z, s), mb_qpx(c.w, s));
}

// clip_cover of the pixel whose middle is fp (pixels), the clip cq in pixels (mb_qpx4): worked out from fp - cq.xy, the
// same to the bit for a pixel and its clip moved whole pixels together
fn clip_cover_px(fp: vec2<f32>, cq: vec4<f32>, r: vec4<f32>, s: vec4<f32>, sc: f32) -> f32 {
  return clip_cover((fp - cq.xy) / sc, vec4<f32>(0.0, 0.0, (cq.zw - cq.xy) / sc), r, s, sc);
}

fn mb_dither(px: vec2<f32>) -> f32 {
  let x = u32(i32(floor(px.x)) & 7);
  let y = u32(i32(floor(px.y)) & 7) ^ x;
  let m = ((y & 1u) << 5u) | ((x & 1u) << 4u) | ((y & 2u) << 2u) | ((x & 2u) << 1u) | ((y & 4u) >> 1u) | ((x & 4u) >> 2u);
  return f32(m) / 64.0 - 63.0 / 128.0;
}

fn mb_erf(x: f32) -> f32 {
  let s = sign(x);
  let a = abs(x);
  var t = 1.0 + (0.278393 + (0.230389 + 0.078108 * (a * a)) * a) * a;
  t = t * t;
  return s - s / (t * t);
}

fn mb_shadow_row(x: f32, y: f32, sigma: f32, r: f32, hs: vec2<f32>) -> f32 {
  let delta = min(hs.y - r - abs(y), 0.0);
  let curved = hs.x - r + sqrt(max(0.0, r * r - delta * delta));
  let k = 0.7071067811865476 / sigma;
  return 0.5 * (mb_erf((x + curved) * k) - mb_erf((x - curved) * k));
}

fn mb_shadow(p: vec2<f32>, hs: vec2<f32>, r: f32, sigma: f32) -> f32 {
  let rr = min(abs(r), min(hs.x, hs.y));
  let lo = clamp(-3.0 * sigma, p.y - hs.y, p.y + hs.y);
  let hi = clamp(3.0 * sigma, p.y - hs.y, p.y + hs.y);
  let st = (hi - lo) / 4.0;
  var y = lo + st * 0.5;
  var v: f32 = 0.0;
  for (var i = 0; i < 4; i = i + 1) {
    let g = exp(-(y * y) / (2.0 * sigma * sigma)) / (2.5066282746310002 * sigma);
    v = v + mb_shadow_row(p.x, p.y - y, sigma, rr, hs) * g * st;
    y = y + st;
  }
  return v;
}

fn notch_cut(d: f32, p: vec2<f32>, r: vec4<f32>, pad: vec4<f32>) -> f32 {
  if (pad.z <= 0.0) { return d; }
  let b = pad.z - length(p - vec2<f32>(r.x + r.z * 0.5, r.y + pad.y));
  let f = max(pad.w, 0.0);
  let uu = max(vec2<f32>(f + d, f + b), vec2<f32>(0.0));
  return min(-f, max(d, b)) + length(uu);
}

fn mb_cr(x_in: f32) -> f32 {
  let x = abs(x_in);
  if (x >= 2.0) { return 0.0; }
  if (x < 1.0) { return (1.5 * x - 2.5) * x * x + 1.0; }
  return ((-0.5 * x + 2.5) * x - 4.0) * x + 2.0;
}

struct Cr5 {
  u: array<f32, 5>,
  w: array<f32, 5>,
};

fn mb_cr5(tc: f32, inv_sz: f32, s: f32) -> Cr5 {
  let c = floor(tc);
  let f = tc - c;
  let inv_s = 1.0 / s;
  let k0 = mb_cr((-3.0 - f) * inv_s);
  let k1 = mb_cr((-2.0 - f) * inv_s);
  let k2 = mb_cr((-1.0 - f) * inv_s);
  let k3 = mb_cr(( 0.0 - f) * inv_s);
  let k4 = mb_cr(( 1.0 - f) * inv_s);
  let k5 = mb_cr(( 2.0 - f) * inv_s);
  let k6 = mb_cr(( 3.0 - f) * inv_s);
  let k7 = mb_cr(( 4.0 - f) * inv_s);
  let wA = k0 + k1;
  let wC = k3 + k4;
  let wE = k6 + k7;
  let sum = wA + k2 + wC + k5 + wE;
  let norm = select(1.0, 1.0 / sum, sum > 1e-6);
  var out: Cr5;
  out.u[0] = (c - 2.5 + select(0.0, k1 / wA, wA < -1e-6)) * inv_sz;
  out.u[1] = (c - 0.5) * inv_sz;
  out.u[2] = (c + 0.5 + select(0.0, k4 / wC, wC >  1e-6)) * inv_sz;
  out.u[3] = (c + 2.5) * inv_sz;
  out.u[4] = (c + 3.5 + select(0.0, k7 / wE, wE < -1e-6)) * inv_sz;
  out.w[0] = wA * norm;
  out.w[1] = k2 * norm;
  out.w[2] = wC * norm;
  out.w[3] = k5 * norm;
  out.w[4] = wE * norm;
  return out;
}

fn mb_sample_pic(uv: vec2<f32>, dudx: vec2<f32>, dudy: vec2<f32>) -> vec4<f32> {
  let sz = vec2<f32>(textureDimensions(u_img, 0));
  let rate = vec2<f32>(length(dudx * sz), length(dudy * sz));
  if (max(abs(rate.x - 1.0), abs(rate.y - 1.0)) < 0.005) {
    return textureSampleLevel(u_img, s_img, uv, 0.0);
  }
  if (max(rate.x, rate.y) <= 1.005) {
    let pos = uv * sz - vec2<f32>(0.5);
    let tc = floor(pos);
    let f = pos - tc;
    let f2 = f * f;
    let f3 = f2 * f;
    let w0 = -0.5 * f3 + f2 - 0.5 * f;
    let w1 =  1.5 * f3 - 2.5 * f2 + vec2<f32>(1.0);
    let w2 = -1.5 * f3 + 2.0 * f2 + 0.5 * f;
    let w3 =  0.5 * f3 - 0.5 * f2;
    let w12 = w1 + w2;
    let t0 = (tc - vec2<f32>(0.5)) / sz;
    let t12 = (tc + vec2<f32>(0.5) + w2 / w12) / sz;
    let t3 = (tc + vec2<f32>(2.5)) / sz;
    var c =
      (textureSampleLevel(u_img, s_img, vec2<f32>(t0.x,  t0.y),  0.0) * w0.x  +
       textureSampleLevel(u_img, s_img, vec2<f32>(t12.x, t0.y),  0.0) * w12.x +
       textureSampleLevel(u_img, s_img, vec2<f32>(t3.x,  t0.y),  0.0) * w3.x)  * w0.y +
      (textureSampleLevel(u_img, s_img, vec2<f32>(t0.x,  t12.y), 0.0) * w0.x  +
       textureSampleLevel(u_img, s_img, vec2<f32>(t12.x, t12.y), 0.0) * w12.x +
       textureSampleLevel(u_img, s_img, vec2<f32>(t3.x,  t12.y), 0.0) * w3.x)  * w12.y +
      (textureSampleLevel(u_img, s_img, vec2<f32>(t0.x,  t3.y),  0.0) * w0.x  +
       textureSampleLevel(u_img, s_img, vec2<f32>(t12.x, t3.y),  0.0) * w12.x +
       textureSampleLevel(u_img, s_img, vec2<f32>(t3.x,  t3.y),  0.0) * w3.x)  * w3.y;
    let ca = clamp(c.a, 0.0, 1.0);
    return vec4<f32>(clamp(c.rgb, vec3<f32>(0.0), vec3<f32>(ca)), ca);
  }
  let rmin = min(rate.x, rate.y);
  let mips = max(u.img_mips, 1);
  let L = select(0, min(i32(max(0.0, ceil(log2(rmin)) - 1.0)), mips - 1), mips > 1 && rmin > 2.0);
  let msz = vec2<f32>(textureDimensions(u_img, L));
  let s = vec2<f32>(length(dudx * msz), length(dudy * msz));
  if (max(s.x, s.y) > 2.05) {
    return textureSampleGrad(u_img, s_img, uv, dudx, dudy);
  }
  let cx = mb_cr5(uv.x * msz.x - 0.5, 1.0 / msz.x, max(s.x, 1.0));
  let cy = mb_cr5(uv.y * msz.y - 0.5, 1.0 / msz.y, max(s.y, 1.0));
  var c = vec4<f32>(0.0);
  let lv = f32(L);
  for (var j = 0; j < 5; j = j + 1) {
    var row = vec4<f32>(0.0);
    for (var i = 0; i < 5; i = i + 1) {
      row = row + textureSampleLevel(u_img, s_img, vec2<f32>(cx.u[i], cy.u[j]), lv) * cx.w[i];
    }
    c = c + row * cy.w[j];
  }
  let ca = clamp(c.a, 0.0, 1.0);
  return vec4<f32>(clamp(c.rgb, vec3<f32>(0.0), vec3<f32>(ca)), ca);
}

@fragment
fn fs_main(in: VsOut) -> @location(0) vec4<f32> {
  var v_p = in.v_packed;
  let fade_mask = select(floor(in.v_packed.y / 32.0), 0.0, SHORT_CLIP);
  if (!SHORT_CLIP) {
    v_p.y = v_p.y - fade_mask * 32.0;
  }

  let at_p = in.pos.xy / u.scale + u.origin;
  let axis_aligned = all(in.v_rot.xy == vec2<f32>(0.0));
  let screen_px = in.pos.xy + u.origin * u.scale;
  let local_px = screen_px - in.v_rot.zw;
  let size_px = in.v_rect.zw * u.scale;
  var p = at_p;
  var cp = at_p;
  var dpdx_p = vec2<f32>(1.0 / u.scale, 0.0);
  var dpdy_p = vec2<f32>(0.0, 1.0 / u.scale);
  if (!SHORT_CLIP) {
    let rl = dot(in.v_rot.xy, in.v_rot.xy);
    if (rl > 0.5) {
      let cs = select(in.v_rot.xy, in.v_rot.xy * 0.5, rl > 2.0);
      let d = at_p - in.v_rot.zw;
      p = in.v_rot.zw + vec2<f32>(cs.x * d.x + cs.y * d.y, -cs.y * d.x + cs.x * d.y);
      cp = select(p, at_p, rl > 2.0);
      dpdx_p = vec2<f32>(cs.x, -cs.y) / u.scale;
      dpdy_p = vec2<f32>(cs.y, cs.x) / u.scale;
    }
  }

  // Where cp is the pixel itself: in pixels against the clips' edges quantized (mb_qpx), so a pixel moved whole pixels
  // with them is cut and covered the same.
  let rl_c = dot(in.v_rot.xy, in.v_rot.xy);
  let px_clip = SHORT_CLIP || rl_c <= 0.5 || rl_c > 2.0;
  if (px_clip) {
    let cq = mb_qpx4(in.v_clip, u.scale);
    if (screen_px.x < cq.x || screen_px.y < cq.y || screen_px.x > cq.z || screen_px.y > cq.w) {
      discard;
    }
  } else if (cp.x < in.v_clip.x || cp.y < in.v_clip.y || cp.x > in.v_clip.z || cp.y > in.v_clip.w) {
    discard;
  }
  var cover: f32 = 1.0;
  if (!SHORT_CLIP) {
    let sm0 = unpack2x16snorm(in.v_rs_ors.x);
    let sm1 = unpack2x16snorm(in.v_rs_ors.y);
    let sm2 = unpack2x16snorm(in.v_rs_ors.z);
    let sm3 = unpack2x16snorm(in.v_rs_ors.w);
    let v_rs = vec4<f32>(sm0.x, sm1.x, sm2.x, sm3.x);
    let v_ors = vec4<f32>(sm0.y, sm1.y, sm2.y, sm3.y);
    if (max(max(in.v_rc.x, in.v_rc.y), max(in.v_rc.z, in.v_rc.w)) > 0.0) {
      cover = select(clip_cover(cp, in.v_rclip, in.v_rc, v_rs, u.scale), clip_cover_px(screen_px, mb_qpx4(in.v_rclip, u.scale), in.v_rc, v_rs, u.scale), px_clip);
      if (cover <= 0.0) { discard; }
    }
    let orc_pos = max(max(in.v_orc.x, in.v_orc.y), max(in.v_orc.z, in.v_orc.w)) > 0.0;
    let orc_neg = !orc_pos && (min(min(in.v_orc.x, in.v_orc.y), min(in.v_orc.z, in.v_orc.w)) < 0.0);
    if ((ONE_KIND < 0 || ONE_KIND == 4) && orc_neg && v_ors.x < 0.0 && v_ors.x > -0.5) {
      let oq = mb_qpx4(in.v_oclip, u.scale);
      let from_c = select(cp - 0.5 * (in.v_oclip.xy + in.v_oclip.zw), (screen_px - 0.5 * (oq.xy + oq.zw)) / u.scale, px_clip);
      let core_r = -in.v_orc.x;
      let band_w = max(core_r * (-v_ors.x), 1.0 / u.scale);
      let t = clamp((length(from_c) - core_r) / band_w, 0.0, 1.0);
      var cov = t * t * (3.0 - 2.0 * t);
      if (t > 0.0 && t < 1.0) {
        let px = at_p * u.scale;
        let guard = min(2.0 * min(cov, 1.0 - cov), 2.0 / 255.0);
        cov = cov + mb_dither(px + floor(px.yx * 0.5)) * guard;
      }
      cover = cover * cov;
      if (cover <= 0.0) { discard; }
    } else if (orc_pos || orc_neg) {
      let oc = select(clip_cover(cp, in.v_oclip, select(-in.v_orc, in.v_orc, orc_pos), v_ors, u.scale),
          clip_cover_px(screen_px, mb_qpx4(in.v_oclip, u.scale), select(-in.v_orc, in.v_orc, orc_pos), v_ors, u.scale), px_clip);
      cover = cover * select(1.0 - oc, oc, orc_pos);
      if (cover <= 0.0) { discard; }
    }
  }

  let kind = select(i32(floor(v_p.y + 0.5)), ONE_KIND, ONE_KIND >= 0);
  if (!SHORT_CLIP) {
    var ramp = clamp(in.v_ramp, vec4<f32>(0.0), vec4<f32>(1.0));
    let fm = i32(fade_mask);
    let eased = vec4<bool>((fm & 1) != 0, (fm & 2) != 0, (fm & 4) != 0, (fm & 8) != 0);
    var in_smooth = false;
    if (any(eased)) {
      in_smooth = any(select(vec4<f32>(1.0), ramp, eased) < vec4<f32>(1.0));
      let rq = vec4<f32>(1.0) - ramp;
      ramp = select(ramp, vec4<f32>(1.0) - rq * rq * rq * (vec4<f32>(4.0) - 3.0 * rq), eased);
    }
    var fade_r = ramp.x * ramp.y * ramp.z * ramp.w;
    if (fade_r <= 0.0) { discard; }
    let dk = i32(floor(v_p.y + 0.5));
    if (in_smooth && (dk == 0 || dk == 4)) {
      let px = at_p * u.scale;
      let guard = min(2.0 * min(fade_r, 1.0 - fade_r), 2.0 / 255.0);
      fade_r = fade_r + mb_dither(px + floor(px.yx * 0.5)) * guard;
    }
    cover = cover * fade_r;
    if (cover <= 0.0) { discard; }
  }

  let col = in.v_color;
  var o = vec4<f32>(0.0);

  if (kind == 1 || kind == 3 || kind == 11) {
    let off = abs(in.v_rect.zw * u.scale - in.v_c2.zw);
    let r0 = in.v_rect.xy * u.scale;
    let r0i = floor(r0 + vec2<f32>(0.5));
    let exact = (v_p.x == 0.0) && (max(off.x, off.y) <= 0.05) && (max(abs(r0.x - r0i.x), abs(r0.y - r0i.y)) <= 0.05);
    let local_glyph = u.opt_f.y > 0.0 && axis_aligned && (kind == 1 || kind == 3);
    let tex = select(select((p - in.v_rect.xy) / in.v_rect.zw, local_px / size_px, local_glyph) * in.v_c2.zw,
        floor(select(p * u.scale, screen_px, local_glyph) - r0i) + vec2<f32>(0.5), exact);
    let atlas_sz = vec2<f32>(textureDimensions(u_atlas));
    let layer = max(floor(in.v_c2.y / atlas_sz.y), 0.0);
    let at = vec2<f32>(in.v_c2.x, in.v_c2.y - layer * atlas_sz.y);
    let uv = clamp(at + tex, at + vec2<f32>(0.5), at + in.v_c2.zw - vec2<f32>(0.5)) / atlas_sz;
    let t = textureSampleLevel(u_atlas, s_atlas, uv, i32(layer), 0.0);
    if (kind == 1 && i32(floor(v_p.y + 0.5)) == 1 && v_p.w > 0.5) {
      let gt = clamp(select((p.x - in.v_rect.x) / max(in.v_rect.z, 1e-6), local_px.x / max(size_px.x, 1e-6), local_glyph), 0.0, 1.0);
      let c0 = vec4<f32>(col.rgb * col.a, col.a);
      let c1 = vec4<f32>(in.v_rr.rgb * in.v_rr.a, in.v_rr.a);
      o = mix(c0, c1, gt) * t.a;
      return o * cover;
    }
    if ((kind == 11 || i32(floor(v_p.y + 0.5)) == 11) && in.v_pad.w == 0.0 && (in.v_pad.y != 0.0 || in.v_pad.z != 0.0)) {
      let guv = (p - in.v_rect.xy) / max(in.v_rect.zw, vec2<f32>(1e-6));
      let gt = clamp(in.v_pad.x + guv.x * in.v_pad.y + guv.y * in.v_pad.z, 0.0, 1.0);
      let c0 = vec4<f32>(col.rgb * col.a, col.a);
      let c1 = vec4<f32>(in.v_rr.rgb * in.v_rr.a, in.v_rr.a);
      var gf = mix(c0, c1, gt);
      let gfrgb = clamp(gf.rgb + vec3<f32>(mb_dither(p * u.scale) * gf.a / 255.0), vec3<f32>(0.0), vec3<f32>(gf.a));
      o = vec4<f32>(gfrgb, gf.a) * t.a;
      return o * cover;
    }
    var tc = t;
    if (kind == 3 && (i32(u.opt_f.z + 0.5) & 1) != 0) {
      tc = mb_srgb_premul_to_p3(tc);
    }
    if (kind == 3 && v_p.w > 0.0) {
      tc = vec4<f32>(mix(tc.rgb, vec3<f32>(dot(tc.rgb, mb_luma_weights(u.opt_f.z))), v_p.w), tc.a);
    }
    o = select(tc * col.a, vec4<f32>(col.rgb, 1.0) * (t.a * col.a), kind == 1 || kind == 11);
    return o * cover;
  }

  let hs = in.v_rect.zw * 0.5;
  let c = in.v_rect.xy + hs;
  let band = 1.0 + 2.0 / u.scale + select(max(v_p.z, 0.0), max(v_p.w, 0.5), kind == 2);
  let local_q = select(p - c, local_px / u.scale - hs,
      axis_aligned && (kind == 4 || (u.opt_f.y > 0.0 && (kind == 0 || kind == 2))));
  let rad = mb_corner_of(local_q, in.v_rr);
  var d = mb_sd_box(local_q, hs, rad, band);

  if (!SHORT_CLIP && kind == 0 && in.v_pad.w >= 0.0) {
    d = notch_cut(d, p, in.v_rect, in.v_pad);
  }

  if (ONE_KIND == 4) {
    let uv = in.v_c2.xy + clamp(select((p - in.v_rect.xy) / in.v_rect.zw, local_px / size_px, axis_aligned), vec2<f32>(0.0), vec2<f32>(1.0)) * in.v_c2.zw;
    let extent = max(select(in.v_rect.zw, size_px, axis_aligned), vec2<f32>(1e-6));
    let dudx = select(dpdx_p, vec2<f32>(1.0, 0.0), axis_aligned) / extent * in.v_c2.zw;
    let dudy = select(dpdy_p, vec2<f32>(0.0, 1.0), axis_aligned) / extent * in.v_c2.zw;
    var pic = mb_sample_pic(clamp(uv, vec2<f32>(0.0), vec2<f32>(1.0)), dudx, dudy);
    if (in.v_pad.z >= -0.5) {
      pic = mb_convert_ext_tex(pic, u.opt_f.z);
    }
    var edge = clamp(0.5 - d * u.scale, 0.0, 1.0);
    if (in.v_pad.z > 0.5) {
      let size = in.v_rect.zw / in.v_c2.zw;
      let lo = in.v_rect.xy - in.v_c2.xy * size;
      let hi = lo + size;
      var a = lo - p;
      var b = p - hi;
      if (axis_aligned) {
        a = -in.v_c2.xy * size - local_px / u.scale;
        b = local_px / u.scale - (vec2<f32>(1.0) - in.v_c2.xy) * size;
      }
      if (in.v_c2.x >= 0.0) { a.x = -1e9; }
      if (in.v_c2.y >= 0.0) { a.y = -1e9; }
      if (in.v_c2.x + in.v_c2.z <= 1.0) { b.x = -1e9; }
      if (in.v_c2.y + in.v_c2.w <= 1.0) { b.y = -1e9; }
      let q = max(a, b);
      let pd = length(max(q, vec2<f32>(0.0))) + min(max(q.x, q.y), 0.0);
      pic = pic * (in.v_pad.w * clamp(0.5 - pd * u.scale, 0.0, 1.0));
      pic = pic + vec4<f32>(col.rgb * in.v_pad.y, in.v_pad.y) * (1.0 - pic.a);
      if (in.v_pad.x < 0.5 && max(max(abs(in.v_rr.x), abs(in.v_rr.y)), max(abs(in.v_rr.z), abs(in.v_rr.w))) <= 0.0 &&
          max(max(in.v_rc.x, in.v_rc.y), max(in.v_rc.z, in.v_rc.w)) > 0.0 &&
          select(all(in.v_rclip.xy >= in.v_rect.xy) && all(in.v_rclip.zw <= in.v_rect.xy + in.v_rect.zw),
              // (in pixels as its rect_px, the clip quantized: damage span_shift.pion span_pic_inside)
              all(mb_qpx4(in.v_rclip, u.scale).xy >= in.v_rot.zw) && all(mb_qpx4(in.v_rclip, u.scale).zw - in.v_rot.zw <= size_px),
              axis_aligned)) {
        edge = 1.0;
      }
    } else if (in.v_pad.z < -0.5) {
      pic = vec4<f32>(col.rgb * pic.a, pic.a);
    } else if (v_p.z > 0.0) {
      let inner = clamp(0.5 - (d + v_p.z) * u.scale, 0.0, 1.0);
      let bc = vec4<f32>(col.rgb, 1.0) * in.v_pad.y;
      pic = mix(bc + pic * (1.0 - bc.a), pic, inner);
    } else {
      pic = vec4<f32>(pic.rgb * col.rgb, pic.a);
    }
    if (v_p.w > 0.0) {
      pic = vec4<f32>(mix(pic.rgb, vec3<f32>(dot(pic.rgb, mb_luma_weights(u.opt_f.z))), v_p.w), pic.a);
    }
    o = pic * (col.a * edge);
    return o * cover;
  }

  if (ONE_KIND == 2) {
    let p3_dither = (i32(u.opt_f.z + 0.5) & 1) != 0;
    if (in.v_c2.x < -0.5) {
      let q = local_q - in.v_c2.yz;
      let hh = max(hs - vec2<f32>(in.v_c2.w), vec2<f32>(0.0));
      let r0 = mb_corner_of(q, in.v_rr);
      let hr_abs = max(abs(r0) - in.v_c2.w, 0.0);
      let hr = select(hr_abs, -hr_abs, r0 < 0.0);
      let inb = clamp(0.5 - d * u.scale, 0.0, 1.0);
      // Branch, not select(): WGSL select() evaluates both sides, so blur 0 would run mb_shadow's Gaussian loop
      // with sigma 0 (division by zero) for nothing; the other four renderers short-circuit with ?:
      var sa: f32;
      if (v_p.w > 0.0) {
        sa = inb * (1.0 - mb_shadow(q, hh, hr, v_p.w));
      } else {
        sa = max(inb - clamp(0.5 - mb_sd_box(q, hh, hr, band) * u.scale, 0.0, 1.0), 0.0);
      }
      var eff_a = col.a * sa;
      if (p3_dither && eff_a > 0.0 && eff_a < 1.0) { eff_a = clamp(eff_a + mb_dither(p * u.scale) / 255.0, 0.0, 1.0); }
      o = vec4<f32>(col.rgb, 1.0) * eff_a;
      return o * cover;
    }
    var a = mb_shadow(local_q, hs, rad, max(v_p.w, 0.25));
    if (in.v_c2.x > 0.5) {
      let q = local_q + vec2<f32>(0.0, in.v_c2.y);
      let db = mb_sd_box(q, hs, mb_corner_of(q, in.v_rr), band);
      a = a * clamp(0.5 + db * u.scale, 0.0, 1.0);
    }
    var eff_a = col.a * a;
    if (p3_dither && eff_a > 0.0 && eff_a < 1.0) { eff_a = clamp(eff_a + mb_dither(p * u.scale) / 255.0, 0.0, 1.0); }
    o = vec4<f32>(col.rgb, 1.0) * eff_a;
    return o * cover;
  }

  let a = clamp(0.5 - d * u.scale, 0.0, 1.0);
  if (kind == 16 && i32(floor(v_p.y + 0.5)) == 16) {
    let gd = in.v_pad.yz / max(length(in.v_pad.yz), 1e-6);
    let gt = clamp(dot(p - c, gd) / max(abs(in.v_rect.z * gd.x) + abs(in.v_rect.w * gd.y), 1e-6) + 0.5, 0.0, 1.0);
    let gf = mix(vec4<f32>(col.rgb, 1.0) * col.a, vec4<f32>(in.v_c2.rgb, 1.0) * in.v_c2.a, gt);
    let gfrgb = clamp(gf.rgb + vec3<f32>(mb_dither(p * u.scale) * gf.a / 255.0), vec3<f32>(0.0), vec3<f32>(gf.a));
    o = vec4<f32>(gfrgb, gf.a) * a;
    return o * cover;
  }

  var fill = vec4<f32>(col.rgb, 1.0) * col.a;
  if (v_p.z > 0.0) {
    let inner = clamp(0.5 - (d + v_p.z) * u.scale, 0.0, 1.0);
    if (in.v_c2.a < 0.0) {
      let ra = min(-in.v_c2.a, 1.0);
      let denom = 1.0 - a * (1.0 - inner) * cover * ra;
      if (col.a > 0.0 && denom > 1e-4 && cover > 1e-4) {
        o = fill * min((a * inner) / denom, 1.0 / cover);
      } else {
        o = vec4<f32>(0.0);
      }
      return o * cover;
    }
    let bc = vec4<f32>(in.v_c2.rgb, 1.0) * in.v_c2.a;
    fill = mix(bc, fill, inner);
  }
  o = fill * a;
  return o * cover;
}
`;

  const WGPU_CORE_WGSL = `
override ONE_KIND: i32 = -1;
override SHORT_CLIP: bool = false;

struct FrameUniforms {
  vp: vec2<f32>,
  scale: f32,
  img_mips: i32,
  origin: vec2<f32>,
  glight: vec2<f32>,
  gb: vec4<f32>,
  map: vec4<f32>,
  uvc: vec4<f32>,
  opt_f: vec4<f32>,
  opt_i: vec4<i32>,
  shape: array<vec4<f32>, 8>,
  rad: array<vec4<f32>, 8>,
  ad_box: array<vec4<f32>, 16>,
};

struct Inst {
  rect: vec4<f32>,
  p: vec4<f32>,
  color: vec4<f32>,
  c2: vec4<f32>,
  clip: vec4<f32>,
  pad: vec4<f32>,
  rc: vec4<f32>,
  rs: vec4<f32>,
  rot: vec4<f32>,
  rr: vec4<f32>,
  oclip: vec4<f32>,
  orc: vec4<f32>,
  ors: vec4<f32>,
  fade: vec4<f32>,
  fadex: vec4<f32>,
  rclip: vec4<f32>,
};

@group(0) @binding(0) var<uniform> u: FrameUniforms;
@group(0) @binding(1) var<storage, read> insts: array<Inst>;
@group(0) @binding(2) var u_atlas: texture_2d_array<f32>;
@group(0) @binding(3) var s_atlas: sampler;

@group(1) @binding(0) var u_img: texture_2d<f32>;
@group(1) @binding(1) var s_img: sampler;

@group(2) @binding(0) var u_bd: texture_2d<f32>;
@group(2) @binding(1) var u_ad: texture_2d<f32>;

fn mb_luma_weights(gf: f32) -> vec3<f32> {
  return select(vec3<f32>(0.2126, 0.7152, 0.0722), vec3<f32>(0.2289746, 0.6917385, 0.0792869), (i32(gf + 0.5) & 1) != 0);
}
fn mb_srgb_to_lin_1(v: f32) -> f32 {
  return select(pow(max((v + 0.055) / 1.055, 0.0), 2.4), v / 12.92, v <= 0.04045);
}
fn mb_lin_to_srgb_1(v: f32) -> f32 {
  let x = clamp(v, 0.0, 1.0);
  return select(1.055 * pow(x, 1.0 / 2.4) - 0.055, x * 12.92, x <= 0.0031308);
}
fn mb_srgb_to_p3(c: vec3<f32>) -> vec3<f32> {
  let l = vec3<f32>(mb_srgb_to_lin_1(c.r), mb_srgb_to_lin_1(c.g), mb_srgb_to_lin_1(c.b));
  let p = vec3<f32>(
    0.8224619687 * l.r + 0.1775380313 * l.g,
    0.0331941989 * l.r + 0.9668058011 * l.g,
    0.0170826307 * l.r + 0.0723974407 * l.g + 0.9105199286 * l.b
  );
  return vec3<f32>(mb_lin_to_srgb_1(p.r), mb_lin_to_srgb_1(p.g), mb_lin_to_srgb_1(p.b));
}
fn mb_srgb_premul_to_p3(p: vec4<f32>) -> vec4<f32> {
  if (p.a <= 1e-5) { return p; }
  let unp = clamp(p.rgb / p.a, vec3<f32>(0.0), vec3<f32>(1.0));
  return vec4<f32>(mb_srgb_to_p3(unp) * p.a, p.a);
}
fn mb_p3_to_srgb(c: vec3<f32>) -> vec3<f32> {
  let l = vec3<f32>(mb_srgb_to_lin_1(c.r), mb_srgb_to_lin_1(c.g), mb_srgb_to_lin_1(c.b));
  let s = vec3<f32>(
    1.2249401763 * l.r - 0.2249401763 * l.g,
    -0.0420569547 * l.r + 1.0420569547 * l.g,
    -0.0196375546 * l.r - 0.0786360456 * l.g + 1.0982736002 * l.b
  );
  return vec3<f32>(mb_lin_to_srgb_1(s.r), mb_lin_to_srgb_1(s.g), mb_lin_to_srgb_1(s.b));
}
fn mb_p3_premul_to_srgb(p: vec4<f32>) -> vec4<f32> {
  if (p.a <= 1e-5) { return p; }
  let unp = clamp(p.rgb / p.a, vec3<f32>(0.0), vec3<f32>(1.0));
  return vec4<f32>(mb_p3_to_srgb(unp) * p.a, p.a);
}
fn mb_convert_ext_tex(pic: vec4<f32>, gf_f: f32) -> vec4<f32> {
  let gf = i32(gf_f + 0.5);
  if ((gf & 2) != 0) { return mb_p3_premul_to_srgb(pic); }
  if ((gf & 4) != 0) { return mb_srgb_premul_to_p3(pic); }
  return pic;
}
@group(2) @binding(2) var u_veil: texture_2d<f32>;
@group(2) @binding(3) var s_bd: sampler;

fn backdrop4(p: vec2<f32>) -> vec4<f32> {
  return textureSampleLevel(u_bd, s_bd, clamp(p * u.map.xy + u.map.zw, u.uvc.xy, u.uvc.zw), 0.0);
}
fn backdrop(p: vec2<f32>) -> vec3<f32> { return backdrop4(p).rgb; }
fn luma(c: vec3<f32>) -> f32 { return dot(c, vec3<f32>(0.2126, 0.7152, 0.0722)); }
fn mb_ink_luma(c: vec3<f32>) -> f32 { return dot(c * c, vec3<f32>(0.2126, 0.7152, 0.0722)); }
fn mb_srgb_to_lin(c: f32) -> f32 {
  return select(pow(max((c + 0.055) / 1.055, 0.0), 2.4), c / 12.92, c <= 0.04045);
}
fn mb_wcag_luma(c: vec3<f32>) -> f32 {
  return 0.2126 * mb_srgb_to_lin(c.r) + 0.7152 * mb_srgb_to_lin(c.g) + 0.0722 * mb_srgb_to_lin(c.b);
}
fn mb_lin_to_srgb(y_in: f32) -> f32 {
  let y = clamp(y_in, 0.0, 1.0);
  return select(1.055 * pow(max(y, 0.0), 1.0 / 2.4) - 0.055, 12.92 * y, y <= 0.0031308);
}
fn mb_bare_half(v: f32) -> vec2<f32> {
  let w = floor(v / 4096.0);
  return vec2<f32>(w, v - w * 4096.0);
}
fn mb_backdrop_wcag_range(c: vec2<f32>, h: vec2<f32>) -> vec3<f32> {
  var sum: f32 = 0.0;
  var mx1: f32 = -1.0; var mx2: f32 = -1.0;
  var mn1: f32 = 2.0; var mn2: f32 = 2.0;
  for (var iy = -1; iy <= 1; iy = iy + 1) {
    let py = c.y + f32(iy) * (h.y * 0.60);
    for (var ix = -2; ix <= 2; ix = ix + 1) {
      let px = c.x + f32(ix) * (h.x * 0.38);
      let y = mb_wcag_luma(backdrop(vec2<f32>(px, py)));
      sum = sum + y;
      if (y > mx1) { mx2 = mx1; mx1 = y; } else if (y > mx2) { mx2 = y; }
      if (y < mn1) { mn2 = mn1; mn1 = y; } else if (y < mn2) { mn2 = y; }
    }
  }
  return vec3<f32>((sum - mx1 - mx2 - mn1 - mn2) / 11.0, mn2, mx2);
}
fn mb_bare_ink_for(rgb: vec3<f32>, Lbg: f32) -> vec3<f32> {
  let ch = max(max(rgb.r, rgb.g), rgb.b) - min(min(rgb.r, rgb.g), rgb.b);
  if (ch > 0.08) { return rgb; }
  let origL = luma(rgb);
  let origY = mb_wcag_luma(rgb);
  let tgt = 4.65;
  var out_c: f32 = 0.0;
  if (Lbg >= 0.1792) {
    let pref = select(clamp(1.0 - origL, 0.02, 0.45), origL, origL < 0.5);
    let y_pref = select(mb_srgb_to_lin(pref), origY, origL < 0.5);
    let y_max = max(0.0, (Lbg + 0.05) / tgt - 0.05);
    if (origL < 0.5 && origY <= y_max) { return rgb; }
    out_c = mb_lin_to_srgb(min(y_pref, y_max));
  } else {
    let pref = select(clamp(1.06 - origL, 0.55, 0.98), origL, origL >= 0.5);
    let y_pref = select(mb_srgb_to_lin(pref), origY, origL >= 0.5);
    let y_min = min(1.0, tgt * (Lbg + 0.05) - 0.05);
    if (origL >= 0.5 && origY >= y_min) { return rgb; }
    out_c = mb_lin_to_srgb(max(y_pref, y_min));
  }
  return vec3<f32>(out_c);
}
fn mb_bare_adaptive_ink_at(rgb: vec3<f32>, ac: vec2<f32>, h: vec2<f32>) -> vec3<f32> {
  return mb_bare_ink_for(rgb, mb_backdrop_wcag_range(ac, max(h, vec2<f32>(1.0))).x);
}
fn mb_bare_ink_held(rgb: vec3<f32>, ac: vec2<f32>, h: vec2<f32>, st: vec4<f32>) -> vec3<f32> {
  if (st.a < 0.5) { return mb_bare_adaptive_ink_at(rgb, ac, h); }
  let bg = mb_backdrop_wcag_range(ac, max(h, vec2<f32>(1.0))).x;
  return mix(mb_bare_ink_for(rgb, min(bg, 0.1791)), mb_bare_ink_for(rgb, max(bg, 0.1792)), st.g);
}
fn mb_bare_state(pz: f32) -> vec4<f32> {
  if (pz < 0.0) { return textureLoad(u_veil, vec2<i32>(i32(-pz + 0.5) - 1, 0), 0); }
  return vec4<f32>(0.0);
}
fn mb_backdrop_luma_rect(c: vec2<f32>, h: vec2<f32>, hole_y: f32) -> f32 {
  var sum: f32 = 0.0;
  var mx1: f32 = -1.0; var mx2: f32 = -1.0;
  var mn1: f32 = 2.0; var mn2: f32 = 2.0;
  for (var iy = -1; iy <= 1; iy = iy + 1) {
    let py = c.y + f32(iy) * (h.y * 0.60);
    for (var ix = -2; ix <= 2; ix = ix + 1) {
      let px = c.x + f32(ix) * (h.x * 0.38);
      let smp = backdrop4(vec2<f32>(px, py));
      let a = select(1.0, clamp(smp.a, 0.0, 1.0), u.opt_f.x > 0.5);
      let y = mb_ink_luma(clamp(smp.rgb + vec3<f32>((1.0 - a) * hole_y), vec3<f32>(0.0), vec3<f32>(1.0)));
      sum = sum + y;
      if (y > mx1) { mx2 = mx1; mx1 = y; } else if (y > mx2) { mx2 = y; }
      if (y < mn1) { mn2 = mn1; mn1 = y; } else if (y < mn2) { mn2 = y; }
    }
  }
  return (sum - mx1 - mx2 - mn1 - mn2) / 11.0;
}
fn mb_unpack16(rg: vec2<f32>) -> f32 {
  let hi = floor(clamp(rg.x, 0.0, 1.0) * 255.0 + 0.5);
  let lo = floor(clamp(rg.y, 0.0, 1.0) * 255.0 + 0.5);
  return (hi * 256.0 + lo) / 65535.0;
}
fn ad_sample_ink(ac: vec2<f32>, self_c: vec2<f32>, fallback_r: f32, prefer_dark: bool) -> vec4<f32> {
  let ad_n = u.opt_i.y;
  let ad_cur = u.opt_i.z;
  if (ad_n > 0) {
    var best: i32 = -1;
    var best_score: i32 = -1;
    var best_d: f32 = 1e9;
    var best_px = vec4<f32>(0.0);
    for (var i = 0; i < 16; i = i + 1) {
      if (i >= ad_n) { break; }
      let box = u.ad_box[i];
      let d = length(ac - box.xy);
      if (d <= 2.0) {
        let px = textureLoad(u_ad, vec2<i32>(i, 0), 0);
        let code = i32(floor(clamp(px.b, 0.0, 1.0) * 255.0 + 0.5));
        let slot_dark = (code >= 48 && code <= 95);
        let in_strict = (abs(self_c.x - box.x) <= box.z && abs(self_c.y - box.y) <= box.w);
        let in_box = (abs(self_c.x - box.x) <= box.z + 2.0 && abs(self_c.y - box.y) <= box.w + 2.0);
        let in_cur = ((ad_cur & (1 << u32(i))) != 0);
        let score = select(select(0, 4, in_box), 8, in_strict) + select(0, 2, in_cur) + select(0, 1, slot_dark == prefer_dark);
        if (score > best_score || (score == best_score && d < best_d)) {
          best = i; best_score = score; best_d = d; best_px = px;
        }
      }
    }
    if (best < 0) {
      best_score = -1;
      best_d = 1e9;
      for (var i = 0; i < 16; i = i + 1) {
        if (i >= ad_n) { break; }
        let box = u.ad_box[i];
        let diff = abs(ac - box.xy);
        if (diff.x <= box.z + 2.0 && diff.y <= box.w + 2.0) {
          let d = length(diff);
          let px = textureLoad(u_ad, vec2<i32>(i, 0), 0);
          let code = i32(floor(clamp(px.b, 0.0, 1.0) * 255.0 + 0.5));
          let slot_dark = (code >= 48 && code <= 95);
          let in_strict = (abs(self_c.x - box.x) <= box.z && abs(self_c.y - box.y) <= box.w);
          let in_box = (abs(self_c.x - box.x) <= box.z + 2.0 && abs(self_c.y - box.y) <= box.w + 2.0);
          let in_cur = ((ad_cur & (1 << u32(i))) != 0);
          let score = select(select(0, 4, in_box), 8, in_strict) + select(0, 2, in_cur) + select(0, 1, slot_dark == prefer_dark);
          if (score > best_score || (score == best_score && d < best_d)) {
            best = i; best_score = score; best_d = d; best_px = px;
          }
        }
      }
    }
    if (best >= 0) {
      return vec4<f32>(mb_unpack16(best_px.rg), best_px.a, best_px.b, 1.0);
    }
  }
  let bgL = mb_backdrop_luma_rect(ac, vec2<f32>(max(fallback_r, 1.0)), select(1.0, 0.0, prefer_dark));
  let fbLatch = select(0.0, 64.0 / 255.0, prefer_dark);
  return vec4<f32>(1.0 - smoothstep(0.06, 0.34, bgL), bgL, fbLatch, 0.0);
}
fn mb_adaptive_ink_at(rgb: vec3<f32>, ac: vec2<f32>, fallback_r: f32, rect: vec4<f32>) -> vec3<f32> {
  let ch = max(max(rgb.r, rgb.g), rgb.b) - min(min(rgb.r, rgb.g), rgb.b);
  let origL = luma(rgb);
  if (ch > 0.08) { return rgb; }
  let cap = ad_sample_ink(ac, rect.xy + rect.zw * 0.5, fallback_r, origL >= 0.5);
  let capsuleDarkT = cap.x;
  let capsuleBgL = cap.y;
  let capsuleLatch = cap.z;
  let code = i32(floor(clamp(capsuleLatch, 0.0, 1.0) * 255.0 + 0.5));
  if (origL >= 0.5) {
    if (cap.w < 0.5) { return rgb; }
    if (code < 48 || code > 95) { return rgb; }
    let liftW = smoothstep(0.03, 0.08, capsuleBgL);
    return mix(rgb, max(rgb, vec3<f32>(0.95)), liftW);
  }
  if (code >= 160) {
    let inkT = smoothstep(0.0, 1.0, capsuleDarkT);
    let lightL = clamp(1.06 - origL, 0.68, 0.98);
    return mix(rgb, vec3<f32>(lightL), inkT);
  }
  if (origL > 0.16) {
    let darkT = smoothstep(0.0, 1.0, capsuleDarkT);
    return mix(rgb, min(rgb, vec3<f32>(0.20)), darkT);
  }
  return rgb;
}
fn ad_sample(ac: vec2<f32>, fallback_r: f32, is_dark_glass: bool, tint_a: f32) -> vec2<f32> {
  let ad_n = u.opt_i.y;
  if (ad_n > 0) {
    var best: i32 = -1;
    var best_d: f32 = 1e9;
    var best_px = vec4<f32>(0.0);
    for (var i = 0; i < 16; i = i + 1) {
      if (i >= ad_n) { break; }
      let d = length(ac - u.ad_box[i].xy);
      if (d <= 2.0 && d < best_d) {
        let px = textureLoad(u_ad, vec2<i32>(i, 0), 0);
        let code = i32(floor(clamp(px.b, 0.0, 1.0) * 255.0 + 0.5));
        let slot_dark = (code >= 48 && code <= 95);
        if (slot_dark != is_dark_glass) { continue; }
        best = i; best_d = d; best_px = px;
      }
    }
    if (best < 0) {
      best_d = 1e9;
      for (var i = 0; i < 16; i = i + 1) {
        if (i >= ad_n) { break; }
        let diff = abs(ac - u.ad_box[i].xy);
        if (diff.x <= u.ad_box[i].z + 2.0 && diff.y <= u.ad_box[i].w + 2.0) {
          let d = length(diff);
          if (d < best_d) {
            let px = textureLoad(u_ad, vec2<i32>(i, 0), 0);
            let code = i32(floor(clamp(px.b, 0.0, 1.0) * 255.0 + 0.5));
            let slot_dark = (code >= 48 && code <= 95);
            if (slot_dark != is_dark_glass) { continue; }
            best = i; best_d = d; best_px = px;
          }
        }
      }
    }
    if (best >= 0) {
      return vec2<f32>(mb_unpack16(best_px.rg), 1.0);
    }
  }
  let bgL = mb_backdrop_luma_rect(ac, vec2<f32>(max(fallback_r, 1.0)), select(1.0, 0.0, is_dark_glass));
  let baseDens = mix(0.404, tint_a, smoothstep(0.405, 0.46, tint_a));
  let extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);
  if (is_dark_glass) { return vec2<f32>(smoothstep(0.08, 0.42, bgL) * (1.0 - extra), 0.0); }
  let c_eq = mix(sqrt(max(bgL, 0.0)), 0.992, pow(extra, 1.35));
  let effBgL = c_eq * c_eq;
  return vec2<f32>((1.0 - smoothstep(0.06, 0.34, effBgL)) * (1.0 - extra), 0.0);
}

struct VsOut {
  @builtin(position) pos: vec4<f32>,
  @location(0) @interpolate(flat) v_rot: vec4<f32>,
  @location(1) @interpolate(flat) v_rect: vec4<f32>,
  @location(2) @interpolate(flat) v_packed: vec4<f32>,
  @location(3) @interpolate(flat) v_color: vec4<f32>,
  @location(4) @interpolate(flat) v_c2: vec4<f32>,
  @location(5) @interpolate(flat) v_clip: vec4<f32>,
  @location(6) @interpolate(flat) v_pad: vec4<f32>,
  @location(7) @interpolate(flat) v_rc: vec4<f32>,
  @location(8) @interpolate(flat) v_rr: vec4<f32>,
  @location(9) @interpolate(flat) v_oclip: vec4<f32>,
  @location(10) @interpolate(flat) v_orc: vec4<f32>,
  @location(11) @interpolate(flat) v_rs_ors: vec4<u32>,
  @location(12) @interpolate(flat) v_rclip: vec4<f32>,
  @location(13) v_ramp: vec4<f32>,
};

@vertex
fn vs_main(@builtin(vertex_index) vid: u32, @builtin(instance_index) inst_i: u32) -> VsOut {
  var corners = array<vec2<f32>, 6>(
    vec2<f32>(0.0, 0.0), vec2<f32>(1.0, 0.0), vec2<f32>(0.0, 1.0),
    vec2<f32>(0.0, 1.0), vec2<f32>(1.0, 0.0), vec2<f32>(1.0, 1.0)
  );
  let corner = corners[vid];
  let inst = insts[inst_i];
  let a_rect = inst.rect;
  let a_p = inst.p;
  let a_color = inst.color;
  let a_c2 = inst.c2;
  let a_clip = inst.clip;
  let a_pad = inst.pad;
  let a_rc = inst.rc;
  let a_rs = inst.rs;
  let a_rot = inst.rot;
  let a_rr = inst.rr;
  let a_oclip = inst.oclip;
  let a_orc = inst.orc;
  let a_ors = inst.ors;
  let a_fade = inst.fade;
  let a_fadex = inst.fadex;
  let a_rclip = inst.rclip;

  let kind = i32(floor(a_p.y + 0.5));
  let merged_liquid = (kind == 6) && (a_pad.w > 0.0);
  let tail_05 = (kind == 0 || kind == 5) && (a_pad.w < -0.5) && (a_pad.y == 0.0) && (a_pad.z == 0.0);
  var grow: f32 = 0.0;
  if (kind == 2) {
    grow = a_p.w * 3.0 + select(2.0, 14.0, a_pad.x <= -2.5);
  } else if (kind == 6 && a_pad.w <= 0.0) {
    grow = select(select(2.0, 9.0, a_pad.w < -0.5), 14.0, a_pad.w <= -2.5);
  } else if (tail_05) {
    grow = select(9.0, 14.0, a_pad.w <= -2.5);
  } else if (kind == 0 || kind == 4 || kind == 5 || kind == 8 || kind == 9 || kind == 16) {
    grow = 1.0;
  }
  var pos = a_rect.xy - vec2<f32>(grow) + corner * (a_rect.zw + vec2<f32>(2.0 * grow));
  if (merged_liquid) {
    pos = mix(u.gb.xy, u.gb.zw, corner);
  }
  var at = pos;
  // The unused pivot carries the pixel origin (a 64th of a pixel, mb_qpx), rounded before fragment subtraction.
  var vrot = vec4<f32>(0.0, 0.0, select(a_rect.xy * u.scale, vec2<f32>(mb_qpx(a_rect.x, u.scale), mb_qpx(a_rect.y, u.scale)), kind != 17 && !merged_liquid));
  var pw: f32 = 1.0;
  var pq = vec2<f32>(0.0);
  if (kind == 17) {
    if (vid == 0u) {
      at = a_rot.xy;
      pw = max(a_fade.x, 1e-4);
    } else if (vid == 1u || vid == 4u) {
      at = a_rot.zw;
      pw = max(a_fade.y, 1e-4);
    } else if (vid == 2u || vid == 3u) {
      at = a_rr.xy;
      pw = max(a_fade.z, 1e-4);
    } else {
      at = a_rr.zw;
      pw = max(a_fade.w, 1e-4);
    }
    let lpad = max(a_pad.y, 0.0);
    pq = vec2<f32>(-lpad, -lpad) + corner * (a_p.zw + vec2<f32>(2.0 * lpad));
  } else if (a_rot.x != 0.0) {
    let cs = cos(a_rot.x);
    let sn = sin(a_rot.x);
    let d = pos - a_rot.yz;
    at = a_rot.yz + vec2<f32>(cs * d.x - sn * d.y, sn * d.x + cs * d.y);
    let k = select(1.0, 2.0, a_rot.w > 0.5);
    vrot = vec4<f32>(cs * k, sn * k, a_rot.y, a_rot.z);
  }
  let rel = at - u.origin;
  let ndc = vec2<f32>(rel.x / u.vp.x * 2.0 - 1.0, 1.0 - rel.y / u.vp.y * 2.0);
  var rc = a_rc;
  var orc = a_orc;
  var off_clip = false;
  if (a_rot.x == 0.0 && kind != 17 && !merged_liquid) {
    let p0 = a_rect.xy - vec2<f32>(grow);
    let p1 = a_rect.xy + a_rect.zw + vec2<f32>(grow);
    let qlo = min(p0, p1);
    let qhi = max(p0, p1);
    // (in pixels at least 1.5, past the 1/128 px mb_qpx moves a clip's edge at any scale; 1 / scale + 0.5 points at 1x and up)
    let ep = max(1.5, 0.5 * u.scale + 1.0) / max(u.scale, 1.0e-6);
    let rc_pos = max(max(rc.x, rc.y), max(rc.z, rc.w)) > 0.0;
    let r_hi = max(a_rclip.zw, a_rclip.xy);
    if (a_clip.z < a_clip.x || a_clip.w < a_clip.y ||
        qhi.x < a_clip.x - ep || qlo.x > a_clip.z + ep ||
        qhi.y < a_clip.y - ep || qlo.y > a_clip.w + ep ||
        (rc_pos && (qhi.x < a_rclip.x - ep || qlo.x > r_hi.x + ep || qhi.y < a_rclip.y - ep || qlo.y > r_hi.y + ep))) {
      off_clip = true;
    } else {
      if (rc_pos && !(kind == 4 && a_pad.z > 0.5) &&
          qlo.x >= a_rclip.x + ep && qlo.y >= a_rclip.y + ep &&
          qhi.x <= a_rclip.z - ep && qhi.y <= a_rclip.w - ep) {
        let lim = rc * mix(vec4<f32>(1.75), vec4<f32>(1.25), step(vec4<f32>(1.0), a_rs)) + vec4<f32>(1.0);
        if (!(qlo.x < a_rclip.x + lim.x && qlo.y < a_rclip.y + lim.x)) { rc.x = 0.0; }
        if (!(qhi.x > a_rclip.z - lim.y && qlo.y < a_rclip.y + lim.y)) { rc.y = 0.0; }
        if (!(qhi.x > a_rclip.z - lim.z && qhi.y > a_rclip.w - lim.z)) { rc.z = 0.0; }
        if (!(qlo.x < a_rclip.x + lim.w && qhi.y > a_rclip.w - lim.w)) { rc.w = 0.0; }
      }
      if (min(min(orc.x, orc.y), min(orc.z, orc.w)) >= 0.0 &&
          max(max(orc.x, orc.y), max(orc.z, orc.w)) > 0.0 &&
          qlo.x >= a_oclip.x + ep && qlo.y >= a_oclip.y + ep &&
          qhi.x <= a_oclip.z - ep && qhi.y <= a_oclip.w - ep) {
        let olim = orc * mix(vec4<f32>(1.75), vec4<f32>(1.25), step(vec4<f32>(1.0), a_ors)) + vec4<f32>(1.0);
        if (!(qlo.x < a_oclip.x + olim.x && qlo.y < a_oclip.y + olim.x)) { orc.x = 0.0; }
        if (!(qhi.x > a_oclip.z - olim.y && qlo.y < a_oclip.y + olim.y)) { orc.y = 0.0; }
        if (!(qhi.x > a_oclip.z - olim.z && qhi.y > a_oclip.w - olim.z)) { orc.z = 0.0; }
        if (!(qlo.x < a_oclip.x + olim.w && qhi.y > a_oclip.w - olim.w)) { orc.w = 0.0; }
      }
    }
  }

  var out: VsOut;
  out.pos = select(vec4<f32>(ndc * pw, 0.0, pw), vec4<f32>(2.0, 2.0, 2.0, 1.0), off_clip);
  out.v_rot = vrot;
  var vp = a_p;
  var vpad = a_pad;
  var vrr = a_rr;
  var vcol = a_color;
  if (kind == 1) { vp.w = a_p.x; }
  if (kind == 1 || kind == 3 || kind == 7 || kind == 11) { vp.x = a_rot.x; }
  if (kind == 4 && a_pad.z > 0.5) { vpad.x = a_rot.w; }
  if (vid == 0u || vid == 3u) {
    if ((ONE_KIND < 0 || ONE_KIND == 7) && kind == 7) {
      // Branch, not select(): both inks read the backdrop, and select() would read it for the unused one too
      var rgb7: vec3<f32>;
      if (a_pad.w < 0.0) {
        rgb7 = mb_bare_ink_held(a_color.rgb, a_pad.yz, mb_bare_half(-a_pad.w), mb_bare_state(a_p.z));
      } else {
        rgb7 = mb_adaptive_ink_at(a_color.rgb, a_pad.yz, a_pad.w * 0.5, a_rect);
      }
      vcol = vec4<f32>(rgb7, a_color.a);
    } else if ((ONE_KIND < 0 || ONE_KIND == 10 || ONE_KIND == 11 || ONE_KIND == 18) && (kind == 10 || kind == 11 || kind == 18)) {
      if (a_pad.w > 0.0) {
        vcol = vec4<f32>(mb_adaptive_ink_at(a_color.rgb, a_pad.yz, a_pad.w * 0.5, a_rect), a_color.a);
      } else if (a_pad.w < 0.0) {
        let off = select(vec2<f32>(0.0), a_p.zw, kind == 11 || kind == 18);
        vcol = vec4<f32>(mb_bare_adaptive_ink_at(a_color.rgb, a_rect.xy + a_rect.zw * 0.5 + off, vec2<f32>(max(-a_pad.w * 0.5, 1.0))), a_color.a);
      }
    } else if ((ONE_KIND < 0 || ONE_KIND == 0) && kind == 0 && a_pad.w < 0.0 && !tail_05) {
      var col0 = a_color;
      let ch = max(max(col0.r, col0.g), col0.b) - min(min(col0.r, col0.g), col0.b);
      let cap = ad_sample_ink(a_pad.yz, a_rect.xy + a_rect.zw * 0.5, -a_pad.w * 0.5, false);
      let code = i32(floor(clamp(cap.z, 0.0, 1.0) * 255.0 + 0.5));
      let darkT = select(0.0, cap.x, code >= 160);
      if (ch <= 0.08 && luma(col0.rgb) < 0.5) {
        col0 = vec4<f32>(mix(col0.rgb, vec3<f32>(1.0), darkT), mix(col0.a, select(min(col0.a * 1.45, 0.28), col0.a, col0.a >= 0.75), darkT));
      } else if (ch > 0.08 && luma(col0.rgb) < 0.35) {
        col0 = vec4<f32>(mix(col0.rgb, min(col0.rgb * 1.65 + vec3<f32>(0.28, 0.20, 0.18), vec3<f32>(1.0)), darkT), mix(col0.a, select(min(col0.a * 1.45, 0.36), col0.a, col0.a >= 0.75), darkT));
      }
      vcol = col0;
    } else if ((ONE_KIND < 0 || ONE_KIND == 6 || ONE_KIND == 13 || ONE_KIND == 20) && kind == 6 && a_c2.z < -0.5) {
      if (smoothstep(0.105, 0.305, a_color.a) > 0.0) {
        let is_dark_v = (luma(a_color.rgb) < 0.35);
        let merged_v = (ONE_KIND < 0 || ONE_KIND == 6) && (a_pad.w > 0.0);
        let ac = select(a_rect.xy + a_rect.zw * 0.5, (u.gb.xy + u.gb.zw) * 0.5, merged_v);
        let ar = select(max(min(a_rect.z, a_rect.w) * 0.5, 1.0), max(min(u.gb.z - u.gb.x, u.gb.w - u.gb.y) * 0.5, 1.0), merged_v) * 0.5;
        let ad = ad_sample(ac, ar, is_dark_v, a_color.a);
        vpad.x = ad.x;
        vp.y = 6.0 + ad.y * 0.25;
      }
    }
  }
  let fade_mask = select(0.0, 1.0, a_fadex.y < 0.0) + select(0.0, 2.0, a_fade.y < 0.0)
                + select(0.0, 4.0, a_fadex.w < 0.0) + select(0.0, 8.0, a_fade.w < 0.0);
  vp.y = vp.y + fade_mask * 32.0;

  out.v_rect = a_rect;
  out.v_packed = vp;
  out.v_color = vcol;
  out.v_c2 = a_c2;
  out.v_clip = a_clip;
  out.v_pad = vpad;
  out.v_rc = rc;
  out.v_oclip = a_oclip;
  out.v_orc = orc;
  out.v_rs_ors = vec4<u32>(
    pack2x16snorm(vec2<f32>(a_rs.x, a_ors.x)),
    pack2x16snorm(vec2<f32>(a_rs.y, a_ors.y)),
    pack2x16snorm(vec2<f32>(a_rs.z, a_ors.z)),
    pack2x16snorm(vec2<f32>(a_rs.w, a_ors.w))
  );
  out.v_rclip = a_rclip;
  if (kind == 17) {
    out.v_rr = a_fadex;
    out.v_ramp = vec4<f32>(pq, 0.0, 0.0);
  } else {
    out.v_rr = vrr;
    let cq = select(pos, at, a_rot.w > 0.5);
    out.v_ramp = vec4<f32>(
      select(2.0, (cq.x - a_fadex.x) / abs(a_fadex.y), a_fadex.y != 0.0),
      select(2.0, (cq.y - a_fade.x) / abs(a_fade.y), a_fade.y != 0.0),
      select(2.0, (a_fadex.z - cq.x) / abs(a_fadex.w), a_fadex.w != 0.0),
      select(2.0, (a_fade.z - cq.y) / abs(a_fade.w), a_fade.w != 0.0)
    );
  }
  return out;
}

fn mb_smoothness(r: f32, room: f32) -> f32 {
  if (r <= 0.0) { return 0.0; }
  return clamp((room - r) / (0.25 * r), 0.0, 1.0);
}

fn mb_capsule_room(ha: f32, rr: f32) -> f32 {
  return min((ha - rr) / (0.4 * rr), 1.0);
}

fn mb_capsule_ease(u_in: f32, k: f32) -> f32 {
  let u0 = 1.0 - 0.675 * k;
  let u1 = 1.0 + 0.4 * k;
  if (k <= 0.0 || u_in <= u0 || u_in >= u1) { return 0.0; }
  let h = u1 - u0;
  let t = (u_in - u0) / h;
  let t2 = t * t;
  let t3 = t2 * t;
  let t4 = t3 * t;
  let m = 1.0 - t;
  let m2 = m * m;
  let s = sqrt(u0 * (2.0 - u0));
  let v = 1.0 - u0;
  let s3 = s * s * s;
  let c0 = 1.0 - s;
  let c1 = -v / s * h;
  let c2 = h * h / s3;
  let c3 = -3.0 * v * h * h * h / (s3 * s * s);
  let w0 = 1.0 - t4 * (35.0 - 84.0 * t + 70.0 * t2 - 20.0 * t3);
  let w1 = t - t4 * (20.0 - 45.0 * t + 36.0 * t2 - 10.0 * t3);
  let w2 = (t2 - t4 * (10.0 - 20.0 * t + 15.0 * t2 - 4.0 * t3)) / 2.0;
  let w3 = (t3 - t4 * (4.0 - 6.0 * t + 4.0 * t2 - t3)) / 6.0;
  let eased = c0 * w0 + c1 * w1 + c2 * w2 + c3 * w3 + k * k * sqrt(k) * t4 * m2 * m2;
  let circ = select(0.0, 1.0 - sqrt(u_in * (2.0 - u_in)), u_in < 1.0);
  return eased - circ;
}

fn mb_corner_shape(p: vec2<f32>, hs: vec2<f32>, r: f32, s: f32, band: f32) -> f32 {
  let R = min(r * (1.0 + 0.25 * s), min(hs.x, hs.y));
  let q = abs(p) - hs + vec2<f32>(R);
  let m = max(q, vec2<f32>(0.0));
  let l = length(m);
  if (s <= 0.0 || min(m.x, m.y) <= 0.0 || l <= R - band || l >= 1.107 * R + band) {
    return l + min(max(q.x, q.y), 0.0) - R;
  }
  let hi = max(m.x, m.y);
  let t = min(m.x, m.y) / hi;
  if (s >= 1.0) {
    let A = 1.0000098 + t * (-0.00106380035 + t * (0.0390446602 + t * (1.21491043 + t * (-1.49650831 + t * (1.90947795 + t * (-2.77580972 + t * (2.11536546 + t * -0.591224537)))))));
    let B = 1.00001404 + t * (-0.00136262193 + t * (0.039570688 + t * (0.648050719 + t * (-0.725922772 + t * (0.327888394 + t * (-0.914717465 + t * (1.13728689 + t * -0.403984265)))))));
    return hi * A - R * B;
  }
  let n = 2.0 + 0.8284271247461903 * s;
  let tn1 = pow(t, n - 1.0);
  let tn = tn1 * t;
  let uu = pow(1.0 + tn, 1.0 / n);
  return (hi * uu - R) * (1.0 + tn) / (uu * sqrt(1.0 + tn1 * tn1));
}

fn mb_capsule_tail(along: f32, across: f32, ha: f32, hc: f32, rr: f32) -> f32 {
  let k = mb_capsule_room(ha, rr);
  let tight = 1.0 - mb_smoothness(rr, hc);
  if (k <= 0.0 || tight <= 0.0) { return 0.0; }
  let e = mb_capsule_ease((ha - along) / rr, k);
  if (e == 0.0) { return 0.0; }
  let qa = along - ha + rr;
  let qc = across - hc + rr;
  let ma = max(qa, 0.0);
  let mc = max(qc, 0.0);
  let l = sqrt(ma * ma + mc * mc);
  let n = select(select(0.0, 1.0, qc >= qa), mc / l, l > 0.0);
  return tight * e * rr * n;
}

fn mb_sd_corner(p: vec2<f32>, hs: vec2<f32>, r: f32, s: f32, band: f32) -> f32 {
  if (s < 0.0) { return mb_corner_shape(p, hs, r, 0.0, band); }
  let d = mb_corner_shape(p, hs, r, s, band);
  let rr = min(r * (1.0 + 0.25 * s), min(hs.x, hs.y));
  if (s >= 1.0 || rr <= 0.0) { return d; }
  let a = abs(p);
  return d + (1.0 - s) * (mb_capsule_tail(a.x, a.y, hs.x, hs.y, rr) + mb_capsule_tail(a.y, a.x, hs.y, hs.x, rr));
}

fn mb_corner_of(p: vec2<f32>, r: vec4<f32>) -> f32 {
  return select(select(r.z, r.y, p.y < 0.0), select(r.w, r.x, p.y < 0.0), p.x < 0.0);
}

fn mb_clip_corner(p: vec2<f32>, k: vec2<f32>, inward: vec2<f32>, hs: vec2<f32>, r: f32, s: f32, band: f32) -> f32 {
  let R = r * (1.0 + 0.25 * max(s, 0.0));
  let hv = max(hs, vec2<f32>(R, R));
  return mb_sd_corner(max(hv - (p - k) * inward, vec2<f32>(0.0, 0.0)), hv, r, s, band);
}

fn mb_sd_clip(p: vec2<f32>, c: vec4<f32>, r: vec4<f32>, s: vec4<f32>, band: f32) -> f32 {
  let hs = max((c.zw - c.xy) * 0.5, vec2<f32>(0.0, 0.0));
  let q = abs(p - (c.xy + hs)) - hs;
  var d = length(max(q, vec2<f32>(0.0, 0.0))) + min(max(q.x, q.y), 0.0);
  let tl = p - c.xy;
  let br = c.zw - p;
  if (r.x > 0.0) {
    let lx = r.x * select(select(1.75, 1.25, s.x >= 1.0), 1.0, s.x < 0.0);
    if (tl.x < lx && tl.y < lx) { d = max(d, mb_clip_corner(p, c.xy, vec2<f32>(1.0, 1.0), hs, r.x, s.x, band)); }
  }
  if (r.y > 0.0) {
    let ly = r.y * select(select(1.75, 1.25, s.y >= 1.0), 1.0, s.y < 0.0);
    if (br.x < ly && tl.y < ly) { d = max(d, mb_clip_corner(p, c.zy, vec2<f32>(-1.0, 1.0), hs, r.y, s.y, band)); }
  }
  if (r.z > 0.0) {
    let lz = r.z * select(select(1.75, 1.25, s.z >= 1.0), 1.0, s.z < 0.0);
    if (br.x < lz && br.y < lz) { d = max(d, mb_clip_corner(p, c.zw, vec2<f32>(-1.0, -1.0), hs, r.z, s.z, band)); }
  }
  if (r.w > 0.0) {
    let lw = r.w * select(select(1.75, 1.25, s.w >= 1.0), 1.0, s.w < 0.0);
    if (tl.x < lw && br.y < lw) { d = max(d, mb_clip_corner(p, c.xw, vec2<f32>(1.0, -1.0), hs, r.w, s.w, band)); }
  }
  return d;
}

fn mb_sd_box(p: vec2<f32>, hs: vec2<f32>, r: f32, band: f32) -> f32 {
  let room = min(hs.x, hs.y);
  if (r < 0.0) { return mb_sd_corner(p, hs, min(-r, room), -1.0, band); }
  let rr = min(r, room);
  return mb_sd_corner(p, hs, rr, mb_smoothness(rr, room), band);
}

fn clip_cover(p: vec2<f32>, c: vec4<f32>, r: vec4<f32>, s: vec4<f32>, sc: f32) -> f32 {
  let d = mb_sd_clip(p, c, r, s, 1.0 + 2.0 / sc);
  return clamp(0.5 - d * sc, 0.0, 1.0);
}

// A point c in pixels at scale s, quantized to a 64th of one (damage scroll_shift.pion shift_q64): moved whole pixels,
// it moves by exactly those, however c rounded in Float32, so a pixel is cut, covered and sampled the same. Left c * s
// where 64ths of it would leave Float32's whole numbers (past 200000 px) or s is out of reason (no clip's 1e9 bounds).
fn mb_qpx(c: f32, s: f32) -> f32 {
  let p = c * s;
  if (!(s >= 1.0e-3 && s <= 1.0e4 && abs(p) <= 200000.0)) { return p; }
  return floor(p * 64.0 + 0.5) / 64.0;
}

fn mb_qpx4(c: vec4<f32>, s: f32) -> vec4<f32> {
  return vec4<f32>(mb_qpx(c.x, s), mb_qpx(c.y, s), mb_qpx(c.z, s), mb_qpx(c.w, s));
}

// clip_cover of the pixel whose middle is fp (pixels), the clip cq in pixels (mb_qpx4): worked out from fp - cq.xy, the
// same to the bit for a pixel and its clip moved whole pixels together
fn clip_cover_px(fp: vec2<f32>, cq: vec4<f32>, r: vec4<f32>, s: vec4<f32>, sc: f32) -> f32 {
  return clip_cover((fp - cq.xy) / sc, vec4<f32>(0.0, 0.0, (cq.zw - cq.xy) / sc), r, s, sc);
}

fn mb_dither(px: vec2<f32>) -> f32 {
  let x = u32(i32(floor(px.x)) & 7);
  let y = u32(i32(floor(px.y)) & 7) ^ x;
  let m = ((y & 1u) << 5u) | ((x & 1u) << 4u) | ((y & 2u) << 2u) | ((x & 2u) << 1u) | ((y & 4u) >> 1u) | ((x & 4u) >> 2u);
  return f32(m) / 64.0 - 63.0 / 128.0;
}

fn mb_erf(x: f32) -> f32 {
  let s = sign(x);
  let a = abs(x);
  var t = 1.0 + (0.278393 + (0.230389 + 0.078108 * (a * a)) * a) * a;
  t = t * t;
  return s - s / (t * t);
}

fn mb_shadow_row(x: f32, y: f32, sigma: f32, r: f32, hs: vec2<f32>) -> f32 {
  let delta = min(hs.y - r - abs(y), 0.0);
  let curved = hs.x - r + sqrt(max(0.0, r * r - delta * delta));
  let k = 0.7071067811865476 / sigma;
  return 0.5 * (mb_erf((x + curved) * k) - mb_erf((x - curved) * k));
}

fn mb_shadow(p: vec2<f32>, hs: vec2<f32>, r: f32, sigma: f32) -> f32 {
  let rr = min(abs(r), min(hs.x, hs.y));
  let lo = clamp(-3.0 * sigma, p.y - hs.y, p.y + hs.y);
  let hi = clamp(3.0 * sigma, p.y - hs.y, p.y + hs.y);
  let st = (hi - lo) / 4.0;
  var y = lo + st * 0.5;
  var v: f32 = 0.0;
  for (var i = 0; i < 4; i = i + 1) {
    let g = exp(-(y * y) / (2.0 * sigma * sigma)) / (2.5066282746310002 * sigma);
    v = v + mb_shadow_row(p.x, p.y - y, sigma, rr, hs) * g * st;
    y = y + st;
  }
  return v;
}

fn mb_quad_edge(lp: vec2<f32>, a: vec2<f32>, b: vec2<f32>, aa: i32, sc: f32) -> f32 {
  let e = b - a;
  let len = length(e);
  if (len < 1e-6) { return 1.0; }
  let p = lp - a;
  let d = dot(p, vec2<f32>(e.y, -e.x)) / len;
  if (aa == 0) { return select(0.0, 1.0, d <= 0.0); }
  if (d <= 0.0) {
    let s = dot(p, e) / len;
    var dist = -d;
    if (s < 0.0) {
      dist = length(p);
    } else if (s > len) {
      dist = length(lp - b);
    }
    return clamp(0.5 + dist * sc, 0.0, 1.0);
  }
  return clamp(0.5 - d * sc, 0.0, 1.0);
}

fn mb_quad_cover(lp: vec2<f32>, v0: vec2<f32>, v1: vec2<f32>, v2: vec2<f32>, v3: vec2<f32>, mask: i32, sc: f32) -> f32 {
  var c = mb_quad_edge(lp, v0, v1, mask & 1, sc);
  c = min(c, mb_quad_edge(lp, v1, v2, mask & 2, sc));
  c = min(c, mb_quad_edge(lp, v2, v3, mask & 4, sc));
  c = min(c, mb_quad_edge(lp, v3, v0, mask & 8, sc));
  return c;
}

fn notch_cut(d: f32, p: vec2<f32>, r: vec4<f32>, pad: vec4<f32>) -> f32 {
  if (pad.z <= 0.0) { return d; }
  let b = pad.z - length(p - vec2<f32>(r.x + r.z * 0.5, r.y + pad.y));
  let f = max(pad.w, 0.0);
  let uu = max(vec2<f32>(f + d, f + b), vec2<f32>(0.0));
  return min(-f, max(d, b)) + length(uu);
}

fn mb_cbez_dw(q: vec2<f32>, p0: vec2<f32>, p1: vec2<f32>, p2: vec2<f32>, p3: vec2<f32>, n: i32) -> vec2<f32> {
  var a = p0;
  var d2: f32 = 1e20;
  var w: f32 = 0.0;
  let inv_n = 1.0 / f32(n);
  for (var i = 1; i <= 12; i = i + 1) {
    if (i > n) { break; }
    let t = f32(i) * inv_n;
    let m = 1.0 - t;
    let m2 = m * m;
    let t2 = t * t;
    let b = (m2 * m) * p0 + (3.0 * m2 * t) * p1 + (3.0 * m * t2) * p2 + (t2 * t) * p3;
    let pa = q - a;
    let ba = b - a;
    let h = clamp(dot(pa, ba) / max(dot(ba, ba), 1e-8), 0.0, 1.0);
    let diff = pa - ba * h;
    d2 = min(d2, dot(diff, diff));
    if ((a.y > q.y) != (b.y > q.y)) {
      if (q.x < a.x + (q.y - a.y) * (b.x - a.x) / (b.y - a.y)) { w = 1.0 - w; }
    }
    a = b;
  }
  return vec2<f32>(d2, w);
}

fn sd_bubble_shape(p: vec2<f32>, r: vec4<f32>, rad: vec4<f32>, pad_w: f32) -> f32 {
  if (r.z <= 0.0 || r.w <= 0.0) { return 1e6; }
  if (pad_w > -0.5) {
    let hs0 = r.zw * 0.5;
    return mb_sd_box(p - r.xy - hs0, hs0, mb_corner_of(p - r.xy - hs0, rad), 1e9);
  }
  if (pad_w <= -2.5) {
    let hs0 = r.zw * 0.5;
    let d_box = mb_sd_box(p - r.xy - hs0, hs0, mb_corner_of(p - r.xy - hs0, rad), 1e9);
    let code = -pad_w - 3.0;
    let side = i32(floor(code / 4096.0));
    let raw_off = (code - f32(side) * 4096.0) * 0.5;
    let edge_len = select(r.w, r.z, side < 2);
    let cross_len = select(r.z, r.w, side < 2);
    let r_a = select(select(rad.y, rad.x, side == 2), select(rad.w, rad.x, side == 0), side < 2);
    let r_b = select(select(rad.z, rad.w, side == 2), select(rad.z, rad.y, side == 0), side < 2);
    let min_off = min(edge_len * 0.5, max(abs(r_a), 4.0) + 14.0);
    let max_off = max(edge_len * 0.5, edge_len - max(abs(r_b), 4.0) - 14.0);
    let off = clamp(raw_off, min_off, max_off);
    var q: vec2<f32>;
    if (side == 0) { q = vec2<f32>(p.x - (r.x + off), p.y - r.y); }
    else if (side == 1) { q = vec2<f32>(p.x - (r.x + off), (r.y + r.w) - p.y); }
    else if (side == 2) { q = vec2<f32>(p.y - (r.y + off), p.x - r.x); }
    else { q = vec2<f32>(p.y - (r.y + off), (r.x + r.z) - p.x); }
    let edge_margin = min(off, edge_len - off);
    let base_y = min(min(22.0, cross_len * 0.5), max(2.0, edge_margin - 15.0));
    let apex_y = -7.5;
    let tip_r = 2.5;
    let half_b = base_y - apex_y;
    let uv = vec2<f32>(abs(q.x), q.y);
    let v = uv - vec2<f32>(0.0, apex_y);
    let e = vec2<f32>(half_b, half_b);
    let t = clamp(dot(v, e) / max(dot(e, e), 1e-6), 0.0, 1.0);
    let w1 = v - e * t;
    let w2 = vec2<f32>(max(uv.x - half_b, 0.0), uv.y - base_y);
    let d2 = min(dot(w1, w1), dot(w2, w2));
    let s_in = max((v.x - v.y) * 0.70710678, uv.y - base_y);
    let d_tri = select(sqrt(d2), -sqrt(d2), s_in < 0.0) - tip_r;
    let h_sm = max(4.0 - abs(d_box - d_tri), 0.0) * 0.25;
    return min(d_box, d_tri) - h_sm * h_sm;
  }
  let tail_side = select(-1.0, 1.0, pad_w > -1.5);
  let w = r.z;
  let h = r.w;
  let lp = vec2<f32>(select(r.x + w - p.x, p.x - r.x, tail_side > 0.0), p.y - r.y);
  let tl = select(rad.y, rad.x, tail_side > 0.0);
  let tr = select(rad.x, rad.y, tail_side > 0.0);
  let bl = select(rad.z, rad.w, tail_side > 0.0);
  let hs = vec2<f32>(w * 0.5, h * 0.5);
  let c = lp - hs;
  var r_quad: f32 = 0.0;
  if (c.x < 0.0 && c.y < 0.0) { r_quad = tl; }
  else if (c.x >= 0.0 && c.y < 0.0) { r_quad = tr; }
  else if (c.x < 0.0 && c.y >= 0.0) { r_quad = bl; }
  let d_smooth = mb_sd_box(c, hs, r_quad, 1e9);
  let ts = clamp(min(w, h) / 36.0, 0.55, 1.0);
  let q = (lp - vec2<f32>(w, h)) / ts;
  if (q.x <= -18.0 && d_smooth > 0.0) { return d_smooth; }
  if (q.x <= -36.0 || q.y <= -30.0) { return d_smooth; }
  if (d_smooth <= 0.0 && max(-18.0 - q.x, -11.5 - q.y) * ts >= -d_smooth) { return d_smooth; }
  let r0 = mb_cbez_dw(q, vec2<f32>(0.0, -11.5), vec2<f32>(0.0, -5.6), vec2<f32>(1.7, -2.2), vec2<f32>(4.45, -1.65), 12);
  let r1 = mb_cbez_dw(q, vec2<f32>(4.45, -1.65), vec2<f32>(5.48, -1.48), vec2<f32>(5.45, -0.15), vec2<f32>(4.05, 0.0), 6);
  let r2 = mb_cbez_dw(q, vec2<f32>(4.05, 0.0), vec2<f32>(0.8, 0.0), vec2<f32>(-4.2, -0.8), vec2<f32>(-7.5, -3.5), 10);
  let r3 = mb_cbez_dw(q, vec2<f32>(-7.5, -3.5), vec2<f32>(-10.5, -1.2), vec2<f32>(-13.8, 0.0), vec2<f32>(-18.0, 0.0), 10);
  let ud_t = sqrt(min(min(r0.x, r1.x), min(r2.x, r3.x)));
  if (q.x > -18.0 && q.y > -11.5) {
    let wsum = i32(r0.y + r1.y + r2.y + r3.y + 0.5);
    let in_core = (wsum == 1 || wsum == 3);
    let d_tail = select(ud_t, -ud_t, in_core) * ts;
    return max(d_tail, max(-lp.y, -lp.x));
  }
  if (d_smooth <= 0.0) { return max(d_smooth, -ud_t * ts); }
  if (q.x > 0.0) { return min(d_smooth, ud_t * ts); }
  return d_smooth;
}

fn mb_sd_quad_bezier(pos: vec2<f32>, A: vec2<f32>, B: vec2<f32>, C: vec2<f32>) -> f32 {
  let a = B - A;
  let b = A - 2.0 * B + C;
  let c = a * 2.0;
  let d = A - pos;
  let ac = C - A;
  let bb = dot(b, b);
  let t_lin = clamp(dot(pos - A, ac) / max(dot(ac, ac), 1e-12), 0.0, 1.0);
  if (bb <= 1e-10 * max(dot(a, a), 1e-8)) {
    return length(pos - A - ac * t_lin);
  }
  let vl = d + (c + b * t_lin) * t_lin;
  var bestT = t_lin;
  var res = dot(vl, vl);
  let kk = 1.0 / bb;
  let kx = kk * dot(a, b);
  let ky = kk * (2.0 * dot(a, a) + dot(d, b)) / 3.0;
  let kz = kk * dot(d, a);
  let p = ky - kx * kx;
  let p3 = p * p * p;
  let q = kx * (2.0 * kx * kx - 3.0 * ky) + kz;
  let h = q * q + 4.0 * p3;
  if (h >= 0.0) {
    let sh = sqrt(h);
    let x = (vec2<f32>(sh, -sh) - vec2<f32>(q)) * 0.5;
    let uv = sign(x) * pow(max(abs(x), vec2<f32>(1e-20)), vec2<f32>(1.0 / 3.0));
    let t = clamp(uv.x + uv.y - kx, 0.0, 1.0);
    let v = d + (c + b * t) * t;
    let dd = dot(v, v);
    if (dd < res) { res = dd; bestT = t; }
  } else {
    let z = sqrt(-p);
    let denom = min(p * z * 2.0, -1e-12);
    let ang = acos(clamp(q / denom, -1.0, 1.0)) / 3.0;
    let m = cos(ang);
    let n = sin(ang) * 1.732050808;
    let t0 = clamp((m + m) * z - kx, 0.0, 1.0);
    let t1 = clamp((-n - m) * z - kx, 0.0, 1.0);
    let t2 = clamp((n - m) * z - kx, 0.0, 1.0);
    let v0 = d + (c + b * t0) * t0;
    let v1 = d + (c + b * t1) * t1;
    let v2 = d + (c + b * t2) * t2;
    let d0 = dot(v0, v0);
    let d1 = dot(v1, v1);
    let d2 = dot(v2, v2);
    if (d0 < res) { res = d0; bestT = t0; }
    if (d1 < res) { res = d1; bestT = t1; }
    if (d2 < res) { res = d2; bestT = t2; }
  }
  for (var ni = 0; ni < 2; ni = ni + 1) {
    let vn = d + (c + b * bestT) * bestT;
    let dp = c + 2.0 * b * bestT;
    let fp = dot(dp, dp) + 2.0 * dot(vn, b);
    if (fp > 1e-12) {
      let nt = clamp(bestT - dot(vn, dp) / fp, 0.0, 1.0);
      let nv = d + (c + b * nt) * nt;
      let nd = dot(nv, nv);
      if (nd < res) { res = nd; bestT = nt; } else { break; }
    } else { break; }
  }
  return sqrt(res);
}

fn sd_rr(p: vec2<f32>, r: vec4<f32>, rad: vec4<f32>) -> f32 {
  let hs = r.zw * 0.5;
  let q = p - r.xy - hs;
  return mb_sd_box(q, hs, mb_corner_of(q, rad), 1e9);
}
fn smin_k(a: f32, b: f32, k: f32) -> f32 {
  if (k <= 0.0) { return min(a, b); }
  let h = max(k - abs(a - b), 0.0) / k;
  return min(a, b) - h * h * k * 0.25;
}
fn sd_group(p: vec2<f32>, k: f32) -> f32 {
  var d: f32 = 1e9;
  let un = u.opt_i.x;
  for (var i = 0; i < 8; i = i + 1) {
    if (i >= un) { break; }
    d = smin_k(d, sd_rr(p, u.shape[i], u.rad[i]), k);
  }
  return d;
}
fn mb_contour_int(t: f32, w: f32) -> f32 {
  let uu = clamp(t, 0.0, w);
  return uu - uu * uu / (2.0 * w);
}
fn mb_bevel_F(t: f32, w0: f32, L: f32) -> f32 {
  if (t <= w0) { return t; }
  return w0 + L * (1.0 - exp(-(t - w0) / max(L, 0.0001)));
}
fn mb_bevel_cov(sd_px: f32, sc: f32, w0_pt: f32, L_pt: f32) -> f32 {
  let invS = 1.0 / max(sc, 1.0);
  let s0 = max(sd_px - 0.5, 0.0) * invS;
  let s1 = max(sd_px + 0.5, 0.0) * invS;
  if (s1 <= s0) { return 0.0; }
  return max(sc * (mb_bevel_F(s1, w0_pt, L_pt) - mb_bevel_F(s0, w0_pt, L_pt)), 0.0);
}
fn mb_snell_intersect(s: f32, ior: f32, H_opt: f32) -> f32 {
  let invLen = inverseSqrt(1.0 + s * s);
  let cosI = invLen;
  let sinI = abs(s) * invLen;
  let eta = 1.0 / ior;
  let sinT = sinI * eta;
  let cosT = sqrt(max(1.0 - sinT * sinT, 0.0001));
  let k = eta * cosI - cosT;
  let Tr = k * (s * invLen);
  let Tz = -eta + k * invLen;
  return H_opt * (Tr / max(-Tz, 0.0001));
}
fn mb_droplet_snell(d: f32, rawAmount: f32, halfMinor: f32, role: i32, ior: f32) -> vec2<f32> {
  let hs = clamp(halfMinor / 19.2, 0.72, 1.25);
  let refScale = clamp(rawAmount / 9.0, 0.0, 2.0);
  let medialTaper = 1.0 - smoothstep(0.68 * halfMinor, 0.96 * halfMinor, d);
  var s_lip: f32 = 0.0;
  var s_cap: f32 = 0.0;
  var H_opt: f32 = 0.0;
  if (role == 1) {
    let r_lip = 5.0 * hs;
    let L_lip = 1.15 * hs;
    s_lip = 10.5 * exp(-d / L_lip) * (1.0 - smoothstep(0.55 * r_lip, r_lip, d)) * medialTaper;
    H_opt = 9.4 * hs * refScale;
  } else if (role == 2) {
    let r_lip = 3.8 * hs;
    let L_lip = 0.52 * hs;
    s_lip = 6.3 * exp(-d / L_lip) * (1.0 - smoothstep(0.55 * r_lip, r_lip, d)) * medialTaper;
    let uu = max(d - 1.20 * hs, 0.0) / (2.80 * hs);
    s_cap = 1.28 * 1.847264 * uu * uu * exp(-uu) * medialTaper;
    H_opt = 10.6 * hs * refScale;
  } else if (role == 3) {
    let r_lip = 2.15 * hs;
    let L_lip = 0.42 * hs;
    s_lip = 14.5 * exp(-d / L_lip) * (1.0 - smoothstep(0.45 * r_lip, r_lip, d)) * medialTaper;
    let uu = max(d - 1.95 * hs, 0.0) / (1.80 * hs);
    let capCut = 1.0 - smoothstep(7.5 * hs, 10.5 * hs, d);
    s_cap = 1.16 * 1.847264 * uu * uu * exp(-uu) * capCut * medialTaper;
    H_opt = 10.6 * hs * refScale;
  } else if (role == 5) {
    let r_lip = 12.0 * hs;
    let L_lip = 4.6 * hs;
    s_lip = 2.6 * exp(-d / L_lip) * (1.0 - smoothstep(0.45 * r_lip, r_lip, d)) * medialTaper;
    H_opt = 5.4 * hs * min(refScale, 1.5);
  } else {
    let r_lip = 4.4 * hs;
    let L_lip = 1.75 * hs;
    s_lip = 1.45 * exp(-d / L_lip) * (1.0 - smoothstep(0.45 * r_lip, r_lip, d)) * medialTaper;
    let uu = max(d - 2.6 * hs, 0.0) / (2.4 * hs);
    let capCut = 1.0 - smoothstep(8.5 * hs, 12.0 * hs, d);
    s_cap = 0.55 * 1.847264 * uu * uu * exp(-uu) * capCut * medialTaper;
    H_opt = 3.2 * hs * min(refScale, 1.5);
  }
  return vec2<f32>(mb_snell_intersect(s_lip - s_cap, ior, H_opt), s_lip);
}

fn mb_unpack_pair(pv: f32) -> vec2<f32> {
  let p = floor(pv + 0.5);
  let hi = floor(p / 2048.0);
  return vec2<f32>(hi / 2047.0, (p - hi * 2048.0) / 2047.0);
}
fn mb_prog_bezier(r: f32, cb: vec4<f32>) -> f32 {
  let x = 1.0 - clamp(r, 0.0, 1.0);
  if (x <= 0.0) { return 1.0; }
  if (x >= 1.0) { return 0.0; }
  let ax = 3.0 * cb.x - 3.0 * cb.z + 1.0;
  let bx = 3.0 * cb.z - 6.0 * cb.x;
  let cx = 3.0 * cb.x;
  var lo: f32 = 0.0;
  var hi: f32 = 1.0;
  var t: f32 = x;
  var step_sz: f32 = 1.0;
  for (var i: i32 = 0; i < 24; i = i + 1) {
    let fx = ((ax * t + bx) * t + cx) * t - x;
    if (fx == 0.0) { break; }
    if (fx < 0.0) { lo = t; } else { hi = t; }
    if (hi - lo <= 2e-6) { t = 0.5 * (lo + hi); break; }
    let dx = (3.0 * ax * t + 2.0 * bx) * t + cx;
    if (dx > 1e-6 && abs(2.0 * fx) < step_sz * dx) {
      let dt = fx / dx;
      let nt = t - dt;
      if (nt > lo && nt < hi) {
        if (abs(dt) <= 2e-6 && dx > 0.02) { t = nt; break; }
        step_sz = abs(dt);
        t = nt;
        continue;
      }
    }
    step_sz = 0.5 * (hi - lo);
    t = 0.5 * (lo + hi);
  }
  let u = 1.0 - t;
  let y = 3.0 * u * u * t * cb.y + 3.0 * u * t * t * cb.w + t * t * t;
  return clamp(1.0 - y, 0.0, 1.0);
}

fn mb_cr(x_in: f32) -> f32 {
  let x = abs(x_in);
  if (x >= 2.0) { return 0.0; }
  if (x < 1.0) { return (1.5 * x - 2.5) * x * x + 1.0; }
  return ((-0.5 * x + 2.5) * x - 4.0) * x + 2.0;
}

struct Cr5 {
  u: array<f32, 5>,
  w: array<f32, 5>,
};

fn mb_cr5(tc: f32, inv_sz: f32, s: f32) -> Cr5 {
  let c = floor(tc);
  let f = tc - c;
  let inv_s = 1.0 / s;
  let k0 = mb_cr((-3.0 - f) * inv_s);
  let k1 = mb_cr((-2.0 - f) * inv_s);
  let k2 = mb_cr((-1.0 - f) * inv_s);
  let k3 = mb_cr(( 0.0 - f) * inv_s);
  let k4 = mb_cr(( 1.0 - f) * inv_s);
  let k5 = mb_cr(( 2.0 - f) * inv_s);
  let k6 = mb_cr(( 3.0 - f) * inv_s);
  let k7 = mb_cr(( 4.0 - f) * inv_s);
  let wA = k0 + k1;
  let wC = k3 + k4;
  let wE = k6 + k7;
  let sum = wA + k2 + wC + k5 + wE;
  let norm = select(1.0, 1.0 / sum, sum > 1e-6);
  var out: Cr5;
  out.u[0] = (c - 2.5 + select(0.0, k1 / wA, wA < -1e-6)) * inv_sz;
  out.u[1] = (c - 0.5) * inv_sz;
  out.u[2] = (c + 0.5 + select(0.0, k4 / wC, wC >  1e-6)) * inv_sz;
  out.u[3] = (c + 2.5) * inv_sz;
  out.u[4] = (c + 3.5 + select(0.0, k7 / wE, wE < -1e-6)) * inv_sz;
  out.w[0] = wA * norm;
  out.w[1] = k2 * norm;
  out.w[2] = wC * norm;
  out.w[3] = k5 * norm;
  out.w[4] = wE * norm;
  return out;
}

fn mb_sample_pic(uv: vec2<f32>, dudx: vec2<f32>, dudy: vec2<f32>) -> vec4<f32> {
  let sz = vec2<f32>(textureDimensions(u_img, 0));
  let rate = vec2<f32>(length(dudx * sz), length(dudy * sz));
  if (max(abs(rate.x - 1.0), abs(rate.y - 1.0)) < 0.005) {
    return textureSampleLevel(u_img, s_img, uv, 0.0);
  }
  if (max(rate.x, rate.y) <= 1.005) {
    let pos = uv * sz - vec2<f32>(0.5);
    let tc = floor(pos);
    let f = pos - tc;
    let f2 = f * f;
    let f3 = f2 * f;
    let w0 = -0.5 * f3 + f2 - 0.5 * f;
    let w1 =  1.5 * f3 - 2.5 * f2 + vec2<f32>(1.0);
    let w2 = -1.5 * f3 + 2.0 * f2 + 0.5 * f;
    let w3 =  0.5 * f3 - 0.5 * f2;
    let w12 = w1 + w2;
    let t0 = (tc - vec2<f32>(0.5)) / sz;
    let t12 = (tc + vec2<f32>(0.5) + w2 / w12) / sz;
    let t3 = (tc + vec2<f32>(2.5)) / sz;
    var c =
      (textureSampleLevel(u_img, s_img, vec2<f32>(t0.x,  t0.y),  0.0) * w0.x  +
       textureSampleLevel(u_img, s_img, vec2<f32>(t12.x, t0.y),  0.0) * w12.x +
       textureSampleLevel(u_img, s_img, vec2<f32>(t3.x,  t0.y),  0.0) * w3.x)  * w0.y +
      (textureSampleLevel(u_img, s_img, vec2<f32>(t0.x,  t12.y), 0.0) * w0.x  +
       textureSampleLevel(u_img, s_img, vec2<f32>(t12.x, t12.y), 0.0) * w12.x +
       textureSampleLevel(u_img, s_img, vec2<f32>(t3.x,  t12.y), 0.0) * w3.x)  * w12.y +
      (textureSampleLevel(u_img, s_img, vec2<f32>(t0.x,  t3.y),  0.0) * w0.x  +
       textureSampleLevel(u_img, s_img, vec2<f32>(t12.x, t3.y),  0.0) * w12.x +
       textureSampleLevel(u_img, s_img, vec2<f32>(t3.x,  t3.y),  0.0) * w3.x)  * w3.y;
    let ca = clamp(c.a, 0.0, 1.0);
    return vec4<f32>(clamp(c.rgb, vec3<f32>(0.0), vec3<f32>(ca)), ca);
  }
  let rmin = min(rate.x, rate.y);
  let mips = max(u.img_mips, 1);
  let L = select(0, min(i32(max(0.0, ceil(log2(rmin)) - 1.0)), mips - 1), mips > 1 && rmin > 2.0);
  let msz = vec2<f32>(textureDimensions(u_img, L));
  let s = vec2<f32>(length(dudx * msz), length(dudy * msz));
  if (max(s.x, s.y) > 2.05) {
    return textureSampleGrad(u_img, s_img, uv, dudx, dudy);
  }
  let cx = mb_cr5(uv.x * msz.x - 0.5, 1.0 / msz.x, max(s.x, 1.0));
  let cy = mb_cr5(uv.y * msz.y - 0.5, 1.0 / msz.y, max(s.y, 1.0));
  var c = vec4<f32>(0.0);
  let lv = f32(L);
  for (var j = 0; j < 5; j = j + 1) {
    var row = vec4<f32>(0.0);
    for (var i = 0; i < 5; i = i + 1) {
      row = row + textureSampleLevel(u_img, s_img, vec2<f32>(cx.u[i], cy.u[j]), lv) * cx.w[i];
    }
    c = c + row * cy.w[j];
  }
  let ca = clamp(c.a, 0.0, 1.0);
  return vec4<f32>(clamp(c.rgb, vec3<f32>(0.0), vec3<f32>(ca)), ca);
}

@fragment
fn fs_main(in: VsOut) -> @location(0) vec4<f32> {
  // Compute derivatives in uniform control flow before any discard.
  let d_lp_dx = dpdx(in.v_ramp.xy);
  let d_lp_dy = dpdy(in.v_ramp.xy);
  var ld17: f32 = 0.0;
  var fw17: f32 = 1e-4;
  if (ONE_KIND == 17) {
    let lp17 = in.v_ramp.xy;
    let sz17 = max(in.v_packed.zw, vec2<f32>(1e-6));
    let lhs17 = sz17 * 0.5;
    let lq17 = lp17 - lhs17;
    let r4_17 = select(vec4<f32>(in.v_packed.x), in.v_rr, max(max(abs(in.v_rr.x), abs(in.v_rr.y)), max(abs(in.v_rr.z), abs(in.v_rr.w))) > 0.0);
    let kband17 = select(1e9, in.v_pad.z, in.v_pad.z > 0.0);
    ld17 = mb_sd_box(lq17, lhs17, mb_corner_of(lq17, r4_17), kband17);
    fw17 = max(length(vec2<f32>(dpdx(ld17), dpdy(ld17))), 1e-4);
  }

  var v_p = in.v_packed;
  let fade_mask = select(floor(in.v_packed.y / 32.0), 0.0, SHORT_CLIP);
  if (!SHORT_CLIP) {
    v_p.y = v_p.y - fade_mask * 32.0;
  }

  let at_p = in.pos.xy / u.scale + u.origin;
  let axis_aligned = all(in.v_rot.xy == vec2<f32>(0.0));
  let screen_px = in.pos.xy + u.origin * u.scale;
  let local_px = screen_px - in.v_rot.zw;
  let size_px = in.v_rect.zw * u.scale;
  var p = at_p;
  var cp = at_p;
  var dpdx_p = vec2<f32>(1.0 / u.scale, 0.0);
  var dpdy_p = vec2<f32>(0.0, 1.0 / u.scale);
  if (!SHORT_CLIP) {
    let rl = dot(in.v_rot.xy, in.v_rot.xy);
    if (rl > 0.5) {
      let cs = select(in.v_rot.xy, in.v_rot.xy * 0.5, rl > 2.0);
      let d = at_p - in.v_rot.zw;
      p = in.v_rot.zw + vec2<f32>(cs.x * d.x + cs.y * d.y, -cs.y * d.x + cs.x * d.y);
      cp = select(p, at_p, rl > 2.0);
      dpdx_p = vec2<f32>(cs.x, -cs.y) / u.scale;
      dpdy_p = vec2<f32>(cs.y, cs.x) / u.scale;
    }
  }

  // Where cp is the pixel itself: in pixels against the clips' edges quantized (mb_qpx), so a pixel moved whole pixels
  // with them is cut and covered the same.
  let rl_c = dot(in.v_rot.xy, in.v_rot.xy);
  let px_clip = SHORT_CLIP || rl_c <= 0.5 || rl_c > 2.0;
  if (px_clip) {
    let cq = mb_qpx4(in.v_clip, u.scale);
    if (screen_px.x < cq.x || screen_px.y < cq.y || screen_px.x > cq.z || screen_px.y > cq.w) {
      discard;
    }
  } else if (cp.x < in.v_clip.x || cp.y < in.v_clip.y || cp.x > in.v_clip.z || cp.y > in.v_clip.w) {
    discard;
  }
  var cover: f32 = 1.0;
  if (!SHORT_CLIP) {
    let sm0 = unpack2x16snorm(in.v_rs_ors.x);
    let sm1 = unpack2x16snorm(in.v_rs_ors.y);
    let sm2 = unpack2x16snorm(in.v_rs_ors.z);
    let sm3 = unpack2x16snorm(in.v_rs_ors.w);
    let v_rs = vec4<f32>(sm0.x, sm1.x, sm2.x, sm3.x);
    let v_ors = vec4<f32>(sm0.y, sm1.y, sm2.y, sm3.y);
    if (max(max(in.v_rc.x, in.v_rc.y), max(in.v_rc.z, in.v_rc.w)) > 0.0) {
      cover = select(clip_cover(cp, in.v_rclip, in.v_rc, v_rs, u.scale), clip_cover_px(screen_px, mb_qpx4(in.v_rclip, u.scale), in.v_rc, v_rs, u.scale), px_clip);
      if (cover <= 0.0) { discard; }
    }
    let orc_pos = max(max(in.v_orc.x, in.v_orc.y), max(in.v_orc.z, in.v_orc.w)) > 0.0;
    let orc_neg = !orc_pos && (min(min(in.v_orc.x, in.v_orc.y), min(in.v_orc.z, in.v_orc.w)) < 0.0);
    if ((ONE_KIND < 0 || ONE_KIND == 4) && orc_neg && v_ors.x < 0.0 && v_ors.x > -0.5) {
      let oq = mb_qpx4(in.v_oclip, u.scale);
      let from_c = select(cp - 0.5 * (in.v_oclip.xy + in.v_oclip.zw), (screen_px - 0.5 * (oq.xy + oq.zw)) / u.scale, px_clip);
      let core_r = -in.v_orc.x;
      let band_w = max(core_r * (-v_ors.x), 1.0 / u.scale);
      let t = clamp((length(from_c) - core_r) / band_w, 0.0, 1.0);
      var cov = t * t * (3.0 - 2.0 * t);
      if (t > 0.0 && t < 1.0) {
        let px = at_p * u.scale;
        let guard = min(2.0 * min(cov, 1.0 - cov), 2.0 / 255.0);
        cov = cov + mb_dither(px + floor(px.yx * 0.5)) * guard;
      }
      cover = cover * cov;
      if (cover <= 0.0) { discard; }
    } else if (orc_pos || orc_neg) {
      let oc = select(clip_cover(cp, in.v_oclip, select(-in.v_orc, in.v_orc, orc_pos), v_ors, u.scale),
          clip_cover_px(screen_px, mb_qpx4(in.v_oclip, u.scale), select(-in.v_orc, in.v_orc, orc_pos), v_ors, u.scale), px_clip);
      cover = cover * select(1.0 - oc, oc, orc_pos);
      if (cover <= 0.0) { discard; }
    }
  }

  let is_single_liquid = (ONE_KIND == 13 || ONE_KIND == 20 || ONE_KIND == 21);
  let kind = select(select(i32(floor(v_p.y + 0.5)), ONE_KIND, ONE_KIND >= 0), 6, is_single_liquid);
  let prog_glass = (!SHORT_CLIP && kind == 5 && in.v_pad.z < -0.5);
  var fade_r: f32 = 1.0;
  if (!SHORT_CLIP && kind != 17) {
    var ramp = clamp(in.v_ramp, vec4<f32>(0.0), vec4<f32>(1.0));
    let fm = i32(fade_mask);
    let eased = vec4<bool>((fm & 1) != 0, (fm & 2) != 0, (fm & 4) != 0, (fm & 8) != 0);
    var in_smooth = false;
    if (!prog_glass && any(eased)) {
      in_smooth = any(select(vec4<f32>(1.0), ramp, eased) < vec4<f32>(1.0));
      let rq = vec4<f32>(1.0) - ramp;
      ramp = select(ramp, vec4<f32>(1.0) - rq * rq * rq * (vec4<f32>(4.0) - 3.0 * rq), eased);
    }
    fade_r = ramp.x * ramp.y * ramp.z * ramp.w;
    if (fade_r <= 0.0) { discard; }
    let dk = i32(floor(v_p.y + 0.5));
    if (in_smooth && (dk == 0 || dk == 4)) {
      let px = at_p * u.scale;
      let guard = min(2.0 * min(fade_r, 1.0 - fade_r), 2.0 / 255.0);
      fade_r = fade_r + mb_dither(px + floor(px.yx * 0.5)) * guard;
    }
    if (!prog_glass) {
      cover = cover * fade_r;
      if (cover <= 0.0) { discard; }
    }
  }

  let col = in.v_color;
  var o = vec4<f32>(0.0);

  if (kind == 9) {
    let hh = in.v_rect.zw * 0.5;
    let hq = p - in.v_rect.xy - hh;
    let a = clamp(0.5 - mb_sd_box(hq, hh, mb_corner_of(hq, in.v_rr), 1.0 + 2.0 / u.scale) * u.scale, 0.0, 1.0);
    if (a <= 0.0) { discard; }
    o = vec4<f32>(0.0, 0.0, 0.0, a * col.a);
    return o * cover;
  }

  if (kind == 18) {
    let lp = p - in.v_rect.xy;
    let a = mb_quad_cover(lp, in.v_c2.xy * in.v_rect.zw, in.v_c2.zw * in.v_rect.zw, in.v_rr.xy * in.v_rect.zw, in.v_rr.zw * in.v_rect.zw, i32(floor(v_p.x + 0.5)), u.scale);
    o = vec4<f32>(col.rgb, 1.0) * (col.a * a);
    return o * cover;
  }

  if (kind == 10) {
    let lp = p - in.v_rect.xy;
    var d: f32 = 0.0;
    if (v_p.z > 1.5) {
      let q0 = lp - in.v_rr.xy;
      let q = vec2<f32>(abs(-q0.x * in.v_c2.y + q0.y * in.v_c2.x), q0.x * in.v_c2.x + q0.y * in.v_c2.y);
      let sc = in.v_c2.zw;
      let ra = in.v_rr.z;
      let cap = (sc.x <= 0.0 && sc.y > 0.0) || (sc.y * q.x > sc.x * q.y);
      d = select(abs(length(q) - ra), length(q - sc * ra), cap) - v_p.x;
    } else if (v_p.z > 0.5) {
      let s = max(max(in.v_rect.z, in.v_rect.w), 1.0);
      let sz = in.v_rect.zw / s;
      d = mb_sd_quad_bezier(lp / s, in.v_c2.xy * sz, in.v_rr.xy * sz, in.v_c2.zw * sz) * s - v_p.x;
    } else {
      let a = in.v_c2.xy * in.v_rect.zw;
      let c = in.v_c2.zw * in.v_rect.zw;
      let ab = c - a;
      let h = clamp(dot(lp - a, ab) / max(dot(ab, ab), 1e-8), 0.0, 1.0);
      d = length(lp - a - ab * h) - v_p.x;
    }
    o = vec4<f32>(col.rgb, 1.0) * (col.a * clamp(0.5 - d * u.scale, 0.0, 1.0));
    return o * cover;
  }

  if (kind == 1 || kind == 3 || kind == 7 || kind == 11) {
    let off = abs(in.v_rect.zw * u.scale - in.v_c2.zw);
    let r0 = in.v_rect.xy * u.scale;
    let r0i = floor(r0 + vec2<f32>(0.5));
    let exact = (v_p.x == 0.0) && (max(off.x, off.y) <= 0.05) && (max(abs(r0.x - r0i.x), abs(r0.y - r0i.y)) <= 0.05);
    let local_glyph = u.opt_f.y > 0.0 && axis_aligned && (kind == 1 || kind == 3);
    let tex = select(select((p - in.v_rect.xy) / in.v_rect.zw, local_px / size_px, local_glyph) * in.v_c2.zw,
        floor(select(p * u.scale, screen_px, local_glyph) - r0i) + vec2<f32>(0.5), exact);
    let atlas_sz = vec2<f32>(textureDimensions(u_atlas));
    let layer = max(floor(in.v_c2.y / atlas_sz.y), 0.0);
    let at = vec2<f32>(in.v_c2.x, in.v_c2.y - layer * atlas_sz.y);
    let uv = clamp(at + tex, at + vec2<f32>(0.5), at + in.v_c2.zw - vec2<f32>(0.5)) / atlas_sz;
    let t = textureSampleLevel(u_atlas, s_atlas, uv, i32(layer), 0.0);
    if (kind == 1 && i32(floor(v_p.y + 0.5)) == 1 && v_p.w > 0.5) {
      let gt = clamp(select((p.x - in.v_rect.x) / max(in.v_rect.z, 1e-6), local_px.x / max(size_px.x, 1e-6), local_glyph), 0.0, 1.0);
      let c0 = vec4<f32>(col.rgb * col.a, col.a);
      let c1 = vec4<f32>(in.v_rr.rgb * in.v_rr.a, in.v_rr.a);
      o = mix(c0, c1, gt) * t.a;
      return o * cover;
    }
    if ((kind == 11 || i32(floor(v_p.y + 0.5)) == 11) && in.v_pad.w == 0.0 && (in.v_pad.y != 0.0 || in.v_pad.z != 0.0)) {
      let guv = (p - in.v_rect.xy) / max(in.v_rect.zw, vec2<f32>(1e-6));
      let gt = clamp(in.v_pad.x + guv.x * in.v_pad.y + guv.y * in.v_pad.z, 0.0, 1.0);
      let c0 = vec4<f32>(col.rgb * col.a, col.a);
      let c1 = vec4<f32>(in.v_rr.rgb * in.v_rr.a, in.v_rr.a);
      var gf = mix(c0, c1, gt);
      let gfrgb = clamp(gf.rgb + vec3<f32>(mb_dither(p * u.scale) * gf.a / 255.0), vec3<f32>(0.0), vec3<f32>(gf.a));
      o = vec4<f32>(gfrgb, gf.a) * t.a;
      return o * cover;
    }
    var tc = t;
    if (kind == 3 && (i32(u.opt_f.z + 0.5) & 1) != 0) {
      tc = mb_srgb_premul_to_p3(tc);
    }
    if (kind == 3 && v_p.w > 0.0) {
      tc = vec4<f32>(mix(tc.rgb, vec3<f32>(dot(tc.rgb, mb_luma_weights(u.opt_f.z))), v_p.w), tc.a);
    }
    o = select(tc * col.a, vec4<f32>(col.rgb, 1.0) * (t.a * col.a), kind == 1 || kind == 7 || kind == 11);
    return o * cover;
  }

  if (kind == 6) {
    let has_single_liquid = (ONE_KIND == 13 || ONE_KIND == 20 || ONE_KIND == 21);
    let has_merged_liquid = (ONE_KIND < 0 || ONE_KIND == 6);
    let has_droplet = (ONE_KIND < 0 || ONE_KIND == 13 || ONE_KIND == 21);
    let has_bubble = (ONE_KIND < 0 || ONE_KIND == 13);
    let has_reg_liquid = (ONE_KIND != 21);
    let has_clear_liquid = (ONE_KIND != 20);
    let k = in.v_pad.w;
    let s_rr = select(vec4<f32>(v_p.x), in.v_rr, max(max(abs(in.v_rr.x), abs(in.v_rr.y)), max(abs(in.v_rr.z), abs(in.v_rr.w))) > 0.0);
    var d6: f32 = 0.0;
    var halfMinor: f32 = 1e9;
    var extSpineVec = vec2<f32>(0.0, 0.0);
    var analytic_grad = false;
    var a_normal = vec2<f32>(0.0, 0.0);
    if (has_single_liquid || !has_merged_liquid || k <= 0.0) {
      let hs6 = in.v_rect.zw * 0.5;
      halfMinor = min(hs6.x, hs6.y);
      let ct = in.v_rect.xy + hs6;
      let ch = max(hs6 - vec2<f32>(halfMinor, halfMinor), vec2<f32>(0.0, 0.0));
      extSpineVec = p - clamp(p, ct - ch, ct + ch);
      if ((!has_bubble || in.v_pad.w >= -0.5) && in.v_rect.z > 0.0 && in.v_rect.w > 0.0) {
        let rmax = min(max(max(s_rr.x, s_rr.y), max(s_rr.z, s_rr.w)), halfMinor);
        let reach = select(min(rmax * 1.75, halfMinor * 1.4), rmax * 1.25, rmax <= 0.8 * halfMinor) + 0.51;
        let rel = p - ct;
        let ap = abs(rel);
        let dx = ap.x - hs6.x;
        let dy = ap.y - hs6.y;
        if (ap.x <= hs6.x - reach && dy >= dx + 0.51 && ap.y >= 0.51) {
          d6 = dy;
          a_normal = vec2<f32>(0.0, select(-1.0, 1.0, rel.y >= 0.0));
          analytic_grad = true;
        } else if (ap.y <= hs6.y - reach && dx >= dy + 0.51 && ap.x >= 0.51) {
          d6 = dx;
          a_normal = vec2<f32>(select(-1.0, 1.0, rel.x >= 0.0), 0.0);
          analytic_grad = true;
        } else if (ap.x <= hs6.x - reach && ap.y <= hs6.y - reach) {
          d6 = max(dx, dy);
        } else if (has_bubble) {
          d6 = sd_bubble_shape(p, in.v_rect, s_rr, in.v_pad.w);
        } else {
          d6 = sd_rr(p, in.v_rect, s_rr);
        }
      } else if (has_bubble) {
        d6 = sd_bubble_shape(p, in.v_rect, s_rr, in.v_pad.w);
      } else {
        d6 = sd_rr(p, in.v_rect, s_rr);
      }
    } else {
      d6 = 1e9;
      let un = u.opt_i.x;
      for (var i = 0; i < 8; i = i + 1) {
        if (i >= un) { break; }
        let di = sd_rr(p, u.shape[i], u.rad[i]);
        let hsi = u.shape[i].zw * 0.5;
        let hi = min(hsi.x, hsi.y);
        let cti = u.shape[i].xy + hsi;
        let chi = max(hsi - vec2<f32>(hi, hi), vec2<f32>(0.0, 0.0));
        let vi = p - clamp(p, cti - chi, cti + chi);
        if (i == 0) {
          d6 = di; halfMinor = hi; extSpineVec = vi;
        } else {
          let hh = max(k - abs(d6 - di), 0.0) / k;
          let w = select(1.0 - 0.5 * hh, 0.5 * hh, d6 < di);
          d6 = min(d6, di) - hh * hh * k * 0.25;
          halfMinor = mix(halfMinor, hi, w);
          extSpineVec = mix(extSpineVec, vi, w);
        }
      }
    }
    halfMinor = max(halfMinor, 1.0);
    let sd_px = -d6 * u.scale;
    let materialAlpha = clamp(sd_px + 0.5, 0.0, 1.0);
    let edgeW = max(0.90 * u.scale, 2.6);
    let outward = -sd_px;
    let ext_cov = select(0.0, mb_contour_int(max(outward + 0.5, 0.0), edgeW) - mb_contour_int(max(outward - 0.5, 0.0), edgeW), outward > -0.5);
    if (materialAlpha < 0.01 && ext_cov < 0.01) { discard; }
    let regMix = select(smoothstep(0.105, 0.305, col.a), 0.0, !has_reg_liquid);
    let is_clear = has_clear_liquid && (regMix <= 0.0);
    let is_adaptive = has_reg_liquid && (!is_clear && in.v_c2.z < -0.5);
    let spot_raw = select(in.v_c2.z, -in.v_c2.z - 1.0, in.v_c2.z < -0.5);
    let is_dark = has_reg_liquid && (!is_clear && luma(col.rgb) < 0.35);
    let clearVeil = select(0.0, smoothstep(0.005, 0.102, col.a), is_clear);
    let droplet = select(0.0, 1.0 - clearVeil, has_droplet && is_clear);
    let is_drop = has_droplet && (droplet > 0.001) && (has_single_liquid || !has_merged_liquid || k <= 0.0);
    let inward = max(-d6, 0.0);
    let convexDome = (in.v_c2.y < 0.0);
    let rawBevel = abs(in.v_c2.y);
    let rawAmount = max(in.v_pad.y, 0.0);
    let colChroma = max(max(col.r, col.g), col.b) - min(min(col.r, col.g), col.b);
    let solidFade = 1.0 - smoothstep(0.88, 0.99, col.a);
    let lensScale = min(1.0, halfMinor / max(rawBevel, 0.001));
    let clearBevel = min(rawBevel * lensScale, halfMinor * 0.72);
    let clearAmount = min(rawAmount * lensScale, halfMinor * 0.58);
    let regBevel = min(rawBevel * 0.90, 0.58 * halfMinor);
    let regAmount = min(rawAmount * 0.96, 0.88 * halfMinor);
    let bevel = mix(clearBevel, regBevel, regMix);
    let amount = mix(clearAmount, regAmount, regMix);
    var surfaceNormal = vec2<f32>(0.0, 0.0);
    var shortening: f32 = 0.0;
    var disp = vec2<f32>(0.0, 0.0);
    let need_grad = (inward < max(bevel, 23.0)) || (ext_cov > 0.0) || is_drop;
    if (need_grad) {
      if (analytic_grad) {
        surfaceNormal = a_normal;
        shortening = 1.0;
      } else {
        let e = 0.5;
        var grad: vec2<f32>;
        if (has_single_liquid || !has_merged_liquid || k <= 0.0) {
          if (has_bubble) {
            grad = vec2<f32>(
              sd_bubble_shape(p + vec2<f32>(e, 0.0), in.v_rect, s_rr, in.v_pad.w) - sd_bubble_shape(p - vec2<f32>(e, 0.0), in.v_rect, s_rr, in.v_pad.w),
              sd_bubble_shape(p + vec2<f32>(0.0, e), in.v_rect, s_rr, in.v_pad.w) - sd_bubble_shape(p - vec2<f32>(0.0, e), in.v_rect, s_rr, in.v_pad.w)
            ) / (2.0 * e);
          } else {
            grad = vec2<f32>(
              sd_rr(p + vec2<f32>(e, 0.0), in.v_rect, s_rr) - sd_rr(p - vec2<f32>(e, 0.0), in.v_rect, s_rr),
              sd_rr(p + vec2<f32>(0.0, e), in.v_rect, s_rr) - sd_rr(p - vec2<f32>(0.0, e), in.v_rect, s_rr)
            ) / (2.0 * e);
          }
        } else {
          grad = vec2<f32>(
            sd_group(p + vec2<f32>(e, 0.0), k) - sd_group(p - vec2<f32>(e, 0.0), k),
            sd_group(p + vec2<f32>(0.0, e), k) - sd_group(p - vec2<f32>(0.0, e), k)
          ) / (2.0 * e);
        }
        let gradLen = length(grad);
        surfaceNormal = select(vec2<f32>(0.0, 0.0), grad / gradLen, gradLen > 0.0001);
        shortening = sqrt(clamp(gradLen, 0.0, 1.0));
      }
      if (!convexDome && inward < bevel && bevel > 0.001 && amount > 0.0) {
        let bevelX = 1.0 - clamp(inward / bevel, 0.0, 1.0);
        let clearVeilR = smoothstep(0.005, 0.102, col.a) * (1.0 - smoothstep(0.001, 0.008, abs(v_p.w))) * (1.0 - regMix);
        let clearBevelX = pow(bevelX, mix(1.0, 0.78, clearVeilR));
        let clearAmt = amount * mix(1.0, 2.20, clearVeilR);
        let clearMag = clearAmt * (1.0 - sqrt(max(1.0 - clearBevelX * clearBevelX, 0.0))) * shortening;
        let regMag = amount * (1.0 - sqrt(max(1.0 - bevelX * bevelX, 0.0))) * shortening;
        let mag = mix(clearMag, regMag, regMix);
        disp = surfaceNormal * (-mag);
      }
    }
    if (convexDome && rawAmount > 0.0) {
      let domeR = max(halfMinor, 1.0);
      let sl = length(extSpineVec);
      let rFrac = clamp(sl / domeR, 0.0, 1.0);
      let domeDir = select(vec2<f32>(0.0, 0.0), extSpineVec / sl, sl > 0.0001);
      disp = domeDir * min(rawAmount, domeR * 0.70) * (0.35 * rFrac + 0.65 * rFrac * rFrac);
    }
    let dropRole = select(0, i32(floor((-v_p.w + 4.0) / 16.0)), v_p.w <= -8.0);
    let rawZoomDelta = select(select(0.0, -v_p.w, v_p.w < 0.0), (-v_p.w) - f32(dropRole) * 16.0, v_p.w <= -8.0);
    let lensZoom = clamp(1.0 + rawZoomDelta, 1.0, 3.0);
    var sampleBase = p;
    if (lensZoom > 1.0001) {
      let zoomC = select((u.gb.xy + u.gb.zw) * 0.5, in.v_rect.xy + in.v_rect.zw * 0.5, is_single_liquid || k <= 0.0);
      let zoomMask = select(1.0, smoothstep(0.22, 0.52, inward / halfMinor), dropRole == 4);
      let invZoom = mix(1.0, 1.0 / lensZoom, zoomMask);
      sampleBase = zoomC + (p - zoomC) * invZoom;
    }
    let isRoleSlid = (dropRole == 1);
    let isRoleSw = (dropRole == 2);
    let isRoleSeg = (dropRole == 3);
    let isRoleTab = (dropRole == 4);
    let isRoleLoupe = (dropRole == 5);
    let isModernDrop = is_drop && (dropRole >= 1) && (dropRole <= 5);
    var snellSLip: f32 = 0.0;
    var snellDmag: f32 = 0.0;
    var dropHairline: f32 = 0.0;
    var pressAmt: f32 = 0.0;
    var menAA: f32 = 0.0;
    var tabRimS: f32 = 0.0;
    if (is_drop) {
      pressAmt = clamp(in.v_c2.x, 0.0, 1.0);
      dropHairline = (1.0 - smoothstep(0.18, 0.62, inward)) * pressAmt;
      if (isModernDrop) {
        let sn = mb_droplet_snell(inward, rawAmount, halfMinor, dropRole, 1.52);
        snellSLip = sn.y;
        snellDmag = clamp(sn.x * shortening, -halfMinor, halfMinor);
        let dropDisp = surfaceNormal * snellDmag;
        if (isRoleSlid && snellSLip > 0.6 && pressAmt > 0.001) {
          menAA = 0.35 * smoothstep(0.6, 2.0, snellSLip) * pressAmt * droplet;
        }
        disp = mix(disp, dropDisp, droplet);
      } else {
        let bevelX = select(0.0, 1.0 - clamp(inward / bevel, 0.0, 1.0), bevel > 0.001);
        let paraxialDisp = -surfaceNormal * (bevelX * bevelX * 3.6 * pressAmt);
        var dropDisp = mix(paraxialDisp, surfaceNormal * 0.85, dropHairline);
        let dLen = length(dropDisp);
        if (dLen > halfMinor) { dropDisp = dropDisp * (halfMinor / dLen); }
        disp = mix(disp, dropDisp, droplet);
      }
    }
    var refractColor: vec3<f32>;
    if (isModernDrop) {
      let rimS = select(0.0, clamp((abs(in.v_pad.z) - 0.04) / 0.12, 0.0, 1.0) * droplet, isRoleTab);
      tabRimS = rimS;
      let rimW = select(0.0, 1.0 - smoothstep(-0.25, 0.25, d6), rimS > 0.0 && pressAmt > 0.001 && d6 < 0.25);
      if (rimW > 0.0) {
        let rimHs = halfMinor / 36.6;
        let rimD = inward / max(rimHs, 0.001);
        let rimLo = select(u.gb.xy, in.v_rect.xy, is_single_liquid || k <= 0.0);
        let rimHi = select(u.gb.zw, in.v_rect.xy + in.v_rect.zw, is_single_liquid || k <= 0.0);
        let rimOut = p - (rimLo + rimHi) * 0.5;
        let rimOutL = length(rimOut);
        let rimNv = select(surfaceNormal, normalize(mix(surfaceNormal, rimOut / rimOutL, 0.3)), rimOutL > 0.001);
        let rimT = vec2<f32>(rimNv.y, -rimNv.x);
        let uRim = clamp(rimD / 17.5, 0.0, 1.0);
        let magBell = select(0.0, 39.0 * pow(uRim, 1.30) * pow(1.0 - uRim, 1.60), uRim > 0.0 && uRim < 1.0);
        let rimDisp = rimNv * (magBell * rimHs * pressAmt);
        let rimM = clamp(0.115 * rimD - 0.08, 0.0, 1.0);
        let rimQ0 = p + rimDisp;
        let rimMid = backdrop(mix(sampleBase + disp, rimQ0, rimS));
        refractColor = rimMid;
        if (rimM < 1.0) {
          let sideScale = 0.20 + 0.80 * rimNv.y * rimNv.y;
          let wR0 = 0.085; let wG0 = 0.380; let wB0 = 0.085;
          var rimAcc = rimMid * vec3<f32>(wR0, wG0, wB0);
          var sumR = wR0; var sumG = wG0; var sumB = wB0;
          for (var rk = 1; rk <= 6; rk = rk + 1) {
            let uu = f32(rk) / 6.0;
            let wO = 0.05 + 0.36 * uu;
            let wG = max(0.0, 0.24 * (1.0 - uu / 0.72));
            let tOff = uu * 4.9 * sideScale * rimHs * pressAmt;
            let nOff = uu * 0.42 * sideScale * rimHs * pressAmt;
            let qA = p + rimDisp + rimNv * nOff + rimT * tOff;
            let qB = p + rimDisp - rimNv * nOff - rimT * tOff;
            let cA = backdrop(mix(sampleBase + disp, qA, rimS));
            let cB = backdrop(mix(sampleBase + disp, qB, rimS));
            rimAcc = rimAcc + vec3<f32>(cA.r * wO, (cA.g + cB.g) * wG, cB.b * wO);
            sumR = sumR + wO; sumG = sumG + 2.0 * wG; sumB = sumB + wO;
          }
          rimAcc = rimAcc / vec3<f32>(sumR, sumG, sumB);
          refractColor = mix(rimAcc, rimMid, rimM);
        }
        if (rimW < 1.0) { refractColor = mix(backdrop(sampleBase + disp), refractColor, rimW); }
      } else if (abs(in.v_pad.z) > 0.001 && snellSLip > select(0.15, 0.05, isRoleLoupe) && pressAmt > 0.001) {
        let iorR = select(1.47, 1.38, isRoleLoupe);
        let iorB = select(1.58, 1.70, isRoleLoupe);
        let dispR = mb_droplet_snell(inward, rawAmount, halfMinor, dropRole, iorR).x * shortening;
        let dispB = mb_droplet_snell(inward, rawAmount, halfMinor, dropRole, iorB).x * shortening;
        let caW = select(smoothstep(0.15, 1.20, snellSLip), smoothstep(0.05, 0.40, snellSLip), isRoleLoupe) * clamp(abs(in.v_pad.z) / 0.04, 0.0, 1.0) * droplet;
        let dR = clamp(mix(snellDmag, dispR, caW), -halfMinor, halfMinor);
        let dB = clamp(mix(snellDmag, dispB, caW), -halfMinor, halfMinor);
        let dispR2 = mix(disp, surfaceNormal * dR, droplet);
        let dispB2 = mix(disp, surfaceNormal * dB, droplet);
        refractColor = vec3<f32>(backdrop(sampleBase + dispR2).r, backdrop(sampleBase + disp).g, backdrop(sampleBase + dispB2).b);
      } else {
        refractColor = backdrop(sampleBase + disp);
      }
    } else if (inward >= bevel || abs(in.v_pad.z) * (1.0 - regMix) * amount * u.scale <= 0.25) {
      refractColor = backdrop(sampleBase + disp);
    } else {
      let ds = in.v_pad.z * 0.5 * (1.0 - regMix);
      refractColor = vec3<f32>(backdrop(sampleBase + disp * (1.0 + ds)).r, backdrop(sampleBase + disp).g, backdrop(sampleBase + disp * (1.0 - ds)).b);
    }
    if (menAA > 0.01) {
      let aaOff = select(0.35, 0.25, isModernDrop);
      let nOff = surfaceNormal * aaOff;
      let tOff = vec2<f32>(-surfaceNormal.y, surfaceNormal.x) * aaOff;
      let mc = sampleBase + disp;
      let menAvg = (backdrop(mc + nOff + tOff) + backdrop(mc + nOff - tOff) + backdrop(mc - nOff + tOff) + backdrop(mc - nOff - tOff)) * 0.25;
      refractColor = mix(refractColor, menAvg, menAA);
    }
    let bgA = select(1.0, clamp(backdrop4(sampleBase + disp).a, 0.0, 1.0), u.opt_f.x > 0.5);
    var emission = vec3<f32>(0.0);
    var transmittance: f32 = 1.0;
    var lift: f32 = 0.0;
    var chromaGain: f32 = 1.0;
    var contourStr: f32 = 0.0;
    var contourDirAmt: f32 = 0.77;
    var bevelShadowStr: f32 = 0.0;
    var glintLum: f32 = 1.35;
    var glintFaceGain: f32 = 0.25;
    var glintVib: f32 = 1.5;
    var fogT: f32 = 0.0;
    var darkAdGlareW: f32 = 0.0;
    var darkMixSaved: f32 = 0.0;
    var brightTSaved: f32 = 0.0;
    var regExtra: f32 = 0.0;
    if (is_clear) {
      emission = vec3<f32>(1.0, 1.0, 1.0) * (0.1255 * clearVeil);
      transmittance = mix(1.0, 0.95, clearVeil);
      lift = 0.0;
      chromaGain = mix(1.08, 1.06, clearVeil);
      contourStr = 0.0;
      contourDirAmt = mix(0.32, 0.77, clearVeil);
      bevelShadowStr = 0.0;
      glintLum = mix(1.85, 1.35, clearVeil);
      glintFaceGain = mix(0.14, 0.25, clearVeil);
      glintVib = mix(2.4, 1.5, clearVeil);
    } else if (is_adaptive) {
      let is_inverting = (v_p.z < 0.0);
      var val = in.v_pad.x;
      let ad_slotted = (v_p.y > 6.1);
      if (u.opt_f.x > 0.5) { val = val * bgA; }
      let baseDens = mix(0.404, col.a, smoothstep(0.405, 0.46, col.a));
      if (is_dark) {
        let extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);
        let denseT = val * solidFade;
        fogT = denseT * 0.65;
        brightTSaved = 0.0;
        regExtra = extra;
        let darkPow = pow(extra, 1.00);
        let darkCPow = pow(extra, 1.05);
        let darkBump = 3.5 * smoothstep(0.0, 0.16, extra) * (1.0 - smoothstep(0.22, 0.38, extra));
        let darkEm = mix(vec3<f32>((34.0 + darkBump) / 255.0), col.rgb, pow(extra, 1.5));
        let darkTrans = mix(0.59, 0.0, darkPow);
        let darkLift = mix(0.55, 0.0, extra);
        let darkChroma = mix(1.05, 0.0, darkCPow);
        emission = darkEm;
        transmittance = mix(darkTrans, min(darkTrans, 0.24), denseT);
        lift = mix(darkLift, 0.10, denseT);
        chromaGain = mix(darkChroma, 0.55, denseT);
        darkAdGlareW = (1.0 - extra);
        contourStr = 0.88; contourDirAmt = 1.0; bevelShadowStr = 0.036;
        glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;
      } else if (is_inverting && ad_slotted) {
        let darkMix = val * solidFade;
        fogT = 0.0;
        darkMixSaved = darkMix;
        let extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);
        let lightPow = pow(extra, 1.35);
        let lightBaseDens = mix(0.525, 1.0, lightPow);
        let darkExtra = extra;
        regExtra = mix(extra, darkExtra, darkMix);
        let darkPow = pow(darkExtra, 1.00);
        let darkCPow = pow(darkExtra, 1.05);
        let darkBump = 3.5 * smoothstep(0.0, 0.16, darkExtra) * (1.0 - smoothstep(0.22, 0.38, darkExtra));
        let lightEm = mix(vec3<f32>(253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0), col.rgb, extra) * lightBaseDens;
        let darkEm = mix(vec3<f32>((34.0 + darkBump) / 255.0), vec3<f32>(32.0 / 255.0), pow(darkExtra, 1.5));
        let lightLift = mix(0.04, 0.14, smoothstep(0.0, 0.16, extra)) * (1.0 - smoothstep(0.40, 0.95, extra));
        emission = mix(lightEm, darkEm, darkMix);
        transmittance = mix(1.0 - lightBaseDens, mix(0.59, 0.0, darkPow), darkMix);
        lift = mix(lightLift, mix(0.55, 0.0, darkExtra), darkMix);
        chromaGain = mix(mix(1.00, 0.0, lightPow), mix(1.05, 0.0, darkCPow), darkMix);
        contourStr = mix(0.43, 0.88, darkMix);
        contourDirAmt = mix(0.77, 1.0, darkMix);
        bevelShadowStr = 0.036;
        glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;
      } else {
        let denseT = val * solidFade;
        fogT = denseT * 0.60;
        darkMixSaved = 0.0;
        let extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);
        regExtra = extra;
        let lightPow = pow(extra, 1.35);
        let lightBaseDens = mix(0.525, 1.0, lightPow);
        let lightDens = mix(lightBaseDens, max(lightBaseDens, 0.74), denseT);
        let lightLift = mix(0.04, 0.14, smoothstep(0.0, 0.16, extra)) * (1.0 - smoothstep(0.40, 0.95, extra));
        emission = mix(vec3<f32>(253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0), col.rgb, extra) * lightDens;
        transmittance = 1.0 - lightDens;
        lift = lightLift * (1.0 - 0.5 * denseT);
        chromaGain = mix(mix(1.00, 0.0, lightPow), 0.55, denseT);
        contourStr = 0.43; contourDirAmt = 0.77; bevelShadowStr = 0.036;
        glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;
      }
    } else if (is_dark) {
      let darkDens = mix(0.404, col.a, smoothstep(0.405, 0.46, col.a));
      let extra = clamp((darkDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);
      regExtra = extra;
      let darkPow = pow(extra, 1.00);
      let darkCPow = pow(extra, 1.05);
      let darkBump = 3.5 * smoothstep(0.0, 0.16, extra) * (1.0 - smoothstep(0.22, 0.38, extra));
      emission = mix(vec3<f32>((34.0 + darkBump) / 255.0), col.rgb, pow(extra, 1.5));
      transmittance = mix(0.59, 0.0, darkPow);
      lift = mix(0.55, 0.0, extra);
      chromaGain = mix(1.05, 0.0, darkCPow);
      contourStr = 0.88; contourDirAmt = 1.0; bevelShadowStr = 0.036;
      glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;
    } else {
      let baseDens = mix(0.404, col.a, smoothstep(0.405, 0.46, col.a));
      let extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);
      regExtra = extra;
      let lightPow = pow(extra, 1.35);
      let lightDens = mix(0.525, 1.0, lightPow);
      emission = mix(vec3<f32>(253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0), col.rgb, extra) * lightDens;
      transmittance = 1.0 - lightDens;
      lift = mix(0.04, 0.14, smoothstep(0.0, 0.16, extra)) * (1.0 - smoothstep(0.40, 0.95, extra));
      chromaGain = mix(1.00, 0.0, lightPow);
      contourStr = 0.43; contourDirAmt = 0.77; bevelShadowStr = 0.036;
      glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;
    }
    if (regMix > 0.001 && fogT > 0.001) {
      let fc = sampleBase + disp;
      let rD = mix(3.2, 4.2, fogT);
      let s1 = backdrop(fc + vec2<f32>( rD,  rD));
      let s2 = backdrop(fc + vec2<f32>(-rD,  rD));
      let s3 = backdrop(fc + vec2<f32>( rD, -rD));
      let s4 = backdrop(fc + vec2<f32>(-rD, -rD));
      let lowC = (refractColor * 2.0 + s1 + s2 + s3 + s4) * (1.0 / 6.0);
      let interior = select(1.0, smoothstep(0.30 * bevel, 0.85 * bevel, inward), bevel > 0.001);
      let dampW = interior * (fogT * 0.72) * regMix;
      refractColor = mix(refractColor, lowC, dampW);
    }
    if (regMix > 0.0 && regMix < 1.0) {
      emission = mix(vec3<f32>(0.1255, 0.1255, 0.1255), emission, regMix);
      transmittance = mix(0.95, transmittance, regMix);
      lift = mix(0.0, lift, regMix);
      chromaGain = mix(1.06, chromaGain, regMix);
      contourStr = mix(0.0, contourStr, regMix);
      contourDirAmt = mix(0.77, contourDirAmt, regMix);
      bevelShadowStr = mix(0.0, bevelShadowStr, regMix);
      glintLum = mix(1.35, glintLum, regMix);
      glintFaceGain = mix(0.25, glintFaceGain, regMix);
      glintVib = mix(1.5, glintVib, regMix);
    }
    let rawRefractColor = refractColor;
    var extRimEnv = refractColor;
    var extRimValid: f32 = 0.0;
    var extBlurT: f32 = 0.0;
    let extDensFade = 1.0 - smoothstep(0.35, 0.85, regExtra);
    let extRadLen = length(extSpineVec);
    let extRadDir = select(vec2<f32>(0.0, 1.0), extSpineVec / extRadLen, extRadLen > 0.001);
    if (regMix > 0.001 && solidFade > 0.001 && extDensFade > 0.001 && colChroma < 0.16 && inward < 76.0) {
      let extBlur = max(v_p.w, 0.0);
      let extRefrSigned = min(in.v_pad.y, in.v_pad.y * (1.0 + abs(in.v_pad.z)));
      let extRefrGate = smoothstep(-1.0, 0.0, in.v_pad.y);
      let extMaxReach = max(3.0 * extBlur + extRefrSigned - 2.0, 0.0) * extRefrGate;
      if (extMaxReach > 1.0) {
        extBlurT = smoothstep(2.0, 10.0, extBlur);
        let extBaseValid = smoothstep(1.0, 4.0, extMaxReach) * extDensFade * extRefrGate;
        let extTintGate = 1.0 - smoothstep(0.08, 0.16, colChroma);
        let diffTail = exp(-max(inward - 2.0, 0.0) / 30.0) * (1.0 - smoothstep(52.0, 76.0, inward));
        let radCenterGate = smoothstep(0.18, 0.55, extRadLen / max(halfMinor, 1.0));
        let wideGate = smoothstep(4.0, 10.0, extBlur) * smoothstep(24.0, 48.0, halfMinor) * diffTail * radCenterGate;
        if (wideGate > 0.001) {
          let rDir = extRadDir;
          let tDir = vec2<f32>(-rDir.y, rDir.x);
          let dOutNear = inward + min(mix(10.0, 22.0, extBlurT), extMaxReach * 0.60);
          let dOutFar  = inward + min(mix(18.0, 40.0, extBlurT), extMaxReach * 0.88);
          let spread   = min(14.0 + 0.36 * inward, extMaxReach * 0.45);
          let dBack    = min(mix(10.0, 22.0, extBlurT), extMaxReach * 0.45);
          let wNear = backdrop(p + rDir * dOutNear);
          let wFarL = backdrop(p + rDir * dOutFar - tDir * spread);
          let wFarR = backdrop(p + rDir * dOutFar + tDir * spread);
          let wBack = backdrop(p - rDir * dBack);
          let wideAmb = wNear * 0.24 + (wFarL + wFarR) * 0.32 + wBack * 0.12;
          let ambDelta = smoothstep(0.008, 0.052, length(wideAmb - refractColor));
          let ambY = luma(wideAmb);
          let ambCh = wideAmb - vec3<f32>(ambY);
          let ambChLen = length(ambCh);
          let refY = luma(refractColor);
          let refChLen = length(refractColor - vec3<f32>(refY));
          let neutralRefGate = 1.0 - smoothstep(0.06, 0.16, refChLen);
          let regDarkAmb = select(darkMixSaved, 1.0 - brightTSaved, is_dark);
          let lightHeadroom = min(refY + 0.036 * diffTail * smoothstep(0.01, 0.08, ambChLen) * neutralRefGate, mix(0.995, 0.945, smoothstep(0.015, 0.08, ambChLen)));
          let lightAmbY = clamp(lightHeadroom, 0.0, 0.995);
          let lightAmbD = ambCh * mix(1.00, 1.48, diffTail * neutralRefGate);
          var sLA: f32 = 1.0;
          if (lightAmbD.r > 0.0001) { sLA = min(sLA, (1.0 - lightAmbY) / lightAmbD.r); } else if (lightAmbD.r < -0.0001) { sLA = min(sLA, lightAmbY / (-lightAmbD.r)); }
          if (lightAmbD.g > 0.0001) { sLA = min(sLA, (1.0 - lightAmbY) / lightAmbD.g); } else if (lightAmbD.g < -0.0001) { sLA = min(sLA, lightAmbY / (-lightAmbD.g)); }
          if (lightAmbD.b > 0.0001) { sLA = min(sLA, (1.0 - lightAmbY) / lightAmbD.b); } else if (lightAmbD.b < -0.0001) { sLA = min(sLA, lightAmbY / (-lightAmbD.b)); }
          let lightAmbTarget = clamp(vec3<f32>(lightAmbY) + lightAmbD * clamp(sLA, 0.0, 1.0), vec3<f32>(0.0), vec3<f32>(1.0));
          let darkAmbY = clamp(mix(refY, ambY, 0.65) + 0.024 * diffTail * smoothstep(0.01, 0.08, ambChLen), 0.0, 0.995);
          let darkAmbD = ambCh * mix(0.90, 1.12, diffTail);
          var sDA: f32 = 1.0;
          if (darkAmbD.r > 0.0001) { sDA = min(sDA, (1.0 - darkAmbY) / darkAmbD.r); } else if (darkAmbD.r < -0.0001) { sDA = min(sDA, darkAmbY / (-darkAmbD.r)); }
          if (darkAmbD.g > 0.0001) { sDA = min(sDA, (1.0 - darkAmbY) / darkAmbD.g); } else if (darkAmbD.g < -0.0001) { sDA = min(sDA, darkAmbY / (-darkAmbD.g)); }
          if (darkAmbD.b > 0.0001) { sDA = min(sDA, (1.0 - darkAmbY) / darkAmbD.b); } else if (darkAmbD.b < -0.0001) { sDA = min(sDA, darkAmbY / (-darkAmbD.b)); }
          let darkAmbTarget = clamp(vec3<f32>(darkAmbY) + darkAmbD * clamp(sDA, 0.0, 1.0), vec3<f32>(0.0), vec3<f32>(1.0));
          let ambTarget = mix(lightAmbTarget, darkAmbTarget, regDarkAmb);
          let ambStr = mix(0.48, 0.30, regDarkAmb) * neutralRefGate;
          let ambW = ambStr * wideGate * extBaseValid * extTintGate * solidFade * regMix * ambDelta * bgA;
          refractColor = mix(refractColor, ambTarget, ambW);
        }
        if (need_grad && inward < 1.3) {
          let rimDirRaw = mix(surfaceNormal, extRadDir, 0.36 * extBlurT);
          let rimDirLen = length(rimDirRaw);
          let rimDir = select(surfaceNormal, rimDirRaw / rimDirLen, rimDirLen > 0.001);
          let pEdge = p + surfaceNormal * inward;
          let dRimNear = min(mix(6.5, 18.0, extBlurT), extMaxReach);
          let dRimFar  = min(mix(10.0, 38.0, extBlurT), extMaxReach);
          let rNear = backdrop(pEdge + rimDir * dRimNear);
          let rFar  = backdrop(pEdge + rimDir * dRimFar);
          extRimEnv = mix(rNear, rFar, mix(0.42, 0.72, extBlurT));
          extRimValid = extBaseValid * shortening * bgA;
        }
      }
    }
    let tintDarkEnv = (1.0 - smoothstep(0.18, 0.55, luma(refractColor))) * bgA;
    let regDarkContour = tintDarkEnv * max(select(darkMixSaved, 1.0, is_dark), smoothstep(0.08, 0.16, colChroma));
    let regExtContour = mix(0.34, 0.85, regDarkContour) * solidFade;
    contourStr = mix(contourStr, regExtContour, regMix);
    let Y = luma(refractColor);
    let regDarkOpt = select(darkMixSaved, 1.0, is_dark);
    let transLum = clamp(Y * (1.0 + lift * (1.0 - Y)), 0.0, 1.0);
    let Lt = clamp(transLum * transmittance, 0.0, 1.0);
    var baseLum = Lt;
    var kneeScale: f32 = 1.0;
    var darkKneeW: f32 = 0.0;
    let overlayKnee = smoothstep(0.09, 0.16, regExtra) * regMix * select(1.0, 0.0, is_adaptive);
    darkKneeW = overlayKnee * regDarkOpt;
    if (overlayKnee > 0.0) {
      let lightKneeW = overlayKnee * (1.0 - regDarkOpt) * bgA;
      let kt = transLum * 2.0;
      let kt2 = kt * kt;
      let kDenom = 1.0 + kt2 * kt2;
      let kInv = pow(kDenom, -0.25);
      let Lc = Lt * kInv;
      let D = max(transmittance - Lt, 0.0);
      let dt = D / 0.205;
      let dt2 = dt * dt;
      let dInv = pow(1.0 + dt2 * dt2, -0.25);
      let Dc = D * dInv;
      baseLum = Lt + (Lc - Lt) * darkKneeW + (max(transmittance - Dc, 0.0) - Lt) * lightKneeW;
      let darkKS = pow(kDenom, -0.075);
      kneeScale = 1.0 + (darkKS - 1.0) * darkKneeW + (dInv - 1.0) * lightKneeW;
    }
    var chromaVec = (refractColor - vec3<f32>(Y)) * (chromaGain * abs(v_p.z) * kneeScale);
    if (darkAdGlareW > 0.001) {
      if (baseLum > 0.18) {
        let over = baseLum - 0.18;
        let capped = 0.18 + 0.115 * (over / (over + 0.115));
        let newLum = mix(baseLum, capped, darkAdGlareW);
        chromaVec = chromaVec * (newLum / max(baseLum, 0.0001));
        baseLum = newLum;
      }
      let testRaw = emission + vec3<f32>(baseLum) + chromaVec;
      let peak = max(testRaw.r, max(testRaw.g, testRaw.b));
      if (peak > 0.44) {
        let lum0 = luma(emission) + baseLum;
        let s = clamp((0.44 - lum0) / max(peak - lum0, 0.0001), 0.0, 1.0);
        chromaVec = chromaVec * mix(1.0, s, darkAdGlareW);
      }
    }
    let transmittedColor = vec3<f32>(baseLum) + chromaVec;
    let rawBase = emission + transmittedColor;
    let maxC = max(rawBase.r, max(rawBase.g, rawBase.b));
    var legacyBase = rawBase;
    if (maxC > 1.0) {
      let lumL = clamp(luma(emission) + baseLum, 0.0, 0.999);
      let sL = clamp((1.0 - lumL) / max(maxC - lumL, 0.0001), 0.0, 1.0);
      legacyBase = vec3<f32>(lumL) + (rawBase - vec3<f32>(lumL)) * sL;
    }
    legacyBase = clamp(legacyBase, vec3<f32>(0.0), vec3<f32>(1.0));
    let clearClampW = smoothstep(0.005, 0.102, col.a);
    var baseColor = mix(legacyBase, clamp(rawBase, vec3<f32>(0.0), vec3<f32>(1.0)), clearClampW);
    if (regMix > 0.001 && (maxC > 1.0 || min(rawBase.r, min(rawBase.g, rawBase.b)) < 0.0)) {
      let lumR = clamp(luma(emission) + baseLum, 0.001, 0.999);
      let dC = rawBase - vec3<f32>(lumR);
      var s: f32 = 1.0;
      if (dC.r > 0.0001) { s = min(s, (1.0 - lumR) / dC.r); } else if (dC.r < -0.0001) { s = min(s, lumR / (-dC.r)); }
      if (dC.g > 0.0001) { s = min(s, (1.0 - lumR) / dC.g); } else if (dC.g < -0.0001) { s = min(s, lumR / (-dC.g)); }
      if (dC.b > 0.0001) { s = min(s, (1.0 - lumR) / dC.b); } else if (dC.b < -0.0001) { s = min(s, lumR / (-dC.b)); }
      let regProjected = clamp(vec3<f32>(lumR) + dC * clamp(s, 0.0, 1.0), vec3<f32>(0.0), vec3<f32>(1.0));
      let projMix = mix(0.25, mix(0.08, 0.35, regDarkOpt), smoothstep(0.08, 0.16, regExtra));
      let regMapped = mix(clamp(rawBase, vec3<f32>(0.0), vec3<f32>(1.0)), regProjected, projMix);
      baseColor = mix(baseColor, regMapped, regMix);
    }
    let holeTrans = select(transmittance, min(transmittance, mix(0.295, 0.247, darkKneeW)), is_dark);
    var ga = select(1.0, 1.0 - (1.0 - bgA) * clamp(holeTrans, 0.0, 1.0), u.opt_f.x > 0.5);
    let isTailBubble = has_bubble && (in.v_pad.w < -0.5);
    let prominentT = smoothstep(0.81, 0.85, col.a);
    if (colChroma > 0.08 && col.a > 0.001) {
      let tintW = select(mix(0.46, 0.98, smoothstep(0.40, 0.58, col.a)), col.a * 1.15, col.a <= 0.40);
      let prominentBase = mix(baseColor, col.rgb, tintW);
      let prominentGa = mix(ga, 1.0, tintW);
      if (isTailBubble && prominentT < 0.999) {
        let tClear = 1.0 - smoothstep(0.54, 0.60, col.a);
        let refChroma = refractColor - vec3<f32>(Y);
        let clearGlass = clamp(col.rgb * (0.635 + 0.375 * clamp(Y, 0.0, 1.0)) + refChroma * 0.24, vec3<f32>(0.0), vec3<f32>(1.0));
        let regTintW = select(mix(0.67, 0.99, clamp((col.a - 0.65) / 0.15, 0.0, 1.0)), clamp(col.a * (0.67 / 0.65), 0.0, 0.67), col.a <= 0.65);
        let darkFrost = vec3<f32>(34.0 / 255.0) + refractColor * 0.59;
        let lightFrost = vec3<f32>(253.0 / 255.0) * 0.525 + refractColor * 0.475;
        let frostedBase = mix(darkFrost, lightFrost, smoothstep(0.20, 0.65, Y));
        let regGlass = clamp(mix(frostedBase, col.rgb, regTintW) + refChroma * mix(0.14, 0.06, clamp((col.a - 0.65) / 0.15, 0.0, 1.0)), vec3<f32>(0.0), vec3<f32>(1.0));
        let glassColor = mix(regGlass, clearGlass, tClear);
        let glassGa = mix(ga, 1.0, clamp(mix(regTintW, col.a * 1.40, tClear), 0.0, 1.0));
        baseColor = mix(glassColor, prominentBase, prominentT);
        ga = mix(glassGa, prominentGa, prominentT);
      } else {
        baseColor = prominentBase;
        ga = prominentGa;
      }
    }
    var spot: f32 = 0.0;
    if (spot_raw > 0.5) {
      let q = spot_raw - 1.0;
      let qx = floor(q * 0.000244140625);
      let qy = q - qx * 4096.0;
      let gp = in.v_rect.xy + vec2<f32>(qx * 0.5 - 256.0, qy * 0.5 - 256.0);
      let gr = max(min(in.v_rect.z, in.v_rect.w) * 1.5, 64.0);
      spot = 1.0 - smoothstep(gr * 0.1, gr, length(p - gp));
      let spotGain = select(0.08, 0.16, isTailBubble && colChroma > 0.08 && prominentT < 0.999);
      baseColor = clamp(baseColor + vec3<f32>(spotGain * spot), vec3<f32>(0.0), vec3<f32>(1.0));
    }
    var rn = vec2<f32>(0.0, 0.0);
    var tangency: f32 = 0.0;
    if (need_grad) {
      let la = u.glight;
      rn = vec2<f32>(surfaceNormal.x * la.x + surfaceNormal.y * la.y, -surfaceNormal.x * la.y + surfaceNormal.y * la.x);
      tangency = abs(rn.x);
    }
    var result = baseColor;
    if (bevelShadowStr >= 0.001 && inward < 23.0) {
      let lightFacing = -rn.y;
      let shadowShift = 6.0 * lightFacing;
      let penumbra = 2.0 * shadowShift;
      let bevelLeading = select(1.0, smoothstep(0.0, penumbra, inward), penumbra > 0.001);
      let bevelFalloff = 1.0 - smoothstep(0.0, 16.0, inward - shadowShift);
      let wrappedFacing = smoothstep(0.0, 1.0, lightFacing * 0.5 + 0.5);
      let bevelDir = mix(1.0, wrappedFacing, 0.5);
      let bevelShadow = clamp(bevelLeading * bevelFalloff * bevelDir * bevelShadowStr, 0.0, 1.0);
      result = max(result - transmittedColor * bevelShadow, vec3<f32>(0.0));
    }
    let clearVeilC = smoothstep(0.005, 0.102, col.a);
    if (in.v_c2.x > 0.01 && inward < 6.0 && regMix < 0.999) {
      let glintProfile = mix(
        clamp(1.0 - inward / 1.2, 0.0, 1.0) + 0.21 * clamp(1.0 - inward / 4.8, 0.0, 1.0),
        clamp(1.0 - inward / 1.35, 0.0, 1.0) + 0.24 * clamp(1.0 - inward / 5.5, 0.0, 1.0),
        clearVeilC
      );
      let dirLobe = pow(max(1.0 - tangency, 0.0), mix(0.85, 1.35, clearVeilC));
      let lobe = mix(mix(0.30, 0.08, clearVeilC), 1.0, dirLobe);
      let tabRimAmt = droplet * select(0.0, clamp((abs(in.v_pad.z) - 0.04) / 0.12, 0.0, 1.0), isRoleTab);
      let glintGain = max(0.58 * clearVeilC, 0.44 * tabRimAmt);
      let glint = clamp(in.v_c2.x * glintGain * lobe * glintProfile + spot * 0.08 * glintProfile, 0.0, 1.0) * (1.0 - regMix);
      let resLum = luma(result);
      let glintTarget = vec3<f32>(glintLum) + result * glintFaceGain + (result - vec3<f32>(resLum)) * glintVib;
      result = clamp(mix(result, glintTarget, glint), vec3<f32>(0.0), vec3<f32>(1.0));
      ga = mix(ga, 1.0, glint);
    }
    let clrWallW = clearVeilC * (1.0 - regMix);
    if (clrWallW > 0.001 && inward < 4.0) {
      let clrAcross = pow(max(1.0 - rn.y * rn.y, 0.0), 1.8);
      let clrInvS = 1.0 / max(u.scale, 1.0);
      let clrW0 = mix(max(0.20, 0.50 * clrInvS), max(0.28, 0.75 * clrInvS), clrAcross);
      let clrL  = mix(0.06, 0.12, clrAcross);
      let clrCov = mb_bevel_cov(sd_px, u.scale, clrW0, clrL);
      let clrHair = clamp(clrCov / max(materialAlpha, 0.001), 0.0, 1.0) * clrAcross * clrWallW;
      if (clrHair > 0.001) {
        let clrEnv = backdrop(p + surfaceNormal * 1.2);
        let clrBrightGate = smoothstep(0.55, 0.90, luma(clrEnv)) * 0.55;
        let clrWall = pow(max(clrEnv, vec3<f32>(1e-6)), vec3<f32>(1.75)) * 0.695;
        result = mix(result, clrWall, clrHair * clrBrightGate);
      }
    }
    if (regMix > 0.001) {
      let regDark = select(darkMixSaved, 1.0, is_dark);
      let regDarkRim = regDark * tintDarkEnv;
      let tintChroma = smoothstep(0.08, 0.16, colChroma);
      if (in.v_c2.x > 0.01 && inward < 12.0 && solidFade > 0.001) {
        let along = -rn.y;
        let lit = max(along, 0.0);
        let opp = max(-along, 0.0);
        let lit2 = lit * lit;
        let opp2 = opp * opp;
        let diagPos = max(rn.x * rn.y, 0.0) * 2.0;
        let diagNeg = max(-rn.x * rn.y, 0.0) * 2.0;
        let regLobe = 1.0 * (lit2 * lit2) + mix(0.96, 0.94, regDark) * (opp2 * opp2) + mix(0.22, 0.30, regDark) * (diagPos * diagPos) + mix(0.18, 0.24, regDark) * (diagNeg * diagNeg) + 0.06 * regDark;
        let regCore = exp(-max(0.0, inward - 0.15) / 0.55);
        let regTailLight = exp(-inward / 2.2);
        let regTailDark  = exp(-inward / 3.8);
        let regTail = mix(regTailLight, regTailDark, regDark);
        let resY = luma(result);
        let regEaseLight = 1.0 / max(1.0 - 0.75 * resY, 0.25);
        let regEase = mix(regEaseLight, pow(max(1.0 - resY, 0.0), 0.25), regDarkRim);
        let regRimGain = 1.0 * clamp(in.v_c2.x / 0.6, 0.0, 1.5);
        let regCoreW = mix(0.21, 0.24, regDark) * (1.0 - tintChroma);
        let regTailW = mix(0.030, 0.055, regDark) * (1.0 - tintChroma);
        var lipY = resY;
        if (inward < 3.0 && regDarkRim < 0.999 && tintChroma < 0.999) {
          let tang = vec2<f32>(-surfaceNormal.y, surfaceNormal.x) * 3.0;
          let lt1 = backdrop(sampleBase + disp + tang);
          let lt2 = backdrop(sampleBase + disp - tang);
          let avgBgY = (Y + luma(lt1) + luma(lt2)) * (1.0 / 3.0);
          lipY = clamp(luma(emission) + clamp(avgBgY * (1.0 + lift * (1.0 - avgBgY)) * transmittance, 0.0, 1.0), 0.0, 1.0);
        }
        let brightLip = smoothstep(0.77, 0.92, lipY) * (1.0 - regDarkRim) * (1.0 - tintChroma);
        let lipProfile = exp(-max(0.0, inward - 0.70) / 0.55);
        let tailShort = select(1.0, shortening, in.v_pad.w < -0.5);
        let regRim = (regRimGain * regLobe * (regEase * (regCoreW * regCore + regTailW * regTail) + 0.72 * brightLip * lipProfile) + spot * 0.10 * regCore) * solidFade * regMix * tailShort;
        let regDarkEff = select(darkMixSaved, 1.0 - brightTSaved, is_dark);
        let extRimCoreMask = 1.0 - smoothstep(0.55, 0.95, inward);
        let rimSrc = mix(refractColor, extRimEnv, extRimValid * extRimCoreMask * (1.0 - tintChroma));
        let rimSrcY = luma(rimSrc);
        let rimSrcChroma = rimSrc - vec3<f32>(rimSrcY);
        let rimPeak = max(0.0, max(rimSrcChroma.r, max(rimSrcChroma.g, rimSrcChroma.b)));
        let extRimW = extRimValid * extRimCoreMask * (1.0 - tintChroma);
        let rimTarget = clamp(vec3<f32>(1.0 - rimPeak * 0.25 * extRimW) + rimSrcChroma * mix(1.0, mix(1.12, 1.40, regDarkEff), extRimW), vec3<f32>(0.0), vec3<f32>(1.0));
        var neutralRimRes = mix(result, rimTarget, clamp(regRim, 0.0, 1.0));
        var gaRim = mix(ga, 1.0, clamp(regRim, 0.0, 1.0));
        if (extRimValid > 0.001 && inward < 1.2 && tintChroma < 0.999) {
          let extRimGate = smoothstep(0.0, 0.6, in.v_c2.x);
          let extDiff = smoothstep(0.02, 0.18, length(extRimEnv - rawRefractColor));
          let extLip = exp(-inward / 0.28) * (1.0 - smoothstep(0.65, 1.05, inward));
          let extDir = mix(0.62, 1.0, min(abs(rn.y) * 1.15, 1.0));
          let extY = luma(extRimEnv);
          let extCh = extRimEnv - vec3<f32>(extY);
          let lightLum = clamp(mix(0.985, extY, mix(0.24, 0.14, extBlurT)), 0.84, 0.985);
          let lightD = extCh * mix(0.95, 0.55, extBlurT);
          var sL: f32 = 1.0;
          if (lightD.r > 0.0001) { sL = min(sL, (1.0 - lightLum) / lightD.r); } else if (lightD.r < -0.0001) { sL = min(sL, lightLum / (-lightD.r)); }
          if (lightD.g > 0.0001) { sL = min(sL, (1.0 - lightLum) / lightD.g); } else if (lightD.g < -0.0001) { sL = min(sL, lightLum / (-lightD.g)); }
          if (lightD.b > 0.0001) { sL = min(sL, (1.0 - lightLum) / lightD.b); } else if (lightD.b < -0.0001) { sL = min(sL, lightLum / (-lightD.b)); }
          let extReflLight = clamp(vec3<f32>(lightLum) + lightD * clamp(sL, 0.0, 1.0), vec3<f32>(0.0), vec3<f32>(1.0));
          let darkLum = clamp(extY * 1.28 + 0.16, 0.0, 0.90);
          let darkD = extCh * mix(2.15, 2.75, extBlurT);
          var sD: f32 = 1.0;
          if (darkD.r > 0.0001) { sD = min(sD, (1.0 - darkLum) / darkD.r); } else if (darkD.r < -0.0001) { sD = min(sD, darkLum / (-darkD.r)); }
          if (darkD.g > 0.0001) { sD = min(sD, (1.0 - darkLum) / darkD.g); } else if (darkD.g < -0.0001) { sD = min(sD, darkLum / (-darkD.g)); }
          if (darkD.b > 0.0001) { sD = min(sD, (1.0 - darkLum) / darkD.b); } else if (darkD.b < -0.0001) { sD = min(sD, darkLum / (-darkD.b)); }
          let extReflDark = clamp(vec3<f32>(darkLum) + darkD * clamp(sD, 0.0, 1.0), vec3<f32>(0.0), vec3<f32>(1.0));
          let extRefl = mix(extReflLight, extReflDark, regDarkEff);
          let extMixW = clamp(mix(mix(0.65, 0.52, extBlurT), mix(0.88, 0.86, extBlurT), regDarkEff) * extRimGate * extDir * extLip * extDiff * extRimValid * solidFade * regMix * (1.0 - tintChroma), 0.0, 0.90);
          neutralRimRes = mix(neutralRimRes, extRefl, extMixW);
          gaRim = mix(gaRim, 1.0, extMixW);
        }
        if (tintChroma > 0.001) {
          let stainedT = select(0.0, 1.0 - smoothstep(0.81, 0.85, col.a), isTailBubble);
          let lightEnv = smoothstep(0.45, 0.85, Y) * stainedT;
          let tintCore = exp(-inward / 0.80);
          let tintTail = exp(-inward / 3.2);
          let lightRimMask = mix(1.0, smoothstep(0.38, 0.65, inward) * 0.40, lightEnv);
          let tintRimAmt = clamp(regRimGain * regLobe * (0.95 * tintCore + 0.12 * tintTail) * solidFade * regMix * tailShort * lightRimMask, 0.0, 1.0);
          let rLin = pow(max(result, vec3<f32>(0.0)), vec3<f32>(2.2));
          let brightTint = smoothstep(0.40, 0.70, resY);
          var tintLit = pow(clamp(rLin * (1.0 + mix(1.05, 0.65, brightTint) * tintRimAmt) + vec3<f32>(mix(0.007, 0.002, brightTint) * tintRimAmt), vec3<f32>(0.0), vec3<f32>(1.0)), vec3<f32>(1.0 / 2.2));
          if (stainedT > 0.001) {
            let tReg = smoothstep(0.54, 0.62, col.a);
            let outerDarkW = (1.0 - smoothstep(0.28, 0.58, inward)) * lightEnv * solidFade * regMix;
            tintLit = tintLit * mix(1.0, 0.86, outerDarkW);
            let tintPeak = smoothstep(0.38, 0.62, inward) * exp(-max(0.0, inward - 0.65) / 0.55);
            let tintEdge = exp(-inward / 0.55);
            let rimProfile = mix(tintEdge, tintPeak, lightEnv);
            let rimStrength = mix(1.0, 0.82, lightEnv);
            let rimAmt = clamp(regRimGain * (regLobe * 0.68 + 0.10) * rimProfile * rimStrength * solidFade * regMix * stainedT * tailShort, 0.0, 0.68);
            let specCol = clamp(col.rgb * mix(1.65, 1.45, tReg) + vec3<f32>(mix(0.24, 0.12, tReg)), vec3<f32>(0.0), vec3<f32>(1.0));
            tintLit = mix(tintLit, specCol, rimAmt);
          }
          result = mix(neutralRimRes, tintLit, tintChroma);
          ga = mix(gaRim, mix(ga, 1.0, tintRimAmt), tintChroma);
        } else {
          result = neutralRimRes;
          ga = gaRim;
        }
      }
    }
    if (isModernDrop) {
      let backdropLuma = clamp(Y, 0.0, 1.0);
      let brightBg = smoothstep(0.35, 0.75, backdropLuma);
      let liftGain = select(select(select(0.098, 0.014, isRoleSeg), 0.025, isRoleTab), 0.020, isRoleLoupe);
      var dropRes = clamp(refractColor + vec3<f32>(liftGain * pressAmt * (1.0 - backdropLuma)), vec3<f32>(0.0), vec3<f32>(1.0));
      let domeScale = clamp(in.v_rect.w / 38.4, 0.80, 1.35);
      let sizeGate = smoothstep(28.0, 36.0, in.v_rect.w);
      let roleVol = select(select(select(1.0, mix(0.32, 0.30, brightBg), isRoleTab), 0.65, isRoleSeg), 0.0, isRoleLoupe);
      let upperFace = smoothstep(-0.15, 0.85, -surfaceNormal.y);
      let qTop = (inward - 8.5 * domeScale) / (6.2 * domeScale);
      let topEnv = exp(-qTop * qTop) * upperFace * smoothstep(0.55, 1.80, inward);
      dropRes = dropRes * (1.0 - mix(0.20, 0.082, brightBg) * roleVol * sizeGate * pressAmt * topEnv);
      let sideArc = pow(max(abs(surfaceNormal.x), 0.0), 1.6);
      let sideEnv = exp(-max(inward - 1.5, 0.0) / 4.2) * smoothstep(0.25, 1.20, inward);
      let sideVol = select(select(select(1.0, mix(0.25, 0.28, brightBg), isRoleTab), 0.55, isRoleSeg), 0.0, isRoleLoupe);
      dropRes = dropRes * (1.0 - mix(0.16, 0.065, brightBg) * sideVol * sizeGate * pressAmt * sideArc * sideEnv);
      let lowerFace = smoothstep(0.10, 0.85, surfaceNormal.y);
      let lowEnv = exp(-max(inward - 2.0, 0.0) / 5.5) * smoothstep(0.50, 1.60, inward);
      let lowVol = select(select(select(1.0, mix(0.30, 0.60, brightBg), isRoleTab), 0.45, isRoleSeg), mix(0.65, 0.45, brightBg), isRoleLoupe);
      dropRes = clamp(dropRes + vec3<f32>(mix(0.032, 0.025, brightBg) * lowerFace * lowEnv * lowVol * sizeGate * pressAmt), vec3<f32>(0.0), vec3<f32>(1.0));
      if (isRoleTab && tabRimS > 0.001 && pressAmt > 0.001 && inward < 14.0) {
        let wallBand = smoothstep(1.4, 4.2, inward) * (1.0 - smoothstep(8.2, 13.5, inward));
        let dirShade = mix(0.38, 1.0, smoothstep(-0.55, 0.75, -surfaceNormal.y) * 0.62 + 0.38 * abs(surfaceNormal.x));
        dropRes = dropRes * (1.0 - mix(0.14, 0.036, brightBg) * wallBand * dirShade * pressAmt * tabRimS);
        let botGlow = smoothstep(0.15, 0.90, surfaceNormal.y) * smoothstep(0.8, 2.6, inward) * (1.0 - smoothstep(5.0, 11.0, inward));
        dropRes = clamp(dropRes + vec3<f32>(mix(0.044, 0.026, brightBg) * botGlow * pressAmt * tabRimS), vec3<f32>(0.0), vec3<f32>(1.0));
      }
      let isThinLens = isRoleTab || isRoleLoupe;
      if (pressAmt > 0.001 && inward < 12.0) {
        let litTop = max(-surfaceNormal.y, 0.0);
        let litBot = max(surfaceNormal.y, 0.0);
        let lobeFloor = select(select(0.05, 0.14, isRoleLoupe), mix(0.10, 0.28, tabRimS), isRoleTab);
        let dirLobe = 0.96 * (litTop * litTop * litTop) + 1.00 * (litBot * litBot * litBot) + lobeFloor;
        let rimStart = select(0.45, 0.60, isRoleSw);
        let rimPeak  = select(0.75, 0.95, isRoleSw);
        let rimRise = smoothstep(rimStart, rimPeak, inward);
        let rimInset = max(inward - rimPeak, 0.0);
        let rimEnv = rimRise * (0.90 * exp(-rimInset / 0.36) + 0.12 * exp(-rimInset / 1.15));
        let tabRimBoost = select(select(0.24, 0.34, isRoleLoupe), mix(0.28, 0.52, tabRimS), isRoleTab);
        let tabRimBright = select(select(0.14, 0.34, isRoleLoupe), mix(0.34, 0.58, tabRimS), isRoleTab);
        let rimStr = mix(tabRimBoost, tabRimBright, brightBg) * dirLobe * rimEnv * pressAmt;
        dropRes = mix(dropRes, vec3<f32>(1.0), clamp(rimStr, 0.0, 1.0));
      }
      let across = pow(max(1.0 - surfaceNormal.y * surfaceNormal.y, 0.0), 1.35);
      let invS = 1.0 / max(u.scale, 1.0);
      let hsWall = clamp(halfMinor / 19.2, 0.72, 1.25);
      let w0_top = select(select(0.24, mix(0.18, 0.20, brightBg), isThinLens), 0.30, isRoleSw) * hsWall;
      let w0_side = select(max(0.52 * hsWall, 1.55 * invS), max(0.24 * hsWall, 0.95 * invS), isThinLens);
      let w0_eff = mix(w0_top, w0_side, across);
      let L_eff  = select(mix(0.12, 0.42, across), mix(mix(0.08, 0.13, across), mix(0.10, 0.13, across), brightBg), isThinLens) * hsWall;
      let wallCov = mb_bevel_cov(sd_px, u.scale, w0_eff, L_eff);
      let wallRaw = clamp(wallCov / max(materialAlpha, 0.001), 0.0, 1.0);
      let wallBlend = wallRaw * select(0.94, 0.82, isThinLens) * pressAmt;
      if (wallBlend > 0.001) {
        let envBg = backdrop(p + surfaceNormal * 1.2);
        let envY = luma(envBg);
        let envChroma = max(envBg.r, max(envBg.g, envBg.b)) - min(envBg.r, min(envBg.g, envBg.b));
        let brightEnv = smoothstep(0.35, 0.75, envY);
        let satEnv = smoothstep(0.10, 0.35, envChroma);
        let wallMix = select(wallBlend, wallRaw * mix(mix(0.62, 0.56, tabRimS), mix(0.92, 0.76, tabRimS), brightEnv) * pressAmt, isThinLens);
        let tabMulDark = mix(0.50, 0.62, tabRimS);
        let tabMulBright = mix(mix(0.79, 0.72, across), mix(0.84, 0.79, across), tabRimS);
        let neutralMul = select(mix(0.26, mix(0.80, 0.72, across), brightEnv), mix(tabMulDark, tabMulBright, brightEnv), isThinLens);
        let neutralTint = envBg * neutralMul;
        let satTint = pow(max(envBg, vec3<f32>(0.0001)), vec3<f32>(1.25)) * mix(0.72, 0.84, select(0.0, tabRimS, isRoleTab));
        dropRes = mix(dropRes, mix(neutralTint, satTint, satEnv), wallMix);
      }
      if (!isRoleLoupe && pressAmt > 0.001 && inward < 12.0 && abs(in.v_pad.z) > 0.005) {
        let chromaGate = smoothstep(0.005, 0.04, abs(in.v_pad.z));
        let pBand = smoothstep(0.45, 0.75, inward) * (1.0 - smoothstep(1.35, 2.20, inward)) * pressAmt * chromaGate * (1.0 - tabRimS);
        let hw = smoothstep(0.35, 0.85, abs(surfaceNormal.x));
        let pDark = mix(vec3<f32>(-0.025, 0.015, 0.045), vec3<f32>(0.048, 0.012, -0.032), hw);
        let pLight = mix(vec3<f32>(-0.085, 0.0, 0.0), vec3<f32>(-0.015, -0.075, -0.135), hw);
        let pAdd = mix(pDark, pLight, brightBg);
        dropRes = clamp(dropRes + pAdd * pBand, vec3<f32>(0.0), vec3<f32>(1.0));
      }
      result = mix(result, dropRes, droplet);
    } else if (is_drop) {
      let backdropLuma = clamp(Y, 0.0, 1.0);
      let brightBg = smoothstep(0.35, 0.75, backdropLuma);
      let liftGain = select(select(0.101, 0.008, isRoleSeg), 0.025, isRoleTab);
      let lensLift = liftGain * pressAmt * (1.0 - backdropLuma) * (1.0 - dropHairline);
      result = clamp(result + vec3<f32>(lensLift), vec3<f32>(0.0), vec3<f32>(1.0));
      let domeScale = clamp(in.v_rect.w / 38.0, 0.85, 1.35);
      let sizeGate = smoothstep(28.0, 36.0, in.v_rect.w);
      let upperFace = smoothstep(0.0, 0.75, -surfaceNormal.y);
      let qDome = (inward - 9.2 * domeScale) / (5.6 * domeScale);
      let domeEnv = exp(-qDome * qDome) * upperFace * smoothstep(0.65, 1.85, inward);
      let domeStr = mix(0.196, 0.086, brightBg) * sizeGate;
      result = result * (1.0 - domeStr * domeEnv * pressAmt);
      let lightSh = smoothstep(0.75, 1.80, inward) * (1.0 - smoothstep(4.5, 8.5, inward)) * upperFace * brightBg * sizeGate;
      result = result * (1.0 - 0.032 * lightSh * pressAmt);
      if (pressAmt > 0.001 && inward < 12.0) {
        let along = surfaceNormal.y;
        let lit = max(along, 0.0);
        let opp = max(-along, 0.0);
        let lobe = 1.0 * (lit * lit * lit) + 1.0 * (opp * opp * opp) + 0.14;
        let insetPt = max(0.0, inward - 0.60);
        let core = exp(-insetPt / 0.48);
        let shoulder = exp(-insetPt / 1.8);
        let ease = pow(max(1.0 - clamp(luma(result), 0.0, 1.0), 0.0), 0.30);
        let rimGain = select(select(1.0, 0.75, isRoleTab), 0.85, isRoleSeg);
        let rimLight = pressAmt * rimGain * lobe * ease * (0.205 * core + 0.025 * shoulder) * (1.0 - dropHairline);
        result = mix(result, vec3<f32>(1.0), clamp(rimLight, 0.0, 1.0));
      }
      if (isRoleSeg && pressAmt > 0.01) {
        let prismBand = smoothstep(0.40, 0.80, inward) * (1.0 - smoothstep(1.15, 1.85, inward)) * (1.0 - dropHairline) * pressAmt;
        if (prismBand > 0.001) {
          let hW = smoothstep(0.35, 0.85, abs(surfaceNormal.x));
          let rawD = mix(vec3<f32>(-0.045, 0.015, 0.030), vec3<f32>(0.075, -0.015, -0.060), hW);
          let darkPrism = (rawD - vec3<f32>(luma(rawD))) * 0.60 * prismBand;
          let lightPrism = mix(vec3<f32>(-0.068, 0.0, 0.0), vec3<f32>(-0.055, -0.148, -0.188), hW) * prismBand;
          let pD = mix(darkPrism, lightPrism, brightBg);
          var sP: f32 = 1.0;
          if (pD.r > 0.0001) { sP = min(sP, (1.0 - result.r) / pD.r); } else if (pD.r < -0.0001) { sP = min(sP, result.r / (-pD.r)); }
          if (pD.g > 0.0001) { sP = min(sP, (1.0 - result.g) / pD.g); } else if (pD.g < -0.0001) { sP = min(sP, result.g / (-pD.g)); }
          if (pD.b > 0.0001) { sP = min(sP, (1.0 - result.b) / pD.b); } else if (pD.b < -0.0001) { sP = min(sP, result.b / (-pD.b)); }
          result = clamp(result + pD * clamp(sP, 0.0, 1.0), vec3<f32>(0.0), vec3<f32>(1.0));
        }
      }
      if (dropHairline > 0.001) {
        let across = pow(max(1.0 - surfaceNormal.y * surfaceNormal.y, 0.0), 1.75);
        let shadeTB = mix(0.047, 0.161, brightBg);
        let shadeEnds = mix(0.063, 0.239, brightBg);
        let shade = mix(shadeTB, shadeEnds, across) * pressAmt;
        result = max(result - vec3<f32>(shade * dropHairline), vec3<f32>(0.0));
      }
    }
    result = clamp(result + vec3<f32>(mb_dither(p * u.scale) / 255.0), vec3<f32>(0.0), vec3<f32>(1.0));
    var extUseCov = ext_cov;
    var contourDir = mix(1.0, tangency, contourDirAmt);
    if (outward > -0.5 && regMix > 0.001 && solidFade > 0.001) {
      let extAcross = pow(max(1.0 - rn.y * rn.y, 0.0), mix(1.6, 2.2, regDarkContour));
      let extRegDir = mix(mix(0.30, 1.0, extAcross), extAcross, regDarkContour);
      let extW0 = mix(0.28, 0.36, extAcross);
      let extL  = mix(0.08, 0.14, extAcross);
      let regExtCov = mb_bevel_cov(outward, u.scale, extW0, extL);
      extUseCov = mix(ext_cov, regExtCov, regMix);
      contourDir = mix(contourDir, extRegDir, regMix);
    }
    let extTintSuppress = select(1.0, mix(1.0 - smoothstep(0.08, 0.16, colChroma), 1.0, prominentT), isTailBubble);
    let extA = extUseCov * contourStr * contourDir * extTintSuppress * in.v_c2.w;
    let visA = materialAlpha * in.v_c2.w;
    if (u.opt_f.x > 0.5) { ga = max(ga, max(result.r, max(result.g, result.b))); }
    let outA = clamp(visA * ga + extA, 0.0, 1.0) * cover;
    if (u.opt_f.x > 1.5) {
      let covA = clamp(visA + extA, 0.0, 1.0) * cover;
      var eraseK = 0.0;
      if (1.0 - outA > 1e-4) {
        eraseK = clamp((covA - outA) / (1.0 - outA), 0.0, 1.0);
      }
      return vec4<f32>(0.0, 0.0, 0.0, eraseK);
    }
    o = vec4<f32>(result * (visA * cover), outA);
    return o;
  }

  if (kind == 8) {
    let s_rr = select(vec4<f32>(v_p.x), in.v_rr, max(max(abs(in.v_rr.x), abs(in.v_rr.y)), max(abs(in.v_rr.z), abs(in.v_rr.w))) > 0.0);
    let d8 = sd_rr(p, in.v_rect, s_rr);
    let materialAlpha = clamp(0.5 - d8 * u.scale, 0.0, 1.0);
    if (materialAlpha < 0.005) { discard; }
    let halfMinor = max(min(in.v_rect.z, in.v_rect.w) * 0.5, 1.0);
    let inward = max(-d8, 0.0);
    let rawBevel = max(in.v_c2.y, 0.0);
    let rawAmount = max(in.v_c2.z, 0.0);
    let lensScale = min(1.0, halfMinor / max(rawBevel, 0.001));
    let bevel = rawBevel * lensScale;
    let amount = rawAmount * lensScale;
    var disp = vec2<f32>(0.0, 0.0);
    if (inward < bevel && bevel > 0.001 && amount > 0.001) {
      let e = 0.5;
      let grad = vec2<f32>(
        sd_rr(p + vec2<f32>(e, 0.0), in.v_rect, s_rr) - sd_rr(p - vec2<f32>(e, 0.0), in.v_rect, s_rr),
        sd_rr(p + vec2<f32>(0.0, e), in.v_rect, s_rr) - sd_rr(p - vec2<f32>(0.0, e), in.v_rect, s_rr)
      ) / (2.0 * e);
      let gradLen = length(grad);
      let surfaceNormal = select(vec2<f32>(0.0, 0.0), grad / gradLen, gradLen > 0.0001);
      let shortening = sqrt(clamp(gradLen, 0.0, 1.0));
      let bevelX = 1.0 - clamp(inward / bevel, 0.0, 1.0);
      let curve = select(1.0 - sqrt(max(1.0 - bevelX * bevelX, 0.0)), bevelX * bevelX, v_p.w <= 0.05);
      let mag = amount * curve * shortening;
      disp = surfaceNormal * (-mag);
    }
    let uv = (p + disp) * u.map.xy + u.map.zw;
    var fg = vec4<f32>(0.0);
    if (uv.x >= u.uvc.x && uv.x <= u.uvc.z && uv.y >= u.uvc.y && uv.y <= u.uvc.w) {
      fg = textureSampleLevel(u_bd, s_bd, uv, 0.0);
    }
    o = fg * (materialAlpha * col.a);
    return o * cover;
  }

  if (kind == 17) {
    let lp = in.v_ramp.xy;
    let sz = max(v_p.zw, vec2<f32>(1e-6));
    let edge = clamp(0.5 - ld17 / fw17, 0.0, 1.0);
    let uv = in.v_c2.xy + clamp(lp / sz, vec2<f32>(0.0), vec2<f32>(1.0)) * in.v_c2.zw;
    let dudx = (d_lp_dx / sz) * in.v_c2.zw;
    let dudy = (d_lp_dy / sz) * in.v_c2.zw;
    var pic = textureSampleGrad(u_img, s_img, clamp(uv, vec2<f32>(0.0), vec2<f32>(1.0)), dudx, dudy);
    pic = mb_convert_ext_tex(pic, u.opt_f.z);
    pic = vec4<f32>(pic.rgb * col.rgb, pic.a);
    o = pic * (col.a * edge);
    return o * cover;
  }

  let hs = in.v_rect.zw * 0.5;
  let c = in.v_rect.xy + hs;
  let band = 1.0 + 2.0 / u.scale + select(max(v_p.z, 0.0), max(v_p.w, 0.5), kind == 2);
  let local_q = select(p - c, local_px / u.scale - hs,
      axis_aligned && (kind == 4 || (u.opt_f.y > 0.0 && (kind == 0 || kind == 2))));
  let rad = mb_corner_of(local_q, in.v_rr);
  var d = mb_sd_box(local_q, hs, rad, band);

  let tail_05 = (!SHORT_CLIP) && (kind == 0 || kind == 5) && (in.v_pad.w < -0.5) && (in.v_pad.y == 0.0) && (in.v_pad.z == 0.0);
  let s_rr0 = select(vec4<f32>(v_p.x), in.v_rr, max(max(abs(in.v_rr.x), abs(in.v_rr.y)), max(abs(in.v_rr.z), abs(in.v_rr.w))) > 0.0);
  if (!SHORT_CLIP) {
    if (tail_05) {
      d = sd_bubble_shape(p, in.v_rect, s_rr0, in.v_pad.w);
    } else if ((kind == 0 && in.v_pad.w >= 0.0) || kind == 5) {
      d = notch_cut(d, p, in.v_rect, in.v_pad);
    }
  }

  if (ONE_KIND == 4) {
    let uv = in.v_c2.xy + clamp(select((p - in.v_rect.xy) / in.v_rect.zw, local_px / size_px, axis_aligned), vec2<f32>(0.0), vec2<f32>(1.0)) * in.v_c2.zw;
    let extent = max(select(in.v_rect.zw, size_px, axis_aligned), vec2<f32>(1e-6));
    let dudx = select(dpdx_p, vec2<f32>(1.0, 0.0), axis_aligned) / extent * in.v_c2.zw;
    let dudy = select(dpdy_p, vec2<f32>(0.0, 1.0), axis_aligned) / extent * in.v_c2.zw;
    var pic = mb_sample_pic(clamp(uv, vec2<f32>(0.0), vec2<f32>(1.0)), dudx, dudy);
    if (in.v_pad.z >= -0.5) {
      pic = mb_convert_ext_tex(pic, u.opt_f.z);
    }
    var edge = clamp(0.5 - d * u.scale, 0.0, 1.0);
    if (in.v_pad.z > 0.5) {
      let size = in.v_rect.zw / in.v_c2.zw;
      let lo = in.v_rect.xy - in.v_c2.xy * size;
      let hi = lo + size;
      var a = lo - p;
      var b = p - hi;
      if (axis_aligned) {
        a = -in.v_c2.xy * size - local_px / u.scale;
        b = local_px / u.scale - (vec2<f32>(1.0) - in.v_c2.xy) * size;
      }
      if (in.v_c2.x >= 0.0) { a.x = -1e9; }
      if (in.v_c2.y >= 0.0) { a.y = -1e9; }
      if (in.v_c2.x + in.v_c2.z <= 1.0) { b.x = -1e9; }
      if (in.v_c2.y + in.v_c2.w <= 1.0) { b.y = -1e9; }
      let q = max(a, b);
      let pd = length(max(q, vec2<f32>(0.0))) + min(max(q.x, q.y), 0.0);
      pic = pic * (in.v_pad.w * clamp(0.5 - pd * u.scale, 0.0, 1.0));
      pic = pic + vec4<f32>(col.rgb * in.v_pad.y, in.v_pad.y) * (1.0 - pic.a);
      if (in.v_pad.x < 0.5 && max(max(abs(in.v_rr.x), abs(in.v_rr.y)), max(abs(in.v_rr.z), abs(in.v_rr.w))) <= 0.0 &&
          max(max(in.v_rc.x, in.v_rc.y), max(in.v_rc.z, in.v_rc.w)) > 0.0 &&
          select(all(in.v_rclip.xy >= in.v_rect.xy) && all(in.v_rclip.zw <= in.v_rect.xy + in.v_rect.zw),
              // (in pixels as its rect_px, the clip quantized: damage span_shift.pion span_pic_inside)
              all(mb_qpx4(in.v_rclip, u.scale).xy >= in.v_rot.zw) && all(mb_qpx4(in.v_rclip, u.scale).zw - in.v_rot.zw <= size_px),
              axis_aligned)) {
        edge = 1.0;
      }
    } else if (in.v_pad.z < -0.5) {
      pic = vec4<f32>(col.rgb * pic.a, pic.a);
    } else if (v_p.z > 0.0) {
      let inner = clamp(0.5 - (d + v_p.z) * u.scale, 0.0, 1.0);
      let bc = vec4<f32>(col.rgb, 1.0) * in.v_pad.y;
      pic = mix(bc + pic * (1.0 - bc.a), pic, inner);
    } else {
      pic = vec4<f32>(pic.rgb * col.rgb, pic.a);
    }
    if (v_p.w > 0.0) {
      pic = vec4<f32>(mix(pic.rgb, vec3<f32>(dot(pic.rgb, mb_luma_weights(u.opt_f.z))), v_p.w), pic.a);
    }
    o = pic * (col.a * edge);
    return o * cover;
  }

  if (ONE_KIND == 2) {
    let p3_dither = (i32(u.opt_f.z + 0.5) & 1) != 0;
    if (in.v_c2.x < -0.5) {
      let q = local_q - in.v_c2.yz;
      let hh = max(hs - vec2<f32>(in.v_c2.w), vec2<f32>(0.0));
      let r0 = mb_corner_of(q, in.v_rr);
      let hr_abs = max(abs(r0) - in.v_c2.w, 0.0);
      let hr = select(hr_abs, -hr_abs, r0 < 0.0);
      let inb = clamp(0.5 - d * u.scale, 0.0, 1.0);
      // Branch, not select(): WGSL select() evaluates both sides, so blur 0 would run mb_shadow's Gaussian loop
      // with sigma 0 (division by zero) for nothing; the other four renderers short-circuit with ?:
      var sa: f32;
      if (v_p.w > 0.0) {
        sa = inb * (1.0 - mb_shadow(q, hh, hr, v_p.w));
      } else {
        sa = max(inb - clamp(0.5 - mb_sd_box(q, hh, hr, band) * u.scale, 0.0, 1.0), 0.0);
      }
      var eff_a = col.a * sa;
      if (p3_dither && eff_a > 0.0 && eff_a < 1.0) { eff_a = clamp(eff_a + mb_dither(p * u.scale) / 255.0, 0.0, 1.0); }
      o = vec4<f32>(col.rgb, 1.0) * eff_a;
      return o * cover;
    }
    if (!SHORT_CLIP && in.v_pad.x <= -2.5) {
      let d_sh = sd_bubble_shape(p, in.v_rect, s_rr0, in.v_pad.x);
      let sig = max(v_p.w, 0.25);
      var a_sh = 0.5 * (1.0 - mb_erf(d_sh / (sig * 1.41421356)));
      if (in.v_c2.x > 0.5) {
        let db = sd_bubble_shape(p + vec2<f32>(0.0, in.v_c2.y), in.v_rect, s_rr0, in.v_pad.x);
        a_sh = a_sh * clamp(0.5 + db * u.scale, 0.0, 1.0);
      }
      var eff_a = col.a * a_sh;
      if (p3_dither && eff_a > 0.0 && eff_a < 1.0) { eff_a = clamp(eff_a + mb_dither(p * u.scale) / 255.0, 0.0, 1.0); }
      o = vec4<f32>(col.rgb, 1.0) * eff_a;
      return o * cover;
    }
    var a = mb_shadow(local_q, hs, rad, max(v_p.w, 0.25));
    if (in.v_c2.x > 0.5) {
      let q = local_q + vec2<f32>(0.0, in.v_c2.y);
      let db = mb_sd_box(q, hs, mb_corner_of(q, in.v_rr), band);
      a = a * clamp(0.5 + db * u.scale, 0.0, 1.0);
    }
    var eff_a = col.a * a;
    if (p3_dither && eff_a > 0.0 && eff_a < 1.0) { eff_a = clamp(eff_a + mb_dither(p * u.scale) / 255.0, 0.0, 1.0); }
    o = vec4<f32>(col.rgb, 1.0) * eff_a;
    return o * cover;
  }

  let a = clamp(0.5 - d * u.scale, 0.0, 1.0);
  if (kind == 5) {
    if (prog_glass && u.opt_f.x > 0.5) {
      let b4 = backdrop4(p);
      var g3 = b4.rgb;
      var ga = b4.a;
      let f_clamped = clamp(fade_r, 0.0, 1.0);
      var soft_w: f32;
      if (in.v_pad.z < -1.5) {
        let p1 = mb_unpack_pair(in.v_pad.y);
        let p2 = mb_unpack_pair(in.v_pad.w);
        soft_w = mb_prog_bezier(f_clamped, vec4<f32>(p1, p2));
      } else {
        let s3 = f_clamped * f_clamped * (3.0 - 2.0 * f_clamped);
        let s5 = f_clamped * f_clamped * f_clamped * (f_clamped * (f_clamped * 6.0 - 15.0) + 10.0);
        let m_soft = 0.52 * s3 + 0.48 * s5;
        soft_w = pow(max(m_soft, 0.0), 0.92);
      }
      let ps = soft_w;
      let sat = mix(1.0, v_p.z, ps);
      g3 = max(mix(vec3<f32>(luma(g3)), g3, sat), vec3<f32>(0.0));
      ga = min(max(ga, max(g3.r, max(g3.g, g3.b))), 1.0);
      let ta = col.a * soft_w;
      g3 = g3 * (1.0 - ta) + col.rgb * ta;
      ga = ga * (1.0 - ta) + ta;
      if (in.v_c2.x + in.v_c2.y + in.v_c2.z > 0.0) {
        let edge = clamp(0.5 + (d + 0.5) * u.scale, 0.0, 1.0);
        var dLit: f32 = sd_rr(p - vec2<f32>(0.5), in.v_rect, in.v_rr);
        var dBack: f32 = sd_rr(p + vec2<f32>(0.5), in.v_rect, in.v_rr);
        if (!SHORT_CLIP) {
          dLit = select(notch_cut(dLit, p - vec2<f32>(0.5), in.v_rect, in.v_pad), sd_bubble_shape(p - vec2<f32>(0.5), in.v_rect, s_rr0, in.v_pad.w), tail_05);
          dBack = select(notch_cut(dBack, p + vec2<f32>(0.5), in.v_rect, in.v_pad), sd_bubble_shape(p + vec2<f32>(0.5), in.v_rect, s_rr0, in.v_pad.w), tail_05);
        }
        let lit = clamp(0.5 + dLit * u.scale, 0.0, 1.0);
        let back = clamp(0.5 + dBack * u.scale, 0.0, 1.0);
        var w4 = vec4<f32>(g3, ga);
        w4 = mix(w4, vec4<f32>(1.0), in.v_c2.x * edge);
        w4 = mix(w4, vec4<f32>(1.0), in.v_c2.y * lit);
        w4 = mix(w4, vec4<f32>(1.0), in.v_c2.z * back);
        g3 = w4.rgb;
        ga = w4.a;
      }
      let dn = mb_dither(p * u.scale) * ps / 255.0;
      if (ga > 0.0 && ga < 1.0) {
        ga = clamp(ga + dn, 0.0, 1.0);
      }
      g3 = clamp(g3 + vec3<f32>(dn), vec3<f32>(0.0), vec3<f32>(ga));
      let edge_a = smoothstep(0.0, 0.04, fade_r);
      let visA = a * in.v_c2.w * edge_a;
      if (u.opt_f.x > 1.5) {
        let outA = clamp(visA * ga, 0.0, 1.0) * cover;
        let covA = clamp(visA, 0.0, 1.0) * cover;
        var eraseK = 0.0;
        if (1.0 - outA > 1e-4) {
          eraseK = clamp((covA - outA) / (1.0 - outA), 0.0, 1.0);
        }
        return vec4<f32>(0.0, 0.0, 0.0, eraseK);
      }
      o = vec4<f32>(g3, ga) * visA;
      return o * cover;
    }
    var g3 = backdrop(p);
    // UIScrollEdgeEffect.soft's veil and saturation follow its mask, Core Animation's easeInEaseOut
    // (cubic-bezier(0.42, 0, 0.58, 1)) closed form within 1/255: 0.52 smoothstep + 0.48 smootherstep, to the 0.92
    let f_clamped = clamp(fade_r, 0.0, 1.0);
    var soft_w: f32;
    if (prog_glass && in.v_pad.z < -1.5) {
      let p1 = mb_unpack_pair(in.v_pad.y);
      let p2 = mb_unpack_pair(in.v_pad.w);
      soft_w = mb_prog_bezier(f_clamped, vec4<f32>(p1, p2));
    } else {
      let s3 = f_clamped * f_clamped * (3.0 - 2.0 * f_clamped);
      let s5 = f_clamped * f_clamped * f_clamped * (f_clamped * (f_clamped * 6.0 - 15.0) + 10.0);
      let m_soft = 0.52 * s3 + 0.48 * s5;
      soft_w = pow(max(m_soft, 0.0), 0.92);
    }
    let ps = select(1.0, soft_w, prog_glass);
    let sat = select(v_p.z, mix(1.0, v_p.z, ps), prog_glass);
    g3 = max(mix(vec3<f32>(luma(g3)), g3, sat), vec3<f32>(0.0));
    let ta = select(col.a, col.a * soft_w, prog_glass);
    g3 = g3 * (1.0 - ta) + col.rgb * ta;
    if (in.v_c2.x + in.v_c2.y + in.v_c2.z > 0.0) {
      let edge = clamp(0.5 + (d + 0.5) * u.scale, 0.0, 1.0);
      var dLit: f32 = sd_rr(p - vec2<f32>(0.5), in.v_rect, in.v_rr);
      var dBack: f32 = sd_rr(p + vec2<f32>(0.5), in.v_rect, in.v_rr);
      if (!SHORT_CLIP) {
        dLit = select(notch_cut(dLit, p - vec2<f32>(0.5), in.v_rect, in.v_pad), sd_bubble_shape(p - vec2<f32>(0.5), in.v_rect, s_rr0, in.v_pad.w), tail_05);
        dBack = select(notch_cut(dBack, p + vec2<f32>(0.5), in.v_rect, in.v_pad), sd_bubble_shape(p + vec2<f32>(0.5), in.v_rect, s_rr0, in.v_pad.w), tail_05);
      }
      let lit = clamp(0.5 + dLit * u.scale, 0.0, 1.0);
      let back = clamp(0.5 + dBack * u.scale, 0.0, 1.0);
      g3 = mix(g3, vec3<f32>(1.0), in.v_c2.x * edge);
      g3 = mix(g3, vec3<f32>(1.0), in.v_c2.y * lit);
      g3 = mix(g3, vec3<f32>(1.0), in.v_c2.z * back);
    }
    g3 = g3 + vec3<f32>(mb_dither(p * u.scale) * ps / 255.0);
    let edge_a = select(1.0, smoothstep(0.0, 0.04, fade_r), prog_glass);
    o = vec4<f32>(g3, 1.0) * (a * in.v_c2.w * edge_a);
    return o * cover;
  }
  if (kind == 16 && i32(floor(v_p.y + 0.5)) == 16) {
    let gd = in.v_pad.yz / max(length(in.v_pad.yz), 1e-6);
    let gt = clamp(dot(p - c, gd) / max(abs(in.v_rect.z * gd.x) + abs(in.v_rect.w * gd.y), 1e-6) + 0.5, 0.0, 1.0);
    let gf = mix(vec4<f32>(col.rgb, 1.0) * col.a, vec4<f32>(in.v_c2.rgb, 1.0) * in.v_c2.a, gt);
    let gfrgb = clamp(gf.rgb + vec3<f32>(mb_dither(p * u.scale) * gf.a / 255.0), vec3<f32>(0.0), vec3<f32>(gf.a));
    o = vec4<f32>(gfrgb, gf.a) * a;
    return o * cover;
  }

  var fill = vec4<f32>(col.rgb, 1.0) * col.a;
  if (v_p.z > 0.0) {
    let inner = clamp(0.5 - (d + v_p.z) * u.scale, 0.0, 1.0);
    if (in.v_c2.a < 0.0) {
      let ra = min(-in.v_c2.a, 1.0);
      let denom = 1.0 - a * (1.0 - inner) * cover * ra;
      if (col.a > 0.0 && denom > 1e-4 && cover > 1e-4) {
        o = fill * min((a * inner) / denom, 1.0 / cover);
      } else {
        o = vec4<f32>(0.0);
      }
      return o * cover;
    }
    let bc = vec4<f32>(in.v_c2.rgb, 1.0) * in.v_c2.a;
    fill = mix(bc, fill, inner);
  }
  o = fill * a;
  return o * cover;
}
`;

  const WGPU_RECT_WGSL = `
override USE_CULL_IDX: bool = false;
struct FastUniforms {
  vp: vec2<f32>,
  scale: f32,
  img_mips: i32,
  origin: vec2<f32>,
  _pad: vec2<f32>,
  _pad1: vec4<f32>,
  _pad2: vec4<f32>,
  _pad3: vec4<f32>,
  opt_f: vec4<f32>,
  opt_i: vec4<u32>,
};
struct FastInst {
  rect: vec4<f32>,
  p: vec4<f32>,
  color: vec4<f32>,
  c2: vec4<f32>,
  clip: vec4<f32>,
  _r0: vec4<f32>, _r1: vec4<f32>, _r2: vec4<f32>, _r3: vec4<f32>,
  rr: vec4<f32>,
  _r5: vec4<f32>, _r6: vec4<f32>, _r7: vec4<f32>, _r8: vec4<f32>,
  _r9: vec4<f32>, _r10: vec4<f32>,
};
@group(0) @binding(0) var<uniform> u: FastUniforms;
@group(0) @binding(1) var<storage, read> insts: array<FastInst>;
@group(0) @binding(4) var<storage, read> cull_idx: array<u32>;

${WGPU_CORNERS_WGSL}

// A point c in pixels at scale s, quantized to a 64th of one (damage scroll_shift.pion shift_q64): moved whole pixels,
// it moves by exactly those, however c rounded in Float32, so a pixel is cut, covered and sampled the same. Left c * s
// where 64ths of it would leave Float32's whole numbers (past 200000 px) or s is out of reason (no clip's 1e9 bounds).
fn mb_qpx(c: f32, s: f32) -> f32 {
  let p = c * s;
  if (!(s >= 1.0e-3 && s <= 1.0e4 && abs(p) <= 200000.0)) { return p; }
  return floor(p * 64.0 + 0.5) / 64.0;
}

fn mb_qpx4(c: vec4<f32>, s: f32) -> vec4<f32> {
  return vec4<f32>(mb_qpx(c.x, s), mb_qpx(c.y, s), mb_qpx(c.z, s), mb_qpx(c.w, s));
}

struct RectOut {\n  @location(4) @interpolate(flat) rect_px: vec4<f32>,
  @builtin(position) pos: vec4<f32>,
  @location(0) @interpolate(flat) v_rect: vec4<f32>,
  @location(1) @interpolate(flat) v_color: vec4<f32>,
  @location(2) @interpolate(flat) v_clip: vec4<f32>,
  @location(3) @interpolate(flat) v_rr: vec4<f32>,
};

@vertex
fn vs_rect(@builtin(vertex_index) vid: u32, @builtin(instance_index) inst_i: u32) -> RectOut {
  var corners = array<vec2<f32>, 6>(
    vec2<f32>(0.0, 0.0), vec2<f32>(1.0, 0.0), vec2<f32>(0.0, 1.0),
    vec2<f32>(0.0, 1.0), vec2<f32>(1.0, 0.0), vec2<f32>(1.0, 1.0)
  );
  var actual_i = inst_i;
  if (USE_CULL_IDX) {
    actual_i = cull_idx[u.opt_i.w + inst_i];
  }
  let inst = insts[actual_i];
  let a_rect = inst.rect;
  let a_clip = inst.clip;
  let p0 = a_rect.xy - vec2<f32>(1.0);
  let p1 = a_rect.xy + a_rect.zw + vec2<f32>(1.0);
  let qlo = min(p0, p1);
  let qhi = max(p0, p1);
  // (in pixels at least 1.5, past the 1/128 px mb_qpx moves a clip's edge at any scale; 1 / scale + 0.5 points at 1x and up)
  let ep = max(1.5, 0.5 * u.scale + 1.0) / max(u.scale, 1.0e-6);
  let off_clip = (a_clip.z < a_clip.x || a_clip.w < a_clip.y ||
      qhi.x < a_clip.x - ep || qlo.x > a_clip.z + ep ||
      qhi.y < a_clip.y - ep || qlo.y > a_clip.w + ep);
  let pos = p0 + corners[vid] * (a_rect.zw + vec2<f32>(2.0));
  let rel = pos - u.origin;
  let ndc = vec2<f32>(rel.x / u.vp.x * 2.0 - 1.0, 1.0 - rel.y / u.vp.y * 2.0);
  var out: RectOut;\n  out.rect_px = vec4<f32>(mb_qpx(a_rect.x, u.scale), mb_qpx(a_rect.y, u.scale), a_rect.zw * u.scale);
  out.pos = select(vec4<f32>(ndc, 0.0, 1.0), vec4<f32>(2.0, 2.0, 2.0, 1.0), off_clip);
  out.v_rect = a_rect;
  out.v_color = inst.color;
  out.v_clip = a_clip;
  out.v_rr = inst.rr;
  return out;
}

@fragment
fn fs_rect(in: RectOut) -> @location(0) vec4<f32> {
  let p = in.pos.xy / u.scale + u.origin;
  let fp = in.pos.xy + u.origin * u.scale;
  let cq = mb_qpx4(in.v_clip, u.scale);
  if (fp.x < cq.x || fp.y < cq.y || fp.x > cq.z || fp.y > cq.w) {
    discard;
  }
  let hs = in.v_rect.zw * 0.5;
  let rel = select(p - (in.v_rect.xy + hs), (in.pos.xy + u.origin * u.scale - in.rect_px.xy) / u.scale - hs, u.opt_f.y > 0.0);
  let rad = mb_corner_of(rel, in.v_rr);
  var d: f32;
  if (rad == 0.0) {
    let q = abs(rel) - hs;
    d = length(max(q, vec2<f32>(0.0))) + min(max(q.x, q.y), 0.0);
  } else {
    d = mb_sd_box(rel, hs, rad, 1.0 + 2.0 / u.scale);
  }
  return (vec4<f32>(in.v_color.rgb, 1.0) * in.v_color.a) * clamp(0.5 - d * u.scale, 0.0, 1.0);
}

@fragment
fn fs_flat(in: RectOut) -> @location(0) vec4<f32> {
  return vec4<f32>(in.v_color.rgb, 1.0) * in.v_color.a;
}
`;

  const WGPU_GLYPH_WGSL = `
override USE_CULL_IDX: bool = false;
struct FastUniforms {
  vp: vec2<f32>,
  scale: f32,
  img_mips: i32,
  origin: vec2<f32>,
  _pad: vec2<f32>,
  _pad1: vec4<f32>,
  _pad2: vec4<f32>,
  _pad3: vec4<f32>,
  opt_f: vec4<f32>,
  opt_i: vec4<u32>,
};
struct FastInst {
  rect: vec4<f32>,
  p: vec4<f32>,
  color: vec4<f32>,
  c2: vec4<f32>,
  clip: vec4<f32>,
  _r0: vec4<f32>, _r1: vec4<f32>, _r2: vec4<f32>,
  _r3: vec4<f32>, _r4: vec4<f32>, _r5: vec4<f32>, _r6: vec4<f32>,
  _r7: vec4<f32>, _r8: vec4<f32>, _r9: vec4<f32>, _r10: vec4<f32>,
};
@group(0) @binding(0) var<uniform> u: FastUniforms;
@group(0) @binding(1) var<storage, read> insts: array<FastInst>;
@group(0) @binding(2) var u_atlas: texture_2d_array<f32>;
@group(0) @binding(3) var s_atlas: sampler;
@group(0) @binding(4) var<storage, read> cull_idx: array<u32>;

// A point c in pixels at scale s, quantized to a 64th of one (damage scroll_shift.pion shift_q64): moved whole pixels,
// it moves by exactly those, however c rounded in Float32, so a pixel is cut, covered and sampled the same. Left c * s
// where 64ths of it would leave Float32's whole numbers (past 200000 px) or s is out of reason (no clip's 1e9 bounds).
fn mb_qpx(c: f32, s: f32) -> f32 {
  let p = c * s;
  if (!(s >= 1.0e-3 && s <= 1.0e4 && abs(p) <= 200000.0)) { return p; }
  return floor(p * 64.0 + 0.5) / 64.0;
}

fn mb_qpx4(c: vec4<f32>, s: f32) -> vec4<f32> {
  return vec4<f32>(mb_qpx(c.x, s), mb_qpx(c.y, s), mb_qpx(c.z, s), mb_qpx(c.w, s));
}

struct GlyphOut {\n  @location(4) @interpolate(flat) rect_px: vec4<f32>,
  @builtin(position) pos: vec4<f32>,
  @location(0) @interpolate(flat) v_rect: vec4<f32>,
  @location(1) @interpolate(flat) v_color: vec4<f32>,
  @location(2) @interpolate(flat) v_c2: vec4<f32>,
  @location(3) @interpolate(flat) v_clip: vec4<f32>,
};

@vertex
fn vs_glyph(@builtin(vertex_index) vid: u32, @builtin(instance_index) inst_i: u32) -> GlyphOut {
  var corners = array<vec2<f32>, 6>(
    vec2<f32>(0.0, 0.0), vec2<f32>(1.0, 0.0), vec2<f32>(0.0, 1.0),
    vec2<f32>(0.0, 1.0), vec2<f32>(1.0, 0.0), vec2<f32>(1.0, 1.0)
  );
  var actual_i = inst_i;
  if (USE_CULL_IDX) {
    actual_i = cull_idx[u.opt_i.w + inst_i];
  }
  let inst = insts[actual_i];
  let a_rect = inst.rect;
  let a_clip = inst.clip;
  let qlo = min(a_rect.xy, a_rect.xy + a_rect.zw);
  let qhi = max(a_rect.xy, a_rect.xy + a_rect.zw);
  // (in pixels at least 1.5, past the 1/128 px mb_qpx moves a clip's edge at any scale; 1 / scale + 0.5 points at 1x and up)
  let ep = max(1.5, 0.5 * u.scale + 1.0) / max(u.scale, 1.0e-6);
  let off_clip = (a_clip.z < a_clip.x || a_clip.w < a_clip.y ||
      qhi.x < a_clip.x - ep || qlo.x > a_clip.z + ep ||
      qhi.y < a_clip.y - ep || qlo.y > a_clip.w + ep);
  let pos = a_rect.xy + corners[vid] * a_rect.zw;
  let rel = pos - u.origin;
  let ndc = vec2<f32>(rel.x / u.vp.x * 2.0 - 1.0, 1.0 - rel.y / u.vp.y * 2.0);
  var out: GlyphOut;\n  out.rect_px = vec4<f32>(mb_qpx(a_rect.x, u.scale), mb_qpx(a_rect.y, u.scale), a_rect.zw * u.scale);
  out.pos = select(vec4<f32>(ndc, 0.0, 1.0), vec4<f32>(2.0, 2.0, 2.0, 1.0), off_clip);
  out.v_rect = a_rect;
  out.v_color = inst.color;
  out.v_c2 = inst.c2;
  out.v_clip = a_clip;
  return out;
}

@fragment
fn fs_glyph(in: GlyphOut) -> @location(0) vec4<f32> {
  let p = in.pos.xy / u.scale + u.origin;
  let fp = in.pos.xy + u.origin * u.scale;
  let cq = mb_qpx4(in.v_clip, u.scale);
  if (fp.x < cq.x || fp.y < cq.y || fp.x > cq.z || fp.y > cq.w) {
    discard;
  }
  let off = abs(in.v_rect.zw * u.scale - in.v_c2.zw);
  let r0 = in.v_rect.xy * u.scale;
  let r0i = floor(r0 + vec2<f32>(0.5));
  let exact = (max(off.x, off.y) <= 0.05) && (max(abs(r0.x - r0i.x), abs(r0.y - r0i.y)) <= 0.05);
  let px = in.pos.xy + u.origin * u.scale;
  let tex = select(select((p - in.v_rect.xy) / in.v_rect.zw, (px - in.rect_px.xy) / in.rect_px.zw, u.opt_f.y > 0.0) * in.v_c2.zw,
      floor(select(p * u.scale, px, u.opt_f.y > 0.0) - r0i) + vec2<f32>(0.5), exact);
  let atlas_sz = vec2<f32>(textureDimensions(u_atlas));
  let layer = max(floor(in.v_c2.y / atlas_sz.y), 0.0);
  let at = vec2<f32>(in.v_c2.x, in.v_c2.y - layer * atlas_sz.y);
  let uv = clamp(at + tex, at + vec2<f32>(0.5), at + in.v_c2.zw - vec2<f32>(0.5)) / atlas_sz;
  let t = textureSampleLevel(u_atlas, s_atlas, uv, i32(layer), 0.0);
  return vec4<f32>(in.v_color.rgb, 1.0) * (t.a * in.v_color.a);
}
`;

  function destroyWgpuWin(ww) {
    if (!ww) return;
    ww.destroyed = true;
    if (ww.frameScopeTimers) {
      for (const tid of ww.frameScopeTimers) {
        clearTimeout(tid);
        if (ww.deviceFrameScopeTimers) ww.deviceFrameScopeTimers.delete(tid);
      }
      ww.frameScopeTimers.clear();
      ww.deviceFrameScopeTimers = null;
    }
    const dropTex = (o) => { if (o && o.tex) { try { o.tex.destroy(); } catch {} } };
    dropTex(ww.cv);
    dropTex(ww.cv2);
    if (ww.lvSets) {
      for (const s of ww.lvSets.values()) {
        if (s.lv) { for (const x of s.lv) dropTex(x); }
        if (s.lvTmp) { for (const x of s.lvTmp) dropTex(x); }
      }
      ww.lvSets.clear();
    } else {
      if (ww.lv) { for (const x of ww.lv) dropTex(x); }
      if (ww.lvTmp) { for (const x of ww.lvTmp) dropTex(x); }
    }
    ww.lv = null;
    ww.lvTmp = null;
    ww.lvW = 0;
    ww.lvH = 0;
    if (ww.lensLv) { for (const x of ww.lensLv) dropTex(x); ww.lensLv = null; }
    if (ww.blTex) { for (const x of ww.blTex) dropTex(x); ww.blTex = null; }
    if (ww.blPy) { for (const x of ww.blPy) dropTex(x); ww.blPy = null; }
    ww.blPyW = 0;
    ww.blPyH = 0;
    ww.blPyCache = null;
    if (ww.glassSlots) {
      for (const s of ww.glassSlots) { dropTex(s); s.tex = null; s.view = null; s.under = null; s.underN = 0; s.refs = null; s.valid = false; }
      ww.glassSlots = null;
    }
    if (ww.adTex) { for (const x of ww.adTex) dropTex(x); ww.adTex = null; }
    dropTex(ww.adPeakTex); ww.adPeakTex = null;
    if (ww.veilTex) { for (const x of ww.veilTex) dropTex(x); ww.veilTex = null; }
    if (ww.ctx && typeof ww.ctx.unconfigure === 'function') {
      try { ww.ctx.unconfigure(); } catch {}
    }
    ww.cv = null;
    ww.cv2 = null;
    ww.cvOk = false;
    ww.swapOk = false;
    ww.solidBundle = null;
    ww.ctx = null;
  }

  function drainWgpuPipelineQueue(st) {
    if (!st) return;
    if (st.prewarmTimer) { clearTimeout(st.prewarmTimer); st.prewarmTimer = 0; }
    if (st.frameScopeTimers) {
      for (const tid of st.frameScopeTimers) clearTimeout(tid);
      st.frameScopeTimers.clear();
    }
    if (st.fullCoreTimer) { clearTimeout(st.fullCoreTimer); st.fullCoreTimer = 0; }
    if (st.fullCoreCancel) {
      const cancel = st.fullCoreCancel;
      st.fullCoreCancel = null;
      try { cancel(); } catch {}
    }
    if (st.pipelineJobs) {
      for (const job of st.pipelineJobs.values()) {
        job.finished = true;
        if (job.timer) { clearTimeout(job.timer); job.timer = 0; }
      }
      st.pipelineJobs.clear();
    }
    while (st.pipelineQueue && st.pipelineQueue.length > 0) {
      const job = st.pipelineQueue.shift();
      job.finished = true;
      if (job.timer) { clearTimeout(job.timer); job.timer = 0; }
      try { job.resolve(null); } catch {}
    }
    if (st.pipelineWaiters) {
      for (const fn of [...st.pipelineWaiters]) {
        try { fn(null); } catch {}
      }
      st.pipelineWaiters.clear();
    }
    if (st.pipelinePromises) st.pipelinePromises.clear();
    st.pipelineInFlight = 0;
    B.wgpuPipelinesPending = 0;
    B.wgpuFramePipelinesPending = 0;
  }

  function destroyWgpuDevice() {
    const st = B.wgpuState;
    B.wgpuState = null;
    if (st) {
      st.lost = true;
      drainWgpuPipelineQueue(st);
    } else {
      B.wgpuPipelinesPending = 0;
      B.wgpuFramePipelinesPending = 0;
    }
    destroyWgpuWin(B.wgpuWin);
    B.wgpuWin = null;
    for (let i = 0; i < MB_WINS; i++) {
      const s = wins[i];
      if (s && s.wgpuWin) {
        destroyWgpuWin(s.wgpuWin);
        s.wgpuWin = null;
      }
    }
    for (const L of layers.values()) {
      if (L && L.gpu3dWgpu) {
        if (st && st.backend && st.backend.gpu3dDestroyLayer) st.backend.gpu3dDestroyLayer(L);
        else L.gpu3dWgpu = null;
      }
      if (L && L.wgpuTex) { try { L.wgpuTex.destroy(); } catch {} L.wgpuTex = null; L.wgpuView = null; L.wgpuView0 = null; }
    }
    if (st && st.backend && st.backend.gpu3dReset) {
      st.backend.gpu3dReset();
    }
    // (custom shaders keep their sources: compiled again for the next device, or from glsl on WebGL2)
    if (customShaders) for (const sh of customShaders.values()) sh.wgpu = null;
    for (const im of images.values()) {
      if (im && im.wgpuTex) { try { im.wgpuTex.destroy(); } catch {} im.wgpuTex = null; im.wgpuView = null; im.wgpuView0 = null; }
    }
    for (const v of views.values()) {
      if (v.wgpuTex) freeVideoPicture(v);
      if (v.kind === 4 && v.wgpuCtx) {
        try { v.wgpuCtx.unconfigure(); } catch {}
        v.wgpuDeviceGen = 0;
        v.wgpuColorSpace = null;
      }
    }
    for (const s of streams.values()) {
      if (s && s.wgpuTex) { try { s.wgpuTex.destroy(); } catch {} s.wgpuTex = null; s.wgpuView = null; }
      if (s) { s.uploadedGen = 0; s.slBg = null; s.slBgView = null; s.slBgGen = 0; }
    }
    if (!st) return;
    st.lost = true;
    if (st.pendingAtlasTexes) {
      for (const t of st.pendingAtlasTexes) { try { t.destroy(); } catch {} }
      st.pendingAtlasTexes.clear();
    }
    try { if (st.atlasTex) st.atlasTex.destroy(); } catch {}
    try { if (st.standTex) st.standTex.destroy(); } catch {}
    try { if (st.instBuf) st.instBuf.destroy(); } catch {}
    st.instShadowU32 = null;
    st.instShadowI32 = null;
    st.instShadowF32 = null;
    invalidateInstShadow(st);
    try { if (st.uboBuf) st.uboBuf.destroy(); } catch {}
    st.uboShadowU32 = null;
    invalidateUboShadow(st);
    try { if (st.postUboBuf) st.postUboBuf.destroy(); } catch {}
    try { if (st.adUboBuf) st.adUboBuf.destroy(); } catch {}
    try { if (st.meshUboBuf) st.meshUboBuf.destroy(); } catch {}
    try { if (st.blitUboBuf) st.blitUboBuf.destroy(); } catch {}
    try { if (st.blurCsUboBuf) st.blurCsUboBuf.destroy(); } catch {}
    st.blurCsUboBuf = null;
    try { if (st.streamLayerPipe && st.streamLayerPipe.ubo) st.streamLayerPipe.ubo.destroy(); } catch {}
    st.streamLayerPipe = null;
    try { if (st.cullDummyIdxBuf) st.cullDummyIdxBuf.destroy(); } catch {}
    st.cullDummyIdxBuf = null;
    try { if (st.cullIdxBuf) st.cullIdxBuf.destroy(); } catch {}
    st.cullIdxBuf = null;
    try { if (st.wgCountsBuf) st.wgCountsBuf.destroy(); } catch {}
    st.wgCountsBuf = null;
    try { if (st.wgOffsetsBuf) st.wgOffsetsBuf.destroy(); } catch {}
    st.wgOffsetsBuf = null;
    try { if (st.indirectBuf) st.indirectBuf.destroy(); } catch {}
    st.indirectBuf = null;
    try { if (st.cullUboBuf) st.cullUboBuf.destroy(); } catch {}
    st.cullUboBuf = null;
    st.cullUboShadowU32 = null;
    invalidateCullUboShadow(st);
    st.cullBg = null;
    try { if (st.meshVbo) st.meshVbo.destroy(); } catch {}
    try { if (st.meshIbo) st.meshIbo.destroy(); } catch {}
    if (st.pendingMipmaps) st.pendingMipmaps.length = 0;
    if (st.pendingMipTex) st.pendingMipTex.clear();
    if (st.mipBaseOnlyTex) st.mipBaseOnlyTex.clear();
    if (st.device) {
      destroyDeviceOnce(st.device);
    }
  }

  function markMipmapsReady(st, encodedItems) {
    if (!st || !encodedItems || encodedItems.length === 0) return;
    let needRedraw = false;
    for (let i = 0; i < encodedItems.length; i++) {
      const item = encodedItems[i];
      if (!item || !item.tex) continue;
      if (st.pendingMipTex) st.pendingMipTex.delete(item.tex);
      if (st.mipBaseOnlyTex) st.mipBaseOnlyTex.delete(item.tex);
      if ((item.retries || 0) > 0) needRedraw = true;
    }
    if (needRedraw && !st.lost && !B.stopped) {
      invalidateWgpuSurfaces(true);
      H.requestFrame();
    }
  }

  function requeueFailedMipmaps(st, items) {
    if (!st || st.lost || !items || items.length === 0) return;
    if (!st.pendingMipmaps) st.pendingMipmaps = [];
    let added = false;
    for (let i = items.length - 1; i >= 0; i--) {
      const item = items[i];
      if (!item || !item.tex || item.mips <= 1) continue;
      const retries = (item.retries || 0) + 1;
      if (retries <= 3) {
        item.retries = retries;
        if (st.pendingMipTex) st.pendingMipTex.add(item.tex);
        if (!st.pendingMipmaps.some((x) => x.tex === item.tex)) {
          st.pendingMipmaps.unshift(item);
          added = true;
        }
      } else {
        if (st.pendingMipTex) st.pendingMipTex.delete(item.tex);
        if (st.mipBaseOnlyTex) st.mipBaseOnlyTex.add(item.tex);
        H.log('invar webgpu mipmap generation dropped after 3 retries');
      }
    }
    if (added) schedulePendingMipmapFlush(st);
  }

  function encodeMipmapList(st, enc, list, failedOut = null, encodedOut = null) {
    if (!st || st.lost || !list || list.length === 0) return false;
    let encoded = false;
    for (let i = 0; i < list.length; i++) {
      const item = list[i];
      if (!item || !item.tex || item.mips <= 1) continue;
      let pipe = null;
      try {
        pipe = st.getMipPipeline ? st.getMipPipeline(item.format) : null;
      } catch (err) {
        H.log('invar webgpu mipmap pipeline error: ' + err);
        pipe = null;
      }
      if (!pipe) {
        if (failedOut) failedOut.push(item);
        continue;
      }
      try {
        for (let level = 1; level < item.mips; level++) {
          const srcView = item.tex.createView({ baseMipLevel: level - 1, mipLevelCount: 1 });
          const dstView = item.tex.createView({ baseMipLevel: level, mipLevelCount: 1 });
          const bg = st.device.createBindGroup({
            layout: st.mipBgl,
            entries: [
              { binding: 0, resource: srcView },
              { binding: 1, resource: st.linearClamp },
            ],
          });
          const pass = enc.beginRenderPass({
            colorAttachments: [{ view: dstView, loadOp: 'clear', storeOp: 'store', clearValue: { r: 0, g: 0, b: 0, a: 0 } }],
          });
          pass.setPipeline(pipe);
          pass.setBindGroup(0, bg);
          pass.draw(3, 1, 0, 0);
          pass.end();
        }
        encoded = true;
        if (encodedOut) encodedOut.push(item);
      } catch (err) {
        H.log('invar webgpu mipmap encode error: ' + err);
        if (failedOut) failedOut.push(item);
      }
    }
    return encoded;
  }

  function schedulePendingMipmapFlush(st) {
    if (!st || st.lost || st.mipmapFlushScheduled || !st.pendingMipmaps || st.pendingMipmaps.length === 0) return;
    st.mipmapFlushScheduled = true;
    const gen = st.gen;
    queueMicrotask(() => {
      st.mipmapFlushScheduled = false;
      if (st.lost || st.gen !== gen || B.deviceGen !== gen) {
        if (st.pendingMipmaps) st.pendingMipmaps.length = 0;
        if (st.pendingMipTex) st.pendingMipTex.clear();
        return;
      }
      if (!st.pendingMipmaps || st.pendingMipmaps.length === 0) return;
      const list = st.pendingMipmaps.splice(0);
      const failed = [];
      const encodedItems = [];
      try {
        const enc = st.device.createCommandEncoder();
        if (encodeMipmapList(st, enc, list, failed, encodedItems)) {
          st.queue.submit([enc.finish()]);
          markMipmapsReady(st, encodedItems);
        }
        if (failed.length > 0) requeueFailedMipmaps(st, failed);
      } catch (err) {
        H.log('invar webgpu mipmap flush error: ' + err);
        requeueFailedMipmaps(st, list);
      }
    });
  }

  function wgpuGenerateMipmaps(tex, w, h, mips, format = 'rgba8unorm') {
    const st = B.wgpuState;
    if (!st || st.lost || !tex || mips <= 1) return;
    if (!st.pendingMipmaps) st.pendingMipmaps = [];
    if (st.pendingMipTex) st.pendingMipTex.add(tex);
    if (st.mipBaseOnlyTex) st.mipBaseOnlyTex.delete(tex);
    for (let i = 0; i < st.pendingMipmaps.length; i++) {
      if (st.pendingMipmaps[i].tex === tex) {
        st.pendingMipmaps[i].mips = mips;
        st.pendingMipmaps[i].format = format;
        st.pendingMipmaps[i].retries = 0;
        schedulePendingMipmapFlush(st);
        return;
      }
    }
    st.pendingMipmaps.push({ tex, mips, format, retries: 0 });
    schedulePendingMipmapFlush(st);
  }

  function wgpuUploadRgbaTexture(w, h, px) {
    const st = B.wgpuState;
    if (!st || st.lost || !(w > 0 && h > 0)) return null;
    const mips = mipCount(w, h);
    try {
      const tex = st.device.createTexture({
        size: [w, h, 1],
        mipLevelCount: mips,
        format: 'rgba8unorm',
        usage: WGPU_TEX_BINDING | WGPU_TEX_COPY_DST | WGPU_TEX_RENDER,
      });
      st.queue.writeTexture(
        { texture: tex, mipLevel: 0 },
        px,
        { bytesPerRow: w * 4, rowsPerImage: h },
        [w, h, 1]
      );
      if (mips > 1) wgpuGenerateMipmaps(tex, w, h, mips);
      invalidateWgpuSurfaces(true);
      return { tex, view: tex.createView(), w, h, mips };
    } catch {
      return null;
    }
  }

  // Copies a picture into `tex` and says whether its colours are Display P3 there.
  function wgpuCopyImage(st, src, tex, w, h) {
    const to = { texture: tex, premultipliedAlpha: true };
    if (B.colorGamutRequested && B.colorGamutRequested()) {
      try {
        st.queue.copyExternalImageToTexture({ source: src }, { ...to, colorSpace: 'display-p3' }, [w, h]);
        return 1;
      } catch {}
    }
    st.queue.copyExternalImageToTexture({ source: src }, to, [w, h]);
    return 0;
  }

  function wgpuUploadBitmapTexture(bmp) {
    const st = B.wgpuState;
    if (!st || st.lost || !bmp) return null;
    const w = bmp.width | 0, h = bmp.height | 0;
    if (!(w > 0 && h > 0)) return null;
    const mips = mipCount(w, h);
    try {
      const tex = st.device.createTexture({
        size: [w, h, 1],
        mipLevelCount: mips,
        format: 'rgba8unorm',
        usage: WGPU_TEX_BINDING | WGPU_TEX_COPY_DST | WGPU_TEX_RENDER,
      });
      const gamutP3 = wgpuCopyImage(st, bmp, tex, w, h);
      if (mips > 1) wgpuGenerateMipmaps(tex, w, h, mips);
      invalidateWgpuSurfaces(true);
      return { tex, view: tex.createView(), w, h, mips, gamutP3 };
    } catch {
      return null;
    }
  }

  // The specification lets a VideoFrame and a <video> be copied. Firefox (162) takes neither and throws a TypeError,
  // each time, before it copies anything: an ImageBitmap, an image or a canvas is all it knows. So what it refuses is
  // drawn into a canvas of the stream's, and that is copied.
  function wgpuCopyStream(st, s, src, w, h) {
    try {
      return wgpuCopyImage(st, src, s.wgpuTex, w, h);
    } catch (err) {
      if (!err || err.name !== 'TypeError') throw err;
      const canvas = drawnOnCanvas(s, src, w, h);
      if (!canvas) throw err;
      return wgpuCopyImage(st, canvas, s.wgpuTex, w, h);
    }
  }

  function drawnOnCanvas(s, src, w, h) {
    const p3 = !!(B.colorGamutRequested && B.colorGamutRequested());
    if (!s.via2d || s.viaP3 !== p3 || s.via2d.isContextLost?.()) {
      if (typeof OffscreenCanvas === 'undefined') return null;
      s.via2d = new OffscreenCanvas(w, h).getContext('2d', { colorSpace: p3 ? 'display-p3' : 'srgb' });
      if (!s.via2d) return null;
      s.viaP3 = p3;
    }
    const canvas = s.via2d.canvas;
    if (canvas.width !== w) canvas.width = w;
    if (canvas.height !== h) canvas.height = h;
    s.via2d.globalCompositeOperation = 'copy'; // (a new size takes it back)
    s.via2d.drawImage(src, 0, 0, w, h);
    return canvas;
  }

  function wgpuUploadStream(s, video = null, skipInvalidate = false) {
    const st = B.wgpuState;
    if (!st || st.lost || !s) return false;
    const src = video || s.shown;
    if (!src) return false;
    // A video element's width/height attributes describe its box, never its frame.
    if ((video || s.videoBinding) && (src.readyState < 2 || !src.videoWidth || !src.videoHeight || src.error)) return false;
    const w = (src.videoWidth || src.displayWidth || src.codedWidth || src.width || 0) | 0;
    const h = (src.videoHeight || src.displayHeight || src.codedHeight || src.height || 0) | 0;
    if (!(w > 0 && h > 0)) return;
    if ((video || s.videoBinding) && Math.max(w, h) > st.device.limits.maxTextureDimension2D) return false;
    if (!s.wgpuTex || s.wgpuW !== w || s.wgpuH !== h) {
      if (s.wgpuTex) { try { s.wgpuTex.destroy(); } catch {} }
      s.wgpuTex = st.device.createTexture({
        size: [w, h, 1],
        format: 'rgba8unorm',
        usage: WGPU_TEX_BINDING | WGPU_TEX_COPY_DST | WGPU_TEX_RENDER,
      });
      s.wgpuView = s.wgpuTex.createView();
      s.wgpuW = w;
      s.wgpuH = h;
    }
    try {
      s.gamutP3 = wgpuCopyStream(st, s, src, w, h);
      if (!video && !skipInvalidate) invalidateWgpuSurfaces(true);
      return true;
    } catch (err) {
      if (video) throw err;
      return false;
    }
  }

  const STREAM_LAYER_WGSL = `
struct StreamLayerUbo {
  inv_dst: vec2<f32>,
  gamut_flags: f32,
  _pad: f32,
};
@group(0) @binding(0) var<uniform> u: StreamLayerUbo;
@group(0) @binding(1) var u_img: texture_2d<f32>;
@group(0) @binding(2) var s_img: sampler;

fn mb_srgb_to_lin_1(c: f32) -> f32 {
  if (c <= 0.04045) { return c / 12.92; }
  return pow((c + 0.055) / 1.055, 2.4);
}
fn mb_lin_to_srgb_1(c: f32) -> f32 {
  let x = clamp(c, 0.0, 1.0);
  if (x <= 0.0031308) { return x * 12.92; }
  return 1.055 * pow(x, 1.0 / 2.4) - 0.055;
}
fn mb_srgb_to_p3(c: vec3<f32>) -> vec3<f32> {
  let l = vec3<f32>(mb_srgb_to_lin_1(c.r), mb_srgb_to_lin_1(c.g), mb_srgb_to_lin_1(c.b));
  let p = vec3<f32>(
    0.8224619687 * l.r + 0.1775380313 * l.g,
    0.0331941989 * l.r + 0.9668058011 * l.g,
    0.0170826307 * l.r + 0.0723974407 * l.g + 0.9105199286 * l.b
  );
  return vec3<f32>(mb_lin_to_srgb_1(p.r), mb_lin_to_srgb_1(p.g), mb_lin_to_srgb_1(p.b));
}
fn mb_p3_to_srgb(c: vec3<f32>) -> vec3<f32> {
  let l = vec3<f32>(mb_srgb_to_lin_1(c.r), mb_srgb_to_lin_1(c.g), mb_srgb_to_lin_1(c.b));
  let s = vec3<f32>(
    1.2249401763 * l.r - 0.2249401763 * l.g,
    -0.0420569547 * l.r + 1.0420569547 * l.g,
    -0.0196375546 * l.r - 0.0786360456 * l.g + 1.0982736002 * l.b
  );
  return vec3<f32>(mb_lin_to_srgb_1(s.r), mb_lin_to_srgb_1(s.g), mb_lin_to_srgb_1(s.b));
}
fn mb_convert_ext_tex(pic: vec4<f32>, gf_f: f32) -> vec4<f32> {
  let gf = i32(gf_f + 0.5);
  if ((gf & 2) != 0) {
    if (pic.a <= 1e-5) { return pic; }
    let unp = clamp(pic.rgb / pic.a, vec3<f32>(0.0), vec3<f32>(1.0));
    return vec4<f32>(mb_p3_to_srgb(unp) * pic.a, pic.a);
  }
  if ((gf & 4) != 0) {
    if (pic.a <= 1e-5) { return pic; }
    let unp = clamp(pic.rgb / pic.a, vec3<f32>(0.0), vec3<f32>(1.0));
    return vec4<f32>(mb_srgb_to_p3(unp) * pic.a, pic.a);
  }
  return pic;
}
fn mb_cr(x_in: f32) -> f32 {
  let x = abs(x_in);
  if (x >= 2.0) { return 0.0; }
  if (x < 1.0) { return (1.5 * x - 2.5) * x * x + 1.0; }
  return ((-0.5 * x + 2.5) * x - 4.0) * x + 2.0;
}
struct Cr5 {
  u: array<f32, 5>,
  w: array<f32, 5>,
};
fn mb_cr5(tc: f32, inv_sz: f32, s: f32) -> Cr5 {
  let c = floor(tc);
  let f = tc - c;
  let inv_s = 1.0 / s;
  let k0 = mb_cr((-3.0 - f) * inv_s);
  let k1 = mb_cr((-2.0 - f) * inv_s);
  let k2 = mb_cr((-1.0 - f) * inv_s);
  let k3 = mb_cr(( 0.0 - f) * inv_s);
  let k4 = mb_cr(( 1.0 - f) * inv_s);
  let k5 = mb_cr(( 2.0 - f) * inv_s);
  let k6 = mb_cr(( 3.0 - f) * inv_s);
  let k7 = mb_cr(( 4.0 - f) * inv_s);
  let wA = k0 + k1;
  let wC = k3 + k4;
  let wE = k6 + k7;
  let sum = wA + k2 + wC + k5 + wE;
  let norm = select(1.0, 1.0 / sum, sum > 1e-6);
  var out: Cr5;
  out.u[0] = (c - 2.5 + select(0.0, k1 / wA, wA < -1e-6)) * inv_sz;
  out.u[1] = (c - 0.5) * inv_sz;
  out.u[2] = (c + 0.5 + select(0.0, k4 / wC, wC >  1e-6)) * inv_sz;
  out.u[3] = (c + 2.5) * inv_sz;
  out.u[4] = (c + 3.5 + select(0.0, k7 / wE, wE < -1e-6)) * inv_sz;
  out.w[0] = wA * norm;
  out.w[1] = k2 * norm;
  out.w[2] = wC * norm;
  out.w[3] = k5 * norm;
  out.w[4] = wE * norm;
  return out;
}
fn mb_sample_pic(uv: vec2<f32>, dudx: vec2<f32>, dudy: vec2<f32>) -> vec4<f32> {
  let sz = vec2<f32>(textureDimensions(u_img, 0));
  let rate = vec2<f32>(length(dudx * sz), length(dudy * sz));
  if (max(abs(rate.x - 1.0), abs(rate.y - 1.0)) < 0.005) {
    return textureSampleLevel(u_img, s_img, uv, 0.0);
  }
  if (max(rate.x, rate.y) <= 1.005) {
    let pos = uv * sz - vec2<f32>(0.5);
    let tc = floor(pos);
    let f = pos - tc;
    let f2 = f * f;
    let f3 = f2 * f;
    let w0 = -0.5 * f3 + f2 - 0.5 * f;
    let w1 =  1.5 * f3 - 2.5 * f2 + vec2<f32>(1.0);
    let w2 = -1.5 * f3 + 2.0 * f2 + 0.5 * f;
    let w3 =  0.5 * f3 - 0.5 * f2;
    let w12 = w1 + w2;
    let t0 = (tc - vec2<f32>(0.5)) / sz;
    let t12 = (tc + vec2<f32>(0.5) + w2 / w12) / sz;
    let t3 = (tc + vec2<f32>(2.5)) / sz;
    var c =
      (textureSampleLevel(u_img, s_img, vec2<f32>(t0.x,  t0.y),  0.0) * w0.x  +
       textureSampleLevel(u_img, s_img, vec2<f32>(t12.x, t0.y),  0.0) * w12.x +
       textureSampleLevel(u_img, s_img, vec2<f32>(t3.x,  t0.y),  0.0) * w3.x)  * w0.y +
      (textureSampleLevel(u_img, s_img, vec2<f32>(t0.x,  t12.y), 0.0) * w0.x  +
       textureSampleLevel(u_img, s_img, vec2<f32>(t12.x, t12.y), 0.0) * w12.x +
       textureSampleLevel(u_img, s_img, vec2<f32>(t3.x,  t12.y), 0.0) * w3.x)  * w12.y +
      (textureSampleLevel(u_img, s_img, vec2<f32>(t0.x,  t3.y),  0.0) * w0.x  +
       textureSampleLevel(u_img, s_img, vec2<f32>(t12.x, t3.y),  0.0) * w12.x +
       textureSampleLevel(u_img, s_img, vec2<f32>(t3.x,  t3.y),  0.0) * w3.x)  * w3.y;
    let ca = clamp(c.a, 0.0, 1.0);
    return vec4<f32>(clamp(c.rgb, vec3<f32>(0.0), vec3<f32>(ca)), ca);
  }
  if (max(rate.x, rate.y) > 2.05) {
    return textureSampleGrad(u_img, s_img, uv, dudx, dudy);
  }
  let cx = mb_cr5(uv.x * sz.x - 0.5, 1.0 / sz.x, max(rate.x, 1.0));
  let cy = mb_cr5(uv.y * sz.y - 0.5, 1.0 / sz.y, max(rate.y, 1.0));
  var c = vec4<f32>(0.0);
  for (var j = 0; j < 5; j = j + 1) {
    var row = vec4<f32>(0.0);
    for (var i = 0; i < 5; i = i + 1) {
      row = row + textureSampleLevel(u_img, s_img, vec2<f32>(cx.u[i], cy.u[j]), 0.0) * cx.w[i];
    }
    c = c + row * cy.w[j];
  }
  let ca = clamp(c.a, 0.0, 1.0);
  return vec4<f32>(clamp(c.rgb, vec3<f32>(0.0), vec3<f32>(ca)), ca);
}

@vertex
fn vs_main(@builtin(vertex_index) vid: u32) -> @builtin(position) vec4<f32> {
  var pos = array<vec2<f32>, 3>(
    vec2<f32>(-1.0, -1.0),
    vec2<f32>( 3.0, -1.0),
    vec2<f32>(-1.0,  3.0)
  );
  return vec4<f32>(pos[vid], 0.0, 1.0);
}

@fragment
fn fs_main(@builtin(position) pos: vec4<f32>) -> @location(0) vec4<f32> {
  let uv = clamp(pos.xy * u.inv_dst, vec2<f32>(0.0), vec2<f32>(1.0));
  let dudx = vec2<f32>(u.inv_dst.x, 0.0);
  let dudy = vec2<f32>(0.0, u.inv_dst.y);
  let pic = mb_convert_ext_tex(mb_sample_pic(uv, dudx, dudy), u.gamut_flags);
  return vec4<f32>(pic.rgb, 1.0);
}
`;

  function ensureStreamLayerPipe(st) {
    if (st.streamLayerPipe) return st.streamLayerPipe;
    const mod = st.device.createShaderModule({ label: 'invar-stream-layer', code: STREAM_LAYER_WGSL });
    const stageFrag = typeof GPUShaderStage !== 'undefined' ? GPUShaderStage.FRAGMENT : 0x2;
    const bgl = st.device.createBindGroupLayout({
      entries: [
        { binding: 0, visibility: stageFrag, buffer: { type: 'uniform' } },
        { binding: 1, visibility: stageFrag, texture: { sampleType: 'float' } },
        { binding: 2, visibility: stageFrag, sampler: { type: 'filtering' } },
      ],
    });
    const pipe = st.device.createRenderPipeline({
      layout: st.device.createPipelineLayout({ bindGroupLayouts: [bgl] }),
      vertex: { module: mod, entryPoint: 'vs_main' },
      fragment: { module: mod, entryPoint: 'fs_main', targets: [{ format: st.surfFmt }] },
      primitive: { topology: 'triangle-list' },
    });
    const ubo = st.device.createBuffer({
      size: 16,
      usage: WGPU_BUF_UNIFORM | WGPU_BUF_COPY_DST,
    });
    const sampler = st.device.createSampler({
      magFilter: 'linear',
      minFilter: 'linear',
      addressModeU: 'clamp-to-edge',
      addressModeV: 'clamp-to-edge',
    });
    st.streamLayerPipe = { pipe, bgl, ubo, sampler, uboF32: new Float32Array(4) };
    return st.streamLayerPipe;
  }

  function wgpuDrawStreamLayer(s, v, targetW, targetH, wantP3Override) {
    const st = B.wgpuState;
    if (!st || st.lost || !s || !s.shown || !v || v.closed || !v.el || v.ctx2d || v.gl2) return false;
    if (!(targetW > 0 && targetH > 0)) return false;
    const maxDim = (st.device.limits && st.device.limits.maxTextureDimension2D) || 8192;
    const dw = Math.min(targetW | 0, maxDim);
    const dh = Math.min(targetH | 0, maxDim);
    if (s.uploadedGen !== s.shownGen || !s.wgpuTex || !s.wgpuView) {
      if (!wgpuUploadStream(s, null, true)) return false;
      s.uploadedGen = s.shownGen;
    }
    const wantP3 = wantP3Override !== undefined ? !!wantP3Override : !!(B.surfaceGamutP3 && B.surfaceGamutP3());
    const wantCs = wantP3 ? 'display-p3' : 'srgb';
    try {
      if (!v.wgpuCtx) {
        v.wgpuCtx = v.el.getContext('webgpu');
        if (!v.wgpuCtx) return false;
      }
      if (v.el.width !== dw) v.el.width = dw;
      if (v.el.height !== dh) v.el.height = dh;
      if (v.wgpuDeviceGen !== st.gen || v.wgpuColorSpace !== wantCs) {
        const cfg = { device: st.device, format: st.surfFmt, alphaMode: 'opaque', usage: WGPU_TEX_RENDER };
        if (wantP3) cfg.colorSpace = 'display-p3';
        try {
          v.wgpuCtx.configure(cfg);
        } catch {
          delete cfg.colorSpace;
          v.wgpuCtx.configure(cfg);
        }
        v.wgpuDeviceGen = st.gen;
        v.wgpuColorSpace = cfg.colorSpace || 'srgb';
      }
      const sl = ensureStreamLayerPipe(st);
      if (s.slBgView !== s.wgpuView || s.slBgGen !== st.gen) {
        s.slBg = st.device.createBindGroup({
          layout: sl.bgl,
          entries: [
            { binding: 0, resource: { buffer: sl.ubo } },
            { binding: 1, resource: s.wgpuView },
            { binding: 2, resource: sl.sampler },
          ],
        });
        s.slBgView = s.wgpuView;
        s.slBgGen = st.gen;
      }
      const surfP3 = v.wgpuColorSpace === 'display-p3' ? 1 : 0;
      const texP3 = s.gamutP3 ? 1 : 0;
      let gf = surfP3;
      if (texP3 && !surfP3) gf |= 2;
      else if (!texP3 && surfP3) gf |= 4;
      sl.uboF32[0] = 1 / dw;
      sl.uboF32[1] = 1 / dh;
      sl.uboF32[2] = gf;
      sl.uboF32[3] = 0;
      st.queue.writeBuffer(sl.ubo, 0, sl.uboF32);
      const dstTex = v.wgpuCtx.getCurrentTexture();
      const enc = st.device.createCommandEncoder();
      const pass = enc.beginRenderPass({
        colorAttachments: [{
          view: dstTex.createView(),
          loadOp: 'clear',
          clearValue: { r: 0, g: 0, b: 0, a: 1 },
          storeOp: 'store',
        }],
      });
      pass.setViewport(0, 0, dw, dh, 0, 1);
      pass.setPipeline(sl.pipe);
      pass.setBindGroup(0, s.slBg);
      pass.draw(3, 1, 0, 0);
      pass.end();
      st.queue.submit([enc.finish()]);
      v.info[3] = s.wgpuW;
      v.info[4] = s.wgpuH;
      v.drawnGen = s.shownGen;
      return true;
    } catch (e) {
      if (H && H.log) H.log('invar wgpuDrawStreamLayer error: ' + (e && e.message ? e.message : String(e)));
      return false;
    }
  }

  function wgpuPutGlyph(x, y, img) {
    const st = B.wgpuState;
    if (!st || st.lost || !st.atlasTex || !img) return false;
    const pw = img.width | 0, ph = img.height | 0;
    if (!(pw > 0 && ph > 0)) return false;
    const src = img.data;
    const buf = new Uint8Array(pw * ph * 4);
    for (let i = 0; i < buf.length; i += 4) {
      const a = src[i + 3];
      if (a === 255) {
        buf[i] = src[i]; buf[i + 1] = src[i + 1]; buf[i + 2] = src[i + 2]; buf[i + 3] = 255;
      } else if (a > 0) {
        buf[i] = ((src[i] * a + 127) / 255) | 0;
        buf[i + 1] = ((src[i + 1] * a + 127) / 255) | 0;
        buf[i + 2] = ((src[i + 2] * a + 127) / 255) | 0;
        buf[i + 3] = a;
      }
    }
    return wgpuAtlasPut(x, y, pw, ph, buf);
  }

  function wgpuAtlasPut(x, y, w, h, rgba) {
    const st = B.wgpuState;
    if (!st || st.lost || !st.atlasTex) return false;
    const side = st.atlasSide || B.atlasSide || ATLAS;
    const page = Math.floor(y / side);
    if (x < 0 || page < 0 || page >= B.atlasPagesN || x + w > side || y - page * side + h > side) return false;
    try {
      st.queue.writeTexture(
        { texture: st.atlasTex, origin: [x, y - page * side, page] },
        rgba,
        { bytesPerRow: w * 4, rowsPerImage: h },
        [w, h, 1]
      );
      return true;
    } catch {
      return false;
    }
  }

  function wgpuAtlasResizePages(n) {
    const st = B.wgpuState;
    if (!st || st.lost) return false;
    const side = st.atlasSide || B.atlasSide || ATLAS;
    const keep = Math.min(n, B.atlasPagesN);
    const oldTex = st.atlasTex;
    const dev = st.device;
    const hasScopes = typeof dev.pushErrorScope === 'function' && typeof dev.popErrorScope === 'function';
    let scopesPushed = false;
    let next = null;
    try {
      if (hasScopes) {
        dev.pushErrorScope('validation');
        dev.pushErrorScope('out-of-memory');
        dev.pushErrorScope('internal');
        scopesPushed = true;
      }
      next = dev.createTexture({
        size: [side, side, Math.max(1, n)],
        format: 'rgba8unorm',
        usage: WGPU_TEX_BINDING | WGPU_TEX_COPY_DST | WGPU_TEX_COPY_SRC,
      });
      if (oldTex && keep > 0) {
        const enc = dev.createCommandEncoder();
        for (let i = 0; i < keep; i++) {
          enc.copyTextureToTexture(
            { texture: oldTex, origin: [0, 0, i] },
            { texture: next, origin: [0, 0, i] },
            [side, side, 1]
          );
        }
        st.queue.submit([enc.finish()]);
      }
      const nextView = next.createView({ dimension: '2d-array', arrayLayerCount: Math.max(1, n) });
      if (scopesPushed) {
        scopesPushed = false;
        const gen = st.gen;
        const scopePromise = Promise.all([dev.popErrorScope(), dev.popErrorScope(), dev.popErrorScope()]);
        if (oldTex) {
          if (!st.pendingAtlasTexes) st.pendingAtlasTexes = new Set();
          st.pendingAtlasTexes.add(oldTex);
        }
        st.atlasTex = next;
        st.atlasView = nextView;
        st.frameBg = null;
        let scopeSettled = false;
        const rawTo = Number(H.env('INVAR_WEBGPU_TIMEOUT_MS'));
        const scopeTimeoutMs = Number.isFinite(rawTo) && rawTo > 0 ? rawTo : 5000;
        const onScopeFail = (reason) => {
          if (B.stopped || st.lost || B.deviceGen !== gen || B.activeBackendKind !== 'webgpu') return;
          inWin(0, () => fallbackToWebGL2(reason, true));
        };
        let scopeTimer = setTimeout(() => {
          if (st.frameScopeTimers) st.frameScopeTimers.delete(scopeTimer);
          scopeTimer = 0;
          if (scopeSettled) return;
          scopeSettled = true;
          H.log('invar webgpu atlas resize scope timed out');
          onScopeFail('wgpu-atlas-resize-timeout');
        }, scopeTimeoutMs);
        if (st.frameScopeTimers) st.frameScopeTimers.add(scopeTimer);
        const clearScopeTimer = () => {
          if (scopeTimer) {
            const tid = scopeTimer;
            scopeTimer = 0;
            if (st.frameScopeTimers) st.frameScopeTimers.delete(tid);
            clearTimeout(tid);
          }
        };
        scopePromise.then((errs) => {
          if (scopeSettled) return;
          scopeSettled = true;
          clearScopeTimer();
          if (B.stopped || st.lost || B.deviceGen !== gen || B.activeBackendKind !== 'webgpu') return;
          const hit = errs.find(Boolean);
          if (hit) {
            H.log('invar webgpu atlas resize scope error: ' + (hit.message || hit));
            onScopeFail('wgpu-atlas-resize-error');
            return;
          }
          if (oldTex) {
            if (st.pendingAtlasTexes) st.pendingAtlasTexes.delete(oldTex);
            try { oldTex.destroy(); } catch {}
          }
        }, (err) => {
          if (scopeSettled) return;
          scopeSettled = true;
          clearScopeTimer();
          H.log('invar webgpu atlas resize scope rejected: ' + err);
          onScopeFail('wgpu-scope-rejected');
        });
        return true;
      }
      if (oldTex) { try { oldTex.destroy(); } catch {} }
      st.atlasTex = next;
      st.atlasView = nextView;
      st.frameBg = null;
      return true;
    } catch {
      if (scopesPushed) {
        Promise.all([dev.popErrorScope(), dev.popErrorScope(), dev.popErrorScope()]).catch(() => {});
      }
      if (next) { try { next.destroy(); } catch {} }
      return false;
    }
  }

  function wgpuHalfToFloat(h) {
    const s = (h & 0x8000) ? -1 : 1;
    const e = (h >> 10) & 0x1f;
    const m = h & 0x03ff;
    if (e === 0) return s * Math.pow(2, -14) * (m / 1024);
    if (e === 31) return m ? NaN : s * Infinity;
    return s * Math.pow(2, e - 15) * (1 + m / 1024);
  }

  async function wgpuReadTextureRgbaAsync(tex, w, h, swapRB, isF16, srcView = null, srcFmt = null) {
    const st = B.wgpuState;
    if (!st || st.lost || !tex || !(w > 0 && h > 0)) return null;
    const gen = B.deviceGen;
    const bpp = isF16 ? 8 : 4;
    const srcRowBytes = w * bpp;
    const dstRowBytes = w * 4;
    const bytesPerRow = Math.ceil(srcRowBytes / 256) * 256;
    const total = bytesPerRow * h;
    const staging = st.device.createBuffer({
      size: total,
      usage: WGPU_BUF_MAP_READ | WGPU_BUF_COPY_DST,
    });
    let tmpCopyTex = null;
    try {
      const enc = st.device.createCommandEncoder();
      let copySrcTex = tex;
      if (srcView && srcFmt && st.blitIntoView) {
        tmpCopyTex = st.device.createTexture({
          size: [w, h, 1],
          format: srcFmt,
          usage: WGPU_TEX_RENDER | WGPU_TEX_COPY_SRC,
        });
        st.blitIntoView(enc, srcView, tmpCopyTex.createView(), srcFmt, w, h, 0, 0);
        copySrcTex = tmpCopyTex;
      }
      enc.copyTextureToBuffer(
        { texture: copySrcTex },
        { buffer: staging, bytesPerRow, rowsPerImage: h },
        [w, h, 1]
      );
      st.queue.submit([enc.finish()]);
      await staging.mapAsync(WGPU_MAP_READ);
      if (B.deviceGen !== gen || !B.wgpuState || B.wgpuState.lost) {
        try { staging.unmap(); } catch {}
        return null;
      }
      const rawBuf = staging.getMappedRange();
      const out = new Uint8Array(dstRowBytes * h);
      if (isF16) {
        const u16 = new Uint16Array(rawBuf);
        const rowU16 = bytesPerRow >> 1;
        for (let y = 0; y < h; y++) {
          const srcOff = y * rowU16;
          const dstOff = y * dstRowBytes;
          for (let i = 0; i < dstRowBytes; i++) {
            const v = wgpuHalfToFloat(u16[srcOff + i]);
            out[dstOff + i] = !(v > 0) ? 0 : (v >= 1 ? 255 : Math.round(v * 255));
          }
        }
      } else {
        const mapped = new Uint8Array(rawBuf);
        for (let y = 0; y < h; y++) {
          const srcOff = y * bytesPerRow;
          const dstOff = y * dstRowBytes;
          if (swapRB) {
            for (let x = 0; x < dstRowBytes; x += 4) {
              out[dstOff + x] = mapped[srcOff + x + 2];
              out[dstOff + x + 1] = mapped[srcOff + x + 1];
              out[dstOff + x + 2] = mapped[srcOff + x];
              out[dstOff + x + 3] = mapped[srcOff + x + 3];
            }
          } else {
            out.set(mapped.subarray(srcOff, srcOff + dstRowBytes), dstOff);
          }
        }
      }
      staging.unmap();
      return { w, h, px: out };
    } catch {
      return null;
    } finally {
      try { if (tmpCopyTex) tmpCopyTex.destroy(); } catch {}
      try { staging.destroy(); } catch {}
    }
  }

  function createWebGPUBackend(probe) {
    const { adapter, device, coreMod, surfFmt } = probe;
    const basicMod = coreMod;
    let fullCoreMod = null;
    let fullCoreValidState = 'idle';
    let fullCoreValidPromise = null;
    let mipMod = null, postMod = null, adMod = null, meshMod = null, rectMod = null, glyphMod = null, blitMod = null;
    const ensureBlitMod = () => {
      if (!blitMod) blitMod = device.createShaderModule({ label: 'invar-blit', code: WGPU_BLIT_WGSL });
      return blitMod;
    };
    const ensureMipMod = () => {
      if (!mipMod) mipMod = device.createShaderModule({ label: 'invar-mip', code: WGPU_MIP_WGSL });
      return mipMod;
    };
    const ensurePostMod = () => {
      if (!postMod) postMod = device.createShaderModule({ label: 'invar-post', code: WGPU_POST_WGSL });
      return postMod;
    };
    const ensureAdMod = () => {
      if (!adMod) adMod = device.createShaderModule({ label: 'invar-ad', code: WGPU_AD_WGSL });
      return adMod;
    };
    const ensureMeshMod = () => {
      if (!meshMod) meshMod = device.createShaderModule({ label: 'invar-mesh', code: WGPU_MESH_WGSL });
      return meshMod;
    };
    const ensureRectMod = () => {
      if (!rectMod) rectMod = device.createShaderModule({ label: 'invar-rect', code: WGPU_RECT_WGSL });
      return rectMod;
    };
    const ensureGlyphMod = () => {
      if (!glyphMod) glyphMod = device.createShaderModule({ label: 'invar-glyph', code: WGPU_GLYPH_WGSL });
      return glyphMod;
    };
    const queue = device.queue;
    const lim = device.limits || {};
    const uboAlign = Math.max(256, lim.minUniformBufferOffsetAlignment || 256);
    const uboStride = Math.ceil(624 / uboAlign) * uboAlign;
    const uboFloats = uboStride / 4;
    const postUboStride = Math.ceil(176 / uboAlign) * uboAlign;
    const postUboFloats = postUboStride / 4;
    const adUboStride = Math.ceil(80 / uboAlign) * uboAlign;
    const adUboFloats = adUboStride / 4;
    const meshUboStride = Math.ceil(96 / uboAlign) * uboAlign;
    const meshUboFloats = meshUboStride / 4;
    const blitUboStride = Math.ceil(16 / uboAlign) * uboAlign;
    const blitUboFloats = blitUboStride / 4;
    const blurCsUboStride = Math.ceil(80 / uboAlign) * uboAlign;
    const blurCsUboFloats = blurCsUboStride / 4;
    const cullUboStride = Math.ceil(64 / uboAlign) * uboAlign;
    const cullUboFloats = cullUboStride / 4;
    const maxStorageBytes = Math.min(lim.maxStorageBufferBindingSize || (128 * 1024 * 1024), lim.maxBufferSize || (256 * 1024 * 1024));

    const linearClamp = device.createSampler({
      magFilter: 'linear', minFilter: 'linear', mipmapFilter: 'linear',
      addressModeU: 'clamp-to-edge', addressModeV: 'clamp-to-edge',
    });
    const bglFrame = device.createBindGroupLayout({
      entries: [
        { binding: 0, visibility: 0x3 /* VERTEX | FRAGMENT */, buffer: { type: 'uniform', hasDynamicOffset: true, minBindingSize: 624 } },
        { binding: 1, visibility: 0x1 /* VERTEX */, buffer: { type: 'read-only-storage' } },
        { binding: 2, visibility: 0x2 /* FRAGMENT */, texture: { sampleType: 'float', viewDimension: '2d-array' } },
        { binding: 3, visibility: 0x2 /* FRAGMENT */, sampler: { type: 'filtering' } },
        { binding: 4, visibility: 0x1 /* VERTEX */, buffer: { type: 'read-only-storage' } },
      ],
    });
    const bglImg = device.createBindGroupLayout({
      entries: [
        { binding: 0, visibility: 0x2 /* FRAGMENT */, texture: { sampleType: 'float', viewDimension: '2d' } },
        { binding: 1, visibility: 0x2 /* FRAGMENT */, sampler: { type: 'filtering' } },
      ],
    });
    const bglOpt = device.createBindGroupLayout({
      entries: [
        { binding: 0, visibility: 0x3 /* VERTEX | FRAGMENT */, texture: { sampleType: 'float', viewDimension: '2d' } },
        { binding: 1, visibility: 0x3 /* VERTEX | FRAGMENT */, texture: { sampleType: 'float', viewDimension: '2d' } },
        { binding: 2, visibility: 0x3 /* VERTEX | FRAGMENT */, texture: { sampleType: 'float', viewDimension: '2d' } },
        { binding: 3, visibility: 0x3 /* VERTEX | FRAGMENT */, sampler: { type: 'filtering' } },
      ],
    });
    const pipelineLayout = device.createPipelineLayout({ bindGroupLayouts: [bglFrame, bglImg, bglOpt] });

    const bglPost = device.createBindGroupLayout({
      entries: [
        { binding: 0, visibility: 0x2, buffer: { type: 'uniform', hasDynamicOffset: true, minBindingSize: 176 } },
        { binding: 1, visibility: 0x2, texture: { sampleType: 'float', viewDimension: '2d' } },
        { binding: 2, visibility: 0x2, texture: { sampleType: 'float', viewDimension: '2d' } },
        { binding: 3, visibility: 0x2, texture: { sampleType: 'float', viewDimension: '2d' } },
        { binding: 4, visibility: 0x2, texture: { sampleType: 'float', viewDimension: '2d' } },
        { binding: 5, visibility: 0x2, sampler: { type: 'filtering' } },
      ],
    });
    const postLayout = device.createPipelineLayout({ bindGroupLayouts: [bglPost] });

    const bglAd = device.createBindGroupLayout({
      entries: [
        { binding: 0, visibility: 0x2, buffer: { type: 'uniform', hasDynamicOffset: true, minBindingSize: 80 } },
        { binding: 1, visibility: 0x2, texture: { sampleType: 'float', viewDimension: '2d' } },
        { binding: 2, visibility: 0x2, texture: { sampleType: 'float', viewDimension: '2d' } },
        { binding: 3, visibility: 0x2, texture: { sampleType: 'float', viewDimension: '2d' } },
        { binding: 4, visibility: 0x2, sampler: { type: 'filtering' } },
      ],
    });
    const adLayout = device.createPipelineLayout({ bindGroupLayouts: [bglAd] });

    const bglMesh = device.createBindGroupLayout({
      entries: [
        { binding: 0, visibility: 0x3, buffer: { type: 'uniform', hasDynamicOffset: true, minBindingSize: 96 } },
        { binding: 1, visibility: 0x2, texture: { sampleType: 'float', viewDimension: '2d' } },
        { binding: 2, visibility: 0x2, texture: { sampleType: 'float', viewDimension: '2d' } },
        { binding: 3, visibility: 0x2, sampler: { type: 'filtering' } },
      ],
    });
    const meshLayout = device.createPipelineLayout({ bindGroupLayouts: [bglMesh] });

    const mipBgl = device.createBindGroupLayout({
      entries: [
        { binding: 0, visibility: 0x2, texture: { sampleType: 'float', viewDimension: '2d' } },
        { binding: 1, visibility: 0x2, sampler: { type: 'filtering' } },
      ],
    });
    const mipLayout = device.createPipelineLayout({ bindGroupLayouts: [mipBgl] });
    const mipPipelines = new Map();

    const bglBlit = device.createBindGroupLayout({
      entries: [
        { binding: 0, visibility: 0x2, buffer: { type: 'uniform', hasDynamicOffset: true, minBindingSize: 16 } },
        { binding: 1, visibility: 0x2, texture: { sampleType: 'float', viewDimension: '2d' } },
      ],
    });
    const blitLayout = device.createPipelineLayout({ bindGroupLayouts: [bglBlit] });
    const blitPipelines = new Map();

    const standTex = device.createTexture({
      size: [1, 1, 1],
      format: 'rgba8unorm',
      usage: WGPU_TEX_BINDING | WGPU_TEX_COPY_DST,
    });
    queue.writeTexture({ texture: standTex }, new Uint8Array(4), { bytesPerRow: 4, rowsPerImage: 1 }, [1, 1, 1]);
    const standView = standTex.createView();
    const standImgBg = device.createBindGroup({
      layout: bglImg,
      entries: [
        { binding: 0, resource: standView },
        { binding: 1, resource: linearClamp },
      ],
    });
    const standOptBg = device.createBindGroup({
      layout: bglOpt,
      entries: [
        { binding: 0, resource: standView },
        { binding: 1, resource: standView },
        { binding: 2, resource: standView },
        { binding: 3, resource: linearClamp },
      ],
    });

    const atlasPages = Math.max(1, B.atlasPagesN);
    const max3d = lim.maxTextureDimension3D | 0;
    let chosenAtlasSide = 0;
    let atlasTex = null;
    if (probe.atlasTex && probe.atlasPages === atlasPages && probe.atlasSide > 0) {
      atlasTex = probe.atlasTex;
      chosenAtlasSide = probe.atlasSide;
    } else {
      if (probe.atlasTex) { try { probe.atlasTex.destroy(); } catch {} }
      const initialAtlasSide = probe.atlasSide || B.atlasSideInitial(ATLAS, lim.maxTextureDimension2D | 0);
      chosenAtlasSide = initialAtlasSide;
      let lastAtlasErr = null;
      while (chosenAtlasSide > 0) {
        try {
          atlasTex = device.createTexture({
            size: [chosenAtlasSide, chosenAtlasSide, atlasPages],
            format: 'rgba8unorm',
            usage: WGPU_TEX_BINDING | WGPU_TEX_COPY_DST | WGPU_TEX_COPY_SRC,
          });
          break;
        } catch (err) {
          lastAtlasErr = err;
          chosenAtlasSide = B.atlasSideFallback(chosenAtlasSide, max3d);
        }
      }
      if (!atlasTex) {
        throw lastAtlasErr || new Error('WebGPU atlas allocation failed');
      }
      if (chosenAtlasSide !== initialAtlasSide) {
        H.log('invar webgpu atlas fallback side=' + chosenAtlasSide + ' (initial=' + initialAtlasSide + ' max3d=' + max3d + ')');
      }
    }
    B.setAtlasSide(chosenAtlasSide);
    const atlasView = atlasTex.createView({ dimension: '2d-array', arrayLayerCount: atlasPages });

    let instBufBytes = 4096 * INST * 4;
    if (instBufBytes > maxStorageBytes) instBufBytes = Math.floor(maxStorageBytes / (INST * 4)) * (INST * 4);
    let instBuf = device.createBuffer({ size: Math.max(INST * 4 * 16, instBufBytes), usage: WGPU_BUF_STORAGE | WGPU_BUF_COPY_DST });
    const cullDummyIdxBuf = device.createBuffer({ size: 16, usage: WGPU_BUF_STORAGE | WGPU_BUF_COPY_DST });

    const maxUboBufBytes = lim.maxBufferSize || (256 * 1024 * 1024);
    let uboCapSlots = Math.min(512, Math.max(16, Math.floor(maxUboBufBytes / uboStride)));
    let uboBuf = device.createBuffer({ size: uboCapSlots * uboStride, usage: WGPU_BUF_UNIFORM | WGPU_BUF_COPY_DST });
    let uboCpu = new Float32Array(uboCapSlots * uboFloats);
    let uboI32 = new Int32Array(uboCpu.buffer);

    let postUboCap = 256;
    let postUboBuf = device.createBuffer({ size: postUboCap * postUboStride, usage: WGPU_BUF_UNIFORM | WGPU_BUF_COPY_DST });
    let postUboCpu = new Float32Array(postUboCap * postUboFloats);

    let adUboCap = 128;
    let adUboBuf = device.createBuffer({ size: adUboCap * adUboStride, usage: WGPU_BUF_UNIFORM | WGPU_BUF_COPY_DST });
    let adUboCpu = new Float32Array(adUboCap * adUboFloats);

    let meshUboCap = 128;
    let meshUboBuf = device.createBuffer({ size: meshUboCap * meshUboStride, usage: WGPU_BUF_UNIFORM | WGPU_BUF_COPY_DST });
    let meshUboCpu = new Float32Array(meshUboCap * meshUboFloats);

    let blitUboCap = 64;
    let blitUboBuf = device.createBuffer({ size: blitUboCap * blitUboStride, usage: WGPU_BUF_UNIFORM | WGPU_BUF_COPY_DST });
    let blitUboI32 = new Int32Array(blitUboCap * blitUboFloats);

    const imgBgCache = new WeakMap();

    const st = {
      adapter, device, queue, surfFmt, coreMod, atlasSide: chosenAtlasSide,
      linearClamp, bglFrame, bglImg, bglOpt, pipelineLayout,
      bglPost, postLayout, bglAd, adLayout, bglMesh, meshLayout,
      mipBgl, mipPipelines, getMipPipeline: null,
      bglBlit, blitLayout, blitPipelines, blitIntoView: null,
      standTex, standView, standImgBg, standOptBg,
      atlasTex, atlasView,
      instBuf, instBufBytes, maxStorageBytes,
      instShadowU32: null, instShadowI32: null, instShadowF32: null, instShadowN: -1, instShadowWin: null, instShadowValid: false, instShadowF32Ref: null, instShadowF32Gen: -1,
      uboAlign, uboStride, uboFloats, uboCapSlots, maxUboBufBytes, uboBuf, uboCpu, uboI32,
      uboShadowU32: null, uboShadowLen: 0, uboShadowWin: null, uboShadowValid: false,
      postUboStride, postUboFloats, postUboCap, postUboBuf, postUboCpu,
      adUboStride, adUboFloats, adUboCap, adUboBuf, adUboCpu,
      meshUboStride, meshUboFloats, meshUboCap, meshUboBuf, meshUboCpu,
      blitUboStride, blitUboFloats, blitUboCap, blitUboBuf, blitUboI32,
      blurCsUboStride, blurCsUboFloats, blurCsUboCap: 0, blurCsUboBuf: null, blurCsUboCpu: null, blurCsUboU32: null,
      blurCsMod: null, bglBlurCs: null, blurCsLayout: null,
      blurCsPipes: null, blurCsReady: false, blurCsCompiling: false, blurCsFailed: false,
      cullDummyIdxBuf,
      cullUboStride, cullUboFloats, cullUboCap: 0, cullUboBuf: null, cullUboCpu: null, cullUboU32: null,
      cullUboShadowU32: null, cullUboShadowLen: 0, cullUboShadowWin: null, cullUboShadowValid: false,
      cullIdxBuf: null, cullIdxCap: 0,
      wgCountsBuf: null, wgOffsetsBuf: null, cullWgCap: 0,
      indirectBuf: null, indirectCap: 0,
      cullCsMod: null, bglCullCs: null, cullCsLayout: null, cullCsPipes: null,
      cullCsReady: false, cullCsCompiling: false, cullCsFailed: false,
      cullBg: null,
      cullRenderPipes: new Map(), cullRenderPending: new Set(), cullRenderFailed: new Set(),
      meshVbo: null, meshVboBytes: 0, meshIbo: null, meshIboBytes: 0,
      frameBg: null,
      pipelines: new Map(),
      pipeArr: new Array(512),
      fastPipes: new Map(),
      postPipes: new Map(),
      adPipes: new Map(),
      meshPipes: new Map(),
      pipelinePromises: new Map(),
      pipelineJobs: new Map(),
      pipelineQueue: [],
      pipelineWaiters: new Set(),
      pipelineInFlight: 0,
      glassAwaited,
      glassFailed: new Set(),
      prewarmStarted: false,
      prewarmTimer: 0,
      frameScopeTimers: new Set(),
      fullCoreTimer: 0,
      fullCoreCancel: null,
      pendingMipmaps: [],
      pendingMipTex: new Set(),
      mipBaseOnlyTex: new Set(),
      mipmapFlushScheduled: false,
      cancelPendingMipmap: (tex) => {
        if (!tex) return;
        if (st.pendingMipTex) st.pendingMipTex.delete(tex);
        if (st.mipBaseOnlyTex) st.mipBaseOnlyTex.delete(tex);
        if (!st.pendingMipmaps || st.pendingMipmaps.length === 0) return;
        for (let i = st.pendingMipmaps.length - 1; i >= 0; i--) {
          if (st.pendingMipmaps[i].tex === tex) st.pendingMipmaps.splice(i, 1);
        }
      },
      lost: false,
      gen: B.deviceGen,
    };

    function getImgBg(view) {
      if (!view) return st.standImgBg;
      let bg = imgBgCache.get(view);
      if (!bg) {
        bg = device.createBindGroup({
          layout: bglImg,
          entries: [
            { binding: 0, resource: view },
            { binding: 1, resource: linearClamp },
          ],
        });
        imgBgCache.set(view, bg);
      }
      return bg;
    }

    const optBgCache = new WeakMap();
    const postBgCache = new WeakMap();
    const adBgCache = new WeakMap();
    const blitBgCache = new WeakMap();
    const blurCsBgCache = new WeakMap();

    function wmGetOrCreate(root, keys, factory) {
      let cur = root;
      for (let i = 0; i < keys.length - 1; i++) {
        let nxt = cur.get(keys[i]);
        if (!nxt) { nxt = new WeakMap(); cur.set(keys[i], nxt); }
        cur = nxt;
      }
      const last = keys[keys.length - 1];
      let val = cur.get(last);
      if (!val) {
        val = factory();
        cur.set(last, val);
      }
      return val;
    }

    function makeOptBg(bdView, adView, veilView) {
      const b = bdView || st.standView;
      const a = adView || st.standView;
      const v = veilView || st.standView;
      if (b === st.standView && a === st.standView && v === st.standView) return st.standOptBg;
      return wmGetOrCreate(optBgCache, [b, a, v], () => device.createBindGroup({
        layout: bglOpt,
        entries: [
          { binding: 0, resource: b },
          { binding: 1, resource: a },
          { binding: 2, resource: v },
          { binding: 3, resource: linearClamp },
        ],
      }));
    }

    function ensureFrameBg() {
      if (!st.frameBg) {
        st.frameBg = device.createBindGroup({
          layout: bglFrame,
          entries: [
            { binding: 0, resource: { buffer: st.uboBuf, offset: 0, size: 624 } },
            { binding: 1, resource: { buffer: st.instBuf } },
            { binding: 2, resource: st.atlasView },
            { binding: 3, resource: st.linearClamp },
            { binding: 4, resource: { buffer: st.cullIdxBuf || st.cullDummyIdxBuf } },
          ],
        });
      }
      return st.frameBg;
    }

    function ensureInstCapacity(countPlusOne) {
      const need = countPlusOne * INST * 4;
      if (need > st.maxStorageBytes) return false;
      if (need <= st.instBufBytes) return true;
      let nextBytes = st.instBufBytes;
      while (nextBytes < need) nextBytes = Math.min(st.maxStorageBytes, nextBytes * 2);
      if (nextBytes < need) return false;
      try { st.instBuf.destroy(); } catch {}
      st.instBufBytes = nextBytes;
      st.instBuf = device.createBuffer({ size: nextBytes, usage: WGPU_BUF_STORAGE | WGPU_BUF_COPY_DST });
      st.frameBg = null;
      st.cullBg = null;
      invalidateInstShadow(st);
      return true;
    }

    function ensureUboCapacity(slotsNeeded) {
      if (slotsNeeded <= st.uboCapSlots) return true;
      const needBytes = slotsNeeded * st.uboStride;
      if (needBytes > st.maxUboBufBytes) return false;
      let nextSlots = st.uboCapSlots;
      while (nextSlots < slotsNeeded) nextSlots *= 2;
      if (nextSlots * st.uboStride > st.maxUboBufBytes) {
        nextSlots = Math.floor(st.maxUboBufBytes / st.uboStride);
      }
      if (nextSlots < slotsNeeded) return false;
      try { st.uboBuf.destroy(); } catch {}
      st.uboCapSlots = nextSlots;
      st.uboBuf = device.createBuffer({ size: nextSlots * st.uboStride, usage: WGPU_BUF_UNIFORM | WGPU_BUF_COPY_DST });
      const nextCpu = new Float32Array(nextSlots * st.uboFloats);
      nextCpu.set(st.uboCpu);
      st.uboCpu = nextCpu;
      st.uboI32 = new Int32Array(nextCpu.buffer);
      st.frameBg = null;
      invalidateUboShadow(st);
      return true;
    }

    const WGPU_SHORT_CLIP_MASK = (1 << 0) | (1 << 1) | (1 << 2) | (1 << 5) | (1 << 6) | (1 << 7) | (1 << 11) | (1 << 13) | (1 << 16) | (1 << 20) | (1 << 21);

    function plainClipArr(arr, o, sc) {
      if (arr[o + 44] !== 0 || arr[o + 45] !== 0 || arr[o + 46] !== 0 || arr[o + 47] !== 0) return false;
      if (arr[o + 24] === 0 && arr[o + 25] === 0 && arr[o + 26] === 0 && arr[o + 27] === 0) return true;
      const kind = arr[o + 5];
      const box = kind === 0 || kind === 16;
      if ((!box && kind !== 1 && kind !== 11) || arr[o + 20] !== 0 || arr[o + 23] !== 0 ||
          (kind === 0 && arr[o + 22] !== 0) || arr[o + 32] !== 0 || arr[o + 35] !== 0 ||
          !(sc >= 0.25 && sc <= 16)) return false;
      const x = arr[o], y = arr[o + 1], w = arr[o + 2], h = arr[o + 3];
      const x0 = arr[o + 60], y0 = arr[o + 61], x1 = arr[o + 62], y1 = arr[o + 63];
      if (!(w > 0 && h > 0 && x0 < x1 && y0 < y1 &&
            x >= -32768 && y >= -32768 && x + w <= 32768 && y + h <= 32768 &&
            x0 >= -32768 && y0 >= -32768 && x1 <= 32768 && y1 <= 32768)) return false;
      const grow = (box ? 1 : 0) + 0.5 / sc + 0.125;
      const left = x - x0 - grow, top = y - y0 - grow;
      const right = x1 - (x + w) - grow, bottom = y1 - (y + h) - grow;
      const band = 1 + 2 / sc;
      for (let i = 0; i < 4; i++) {
        const r = arr[o + 24 + i];
        if (r === 0) continue;
        const R = 1.25 * r;
        if (!(R > 0 && R <= 32768 && arr[o + 28 + i] === 1)) return false;
        const a = i === 0 || i === 3 ? left : right, b = i < 2 ? top : bottom;
        if (a > R || b > R) continue;
        const dx = Math.max(R - a, 0), dy = Math.max(R - b, 0);
        if (!(R > band && dx * dx + dy * dy < (R - band) * (R - band))) return false;
      }
      return true;
    }

    function isSimpleRectArr(arr, i) {
      if (!B.fastRectOn) return false;
      const b = i * INST;
      return Math.round(arr[b + 5]) === 0 && arr[b + 6] <= 0 &&
        arr[b + 20] === 0 && arr[b + 21] === 0 && arr[b + 22] === 0 && arr[b + 23] === 0 &&
        arr[b + 24] <= 0 && arr[b + 25] <= 0 && arr[b + 26] <= 0 && arr[b + 27] <= 0 &&
        arr[b + 32] === 0 && arr[b + 4] >= 0 &&
        arr[b + 36] === 0 && arr[b + 37] === 0 && arr[b + 38] === 0 && arr[b + 39] === 0 &&
        arr[b + 44] === 0 && arr[b + 45] === 0 && arr[b + 46] === 0 && arr[b + 47] === 0 &&
        arr[b + 53] === 0 && arr[b + 55] === 0 && arr[b + 57] === 0 && arr[b + 59] === 0;
    }

    function isRedundantClearRectArr(arr, i, cw, ch, cr, cg, cb) {
      if (!(cw > 0 && ch > 0)) return false;
      const b = i * INST;
      return Math.round(arr[b + 5]) === 0 && arr[b + 2] > 0 && arr[b + 3] > 0 && arr[b + 4] === 0 && arr[b + 6] <= 0 &&
        arr[b + 20] === 0 && arr[b + 21] === 0 && arr[b + 22] === 0 && arr[b + 23] === 0 &&
        arr[b + 24] <= 0 && arr[b + 25] <= 0 && arr[b + 26] <= 0 && arr[b + 27] <= 0 &&
        arr[b + 32] === 0 &&
        arr[b + 36] === 0 && arr[b + 37] === 0 && arr[b + 38] === 0 && arr[b + 39] === 0 &&
        arr[b + 44] === 0 && arr[b + 45] === 0 && arr[b + 46] === 0 && arr[b + 47] === 0 &&
        arr[b + 53] === 0 && arr[b + 55] === 0 && arr[b + 57] === 0 && arr[b + 59] === 0 &&
        arr[b] <= 0 && arr[b + 1] <= 0 && arr[b] + arr[b + 2] >= cw && arr[b + 1] + arr[b + 3] >= ch &&
        arr[b + 16] <= 0 && arr[b + 17] <= 0 && arr[b + 18] >= cw && arr[b + 19] >= ch &&
        Math.abs(arr[b + 11] - 1) <= 1e-6 &&
        Math.abs(arr[b + 8] - cr) <= 1e-6 && Math.abs(arr[b + 9] - cg) <= 1e-6 && Math.abs(arr[b + 10] - cb) <= 1e-6;
    }

    function computeEffectiveClear(arr, n, tw, th, sc, r, g, b, clearAlpha) {
      let clearR = r, clearG = g, clearB = b, start = 0, usedOpaqueFillClear = false;
      if (n > 0 && clearAlpha === 1 && B.fastRectOn && tw <= 4096 && th <= 4096 &&
          Number.isInteger(sc) && sc >= 1 && sc <= 4 &&
          arr[0] === 0 && arr[1] === 0 && arr[2] * sc === tw && arr[3] * sc === th &&
          arr[11] === 1 && (arr[8] === 0 || arr[8] === 1) &&
          (arr[9] === 0 || arr[9] === 1) && (arr[10] === 0 || arr[10] === 1) &&
          isRedundantClearRectArr(arr, 0, tw / sc, th / sc, arr[8], arr[9], arr[10])) {
        clearR = arr[8];
        clearG = arr[9];
        clearB = arr[10];
        usedOpaqueFillClear = true;
        start = 1;
        while (start < n && isSimpleRectArr(arr, start)) {
          const a = start * INST;
          if (arr[a + 8] !== clearR || arr[a + 9] !== clearG ||
              arr[a + 10] !== clearB || arr[a + 11] !== 1) break;
          start++;
        }
      } else if (clearAlpha >= 1 && sc > 0) {
        const cw = tw / sc, ch = th / sc;
        while (start < n && isRedundantClearRectArr(arr, start, cw, ch, r, g, b)) start++;
      }
      return { clearR, clearG, clearB, start, usedOpaqueFillClear };
    }

    // Only a short, self-contained run of shapes. A nested layer, texture or
    // capture may have work outside its composite, so leave those to renderRegion.
    function plainLayerEndArr(arr, start, n, cull = false) {
      const last = Math.min(n - 1, start + (cull ? CULLED_LAYER_CHILDREN : WGPU_DIRECT_BLUR_CHILDREN) + 1);
      for (let i = start + 1; i <= last; i++) {
        const b = i * INST, kind = Math.round(arr[b + 5]);
        if (kind === 15) {
          // Only culling skips the composite itself. Reuse still applies all
          // current clips and fades, even when they extend beyond the opening.
          // The rounded cut (60-63) only takes away from it.
          if (cull) {
            for (let j = 40; j < 60; j++) if (arr[b + j] !== 0) return -1;
          }
          return i;
        }
        // (one not drawn at all may hold words, shapes and gradients too: they draw nowhere but in the layer)
        const plain = kind === 0 || kind === 2 || (cull && (kind === 1 || kind === 3 || kind === 11 || kind === 16));
        if (!plain || arr[b + 20] !== 0) return -1;
      }
      return -1;
    }

    function matchesWgpuBlur(ww, L, tw, th, sc) {
      const c = ww.blPyCache;
      const curP3 = (B.surfaceGamutP3 && B.surfaceGamutP3()) ? 1 : 0;
      if (!c || c.gamutP3 !== curP3 || c.tw !== tw || c.th !== th || c.sc !== sc || c.sigma !== L.sigma ||
          c.w !== L.w || c.h !== L.h ||
          c.blPyW !== ww.blPyW || c.blPyH !== ww.blPyH || !ww.blPy?.[c.k]?.view ||
          c.k !== blurDownsamplePlan(L.sigma * sc, 3, false).k || c.bits.length !== L.bits.length) return false;
      if (c.px0 === L.px0 && c.py0 === L.py0 && c.pb0 === L.pb0) {
        for (let i = 0; i < c.bits.length; i++) if (c.bits[i] !== L.bits[i]) return false;
        return !st.lost;
      }
      if (H.env('INVAR_BLUR_SHIFT') === '0' || !(sc > 0)) return false;
      const dpx = L.px0 - c.px0, dpy = L.py0 - c.py0, dpb = L.pb0 - c.pb0;
      if (dpb !== -dpy) return false;
      return blurBitsShiftEq(c.bits, L.bits, dpx, dpy, sc) && !st.lost;
    }

    function syncWgpuEnvFlags() {
      B.stripsOn = H.env('INVAR_STRIPS') !== '0';
      B.fastRectOn = H.env('INVAR_FAST_RECT') !== '0';
    }

    function wgpuMinFlat() {
      return H.env('INVAR_STRIPS') === 'pieces' ? 0 : WGPU_MIN_FLAT;
    }

    function isBandableKind0(arr, b, sc, minFlat) {
      if (arr[b + 11] === 0 && arr[b + 6] > 0) return true;
      if (arr[b + 11] > 0 && arr[b + 6] <= 0 &&
          arr[b + 22] === 0 && arr[b + 23] === 0 && arr[b + 32] === 0 &&
          (arr[b + 36] !== 0 || arr[b + 37] !== 0 || arr[b + 38] !== 0 || arr[b + 39] !== 0) &&
          arr[b + 2] > 0 && arr[b + 3] > 0) {
        const area = arr[b + 2] * arr[b + 3] * sc * sc;
        return area >= (minFlat > WGPU_PIECE_COST ? minFlat : WGPU_PIECE_COST);
      }
      return false;
    }

    function canActuallyBandInst(arr, idx, n, sc, tw, th, minFlat, flatReady) {
      if (!B.stripsOn) return false;
      const a = idx * INST;
      if ((arr[a + 20] | 0) !== 0) return false;
      const k0 = Math.round(arr[a + 5]);
      if (k0 !== 2 && !(k0 === 0 && isBandableKind0(arr, a, sc, minFlat))) return false;
      const isSolidFill = k0 === 0 && arr[a + 11] > 0 && arr[a + 6] <= 0;
      if (isSolidFill && !flatReady) return false;
      if (B.f32 === arr) {
        return mbBands(idx, n, sc, 0, 0, tw, th, bandOut, minFlat) >= 0;
      }
      const savedF32 = B.f32;
      try {
        B.f32 = arr;
        return mbBands(idx, n, sc, 0, 0, tw, th, bandOut, minFlat) >= 0;
      } finally {
        B.f32 = savedF32;
      }
    }

    function isInsidePlainClip(arr, b, sc) {
      if (arr[b + 44] !== 0 || arr[b + 45] !== 0 || arr[b + 46] !== 0 || arr[b + 47] !== 0) return false;
      if (arr[b + 24] <= 0 && arr[b + 25] <= 0 && arr[b + 26] <= 0 && arr[b + 27] <= 0) return true;
      if (!(sc > 0 && plainClipArr(arr, b, sc))) return false;
      const k = Math.round(arr[b + 5]);
      const pad = (k === 0 || k === 16 ? 1 : 0) + 1.0 / sc + 0.25;
      const x = arr[b], y = arr[b + 1], w = arr[b + 2], h = arr[b + 3];
      return x - pad >= arr[b + 60] && y - pad >= arr[b + 61] &&
        x + w + pad <= arr[b + 62] && y + h + pad <= arr[b + 63];
    }

    function isFastWgpuRect(arr, b, sc) {
      if (!B.fastRectOn) return false;
      return Math.round(arr[b + 5]) === 0 && arr[b + 6] <= 0 &&
        arr[b + 20] === 0 && arr[b + 21] === 0 && arr[b + 22] === 0 && arr[b + 23] === 0 &&
        arr[b + 32] === 0 &&
        arr[b + 53] === 0 && arr[b + 55] === 0 && arr[b + 57] === 0 && arr[b + 59] === 0 &&
        isInsidePlainClip(arr, b, sc);
    }

    function isSimpleGlyph(arr, b, sc) {
      return Math.round(arr[b + 5]) === 1 && (arr[b + 20] | 0) === 0 &&
        arr[b + 4] <= 0.5 && arr[b + 6] === 0 && arr[b + 23] >= 0 &&
        arr[b + 32] === 0 &&
        arr[b + 53] === 0 && arr[b + 55] === 0 && arr[b + 57] === 0 && arr[b + 59] === 0 &&
        isInsidePlainClip(arr, b, sc);
    }

    // Only the full shader without SHORT_CLIP draws a popover's arrow shadow.
    function hasShadowArrow(arr, b, kind) {
      return kind === 2 && arr[b + 20] <= -2.5;
    }

    function needsFullCoreForInst(arr, b, kind) {
      if (!WGPU_BASIC_KIND_SET.has(kind)) return true;
      if (hasShadowArrow(arr, b, kind)) return true;
      if (arr[b + 23] < 0) return true;
      if (kind === 11 && arr[b + 23] !== 0) return true;
      return false;
    }

    function isBasicMultiKind(arr, b, kind) {
      if (kind !== 0 && kind !== 1 && kind !== 3 && kind !== 11 && kind !== 16) return false;
      if (arr[b + 23] < 0) return false;
      if (needsFullCoreForInst(arr, b, kind)) return false;
      return true;
    }

    function instStructurallySame(oldArr, newArr, idx, n, sc, W, Hh, sb, minFlat, curFlatReady) {
      const off = idx * INST;
      // 1) kind exact equality (catches NaN / kind switch / kind===12 continuation)
      if (oldArr[off + 5] !== newArr[off + 5]) return false;
      const kind = Math.round(oldArr[off + 5]);
      // 2) Compare the whole slot, including gradient and shadow payloads.
      if (oldArr[off + 20] !== newArr[off + 20]) return false;
      const tid = instTid(oldArr, off) | 0;
      // 3) adaptive / veil sign & veil enable equality
      const oldNeg23 = oldArr[off + 23] < 0;
      const newNeg23 = newArr[off + 23] < 0;
      if (oldNeg23 !== newNeg23) return false;
      if (newNeg23 && (kind === 7 || kind === 2) && ((oldArr[off + 6] !== 0) !== (newArr[off + 6] !== 0))) return false;
      // 4) full-core requirement equality
      if (needsFullCoreForInst(oldArr, off, kind) !== needsFullCoreForInst(newArr, off, kind)) return false;
      // 5) basic multi-kind eligibility equality
      if (isBasicMultiKind(oldArr, off, kind) !== isBasicMultiKind(newArr, off, kind)) return false;
      // 6) SHORT_CLIP eligibility equality (covers rot, plainClip/rclip, oclip, fade, kind0/5 params)
      if (isShortClipInst(oldArr, off, kind, sc) !== isShortClipInst(newArr, off, kind, sc)) return false;
      // 7) kind === 0: fastRect & zero-alpha edge trimming equality
      if (kind === 0) {
        if (sb.fastRectReady && isFastWgpuRect(oldArr, off, sc) !== isFastWgpuRect(newArr, off, sc)) return false;
        if (sb.fastRectReady && (oldArr[off + 11] === 0) !== (newArr[off + 11] === 0)) return false;
      }
      // 7b) strips / banding eligibility equality (exact mbBands truth source)
      if (tid === 0 && B.stripsOn && (kind === 0 || kind === 2)) {
        if (canActuallyBandInst(oldArr, idx, n, sc, W, Hh, minFlat, sb.flatReady) !==
            canActuallyBandInst(newArr, idx, n, sc, W, Hh, minFlat, curFlatReady)) return false;
      }
      // 8) kind === 1: simpleGlyph equality
      if (kind === 1 && sb.fastGlyphReady) {
        if (isSimpleGlyph(oldArr, off, sc) !== isSimpleGlyph(newArr, off, sc)) return false;
      }
      return true;
    }

    function scanDiffRangeI32(aI32, bI32, len) {
      let first = 0;
      const lim4 = len - 3;
      while (first < lim4 &&
             aI32[first] === bI32[first] &&
             aI32[first + 1] === bI32[first + 1] &&
             aI32[first + 2] === bI32[first + 2] &&
             aI32[first + 3] === bI32[first + 3]) {
        first += 4;
      }
      while (first < len && aI32[first] === bI32[first]) first++;
      if (first >= len) return { first: len, last: -1 };
      let last = len - 1;
      while (last > first + 3 &&
             aI32[last] === bI32[last] &&
             aI32[last - 1] === bI32[last - 1] &&
             aI32[last - 2] === bI32[last - 2] &&
             aI32[last - 3] === bI32[last - 3]) {
        last -= 4;
      }
      while (last > first && aI32[last] === bI32[last]) last--;
      return { first, last };
    }

    function resolveSampledTex(src, fallbackMips, mipEncodedSet = null) {
      if (!src || !src.wgpuView) return null;
      const tex = src.wgpuTex;
      if (tex && ((st.pendingMipTex.size > 0 && st.pendingMipTex.has(tex) && !(mipEncodedSet && mipEncodedSet.has(tex))) ||
          (st.mipBaseOnlyTex.size > 0 && st.mipBaseOnlyTex.has(tex)))) {
        if (!src.wgpuView0) {
          src.wgpuView0 = tex.createView({ baseMipLevel: 0, mipLevelCount: 1 });
        }
        return { view: src.wgpuView0, mips: 1 };
      }
      return { view: src.wgpuView, mips: fallbackMips };
    }

    function getOptBgForWin(ww, bdView = null) {
      const adV = ww && ww.adTex ? ww.adTex[ww.adCur].view : st.standView;
      const veilV = ww && ww.veilTex ? ww.veilTex[ww.veilCur].view : st.standView;
      const bV = bdView || st.standView;
      return makeOptBg(bV, adV, veilV);
    }

    // Shared run-batching decision used by both prescanFrame and encodeFramePasses so
    // pipeline readiness, UBO capacity pre-allocation, and pass encoding stay 100% in sync.
    // Computes allShort and bandableCount in the same single pass to avoid repeated scans.
    function scanBatchRun(arr, start, n, sc, donorOf, fastRectReady, fastGlyphReady, allowMulti, minFlat) {
      if (minFlat === undefined) minFlat = wgpuMinFlat();
      const b0 = start * INST;
      const tid = instTid(arr, b0) | 0;
      const kind = Math.round(arr[b0 + 5]);
      const runDonor = donorOf ? donorOf[start] : 0;

      if (tid === 0 && isBasicMultiKind(arr, b0, kind)) {
        const simpleRect = !!(fastRectReady && kind === 0 && isFastWgpuRect(arr, b0, sc));
        const simpleGlyph = !!(fastGlyphReady && kind === 1 && isSimpleGlyph(arr, b0, sc));
        let allShort = !simpleRect && !simpleGlyph && isShortClipInst(arr, b0, kind, sc);
        let bandableCount = (kind === 0 && isBandableKind0(arr, b0, sc, minFlat)) ? 1 : 0;
        let sameEnd = start + 1;
        while (sameEnd < n && (instTid(arr, sameEnd * INST) | 0) === 0) {
          const eb = sameEnd * INST;
          const ek = Math.round(arr[eb + 5]);
          if (ek !== kind) break;
          if (donorOf && donorOf[sameEnd] !== runDonor) break;
          if (kind === 0 && fastRectReady && isFastWgpuRect(arr, eb, sc) !== simpleRect) break;
          if (kind === 1 && fastGlyphReady && isSimpleGlyph(arr, eb, sc) !== simpleGlyph) break;
          if (!isBasicMultiKind(arr, eb, ek)) break;
          if (allShort && !isShortClipInst(arr, eb, ek, sc)) allShort = false;
          if (ek === 0 && isBandableKind0(arr, eb, sc, minFlat)) bandableCount++;
          sameEnd++;
        }
        const canMergeNext = sameEnd < n &&
          (instTid(arr, sameEnd * INST) | 0) === 0 &&
          (!donorOf || donorOf[sameEnd] === runDonor) &&
          isBasicMultiKind(arr, sameEnd * INST, Math.round(arr[sameEnd * INST + 5]));
        const wantMulti = canMergeNext && !((simpleRect || simpleGlyph) && (sameEnd - start) >= WGPU_FAST_RUN_MIN);
        if (!wantMulti || !allowMulti) {
          return {
            start,
            end: sameEnd,
            pipeKind: kind,
            fastTag: simpleRect ? 'rect' : (simpleGlyph ? 'glyph' : ''),
            runCore: false,
            multi: false,
            wantMulti,
            allShort,
            bandableCount,
          };
        }
        // Entering multi-kind run: if the prefix was simpleRect/simpleGlyph, those instances
        // already satisfy isShortClipInst (plain clip, no rot, no fade, no notch), so allShort = true.
        if (simpleRect || simpleGlyph) allShort = true;
        let end = sameEnd;
        let fastKind = -1;
        let fastStart = -1;
        while (end < n && (instTid(arr, end * INST) | 0) === 0) {
          const eb = end * INST;
          const ek = Math.round(arr[eb + 5]);
          if (donorOf && donorOf[end] !== runDonor) break;
          if (!isBasicMultiKind(arr, eb, ek)) break;
          const isFast = (ek === 0 && fastRectReady && isFastWgpuRect(arr, eb, sc))
            ? 0
            : ((ek === 1 && fastGlyphReady && isSimpleGlyph(arr, eb, sc)) ? 1 : -1);
          if (isFast >= 0) {
            if (isFast !== fastKind) {
              fastKind = isFast;
              fastStart = end;
            }
            if (end - fastStart + 1 >= WGPU_FAST_RUN_MIN) {
              end = fastStart;
              break;
            }
          } else {
            fastKind = -1;
            fastStart = -1;
          }
          if (allShort && !isShortClipInst(arr, eb, ek, sc)) allShort = false;
          if (ek === 0 && isBandableKind0(arr, eb, sc, minFlat)) bandableCount++;
          end++;
        }
        if (end === sameEnd) {
          return {
            start,
            end: sameEnd,
            pipeKind: kind,
            fastTag: simpleRect ? 'rect' : (simpleGlyph ? 'glyph' : ''),
            runCore: false,
            multi: false,
            wantMulti: false,
            allShort,
            bandableCount,
          };
        }
        return {
          start,
          end,
          pipeKind: -1,
          fastTag: '',
          runCore: false,
          multi: true,
          wantMulti: true,
          allShort,
          bandableCount,
        };
      }

      const runCore = needsFullCoreForInst(arr, b0, kind);
      let allShort = kind !== 9 && isShortClipInst(arr, b0, kind, sc);
      let bandableCount = (tid === 0 && (kind === 2 || (kind === 0 && isBandableKind0(arr, b0, sc, minFlat)))) ? 1 : 0;
      let end = start + 1;
      while (end < n && (instTid(arr, end * INST) | 0) === tid) {
        const eb = end * INST;
        const ek = Math.round(arr[eb + 5]);
        if (ek === 8 || ek === 14 || ek === 15) break;
        if (ek !== kind) break;
        if (needsFullCoreForInst(arr, eb, ek) !== runCore) break;
        if (donorOf && donorOf[end] !== runDonor) break;
        if (allShort && !isShortClipInst(arr, eb, ek, sc)) allShort = false;
        if (tid === 0 && (ek === 2 || (ek === 0 && isBandableKind0(arr, eb, sc, minFlat)))) bandableCount++;
        end++;
      }
      return {
        start,
        end,
        pipeKind: kind,
        fastTag: '',
        runCore,
        multi: false,
        wantMulti: false,
        allShort,
        bandableCount,
      };
    }

    function triggerFullCoreFallback(gen, detail) {
      fullCoreValidState = 'failed';
      if (detail) H.log(detail);
      queueMicrotask(() => {
        if (!st.lost && !B.stopped && st.gen === gen && B.deviceGen === gen && B.activeBackendKind === 'webgpu') {
          drainWgpuPipelineQueue(st);
          inWin(0, () => fallbackToWebGL2('wgpu-shader-compile-error', true));
        }
      });
    }

    function ensureFullCoreModAndValidation() {
      if (fullCoreValidState === 'failed' || st.lost || B.stopped) {
        return { mod: null, validPromise: Promise.resolve(null) };
      }
      const gen = st.gen;
      if (!fullCoreMod) {
        try {
          fullCoreMod = device.createShaderModule({ label: 'invar-core-full', code: WGPU_CORE_WGSL });
        } catch (err) {
          triggerFullCoreFallback(gen, 'invar webgpu invar-core-full compile error: ' + err);
          return { mod: null, validPromise: Promise.resolve(null) };
        }
      }
      if (!fullCoreValidPromise) {
        const mod = fullCoreMod;
        fullCoreValidState = 'validating';
        fullCoreValidPromise = (async () => {
          try {
            if (mod && typeof mod.getCompilationInfo === 'function') {
              const info = await Promise.race([
                mod.getCompilationInfo(),
                new Promise((resolve, rej) => {
                  st.fullCoreCancel = () => resolve({ __cancelled: true });
                  const overdue = () => {
                    // (glass alone waits for it: frames are drawn without it meanwhile, so it may take its time)
                    if (fullCoreForGlassOnly()) {
                      st.fullCoreTimer = setTimeout(overdue, wgpuPipelineTimeoutMs());
                      return;
                    }
                    st.fullCoreTimer = 0;
                    st.fullCoreCancel = null;
                    rej(new Error('invar-core-full compile timeout'));
                  };
                  st.fullCoreTimer = setTimeout(overdue, wgpuPipelineTimeoutMs());
                }),
              ]).finally(() => {
                if (st.fullCoreTimer) { clearTimeout(st.fullCoreTimer); st.fullCoreTimer = 0; }
                st.fullCoreCancel = null;
              });
              if (info && info.__cancelled) {
                fullCoreValidState = 'failed';
                return null;
              }
              if (info && Array.isArray(info.messages) && info.messages.some((m) => m && m.type === 'error')) {
                const detail = info.messages
                  .filter((m) => m && m.type === 'error')
                  .map((m) => `${m.lineNum}:${m.linePos} ${m.message}`)
                  .join('; ');
                triggerFullCoreFallback(gen, 'invar webgpu invar-core-full compile error: ' + detail);
                return null;
              }
            }
            if (st.lost || B.stopped || st.gen !== gen || B.deviceGen !== gen) {
              fullCoreValidState = 'failed';
              return null;
            }
            fullCoreValidState = 'validated';
            return mod;
          } catch (err) {
            triggerFullCoreFallback(gen, 'invar webgpu invar-core-full compile error: ' + err);
            return null;
          }
        })();
      }
      return { mod: fullCoreMod, validPromise: fullCoreValidPromise };
    }

    function ensureFullCoreModAsync() {
      if (fullCoreValidState === 'validated' && fullCoreMod) return Promise.resolve(fullCoreMod);
      return ensureFullCoreModAndValidation().validPromise;
    }

    function fullCoreForGlassOnly() {
      if (st.fullCoreSync) return false;
      let glass = false;
      for (const job of st.pipelineJobs.values()) {
        if (!job.useCore) continue;
        if (!job.late) return false;
        glass = true;
      }
      return glass;
    }

    function getFullCoreModSync() {
      st.fullCoreSync = true;
      return ensureFullCoreModAndValidation().mod;
    }

    function fastPipelineDescriptor(tag, format) {
      const mod = tag === 'glyph' ? ensureGlyphMod() : ensureRectMod();
      const vsEp = tag === 'glyph' ? 'vs_glyph' : 'vs_rect';
      const fsEp = tag === 'flat' ? 'fs_flat' : (tag === 'rect' ? 'fs_rect' : 'fs_glyph');
      const blend = {
        color: { srcFactor: 'one', dstFactor: 'one-minus-src-alpha', operation: 'add' },
        alpha: { srcFactor: 'one', dstFactor: 'one-minus-src-alpha', operation: 'add' },
      };
      return {
        layout: pipelineLayout,
        vertex: { module: mod, entryPoint: vsEp },
        fragment: { module: mod, entryPoint: fsEp, targets: [{ format, blend }] },
        primitive: { topology: 'triangle-list' },
      };
    }

    function pipeIndex(kind, format, blendMode, shortClip, useCore = false) {
      const ki = kind === -1 ? 31 : kind;
      if (ki < 0 || ki > 31) return -1;
      const fb = format === surfFmt ? 0 : (format === 'rgba8unorm' ? 4 : -1);
      if (fb < 0) return -1;
      return (useCore ? 256 : 0) | (ki << 3) | fb | (blendMode === 'destout' ? 2 : 0) | (shortClip ? 1 : 0);
    }

    function isShortClipInst(arr, b, kind, sc = 0) {
      if ((WGPU_SHORT_CLIP_MASK & (1 << kind)) === 0) return false;
      if (hasShadowArrow(arr, b, kind)) return false;
      if (arr[b + 32] !== 0) return false;
      if (!isInsidePlainClip(arr, b, sc)) return false;
      if (arr[b + 53] !== 0 || arr[b + 55] !== 0 || arr[b + 57] !== 0 || arr[b + 59] !== 0) return false;
      if ((kind === 0 || kind === 5) && (arr[b + 21] !== 0 || arr[b + 22] !== 0 || arr[b + 23] !== 0)) return false;
      return true;
    }

    function pipelineDescriptor(kind, format, blendMode, shortClip = false, modOverride = null) {
      const mod = modOverride || basicMod;
      const blend = blendMode === 'destout'
        ? {
            color: { srcFactor: 'zero', dstFactor: 'one-minus-src-alpha', operation: 'add' },
            alpha: { srcFactor: 'zero', dstFactor: 'one-minus-src-alpha', operation: 'add' },
          }
        : {
            color: { srcFactor: 'one', dstFactor: 'one-minus-src-alpha', operation: 'add' },
            alpha: { srcFactor: 'one', dstFactor: 'one-minus-src-alpha', operation: 'add' },
          };
      return {
        layout: pipelineLayout,
        vertex: { module: mod, entryPoint: 'vs_main' },
        fragment: {
          module: mod,
          entryPoint: 'fs_main',
          constants: shortClip ? { ONE_KIND: kind, SHORT_CLIP: true } : { ONE_KIND: kind },
          targets: [{ format, blend }],
        },
        primitive: { topology: 'triangle-list' },
      };
    }

    function wgpuPipelineTimeoutMs() {
      const rawTo = Number(H.env('INVAR_WEBGPU_TIMEOUT_MS'));
      return Number.isFinite(rawTo) && rawTo > 0 ? rawTo : 5000;
    }

    function armJobTimer(job) {
      if (job.timer || job.finished || st.lost || B.stopped) return;
      const gen = st.gen;
      job.timer = setTimeout(() => {
        job.timer = 0;
        if (job.finished || st.lost || B.stopped || st.gen !== gen || B.deviceGen !== gen) return;
        if (job.late) {
          // Nothing waits for it: its place in the queue goes to the next, and it is still taken when it comes.
          job.overdue = true;
          if (job.inFlight) {
            job.inFlight = false;
            st.pipelineInFlight = Math.max(0, st.pipelineInFlight - 1);
          }
          H.log('invar webgpu glass pipeline overdue (' + job.key + '): drawn without it');
          pumpPipelineQueue();
          return;
        }
        job.timedOut = true;
        job.finished = true;
        if (job.inFlight) {
          job.inFlight = false;
          st.pipelineInFlight = Math.max(0, st.pipelineInFlight - 1);
        } else {
          const idx = st.pipelineQueue.indexOf(job);
          if (idx >= 0) st.pipelineQueue.splice(idx, 1);
        }
        if (B.wgpuPipelinesPending > 0) B.wgpuPipelinesPending--;
        if (job.urgent && B.wgpuFramePipelinesPending > 0) B.wgpuFramePipelinesPending--;
        st.pipelineJobs.delete(job.key);
        st.pipelinePromises.delete(job.key);
        job.settle(null);
        if (job.urgent) {
          drainWgpuPipelineQueue(st);
          if (!st.lost && !B.stopped && st.gen === gen && B.deviceGen === gen && B.activeBackendKind === 'webgpu') {
            inWin(0, () => fallbackToWebGL2('wgpu-pipeline-timeout:' + job.key, true));
          }
        } else {
          pumpPipelineQueue();
        }
      }, wgpuPipelineTimeoutMs());
    }

    function pumpPipelineQueue() {
      if (st.lost || B.stopped || st.gen !== B.deviceGen) {
        drainWgpuPipelineQueue(st);
        return;
      }
      while (st.pipelineInFlight < WGPU_PIPELINE_CONCURRENCY && st.pipelineQueue.length > 0) {
        // (a glass pipeline is slow to compile: never beside one the frame itself waits for)
        const at = B.wgpuFramePipelinesPending > 0 ? st.pipelineQueue.findIndex((j) => !j.late) : 0;
        if (at < 0) break;
        const job = st.pipelineQueue.splice(at, 1)[0];
        if (job.finished) continue;
        if (st.lost || B.stopped || st.gen !== B.deviceGen) {
          if (job.timer) { clearTimeout(job.timer); job.timer = 0; }
          job.finished = true;
          job.settle(null);
          drainWgpuPipelineQueue(st);
          return;
        }
        job.inFlight = true;
        st.pipelineInFlight++;
        if (job.late) armJobTimer(job);
        const gen = st.gen;
        let prom;
        try {
          if (job.fastTag) {
            const desc = fastPipelineDescriptor(job.fastTag, job.format);
            prom = typeof device.createRenderPipelineAsync === 'function'
              ? device.createRenderPipelineAsync(desc)
              : Promise.resolve(device.createRenderPipeline(desc));
          } else if (job.useCore && fullCoreValidState !== 'validated') {
            prom = ensureFullCoreModAsync().then((mod) => {
              if (!mod || job.finished || job.timedOut || st.lost || B.stopped || st.gen !== gen || B.deviceGen !== gen) return null;
              const desc = pipelineDescriptor(job.kind, job.format, job.blendMode, job.shortClip, mod);
              return typeof device.createRenderPipelineAsync === 'function'
                ? device.createRenderPipelineAsync(desc)
                : device.createRenderPipeline(desc);
            });
          } else {
            const mod = job.useCore ? fullCoreMod : basicMod;
            const desc = pipelineDescriptor(job.kind, job.format, job.blendMode, job.shortClip, mod);
            prom = typeof device.createRenderPipelineAsync === 'function'
              ? device.createRenderPipelineAsync(desc)
              : Promise.resolve(device.createRenderPipeline(desc));
          }
        } catch (err) {
          prom = Promise.reject(err);
        }
        prom.then((pipe) => {
          if (job.finished || job.timedOut) return;
          job.finished = true;
          const held = job.inFlight;
          job.inFlight = false;
          if (job.timer) { clearTimeout(job.timer); job.timer = 0; }
          if (held) st.pipelineInFlight = Math.max(0, st.pipelineInFlight - 1);
          if (B.wgpuPipelinesPending > 0) B.wgpuPipelinesPending--;
          if (job.urgent && B.wgpuFramePipelinesPending > 0) B.wgpuFramePipelinesPending--;
          st.pipelineJobs.delete(job.key);
          if (st.lost || B.stopped || st.gen !== gen || B.deviceGen !== gen) {
            job.settle(null);
            drainWgpuPipelineQueue(st);
            return;
          }
          if (!pipe) {
            st.pipelinePromises.delete(job.key);
            job.settle(null);
            if (job.urgent) {
              drainWgpuPipelineQueue(st);
              inWin(0, () => fallbackToWebGL2('wgpu-pipeline-null:' + job.key, true));
            } else {
              if (job.late) st.glassFailed.add(job.key);
              pumpPipelineQueue();
            }
            return;
          }
          if (job.fastTag) {
            st.fastPipes.set(job.fastTag + ':' + job.format, pipe);
          } else {
            st.pipelines.set(job.key, pipe);
            if (job.idx >= 0) st.pipeArr[job.idx] = pipe;
          }
          st.pipelinePromises.delete(job.key);
          job.settle(pipe);
          pumpPipelineQueue();
          if (B.wgpuFramePipelinesPending === 0) H.requestFrame();
        }, (err) => {
          if (job.finished || job.timedOut) return;
          job.finished = true;
          const held = job.inFlight;
          job.inFlight = false;
          if (job.timer) { clearTimeout(job.timer); job.timer = 0; }
          if (held) st.pipelineInFlight = Math.max(0, st.pipelineInFlight - 1);
          if (B.wgpuPipelinesPending > 0) B.wgpuPipelinesPending--;
          if (job.urgent && B.wgpuFramePipelinesPending > 0) B.wgpuFramePipelinesPending--;
          st.pipelineJobs.delete(job.key);
          st.pipelinePromises.delete(job.key);
          H.log('invar webgpu pipeline error (' + job.key + '): ' + err);
          job.settle(null);
          if (job.urgent) {
            drainWgpuPipelineQueue(st);
            if (!st.lost && !B.stopped && st.gen === gen && B.deviceGen === gen && B.activeBackendKind === 'webgpu') {
              inWin(0, () => fallbackToWebGL2('wgpu-pipeline-error:' + job.key, true));
            }
          } else {
            if (job.late) st.glassFailed.add(job.key);
            pumpPipelineQueue();
          }
        });
      }
    }

    function ensurePipelineAsync(kind, format, blendMode, urgent = false, shortClip = false, useCore = false, late = false) {
      if (!isBasicPipeKind(kind)) useCore = true;
      const idx = pipeIndex(kind, format, blendMode, shortClip, useCore);
      if (idx >= 0) {
        const fast = st.pipeArr[idx];
        if (fast) return Promise.resolve(fast);
      }
      const key = `${kind}:${format}:${blendMode}:${shortClip ? 1 : 0}:${useCore ? 1 : 0}`;
      const hit = st.pipelines.get(key);
      if (hit) {
        if (idx >= 0) st.pipeArr[idx] = hit;
        return Promise.resolve(hit);
      }
      if (st.lost || B.stopped) return Promise.resolve(null);
      const inFlight = st.pipelinePromises.get(key);
      if (inFlight) {
        if (urgent) {
          const job = st.pipelineJobs.get(key);
          if (job && !job.finished) {
            if (!job.urgent) {
              job.late = job.overdue = false;
              job.urgent = true;
              B.wgpuFramePipelinesPending++;
            }
            armJobTimer(job);
          }
          const qIdx = st.pipelineQueue.findIndex((j) => j.key === key);
          if (qIdx > 0) {
            const [item] = st.pipelineQueue.splice(qIdx, 1);
            st.pipelineQueue.unshift(item);
          }
        }
        return inFlight;
      }
      B.wgpuPipelinesPending++;
      if (urgent) B.wgpuFramePipelinesPending++;
      const p = new Promise((resolve) => {
        let settled = false;
        const settle = (v) => {
          if (settled) return;
          settled = true;
          st.pipelineWaiters.delete(settle);
          resolve(v);
        };
        st.pipelineWaiters.add(settle);
        const job = {
          key, idx, kind, format, blendMode, shortClip, useCore, urgent, late,
          resolve: settle, settle,
          timer: 0, inFlight: false, finished: false, timedOut: false, overdue: false,
        };
        st.pipelineJobs.set(key, job);
        if (!late) armJobTimer(job);
        if (urgent || late) st.pipelineQueue.unshift(job);
        else st.pipelineQueue.push(job);
        pumpPipelineQueue();
      });
      st.pipelinePromises.set(key, p);
      return p;
    }

    function getPipelineSync(kind, format, blendMode, shortClip = false, useCore = false) {
      if (!isBasicPipeKind(kind)) useCore = true;
      const idx = pipeIndex(kind, format, blendMode, shortClip, useCore);
      if (idx >= 0) {
        const fast = st.pipeArr[idx];
        if (fast) return fast;
      }
      const key = `${kind}:${format}:${blendMode}:${shortClip ? 1 : 0}:${useCore ? 1 : 0}`;
      const hit = st.pipelines.get(key);
      if (hit) {
        if (idx >= 0) st.pipeArr[idx] = hit;
        return hit;
      }
      ensurePipelineAsync(kind, format, blendMode, true, shortClip, useCore);
      return null;
    }

    function ensureFastPipelineAsync(tag, format) {
      const fk = tag + ':' + format;
      const hit = st.fastPipes.get(fk);
      if (hit) return Promise.resolve(hit);
      if (st.lost || B.stopped) return Promise.resolve(null);
      const key = 'fast:' + fk;
      const inFlight = st.pipelinePromises.get(key);
      if (inFlight) return inFlight;
      B.wgpuPipelinesPending++;
      const p = new Promise((resolve) => {
        let settled = false;
        const settle = (v) => {
          if (settled) return;
          settled = true;
          st.pipelineWaiters.delete(settle);
          resolve(v);
        };
        st.pipelineWaiters.add(settle);
        const job = {
          key, idx: -1, kind: -1, fastTag: tag, format, blendMode: 'premul', shortClip: false, urgent: false,
          resolve: settle, settle,
          timer: 0, inFlight: false, finished: false, timedOut: false,
        };
        st.pipelineJobs.set(key, job);
        armJobTimer(job);
        st.pipelineQueue.push(job);
        pumpPipelineQueue();
      });
      st.pipelinePromises.set(key, p);
      return p;
    }

    function getFastPipeline(tag, format, syncCompile = false) {
      const fk = tag + ':' + format;
      const hit = st.fastPipes.get(fk);
      if (hit) return hit;
      if (syncCompile) {
        try {
          const pipe = device.createRenderPipeline(fastPipelineDescriptor(tag, format));
          st.fastPipes.set(fk, pipe);
          return pipe;
        } catch {
          return null;
        }
      }
      if (B.firstFrameSubmitted) ensureFastPipelineAsync(tag, format);
      return null;
    }

    function hasPipelineReady(kind, format, blendMode, shortClip = false, useCore = false) {
      if (!isBasicPipeKind(kind)) useCore = true;
      const idx = pipeIndex(kind, format, blendMode, shortClip, useCore);
      if (idx >= 0 && st.pipeArr[idx]) return true;
      const key = `${kind}:${format}:${blendMode}:${shortClip ? 1 : 0}:${useCore ? 1 : 0}`;
      const hit = st.pipelines.get(key);
      if (hit) {
        if (idx >= 0) st.pipeArr[idx] = hit;
        return true;
      }
      return false;
    }

    function scheduleWgpuPrewarm() {
      if (st.prewarmStarted || st.lost || B.stopped || st.gen !== B.deviceGen) return;
      st.prewarmStarted = true;
      const gen = st.gen;
      const tasks = [
        () => ensureFastPipelineAsync('rect', surfFmt),
        () => ensureFastPipelineAsync('flat', surfFmt),
        () => ensureFastPipelineAsync('glyph', surfFmt),
        () => ensurePipelineAsync(-1, surfFmt, 'premul', false, false, false),
        () => ensurePipelineAsync(-1, surfFmt, 'premul', false, true, false),
      ];
      for (const k of WGPU_BASIC_KINDS) {
        tasks.push(() => ensurePipelineAsync(k, surfFmt, 'premul', false, false, false));
      }
      for (const k of [0, 1, 2, 11, 16]) {
        tasks.push(() => ensurePipelineAsync(k, surfFmt, 'premul', false, true, false));
      }
      if (surfFmt !== 'rgba8unorm') {
        tasks.push(() => ensurePipelineAsync(-1, 'rgba8unorm', 'premul', false, false, false));
        for (const k of WGPU_BASIC_KINDS) {
          tasks.push(() => ensurePipelineAsync(k, 'rgba8unorm', 'premul', false, false, false));
        }
      }
      let cursor = 0;
      const step = () => {
        st.prewarmTimer = 0;
        if (st.lost || B.stopped || st.gen !== gen || B.deviceGen !== gen || B.activeBackendKind !== 'webgpu') return;
        let launched = 0;
        while (cursor < tasks.length && launched < 2 && st.pipelineQueue.length < WGPU_PIPELINE_CONCURRENCY) {
          tasks[cursor++]();
          launched++;
        }
        if (cursor < tasks.length) {
          st.prewarmTimer = setTimeout(step, 32);
        }
      };
      st.prewarmTimer = setTimeout(step, 120);
    }

    async function warmCorePipelines({ requireKind0 = false, minimal = false } = {}) {
      const proms = [];
      if (minimal && !requireKind0) {
        proms.push(ensureFastPipelineAsync('rect', surfFmt));
        proms.push(ensureFastPipelineAsync('glyph', surfFmt));
        for (const k of WGPU_FAST_START_KINDS) {
          proms.push(ensurePipelineAsync(k, surfFmt, 'premul', false, false, false));
        }
      } else {
        proms.push(ensureFastPipelineAsync('rect', surfFmt));
        proms.push(ensureFastPipelineAsync('flat', surfFmt));
        proms.push(ensureFastPipelineAsync('glyph', surfFmt));
        const formats = surfFmt === 'rgba8unorm' ? ['rgba8unorm'] : [surfFmt, 'rgba8unorm'];
        for (const fmt of formats) {
          proms.push(ensurePipelineAsync(-1, fmt, 'premul', false, false, false));
          if (fmt === surfFmt) {
            proms.push(ensurePipelineAsync(-1, fmt, 'premul', false, true, false));
          }
          for (const k of WGPU_CORE_KINDS) {
            const isReq0 = requireKind0 && fmt === surfFmt && k === 0;
            const useCore = !WGPU_BASIC_KIND_SET.has(k);
            proms.push(ensurePipelineAsync(k, fmt, k === 9 ? 'destout' : 'premul', isReq0, false, useCore));
            if (!useCore && (k === 0 || k === 11)) {
              proms.push(ensurePipelineAsync(k, fmt, 'premul', false, false, true));
            }
            if (fmt === surfFmt && (k === 0 || k === 1 || k === 2 || k === 7 || k === 11 || k === 16)) {
              proms.push(ensurePipelineAsync(k, fmt, 'premul', false, true, useCore));
            }
          }
        }
      }
      const gen = st.gen;
      if (wgpuDepthResolvePromise) proms.push(wgpuDepthResolvePromise);
      const lostP = device.lost && typeof device.lost.then === 'function'
        ? device.lost.then(() => 'lost')
        : new Promise(() => {});
      await Promise.race([Promise.all(proms).then(() => 'done'), lostP]);
      if (requireKind0 && !B.stopped && !st.lost && B.deviceGen === gen && B.activeBackendKind === 'webgpu') {
        if (!st.pipelines.has('0:' + surfFmt + ':premul:0:0')) {
          inWin(0, () => fallbackToWebGL2('wgpu-pipeline-error:0:' + surfFmt, true));
        }
      }
    }

    function ensureWgpuCanvasTex(ww, W, Hh, wantCv2) {
      const maxDim = (st.device.limits && st.device.limits.maxTextureDimension2D) || 8192;
      if (!(W > 0 && Hh > 0) || W > maxDim || Hh > maxDim) return false;
      if (!ww.cv || ww.cv.w !== W || ww.cv.h !== Hh) {
        if (ww.cv && ww.cv.tex) { try { ww.cv.tex.destroy(); } catch {} }
        if (ww.cv2 && ww.cv2.tex) { try { ww.cv2.tex.destroy(); } catch {} ww.cv2 = null; }
        const tex = device.createTexture({
          size: [W, Hh, 1],
          format: surfFmt,
          usage: WGPU_TEX_RENDER | WGPU_TEX_BINDING,
        });
        ww.cv = { tex, view: tex.createView(), w: W, h: Hh };
        ww.cvOk = false;
      }
      if (wantCv2 && (!ww.cv2 || ww.cv2.w !== W || ww.cv2.h !== Hh)) {
        if (ww.cv2 && ww.cv2.tex) { try { ww.cv2.tex.destroy(); } catch {} }
        const tex2 = device.createTexture({
          size: [W, Hh, 1],
          format: surfFmt,
          usage: WGPU_TEX_RENDER | WGPU_TEX_BINDING,
        });
        ww.cv2 = { tex: tex2, view: tex2.createView(), w: W, h: Hh };
      }
      return true;
    }

    function ensureBlitUboCapacity(slotsNeeded) {
      if (slotsNeeded <= st.blitUboCap) return 1;
      const needBytes = slotsNeeded * st.blitUboStride;
      if (needBytes > st.maxUboBufBytes) return 0;
      let nextSlots = st.blitUboCap;
      while (nextSlots < slotsNeeded) nextSlots *= 2;
      if (nextSlots * st.blitUboStride > st.maxUboBufBytes) {
        nextSlots = Math.floor(st.maxUboBufBytes / st.blitUboStride);
      }
      if (nextSlots < slotsNeeded) return 0;
      try { st.blitUboBuf.destroy(); } catch {}
      st.blitUboCap = nextSlots;
      st.blitUboBuf = device.createBuffer({ size: nextSlots * st.blitUboStride, usage: WGPU_BUF_UNIFORM | WGPU_BUF_COPY_DST });
      const nextI32 = new Int32Array(nextSlots * st.blitUboFloats);
      nextI32.set(st.blitUboI32);
      st.blitUboI32 = nextI32;
      return 2;
    }

    function getBlitPipeline(format) {
      let pipe = blitPipelines.get(format);
      if (!pipe) {
        const mod = ensureBlitMod();
        pipe = createSyncPipelineChecked('blit:' + format, {
          layout: blitLayout,
          vertex: { module: mod, entryPoint: 'vs_blit' },
          fragment: { module: mod, entryPoint: 'fs_blit', targets: [{ format }] },
          primitive: { topology: 'triangle-list' },
        });
        blitPipelines.set(format, pipe);
      }
      return pipe;
    }

    function getBlitBg(srcView) {
      return wmGetOrCreate(blitBgCache, [st.blitUboBuf, srcView], () => device.createBindGroup({
        layout: bglBlit,
        entries: [
          { binding: 0, resource: { buffer: st.blitUboBuf, offset: 0, size: 16 } },
          { binding: 1, resource: srcView },
        ],
      }));
    }

    function wgpuBlitPass(enc, state, srcView, dstView, dstFmt, w, h, ox, oy, scissor = null) {
      const slot = state.blitCursor++;
      const capRes = ensureBlitUboCapacity(state.blitCursor);
      if (capRes === 0) return -1;
      if (capRes === 2) state.grew = true;
      const off = slot * st.blitUboFloats;
      st.blitUboI32[off + 0] = ox | 0;
      st.blitUboI32[off + 1] = oy | 0;
      st.blitUboI32[off + 2] = 0;
      st.blitUboI32[off + 3] = 0;
      const pass = enc.beginRenderPass({
        colorAttachments: [{
          view: dstView,
          loadOp: 'clear',
          storeOp: 'store',
          clearValue: { r: 0, g: 0, b: 0, a: 0 },
        }],
      });
      pass.setViewport(0, 0, w, h, 0, 1);
      if (scissor) pass.setScissorRect(scissor[0], scissor[1], scissor[2], scissor[3]);
      else pass.setScissorRect(0, 0, w, h);
      pass.setPipeline(getBlitPipeline(dstFmt));
      pass.setBindGroup(0, getBlitBg(srcView), [slot * st.blitUboStride]);
      pass.draw(3, 1, 0, 0);
      pass.end();
      return 1;
    }

    st.blitIntoView = (enc, srcView, dstView, dstFmt, w, h, ox, oy) => {
      st.blitUboI32[0] = ox | 0;
      st.blitUboI32[1] = oy | 0;
      st.blitUboI32[2] = 0;
      st.blitUboI32[3] = 0;
      queue.writeBuffer(st.blitUboBuf, 0, st.blitUboI32.subarray(0, 4));
      const pass = enc.beginRenderPass({
        colorAttachments: [{
          view: dstView,
          loadOp: 'clear',
          storeOp: 'store',
          clearValue: { r: 0, g: 0, b: 0, a: 0 },
        }],
      });
      pass.setViewport(0, 0, w, h, 0, 1);
      pass.setScissorRect(0, 0, w, h);
      pass.setPipeline(getBlitPipeline(dstFmt));
      pass.setBindGroup(0, getBlitBg(srcView), [0]);
      pass.draw(3, 1, 0, 0);
      pass.end();
    };

    function wgpuShiftCollectTrimmed(out, dx0, dy0, dx1, dy1, ox, oy, cov) {
      let changed = true;
      while (changed && dx1 > dx0 && dy1 > dy0) {
        changed = false;
        for (let j = 0; j < cov.length && dx1 > dx0 && dy1 > dy0; j++) {
          const c = cov[j];
          if (c[0] <= dx0 && c[2] >= dx1) {
            if (c[1] <= dy0 && c[3] > dy0) { dy0 = c[3]; changed = true; }
            if (c[3] >= dy1 && c[1] < dy1) { dy1 = c[1]; changed = true; }
          }
          if (dy1 > dy0 && c[1] <= dy0 && c[3] >= dy1) {
            if (c[0] <= dx0 && c[2] > dx0) { dx0 = c[2]; changed = true; }
            if (c[2] >= dx1 && c[0] < dx1) { dx1 = c[0]; changed = true; }
          }
        }
      }
      if (dx1 > dx0 && dy1 > dy0) {
        out.push([dx0, dy0, dx1 - dx0, dy1 - dy0, ox, oy]);
      }
    }

    function wgpuCanvasShiftCopy(enc, state, srcView, dstView, W, Hh, partsTopLeft, ride) {
      if (!(W > 0 && Hh > 0) || shiftStretched()) return false;
      const { bx0, bx1, dx } = ride;
      const by0 = Hh - ride.by1Gl, by1 = Hh - ride.by0Gl, dy = -ride.dy;
      const bw = bx1 - bx0, bh = by1 - by0;
      if (bw <= 0 || bh <= 0 || Math.abs(dx) >= bw || Math.abs(dy) >= bh) return false;
      const cov = [];
      for (let j = 0; j < partsTopLeft.length; j++) {
        const p = partsTopLeft[j];
        const rx0 = Math.max(0, p[0]), ry0 = Math.max(0, p[1]);
        const rx1 = Math.min(W, p[0] + p[2]), ry1 = Math.min(Hh, p[1] + p[3]);
        if (rx1 > rx0 && ry1 > ry0) cov.push([rx0, ry0, rx1, ry1]);
      }
      const rects = [];
      if (by0 > 0) wgpuShiftCollectTrimmed(rects, 0, 0, W, by0, 0, 0, cov);
      if (by1 < Hh) wgpuShiftCollectTrimmed(rects, 0, by1, W, Hh, 0, 0, cov);
      if (bx0 > 0) wgpuShiftCollectTrimmed(rects, 0, by0, bx0, by1, 0, 0, cov);
      if (bx1 < W) wgpuShiftCollectTrimmed(rects, bx1, by0, W, by1, 0, 0, cov);
      const dx0 = Math.max(bx0, bx0 + dx), dx1 = Math.min(bx1, bx1 + dx);
      const dy0 = Math.max(by0, by0 + dy), dy1 = Math.min(by1, by1 + dy);
      if (dx1 > dx0 && dy1 > dy0) {
        wgpuShiftCollectTrimmed(rects, dx0, dy0, dx1, dy1, -dx, -dy, cov);
      }
      if (rects.length === 0) return true;
      const capRes = ensureBlitUboCapacity(state.blitCursor + rects.length);
      if (capRes === 0) return false;
      if (capRes === 2) state.grew = true;
      const pass = enc.beginRenderPass({
        colorAttachments: [{
          view: dstView,
          loadOp: 'clear',
          storeOp: 'store',
          clearValue: { r: 0, g: 0, b: 0, a: 0 },
        }],
      });
      pass.setViewport(0, 0, W, Hh, 0, 1);
      pass.setPipeline(getBlitPipeline(surfFmt));
      const bg = getBlitBg(srcView);
      for (let i = 0; i < rects.length; i++) {
        const r = rects[i];
        const slot = state.blitCursor++;
        const off = slot * st.blitUboFloats;
        st.blitUboI32[off + 0] = r[4] | 0;
        st.blitUboI32[off + 1] = r[5] | 0;
        st.blitUboI32[off + 2] = 0;
        st.blitUboI32[off + 3] = 0;
        pass.setScissorRect(r[0], r[1], r[2], r[3]);
        pass.setBindGroup(0, bg, [slot * st.blitUboStride]);
        pass.draw(3, 1, 0, 0);
      }
      pass.end();
      return true;
    }

    function ensurePostUboCapacity(slotsNeeded) {
      if (slotsNeeded <= st.postUboCap) return 1;
      const needBytes = slotsNeeded * st.postUboStride;
      if (needBytes > st.maxUboBufBytes) return 0;
      let nextSlots = st.postUboCap;
      while (nextSlots < slotsNeeded) nextSlots *= 2;
      if (nextSlots * st.postUboStride > st.maxUboBufBytes) nextSlots = Math.floor(st.maxUboBufBytes / st.postUboStride);
      if (nextSlots < slotsNeeded) return 0;
      try { st.postUboBuf.destroy(); } catch {}
      st.postUboCap = nextSlots;
      st.postUboBuf = device.createBuffer({ size: nextSlots * st.postUboStride, usage: WGPU_BUF_UNIFORM | WGPU_BUF_COPY_DST });
      const nextCpu = new Float32Array(nextSlots * st.postUboFloats);
      nextCpu.set(st.postUboCpu);
      st.postUboCpu = nextCpu;
      return 2;
    }

    function ensureBlurCsUboCapacity(slotsNeeded) {
      if (slotsNeeded <= st.blurCsUboCap && st.blurCsUboBuf) return 1;
      const needBytes = slotsNeeded * st.blurCsUboStride;
      if (needBytes > st.maxUboBufBytes) return 0;
      let nextSlots = Math.max(64, st.blurCsUboCap || 64);
      while (nextSlots < slotsNeeded) nextSlots *= 2;
      if (nextSlots * st.blurCsUboStride > st.maxUboBufBytes) nextSlots = Math.floor(st.maxUboBufBytes / st.blurCsUboStride);
      if (nextSlots < slotsNeeded) return 0;
      const hadBuf = !!st.blurCsUboBuf;
      try { if (st.blurCsUboBuf) st.blurCsUboBuf.destroy(); } catch {}
      st.blurCsUboCap = nextSlots;
      st.blurCsUboBuf = device.createBuffer({ size: nextSlots * st.blurCsUboStride, usage: WGPU_BUF_UNIFORM | WGPU_BUF_COPY_DST });
      const nextCpu = new Float32Array(nextSlots * st.blurCsUboFloats);
      if (st.blurCsUboCpu) nextCpu.set(st.blurCsUboCpu);
      st.blurCsUboCpu = nextCpu;
      st.blurCsUboU32 = new Uint32Array(nextCpu.buffer);
      return hadBuf ? 2 : 1;
    }

    function ensureBlurCsResources() {
      if (st.blurCsFailed || st.lost || B.stopped) return false;
      if (st.bglBlurCs && st.blurCsLayout && st.blurCsMod) return true;
      if (typeof device.createComputePipelineAsync !== 'function') {
        st.blurCsFailed = true;
        return false;
      }
      const hasScopes = typeof device.pushErrorScope === 'function' && typeof device.popErrorScope === 'function';
      const gen = st.gen;
      if (hasScopes) {
        device.pushErrorScope('validation');
        device.pushErrorScope('internal');
      }
      try {
        const WGPU_STAGE_COMPUTE = typeof GPUShaderStage !== 'undefined' ? GPUShaderStage.COMPUTE : 0x4;
        st.bglBlurCs = device.createBindGroupLayout({
          entries: [
            { binding: 0, visibility: WGPU_STAGE_COMPUTE, buffer: { type: 'uniform', hasDynamicOffset: true, minBindingSize: 80 } },
            { binding: 1, visibility: WGPU_STAGE_COMPUTE, texture: { sampleType: 'float', viewDimension: '2d' } },
            { binding: 2, visibility: WGPU_STAGE_COMPUTE, texture: { sampleType: 'float', viewDimension: '2d' } },
            { binding: 3, visibility: WGPU_STAGE_COMPUTE, sampler: { type: 'filtering' } },
            { binding: 4, visibility: WGPU_STAGE_COMPUTE, storageTexture: { access: 'write-only', format: 'rgba8unorm', viewDimension: '2d' } },
          ],
        });
        st.blurCsLayout = device.createPipelineLayout({ bindGroupLayouts: [st.bglBlurCs] });
        st.blurCsMod = device.createShaderModule({ label: 'invar-blur-cs', code: WGPU_BLUR_COMPUTE_WGSL });
      } catch (err) {
        if (hasScopes) {
          Promise.all([device.popErrorScope(), device.popErrorScope()]).catch(() => {});
        }
        st.blurCsFailed = true;
        st.blurCsReady = false;
        H.log('invar webgpu blur compute setup failed (staying on render pass): ' + err);
        return false;
      }
      if (hasScopes) {
        Promise.all([device.popErrorScope(), device.popErrorScope()]).then((errs) => {
          if (st.lost || B.stopped || st.gen !== gen || B.deviceGen !== gen) return;
          const hit = errs && errs.find(Boolean);
          if (hit) {
            st.blurCsFailed = true;
            st.blurCsReady = false;
            H.log('invar webgpu blur compute setup scope error (staying on render pass): ' + (hit.message || hit));
          }
        }, () => {});
      }
      return true;
    }

    function ensureBlurCsPipelinesAsync() {
      if (st.blurCsReady || st.blurCsCompiling || st.blurCsFailed || st.lost || B.stopped) return;
      if (!ensureBlurCsResources()) return;
      st.blurCsCompiling = true;
      const gen = st.gen;
      const entries = ['cs_down2_crop', 'cs_down4_crop', 'cs_blur_hv', 'cs_blur_hv_wide', 'cs_blur_hv_dual'];
      Promise.all(entries.map((entryPoint) =>
        device.createComputePipelineAsync({
          layout: st.blurCsLayout,
          compute: { module: st.blurCsMod, entryPoint },
        })
      )).then((pipes) => {
        st.blurCsCompiling = false;
        if (st.lost || B.stopped || st.gen !== gen || B.deviceGen !== gen || B.activeBackendKind !== 'webgpu') return;
        if (!pipes || pipes.some((p) => !p)) {
          st.blurCsFailed = true;
          return;
        }
        st.blurCsPipes = {
          down2: pipes[0],
          down4: pipes[1],
          blurHv: pipes[2],
          blurHvWide: pipes[3],
          blurHvDual: pipes[4],
        };
        st.blurCsReady = true;
      }, (err) => {
        st.blurCsCompiling = false;
        st.blurCsFailed = true;
        H.log('invar webgpu blur compute compile failed (staying on render pass): ' + err);
      });
    }

    function canComputeBlurSg(sg) {
      if (!(sg > 0.3)) return true;
      const n = Math.ceil(sg * 3.0);
      return (n + (n & 1)) <= WGPU_CS_BLUR_MAX_R;
    }

    function isComputeBlurReady(syncCompile = false) {
      if (H.env('INVAR_WEB_COMPUTE_BLUR') === '0') return false;
      if (st.blurCsFailed || st.lost || B.stopped) return false;
      if (st.blurCsReady && st.blurCsPipes) return true;
      if (!syncCompile) ensureBlurCsPipelinesAsync();
      return false;
    }

    function ensureCullResources() {
      if (st.cullCsFailed || st.lost || B.stopped) return false;
      if (st.bglCullCs && st.cullCsLayout && st.cullCsMod) return true;
      if (typeof device.createComputePipelineAsync !== 'function') {
        st.cullCsFailed = true;
        return false;
      }
      const hasScopes = typeof device.pushErrorScope === 'function' && typeof device.popErrorScope === 'function';
      const gen = st.gen;
      if (hasScopes) {
        device.pushErrorScope('validation');
        device.pushErrorScope('internal');
      }
      try {
        const WGPU_STAGE_COMPUTE = typeof GPUShaderStage !== 'undefined' ? GPUShaderStage.COMPUTE : 0x4;
        st.bglCullCs = device.createBindGroupLayout({
          entries: [
            { binding: 0, visibility: WGPU_STAGE_COMPUTE, buffer: { type: 'uniform', hasDynamicOffset: true, minBindingSize: 64 } },
            { binding: 1, visibility: WGPU_STAGE_COMPUTE, buffer: { type: 'read-only-storage' } },
            { binding: 2, visibility: WGPU_STAGE_COMPUTE, buffer: { type: 'storage' } },
            { binding: 3, visibility: WGPU_STAGE_COMPUTE, buffer: { type: 'storage' } },
            { binding: 4, visibility: WGPU_STAGE_COMPUTE, buffer: { type: 'storage' } },
            { binding: 5, visibility: WGPU_STAGE_COMPUTE, buffer: { type: 'storage' } },
          ],
        });
        st.cullCsLayout = device.createPipelineLayout({ bindGroupLayouts: [st.bglCullCs] });
        st.cullCsMod = device.createShaderModule({ label: 'invar-cull-cs', code: WGPU_CULL_COMPUTE_WGSL });
      } catch (err) {
        if (hasScopes) {
          Promise.all([device.popErrorScope(), device.popErrorScope()]).catch(() => {});
        }
        st.cullCsFailed = true;
        st.cullCsReady = false;
        H.log('invar webgpu cull compute setup failed (staying on direct draw): ' + err);
        return false;
      }
      if (hasScopes) {
        Promise.all([device.popErrorScope(), device.popErrorScope()]).then((errs) => {
          if (st.lost || B.stopped || st.gen !== gen || B.deviceGen !== gen) return;
          const hit = errs && errs.find(Boolean);
          if (hit) {
            st.cullCsFailed = true;
            st.cullCsReady = false;
            H.log('invar webgpu cull compute setup scope error (staying on direct draw): ' + (hit.message || hit));
          }
        }, () => {});
      }
      return true;
    }

    function ensureCullPipelinesAsync() {
      if (st.cullCsReady || st.cullCsCompiling || st.cullCsFailed || st.lost || B.stopped) return;
      if (!ensureCullResources()) return;
      st.cullCsCompiling = true;
      const gen = st.gen;
      const entries = ['cs_cull_count', 'cs_cull_scan', 'cs_cull_scatter'];
      Promise.all(entries.map(async (entryPoint) =>
        device.createComputePipelineAsync({
          layout: st.cullCsLayout,
          compute: { module: st.cullCsMod, entryPoint },
        })
      )).then((pipes) => {
        st.cullCsCompiling = false;
        if (st.lost || B.stopped || st.gen !== gen || B.deviceGen !== gen || B.activeBackendKind !== 'webgpu') return;
        if (!pipes || pipes.some((p) => !p)) {
          st.cullCsFailed = true;
          return;
        }
        st.cullCsPipes = {
          count: pipes[0],
          scan: pipes[1],
          scatter: pipes[2],
        };
        st.cullCsReady = true;
      }, (err) => {
        st.cullCsCompiling = false;
        st.cullCsFailed = true;
        H.log('invar webgpu cull compute compile failed (staying on direct draw): ' + err);
      });
    }

    function isCullComputeReady(syncCompile = false) {
      if (!isGpuDrivenEnabled()) return false;
      if (st.cullCsFailed || st.lost || B.stopped) return false;
      if (st.cullCsReady && st.cullCsPipes) return true;
      if (!syncCompile) ensureCullPipelinesAsync();
      return false;
    }

    function getCullFastPipeline(tag, format) {
      const key = `fast:${tag}:${format}`;
      const hit = st.cullRenderPipes.get(key);
      if (hit) return hit;
      if (st.cullRenderFailed.has(key) || st.cullRenderPending.has(key) || st.lost || B.stopped) return null;
      if (typeof device.createRenderPipelineAsync !== 'function') {
        st.cullRenderFailed.add(key);
        return null;
      }
      st.cullRenderPending.add(key);
      const gen = st.gen;
      let prom;
      try {
        const desc = fastPipelineDescriptor(tag, format);
        desc.vertex = { ...desc.vertex, constants: { USE_CULL_IDX: true } };
        prom = device.createRenderPipelineAsync(desc);
      } catch (err) {
        st.cullRenderPending.delete(key);
        st.cullRenderFailed.add(key);
        H.log('invar webgpu cull fast pipeline error (' + key + '): ' + err);
        return null;
      }
      prom.then((pipe) => {
        st.cullRenderPending.delete(key);
        if (st.lost || B.stopped || st.gen !== gen || B.deviceGen !== gen || B.activeBackendKind !== 'webgpu') return;
        if (!pipe) { st.cullRenderFailed.add(key); return; }
        st.cullRenderPipes.set(key, pipe);
      }, (err) => {
        st.cullRenderPending.delete(key);
        st.cullRenderFailed.add(key);
        H.log('invar webgpu cull fast pipeline compile failed (' + key + '): ' + err);
      });
      return null;
    }

    function getCullBasicPipeline(kind, format, blendMode, shortClip) {
      const key = `basic:${kind}:${format}:${blendMode}:${shortClip ? 1 : 0}`;
      const hit = st.cullRenderPipes.get(key);
      if (hit) return hit;
      if (st.cullRenderFailed.has(key) || st.cullRenderPending.has(key) || st.lost || B.stopped) return null;
      if (typeof device.createRenderPipelineAsync !== 'function') {
        st.cullRenderFailed.add(key);
        return null;
      }
      st.cullRenderPending.add(key);
      const gen = st.gen;
      let prom;
      try {
        const desc = pipelineDescriptor(kind, format, blendMode, shortClip, basicMod);
        desc.vertex = { ...desc.vertex, constants: { USE_CULL_IDX: true } };
        prom = device.createRenderPipelineAsync(desc);
      } catch (err) {
        st.cullRenderPending.delete(key);
        st.cullRenderFailed.add(key);
        H.log('invar webgpu cull basic pipeline error (' + key + '): ' + err);
        return null;
      }
      prom.then((pipe) => {
        st.cullRenderPending.delete(key);
        if (st.lost || B.stopped || st.gen !== gen || B.deviceGen !== gen || B.activeBackendKind !== 'webgpu') return;
        if (!pipe) { st.cullRenderFailed.add(key); return; }
        st.cullRenderPipes.set(key, pipe);
      }, (err) => {
        st.cullRenderPending.delete(key);
        st.cullRenderFailed.add(key);
        H.log('invar webgpu cull basic pipeline compile failed (' + key + '): ' + err);
      });
      return null;
    }

    function ensureCullCapacities(needInsts, needWgs, needSlots) {
      let grew = false;
      const idxNeedBytes = Math.max(16, needInsts * 4);
      if (idxNeedBytes > st.maxStorageBytes) return 0;
      if (!st.cullIdxBuf || needInsts > st.cullIdxCap) {
        const had = !!st.cullIdxBuf;
        let nextCap = Math.max(65536, st.cullIdxCap || 65536);
        while (nextCap < needInsts) nextCap *= 2;
        if (nextCap * 4 > st.maxStorageBytes) nextCap = Math.floor(st.maxStorageBytes / 4);
        if (nextCap < needInsts) return 0;
        if (st.cullIdxBuf) { try { st.cullIdxBuf.destroy(); } catch {} }
        st.cullIdxCap = nextCap;
        st.cullIdxBuf = device.createBuffer({ size: nextCap * 4, usage: WGPU_BUF_STORAGE | WGPU_BUF_COPY_DST });
        st.frameBg = null;
        st.cullBg = null;
        if (had) grew = true;
      }
      const wgNeedBytes = Math.max(16, needWgs * 4);
      if (wgNeedBytes > st.maxStorageBytes) return 0;
      if (!st.wgCountsBuf || !st.wgOffsetsBuf || needWgs > st.cullWgCap) {
        const had = !!st.wgCountsBuf;
        let nextCap = Math.max(512, st.cullWgCap || 512);
        while (nextCap < needWgs) nextCap *= 2;
        if (nextCap * 4 > st.maxStorageBytes) nextCap = Math.floor(st.maxStorageBytes / 4);
        if (nextCap < needWgs) return 0;
        if (st.wgCountsBuf) { try { st.wgCountsBuf.destroy(); } catch {} }
        if (st.wgOffsetsBuf) { try { st.wgOffsetsBuf.destroy(); } catch {} }
        st.cullWgCap = nextCap;
        st.wgCountsBuf = device.createBuffer({ size: nextCap * 4, usage: WGPU_BUF_STORAGE | WGPU_BUF_COPY_DST });
        st.wgOffsetsBuf = device.createBuffer({ size: nextCap * 4, usage: WGPU_BUF_STORAGE | WGPU_BUF_COPY_DST });
        st.cullBg = null;
        if (had) grew = true;
      }
      const indNeedBytes = Math.max(64, needSlots * 16);
      if (indNeedBytes > st.maxStorageBytes) return 0;
      if (!st.indirectBuf || needSlots > st.indirectCap) {
        const had = !!st.indirectBuf;
        let nextCap = Math.max(64, st.indirectCap || 64);
        while (nextCap < needSlots) nextCap *= 2;
        if (nextCap * 16 > st.maxStorageBytes) nextCap = Math.floor(st.maxStorageBytes / 16);
        if (nextCap < needSlots) return 0;
        if (st.indirectBuf) { try { st.indirectBuf.destroy(); } catch {} }
        st.indirectCap = nextCap;
        st.indirectBuf = device.createBuffer({ size: nextCap * 16, usage: WGPU_BUF_STORAGE | WGPU_BUF_INDIRECT | WGPU_BUF_COPY_DST });
        st.cullBg = null;
        if (had) grew = true;
      }
      const uboNeedBytes = Math.max(st.cullUboStride, needSlots * st.cullUboStride);
      if (uboNeedBytes > st.maxUboBufBytes) return 0;
      if (!st.cullUboBuf || needSlots > st.cullUboCap) {
        const had = !!st.cullUboBuf;
        let nextCap = Math.max(64, st.cullUboCap || 64);
        while (nextCap < needSlots) nextCap *= 2;
        if (nextCap * st.cullUboStride > st.maxUboBufBytes) nextCap = Math.floor(st.maxUboBufBytes / st.cullUboStride);
        if (nextCap < needSlots) return 0;
        if (st.cullUboBuf) { try { st.cullUboBuf.destroy(); } catch {} }
        st.cullUboCap = nextCap;
        st.cullUboBuf = device.createBuffer({ size: nextCap * st.cullUboStride, usage: WGPU_BUF_UNIFORM | WGPU_BUF_COPY_DST });
        const nextCpu = new Float32Array(nextCap * st.cullUboFloats);
        if (st.cullUboCpu) nextCpu.set(st.cullUboCpu);
        st.cullUboCpu = nextCpu;
        st.cullUboU32 = new Uint32Array(nextCpu.buffer);
        st.cullBg = null;
        invalidateCullUboShadow(st);
        if (had) grew = true;
      }
      return grew ? 2 : 1;
    }

    function ensureCullBg() {
      if (!st.cullBg) {
        st.cullBg = device.createBindGroup({
          layout: st.bglCullCs,
          entries: [
            { binding: 0, resource: { buffer: st.cullUboBuf, offset: 0, size: 64 } },
            { binding: 1, resource: { buffer: st.instBuf } },
            { binding: 2, resource: { buffer: st.wgCountsBuf } },
            { binding: 3, resource: { buffer: st.wgOffsetsBuf } },
            { binding: 4, resource: { buffer: st.indirectBuf } },
            { binding: 5, resource: { buffer: st.cullIdxBuf } },
          ],
        });
      }
      return st.cullBg;
    }

    function wgpuBlurCsDispatch(cpass, state, pipe, srcView, srcTexW, srcTexH, ox, oy, sw, sh, dstView, dw, dh, sg = 0, lv3View = null, dualMix = 0, dualBoxOff = 0, lv3MapX = 0, lv3MapY = 0, lv3InvW = 0, lv3InvH = 0, lv3MaxU = 0, lv3MaxV = 0, clearBorder = 0) {
      const slot = state.blurCsCursor++;
      const capRes = ensureBlurCsUboCapacity(state.blurCsCursor);
      if (capRes === 0) return -1;
      if (capRes === 2) state.grew = true;
      const off = slot * st.blurCsUboFloats;
      const cpu = st.blurCsUboCpu;
      const u32 = st.blurCsUboU32;
      u32[off + 0] = sw >>> 0;
      u32[off + 1] = sh >>> 0;
      u32[off + 2] = dw >>> 0;
      u32[off + 3] = dh >>> 0;
      cpu[off + 4] = ox;
      cpu[off + 5] = oy;
      cpu[off + 6] = 1 / srcTexW;
      cpu[off + 7] = 1 / srcTexH;
      cpu[off + 8] = sg;
      cpu[off + 9] = dualMix;
      cpu[off + 10] = dualBoxOff;
      cpu[off + 11] = clearBorder;
      cpu[off + 12] = lv3MapX;
      cpu[off + 13] = lv3MapY;
      cpu[off + 14] = lv3InvW;
      cpu[off + 15] = lv3InvH;
      cpu[off + 16] = lv3MaxU;
      cpu[off + 17] = lv3MaxV;
      cpu[off + 18] = 0;
      cpu[off + 19] = 0;
      const v3 = lv3View || st.standView;
      const bg = wmGetOrCreate(blurCsBgCache, [st.blurCsUboBuf, srcView, v3, dstView], () => device.createBindGroup({
        layout: st.bglBlurCs,
        entries: [
          { binding: 0, resource: { buffer: st.blurCsUboBuf, offset: 0, size: 80 } },
          { binding: 1, resource: srcView },
          { binding: 2, resource: v3 },
          { binding: 3, resource: linearClamp },
          { binding: 4, resource: dstView },
        ],
      }));
      cpass.setPipeline(pipe);
      cpass.setBindGroup(0, bg, [slot * st.blurCsUboStride]);
      const isStrip = pipe === st.blurCsPipes.blurHv || pipe === st.blurCsPipes.blurHvWide || pipe === st.blurCsPipes.blurHvDual;
      const effW = clearBorder ? (dw + 2) : dw;
      const effH = clearBorder ? (dh + 2) : dh;
      const wgW = isStrip ? ((effW + 3) >> 2) : ((effW + 15) >> 4);
      const wgH = isStrip ? ((effH + 63) >> 6) : ((effH + 15) >> 4);
      cpass.dispatchWorkgroups(Math.max(1, wgW), Math.max(1, wgH), 1);
      return 1;
    }

    function ensureAdUboCapacity(slotsNeeded) {
      if (slotsNeeded <= st.adUboCap) return 1;
      const needBytes = slotsNeeded * st.adUboStride;
      if (needBytes > st.maxUboBufBytes) return 0;
      let nextSlots = st.adUboCap;
      while (nextSlots < slotsNeeded) nextSlots *= 2;
      if (nextSlots * st.adUboStride > st.maxUboBufBytes) nextSlots = Math.floor(st.maxUboBufBytes / st.adUboStride);
      if (nextSlots < slotsNeeded) return 0;
      try { st.adUboBuf.destroy(); } catch {}
      st.adUboCap = nextSlots;
      st.adUboBuf = device.createBuffer({ size: nextSlots * st.adUboStride, usage: WGPU_BUF_UNIFORM | WGPU_BUF_COPY_DST });
      const nextCpu = new Float32Array(nextSlots * st.adUboFloats);
      nextCpu.set(st.adUboCpu);
      st.adUboCpu = nextCpu;
      return 2;
    }

    function ensureMeshUboCapacity(slotsNeeded) {
      if (slotsNeeded <= st.meshUboCap) return true;
      const needBytes = slotsNeeded * st.meshUboStride;
      if (needBytes > st.maxUboBufBytes) return false;
      let nextSlots = st.meshUboCap;
      while (nextSlots < slotsNeeded) nextSlots *= 2;
      if (nextSlots * st.meshUboStride > st.maxUboBufBytes) nextSlots = Math.floor(st.maxUboBufBytes / st.meshUboStride);
      if (nextSlots < slotsNeeded) return false;
      try { st.meshUboBuf.destroy(); } catch {}
      st.meshUboCap = nextSlots;
      st.meshUboBuf = device.createBuffer({ size: nextSlots * st.meshUboStride, usage: WGPU_BUF_UNIFORM | WGPU_BUF_COPY_DST });
      const nextCpu = new Float32Array(nextSlots * st.meshUboFloats);
      nextCpu.set(st.meshUboCpu);
      st.meshUboCpu = nextCpu;
      return true;
    }

    function getPipelineFor(kind, format, blendMode, syncCompile = false, shortClip = false, useCore = false) {
      if (!isBasicPipeKind(kind)) useCore = true;
      const idx = pipeIndex(kind, format, blendMode, shortClip, useCore);
      if (idx >= 0) {
        const fast = st.pipeArr[idx];
        if (fast) return fast;
      }
      const key = `${kind}:${format}:${blendMode}:${shortClip ? 1 : 0}:${useCore ? 1 : 0}`;
      const hit = st.pipelines.get(key);
      if (hit) {
        if (idx >= 0) st.pipeArr[idx] = hit;
        return hit;
      }
      if (syncCompile) {
        try {
          const mod = useCore ? getFullCoreModSync() : basicMod;
          if (!mod) return null;
          const pipe = device.createRenderPipeline(pipelineDescriptor(kind, format, blendMode, shortClip, mod));
          st.pipelines.set(key, pipe);
          if (idx >= 0) st.pipeArr[idx] = pipe;
          return pipe;
        } catch {
          return null;
        }
      }
      if (shortClip) {
        // SHORT_CLIP is a pixel-identical specialization: compile non-urgently only after
        // firstFrameSubmitted so cold-start Metal compilation never competes with base pipelines.
        if (B.firstFrameSubmitted) ensurePipelineAsync(kind, format, blendMode, false, true, useCore);
        return getPipelineFor(kind, format, blendMode, false, false, useCore);
      }
      ensurePipelineAsync(kind, format, blendMode, true, false, useCore);
      return null;
    }

    // (the frame is read back or kept as a picture, not only shown)
    function pictureKept() {
      return B.rendering || shotAt >= 0 || B.refFrameName !== null;
    }

    // The pipeline a glass shape is drawn with, or null where it is not there yet, or never will be: the frame is then
    // drawn with a plain fill in the shape's place (glassStandIn), and whole again once the pipeline has come
    // (glassCameSince). A picture that is kept, a capture's, waits for it as for any other.
    function glassPipeline(kind, format, syncCompile, shortClip, blendMode = 'premul') {
      if (syncCompile || pictureKept()) {
        return getPipelineFor(kind, format, blendMode, syncCompile, shortClip, true);
      }
      const ask = (short) => {
        if (st.glassFailed.has(`${kind}:${format}:${blendMode}:${short ? 1 : 0}:1`)) return;
        ensurePipelineAsync(kind, format, blendMode, false, short, true, true);
      };
      if (shortClip) {
        if (hasPipelineReady(kind, format, blendMode, true, true)) return getPipelineFor(kind, format, blendMode, false, true, true);
        if (B.firstFrameSubmitted) ask(true);
      }
      if (hasPipelineReady(kind, format, blendMode, false, true)) return getPipelineFor(kind, format, blendMode, false, false, true);
      ask(false);
      return null;
    }

    // Whether a glass pipeline the window's picture was drawn short of (ww.glassMissing, their keys) has come since.
    function glassCameSince(ww) {
      if (ww && ww.glassMissing) for (const key of ww.glassMissing) if (st.pipelines.has(key)) return true;
      return false;
    }

    // The glass pipelines the window's picture is short of that are compiling and not overdue, or null.
    function glassComing(ww) {
      let keys = null;
      if (ww && !ww.destroyed && ww.glassMissing) {
        for (const key of ww.glassMissing) {
          const job = st.pipelineJobs.get(key);
          if (job && !job.finished && !job.overdue) (keys || (keys = [])).push(key);
        }
      }
      return keys;
    }

    // Whether a window still open shows a picture short of a glass pipeline that is coming, or that has come, its frame
    // with it not drawn yet (H.isShaderWaiting, of all windows).
    function glassAwaited() {
      for (let i = 0; i < MB_WINS; i++) {
        const w = wins[i];
        if (w && (w.closed || w.closing)) continue;
        const ww = i === B.winActive ? B.wgpuWin : w && w.wgpuWin;
        if (ww && !ww.destroyed && (glassCameSince(ww) || glassComing(ww))) return true;
      }
      return false;
    }

    // Glass shape `i` of `arr` as a plain fill (kind 0) of about its material's tone; null where the glass has none to
    // speak of (clear glass, a droplet, a progressive blur), and what is under it shows as it is.
    function glassStandIn(arr, i) {
      const b = i * INST, kind = Math.round(arr[b + 5]);
      let cr = arr[b + 8], cg = arr[b + 9], cb = arr[b + 10], a = arr[b + 11];
      if (kind === 5) {
        if (arr[b + 22] < -0.5) return null;
      } else {
        // (the material's own light and what it lets through at rest, FS's `emission` and `transmittance`)
        const t = Math.min(Math.max((a - 0.105) / 0.2, 0), 1);
        const dense = a < 0.46 ? 0 : (a - 0.404) / 0.596;
        if (Math.max(cr, cg, cb) - Math.min(cr, cg, cb) > 0.08) {
          a = Math.max(a, 0.404);
        } else if (0.2126 * cr + 0.7152 * cg + 0.0722 * cb < 0.35) {
          a = 0.41 + 0.59 * dense;
          const m = dense ** 1.5, own = (34 / 255) * (1 - m);
          cr = (own + cr * m) / a; cg = (own + cg * m) / a; cb = (own + cb * m) / a;
        } else {
          a = 0.525 + 0.475 * dense ** 1.35;
          const own = (253 / 255) * (1 - dense);
          cr = own + cr * dense; cg = own + cg * dense; cb = own + cb * dense;
        }
        a *= t * t * (3 - 2 * t);
      }
      a *= arr[b + 15];
      if (!(a > 0)) return null;
      const s = new Float32Array(arr.subarray(b, b + INST));
      s[5] = 0; s[6] = 0; s[7] = 0;
      s[8] = cr; s[9] = cg; s[10] = cb; s[11] = Math.min(a, 1);
      s[12] = s[13] = s[14] = s[15] = 0;
      if (!(s[36] > 0 || s[37] > 0 || s[38] > 0 || s[39] > 0)) s[36] = s[37] = s[38] = s[39] = s[4];
      s[20] = 0;
      if (kind !== 5 || s[23] < 0) s[21] = s[22] = s[23] = 0;
      return s;
    }

    function createSyncPipelineChecked(label, desc) {
      const hasScopes = typeof device.pushErrorScope === 'function' && typeof device.popErrorScope === 'function';
      const gen = st.gen;
      if (hasScopes) {
        device.pushErrorScope('validation');
        device.pushErrorScope('internal');
      }
      let pipe;
      try {
        pipe = device.createRenderPipeline(desc);
      } catch (err) {
        if (hasScopes) {
          Promise.all([device.popErrorScope(), device.popErrorScope()]).catch(() => {});
        }
        throw err;
      }
      if (hasScopes) {
        Promise.all([device.popErrorScope(), device.popErrorScope()]).then((errs) => {
          if (B.stopped || st.lost || st.gen !== gen || B.deviceGen !== gen || B.activeBackendKind !== 'webgpu') return;
          const hit = errs.find(Boolean);
          if (hit) {
            H.log('invar webgpu sync pipeline scope error (' + label + '): ' + (hit.message || hit));
            inWin(0, () => fallbackToWebGL2('wgpu-sync-pipeline-error:' + label, true));
          }
        }, () => {});
      }
      return pipe;
    }

    function getMipPipeline(format = 'rgba8unorm') {
      let pipe = mipPipelines.get(format);
      if (!pipe) {
        try {
          const mod = ensureMipMod();
          pipe = createSyncPipelineChecked('mip:' + format, {
            layout: mipLayout,
            vertex: { module: mod, entryPoint: 'vs_mip' },
            fragment: { module: mod, entryPoint: 'fs_mip', targets: [{ format }] },
            primitive: { topology: 'triangle-list' },
          });
          mipPipelines.set(format, pipe);
        } catch {
          if (format !== 'rgba8unorm') return getMipPipeline('rgba8unorm');
          return null;
        }
      }
      return pipe;
    }
    st.getMipPipeline = getMipPipeline;

    function getPostPipeline(mode, format) {
      const key = `${mode}:${format}`;
      let pipe = st.postPipes.get(key);
      if (!pipe) {
        const mod = ensurePostMod();
        pipe = createSyncPipelineChecked('post:' + key, {
          layout: postLayout,
          vertex: { module: mod, entryPoint: 'vs_post' },
          fragment: {
            module: mod,
            entryPoint: 'fs_post',
            constants: { POST_MODE: mode },
            targets: [{ format }],
          },
          primitive: { topology: 'triangle-list' },
        });
        st.postPipes.set(key, pipe);
      }
      return pipe;
    }

    function getAdPipeline(entryPoint) {
      let pipe = st.adPipes.get(entryPoint);
      if (!pipe) {
        const mod = ensureAdMod();
        pipe = createSyncPipelineChecked('ad:' + entryPoint, {
          layout: adLayout,
          vertex: { module: mod, entryPoint: 'vs_ad_quad' },
          fragment: {
            module: mod,
            entryPoint,
            targets: [{ format: 'rgba8unorm' }],
          },
          primitive: { topology: 'triangle-list' },
        });
        st.adPipes.set(entryPoint, pipe);
      }
      return pipe;
    }

    function getMeshPipeline(bm) {
      let pipe = st.meshPipes.get(bm);
      if (!pipe) {
        const mod = ensureMeshMod();
        let blend;
        let writeMask = 0xF;
        if (bm === 0) {
          blend = {
            color: { srcFactor: 'one', dstFactor: 'one-minus-src-alpha', operation: 'add' },
            alpha: { srcFactor: 'one', dstFactor: 'one-minus-src-alpha', operation: 'add' },
          };
        } else if (bm === 1) {
          blend = {
            color: { srcFactor: 'dst', dstFactor: 'zero', operation: 'add' },
            alpha: { srcFactor: 'zero', dstFactor: 'one', operation: 'add' },
          };
        } else if (bm === 2) {
          blend = {
            color: { srcFactor: 'one', dstFactor: 'one', operation: 'add' },
            alpha: { srcFactor: 'one', dstFactor: 'one', operation: 'add' },
          };
        } else {
          writeMask = 1 << (bm - 3);
          blend = {
            color: { srcFactor: 'one', dstFactor: 'one', operation: 'max' },
            alpha: { srcFactor: 'one', dstFactor: 'one', operation: 'max' },
          };
        }
        pipe = createSyncPipelineChecked('mesh:' + bm, {
          layout: meshLayout,
          vertex: {
            module: mod,
            entryPoint: 'vs_mesh',
            buffers: [{
              arrayStride: 16,
              attributes: [
                { shaderLocation: 0, offset: 0, format: 'float32x2' },
                { shaderLocation: 1, offset: 8, format: 'float32x2' },
              ],
            }],
          },
          fragment: {
            module: mod,
            entryPoint: 'fs_mesh',
            targets: [{ format: 'rgba8unorm', blend, writeMask }],
          },
          primitive: { topology: 'triangle-list' },
        });
        st.meshPipes.set(bm, pipe);
      }
      return pipe;
    }

    function makeWgpuTexEntry(w, h, fmt, usage) {
      const tex = device.createTexture({ size: [w, h, 1], format: fmt, usage });
      return { tex, view: tex.createView(), w, h, fmt };
    }

    function deferTexDestroy(state, tex) {
      if (!tex) return;
      if (state && state.deferDestroy) state.deferDestroy.push(tex);
      else { try { tex.destroy(); } catch {} }
    }

    function flushDeferDestroy(state, submitted) {
      if (!state || !state.deferDestroy || !state.deferDestroy.length) return;
      const toDrop = state.deferDestroy;
      state.deferDestroy = [];
      if (submitted && typeof queue.onSubmittedWorkDone === 'function') {
        queue.onSubmittedWorkDone().then(() => { for (const t of toDrop) { try { t.destroy(); } catch {} } }, () => {});
      } else {
        for (const t of toDrop) { try { t.destroy(); } catch {} }
      }
    }

    function ensureWgpuLevels(ww, w, h, lv0Fmt, pyFmt, state = null) {
      if (!ww.lvSets) ww.lvSets = new Map();
      const key = lv0Fmt + ':' + pyFmt;
      let entry = ww.lvSets.get(key);
      if (!entry || entry.w < w || entry.h < h) {
        const needW = Math.max(entry ? entry.w : 0, w);
        const needH = Math.max(entry ? entry.h : 0, h);
        if (entry) {
          if (entry.lv) { for (const x of entry.lv) if (x && x.tex) deferTexDestroy(state, x.tex); }
          if (entry.lvTmp) { for (const x of entry.lvTmp) if (x && x.tex) deferTexDestroy(state, x.tex); }
        }
        const usageFor = (fmt) => WGPU_TEX_RENDER | WGPU_TEX_BINDING | (fmt === 'rgba8unorm' ? WGPU_TEX_STORAGE : 0) | WGPU_TEX_COPY_SRC | WGPU_TEX_COPY_DST;
        const u0 = usageFor(lv0Fmt);
        const uPy = usageFor(pyFmt);
        const w1 = (needW + 1) >> 1, h1 = (needH + 1) >> 1;
        const w2 = (w1 + 1) >> 1, h2 = (h1 + 1) >> 1;
        const w3 = (w2 + 1) >> 1, h3 = (h2 + 1) >> 1;
        entry = {
          lv: [
            makeWgpuTexEntry(needW, needH, lv0Fmt, u0),
            makeWgpuTexEntry(w1, h1, pyFmt, uPy),
            makeWgpuTexEntry(w2, h2, pyFmt, uPy),
            makeWgpuTexEntry(w3, h3, pyFmt, uPy),
            makeWgpuTexEntry(needW, needH, pyFmt, uPy),
          ],
          lvTmp: [
            null,
            makeWgpuTexEntry(w1, h1, pyFmt, uPy),
            makeWgpuTexEntry(w2, h2, pyFmt, uPy),
            makeWgpuTexEntry(w3, h3, pyFmt, uPy),
          ],
          w: needW,
          h: needH,
        };
        ww.lvSets.set(key, entry);
      }
      ww.lv = entry.lv;
      ww.lvTmp = entry.lvTmp;
      ww.lvW = entry.w;
      ww.lvH = entry.h;
    }

    function ensureWgpuLensLevels(ww, w, h, state = null) {
      if (ww.lensLv && ww.lensW >= w && ww.lensH >= h) return;
      const needW = Math.max(ww.lensW || 0, w);
      const needH = Math.max(ww.lensH || 0, h);
      if (ww.lensLv) { for (const x of ww.lensLv) if (x && x.tex) deferTexDestroy(state, x.tex); }
      const usage = WGPU_TEX_RENDER | WGPU_TEX_BINDING | WGPU_TEX_STORAGE | WGPU_TEX_COPY_SRC;
      const w1 = (needW + 1) >> 1, h1 = (needH + 1) >> 1;
      const w2 = (w1 + 1) >> 1, h2 = (h1 + 1) >> 1;
      ww.lensLv = [
        makeWgpuTexEntry(needW, needH, 'rgba8unorm', usage),
        makeWgpuTexEntry(w1, h1, 'rgba8unorm', usage),
        makeWgpuTexEntry(w2, h2, 'rgba8unorm', usage),
        makeWgpuTexEntry(needW, needH, 'rgba8unorm', usage),
      ];
      ww.lensW = needW;
      ww.lensH = needH;
    }

    function ensureWgpuBlurLayer(ww, depth, tw, th, state = null) {
      if (!ww.blTex) ww.blTex = [null, null, null, null];
      const cur = ww.blTex[depth];
      if (cur && cur.w === tw && cur.h === th) return cur;
      if (cur && cur.tex) deferTexDestroy(state, cur.tex);
      const usage = WGPU_TEX_RENDER | WGPU_TEX_BINDING | WGPU_TEX_COPY_SRC | WGPU_TEX_COPY_DST;
      ww.blTex[depth] = makeWgpuTexEntry(tw, th, 'rgba8unorm', usage);
      return ww.blTex[depth];
    }

    function ensureWgpuBlurPy(ww, w, h, state = null) {
      if (ww.blPy && ww.blPyW >= w && ww.blPyH >= h) return;
      ww.blPyCache = null;
      const needW = Math.max(ww.blPyW || 0, w);
      const needH = Math.max(ww.blPyH || 0, h);
      if (ww.blPy) { for (const x of ww.blPy) if (x && x.tex) deferTexDestroy(state, x.tex); }
      const usage = WGPU_TEX_RENDER | WGPU_TEX_BINDING | WGPU_TEX_STORAGE | WGPU_TEX_COPY_SRC | WGPU_TEX_COPY_DST;
      const w1 = (needW + 1) >> 1, h1 = (needH + 1) >> 1;
      const w2 = (w1 + 1) >> 1, h2 = (h1 + 1) >> 1;
      const w3 = (w2 + 1) >> 1, h3 = (h2 + 1) >> 1;
      ww.blPy = [
        makeWgpuTexEntry(needW, needH, 'rgba8unorm', usage),
        makeWgpuTexEntry(w1, h1, 'rgba8unorm', usage),
        makeWgpuTexEntry(w2, h2, 'rgba8unorm', usage),
        makeWgpuTexEntry(w3, h3, 'rgba8unorm', usage),
        makeWgpuTexEntry(needW, needH, 'rgba8unorm', usage),
      ];
      ww.blPyW = needW;
      ww.blPyH = needH;
    }

    function ensureWgpuGlassSlots(ww) {
      if (!ww.glassSlots) {
        ww.glassSlots = Array.from({ length: GLASS_SLOTS }, () => ({
          tex: null, view: null, fmt: '', bw: 0, bh: 0, gamutP3: 0,
          valid: false, lastFrame: 0,
          px0: 0, pb0: 0, w: 0, h: 0, k: 0, sg: 0, sp: 0,
          contained: false, progressive: false, dualScale: false, dualW: 0, dualWsp: 0,
          through: false, key: null, under: null, underN: 0, picked: 0, refs: null,
          edge: null, fade: null, fadex: null, visX: 0, visY: 0, visW: 0, visH: 0,
        }));
      }
      return ww.glassSlots;
    }

    function ensureWgpuAdTex(ww) {
      if (!ww.adTex) {
        const usage = WGPU_TEX_RENDER | WGPU_TEX_BINDING | WGPU_TEX_COPY_SRC | WGPU_TEX_COPY_DST;
        ww.adTex = [
          makeWgpuTexEntry(AD_MAX, 1, 'rgba8unorm', usage),
          makeWgpuTexEntry(AD_MAX, 1, 'rgba8unorm', usage),
        ];
        ww.adCur = 0;
      }
      if (!ww.adPeakTex) {
        ww.adPeakTex = makeWgpuTexEntry(AD_PEAK_W, AD_MAX, 'rgba8unorm', WGPU_TEX_RENDER | WGPU_TEX_BINDING);
      }
      if (!ww.veilTex) {
        const usage = WGPU_TEX_RENDER | WGPU_TEX_BINDING | WGPU_TEX_COPY_SRC | WGPU_TEX_COPY_DST;
        ww.veilTex = [
          makeWgpuTexEntry(VEIL_MAX, 1, 'rgba8unorm', usage),
          makeWgpuTexEntry(VEIL_MAX, 1, 'rgba8unorm', usage),
        ];
        ww.veilCur = 0;
      }
    }

    function wgpuGrabBlurred(ww, m) {
      const dualCut = m.k > 0 ? 0.55 : 0.3;
      if (m.dualScale && m.sg <= dualCut) return m.k > 0 ? ww.lvTmp[m.k] : ww.lv[4];
      return (m.progressive || (m.contained && m.k === 0)) ? ww.lv[4] : ww.lv[m.k];
    }

    function wgpuShowBlur(m, btView, bw, bh) {
      const [lw, lh] = grabLevels(m);
      const sk = m.progressive ? 0 : m.k, d = 1 << sk, sc = rtScale();
      const py0 = m.top - (m.pb0 + m.h);
      for (let i = 0; i < 4; i++) ggb[i] = m.gb[i];
      gshape.set(m.shape);
      grad.set(m.rad);
      B.gn = m.n;
      B.gthrough = m.through ? 1 : 0;
      gmap[0] = sc / d / bw; gmap[1] = sc / d / bh;
      gmap[2] = -m.px0 / d / bw; gmap[3] = -py0 / d / bh;
      if (m.progressive) {
        const visYTop = m.h - (m.visY + m.visH);
        guvc[0] = (m.visX + 0.5) / bw; guvc[1] = (visYTop + 0.5) / bh;
        guvc[2] = (m.visX + m.visW - 0.5) / bw; guvc[3] = (visYTop + m.visH - 0.5) / bh;
      } else {
        guvc[0] = 0.5 / bw; guvc[1] = 0.5 / bh; guvc[2] = (lw[sk] - 0.5) / bw; guvc[3] = (lh[sk] - 0.5) / bh;
      }
      return btView;
    }

    function wgpuSlotSame(ww, m, key, start) {
      const slots = ensureWgpuGlassSlots(ww);
      const curP3 = (B.surfaceGamutP3 && B.surfaceGamutP3()) ? 1 : 0;
      for (let i = 0; i < GLASS_SLOTS; i++) {
        const s = slots[i];
        if (!s.valid || !s.tex || s.gamutP3 !== curP3 || s.underN !== B.underNowN || s.picked !== B.underPicked) continue;
        if (!s.key || s.key.length !== key.length) continue;
        let eq = true;
        for (let j = 0; j < key.length; j++) if (s.key[j] !== key[j]) { eq = false; break; }
        if (!eq || !grabSame(s.grab, m)) continue;
        if (underSame(s.under, s.refs, start)) return s;
      }
      for (let i = 0; i < GLASS_SLOTS; i++) {
        const s = slots[i];
        if (!s.valid || !s.tex || s.gamutP3 !== curP3 || s.underN !== B.underNowN || s.picked !== B.underPicked) continue;
        if (!s.key || s.key.length !== key.length) continue;
        let eq = true;
        for (let j = 0; j < key.length; j++) if (s.key[j] !== key[j]) { eq = false; break; }
        if (!eq) continue;
        const shift = grabShiftSame(s, m, start, key[2]);
        if (shift && underShiftSame(s.under, s.refs, start, shift[0], shift[1], m, s.grab, key[2], key[0], key[1])) return s;
      }
      return null;
    }

    function wgpuSlotFill(enc, ww, m, frameClock, pinnedSet, state = null) {
      const slots = ensureWgpuGlassSlots(ww);
      const src = wgpuGrabBlurred(ww, m);
      let best = -1, bestClock = Infinity;
      let matchBest = -1, matchClock = Infinity;
      for (let i = 0; i < GLASS_SLOTS; i++) {
        if ((pinnedSet && pinnedSet.has(i)) || damagePinnedSlots.has(slots[i])) continue;
        const s = slots[i];
        if (!s.valid) { best = i; break; }
        if (s.lastFrame < bestClock) { bestClock = s.lastFrame; best = i; }
        if (s.tex && s.bw === src.w && s.bh === src.h && s.fmt === src.fmt && s.lastFrame < matchClock) {
          matchClock = s.lastFrame;
          matchBest = i;
        }
      }
      if (best >= 0 && slots[best].valid && matchBest >= 0 && (matchClock === bestClock || matchClock < frameClock - 1)) best = matchBest;
      if (best < 0) best = 0;
      const s = slots[best];
      // Zero-copy O(1) texture pointer swap (matching WebGL2 slotFill):
      // slot receives src's blurred texture; src receives slot's reusable texture or a fresh matching one.
      const prevTex = s.tex;
      const prevView = s.view;
      const prevW = s.bw, prevH = s.bh, prevFmt = s.fmt;
      s.tex = src.tex;
      s.view = src.view;
      s.bw = src.w;
      s.bh = src.h;
      s.fmt = src.fmt;
      s.valid = false;
      s.refs = null;
      s.lastFrame = frameClock;
      if (prevTex && prevW === src.w && prevH === src.h && prevFmt === src.fmt) {
        src.tex = prevTex;
        src.view = prevView;
      } else {
        if (prevTex) deferTexDestroy(state, prevTex);
        const usage = WGPU_TEX_RENDER | WGPU_TEX_BINDING | (src.fmt === 'rgba8unorm' ? WGPU_TEX_STORAGE : 0) | WGPU_TEX_COPY_SRC | WGPU_TEX_COPY_DST;
        const fresh = device.createTexture({ size: [src.w, src.h, 1], format: src.fmt, usage });
        src.tex = fresh;
        src.view = fresh.createView();
      }
      return { slot: s, idx: best };
    }

    function wgpuSlotKeep(s, m, key, start) {
      if (!s.under || s.under.length < B.underNowN || s.under.length > Math.max(B.underNowN * 4, INST * 64)) {
        s.under = new Float32Array(Math.max(B.underNowN, INST));
      }
      const kept = s.under;
      let refs = null;
      let off = 0;
      for (let p = 0; p < B.underPicked; p++) {
        const b = B.underIdx[p] * INST;
        const tid = instTid(B.f32, b);
        if (tid < 0) {
          const child = captureKeys.get(tid);
          if (!child || tid === instTid(B.f32, start * INST)) return;
          (refs ??= [])[p] = child;
        }
        for (let j = 0; j < INST; j++) kept[off + j] = B.f32[b + j];
        off += INST;
      }
      for (let r = 0; r < B.underRowsN; r += 2) {
        const b0 = B.underRows[r] * INST, b1 = B.underRows[r + 1] * INST;
        kept.set(B.f32.subarray(b0, b1), off);
        off += b1 - b0;
      }
      s.underN = B.underNowN;
      s.picked = B.underPicked;
      s.key = key.slice();
      s.grab = {
        ...m,
        shape: m.shape.slice(0, m.n * 4),
        rad: m.rad.slice(0, m.n * 4),
        edge: m.edge ? m.edge.slice() : null,
      };
      const ga = start * INST;
      s.gx = B.f32[ga];
      s.gy = B.f32[ga + 1];
      s.gw = B.f32[ga + 2];
      s.gh = B.f32[ga + 3];
      s.gkind = B.f32[ga + 5];
      s.refs = refs;
      s.gamutP3 = (B.surfaceGamutP3 && B.surfaceGamutP3()) ? 1 : 0;
      s.valid = true;
    }

    function wgpuPostPass(enc, state, src, sw, sh, dst, w, h, mode, sg, dx, dy, clear = false, cArr = null, lv1 = null, lv2 = null, lv3 = null, scissor = null) {
      const slot = state.postCursor++;
      const capRes = ensurePostUboCapacity(state.postCursor);
      if (capRes === 0) return -1;
      if (capRes === 2) state.grew = true;
      const off = slot * st.postUboFloats;
      const cpu = st.postUboCpu;
      cpu[off + 0] = 1 / src.w;
      cpu[off + 1] = 1 / src.h;
      cpu[off + 2] = mode;
      cpu[off + 3] = sg;
      cpu[off + 4] = (sw - 0.5) / src.w;
      cpu[off + 5] = (sh - 0.5) / src.h;
      cpu[off + 6] = dx;
      cpu[off + 7] = dy;
      if (cArr) {
        const len = Math.min(36, cArr.length);
        for (let i = 0; i < len; i++) cpu[off + 8 + i] = cArr[i];
        for (let i = len; i < 36; i++) cpu[off + 8 + i] = 0;
      } else {
        cpu.fill(0, off + 8, off + 44);
      }
      const v1 = lv1 ? lv1.view : st.standView;
      const v2 = lv2 ? lv2.view : st.standView;
      const v3 = lv3 ? lv3.view : st.standView;
      const bg = wmGetOrCreate(postBgCache, [st.postUboBuf, src.view, v1, v2, v3], () => device.createBindGroup({
        layout: bglPost,
        entries: [
          { binding: 0, resource: { buffer: st.postUboBuf, offset: 0, size: 176 } },
          { binding: 1, resource: src.view },
          { binding: 2, resource: v1 },
          { binding: 3, resource: v2 },
          { binding: 4, resource: v3 },
          { binding: 5, resource: linearClamp },
        ],
      }));
      // Always use loadOp: 'clear' so Apple TBDR GPUs skip loading old tile DRAM on scratch pyramids;
      // downstream guvc clamps strictly to the written sub-rect.
      const pass = enc.beginRenderPass({
        colorAttachments: [{
          view: dst.view,
          loadOp: 'clear',
          storeOp: 'store',
          clearValue: { r: 0, g: 0, b: 0, a: 0 },
        }],
      });
      pass.setViewport(0, 0, w, h, 0, 1);
      if (scissor) pass.setScissorRect(scissor[0], scissor[1], scissor[2], scissor[3]);
      else pass.setScissorRect(0, 0, w, h);
      pass.setPipeline(getPostPipeline(mode, dst.fmt));
      pass.setBindGroup(0, bg, [slot * st.postUboStride]);
      pass.draw(3, 1, 0, 0);
      pass.end();
      return 1;
    }

    function wgpuBlurGlass(enc, state, ww, targetView, targetFmt, targetW, targetH, m, syncCompile = false) {
      const w = m.w, h = m.h, k = m.k, contained = m.contained;
      const py0 = m.top - (m.pb0 + h);
      const fusedOn = H.env('INVAR_WEB_BLUR_FUSED') !== '0' && H.env('INVAR_BLUR_FUSED') !== '0';
      const csReady = !m.through && isComputeBlurReady(syncCompile);
      const csP = csReady ? st.blurCsPipes : null;
      const canSkipBlit = csReady && !contained && !m.progressive && (k >= 1 || ((m.dualScale || m.sg > 0.3) && canComputeBlurSg(m.sg)));
      const lv0Fmt = m.through ? targetFmt : 'rgba8unorm';
      const pyFmt = (m.through && !m.progressive) ? 'rgb10a2unorm' : 'rgba8unorm';
      ensureWgpuLevels(ww, w, h, lv0Fmt, pyFmt, state);
      if (!canSkipBlit) {
        if (wgpuBlitPass(enc, state, targetView, ww.lv[0].view, ww.lv[0].fmt, w, h, m.px0, py0) < 0) return -1;
      }
      const [lw, lh] = grabLevels(m);
      const lv = ww.lv;
      const lvTmp = ww.lvTmp;
      let cpass = null;
      const ensureCpass = () => { if (!cpass) cpass = enc.beginComputePass(); return cpass; };
      const endCpass = () => { if (cpass) { cpass.end(); cpass = null; } };

      if (m.dualScale) {
        const wsp = (m.dualWsp > 0 ? m.dualWsp : 14.0) * rtScale();
        const wsk = wsp / 8.0;
        const wpre = 0.75 * (1.0 - 1.0 / 64.0) / 3.0 + 1.0 / 6.0;
        const wsg = Math.sqrt(Math.max(wsk * wsk - wpre, 0.0));
        const useCsWide = csReady && canComputeBlurSg(wsg);
        if (csReady) {
          const cp = ensureCpass();
          if (canSkipBlit) {
            if (wgpuBlurCsDispatch(cp, state, csP.down2, targetView, targetW, targetH, m.px0, py0, w, h, lv[1].view, lw[1], lh[1]) < 0) { endCpass(); return -1; }
          } else {
            if (wgpuBlurCsDispatch(cp, state, csP.down2, lv[0].view, lv[0].w, lv[0].h, 0, 0, lw[0], lh[0], lv[1].view, lw[1], lh[1]) < 0) { endCpass(); return -1; }
          }
          const dst3 = (wsg > 0.3 && useCsWide) ? lvTmp[3] : lv[3];
          if (k === 1 && wsg >= MB_X4_SG && fusedOn) {
            if (wgpuBlurCsDispatch(cp, state, csP.down4, lv[1].view, lv[1].w, lv[1].h, 0, 0, lw[1], lh[1], dst3.view, lw[3], lh[3]) < 0) { endCpass(); return -1; }
          } else {
            if (wgpuBlurCsDispatch(cp, state, csP.down2, lv[1].view, lv[1].w, lv[1].h, 0, 0, lw[1], lh[1], lv[2].view, lw[2], lh[2]) < 0) { endCpass(); return -1; }
            if (wgpuBlurCsDispatch(cp, state, csP.down2, lv[2].view, lv[2].w, lv[2].h, 0, 0, lw[2], lh[2], dst3.view, lw[3], lh[3]) < 0) { endCpass(); return -1; }
          }
          if (wsg > 0.3) {
            if (useCsWide) {
              if (wgpuBlurCsDispatch(cp, state, csP.blurHvWide, lvTmp[3].view, lvTmp[3].w, lvTmp[3].h, 0, 0, lw[3], lh[3], lv[3].view, lw[3], lh[3], wsg) < 0) { endCpass(); return -1; }
            } else {
              endCpass();
              if (wgpuPostPass(enc, state, lv[3], lw[3], lh[3], lvTmp[3], lw[3], lh[3], 6, wsg, 1, 0) < 0) return -1;
              if (wgpuPostPass(enc, state, lvTmp[3], lw[3], lh[3], lv[3], lw[3], lh[3], 6, wsg, 0, 1) < 0) return -1;
            }
          }
        } else {
          if (wgpuPostPass(enc, state, lv[0], lw[0], lh[0], lv[1], lw[1], lh[1], 1, 0, 0, 0) < 0) return -1;
          if (k === 1 && wsg >= MB_X4_SG && fusedOn) {
            if (wgpuPostPass(enc, state, lv[1], lw[1], lh[1], lv[3], lw[3], lh[3], 8, 0, 0, 0) < 0) return -1;
          } else {
            for (let j = 2; j <= 3; j++) {
              if (wgpuPostPass(enc, state, lv[j - 1], lw[j - 1], lh[j - 1], lv[j], lw[j], lh[j], 1, 0, 0, 0) < 0) return -1;
            }
          }
          if (wsg > 0.3) {
            if (wgpuPostPass(enc, state, lv[3], lw[3], lh[3], lvTmp[3], lw[3], lh[3], 6, wsg, 1, 0) < 0) return -1;
            if (wgpuPostPass(enc, state, lvTmp[3], lw[3], lh[3], lv[3], lw[3], lh[3], 6, wsg, 0, 1) < 0) return -1;
          }
        }
        const d3 = 1 << (3 - k);
        const tw3 = lv[3].w, th3 = lv[3].h;
        const lv3MaxU = (lw[3] - 0.5) / tw3;
        const lv3MaxV = (lh[3] - 0.5) / th3;
        const dualMix = 1.0 - m.dualW;
        const dualBoxOff = k > 0 ? 0.277 : 0.0;
        const lv3MapX = 1.0 / (d3 * tw3);
        const lv3MapY = 1.0 / (d3 * th3);
        const lv3InvW = 1.0 / tw3;
        const lv3InvH = 1.0 / th3;
        const dualCut = k > 0 ? 0.55 : 0.3;
        const tmpK = k > 0 ? lvTmp[k] : lv[4];
        if (m.sg > dualCut) {
          if (csReady && canComputeBlurSg(m.sg)) {
            const cp = ensureCpass();
            if (canSkipBlit && k === 0) {
              if (wgpuBlurCsDispatch(cp, state, csP.blurHvDual, targetView, targetW, targetH, m.px0, py0, w, h, lv[0].view, lw[0], lh[0], m.sg, lv[3].view, dualMix, dualBoxOff, lv3MapX, lv3MapY, lv3InvW, lv3InvH, lv3MaxU, lv3MaxV) < 0) { endCpass(); return -1; }
            } else {
              if (wgpuBlurCsDispatch(cp, state, csP.blurHvDual, lv[k].view, lv[k].w, lv[k].h, 0, 0, lw[k], lh[k], tmpK.view, lw[k], lh[k], m.sg, lv[3].view, dualMix, dualBoxOff, lv3MapX, lv3MapY, lv3InvW, lv3InvH, lv3MaxU, lv3MaxV) < 0) { endCpass(); return -1; }
              if (k > 0) { const swp = lv[k]; lv[k] = lvTmp[k]; lvTmp[k] = swp; }
              else { const swp = lv[0]; lv[0] = lv[4]; lv[4] = swp; }
            }
            endCpass();
          } else {
            endCpass();
            const dual = blurParams;
            dual.fill(0);
            dual[16] = lv3MaxU; dual[17] = lv3MaxV;
            dual[18] = dualMix; dual[19] = dualBoxOff;
            dual[20] = lv3MapX; dual[21] = lv3MapY;
            dual[22] = lv3InvW; dual[23] = lv3InvH;
            if (wgpuPostPass(enc, state, lv[k], lw[k], lh[k], tmpK, lw[k], lh[k], 2, m.sg, 1, 0) < 0) return -1;
            if (wgpuPostPass(enc, state, tmpK, lw[k], lh[k], lv[k], lw[k], lh[k], 5, m.sg, 0, 1, false, dual, null, null, lv[3]) < 0) return -1;
          }
        } else {
          if (csReady) {
            const cp = ensureCpass();
            const sView = (canSkipBlit && k === 0) ? targetView : lv[k].view;
            const sW = (canSkipBlit && k === 0) ? targetW : lv[k].w;
            const sH = (canSkipBlit && k === 0) ? targetH : lv[k].h;
            const sOx = (canSkipBlit && k === 0) ? m.px0 : 0;
            const sOy = (canSkipBlit && k === 0) ? py0 : 0;
            if (wgpuBlurCsDispatch(cp, state, csP.blurHvDual, sView, sW, sH, sOx, sOy, lw[k], lh[k], tmpK.view, lw[k], lh[k], 0.0, lv[3].view, dualMix, dualBoxOff, lv3MapX, lv3MapY, lv3InvW, lv3InvH, lv3MaxU, lv3MaxV) < 0) { endCpass(); return -1; }
            endCpass();
          } else {
            endCpass();
            const dual = blurParams;
            dual.fill(0);
            dual[16] = lv3MaxU; dual[17] = lv3MaxV;
            dual[18] = dualMix; dual[19] = dualBoxOff;
            dual[20] = lv3MapX; dual[21] = lv3MapY;
            dual[22] = lv3InvW; dual[23] = lv3InvH;
            if (wgpuPostPass(enc, state, lv[k], lw[k], lh[k], tmpK, lw[k], lh[k], 5, 0.0, 0, 0, false, dual, null, null, lv[3]) < 0) return -1;
          }
        }
        return 1;
      }
      if (m.progressive) {
        if (contained) {
          // (cut round, contained.h: the capture's pixels outside the cut taken from inside it first, mode 3, then
          // back in lv[0], which the levels and mode 4 read; lv[4] mode 4's own)
          const sc = rtScale();
          const edgeCopy = blurParams;
          edgeCopy.set(m.edge);
          edgeCopy[0] = m.px0 / sc; edgeCopy[1] = py0 / sc;
          edgeCopy[2] = 1 / sc; edgeCopy[3] = 1 / sc;
          if (wgpuPostPass(enc, state, lv[0], w, h, lv[4], w, h, 3, 0, 0, 0, false, edgeCopy) < 0) return -1;
          if (wgpuBlitPass(enc, state, lv[4].view, lv[0].view, lv[0].fmt, w, h, 0, 0) < 0) return -1;
        }
        let prevVar = 0;
        for (let j = 1; j <= k; j++) {
          const targetPx = progLevelPx(m.sp, j, k);
          const haveVar = prevVar + 0.75 * (1 << (2 * j - 2));
          const needVar = Math.max(targetPx * targetPx - haveVar, 0);
          const sgJ = Math.sqrt(needVar) / (1 << j);
          const tmpJ = lvTmp[j];
          if (csReady && (sgJ <= 0.3 || canComputeBlurSg(sgJ))) {
            const cp = ensureCpass();
            if (sgJ > 0.3) {
              if (wgpuBlurCsDispatch(cp, state, csP.down2, lv[j - 1].view, lv[j - 1].w, lv[j - 1].h, 0, 0, lw[j - 1], lh[j - 1], tmpJ.view, lw[j], lh[j]) < 0) { endCpass(); return -1; }
              if (wgpuBlurCsDispatch(cp, state, csP.blurHv, tmpJ.view, tmpJ.w, tmpJ.h, 0, 0, lw[j], lh[j], lv[j].view, lw[j], lh[j], sgJ) < 0) { endCpass(); return -1; }
            } else {
              if (wgpuBlurCsDispatch(cp, state, csP.down2, lv[j - 1].view, lv[j - 1].w, lv[j - 1].h, 0, 0, lw[j - 1], lh[j - 1], lv[j].view, lw[j], lh[j]) < 0) { endCpass(); return -1; }
            }
          } else {
            endCpass();
            const small = lw[j] * lh[j] <= MB_BLUR_2D_PX;
            const onePass = fusedOn && sgJ > 0.3 && (small ? sgJ <= MB_BLUR_2D_SG : sgJ <= MB_BLUR_7X7_SG);
            if (onePass) {
              if (wgpuPostPass(enc, state, lv[j - 1], lw[j - 1], lh[j - 1], tmpJ, lw[j], lh[j], 1, 0, 0, 0) < 0) return -1;
              blur2dLooks(sgJ, !small, blurParams);
              if (wgpuPostPass(enc, state, tmpJ, lw[j], lh[j], lv[j], lw[j], lh[j], 7, sgJ, 0, 0, false, blurParams) < 0) return -1;
            } else {
              if (wgpuPostPass(enc, state, lv[j - 1], lw[j - 1], lh[j - 1], lv[j], lw[j], lh[j], 1, 0, 0, 0) < 0) return -1;
              if (sgJ > 0.3) {
                if (wgpuPostPass(enc, state, lv[j], lw[j], lh[j], tmpJ, lw[j], lh[j], 2, sgJ, 1, 0) < 0) return -1;
                if (wgpuPostPass(enc, state, tmpJ, lw[j], lh[j], lv[j], lw[j], lh[j], 2, sgJ, 0, 1) < 0) return -1;
              }
            }
          }
          prevVar = Math.max(haveVar, targetPx * targetPx);
        }
        endCpass();
        const sc = rtScale();
        const prog = blurParams;
        prog.fill(0);
        prog[0] = m.px0 / sc; prog[1] = py0 / sc;
        prog[2] = 1 / sc; prog[3] = 1 / sc;
        for (let i = 0; i < 4; i++) { prog[4 + i] = m.fade[i]; prog[8 + i] = m.fadex[i]; }
        prog[12] = m.sp; prog[13] = k;
        prog[15] = m.progEaseOn ? 1 : 0;
        if (m.progEaseOn) {
          prog[32] = m.progEase[0]; prog[33] = m.progEase[1];
          prog[34] = m.progEase[2]; prog[35] = m.progEase[3];
        }
        for (let j = 0; j < 4; j++) {
          const dj = 1 << j, tw = lv[j].w, th = lv[j].h;
          prog[16 + j * 4 + 0] = 1 / (dj * tw);
          prog[16 + j * 4 + 1] = 1 / (dj * th);
          prog[16 + j * 4 + 2] = (lw[j] - 0.5) / tw;
          prog[16 + j * 4 + 3] = (lh[j] - 0.5) / th;
        }
        const visYTop = m.h - (m.visY + m.visH);
        if (wgpuPostPass(enc, state, lv[0], w, h, lv[4], w, h, 4, 0, 0, 0, false, prog, lv[1], lv[2], lv[3], [m.visX, visYTop, m.visW, m.visH]) < 0) return -1;
        return 1;
      }
      if (contained) {
        const sc = rtScale();
        const edgeCopy = blurParams;
        edgeCopy.set(m.edge);
        edgeCopy[0] = m.px0 / sc; edgeCopy[1] = py0 / sc;
        edgeCopy[2] = 1 / sc; edgeCopy[3] = 1 / sc;
        if (wgpuPostPass(enc, state, lv[0], w, h, lv[4], w, h, 3, 0, 0, 0, false, edgeCopy) < 0) return -1;
      }
      const needFinalBlur = m.sg > 0.3;
      const useCsFinalBlur = needFinalBlur && csReady && canComputeBlurSg(m.sg);
      if (csReady && (k >= 1 || useCsFinalBlur)) {
        const cp = ensureCpass();
        if (k >= 2 && !contained && needFinalBlur && (k >= 3 || m.sg >= MB_X4_SG) && fusedOn) {
          const dst2 = (k === 2 && useCsFinalBlur) ? lvTmp[2] : lv[2];
          if (canSkipBlit) {
            if (wgpuBlurCsDispatch(cp, state, csP.down4, targetView, targetW, targetH, m.px0, py0, w, h, dst2.view, lw[2], lh[2]) < 0) { endCpass(); return -1; }
          } else {
            if (wgpuBlurCsDispatch(cp, state, csP.down4, lv[0].view, lv[0].w, lv[0].h, 0, 0, lw[0], lh[0], dst2.view, lw[2], lh[2]) < 0) { endCpass(); return -1; }
          }
          for (let j = 3; j <= k; j++) {
            const dstJ = (j === k && useCsFinalBlur) ? lvTmp[j] : lv[j];
            if (wgpuBlurCsDispatch(cp, state, csP.down2, lv[j - 1].view, lv[j - 1].w, lv[j - 1].h, 0, 0, lw[j - 1], lh[j - 1], dstJ.view, lw[j], lh[j]) < 0) { endCpass(); return -1; }
          }
        } else {
          for (let j = 1; j <= k; j++) {
            const dstJ = (j === k && useCsFinalBlur) ? lvTmp[j] : lv[j];
            if (j === 1 && canSkipBlit) {
              if (wgpuBlurCsDispatch(cp, state, csP.down2, targetView, targetW, targetH, m.px0, py0, w, h, dstJ.view, lw[1], lh[1]) < 0) { endCpass(); return -1; }
            } else {
              const srcJ = (j === 1 && contained) ? lv[4] : lv[j - 1];
              if (wgpuBlurCsDispatch(cp, state, csP.down2, srcJ.view, srcJ.w, srcJ.h, 0, 0, lw[j - 1], lh[j - 1], dstJ.view, lw[j], lh[j]) < 0) { endCpass(); return -1; }
            }
          }
        }
        if (useCsFinalBlur) {
          if (k === 0) {
            if (canSkipBlit) {
              if (wgpuBlurCsDispatch(cp, state, csP.blurHv, targetView, targetW, targetH, m.px0, py0, w, h, lv[0].view, lw[0], lh[0], m.sg) < 0) { endCpass(); return -1; }
            } else {
              if (wgpuBlurCsDispatch(cp, state, csP.blurHv, lv[4].view, lv[4].w, lv[4].h, 0, 0, lw[0], lh[0], lv[0].view, lw[0], lh[0], m.sg) < 0) { endCpass(); return -1; }
              const swp = lv[4]; lv[4] = lv[0]; lv[0] = swp;
            }
          } else {
            if (wgpuBlurCsDispatch(cp, state, csP.blurHv, lvTmp[k].view, lvTmp[k].w, lvTmp[k].h, 0, 0, lw[k], lh[k], lv[k].view, lw[k], lh[k], m.sg) < 0) { endCpass(); return -1; }
          }
          endCpass();
          return 1;
        }
        endCpass();
      } else {
        if (k >= 2 && !contained && needFinalBlur && (k >= 3 || m.sg >= MB_X4_SG) && fusedOn) {
          if (wgpuPostPass(enc, state, lv[0], lw[0], lh[0], lv[2], lw[2], lh[2], 8, 0, 0, 0) < 0) return -1;
          for (let j = 3; j <= k; j++) {
            if (wgpuPostPass(enc, state, lv[j - 1], lw[j - 1], lh[j - 1], lv[j], lw[j], lh[j], 1, 0, 0, 0) < 0) return -1;
          }
        } else {
          for (let j = 1; j <= k; j++) {
            if (wgpuPostPass(enc, state, j === 1 && contained ? lv[4] : lv[j - 1], lw[j - 1], lh[j - 1], lv[j], lw[j], lh[j], 1, 0, 0, 0) < 0) return -1;
          }
        }
      }
      if (needFinalBlur) {
        const from = wgpuGrabBlurred(ww, m), tmp = contained && k === 0 ? lv[0] : (k > 0 ? lvTmp[k] : lv[4]);
        if (wgpuPostPass(enc, state, from, lw[k], lh[k], tmp, lw[k], lh[k], 2, m.sg, 1, 0) < 0) return -1;
        if (wgpuPostPass(enc, state, tmp, lw[k], lh[k], from, lw[k], lh[k], 2, m.sg, 0, 1) < 0) return -1;
      }
      return 1;
    }

    function wgpuAdDrawInPass(pass, state, entryPoint, scissor, bdView, prevView, peakView, box, param, ink) {
      const slot = state.adCursor++;
      const capRes = ensureAdUboCapacity(state.adCursor);
      if (capRes === 0) return -1;
      if (capRes === 2) state.grew = true;
      const off = slot * st.adUboFloats;
      const cpu = st.adUboCpu;
      cpu[off + 0] = gmap[0]; cpu[off + 1] = gmap[1]; cpu[off + 2] = gmap[2]; cpu[off + 3] = gmap[3];
      cpu[off + 4] = guvc[0]; cpu[off + 5] = guvc[1]; cpu[off + 6] = guvc[2]; cpu[off + 7] = guvc[3];
      cpu[off + 8] = box[0]; cpu[off + 9] = box[1]; cpu[off + 10] = box[2]; cpu[off + 11] = box[3];
      cpu[off + 12] = param[0]; cpu[off + 13] = param[1]; cpu[off + 14] = param[2]; cpu[off + 15] = param[3];
      cpu[off + 16] = ink[0]; cpu[off + 17] = ink[1]; cpu[off + 18] = ink[2]; cpu[off + 19] = ink[3];
      const bv = bdView || st.standView;
      const pv = prevView || st.standView;
      const kv = peakView || st.standView;
      const bg = wmGetOrCreate(adBgCache, [st.adUboBuf, bv, pv, kv], () => device.createBindGroup({
        layout: bglAd,
        entries: [
          { binding: 0, resource: { buffer: st.adUboBuf, offset: 0, size: 80 } },
          { binding: 1, resource: bv },
          { binding: 2, resource: pv },
          { binding: 3, resource: kv },
          { binding: 4, resource: linearClamp },
        ],
      }));
      pass.setScissorRect(scissor[0], scissor[1], scissor[2], scissor[3]);
      pass.setBindGroup(0, bg, [slot * st.adUboStride]);
      pass.draw(3, 1, 0, 0);
      return 1;
    }

    function wgpuAdRunUpdates(enc, state, ww, bdView, pend, dt) {
      if (!pend.length || !bdView) return 1;
      ensureWgpuAdTex(ww);
      const cur = ww.adCur, nxt = 1 - cur;
      const hasDark = pend.some((p) => p.isDark > 0);
      if (hasDark) {
        const peakPass = enc.beginRenderPass({
          colorAttachments: [{ view: ww.adPeakTex.view, loadOp: 'load', storeOp: 'store' }],
        });
        peakPass.setViewport(0, 0, AD_PEAK_W, AD_MAX, 0, 1);
        peakPass.setPipeline(getAdPipeline('fs_ad_peak'));
        for (const p of pend) {
          if (p.isDark <= 0) continue;
          if (wgpuAdDrawInPass(peakPass, state, 'fs_ad_peak',
            [0, p.sid, AD_PEAK_W, 1], bdView, null, null,
            [p.cx, p.cy, p.hx, p.hy], [0, 0, 0, 0], [0, 0, 0, 0]) < 0) { peakPass.end(); return -1; }
        }
        peakPass.end();
      }
      enc.copyTextureToTexture({ texture: ww.adTex[cur].tex }, { texture: ww.adTex[nxt].tex }, [AD_MAX, 1, 1]);
      const adPass = enc.beginRenderPass({
        colorAttachments: [{ view: ww.adTex[nxt].view, loadOp: 'load', storeOp: 'store' }],
      });
      adPass.setViewport(0, 0, AD_MAX, 1, 0, 1);
      adPass.setPipeline(getAdPipeline('fs_ad'));
      for (const p of pend) {
        if (wgpuAdDrawInPass(adPass, state, 'fs_ad',
          [p.sid, 0, 1, 1], bdView, ww.adTex[cur].view, hasDark ? ww.adPeakTex.view : null,
          [p.cx, p.cy, p.hx, p.hy],
          [p.isDark > 0 ? (p.isDark + p.tintA) : -p.tintA, p.isNew + (p.through ? 2.0 : 0.0) + (p.isInverting ? 4.0 : 0.0), dt, p.sid],
          [0, 0, 0, 0]) < 0) { adPass.end(); return -1; }
      }
      adPass.end();
      ww.adCur = nxt;
      return 1;
    }

    function wgpuVeilRunUpdates(enc, state, ww, bdView, start, end, count, backdropChanged, dt, serial, donorOf = null, onBeforeFirstPass = null) {
      if (B.adMode <= 0 || !bdView) return 1;
      const tid = instTid(B.f32, start * INST);
      let veilPass = null, cur = 0, nxt = 0, past = false;
      for (let i = end; i < count; i++) {
        const b = i * INST;
        const bk = Math.round(B.f32[b + 5]);
        const btid = instTid(B.f32, b);
        if ((bk === 5 || bk === 6) && btid < 0 && btid !== tid) {
          if (!donorOf) break;
          past = true;
          continue;
        }
        if (bk !== 7 || B.f32[b + 23] >= 0 || B.f32[b + 6] >= 0) continue;
        const served = donorOf ? donorOf[i] : 0;
        if (past ? served !== (tid | 0) : served < 0) continue;
        const sl = Math.round(-B.f32[b + 6]) - 1;
        if (sl < 0 || sl >= VEIL_MAX) continue;
        const v = B.veil.slots[sl];
        if (v.updated === serial) continue;
        if (!veilPass) {
          if (onBeforeFirstPass) onBeforeFirstPass();
          ensureWgpuAdTex(ww);
          cur = ww.veilCur; nxt = 1 - cur;
          enc.copyTextureToTexture({ texture: ww.veilTex[cur].tex }, { texture: ww.veilTex[nxt].tex }, [VEIL_MAX, 1, 1]);
          veilPass = enc.beginRenderPass({
            colorAttachments: [{ view: ww.veilTex[nxt].view, loadOp: 'load', storeOp: 'store' }],
          });
          veilPass.setViewport(0, 0, VEIL_MAX, 1, 0, 1);
          veilPass.setPipeline(getAdPipeline('fs_veil'));
        }
        const [cx, cy, hx, hy] = bareTextBox(B.f32, b);
        if (wgpuAdDrawInPass(veilPass, state, 'fs_veil',
          [sl, 0, 1, 1], bdView, ww.veilTex[cur].view, null,
          [cx, cy, hx, hy],
          [v.isNew ? 1 : 0, dt, sl, VEIL_TAU],
          [B.f32[b + 8], B.f32[b + 9], B.f32[b + 10], 1]) < 0) { veilPass.end(); return -1; }
        if (v.isNew) v.settleLeft = 0;
        else if (backdropChanged) v.settleLeft = VEIL_SETTLE_SEC;
        else v.settleLeft = Math.max(v.settleLeft - dt, 0);
        v.isNew = false;
        v.updated = serial;
        v.cx = cx; v.cy = cy; v.hx = hx; v.hy = hy;
      }
      if (veilPass) {
        veilPass.end();
        ww.veilCur = nxt;
      }
      return 1;
    }

    function encodeFramePasses(enc, state, ww, origTargetTex, origTargetView, origFormat, tw, th, sc, arr, n, r, g, b, partsTopLeft, clearAlpha = 1, syncCompile = false, hasGlass = true, mipEncodedSet = null, hasBlurLayer = false, hasLens = false, doShift = false, hasVeil = false, scanRuns = null, scanRunsMeta = null, allowBlurPyCache = true, clearSurface = false) {
      const bgPipe = (B.fastRectOn ? getFastPipeline('rect', origFormat, syncCompile) : null) ||
        getPipelineFor(0, origFormat, 'premul', syncCompile);
      if (!bgPipe) return 0;
      const minFlat = wgpuMinFlat();

      const surfaceP3 = (B.surfaceGamutP3 && B.surfaceGamutP3()) ? 1 : 0;
      const gamutFlagsFor = (tid, src) => {
        let gf = surfaceP3;
        if (tid > 0 && src) {
          let texP3;
          if (tid <= LAYER_TEX) texP3 = src.gamutP3 ? 1 : 0;
          else if (src.gamutP3 !== undefined) texP3 = src.gamutP3 ? 1 : 0;
          else return gf;
          if (texP3 && !surfaceP3) gf |= 2;
          else if (!texP3 && surfaceP3) gf |= 4;
        }
        return gf;
      };

      const writeUbo = (vpW, vpH, scaleV, mips, ox, oy, cullBase = 0, gamutFlags = surfaceP3) => {
        const slot = state.uboCursor++;
        const prevBuf = st.uboBuf;
        if (!ensureUboCapacity(state.uboCursor)) return -1;
        if (st.uboBuf !== prevBuf) state.grew = true;
        const off = slot * st.uboFloats;
        const cpu = st.uboCpu;
        const i32 = st.uboI32;
        cpu[off + 0] = vpW;
        cpu[off + 1] = vpH;
        cpu[off + 2] = scaleV;
        i32[off + 3] = mips | 0;
        cpu[off + 4] = ox;
        cpu[off + 5] = oy;
        cpu[off + 6] = Math.cos(B.glassLightAngle);
        cpu[off + 7] = Math.sin(B.glassLightAngle);
        cpu[off + 8] = ggb[0]; cpu[off + 9] = ggb[1]; cpu[off + 10] = ggb[2]; cpu[off + 11] = ggb[3];
        cpu[off + 12] = gmap[0]; cpu[off + 13] = gmap[1]; cpu[off + 14] = gmap[2]; cpu[off + 15] = gmap[3];
        cpu[off + 16] = guvc[0]; cpu[off + 17] = guvc[1]; cpu[off + 18] = guvc[2]; cpu[off + 19] = guvc[3];
        cpu[off + 20] = B.gthrough; cpu[off + 21] = curTargetView !== origTargetView ? 1 : 0; cpu[off + 22] = gamutFlags; cpu[off + 23] = 0;
        i32[off + 24] = B.gn | 0;
        i32[off + 25] = B.gadN | 0;
        i32[off + 26] = B.adCurMask | 0;
        i32[off + 27] = cullBase | 0;
        if (B.gn > 0) {
          const n4 = Math.min(B.gn, 8) * 4;
          for (let i = 0; i < n4; i++) { cpu[off + 28 + i] = gshape[i]; cpu[off + 60 + i] = grad[i]; }
        }
        if (B.gadN > 0) {
          const a4 = Math.min(B.gadN, 16) * 4;
          for (let i = 0; i < a4; i++) cpu[off + 92 + i] = gadBox[i];
        }
        return slot;
      };

      // Hoist pass state and per-frame bounding boxes across dirty regions so consecutive
      // regions on origTargetView share one GPURenderPassEncoder (avoiding full-target TBDR
      // load/store per dirty rect) and compute frameBoxes at most once per frame.
      let cutBox = null;
      let curTargetTex = origTargetTex;
      let curTargetView = origTargetView;
      let curFormat = origFormat;
      let curScissor = [0, 0, tw, th];
      let bdView = null;
      let activePass = null;
      let passPipe = null;
      let passImgView = null;
      let passOptBg = null;
      let passFrameBg = null;
      let passUboSlot = -1;
      let passUboMips = -1;
      let passUboCullBase = -1;
      let passUboGamutFlags = -1;
      let uboDirty = true;

      const endPass = () => {
        if (activePass) {
          activePass.end();
          activePass = null;
          passPipe = null;
          passImgView = null;
          passOptBg = null;
          passFrameBg = null;
          passUboSlot = -1;
          passUboMips = -1;
          passUboCullBase = -1;
          passUboGamutFlags = -1;
          uboDirty = true;
        }
      };

      const beginPass = (loadOp, clearCol = null) => {
        endPass();
        const att = { view: curTargetView, loadOp, storeOp: 'store' };
        if (loadOp === 'clear') att.clearValue = clearCol || { r: 0, g: 0, b: 0, a: 0 };
        activePass = enc.beginRenderPass({ colorAttachments: [att] });
        activePass.setViewport(0, 0, tw, th, 0, 1);
        activePass.setScissorRect(curScissor[0], curScissor[1], curScissor[2], curScissor[3]);
        passFrameBg = ensureFrameBg();
      };

      const ensurePass = () => {
        if (!activePass) beginPass('load');
      };

      const getOptBg = () => getOptBgForWin(ww, bdView);

      const prepareDraw = (pipe, imgView, mips, optBgOverride = null, cullBase = 0, gamutFlags = surfaceP3) => {
        ensurePass();
        let uboSlot = passUboSlot;
        let needBind0 = false;
        if (uboDirty || uboSlot < 0 || mips !== passUboMips || cullBase !== passUboCullBase || gamutFlags !== passUboGamutFlags) {
          uboSlot = writeUbo(tw / sc, th / sc, sc, mips, 0, 0, cullBase, gamutFlags);
          if (uboSlot < 0) return -1;
          passUboSlot = uboSlot;
          passUboMips = mips;
          passUboCullBase = cullBase;
          passUboGamutFlags = gamutFlags;
          uboDirty = false;
          needBind0 = true;
        }
        const fbg = ensureFrameBg();
        if (fbg !== passFrameBg) {
          // Frame bind group was rebuilt (buffer grew); flag for clean retry.
          state.grew = true;
          passFrameBg = fbg;
          needBind0 = true;
        }
        if (pipe !== passPipe) {
          activePass.setPipeline(pipe);
          passPipe = pipe;
        }
        if (needBind0) {
          activePass.setBindGroup(0, passFrameBg, [uboSlot * st.uboStride]);
        }
        const iv = imgView || st.standView;
        if (iv !== passImgView) {
          activePass.setBindGroup(1, getImgBg(iv));
          passImgView = iv;
        }
        const obg = optBgOverride || getOptBg();
        if (obg !== passOptBg) {
          activePass.setBindGroup(2, obg);
          passOptBg = obg;
        }
        return 1;
      };

      const drawInstRange = (pipe, imgView, mips, firstInst, countInst, optBgOverride = null, gamutFlags = surfaceP3) => {
        if (prepareDraw(pipe, imgView, mips, optBgOverride, 0, gamutFlags) < 0) return -1;
        activePass.draw(6, countInst, 0, firstInst);
        return 1;
      };

      // Glass shapes [from, from + count) with their pipeline, or the plain fills of [from, until) in their place.
      const drawGlass = (gk, gShort, from, count, until, throughTwoPass = false) => {
        const glass = WGPU_GLASS_KIND_SET.has(gk);
        const pipe = glass ? glassPipeline(gk, curFormat, syncCompile, gShort, 'premul')
          : getPipelineFor(gk, curFormat, 'premul', syncCompile, gShort, true);
        const dstOutPipe = throughTwoPass
          ? (glass ? glassPipeline(gk, curFormat, syncCompile, gShort, 'destout')
            : getPipelineFor(gk, curFormat, 'destout', syncCompile, gShort, true))
          : null;
        if (pipe && (!throughTwoPass || dstOutPipe)) {
          if (!throughTwoPass) return drawInstRange(pipe, st.standView, 1, from, count);
          const savedThrough = B.gthrough;
          try {
            for (let j = from; j < from + count; j++) {
              B.gthrough = 2;
              uboDirty = true;
              if (drawInstRange(dstOutPipe, st.standView, 1, j, 1) < 0) return -1;
              B.gthrough = savedThrough;
              uboDirty = true;
              if (drawInstRange(pipe, st.standView, 1, j, 1) < 0) return -1;
            }
          } finally {
            if (B.gthrough !== savedThrough) {
              B.gthrough = savedThrough;
              uboDirty = true;
            }
          }
          return 1;
        }
        if (!glass || syncCompile || pictureKept()) return 0;
        if (!state.glassMissing) state.glassMissing = new Set();
        if (!pipe) {
          state.glassMissing.add(`${gk}:${curFormat}:premul:0:1`);
          if (gShort) state.glassMissing.add(`${gk}:${curFormat}:premul:1:1`);
        }
        if (throughTwoPass && !dstOutPipe) {
          state.glassMissing.add(`${gk}:${curFormat}:destout:0:1`);
          if (gShort) state.glassMissing.add(`${gk}:${curFormat}:destout:1:1`);
        }
        const first = n + 1 + state.compInsts.length;
        for (let i = from; i < until; i++) {
          const fill = glassStandIn(arr, i);
          if (fill) state.compInsts.push(fill);
        }
        const fills = n + 1 + state.compInsts.length - first;
        if (fills === 0) return 1;
        const plain = getPipelineFor(0, curFormat, 'premul');
        return plain ? drawInstRange(plain, st.standView, 1, first, fills) : 0;
      };

      const drawBandedWgpu = (pipe, imgView, mips, startIdx, endIdx) => {
        const toX0 = curScissor[0];
        const toY0 = curScissor[1];
        const toX1 = curScissor[0] + curScissor[2];
        const toY1 = curScissor[1] + curScissor[3];
        let flatPipe = null;
        let flatChecked = false;
        let s = startIdx;
        for (let i = startIdx; i < endIdx; i++) {
          const a = i * INST;
          const k0 = Math.round(arr[a + 5]);
          if (k0 !== 2 && !(k0 === 0 && isBandableKind0(arr, a, sc, minFlat))) continue;
          const isSolidFill = k0 === 0 && arr[a + 11] > 0 && arr[a + 6] <= 0;
          if (isSolidFill) {
            if (!flatChecked) {
              flatChecked = true;
              flatPipe = getFastPipeline('flat', curFormat, syncCompile);
            }
            if (!flatPipe) continue;
          }
          const nb = mbBands(i, n, sc, toX0, toY0, toX1, toY1, bandOut, minFlat);
          if (nb < 0) continue;
          if (i > s) {
            if (drawInstRange(pipe, imgView, mips, s, i - s) < 0) return -1;
          }
          if (nb > 0) {
            let curPipe = null;
            for (let k = 0; k < nb; k++) {
              const o = k * 5;
              const bx = bandOut[o];
              const by = bandOut[o + 1];
              const bw = bandOut[o + 2] - bx;
              const bh = bandOut[o + 3] - by;
              if (bw > 0 && bh > 0) {
                const piecePipe = (bandOut[o + 4] === 1 && flatPipe) ? flatPipe : pipe;
                if (piecePipe !== curPipe) {
                  if (prepareDraw(piecePipe, imgView, mips) < 0) return -1;
                  curPipe = piecePipe;
                }
                activePass.setScissorRect(bx, by, bw, bh);
                activePass.draw(6, 1, 0, i);
              }
            }
            activePass.setScissorRect(curScissor[0], curScissor[1], curScissor[2], curScissor[3]);
          }
          s = i + 1;
        }
        if (endIdx > s) {
          if (drawInstRange(pipe, imgView, mips, s, endIdx - s) < 0) return -1;
        }
        return 1;
      };

      const frameGlassClock = ++B.glassSlotsClock;
      const renderRegion = (clipRect, drawBg) => {
        captureKeys.clear();
        curTargetTex = origTargetTex;
        curTargetView = origTargetView;
        curFormat = origFormat;
        curScissor = clipRect ? [clipRect[0], clipRect[1], clipRect[2], clipRect[3]] : [0, 0, tw, th];
        B.cutOn = !!clipRect;
        if (clipRect) {
          cut[0] = clipRect[0];
          cut[1] = th - (clipRect[1] + clipRect[3]);
          cut[2] = clipRect[2];
          cut[3] = clipRect[3];
        }
        const cutPad = 2 / (sc > 0 ? sc : 1);
        const cutPt = clipRect ? [
          clipRect[0] / sc - cutPad,
          clipRect[1] / sc - cutPad,
          (clipRect[0] + clipRect[2]) / sc + cutPad,
          (clipRect[1] + clipRect[3]) / sc + cutPad,
        ] : null;

        bdView = null;
        gmap.fill(0); guvc.fill(0); ggb.fill(0); B.gn = 0; B.gthrough = 0;
        B.adCurMask = 0;
        adFillUniforms();
        uboDirty = true;

        const effClear = !drawBg
          ? computeEffectiveClear(arr, n, tw, th, sc, r, g, b, clearAlpha)
          : { clearR: r, clearG: g, clearB: b, start: 0, usedOpaqueFillClear: false };
        if (drawBg) {
          if (activePass) {
            activePass.setScissorRect(curScissor[0], curScissor[1], curScissor[2], curScissor[3]);
          } else {
            beginPass('load');
          }
          if (drawInstRange(bgPipe, st.standView, 1, n, 1, st.standOptBg) < 0) { endPass(); return -1; }
        } else {
          beginPass('clear', { r: effClear.clearR, g: effClear.clearG, b: effClear.clearB, a: clearAlpha });
        }

        if (n === 0) {
          return 1;
        }

        let pieces = n;
        while (pieces > 0 && Math.round(arr[(pieces - 1) * INST + 5]) === 12) pieces--;
        if (hasGlass && !B.donorPlanReady) computeDonorPlan(n, tw / sc, th / sc, sc);
        const donorOf = (hasGlass && n > 0) ? B.donorOfBuf : null;
        const donors = new Map();
        const pinnedSlots = new Set();
        const bstack = [];
        let bover = 0;
        let bound = 0, shows = false;
        let start = effClear.start;
        const canReuseRegionRuns = !!(scanRuns && scanRunsMeta && !syncCompile &&
          !hasGlass && !hasBlurLayer && !hasLens && !hasVeil &&
          scanRunsMeta.format === origFormat && scanRunsMeta.sc === sc &&
          scanRunsMeta.minFlat === minFlat);
        let regionRunIdx = 0;

        while (start < n) {
          const tid = instTid(arr, start * INST) | 0;
          const kind = Math.round(arr[start * INST + 5]);
          if (kind === 12) { start++; continue; }
          if (resetsGlassBinding(kind)) bound = 0;

          if (kind === 14) {
            if (bstack.length >= BLUR_LAYERS) { bover++; start++; continue; }
            const bi = start * INST;
            const sigma = Math.abs(arr[bi + 7]);
            const passthrough = (sigma <= 0 && arr[bi + 6] > 0.5);
            // A group that holds nothing (all of it left out off the window) draws nothing.
            if (passthrough && start + 1 < n && Math.round(arr[bi + INST + 5]) === 15) {
              start += 2;
              continue;
            }
            const [px0, py0, px1, py1] = blurLayerBounds(arr, bi, sigma, sc, tw, th);
            const bw = px1 - px0, bh = py1 - py0;
            const pb0 = th - (py0 + bh);
            if (bw <= 0 || bh <= 0 || (!passthrough && sigma <= 0)) {
              bstack.push({ px0, py0, pb0, w: bw, h: bh, sigma: passthrough ? -1 : sigma, active: false });
              start++;
              continue;
            }
            // A plain top-level layer writes only its margin-expanded composite.
            // Both rectangles are in top-left device pixels. Keep two pixels of slack.
            if (clipRect && bstack.length === 0 &&
                (px1 + 2 <= clipRect[0] || px0 >= clipRect[0] + clipRect[2] + 2 ||
                 py1 + 2 <= clipRect[1] || py0 >= clipRect[1] + clipRect[3] + 2)) {
              const last = plainLayerEndArr(arr, start, n, true);
              if (last >= 0) {
                // Later post passes normalize UVs by the largest allocation so far.
                if (!passthrough && (!ww.blPy || bw > ww.blPyW || bh > ww.blPyH)) {
                  ensureWgpuBlurPy(ww, bw, bh, state);
                }
                start = last + 1;
                continue;
              }
            }
            const depth = bstack.length;
            const layer = { px0, py0, pb0, w: bw, h: bh, sigma: passthrough ? -1 : sigma, active: true };
            if (allowBlurPyCache && !depth && !passthrough && sigma > 0 && Number.isFinite(sigma) && bw > 0 && bh > 0) {
              const last = plainLayerEndArr(arr, start, n);
              layer.bits = plainBlurBits(start, last);
              if (layer.bits && matchesWgpuBlur(ww, layer, tw, th, sc)) {
                // Rejoin the normal pop for the current opacity, clips and bindings.
                layer.cachedLevel = ww.blPyCache.k;
                bstack.push(layer);
                start = last;
                continue;
              }
            }
            const bl = ensureWgpuBlurLayer(ww, depth, tw, th, state);
            bstack.push(layer);
            endPass();
            curTargetTex = bl.tex;
            curTargetView = bl.view;
            curFormat = 'rgba8unorm';
            curScissor = [px0, py0, bw, bh];
            B.cutOn = true;
            cut[0] = px0; cut[1] = pb0; cut[2] = bw; cut[3] = bh;
            beginPass('clear', { r: 0, g: 0, b: 0, a: 0 });
            start++;
            continue;
          }

          if (kind === 15) {
            if (bover > 0) { bover--; start++; continue; }
            if (bstack.length === 0) { start++; continue; }
            const L = bstack.pop();
            if (!L.active) { start++; continue; }
            const depth = bstack.length;
            const passthrough = L.sigma < 0;
            let k = L.cachedLevel ?? 0;
            if (L.cachedLevel === undefined) {
              endPass();
              if (!passthrough) {
                ww.blPyCache = null;
                ensureWgpuBlurPy(ww, L.w, L.h, state);
                const bp = blurDownsamplePlan(L.sigma * sc, 3, false);
                k = bp.k;
                const sg = bp.sg;
                const lw = [L.w, 0, 0, 0], lh = [L.h, 0, 0, 0];
                for (let j = 1; j <= 3; j++) {
                  lw[j] = (lw[j - 1] + 1) >> 1;
                  lh[j] = (lh[j - 1] + 1) >> 1;
                }
                const csReady = isComputeBlurReady(syncCompile);
                const useCsBlur = csReady && canComputeBlurSg(sg);
                const canSkipBlit = csReady && (k >= 1 || (sg > 0.3 && useCsBlur));
                if (canSkipBlit) {
                  const csP = st.blurCsPipes;
                  const cp = enc.beginComputePass();
                  if (k === 0) {
                    if (wgpuBlurCsDispatch(cp, state, csP.blurHv, ww.blTex[depth].view, tw, th, L.px0, L.py0, L.w, L.h, ww.blPy[0].view, L.w, L.h, sg, null, 0, 0, 0, 0, 0, 0, 0, 0, 1) < 0) { cp.end(); return -1; }
                    cp.end();
                  } else {
                    for (let j = 1; j <= k; j++) {
                      const sView = j === 1 ? ww.blTex[depth].view : ww.blPy[j - 1].view;
                      const sW = j === 1 ? tw : ww.blPy[j - 1].w;
                      const sH = j === 1 ? th : ww.blPy[j - 1].h;
                      const sOx = j === 1 ? L.px0 : 0;
                      const sOy = j === 1 ? L.py0 : 0;
                      const dstE = (j === k && sg > 0.3 && useCsBlur) ? ww.blPy[4] : ww.blPy[j];
                      const cb = (j === k && !(sg > 0.3)) ? 1 : 0;
                      if (wgpuBlurCsDispatch(cp, state, csP.down2, sView, sW, sH, sOx, sOy, lw[j - 1], lh[j - 1], dstE.view, lw[j], lh[j], 0, null, 0, 0, 0, 0, 0, 0, 0, 0, cb) < 0) { cp.end(); return -1; }
                    }
                    if (sg > 0.3) {
                      if (useCsBlur) {
                        if (wgpuBlurCsDispatch(cp, state, csP.blurHv, ww.blPy[4].view, ww.blPy[4].w, ww.blPy[4].h, 0, 0, lw[k], lh[k], ww.blPy[k].view, lw[k], lh[k], sg, null, 0, 0, 0, 0, 0, 0, 0, 0, 1) < 0) { cp.end(); return -1; }
                        cp.end();
                      } else {
                        cp.end();
                        if (wgpuPostPass(enc, state, ww.blPy[k], lw[k], lh[k], ww.blPy[4], lw[k], lh[k], 2, sg, 1, 0, true) < 0) return -1;
                        if (wgpuPostPass(enc, state, ww.blPy[4], lw[k], lh[k], ww.blPy[k], lw[k], lh[k], 2, sg, 0, 1, true) < 0) return -1;
                      }
                    } else {
                      cp.end();
                    }
                  }
                } else {
                  // Blit L.w x L.h into blPy[0] with loadOp:'clear' so padding outside L.w x L.h is transparent black.
                  if (wgpuBlitPass(enc, state, ww.blTex[depth].view, ww.blPy[0].view, 'rgba8unorm', L.w, L.h, L.px0, L.py0) < 0) return -1;
                  for (let j = 1; j <= k; j++) {
                    if (wgpuPostPass(enc, state, ww.blPy[j - 1], lw[j - 1], lh[j - 1], ww.blPy[j], lw[j], lh[j], 1, 0, 0, 0, true) < 0) return -1;
                  }
                  if (sg > 0.3) {
                    if (wgpuPostPass(enc, state, ww.blPy[k], lw[k], lh[k], ww.blPy[4], lw[k], lh[k], 2, sg, 1, 0, true) < 0) return -1;
                    if (wgpuPostPass(enc, state, ww.blPy[4], lw[k], lh[k], ww.blPy[k], lw[k], lh[k], 2, sg, 0, 1, true) < 0) return -1;
                  }
                }
                if (allowBlurPyCache && L.bits && ww.blPy?.[k]?.view && !st.lost) {
                  ww.blPyCache = {
                    px0: L.px0, py0: L.py0, pb0: L.pb0, w: L.w, h: L.h, sigma: L.sigma,
                    tw, th, sc, blPyW: ww.blPyW, blPyH: ww.blPyH, k,
                    gamutP3: (B.surfaceGamutP3 && B.surfaceGamutP3()) ? 1 : 0,
                    bits: L.bits.slice(),
                  };
                }
              }
              let parent = bstack.length - 1;
              while (parent >= 0 && !bstack[parent].active) parent--;
              if (parent >= 0) {
                const P = bstack[parent];
                curTargetTex = ww.blTex[parent].tex;
                curTargetView = ww.blTex[parent].view;
                curFormat = 'rgba8unorm';
                curScissor = [P.px0, P.py0, P.w, P.h];
                B.cutOn = true;
                cut[0] = P.px0; cut[1] = P.pb0; cut[2] = P.w; cut[3] = P.h;
              } else {
                curTargetTex = origTargetTex;
                curTargetView = origTargetView;
                curFormat = origFormat;
                curScissor = clipRect ? [clipRect[0], clipRect[1], clipRect[2], clipRect[3]] : [0, 0, tw, th];
                B.cutOn = !!clipRect;
                if (clipRect) {
                  cut[0] = clipRect[0]; cut[1] = th - (clipRect[1] + clipRect[3]); cut[2] = clipRect[2]; cut[3] = clipRect[3];
                }
              }
            }
            const compPipe = getPipelineFor(4, curFormat, 'premul', syncCompile);
            if (!compPipe) { endPass(); return 0; }
            const comp = new Float32Array(INST);
            comp.set(arr.subarray(start * INST, (start + 1) * INST));
            comp[0] = L.px0 / sc;
            comp[1] = L.py0 / sc;
            comp[2] = L.w / sc;
            comp[3] = L.h / sc;
            comp[4] = 0; comp[5] = 4; comp[6] = 0; comp[7] = 0;
            comp[8] = 1; comp[9] = 1; comp[10] = 1;
            if (passthrough) {
              comp[12] = L.px0 / tw;
              comp[13] = L.py0 / th;
              comp[14] = L.w / tw;
              comp[15] = L.h / th;
            } else {
              const d = 1 << k, bw2 = ww.blPy[k].w, bh2 = ww.blPy[k].h;
              comp[12] = 0;
              comp[13] = 0;
              comp[14] = L.w / (d * bw2);
              comp[15] = L.h / (d * bh2);
            }
            comp[20] = comp[21] = comp[22] = comp[23] = 0;
            comp.fill(0, 32, 40);
            const compSlot = n + 1 + state.compInsts.length;
            state.compInsts.push(comp);
            const srcView = passthrough ? ww.blTex[depth].view : ww.blPy[k].view;
            if (drawInstRange(compPipe, srcView, 1, compSlot, 1) < 0) { endPass(); return -1; }
            start++;
            continue;
          }

          if (kind === 8) {
            let childN = Math.round(arr[start * INST + 12]);
            if (childN < 0) childN = 0;
            if (start + 1 + childN > n) childN = n - start - 1;
            const hb = start * INST;
            if (childN <= 0 || arr[hb + 11] <= 0.001 || arr[hb + 2] <= 0 || arr[hb + 3] <= 0) {
              start += 1 + childN;
              continue;
            }
            const lensPipe = getPipelineFor(8, curFormat, 'premul', syncCompile);
            if (!lensPipe) { endPass(); return 0; }
            B.glassDrawn = true;
            const scF = rtScale();
            const blurPt = Math.max(arr[hb + 7], 0);
            const refrPt = Math.max(arr[hb + 14], 0);
            const margin = blurPt * 3 + refrPt + 4;
            let x0 = arr[hb], y0 = arr[hb + 1], x1 = arr[hb] + arr[hb + 2], y1 = arr[hb + 1] + arr[hb + 3];
            let cx0 = 1e9, cy0 = 1e9, cx1 = -1e9, cy1 = -1e9, cHasRot = false, cAny = false;
            for (let ci = start + 1; ci < start + 1 + childN; ci++) {
              const cb = ci * INST;
              const ck = Math.round(arr[cb + 5]);
              if (ck === 12 || arr[cb + 2] <= 0 || arr[cb + 3] <= 0) continue;
              if (ck !== 17 && arr[cb + 32] !== 0) cHasRot = true;
              const hasTail = ck === 0 && arr[cb + 23] < -0.5 && arr[cb + 21] === 0 && arr[cb + 22] === 0;
              const grow = ck === 2 ? Math.abs(arr[cb + 7]) * 3 + (arr[cb + 20] <= -2.5 ? 14 : 2) : (hasTail ? (arr[cb + 23] <= -2.5 ? 14 : 9) : 1);
              const bx0 = arr[cb] - grow, by0 = arr[cb + 1] - grow;
              const bx1 = arr[cb] + arr[cb + 2] + grow, by1 = arr[cb + 1] + arr[cb + 3] + grow;
              if (bx0 < x0) x0 = bx0; if (by0 < y0) y0 = by0;
              if (bx1 > x1) x1 = bx1; if (by1 > y1) y1 = by1;
              if (bx0 < cx0) cx0 = bx0; if (by0 < cy0) cy0 = by0;
              if (bx1 > cx1) cx1 = bx1; if (by1 > cy1) cy1 = by1;
              cAny = true;
            }
            if (!cAny) { start += 1 + childN; continue; }
            let bx0Lim = arr[hb] - margin, by0Lim = arr[hb + 1] - margin;
            let bx1Lim = arr[hb] + arr[hb + 2] + margin, by1Lim = arr[hb + 1] + arr[hb + 3] + margin;
            if (!cHasRot && arr[hb + 32] === 0) {
              const bpad = blurPt * 3 + 2;
              bx0Lim = Math.max(bx0Lim, cx0 - bpad);
              by0Lim = Math.max(by0Lim, cy0 - bpad);
              bx1Lim = Math.min(bx1Lim, cx1 + bpad);
              by1Lim = Math.min(by1Lim, cy1 + bpad);
              if (bx1Lim <= bx0Lim || by1Lim <= by0Lim) { start += 1 + childN; continue; }
            } else {
              bx0Lim = x0 - margin; by0Lim = y0 - margin;
              bx1Lim = x1 + margin; by1Lim = y1 + margin;
            }
            const ox = Math.floor(bx0Lim * scF) / scF;
            const oy = Math.floor(by0Lim * scF) / scF;
            const pw = Math.min(Math.max(1, Math.ceil((bx1Lim - ox) * scF)), Math.max(rtW(), 2048));
            const ph = Math.min(Math.max(1, Math.ceil((by1Lim - oy) * scF)), Math.max(rtH(), 2048));
            // Only the lens composite reaches the canvas. Preserve the allocation
            // history used by later lenses even when its children need no passes.
            if (cutPt && !bstack.length && !boxHits(cutBox || (cutBox = frameBoxes(frameIndex(n))), start, cutPt)) {
              // Missing child images or offscreen layers still invalidate the retained canvas.
              for (let ci = start + 1; ci <= start + childN; ci++) {
                const cb = ci * INST;
                const ck = Math.round(arr[cb + 5]);
                if (ck === 5 || ck === 6 || ck === 8 || ck === 9 || ck === 12 || ck === 14 || ck === 15) continue;
                const id = instTid(arr, cb) | 0;
                if (id > 0 && (id <= STREAM_TEX || id > LAYER_TEX) && !texSourceOf(id)?.wgpuView) B.drewMissing = true;
              }
              if (!ww.lensLv || pw > ww.lensW || ph > ww.lensH) {
                ensureWgpuLensLevels(ww, pw, ph, state);
              }
              start += 1 + childN;
              continue;
            }
            ensureWgpuLensLevels(ww, pw, ph, state);
            endPass();
            // Pass 1: render children into lensLv[0]
            const lensPass = enc.beginRenderPass({
              colorAttachments: [{ view: ww.lensLv[0].view, loadOp: 'clear', storeOp: 'store', clearValue: { r: 0, g: 0, b: 0, a: 0 } }],
            });
            lensPass.setViewport(0, 0, pw, ph, 0, 1);
            lensPass.setScissorRect(0, 0, pw, ph);
            const lFbg = ensureFrameBg();
            let cs = start + 1, cendAll = start + 1 + childN;
            let lReady = true;
            while (cs < cendAll) {
              const ctid = instTid(arr, cs * INST) | 0;
              const ck = Math.round(arr[cs * INST + 5]);
              if (ck === 5 || ck === 6 || ck === 8 || ck === 9 || ck === 12 || ck === 14 || ck === 15 || ctid < 0) {
                cs++;
                continue;
              }
              let ce = cs + 1;
              const cCore = needsFullCoreForInst(arr, cs * INST, ck);
              while (ce < cendAll && (instTid(arr, ce * INST) | 0) === ctid && Math.round(arr[ce * INST + 5]) === ck &&
                needsFullCoreForInst(arr, ce * INST, ck) === cCore) ce++;
              let cShort = (WGPU_SHORT_CLIP_MASK & (1 << ck)) !== 0;
              if (cShort) {
                for (let ci = cs; ci < ce; ci++) {
                  if (!isShortClipInst(arr, ci * INST, ck)) { cShort = false; break; }
                }
              }
              const cPipe = getPipelineFor(ck, 'rgba8unorm', 'premul', syncCompile, cShort, cCore);
              if (!cPipe) { lReady = false; cs = ce; continue; }
              let cView = st.standView, cmips = 1, cSkip = false, cSrc = null;
              if (ctid > 0) {
                const src = texSourceOf(ctid);
                cSrc = src;
                const resolved = resolveSampledTex(src, (ctid <= STREAM_TEX && src && src.mips) ? src.mips : 1, mipEncodedSet);
                if (resolved) {
                  cView = resolved.view;
                  cmips = resolved.mips;
                } else if (ctid > STREAM_TEX) {
                  if (ctid > LAYER_TEX) B.drewMissing = true;
                  cSkip = true;
                } else {
                  B.drewMissing = true;
                }
              }
              if (!cSkip) {
                const cSlot = writeUbo(pw / scF, ph / scF, scF, cmips, ox, oy, 0, gamutFlagsFor(ctid, cSrc));
                if (cSlot < 0) { lensPass.end(); return -1; }
                lensPass.setPipeline(cPipe);
                lensPass.setBindGroup(0, lFbg, [cSlot * st.uboStride]);
                lensPass.setBindGroup(1, getImgBg(cView));
                lensPass.setBindGroup(2, st.standOptBg);
                lensPass.draw(6, ce - cs, 0, cs);
              }
              cs = ce;
            }
            lensPass.end();
            if (!lReady) return 0;
            // Pass 2: optional downsample + separable Gaussian blur in rgba8unorm
            const lw = [pw, (pw + 1) >> 1, (((pw + 1) >> 1) + 1) >> 1];
            const lh = [ph, (ph + 1) >> 1, (((ph + 1) >> 1) + 1) >> 1];
            const sp = blurPt * scF;
            let { k: lk, sg } = blurDownsamplePlan(sp, 2, true);
            let lensOut = ww.lensLv[0];
            if (sp > 0.25) {
              const csReady = isComputeBlurReady(syncCompile);
              const useCsBlur = csReady && canComputeBlurSg(sg);
              if (csReady && (lk > 0 || sg > 0.3)) {
                const csP = st.blurCsPipes;
                const cp = enc.beginComputePass();
                for (let j = 1; j <= lk; j++) {
                  const dstE = (j === lk && sg > 0.3 && useCsBlur) ? ww.lensLv[3] : ww.lensLv[j];
                  if (wgpuBlurCsDispatch(cp, state, csP.down2, ww.lensLv[j - 1].view, ww.lensLv[j - 1].w, ww.lensLv[j - 1].h, 0, 0, lw[j - 1], lh[j - 1], dstE.view, lw[j], lh[j]) < 0) { cp.end(); return -1; }
                }
                if (sg > 0.3) {
                  if (useCsBlur) {
                    if (lk === 0) {
                      if (wgpuBlurCsDispatch(cp, state, csP.blurHv, ww.lensLv[0].view, ww.lensLv[0].w, ww.lensLv[0].h, 0, 0, lw[0], lh[0], ww.lensLv[3].view, lw[0], lh[0], sg) < 0) { cp.end(); return -1; }
                      lensOut = ww.lensLv[3];
                    } else {
                      if (wgpuBlurCsDispatch(cp, state, csP.blurHv, ww.lensLv[3].view, ww.lensLv[3].w, ww.lensLv[3].h, 0, 0, lw[lk], lh[lk], ww.lensLv[lk].view, lw[lk], lh[lk], sg) < 0) { cp.end(); return -1; }
                      lensOut = ww.lensLv[lk];
                    }
                    cp.end();
                  } else {
                    cp.end();
                    if (wgpuPostPass(enc, state, ww.lensLv[lk], lw[lk], lh[lk], ww.lensLv[3], lw[lk], lh[lk], 2, sg, 1, 0) < 0) return -1;
                    if (wgpuPostPass(enc, state, ww.lensLv[3], lw[lk], lh[lk], ww.lensLv[lk], lw[lk], lh[lk], 2, sg, 0, 1) < 0) return -1;
                    lensOut = ww.lensLv[lk];
                  }
                } else {
                  cp.end();
                  lensOut = ww.lensLv[lk];
                }
              } else {
                for (let j = 1; j <= lk; j++) {
                  if (wgpuPostPass(enc, state, ww.lensLv[j - 1], lw[j - 1], lh[j - 1], ww.lensLv[j], lw[j], lh[j], 1, 0, 0, 0) < 0) return -1;
                }
                if (sg > 0.3) {
                  if (wgpuPostPass(enc, state, ww.lensLv[lk], lw[lk], lh[lk], ww.lensLv[3], lw[lk], lh[lk], 2, sg, 1, 0) < 0) return -1;
                  if (wgpuPostPass(enc, state, ww.lensLv[3], lw[lk], lh[lk], ww.lensLv[lk], lw[lk], lh[lk], 2, sg, 0, 1) < 0) return -1;
                }
                lensOut = ww.lensLv[lk];
              }
            } else {
              lk = 0;
              lensOut = ww.lensLv[0];
            }
            // Pass 3: composite refracted & SDF-clipped foreground lens onto target
            const prevBd = bdView;
            const prevMap = Float32Array.from(gmap);
            const prevUvc = Float32Array.from(guvc);
            bdView = lensOut.view;
            const lwTex = lensOut.w, lhTex = lensOut.h, dLv = 1 << lk;
            gmap[0] = scF / dLv / lwTex; gmap[1] = scF / dLv / lhTex;
            gmap[2] = -(ox * scF) / dLv / lwTex; gmap[3] = -(oy * scF) / dLv / lhTex;
            guvc[0] = 0.5 / lwTex; guvc[1] = 0.5 / lhTex;
            guvc[2] = (lw[lk] - 0.5) / lwTex; guvc[3] = (lh[lk] - 0.5) / lhTex;
            uboDirty = true;
            if (drawInstRange(lensPipe, st.standView, 1, start, 1) < 0) { endPass(); return -1; }
            bdView = prevBd;
            gmap.set(prevMap);
            guvc.set(prevUvc);
            uboDirty = true;
            start += 1 + childN;
            continue;
          }

          const h = kind === 9;
          if (tid < 0) {
            let end = start + 1;
            while (end < n && (instTid(arr, end * INST) | 0) === tid) {
              const ek = Math.round(arr[end * INST + 5]);
              if (ek === 8 || ek === 14 || ek === 15) break;
              if (ek !== kind) break;
              end++;
            }
            const newCapture = tid !== bound;
            B.glassDrawn = true;
            // Reuse the whole capture, including merged shapes, margins and bare
            // ink. Keep candidate donors for subsequent runs across separate cuts.
            const cached = newCapture && clipRect && !bstack.length && damageBounds.get(start);
            if (cached && cached.end === end && !donorEligTids.has(tid) && outsideCut(cached.m, 2)) {
              rememberCapture(start, null);
              bound = tid;
              shows = false;
              start = end;
              continue;
            }
            if (newCapture) {
              const m = grabOf(start, end, n, donorOf, false, !!(clearSurface && clearAlpha < 0.999));
              if (!m) {
                rememberCapture(start, null);
                shows = false;
                bound = tid;
              } else {
                const key = [rtW(), rtH(), rtScale(), r, g, b, clearAlpha, allowBlurPyCache ? 1 : 0];
                let s = (curTargetView === origTargetView) ? damageHits.get(start) : null;
                let known = s || underTake(start, n, pieces, m, donorOf);
                if (!s && known) s = wgpuSlotSame(ww, m, key, start);
                let reblurred = false;
                let slotIdx = -1;
                if (!s) {
                  reblurred = true;
                  endPass();
                  if (wgpuBlurGlass(enc, state, ww, curTargetView, curFormat, tw, th, m, syncCompile) < 0) return -1;
                  const filled = wgpuSlotFill(enc, ww, m, frameGlassClock, pinnedSlots, state);
                  s = filled.slot;
                  slotIdx = filled.idx;
                  const canKeep = !B.cutOn || (m.px0 >= cut[0] && m.px0 + m.w <= cut[0] + cut[2] && m.pb0 >= cut[1] && m.pb0 + m.h <= cut[1] + cut[3]);
                  if (known && !B.drewMissing && canKeep) {
                    wgpuSlotKeep(s, m, key, start);
                    // An unresolved child is not cacheable. Replaying the same frame
                    // must not keep resetting the settling deadline.
                    if (!s.valid) known = false;
                  }
                } else {
                  s.lastFrame = frameGlassClock;
                  slotIdx = ww.glassSlots.indexOf(s);
                }
                rememberCapture(start, s);
                bdView = wgpuShowBlur(m, s.view, s.bw, s.bh);
                const backdropChanged = reblurred && (known || !B.adSameAgain);
                const adPend = adCollectAndMatch(start, n, m, backdropChanged, s.tex, B.adCurDt, B.adFrameSerial, reblurred && !backdropChanged, s.valid ? s.key : null);
                if (adPend.length) {
                  endPass();
                  if (wgpuAdRunUpdates(enc, state, ww, bdView, adPend, B.adCurDt) < 0) return -1;
                }
                // Check veil updates lazily — only endPass() if a veil slot actually needs updating
                if (B.adMode > 0) {
                  if (wgpuVeilRunUpdates(enc, state, ww, bdView, start, end, n, backdropChanged, B.adCurDt, B.adFrameSerial, donorOf, endPass) < 0) return -1;
                }
                adFillUniforms();
                uboDirty = true;
                shows = true;
                bound = tid;
                if (bstack.length === 0 && slotIdx >= 0 && donorEligTids.has(tid)) {
                  pinnedSlots.add(slotIdx);
                  donors.set(tid, { btView: bdView, map: Float32Array.from(gmap), uvc: Float32Array.from(guvc) });
                }
              }
            }
            if (shows) {
              if (bstack.length === 0) {
                const prevAdMask = B.adCurMask;
                adAdvanceCurMask(start, end, ggb, B.adFrameSerial, newCapture);
                if (B.adCurMask !== prevAdMask) uboDirty = true;
              }
              const mergedLiquid = kind === 6 && arr[start * INST + 23] > 0;
              if (kind === 6 && !mergedLiquid) {
                let rs = start;
                while (rs < end) {
                  const gk = liquidKindFor(rs * INST);
                  let re = rs + 1;
                  while (re < end && liquidKindFor(re * INST) === gk) re++;
                  let gShort = (WGPU_SHORT_CLIP_MASK & (1 << gk)) !== 0;
                  if (gShort) {
                    for (let gi = rs; gi < re; gi++) {
                      if (!isShortClipInst(arr, gi * INST, gk, sc)) { gShort = false; break; }
                    }
                  }
                  const res = drawGlass(gk, gShort, rs, re - rs, re, B.gthrough > 0.5);
                  if (res !== 1) { endPass(); return res; }
                  rs = re;
                }
              } else {
                const drawCount = mergedLiquid ? 1 : end - start;
                let gShort = (WGPU_SHORT_CLIP_MASK & (1 << kind)) !== 0;
                if (gShort) {
                  for (let gi = start; gi < start + drawCount; gi++) {
                    if (!isShortClipInst(arr, gi * INST, kind, sc)) { gShort = false; break; }
                  }
                }
                const res = drawGlass(kind, gShort, start, drawCount, end, (kind === 6 || (kind === 5 && arr[start * INST + 22] < -0.5)) && B.gthrough > 0.5);
                if (res !== 1) { endPass(); return res; }
              }
            }
            start = end;
            continue;
          }

          const fastRectPipe = (tid === 0 && kind === 0 && B.fastRectOn)
            ? getFastPipeline('rect', curFormat, syncCompile)
            : null;
          const fastGlyphPipe = (tid === 0 && kind === 1)
            ? getFastPipeline('glyph', curFormat, syncCompile)
            : null;
          const fastRectReady = !!(fastRectPipe || (tid === 0 && B.fastRectOn && st.fastPipes.has('rect:' + curFormat)));
          const fastGlyphReady = !!(fastGlyphPipe || (tid === 0 && st.fastPipes.has('glyph:' + curFormat)));
          const allowMulti = hasPipelineReady(-1, curFormat, 'premul', false, false);
          let run = null;
          if (canReuseRegionRuns && bstack.length === 0 && curFormat === origFormat &&
              ((B.fastRectOn && st.fastPipes.has('rect:' + curFormat)) === scanRunsMeta.fastRectReady) &&
              (st.fastPipes.has('glyph:' + curFormat) === scanRunsMeta.fastGlyphReady) &&
              (allowMulti === scanRunsMeta.allowMulti)) {
            while (regionRunIdx < scanRuns.length && scanRuns[regionRunIdx].start < start) regionRunIdx++;
            if (regionRunIdx < scanRuns.length && scanRuns[regionRunIdx].start === start) {
              run = scanRuns[regionRunIdx++];
            }
          }
          if (!run) {
            run = scanBatchRun(arr, start, n, sc, donorOf, fastRectReady, fastGlyphReady, allowMulti, minFlat);
          }
          if (run.wantMulti && !allowMulti && B.firstFrameSubmitted) {
            ensurePipelineAsync(-1, curFormat, 'premul', false, false, false);
          }
          const next = run.end;
          let drawStart = start;
          let drawEnd = run.end;
          if (run.fastTag === 'rect') {
            while (drawStart < drawEnd && arr[drawStart * INST + 11] === 0) drawStart++;
            if (drawStart === drawEnd) {
              start = next;
              continue;
            }
            while (arr[(drawEnd - 1) * INST + 11] === 0) drawEnd--;
          }
          const runDonor = donorOf ? donorOf[start] : 0;

          if (cutPt && bstack.length === 0 && !h && kind !== 17 &&
              (tid === 0 || (tid > STREAM_TEX && tid <= LAYER_TEX) || !!(texSourceOf(tid)?.wgpuView))) {
            const cbox = cutBox || (cutBox = frameBoxes(frameIndex(n)));
            let hitCut = false;
            for (let ci = drawStart; ci < drawEnd; ci++) {
              if (boxHits(cbox, ci, cutPt)) { hitCut = true; break; }
            }
            if (!hitCut) {
              start = next;
              continue;
            }
          }

          let swappedDonor = false;
          let prevBdD = null, prevMapD = null, prevUvcD = null;
          if (runDonor < 0) {
            const d = donors.get(runDonor);
            if (d) {
              prevBdD = bdView;
              prevMapD = Float32Array.from(gmap);
              prevUvcD = Float32Array.from(guvc);
              bdView = d.btView;
              gmap.set(d.map);
              guvc.set(d.uvc);
              uboDirty = true;
              swappedDonor = true;
            }
          }
          const unswapDonor = () => {
            if (!swappedDonor) return;
            bdView = prevBdD; gmap.set(prevMapD); guvc.set(prevUvcD);
            uboDirty = true;
          };

          const blendMode = h ? 'destout' : 'premul';
          let pipe = null;
          if (run.fastTag === 'rect') {
            pipe = fastRectPipe;
          } else if (run.fastTag === 'glyph') {
            pipe = fastGlyphPipe;
          } else {
            let pipeKind = run.pipeKind;
            if (tid === 0 && !run.multi && !run.runCore && !h && allowMulti &&
                isBasicMultiKind(arr, start * INST, pipeKind) &&
                !hasPipelineReady(pipeKind, curFormat, blendMode, false, false)) {
              if (B.firstFrameSubmitted) ensurePipelineAsync(pipeKind, curFormat, blendMode, false, false, false);
              pipeKind = -1;
            }
            let useShort = !h && run.allShort;
            if (pipeKind === -1 && useShort && !hasPipelineReady(-1, curFormat, blendMode, true, false)) {
              if (B.firstFrameSubmitted) ensurePipelineAsync(-1, curFormat, blendMode, false, true, false);
              useShort = false;
            }
            pipe = getPipelineFor(pipeKind, curFormat, blendMode, syncCompile, useShort, run.runCore);
          }
          if (!pipe) { unswapDonor(); endPass(); return 0; }

          let view = st.standView;
          let mips = 1;
          let skip = false;
          let runSrc = null;
          if (!h && tid > 0) {
            const src = texSourceOf(tid);
            runSrc = src;
            const resolved = resolveSampledTex(src, (tid <= STREAM_TEX && src && src.mips) ? src.mips : 1, mipEncodedSet);
            if (!resolved) {
              if (tid > STREAM_TEX) {
                if (tid > LAYER_TEX) B.drewMissing = true;
                skip = true;
              } else {
                B.drewMissing = true;
              }
            } else {
              view = resolved.view;
              mips = resolved.mips;
            }
          }
          if (!skip) {
            const gf = h ? surfaceP3 : gamutFlagsFor(tid, runSrc);
            const useBanded = B.stripsOn && tid === 0 && !h && run.bandableCount > 0;
            const drawOk = useBanded
              ? drawBandedWgpu(pipe, view, mips, drawStart, drawEnd)
              : drawInstRange(pipe, view, mips, drawStart, drawEnd - drawStart, null, gf);
            if (drawOk < 0) { unswapDonor(); endPass(); return -1; }
          }
          unswapDonor();
          start = next;
        }
        if (curTargetView !== origTargetView) endPass();
        return 1;
      };

      if (!partsTopLeft) {
        if (isGpuDrivenEnabled() && !hasGlass && !hasBlurLayer && !hasLens && !hasVeil && !syncCompile) {
          curTargetTex = origTargetTex;
          curTargetView = origTargetView;
          curFormat = origFormat;
          curScissor = [0, 0, tw, th];
          B.cutOn = false;
          bdView = null;
          gmap.fill(0); guvc.fill(0); ggb.fill(0); B.gn = 0; B.gthrough = 0;
          B.adCurMask = 0;
          adFillUniforms();
          uboDirty = true;

          const effClear = computeEffectiveClear(arr, n, tw, th, sc, r, g, b, clearAlpha);
          let start = effClear.start;
          const firstClearSkipped = start;

          const fastRectPipe = B.fastRectOn ? getFastPipeline('rect', curFormat, false) : null;
          const fastGlyphPipe = getFastPipeline('glyph', curFormat, false);
          const fastRectReady = !!fastRectPipe;
          const fastGlyphReady = !!fastGlyphPipe;
          const allowMulti = hasPipelineReady(-1, curFormat, 'premul', false, false);
          const canReuseRuns = !!(scanRuns && scanRunsMeta &&
            scanRunsMeta.format === curFormat && scanRunsMeta.sc === sc &&
            scanRunsMeta.fastRectReady === fastRectReady &&
            scanRunsMeta.fastGlyphReady === fastGlyphReady &&
            scanRunsMeta.allowMulti === allowMulti &&
            scanRunsMeta.minFlat === minFlat);
          let scanRunIdx = 0;

          const ops = [];
          const cullJobs = [];
          const usedTids = [];
          let seenTids = null;
          let cullIdxCursor = 0;
          let cullWgCursor = 0;
          let canBundle = true;
          let hasPendingUpgrade = false;
          const vpW = tw / sc;
          const vpH = th / sc;

          let flatPipeSolid = null;
          let flatCheckedSolid = false;
          const checkRunActualBand = (rStart, rEnd) => {
            for (let ri = rStart; ri < rEnd; ri++) {
              const ra = ri * INST;
              const rk = Math.round(arr[ra + 5]);
              if (rk !== 2 && !(rk === 0 && isBandableKind0(arr, ra, sc, minFlat))) continue;
              const isSolidFill = rk === 0 && arr[ra + 11] > 0 && arr[ra + 6] <= 0;
              if (isSolidFill) {
                if (!flatCheckedSolid) {
                  flatCheckedSolid = true;
                  flatPipeSolid = getFastPipeline('flat', curFormat, false);
                }
                if (mbBands(ri, n, sc, 0, 0, tw, th, bandOut, minFlat) >= 0) {
                  if (flatPipeSolid) return true;
                  hasPendingUpgrade = true;
                }
              } else if (mbBands(ri, n, sc, 0, 0, tw, th, bandOut, minFlat) >= 0) {
                return true;
              }
            }
            return false;
          };

          while (start < n) {
            const tid = instTid(arr, start * INST) | 0;
            const kind = Math.round(arr[start * INST + 5]);
            if (kind === 12) { start++; continue; }
            const h = kind === 9;
            if (tid === 0 && kind === 0 && B.fastRectOn && !fastRectReady) hasPendingUpgrade = true;
            if (tid === 0 && kind === 1 && !fastGlyphReady) hasPendingUpgrade = true;
            let run = null;
            if (canReuseRuns) {
              while (scanRunIdx < scanRuns.length && scanRuns[scanRunIdx].start < start) scanRunIdx++;
              if (scanRunIdx < scanRuns.length && scanRuns[scanRunIdx].start === start) {
                run = scanRuns[scanRunIdx++];
              }
            }
            if (!run) {
              run = scanBatchRun(arr, start, n, sc, null, fastRectReady, fastGlyphReady, allowMulti, minFlat);
            }
            if (run.wantMulti && !allowMulti) {
              hasPendingUpgrade = true;
              if (B.firstFrameSubmitted) ensurePipelineAsync(-1, curFormat, 'premul', false, false, false);
            }
            if (run.multi && ((B.fastRectOn && !fastRectReady) || !fastGlyphReady)) {
              hasPendingUpgrade = true;
            }
            const next = run.end;
            let drawStart = start;
            let drawEnd = run.end;
            if (run.fastTag === 'rect') {
              while (drawStart < drawEnd && arr[drawStart * INST + 11] === 0) drawStart++;
              if (drawStart === drawEnd) {
                start = next;
                continue;
              }
              while (arr[(drawEnd - 1) * INST + 11] === 0) drawEnd--;
            }
            const blendMode = h ? 'destout' : 'premul';
            let pipe = null;
            let resolvedPipeKind = run.pipeKind;
            let resolvedUseShort = false;
            if (run.fastTag === 'rect') {
              pipe = fastRectPipe;
            } else if (run.fastTag === 'glyph') {
              pipe = fastGlyphPipe;
            } else {
              let pipeKind = run.pipeKind;
              if (tid === 0 && !run.multi && !run.runCore && !h && allowMulti &&
                  isBasicMultiKind(arr, start * INST, pipeKind) &&
                  !hasPipelineReady(pipeKind, curFormat, blendMode, false, false)) {
                hasPendingUpgrade = true;
                if (B.firstFrameSubmitted) ensurePipelineAsync(pipeKind, curFormat, blendMode, false, false, false);
                pipeKind = -1;
              }
              let useShort = !h && run.allShort;
              if (pipeKind === -1 && useShort && !hasPipelineReady(-1, curFormat, blendMode, true, false)) {
                hasPendingUpgrade = true;
                if (B.firstFrameSubmitted) ensurePipelineAsync(-1, curFormat, blendMode, false, true, false);
                useShort = false;
              } else if (useShort && !hasPipelineReady(pipeKind, curFormat, blendMode, true, run.runCore)) {
                hasPendingUpgrade = true;
              }
              resolvedPipeKind = pipeKind;
              resolvedUseShort = useShort;
              pipe = getPipelineFor(pipeKind, curFormat, blendMode, false, useShort, run.runCore);
            }
            if (!pipe) { return 0; }

            let view = st.standView;
            let mips = 1;
            let skip = false;
            let opSrc = null;
            if (!h && tid > 0) {
              const src = texSourceOf(tid);
              opSrc = src;
              const resolved = resolveSampledTex(src, (tid <= STREAM_TEX && src && src.mips) ? src.mips : 1, mipEncodedSet);
              if (!seenTids) seenTids = new Set();
              if (!seenTids.has(tid)) {
                seenTids.add(tid);
                const srcTexP3 = (tid <= LAYER_TEX)
                  ? ((src && src.gamutP3) ? 1 : 0)
                  : ((src && src.gamutP3 !== undefined) ? (src.gamutP3 ? 1 : 0) : surfaceP3);
                usedTids.push({ tid, view: resolved ? resolved.view : null, mips: resolved ? resolved.mips : 0, gamutP3: srcTexP3 });
              }
              if (!resolved) {
                if (tid > STREAM_TEX) {
                  if (tid > LAYER_TEX) B.drewMissing = true;
                  skip = true;
                } else {
                  B.drewMissing = true;
                }
              } else {
                view = resolved.view;
                mips = resolved.mips;
              }
            }
            if (!skip) {
              const opGamutFlags = h ? surfaceP3 : gamutFlagsFor(tid, opSrc);
              const count = drawEnd - drawStart;
              const canCullBatch = count >= WGPU_CULL_BATCH_MIN && !h && !run.runCore &&
                (run.fastTag === 'rect' || run.fastTag === 'glyph' || isBasicPipeKind(resolvedPipeKind));
              let handled = false;
              if (canCullBatch) {
                const csReady = isCullComputeReady(false);
                const cullPipe = run.fastTag
                  ? getCullFastPipeline(run.fastTag, curFormat)
                  : getCullBasicPipeline(resolvedPipeKind, curFormat, blendMode, resolvedUseShort);
                if (csReady && cullPipe) {
                  let s0 = drawStart;
                  let ok = true;
                  while (s0 < drawEnd) {
                    const scnt = Math.min(WGPU_CULL_SLICE_MAX, drawEnd - s0);
                    const wgCount = (scnt + WGPU_CULL_WG_SIZE - 1) >>> 8;
                    const capRes = ensureCullCapacities(cullIdxCursor + scnt, cullWgCursor + wgCount, state.cullCursor + 1);
                    if (capRes === 0) {
                      ok = false;
                      break;
                    }
                    if (capRes === 2) state.grew = true;
                    const slot = state.cullCursor++;
                    const wgBase = cullWgCursor;
                    const cullBase = cullIdxCursor;
                    cullWgCursor += wgCount;
                    cullIdxCursor += scnt;
                    const off = slot * st.cullUboFloats;
                    const u32 = st.cullUboU32;
                    const f32 = st.cullUboCpu;
                    u32[off + 0] = s0 >>> 0;
                    u32[off + 1] = scnt >>> 0;
                    u32[off + 2] = wgCount >>> 0;
                    u32[off + 3] = cullBase >>> 0;
                    u32[off + 4] = slot >>> 0;
                    u32[off + 5] = wgBase >>> 0;
                    f32[off + 6] = vpW;
                    f32[off + 7] = vpH;
                    f32[off + 8] = sc;
                    f32[off + 9] = 0;
                    f32[off + 10] = 0;
                    f32[off + 11] = vpW;
                    f32[off + 12] = vpH;
                    u32[off + 13] = 0;
                    u32[off + 14] = 0;
                    u32[off + 15] = 0;
                    cullJobs.push({ uboSlot: slot, wgCount });
                    ops.push({ pipe: cullPipe, imgView: view, mips, start: 0, count: 0, indirectOff: slot * 16, cullBase, gamutFlags: opGamutFlags, bandable: false, uboSlot: -1 });
                    s0 += scnt;
                  }
                  if (!ok && s0 < drawEnd) {
                    const isBandable = B.stripsOn && tid === 0 && !h && run.bandableCount > 0 && checkRunActualBand(s0, drawEnd);
                    if (isBandable) canBundle = false;
                    ops.push({ pipe, imgView: view, mips, start: s0, count: drawEnd - s0, indirectOff: -1, cullBase: 0, gamutFlags: opGamutFlags, bandable: isBandable, uboSlot: -1 });
                  }
                  handled = true;
                } else {
                  const cullKey = run.fastTag
                    ? `fast:${run.fastTag}:${curFormat}`
                    : `basic:${resolvedPipeKind}:${curFormat}:${blendMode}:${resolvedUseShort ? 1 : 0}`;
                  if (!st.cullCsFailed && !st.cullRenderFailed.has(cullKey)) {
                    hasPendingUpgrade = true;
                  }
                }
              }
              if (!handled) {
                const isBandable = B.stripsOn && tid === 0 && !h && run.bandableCount > 0 && checkRunActualBand(drawStart, drawEnd);
                if (isBandable) canBundle = false;
                ops.push({ pipe, imgView: view, mips, start: drawStart, count, indirectOff: -1, cullBase: 0, gamutFlags: opGamutFlags, bandable: isBandable, uboSlot: -1 });
              }
            }
            start = next;
          }

          if (state.grew) {
            if (ww) ww.solidBundle = null;
            return 1;
          }

          if (cullJobs.length > 0) {
            const cullBg = ensureCullBg();
            const cp = enc.beginComputePass();
            cp.setPipeline(st.cullCsPipes.count);
            for (let ji = 0; ji < cullJobs.length; ji++) {
              const job = cullJobs[ji];
              cp.setBindGroup(0, cullBg, [job.uboSlot * st.cullUboStride]);
              cp.dispatchWorkgroups(job.wgCount, 1, 1);
            }
            cp.setPipeline(st.cullCsPipes.scan);
            for (let ji = 0; ji < cullJobs.length; ji++) {
              const job = cullJobs[ji];
              cp.setBindGroup(0, cullBg, [job.uboSlot * st.cullUboStride]);
              cp.dispatchWorkgroups(1, 1, 1);
            }
            cp.setPipeline(st.cullCsPipes.scatter);
            for (let ji = 0; ji < cullJobs.length; ji++) {
              const job = cullJobs[ji];
              cp.setBindGroup(0, cullBg, [job.uboSlot * st.cullUboStride]);
              cp.dispatchWorkgroups(job.wgCount, 1, 1);
            }
            cp.end();
          }

          if (ops.length === 0) {
            if (ww) ww.solidBundle = null;
            beginPass('clear', { r: effClear.clearR, g: effClear.clearG, b: effClear.clearB, a: clearAlpha });
            endPass();
            return 1;
          }

          const tryBundle = canBundle && ww && ww.firstValidated && !doShift &&
            typeof device.createRenderBundleEncoder === 'function';
          if (tryBundle) {
            let prevMips = -1;
            let prevCullBase = -1;
            let prevGamutFlags = -1;
            let curUboSlot = -1;
            for (let oi = 0; oi < ops.length; oi++) {
              const op = ops[oi];
              if (curUboSlot < 0 || op.mips !== prevMips || op.cullBase !== prevCullBase || op.gamutFlags !== prevGamutFlags) {
                curUboSlot = writeUbo(vpW, vpH, sc, op.mips, 0, 0, op.cullBase, op.gamutFlags);
                if (curUboSlot < 0) { ww.solidBundle = null; return -1; }
                prevMips = op.mips;
                prevCullBase = op.cullBase;
                prevGamutFlags = op.gamutFlags;
              }
              op.uboSlot = curUboSlot;
            }
            if (state.grew) {
              ww.solidBundle = null;
              return 1;
            }
            const curCullIdxBuf = st.cullIdxBuf || st.cullDummyIdxBuf;
            const optBg = getOptBg();
            const sb = ww.solidBundle;
            let hit = !!(sb &&
              sb.fmt === origFormat && sb.gen === st.gen && sb.gamutP3 === surfaceP3 &&
              sb.instBuf === st.instBuf && sb.uboBuf === st.uboBuf &&
              sb.atlasView === st.atlasView &&
              sb.cullIdxBuf === curCullIdxBuf &&
              sb.indirectBuf === st.indirectBuf &&
              sb.optBg === optBg &&
              sb.W === tw && sb.Hh === th && sb.sc === sc &&
              sb.ops.length === ops.length);
            if (hit) {
              for (let oi = 0; oi < ops.length; oi++) {
                const a = sb.ops[oi], bOp = ops[oi];
                if (a.pipe !== bOp.pipe || a.imgView !== bOp.imgView || a.mips !== bOp.mips ||
                    a.start !== bOp.start || a.count !== bOp.count ||
                    a.indirectOff !== bOp.indirectOff || a.uboSlot !== bOp.uboSlot ||
                    a.cullBase !== bOp.cullBase || a.gamutFlags !== bOp.gamutFlags) {
                  hit = false;
                  break;
                }
              }
            }
            const fullyUpgraded = !!(B.firstFrameSubmitted && !B.drewMissing && !B.missing && !hasPendingUpgrade && B.gadN === 0);
            const uboCount = state.uboCursor;
            const cullCount = state.cullCursor;
            const snapshotBundleMeta = (bundleObj) => {
              const uboLen = uboCount * st.uboFloats;
              const uboSnapshot = uboLen > 0 ? new Uint32Array(st.uboCpu.buffer, st.uboCpu.byteOffset, uboLen).slice() : null;
              const cullLen = cullCount * st.cullUboFloats;
              const cullUboSnapshot = (cullLen > 0 && st.cullUboU32) ? st.cullUboU32.slice(0, cullLen) : null;
              return {
                bundle: bundleObj,
                fmt: origFormat,
                gen: st.gen,
                gamutP3: surfaceP3,
                instBuf: st.instBuf,
                uboBuf: st.uboBuf,
                atlasView: st.atlasView,
                cullIdxBuf: curCullIdxBuf,
                indirectBuf: st.indirectBuf,
                cullUboBuf: cullJobs.length > 0 ? st.cullUboBuf : null,
                wgCountsBuf: cullJobs.length > 0 ? st.wgCountsBuf : null,
                wgOffsetsBuf: cullJobs.length > 0 ? st.wgOffsetsBuf : null,
                optBg,
                W: tw,
                Hh: th,
                sc,
                n,
                cssW: B.cssW,
                cssH: B.cssH,
                r,
                g,
                b,
                clearR: effClear.clearR,
                clearG: effClear.clearG,
                clearB: effClear.clearB,
                usedOpaqueFillClear: effClear.usedOpaqueFillClear,
                glassLightAngle: B.glassLightAngle,
                firstClearSkipped,
                stripsOn: B.stripsOn,
                minFlat,
                fastRectOn: B.fastRectOn,
                fastRectReady,
                fastGlyphReady,
                flatReady: st.fastPipes.has('flat:' + curFormat),
                allowMulti,
                cullCsReady: st.cullCsReady,
                fullyUpgraded,
                cullJobs,
                cullCount,
                cullUboSnapshot,
                uboCount,
                uboSnapshot,
                usedTids,
                ops,
              };
            };
            if (!hit) {
              const rbe = device.createRenderBundleEncoder({ colorFormats: [origFormat] });
              const fbg = ensureFrameBg();
              let rPipe = null;
              let rImgView = null;
              let rUboSlot = -1;
              let rOptSet = false;
              for (let oi = 0; oi < ops.length; oi++) {
                const op = ops[oi];
                if (op.pipe !== rPipe) { rbe.setPipeline(op.pipe); rPipe = op.pipe; }
                if (op.uboSlot !== rUboSlot) { rbe.setBindGroup(0, fbg, [op.uboSlot * st.uboStride]); rUboSlot = op.uboSlot; }
                const iv = op.imgView || st.standView;
                if (iv !== rImgView) { rbe.setBindGroup(1, getImgBg(iv)); rImgView = iv; }
                if (!rOptSet) { rbe.setBindGroup(2, optBg); rOptSet = true; }
                if (op.indirectOff >= 0) {
                  rbe.drawIndirect(st.indirectBuf, op.indirectOff);
                } else {
                  rbe.draw(6, op.count, 0, op.start);
                }
              }
              const bundle = rbe.finish();
              ww.solidBundle = snapshotBundleMeta(bundle);
            } else {
              ww.solidBundle = snapshotBundleMeta(sb.bundle);
            }
            beginPass('clear', { r: effClear.clearR, g: effClear.clearG, b: effClear.clearB, a: clearAlpha });
            activePass.executeBundles([ww.solidBundle.bundle]);
            endPass();
            return 1;
          }

          if (ww) ww.solidBundle = null;
          const optBg = getOptBg();
          beginPass('clear', { r: effClear.clearR, g: effClear.clearG, b: effClear.clearB, a: clearAlpha });
          for (let oi = 0; oi < ops.length; oi++) {
            const op = ops[oi];
            if (op.indirectOff >= 0) {
              if (prepareDraw(op.pipe, op.imgView, op.mips, optBg, op.cullBase, op.gamutFlags) < 0) { endPass(); return -1; }
              activePass.drawIndirect(st.indirectBuf, op.indirectOff);
            } else if (op.bandable) {
              if (drawBandedWgpu(op.pipe, op.imgView, op.mips, op.start, op.start + op.count) < 0) { endPass(); return -1; }
            } else {
              if (drawInstRange(op.pipe, op.imgView, op.mips, op.start, op.count, optBg, op.gamutFlags) < 0) { endPass(); return -1; }
            }
          }
          endPass();
          return 1;
        }
        if (ww) ww.solidBundle = null;
        const res = renderRegion(null, false);
        endPass();
        return res;
      }
      if (ww) ww.solidBundle = null;
      if (partsTopLeft.length > 0) {
        for (const p of partsTopLeft) {
          const res = renderRegion(p, true);
          if (res !== 1) { endPass(); return res; }
        }
      }
      endPass();
      return 1;
    }

    function wgpuFallbackAndMaybeReplay(reason, buf, n, r, g, b) {
      const ok = inWin(0, () => fallbackToWebGL2(reason, true));
      if (ok && B.rendering && !B.cb && B.activeBackendKind === 'webgl2') {
        return webglBackend.present(buf, n, r, g, b);
      }
      return 'fallback';
    }

    function prescanFrame(arr, n, origFormat, clearAlpha = 1, clearSurface = false) {
      let unsupKind = -1;
      const clearBg = !!(clearSurface && clearAlpha < 0.999);
      const minFlat = wgpuMinFlat();
      const fastRectSurf = B.fastRectOn ? getFastPipeline('rect', origFormat, false) : null;
      const fastGlyphSurf = getFastPipeline('glyph', origFormat, false);
      const fastRectRgba8 = (B.fastRectOn && origFormat !== 'rgba8unorm') ? st.fastPipes.get('rect:rgba8unorm') || null : fastRectSurf;
      const fastGlyphRgba8 = origFormat !== 'rgba8unorm' ? st.fastPipes.get('glyph:rgba8unorm') || null : fastGlyphSurf;
      const allowMultiSurf = hasPipelineReady(-1, origFormat, 'premul', false, false);
      let ready = !!(fastRectSurf || getPipelineFor(0, origFormat, 'premul', false, false, false));
      let blurPops = 0;
      let glassCaptures = 0;
      let glassFills = 0;
      let lensCount = 0;
      let runCount = 0;
      let bandable = 0;
      let adaptiveNonGlass = 0;
      let hasGlass = false;
      let hasBlurLayer = false;
      let hasVeil = false;
      let seenHole = false;
      const runs = [];
      let collectRuns = true;
      let blurDepth = 0;
      let prevGlassTid = 0;
      let prevRunKind = -1;
      let prevRunTid = 0;
      let prevRunSub = 0;
      let checkedSurf = fastRectSurf ? 0 : 1;
      let checkedSurfShort = 0;
      let checkedSurfCore = 0;
      let checkedSurfCoreShort = 0;
      let checkedRgba8 = 0;
      let checkedRgba8Short = 0;
      let checkedRgba8Core = 0;
      let checkedRgba8CoreShort = 0;
      const checkedDestOut = [0, 0, 0, 0, 0, 0, 0, 0];
      const checkPipe = (k, isRgba8, blendMode, sc, useCore = false) => {
        if (!isBasicPipeKind(k)) useCore = true;
        const bit = 1 << (k === -1 ? 30 : k);
        const fmt = isRgba8 ? 'rgba8unorm' : origFormat;
        if (blendMode === 'destout') {
          const bucket = (isRgba8 ? 4 : 0) | (useCore ? 2 : 0) | (sc ? 1 : 0);
          if ((checkedDestOut[bucket] & bit) !== 0) return;
          checkedDestOut[bucket] |= bit;
          if (sc) {
            if (hasPipelineReady(k, fmt, blendMode, true, useCore)) return;
            if (B.firstFrameSubmitted) ensurePipelineAsync(k, fmt, blendMode, false, true, useCore);
            checkPipe(k, isRgba8, blendMode, false, useCore);
            return;
          }
          if (!getPipelineFor(k, fmt, blendMode, false, false, useCore)) ready = false;
          return;
        }
        if (sc) {
          if (isRgba8) {
            if (useCore) { if ((checkedRgba8CoreShort & bit) !== 0) return; checkedRgba8CoreShort |= bit; }
            else { if ((checkedRgba8Short & bit) !== 0) return; checkedRgba8Short |= bit; }
          } else {
            if (useCore) { if ((checkedSurfCoreShort & bit) !== 0) return; checkedSurfCoreShort |= bit; }
            else { if ((checkedSurfShort & bit) !== 0) return; checkedSurfShort |= bit; }
          }
          if (hasPipelineReady(k, fmt, blendMode, true, useCore)) return;
          if (B.firstFrameSubmitted) ensurePipelineAsync(k, fmt, blendMode, false, true, useCore);
          // Non-blocking SHORT_CLIP fallback: only defer if the base pipeline is also not ready.
          checkPipe(k, isRgba8, blendMode, false, useCore);
          return;
        }
        if (isRgba8) {
          if (useCore) { if ((checkedRgba8Core & bit) !== 0) return; checkedRgba8Core |= bit; }
          else { if ((checkedRgba8 & bit) !== 0) return; checkedRgba8 |= bit; }
        } else {
          if (useCore) { if ((checkedSurfCore & bit) !== 0) return; checkedSurfCore |= bit; }
          else { if ((checkedSurf & bit) !== 0) return; checkedSurf |= bit; }
        }
        if (!getPipelineFor(k, fmt, blendMode, false, false, useCore)) ready = false;
      };
      // A frame does not wait for a glass pipeline: a plain fill takes the shape's place (glassStandIn).
      const checkGlass = (k, isRgba8, sc, isProg = false) => {
        const maybeThrough = (isProg || k !== 5) && (seenHole || clearBg);
        if (pictureKept()) {
          checkPipe(k, isRgba8, 'premul', sc, true);
          if (maybeThrough) checkPipe(k, isRgba8, 'destout', sc, true);
        } else {
          const fmt = isRgba8 ? 'rgba8unorm' : origFormat;
          glassPipeline(k, fmt, false, sc, 'premul');
          if (maybeThrough) glassPipeline(k, fmt, false, sc, 'destout');
          // (counted even where its short clip form is there: a run it shares with a shape of another clip has the one)
          if (!hasPipelineReady(k, fmt, 'premul', false, true) ||
              (maybeThrough && !hasPipelineReady(k, fmt, 'destout', false, true))) {
            glassFills++;
            checkPipe(0, isRgba8, 'premul', false);
          }
        }
      };

      for (let i = 0; i < n; ) {
        const b = i * INST;
        const kind = Math.round(arr[b + 5]);
        if (kind === 12) { i++; continue; }
        if (kind < 0 || kind > 21 || !WGPU_ALL_INST_KIND_SET.has(kind)) {
          unsupKind = kind;
          break;
        }
        const tid = instTid(arr, b) | 0;
        if (tid < 0) {
          hasGlass = true;
          if (tid !== prevGlassTid) {
            glassCaptures++;
            prevGlassTid = tid;
          }
        } else if (resetsGlassBinding(kind)) {
          prevGlassTid = 0;
        }
        const isRgba8 = blurDepth > 0;
        if (kind === 14) {
          hasGlass = true;
          hasBlurLayer = true;
          prevRunKind = -1;
          const sigma = Math.abs(arr[b + 7]);
          const passthrough = (sigma <= 0 && arr[b + 6] > 0.5);
          if (blurDepth < BLUR_LAYERS && (passthrough || sigma > 0)) blurDepth++;
          i++;
          continue;
        }
        if (kind === 15) {
          hasGlass = true;
          hasBlurLayer = true;
          prevRunKind = -1;
          blurPops++;
          if (blurDepth > 0) blurDepth--;
          checkPipe(4, blurDepth > 0, 'premul', false);
          i++;
          continue;
        }
        if (kind === 8) {
          hasGlass = true;
          prevRunKind = -1;
          lensCount++;
          runCount++;
          checkPipe(8, isRgba8, 'premul', false);
          let childN = Math.round(arr[b + 12]);
          if (childN < 0) childN = 0;
          if (i + 1 + childN > n) childN = n - i - 1;
          let prevCk = -1, prevCtid = 0, prevCCore = false;
          for (let ci = i + 1; ci < i + 1 + childN; ci++) {
            const cb = ci * INST;
            const ck = Math.round(arr[cb + 5]);
            if (ck === 12) { prevCk = -1; prevCtid = 0; prevCCore = false; continue; }
            if (ck < 0 || ck > 21 || !WGPU_ALL_INST_KIND_SET.has(ck)) {
              unsupKind = ck;
              break;
            }
            const ctid = instTid(arr, cb) | 0;
            if (ck === 9) seenHole = true;
            if (ck === 5 || ck === 6 || ck === 8 || ck === 9 || ck === 14 || ck === 15 || ctid < 0) {
              prevCk = -1; prevCtid = 0; prevCCore = false;
              continue;
            }
            const cCore = needsFullCoreForInst(arr, cb, ck);
            if (ck !== prevCk || ctid !== prevCtid || cCore !== prevCCore) {
              runCount++; prevCk = ck; prevCtid = ctid; prevCCore = cCore;
            }
            if ((ck === 7 || ck === 2) && arr[cb + 23] < 0 && arr[cb + 6] !== 0) hasVeil = true;
            checkPipe(ck, true, 'premul', isShortClipInst(arr, cb, ck, B.dpr), cCore);
          }
          if (unsupKind >= 0) break;
          i += 1 + childN;
          continue;
        }
        if (kind === 5 || kind === 6) hasGlass = true;
        if (kind === 9) seenHole = true;
        if (tid < 0) {
          if ((kind === 7 || kind === 2) && arr[b + 23] < 0 && arr[b + 6] !== 0) hasVeil = true;
          if (kind === 6 && arr[b + 23] <= 0) {
            const gk = liquidKindFor(b);
            if (gk !== prevRunKind || tid !== prevRunTid) { runCount++; prevRunKind = gk; prevRunTid = tid; prevRunSub = 0; }
            checkGlass(gk, isRgba8, isShortClipInst(arr, b, gk, B.dpr));
          } else {
            if (kind !== prevRunKind || tid !== prevRunTid) { runCount++; prevRunKind = kind; prevRunTid = tid; prevRunSub = 0; }
            if (kind === 5 || kind === 6) checkGlass(kind, isRgba8, isShortClipInst(arr, b, kind, B.dpr), kind === 5 && arr[b + 22] < -0.5);
            else checkPipe(kind, isRgba8, kind === 9 ? 'destout' : 'premul', kind !== 9 && isShortClipInst(arr, b, kind, B.dpr), true);
          }
          i++;
          continue;
        }
        prevRunKind = -1;
        prevRunTid = 0;
        prevRunSub = 0;
        const fastRectReady = !!(isRgba8 ? fastRectRgba8 : fastRectSurf);
        const fastGlyphReady = !!(isRgba8 ? fastGlyphRgba8 : fastGlyphSurf);
        const curFmt = isRgba8 ? 'rgba8unorm' : origFormat;
        const allowMulti = isRgba8 ? hasPipelineReady(-1, curFmt, 'premul', false, false) : allowMultiSurf;
        const run = scanBatchRun(arr, i, n, B.dpr, null, fastRectReady, fastGlyphReady, allowMulti, minFlat);
        if (run.wantMulti && !allowMulti && B.firstFrameSubmitted) {
          ensurePipelineAsync(-1, curFmt, 'premul', false, false, false);
        }
        runCount++;
        bandable += run.bandableCount;
        if (!run.multi) {
          for (let j = i; j < run.end; j++) {
            const jb = j * INST;
            if (arr[jb + 23] < 0) {
              adaptiveNonGlass++;
              if ((kind === 7 || kind === 2) && arr[jb + 6] !== 0) hasVeil = true;
            }
          }
        }
        if (collectRuns) {
          if (hasGlass || hasBlurLayer || lensCount > 0 || hasVeil || isRgba8) collectRuns = false;
          else runs.push(run);
        }
        if (!run.fastTag) {
          const blendMode = run.pipeKind === 9 ? 'destout' : 'premul';
          let pipeKind = run.pipeKind;
          if (tid === 0 && !run.multi && !run.runCore && pipeKind !== 9 && allowMulti &&
              isBasicMultiKind(arr, i * INST, pipeKind) &&
              !hasPipelineReady(pipeKind, curFmt, blendMode, false, false)) {
            if (B.firstFrameSubmitted) ensurePipelineAsync(pipeKind, curFmt, blendMode, false, false, false);
            pipeKind = -1;
          }
          let useShort = pipeKind !== 9 && run.allShort;
          if (pipeKind === -1 && useShort && !hasPipelineReady(-1, curFmt, blendMode, true, false)) {
            if (B.firstFrameSubmitted) ensurePipelineAsync(-1, curFmt, blendMode, false, true, false);
            useShort = false;
          }
          checkPipe(pipeKind, isRgba8, blendMode, useShort, run.runCore);
        }
        i = run.end;
      }
      const pureSolidRuns = (collectRuns && !hasGlass && !hasBlurLayer && lensCount === 0 && !hasVeil && unsupKind < 0);
      return {
        unsupKind, ready, blurPops, glassCaptures, glassFills, lensCount, runCount, bandable, adaptiveNonGlass,
        hasGlass, hasBlurLayer, hasLens: lensCount > 0, hasVeil,
        runs: pureSolidRuns ? runs : null,
        runsMeta: pureSolidRuns ? {
          format: origFormat,
          sc: B.dpr,
          fastRectReady: !!fastRectSurf,
          fastGlyphReady: !!fastGlyphSurf,
          allowMulti: allowMultiSurf,
          minFlat,
        } : null,
      };
    }

    function syncUboBuffer(srcU32, uboLen, curWin) {
      let sameUbo = st.uboShadowValid && st.uboShadowWin === curWin && st.uboShadowLen === uboLen &&
        st.uboShadowU32 && st.uboShadowU32.length >= uboLen;
      if (sameUbo) {
        const sh = st.uboShadowU32;
        for (let ui = 0; ui < uboLen; ui++) {
          if (srcU32[ui] !== sh[ui]) { sameUbo = false; break; }
        }
      }
      if (!sameUbo) {
        if (!st.uboShadowU32 || st.uboShadowU32.length < uboLen) {
          st.uboShadowU32 = new Uint32Array(Math.max(uboLen, st.uboCapSlots * st.uboFloats));
        }
        st.uboShadowU32.set(srcU32, 0);
        st.uboShadowLen = uboLen;
        st.uboShadowWin = curWin;
        st.uboShadowValid = true;
        queue.writeBuffer(st.uboBuf, 0, srcU32, 0, uboLen);
      }
    }

    function syncCullUboBuffer(srcU32, cullLen, curWin) {
      let sameCull = st.cullUboShadowValid && st.cullUboShadowWin === curWin && st.cullUboShadowLen === cullLen &&
        st.cullUboShadowU32 && st.cullUboShadowU32.length >= cullLen;
      if (sameCull) {
        const sh = st.cullUboShadowU32;
        for (let ci = 0; ci < cullLen; ci++) {
          if (srcU32[ci] !== sh[ci]) { sameCull = false; break; }
        }
      }
      if (!sameCull) {
        if (!st.cullUboShadowU32 || st.cullUboShadowU32.length < cullLen) {
          st.cullUboShadowU32 = new Uint32Array(Math.max(cullLen, st.cullUboCap * st.cullUboFloats));
        }
        st.cullUboShadowU32.set(srcU32, 0);
        st.cullUboShadowLen = cullLen;
        st.cullUboShadowWin = curWin;
        st.cullUboShadowValid = true;
        queue.writeBuffer(st.cullUboBuf, 0, srcU32, 0, cullLen);
      }
    }

    function tryZeroRescanSolidFastPath(buf, n, r, g, b, forceCv, W, Hh) {
      if (forceCv || !isGpuDrivenEnabled() || !(n > 0)) return null;
      const bufTag = getTypedArrayName(buf);
      const isF32 = bufTag === 'Float32Array' && (buf.byteOffset & 3) === 0;
      const isF64 = bufTag === 'Float64Array';
      if (!isF32 && !isF64) return null;
      const len = n * INST;
      const totalU32 = len + INST;
      if (buf.length < len) return null;
      const curWin = B.wgpuWin;
      const sb = curWin && curWin.solidBundle;
      const curGamutP3 = (B.surfaceGamutP3 && B.surfaceGamutP3()) ? 1 : 0;
      if (!sb || !sb.fullyUpgraded || sb.n !== n || sb.fmt !== surfFmt || sb.gen !== st.gen ||
          sb.gamutP3 !== curGamutP3 ||
          sb.W !== W || sb.Hh !== Hh || sb.sc !== B.dpr) return null;
      const curCullIdxBuf = st.cullIdxBuf || st.cullDummyIdxBuf;
      if (sb.instBuf !== st.instBuf || sb.uboBuf !== st.uboBuf || sb.atlasView !== st.atlasView ||
          sb.cullIdxBuf !== curCullIdxBuf || sb.indirectBuf !== st.indirectBuf) return null;
      const minFlat = wgpuMinFlat();
      if (sb.stripsOn !== B.stripsOn || sb.minFlat !== minFlat || sb.fastRectOn !== B.fastRectOn || sb.glassLightAngle !== B.glassLightAngle) return null;
      const curFastRectReady = !!(B.fastRectOn && st.fastPipes.has('rect:' + surfFmt));
      const curFastGlyphReady = st.fastPipes.has('glyph:' + surfFmt);
      const curFlatReady = st.fastPipes.has('flat:' + surfFmt);
      const curAllowMulti = hasPipelineReady(-1, surfFmt, 'premul', false, false);
      if (sb.fastRectReady !== curFastRectReady || sb.fastGlyphReady !== curFastGlyphReady ||
          sb.flatReady !== curFlatReady ||
          sb.allowMulti !== curAllowMulti || sb.cullCsReady !== st.cullCsReady) return null;
      if (sb.cullJobs.length > 0 && (!st.cullCsReady || !st.cullCsPipes ||
          sb.cullUboBuf !== st.cullUboBuf || sb.wgCountsBuf !== st.wgCountsBuf || sb.wgOffsetsBuf !== st.wgOffsetsBuf)) {
        return null;
      }
      const needValidate = !curWin.firstValidated || curWin.validatedW !== W || curWin.validatedH !== Hh;
      if (B.shiftHas || (B.dirtyTold && !B.dirtyWhole) || B.missing || B.rendering ||
          B.refFrameName !== null || views.size !== 0 || B.videoPending() || B.adSettling || B.gadN !== 0 ||
          (st.pendingMipmaps && st.pendingMipmaps.length > 0) || needValidate) {
        return null;
      }
      if (!st.instShadowValid || st.instShadowWin !== curWin || st.instShadowN !== n ||
          !B.lastKept || B.lastN !== n || B.f32.length < totalU32 ||
          !st.instShadowU32 || st.instShadowU32.length < totalU32 || !st.instShadowI32 || !st.instShadowF32 ||
          B.f32 !== st.instShadowF32Ref || B.f32Gen !== st.instShadowF32Gen) {
        return null;
      }
      if (sb.optBg !== getOptBgForWin(curWin, null)) return null;
      if (sb.usedTids.length > 0) {
        for (let ti = 0; ti < sb.usedTids.length; ti++) {
          const ut = sb.usedTids[ti];
          const src = texSourceOf(ut.tid);
          const res = resolveSampledTex(src, (ut.tid <= STREAM_TEX && src && src.mips) ? src.mips : 1, null);
          const curView = res ? res.view : null;
          const curMips = res ? res.mips : 0;
          const curTexP3 = (ut.tid <= LAYER_TEX)
            ? ((src && src.gamutP3) ? 1 : 0)
            : ((src && src.gamutP3 !== undefined) ? (src.gamutP3 ? 1 : 0) : curGamutP3);
          if (curView !== ut.view || curMips !== ut.mips || curTexP3 !== (ut.gamutP3 ? 1 : 0)) return null;
        }
      }

      let diff;
      let newArr;
      if (isF32) {
        const srcI32 = new Int32Array(buf.buffer, buf.byteOffset, len);
        diff = scanDiffRangeI32(srcI32, st.instShadowI32, len);
        newArr = buf;
      } else {
        st.instShadowF32Gen = -1;
        B.f32.set(buf.subarray(0, len), 0);
        const f32I32 = new Int32Array(B.f32.buffer, B.f32.byteOffset, len);
        diff = scanDiffRangeI32(f32I32, st.instShadowI32, len);
        newArr = B.f32;
      }

      const sentinelDirty = !Object.is(r, B.lastR) || !Object.is(g, B.lastG) || !Object.is(b, B.lastB) ||
        !Object.is(B.cssW, sb.cssW) || !Object.is(B.cssH, sb.cssH);
      const hasDirty = diff.first < len;
      const firstInst = hasDirty ? ((diff.first / INST) | 0) : 0;
      const lastInst = hasDirty ? ((diff.last / INST) | 0) : -1;
      const dirtyInsts = hasDirty ? (lastInst - firstInst + 1) : 0;
      let structuralOk = true;
      let passClearR = sb.clearR;
      let passClearG = sb.clearG;
      let passClearB = sb.clearB;
      if (r !== sb.r || g !== sb.g || b !== sb.b || (hasDirty && firstInst <= sb.firstClearSkipped)) {
        const eff = computeEffectiveClear(newArr, n, W, Hh, B.dpr, r, g, b, 1);
        if (eff.start !== sb.firstClearSkipped ||
            eff.usedOpaqueFillClear !== sb.usedOpaqueFillClear ||
            (eff.usedOpaqueFillClear && (eff.clearR !== sb.clearR || eff.clearG !== sb.clearG || eff.clearB !== sb.clearB))) {
          structuralOk = false;
        } else {
          passClearR = eff.clearR;
          passClearG = eff.clearG;
          passClearB = eff.clearB;
        }
      }
      if (structuralOk && dirtyInsts > Math.min(WGPU_ZERO_RESCAN_MAX_DIRTY, n)) {
        structuralOk = false;
      }
      if (structuralOk && hasDirty) {
        const oldArr = st.instShadowF32;
        if (B.stripsOn && firstInst > sb.firstClearSkipped) {
          const prevIdx = firstInst - 1;
          const pb = prevIdx * INST;
          if ((oldArr[pb + 20] | 0) === 0 && Math.round(oldArr[pb + 5]) === 2 &&
              canActuallyBandInst(oldArr, prevIdx, n, B.dpr, W, Hh, minFlat, sb.flatReady) !==
              canActuallyBandInst(newArr, prevIdx, n, B.dpr, W, Hh, minFlat, curFlatReady)) {
            structuralOk = false;
          }
        }
        const checkFrom = firstInst < sb.firstClearSkipped ? sb.firstClearSkipped : firstInst;
        for (let idx = checkFrom; structuralOk && idx <= lastInst; idx++) {
          if (!instStructurallySame(oldArr, newArr, idx, n, B.dpr, W, Hh, sb, minFlat, curFlatReady)) {
            structuralOk = false;
            break;
          }
        }
      }
      if (!structuralOk) {
        return { status: null, copiedF32: isF64, diff, sentinelDirty };
      }

      try {
        const swapTex = curWin.ctx.getCurrentTexture();
        const swapView = swapTex.createView();
        const enc = device.createCommandEncoder();
        if (sb.cullJobs.length > 0) {
          const cullBg = ensureCullBg();
          const cp = enc.beginComputePass();
          cp.setPipeline(st.cullCsPipes.count);
          for (let ji = 0; ji < sb.cullJobs.length; ji++) {
            const job = sb.cullJobs[ji];
            cp.setBindGroup(0, cullBg, [job.uboSlot * st.cullUboStride]);
            cp.dispatchWorkgroups(job.wgCount, 1, 1);
          }
          cp.setPipeline(st.cullCsPipes.scan);
          for (let ji = 0; ji < sb.cullJobs.length; ji++) {
            const job = sb.cullJobs[ji];
            cp.setBindGroup(0, cullBg, [job.uboSlot * st.cullUboStride]);
            cp.dispatchWorkgroups(1, 1, 1);
          }
          cp.setPipeline(st.cullCsPipes.scatter);
          for (let ji = 0; ji < sb.cullJobs.length; ji++) {
            const job = sb.cullJobs[ji];
            cp.setBindGroup(0, cullBg, [job.uboSlot * st.cullUboStride]);
            cp.dispatchWorkgroups(job.wgCount, 1, 1);
          }
          cp.end();
        }
        const pass = enc.beginRenderPass({
          colorAttachments: [{
            view: swapView,
            loadOp: 'clear',
            storeOp: 'store',
            clearValue: { r: passClearR, g: passClearG, b: passClearB, a: 1 },
          }],
        });
        pass.setViewport(0, 0, W, Hh, 0, 1);
        pass.setScissorRect(0, 0, W, Hh);
        pass.executeBundles([sb.bundle]);
        pass.end();
        const cmdBuf = enc.finish();

        st.instShadowF32Gen = -1;
        if (hasDirty) {
          const firstU32 = diff.first;
          const lastU32 = diff.last;
          const dirtyLen = lastU32 + 1 - firstU32;
          if (isF32) {
            B.f32.set(buf.subarray(firstU32, lastU32 + 1), firstU32);
          }
          const srcU32 = new Uint32Array(newArr.buffer, newArr.byteOffset, len);
          if (dirtyLen * 10 < totalU32 * 6) {
            st.instShadowU32.set(srcU32.subarray(firstU32, lastU32 + 1), firstU32);
            queue.writeBuffer(st.instBuf, firstU32 * 4, srcU32, firstU32, dirtyLen);
          } else {
            st.instShadowU32.set(srcU32, 0);
            queue.writeBuffer(st.instBuf, 0, srcU32, 0, len);
          }
        }
        if (sentinelDirty) {
          B.f32.fill(0, len, len + INST);
          B.f32[len] = -16; B.f32[len + 1] = -16; B.f32[len + 2] = B.cssW + 32; B.f32[len + 3] = B.cssH + 32;
          B.f32[len + 8] = r; B.f32[len + 9] = g; B.f32[len + 10] = b; B.f32[len + 11] = 1;
          B.f32[len + 16] = -1e9; B.f32[len + 17] = -1e9; B.f32[len + 18] = 1e9; B.f32[len + 19] = 1e9;
          const sentU32 = new Uint32Array(B.f32.buffer, B.f32.byteOffset + len * 4, INST);
          st.instShadowU32.set(sentU32, len);
          queue.writeBuffer(st.instBuf, len * 4, sentU32, 0, INST);
          sb.r = r; sb.g = g; sb.b = b;
          sb.clearR = passClearR; sb.clearG = passClearG; sb.clearB = passClearB;
          sb.cssW = B.cssW; sb.cssH = B.cssH;
        }
        if (sb.uboCount > 0 && sb.uboSnapshot) {
          syncUboBuffer(sb.uboSnapshot, sb.uboCount * st.uboFloats, curWin);
        }
        if (sb.cullCount > 0 && sb.cullUboSnapshot && st.cullUboBuf) {
          syncCullUboBuffer(sb.cullUboSnapshot, sb.cullCount * st.cullUboFloats, curWin);
        }
        queue.submit([cmdBuf]);
      } catch (e) {
        invalidateInstShadow(st);
        invalidateUboShadow(st);
        invalidateCullUboShadow(st);
        curWin.solidBundle = null;
        H.log('invar webgpu present error: ' + e);
        return { status: wgpuFallbackAndMaybeReplay('wgpu-present-error', buf, n, r, g, b) };
      }

      B.f32Gen++;
      st.instShadowF32Ref = B.f32;
      st.instShadowF32Gen = B.f32Gen;
      B.lastN = n; B.lastR = r; B.lastG = g; B.lastB = b; B.lastKept = true;
      B.adMode = 1;
      B.adCurDt = adNextDt();
      B.adFrameSerial++;
      B.adSameAgain = false;
      B.adToldSame = false;
      B.adStreamsSeen = B.streamShows;
      B.shiftHas = false;
      B.dirty = [];
      B.dirtyWhole = false;
      B.dirtyTold = false;
      B.curW = W; B.curH = Hh; B.curScale = B.dpr;
      B.donorPlanReady = true;
      B.drewMissing = false;
      B.glassDrawn = false;
      B.missing = false;
      adFinalizeFrame(true, B.adFrameSerial);
      curWin.swapOk = true;
      curWin.swapW = W;
      curWin.swapH = Hh;
      curWin.swapDpr = B.dpr;
      curWin.cvOk = false;
      if (B.winActive === 0) B.firstFrameSubmitted = true;
      curWin.validatedW = W;
      curWin.validatedH = Hh;
      curWin.firstValidated = true;
      if (B.firstFrameSubmitted) scheduleWgpuPrewarm();
      finishPresent();
      return { status: 'presented' };
    }

    function wgpuHasSurface(W, Hh) {
      return (B.wgpuWin.cv && B.wgpuWin.cvOk && B.wgpuWin.cv.w === W && B.wgpuWin.cv.h === Hh && B.wgpuWin.cvDpr === B.dpr) ||
        (B.wgpuWin.swapOk && B.wgpuWin.swapW === W && B.wgpuWin.swapH === Hh && B.wgpuWin.swapDpr === B.dpr);
    }

    function wgpuQuiet(same) {
      return same && !B.sizeDirty && !B.adSettling && !B.videoPending() && shotAt < 0 && !B.rendering && B.refFrameName === null;
    }

    function canPresentQuiet() {
      if (!B.wgpuWin || !B.dirtyTold || B.dirtyWhole || B.shiftHas || B.dirty.length || B.missing || glassCameSince(B.wgpuWin)) return false;
      const W = B.canvas.width | 0, Hh = B.canvas.height | 0;
      const maxDim = (st.device.limits && st.device.limits.maxTextureDimension2D) || 8192;
      return W <= maxDim && Hh <= maxDim && wgpuQuiet(wgpuHasSurface(W, Hh));
    }

    function wgpuPresentInternal(fromCache, buf, n, r, g, b, forceCv = false) {
      if (st.lost || !B.wgpuWin || !B.wgpuWin.ctx) return 'deferred';
      syncWgpuEnvFlags();
      const W = B.canvas.width | 0, Hh = B.canvas.height | 0;
      if (!(W > 0 && Hh > 0)) return 'deferred';
      const maxDim = (st.device.limits && st.device.limits.maxTextureDimension2D) || 8192;
      if (W > maxDim || Hh > maxDim) {
        return wgpuFallbackAndMaybeReplay('wgpu-canvas-oversized:' + W + 'x' + Hh, buf, n, r, g, b);
      }
      const haveSurface = wgpuHasSurface(W, Hh);
      const glassCame = glassCameSince(B.wgpuWin);
      let preDiff = null;
      if (!fromCache) {
        B.adToldSame = B.dirtyTold && !B.dirtyWhole && !B.shiftHas && B.dirty.length === 0 && !B.missing && haveSurface;
        if (!glassCame && wgpuQuiet(B.adToldSame)) {
          B.adToldSame = false;
          B.dirtyTold = false;
          adNextDt();
          glassIdleTick();
          return 'quiet';
        }
        const fastRes = glassCame ? null : tryZeroRescanSolidFastPath(buf, n, r, g, b, forceCv, W, Hh);
        if (fastRes && fastRes.status !== null) {
          return fastRes.status;
        }
        const len = n * INST;
        st.instShadowF32Gen = -1;
        if (fastRes) {
          if (!fastRes.copiedF32 && fastRes.diff.first < len) {
            const dirtyLen = fastRes.diff.last + 1 - fastRes.diff.first;
            if (dirtyLen * 10 < len * 6) {
              B.f32.set(buf.subarray(fastRes.diff.first, fastRes.diff.last + 1), fastRes.diff.first);
            } else {
              B.f32.set(buf.subarray(0, len), 0);
            }
          }
          preDiff = { first: fastRes.diff.first, last: fastRes.diff.last, sentinelDirty: fastRes.sentinelDirty };
        } else {
          if (B.f32.length < len + INST) B.f32 = new Float32Array(len * 2 + INST);
          if (typeof buf.subarray === 'function') B.f32.set(buf.subarray(0, len), 0);
          else for (let i = 0; i < len; i++) B.f32[i] = buf[i];
        }
        B.f32Gen++;
        B.f32.fill(0, len, len + INST);
        B.f32[len] = -16; B.f32[len + 1] = -16; B.f32[len + 2] = B.cssW + 32; B.f32[len + 3] = B.cssH + 32;
        B.f32[len + 8] = r; B.f32[len + 9] = g; B.f32[len + 10] = b; B.f32[len + 11] = 1;
        B.f32[len + 16] = -1e9; B.f32[len + 17] = -1e9; B.f32[len + 18] = 1e9; B.f32[len + 19] = 1e9;
        B.lastN = n; B.lastR = r; B.lastG = g; B.lastB = b; B.lastKept = true;
      } else {
        if (!B.lastKept) return 'deferred';
        n = B.lastN; r = B.lastR; g = B.lastG; b = B.lastB;
      }
      if (glassCame) {
        // Drawn whole, with none of the backdrops captured over the plain fills. Adaptive shapes and words that first
        // came over those start from what is under them now, as on a first frame, and ease from nothing.
        B.dirtyWhole = true;
        slotsInvalidate();
        B.wgpuWin.blPyCache = null;
        for (const s of B.adSlots) if (s.overFills) { s.overFills = s.active = false; s.settleLeft = 0; }
        for (const v of B.veil.slots) if (v.overFills) { v.overFills = false; v.isNew = true; }
      }
      return withVideoPictures(n, () => drawWgpuFrame(fromCache, buf, n, r, g, b, forceCv, W, Hh, haveSurface, preDiff));
    }

    function drawWgpuFrame(fromCache, buf, n, r, g, b, forceCv, W, Hh, haveSurface, preDiff = null) {
      syncWgpuEnvFlags();
      const scan = prescanFrame(B.f32, n, surfFmt, 1, true);
      if (st.lost || B.stopped || B.deviceGen !== st.gen || B.activeBackendKind !== 'webgpu' || !B.wgpuWin) {
        return 'deferred';
      }
      if (scan.unsupKind >= 0) {
        return wgpuFallbackAndMaybeReplay('wgpu-unsupported-kind:' + scan.unsupKind, buf, n, r, g, b);
      }
      if (!scan.ready) {
        B.dirtyWhole = true;
        B.wgpuWin.cvOk = false;
        B.wgpuWin.swapOk = false;
        return 'deferred';
      }

      B.adMode = 1;
      B.adCurDt = adNextDt();
      B.adFrameSerial++;
      B.adSameAgain = (fromCache || B.adToldSame) && B.adStreamsSeen === B.streamShows;
      B.adToldSame = false;
      B.adStreamsSeen = B.streamShows;
      if (views.size !== 0) preDiff = null;
      if (scan.hasVeil) {
        veilAssign(n, B.adFrameSerial);
        preDiff = null;
      }

      let doShift = B.shiftHas;
      B.shiftHas = false;
      const haveCv = !!(B.wgpuWin.cv && B.wgpuWin.cvOk && B.wgpuWin.cv.w === W && B.wgpuWin.cv.h === Hh && B.wgpuWin.cvDpr === B.dpr);
      const requestedWhole = !B.dirtyTold || B.dirtyWhole || B.missing;
      const whole = requestedWhole || !haveCv;
      if (whole) doShift = false;
      if (doShift && (!haveCv || shiftStretched())) {
        doShift = false;
        B.dirtyWhole = true;
      }
      const adaptiveDamage = !whole && !B.dirtyWhole && B.adSettling;
      const settleStart = B.dirty.length;
      const settleBoxes = adaptiveDamage ? [] : null;
      if (adaptiveDamage) {
        for (let i = 0; i < AD_MAX; i++) {
          const s = B.adSlots[i];
          if (s.active && s.settleLeft > 0) B.dirty.push([s.cx - s.hx - 4, s.cy - s.hy - 4, s.hx * 2 + 8, s.hy * 2 + 8]);
        }
        for (const v of B.veil.slots) {
          if (v.who !== 0 && v.settleLeft > 0) B.dirty.push([v.cx - v.hx - 2, v.cy - v.hy - 2, v.hx * 2 + 4, v.hy * 2 + 4]);
        }
      }
      const wholeNow = whole || B.dirtyWhole;
      const needValidate = !B.wgpuWin.firstValidated || B.wgpuWin.validatedW !== W || B.wgpuWin.validatedH !== Hh;
      const hasScopes = needValidate && typeof device.pushErrorScope === 'function' && typeof device.popErrorScope === 'function';
      let scopesPushed = false;
      const gen = st.gen;
      const curWin = B.wgpuWin;
      const curWid = B.winActive;
      const directSwap = !forceCv && wholeNow && requestedWhole && !doShift && !B.rendering && B.refFrameName === null && !scan.hasGlass;
      let mipBatch = null;
      let submittedWhole = wholeNow;
      let glassMissing = null;
      const adSnap = (scan.hasGlass || scan.hasVeil) ? {
        adCur: curWin.adCur || 0,
        veilCur: curWin.veilCur || 0,
        adSlots: B.adSlots.map((s) => ({ ...s })),
        veilSlots: B.veil.slots.map((v) => ({ ...v })),
      } : null;
      const restoreAdSnap = () => {
        if (!adSnap) return;
        if (curWin.adTex) curWin.adCur = adSnap.adCur;
        if (curWin.veilTex) curWin.veilCur = adSnap.veilCur;
        for (let i = 0; i < B.adSlots.length; i++) Object.assign(B.adSlots[i], adSnap.adSlots[i]);
        for (let i = 0; i < B.veil.slots.length; i++) Object.assign(B.veil.slots[i], adSnap.veilSlots[i]);
      };

      try {
        if (hasScopes) {
          device.pushErrorScope('validation');
          device.pushErrorScope('out-of-memory');
          device.pushErrorScope('internal');
          scopesPushed = true;
        }
        let swapTex = null;
        let swapView = null;
        if (directSwap) {
          swapTex = curWin.ctx.getCurrentTexture();
          swapView = swapTex.createView();
        } else {
          if (!ensureWgpuCanvasTex(curWin, W, Hh, doShift || !!(curWin.cv && curWin.cv.ride))) {
            throw new Error('canvas texture allocation failed');
          }
        }
        B.curW = W; B.curH = Hh; B.curScale = B.dpr;
        B.donorPlanReady = false;
        if (scan.hasGlass) computeDonorPlan(n, W / B.dpr, Hh / B.dpr, B.dpr);
        else B.donorPlanReady = true;
        damagePinnedSlots.clear();
        damageHits.clear();
        damageBounds.clear();
        let partsGl = directSwap ? null : takeParts(!wholeNow && curWin.cvOk, settleBoxes, settleStart);
        // (scrolled straight onto the window from cv, as host.js presentCached; glass reads what it is drawn into, which
        // the window's texture is not made for)
        let ride = null;
        if (partsGl && (doShift || curWin.cv.ride)) {
          ride = rideNext(curWin.cv.ride, doShift, partsGl);
          partsGl = ride && ride.parts;
        }
        if (!directSwap) curWin.cv.ride = null;
        let direct = !!ride && doShift && !scan.hasGlass && !scan.hasBlurLayer && !scan.hasLens && !scan.hasVeil &&
          !forceCv && shotAt < 0 && rideShown(ride, partsGl);
        if (partsGl && partsGl.length > 0 && scan.hasGlass) {
          closeGlassParts(partsGl, n, n > 0 ? B.donorOfBuf : null,
            [B.curW, B.curH, B.dpr, r, g, b, 1, 1], damageBounds, settleBoxes,
            (m, k, s) => wgpuSlotSame(curWin, m, k, s));
        }
        if (directSwap) { B.dirty = []; B.dirtyWhole = false; B.dirtyTold = false; }
        let partsTopLeft = partsGl
          ? partsGl.map(([x, yGl, pw, ph]) => [x, Hh - (yGl + ph), pw, ph])
          : null;

        // Pre-allocate instance & UBO capacities after dirty regions are finalized so multi-region
        // compInsts never overflow instBuf and batched runs don't over-reserve UBO slots.
        // If multi-region exceeds hard buffer limits, degrade to whole-frame encoding before giving up.
        let partsCount = Math.max(1, partsTopLeft ? partsTopLeft.length : 1);
        const tryAllocCapacities = (pc) => {
          const instNeed = n + 1 + (scan.blurPops + scan.glassFills) * pc;
          const uboNeed = (scan.runCount + scan.bandable * 2 + scan.blurPops + (scan.hasGlass ? scan.adaptiveNonGlass * 2 + scan.glassCaptures * 4 : 0) + 16) * pc;
          const postNeed = (scan.glassCaptures * 14 + scan.blurPops * 8 + scan.lensCount * 6 + 16) * pc;
          const adNeed = ((AD_MAX * 2 + VEIL_MAX) * Math.max(1, scan.glassCaptures) + 16) * pc;
          const blitNeed = (scan.glassCaptures + scan.blurPops + 8) * pc;
          const blurCsNeed = st.blurCsReady ? (scan.glassCaptures * 8 + scan.blurPops * 6 + scan.lensCount * 4 + 8) * pc : 0;
          return ensureInstCapacity(instNeed) && ensureUboCapacity(uboNeed) &&
            ensurePostUboCapacity(postNeed) && ensureAdUboCapacity(adNeed) &&
            ensureBlitUboCapacity(blitNeed) > 0 &&
            (blurCsNeed === 0 || ensureBlurCsUboCapacity(blurCsNeed) > 0);
        };
        if (!tryAllocCapacities(partsCount)) {
          if (partsCount > 1) {
            partsTopLeft = null;
            partsCount = 1;
            doShift = false;
            damagePinnedSlots.clear();
            damageHits.clear();
            damageBounds.clear();
          }
          if (!tryAllocCapacities(partsCount)) {
            throw new Error('UBO buffer limit exceeded');
          }
        }
        if (st.cullCsReady && isGpuDrivenEnabled() && !partsTopLeft && !scan.hasGlass && !scan.hasBlurLayer && !scan.hasLens && !scan.hasVeil && n >= WGPU_CULL_BATCH_MIN) {
          ensureCullCapacities(n, Math.ceil(n / WGPU_CULL_WG_SIZE) + 16, Math.max(16, Math.ceil(n / WGPU_CULL_BATCH_MIN) + 16));
        }

        B.drewMissing = false;
        B.glassDrawn = false;
        let enc = null;
        let state = null;
        let shifted = false;
        let mipFailed = null;
        let mipEncoded = null;
        for (let attempt = 0; attempt < 2; attempt++) {
          enc = device.createCommandEncoder();
          mipFailed = [];
          mipEncoded = [];
          let mipEncodedSet = null;
          if (st.pendingMipmaps && st.pendingMipmaps.length > 0) {
            mipBatch = st.pendingMipmaps.splice(0);
            encodeMipmapList(st, enc, mipBatch, mipFailed, mipEncoded);
            if (mipEncoded.length > 0) {
              mipEncodedSet = new Set();
              for (let mi = 0; mi < mipEncoded.length; mi++) mipEncodedSet.add(mipEncoded[mi].tex);
            }
          }
          state = {
            uboCursor: 0, postCursor: 0, adCursor: 0, blitCursor: 0, blurCsCursor: 0, cullCursor: 0,
            grew: false, compInsts: [], deferDestroy: [],
          };
          shifted = false;
          if (ride && curWin.cvOk && partsTopLeft && curWin.cv2) {
            if (direct && !swapTex) { swapTex = curWin.ctx.getCurrentTexture(); swapView = swapTex.createView(); }
            if (wgpuCanvasShiftCopy(enc, state, curWin.cv.view, direct ? swapView : curWin.cv2.view, W, Hh, partsTopLeft, ride)) {
              shifted = true;
            }
          }
          direct = direct && shifted;
          const onSwap = directSwap || direct;
          const targetTex = onSwap ? swapTex : (shifted ? curWin.cv2.tex : curWin.cv.tex);
          const targetView = onSwap ? swapView : (shifted ? curWin.cv2.view : curWin.cv.view);
          const effectiveParts = (!partsTopLeft || (ride && !shifted)) ? null : partsTopLeft;
          submittedWhole = !effectiveParts;
          if (!effectiveParts) {
            damagePinnedSlots.clear();
            damageHits.clear();
            damageBounds.clear();
          }
          const encRes = encodeFramePasses(
            enc, state, curWin, targetTex, targetView, surfFmt,
            W, Hh, B.dpr, B.f32, n, r, g, b,
            effectiveParts,
            1, false, scan.hasGlass, mipEncodedSet, scan.hasBlurLayer, scan.hasLens, !!ride, scan.hasVeil,
            scan.runs, scan.runsMeta, true, true
          );
          if (encRes !== 1) {
            slotsInvalidate();
            curWin.blPyCache = null;
          }
          if (encRes === 0) {
            restoreAdSnap();
            if (mipBatch) {
              st.pendingMipmaps.unshift(...mipBatch);
              mipBatch = null;
              schedulePendingMipmapFlush(st);
            }
            flushDeferDestroy(state, false);
            if (scopesPushed) {
              scopesPushed = false;
              Promise.all([device.popErrorScope(), device.popErrorScope(), device.popErrorScope()]).catch(() => {});
            }
            B.dirtyWhole = true;
            curWin.cvOk = false;
            curWin.swapOk = false;
            return 'deferred';
          }
          if (encRes === -1) {
            restoreAdSnap();
            flushDeferDestroy(state, false);
            throw new Error('UBO buffer limit exceeded');
          }
          if (!onSwap) {
            if (!swapTex) swapTex = curWin.ctx.getCurrentTexture();
            if (wgpuBlitPass(enc, state, (shifted ? curWin.cv2 : curWin.cv).view, swapTex.createView(), surfFmt, W, Hh, 0, 0) < 0) {
              restoreAdSnap();
              flushDeferDestroy(state, false);
              throw new Error('UBO buffer limit exceeded');
            }
          }
          if (state.grew) {
            slotsInvalidate();
            curWin.blPyCache = null;
            damagePinnedSlots.clear();
            damageHits.clear();
            damageBounds.clear();
            restoreAdSnap();
            B.drewMissing = false;
            B.glassDrawn = false;
            if (partsTopLeft) {
              partsTopLeft = null;
              doShift = false;
              if (st.cullCsReady && isGpuDrivenEnabled() && !scan.hasGlass && !scan.hasBlurLayer && !scan.hasLens && !scan.hasVeil && n >= WGPU_CULL_BATCH_MIN) {
                ensureCullCapacities(n, Math.ceil(n / WGPU_CULL_WG_SIZE) + 16, Math.max(16, Math.ceil(n / WGPU_CULL_BATCH_MIN) + 16));
              }
            }
            if (mipBatch) {
              st.pendingMipmaps.unshift(...mipBatch);
              mipBatch = null;
            }
            flushDeferDestroy(state, false);
            if (attempt === 1) throw new Error('UBO buffer limit exceeded');
            continue;
          }
          break;
        }
        if (direct) curWin.cv.ride = ride;
        else if (shifted) {
          const tmp = curWin.cv;
          curWin.cv = curWin.cv2;
          curWin.cv2 = tmp;
        }
        const totalU32 = (n + 1) * INST;
        const gpuDriven = isGpuDrivenEnabled();
        if (!gpuDriven || state.compInsts.length > 0) {
          queue.writeBuffer(st.instBuf, 0, B.f32.subarray(0, totalU32));
          for (let ci = 0; ci < state.compInsts.length; ci++) {
            queue.writeBuffer(st.instBuf, (n + 1 + ci) * INST * 4, state.compInsts[ci]);
          }
          invalidateInstShadow(st);
        } else {
          const srcU32 = new Uint32Array(B.f32.buffer, B.f32.byteOffset, totalU32);
          if (st.instShadowValid && st.instShadowWin === curWin && st.instShadowN === n &&
              st.instShadowU32 && st.instShadowU32.length >= totalU32 && st.instShadowI32) {
            const shadow = st.instShadowU32;
            let firstU32;
            let lastU32;
            if (preDiff) {
              const len = n * INST;
              firstU32 = preDiff.first;
              lastU32 = preDiff.last;
              for (let si = len; si < totalU32; si++) {
                if (srcU32[si] !== shadow[si]) {
                  if (lastU32 < 0) firstU32 = si;
                  lastU32 = si;
                }
              }
              if (firstU32 >= len && lastU32 < 0) firstU32 = totalU32;
            } else {
              const srcI32 = new Int32Array(B.f32.buffer, B.f32.byteOffset, totalU32);
              const d = scanDiffRangeI32(srcI32, st.instShadowI32, totalU32);
              firstU32 = d.first;
              lastU32 = d.last;
            }
            if (firstU32 < totalU32) {
              const dirtyLen = lastU32 + 1 - firstU32;
              if (dirtyLen * 10 < totalU32 * 6) {
                shadow.set(srcU32.subarray(firstU32, lastU32 + 1), firstU32);
                queue.writeBuffer(st.instBuf, firstU32 * 4, srcU32, firstU32, dirtyLen);
              } else {
                shadow.set(srcU32, 0);
                queue.writeBuffer(st.instBuf, 0, srcU32, 0, totalU32);
              }
            }
            st.instShadowF32Ref = B.f32;
            st.instShadowF32Gen = B.f32Gen;
          } else {
            if (!st.instShadowU32 || st.instShadowU32.length < totalU32) {
              let cap = st.instShadowU32 ? st.instShadowU32.length : 4096 * INST;
              while (cap < totalU32) cap *= 2;
              st.instShadowU32 = new Uint32Array(cap);
              st.instShadowI32 = new Int32Array(st.instShadowU32.buffer);
              st.instShadowF32 = new Float32Array(st.instShadowU32.buffer);
            }
            st.instShadowU32.set(srcU32, 0);
            st.instShadowN = n;
            st.instShadowWin = curWin;
            st.instShadowValid = true;
            st.instShadowF32Ref = B.f32;
            st.instShadowF32Gen = B.f32Gen;
            queue.writeBuffer(st.instBuf, 0, srcU32, 0, totalU32);
          }
        }
        if (state.uboCursor > 0) {
          const uboLen = state.uboCursor * st.uboFloats;
          if (!gpuDriven) {
            queue.writeBuffer(st.uboBuf, 0, st.uboCpu.subarray(0, uboLen));
            invalidateUboShadow(st);
          } else {
            const srcUbo = new Uint32Array(st.uboCpu.buffer, st.uboCpu.byteOffset, uboLen);
            syncUboBuffer(srcUbo, uboLen, curWin);
          }
        }
        if (state.postCursor > 0) {
          queue.writeBuffer(st.postUboBuf, 0, st.postUboCpu.subarray(0, state.postCursor * st.postUboFloats));
        }
        if (state.adCursor > 0) {
          queue.writeBuffer(st.adUboBuf, 0, st.adUboCpu.subarray(0, state.adCursor * st.adUboFloats));
        }
        if (state.blitCursor > 0) {
          queue.writeBuffer(st.blitUboBuf, 0, st.blitUboI32.subarray(0, state.blitCursor * st.blitUboFloats));
        }
        if (state.blurCsCursor > 0 && st.blurCsUboBuf) {
          queue.writeBuffer(st.blurCsUboBuf, 0, st.blurCsUboCpu.subarray(0, state.blurCsCursor * st.blurCsUboFloats));
        }
        if (state.cullCursor > 0 && st.cullUboBuf) {
          const cullLen = state.cullCursor * st.cullUboFloats;
          const srcCull = st.cullUboU32.subarray(0, cullLen);
          if (!gpuDriven) {
            queue.writeBuffer(st.cullUboBuf, 0, srcCull);
            invalidateCullUboShadow(st);
          } else {
            syncCullUboBuffer(srcCull, cullLen, curWin);
          }
        }
        queue.submit([enc.finish()]);
        glassMissing = state.glassMissing || null;
        mipBatch = null;
        if (mipEncoded && mipEncoded.length > 0) markMipmapsReady(st, mipEncoded);
        if (mipFailed && mipFailed.length > 0) requeueFailedMipmaps(st, mipFailed);
        flushDeferDestroy(state, true);
      } catch (e) {
        restoreAdSnap();
        invalidateInstShadow(st);
        invalidateUboShadow(st);
        invalidateCullUboShadow(st);
        if (curWin) { curWin.solidBundle = null; curWin.blPyCache = null; }
        if (mipBatch) {
          requeueFailedMipmaps(st, mipBatch);
          mipBatch = null;
        }
        if (scopesPushed) {
          scopesPushed = false;
          Promise.all([device.popErrorScope(), device.popErrorScope(), device.popErrorScope()]).catch(() => {});
        }
        H.log('invar webgpu present error: ' + e);
        return wgpuFallbackAndMaybeReplay('wgpu-present-error', buf || B.f32, n, r, g, b);
      } finally {
        damagePinnedSlots.clear();
        damageHits.clear();
        damageBounds.clear();
      }

      if (adaptiveDamage && !submittedWhole) {
        // Every settling slot's damage box was included in this frame's dirty regions; retire any
        // settling slot that disappeared from the scene so scheduleAdRaf cannot loop forever.
        for (let i = 0; i < AD_MAX; i++) {
          const s = B.adSlots[i];
          if (s.active && s.settleLeft > 0 && s.seenSerial !== B.adFrameSerial) {
            s.active = false; s.settleLeft = 0; s.lastBd = null; s.lastKey = null;
          }
        }
        for (const v of B.veil.slots) {
          if (v.who !== 0 && v.settleLeft > 0 && v.updated !== B.adFrameSerial) {
            v.who = 0; v.settleLeft = 0;
          }
        }
      }
      adFinalizeFrame(submittedWhole, B.adFrameSerial);
      B.missing = B.drewMissing;
      if (glassMissing) {
        if (!submittedWhole && curWin.glassMissing) for (const key of curWin.glassMissing) glassMissing.add(key);
        curWin.glassMissing = glassMissing;
        for (let i = 0; i < AD_MAX; i++) {
          const s = B.adSlots[i], was = adSnap.adSlots[i];
          s.overFills = s.active && (!was.active || !!was.overFills);
        }
        for (let i = 0; i < VEIL_MAX; i++) {
          const v = B.veil.slots[i], was = adSnap.veilSlots[i];
          v.overFills = was.who !== 0 && (was.isNew || !!was.overFills);
        }
      } else if (submittedWhole && curWin.glassMissing) {
        curWin.glassMissing = null;
        for (const s of B.adSlots) s.overFills = false;
        for (const v of B.veil.slots) v.overFills = false;
      }
      if (directSwap) {
        curWin.swapOk = !B.missing;
        curWin.swapW = W;
        curWin.swapH = Hh;
        curWin.swapDpr = B.dpr;
        curWin.cvOk = false;
      } else {
        curWin.cvOk = !B.missing;
        curWin.cvDpr = B.dpr;
        curWin.swapOk = false;
      }
      if (curWid === 0) B.firstFrameSubmitted = true;

      if (scopesPushed) {
        scopesPushed = false;
        const pendingRef = B.refFrameName;
        if (pendingRef !== null) B.refFrameName = null;
        const scopePromise = Promise.all([device.popErrorScope(), device.popErrorScope(), device.popErrorScope()]);
        const refCopyPromise = pendingRef !== null
          ? wgpuReadTextureRgbaAsync(curWin.cv.tex, W, Hh, surfFmt === 'bgra8unorm', false, curWin.cv.view, surfFmt)
          : null;
        let scopeSettled = false;
        const isWinStale = () => curWin.destroyed
          || (curWid !== 0 && (!wins[curWid] || wins[curWid].closed || wins[curWid].closing || wins[curWid].wgpuWin !== curWin));
        const onScopeFail = (reason) => {
          if (refCopyPromise) refCopyPromise.catch(() => {});
          if (isWinStale() || B.stopped || st.lost || B.deviceGen !== gen || B.activeBackendKind !== 'webgpu') return;
          if (pendingRef !== null && B.refFrameName === null) B.refFrameName = pendingRef;
          inWin(0, () => fallbackToWebGL2(reason, true));
        };
        if (!curWin.frameScopeTimers) curWin.frameScopeTimers = new Set();
        curWin.deviceFrameScopeTimers = st.frameScopeTimers;
        let scopeTimer = setTimeout(() => {
          st.frameScopeTimers.delete(scopeTimer);
          if (curWin.frameScopeTimers) curWin.frameScopeTimers.delete(scopeTimer);
          scopeTimer = 0;
          if (scopeSettled) return;
          scopeSettled = true;
          if (isWinStale()) {
            if (refCopyPromise) refCopyPromise.catch(() => {});
            return;
          }
          H.log('invar webgpu frame scope timed out');
          onScopeFail('wgpu-frame-scope-timeout');
        }, wgpuPipelineTimeoutMs());
        st.frameScopeTimers.add(scopeTimer);
        curWin.frameScopeTimers.add(scopeTimer);
        const clearScopeTimer = () => {
          if (scopeTimer) {
            const tid = scopeTimer;
            scopeTimer = 0;
            const hadDev = st.frameScopeTimers.delete(tid);
            const hadWin = curWin.frameScopeTimers ? curWin.frameScopeTimers.delete(tid) : false;
            if (hadDev || hadWin) clearTimeout(tid);
          }
        };
        scopePromise.then((errs) => {
          if (scopeSettled) {
            if (refCopyPromise) refCopyPromise.catch(() => {});
            return;
          }
          scopeSettled = true;
          clearScopeTimer();
          if (isWinStale() || B.stopped || st.lost || B.deviceGen !== gen || B.activeBackendKind !== 'webgpu') {
            if (refCopyPromise) refCopyPromise.catch(() => {});
            return;
          }
          const hit = errs.find(Boolean);
          if (hit) {
            H.log('invar webgpu frame scope error: ' + (hit.message || hit));
            onScopeFail('wgpu-canvas-error');
            return;
          }
          curWin.validatedW = W;
          curWin.validatedH = Hh;
          curWin.firstValidated = true;
          if (B.firstFrameSubmitted) scheduleWgpuPrewarm();
          inWin(curWid, () => {
            if (isWinStale() || B.stopped || st.lost || B.deviceGen !== gen || B.activeBackendKind !== 'webgpu') return;
            finishPresent();
            if (refCopyPromise) {
              refCopyPromise.then((res) => {
                if (!res || B.deviceGen !== gen || B.stopped || isWinStale()) return;
                writeRefFrameDataUrl(pendingRef, res);
              }).catch(() => {});
            }
            if (curWid === 0 && shotAt >= 0) H.requestFrame();
          });
        }, (err) => {
          if (scopeSettled) {
            if (refCopyPromise) refCopyPromise.catch(() => {});
            return;
          }
          scopeSettled = true;
          clearScopeTimer();
          if (isWinStale()) {
            if (refCopyPromise) refCopyPromise.catch(() => {});
            return;
          }
          H.log('invar webgpu frame scope rejected: ' + err);
          onScopeFail('wgpu-scope-rejected');
        });
        return 'pending-scope';
      }

      curWin.validatedW = W;
      curWin.validatedH = Hh;
      curWin.firstValidated = true;
      if (B.firstFrameSubmitted) scheduleWgpuPrewarm();
      finishPresent();
      return 'presented';
    }

    function wgpuPresent(buf, n, r, g, b) {
      return wgpuPresentInternal(false, buf, n, r, g, b);
    }

    function wgpuPresentFromCache() {
      return wgpuPresentInternal(true, null, B.lastN, B.lastR, B.lastG, B.lastB);
    }

    function wgpuLayerRenderImpl(id, physW, physH, scale, f64, count) {
      if (st.lost || id <= 0 || id >= (LAYER_DEPTH_TEX - LAYER_TEX) || physW <= 0 || physH <= 0 || !(scale > 0) || count < 0) return 0;
      syncWgpuEnvFlags();
      const maxDim = (st.device.limits && st.device.limits.maxTextureDimension2D) || 8192;
      if (physW > maxDim || physH > maxDim) return 0;
      const targetTid = LAYER_TEX + id;
      let blurPops = 0, glassCaptures = 0, lensCount = 0, prevGlassTid = 0;
      for (let i = 0; i < count; i++) {
        const b = i * INST;
        const k = Math.round(f64[b + 5]);
        if (k !== 12 && !WGPU_ALL_INST_KIND_SET.has(k)) return 0;
        const tid = instTid(f64, b) | 0;
        if (tid === targetTid || tid >= LAYER_DEPTH_TEX) return 0;
        if (tid < 0 && tid !== prevGlassTid) { glassCaptures++; prevGlassTid = tid; }
        else if (tid >= 0 && resetsGlassBinding(k)) prevGlassTid = 0;
        if (k === 15) blurPops++;
        if (k === 8) lensCount++;
      }
      if (!ensureInstCapacity(count + 1 + blurPops)) return 0;
      const maxUboSlots = count * 2 + blurPops + 16;
      const maxPostSlots = glassCaptures * 14 + blurPops * 8 + lensCount * 6 + 16;
      const maxAdSlots = (AD_MAX * 2 + VEIL_MAX) * Math.max(1, glassCaptures) + 16;
      const maxBlitSlots = glassCaptures + blurPops + 8;
      const maxBlurCsSlots = st.blurCsReady ? (glassCaptures * 8 + blurPops * 6 + lensCount * 4 + 8) : 0;
      if (!ensureUboCapacity(maxUboSlots) || !ensurePostUboCapacity(maxPostSlots) || !ensureAdUboCapacity(maxAdSlots) || ensureBlitUboCapacity(maxBlitSlots) === 0 || (maxBlurCsSlots > 0 && ensureBlurCsUboCapacity(maxBlurCsSlots) === 0)) return 0;

      const prevL = layers.get(id);
      let L = prevL;
      let createdTex = null;
      if (!L || L.w !== physW || L.h !== physH || !L.wgpuTex || L.isF16 || L.mipmaps) {
        try {
          createdTex = device.createTexture({
            size: [physW, physH, 1],
            format: 'rgba8unorm',
            usage: WGPU_TEX_RENDER | WGPU_TEX_BINDING | WGPU_TEX_COPY_SRC | WGPU_TEX_COPY_DST,
          });
          const view = createdTex.createView();
          L = { tex: null, fb: null, wgpuTex: createdTex, wgpuView: view, wgpuRenderView: view, w: physW, h: physH, isF16: false, mipmaps: false, mips: 1, layerGen: ++B.wgpuLayerGen };
        } catch {
          if (createdTex) { try { createdTex.destroy(); } catch {} }
          return 0;
        }
      }
      const len = count * INST;
      const copyBuf = new Float32Array(len + INST);
      if (len > 0) {
        if (typeof f64.subarray === 'function') copyBuf.set(f64.subarray(0, len), 0);
        else for (let i = 0; i < len; i++) copyBuf[i] = f64[i];
      }
      const ww = B.wgpuWin || { cv: null, cv2: null };
      const savedF32 = B.f32, savedF32Gen = B.f32Gen;
      const savedW = B.curW, savedH = B.curH, savedScale = B.curScale;
      const savedCutOn = B.cutOn, savedCut = cut.slice();
      const savedAdMode = B.adMode, savedDonorReady = B.donorPlanReady;
      const savedGmap = Float32Array.from(gmap), savedGuvc = Float32Array.from(guvc), savedGgb = Float32Array.from(ggb);
      const savedGn = B.gn, savedGthrough = B.gthrough, savedAdCurMask = B.adCurMask, savedGadN = B.gadN;
      const isSnap = id >= FRAME_SNAP_ID_MIN && id <= FRAME_SNAP_ID_MAX && physW === B.canvas.width && physH === B.canvas.height && scale === B.dpr;
      let encRes = 0;
      let enc = null;
      let state = null;
      let layerMipBatch = null;
      let layerMipFailed = null;
      let layerMipEncoded = null;
      try {
        B.f32 = copyBuf;
        B.f32Gen++;
        B.curW = physW; B.curH = physH; B.curScale = scale;
        B.cutOn = false;
        B.adMode = isSnap ? 0 : -1;
        if (isSnap) veilAssign(count, B.adFrameSerial);
        B.donorPlanReady = false;
        computeDonorPlan(count, physW / scale, physH / scale, scale);
        for (let attempt = 0; attempt < 2; attempt++) {
          enc = device.createCommandEncoder();
          layerMipFailed = [];
          layerMipEncoded = [];
          let layerMipEncodedSet = null;
          if (st.pendingMipmaps && st.pendingMipmaps.length > 0) {
            layerMipBatch = st.pendingMipmaps.splice(0);
            encodeMipmapList(st, enc, layerMipBatch, layerMipFailed, layerMipEncoded);
            if (layerMipEncoded.length > 0) {
              layerMipEncodedSet = new Set();
              for (let mi = 0; mi < layerMipEncoded.length; mi++) layerMipEncodedSet.add(layerMipEncoded[mi].tex);
            }
          }
          state = {
            uboCursor: 0, postCursor: 0, adCursor: 0, blitCursor: 0, blurCsCursor: 0,
            grew: false, compInsts: [], deferDestroy: [],
          };
          encRes = encodeFramePasses(
            enc, state, ww, L.wgpuTex, L.wgpuRenderView || L.wgpuView, 'rgba8unorm',
            physW, physH, scale, copyBuf, count, 0, 0, 0, null, 0, true, true, layerMipEncodedSet,
            false, false, false, false, null, null, false, false
          );
          if (encRes === 1 && state.grew) {
            slotsInvalidate();
            ww.blPyCache = null;
            if (layerMipBatch) {
              st.pendingMipmaps.unshift(...layerMipBatch);
              layerMipBatch = null;
            }
            flushDeferDestroy(state, false);
            if (attempt === 1) { encRes = -1; break; }
            continue;
          }
          break;
        }
      } catch (err) {
        H.log('invar webgpu layerRender encode error: ' + err);
        encRes = -1;
      } finally {
        B.f32 = savedF32; B.f32Gen = savedF32Gen;
        B.curW = savedW; B.curH = savedH; B.curScale = savedScale;
        B.cutOn = savedCutOn; for (let i = 0; i < 4; i++) cut[i] = savedCut[i];
        B.adMode = savedAdMode; B.donorPlanReady = savedDonorReady;
        gmap.set(savedGmap); guvc.set(savedGuvc); ggb.set(savedGgb);
        B.gn = savedGn; B.gthrough = savedGthrough; B.adCurMask = savedAdCurMask; B.gadN = savedGadN;
      }
      if (encRes !== 1) {
        if (layerMipBatch) {
          requeueFailedMipmaps(st, layerMipBatch);
          layerMipBatch = null;
        }
        slotsInvalidate();
        ww.blPyCache = null;
        flushDeferDestroy(state, false);
        if (createdTex) { try { createdTex.destroy(); } catch {} }
        return 0;
      }
      try {
        invalidateInstShadow(st);
        invalidateUboShadow(st);
        invalidateCullUboShadow(st);
        queue.writeBuffer(st.instBuf, 0, copyBuf.subarray(0, (count + 1) * INST));
        for (let ci = 0; ci < state.compInsts.length; ci++) {
          queue.writeBuffer(st.instBuf, (count + 1 + ci) * INST * 4, state.compInsts[ci]);
        }
        if (state.uboCursor > 0) {
          queue.writeBuffer(st.uboBuf, 0, st.uboCpu.subarray(0, state.uboCursor * st.uboFloats));
        }
        if (state.postCursor > 0) {
          queue.writeBuffer(st.postUboBuf, 0, st.postUboCpu.subarray(0, state.postCursor * st.postUboFloats));
        }
        if (state.adCursor > 0) {
          queue.writeBuffer(st.adUboBuf, 0, st.adUboCpu.subarray(0, state.adCursor * st.adUboFloats));
        }
        if (state.blitCursor > 0) {
          queue.writeBuffer(st.blitUboBuf, 0, st.blitUboI32.subarray(0, state.blitCursor * st.blitUboFloats));
        }
        if (state.blurCsCursor > 0 && st.blurCsUboBuf) {
          queue.writeBuffer(st.blurCsUboBuf, 0, st.blurCsUboCpu.subarray(0, state.blurCsCursor * st.blurCsUboFloats));
        }
        if (state.cullCursor > 0 && st.cullUboBuf) {
          queue.writeBuffer(st.cullUboBuf, 0, st.cullUboU32.subarray(0, state.cullCursor * st.cullUboFloats));
        }
        queue.submit([enc.finish()]);
      } catch (err) {
        if (layerMipBatch) {
          requeueFailedMipmaps(st, layerMipBatch);
          layerMipBatch = null;
        }
        slotsInvalidate();
        ww.blPyCache = null;
        flushDeferDestroy(state, false);
        if (createdTex) { try { createdTex.destroy(); } catch {} }
        H.log('invar webgpu layerRender submit error: ' + err);
        return 0;
      }
      layerMipBatch = null;
      if (layerMipEncoded && layerMipEncoded.length > 0) markMipmapsReady(st, layerMipEncoded);
      if (layerMipFailed && layerMipFailed.length > 0) requeueFailedMipmaps(st, layerMipFailed);
      flushDeferDestroy(state, true);
      if (createdTex) {
        if (prevL && prevL.wgpuTex) {
          wgpuGpu3dDestroyAttachments(prevL);
          st.cancelPendingMipmap(prevL.wgpuTex);
          try { prevL.wgpuTex.destroy(); } catch {}
        } else if (prevL) {
          wgpuGpu3dDestroyAttachments(prevL);
        }
        layers.set(id, L);
      }
      wgpuGpu3dDestroyAttachments(L);
      L.gamutP3 = (B.surfaceGamutP3 && B.surfaceGamutP3()) ? 1 : 0;
      slotsForget(LAYER_TEX + id);
      slotsInvalidateLayer(LAYER_TEX + id);
      invalidateWgpuSurfaces(true);
      return 1;
    }

    function wgpuMeshDrawBatch(targetLayerId, physW, physH, clear, verts, nVerts, indices, nIndices, cmds, nCmds) {
      if (st.lost || targetLayerId <= 0 || physW <= 0 || physH <= 0) return 0;
      const maxDim = (st.device.limits && st.device.limits.maxTextureDimension2D) || 8192;
      if (physW > maxDim || physH > maxDim) return 0;
      if (nVerts < 0 || nIndices < 0 || nCmds < 0) return 0;
      if (nVerts > 0 && (!verts || verts.length < nVerts * 4)) return 0;
      if (nIndices > 0 && (!indices || indices.length < nIndices)) return 0;
      if (nCmds > 0 && (!cmds || cmds.length < nCmds * 24)) return 0;
      const targetTid = LAYER_TEX + targetLayerId;
      for (let i = 0; i < nCmds; i++) {
        const b = i * 24;
        const io = meshExactInt(cmds[b]);
        const ic = meshExactInt(cmds[b + 1]);
        const bv = meshExactInt(cmds[b + 2]);
        const t0 = meshExactInt(cmds[b + 3]);
        const t1 = meshExactInt(cmds[b + 4]);
        const bm = meshExactInt(cmds[b + 5]);
        const sm = meshExactInt(cmds[b + 6]);
        if (io === null || ic === null || bv === null || t0 === null || t1 === null || bm === null || sm === null) return 0;
        if (t0 === targetTid || t1 === targetTid || t0 >= LAYER_DEPTH_TEX || t1 >= LAYER_DEPTH_TEX) return 0;
        if (bm < 0 || bm > 6 || sm < 0 || sm > 2) return 0;
        if (ic < 3 || io < 0 || ic > nIndices - io || bv < 0 || bv >= nVerts) return 0;
        const maxRel = nVerts - bv;
        for (let k = 0; k < ic; k++) {
          const idx = indices[io + k];
          if (idx < 0 || idx >= maxRel) return 0;
        }
      }
      let prevL = layers.get(targetLayerId);
      let L = prevL;
      if (L && L.isF16) return 0;
      if (nCmds > 0 && !ensureMeshUboCapacity(nCmds)) return 0;
      let fresh = false;
      if (!L || L.w !== physW || L.h !== physH || !L.wgpuTex) {
        fresh = true;
        let created = null;
        try {
          created = device.createTexture({
            size: [physW, physH, 1],
            format: 'rgba8unorm',
            usage: WGPU_TEX_RENDER | WGPU_TEX_BINDING | WGPU_TEX_COPY_SRC | WGPU_TEX_COPY_DST,
          });
        } catch {
          if (created) { try { created.destroy(); } catch {} }
          return 0;
        }
        if (prevL && prevL.wgpuTex) {
          wgpuGpu3dDestroyAttachments(prevL);
          st.cancelPendingMipmap(prevL.wgpuTex);
          try { prevL.wgpuTex.destroy(); } catch {}
        } else if (prevL) {
          wgpuGpu3dDestroyAttachments(prevL);
        }
        const view = created.createView();
        L = {
          tex: null, fb: null,
          wgpuTex: created,
          wgpuView: view,
          wgpuRenderView: view,
          w: physW, h: physH,
          isF16: false, mipmaps: false, mips: 1,
          layerGen: ++B.wgpuLayerGen,
        };
        layers.set(targetLayerId, L);
      }

      const enc = device.createCommandEncoder();
      let meshMipBatch = null;
      const meshMipFailed = [];
      const meshMipEncoded = [];
      if (st.pendingMipmaps && st.pendingMipmaps.length > 0) {
        meshMipBatch = st.pendingMipmaps.splice(0);
        encodeMipmapList(st, enc, meshMipBatch, meshMipFailed, meshMipEncoded);
      }
      try {
      const pass = enc.beginRenderPass({
        colorAttachments: [{
          view: L.wgpuRenderView || L.wgpuView,
          loadOp: (clear || fresh) ? 'clear' : 'load',
          storeOp: 'store',
          clearValue: { r: 0, g: 0, b: 0, a: 0 },
        }],
      });
      pass.setViewport(0, 0, physW, physH, 0, 1);
      pass.setScissorRect(0, 0, physW, physH);

      if (nCmds > 0 && nVerts > 0 && nIndices > 0 && verts && indices) {
        const vBytes = Math.max(16, Math.ceil((nVerts * 16) / 4) * 4);
        if (!st.meshVbo || st.meshVboBytes < vBytes) {
          if (st.meshVbo) { try { st.meshVbo.destroy(); } catch {} }
          st.meshVboBytes = Math.max(vBytes, 4096);
          st.meshVbo = device.createBuffer({ size: st.meshVboBytes, usage: 0x0020 | WGPU_BUF_COPY_DST });
        }
        const iBytes = Math.max(4, Math.ceil((nIndices * 4) / 4) * 4);
        if (!st.meshIbo || st.meshIboBytes < iBytes) {
          if (st.meshIbo) { try { st.meshIbo.destroy(); } catch {} }
          st.meshIboBytes = Math.max(iBytes, 4096);
          st.meshIbo = device.createBuffer({ size: st.meshIboBytes, usage: 0x0010 | WGPU_BUF_COPY_DST });
        }
        const vArr = verts instanceof Float32Array ? verts.subarray(0, nVerts * 4) : Float32Array.from(verts.slice(0, nVerts * 4));
        const iArr = indices instanceof Uint32Array ? indices.subarray(0, nIndices) : Uint32Array.from(indices.slice(0, nIndices));
        queue.writeBuffer(st.meshVbo, 0, vArr);
        queue.writeBuffer(st.meshIbo, 0, iArr);
        pass.setVertexBuffer(0, st.meshVbo);
        pass.setIndexBuffer(st.meshIbo, 'uint32');

        let curBm = -1;
        for (let i = 0; i < nCmds; i++) {
          const b = i * 24;
          const io = cmds[b] | 0;
          const ic = cmds[b + 1] | 0;
          const bv = cmds[b + 2] | 0;
          const t0 = cmds[b + 3] | 0;
          const t1 = cmds[b + 4] | 0;
          const bm = cmds[b + 5] | 0;
          const off = i * st.meshUboFloats;
          const cpu = st.meshUboCpu;
          cpu[off + 0] = cmds[b + 8];  cpu[off + 1] = cmds[b + 9];  cpu[off + 2] = cmds[b + 10]; cpu[off + 3] = cmds[b + 11];
          cpu[off + 4] = cmds[b + 12]; cpu[off + 5] = cmds[b + 13]; cpu[off + 6] = cmds[b + 14]; cpu[off + 7] = cmds[b + 15];
          cpu[off + 8] = cmds[b + 16]; cpu[off + 9] = cmds[b + 17]; cpu[off + 10] = cmds[b + 18]; cpu[off + 11] = cmds[b + 19];
          cpu[off + 12] = cmds[b + 20]; cpu[off + 13] = cmds[b + 21]; cpu[off + 14] = cmds[b + 22]; cpu[off + 15] = cmds[b + 7];
          cpu[off + 16] = cmds[b + 6]; cpu[off + 17] = t0 > 0 ? 1.0 : 0.0; cpu[off + 18] = 0; cpu[off + 19] = 0;
          // WebGPU canonical top-left: u_flip = (0, 0)
          cpu[off + 20] = 0; cpu[off + 21] = 0; cpu[off + 22] = 0; cpu[off + 23] = 0;

          if (bm !== curBm) {
            pass.setPipeline(getMeshPipeline(bm));
            curBm = bm;
          }
          const s0 = t0 > 0 ? texSourceOf(t0) : null;
          const s1 = t1 > 0 ? texSourceOf(t1) : null;
          const bg = device.createBindGroup({
            layout: bglMesh,
            entries: [
              { binding: 0, resource: { buffer: st.meshUboBuf, offset: 0, size: 96 } },
              { binding: 1, resource: (s0 && s0.wgpuView) ? s0.wgpuView : st.standView },
              { binding: 2, resource: (s1 && s1.wgpuView) ? s1.wgpuView : st.standView },
              { binding: 3, resource: linearClamp },
            ],
          });
          pass.setBindGroup(0, bg, [i * st.meshUboStride]);
          pass.drawIndexed(ic, 1, io, bv, 0);
        }
        queue.writeBuffer(st.meshUboBuf, 0, st.meshUboCpu.subarray(0, nCmds * st.meshUboFloats));
      }
      pass.end();
      queue.submit([enc.finish()]);
      meshMipBatch = null;
      if (meshMipEncoded.length > 0) markMipmapsReady(st, meshMipEncoded);
      if (meshMipFailed.length > 0) requeueFailedMipmaps(st, meshMipFailed);
      } catch (err) {
        if (meshMipBatch) {
          requeueFailedMipmaps(st, meshMipBatch);
          meshMipBatch = null;
        }
        H.log('invar webgpu meshDrawBatch error: ' + err);
        return 0;
      }
      if (L.mipmaps && L.mips > 1) wgpuGenerateMipmaps(L.wgpuTex, physW, physH, L.mips, 'rgba8unorm');
      wgpuGpu3dDestroyAttachments(L);
      L.gamutP3 = undefined;
      slotsForget(LAYER_TEX + targetLayerId);
      slotsInvalidateLayer(LAYER_TEX + targetLayerId);
      invalidateWgpuSurfaces(true);
      return 1;
    }

    // Top-down, tightly packed, premultiplied-alpha RGBA8 pixels written into layer `id` (made or remade as an
    // rgba8unorm texture of that size; WebGPU keeps row 0 at the top, so no flip). A float16 layer is refused; an
    // 8-bit layer of the same size with a mip chain keeps it, made again from the pixels.
    function wgpuLayerUploadRgba(id, physW, physH, src) {
      if (st.lost || id <= 0 || physW <= 0 || physH <= 0 || physW > 16384 || physH > 16384 || !src) return 0;
      const need = physW * physH * 4;
      if (src.byteLength < need) return 0;
      const prevL = layers.get(id);
      if (prevL && prevL.isF16) return 0;
      const data = src.byteLength === need ? src : src.subarray(0, need);
      const layout = { bytesPerRow: physW * 4, rowsPerImage: physH };
      let L = prevL;
      if (!L || L.w !== physW || L.h !== physH || !L.wgpuTex) {
        // (past the device's limit the texture cannot be made: refused before the layer is touched; the new texture
        // is made, viewed and written before the old one is destroyed or the layer's entry changes, so a synchronous
        // failure leaves the layer as it was)
        const maxDim = Math.min(16384, (st.device.limits && st.device.limits.maxTextureDimension2D) || 8192);
        if (physW > maxDim || physH > maxDim) return 0;
        let created = null, view = null;
        try {
          created = device.createTexture({
            size: [physW, physH, 1],
            format: 'rgba8unorm',
            usage: WGPU_TEX_RENDER | WGPU_TEX_BINDING | WGPU_TEX_COPY_SRC | WGPU_TEX_COPY_DST,
          });
          view = created.createView();
          queue.writeTexture({ texture: created, mipLevel: 0 }, data, layout, [physW, physH, 1]);
        } catch (err) {
          H.log('invar webgpu layerUploadRgba error: ' + err);
          if (created) { try { created.destroy(); } catch {} }
          return 0;
        }
        if (prevL && prevL.wgpuTex) {
          wgpuGpu3dDestroyAttachments(prevL);
          st.cancelPendingMipmap(prevL.wgpuTex);
          try { prevL.wgpuTex.destroy(); } catch {}
        } else if (prevL) {
          wgpuGpu3dDestroyAttachments(prevL);
        }
        L = {
          tex: null, fb: null,
          wgpuTex: created,
          wgpuView: view,
          wgpuRenderView: view,
          w: physW, h: physH,
          isF16: false, mipmaps: false, mips: 1,
          layerGen: ++B.wgpuLayerGen,
        };
        layers.set(id, L);
      } else {
        try {
          queue.writeTexture({ texture: L.wgpuTex, mipLevel: 0 }, data, layout, [physW, physH, 1]);
        } catch (err) {
          H.log('invar webgpu layerUploadRgba error: ' + err);
          return 0;
        }
        if (L.mipmaps && L.mips > 1) wgpuGenerateMipmaps(L.wgpuTex, physW, physH, L.mips, 'rgba8unorm');
      }
      wgpuGpu3dDestroyAttachments(L);
      L.gamutP3 = (B.surfaceGamutP3 && B.surfaceGamutP3()) ? 1 : 0;
      slotsForget(LAYER_TEX + id);
      slotsInvalidateLayer(LAYER_TEX + id);
      invalidateWgpuSurfaces(true);
      return 1;
    }

    // ---- custom fragment shaders (`ui::GpuPass` / `CustomShader`): WGSL from `ShaderSource::wgsl` ----
    // The body defines `fn invar_frag(a_uv: vec2<f32>) -> vec4<f32>`; this wraps it like CUSTOM_FS_PRE/SUF in host.js:
    // 16 vec4 uniforms (`invar_u`), the target's physical size (`invar_res`), four textures sampled at an explicit
    // level (`invar_tex0..3`, `invar_tex0_lod..3_lod`), and top-left UVs at pixel centres (WebGL2 flips its
    // bottom-up layers to the same UVs; every WebGPU texture is top-down already, so none is flipped here).
    const CUSTOM_PRE = `diagnostic(off, derivative_uniformity);
struct InvarShaderU { d: array<vec4<f32>, 16>, res: vec4<f32> }
@group(0) @binding(0) var<uniform> invar_ub: InvarShaderU;
@group(0) @binding(1) var invar_t0: texture_2d<f32>;
@group(0) @binding(2) var invar_t1: texture_2d<f32>;
@group(0) @binding(3) var invar_t2: texture_2d<f32>;
@group(0) @binding(4) var invar_t3: texture_2d<f32>;
@group(0) @binding(5) var invar_smp: sampler;
var<private> invar_res: vec2<f32>;
fn invar_u(i: i32) -> vec4<f32> { return invar_ub.d[clamp(i, 0, 15)]; }
fn invar_tex0(uv: vec2<f32>) -> vec4<f32> { return textureSampleLevel(invar_t0, invar_smp, uv, 0.0); }
fn invar_tex0_lod(uv: vec2<f32>, lod: f32) -> vec4<f32> { return textureSampleLevel(invar_t0, invar_smp, uv, lod); }
fn invar_tex1(uv: vec2<f32>) -> vec4<f32> { return textureSampleLevel(invar_t1, invar_smp, uv, 0.0); }
fn invar_tex1_lod(uv: vec2<f32>, lod: f32) -> vec4<f32> { return textureSampleLevel(invar_t1, invar_smp, uv, lod); }
fn invar_tex2(uv: vec2<f32>) -> vec4<f32> { return textureSampleLevel(invar_t2, invar_smp, uv, 0.0); }
fn invar_tex2_lod(uv: vec2<f32>, lod: f32) -> vec4<f32> { return textureSampleLevel(invar_t2, invar_smp, uv, lod); }
fn invar_tex3(uv: vec2<f32>) -> vec4<f32> { return textureSampleLevel(invar_t3, invar_smp, uv, 0.0); }
fn invar_tex3_lod(uv: vec2<f32>, lod: f32) -> vec4<f32> { return textureSampleLevel(invar_t3, invar_smp, uv, lod); }
`;
    const CUSTOM_SUF = `
@vertex fn invar_custom_vs(@builtin(vertex_index) vi: u32) -> @builtin(position) vec4<f32> {
  return vec4<f32>(select(-1.0, 3.0, vi == 1u), select(1.0, -3.0, vi == 2u), 0.0, 1.0);
}
@fragment fn invar_custom_fs(@builtin(position) fc: vec4<f32>) -> @location(0) vec4<f32> {
  invar_res = invar_ub.res.xy;
  return invar_frag(fc.xy / invar_res);
}
`;
    const CUSTOM_UBO_BYTES = 272;
    let customBgl = null, customLayout = null;
    const customUbo = new Float32Array(CUSTOM_UBO_BYTES / 4);

    // A custom shader WebGPU rejected (WGSL compile, pipeline or draw validation, found late as these are async):
    // the whole app falls back to WebGL2, which draws it from its glsl (`OUTSIDE_GPU_RESET` has every GpuCanvas draw
    // again), so it never stays black.
    // (only while that shader is still the one live under its id on this device: an error from one destroyed or
    // replaced since, or from an earlier device, drops nothing)
    function customShaderFailed(sh, w, why) {
      if (w.failed) return;
      w.failed = true;
      if (B.stopped || st.lost || B.deviceGen !== w.gen || B.activeBackendKind !== 'webgpu') return;
      if (sh.wgpu !== w || (customShaders && customShaders.get(sh.id) !== sh)) return;
      H.log('invar webgpu custom shader ' + sh.id + ' failed, falling back to WebGL2: ' + why);
      inWin(0, () => fallbackToWebGL2('wgpu-custom-shader', true));
    }

    const customScopes = typeof device.pushErrorScope === 'function' && typeof device.popErrorScope === 'function';
    const WGPU_ERROR_SCOPES = ['out-of-memory', 'validation', 'internal'];
    function pushScopes() {
      if (!customScopes) return;
      let pushed = 0;
      try {
        for (let i = 0; i < WGPU_ERROR_SCOPES.length; i++) {
          device.pushErrorScope(WGPU_ERROR_SCOPES[i]);
          pushed++;
        }
      } catch (err) {
        for (let i = 0; i < pushed; i++) {
          try { device.popErrorScope().catch(() => {}); } catch {}
        }
        throw err;
      }
    }
    function popScopesAll() {
      return Promise.all([
        device.popErrorScope(),
        device.popErrorScope(),
        device.popErrorScope(),
      ]);
    }
    function watchScopes(sh, w, label) {
      if (!customScopes) return;
      popScopesAll().then((errs) => {
        const hit = errs.find(Boolean);
        if (hit) customShaderFailed(sh, w, label + ': ' + (hit.message || hit));
      }, () => {});
    }

    function customPipeline(sh, format) {
      let w = sh.wgpu;
      if (!w || w.st !== st) {
        if (!customBgl) {
          customBgl = device.createBindGroupLayout({
            entries: [
              { binding: 0, visibility: 0x2 /* FRAGMENT */, buffer: { type: 'uniform', minBindingSize: CUSTOM_UBO_BYTES } },
              { binding: 1, visibility: 0x2, texture: { sampleType: 'float', viewDimension: '2d' } },
              { binding: 2, visibility: 0x2, texture: { sampleType: 'float', viewDimension: '2d' } },
              { binding: 3, visibility: 0x2, texture: { sampleType: 'float', viewDimension: '2d' } },
              { binding: 4, visibility: 0x2, texture: { sampleType: 'float', viewDimension: '2d' } },
              { binding: 5, visibility: 0x2, sampler: { type: 'filtering' } },
            ],
          });
          customLayout = device.createPipelineLayout({ bindGroupLayouts: [customBgl] });
        }
        w = { st, gen: B.deviceGen, mod: null, ubuf: null, pipes: new Map(), failed: false };
        sh.wgpu = w;
        pushScopes();
        try {
          w.mod = device.createShaderModule({ label: 'invar-custom-' + sh.id, code: CUSTOM_PRE + sh.wgsl + CUSTOM_SUF });
          w.ubuf = device.createBuffer({ size: CUSTOM_UBO_BYTES, usage: WGPU_BUF_UNIFORM | WGPU_BUF_COPY_DST });
        } finally {
          watchScopes(sh, w, 'module');
        }
        if (typeof w.mod.getCompilationInfo === 'function') {
          w.mod.getCompilationInfo().then((info) => {
            const errs = info && Array.isArray(info.messages) ? info.messages.filter((m) => m && m.type === 'error') : [];
            if (errs.length > 0) {
              customShaderFailed(sh, w, errs.map((m) => `${m.lineNum}:${m.linePos} ${m.message}`).join('; '));
            }
          }, () => {});
        }
      }
      if (w.failed) return null;
      let pipe = w.pipes.get(format);
      if (!pipe) {
        pushScopes();
        try {
          pipe = device.createRenderPipeline({
            label: 'invar-custom-' + sh.id + ':' + format,
            layout: customLayout,
            vertex: { module: w.mod, entryPoint: 'invar_custom_vs' },
            fragment: { module: w.mod, entryPoint: 'invar_custom_fs', targets: [{ format }] },
            primitive: { topology: 'triangle-list' },
          });
        } finally {
          watchScopes(sh, w, 'pipeline ' + format);
        }
        w.pipes.set(format, pipe);
      }
      return pipe;
    }

    function wgpuShaderCreate(sh) {
      if (st.lost || !sh || !sh.wgsl) return false;
      try {
        // (the 8-bit pipeline now, so a WGSL error is found before the first draw where it can be)
        return !!customPipeline(sh, 'rgba8unorm');
      } catch (err) {
        H.log('invar webgpu custom shader create error: ' + err);
        if (sh.wgpu && sh.wgpu.ubuf) { try { sh.wgpu.ubuf.destroy(); } catch {} }
        sh.wgpu = null;
        return false;
      }
    }

    function wgpuShaderDestroy(sh) {
      const w = sh && sh.wgpu;
      if (!w) return;
      sh.wgpu = null;
      if (w.ubuf && w.st === st) { try { w.ubuf.destroy(); } catch {} }
    }

    function wgpuShaderRun(sh, targetLayerId, physW, physH, uniforms, nUniforms, texIds, nTex, flags) {
      if (st.lost || !sh || !sh.wgsl || targetLayerId <= 0 || physW <= 0 || physH <= 0) return 0;
      const maxDim = (st.device.limits && st.device.limits.maxTextureDimension2D) || 8192;
      if (physW > maxDim || physH > maxDim) return 0;
      const nt = Math.min(4, Math.max(0, nTex | 0));
      const targetTid = LAYER_TEX + targetLayerId;
      for (let i = 0; i < nt; i++) {
        const tid = texIds[i] | 0;
        if (tid === targetTid || tid >= LAYER_DEPTH_TEX) return 0;
        if (tid >= LAYER_TEX) {
          const srcL = layers.get(tid - LAYER_TEX);
          if (!srcL || !srcL.wgpuTex) return 0;
        }
      }
      // RGBA16F where asked (rgba16float renders, filters and blends in core WebGPU: no feature needed; a device that
      // cannot make one gets RGBA8 from then on, like WebGL2 without EXT_color_buffer_float)
      const wantF16 = (flags & 1) !== 0 && st.customF16Ok !== false;
      const mipmaps = (flags & 2) !== 0;
      let pipe;
      try {
        pipe = customPipeline(sh, wantF16 ? 'rgba16float' : 'rgba8unorm');
      } catch (err) {
        // (a module or pipeline WebGPU would not even make, found at the first draw: WebGL2 draws it instead)
        H.log('invar webgpu custom shader pipeline error, falling back to WebGL2: ' + err);
        return fallbackToWebGL2('wgpu-custom-shader', true, true) ? -1 : 0;
      }
      if (!pipe) return 0;
      const prevL = layers.get(targetLayerId);
      let L = prevL;
      if (!L || L.w !== physW || L.h !== physH || !L.wgpuTex || !!L.isF16 !== wantF16 || !!L.mipmaps !== mipmaps) {
        const mips = mipmaps ? mipCount(physW, physH) : 1;
        const usage = WGPU_TEX_RENDER | WGPU_TEX_BINDING | WGPU_TEX_COPY_SRC | WGPU_TEX_COPY_DST;
        let created = null, isF16 = wantF16;
        if (isF16) {
          try {
            created = device.createTexture({ size: [physW, physH, 1], mipLevelCount: mips, format: 'rgba16float', usage });
          } catch {
            created = null;
            st.customF16Ok = false;
            isF16 = false;
          }
        }
        if (!created) {
          try {
            created = device.createTexture({ size: [physW, physH, 1], mipLevelCount: mips, format: 'rgba8unorm', usage });
          } catch {
            return 0;
          }
        }
        if (prevL && prevL.wgpuTex) {
          wgpuGpu3dDestroyAttachments(prevL);
          st.cancelPendingMipmap(prevL.wgpuTex);
          try { prevL.wgpuTex.destroy(); } catch {}
        } else if (prevL) {
          wgpuGpu3dDestroyAttachments(prevL);
        }
        const view = created.createView();
        L = {
          tex: null, fb: null,
          wgpuTex: created,
          wgpuView: view,
          wgpuRenderView: mips > 1 ? created.createView({ baseMipLevel: 0, mipLevelCount: 1 }) : view,
          w: physW, h: physH,
          isF16, mipmaps, mips,
          layerGen: ++B.wgpuLayerGen,
        };
        layers.set(targetLayerId, L);
      }
      const format = L.isF16 ? 'rgba16float' : 'rgba8unorm';
      if (format !== (wantF16 ? 'rgba16float' : 'rgba8unorm')) {
        try {
          pipe = customPipeline(sh, format);
        } catch (err) {
          H.log('invar webgpu custom shader pipeline error, falling back to WebGL2: ' + err);
          return fallbackToWebGL2('wgpu-custom-shader', true, true) ? -1 : 0;
        }
        if (!pipe) return 0;
      }
      const w = sh.wgpu;
      customUbo.fill(0);
      const nu = Math.min(64, Math.max(0, nUniforms | 0));
      for (let i = 0; i < nu; i++) customUbo[i] = uniforms[i];
      customUbo[64] = physW;
      customUbo[65] = physH;

      const enc = device.createCommandEncoder();
      let mipBatch = null;
      const mipFailed = [];
      const mipEncoded = [];
      let mipEncodedSet = null;
      if (st.pendingMipmaps && st.pendingMipmaps.length > 0) {
        mipBatch = st.pendingMipmaps.splice(0);
        encodeMipmapList(st, enc, mipBatch, mipFailed, mipEncoded);
        if (mipEncoded.length > 0) mipEncodedSet = new Set(mipEncoded.map((x) => x.tex));
      }
      pushScopes();
      try {
        const views = [st.standView, st.standView, st.standView, st.standView];
        for (let i = 0; i < nt; i++) {
          const tid = texIds[i] | 0;
          if (tid <= 0) continue;
          const r = resolveSampledTex(texSourceOf(tid), 1, mipEncodedSet);
          if (r && r.view) views[i] = r.view;
        }
        const bg = device.createBindGroup({
          layout: customBgl,
          entries: [
            { binding: 0, resource: { buffer: w.ubuf, offset: 0, size: CUSTOM_UBO_BYTES } },
            { binding: 1, resource: views[0] },
            { binding: 2, resource: views[1] },
            { binding: 3, resource: views[2] },
            { binding: 4, resource: views[3] },
            { binding: 5, resource: linearClamp },
          ],
        });
        queue.writeBuffer(w.ubuf, 0, customUbo);
        const pass = enc.beginRenderPass({
          colorAttachments: [{
            view: L.wgpuRenderView || L.wgpuView,
            loadOp: 'clear',
            storeOp: 'store',
            clearValue: { r: 0, g: 0, b: 0, a: 0 },
          }],
        });
        pass.setPipeline(pipe);
        pass.setBindGroup(0, bg);
        pass.draw(3, 1, 0, 0);
        pass.end();
        queue.submit([enc.finish()]);
        mipBatch = null;
      } catch (err) {
        if (mipBatch) requeueFailedMipmaps(st, mipBatch);
        H.log('invar webgpu custom shader run error: ' + err);
        watchScopes(sh, w, 'run');
        return 0;
      }
      watchScopes(sh, w, 'run');
      if (mipEncoded.length > 0) markMipmapsReady(st, mipEncoded);
      if (mipFailed.length > 0) requeueFailedMipmaps(st, mipFailed);
      if (L.mipmaps && L.mips > 1) wgpuGenerateMipmaps(L.wgpuTex, physW, physH, L.mips, format);
      wgpuGpu3dDestroyAttachments(L);
      L.gamutP3 = undefined;
      slotsForget(targetTid);
      slotsInvalidateLayer(targetTid);
      invalidateWgpuSurfaces(true);
      return 1;
    }

    function wgpuRenderInfo() {
      try {
        const info = adapter && adapter.info;
        if (info) {
          const parts = [info.vendor, info.architecture, info.device, info.description].filter(Boolean);
          if (parts.length) return 'WebGPU (' + parts.join(' / ') + ')';
        }
      } catch {}
      return 'WebGPU';
    }

    // ---- WebGPU direct 3D pass renderer (`ShaderTarget::draw_3d` via WGSL v0.5 tail) ----
    const WGPU_BUF_VERTEX = typeof GPUBufferUsage !== 'undefined' ? GPUBufferUsage.VERTEX : 0x0020;
    const WGPU_BUF_INDEX = typeof GPUBufferUsage !== 'undefined' ? GPUBufferUsage.INDEX : 0x0010;
    const WGPU_STAGE_VERT = typeof GPUShaderStage !== 'undefined' ? GPUShaderStage.VERTEX : 0x1;
    const WGPU_STAGE_FRAG = typeof GPUShaderStage !== 'undefined' ? GPUShaderStage.FRAGMENT : 0x2;
    const WGPU_G3D_ADDR = ['clamp-to-edge', 'repeat', 'mirror-repeat'];
    const WGPU_G3D_CMP = ['always', 'never', 'less', 'equal', 'less-equal', 'greater', 'not-equal', 'greater-equal', 'always'];
    const WGPU_G3D_VFMT = ['float32', 'float32x2', 'float32x3', 'float32x4', 'uint32'];
    const WGPU_G3D_TOP = ['triangle-list', 'line-list', 'point-list'];
    const WGPU_G3D_CULL = ['none', 'front', 'back'];
    const WGPU_G3D_BLEND_FAC = ['zero', 'one', 'src', 'one-minus-src', 'src-alpha', 'one-minus-src-alpha', 'dst', 'one-minus-dst', 'dst-alpha', 'one-minus-dst-alpha'];
    const WGPU_G3D_BLEND_OP = ['add', 'subtract', 'reverse-subtract', 'min', 'max'];

    const wgpuGpu3dBuffers = new Map();
    const wgpuGpu3dSamplers = new Map();
    const wgpuGpu3dPipelines = new Map();
    const wgpuGpu3dTextures = new Map();
    const wgpuGpu3dBatchGroups = new Map();
    const hasFloat32Filterable = !!(device && device.features && typeof device.features.has === 'function' && device.features.has('float32-filterable'));
    let wgpuGpu3dActiveBatchGroup = 0;
    let wgpuDepthResolveBgl = null;
    let wgpuDepthResolvePipe = null;
    // null = idle, 'pending' = async validation in flight, true = verified ok, false = unavailable/failed.
    let wgpuDepthResolveOk = null;
    let wgpuDepthResolvePromise = null;
    let wgpuGpu3dResetGen = 0;

    function wgpuGpu3dDestroyAttachments(L) {
      if (!L) return;
      L.depthSubmitSeq = (L.depthSubmitSeq || 0) + 1;
      if (!L.gpu3dWgpu) return;
      const g3 = L.gpu3dWgpu;
      L.gpu3dWgpu = null;
      if (g3.depthTex) { try { g3.depthTex.destroy(); } catch {} }
      if (g3.msaaColorTex) { try { g3.msaaColorTex.destroy(); } catch {} }
      if (g3.msaaDepthTex) { try { g3.msaaDepthTex.destroy(); } catch {} }
      if (g3.resolvedDepthTex) { try { g3.resolvedDepthTex.destroy(); } catch {} }
    }

    function wgpuGpu3dReset() {
      wgpuGpu3dResetGen++;
      wgpuGpu3dBatchGroups.clear();
      wgpuGpu3dActiveBatchGroup = 0;
      for (const L of layers.values()) wgpuGpu3dDestroyAttachments(L);
      for (const b of wgpuGpu3dBuffers.values()) { if (b.buf) { try { b.buf.destroy(); } catch {} } }
      wgpuGpu3dBuffers.clear();
      wgpuGpu3dSamplers.clear();
      wgpuGpu3dPipelines.clear();
      for (const tx of wgpuGpu3dTextures.values()) { if (tx.tex) { try { tx.tex.destroy(); } catch {} } }
      wgpuGpu3dTextures.clear();
      wgpuDepthResolveBgl = null;
      wgpuDepthResolvePipe = null;
      wgpuDepthResolveOk = null;
      wgpuDepthResolvePromise = null;
      if (!st.lost && !B.stopped && B.deviceGen === st.gen) {
        startWgpuDepthResolveProbe();
      }
    }

    function startWgpuDepthResolveProbe() {
      if (st.lost || B.stopped || B.deviceGen !== st.gen) {
        wgpuDepthResolveBgl = null;
        wgpuDepthResolvePipe = null;
        wgpuDepthResolveOk = false;
        wgpuDepthResolvePromise = null;
        return Promise.resolve(false);
      }
      if (wgpuDepthResolveOk === true || wgpuDepthResolveOk === false) {
        return Promise.resolve(wgpuDepthResolveOk);
      }
      if (wgpuDepthResolvePromise) return wgpuDepthResolvePromise;
      if (typeof device.createBindGroupLayout !== 'function' || typeof device.createShaderModule !== 'function') {
        wgpuDepthResolveOk = false;
        return Promise.resolve(false);
      }
      wgpuDepthResolveOk = 'pending';
      const probeGen = st.gen;
      const probeResetGen = wgpuGpu3dResetGen;
      const isStale = () => st.lost || B.stopped || B.deviceGen !== probeGen || st.gen !== probeGen || wgpuGpu3dResetGen !== probeResetGen;
      const failProbe = (reason) => {
        if (B.deviceGen !== probeGen || st.gen !== probeGen || wgpuGpu3dResetGen !== probeResetGen) return false;
        H.log('invar webgpu depth resolve 4x unavailable: ' + reason);
        wgpuDepthResolveBgl = null;
        wgpuDepthResolvePipe = null;
        wgpuDepthResolveOk = false;
        wgpuDepthResolvePromise = null;
        for (const L of layers.values()) {
          if (L && L.gpu3dWgpu && L.gpu3dWgpu.sampleCount === 4 && L.gpu3dWgpu.hasDepth) {
            wgpuGpu3dDestroyAttachments(L);
          }
        }
        return false;
      };
      let bgl = null, mod = null, pipe = null;
      pushScopes();
      try {
        bgl = device.createBindGroupLayout({
          entries: [{ binding: 0, visibility: WGPU_STAGE_FRAG, texture: { sampleType: 'depth', viewDimension: '2d', multisampled: true } }],
        });
        mod = device.createShaderModule({
          label: 'invar-gpu3d-depth-resolve-4x',
          code: `
@group(0) @binding(0) var src_depth: texture_depth_multisampled_2d;
@vertex fn vs(@builtin(vertex_index) vi: u32) -> @builtin(position) vec4<f32> {
  return vec4<f32>(select(-1.0, 3.0, vi == 1u), select(1.0, -3.0, vi == 2u), 0.0, 1.0);
}
@fragment fn fs(@builtin(position) fc: vec4<f32>) -> @builtin(frag_depth) f32 {
  return textureLoad(src_depth, vec2<i32>(fc.xy), 0);
}
`,
        });
        const layout = device.createPipelineLayout({ bindGroupLayouts: [bgl] });
        pipe = device.createRenderPipeline({
          label: 'invar-gpu3d-depth-resolve-4x',
          layout,
          vertex: { module: mod, entryPoint: 'vs' },
          fragment: { module: mod, entryPoint: 'fs', targets: [] },
          primitive: { topology: 'triangle-list' },
          depthStencil: { format: 'depth32float', depthWriteEnabled: true, depthCompare: 'always' },
        });
      } catch (err) {
        if (customScopes) {
          try { popScopesAll().catch(() => {}); } catch {}
        }
        return Promise.resolve(failProbe(err));
      }
      const checks = [];
      if (customScopes) {
        checks.push(
          popScopesAll().then((errs) => {
            const hit = errs.find(Boolean);
            if (hit) throw new Error(hit.message || String(hit));
          })
        );
      }
      if (mod && typeof mod.getCompilationInfo === 'function') {
        checks.push(
          mod.getCompilationInfo().then((info) => {
            const errs = info && Array.isArray(info.messages) ? info.messages.filter((m) => m && m.type === 'error') : [];
            if (errs.length > 0) throw new Error(errs.map((m) => `${m.lineNum}:${m.linePos} ${m.message}`).join('; '));
          })
        );
      }
      if (checks.length === 0) {
        return Promise.resolve(failProbe('no async validation API available'));
      }
      wgpuDepthResolvePromise = Promise.all(checks).then(() => {
        if (isStale()) return false;
        wgpuDepthResolveBgl = bgl;
        wgpuDepthResolvePipe = pipe;
        wgpuDepthResolveOk = true;
        return true;
      }, (err) => {
        if (isStale()) return false;
        return failProbe(err);
      });
      return wgpuDepthResolvePromise;
    }

    function wgpuGpu3dCaps() {
      if (st.lost) return 0;
      if (wgpuDepthResolveOk === null) startWgpuDepthResolveProbe();
      let bits = GPU3D_CAP_SUPPORTED | GPU3D_CAP_MSAA_4X | GPU3D_CAP_DEPTH_SAMPLE;
      if (st.customF16Ok !== false) bits |= GPU3D_CAP_FLOAT_TARGETS | GPU3D_CAP_FLOAT_MSAA;
      if (wgpuDepthResolveOk === true) bits |= GPU3D_CAP_DEPTH_RESOLVE_4X;
      return bits;
    }

    function wgpuGpu3dBufferCreate(id, usage, data) {
      if (st.lost || id <= 0 || usage < 0 || usage > 3 || !data || data.byteLength <= 0) return false;
      if (data.byteLength > GPU3D_MAX_BATCH_BYTES) return false;
      const align = usage === 3 ? 16 : 4;
      const allocSize = Math.ceil(data.byteLength / align) * align;
      const wUsage = (usage === 0 ? WGPU_BUF_VERTEX : usage === 3 ? WGPU_BUF_UNIFORM : WGPU_BUF_INDEX) | WGPU_BUF_COPY_DST;
      const src = data instanceof Uint8Array ? data : new Uint8Array(data.buffer || data, data.byteOffset || 0, data.byteLength);
      const shadow = new Uint8Array(allocSize);
      shadow.set(src);
      let buf = null;
      let scopesPushed = false;
      try {
        pushScopes();
        scopesPushed = customScopes;
        buf = device.createBuffer({ size: allocSize, usage: wUsage });
        queue.writeBuffer(buf, 0, shadow, 0, allocSize);
      } catch (err) {
        H.log('invar webgpu gpu3d buffer create error: ' + err);
        if (buf) { try { buf.destroy(); } catch {} }
        if (scopesPushed) { try { popScopesAll().catch(() => {}); } catch {} }
        return false;
      }
      const old = wgpuGpu3dBuffers.get(id);
      if (old && old.buf) { try { old.buf.destroy(); } catch {} }
      const rec = { buf, usage, byteLen: data.byteLength, allocSize, shadow };
      wgpuGpu3dBuffers.set(id, rec);
      if (scopesPushed) wgpuGpu3dMadeWatch('buffer', 0, wgpuGpu3dBuffers, id, rec, buf);
      return true;
    }

    // What was made (out of memory, say) is known to have failed only after the call: `rec` is dropped then, and the app
    // told its handle is dead, if it is still the one of `id`. `kind`: ui's gpu3d_res_kind_code.
    function wgpuGpu3dMadeWatch(what, kind, all, id, rec, res) {
      const failed = (why) => {
        if (st.lost || all.get(id) !== rec) return;
        H.log('invar webgpu gpu3d ' + what + ' scope ' + why);
        all.delete(id);
        try { res.destroy(); } catch {}
        gpu3dFailed(kind, id);
      };
      popScopesAll().then((errs) => {
        const hit = errs.find(Boolean);
        if (hit) failed('error: ' + (hit.message || hit));
      }, (err) => failed('rejected: ' + err));
    }

    function wgpuGpu3dBufferUpdate(id, offset, data) {
      if (st.lost || id <= 0 || offset < 0 || !data || data.byteLength <= 0) return false;
      const b = wgpuGpu3dBuffers.get(id);
      if (!b || !b.buf || offset > b.byteLen || data.byteLength > b.byteLen - offset) return false;
      const src = data instanceof Uint8Array ? data : new Uint8Array(data.buffer || data, data.byteOffset || 0, data.byteLength);
      try {
        if ((offset & 3) === 0 && (src.byteLength & 3) === 0) {
          if (b.shadow) b.shadow.set(src, offset);
          queue.writeBuffer(b.buf, offset, src);
          return true;
        }
        if (!b.shadow) return false;
        b.shadow.set(src, offset);
        const alignedStart = offset & ~3;
        const alignedEnd = Math.min(b.allocSize, (offset + src.byteLength + 3) & ~3);
        queue.writeBuffer(b.buf, alignedStart, b.shadow, alignedStart, alignedEnd - alignedStart);
        return true;
      } catch (err) {
        H.log('invar webgpu gpu3d buffer update error: ' + err);
        return false;
      }
    }

    function wgpuGpu3dBufferDestroy(id) {
      const b = wgpuGpu3dBuffers.get(id);
      if (!b) return;
      wgpuGpu3dBuffers.delete(id);
      if (b.buf) { try { b.buf.destroy(); } catch {} }
    }

    function wgpuGpu3dSamplerCreate(id, ws, wt, mag, min, cmp) {
      if (st.lost || id <= 0) return false;
      if (ws < 0 || ws > 2 || wt < 0 || wt > 2 || mag < 0 || mag > 5 || min < 0 || min > 5 || cmp < 0 || cmp > 8) return false;
      const magFilter = (mag === 0 || mag === 3 || mag === 5) ? 'nearest' : 'linear';
      const minFilter = (min === 0 || min === 3 || min === 5) ? 'nearest' : 'linear';
      const mipmapFilter = (min === 2 || min === 5) ? 'linear' : 'nearest';
      const desc = {
        addressModeU: WGPU_G3D_ADDR[ws],
        addressModeV: WGPU_G3D_ADDR[wt],
        magFilter,
        minFilter,
        mipmapFilter,
      };
      if (cmp !== 0) desc.compare = WGPU_G3D_CMP[cmp];
      try {
        const samp = device.createSampler(desc);
        wgpuGpu3dSamplers.set(id, { samp, compare: cmp !== 0, nearest: magFilter === 'nearest' && minFilter === 'nearest' && mipmapFilter === 'nearest' });
        return true;
      } catch (err) {
        H.log('invar webgpu gpu3d sampler create error: ' + err);
        return false;
      }
    }

    function wgpuGpu3dSamplerDestroy(id) {
      wgpuGpu3dSamplers.delete(id);
    }

    function wgpuGpu3dBackendName() {
      return wgpuGpu3dCaps() !== 0 ? 'webgpu' : '';
    }

    function wgpuGpu3dTextureCreate(id, w, h, fmt, mipmaps, data) {
      if (st.lost) return false;
      const maxDim = (st.device && st.device.limits && st.device.limits.maxTextureDimension2D) || 8192;
      const v = gpu3dValidateTexArgs(id, w, h, fmt, mipmaps, data, maxDim);
      if (!v) return false;
      const chain = gpu3dBuildMipChain(fmt, w, h, v.u8, v.wantMips);
      if (!chain) return false;
      let tex = null;
      let view = null;
      let scopesPushed = false;
      let rec = null;
      try {
        pushScopes();
        scopesPushed = customScopes;
        tex = device.createTexture({
          size: [w, h, 1],
          mipLevelCount: chain.length,
          format: v.info.wgpu,
          usage: WGPU_TEX_BINDING | WGPU_TEX_COPY_DST,
        });
        for (let lv = 0; lv < chain.length; lv++) {
          const m = chain[lv];
          queue.writeTexture(
            { texture: tex, mipLevel: lv },
            m.data,
            { bytesPerRow: m.w * v.info.bpp, rowsPerImage: m.h },
            { width: m.w, height: m.h, depthOrArrayLayers: 1 },
          );
        }
        view = tex.createView();
        rec = { tex, view, w, h, fmt, levels: chain.length };
        const old = wgpuGpu3dTextures.get(id);
        if (old && old.tex) { try { old.tex.destroy(); } catch {} }
        wgpuGpu3dTextures.set(id, rec);
        if (scopesPushed) {
          scopesPushed = false;
          wgpuGpu3dMadeWatch('texture', 3, wgpuGpu3dTextures, id, rec, tex);
        }
        return true;
      } catch (err) {
        if (tex) { try { tex.destroy(); } catch {} }
        H.log('invar webgpu gpu3d texture create error: ' + err);
        return false;
      } finally {
        if (scopesPushed) {
          scopesPushed = false;
          try { popScopesAll().catch(() => {}); } catch {}
        }
      }
    }

    function wgpuGpu3dTextureDestroy(id) {
      const tx = wgpuGpu3dTextures.get(id);
      if (!tx) return;
      wgpuGpu3dTextures.delete(id);
      if (tx.tex) { try { tx.tex.destroy(); } catch {} }
    }

    function stripWgslComments(src) {
      const norm = src
        .replace(/\r\n|[\r\u000b\u000c\u0085\u2028\u2029]/g, '\n')
        .replace(/[\u200e\u200f]/g, ' ');
      let out = '';
      let blockDepth = 0;
      for (let i = 0; i < norm.length; i++) {
        const ch = norm[i];
        const next = norm[i + 1];
        if (blockDepth > 0) {
          if (ch === '/' && next === '*') { blockDepth++; i++; }
          else if (ch === '*' && next === '/') { blockDepth--; i++; if (blockDepth === 0) out += ' '; }
          else if (ch === '\n') out += '\n';
          continue;
        }
        if (ch === '/' && next === '*') { blockDepth = 1; i++; continue; }
        if (ch === '/' && next === '/') {
          while (i < norm.length && norm[i] !== '\n') i++;
          out += '\n';
          continue;
        }
        out += ch;
      }
      return blockDepth === 0 ? out : null;
    }

    function extractWgslModuleScope(stripped) {
      if (stripped.indexOf('\x01') !== -1 || stripped.indexOf('\x02') !== -1) return null;
      const bodies = [];
      const parenStack = [];
      let top = '';
      let braceDepth = 0;
      let bodyStart = -1;
      for (let i = 0; i < stripped.length; i++) {
        const ch = stripped[i];
        if (ch === '{') {
          if (braceDepth === 0) {
            top += ' \x01' + bodies.length + '\x02';
            bodyStart = i + 1;
          }
          parenStack.push(0);
          braceDepth++;
        } else if (ch === '}') {
          braceDepth--;
          if (braceDepth < 0 || parenStack.pop() !== 0) return null;
          if (braceDepth === 0) {
            bodies.push(stripped.slice(bodyStart, i));
            bodyStart = -1;
            top += ';';
          }
        } else if (braceDepth === 0) {
          top += ch;
        } else if (ch === '(') {
          parenStack[parenStack.length - 1]++;
        } else if (ch === ')') {
          if (parenStack[parenStack.length - 1] > 0) parenStack[parenStack.length - 1]--;
          else return null;
        }
      }
      if (braceDepth !== 0 || parenStack.length !== 0) return null;
      const decls = [];
      let parenDepth = 0, start = 0;
      for (let i = 0; i < top.length; i++) {
        const ch = top[i];
        if (ch === '(') parenDepth++;
        else if (ch === ')') { if (parenDepth > 0) parenDepth--; else return null; }
        else if (ch === ';' && parenDepth === 0) {
          const d = top.slice(start, i).trim();
          if (d) decls.push(d);
          start = i + 1;
        }
      }
      if (parenDepth !== 0) return null;
      const tail = top.slice(start).trim();
      if (tail) decls.push(tail);
      return { decls, bodies };
    }

    function parseWgslLeadingAttrs(str) {
      const attrs = [];
      let pos = 0;
      while (pos < str.length) {
        while (pos < str.length && /\s/.test(str[pos])) pos++;
        if (str[pos] !== '@') break;
        pos++;
        const nm = /^[A-Za-z_][A-Za-z0-9_]*/.exec(str.slice(pos));
        if (!nm) return null;
        const name = nm[0];
        pos += name.length;
        let arg = null;
        let pws = pos;
        while (pws < str.length && /\s/.test(str[pws])) pws++;
        if (str[pws] === '(') {
          pos = pws + 1;
          const argStart = pos;
          let pd = 1;
          while (pos < str.length && pd > 0) {
            if (str[pos] === '(') pd++;
            else if (str[pos] === ')') pd--;
            pos++;
          }
          if (pd !== 0) return null;
          arg = str.slice(argStart, pos - 1).trim();
        }
        attrs.push({ name, arg });
      }
      return { attrs, rest: str.slice(pos).trim() };
    }

    function parseWgslModuleBindings(src) {
      const kinds = new Map();
      const uniformMinSizes = new Map();
      const failClosed = () => ({ kinds, uniformMinSizes: new Map() });
      try {
        const stripped = stripWgslComments(src);
        if (stripped === null) return failClosed();
        const mod = extractWgslModuleScope(stripped);
        if (!mod) return failClosed();

        const roundUp = (a, v) => (a > 1 ? Math.ceil(v / a) * a : v);
        const splitTopLevel = (text, sep) => {
          const out = [];
          let depthAngle = 0, depthParen = 0, start = 0;
          for (let i = 0; i < text.length; i++) {
            const ch = text[i];
            if (ch === '<') depthAngle++;
            else if (ch === '>') { if (depthAngle > 0) depthAngle--; }
            else if (ch === '(') depthParen++;
            else if (ch === ')') { if (depthParen > 0) depthParen--; }
            else if (ch === sep && depthAngle === 0 && depthParen === 0) {
              out.push(text.slice(start, i));
              start = i + 1;
            }
          }
          out.push(text.slice(start));
          return out;
        };

        const constExprs = new Map();
        const aliases = new Map();
        const structs = new Map();
        const seenModuleNames = new Map();
        const varDecls = [];
        const recordUnique = (map, key, val) => {
          if (seenModuleNames.has(key)) {
            const prevMap = seenModuleNames.get(key);
            if (prevMap) prevMap.set(key, null);
            map.set(key, null);
            seenModuleNames.set(key, null);
          } else {
            seenModuleNames.set(key, map);
            map.set(key, val);
          }
        };

        for (let i = 0; i < mod.decls.length; i++) {
          const parsed = parseWgslLeadingAttrs(mod.decls[i]);
          if (!parsed) {
            if (/\bvar\b/.test(mod.decls[i])) return failClosed();
            continue;
          }
          const rest = parsed.rest;
          let m;
          if ((m = /^const\s+([A-Za-z_][A-Za-z0-9_]*)\s*(?::\s*[^=;]+)?=\s*([\s\S]+)$/.exec(rest))) {
            recordUnique(constExprs, m[1], m[2].trim());
          } else if ((m = /^alias\s+([A-Za-z_][A-Za-z0-9_]*)\s*=\s*([\s\S]+)$/.exec(rest))) {
            recordUnique(aliases, m[1], m[2].trim());
          } else if ((m = /^struct\s+([A-Za-z_][A-Za-z0-9_]*)\s*\x01(\d+)\x02$/.exec(rest))) {
            recordUnique(structs, m[1], mod.bodies[Number(m[2])]);
          } else if (/^var(?:\s*<|\s+)/.test(rest)) {
            varDecls.push(parsed);
          }
        }

        const evalConstInt = (raw, visiting) => {
          const s = String(raw || '').trim();
          if (!s) return NaN;
          let pos = 0;
          const skipWs = () => { while (pos < s.length && /\s/.test(s[pos])) pos++; };
          const parseExpr = () => {
            let v = parseTerm();
            if (!Number.isSafeInteger(v)) return NaN;
            while (true) {
              skipWs();
              const ch = s[pos];
              if (ch !== '+' && ch !== '-') break;
              pos++;
              const r = parseTerm();
              if (!Number.isSafeInteger(r)) return NaN;
              v = ch === '+' ? v + r : v - r;
              if (!Number.isSafeInteger(v)) return NaN;
            }
            return v;
          };
          const parseTerm = () => {
            let v = parseUnary();
            if (!Number.isSafeInteger(v)) return NaN;
            while (true) {
              skipWs();
              const ch = s[pos];
              if (ch !== '*' && ch !== '/' && ch !== '%') break;
              pos++;
              const r = parseUnary();
              if (!Number.isSafeInteger(r)) return NaN;
              if ((ch === '/' || ch === '%') && r === 0) return NaN;
              v = ch === '*' ? v * r : ch === '/' ? Math.trunc(v / r) : v % r;
              if (!Number.isSafeInteger(v)) return NaN;
            }
            return v;
          };
          const parseUnary = () => {
            skipWs();
            if (s[pos] === '+') { pos++; return parseUnary(); }
            if (s[pos] === '-') { pos++; const v = parseUnary(); return Number.isSafeInteger(v) ? -v : NaN; }
            if (s[pos] === '(') {
              pos++;
              const v = parseExpr();
              skipWs();
              if (s[pos] !== ')') return NaN;
              pos++;
              return v;
            }
            const rest = s.slice(pos);
            let m;
            if ((m = /^(0[xX][0-9a-fA-F]+)(?:[ui]\b)?/.exec(rest))) {
              if (rest[m[0].length] === '.') return NaN;
              pos += m[0].length;
              const v = parseInt(m[1], 16);
              return Number.isSafeInteger(v) ? v : NaN;
            }
            if ((m = /^(\d+)(?:[ui]\b)?/.exec(rest))) {
              if (rest[m[0].length] === '.') return NaN;
              pos += m[0].length;
              const v = parseInt(m[1], 10);
              return Number.isSafeInteger(v) ? v : NaN;
            }
            if ((m = /^([A-Za-z_][A-Za-z0-9_]*)/.exec(rest))) {
              const name = m[1];
              pos += name.length;
              skipWs();
              if (s[pos] === '(' || !constExprs.has(name) || constExprs.get(name) === null || visiting.has(name)) return NaN;
              visiting.add(name);
              const v = evalConstInt(constExprs.get(name), visiting);
              visiting.delete(name);
              return v;
            }
            return NaN;
          };
          const out = parseExpr();
          skipWs();
          return pos === s.length && Number.isSafeInteger(out) ? out : NaN;
        };

        const layoutCache = new Map();
        const typeLayout = (rawType, visiting) => {
          const t = String(rawType || '').replace(/\s+/g, '');
          if (!t) return null;
          if (layoutCache.has(t)) return layoutCache.get(t);
          if (aliases.has(t)) {
            const target = aliases.get(t);
            if (target === null || visiting.has('a:' + t)) return null;
            visiting.add('a:' + t);
            const res = typeLayout(target, visiting);
            visiting.delete('a:' + t);
            if (res) layoutCache.set(t, res);
            return res;
          }
          let res = null;
          if (t === 'f32' || t === 'i32' || t === 'u32') res = { align: 4, size: 4 };
          else if (t === 'f16') res = { align: 2, size: 2 };
          else {
            let m;
            if ((m = /^vec([234])([fiuh])$/.exec(t))) {
              const n = Number(m[1]);
              const s = m[2] === 'h' ? 2 : 4;
              res = { align: (n === 2 ? 2 : 4) * s, size: n * s };
            } else if ((m = /^vec([234])<([fiu]32|f16)>$/.exec(t))) {
              const n = Number(m[1]);
              const s = m[2] === 'f16' ? 2 : 4;
              res = { align: (n === 2 ? 2 : 4) * s, size: n * s };
            } else if ((m = /^mat([234])x([234])([fh])$/.exec(t))) {
              const c = Number(m[1]), r = Number(m[2]);
              const s = m[3] === 'h' ? 2 : 4;
              const colAlign = (r === 2 ? 2 : 4) * s;
              res = { align: colAlign, size: c * roundUp(colAlign, r * s) };
            } else if ((m = /^mat([234])x([234])<(f32|f16)>$/.exec(t))) {
              const c = Number(m[1]), r = Number(m[2]);
              const s = m[3] === 'f16' ? 2 : 4;
              const colAlign = (r === 2 ? 2 : 4) * s;
              res = { align: colAlign, size: c * roundUp(colAlign, r * s) };
            } else if (t.startsWith('array<') && t.endsWith('>')) {
              const inner = t.slice(6, -1);
              const parts = splitTopLevel(inner, ',');
              if (parts.length !== 2) return null;
              const cnt = evalConstInt(parts[1], new Set());
              if (!(cnt > 0)) return null;
              const elem = typeLayout(parts[0], visiting);
              if (!elem) return null;
              const stride = roundUp(elem.align, elem.size);
              res = { align: elem.align, size: cnt * stride };
            } else if (structs.has(t)) {
              const body = structs.get(t);
              if (body === null || visiting.has('s:' + t)) return null;
              visiting.add('s:' + t);
              const members = splitTopLevel(body, ',');
              let offset = 0;
              let maxAlign = 1;
              let ok = true;
              for (let i = 0; i < members.length; i++) {
                const raw = members[i].trim();
                if (!raw) continue;
                const mp = parseWgslLeadingAttrs(raw);
                if (!mp) { ok = false; break; }
                let alignOv = null;
                let sizeOv = null;
                for (let j = 0; j < mp.attrs.length; j++) {
                  const at = mp.attrs[j];
                  if (at.name === 'align') {
                    const v = evalConstInt(at.arg, new Set());
                    if (!(v > 0) || (v & (v - 1)) !== 0 || alignOv !== null) { ok = false; break; }
                    alignOv = v;
                  } else if (at.name === 'size') {
                    const v = evalConstInt(at.arg, new Set());
                    if (!(v > 0) || sizeOv !== null) { ok = false; break; }
                    sizeOv = v;
                  }
                }
                if (!ok) break;
                const fm = /^[A-Za-z_][A-Za-z0-9_]*\s*:\s*(.+)$/.exec(mp.rest);
                if (!fm) { ok = false; break; }
                const ml = typeLayout(fm[1], visiting);
                if (!ml) { ok = false; break; }
                const mAlign = alignOv !== null ? alignOv : ml.align;
                if (mAlign < ml.align) { ok = false; break; }
                const mSize = sizeOv !== null ? sizeOv : ml.size;
                if (mSize < ml.size) { ok = false; break; }
                offset = roundUp(mAlign, offset) + mSize;
                if (mAlign > maxAlign) maxAlign = mAlign;
              }
              visiting.delete('s:' + t);
              if (ok && offset > 0) res = { align: maxAlign, size: roundUp(maxAlign, offset) };
            }
          }
          if (res) layoutCache.set(t, res);
          return res;
        };

        const ambiguousKinds = new Set();
        for (let i = 0; i < varDecls.length; i++) {
          const { attrs, rest } = varDecls[i];
          const vm = /^var(?:\s*<\s*([^>]+?)\s*>)?\s+[A-Za-z_][A-Za-z0-9_]*\s*:\s*([\s\S]+)$/.exec(rest);
          const isUniform = vm ? !!(vm[1] && vm[1].split(',')[0].trim() === 'uniform') : /^var\s*<\s*uniform\b/.test(rest);
          if (!vm) {
            if (isUniform) return failClosed();
            continue;
          }
          let groupAttr = null, bindingAttr = null, dupAttr = false;
          for (let j = 0; j < attrs.length; j++) {
            const at = attrs[j];
            if (at.name === 'group') { if (groupAttr) dupAttr = true; else groupAttr = at; }
            else if (at.name === 'binding') { if (bindingAttr) dupAttr = true; else bindingAttr = at; }
          }
          if (dupAttr || (!!groupAttr !== !!bindingAttr)) {
            if (isUniform) return failClosed();
            continue;
          }
          if (!groupAttr) continue;
          const group = evalConstInt(groupAttr.arg, new Set());
          if (!Number.isSafeInteger(group)) {
            if (isUniform) return failClosed();
            continue;
          }
          if (group !== 0) continue;
          const binding = evalConstInt(bindingAttr.arg, new Set());
          if (!Number.isSafeInteger(binding) || binding < 0) {
            if (isUniform) return failClosed();
            continue;
          }
          if (ambiguousKinds.has(binding) || kinds.has(binding)) {
            ambiguousKinds.add(binding);
            kinds.delete(binding);
          } else {
            kinds.set(binding, vm[2].replace(/\s+/g, ''));
          }
          if (isUniform) {
            if (ambiguousKinds.has(binding) || uniformMinSizes.has(binding)) {
              uniformMinSizes.set(binding, 0);
            } else {
              const layout = typeLayout(vm[2], new Set());
              uniformMinSizes.set(binding, layout && layout.size > 0 ? layout.size : 0);
            }
          } else if (ambiguousKinds.has(binding) && uniformMinSizes.has(binding)) {
            uniformMinSizes.set(binding, 0);
          }
        }
      } catch {
        return failClosed();
      }
      return { kinds, uniformMinSizes };
    }

    function wgpuGpu3dSealBatchGroup(gid) {
      if (!(gid > 0)) return;
      const batch = wgpuGpu3dBatchGroups.get(gid);
      wgpuGpu3dBatchGroups.delete(gid);
      if (!batch) return;
      batch.sealed = true;
      if (batch.pendingChecks <= 0) {
        batch.settled = true;
        if (!batch.failed) batch.entries = null;
      }
    }

    function wgpuGpu3dBatchGroupSet(groupId) {
      const gid = groupId | 0;
      if (gid <= 0) {
        const prevGid = wgpuGpu3dActiveBatchGroup;
        wgpuGpu3dActiveBatchGroup = 0;
        wgpuGpu3dSealBatchGroup(prevGid);
        return;
      }
      if (wgpuGpu3dActiveBatchGroup > 0 && wgpuGpu3dActiveBatchGroup !== gid) {
        wgpuGpu3dSealBatchGroup(wgpuGpu3dActiveBatchGroup);
      }
      wgpuGpu3dActiveBatchGroup = gid;
      if (!wgpuGpu3dBatchGroups.has(gid)) {
        wgpuGpu3dBatchGroups.set(gid, wgpuGpu3dNewBatch(false));
      }
    }

    function wgpuGpu3dFailBatch(batch, reason) {
      if (!batch || batch.failed) return;
      batch.failed = true;
      if (batch.sealed && batch.pendingChecks <= 0) batch.settled = true;
      if (B.deviceGen !== batch.gen || wgpuGpu3dResetGen !== batch.resetGen) {
        batch.entries = null;
        return;
      }
      const entries = batch.entries;
      batch.entries = null;
      if (entries) {
        for (let i = entries.length - 1; i >= 0; i--) {
          const e = entries[i];
          e.rec.failed = true;
          e.rec.pipe = null;
          if (wgpuGpu3dPipelines.get(e.id) === e.rec) {
            if (e.prev !== undefined) wgpuGpu3dPipelines.set(e.id, e.prev);
            else wgpuGpu3dPipelines.delete(e.id);
          }
        }
      }
      H.log('invar webgpu gpu3d pipeline batch rolled back: ' + reason);
      H.requestFrame();
    }

    function wgpuGpu3dFinishBatchCheck(batch) {
      batch.pendingChecks--;
      if (batch.sealed && batch.pendingChecks <= 0) {
        batch.settled = true;
        if (!batch.failed) batch.entries = null;
        H.requestFrame();
      }
    }

    function wgpuGpu3dCompilePipeline(desc, idForLabel, batch) {
      if (!desc.wgslSrc) return null;
      const limits = (st.device && st.device.limits) || {};
      const maxStride = limits.maxVertexBufferArrayStride || 2048;
      const maxAttrs = limits.maxVertexAttributes || 16;
      const maxBufs = limits.maxVertexBuffers || 8;
      const depthOnly = desc.colorFormat === 5;
      if (depthOnly && (!desc.hasDepth || desc.sampleCount !== 1)) return null;
      if (desc.colorFormat === 3 && st.customF16Ok === false) return null;
      if (desc.streams.length > maxBufs || desc.attrs.length > maxAttrs) return null;
      for (let s = 0; s < desc.streams.length; s++) {
        const stDesc = desc.streams[s];
        if (stDesc.stride > maxStride || (stDesc.stride % 4) !== 0) return null;
        for (let a = 0; a < stDesc.attrs.length; a++) {
          if ((stDesc.attrs[a].offset % 4) !== 0) return null;
        }
      }

      const { kinds, uniformMinSizes } = parseWgslModuleBindings(desc.wgslSrc);
      const texSlots = new Map();
      const sampSlots = new Map();
      const sampUsedByDepth = new Set();
      const sampUsedByColor = new Set();
      for (const tb of desc.textureBindings) {
        const tKind = kinds.get(16 + tb.texSlot) || 'texture_2d<f32>';
        const isDepth = tKind.startsWith('texture_depth_');
        texSlots.set(tb.texSlot, isDepth ? 'depth' : tKind.includes('<u32>') ? 'uint' : tKind.includes('<i32>') ? 'sint' : 'float');
        const sKind = kinds.get(32 + tb.sampSlot) || 'sampler';
        if (sKind === 'sampler_comparison') {
          sampSlots.set(tb.sampSlot, 'comparison');
        } else {
          if (isDepth) sampUsedByDepth.add(tb.sampSlot);
          else sampUsedByColor.add(tb.sampSlot);
          if (!sampSlots.has(tb.sampSlot)) sampSlots.set(tb.sampSlot, 'filtering');
        }
      }
      for (const ss of sampUsedByDepth) {
        if (!sampUsedByColor.has(ss) && sampSlots.get(ss) !== 'comparison') sampSlots.set(ss, 'non-filtering');
      }

      const hasFrag = !depthOnly || !!desc.wgslFs;
      const bglEntries = [];
      const vis = hasFrag ? (WGPU_STAGE_VERT | WGPU_STAGE_FRAG) : WGPU_STAGE_VERT;
      let unverifiedUniform = false;
      for (const ub of desc.uniformBlocks) {
        const minBytes = uniformMinSizes.get(ub.slot) || 0;
        if (minBytes > 0) {
          // WebGPU requires uniform minBindingSize to be at least the 16-byte-padded struct size;
          // passing it lets createRenderPipeline reject any underestimate mathematically.
          const minBind = Math.ceil(minBytes / 16) * 16;
          bglEntries.push({ binding: ub.slot, visibility: vis, buffer: { type: 'uniform', minBindingSize: minBind } });
        } else {
          unverifiedUniform = true;
          bglEntries.push({ binding: ub.slot, visibility: vis, buffer: { type: 'uniform' } });
        }
      }
      for (const [ts, sampleType] of texSlots) {
        bglEntries.push({ binding: 16 + ts, visibility: vis, texture: { sampleType, viewDimension: '2d' } });
      }
      for (const [ss, sampType] of sampSlots) {
        bglEntries.push({ binding: 32 + ss, visibility: vis, sampler: { type: sampType } });
      }

      const buffers = desc.streams.map((stDesc) => ({
        arrayStride: stDesc.stride,
        stepMode: stDesc.stepMode === 1 ? 'instance' : 'vertex',
        attributes: stDesc.attrs.map((at) => ({
          shaderLocation: at.location,
          format: WGPU_G3D_VFMT[at.format],
          offset: at.offset,
        })),
      }));

      const targets = depthOnly ? [] : (() => {
        const target = { format: desc.colorFormat === 3 ? 'rgba16float' : 'rgba8unorm' };
        if (desc.blendEnabled) {
          const opRgb = WGPU_G3D_BLEND_OP[desc.opRgb];
          const opAlpha = WGPU_G3D_BLEND_OP[desc.opAlpha];
          const isMinMaxRgb = opRgb === 'min' || opRgb === 'max';
          const isMinMaxA = opAlpha === 'min' || opAlpha === 'max';
          target.blend = {
            color: {
              operation: opRgb,
              srcFactor: isMinMaxRgb ? 'one' : WGPU_G3D_BLEND_FAC[desc.srcRgb],
              dstFactor: isMinMaxRgb ? 'one' : WGPU_G3D_BLEND_FAC[desc.dstRgb],
            },
            alpha: {
              operation: opAlpha,
              srcFactor: isMinMaxA ? 'one' : WGPU_G3D_BLEND_FAC[desc.srcAlpha],
              dstFactor: isMinMaxA ? 'one' : WGPU_G3D_BLEND_FAC[desc.dstAlpha],
            },
          };
        }
        return [target];
      })();

      const pipeDesc = {
        label: 'invar-gpu3d-' + idForLabel,
        vertex: {
          module: null,
          entryPoint: desc.wgslVs || 'vs_main',
          buffers,
        },
        primitive: {
          topology: WGPU_G3D_TOP[desc.topology],
          cullMode: WGPU_G3D_CULL[desc.cullMode],
          frontFace: desc.frontFace === 1 ? 'cw' : 'ccw',
        },
        multisample: { count: desc.sampleCount },
      };
      if (hasFrag) {
        pipeDesc.fragment = {
          module: null,
          entryPoint: desc.wgslFs || 'fs_main',
          targets,
        };
      }
      if (desc.hasDepth) {
        const ds = {
          format: 'depth32float',
          depthWriteEnabled: !!desc.depthWrite,
          depthCompare: desc.depthTest ? WGPU_G3D_CMP[desc.depthCompare] : 'always',
        };
        if (desc.polygonOffsetEnabled && desc.topology === 0) {
          ds.depthBias = Math.trunc(desc.polygonOffsetUnits);
          ds.depthBiasSlopeScale = desc.polygonOffsetFactor;
        }
        pipeDesc.depthStencil = ds;
      }

      const rec = { id: idForLabel, gen: B.deviceGen, resetGen: wgpuGpu3dResetGen, desc, bgl: null, pipe: null, mod: null, pipeDescBase: null, failed: false, texSlots, sampSlots, uniformMinSizes, unverifiedUniform, batch, variants: null };
      const onCompileFailure = (kind, msg) => {
        if (B.deviceGen !== rec.gen || wgpuGpu3dResetGen !== rec.resetGen) return;
        wgpuGpu3dFailBatch(batch, 'pipe ' + rec.id + ' ' + kind + ': ' + msg);
      };
      let scopesPushed = false;
      try {
        pushScopes();
        scopesPushed = customScopes;
        const bgl = device.createBindGroupLayout({ entries: bglEntries });
        const layout = device.createPipelineLayout({ bindGroupLayouts: [bgl] });
        const mod = device.createShaderModule({ label: 'invar-gpu3d-mod-' + idForLabel, code: desc.wgslSrc });
        pipeDesc.layout = layout;
        pipeDesc.vertex.module = mod;
        if (pipeDesc.fragment) pipeDesc.fragment.module = mod;
        rec.bgl = bgl;
        rec.mod = mod;
        rec.pipeDescBase = pipeDesc;
        let shaderSaid = Promise.resolve();
        if (typeof mod.getCompilationInfo === 'function') {
          batch.pendingChecks++;
          shaderSaid = mod.getCompilationInfo().then((info) => {
            const errs = info && Array.isArray(info.messages) ? info.messages.filter((m) => m && m.type === 'error') : [];
            if (errs.length > 0) {
              onCompileFailure('WGSL error', errs.map((m) => `${m.lineNum}:${m.linePos} ${m.message}`).join('; '));
            }
            wgpuGpu3dFinishBatchCheck(batch);
          }, (err) => {
            if (!st.lost) onCompileFailure('WGSL compilationInfo rejected', err);
            wgpuGpu3dFinishBatchCheck(batch);
          });
        }
        // (a shot's frames are drawn with what is there: the call that asks makes it, checked after)
        if (shotAt >= 0 || globalThis.__mbrender || typeof device.createRenderPipelineAsync !== 'function') {
          rec.pipe = device.createRenderPipeline(pipeDesc);
        } else {
          batch.pendingChecks++;
          batch.compiling = true;
          device.createRenderPipelineAsync(pipeDesc).then((pipe) => {
            rec.pipe = pipe;
            wgpuGpu3dFinishBatchCheck(batch);
          }, (err) => shaderSaid.then(() => {  // (what is wrong with the shader said first: this only says that it is)
            onCompileFailure('pipeline error', (err && err.message) || err);
            wgpuGpu3dFinishBatchCheck(batch);
          }));
        }
      } catch (err) {
        H.log('invar webgpu gpu3d pipeline create error: ' + err);
        rec.failed = true;
        rec.pipe = null;
      }
      if (scopesPushed) {
        batch.pendingChecks++;
        popScopesAll().then((errs) => {
          const hit = errs.find(Boolean);
          if (hit) {
            onCompileFailure('pipeline scope error', hit.message || hit);
          }
          wgpuGpu3dFinishBatchCheck(batch);
        }, (err) => {
          if (!st.lost) onCompileFailure('pipeline scope rejected', err);
          wgpuGpu3dFinishBatchCheck(batch);
        });
      }
      return rec.failed ? null : rec;
    }

    // Of the pipeline as it was asked for. 1: can be drawn with. 0: it, or another of its batch, is still compiled.
    // -1: failed, released, or never made.
    function wgpuGpu3dBaseStatus(id) {
      const rec = wgpuGpu3dPipelines.get(id);
      if (!rec || rec.failed || rec.gen !== B.deviceGen || rec.resetGen !== wgpuGpu3dResetGen) return -1;
      if (rec.batch.compiling && !rec.batch.settled) return 0;
      return rec.pipe ? 1 : -1;
    }

    // What the app is told: 0 again too while a variant a pass asked for is compiled (it drew nothing, and is run again).
    function wgpuGpu3dPipelineStatus(id) {
      const status = wgpuGpu3dBaseStatus(id);
      const variants = status === 1 ? wgpuGpu3dPipelines.get(id).variants : null;
      if (variants) for (const v of variants.values()) if (v.compiling) return 0;
      return status;
    }

    function wgpuGpu3dPipelineCreate(id, bytes) {
      if (st.lost || id <= 0) return false;
      const desc = parseGpu3dPipelineDesc(bytes);
      if (!desc) return false;
      return wgpuGpu3dBatchStart([id], [desc], wgpuGpu3dNewBatch(true));
    }

    function wgpuGpu3dNewBatch(sealed) {
      return {
        failed: false,
        settled: false,
        sealed,
        compiling: false,  // asked for with createRenderPipelineAsync: not to be drawn with before it is settled
        pendingChecks: 0,
        entries: [],
        gen: B.deviceGen,
        resetGen: wgpuGpu3dResetGen,
      };
    }

    function wgpuGpu3dPipelinesCreate(ids, frameBytes) {
      if (st.lost) return false;
      const gid = wgpuGpu3dActiveBatchGroup;
      const groupBatch = gid > 0 ? (wgpuGpu3dBatchGroups.get(gid) || null) : null;
      if (groupBatch && (groupBatch.failed || groupBatch.gen !== B.deviceGen || groupBatch.resetGen !== wgpuGpu3dResetGen)) {
        return false;
      }
      const descs = parseGpu3dBatchFrame(ids, frameBytes);
      if (!descs) {
        if (groupBatch) wgpuGpu3dFailBatch(groupBatch, 'invalid batch frame');
        return false;
      }
      if (descs.length === 0) return true;
      return wgpuGpu3dBatchStart(ids, descs, groupBatch || wgpuGpu3dNewBatch(true));
    }

    function wgpuGpu3dBatchStart(ids, descs, batch) {
      const groupBatch = batch.sealed ? null : batch;
      // Reject overlapping IDs while an earlier batch for that ID is still validating asynchronously.
      for (let i = 0; i < descs.length; i++) {
        const id = ids[i] | 0;
        const prev = wgpuGpu3dPipelines.get(id);
        if (prev && prev.batch && prev.batch !== batch && !prev.batch.settled) {
          if (groupBatch) wgpuGpu3dFailBatch(groupBatch, 'overlapping pending pipeline id ' + id);
          return false;
        }
      }
      const chunkEntries = [];
      for (let i = 0; i < descs.length; i++) {
        const id = ids[i] | 0;
        const prev = wgpuGpu3dPipelines.has(id) ? wgpuGpu3dPipelines.get(id) : undefined;
        const rec = wgpuGpu3dCompilePipeline(descs[i], id, batch);
        if (!rec) {
          for (let j = 0; j < chunkEntries.length; j++) {
            chunkEntries[j].rec.failed = true;
            chunkEntries[j].rec.pipe = null;
          }
          if (groupBatch) {
            wgpuGpu3dFailBatch(groupBatch, 'pipe ' + id + ' synchronous create failed');
          } else {
            batch.failed = true;
            if (batch.sealed && batch.pendingChecks <= 0) batch.settled = true;
            batch.entries = null;
          }
          return false;
        }
        chunkEntries.push({ id, rec, prev });
      }
      if (!batch.entries) batch.entries = [];
      for (let i = 0; i < chunkEntries.length; i++) {
        const e = chunkEntries[i];
        batch.entries.push(e);
        wgpuGpu3dPipelines.set(e.id, e.rec);
      }
      if (batch.sealed && batch.pendingChecks <= 0 && !batch.failed) {
        batch.settled = true;
        batch.entries = null;
      }
      return true;
    }

    function wgpuGpu3dPipelineDestroy(id) {
      wgpuGpu3dPipelines.delete(id);
    }

    function wgpuGpu3dEnsureAttachments(L, w, h, format, hasDepth, sampleCount, wantResolveDepth, depthOnly) {
      if (!depthOnly && !hasDepth && sampleCount === 1) {
        wgpuGpu3dDestroyAttachments(L);
        return true;
      }
      const g3 = L.gpu3dWgpu;
      if (g3 && g3.w === w && g3.h === h && g3.format === format && !!g3.depthOnly === !!depthOnly &&
          g3.colorTex === (depthOnly ? null : L.wgpuTex) &&
          g3.hasDepth === hasDepth && g3.sampleCount === sampleCount &&
          (!hasDepth || sampleCount !== 4 || !!g3.resolvedDepthTex === wantResolveDepth)) {
        return true;
      }
      wgpuGpu3dDestroyAttachments(L);
      const out = {
        w, h, format, depthOnly: !!depthOnly, colorTex: depthOnly ? null : L.wgpuTex, mips: L.mips || 1, hasDepth, sampleCount,
        depthTex: null, depthView: null,
        msaaColorTex: null, msaaColorView: null,
        msaaDepthTex: null, msaaDepthView: null,
        resolvedDepthTex: null, resolvedDepthView: null,
      };
      try {
        if (depthOnly) {
          out.depthTex = device.createTexture({ size: [w, h, 1], sampleCount: 1, format: 'depth32float', usage: WGPU_TEX_RENDER | WGPU_TEX_BINDING });
          out.depthView = out.depthTex.createView({ aspect: 'depth-only' });
        } else if (sampleCount === 4) {
          out.msaaColorTex = device.createTexture({ size: [w, h, 1], sampleCount: 4, format, usage: WGPU_TEX_RENDER });
          out.msaaColorView = out.msaaColorTex.createView();
          if (hasDepth) {
            out.msaaDepthTex = device.createTexture({ size: [w, h, 1], sampleCount: 4, format: 'depth32float', usage: WGPU_TEX_RENDER | WGPU_TEX_BINDING });
            out.msaaDepthView = out.msaaDepthTex.createView({ aspect: 'depth-only' });
            if (wantResolveDepth) {
              out.resolvedDepthTex = device.createTexture({ size: [w, h, 1], sampleCount: 1, format: 'depth32float', usage: WGPU_TEX_RENDER | WGPU_TEX_BINDING });
              out.resolvedDepthView = out.resolvedDepthTex.createView({ aspect: 'depth-only' });
            }
          }
        } else if (hasDepth) {
          out.depthTex = device.createTexture({ size: [w, h, 1], sampleCount: 1, format: 'depth32float', usage: WGPU_TEX_RENDER | WGPU_TEX_BINDING });
          out.depthView = out.depthTex.createView({ aspect: 'depth-only' });
        }
      } catch (err) {
        H.log('invar webgpu gpu3d attachment alloc error: ' + err);
        L.gpu3dWgpu = out;
        wgpuGpu3dDestroyAttachments(L);
        return false;
      }
      L.gpu3dWgpu = out;
      return true;
    }

    function wgpuGpu3dPassRun(targetLayerId, physW, physH, targetFlags, passBytes) {
      if (targetLayerId <= 0 || targetLayerId >= (LAYER_DEPTH_TEX - LAYER_TEX)) return false;
      const depthOnly = (targetFlags & GPU3D_TARGET_DEPTH_ONLY) !== 0;
      let retiredPrev = null;
      const invalidateTarget = () => {
        const curL = layers.get(targetLayerId);
        if (curL && curL !== retiredPrev && !!curL.depthOnly === depthOnly) wgpuGpu3dDestroyAttachments(curL);
      };
      const fail = () => { invalidateTarget(); return false; };
      if (st.lost || physW <= 0 || physH <= 0) return fail();
      const maxDim = (st.device.limits && st.device.limits.maxTextureDimension2D) || 8192;
      if (physW > maxDim || physH > maxDim) return fail();
      const wantF16 = (targetFlags & GPU3D_TARGET_FLOAT16) !== 0;
      const hasDepth = (targetFlags & GPU3D_TARGET_DEPTH) !== 0;
      const sampleCount = (targetFlags & GPU3D_TARGET_MSAA_4X) !== 0 ? 4 : 1;
      const mipmaps = (targetFlags & GPU3D_TARGET_MIPMAPS) !== 0;
      if (depthOnly && targetFlags !== (GPU3D_TARGET_DEPTH_ONLY | GPU3D_TARGET_DEPTH)) return fail();
      const caps = wgpuGpu3dCaps();
      if (sampleCount === 4 && !(caps & GPU3D_CAP_MSAA_4X)) return fail();
      if (wantF16 && !(caps & GPU3D_CAP_FLOAT_TARGETS)) return fail();
      if (wantF16 && sampleCount === 4 && !(caps & GPU3D_CAP_FLOAT_MSAA)) return fail();
      const resolveDepthOk = (caps & GPU3D_CAP_DEPTH_RESOLVE_4X) !== 0;

      const pass = parseGpu3dPass(passBytes, physW, physH, targetLayerId, hasDepth, sampleCount, caps, depthOnly);
      if (!pass) return fail();

      const format = depthOnly ? 'depth32float' : (wantF16 ? 'rgba16float' : 'rgba8unorm');
      const mips = mipmaps ? mipCount(physW, physH) : 1;
      let prevL = layers.get(targetLayerId);
      let L = prevL;
      const needNew = depthOnly
        ? (!L || !L.depthOnly || L.w !== physW || L.h !== physH)
        : (!L || L.depthOnly || !L.wgpuTex || L.w !== physW || L.h !== physH || !!L.isF16 !== wantF16 || !!L.mipmaps !== mipmaps || (L.mips || 1) !== mips);

      // Pre-validate every draw, binding, index bounds, and sampled depth texture before touching target layer.
      const resolvedDraws = [];
      let waits = false;
      for (let d = 0; d < pass.draws.length; d++) {
        const dr = pass.draws[d];
        const rec = wgpuGpu3dPipelines.get(dr.pipeId);
        const status = wgpuGpu3dBaseStatus(dr.pipeId);
        if (status < 0) return fail();
        if (status === 0) waits = true;
        const pd = rec.desc;
        if ((pd.colorFormat === 5) !== depthOnly || (!depthOnly && (pd.colorFormat === 3) !== wantF16) || pd.hasDepth !== hasDepth || pd.sampleCount !== sampleCount) return fail();
        if (dr.vbIds.length < pd.streams.length) return fail();
        const vbs = [];
        for (let k = 0; k < pd.streams.length; k++) {
          const b = wgpuGpu3dBuffers.get(dr.vbIds[k]);
          if (!b || !b.buf || b.usage !== 0) return fail();
          vbs.push(b);
        }
        let ib = null;
        if (dr.ibId > 0) {
          ib = wgpuGpu3dBuffers.get(dr.ibId);
          if (!ib || !ib.buf || ib.usage !== (dr.ibU32 ? 2 : 1)) return fail();
          if (dr.count > 0 && dr.instCount > 0) {
            const idxSize = dr.ibU32 ? 4 : 2;
            const ibOffset = dr.first * idxSize;
            const ibBytes = dr.count * idxSize;
            if (ibOffset < 0 || ibBytes < 0 || ibOffset > ib.byteLen || ibBytes > ib.byteLen - ibOffset) return fail();
          }
        }
        const uMap = new Map();
        for (const u of dr.uniforms) {
          const ub = wgpuGpu3dBuffers.get(u.bufId);
          if (!ub || !ub.buf || ub.usage !== 3 || !(ub.byteLen > 0) || !(ub.allocSize > 0)) return fail();
          uMap.set(u.slot, ub);
        }
        const tMap = new Map();
        const sMap = new Map();
        const sIdMap = new Map();
        for (const te of dr.textures) {
          const samp = wgpuGpu3dSamplers.get(te.sid);
          if (!samp || !samp.samp) return fail();
          if (sIdMap.has(te.sslot) && sIdMap.get(te.sslot) !== te.sid) return fail();
          tMap.set(te.tslot, te);
          sIdMap.set(te.sslot, te.sid);
          sMap.set(te.sslot, samp);
        }
        const bgPlan = [];
        if (hasDepth && rec.unverifiedUniform) return fail();
        for (const ub of pd.uniformBlocks) {
          const buf = uMap.get(ub.slot);
          if (!buf) return fail();
          const minBytes = (rec.uniformMinSizes && rec.uniformMinSizes.get(ub.slot)) || 0;
          if (minBytes > 0 && buf.byteLen < minBytes) return fail();
          bgPlan.push({ kind: 'buf', binding: ub.slot, buf: buf.buf });
        }
        for (const [ts] of rec.texSlots) {
          const te = tMap.get(ts);
          if (!te) return fail();
          bgPlan.push({ kind: 'tex', binding: 16 + ts, tid: te.tid });
        }
        for (const [ss] of rec.sampSlots) {
          const samp = sMap.get(ss);
          if (!samp) return fail();
          bgPlan.push({ kind: 'samp', binding: 32 + ss, samp: samp.samp });
        }
        resolvedDraws.push({ dr, rec, vbs, ib, bgPlan, sMap });
      }

      // Resolve sampled texture views (checking depth metadata & guarding against self-sampling).
      for (const rd of resolvedDraws) {
        let unfiltMask = 0;
        let nfSampMask = 0;
        const sMap = rd.sMap;
        for (const entry of rd.bgPlan) {
          if (entry.kind !== 'tex') continue;
          if (entry.tid >= GPU3D_TEX_BASE) {
            if (entry.tid === GPU3D_TEX_BASE || entry.tid >= GPU3D_TEX_BASE + GPU3D_TEX_MAX_ID + 1) return fail();
            const tx = wgpuGpu3dTextures.get(entry.tid - GPU3D_TEX_BASE);
            if (!tx || !tx.view) return fail();
            entry.view = tx.view;
            if (tx.fmt === 6) {
              const tslot = entry.binding - 16;
              for (const tb of rd.rec.desc.textureBindings) {
                if (tb.texSlot !== tslot) continue;
                const samp = sMap.get(tb.sampSlot);
                if (!samp || samp.compare || !samp.nearest) return fail();
                if (!hasFloat32Filterable) {
                  unfiltMask |= (1 << tb.texSlot);
                  nfSampMask |= (1 << tb.sampSlot);
                }
              }
            }
          } else if (entry.tid >= LAYER_DEPTH_TEX) {
            const srcLid = entry.tid - LAYER_DEPTH_TEX;
            const srcL = layers.get(srcLid);
            const sg = srcL && srcL.gpu3dWgpu;
            const srcMatch = sg && sg.depthOnly
              ? (srcL.depthOnly && sg.colorTex === null && srcL.wgpuTex === null && sg.w === srcL.w && sg.h === srcL.h)
              : (sg && sg.colorTex === srcL.wgpuTex && sg.w === srcL.w && sg.h === srcL.h && sg.mips === (srcL.mips || 1));
            if (!srcL || !sg || !sg.hasDepth || !srcMatch) {
              if (srcL) wgpuGpu3dDestroyAttachments(srcL);
              return fail();
            }
            if (sg.sampleCount === 4) {
              if (!resolveDepthOk || !sg.resolvedDepthView) return fail();
              entry.view = sg.resolvedDepthView;
            } else {
              if (!sg.depthView) return fail();
              entry.view = sg.depthView;
            }
            const tslot = entry.binding - 16;
            if (rd.rec.texSlots.get(tslot) === 'float') {
              for (const tb of rd.rec.desc.textureBindings) {
                if (tb.texSlot !== tslot) continue;
                const samp = sMap.get(tb.sampSlot);
                if (!samp || samp.compare || !samp.nearest) return fail();
                unfiltMask |= (1 << tb.texSlot);
                nfSampMask |= (1 << tb.sampSlot);
              }
            }
          } else {
            const src = texSourceOf(entry.tid);
            if (!src || !src.wgpuView || (L && src.wgpuTex && src.wgpuTex === L.wgpuTex)) return fail();
            entry.src = src;
          }
        }
        rd.bgl = rd.rec.bgl;
        rd.pipe = rd.rec.pipe;
        // (not while the pipeline itself is compiled: this comes after it)
        if (unfiltMask !== 0 && wgpuGpu3dBaseStatus(rd.dr.pipeId) === 1) {
          for (const tb of rd.rec.desc.textureBindings) {
            if ((nfSampMask & (1 << tb.sampSlot)) !== 0) {
              const samp = sMap.get(tb.sampSlot);
              if (!samp || samp.compare || !samp.nearest) return fail();
            }
          }
          const key = unfiltMask + ':' + nfSampMask;
          if (!rd.rec.variants) rd.rec.variants = new Map();
          let v = rd.rec.variants.get(key);
          if (!v) {
            if (!rd.rec.mod || !rd.rec.pipeDescBase) return fail();
            const vis = WGPU_STAGE_VERT | WGPU_STAGE_FRAG;
            const entries = [];
            for (const ub of rd.rec.desc.uniformBlocks) {
              const minBytes = (rd.rec.uniformMinSizes && rd.rec.uniformMinSizes.get(ub.slot)) || 0;
              if (minBytes > 0) {
                entries.push({ binding: ub.slot, visibility: vis, buffer: { type: 'uniform', minBindingSize: Math.ceil(minBytes / 16) * 16 } });
              } else {
                entries.push({ binding: ub.slot, visibility: vis, buffer: { type: 'uniform' } });
              }
            }
            for (const [ts, stype] of rd.rec.texSlots) {
              const effType = ((unfiltMask & (1 << ts)) !== 0) ? 'unfilterable-float' : stype;
              entries.push({ binding: 16 + ts, visibility: vis, texture: { sampleType: effType, viewDimension: '2d' } });
            }
            for (const [ss, sType] of rd.rec.sampSlots) {
              const effSamp = ((nfSampMask & (1 << ss)) !== 0 && sType !== 'comparison') ? 'non-filtering' : sType;
              entries.push({ binding: 32 + ss, visibility: vis, sampler: { type: effSamp } });
            }
            const vc = v = { bgl: null, pipe: null, failed: false, compiling: false, gen: B.deviceGen, resetGen: wgpuGpu3dResetGen };
            const live = () => !st.lost && B.deviceGen === vc.gen && wgpuGpu3dResetGen === vc.resetGen;
            const failed = (err) => {
              if (vc.failed || !live()) return;
              vc.failed = true;
              vc.pipe = null;
              H.log('invar webgpu gpu3d unfilterable variant error: ' + ((err && err.message) || err));
            };
            let scoped = false, made = null;
            try {
              pushScopes();
              scoped = customScopes;
              vc.bgl = device.createBindGroupLayout({ entries });
              const layout = device.createPipelineLayout({ bindGroupLayouts: [vc.bgl] });
              const pdv = Object.assign({}, rd.rec.pipeDescBase, { layout });
              // (a shot's frames are drawn with what is there: as with the pipeline itself)
              if (shotAt >= 0 || globalThis.__mbrender || typeof device.createRenderPipelineAsync !== 'function') {
                vc.pipe = device.createRenderPipeline(pdv);
              } else {
                vc.compiling = true;
                made = device.createRenderPipelineAsync(pdv);
              }
            } catch (err) {
              vc.compiling = false;
              failed(err);
            }
            const checked = scoped ? popScopesAll().then((errs) => { const hit = errs.find(Boolean); if (hit) failed(hit); }, failed) : null;
            if (made) {
              Promise.all([made.then((pipe) => { vc.pipe = pipe; }, failed), checked]).then(() => {
                vc.compiling = false;
                if (live()) H.requestFrame();
              });
            }
            rd.rec.variants.set(key, v);
          }
          if (v.compiling) {
            waits = true;
            continue;
          }
          if (v.failed || !v.pipe || !v.bgl) return fail();
          rd.bgl = v.bgl;
          rd.pipe = v.pipe;
        }
      }

      // Nothing against it but a pipeline still compiled: the target stays as it is.
      if (waits) return GPU3D_PASS_WAITS;

      let myDepthSeq = 0;
      const submitGen = B.deviceGen;
      const submitResetGen = wgpuGpu3dResetGen;
      let curG3 = null;
      let curL = L;
      let mipBatch = null;
      const mipFailed = [];
      const mipEncoded = [];
      let mipEncodedSet = null;
      let scopesPushed = false;
      let created = null;
      let nextL = null;
      let scopePromise = null;
      try {
        pushScopes();
        scopesPushed = customScopes;
        if (needNew) {
          if (depthOnly) {
            nextL = {
              tex: null, fb: null,
              wgpuTex: null,
              wgpuView: null,
              wgpuRenderView: null,
              w: physW, h: physH,
              isF16: false, depthOnly: true, mipmaps: false, mips: 1,
              layerGen: ++B.wgpuLayerGen,
            };
          } else {
            const usage = WGPU_TEX_RENDER | WGPU_TEX_BINDING | WGPU_TEX_COPY_SRC | WGPU_TEX_COPY_DST;
            created = device.createTexture({ size: [physW, physH, 1], mipLevelCount: mips, format, usage });
            const view = created.createView();
            const renderView = mips > 1 ? created.createView({ baseMipLevel: 0, mipLevelCount: 1 }) : view;
            nextL = {
              tex: null, fb: null,
              wgpuTex: created,
              wgpuView: view,
              wgpuRenderView: renderView,
              w: physW, h: physH,
              isF16: wantF16, depthOnly: false, mipmaps, mips,
              layerGen: ++B.wgpuLayerGen,
            };
          }
          if (!wgpuGpu3dEnsureAttachments(nextL, physW, physH, format, hasDepth, sampleCount, resolveDepthOk, depthOnly)) {
            if (created) { try { created.destroy(); } catch {} created = null; }
            return fail();
          }
          retiredPrev = prevL || null;
          L = nextL;
          curL = L;
        } else if (!wgpuGpu3dEnsureAttachments(L, physW, physH, format, hasDepth, sampleCount, resolveDepthOk, depthOnly)) {
          return fail();
        }
        myDepthSeq = (L.depthSubmitSeq = (L.depthSubmitSeq || 0) + 1);
        curG3 = L.gpu3dWgpu;
        const enc = device.createCommandEncoder();
        if (st.pendingMipmaps && st.pendingMipmaps.length > 0) {
          mipBatch = st.pendingMipmaps.splice(0);
          encodeMipmapList(st, enc, mipBatch, mipFailed, mipEncoded);
          if (mipEncoded.length > 0) mipEncodedSet = new Set(mipEncoded.map((x) => x.tex));
        }
        const g3 = L.gpu3dWgpu;
        const rpDesc = depthOnly ? { colorAttachments: [] } : (() => {
          const targetView = L.wgpuRenderView || L.wgpuView;
          const colorAtt = sampleCount === 4
            ? {
                view: g3.msaaColorView,
                resolveTarget: targetView,
                loadOp: 'clear',
                storeOp: 'discard',
                clearValue: { r: pass.cc[0], g: pass.cc[1], b: pass.cc[2], a: pass.cc[3] },
              }
            : {
                view: targetView,
                loadOp: (pass.hasCc || needNew) ? 'clear' : 'load',
                storeOp: 'store',
                clearValue: pass.hasCc ? { r: pass.cc[0], g: pass.cc[1], b: pass.cc[2], a: pass.cc[3] } : { r: 0, g: 0, b: 0, a: 0 },
              };
          return { colorAttachments: [colorAtt] };
        })();
        if (hasDepth) {
          rpDesc.depthStencilAttachment = {
            view: sampleCount === 4 ? g3.msaaDepthView : g3.depthView,
            depthLoadOp: 'clear',
            depthStoreOp: 'store',
            depthClearValue: pass.cd,
          };
        }
        const rp = enc.beginRenderPass(rpDesc);
        rp.setViewport(pass.vx, pass.vy, pass.vw, pass.vh, 0, 1);

        for (const rd of resolvedDraws) {
          const { dr, rec, vbs, ib, bgPlan } = rd;
          if (dr.count === 0 || dr.instCount === 0) continue;
          let sx0 = pass.vx, sy0 = pass.vy, sx1 = pass.vx + pass.vw, sy1 = pass.vy + pass.vh;
          if (dr.hasSc) {
            sx0 = Math.max(0, dr.sx);
            sy0 = Math.max(0, dr.sy);
            sx1 = Math.min(physW, dr.sx + dr.sw);
            sy1 = Math.min(physH, dr.sy + dr.sh);
            if (sx1 <= sx0 || sy1 <= sy0) continue;
          }
          rp.setScissorRect(sx0, sy0, sx1 - sx0, sy1 - sy0);
          rp.setPipeline(rd.pipe || rec.pipe);
          const entries = [];
          for (const e of bgPlan) {
            if (e.kind === 'buf') entries.push({ binding: e.binding, resource: { buffer: e.buf } });
            else if (e.kind === 'samp') entries.push({ binding: e.binding, resource: e.samp });
            else {
              if (e.view) entries.push({ binding: e.binding, resource: e.view });
              else {
                const r = resolveSampledTex(e.src, 1, mipEncodedSet);
                entries.push({ binding: e.binding, resource: (r && r.view) ? r.view : st.standView });
              }
            }
          }
          const bg = device.createBindGroup({ layout: rd.bgl || rec.bgl, entries });
          rp.setBindGroup(0, bg);
          for (let s = 0; s < vbs.length; s++) rp.setVertexBuffer(s, vbs[s].buf);
          if (ib) {
            rp.setIndexBuffer(ib.buf, dr.ibU32 ? 'uint32' : 'uint16');
            rp.drawIndexed(dr.count, dr.instCount, dr.first, 0, 0);
          } else {
            rp.draw(dr.count, dr.instCount, dr.first, 0);
          }
        }
        rp.end();

        if (sampleCount === 4 && hasDepth && resolveDepthOk && g3.msaaDepthView && g3.resolvedDepthView && wgpuDepthResolvePipe) {
          const resolvePass = enc.beginRenderPass({
            colorAttachments: [],
            depthStencilAttachment: {
              view: g3.resolvedDepthView,
              depthLoadOp: 'clear',
              depthStoreOp: 'store',
              depthClearValue: 1.0,
            },
          });
          resolvePass.setViewport(0, 0, physW, physH, 0, 1);
          resolvePass.setScissorRect(0, 0, physW, physH);
          resolvePass.setPipeline(wgpuDepthResolvePipe);
          const rbg = device.createBindGroup({
            layout: wgpuDepthResolveBgl,
            entries: [{ binding: 0, resource: g3.msaaDepthView }],
          });
          resolvePass.setBindGroup(0, rbg);
          resolvePass.draw(3, 1, 0, 0);
          resolvePass.end();
        }

        queue.submit([enc.finish()]);
        if (needNew) {
          if (retiredPrev && retiredPrev.wgpuTex) {
            wgpuGpu3dDestroyAttachments(retiredPrev);
            st.cancelPendingMipmap(retiredPrev.wgpuTex);
            try { retiredPrev.wgpuTex.destroy(); } catch {}
            slotsForget(LAYER_TEX + targetLayerId);
            slotsInvalidateLayer(LAYER_TEX + targetLayerId);
            invalidateWgpuSurfaces(true);
          } else if (retiredPrev) {
            wgpuGpu3dDestroyAttachments(retiredPrev);
          }
          created = null;
          layers.set(targetLayerId, L);
        }
        mipBatch = null;
        if (scopesPushed) {
          scopePromise = popScopesAll();
          scopesPushed = false;
        }
      } catch (err) {
        if (nextL) wgpuGpu3dDestroyAttachments(nextL);
        if (created) { try { created.destroy(); } catch {} created = null; }
        if (mipBatch) { requeueFailedMipmaps(st, mipBatch); mipBatch = null; }
        H.log('invar webgpu gpu3d pass error: ' + err);
        return fail();
      } finally {
        if (scopesPushed) {
          scopesPushed = false;
          try { popScopesAll().catch(() => {}); } catch {}
        }
      }
      if (scopePromise) {
        // (known only now, the call having answered that it is drawn: the app is told the target lacks it)
        const passFailed = (why) => {
          if (st.lost || B.deviceGen !== submitGen || wgpuGpu3dResetGen !== submitResetGen) return;
          H.log('invar webgpu gpu3d pass scope ' + why);
          if (layers.get(targetLayerId) !== curL) return;
          if (curL.gpu3dWgpu === curG3 && curL.depthSubmitSeq === myDepthSeq) {
            wgpuGpu3dDestroyAttachments(curL);
            layerLost(targetLayerId);
          } else if (!depthOnly) {
            layerLost(targetLayerId);
          }
        };
        scopePromise.then((errs) => {
          const hit = errs.find(Boolean);
          if (hit) passFailed('error: ' + (hit.message || hit));
        }, (err) => passFailed('rejected: ' + err));
      }
      if (mipEncoded.length > 0) markMipmapsReady(st, mipEncoded);
      if (mipFailed.length > 0) {
        const keep = (retiredPrev && retiredPrev.wgpuTex)
          ? mipFailed.filter((x) => x && x.tex !== retiredPrev.wgpuTex)
          : mipFailed;
        if (keep.length > 0) requeueFailedMipmaps(st, keep);
      }
      if (!depthOnly) {
        if (L.mipmaps && L.mips > 1) wgpuGenerateMipmaps(L.wgpuTex, physW, physH, L.mips, format);
        L.gamutP3 = undefined;
        slotsForget(LAYER_TEX + targetLayerId);
        slotsInvalidateLayer(LAYER_TEX + targetLayerId);
        invalidateWgpuSurfaces(true);
      }
      return true;
    }

    const backend = {
      kind: 'webgpu',
      state: st,
      info: wgpuRenderInfo,
      readCanvasRgba: () => {
        throw new Error('H.renderPixels() is synchronous WebGL2-only; use await H.renderPixelsAsync() for WebGPU.');
      },
      readCanvasRgbaAsync: async () => {
        const ww = B.wgpuWin;
        const wid = B.winActive;
        if (!ww) return null;
        const curW = B.canvas.width | 0, curH = B.canvas.height | 0;
        const cvMatches = !!(ww.cv && ww.cvOk && !ww.cv.ride && ww.cv.w === curW && ww.cv.h === curH && ww.cvDpr === B.dpr);
        if (!cvMatches && B.lastKept) {
          wgpuPresentInternal(true, null, B.lastN, B.lastR, B.lastG, B.lastB, true);
        }
        if (!ww.cv || !ww.cvOk || ww.cv.ride || ww.cv.w !== curW || ww.cv.h !== curH || ww.cvDpr !== B.dpr) return null;
        const res = await wgpuReadTextureRgbaAsync(ww.cv.tex, ww.cv.w, ww.cv.h, surfFmt === 'bgra8unorm', false, ww.cv.view, surfFmt);
        if (!res) return null;
        if (wid !== 0 && (!wins[wid] || wins[wid].closed || wins[wid].wgpuWin !== ww)) return null;
        if (wid === 0 && (wins[0] ? wins[0].wgpuWin !== ww && B.wgpuWin !== ww : B.wgpuWin !== ww)) return null;
        return res;
      },
      drive: (kind) => {
        if (kind === 11) return B.contextAnew;
        return false;
      },
      present: wgpuPresent,
      canPresentQuiet,
      presentFromCache: wgpuPresentFromCache,
      renderDirty: webglRenderDirty,
      renderScrollShift: webglRenderScrollShift,
      glassLightAngle: webglGlassLightAngle,
      isLost: () => st.lost,
      warmCorePipelines,
      layerRender: wgpuLayerRenderImpl,
      meshDrawBatch: wgpuMeshDrawBatch,
      layerUploadRgba: wgpuLayerUploadRgba,
      shaderCreate: wgpuShaderCreate,
      shaderRun: wgpuShaderRun,
      shaderDestroy: wgpuShaderDestroy,
      gpu3dCaps: wgpuGpu3dCaps,
      gpu3dBackendName: wgpuGpu3dBackendName,
      gpu3dBufferCreate: wgpuGpu3dBufferCreate,
      gpu3dBufferUpdate: wgpuGpu3dBufferUpdate,
      gpu3dBufferDestroy: wgpuGpu3dBufferDestroy,
      gpu3dTextureCreate: wgpuGpu3dTextureCreate,
      gpu3dTextureDestroy: wgpuGpu3dTextureDestroy,
      gpu3dSamplerCreate: wgpuGpu3dSamplerCreate,
      gpu3dSamplerDestroy: wgpuGpu3dSamplerDestroy,
      gpu3dPipelineCreate: wgpuGpu3dPipelineCreate,
      gpu3dPipelinesCreate: wgpuGpu3dPipelinesCreate,
      gpu3dPipelineStatus: wgpuGpu3dPipelineStatus,
      gpu3dBatchGroupSet: wgpuGpu3dBatchGroupSet,
      gpu3dPipelineDestroy: wgpuGpu3dPipelineDestroy,
      gpu3dPassRun: wgpuGpu3dPassRun,
      gpu3dDestroyLayer: wgpuGpu3dDestroyAttachments,
      gpu3dReset: wgpuGpu3dReset,
    };
    st.backend = backend;
    startWgpuDepthResolveProbe();
    return backend;
  }

  function wgpuLayerRender(id, physW, physH, scale, f64, count) {
    return B.wgpuState && B.wgpuState.backend ? B.wgpuState.backend.layerRender(id, physW, physH, scale, f64, count) : 0;
  }

  async function wgpuLayerReadRgbaAsync(id) {
    const lid = id | 0;
    const L = layers.get(lid);
    if (!L || !L.wgpuTex || !(L.w > 0 && L.h > 0)) return null;
    const expectedGen = L.layerGen;
    const res = await wgpuReadTextureRgbaAsync(L.wgpuTex, L.w, L.h, false, !!L.isF16);
    if (!res) return null;
    const cur = layers.get(lid);
    if (!cur || cur !== L || cur.layerGen !== expectedGen) return null;
    return res;
  }

  function wgpuSetupPopupWindow(s) {
    if (!isWgpuActive()) return false;
    const dev = B.wgpuState.device;
    const gen = B.deviceGen;
    const hasScopes = typeof dev.pushErrorScope === 'function' && typeof dev.popErrorScope === 'function';
    let pushed = false;
    try {
      const ctx = s.canvas.getContext('webgpu');
      if (!ctx) return false;
      if (hasScopes) {
        dev.pushErrorScope('validation');
        dev.pushErrorScope('out-of-memory');
        dev.pushErrorScope('internal');
        pushed = true;
      }
      ctx.configure({
        device: dev,
        format: B.wgpuState.surfFmt,
        alphaMode: 'premultiplied',
        usage: WGPU_TEX_RENDER,
      });
      B.wgpuWin = { ctx, cv: null, cv2: null, cvOk: false, swapOk: false, swapW: 0, swapH: 0, validatedW: 0, validatedH: 0, firstValidated: false, blPyCache: null };
      s.wgpuWin = B.wgpuWin;
      if (pushed) {
        pushed = false;
        const onPopupScopeFail = (msg) => {
          if (B.stopped || B.deviceGen !== gen || s.closed || s.closing) return;
          H.log(msg);
          slotGone(s, true);
          try { s.win.close(); } catch {}
        };
        Promise.all([dev.popErrorScope(), dev.popErrorScope(), dev.popErrorScope()]).then((errs) => {
          const hit = errs.find(Boolean);
          if (hit) onPopupScopeFail('invar webgpu popup configure scope error: ' + (hit.message || hit));
        }, (err) => {
          onPopupScopeFail('invar webgpu popup configure scope rejected: ' + err);
        });
      }
      if (typeof B.applyCurrentWinColorGamut === 'function') B.applyCurrentWinColorGamut();
      return true;
    } catch {
      if (pushed) {
        Promise.all([dev.popErrorScope(), dev.popErrorScope(), dev.popErrorScope()]).catch(() => {});
      }
      return false;
    }
  }

    async function compileCoreShader(device) {
      try {
        const mod = device.createShaderModule({ label: 'invar-basic', code: WGPU_BASIC_WGSL });
        if (mod && typeof mod.getCompilationInfo === 'function') {
          const info = await mod.getCompilationInfo();
          if (info && Array.isArray(info.messages) && info.messages.some((m) => m && m.type === 'error')) {
            const detail = info.messages
              .filter((m) => m && m.type === 'error')
              .map((m) => `${m.lineNum}:${m.linePos} ${m.message}`)
              .join('; ');
            H.log('invar webgpu invar-basic compile error: ' + detail);
            return { ok: false, reason: 'wgpu-shader-compile-error' };
          }
        }
        return { ok: true, mod };
      } catch (e) {
        return { ok: false, reason: 'wgpu-shader-compile-error' };
      }
    }

    return {
      compileCoreShader,
      createWebGPUBackend,
      destroyWgpuWin,
      destroyWgpuDevice,
      wgpuUploadRgbaTexture,
      wgpuUploadBitmapTexture,
      wgpuUploadStream,
      wgpuDrawStreamLayer,
      wgpuPutGlyph,
      wgpuAtlasPut,
      wgpuAtlasResizePages,
      wgpuLayerRender,
      wgpuLayerReadRgbaAsync,
      wgpuSetupPopupWindow,
    };
  }

  if (typeof globalThis !== 'undefined') {
    if (globalThis.__mbhost && typeof globalThis.__mbhost._registerWebGPUFactory === 'function') {
      globalThis.__mbhost._registerWebGPUFactory(WGPU_MODULE_ABI, createWebGPUModule);
    } else {
      globalThis.__invarPendingWebGPU = { abi: WGPU_MODULE_ABI, factory: createWebGPUModule };
    }
  }
})();
