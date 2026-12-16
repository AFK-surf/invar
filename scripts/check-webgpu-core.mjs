#!/usr/bin/env node
/**
 * Real-GPU Chromium verification for the WebGPU core rendering backend and
 * F1-F5 WebGL2 fallback paths (zero external npm dependencies).
 *
 * Usage:
 *   node scripts/check-webgpu-core.mjs [--json]
 *   CHROME_BIN=/path/to/chrome-headless-shell node scripts/check-webgpu-core.mjs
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
    gWin.GPURenderPassEncoder.prototype.setScissorRect = origSetScissor;
    gWin.GPUQueue.prototype.writeBuffer = origWriteBuf;
    gWin.GPUCommandEncoder.prototype.copyTextureToTexture = origCopyTex;
    if (wgpuUncaptured.length > 0 || Hgpu.backendKind() !== 'webgpu') {
      report.ok = false;
      report.errors.push('Post-scroll WebGPU check failed: ' + JSON.stringify({ backend: Hgpu.backendKind(), wgpuUncaptured }));
    }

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
  const timer = setTimeout(() => rejectResult(new Error('Timeout waiting for Chrome WebGPU test')), 60000);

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
