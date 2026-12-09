// Pion & Invar Official Websites — v13 ThreeRT-Grade Split-Pass + Zero-Ghosting TAAU + Exact Locked v18.0 Velvet Matte Obsidian
// Exact 1:1 material & lighting parity with locked v18.0 (logos/live_site/index.html):
//   - Pure 100% Homogeneous Deep Velvet Matte Obsidian (Oren-Nayar 0.84, ZERO clearcoat, ZERO glossy specular, ZERO bevel lines)
//   - Exact v18.0 Pion Chamfered Mobius Ring & Invar Crisp Split Faceted Bipyramid (Form D)
//   - ThreeRT-grade split-pass + tight AABB scissor + zero-ghosting TAAU + sculpture-scoped RCAS (~3.0-4.2 ms GPU @ 2880x1800)

const VS_FULL = `#version 300 es
out vec2 v_uv;
void main() {
  vec2 p = vec2((gl_VertexID == 1) ? 3.0 : -1.0, (gl_VertexID == 2) ? 3.0 : -1.0);
  v_uv = p * 0.5 + 0.5;
  gl_Position = vec4(p, 0.0, 1.0);
}`;

const VS_RECT = `#version 300 es
uniform vec4 u_rect; // (uvMinX, uvMinY, uvMaxX, uvMaxY) in [0, 1] of active trace viewport
out vec2 v_uv;
void main() {
  vec2 c = vec2((gl_VertexID == 1 || gl_VertexID == 3) ? 1.0 : 0.0, (gl_VertexID >= 2) ? 1.0 : 0.0);
  v_uv = mix(u_rect.xy, u_rect.zw, c);
  gl_Position = vec4(v_uv * 2.0 - 1.0, 0.0, 1.0);
}`;

// ============================================================================
// PASS 0: EXACT LOCKED v18.0 ARCHITECTURAL STUDIO ENVIRONMENT DOME (128x64)
// ============================================================================
const FS_ENV = `#version 300 es
precision highp float;
in vec2 v_uv;
out vec4 fragColor;
uniform float u_dayMix;
uniform vec2 u_light;
uniform float u_envHdr;
uniform float u_slitMix;
const float PI = 3.14159265359;

float rectBlade(vec3 d, vec3 centerDir, vec3 axisU, float halfU, float halfV) {
  vec3 c = normalize(centerDir);
  vec3 u = normalize(axisU - c * dot(axisU, c));
  vec3 v = cross(c, u);
  float proj = dot(d, c);
  if (proj <= 0.0) return 0.0;
  vec2 uv = vec2(dot(d, u), dot(d, v)) / max(proj, 0.14);
  float blur = 0.055;
  float loU = max(halfU - blur * 0.35, 0.0);
  float hiU = max(halfU + blur, loU + 0.002);
  float loV = max(halfV - blur * 0.35, 0.0);
  float hiV = max(halfV + blur, loV + 0.002);
  float sx = 1.0 - smoothstep(loU, hiU, abs(uv.x));
  float sy = 1.0 - smoothstep(loV, hiV, abs(uv.y));
  return sx * sy * smoothstep(0.0, 0.22, proj);
}

void main() {
  float lon = (v_uv.x - 0.5) * 2.0 * PI;
  float lat = (v_uv.y - 0.5) * PI;
  float cl = cos(lat);
  vec3 d = vec3(cl * cos(lon), sin(lat), cl * sin(lon));

  // Daylight museum gallery dome (exact v18.0 mode == 2)
  float sky = smoothstep(-0.22, 0.85, d.y);
  vec3 colLight = mix(vec3(0.56, 0.57, 0.59), vec3(1.42, 1.43, 1.46), sky);
  float negFlagL = rectBlade(d, vec3(-3.4, 0.55, 2.1), vec3(0.0, 1.0, 0.0), 0.68, 0.30);
  float negFlagR = rectBlade(d, vec3( 3.8, 0.35, 1.5), vec3(0.0, 1.0, 0.0), 0.64, 0.26);
  float negTop   = rectBlade(d, vec3( 0.2, 2.2, -3.6), vec3(1.0, 0.0, 0.0), 0.55, 0.22);
  float skylight = rectBlade(d, vec3(u_light.x * 2.5 - 0.5, 4.9, 1.4), vec3(1.0, 0.0, 0.0), 0.48, 0.20);
  float sideWin  = rectBlade(d, vec3(-5.0, 2.5, -1.1), vec3(0.0, 1.0, 0.0), 0.52, 0.14);
  colLight *= (1.0 - 0.90 * negFlagL) * (1.0 - 0.86 * negFlagR) * (1.0 - 0.65 * negTop);
  colLight += vec3(3.8, 3.85, 3.92) * skylight;
  colLight += vec3(3.1, 3.16, 3.24) * sideWin;
  colLight = max(colLight, vec3(0.015));

  // Dark architectural studio dome (exact v18.0 mode == 0 slit / mode == 1 studio)
  float snoot  = rectBlade(d, vec3(-1.05, 4.45,  2.55), vec3(1.0, 0.0, 0.0), 0.22, 0.15);
  float rimL   = rectBlade(d, vec3(-5.8,  2.15, -1.75), vec3(0.0, 1.0, 0.0), 0.56, 0.095);
  float rimR   = rectBlade(d, vec3( 5.6,  1.90, -2.10), vec3(0.0, 1.0, 0.0), 0.50, 0.105);
  float keyL   = rectBlade(d, vec3(-2.6,  3.25,  2.20), vec3(0.0, 1.0, 0.0), 0.30, 0.12);
  float keyR   = rectBlade(d, vec3( 2.8,  2.35,  2.40), vec3(0.0, 1.0, 0.0), 0.24, 0.09);
  float backHi = rectBlade(d, vec3( 0.3,  3.60, -4.40), vec3(1.0, 0.0, 0.0), 0.36, 0.085);

  vec3 baseDark = vec3(0.00025, 0.00028, 0.00036);
  float flBounce = (1.0 - smoothstep(-0.55, -0.08, d.y)) * exp(-d.x * d.x * 2.4);
  baseDark += vec3(0.015, 0.016, 0.018) * flBounce;

  vec3 slA = normalize(vec3(u_light.x * 3.8 - 2.9, 3.9 - u_light.y * 1.4, 2.5));
  vec3 slB = normalize(vec3(u_light.x * 3.8 + 0.05, 4.3 - u_light.y * 1.2, 2.7));
  vec3 slC = normalize(vec3(u_light.x * 3.8 + 3.0, 3.0 - u_light.y * 1.5, 2.3));
  vec3 colSlit = baseDark;
  colSlit += vec3(7.60, 7.68, 7.82) * rectBlade(d, slA, vec3(0.45, 0.89, 0.0), 0.72, 0.036);
  colSlit += vec3(8.50, 8.58, 8.70) * rectBlade(d, slB, vec3(0.45, 0.89, 0.0), 0.78, 0.032);
  colSlit += vec3(5.60, 5.58, 5.52) * rectBlade(d, slC, vec3(0.45, 0.89, 0.0), 0.68, 0.036);
  colSlit += vec3(6.20, 6.30, 6.45) * rimL;
  colSlit += vec3(3.70, 3.68, 3.62) * rimR;
  colSlit += vec3(3.10, 3.14, 3.22) * backHi;

  vec3 curDir = normalize(vec3(u_light.x * 4.5 - 0.9, 3.2 - u_light.y * 2.0, 2.65));
  float curBlade = rectBlade(d, curDir, vec3(0.0, 1.0, 0.0), 0.22, 0.095);
  vec3 colStudio = baseDark;
  colStudio += vec3(4.80, 4.88, 5.00) * snoot;
  colStudio += vec3(5.60, 5.76, 6.02) * rimL;
  colStudio += vec3(3.45, 3.38, 3.26) * rimR;
  colStudio += vec3(4.20, 4.26, 4.38) * keyL;
  colStudio += vec3(2.85, 2.90, 2.98) * keyR;
  colStudio += vec3(3.05, 3.12, 3.24) * backHi;
  colStudio += vec3(2.60, 2.66, 2.74) * curBlade;

  vec3 colDark = mix(colStudio, colSlit, u_slitMix);
  vec3 col = mix(colDark, colLight, u_dayMix);
  if (u_envHdr < 0.5) col = col / (vec3(1.0) + col);
  fragColor = vec4(col, 1.0);
}`;

const SHARED_MATH = `
const float PI = 3.14159265359;
float pow4(float x) { float c = clamp(x, 0.0, 1.0); float c2 = c * c; return c2 * c2; }
float smax(float a, float b, float k) {
  float h = max(k - abs(a - b), 0.0) / k;
  return max(a, b) + h * h * k * 0.25;
}
vec2 intersectSphere(vec3 ro, vec3 rd, float r) {
  float b = dot(ro, rd);
  float c = dot(ro, ro) - r * r;
  float h = b * b - c;
  if (h < 0.0) return vec2(-1.0);
  h = sqrt(h);
  return vec2(-b - h, -b + h);
}
float hash21(vec2 p) {
  p = fract(p * vec2(234.34, 435.345));
  p += dot(p, p + 34.23);
  return fract(p.x * p.y);
}
float noise2D(vec2 p) {
  vec2 i = floor(p), f = fract(p);
  f = f * f * (3.0 - 2.0 * f);
  return mix(
    mix(hash21(i), hash21(i + vec2(1.0, 0.0)), f.x),
    mix(hash21(i + vec2(0.0, 1.0)), hash21(i + vec2(1.0, 1.0)), f.x),
    f.y
  );
}
vec3 slitLightDir(vec2 curL) {
  return normalize(vec3(-0.56 + curL.x * 0.42, 1.0, 0.34 - curL.y * 0.25));
}
float slitGoboMask(vec3 worldPos, vec2 curL, float slitMix) {
  vec3 ld = slitLightDir(curL);
  vec3 uAx = normalize(cross(ld, vec3(0.0, 0.0, 1.0)));
  float coord = dot(worldPos, uAx) - curL.x * 0.48;
  float s1 = exp(-((coord + 0.56) * (coord + 0.56)) * 34.0);
  float s2 = exp(-((coord - 0.02) * (coord - 0.02)) * 38.0);
  float s3 = exp(-((coord - 0.60) * (coord - 0.60)) * 34.0);
  float raw = clamp(0.14 + 1.38 * (s1 + s2 + s3), 0.14, 1.55);
  return mix(1.0, raw, slitMix);
}
// Exact locked v18.0 AgX tone mapping
vec3 agxTone(vec3 val, float dayMix) {
  float expScale = mix(0.94, 0.88, dayMix);
  val = clamp(val * expScale, vec3(0.0), vec3(64.0));
  const mat3 agx_mat = mat3(
    0.84247906, 0.04232824, 0.04237565,
    0.07843360, 0.87846864, 0.07843360,
    0.07922374, 0.07916613, 0.87914297
  );
  const mat3 agx_inv = mat3(
     1.19687901, -0.05289685, -0.05297164,
    -0.09802088,  1.15190313, -0.09804345,
    -0.09902974, -0.09896118,  1.15107367
  );
  val = clamp(log2(max(agx_mat * val, vec3(1e-6))), -12.47393, 4.026069);
  val = (val + 12.47393) / 16.5;
  vec3 x2 = val * val, x4 = x2 * x2;
  val = 15.5 * x4 * x2 - 40.14 * x4 * val + 31.96 * x4 - 6.868 * x2 * val + 0.4298 * x2 + 0.1191 * val - 0.00232;
  val = clamp((agx_inv * val - 0.005) / 0.995, 0.0, 1.0);
  vec3 luma = vec3(dot(val, vec3(0.2126, 0.7152, 0.0722)));
  val = mix(luma, val, 1.04);
  float gam = mix(1.22, 1.04, dayMix);
  return clamp(pow(max(val, vec3(1e-5)), vec3(gam)), 0.0, 1.0);
}
`;

// ============================================================================
// PASS 1: EXACT v18.0 ARCHITECTURAL STUDIO BACKDROP + ANALYTIC LENSING + FLOOR
// 100% analytically anti-aliased (fwidth on micro-dots, horizon, floor ribbons)
// ============================================================================
const FS_BG = `#version 300 es
precision highp float;
in vec2 v_uv;
out vec4 fragColor;
uniform vec2 u_res;
uniform vec2 u_offset;
uniform float u_zoom;
uniform vec2 u_j0;
uniform float u_dayMix;
uniform vec2 u_light;
uniform float u_slitMix;
uniform float u_floorVis;
uniform float u_dotScale;
uniform mat3 u_rotMat;
uniform float u_time;
${SHARED_MATH}

float basaltFBM2(vec2 p) {
  float v = 0.64 * noise2D(p);
  p = mat2(0.80, -0.60, 0.60, 0.80) * p * 2.18 + vec2(13.7, 9.2);
  v += 0.36 * noise2D(p);
  return v;
}
float slitFloorRibbons(vec3 fp) {
  vec3 ld = slitLightDir(u_light);
  vec3 uAx = normalize(cross(ld, vec3(0.0, 0.0, 1.0)));
  float coord = dot(fp, uAx) - u_light.x * 0.48;
  float fw = clamp(fwidth(coord) * 1.25, 0.0, 0.06);
  float r1 = 1.0 - smoothstep(0.062, 0.145 + fw, abs(coord + 0.56));
  float r2 = 1.0 - smoothstep(0.068, 0.150 + fw, abs(coord - 0.02));
  float r3 = 1.0 - smoothstep(0.062, 0.145 + fw, abs(coord - 0.60));
  return clamp(r1 + r2 + r3, 0.0, 1.0) * u_slitMix;
}
float fastFloorCastShadow(vec3 fp, vec3 ld) {
  float t0 = max(0.0, -dot(fp, ld));
  vec3 ql = u_rotMat * (fp + ld * t0);
  float d;
      vec3 q = abs(ql);
    float dOct = ((q.x + q.z) / 0.57 + q.y / 1.03 - 1.0) * 0.391068;
    d = max(dOct, 0.132 - q.y);
  
  return smoothstep(-0.08, 0.26, d);
}
float deflectAngle(float b) {
      const float Rs = 0.030, bc = 0.077614;
    float w = 1.0 - smoothstep(0.26, 0.52, b);
    float x = max((b - bc) / Rs, 0.015);
    float invB = Rs / max(b, bc);
    return max(0.0, w * (1.46803 * log(1.0 + 0.25 / x) + 1.07369 * invB + 5.63405 * invB * invB));
  
}

void main() {
  float minDim = min(u_res.x, u_res.y);
  vec2 base = (gl_FragCoord.xy - 0.5 * u_res) / minDim;
  vec2 anchorScreen = u_offset + u_light * vec2(-0.042, 0.030);
  vec2 shift = anchorScreen * vec2(u_res.x / minDim, 1.0) * 0.5;
  vec2 p = (base - shift) / u_zoom + (u_j0 / minDim) / u_zoom;

  vec3 ro = vec3(0.0, 0.22, 8.45);
  vec3 ww = normalize(vec3(0.0, -0.07, 0.0) - ro);
  vec3 uu = normalize(cross(ww, vec3(0.0, 1.0, 0.0)));
  vec3 vv = cross(uu, ww);
  vec3 rd = normalize(p.x * uu + p.y * vv + 2.62 * ww);
  float pxScale = 1.0 / (minDim * u_zoom * 2.62);

  float rGrav = 0.52;
  float bCrit = 0.077614;
  float tClosest = -dot(ro, rd);
  vec3 pClosest = ro + rd * tClosest;
  float b = length(pClosest);
  float fwB = max(fwidth(b), pxScale * 8.45 * 1.15);
  float horizonCov = 1.0 - smoothstep(bCrit - fwB * 0.80, bCrit + fwB * 0.80, b);

  float bSafe = max(b, bCrit + 0.0028);
  // Real-time spacetime metric distortion: quadrupole gravitational wave + radial lensing ripple
  float theta = atan(pClosest.y, pClosest.x);
  float gravW = 1.0 - smoothstep(bCrit * 1.02, rGrav * 0.98, bSafe);
  float gwMod = 1.0
    + 0.15 * sin(bSafe * 22.0 - u_time * 2.1) * exp(-bSafe * 2.1)
    + 0.09 * cos(2.0 * theta - u_time * 1.15) * gravW;
  float dphi = deflectAngle(bSafe) * gwMod;
  float totalBend = dphi * 1.08;
  vec3 ePerp = pClosest / max(b, 1e-6);
  float cd = cos(dphi), sd = sin(dphi);
  vec3 dirOut = cd * rd - sd * ePerp;
  vec3 perpOut = cd * ePerp + sd * rd;
  float zExit = sqrt(max(rGrav * rGrav - min(bSafe, rGrav) * min(bSafe, rGrav), 0.0));
  vec3 posOut = (b < rGrav) ? (bSafe * perpOut + zExit * dirOut) : ro;

  // Pure locked v18.0 Micro-Dot Lattice undergoing continuous Schwarzschild microlensing transit & Kerr frame-dragging!
  float pat = 0.0;
  float tWall = (dirOut.z < -0.10) ? ((-1.32 - posOut.z) / dirOut.z) : -1.0;
  vec2 wp = (tWall > 0.0) ? (posOut + dirOut * tWall).xy : vec2(100.0);
  // Gentle serene background transit so dots continuously enter the black hole, stretch into Einstein arcs, split & snap back
  vec2 wpSample = wp;
  if (tWall > 0.0) {
    if (b < rGrav) {
      float dragAng = -u_time * 0.34 * gravW * gravW;
      float cDr = cos(dragAng), sDr = sin(dragAng);
      wpSample = mat2(cDr, -sDr, sDr, cDr) * wpSample;
    }
    wpSample += vec2(0.088, -0.032) * u_time;
  }
  vec2 g = wpSample / (0.21 * u_dotScale);
  vec2 fw = clamp(fwidth(g), vec2(0.003), vec2(0.42));
  if (tWall > 0.0) {
    float fwm = max(fw.x, fw.y);
    vec2 f = fract(g + 0.5) - 0.5;
    float dist = length(f);
    const float rad = 0.054;
    float dotM = 1.0 - smoothstep(rad, rad + fwm * 1.30 + 0.010, dist);
    float aaFade = 1.0 - smoothstep(0.22, 0.42, fwm);
    float toward = smoothstep(0.10, 0.42, -dirOut.z);
    float vig = exp(-dot(wp, wp) * 0.095);
    float bendClean = 1.0 - smoothstep(1.38, 2.35, totalBend);
    float lift = 0.44 + 1.25 * smoothstep(0.03, 0.55, totalBend);
    pat = dotM * aaFade * vig * toward * bendClean * lift;
  }

  vec3 ld = slitLightDir(u_light);
  vec3 uAx = normalize(cross(ld, vec3(0.0, 0.0, 1.0)));

  // Exact v18.0 Sky: Pure pitch-black architectural gallery (Dark) & Clean Sunlit Museum Alabaster (Light)
  vec3 sky = vec3(0.0);
  if (u_dayMix < 0.995) {
    vec3 skyDark = vec3(0.0002, 0.00022, 0.00028);
    skyDark += vec3(0.16, 0.168, 0.182) * clamp(pat * 0.90, 0.0, 1.0);
    sky = skyDark;
  }
  if (u_dayMix > 0.005) {
    float skyGrad = smoothstep(-0.48, 0.72, dirOut.y);
    vec3 skyLight = mix(vec3(1.06, 1.065, 1.075), vec3(1.34, 1.345, 1.355), skyGrad);
    float diag = smoothstep(-0.72, 0.72, dot(dirOut, uAx) - u_light.x * 0.24);
    skyLight *= mix(0.972, 1.022, diag);
    skyLight = mix(skyLight, vec3(0.22, 0.23, 0.26), clamp(pat * 0.58, 0.0, 0.84));
    sky = (u_dayMix >= 0.995) ? skyLight : mix(sky, skyLight, u_dayMix);
  }

  // Exact v18.0 Architectural Basalt / Museum Concrete Floor
  vec3 col = sky;
  if (u_floorVis > 0.02 && dirOut.y < -0.001) {
    float tFloor = (-1.14 - posOut.y) / dirOut.y;
    float tW = (dirOut.z < -0.04) ? ((-1.32 - posOut.z) / dirOut.z) : 1e5;
    if (tFloor > 0.0 && tFloor < tW) {
      vec3 fp = posOut + dirOut * tFloor;
      float r2 = dot(fp.xz, fp.xz);
      float flMask = u_floorVis * exp(-r2 * 0.13);
      if (flMask > 0.008) {
        vec2 seed = vec2(8.3, 2.1);
        float macro = basaltFBM2(fp.xz * 2.8 + seed);
        float sx = fp.x / 0.42;
        float sz = fp.z / 0.42;
        float contactSh = exp(-(sx * sx + sz * sz) * 2.1);
        float tightSh = exp(-(sx * sx + sz * sz) * 10.0);
        vec3 fRes = sky;
        if (u_dayMix < 0.995) {
          float slabMask = (1.0 - smoothstep(1.85, 2.05, fp.z)) * smoothstep(-3.6, -1.2, fp.z);
          if (slabMask > 0.005) {
            float gobo = slitGoboMask(fp, u_light, u_slitMix);
            vec2 poolC = vec2(0.06 + u_light.x * 0.25, -0.04);
            float snoot = exp(-dot(fp.xz - poolC, fp.xz - poolC) * 0.48);
            vec3 flD = vec3(0.009, 0.0095, 0.0108) * (0.65 + 0.70 * macro) * (snoot * gobo * 1.35 + 0.22);
            flD += vec3(0.010 + 0.014 * macro) * (snoot * gobo * 0.95 + 0.15);
            float ribbons = slitFloorRibbons(fp);
            if (ribbons > 0.004 && r2 < 9.5) {
              float rtSh = fastFloorCastShadow(fp, ld);
              flD += vec3(0.24, 0.248, 0.262) * ribbons * rtSh * exp(-r2 * 0.34) * (0.72 + 0.45 * macro);
            }
            flD *= (1.0 - contactSh * 0.58 - tightSh * 0.32) * slabMask;
            float bendAtten = (totalBend > 0.18) ? (0.35 * exp(-tFloor * 0.24)) : 1.0;
            fRes = mix(sky, vec3(0.0002, 0.00022, 0.00028) + flD * bendAtten, clamp(flMask * 1.45, 0.0, 1.0));
          }
        }
        if (u_dayMix > 0.005) {
          float slabFadeL = (1.0 - smoothstep(2.0, 3.8, fp.z)) * smoothstep(-2.4, -0.8, fp.z) * flMask;
          vec3 resL = sky;
          if (slabFadeL > 0.005) {
            vec3 stoneL = vec3(1.02, 1.025, 1.035) * (0.94 + 0.09 * macro);
            float rtShL = (r2 < 5.5) ? fastFloorCastShadow(fp, normalize(vec3(-0.35 + u_light.x * 0.3, 1.0, 0.25))) : 1.0;
            vec3 flL = stoneL * mix(0.48, 1.0, rtShL) * (1.0 - contactSh * 0.28 - tightSh * 0.32);
            resL = mix(sky, flL, clamp(slabFadeL, 0.0, 1.0));
          }
          fRes = (u_dayMix >= 0.995) ? resL : mix(fRes, resL, u_dayMix);
        }
        col = fRes;
      }
    }
  }

  // Exact v18.0 pitch-black event horizon (analytically AA'd, zero fake smoke or painted ring!)
  vec3 horizonCol = vec3(0.00015, 0.00016, 0.00020);
  col = mix(col, horizonCol, horizonCov);
  fragColor = vec4(agxTone(col, u_dayMix), 1.0);
}`;

// ============================================================================
// PASS 2: EXACT LOCKED v18.0 PURE DEEP VELVET MATTE OBSIDIAN SHADING
// 100% Homogeneous Velvet Matte (Oren-Nayar 0.84, ZERO clearcoat, ZERO glossy streaks!)
// ============================================================================
const SCULP_SHADE_COMMON = `
vec3 sampleStudioEnv(vec3 rd, float rough) {
  vec3 d = normalize(rd);
  vec2 uv = vec2(atan(d.z, d.x) * 0.15915494 + 0.5, asin(clamp(d.y, -1.0, 1.0)) * 0.31830989 + 0.5);
  vec3 c = textureLod(u_envTex, uv, clamp(rough * 6.8, 0.0, 7.0)).rgb;
  if (u_envHdr < 0.5) c = c / max(vec3(1.0) - c, vec3(0.06));
  return max(c, vec3(0.0));
}
float orenNayar(vec3 n, vec3 v, vec3 l, float rough) {
  float ndl = max(dot(n, l), 0.0);
  if (ndl <= 0.0) return 0.0;
  float ndv = max(dot(n, v), 0.0);
  float s2 = rough * rough;
  float A = 1.0 - 0.5 * s2 / (s2 + 0.33);
  float B = 0.45 * s2 / (s2 + 0.09);
  vec3 lp = l - n * ndl;
  vec3 vp = v - n * ndv;
  float cosPhi = max(dot(normalize(lp + vec3(1e-5)), normalize(vp + vec3(1e-5))), 0.0);
  float sinA = sqrt(max(1.0 - min(ndl, ndv) * min(ndl, ndv), 0.0));
  float tanB = sqrt(max(1.0 - max(ndl, ndv) * max(ndl, ndv), 0.0)) / max(max(ndl, ndv), 0.01);
  return ndl * (A + B * cosPhi * sinA * tanB);
}
vec3 shadeVelvetMatteObsidian(vec3 p, vec3 n, vec3 rd, float ao) {
  vec3 v = -rd;
  float ndv = clamp(dot(n, v), 0.0, 1.0);
  float gobo = mix(0.35 + 0.65 * slitGoboMask(p, u_light, u_slitMix), 1.0, u_dayMix);

  vec3 lKey  = normalize(vec3(-1.15, 4.10,  2.55));
  vec3 lRimL = normalize(vec3(-5.80, 2.15, -1.75));
  vec3 lRimR = normalize(vec3( 5.60, 1.90, -2.10));
  vec3 lCur  = normalize(vec3(u_light.x * 4.0 - 0.6, 3.1 - u_light.y * 1.8, 2.7));

  float dKey  = orenNayar(n, v, lKey,  0.84);
  float dRimL = orenNayar(n, v, lRimL, 0.84);
  float dRimR = orenNayar(n, v, lRimR, 0.84);
  float dCur  = orenNayar(n, v, lCur,  0.84);

  vec3 envDiff = min(sampleStudioEnv(n, 0.96), vec3(1.15));
  float rimSheen = pow4(1.0 - ndv);

  vec3 alb = vec3(0.014, 0.015, 0.017);
  vec3 col = alb * (dKey * 1.48 * gobo + dRimL * 1.32 + dRimR * 0.42 + dCur * 0.42 * gobo);
  col += envDiff * alb * mix(0.11, 0.36, u_dayMix);
  col += vec3(0.022, 0.023, 0.026) * rimSheen * (0.28 + 0.72 * max(n.y, 0.0));
  return col * ao;
}
`;

const FS_SCULP_INVAR = `#version 300 es
precision highp float;
in vec2 v_uv;
layout(location = 0) out vec4 outColor;
layout(location = 1) out vec2 outMotion;
uniform sampler2D u_envTex;
uniform float u_envHdr;
uniform vec2 u_res;
uniform vec2 u_offset;
uniform float u_zoom;
uniform vec2 u_prevShift;
uniform float u_prevZoom;
uniform mat3 u_rotMat;
uniform mat3 u_invRotMat;
uniform mat3 u_prevInvRotMat;
uniform float u_gapH;
uniform vec2 u_j0;
uniform int u_zero;
uniform float u_dayMix;
uniform vec2 u_light;
uniform float u_slitMix;
${SHARED_MATH}
${SCULP_SHADE_COMMON}

// Exact locked v18.0 Form D Crisp Split Faceted Obsidian Bipyramid
float mapLocal(vec3 lp) {
  vec3 q = abs(lp);
  const float W = 0.57, H = 1.03, invN = 0.391068;
  float dOct = ((q.x + q.z) / W + q.y / H - 1.0) * invN;
  float dWaist = (q.x + q.z) * 0.70710678 - W * 0.692;
  float dBody = smax(dOct, dWaist, 0.0045);
  return smax(dBody, u_gapH - q.y, 0.0028);
}
float invarDeflect(float b) {
  const float Rs = 0.030, bc = 0.077614;
  float w = 1.0 - smoothstep(0.26, 0.52, b);
  float x = max((b - bc) / Rs, 0.015);
  float invB = Rs / max(b, bc);
  return max(0.0, w * (1.46803 * log(1.0 + 0.25 / x) + 1.07369 * invB + 5.63405 * invB * invB));
}

void main() {
  float minDim = min(u_res.x, u_res.y);
  vec2 base = (gl_FragCoord.xy - 0.5 * u_res) / minDim;
  vec2 anchorScreen = u_offset + u_light * vec2(-0.042, 0.030);
  vec2 shift = anchorScreen * vec2(u_res.x / minDim, 1.0) * 0.5;
  vec2 p = (base - shift) / u_zoom + (u_j0 / minDim) / u_zoom;

  vec3 ro = vec3(0.0, 0.22, 8.45);
  vec3 ww = normalize(vec3(0.0, -0.07, 0.0) - ro);
  vec3 uu = normalize(cross(ww, vec3(0.0, 1.0, 0.0)));
  vec3 vv = cross(uu, ww);
  vec3 rd = normalize(p.x * uu + p.y * vv + 2.62 * ww);
  float pxScale = 1.0 / (minDim * u_zoom * 2.62);

  vec2 sph = intersectSphere(ro, rd, 1.24);
  if (sph.y < 0.0) discard;

  const float rGrav = 0.52, bCrit = 0.077614;
  vec2 sphG = intersectSphere(ro, rd, rGrav);
  float tClosest = -dot(ro, rd);
  vec3 roL = u_rotMat * ro;
  vec3 rdL = u_rotMat * rd;

  bool hit = false;
  bool lensedHit = false;
  vec3 hitLp = vec3(0.0);
  vec3 hitDir = rd;
  float alpha = 0.0;

  float bestRatio = 1.0, edgeD = 0.0;
  vec3 edgeLp = vec3(0.0);

  float t = max(0.0, sph.x);
  float tStop = (sphG.y > 0.0) ? min(sph.y, tClosest) : sph.y;
  float prevT = t, prevD = 1e5;
  for (int i = u_zero; i < 104; i++) {
    if (t >= tStop) break;
    vec3 ql = roL + rdL * t;
    float d = mapLocal(ql);
    float pxW = t * pxScale * 1.15;
    if (d < max(0.00042, pxW * 0.28)) {
      float tMid = 0.5 * (prevT + t);
      if (mapLocal(roL + rdL * tMid) < 0.0) t = tMid;
      hitLp = roL + rdL * t; alpha = 1.0; hit = true;
      break;
    }
    if (d < pxW) {
      float r0 = d / pxW;
      if (r0 < bestRatio) { bestRatio = r0; edgeD = d; edgeLp = ql; }
    }
    prevT = t; prevD = d;
    t += d;
  }
  if (!hit && prevD < t * pxScale * 0.9 && t < tStop) {
    hitLp = roL + rdL * prevT; alpha = 1.0; hit = true;
  }

  if (!hit && sphG.y > 0.0) {
    vec3 pClosest = ro + rd * tClosest;
    float b = length(pClosest);
    float fwB = pxScale * 8.45 * 1.15;
    float horizonCov = 1.0 - smoothstep(bCrit - fwB * 0.80, bCrit + fwB * 0.80, b);
    if (horizonCov < 0.995) {
      float bSafe = max(b, bCrit + 0.0025);
      float dphi = invarDeflect(bSafe);
      vec3 ePerp = pClosest / max(b, 1e-6);
      float cd = cos(dphi), sd = sin(dphi);
      vec3 dirOut = cd * rd - sd * ePerp;
      float ch = cos(dphi * 0.5), sh = sin(dphi * 0.5);
      vec3 posPeri = bSafe * (ch * ePerp + sh * rd);

      vec3 eRoL = u_rotMat * posPeri;
      vec3 eRdL = u_rotMat * dirOut;
      float et = 0.01, prevEt = 0.01;
      float bBestRatio = 1.0, bEdgeD = 0.0;
      vec3 bEdgeLp = vec3(0.0);
      for (int j = u_zero; j < 72; j++) {
        vec3 ql = eRoL + eRdL * et;
        float d = mapLocal(ql);
        float pxW = (8.45 + et) * pxScale * 1.15;
        if (d < max(0.00042, pxW * 0.28)) {
          float tMid = 0.5 * (prevEt + et);
          if (mapLocal(eRoL + eRdL * tMid) < 0.0) et = tMid;
          hitLp = eRoL + eRdL * et; hitDir = dirOut;
          alpha = 1.0 - horizonCov; hit = true; lensedHit = true;
          break;
        }
        if (d < pxW) {
          float r0 = d / pxW;
          if (r0 < bBestRatio) { bBestRatio = r0; bEdgeD = d; bEdgeLp = ql; }
        }
        prevEt = et; et += d;
        if (et > 2.2) break;
      }
      if (!hit && bBestRatio < 0.999) {
        hitLp = bEdgeLp; hitDir = dirOut;
        alpha = smoothstep(1.0, 0.0, bBestRatio) * (1.0 - horizonCov);
        edgeD = bEdgeD; lensedHit = true;
      }
    }
  }

  if (!hit && bestRatio < 0.999) {
    float frontAlpha = smoothstep(1.0, 0.0, bestRatio);
    if (frontAlpha >= alpha) { hitLp = edgeLp; hitDir = rd; alpha = frontAlpha; lensedHit = false; }
  }
  if (alpha <= 0.002) discard;

  vec3 nl = vec3(0.0);
  for (int i = u_zero; i < 4; i++) {
    vec3 e = 0.5773 * (2.0 * vec3((((i + 3) >> 1) & 1), ((i >> 1) & 1), (i & 1)) - 1.0);
    nl += e * mapLocal(hitLp + e * 0.00042);
  }
  nl = normalize(nl);
  if (!hit) hitLp -= nl * edgeD;

  vec3 n = normalize(u_invRotMat * nl);
  vec3 wp = u_invRotMat * hitLp;

  // Exact v18.0 5-tap Invar AO
  float ao = 0.0, sc = 1.0;
  for (int i = u_zero + 1; i <= 5; i++) {
    float h = 0.022 + 0.068 * float(i);
    ao += (h - mapLocal(hitLp + nl * h)) * sc;
    sc *= 0.65;
  }
  ao = clamp(1.0 - 2.35 * ao, 0.08, 1.0);

  vec3 lin = shadeVelvetMatteObsidian(wp, n, hitDir, ao);
  outColor = vec4(agxTone(lin, u_dayMix), alpha);

  if (lensedHit) {
    outMotion = vec2(2.0, 2.0);
  } else {
    vec3 prevWp = u_prevInvRotMat * hitLp;
    vec3 dPrev = prevWp - ro;
    float zPrev = max(dot(dPrev, ww), 0.1);
    vec2 pPrev = vec2(dot(dPrev, uu), dot(dPrev, vv)) * (2.62 / zPrev);
    vec2 prevUV = (pPrev * u_prevZoom + u_prevShift) * (minDim / u_res) + 0.5;
    outMotion = prevUV - (gl_FragCoord.xy / u_res);
  }
}`;

// ============================================================================
// PASS 3: ZERO-GHOSTING ThreeRT-GRADE TAAU AT FULL NATIVE 2x RETINA!
// - Pure background while moving: 1 single bilinear tap, ZERO history blending -> ZERO ghost trails & ZERO dot streaks!
// - Sculpture while moving: 5-tap cross splat + 5-tap Catmull-Rom + tight YCoCg variance clipping (lensed hits bypass stale history!)
// - Static: Full 16-frame Halton supersampling across entire viewport!
// ============================================================================
const FS_TAAU = `#version 300 es
precision highp float;
in vec2 v_uv;
out vec4 fragColor;
uniform sampler2D u_bgTex;
uniform sampler2D u_sculpTex;
uniform sampler2D u_motionTex;
uniform sampler2D u_histTex;
uniform vec2 u_traceRes;
uniform vec2 u_capRes;
uniform vec2 u_outRes;
uniform vec4 u_sculpRectUV;
uniform vec2 u_j0;
uniform float u_reset;
uniform float u_moving;

vec3 rgbToYCoCg(vec3 c) {
  return vec3(0.25 * c.r + 0.5 * c.g + 0.25 * c.b, 0.5 * c.r - 0.5 * c.b, -0.25 * c.r + 0.5 * c.g - 0.25 * c.b);
}
vec3 yCoCgToRgb(vec3 c) {
  float tmp = c.x - c.z;
  return clamp(vec3(tmp + c.y, c.x + c.z, tmp - c.y), 0.0, 1.0);
}

vec4 sampleHistoryCatmullRom5(vec2 uv) {
  vec2 pos = uv * u_outRes;
  vec2 tc1 = floor(pos - 0.5) + 0.5;
  vec2 f = pos - tc1;
  vec2 f2 = f * f, f3 = f2 * f;
  vec2 w0 = f2 - 0.5 * (f3 + f);
  vec2 w1 = 1.5 * f3 - 2.5 * f2 + 1.0;
  vec2 w3 = 0.5 * (f3 - f2);
  vec2 w2 = 1.0 - w0 - w1 - w3;
  vec2 w12 = w1 + w2;
  vec2 invOut = 1.0 / u_outRes;
  vec2 tc0 = clamp((tc1 - 1.0) * invOut, invOut * 0.5, 1.0 - invOut * 0.5);
  vec2 tc3 = clamp((tc1 + 2.0) * invOut, invOut * 0.5, 1.0 - invOut * 0.5);
  vec2 tc12 = clamp((tc1 + w2 / max(w12, vec2(1e-5))) * invOut, invOut * 0.5, 1.0 - invOut * 0.5);
  vec4 s =
    texture(u_histTex, vec2(tc12.x, tc0.y))  * (w12.x * w0.y) +
    texture(u_histTex, vec2(tc0.x,  tc12.y)) * (w0.x  * w12.y) +
    texture(u_histTex, vec2(tc12.x, tc12.y)) * (w12.x * w12.y) +
    texture(u_histTex, vec2(tc3.x,  tc12.y)) * (w3.x  * w12.y) +
    texture(u_histTex, vec2(tc12.x, tc3.y))  * (w12.x * w3.y);
  float wSum = w12.x * (w0.y + w12.y + w3.y) + (w0.x + w3.x) * w12.y;
  return clamp(s / max(wSum, 1e-5), vec4(0.0), vec4(1.0));
}

vec4 shadeBgPixel(vec2 uvScale, vec2 maxBgUV) {
  vec2 jBg = (u_moving > 0.5) ? vec2(0.0) : (u_j0 / u_traceRes);
  vec2 bgUV = clamp((v_uv - jBg) * uvScale, vec2(0.5) / u_capRes, maxBgUV);
  vec3 curBg = texture(u_bgTex, bgUV).rgb;
  // Analytically AA'd background: NEVER blend stale history while moving -> 0% ghosting, 0% dot trails, 0% jitter shimmer!
  if (u_moving > 0.5 || u_reset > 0.5) {
    return vec4(curBg, 1.0 / 16.0);
  }
  vec4 histBg = texelFetch(u_histTex, ivec2(gl_FragCoord.xy), 0);
  float nBg = min(histBg.a * 16.0 + 1.0, 16.0);
  return vec4(mix(histBg.rgb, curBg, 1.0 / nBg), nBg / 16.0);
}

void main() {
  vec2 uvScale = u_traceRes / u_capRes;
  vec2 maxBgUV = (u_traceRes - 0.5) / u_capRes;
  bool inSculp = v_uv.x >= u_sculpRectUV.x && v_uv.x <= u_sculpRectUV.z &&
                 v_uv.y >= u_sculpRectUV.y && v_uv.y <= u_sculpRectUV.w;

  if (!inSculp) {
    fragColor = shadeBgPixel(uvScale, maxBgUV);
    return;
  }

  ivec2 maxTc = ivec2(u_traceRes) - 1;
  vec2 up = u_outRes / max(u_traceRes, vec2(1.0));
  vec2 rc = (gl_FragCoord.xy / up) - 0.5 - u_j0;
  ivec2 bc = clamp(ivec2(floor(rc + 0.5)), ivec2(0), maxTc);

  const ivec2 offs[5] = ivec2[5](ivec2(0,0), ivec2(-1,0), ivec2(1,0), ivec2(0,-1), ivec2(0,1));
  vec3 sum = vec3(0.0);
  float wsum = 0.0;
  vec3 m1 = vec3(0.0), m2 = vec3(0.0);
  vec3 cMin = vec3(1e10), cMax = vec3(-1e10);
  vec2 bestVel = vec2(2.0, 2.0);
  float bestAlpha = 0.0;

  for (int k = 0; k < 5; k++) {
    ivec2 q = clamp(bc + offs[k], ivec2(0), maxTc);
    vec2 d = (vec2(q) - rc) * up;
    float wt = exp(-2.15 * dot(d, d));
    vec3 bg = texelFetch(u_bgTex, q, 0).rgb;
    vec4 sc = texelFetch(u_sculpTex, q, 0);
    vec3 c = mix(bg, sc.rgb, sc.a);
    sum += c * wt;
    wsum += wt;
    vec3 yc = rgbToYCoCg(c);
    m1 += yc;
    m2 += yc * yc;
    cMin = min(cMin, yc);
    cMax = max(cMax, yc);
    if (sc.a > bestAlpha) {
      bestAlpha = sc.a;
      bestVel = texelFetch(u_motionTex, q, 0).rg;
    }
  }

  // Pure background inside AABB uses IDENTICAL shadeBgPixel -> ZERO rectangle seam, ZERO disocclusion ghosting!
  if (bestAlpha < 0.002) {
    fragColor = shadeBgPixel(uvScale, maxBgUV);
    return;
  }

  vec3 cur = sum / max(wsum, 1e-6);
  if (u_reset > 0.5) {
    fragColor = vec4(cur, 1.0 / 16.0);
    return;
  }

  if (u_moving < 0.5) {
    vec4 hist = texelFetch(u_histTex, ivec2(gl_FragCoord.xy), 0);
    float n = min(hist.a * 16.0 + 1.0, 16.0);
    fragColor = vec4(mix(hist.rgb, cur, 1.0 / n), n / 16.0);
    return;
  }

  // Moving sculpture: reject lensed sentinel (vel >= 1.5) & out-of-bounds reprojections cleanly!
  vec2 prevUV = v_uv + bestVel;
  if (abs(bestVel.x) > 1.0 || abs(bestVel.y) > 1.0 ||
      prevUV.x <= 0.001 || prevUV.x >= 0.999 || prevUV.y <= 0.001 || prevUV.y >= 0.999) {
    fragColor = vec4(cur, 1.0 / 16.0);
    return;
  }

  float velPx = length(bestVel * u_outRes);
  vec4 hist = (velPx < 0.02) ? texelFetch(u_histTex, ivec2(gl_FragCoord.xy), 0) : sampleHistoryCatmullRom5(prevUV);

  vec3 mean = m1 * 0.2;
  vec3 sigma = sqrt(max(m2 * 0.2 - mean * mean, vec3(0.0)));
  float speedT = clamp(velPx / 20.0, 0.0, 1.0);
  float gamma = mix(1.05, 0.65, speedT);
  vec3 boxMin = max(cMin, mean - gamma * sigma);
  vec3 boxMax = min(cMax, mean + gamma * sigma);
  vec3 hClamped = yCoCgToRgb(clamp(rgbToYCoCg(hist.rgb), boxMin, boxMax));

  float lumaDiff = abs(dot(cur - hClamped, vec3(0.299, 0.587, 0.114)));
  float alpha = clamp(mix(0.16, 0.64, speedT) + lumaDiff * 2.2, 0.15, 0.88);
  float nextN = mix(min(hist.a * 16.0 + 1.0, 6.0), 1.0, speedT);
  fragColor = vec4(mix(hClamped, cur, alpha), nextN / 16.0);
}`;

// ============================================================================
// PASS 4: SCULPTURE-SCOPED AMD FIDELITYFX RCAS + IGN DITHERING -> CANVAS
// Gentle velvet-matte sharpening (preserves silky obsidian surface + razor edges)
// ============================================================================
const FS_RCAS = `#version 300 es
precision highp float;
in vec2 v_uv;
out vec4 fragColor;
uniform sampler2D u_tex;
uniform vec2 u_res;
uniform vec4 u_sculpRectUV;
uniform float u_sharp;

float rcasLuma(vec3 c) { return c.g + 0.5 * (c.r + c.b); }
float ignDither(vec2 p) { return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715)))) - 0.5; }

void main() {
  ivec2 p = ivec2(gl_FragCoord.xy);
  ivec2 hiIdx = ivec2(u_res) - 1;
  vec3 e = texelFetch(u_tex, clamp(p, ivec2(0), hiIdx), 0).rgb;
  vec3 col = e;
  bool inSculp = v_uv.x >= u_sculpRectUV.x && v_uv.x <= u_sculpRectUV.z &&
                 v_uv.y >= u_sculpRectUV.y && v_uv.y <= u_sculpRectUV.w;
  if (inSculp && u_sharp > 0.01) {
    vec3 b = texelFetch(u_tex, clamp(p + ivec2( 0, -1), ivec2(0), hiIdx), 0).rgb;
    vec3 d = texelFetch(u_tex, clamp(p + ivec2(-1,  0), ivec2(0), hiIdx), 0).rgb;
    vec3 f = texelFetch(u_tex, clamp(p + ivec2( 1,  0), ivec2(0), hiIdx), 0).rgb;
    vec3 h = texelFetch(u_tex, clamp(p + ivec2( 0,  1), ivec2(0), hiIdx), 0).rgb;
    vec3 mn4 = min(min(b, d), min(f, h));
    vec3 mx4 = max(max(b, d), max(f, h));
    vec3 lo = min(mn4, e);
    vec3 hi = max(mx4, e);
    vec3 hitMin = lo / max(4.0 * mx4, vec3(1e-5));
    vec3 hitMax = (hi - 1.0) / max(4.0 * (1.0 - mn4), vec3(1e-5));
    float lim = clamp(max(max(max(-hitMin.r, hitMax.r), max(-hitMin.g, hitMax.g)), max(-hitMin.b, hitMax.b)), -0.1875, 0.0);
    float lb = rcasLuma(b), ld = rcasLuma(d), le = rcasLuma(e), lf = rcasLuma(f), lh = rcasLuma(h);
    float lr = max(max(max(lb, ld), max(lf, lh)), le) - min(min(min(lb, ld), min(lf, lh)), le);
    float nz = clamp(abs(0.25 * ((lb - le) + (ld - le) + (lf - le) + (lh - le))) / max(lr, 1e-5), 0.0, 1.0);
    float lobe = lim * u_sharp * (1.0 - 0.5 * nz);
    vec3 delta = (b - e) + (d - e) + (f - e) + (h - e);
    col = clamp(e + delta * (lobe / (1.0 + 4.0 * lobe)), 0.0, 1.0);
  }
  col += ignDither(gl_FragCoord.xy) / 255.0;
  fragColor = vec4(clamp(col, 0.0, 1.0), 1.0);
}`;

function halton(index, base) {
  let f = 1.0, r = 0.0, i = index;
  while (i > 0) { f /= base; r += f * (i % base); i = Math.floor(i / base); }
  return r;
}
function springStep(cur, vel, target, omega, dt) {
  const x = cur - target;
  const exp = Math.exp(-omega * dt);
  const nextX = (x + (vel + omega * x) * dt) * exp;
  const nextV = (vel - (vel + omega * x) * omega * dt) * exp;
  if (Math.abs(nextX) < 1e-5 && Math.abs(nextV) < 1e-4) return [target, 0];
  return [target + nextX, nextV];
}
function sameState(a, b) {
  if (!a || !b || a.length !== b.length) return false;
  for (let i = 0; i < a.length; i++) if (Math.abs(a[i] - b[i]) > 1e-5) return false;
  return true;
}

function buildRotPair(sculpture, yaw, pitch, spin = 0) {
  const apply = (x, y, z) => {
          if (spin) {
        const cr = Math.cos(spin), sr = Math.sin(spin);
        const rx = cr * x - sr * y, ry = sr * x + cr * y;
        x = rx; y = ry;
      }
      let c = Math.cos(0.03 + pitch), s = Math.sin(0.03 + pitch);
      let ny = c * y + s * z, nz = -s * y + c * z;
      y = ny; z = nz;
      c = Math.cos(0.05 + yaw); s = Math.sin(0.05 + yaw);
      let nx = c * x + s * z; nz = -s * x + c * z;
      return [nx, y, nz];
    
  };
  const c0 = apply(1, 0, 0);
  const c1 = apply(0, 1, 0);
  const c2 = apply(0, 0, 1);
  const rot = new Float32Array([c0[0], c0[1], c0[2], c1[0], c1[1], c1[2], c2[0], c2[1], c2[2]]);
  const inv = new Float32Array([c0[0], c1[0], c2[0], c0[1], c1[1], c2[1], c0[2], c1[2], c2[2]]);
  return { rot, inv };
}

function computeSculptureRect(sculpture, invRot, zoom, shiftX, shiftY, tw, th) {
  const roY = 0.22, roZ = 8.45;
  const tgtY = -0.07;
  let wwy = tgtY - roY, wwz = -roZ;
  const wwl = Math.hypot(wwy, wwz);
  wwy /= wwl; wwz /= wwl;
  const vvy = -wwz, vvz = wwy;

  const hx = 0.62;
  const hy = 1.08;
  const hz = 0.62;
  const rG = 0.54;
  const minDim = Math.min(tw, th);

  let minX = tw, minY = th, maxX = 0, maxY = 0;
  const proj = (wx, wy, wz) => {
    const dy = wy - roY, dz = wz - roZ;
    const z = Math.max(0.5, dy * wwy + dz * wwz);
    const px = (wx * 2.62) / z;
    const py = ((dy * vvy + dz * vvz) * 2.62) / z;
    const fx = (px * zoom + shiftX) * minDim + 0.5 * tw;
    const fy = (py * zoom + shiftY) * minDim + 0.5 * th;
    if (fx < minX) minX = fx;
    if (fx > maxX) maxX = fx;
    if (fy < minY) minY = fy;
    if (fy > maxY) maxY = fy;
  };
  for (let sx = -1; sx <= 1; sx += 2) {
    for (let sy = -1; sy <= 1; sy += 2) {
      for (let sz = -1; sz <= 1; sz += 2) {
        const lx = sx * hx, ly = sy * hy, lz = sz * hz;
        proj(
          invRot[0] * lx + invRot[3] * ly + invRot[6] * lz,
          invRot[1] * lx + invRot[4] * ly + invRot[7] * lz,
          invRot[2] * lx + invRot[5] * ly + invRot[8] * lz
        );
      }
    }
  }
  proj( rG, 0, 0); proj(-rG, 0, 0);
  proj(0,  rG, 0); proj(0, -rG, 0);
  proj(0, 0,  rG); proj(0, 0, -rG);

  const pad = 12;
  const x0 = Math.max(0, Math.min(tw, Math.floor(minX - pad)));
  const y0 = Math.max(0, Math.min(th, Math.floor(minY - pad)));
  const x1 = Math.max(x0, Math.min(tw, Math.ceil(maxX + pad)));
  const y1 = Math.max(y0, Math.min(th, Math.ceil(maxY + pad)));
  return [x0, y0, x1, y1];
}

// Bookend 3D sculpture choreography: full-stage Hero opening -> dissolves cleanly during middle editorial sections -> centered Finale reprise!
// [s, offX, offY, zoom, yaw, pitch, spinOrTwist, slitMix, floorVis, dotScale, dayMix]

const ACTS_INVAR_DESKTOP = [
  [0.00, 0.00, 0.02, 0.94, 0.04,  0.02, 0.00, 1.00, 1.00, 1.00, 0.00], // Hero opening (unobstructed diagonals)
  [0.24, 0.00, 0.01, 1.22, 0.52,  0.08, 0.65, 0.50, 0.35, 1.14, 0.00], // Dissolve out into Act 1
  [0.78, 0.32, 0.02, 1.10, 2.55,  0.05, 2.45, 0.65, 0.55, 1.10, 0.00], // Re-emerge right-side into Finale
  [1.00, 0.42, 0.02, 0.96, 3.18,  0.00, 3.14, 1.00, 1.00, 1.00, 0.00], // Finale right-stage centerpiece (zero text clash!)
];


const ACTS_INVAR_MOBILE = [
  [0.00, 0.00, -0.04, 0.86, 0.04, 0.00, 0.00, 1.00, 0.90, 1.00, 0.00],
  [1.00, 0.00,  0.02, 1.00, 3.18, 0.00, 3.14, 1.00, 0.92, 1.00, 0.00],
];

// Fritsch-Carlson monotonic cubic Hermite (PCHIP) spline: C1 smooth velocity across acts, zero overshoot!
function buildPchipTables(acts) {
  const n = acts.length;
  const cols = acts[0].length;
  const slopes = Array.from({ length: n }, () => new Float64Array(cols));
  const h = new Float64Array(n - 1);
  for (let i = 0; i < n - 1; i++) h[i] = Math.max(1e-5, acts[i + 1][0] - acts[i][0]);
  for (let k = 1; k < cols; k++) {
    const d = new Float64Array(n - 1);
    for (let i = 0; i < n - 1; i++) d[i] = (acts[i + 1][k] - acts[i][k]) / h[i];
    slopes[0][k] = d[0];
    slopes[n - 1][k] = d[n - 2];
    for (let i = 1; i < n - 1; i++) {
      if (d[i - 1] * d[i] <= 0) {
        slopes[i][k] = 0;
      } else {
        const w1 = 2 * h[i] + h[i - 1];
        const w2 = h[i] + 2 * h[i - 1];
        slopes[i][k] = (w1 + w2) / (w1 / d[i - 1] + w2 / d[i]);
      }
    }
  }
  return { acts, slopes, h };
}

const PCHIP_INVAR_DESKTOP = buildPchipTables(ACTS_INVAR_DESKTOP);
const PCHIP_INVAR_MOBILE = buildPchipTables(ACTS_INVAR_MOBILE);

function sampleActs(table, s) {
  const { acts, slopes, h } = table;
  const c = Math.max(0, Math.min(1, s));
  for (let i = 0; i < acts.length - 1; i++) {
    const a = acts[i], b = acts[i + 1];
    if (c <= b[0] || i === acts.length - 2) {
      const dx = h[i];
      const t = Math.max(0, Math.min(1, (c - a[0]) / dx));
      const t2 = t * t, t3 = t2 * t;
      const h00 = 2 * t3 - 3 * t2 + 1;
      const h10 = t3 - 2 * t2 + t;
      const h01 = -2 * t3 + 3 * t2;
      const h11 = t3 - t2;
      const out = new Array(a.length);
      out[0] = c;
      for (let k = 1; k < a.length; k++) {
        out[k] = h00 * a[k] + h10 * dx * slopes[i][k] + h01 * b[k] + h11 * dx * slopes[i + 1][k];
      }
      return out;
    }
  }
  return acts[acts.length - 1];
}

async function loadPionWasm(wasmUrl) {
  if (typeof document !== 'undefined' && document.documentElement.dataset.hasWasm === '0') return null;
  const resp = await fetch(wasmUrl);
  if (resp.status === 404) {
    return null;
  }
  if (!resp.ok) {
    throw new Error(`Failed to fetch ${wasmUrl}: HTTP ${resp.status}`);
  }
  const rtUrl = new URL('./pion_wasm_rt_web.mjs', new URL(wasmUrl, import.meta.url)).href;
  const { createPionRuntime } = await import(rtUrl);
  const rt = createPionRuntime();
  const bytes = await resp.arrayBuffer();
  const { instance } = await WebAssembly.instantiate(bytes, rt.imports);
  rt.bindExports(instance.exports);
  if (typeof instance.exports.main === 'function') {
    instance.exports.main(0, 0n);
  }
  instance.exports.brand_init();
  return { exports: instance.exports, sizeKB: (bytes.byteLength / 1024).toFixed(1) };
}

export async function mountSculptureBackdrop({
  canvas,
  sculpture = 'invar',
  wasmUrl = './assets/brand_rt.wasm',
  initialTheme = 'auto',
  onReady = null,
  onScrollFrame = null,
}) {
  const BOOT_T0 = performance.now();
  const IS_MOBILE = (window.matchMedia && window.matchMedia('(pointer: coarse)').matches) || /Android|iPhone|iPad|iPod|Mobile/i.test(navigator.userAgent);
  const REDUCED_MOTION = window.matchMedia && window.matchMedia('(prefers-reduced-motion: reduce)').matches;
  const qs = new URLSearchParams(location.search);
  const isPlateRender = qs.get('plate') === '1';
  const useMobilePlates = !isPlateRender && (IS_MOBILE || window.innerWidth <= 900);
  const snapPasses = qs.has('snap') ? Math.min(36, Math.max(1, parseInt(qs.get('snap'), 10) || 12)) : 0;
  const TARGET_MAX_PASSES = snapPasses > 0 ? snapPasses : 12;

  if (useMobilePlates) {
    document.documentElement.classList.add('is-mobile-plates');
    let mTheme = initialTheme;
    let scheduled = false;
    const galleryEl = document.querySelector('#showcase');
    const plateEls = Array.from(document.querySelectorAll('.mobile-plate-img'));

    const computeMobileState = () => {
      const maxS = Math.max(1, document.documentElement.scrollHeight - window.innerHeight);
      const s = Math.max(0, Math.min(1, window.scrollY / maxS));
      const dayMix = mTheme === 'daylight' ? 1.0 : 0.0;
      if (onScrollFrame) onScrollFrame(s, dayMix, 0, 0);
      if (!REDUCED_MOTION && plateEls.length) {
        const vh = window.innerHeight || 844;
        for (const img of plateEls) {
          const r = img.parentElement.getBoundingClientRect();
          const p = Math.max(-1, Math.min(1, (r.top + r.height * 0.5 - vh * 0.5) / vh));
          img.style.transform = `translate3d(0, ${(p * -14).toFixed(1)}px, 0) scale(${(1.03 - Math.abs(p) * 0.03).toFixed(3)})`;
        }
      }
    };
    const scheduleMobile = () => {
      if (scheduled) return;
      scheduled = true;
      requestAnimationFrame(() => { scheduled = false; computeMobileState(); });
    };
    window.addEventListener('scroll', scheduleMobile, { passive: true });
    window.addEventListener('resize', scheduleMobile, { passive: true });
    computeMobileState();
    const firstFrameMs = Math.round(performance.now() - BOOT_T0);
    if (onReady) onReady({ firstFrameMs, sizeKB: '0.0', wasmActive: false, dpr: window.devicePixelRatio || 2, mode: 'mobile-plates' });
    return { setTheme(next) { mTheme = next; computeMobileState(); } };
  }

  const gl = canvas.getContext('webgl2', {
    antialias: false,
    alpha: false,
    depth: false,
    stencil: false,
    preserveDrawingBuffer: snapPasses > 0,
    powerPreference: 'high-performance',
  });
  if (!gl) { canvas.classList.add('is-live'); return { setTheme() {} }; }

  let W = null;
  let wasmSizeKB = '0.0';
  try {
    const wasmMod = await loadPionWasm(wasmUrl);
    if (wasmMod) {
      W = wasmMod.exports;
      wasmSizeKB = wasmMod.sizeKB;
    }
  } catch (err) {
    console.error('[invar-site] Failed to initialize Pion Wasm32 physics runtime:', err);
  }

  const hasFloat = !!gl.getExtension('EXT_color_buffer_float');
  const parallelExt = gl.getExtension('KHR_parallel_shader_compile');

  const startProgram = (vsSrc, fsSrc) => {
    const vs = gl.createShader(gl.VERTEX_SHADER); gl.shaderSource(vs, vsSrc); gl.compileShader(vs);
    const fs = gl.createShader(gl.FRAGMENT_SHADER); gl.shaderSource(fs, fsSrc); gl.compileShader(fs);
    const prog = gl.createProgram(); gl.attachShader(prog, vs); gl.attachShader(prog, fs); gl.linkProgram(prog);
    return { prog, vs, fs };
  };
  const finalizeProgram = (p) => {
    if (!gl.getProgramParameter(p.prog, gl.LINK_STATUS)) {
      throw new Error(gl.getProgramInfoLog(p.prog) || gl.getShaderInfoLog(p.fs) || gl.getShaderInfoLog(p.vs));
    }
    gl.deleteShader(p.vs); gl.deleteShader(p.fs);
    return p.prog;
  };

  const pEnv = startProgram(VS_FULL, FS_ENV);
  const pBg = startProgram(VS_FULL, FS_BG);
  const pSculp = startProgram(VS_RECT, FS_SCULP_INVAR);
  const pTaau = startProgram(VS_FULL, FS_TAAU);
  const pRcas = startProgram(VS_FULL, FS_RCAS);
  const vao = gl.createVertexArray();
  gl.bindVertexArray(vao);

  let envHdr = hasFloat;
  const ENV_W = 128, ENV_H = 64;
  const envTex = gl.createTexture();
  const envFbo = gl.createFramebuffer();
  const allocEnv = (useFloat) => {
    gl.bindTexture(gl.TEXTURE_2D, envTex);
    gl.texImage2D(gl.TEXTURE_2D, 0, useFloat ? gl.RGBA16F : gl.RGBA8, ENV_W, ENV_H, 0, gl.RGBA, useFloat ? gl.HALF_FLOAT : gl.UNSIGNED_BYTE, null);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR_MIPMAP_LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.REPEAT);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
    gl.bindFramebuffer(gl.FRAMEBUFFER, envFbo);
    gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, envTex, 0);
    return gl.checkFramebufferStatus(gl.FRAMEBUFFER) === gl.FRAMEBUFFER_COMPLETE;
  };
  if (envHdr && !allocEnv(true)) { envHdr = false; allocEnv(false); }
  else if (!envHdr) allocEnv(false);
  gl.bindFramebuffer(gl.FRAMEBUFFER, null);

  const ctx = {
    gl, hasFloat, envHdr, parallelExt, pEnv, pBg, pSculp, pTaau, pRcas, vao, envTex, envFbo,
    envKey: '', ready: false,
    progEnv: null, progBg: null, progSculp: null, progTaau: null, progRcas: null,
    envL: null, bgL: null, scL: null, tL: null, rL: null,
    histTex: [null, null], histFbo: [null, null], histIdx: 0,
    bgTex: null, bgFbo: null, sculpTex: null, motionTex: null, sculpFbo: null,
    outW: 0, outH: 0, capW: 0, capH: 0, prevTw: 0, prevTh: 0, dpr: 2,
    renderScale: (snapPasses > 0 || isPlateRender) ? 1.0 : 0.92,
    frameIdx: 0, accum: 0, presented: false, historyValid: false,
    lastVals: null, prevInvRot: null, prevShift: [0, 0], prevZoom: 1.08,
    prevRect: null,
    emaMs: 14.0, slowStreak: 0, fastStreak: 0,
  };

  const getLocs = (prog, names) => {
    const o = {};
    for (const n of names) o[n] = gl.getUniformLocation(prog, n);
    return o;
  };

  const pollReady = (forceSync) => {
    if (ctx.ready) return true;
    if (!forceSync && ctx.parallelExt) {
      const ext = ctx.parallelExt;
      for (const p of [ctx.pEnv, ctx.pBg, ctx.pSculp, ctx.pTaau, ctx.pRcas]) {
        if (!gl.getProgramParameter(p.prog, ext.COMPLETION_STATUS_KHR)) return false;
      }
    }
    ctx.progEnv = finalizeProgram(ctx.pEnv);
    ctx.progBg = finalizeProgram(ctx.pBg);
    ctx.progSculp = finalizeProgram(ctx.pSculp);
    ctx.progTaau = finalizeProgram(ctx.pTaau);
    ctx.progRcas = finalizeProgram(ctx.pRcas);

    ctx.envL = getLocs(ctx.progEnv, ['u_dayMix', 'u_light', 'u_envHdr', 'u_slitMix']);
    ctx.bgL = getLocs(ctx.progBg, [
      'u_res', 'u_offset', 'u_zoom', 'u_j0', 'u_dayMix', 'u_light', 'u_slitMix',
      'u_floorVis', 'u_dotScale', 'u_rotMat', 'u_time',
    ]);
    ctx.scL = getLocs(ctx.progSculp, [
      'u_rect', 'u_envTex', 'u_envHdr', 'u_res', 'u_offset', 'u_zoom',
      'u_prevShift', 'u_prevZoom', 'u_rotMat', 'u_invRotMat', 'u_prevInvRotMat',
      'u_twistCS', 'u_gapH', 'u_j0', 'u_zero', 'u_dayMix', 'u_light', 'u_slitMix',
    ]);
    ctx.tL = getLocs(ctx.progTaau, [
      'u_bgTex', 'u_sculpTex', 'u_motionTex', 'u_histTex', 'u_traceRes', 'u_capRes', 'u_outRes',
      'u_sculpRectUV', 'u_j0', 'u_reset', 'u_moving',
    ]);
    ctx.rL = getLocs(ctx.progRcas, ['u_tex', 'u_res', 'u_sculpRectUV', 'u_sharp']);
    ctx.ready = true;
    return true;
  };

  const makeTex = (w, h, internalFmt, fmt, type, filter) => {
    const t = gl.createTexture();
    gl.bindTexture(gl.TEXTURE_2D, t);
    gl.texImage2D(gl.TEXTURE_2D, 0, internalFmt, w, h, 0, fmt, type, null);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, filter);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, filter);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
    return t;
  };

  // Fixed-capacity allocation (ThreeRT Prepared::Ready pattern): zero reallocation on dynamic scale changes!
  const ensureTargets = () => {
    const rawDpr = window.devicePixelRatio || 1;
    const cssW = Math.max(1, window.innerWidth);
    const cssH = Math.max(1, window.innerHeight);
    const maxOutW = isPlateRender ? 1800 : 2880;
    const dpr = Math.min(Math.max(rawDpr, 1.5), 2.0, maxOutW / cssW);
    const outW = Math.max(1, Math.round(cssW * dpr));
    const outH = Math.max(1, Math.round(cssH * dpr));

    if (ctx.outW === outW && ctx.outH === outH && ctx.histTex[0]) return;

    canvas.width = outW; canvas.height = outH;
    ctx.outW = outW; ctx.outH = outH; ctx.dpr = dpr;
    ctx.capW = outW; ctx.capH = outH;
    ctx.prevTw = 0; ctx.prevTh = 0;
    ctx.historyValid = false; ctx.accum = 0; ctx.presented = false; ctx.lastVals = null; ctx.prevRect = null;

    for (let i = 0; i < 2; i++) {
      if (ctx.histTex[i]) gl.deleteTexture(ctx.histTex[i]);
      if (ctx.histFbo[i]) gl.deleteFramebuffer(ctx.histFbo[i]);
      const t = makeTex(outW, outH, gl.RGBA8, gl.RGBA, gl.UNSIGNED_BYTE, gl.LINEAR);
      const fb = gl.createFramebuffer();
      gl.bindFramebuffer(gl.FRAMEBUFFER, fb);
      gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, t, 0);
      ctx.histTex[i] = t; ctx.histFbo[i] = fb;
    }

    for (const t of [ctx.bgTex, ctx.sculpTex, ctx.motionTex]) if (t) gl.deleteTexture(t);
    for (const fb of [ctx.bgFbo, ctx.sculpFbo]) if (fb) gl.deleteFramebuffer(fb);

    ctx.bgTex = makeTex(ctx.capW, ctx.capH, gl.RGBA8, gl.RGBA, gl.UNSIGNED_BYTE, gl.LINEAR);
    ctx.bgFbo = gl.createFramebuffer();
    gl.bindFramebuffer(gl.FRAMEBUFFER, ctx.bgFbo);
    gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, ctx.bgTex, 0);

    ctx.sculpTex = makeTex(ctx.capW, ctx.capH, gl.RGBA8, gl.RGBA, gl.UNSIGNED_BYTE, gl.NEAREST);
    ctx.motionTex = makeTex(ctx.capW, ctx.capH, ctx.hasFloat ? gl.RG16F : gl.RGBA8, ctx.hasFloat ? gl.RG : gl.RGBA, ctx.hasFloat ? gl.HALF_FLOAT : gl.UNSIGNED_BYTE, gl.NEAREST);
    ctx.sculpFbo = gl.createFramebuffer();
    gl.bindFramebuffer(gl.FRAMEBUFFER, ctx.sculpFbo);
    gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, ctx.sculpTex, 0);
    gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT1, gl.TEXTURE_2D, ctx.motionTex, 0);
    gl.drawBuffers([gl.COLOR_ATTACHMENT0, gl.COLOR_ATTACHMENT1]);
    gl.disable(gl.SCISSOR_TEST);
    gl.clearBufferfv(gl.COLOR, 0, [0, 0, 0, 0]);
    gl.clearBufferfv(gl.COLOR, 1, [0, 0, 0, 0]);
    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
  };

  let themeMode = initialTheme;
  let scrollTarget = 0, scrollCur = 0, scrollVel = 0;
  let lightTarget = [0, 0], lightCur = [0, 0], lightVel = [0, 0];
  let ambientT = 0;
  const ambientActive = !REDUCED_MOTION && !isPlateRender && snapPasses === 0;
  const heroEl = document.getElementById('top');
  const finaleEl = document.getElementById('finale');
  const galleryEl = document.querySelector('#showcase');
  const smooth01 = (v) => { const c = Math.max(0, Math.min(1, v)); return c * c * (3 - 2 * c); };
  let firstFrameMs = 0;
  let rafRunning = false;
  let lastT = performance.now();
  let lastCanvasVis = -1;

  const updateScrollTarget = () => {
    const maxS = Math.max(1, document.documentElement.scrollHeight - window.innerHeight);
    scrollTarget = Math.max(0, Math.min(1, window.scrollY / maxS));
  };
  updateScrollTarget();
  scrollCur = scrollTarget;
  if (W && typeof W.brand_snap_scroll === 'function') {
    W.brand_snap_scroll(scrollCur);
  }
  let userHasScrolled = false;
  const markUserScroll = () => { userHasScrolled = true; };
  window.addEventListener('wheel', markUserScroll, { passive: true, once: true });
  window.addEventListener('touchstart', markUserScroll, { passive: true, once: true });
  window.addEventListener('pointerdown', markUserScroll, { passive: true, once: true });
  window.addEventListener('keydown', markUserScroll, { passive: true, once: true });

  function stepFrame(dt, forceSync) {
    if (!pollReady(forceSync)) return true;

    if (ambientActive) ambientT += dt;

    if (!userHasScrolled && performance.now() - BOOT_T0 < 1200) {
      updateScrollTarget();
      scrollCur = scrollTarget;
      scrollVel = 0;
      if (W && typeof W.brand_snap_scroll === 'function') {
        W.brand_snap_scroll(scrollCur);
      }
    }
    let wasmScroll = scrollCur;
    if (W) {
      W.brand_tick(dt, scrollTarget, lightTarget[0], lightTarget[1], REDUCED_MOTION ? 1 : 0);
      scrollCur = W.brand_get(0);
      scrollVel = W.brand_get(1);
      wasmScroll = W.brand_get(2);
      lightCur[0] = W.brand_get(3);
      lightVel[0] = W.brand_get(4);
      lightCur[1] = W.brand_get(5);
      lightVel[1] = W.brand_get(6);
    } else {
      [scrollCur, scrollVel] = REDUCED_MOTION ? [scrollTarget, 0] : springStep(scrollCur, scrollVel, scrollTarget, 11.0, dt);
      [lightCur[0], lightVel[0]] = springStep(lightCur[0], lightVel[0], lightTarget[0], 7.0, dt);
      [lightCur[1], lightVel[1]] = springStep(lightCur[1], lightVel[1], lightTarget[1], 7.0, dt);
      wasmScroll = scrollCur;
    }
    const s = scrollCur;
    window.__brandScroll = { scrollCur: +scrollCur.toFixed(4), wasmScroll: +wasmScroll.toFixed(4), wasmActive: !!W };
    const vh = window.innerHeight || 900;

    // DOM-coupled bookend visibility: 1.0 on Hero & Finale, smoothly dissolves to 0.0 across middle editorial stages!
    let canvasVis = 1.0;
    if (!isPlateRender && snapPasses === 0) {
      let heroVis = 0.0, finaleVis = 0.0;
      if (heroEl) {
        const hr = heroEl.getBoundingClientRect();
        heroVis = smooth01((hr.bottom - vh * 0.08) / (vh * 0.72));
      }
      if (finaleEl) {
        const fr = finaleEl.getBoundingClientRect();
        finaleVis = smooth01((vh - fr.top - vh * 0.08) / (vh * 0.62));
      }
      canvasVis = Math.max(heroVis, finaleVis);
    }
    if (ctx.presented && Math.abs(canvasVis - lastCanvasVis) > 0.002) {
      lastCanvasVis = canvasVis;
      canvas.style.opacity = canvasVis.toFixed(3);
    }

    // Consistent polarity across entire page (zero mid-scroll white flash in Dark Mode!)
    const dayMix = themeMode === 'daylight' ? 1.0 : 0.0;

    if (onScrollFrame) onScrollFrame(s, dayMix, lightCur[0], lightCur[1]);

    // Pause all 5 WebGL passes completely (0% GPU!) when reading middle editorial sections!
    const settling = (Math.abs(scrollCur - scrollTarget) > 0.00025 || Math.abs(scrollVel) > 0.0008) ||
                     (Math.abs(lightCur[0] - lightTarget[0]) > 0.0015 || Math.abs(lightVel[0]) > 0.004) ||
                     (Math.abs(lightCur[1] - lightTarget[1]) > 0.0015 || Math.abs(lightVel[1]) > 0.004);
    if (canvasVis < 0.004 && ctx.presented) {
      return settling;
    }

    const isNarrow = window.innerWidth <= 980;
    const pchipTbl = (isNarrow ? PCHIP_INVAR_MOBILE : PCHIP_INVAR_DESKTOP);
    const act = sampleActs(pchipTbl, s);

    // 100% rigid-body zero-gravity autonomous gallery drift (room & dot wall stay rock-solid still;
    // sculpture rotates/precesses organically in front of the architectural slit light with exact TAAU motion vectors!)
    let ambYaw = 0, ambPitch = 0, ambSpin = 0;
    if (ambientActive) {
      const t = ambientT;
              ambYaw   = t * 0.088 + Math.sin(t * 0.19) * 0.038;                         // Dignified monolith rotation (~71s/rev)
        ambPitch = Math.sin(t * 0.15 + 0.5) * 0.042 + Math.sin(t * 0.241 + 1.9) * 0.016;
        ambSpin  = Math.sin(t * 0.12 + 1.2) * 0.028;                               // Subtle weightless 3D bank
      
    }

    const effLx = lightCur[0];
    const effLy = lightCur[1];

    let offX = act[1], offY = act[2], zoom = act[3];
    let yaw = act[4] + lightCur[0] * 0.26 + ambYaw;
    let pitch = act[5] + lightCur[1] * 0.16 + ambPitch;
    // Pion carries scroll rotation as rigid in-plane orbit (zero inside-out distortion, exact motion vectors!)
    let spin = ambSpin;
    let twist = act[6] + (wasmScroll - s) * 0.32;
    let slitMix = act[7], floorVis = act[8], dotScale = act[9];

    if (isPlateRender) {
      offX = 0.0; offY = dayMix > 0.5 ? 0.05 : 0.02;
      zoom = 1.16;
      yaw = 0.06;
      pitch = 0.02; twist = 0.00; spin = 0.0;
      slitMix = dayMix > 0.5 ? 0.0 : 1.0;
      floorVis = dayMix > 0.5 ? 0.90 : 1.0;
      dotScale = 1.0;
      lightCur[0] = 0.08; lightCur[1] = -0.05;
    }

    const stateVals = [dayMix, offX, offY, zoom, yaw, pitch, spin, twist, effLx, effLy, slitMix, floorVis, dotScale];
    ensureTargets();

    const moving = !sameState(ctx.lastVals, stateVals);
    if (moving) {
      ctx.lastVals = stateVals.slice();
      ctx.accum = 0;
    }
    const isMoving = moving || settling || ambientActive;

    if (!isMoving && ctx.accum >= TARGET_MAX_PASSES && ctx.presented) {
      return false; // 0% idle CPU/GPU when reduced-motion!
    }

    const tw = Math.max(1, Math.min(ctx.capW, Math.round(ctx.outW * ctx.renderScale)));
    const th = Math.max(1, Math.min(ctx.capH, Math.round(ctx.outH * ctx.renderScale)));
    const scaleChanged = (tw !== ctx.prevTw || th !== ctx.prevTh);
    ctx.prevTw = tw; ctx.prevTh = th;

    // Pass 0: Smooth high-precision 128x64 v18.0 env dome (zero discrete lighting steps on mouse/scroll!)
    const q = (v) => Math.round(v * 80);
    const envKey = `${q(dayMix)}_${q(effLx)}_${q(effLy)}_${q(slitMix)}`;
    if (ctx.envKey !== envKey) {
      ctx.envKey = envKey;
      gl.disable(gl.SCISSOR_TEST);
      gl.bindVertexArray(ctx.vao);
      gl.bindFramebuffer(gl.FRAMEBUFFER, ctx.envFbo);
      gl.viewport(0, 0, ENV_W, ENV_H);
      gl.useProgram(ctx.progEnv);
      gl.uniform1f(ctx.envL.u_dayMix, dayMix);
      gl.uniform2f(ctx.envL.u_light, effLx, effLy);
      gl.uniform1f(ctx.envL.u_envHdr, ctx.envHdr ? 1.0 : 0.0);
      gl.uniform1f(ctx.envL.u_slitMix, slitMix);
      gl.drawArrays(gl.TRIANGLES, 0, 3);
      gl.bindTexture(gl.TEXTURE_2D, ctx.envTex);
      gl.generateMipmap(gl.TEXTURE_2D);
    }

    const { rot, inv } = buildRotPair(sculpture, yaw, pitch, spin);
    const minDim = Math.min(tw, th);
    const anchorX = offX - effLx * 0.042;
    const anchorY = offY + effLy * 0.030;
    const shiftX = anchorX * (tw / minDim) * 0.5;
    const shiftY = anchorY * 0.5;
    if (!ctx.prevInvRot) {
      ctx.prevInvRot = inv;
      ctx.prevShift = [shiftX, shiftY];
      ctx.prevZoom = zoom;
    }

    const jIdx = (ctx.frameIdx % 16) + 1;
    const jx = (ctx.frameIdx === 0 && snapPasses === 0) ? 0.0 : (halton(jIdx, 2) - 0.5);
    const jy = (ctx.frameIdx === 0 && snapPasses === 0) ? 0.0 : (halton(jIdx, 3) - 0.5);
    // Analytic AA background is un-accumulated during motion -> zero subpixel jitter eliminates micro-dot crawl!
    const bgJx = isMoving ? 0.0 : jx;
    const bgJy = isMoving ? 0.0 : jy;

    gl.bindVertexArray(ctx.vao);

    // === PASS 1: Exact v18.0 Studio Backdrop + Analytic Lensing + Floor ===
    gl.enable(gl.SCISSOR_TEST);
    gl.scissor(0, 0, tw, th);
    gl.bindFramebuffer(gl.FRAMEBUFFER, ctx.bgFbo);
    gl.viewport(0, 0, tw, th);
    gl.useProgram(ctx.progBg);
    gl.uniform2f(ctx.bgL.u_res, tw, th);
    gl.uniform2f(ctx.bgL.u_offset, offX, offY);
    gl.uniform1f(ctx.bgL.u_zoom, zoom);
    gl.uniform2f(ctx.bgL.u_j0, bgJx, bgJy);
    gl.uniform1f(ctx.bgL.u_dayMix, dayMix);
    gl.uniform2f(ctx.bgL.u_light, effLx, effLy);
    gl.uniform1f(ctx.bgL.u_slitMix, slitMix);
    gl.uniform1f(ctx.bgL.u_floorVis, floorVis);
    gl.uniform1f(ctx.bgL.u_dotScale, dotScale);
    gl.uniformMatrix3fv(ctx.bgL.u_rotMat, false, rot);
    gl.uniform1f(ctx.bgL.u_time, ambientActive ? ambientT : 1.6);
    gl.drawArrays(gl.TRIANGLES, 0, 3);

    // === PASS 2: TIGHT SCISSORED SCULPTURE RAYMARCHER (EXACT v18.0 VELVET MATTE OBSIDIAN) ===
    const rect = computeSculptureRect(sculpture, inv, zoom, shiftX, shiftY, tw, th);
    gl.bindFramebuffer(gl.FRAMEBUFFER, ctx.sculpFbo);
    gl.drawBuffers([gl.COLOR_ATTACHMENT0, gl.COLOR_ATTACHMENT1]);
    gl.viewport(0, 0, tw, th);

    if (scaleChanged || !ctx.prevRect) {
      gl.disable(gl.SCISSOR_TEST);
      gl.clearBufferfv(gl.COLOR, 0, [0, 0, 0, 0]);
      gl.clearBufferfv(gl.COLOR, 1, [0, 0, 0, 0]);
      gl.enable(gl.SCISSOR_TEST);
    } else {
      const clr = [
        Math.min(ctx.prevRect[0], rect[0]),
        Math.min(ctx.prevRect[1], rect[1]),
        Math.min(ctx.capW, Math.max(ctx.prevRect[2], rect[2])),
        Math.min(ctx.capH, Math.max(ctx.prevRect[3], rect[3])),
      ];
      gl.scissor(clr[0], clr[1], Math.max(0, clr[2] - clr[0]), Math.max(0, clr[3] - clr[1]));
      gl.clearBufferfv(gl.COLOR, 0, [0, 0, 0, 0]);
      gl.clearBufferfv(gl.COLOR, 1, [0, 0, 0, 0]);
    }

    const rw = rect[2] - rect[0], rh = rect[3] - rect[1];
    if (rw > 0 && rh > 0) {
      gl.scissor(rect[0], rect[1], rw, rh);
      gl.useProgram(ctx.progSculp);
      gl.activeTexture(gl.TEXTURE1);
      gl.bindTexture(gl.TEXTURE_2D, ctx.envTex);
      gl.uniform4f(ctx.scL.u_rect, rect[0] / tw, rect[1] / th, rect[2] / tw, rect[3] / th);
      gl.uniform1i(ctx.scL.u_envTex, 1);
      gl.uniform1f(ctx.scL.u_envHdr, ctx.envHdr ? 1.0 : 0.0);
      gl.uniform2f(ctx.scL.u_res, tw, th);
      gl.uniform2f(ctx.scL.u_offset, offX, offY);
      gl.uniform1f(ctx.scL.u_zoom, zoom);
      gl.uniform2f(ctx.scL.u_prevShift, ctx.prevShift[0], ctx.prevShift[1]);
      gl.uniform1f(ctx.scL.u_prevZoom, ctx.prevZoom);
      gl.uniformMatrix3fv(ctx.scL.u_rotMat, false, rot);
      gl.uniformMatrix3fv(ctx.scL.u_invRotMat, false, inv);
      gl.uniformMatrix3fv(ctx.scL.u_prevInvRotMat, false, ctx.prevInvRot);
              const st = Math.sin(twist * 0.75);
        gl.uniform1f(ctx.scL.u_gapH, 0.132 + 0.018 * st * st);
      
      gl.uniform2f(ctx.scL.u_j0, jx, jy);
      gl.uniform1i(ctx.scL.u_zero, 0);
      gl.uniform1f(ctx.scL.u_dayMix, dayMix);
      gl.uniform2f(ctx.scL.u_light, effLx, effLy);
      gl.uniform1f(ctx.scL.u_slitMix, slitMix);
      gl.drawArrays(gl.TRIANGLE_STRIP, 0, 4);
    }
    ctx.prevRect = rect;
    gl.disable(gl.SCISSOR_TEST);

    const padU = 4 / tw, padV = 4 / th;
    const sU0 = Math.max(0, rect[0] / tw - padU);
    const sV0 = Math.max(0, rect[1] / th - padV);
    const sU1 = Math.min(1, rect[2] / tw + padU);
    const sV1 = Math.min(1, rect[3] / th + padV);

    // === PASS 3: ZERO-GHOSTING ThreeRT-GRADE TAAU (FULL NATIVE 2x RETINA) ===
    const writeHist = 1 - ctx.histIdx;
    gl.bindFramebuffer(gl.FRAMEBUFFER, ctx.histFbo[writeHist]);
    gl.viewport(0, 0, ctx.outW, ctx.outH);
    gl.useProgram(ctx.progTaau);
    gl.activeTexture(gl.TEXTURE0); gl.bindTexture(gl.TEXTURE_2D, ctx.bgTex);
    gl.activeTexture(gl.TEXTURE1); gl.bindTexture(gl.TEXTURE_2D, ctx.sculpTex);
    gl.activeTexture(gl.TEXTURE2); gl.bindTexture(gl.TEXTURE_2D, ctx.motionTex);
    gl.activeTexture(gl.TEXTURE3); gl.bindTexture(gl.TEXTURE_2D, ctx.histTex[ctx.histIdx]);
    gl.uniform1i(ctx.tL.u_bgTex, 0);
    gl.uniform1i(ctx.tL.u_sculpTex, 1);
    gl.uniform1i(ctx.tL.u_motionTex, 2);
    gl.uniform1i(ctx.tL.u_histTex, 3);
    gl.uniform2f(ctx.tL.u_traceRes, tw, th);
    gl.uniform2f(ctx.tL.u_capRes, ctx.capW, ctx.capH);
    gl.uniform2f(ctx.tL.u_outRes, ctx.outW, ctx.outH);
    gl.uniform4f(ctx.tL.u_sculpRectUV, sU0, sV0, sU1, sV1);
    gl.uniform2f(ctx.tL.u_j0, jx, jy);
    gl.uniform1f(ctx.tL.u_reset, (!ctx.historyValid || scaleChanged) ? 1.0 : 0.0);
    gl.uniform1f(ctx.tL.u_moving, isMoving ? 1.0 : 0.0);
    gl.drawArrays(gl.TRIANGLES, 0, 3);
    ctx.histIdx = writeHist;
    ctx.historyValid = true;

    // === PASS 4: SCULPTURE-SCOPED RCAS + IGN DITHERING -> CANVAS ===
    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
    gl.viewport(0, 0, ctx.outW, ctx.outH);
    gl.useProgram(ctx.progRcas);
    gl.activeTexture(gl.TEXTURE0);
    gl.bindTexture(gl.TEXTURE_2D, ctx.histTex[ctx.histIdx]);
    gl.uniform1i(ctx.rL.u_tex, 0);
    gl.uniform2f(ctx.rL.u_res, ctx.outW, ctx.outH);
    gl.uniform4f(ctx.rL.u_sculpRectUV, sU0, sV0, sU1, sV1);
    gl.uniform1f(ctx.rL.u_sharp, ctx.renderScale < 0.92 ? 0.22 : 0.10);
    gl.drawArrays(gl.TRIANGLES, 0, 3);

    ctx.prevInvRot = inv;
    ctx.prevShift = [shiftX, shiftY];
    ctx.prevZoom = zoom;
    ctx.frameIdx++;
    ctx.accum = isMoving ? 1 : (ctx.accum + 1);
    ctx.presented = true;

    if (!firstFrameMs) {
      firstFrameMs = Math.round(performance.now() - BOOT_T0);
      canvas.classList.add('is-live');
      lastCanvasVis = canvasVis;
      canvas.style.opacity = canvasVis.toFixed(3);
      if (onReady) onReady({ firstFrameMs, sizeKB: wasmSizeKB, wasmActive: !!W, dpr: ctx.dpr, mode: 'webgl-taau' });
    }
    return true;
  }

  function loop(now) {
    if (document.hidden) {
      rafRunning = false;
      return;
    }
    const rawMs = now - lastT;
    const dt = Math.min(0.05, Math.max(0.001, rawMs / 1000));
    lastT = now;

    // Zero-allocation viewport-only dynamic scale governor
    if (snapPasses === 0 && !isPlateRender && firstFrameMs > 0 && rawMs < 140) {
      ctx.emaMs = ctx.emaMs * 0.88 + rawMs * 0.12;
      if (ctx.emaMs > 24.0 && ctx.renderScale > 0.64) {
        ctx.slowStreak++;
        if (ctx.slowStreak > 12) {
          ctx.renderScale = Math.max(0.64, +(ctx.renderScale - 0.08).toFixed(2));
          ctx.slowStreak = 0;
        }
      } else if (ctx.emaMs < 11.0 && ctx.renderScale < 0.96) {
        ctx.fastStreak++;
        if (ctx.fastStreak > 24) {
          ctx.renderScale = Math.min(0.96, +(ctx.renderScale + 0.08).toFixed(2));
          ctx.fastStreak = 0;
        }
      } else {
        ctx.slowStreak = 0;
        ctx.fastStreak = 0;
      }
    }

    const more = stepFrame(dt, false);
    if (more && !document.hidden) requestAnimationFrame(loop);
    else rafRunning = false;
  }

  let wake = () => {
    if (snapPasses > 0 || rafRunning || document.hidden) return;
    rafRunning = true;
    lastT = performance.now();
    requestAnimationFrame(loop);
  };

  document.addEventListener('visibilitychange', () => {
    if (!document.hidden) wake();
  });

  window.addEventListener('pointermove', (e) => {
    if (e.pointerType !== 'mouse' || REDUCED_MOTION) return;
    const nx = (e.clientX / Math.max(1, window.innerWidth)) * 2 - 1;
    const ny = (e.clientY / Math.max(1, window.innerHeight)) * 2 - 1;
    if (Math.abs(nx - lightTarget[0]) > 0.005 || Math.abs(ny - lightTarget[1]) > 0.005) {
      lightTarget[0] = nx; lightTarget[1] = ny;
      if (lastCanvasVis < 0 || lastCanvasVis >= 0.004) wake();
    }
  }, { passive: true });
  document.addEventListener('mouseleave', () => { lightTarget = [0, 0]; if (lastCanvasVis < 0 || lastCanvasVis >= 0.004) wake(); });
  window.addEventListener('scroll', () => { updateScrollTarget(); wake(); }, { passive: true });
  window.addEventListener('resize', () => { updateScrollTarget(); ctx.accum = 0; ctx.historyValid = false; ctx.presented = false; wake(); }, { passive: true });

  if (snapPasses > 0) {
    await document.fonts.ready;
    await new Promise(r => setTimeout(r, 20));
    for (let i = 0; i < snapPasses; i++) stepFrame(0.016, true);
    gl.finish();
  } else {
    wake();
  }

  return {
    setTheme(next) {
      themeMode = next;
      ctx.accum = 0; ctx.envKey = ''; ctx.historyValid = false; ctx.presented = false; ctx.lastVals = null;
      if (snapPasses > 0) {
        for (let i = 0; i < snapPasses; i++) stepFrame(0.016, true);
        gl.finish();
      } else {
        wake();
      }
    },
  };
}
