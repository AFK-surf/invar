#!/usr/bin/env node
/**
 * Real-GPU Chromium verification for the WebGPU core rendering backend,
 * F1-F5 WebGL2 fallback paths, and custom fragment shaders drawn from the WGSL
 * `ShaderSource::portable` makes (zero external npm dependencies).
 *
 * Usage:
 *   node scripts/check-webgpu-core.mjs [--json]
 *   CHROME_BIN=/path/to/chrome-headless-shell node scripts/check-webgpu-core.mjs
 *   PIONC=/path/to/pionc node scripts/check-webgpu-core.mjs   (pionc translates the shaders' GLSL to WGSL)
 */

import fs from 'node:fs';
import http from 'node:http';
import os from 'node:os';
import path from 'node:path';
import { spawn, spawnSync } from 'node:child_process';
import { fileURLToPath } from 'node:url';

const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
const REPO_ROOT = path.resolve(__dirname, '..');
const HOST_JS_PATH = path.join(REPO_ROOT, 'web', 'host.js');
const HOST_WEBGPU_JS_PATH = path.join(REPO_ROOT, 'web', 'host_webgpu.js');
const JSON_MODE = process.argv.includes('--json');

// ---- custom shaders: the real GLSL bodies, translated to WGSL by `ShaderSource::portable` (run through pionc) ----

// A Pion `let NAME : String = "..." + "..."` literal's value (the shaders hold no interpolation).
function pionStringConst(file, decl) {
  const src = fs.readFileSync(path.join(REPO_ROOT, file), 'utf8');
  const at = src.indexOf(decl);
  if (at < 0) throw new Error(`${decl} not found in ${file}`);
  let i = at + decl.length;
  let out = '';
  for (;;) {
    while (/\s/.test(src[i])) i++;
    if (src[i] !== '"') throw new Error(`expected a string literal in ${file} at ${i}`);
    i++;
    while (src[i] !== '"') {
      if (src[i] === '\\') {
        const c = src[i + 1];
        out += c === 'n' ? '\n' : c === 't' ? '\t' : c;
        i += 2;
      } else {
        out += src[i++];
      }
    }
    i++;
    let j = i;
    while (/\s/.test(src[j])) j++;
    if (src[j] !== '+') break;
    i = j + 1;
  }
  return out;
}

const CUSTOM_GLSL = {
  field: pionStringConst('packages/shader_source/src/wgsl_test.pion', 'let wg_field : String = '),
  wallpaper: pionStringConst('packages/lg_pages/src/pages.pion', 'let wallpaper_shader_src : String = '),
  // where (0, 0) is: red grows right, green grows down
  orient: 'vec4 invar_frag(vec2 uv) { return vec4(uv.x, uv.y, 0.25, 1.0); }\n',
  // a source with detail at every mip level (4 stripes across, a vertical ramp), drawn RGBA16F with mips
  stripes: 'vec4 invar_frag(vec2 uv) {\n  float s = step(0.5, fract(uv.x * 4.0));\n  return vec4(s, uv.y, 1.0 - s * 0.5, 1.0);\n}\n',
  probe: 'vec4 lod_mix(vec2 uv) {\n  return mix(invar_tex0_lod(uv, 2.0), invar_tex0_lod(uv, 0.0), 0.5);\n}\n' +
    'vec4 invar_frag(vec2 uv) {\n  vec4 a = invar_tex0(uv);\n  vec4 img = invar_tex1(uv);\n  vec4 c = uv.x < 0.5 ? a : lod_mix(uv);\n' +
    '  return vec4(c.r, c.g, img.r * img.a, 1.0);\n}\n',
  solid: 'vec4 invar_frag(vec2 uv) { return vec4(0.2, 0.6, 0.9, 1.0); }\n',
  // derivative signs: WebGL2 is bottom-up, WebGPU top-down, and GLSL's dFdy must come out the same on both
  derivs: 'vec4 invar_frag(vec2 uv) {\n  float dy = dFdy(uv.y) * invar_res.y;\n  float dx = dFdx(uv.x) * invar_res.x;\n' +
    '  return vec4(step(0.0, dFdy(uv.y)), step(0.0, -dFdy(uv.y)), 0.5 + dx * 0.25, 0.5 + dy * 0.25);\n}\n',
  // a translucent result, stored as drawn (no blending into the cleared target)
  translucent: 'vec4 invar_frag(vec2 uv) { return vec4(uv.x * 0.5, uv.y * 0.5, 0.2, 0.25 + uv.x * 0.5); }\n',
};

function resolvePionc() {
  const cands = [
    process.env.PIONC,
    path.join(os.homedir(), '.pion', 'bin', 'pionc'),
    path.join(REPO_ROOT, '.pion', 'out', 'pionc2'),
  ];
  for (const c of cands) if (c && isExecutable(c)) return c;
  const res = spawnSync('which', ['pionc'], { encoding: 'utf8' });
  if (res.status === 0 && isExecutable(res.stdout.trim())) return res.stdout.trim();
  throw new Error('pionc not found: set PIONC to translate the custom shaders to WGSL');
}

function translateCustomShaders() {
  const pionc = resolvePionc();
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'invar-wgsl-'));
  try {
    fs.mkdirSync(path.join(dir, 'src'));
    fs.writeFileSync(path.join(dir, 'pion.toml'),
      `[package]\nname = "wgsl_dump"\nversion = "0.1.0"\n\n[dependencies]\nshader_source = { path = ${JSON.stringify(path.join(REPO_ROOT, 'packages', 'shader_source'))} }\n`);
    fs.writeFileSync(path.join(dir, 'src', 'main.pion'), [
      'import "shader_source"',
      '',
      'pub fn main(world : World) -> Int {',
      '  for i = 1; i < world_argc(world); i = i + 1 {',
      '    match fs_read(world, world_argv(world, i)) {',
      '      Ok(body) => io_println(world, "@@WGSL\\n" + shader_source::ShaderSource::portable(body).wgsl() + "@@END")',
      '      Err(e) => {',
      '        io_eprintln(world, e)',
      '        return 1',
      '      }',
      '    }',
      '  }',
      '  0',
      '}',
      '',
    ].join('\n'));
    const names = Object.keys(CUSTOM_GLSL);
    const files = names.map((n) => {
      const f = path.join(dir, n + '.glsl');
      fs.writeFileSync(f, CUSTOM_GLSL[n]);
      return f;
    });
    const res = spawnSync(pionc, ['run', dir, '--', ...files], { encoding: 'utf8', maxBuffer: 64 * 1024 * 1024 });
    if (res.status !== 0) throw new Error('pionc run failed: ' + (res.stderr || res.stdout));
    const outs = [...res.stdout.matchAll(/@@WGSL\n([\s\S]*?)@@END/g)].map((m) => m[1]);
    if (outs.length !== names.length) throw new Error('unexpected pionc output: ' + res.stdout.slice(0, 400));
    const wgsl = {};
    names.forEach((n, i) => {
      if (!outs[i]) throw new Error(`ShaderSource::portable gave no WGSL for ${n}`);
      wgsl[n] = outs[i];
    });
    return { glsl: CUSTOM_GLSL, wgsl, pionc };
  } finally {
    try { fs.rmSync(dir, { recursive: true, force: true }); } catch {}
  }
}

function isExecutable(p) {
  if (!p) return false;
  try {
    fs.accessSync(p, fs.constants.X_OK);
    return fs.statSync(p).isFile();
  } catch {
    return false;
  }
}

function findInPlaywrightCache(cacheDir) {
  if (!fs.existsSync(cacheDir)) return null;
  let entries;
  try { entries = fs.readdirSync(cacheDir); } catch { return null; }
  const sortDesc = (a, b) => b.localeCompare(a, undefined, { numeric: true });
  const shellDirs = entries.filter((e) => e.startsWith('chromium_headless_shell-')).sort(sortDesc);
  const fullDirs = entries.filter((e) => /^chromium-\d+/.test(e)).sort(sortDesc);
  const candidates = [];
  for (const dir of shellDirs) {
    const base = path.join(cacheDir, dir);
    candidates.push(
      path.join(base, 'chrome-headless-shell-mac-arm64', 'chrome-headless-shell'),
      path.join(base, 'chrome-headless-shell-mac-x64', 'chrome-headless-shell'),
      path.join(base, 'chrome-headless-shell-linux64', 'chrome-headless-shell'),
    );
  }
  for (const dir of fullDirs) {
    const base = path.join(cacheDir, dir);
    candidates.push(
      path.join(base, 'chrome-mac-arm64', 'Google Chrome for Testing.app', 'Contents', 'MacOS', 'Google Chrome for Testing'),
      path.join(base, 'chrome-mac', 'Chromium.app', 'Contents', 'MacOS', 'Chromium'),
      path.join(base, 'chrome-linux', 'chrome'),
      path.join(base, 'chrome-linux64', 'chrome'),
    );
  }
  for (const c of candidates) {
    if (isExecutable(c)) return c;
  }
  return null;
}

function findChromeBinary() {
  if (process.env.CHROME_BIN) {
    if (isExecutable(process.env.CHROME_BIN)) return process.env.CHROME_BIN;
    throw new Error(`CHROME_BIN is not executable: ${process.env.CHROME_BIN}`);
  }
  const home = os.homedir();
  for (const dir of [
    path.join(home, 'Library', 'Caches', 'ms-playwright'),
    path.join(home, '.cache', 'ms-playwright'),
  ]) {
    const found = findInPlaywrightCache(dir);
    if (found) return found;
  }
  for (const c of [
    '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome',
    '/Applications/Chromium.app/Contents/MacOS/Chromium',
  ]) {
    if (isExecutable(c)) return c;
  }
  for (const name of ['google-chrome', 'chromium', 'chromium-browser', 'chrome-headless-shell']) {
    const res = spawnSync('which', [name], { encoding: 'utf8' });
    if (res.status === 0) {
      const p = res.stdout.trim();
      if (isExecutable(p)) return p;
    }
  }
  throw new Error('No Chromium/Chrome binary found.');
}

function buildIframeHtml(mode) {
  let prelude = '';
  if (mode === 'f1') {
    prelude = `Object.defineProperty(navigator, 'gpu', { value: undefined, configurable: true });`;
  } else if (mode === 'f2') {
    prelude = `
      Object.defineProperty(navigator, 'gpu', {
        value: {
          getPreferredCanvasFormat: () => 'bgra8unorm',
          requestAdapter: async () => null,
        },
        configurable: true,
      });
    `;
  } else if (mode === 'f3b') {
    prelude = `
      const origGetCtx = HTMLCanvasElement.prototype.getContext;
      HTMLCanvasElement.prototype.getContext = function(kind, ...rest) {
        const ctx = origGetCtx.call(this, kind, ...rest);
        if (kind === 'webgpu' && ctx) {
          ctx.configure = () => { throw new Error('injected-configure-failure'); };
        }
        return ctx;
      };
    `;
  } else if (mode === 'f4') {
    prelude = `
      const realGpu = navigator.gpu;
      if (realGpu) {
        const origReqAdapter = realGpu.requestAdapter.bind(realGpu);
        window.__triggerWgpuLost = null;
        realGpu.requestAdapter = async (...a) => {
          const ad = await origReqAdapter(...a);
          if (!ad) return null;
          const origReqDev = ad.requestDevice.bind(ad);
          ad.requestDevice = async (...b) => {
            const dev = await origReqDev(...b);
            let lostResolve;
            const injectedLost = new Promise((r) => { lostResolve = r; });
            window.__triggerWgpuLost = () => lostResolve({ reason: 'unknown', message: 'injected-f4' });
            Object.defineProperty(dev, 'lost', {
              value: Promise.race([dev.lost, injectedLost]),
              configurable: true,
            });
            return dev;
          };
          return ad;
        };
      }
    `;
  } else if (mode === 'oldabi') {
    // a WebGPU module of ABI 3 from before custom shaders: its backend has no shaderCreate / shaderRun
    prelude = `
      const wrapFactory = (factory) => (B) => {
        const m = factory(B);
        const make = m.createWebGPUBackend;
        m.createWebGPUBackend = (p) => {
          const b = make(p);
          delete b.shaderCreate; delete b.shaderRun; delete b.shaderDestroy;
          return b;
        };
        return m;
      };
      let pend = null, host = null;
      Object.defineProperty(window, '__invarPendingWebGPU', {
        configurable: true,
        get: () => pend,
        set: (v) => { pend = v && v.factory ? { abi: v.abi, factory: wrapFactory(v.factory) } : v; },
      });
      Object.defineProperty(window, '__mbhost', {
        configurable: true,
        get: () => host,
        set: (v) => {
          host = v;
          const reg = v && v._registerWebGPUFactory;
          if (reg) v._registerWebGPUFactory = (abi, factory) => reg(abi, wrapFactory(factory));
        },
      });
    `;
  } else if (mode === 'f5') {
    prelude = `
      window.__adapterCalls = 0;
      if (navigator.gpu) {
        const orig = navigator.gpu.requestAdapter.bind(navigator.gpu);
        navigator.gpu.requestAdapter = (...a) => { window.__adapterCalls++; return orig(...a); };
      }
    `;
  }
  return `<!doctype html><html><head><meta charset="utf-8"><style>
    html,body{margin:0;padding:0;overflow:hidden;background:#fff}
    #c{position:fixed;inset:0;width:256px;height:192px;display:block}
  </style></head><body>
    <canvas id="c"></canvas>
    <textarea id="ime"></textarea>
    <script>${prelude}</script>
    <script src="/host.js"></script>
  </body></html>`;
}

function buildDriverHtml() {
  return `<!doctype html><html><head><meta charset="utf-8"></head><body>
<script>
const INST = 64;
const LAYER_TEX = 12582912;

function makeInst(x, y, w, h, kind) {
  const a = new Float64Array(INST);
  a[0] = x; a[1] = y; a[2] = w; a[3] = h;
  a[5] = kind;
  a[16] = -1e9; a[17] = -1e9; a[18] = 1e9; a[19] = 1e9;
  return a;
}

function pack(...items) {
  const out = new Float64Array(items.length * INST);
  items.forEach((it, i) => out.set(it, i * INST));
  return { buf: out, n: items.length };
}

function makeRawPremulImage(w, h) {
  // MBRAWPRE header (16 bytes) + premultiplied RGBA8
  const bytes = new Uint8Array(16 + w * h * 4);
  const magic = [0x4d, 0x42, 0x52, 0x41, 0x57, 0x50, 0x52, 0x45]; // MBRAWPRE
  bytes.set(magic, 0);
  const dv = new DataView(bytes.buffer);
  dv.setUint32(8, w, true);
  dv.setUint32(12, h, true);
  const alphas = [0, 1, 127, 254, 255];
  for (let y = 0; y < h; y++) {
    for (let x = 0; x < w; x++) {
      const o = 16 + (y * w + x) * 4;
      const a = alphas[(x + y) % alphas.length];
      const r = Math.round(((x * 255) / Math.max(1, w - 1)) * a / 255);
      const g = Math.round(((y * 255) / Math.max(1, h - 1)) * a / 255);
      const b = Math.round(180 * a / 255);
      bytes[o] = r; bytes[o + 1] = g; bytes[o + 2] = b; bytes[o + 3] = a;
    }
  }
  return bytes;
}

function diffPixels(a, b) {
  if (!a || !b || a.w !== b.w || a.h !== b.h || a.px.length !== b.px.length) {
    return { diffPixels: -1, maxDiff: 255, totalPixels: 0 };
  }
  let diffPx = 0, maxD = 0;
  const n = a.px.length;
  for (let i = 0; i < n; i += 4) {
    const dr = Math.abs(a.px[i] - b.px[i]);
    const dg = Math.abs(a.px[i + 1] - b.px[i + 1]);
    const db = Math.abs(a.px[i + 2] - b.px[i + 2]);
    const da = Math.abs(a.px[i + 3] - b.px[i + 3]);
    const d = Math.max(dr, dg, db, da);
    if (d > 0) diffPx++;
    if (d > maxD) maxD = d;
  }
  return { diffPixels: diffPx, maxDiff: maxD, totalPixels: a.w * a.h };
}

function loadIframe(src) {
  return new Promise((resolve, reject) => {
    const f = document.createElement('iframe');
    f.src = src;
    f.style.cssText = 'width:256px;height:192px;border:0;position:fixed;left:0;top:0';
    f.onload = () => resolve(f);
    f.onerror = (e) => reject(new Error('iframe load error: ' + src));
    document.body.appendChild(f);
  });
}

async function waitImageReady(H, id) {
  const info = new Int32Array(4);
  for (let i = 0; i < 100; i++) {
    const st = H.imageInfo(id, info);
    if (st === 1) return { w: info[0], h: info[1], ow: info[2], oh: info[3] };
    if (st < 0) throw new Error('image failed to load: ' + id);
    await new Promise((r) => setTimeout(r, 10));
  }
  throw new Error('image load timeout');
}

function seedAtlas(H) {
  // Put deterministic 16x16 mask & colored block into atlas at (0, 0) and (24, 0)
  const mask = new Uint8Array(16 * 16);
  for (let y = 0; y < 16; y++) {
    for (let x = 0; x < 16; x++) {
      const dx = x - 7.5, dy = y - 7.5;
      const d = Math.sqrt(dx * dx + dy * dy);
      mask[y * 16 + x] = d < 6 ? 255 : (d < 7.5 ? Math.round((7.5 - d) / 1.5 * 255) : 0);
    }
  }
  if (!H.atlasPut(0, 0, 16, 16, mask)) throw new Error('atlasPut failed');
  const mask2 = new Uint8Array(16 * 16);
  for (let y = 0; y < 16; y++) {
    for (let x = 0; x < 16; x++) {
      mask2[y * 16 + x] = ((x + y) & 2) ? 220 : 60;
    }
  }
  if (!H.atlasPut(24, 0, 16, 16, mask2)) throw new Error('atlasPut 2 failed');
}

function buildScenarios(imgId, layerId) {
  const scenarios = [];

  // 1. kind 0: boxes, smooth rounded, circular corners, stroke, border_over, bubble tail, notch
  {
    const r0 = makeInst(10, 10, 70, 50, 0);
    r0[8] = 0.2; r0[9] = 0.45; r0[10] = 0.9; r0[11] = 1;
    r0[36] = 12; r0[37] = 12; r0[38] = 12; r0[39] = 12;

    const r1 = makeInst(92, 10, 70, 50, 0);
    r1[8] = 0.9; r1[9] = 0.3; r1[10] = 0.25; r1[11] = 1;
    r1[36] = -14; r1[37] = -14; r1[38] = -14; r1[39] = -14; // circular corners
    r1[6] = 3; // border width
    r1[12] = 0.1; r1[13] = 0.1; r1[14] = 0.15; r1[15] = 0.9;

    const r2 = makeInst(174, 10, 70, 50, 0);
    r2[8] = 0.15; r2[9] = 0.7; r2[10] = 0.4; r2[11] = 0.85;
    r2[36] = 10; r2[37] = 10; r2[38] = 10; r2[39] = 10;
    r2[6] = 2.5;
    r2[15] = -0.6; // border_over inverse compensation

    const r3 = makeInst(20, 80, 90, 44, 0);
    r3[8] = 0.1; r3[9] = 0.55; r3[10] = 0.95; r3[11] = 1;
    r3[36] = 16; r3[37] = 16; r3[38] = 16; r3[39] = 16;
    r3[23] = -1; // bubble tail right

    const r4 = makeInst(130, 80, 100, 60, 0);
    r4[8] = 0.3; r4[9] = 0.25; r4[10] = 0.75; r4[11] = 1;
    r4[36] = 12; r4[37] = 12; r4[38] = 12; r4[39] = 12;
    r4[21] = 0; r4[22] = 14; r4[23] = 4; // top notch cut

    scenarios.push({ name: 'kind0_boxes', ...pack(r0, r1, r2, r3, r4), bg: [0.95, 0.96, 0.98] });
  }

  // 2. kind 1, 3, 7, 11: atlas glyphs, gradient text, color glyph, baseline glyph, vector shape
  {
    const g1 = makeInst(16, 20, 32, 32, 1);
    g1[8] = 0.1; g1[9] = 0.2; g1[10] = 0.8; g1[11] = 1;
    g1[12] = 0; g1[13] = 0; g1[14] = 16; g1[15] = 16;

    const g1grad = makeInst(64, 20, 48, 32, 1);
    g1grad[4] = 1; // horizontal gradient flag
    g1grad[8] = 0.95; g1grad[9] = 0.2; g1grad[10] = 0.1; g1grad[11] = 1;
    g1grad[36] = 0.1; g1grad[37] = 0.3; g1grad[38] = 0.95; g1grad[39] = 1;
    g1grad[12] = 0; g1grad[13] = 0; g1grad[14] = 16; g1grad[15] = 16;

    const g3 = makeInst(128, 20, 32, 32, 3);
    g3[8] = 1; g3[9] = 1; g3[10] = 1; g3[11] = 0.9;
    g3[12] = 24; g3[13] = 0; g3[14] = 16; g3[15] = 16;

    const g7 = makeInst(176, 20, 32, 32, 7);
    g7[8] = 0.1; g7[9] = 0.6; g7[10] = 0.3; g7[11] = 1;
    g7[12] = 0; g7[13] = 0; g7[14] = 16; g7[15] = 16;

    const g11 = makeInst(40, 80, 64, 64, 11);
    g11[8] = 0.9; g11[9] = 0.5; g11[10] = 0.1; g11[11] = 1;
    g11[36] = 0.5; g11[37] = 0.1; g11[38] = 0.85; g11[39] = 1;
    g11[12] = 0; g11[13] = 0; g11[14] = 16; g11[15] = 16;
    g11[20] = 0; g11[21] = 1; g11[22] = 0.5; g11[23] = 0;

    scenarios.push({ name: 'kind1_3_7_11_atlas', ...pack(g1, g1grad, g3, g7, g11), bg: [0.97, 0.97, 0.97] });
  }

  // 3. kind 2: outer shadow + inset shadow
  {
    const s0 = makeInst(28, 32, 80, 60, 2);
    s0[7] = 8; // sigma
    s0[8] = 0.05; s0[9] = 0.08; s0[10] = 0.15; s0[11] = 0.45;
    s0[36] = 14; s0[37] = 14; s0[38] = 14; s0[39] = 14;

    const s1 = makeInst(140, 32, 86, 66, 2);
    s1[7] = 5;
    s1[8] = 0.1; s1[9] = 0.1; s1[10] = 0.2; s1[11] = 0.6;
    s1[12] = -1; s1[13] = 2; s1[14] = 3; s1[15] = 4; // inset shadow
    s1[36] = 12; s1[37] = 12; s1[38] = 12; s1[39] = 12;

    scenarios.push({ name: 'kind2_shadows', ...pack(s0, s1), bg: [0.94, 0.94, 0.96] });
  }

  // 4. kind 4: images (normal, UV crop, template mask, ring border)
  {
    const im0 = makeInst(12, 16, 64, 64, 4);
    im0[8] = 1; im0[9] = 1; im0[10] = 1; im0[11] = 1;
    im0[12] = 0; im0[13] = 0; im0[14] = 1; im0[15] = 1;
    im0[20] = imgId;
    im0[36] = 10; im0[37] = 10; im0[38] = 10; im0[39] = 10;

    const im1 = makeInst(92, 16, 64, 64, 4);
    im1[8] = 0.2; im1[9] = 0.6; im1[10] = 0.95; im1[11] = 1;
    im1[12] = 0.15; im1[13] = 0.15; im1[14] = 0.7; im1[15] = 0.7;
    im1[20] = imgId;
    im1[22] = -1; // template tint

    const im2 = makeInst(172, 16, 64, 64, 4);
    im2[6] = 3; // ring border
    im2[8] = 0.9; im2[9] = 0.2; im2[10] = 0.4; im2[11] = 1;
    im2[12] = 0; im2[13] = 0; im2[14] = 1; im2[15] = 1;
    im2[20] = imgId;
    im2[21] = 0.85;
    im2[36] = 16; im2[37] = 16; im2[38] = 16; im2[39] = 16;

    scenarios.push({ name: 'kind4_images', ...pack(im0, im1, im2), bg: [0.92, 0.93, 0.95] });
  }

  // 5. kind 9: destination-out hole
  {
    const bgBox = makeInst(0, 0, 256, 192, 0);
    bgBox[8] = 0.2; bgBox[9] = 0.3; bgBox[10] = 0.7; bgBox[11] = 1;
    const hole = makeInst(48, 36, 160, 120, 9);
    hole[11] = 1;
    hole[36] = 20; hole[37] = 20; hole[38] = 20; hole[39] = 20;
    scenarios.push({ name: 'kind9_hole', ...pack(bgBox, hole), bg: [0.9, 0.9, 0.9] });
  }

  // 6. kind 10: line segments + quadratic Bezier strokes
  {
    const l0 = makeInst(16, 16, 100, 80, 10);
    l0[4] = 2.5; // half-width
    l0[8] = 0.85; l0[9] = 0.2; l0[10] = 0.2; l0[11] = 1;
    l0[12] = 0.1; l0[13] = 0.1; l0[14] = 0.9; l0[15] = 0.9;

    const l1 = makeInst(120, 16, 120, 120, 10);
    l1[4] = 3.0;
    l1[6] = 1.0; // quadratic bezier
    l1[8] = 0.1; l1[9] = 0.45; l1[10] = 0.85; l1[11] = 1;
    l1[12] = 0.1; l1[13] = 0.85; l1[14] = 0.9; l1[15] = 0.85;
    l1[36] = 0.5; l1[37] = 0.05; // control point

    scenarios.push({ name: 'kind10_lines_beziers', ...pack(l0, l1), bg: [0.98, 0.98, 0.99] });
  }

  // 7. kind 16: linear gradients
  {
    const g0 = makeInst(20, 20, 216, 152, 16);
    g0[8] = 0.95; g0[9] = 0.35; g0[10] = 0.2; g0[11] = 1;
    g0[12] = 0.15; g0[13] = 0.4; g0[14] = 0.95; g0[15] = 1;
    g0[21] = 1; g0[22] = 0.6;
    g0[36] = 22; g0[37] = 22; g0[38] = 22; g0[39] = 22;
    scenarios.push({ name: 'kind16_gradients', ...pack(g0), bg: [0.95, 0.95, 0.95] });
  }

  // 8. kind 17: 3D perspective quad sampling image
  {
    const q = makeInst(0, 0, 256, 192, 17);
    q[4] = 12; // corner radius fallback
    q[6] = 140; q[7] = 100; // local sz
    q[8] = 1; q[9] = 1; q[10] = 1; q[11] = 1;
    q[12] = 0; q[13] = 0; q[14] = 1; q[15] = 1; // UV
    q[20] = imgId;
    q[21] = 1.5; // lpad
    q[32] = 48; q[33] = 28; q[34] = 208; q[35] = 38; // top-left, top-right
    q[36] = 28; q[37] = 156; q[38] = 226; q[39] = 146; // bot-left, bot-right
    q[52] = 1.0; q[53] = 1.25; q[54] = 0.85; q[55] = 1.1; // perspective w
    q[56] = 14; q[57] = 14; q[58] = 14; q[59] = 14; // radii in fadex
    scenarios.push({ name: 'kind17_perspective', ...pack(q), bg: [0.12, 0.14, 0.18] });
  }

  // 9. kind 18: convex quad / triangle
  {
    const q = makeInst(24, 24, 200, 140, 18);
    q[4] = 15; // all 4 edges AA
    q[8] = 0.15; q[9] = 0.72; q[10] = 0.52; q[11] = 0.95;
    q[12] = 0.1; q[13] = 0.15; q[14] = 0.88; q[15] = 0.05;
    q[36] = 0.95; q[37] = 0.85; q[38] = 0.05; q[39] = 0.92;
    scenarios.push({ name: 'kind18_convex_quad', ...pack(q), bg: [0.96, 0.96, 0.97] });
  }

  // 10. nested rclip + rclip2 (intersection & exclusion) + smooth edge fades
  {
    const box = makeInst(16, 16, 224, 160, 0);
    box[8] = 0.25; box[9] = 0.4; box[10] = 0.92; box[11] = 1;
    // inner rounded clip (rclip)
    box[60] = 28; box[61] = 24; box[62] = 228; box[63] = 168;
    box[24] = 22; box[25] = 22; box[26] = 22; box[27] = 22;
    box[28] = 1; box[29] = 1; box[30] = 1; box[31] = 1;
    // outer rounded exclusion (negative orc)
    box[40] = 96; box[41] = 64; box[42] = 160; box[43] = 128;
    box[44] = -16; box[45] = -16; box[46] = -16; box[47] = -16;
    box[48] = 1; box[49] = 1; box[50] = 1; box[51] = 1;
    // smooth top/bottom fade
    box[52] = 24; box[53] = -28; box[54] = 168; box[55] = -28;
    scenarios.push({ name: 'nested_rclip_rclip2', ...pack(box), bg: [0.95, 0.95, 0.95] });
  }

  // 11. layer composite via kind 4 (LAYER_TEX + layerId)
  {
    const comp = makeInst(32, 24, 192, 144, 4);
    comp[8] = 1; comp[9] = 1; comp[10] = 1; comp[11] = 1;
    comp[12] = 0; comp[13] = 0; comp[14] = 1; comp[15] = 1;
    comp[20] = LAYER_TEX + layerId;
    comp[36] = 14; comp[37] = 14; comp[38] = 14; comp[39] = 14;
    scenarios.push({ name: 'layer_composite', ...pack(comp), bg: [0.9, 0.92, 0.96] });
  }

  return scenarios;
}

function buildScrollFrame(scrollY) {
  const items = [];
  const rows = 10;
  for (let i = 0; i < rows; i++) {
    const y = 16 + i * 28 - scrollY;
    const r = makeInst(20, y, 216, 22, 0);
    r[8] = (i * 37 % 100) / 100;
    r[9] = (i * 53 % 100) / 100;
    r[10] = (i * 71 % 100) / 100;
    r[11] = 1;
    r[16] = 16; r[17] = 16; r[18] = 240; r[19] = 176;
    r[36] = 6; r[37] = 6; r[38] = 6; r[39] = 6;
    items.push(r);
  }
  return pack(...items);
}

// Rows across the whole window under a frosted bar over its top, 30 points high.
function buildBarScrollFrame(scrollY) {
  const items = [];
  for (let i = 0; i < 12; i++) {
    const r = makeInst(0, i * 20 - scrollY, 256, 14, 0);
    r[8] = (i * 37 % 100) / 100;
    r[9] = (i * 53 % 100) / 100;
    r[10] = (i * 71 % 100) / 100;
    r[11] = 1;
    items.push(r);
  }
  const bar = makeInst(0, 0, 256, 30, 5);
  bar[7] = 3;
  bar[8] = 0.9; bar[9] = 0.9; bar[10] = 0.95; bar[11] = 0.4;
  bar[20] = -1;
  items.push(bar);
  return pack(...items);
}

const LAYER_TEX_C = 12582912;

async function customPair() {
  const fG = await loadIframe('/iframe?mode=core&INVAR_WEB_BACKEND=webgpu');
  const fL = await loadIframe('/iframe?mode=core&INVAR_WEB_BACKEND=webgl2');
  const Hg = fG.contentWindow.__mbhost, Hl = fL.contentWindow.__mbhost;
  await Hg.renderInitAsync(256, 192, 2);
  Hl.renderInit(256, 192, 2);
  const uncaptured = [];
  const logs = [];
  const origLog = Hg.log;
  Hg.log = (s) => {
    const t = String(s);
    logs.push(t);
    if (t.includes('uncapturederror') || t.includes('custom shader')) uncaptured.push(t);
    if (origLog) origLog(s);
  };
  return { fG, fL, Hg, Hl, uncaptured, logs };
}

async function readLayerPair(Hg, Hl, id, w, h) {
  const g = await Hg.layerReadRgbaAsync(id);
  const buf = new Uint8Array(w * h * 4);
  const n = Hl.layerReadRgba(id, buf);
  return { g, l: n > 0 ? { w, h, px: buf } : null };
}

function pxAt(img, x, y) {
  if (!img) return null;
  const o = (y * img.w + x) * 4;
  return Array.from(img.px.slice(o, o + 4));
}

const settle = (ms) => new Promise((r) => setTimeout(r, ms));

async function runCustomShaderChecks(report) {
  report.customShaders = [];
  const fx = await (await fetch('/custom-shaders.json')).json();
  report.customShaderPionc = fx.pionc;
  const push = (r) => {
    report.customShaders.push(r);
    if (!r.pass) {
      report.ok = false;
      report.errors.push('custom shader ' + r.name + ' failed: ' + JSON.stringify(r));
    }
  };

  // 1-2. hero field + studio wallpaper: WGSL on WebGPU vs GLSL on WebGL2, pixel for pixel; orientation probe
  {
    const { fG, fL, Hg, Hl, uncaptured } = await customPair();
    const cases = [
      { name: 'field_shader_parity', src: 'field', id: 301, layer: 61, w: 320, h: 200,
        u: [160, 100, 2, 64, 3, -2, 0.62, 0.38] },
      { name: 'wallpaper_shader_parity_light', src: 'wallpaper', id: 302, layer: 62, w: 300, h: 200,
        u: [1200, 800, 0, 1.0] },
      { name: 'wallpaper_shader_parity_dark_boost', src: 'wallpaper', id: 303, layer: 63, w: 300, h: 200,
        u: [1200, 800, 1, 1.32] },
      { name: 'orientation_top_left_uv', src: 'orient', id: 304, layer: 64, w: 64, h: 32, u: [] },
      { name: 'dfdx_dfdy_signs', src: 'derivs', id: 305, layer: 65, w: 64, h: 48, u: [] },
      { name: 'translucent_alpha', src: 'translucent', id: 306, layer: 66, w: 64, h: 48, u: [] },
    ];
    for (const c of cases) {
      const cg = Hg.shaderCreate(c.id, fx.glsl[c.src], fx.wgsl[c.src]);
      const cl = Hl.shaderCreate(c.id, fx.glsl[c.src]);
      const u = new Float64Array(c.u);
      const rg = Hg.shaderRun(c.id, c.layer, c.w, c.h, u, u.length, new Int32Array(0), 0, 0);
      const rl = Hl.shaderRun(c.id, c.layer, c.w, c.h, u, u.length, new Int32Array(0), 0, 0);
      await settle(60);
      const { g, l } = await readLayerPair(Hg, Hl, c.layer, c.w, c.h);
      const d = diffPixels(g, l);
      let nonBlack = 0;
      if (g) for (let i = 0; i < g.px.length; i += 4) if (g.px[i] + g.px[i + 1] + g.px[i + 2] > 0) nonBlack++;
      const r = { name: c.name, backend: Hg.backendKind(), created: [cg, cl], ran: [rg, rl], nonBlack, ...d };
      let pass = cg === 1 && cl === 1 && rg === 1 && rl === 1 && r.backend === 'webgpu' && d.diffPixels >= 0 && d.maxDiff <= 2 &&
        nonBlack > (c.w * c.h) / 2;
      if (c.src === 'derivs') {
        // dFdy(uv.y) < 0 in GLSL (uv.y falls as window y rises): R 0, G 255, B = A = 0.75 everywhere
        r.sample = pxAt(g, 10, 10);
        pass = pass && r.sample && r.sample[0] === 0 && r.sample[1] === 255 && Math.abs(r.sample[2] - 191) <= 1 &&
          Math.abs(r.sample[3] - 64) <= 1;
      }
      if (c.src === 'orient') {
        // top-left pixel centre is uv (0.5/w, 0.5/h): ~0 red, ~0 green; bottom-right ~255 both
        r.topLeft = pxAt(g, 0, 0);
        r.bottomLeft = pxAt(g, 0, c.h - 1);
        r.bottomRight = pxAt(g, c.w - 1, c.h - 1);
        pass = pass && r.topLeft && r.topLeft[0] <= 3 && r.topLeft[1] <= 5 && r.bottomLeft[1] >= 250 && r.bottomLeft[0] <= 3 &&
          r.bottomRight[0] >= 250 && r.bottomRight[1] >= 250;
      }
      r.pass = pass;
      push(r);
    }
    if (uncaptured.length > 0 || Hg.backendKind() !== 'webgpu') {
      push({ name: 'parity_no_webgpu_errors', pass: false, backend: Hg.backendKind(), uncaptured });
    }
    Hg.stop(); Hl.stop(); fG.remove(); fL.remove();
  }

  // 3. textures: an RGBA16F + mipmapped source drawn by one custom shader, sampled with invar_tex0 / invar_tex0_lod
  //    beside an image on invar_tex1; self-sampling refused; destroy leaves the device clean
  {
    const { fG, fL, Hg, Hl, uncaptured } = await customPair();
    const gw = fG.contentWindow;
    const made = [];
    const origCreateTex = gw.GPUDevice.prototype.createTexture;
    gw.GPUDevice.prototype.createTexture = function(desc) {
      made.push({ format: desc && desc.format, mips: (desc && desc.mipLevelCount) || 1, size: desc && desc.size });
      return origCreateTex.call(this, desc);
    };
    const raw = makeRawPremulImage(40, 32);
    const imG = Hg.imageLoadBytes(raw, 0), imL = Hl.imageLoadBytes(raw, 0);
    await Promise.all([waitImageReady(Hg, imG), waitImageReady(Hl, imL)]);
    const ok = [];
    for (const [H, glsl, wgsl] of [[Hg, fx.glsl.stripes, fx.wgsl.stripes], [Hl, fx.glsl.stripes, undefined]]) {
      ok.push(H.shaderCreate(311, glsl, wgsl));
    }
    ok.push(Hg.shaderCreate(312, fx.glsl.probe, fx.wgsl.probe), Hl.shaderCreate(312, fx.glsl.probe));
    const none = new Float64Array(0);
    // source: 64x64 RGBA16F with mips (flags float16 | mipmaps)
    const srcG = Hg.shaderRun(311, 71, 64, 64, none, 0, new Int32Array(0), 0, 3);
    const srcL = Hl.shaderRun(311, 71, 64, 64, none, 0, new Int32Array(0), 0, 3);
    const f16Made = made.some((m) => m.format === 'rgba16float' && m.mips === 7);
    await settle(60);
    const probeG = Hg.shaderRun(312, 72, 96, 64, none, 0, new Int32Array([LAYER_TEX_C + 71, imG]), 2, 0);
    const probeL = Hl.shaderRun(312, 72, 96, 64, none, 0, new Int32Array([LAYER_TEX_C + 71, imL]), 2, 0);
    await settle(60);
    const { g, l } = await readLayerPair(Hg, Hl, 72, 96, 64);
    const d = diffPixels(g, l);
    // the source read back from its RGBA16F layer as well
    const s = await readLayerPair(Hg, Hl, 71, 64, 64);
    const ds = diffPixels(s.g, s.l);
    const selfG = Hg.shaderRun(312, 72, 96, 64, none, 0, new Int32Array([LAYER_TEX_C + 72]), 1, 0);
    Hg.shaderDestroy(311);
    Hg.shaderDestroy(312);
    const afterDestroy = Hg.shaderRun(312, 73, 16, 16, none, 0, new Int32Array(0), 0, 0);
    Hg.layerDestroy(71); Hg.layerDestroy(72);
    await settle(80);
    gw.GPUDevice.prototype.createTexture = origCreateTex;
    const r = {
      name: 'textures_f16_mipmaps_destroy',
      backend: Hg.backendKind(),
      created: ok, ran: [srcG, srcL, probeG, probeL], f16Made, selfG, afterDestroy,
      source: ds, uncaptured, ...d,
    };
    r.pass = ok.every((v) => v === 1) && srcG === 1 && srcL === 1 && probeG === 1 && probeL === 1 && f16Made &&
      selfG === 0 && afterDestroy === 0 && r.backend === 'webgpu' && uncaptured.length === 0 &&
      ds.diffPixels >= 0 && ds.maxDiff <= 1 && d.diffPixels >= 0 && d.maxDiff <= 2;
    push(r);
    Hg.stop(); Hl.stop(); fG.remove(); fL.remove();
  }

  const expectSolid0 = (px) => px && Math.abs(px[0] - 51) <= 1 && Math.abs(px[1] - 153) <= 1 && Math.abs(px[2] - 230) <= 1 && px[3] === 255;

  // 5. made while the backend is pending, then at its first draw on WebGPU: a module without custom shaders (an older
  //    ABI 3 one), or a pipeline WebGPU will not make, falls back to WebGL2 and draws from the kept GLSL at once
  for (const [name, mode] of [
    ['pending_then_old_abi3_module_falls_back', 'oldabi'],
    ['pending_then_first_pipeline_fails_falls_back', 'core'],
  ]) {
    const f = await loadIframe('/iframe?mode=' + mode + '&INVAR_WEB_BACKEND=webgpu');
    const w = f.contentWindow, H = w.__mbhost;
    // (made while the WebGPU probe is in flight, as an app's first frame may)
    const init = H.renderInitAsync(64, 64, 1);
    const pendingKind = H.backendKind();
    const created = H.shaderCreate(331, fx.glsl.solid, fx.wgsl.solid);
    await init;
    const before = H.backendKind();
    if (mode === 'core') {
      const orig = w.GPUDevice.prototype.createRenderPipeline;
      w.GPUDevice.prototype.createRenderPipeline = function(desc) {
        if (desc && String(desc.label || '').startsWith('invar-custom')) throw new Error('injected-custom-pipeline-failure');
        return orig.call(this, desc);
      };
    }
    const ran = H.shaderRun(331, 91, 32, 32, new Float64Array(0), 0, new Int32Array(0), 0, 0);
    const buf = new Uint8Array(32 * 32 * 4);
    const n = H.layerReadRgba(91, buf);
    const center = pxAt({ w: 32, h: 32, px: buf }, 16, 16);
    const r = { name, pendingKind, before, backend: H.backendKind(), reason: H.backendInfo().fallbackReason, created, ran, read: n, center };
    r.pass = pendingKind === 'pending' && created === 1 && before === 'webgpu' && r.backend === 'webgl2' &&
      r.reason === 'wgpu-custom-shader' && ran === 1 && n > 0 && expectSolid0(center);
    push(r);
    H.stop(); f.remove();
  }

  // 4. no WGSL, and WGSL the device rejects: one-way fallback to WebGL2 that draws the GLSL (never black)
  const expectSolid = (px) => px && Math.abs(px[0] - 51) <= 1 && Math.abs(px[1] - 153) <= 1 && Math.abs(px[2] - 230) <= 1 && px[3] === 255;
  for (const [name, wgsl] of [
    ['empty_wgsl_falls_back_to_webgl2', ''],
    ['invalid_wgsl_falls_back_to_webgl2', 'fn invar_frag(a_uv: vec2<f32>) -> vec4<f32> { return not_defined_here; }'],
  ]) {
    const f = await loadIframe('/iframe?mode=core&INVAR_WEB_BACKEND=webgpu');
    const w = f.contentWindow, H = w.__mbhost;
    await H.renderInitAsync(64, 64, 1);
    const before = H.backendKind();
    const resets = [];
    H.setOutside((k) => { if (k === 22) resets.push(H.backendKind()); });
    const fellBack = new Promise((resolve) => {
      w.addEventListener('invar:backend', (ev) => { if (ev.detail && ev.detail.backend === 'webgl2') resolve(true); });
      setTimeout(() => resolve(false), 3000);
    });
    const created = H.shaderCreate(321, fx.glsl.solid, wgsl);
    // the invalid module is found asynchronously; a draw before that may still be tried on WebGPU
    H.shaderRun(321, 81, 32, 32, new Float64Array(0), 0, new Int32Array(0), 0, 0);
    const didFall = H.backendKind() === 'webgl2' || await fellBack;
    await settle(30);
    // what a GpuCanvas does on the GPU reset: draw again, now on WebGL2 from the kept GLSL
    const ran = H.shaderRun(321, 81, 32, 32, new Float64Array(0), 0, new Int32Array(0), 0, 0);
    const buf = new Uint8Array(32 * 32 * 4);
    const n = H.layerReadRgba(81, buf);
    const img = { w: 32, h: 32, px: buf };
    const center = pxAt(img, 16, 16), corner = pxAt(img, 0, 0);
    const info = H.backendInfo();
    const r = {
      name, before, backend: H.backendKind(), reason: info.fallbackReason, created, ran, read: n, center, corner,
      resets,
    };
    r.pass = before === 'webgpu' && didFall && r.backend === 'webgl2' && r.reason === 'wgpu-custom-shader' && created === 1 &&
      ran === 1 && n > 0 && expectSolid(center) && expectSolid(corner);
    push(r);
    H.stop(); f.remove();
  }
}

async function run() {
  const report = {
    ok: true,
    wgpuBackend: null,
    wglBackend: null,
    wgpuInfo: '',
    wglInfo: '',
    parity: [],
    partialAndScroll: [],
    imagePixelsCheck: null,
    layerReadbackCheck: null,
    fallbacks: [],
    errors: [],
  };

  try {
    const fWgpu = await loadIframe('/iframe?mode=core&INVAR_WEB_BACKEND=webgpu');
    const fWgl = await loadIframe('/iframe?mode=core&INVAR_WEB_BACKEND=webgl2');
    const Hgpu = fWgpu.contentWindow.__mbhost;
    const Hgl = fWgl.contentWindow.__mbhost;

    await Hgpu.renderInitAsync(256, 192, 2);
    Hgl.renderInit(256, 192, 2);

    report.wgpuBackend = Hgpu.backendKind();
    report.wglBackend = Hgl.backendKind();
    report.wgpuInfo = Hgpu.renderInfo();
    report.wglInfo = Hgl.renderInfo();

    if (report.wgpuBackend !== 'webgpu') {
      throw new Error('Expected Hgpu.backendKind() === "webgpu", got ' + JSON.stringify(Hgpu.backendInfo()));
    }
    if (report.wglBackend !== 'webgl2') {
      throw new Error('Expected Hgl.backendKind() === "webgl2", got ' + report.wglBackend);
    }

    seedAtlas(Hgpu);
    seedAtlas(Hgl);

    const rawBytes = makeRawPremulImage(40, 32);
    const imgGpu = Hgpu.imageLoadBytes(rawBytes, 0);
    const imgGl = Hgl.imageLoadBytes(rawBytes, 0);
    await Promise.all([waitImageReady(Hgpu, imgGpu), waitImageReady(Hgl, imgGl)]);

    // Check H.imagePixels parity (alpha 0/1/127/254/255)
    const pxGpu = new Uint8Array(40 * 32 * 4);
    const pxGl = new Uint8Array(40 * 32 * 4);
    const okImgGpu = Hgpu.imagePixels(imgGpu, pxGpu);
    const okImgGl = Hgl.imagePixels(imgGl, pxGl);
    let imgMaxDiff = 0, imgDiffPx = 0;
    for (let i = 0; i < pxGpu.length; i += 4) {
      const d = Math.max(
        Math.abs(pxGpu[i] - pxGl[i]),
        Math.abs(pxGpu[i + 1] - pxGl[i + 1]),
        Math.abs(pxGpu[i + 2] - pxGl[i + 2]),
        Math.abs(pxGpu[i + 3] - pxGl[i + 3]),
      );
      if (d > 0) imgDiffPx++;
      if (d > imgMaxDiff) imgMaxDiff = d;
    }
    report.imagePixelsCheck = { okImgGpu, okImgGl, diffPixels: imgDiffPx, maxDiff: imgMaxDiff };
    if (okImgGpu !== 1 || okImgGl !== 1 || imgMaxDiff > 0) {
      report.ok = false;
      report.errors.push('imagePixels mismatch: ' + JSON.stringify(report.imagePixelsCheck));
    }

    // Offscreen layerRender + layerReadRgbaAsync parity
    const layerId = 7;
    const lBox = makeInst(8, 8, 80, 56, 0);
    lBox[8] = 0.85; lBox[9] = 0.35; lBox[10] = 0.15; lBox[11] = 0.9;
    lBox[36] = 10; lBox[37] = 10; lBox[38] = 10; lBox[39] = 10;
    const lGrad = makeInst(40, 20, 72, 48, 16);
    lGrad[8] = 0.1; lGrad[9] = 0.7; lGrad[10] = 0.9; lGrad[11] = 0.8;
    lGrad[12] = 0.2; lGrad[13] = 0.2; lGrad[14] = 0.8; lGrad[15] = 0.8;
    lGrad[21] = 1; lGrad[22] = 1;
    const layerScene = pack(lBox, lGrad);
    const lrGpu = Hgpu.layerRender(layerId, 192, 144, 1.5, layerScene.buf, layerScene.n);
    const lrGl = Hgl.layerRender(layerId, 192, 144, 1.5, layerScene.buf, layerScene.n);
    const lReadGpu = await Hgpu.layerReadRgbaAsync(layerId);
    const lReadGlBuf = new Uint8Array(192 * 144 * 4);
    const lReadGlN = Hgl.layerReadRgba(layerId, lReadGlBuf);
    const lDiff = diffPixels(lReadGpu, { w: 192, h: 144, px: lReadGlBuf });
    report.layerReadbackCheck = { lrGpu, lrGl, lReadGlN, ...lDiff };
    if (lrGpu !== 1 || lrGl !== 1 || lReadGlN <= 0 || lDiff.maxDiff > 1) {
      report.ok = false;
      report.errors.push('layerReadback mismatch: ' + JSON.stringify(report.layerReadbackCheck));
    }

    // Run all 11 core parity scenarios (checking backendKind before & after every readback)
    const wgpuUncaptured = [];
    const origGpuLog = Hgpu.log;
    Hgpu.log = (s) => {
      if (String(s).includes('uncapturederror')) wgpuUncaptured.push(String(s));
      if (origGpuLog) origGpuLog(s);
    };
    const scenariosGpu = buildScenarios(imgGpu, layerId);
    const scenariosGl = buildScenarios(imgGl, layerId);
    for (let i = 0; i < scenariosGpu.length; i++) {
      const scG = scenariosGpu[i], scL = scenariosGl[i];
      if (Hgpu.backendKind() !== 'webgpu') throw new Error('Backend left webgpu before ' + scG.name);
      Hgpu.renderDirty(0, 0, -1, -1);
      Hgpu.present(scG.buf, scG.n, scG.bg[0], scG.bg[1], scG.bg[2]);
      const pGpu = await Hgpu.renderPixelsAsync();
      if (Hgpu.backendKind() !== 'webgpu') throw new Error('Backend left webgpu after ' + scG.name);

      Hgl.renderDirty(0, 0, -1, -1);
      Hgl.present(scL.buf, scL.n, scL.bg[0], scL.bg[1], scL.bg[2]);
      const pGl = Hgl.renderPixels();

      const d = diffPixels(pGpu, pGl);
      const pass = d.diffPixels >= 0 && d.maxDiff <= 1;
      report.parity.push({ name: scG.name, pass, ...d });
      if (!pass) {
        report.ok = false;
        report.errors.push('parity failed for ' + scG.name + ': maxDiff=' + d.maxDiff + ', diffPixels=' + d.diffPixels);
      }
    }
    if (wgpuUncaptured.length > 0) {
      report.ok = false;
      report.errors.push('WebGPU uncapturederror during core parity: ' + wgpuUncaptured.join('; '));
    }

    // Offscreen invalid bounds & self-aliasing layer checks on real WebGPU (must return 0, 0 uncaptured errors)
    {
      const rBox = makeInst(0, 0, 16, 16, 0); rBox[8] = 1; rBox[11] = 1;
      const oversizedRes = Hgpu.layerRender(22, 65536, 1, 1, rBox, 1);
      const baseOk = Hgpu.layerRender(23, 16, 16, 1, rBox, 1);
      const selfRef = makeInst(0, 0, 16, 16, 4);
      selfRef[8] = selfRef[9] = selfRef[10] = selfRef[11] = selfRef[14] = selfRef[15] = 1;
      selfRef[20] = LAYER_TEX + 23;
      const selfRes = Hgpu.layerRender(23, 16, 16, 1, selfRef, 1);
      if (oversizedRes !== 0 || baseOk !== 1 || selfRes !== 0 || Hgpu.backendKind() !== 'webgpu' || wgpuUncaptured.length > 0) {
        report.ok = false;
        report.errors.push('Invalid layer checks failed: ' + JSON.stringify({ oversizedRes, baseOk, selfRes, kind: Hgpu.backendKind(), wgpuUncaptured }));
      }
    }

    // Partial dirty redraw & bidirectional scroll shift vs WebGPU cold full frame (must be 0 diff + prove scissor & copy!)
    const scissorCalls = [];
    const copyTexCalls = [];
    const shiftUboOffsets = [];
    const gWin = fWgpu.contentWindow;
    const origSetScissor = gWin.GPURenderPassEncoder.prototype.setScissorRect;
    const origCopyTex = gWin.GPUCommandEncoder.prototype.copyTextureToTexture;
    const origWriteBuf = gWin.GPUQueue.prototype.writeBuffer;
    gWin.GPURenderPassEncoder.prototype.setScissorRect = function(x, y, w, h) {
      scissorCalls.push([x, y, w, h]);
      return origSetScissor.call(this, x, y, w, h);
    };
    gWin.GPUQueue.prototype.writeBuffer = function(buf, off, data, dataOff, size) {
      if (data && data.constructor && data.constructor.name === 'Int32Array' && data.length >= 2) {
        // Blit UBO slots are stride-aligned Int32Arrays holding [ox, oy, 0, 0] per slot (64 i32s = 256B stride).
        for (let i = 0; i + 1 < data.length; i += 64) {
          if (data[i] !== 0 || data[i + 1] !== 0) shiftUboOffsets.push([data[i], data[i + 1]]);
        }
      }
      return origWriteBuf.call(this, buf, off, data, dataOff, size);
    };
    gWin.GPUCommandEncoder.prototype.copyTextureToTexture = function(src, dst, size) {
      copyTexCalls.push({ srcOrigin: src.origin || [0, 0, 0], dstOrigin: dst.origin || [0, 0, 0], size });
      return origCopyTex.call(this, src, dst, size);
    };
    {
      const baseA = makeInst(20, 20, 80, 60, 0);
      baseA[8] = 0.2; baseA[9] = 0.5; baseA[10] = 0.8; baseA[11] = 1;
      const patchA = makeInst(120, 40, 80, 60, 0);
      patchA[8] = 0.8; patchA[9] = 0.2; patchA[10] = 0.2; patchA[11] = 1;
      const patchB = makeInst(120, 40, 80, 60, 0);
      patchB[8] = 0.2; patchB[9] = 0.85; patchB[10] = 0.35; patchB[11] = 1;

      const fA = pack(baseA, patchA);
      const fB = pack(baseA, patchB);
      Hgpu.renderDirty(0, 0, -1, -1);
      Hgpu.present(fA.buf, fA.n, 0.95, 0.95, 0.95);
      await Hgpu.renderPixelsAsync();

      scissorCalls.length = 0;
      Hgpu.renderDirty(118, 38, 84, 64);
      Hgpu.present(fB.buf, fB.n, 0.95, 0.95, 0.95);
      const usedSubScissor = scissorCalls.some(([x, y, w, h]) => w < 512 && h < 384);
      const partialPx = await Hgpu.renderPixelsAsync();
      const backendAfterPartial = Hgpu.backendKind();

      Hgpu.renderDirty(0, 0, -1, -1);
      Hgpu.present(fB.buf, fB.n, 0.95, 0.95, 0.95);
      const coldPx = await Hgpu.renderPixelsAsync();

      const d = diffPixels(partialPx, coldPx);
      const pass = backendAfterPartial === 'webgpu' && usedSubScissor && d.diffPixels === 0 && d.maxDiff === 0;
      report.partialAndScroll.push({ name: 'partial_dirty_redraw', pass, usedSubScissor, backend: backendAfterPartial, ...d });
      if (!pass) {
        report.ok = false;
        report.errors.push('partial_dirty_redraw failed: ' + JSON.stringify({ usedSubScissor, backendAfterPartial, ...d }));
      }
    }
    for (const [name, y0, y1, dyPx, dirtyY, dirtyH] of [
      ['scroll_shift_down', 0, 12, -24, 162, 16],
      ['scroll_shift_up', 12, 0, 24, 14, 16],
    ]) {
      const s0 = buildScrollFrame(y0);
      const s1 = buildScrollFrame(y1);
      Hgpu.renderDirty(0, 0, -1, -1);
      Hgpu.present(s0.buf, s0.n, 0.96, 0.96, 0.98);
      await Hgpu.renderPixelsAsync();

      copyTexCalls.length = 0;
      scissorCalls.length = 0;
      shiftUboOffsets.length = 0;
      Hgpu.renderScrollShift(16, 16, 224, 160, 0, dyPx);
      Hgpu.renderDirty(16, dirtyY, 224, dirtyH);
      Hgpu.present(s1.buf, s1.n, 0.96, 0.96, 0.98);
      const usedShiftCopy = copyTexCalls.some((c) => {
        const sy = Array.isArray(c.srcOrigin) ? c.srcOrigin[1] : (c.srcOrigin.y || 0);
        const dy = Array.isArray(c.dstOrigin) ? c.dstOrigin[1] : (c.dstOrigin.y || 0);
        return sy !== dy;
      }) || shiftUboOffsets.some(([ox, oy]) => ox === 0 && oy === -dyPx);
      const usedSubScissor = scissorCalls.some(([x, y, w, h]) => h < 384);
      const shiftedPx = await Hgpu.renderPixelsAsync();
      const backendAfterScroll = Hgpu.backendKind();

      Hgpu.renderDirty(0, 0, -1, -1);
      Hgpu.present(s1.buf, s1.n, 0.96, 0.96, 0.98);
      const coldPx = await Hgpu.renderPixelsAsync();

      const d = diffPixels(shiftedPx, coldPx);
      const pass = backendAfterScroll === 'webgpu' && usedShiftCopy && usedSubScissor && d.diffPixels === 0 && d.maxDiff === 0;
      report.partialAndScroll.push({ name, pass, usedShiftCopy, usedSubScissor, backend: backendAfterScroll, ...d });
      if (!pass) {
        report.ok = false;
        report.errors.push(name + ' failed: ' + JSON.stringify({ usedShiftCopy, usedSubScissor, backendAfterScroll, ...d }));
      }
    }
    // The window's last pixel column drawn again beside a frosted bar and the row scrolled in: three parts that touch,
    // never one of the whole window, on both backends.
    {
      const glWin = fWgl.contentWindow;
      const origGlScissor = glWin.WebGL2RenderingContext.prototype.scissor;
      const glScissors = [];
      glWin.WebGL2RenderingContext.prototype.scissor = function(x, y, w, h) {
        glScissors.push([x, y, w, h]);
        return origGlScissor.call(this, x, y, w, h);
      };
      const s0 = buildBarScrollFrame(0), s1 = buildBarScrollFrame(6);
      for (const [name, H, scissors] of [['strips_apart_webgpu', Hgpu, scissorCalls], ['strips_apart_webgl2', Hgl, glScissors]]) {
        // (glass's programs are made off the frame: asked again until they are ready)
        for (let i = 0, px = null; i < 100 && !px; i++) {
          H.renderDirty(0, 0, -1, -1);
          H.present(s0.buf, s0.n, 0.96, 0.96, 0.98);
          px = await H.renderPixelsAsync();
          if (!px) await new Promise((r) => setTimeout(r, 20));
        }
        // (a frame kept first: WebGL2 keeps none until one is told in parts)
        H.renderDirty(0, 190, 256, 2);
        H.present(s0.buf, s0.n, 0.96, 0.96, 0.98);
        await H.renderPixelsAsync();

        scissors.length = 0;
        H.renderScrollShift(0, 0, 256, 192, 0, -12);
        H.renderDirty(0, 0, 256, 44);
        H.renderDirty(255, 0, 1, 192);
        H.renderDirty(0, 184, 256, 8);
        H.present(s1.buf, s1.n, 0.96, 0.96, 0.98);
        // (the column by itself: none where the three were made one)
        const strips = scissors.filter(([, , w, h]) => w <= 8 && h >= 192).length;
        const movedPx = await H.renderPixelsAsync();
        H.renderDirty(0, 0, -1, -1);
        H.present(s1.buf, s1.n, 0.96, 0.96, 0.98);
        const coldPx = await H.renderPixelsAsync();
        const d = diffPixels(movedPx, coldPx);
        const pass = H.backendKind() === name.split('_').pop() && strips > 0 && d.diffPixels === 0 && d.maxDiff === 0;
        report.partialAndScroll.push({ name, pass, strips, backend: H.backendKind(), ...d });
        if (!pass) {
          report.ok = false;
          report.errors.push(name + ' failed: ' + JSON.stringify({ backend: H.backendKind(), strips, sizes: scissors.slice(0, 12), ...d }));
        }
      }
      glWin.WebGL2RenderingContext.prototype.scissor = origGlScissor;
    }
    gWin.GPURenderPassEncoder.prototype.setScissorRect = origSetScissor;
    gWin.GPUQueue.prototype.writeBuffer = origWriteBuf;
    gWin.GPUCommandEncoder.prototype.copyTextureToTexture = origCopyTex;
    if (wgpuUncaptured.length > 0 || Hgpu.backendKind() !== 'webgpu') {
      report.ok = false;
      report.errors.push('Post-scroll WebGPU check failed: ' + JSON.stringify({ backend: Hgpu.backendKind(), wgpuUncaptured }));
    }

    // Custom fragment shaders on real WebGPU (WGSL from ShaderSource::portable) vs WebGL2 (the same GLSL):
    // the hero field and studio wallpaper, orientation, textures + RGBA16F + mips + destroy, and the WebGL2 fallback.
    await runCustomShaderChecks(report);

    // Real Chrome E2E fallback tests F1-F5
    const checkFallback = async (name, mode, query, expectBackend, expectCanvasReplaced, triggerAfterFrame1 = false) => {
      const f = await loadIframe('/iframe?mode=' + mode + '&' + query);
      const w = f.contentWindow;
      const H = w.__mbhost;
      const origC = w.document.getElementById('c');
      const r = makeInst(20, 20, 100, 60, 0);
      r[8] = 0.1; r[9] = 0.6; r[10] = 0.9; r[11] = 1;
      const scene = pack(r);

      let frameCount = 0;
      await new Promise((resolve) => {
        H.addOnFirstPresented(() => resolve());
        H.run(name, () => {
          frameCount++;
          H.present(scene.buf, scene.n, 1, 1, 1);
        }, () => {}, () => {}, () => {}, () => {});
      });

      if (triggerAfterFrame1 && typeof w.__triggerWgpuLost === 'function') {
        const backendChanged = new Promise((resolve) => {
          w.addEventListener('invar:backend', (ev) => {
            if (ev.detail && ev.detail.backend === 'webgl2') resolve();
          });
        });
        w.__triggerWgpuLost();
        await backendChanged;
        await new Promise((r) => setTimeout(r, 50));
      }

      const curC = w.document.getElementById('c');
      const cCount = w.document.querySelectorAll('#c').length;
      const replaced = curC !== origC;
      const backend = H.backendKind();
      const adapterCalls = w.__adapterCalls || 0;
      const pass = backend === expectBackend && replaced === expectCanvasReplaced && cCount === 1 && frameCount >= 1 && (mode !== 'f5' || adapterCalls === 0);
      report.fallbacks.push({ name, pass, backend, replaced, canvasCount: cCount, frameCount, adapterCalls });
      if (!pass) {
        report.ok = false;
        report.errors.push('fallback ' + name + ' failed: backend=' + backend + ', replaced=' + replaced + ', cCount=' + cCount + ', frames=' + frameCount + ', adapterCalls=' + adapterCalls);
      }
      H.stop();
      f.remove();
    };

    await checkFallback('F1_no_navigator_gpu', 'f1', 'INVAR_WEB_BACKEND=webgpu', 'webgl2', false);
    await checkFallback('F2_null_adapter', 'f2', 'INVAR_WEB_BACKEND=webgpu', 'webgl2', false);
    await checkFallback('F3b_configure_throws_replaces_canvas', 'f3b', 'INVAR_WEB_BACKEND=webgpu', 'webgl2', true);
    await checkFallback('F5_forced_webgl2_zero_probe', 'f5', 'INVAR_WEB_BACKEND=webgl2', 'webgl2', false);

    // Hardened F4: real WebGPU + popup + static red JPEG stream -> inject unknown -> verify BOTH main & popup recover red stream in new WebGL2 frames
    {
      const c2 = document.createElement('canvas');
      c2.width = 32; c2.height = 32;
      const cc = c2.getContext('2d');
      cc.fillStyle = 'rgb(255,0,0)'; cc.fillRect(0, 0, 32, 32);
      const jpg = new Uint8Array(await (await new Promise((r) => c2.toBlob(r, 'image/jpeg'))).arrayBuffer());
      const sampleAt = (p) => p ? Array.from(p.px.slice((10 * p.w + 10) * 4, (10 * p.w + 10) * 4 + 4)) : null;
      const isRed = (px) => px && px[0] >= 245 && px[1] <= 10 && px[2] <= 10 && px[3] === 255;

      const f = await loadIframe('/iframe?mode=f4&INVAR_WEB_BACKEND=webgpu');
      const w = f.contentWindow, H = w.__mbhost;
      const origC = w.document.getElementById('c');
      let popup = null;
      const origOpen = w.open.bind(w);
      w.open = (...a) => { popup = origOpen(...a); return popup; };

      const earlyId = H.imageLoadBytes(makeRawPremulImage(4, 4), 0);
      let sid = 0;
      const blue = makeInst(0, 0, 100, 100, 0); blue[8] = 0; blue[9] = 0; blue[10] = 1; blue[11] = 1;
      const stInst = makeInst(0, 0, 100, 100, 4); stInst[8] = stInst[9] = stInst[10] = stInst[11] = stInst[14] = stInst[15] = 1;
      const resetLog = [];
      let mainGlPx = null, popupGlPx = null, mainGlFrames = 0, popupGlFrames = 0;
      H.setOutside((k, id, s) => { if (k === 22) resetLog.push([H.backendKind(), H.layerSupported()]); });

      await new Promise((resolve) => {
        H.addOnFirstPresented(() => resolve());
        H.run('f4-stream', () => {
          const wid = H.windows(4);
          H.renderDirty(0, 0, -1, -1);
          const st = H.present(sid ? stInst : blue, 1, 1, 1, 1);
          if (H.backendKind() === 'webgl2' && sid && st === 'presented') {
            const px = sampleAt(H.renderPixels());
            if (wid === 0) { mainGlPx = px; mainGlFrames++; }
            else { popupGlPx = px; popupGlFrames++; }
          }
        }, () => {}, () => {}, () => {}, () => {});
      });

      const earlyState = H.imageInfo(earlyId, new Int32Array(4));
      const winId = H.windows(1, 0, '{"w":240,"h":180}');
      const origPopupC = popup ? popup.document.querySelector('canvas') : null;
      sid = H.streamOpen();
      stInst[20] = 4194304 + sid;
      H.streamJpeg(sid, jpg, 100);
      await new Promise((r) => setTimeout(r, 80));
      H.streamNext(sid);
      H.streamShow(sid, 100);
      H.requestFrame();
      await new Promise((r) => setTimeout(r, 120));
      const preGpuPx = sampleAt(await H.renderPixelsAsync());

      const fellBack = new Promise((resolve) => {
        w.addEventListener('invar:backend', (ev) => {
          if (ev.detail && ev.detail.backend === 'webgl2') resolve();
        });
      });
      w.__triggerWgpuLost();
      await fellBack;
      for (let i = 0; i < 80 && (mainGlFrames < 1 || popupGlFrames < 1); i++) {
        if (i % 4 === 0) H.requestFrame();
        await new Promise((r) => setTimeout(r, 25));
      }
      const mainReplaced = w.document.getElementById('c') !== origC;
      const popupReplaced = !!(popup && popup.document.querySelector('canvas') !== origPopupC);
      const pass = winId > 0
        && earlyState === 1
        && isRed(preGpuPx)
        && mainGlFrames >= 1 && isRed(mainGlPx)
        && popupGlFrames >= 1 && isRed(popupGlPx)
        && mainReplaced && popupReplaced
        && resetLog.length === 1 && resetLog[0][0] === 'webgl2' && resetLog[0][1] === 1;
      report.fallbacks.push({
        name: 'F4_runtime_device_lost_stream_and_popup',
        pass,
        backend: H.backendKind(),
        replaced: mainReplaced,
        popupReplaced,
        canvasCount: w.document.querySelectorAll('#c').length,
        frameCount: mainGlFrames + popupGlFrames,
        earlyState,
        winId,
        preGpuPx,
        mainGlPx,
        popupGlPx,
        resetLog,
      });
      if (!pass) {
        report.ok = false;
        report.errors.push('F4 stream/popup recovery failed: ' + JSON.stringify({ earlyState, winId, mainReplaced, popupReplaced, mainGlFrames, popupGlFrames, preGpuPx, mainGlPx, popupGlPx, resetLog }));
      }
      if (winId) H.windows(3, winId);
      H.stop();
      f.remove();
    }

    // Real Chrome: pipeline rejection, dynamic oversized canvas, unsupported kind 5 offline replay, popup rebuild failure, and 5x 2048^2 PNG budget
    {
      // 1. Pipeline rejection -> WebGL2 fallback + first present
      const f = await loadIframe('/iframe?mode=core&INVAR_WEB_BACKEND=webgpu');
      const w = f.contentWindow, H = w.__mbhost;
      const origC = w.document.getElementById('c');
      w.GPUDevice.prototype.createRenderPipelineAsync = async function() { throw new Error('injected-pipe-reject'); };
      const b = makeInst(0, 0, 64, 64, 0); b[8] = 1; b[11] = 1;
      let sent = 0;
      await new Promise((resolve) => {
        H.addOnFirstPresented(() => { sent++; resolve(); });
        H.run('pipe-rej', () => H.present(b, 1, 1, 1, 1), () => {}, () => {}, () => {}, () => {});
      });
      const replaced = w.document.getElementById('c') !== origC;
      const cCount = w.document.querySelectorAll('#c').length;
      const pass = H.backendKind() === 'webgl2' && sent === 1 && replaced && cCount === 1;
      report.fallbacks.push({ name: 'chrome_pipeline_rejection_fallback', pass, backend: H.backendKind(), replaced, canvasCount: cCount, frameCount: sent });
      if (!pass) { report.ok = false; report.errors.push('chrome_pipeline_rejection_fallback failed'); }
      H.stop(); f.remove();
    }
    {
      // 2. Dynamic oversized canvas -> WebGL2 fallback, never fires WebGPU first present
      const f = await loadIframe('/iframe?mode=core&INVAR_WEB_BACKEND=webgpu');
      const w = f.contentWindow, H = w.__mbhost;
      const origC = w.document.getElementById('c');
      const firstBackends = [];
      H.addOnFirstPresented(() => firstBackends.push(H.backendKind()));
      await H.renderInitAsync(64, 8, 1);
      const initKind = H.backendKind();
      w.document.getElementById('c').width = 9000;
      const b = makeInst(0, 0, 9000, 8, 0); b[8] = 1; b[11] = 1;
      H.present(b, 1, 0, 0, 0);
      await new Promise((r) => setTimeout(r, 80));
      const replaced = w.document.getElementById('c') !== origC;
      const cCount = w.document.querySelectorAll('#c').length;
      const pass = initKind === 'webgpu' && H.backendKind() === 'webgl2' && replaced && cCount === 1 && !firstBackends.includes('webgpu');
      report.fallbacks.push({ name: 'chrome_dynamic_oversized_canvas', pass, backend: H.backendKind(), replaced, canvasCount: cCount, frameCount: firstBackends.length });
      if (!pass) { report.ok = false; report.errors.push('chrome_dynamic_oversized_canvas failed: ' + JSON.stringify({ initKind, backend: H.backendKind(), firstBackends })); }
      H.stop(); f.remove();
    }
    {
      // 3. Unknown future kind 99 in offline renderInitAsync -> immediate WebGL2 fallback + replay (first renderPixelsAsync === 0 diff vs WebGL2!)
      const f = await loadIframe('/iframe?mode=core&INVAR_WEB_BACKEND=webgpu');
      const fRef = await loadIframe('/iframe?mode=core&INVAR_WEB_BACKEND=webgl2');
      const w = f.contentWindow, H = w.__mbhost;
      const Href = fRef.contentWindow.__mbhost;
      const origC = w.document.getElementById('c');
      await H.renderInitAsync(64, 64, 1);
      Href.renderInit(64, 64, 1);
      const rect = makeInst(0, 0, 40, 40, 0); rect[8] = 0.2; rect[9] = 0.4; rect[10] = 0.5; rect[11] = 1;
      const unk = makeInst(0, 0, 16, 16, 99);
      const scene = pack(rect, unk);
      H.present(scene.buf, scene.n, 1, 1, 1);
      const firstPx = await H.renderPixelsAsync();
      Href.present(scene.buf, scene.n, 1, 1, 1);
      const refPx = Href.renderPixels();
      const d = diffPixels(firstPx, refPx);
      const replaced = w.document.getElementById('c') !== origC;
      const cCount = w.document.querySelectorAll('#c').length;
      const pass = H.backendKind() === 'webgl2' && H.backendInfo().fallbackReason === 'wgpu-unsupported-kind:99' && replaced && cCount === 1 && d.diffPixels === 0 && d.maxDiff === 0;
      report.fallbacks.push({ name: 'chrome_unsupported_kind99_fallback', pass, backend: H.backendKind(), replaced, canvasCount: cCount, ...d });
      if (!pass) { report.ok = false; report.errors.push('chrome_unsupported_kind99_fallback failed: ' + JSON.stringify({ backend: H.backendKind(), reason: H.backendInfo().fallbackReason, ...d })); }
      H.stop(); Href.stop(); f.remove(); fRef.remove();
    }
    {
      // 4. Popup GL rebuild failure during F4 closes the real popup window (winId > 0 required!)
      const f = await loadIframe('/iframe?mode=f4&INVAR_WEB_BACKEND=webgpu');
      const w = f.contentWindow, H = w.__mbhost;
      const origC = w.document.getElementById('c');
      let popup = null;
      const origOpen = w.open.bind(w);
      w.open = (...a) => { popup = origOpen(...a); return popup; };
      const b = makeInst(0, 0, 32, 32, 0); b[8] = 1; b[11] = 1;
      let popupGlFrames = 0;
      await new Promise((resolve) => {
        H.addOnFirstPresented(() => resolve());
        H.run('popup-fail', () => {
          if (H.backendKind() === 'webgl2' && H.windows(4) === 0) popupGlFrames++;
          H.present(b, 1, 1, 1, 1);
        }, () => {}, () => {}, () => {}, () => {});
      });
      const winId = H.windows(1, 0, '{"w":200,"h":160}');
      if (winId > 0 && popup) {
        const origGet = popup.HTMLCanvasElement.prototype.getContext;
        popup.HTMLCanvasElement.prototype.getContext = function(k, ...rest) {
          return k === 'webgl2' ? null : origGet.call(this, k, ...rest);
        };
      }
      w.__triggerWgpuLost();
      await new Promise((r) => setTimeout(r, 200));
      const replaced = w.document.getElementById('c') !== origC;
      const cCount = w.document.querySelectorAll('#c').length;
      const closed = !!(popup && popup.closed === true);
      const pass = winId > 0 && H.windows(8, winId) === 0 && closed && replaced && cCount === 1;
      report.fallbacks.push({ name: 'chrome_popup_rebuild_fail_closes', pass, backend: H.backendKind(), replaced, canvasCount: cCount, frameCount: popupGlFrames, winId, closed });
      if (!pass) { report.ok = false; report.errors.push('chrome_popup_rebuild_fail_closes failed: winId=' + winId + ', closed=' + closed); }
      if (popup && !popup.closed) popup.close();
      H.stop(); f.remove();
    }
    {
      // 5. P1-E: 5 x 2048^2 PNGs (> 64 MiB CPU copy budget) -> graceful WebGL2 fallback, ALL 5 stay imageInfo===1 && imagePixels===1!
      const cBig = document.createElement('canvas');
      cBig.width = 2048; cBig.height = 2048;
      const ctxBig = cBig.getContext('2d');
      ctxBig.fillStyle = '#336699'; ctxBig.fillRect(0, 0, 2048, 2048);
      const bigPng = new Uint8Array(await (await new Promise((r) => cBig.toBlob(r, 'image/png'))).arrayBuffer());

      const f = await loadIframe('/iframe?mode=core&INVAR_WEB_BACKEND=webgpu');
      const w = f.contentWindow, H = w.__mbhost;
      const origC = w.document.getElementById('c');
      await H.renderInitAsync(64, 64, 1);
      const ids = [];
      for (let i = 0; i < 5; i++) {
        ids.push(H.imageLoadBytes(bigPng, 0));
      }
      for (const id of ids) await waitImageReady(H, id);
      const pxBuf = new Uint8Array(2048 * 2048 * 4);
      const okReads = ids.map((id) => H.imagePixels(id, pxBuf));
      const replaced = w.document.getElementById('c') !== origC;
      const pass = H.backendKind() === 'webgl2' && H.backendInfo().fallbackReason === 'wgpu-image-pixels-budget' && replaced && okReads.every((v) => v === 1);
      report.fallbacks.push({ name: 'chrome_bitmap_budget_preserves_all_imagePixels', pass, backend: H.backendKind(), replaced, canvasCount: w.document.querySelectorAll('#c').length, okReads });
      if (!pass) { report.ok = false; report.errors.push('chrome_bitmap_budget_preserves_all_imagePixels failed: ' + JSON.stringify({ backend: H.backendKind(), okReads })); }
      for (const id of ids) H.imageFree(id);
      H.stop(); f.remove();
    }
    {
      // 6. R3 P1-1: refFrame per-submit snapshot on cold start & resize (red then blue in same JS task -> exact red, blue!)
      const decodePngPixel = async (dataUrl) => {
        const img = new Image();
        await new Promise((res, rej) => { img.onload = res; img.onerror = rej; img.src = dataUrl; });
        const c = document.createElement('canvas'); c.width = img.width; c.height = img.height;
        const ctx = c.getContext('2d'); ctx.drawImage(img, 0, 0);
        return Array.from(ctx.getImageData(4, 4, 1, 1).data);
      };
      const f = await loadIframe('/iframe?mode=core&INVAR_WEB_BACKEND=webgpu');
      const w = f.contentWindow, H = w.__mbhost;
      const origC = w.document.getElementById('c');
      await H.renderInitAsync(64, 64, 1);
      const initKind = H.backendKind();
      const red = makeInst(0, 0, 64, 64, 0); red[8] = 1; red[11] = 1;
      const blue = makeInst(0, 0, 64, 64, 0); blue[10] = 1; blue[11] = 1;
      // Cold start: request only first frame refFrame, then immediately present blue
      H.refFrame('cold_red');
      H.present(red, 1, 0, 0, 0);
      H.present(blue, 1, 0, 0, 0);
      // Resize: 64 -> 66, request both red & blue in same JS task
      w.document.getElementById('c').width = 66;
      H.refFrame('resize_red');
      H.present(red, 1, 0, 0, 0);
      H.refFrame('resize_blue');
      H.present(blue, 1, 0, 0, 0);
      for (let i = 0; i < 30 && !(w.__mbref && w.__mbref.cold_red && w.__mbref.resize_red && w.__mbref.resize_blue); i++) {
        await new Promise((r) => setTimeout(r, 20));
      }
      const pCold = w.__mbref && w.__mbref.cold_red ? await decodePngPixel(w.__mbref.cold_red) : null;
      const pResRed = w.__mbref && w.__mbref.resize_red ? await decodePngPixel(w.__mbref.resize_red) : null;
      const pResBlue = w.__mbref && w.__mbref.resize_blue ? await decodePngPixel(w.__mbref.resize_blue) : null;
      const endKind = H.backendKind();
      const replaced = w.document.getElementById('c') !== origC;
      const cCount = w.document.querySelectorAll('#c').length;
      const isR = (p) => p && p[0] === 255 && p[1] === 0 && p[2] === 0 && p[3] === 255;
      const isB = (p) => p && p[0] === 0 && p[1] === 0 && p[2] === 255 && p[3] === 255;
      const pass = initKind === 'webgpu' && endKind === 'webgpu' && !replaced && cCount === 1 && isR(pCold) && isR(pResRed) && isB(pResBlue);
      report.fallbacks.push({ name: 'chrome_refFrame_per_submit_snapshot', pass, backend: endKind, replaced, canvasCount: cCount, pCold, pResRed, pResBlue });
      if (!pass) { report.ok = false; report.errors.push('chrome_refFrame_per_submit_snapshot failed: ' + JSON.stringify({ initKind, endKind, replaced, cCount, pCold, pResRed, pResBlue })); }
      H.stop(); f.remove();
    }
    {
      // 7. R4 P1-1/P1-2 + PR2 review: offline mixed ready RAW + PNG + delayed 25ms PDF + unknown kind 99 -> sync GL texture upload,
      //    immediate 'presented', 0 diff vs WebGL2, 2x concurrent renderPixelsAsync identical,
      //    blue frame submitted BEFORE awaiting first readback never regresses to red, and refFrame('mixed') captures red (not blue)!
      const decodePngPixelAt = async (dataUrl, x, y) => {
        const img = new Image();
        await new Promise((res, rej) => { img.onload = res; img.onerror = rej; img.src = dataUrl; });
        const c = document.createElement('canvas'); c.width = img.width; c.height = img.height;
        const ctx = c.getContext('2d'); ctx.drawImage(img, 0, 0);
        return Array.from(ctx.getImageData(x, y, 1, 1).data);
      };
      const rawRed = new Uint8Array(16 + 8 * 8 * 4);
      rawRed.set([0x4d, 0x42, 0x52, 0x41, 0x57, 0x50, 0x52, 0x45], 0);
      const dv = new DataView(rawRed.buffer); dv.setUint32(8, 8, true); dv.setUint32(12, 8, true);
      for (let i = 16; i < rawRed.length; i += 4) { rawRed[i] = 255; rawRed[i + 1] = 0; rawRed[i + 2] = 0; rawRed[i + 3] = 255; }
      const pngCanvas = document.createElement('canvas'); pngCanvas.width = 8; pngCanvas.height = 8;
      const pngCtx = pngCanvas.getContext('2d'); pngCtx.fillStyle = '#ffff00'; pngCtx.fillRect(0, 0, 8, 8);
      const pngBytes = new Uint8Array(await (await new Promise((r) => pngCanvas.toBlob(r, 'image/png'))).arrayBuffer());
      const pdfGreen = new Uint8Array(8 * 8 * 4);
      for (let i = 0; i < pdfGreen.length; i += 4) { pdfGreen[i] = 0; pdfGreen[i + 1] = 255; pdfGreen[i + 2] = 0; pdfGreen[i + 3] = 255; }

      const f = await loadIframe('/iframe?mode=core&INVAR_WEB_BACKEND=webgpu');
      const fRef = await loadIframe('/iframe?mode=core&INVAR_WEB_BACKEND=webgl2');
      const w = f.contentWindow, H = w.__mbhost, Href = fRef.contentWindow.__mbhost;
      const origC = w.document.getElementById('c');
      await H.renderInitAsync(64, 64, 1);
      Href.renderInit(64, 64, 1);

      const attachPdf = (h) => {
        h.pdfProvider = {
          open: async () => ({ pages: 1, sizes: [8, 8] }),
          render: async () => {
            await new Promise((r) => setTimeout(r, 25));
            return { w: 8, h: 8, rgba: pdfGreen };
          },
          close: () => {},
        };
      };
      attachPdf(H);
      attachPdf(Href);
      const docG = H.pdfOpen(new Uint8Array(4));
      const docL = Href.pdfOpen(new Uint8Array(4));
      await new Promise((r) => setTimeout(r, 20));
      const pdfImgG = H.pdfPageLoad(docG, 0, 64);
      const pdfImgL = Href.pdfPageLoad(docL, 0, 64);
      const imgG = H.imageLoadBytes(rawRed, 0);
      const imgL = Href.imageLoadBytes(rawRed, 0);
      const pngImgG = H.imageLoadBytes(pngBytes, 0);
      const pngImgL = Href.imageLoadBytes(pngBytes, 0);
      await Promise.all([
        waitImageReady(H, imgG), waitImageReady(Href, imgL),
        waitImageReady(H, pngImgG), waitImageReady(Href, pngImgL),
        waitImageReady(H, pdfImgG), waitImageReady(Href, pdfImgL),
      ]);

      const picG = makeInst(0, 0, 24, 24, 4); picG[8] = picG[9] = picG[10] = picG[11] = picG[14] = picG[15] = 1; picG[20] = imgG;
      const picL = makeInst(0, 0, 24, 24, 4); picL[8] = picL[9] = picL[10] = picL[11] = picL[14] = picL[15] = 1; picL[20] = imgL;
      const pngG = makeInst(32, 0, 24, 24, 4); pngG[8] = pngG[9] = pngG[10] = pngG[11] = pngG[14] = pngG[15] = 1; pngG[20] = pngImgG;
      const pngL = makeInst(32, 0, 24, 24, 4); pngL[8] = pngL[9] = pngL[10] = pngL[11] = pngL[14] = pngL[15] = 1; pngL[20] = pngImgL;
      const pdfG = makeInst(0, 32, 24, 24, 4); pdfG[8] = pdfG[9] = pdfG[10] = pdfG[11] = pdfG[14] = pdfG[15] = 1; pdfG[20] = pdfImgG;
      const pdfL = makeInst(0, 32, 24, 24, 4); pdfL[8] = pdfL[9] = pdfL[10] = pdfL[11] = pdfL[14] = pdfL[15] = 1; pdfL[20] = pdfImgL;
      const unk = makeInst(32, 32, 24, 24, 99);
      const sceneG = pack(picG, pngG, pdfG, unk);
      const sceneL = pack(picL, pngL, pdfL, unk);

      H.refFrame('mixed');
      const st = H.present(sceneG.buf, sceneG.n, 1, 1, 1);
      // Capture two concurrent readback promises AND submit blue frame BEFORE awaiting first readback!
      const pFirstA = H.renderPixelsAsync();
      const pFirstB = H.renderPixelsAsync();
      const blue = makeInst(0, 0, 64, 64, 0); blue[10] = 1; blue[11] = 1;
      H.present(blue, 1, 0, 0, 0);
      const [firstPxA, firstPxB, bluePx] = await Promise.all([pFirstA, pFirstB, H.renderPixelsAsync()]);
      Href.present(sceneL.buf, sceneL.n, 1, 1, 1);
      const refPx = Href.renderPixels();
      const dA = diffPixels(firstPxA, refPx);
      const dB = diffPixels(firstPxB, refPx);
      const blueSample = Array.from(bluePx.px.slice((4 * bluePx.w + 4) * 4, (4 * bluePx.w + 4) * 4 + 4));
      const mixedRefSample = w.__mbref && w.__mbref.mixed ? await decodePngPixelAt(w.__mbref.mixed, 4, 4) : null;

      const replaced = w.document.getElementById('c') !== origC;
      const cCount = w.document.querySelectorAll('#c').length;
      const pass = st === 'presented'
        && H.backendKind() === 'webgl2'
        && replaced && cCount === 1
        && dA.diffPixels === 0 && dA.maxDiff === 0
        && dB.diffPixels === 0 && dB.maxDiff === 0
        && blueSample[0] === 0 && blueSample[1] === 0 && blueSample[2] === 255 && blueSample[3] === 255
        && mixedRefSample && mixedRefSample[0] === 255 && mixedRefSample[1] === 0 && mixedRefSample[2] === 0 && mixedRefSample[3] === 255;
      report.fallbacks.push({ name: 'chrome_offline_mixed_image_png_pdf_and_kind99', pass, backend: H.backendKind(), replaced, canvasCount: cCount, presentStatus: st, dA, dB, blueSample, mixedRefSample });
      if (!pass) { report.ok = false; report.errors.push('chrome_offline_mixed_image_png_pdf_and_kind99 failed: ' + JSON.stringify({ st, backend: H.backendKind(), dA, dB, blueSample, mixedRefSample })); }
      H.stop(); Href.stop(); f.remove(); fRef.remove();
    }

    fWgpu.remove();
    fWgl.remove();
  } catch (err) {
    report.ok = false;
    report.errors.push(String(err && err.stack ? err.stack : err));
  }

  await fetch('/result', {
    method: 'POST',
    headers: { 'content-type': 'application/json' },
    body: JSON.stringify(report),
  });
}

run();
</script>
</body></html>`;
}

async function main() {
  const chromeBin = findChromeBinary();
  const hostJs = fs.readFileSync(HOST_JS_PATH, 'utf8');
  const hostWebgpuJs = fs.readFileSync(HOST_WEBGPU_JS_PATH, 'utf8');
  const customShaders = translateCustomShaders();

  let resolveResult, rejectResult;
  const resultPromise = new Promise((res, rej) => { resolveResult = res; rejectResult = rej; });

  const server = http.createServer((req, res) => {
    const u = new URL(req.url, 'http://127.0.0.1');
    if (u.pathname === '/') {
      res.writeHead(200, { 'content-type': 'text/html; charset=utf-8' });
      res.end(buildDriverHtml());
      return;
    }
    if (u.pathname === '/iframe') {
      const mode = u.searchParams.get('mode') || 'core';
      res.writeHead(200, { 'content-type': 'text/html; charset=utf-8' });
      res.end(buildIframeHtml(mode));
      return;
    }
    if (u.pathname === '/host.js') {
      res.writeHead(200, { 'content-type': 'application/javascript; charset=utf-8' });
      res.end(hostJs);
      return;
    }
    if (u.pathname === '/custom-shaders.json') {
      res.writeHead(200, { 'content-type': 'application/json; charset=utf-8' });
      res.end(JSON.stringify(customShaders));
      return;
    }
    if (u.pathname === '/host_webgpu.js') {
      res.writeHead(200, { 'content-type': 'application/javascript; charset=utf-8' });
      res.end(hostWebgpuJs);
      return;
    }
    if (req.method === 'POST' && u.pathname === '/result') {
      const chunks = [];
      req.on('data', (c) => chunks.push(c));
      req.on('end', () => {
        res.writeHead(200, { 'content-type': 'text/plain' });
        res.end('ok');
        try { resolveResult(JSON.parse(Buffer.concat(chunks).toString('utf8'))); }
        catch (e) { rejectResult(e); }
      });
      return;
    }
    res.writeHead(404);
    res.end();
  });

  await new Promise((r) => server.listen(0, '127.0.0.1', r));
  const { port } = server.address();
  const url = `http://127.0.0.1:${port}/`;
  const userDataDir = fs.mkdtempSync(path.join(os.tmpdir(), 'invar-wgpu-core-'));
  const isHeadlessShell = path.basename(chromeBin).includes('headless');
  const args = [
    ...(isHeadlessShell ? [] : ['--headless=new']),
    '--enable-unsafe-webgpu',
    '--use-gl=angle',
    ...(process.platform === 'darwin'
      ? ['--use-angle=metal']
      : ['--use-angle=swiftshader', '--enable-unsafe-swiftshader']),
    '--enable-webgl',
    '--disable-popup-blocking',
    '--ignore-gpu-blocklist',
    '--no-first-run',
    '--no-default-browser-check',
    `--user-data-dir=${userDataDir}`,
    url,
  ];

  const child = spawn(chromeBin, args, { stdio: ['ignore', 'ignore', 'pipe'] });
  const stderrChunks = [];
  child.stderr.on('data', (d) => stderrChunks.push(d));
  const timer = setTimeout(() => rejectResult(new Error('Timeout waiting for Chrome WebGPU test')), 120000);

  let report;
  try {
    report = await resultPromise;
  } finally {
    clearTimeout(timer);
    try { child.kill('SIGTERM'); } catch {}
    server.close();
    try { fs.rmSync(userDataDir, { recursive: true, force: true }); } catch {}
  }

  if (JSON_MODE) {
    console.log(JSON.stringify(report, null, 2));
  } else {
    console.log(`WebGPU: ${report.wgpuBackend} (${report.wgpuInfo})`);
    console.log(`WebGL2: ${report.wglBackend} (${report.wglInfo})`);
    console.log('\nCore WebGPU vs WebGL2 Pixel Parity (target: maxDiff <= 1):');
    for (const r of report.parity) {
      console.log(`  ${r.pass ? 'PASS' : 'FAIL'} ${r.name}: diffPixels=${r.diffPixels}/${r.totalPixels}, maxDiff=${r.maxDiff}`);
    }
    console.log('\nWebGPU Partial & Scroll vs Cold Full Frame (target: diffPixels === 0, maxDiff === 0):');
    for (const r of report.partialAndScroll) {
      console.log(`  ${r.pass ? 'PASS' : 'FAIL'} ${r.name}: diffPixels=${r.diffPixels}/${r.totalPixels}, maxDiff=${r.maxDiff}`);
    }
    console.log('\nImagePixels & LayerReadback:');
    console.log(`  imagePixels: ${JSON.stringify(report.imagePixelsCheck)}`);
    console.log(`  layerReadback: ${JSON.stringify(report.layerReadbackCheck)}`);
    console.log('\nReal Chrome E2E Fallbacks (F1-F5):');
    for (const f of report.fallbacks) {
      console.log(`  ${f.pass ? 'PASS' : 'FAIL'} ${f.name}: backend=${f.backend}, replaced=${f.replaced}, #c=${f.canvasCount}, frames=${f.frameCount}`);
    }
    console.log('\nCustom Shaders (WGSL from ShaderSource::portable on WebGPU vs GLSL on WebGL2, target: maxDiff <= 2):');
    for (const r of report.customShaders || []) {
      const diff = r.diffPixels !== undefined ? `, diffPixels=${r.diffPixels}/${r.totalPixels}, maxDiff=${r.maxDiff}` : '';
      const extra = r.reason !== undefined ? `, reason=${r.reason}, center=${JSON.stringify(r.center)}` : '';
      console.log(`  ${r.pass ? 'PASS' : 'FAIL'} ${r.name}: backend=${r.backend}${diff}${extra}`);
    }
    if (report.errors.length) {
      console.error('\nErrors:\n  ' + report.errors.join('\n  '));
    }
  }

  process.exit(report.ok ? 0 : 1);
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
