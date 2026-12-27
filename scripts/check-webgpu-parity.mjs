#!/usr/bin/env node
/**
 * Real-GPU Chromium pixel-parity verification for WebGPU vs WebGL2 across:
 *   - All V1..V22 optical / glass / adaptive / surface / custom-shader vectors
 *   - All 17 Host E2E checks (H1..H17)
 *   - Async layer export (H.layerReadStart / Take / Cancel + OUTSIDE_LAYER_READ = 26)
 *   - Foreground refractive lens (kind 8), blur layers (kind 14/15), merged liquid glass,
 *     H.meshDrawBatch (bm = 0..6), and INVAR_WEB_BLUR_FUSED=0|1
 *
 * Usage:
 *   node scripts/check-webgpu-parity.mjs [--json]
 *   CHROME_BIN=/path/to/chrome-headless-shell node scripts/check-webgpu-parity.mjs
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

function findChrome() {
  if (process.env.CHROME_BIN && isExecutable(process.env.CHROME_BIN)) return process.env.CHROME_BIN;
  const home = os.homedir();
  const caches = [
    process.env.PLAYWRIGHT_BROWSERS_PATH,
    path.join(home, 'Library', 'Caches', 'ms-playwright'),
    path.join(home, '.cache', 'ms-playwright'),
  ].filter(Boolean);
  for (const c of caches) {
    const hit = findInPlaywrightCache(c);
    if (hit) return hit;
  }
  const sys = [
    '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome',
    '/Applications/Chromium.app/Contents/MacOS/Chromium',
    '/usr/bin/chromium',
    '/usr/bin/chromium-browser',
    '/usr/bin/google-chrome',
  ];
  for (const c of sys) {
    if (isExecutable(c)) return c;
  }
  for (const name of ['google-chrome', 'chromium', 'chromium-browser']) {
    const r = spawnSync('which', [name], { encoding: 'utf8' });
    if (r.status === 0 && r.stdout.trim() && isExecutable(r.stdout.trim())) return r.stdout.trim();
  }
  return null;
}

function buildIframeHtml(probeScan = false) {
  const probeScript = probeScan
    ? `\n  window.__scanCounts = { prescan: 0, scanRun: 0 };\n  window.__invarWebgpuUrl = '/host_webgpu.js?probe_scan=1';`
    : '';
  return `<!doctype html><html><body style="margin:0;background:#000">
<canvas id="c" width="256" height="256"></canvas>
<script>
  window.__uncaptured = [];
  window.__hostLogs = [];${probeScript}
  // Deterministic virtual clock for lockstep dt comparison without shot_at=0 (keeps normal adRaf/cv/quiet paths).
  let __vNow = 1000.0;
  window.__stepClock = (ms) => { __vNow += ms; return __vNow; };
  performance.now = () => __vNow;
  const origLog = console.log;
  console.log = (...a) => {
    const s = a.join(' ');
    window.__hostLogs.push(s);
    if (s.includes('uncapturederror')) window.__uncaptured.push(s);
    origLog.apply(console, a);
  };
</script>
<script src="/host.js"></script>
</body></html>`;
}

function buildHarnessHtml() {
  return `<!doctype html><html><body><script>
(async () => {
  const report = {
    ok: true,
    wgpuBackend: null,
    wgpuInfo: null,
    wglBackend: null,
    wglInfo: null,
    vectors: [],
    hostE2E: [],
    extras: [],
    uncapturedErrors: [],
    errors: [],
  };

  function loadIframe(src) {
    return new Promise((resolve, reject) => {
      const f = document.createElement('iframe');
      f.style.width = '400px';
      f.style.height = '400px';
      f.onload = () => resolve(f);
      f.onerror = (e) => reject(new Error('iframe load failed: ' + src));
      f.src = src;
      document.body.appendChild(f);
    });
  }

  const INST = 64;
  const LAYER_TEX = 12582912;

  function makeInst(x, y, w, h, kind) {
    const a = new Float64Array(INST);
    a[0] = x; a[1] = y; a[2] = w; a[3] = h;
    a[5] = kind;
    a[15] = 1;
    a[16] = -1e9; a[17] = -1e9; a[18] = 1e9; a[19] = 1e9;
    a[40] = -1e9; a[41] = -1e9; a[42] = 1e9; a[43] = 1e9;
    return a;
  }

  function makeRect(x, y, w, h, r, g, b, a = 1, rad = 0) {
    const o = makeInst(x, y, w, h, 0);
    o[4] = rad;
    o[8] = r; o[9] = g; o[10] = b; o[11] = a;
    if (rad !== 0) { o[36] = rad; o[37] = rad; o[38] = rad; o[39] = rad; }
    return o;
  }

  function makeLayerImg(x, y, w, h, layerId, u0 = 0, v0 = 0, uw = 1, vh = 1) {
    const o = makeInst(x, y, w, h, 4);
    o[8] = 1; o[9] = 1; o[10] = 1; o[11] = 1;
    o[12] = u0; o[13] = v0; o[14] = uw; o[15] = vh;
    o[20] = LAYER_TEX + layerId;
    return o;
  }

  function makeLiquid(x, y, w, h, rad, opts = {}) {
    const o = makeInst(x, y, w, h, 6);
    o[4] = rad;
    o[6] = opts.sat ?? 1.0;
    o[7] = opts.blur ?? 2.0;
    o[8] = opts.r ?? 1.0; o[9] = opts.g ?? 1.0; o[10] = opts.b ?? 1.0; o[11] = opts.a ?? 0.12;
    o[12] = opts.rim ?? 0.6; o[13] = opts.bevel ?? 8.0; o[14] = opts.adapt ?? 0.0; o[15] = opts.op ?? 1.0;
    o[20] = opts.tid ?? -1;
    o[21] = opts.refract ?? 10.0;
    o[22] = opts.chroma ?? 0.04;
    o[23] = opts.merge ?? 0.0;
    o[36] = rad; o[37] = rad; o[38] = rad; o[39] = rad;
    return o;
  }

  function makeFrosted(x, y, w, h, rad, opts = {}) {
    const o = makeInst(x, y, w, h, 5);
    o[4] = rad;
    o[6] = opts.sat ?? 1.2;
    o[7] = opts.blur ?? 8.0;
    o[8] = opts.r ?? 1.0; o[9] = opts.g ?? 1.0; o[10] = opts.b ?? 1.0; o[11] = opts.a ?? 0.25;
    o[12] = opts.edge ?? 0.0; o[13] = opts.lit ?? 0.0; o[14] = opts.back ?? 0.0; o[15] = opts.op ?? 1.0;
    o[20] = opts.tid ?? -1;
    o[21] = opts.padY ?? 0; o[22] = opts.padZ ?? 0; o[23] = opts.padW ?? 0;
    o[36] = rad; o[37] = rad; o[38] = rad; o[39] = rad;
    return o;
  }

  function pack(...items) {
    const out = new Float64Array(items.length * INST);
    for (let i = 0; i < items.length; i++) out.set(items[i], i * INST);
    return { buf: out, n: items.length };
  }

  function diffPixels(a, b) {
    if (!a || !b || !a.px || !b.px || a.w !== b.w || a.h !== b.h || a.px.length !== b.px.length) {
      return { diffPixels: -1, maxDiff: 255, maxRgbDiff: 255, maxADiff: 255, totalPixels: a ? a.w * a.h : 0 };
    }
    let diff = 0, maxD = 0, maxRgb = 0, maxA = 0;
    const total = a.w * a.h;
    for (let i = 0; i < a.px.length; i += 4) {
      const dr = Math.abs(a.px[i] - b.px[i]);
      const dg = Math.abs(a.px[i + 1] - b.px[i + 1]);
      const db = Math.abs(a.px[i + 2] - b.px[i + 2]);
      const da = Math.abs(a.px[i + 3] - b.px[i + 3]);
      const rgb = Math.max(dr, dg, db);
      const m = Math.max(rgb, da);
      if (m > 0) diff++;
      if (m > maxD) maxD = m;
      if (rgb > maxRgb) maxRgb = rgb;
      if (da > maxA) maxA = da;
    }
    return { diffPixels: diff, maxDiff: maxD, maxRgbDiff: maxRgb, maxADiff: maxA, totalPixels: total };
  }

  function pxAt(px, w, x, y) {
    const i = (y * w + x) * 4;
    return [px[i], px[i + 1], px[i + 2], px[i + 3]];
  }

  function nearRgba(a, b, tol = 3) {
    return Math.abs(a[0] - b[0]) <= tol && Math.abs(a[1] - b[1]) <= tol &&
           Math.abs(a[2] - b[2]) <= tol && Math.abs(a[3] - b[3]) <= tol;
  }

  // Present on WebGPU, waiting for any lazy optical pipeline compile if deferred.
  async function presentGpu(H, buf, n, r, g, b) {
    for (let attempt = 0; attempt < 40; attempt++) {
      H.renderDirty(0, 0, -1, -1);
      const st = H.present(buf, n, r, g, b);
      if (st !== 'deferred') break;
      await new Promise((res) => setTimeout(res, 15));
    }
    return await H.renderPixelsAsync();
  }

  function presentGl(H, buf, n, r, g, b) {
    H.renderDirty(0, 0, -1, -1);
    H.present(buf, n, r, g, b);
    return H.renderPixels();
  }

  // Strictly event-driven async layer readback via H.setOutside (OUTSIDE_LAYER_READ = 26).
  // Never polls H.layerReadTake; fails if event 26 does not fire.
  function attachOutsideTracker(H, w) {
    const waiters = new Map();
    const events = [];
    H.setOutside((kind, id, state) => {
      events.push({ kind, id, state });
      if (kind === 26) {
        const fn = waiters.get(id);
        if (fn) {
          waiters.delete(id);
          fn(state);
        }
      }
    });
    w.__outsideEvents = events;
    w.__waitLayerRead = (reqId, timeoutMs = 2000) => new Promise((resolve) => {
      const hit = events.find((e) => e.kind === 26 && e.id === reqId);
      if (hit) { resolve(hit.state); return; }
      const t = setTimeout(() => { waiters.delete(reqId); resolve(-999); }, timeoutMs);
      waiters.set(reqId, (st) => { clearTimeout(t); resolve(st); });
    });
  }

  async function readLayerAsync(H, w, layerId, wPx, hPx) {
    const reqId = H.layerReadStart(layerId);
    if (reqId <= 0) return { reqId, eventState: -1, n: 0, px: null, w: wPx, h: hPx };
    const eventState = await w.__waitLayerRead(reqId, 2000);
    if (eventState !== wPx * hPx * 4) return { reqId, eventState, n: 0, px: null, w: wPx, h: hPx };
    const out = new Uint8Array(wPx * hPx * 4);
    const n = H.layerReadTake(reqId, out);
    return { reqId, eventState, n, px: out, w: wPx, h: hPx };
  }

  function makeBackdropStripes(W, Hh, c1, c2) {
    const items = [];
    for (let x = 0; x < W; x += 16) {
      const c = ((x / 16) | 0) % 2 === 0 ? c1 : c2;
      items.push(makeRect(x, 0, 16, Hh, c[0], c[1], c[2], 1));
    }
    return items;
  }

  try {
    const fGpu = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgpu');
    const fGl = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgl2');
    const wGpu = fGpu.contentWindow, wGl = fGl.contentWindow;
    const Hgpu = wGpu.__mbhost, Hgl = wGl.__mbhost;
    attachOutsideTracker(Hgpu, wGpu);
    attachOutsideTracker(Hgl, wGl);

    const W = 128, Hh = 128, SC = 2;
    await Hgpu.renderInitAsync(W, Hh, SC);
    Hgl.renderInit(W, Hh, SC);
    report.wgpuBackend = Hgpu.backendKind();
    report.wgpuInfo = Hgpu.backendInfo().renderer;
    report.wglBackend = Hgl.backendKind();
    report.wglInfo = Hgl.backendInfo().renderer;
    if (Hgpu.backendKind() !== 'webgpu') {
      throw new Error('Expected webgpu backend, got ' + JSON.stringify(Hgpu.backendInfo()));
    }

    async function runParityCase(bucket, name, buildFn, bg = [0, 0, 0], maxTol = 1) {
      const beforeKind = Hgpu.backendKind();
      wGpu.__stepClock(16.6667);
      wGl.__stepClock(16.6667);
      const scene = buildFn(Hgpu, Hgl);
      const pxGpu = await presentGpu(Hgpu, scene.gpu.buf, scene.gpu.n, bg[0], bg[1], bg[2]);
      const pxGl = presentGl(Hgl, scene.gl.buf, scene.gl.n, bg[0], bg[1], bg[2]);
      const afterKind = Hgpu.backendKind();
      const d = diffPixels(pxGpu, pxGl);
      const extraOk = scene.check ? scene.check(pxGpu, pxGl) : true;
      const pass = beforeKind === 'webgpu' && afterKind === 'webgpu' && d.diffPixels >= 0 && d.maxDiff <= maxTol && extraOk;
      bucket.push({ name, pass, diffPixels: d.diffPixels, totalPixels: d.totalPixels, maxDiff: d.maxDiff, backend: afterKind });
      if (!pass) {
        report.ok = false;
        report.errors.push(name + ' failed: maxDiff=' + d.maxDiff + ' diffPixels=' + d.diffPixels + '/' + d.totalPixels + ' backend=' + afterKind + ' extraOk=' + extraOk);
      }
    }

    // ==================== V1..V22 OPTICAL & SHADER VECTORS ====================
    // V1: dark regular on #000000
    await runParityCase(report.vectors, 'V1_dark_regular_on_black', () => {
      const s = pack(
        makeRect(0, 0, W, Hh, 0, 0, 0, 1),
        makeLiquid(16, 16, 96, 96, 20, { r: 0.08, g: 0.08, b: 0.09, a: 0.35, blur: 6, refract: 12, chroma: 0.04 })
      );
      return { gpu: s, gl: s };
    });

    // V2: dark regular on #1B1C1F
    await runParityCase(report.vectors, 'V2_dark_regular_on_1B1C1F', () => {
      const s = pack(
        makeRect(0, 0, W, Hh, 0x1b / 255, 0x1c / 255, 0x1f / 255, 1),
        makeLiquid(16, 16, 96, 96, 20, { r: 0.08, g: 0.08, b: 0.09, a: 0.35, blur: 6, refract: 12, chroma: 0.04 })
      );
      return { gpu: s, gl: s };
    });

    // V3: dark adaptive regular on #FFFFFF
    await runParityCase(report.vectors, 'V3_dark_adaptive_regular_on_white', () => {
      const s = pack(
        makeRect(0, 0, W, Hh, 1, 1, 1, 1),
        makeLiquid(16, 16, 96, 96, 20, { r: 0.08, g: 0.08, b: 0.09, a: 0.38, blur: 6, refract: 12, adapt: -1.0 })
      );
      return { gpu: s, gl: s };
    });

    // V4: light regular on #0088FF
    await runParityCase(report.vectors, 'V4_light_regular_on_blue', () => {
      const s = pack(
        makeRect(0, 0, W, Hh, 0, 0x88 / 255, 1, 1),
        makeLiquid(16, 16, 96, 96, 20, { r: 1, g: 1, b: 1, a: 0.35, blur: 6, refract: 12, chroma: 0.04 })
      );
      return { gpu: s, gl: s };
    });

    // V5: pure clear on (0,255,64)
    await runParityCase(report.vectors, 'V5_pure_clear_on_green', () => {
      const s = pack(
        makeRect(0, 0, W, Hh, 0, 1, 64 / 255, 1),
        makeLiquid(16, 16, 96, 96, 20, { r: 1, g: 1, b: 1, a: 0.02, blur: 0, refract: 14, chroma: 0.05 })
      );
      return { gpu: s, gl: s };
    });

    // V6: high-density light 0xD9 on (0,0.4,1)
    await runParityCase(report.vectors, 'V6_high_density_light_0xD9', () => {
      const s = pack(
        makeRect(0, 0, W, Hh, 0, 0.4, 1, 1),
        makeLiquid(16, 16, 96, 96, 20, { r: 1, g: 1, b: 1, a: 0xd9 / 255, blur: 6, refract: 10 })
      );
      return { gpu: s, gl: s };
    });

    // V7: opaque light 0xFF on (0,0.4,1)
    await runParityCase(report.vectors, 'V7_opaque_light_0xFF', () => {
      const s = pack(
        makeRect(0, 0, W, Hh, 0, 0.4, 1, 1),
        makeLiquid(16, 16, 96, 96, 20, { r: 1, g: 1, b: 1, a: 1.0, blur: 6, refract: 10 })
      );
      return { gpu: s, gl: s };
    });

    // V8: Slider 2D ROI (role 1 droplet over striped backdrop)
    await runParityCase(report.vectors, 'V8_slider_droplet_role1', () => {
      const bg = makeBackdropStripes(W, Hh, [0.1, 0.2, 0.85], [0.95, 0.85, 0.2]);
      const drop = makeLiquid(24, 42, 80, 44, 22, { r: 1, g: 1, b: 1, a: 0.05, blur: -16.0, rim: 0.9, bevel: 10, refract: 16, chroma: 0.06, merge: -1 });
      const s = pack(...bg, drop);
      return { gpu: s, gl: s };
    });

    // V9: Switch ON/OFF droplet (role 2) + segmented (role 3)
    await runParityCase(report.vectors, 'V9_switch_and_segmented_droplet', () => {
      const bg = makeBackdropStripes(W, Hh, [0.15, 0.8, 0.35], [0.12, 0.14, 0.18]);
      const sw = makeLiquid(16, 16, 64, 36, 18, { r: 1, g: 1, b: 1, a: 0.04, blur: -32.0, rim: 1.0, bevel: 10, refract: 14, chroma: 0.05, merge: -1, tid: -1 });
      const seg = makeLiquid(20, 68, 88, 42, 21, { r: 1, g: 1, b: 1, a: 0.06, blur: -48.0, rim: 0.8, bevel: 10, refract: 14, chroma: 0.06, merge: -1, tid: -2 });
      const s = pack(...bg, sw, seg);
      return { gpu: s, gl: s };
    });

    // V9-Tab-Zoom-Edge-Visible (role 4 with lensZoom = 1.16)
    await runParityCase(report.vectors, 'V9_tab_zoom_edge_visible', () => {
      const bg = makeBackdropStripes(W, Hh, [0.9, 0.15, 0.2], [0.1, 0.1, 0.12]);
      const tab = makeLiquid(16, 32, 96, 64, 32, { r: 1, g: 1, b: 1, a: 0.03, blur: -(64.0 + 0.16), rim: 1.0, bevel: 12, refract: 14, chroma: 0.04, merge: -1 });
      const s = pack(...bg, tab);
      return { gpu: s, gl: s };
    });

    // V9-Tab-Wide-Dispersion (role 4 chroma=0.16)
    await runParityCase(report.vectors, 'V9_tab_wide_dispersion', () => {
      const bg = makeBackdropStripes(W, Hh, [0.95, 0.95, 0.95], [0.05, 0.05, 0.08]);
      const tab = makeLiquid(14, 28, 100, 72, 36, { r: 1, g: 1, b: 1, a: 0.03, blur: -64.0, rim: 1.0, bevel: 14, refract: 16, chroma: 0.16, merge: -1 });
      const s = pack(...bg, tab);
      return { gpu: s, gl: s };
    });

    // V10: Regular glass Light AA & Dark ROI (@2x, R=24)
    await runParityCase(report.vectors, 'V10_regular_glass_light_dark_R24', () => {
      const s = pack(
        makeRect(0, 0, 64, Hh, 0.94, 0.95, 0.97, 1),
        makeRect(64, 0, 64, Hh, 0.08, 0.09, 0.11, 1),
        makeLiquid(8, 24, 48, 80, 24, { r: 1, g: 1, b: 1, a: 0.35, blur: 8, refract: 12, tid: -1 }),
        makeLiquid(72, 24, 48, 80, 24, { r: 0.08, g: 0.08, b: 0.1, a: 0.40, blur: 8, refract: 12, tid: -2 })
      );
      return { gpu: s, gl: s };
    });

    // V11: 3D slim bevel wall, curved-cap AA & frost continuity
    await runParityCase(report.vectors, 'V11_slim_bevel_and_frost_continuity', () => {
      const bg = makeBackdropStripes(W, Hh, [0.2, 0.5, 0.9], [0.95, 0.4, 0.2]);
      const slim = makeLiquid(12, 16, 104, 40, 20, { r: 1, g: 1, b: 1, a: 0.08, blur: 0.05, rim: 0.9, bevel: 8, refract: 12, chroma: 0.06, tid: -1 });
      const frost = makeLiquid(12, 70, 104, 40, 20, { r: 1, g: 1, b: 1, a: 0.28, blur: 4.0, rim: 0.9, bevel: 8, refract: 12, chroma: 0.04, tid: -2 });
      const s = pack(...bg, slim, frost);
      return { gpu: s, gl: s };
    });

    // V12: Unified overlay (0xFDFCFD80 & 0xFF)
    await runParityCase(report.vectors, 'V12_unified_overlay', () => {
      const s = pack(
        makeRect(0, 0, W, Hh, 0.85, 0.9, 0.96, 1),
        makeLiquid(12, 12, 48, 104, 16, { r: 0xfd / 255, g: 0xfc / 255, b: 0xfd / 255, a: 0x80 / 255, blur: 6, refract: 10, tid: -1 }),
        makeLiquid(68, 12, 48, 104, 16, { r: 0xfd / 255, g: 0xfc / 255, b: 0xfd / 255, a: 1.0, blur: 6, refract: 10, tid: -2 })
      );
      return { gpu: s, gl: s };
    });

    // V13: Light adaptive glass opacity (half-dark + full-dark)
    await runParityCase(report.vectors, 'V13_light_adaptive_glass_opacity', () => {
      const s = pack(
        makeRect(0, 0, W, 64, 0.04, 0.05, 0.06, 1),
        makeRect(0, 64, W, 64, 0.95, 0.96, 0.98, 1),
        makeLiquid(16, 12, 96, 40, 16, { r: 1, g: 1, b: 1, a: 0.38, blur: 6, refract: 10, adapt: -1.0, tid: -1 }),
        makeLiquid(16, 72, 96, 40, 16, { r: 1, g: 1, b: 1, a: 0.38, blur: 6, refract: 10, adapt: -1.0, tid: -2 })
      );
      return { gpu: s, gl: s };
    });

    // V14: Adaptive glass over kind 9 native-view hole
    await runParityCase(report.vectors, 'V14_adaptive_glass_over_hole', () => {
      const hole = makeInst(20, 20, 88, 88, 9); hole[4] = 12; hole[11] = 1; hole[36] = hole[37] = hole[38] = hole[39] = 12;
      const glass = makeLiquid(28, 28, 72, 72, 16, { r: 1, g: 1, b: 1, a: 0.35, blur: 6, refract: 10, adapt: -1.0, sat: -1.0 });
      const s = pack(makeRect(0, 0, W, Hh, 0.2, 0.6, 0.9, 1), hole, glass);
      return { gpu: s, gl: s };
    });

    // V15: Same-polarity light on black & dark more_contrast (tint_a=0.52) on white
    await runParityCase(report.vectors, 'V15_same_polarity_and_more_contrast', () => {
      const s = pack(
        makeRect(0, 0, 64, Hh, 0, 0, 0, 1),
        makeRect(64, 0, 64, Hh, 1, 1, 1, 1),
        makeLiquid(8, 20, 48, 88, 16, { r: 1, g: 1, b: 1, a: 0.42, blur: 6, refract: 10, adapt: -1.0, tid: -1 }),
        makeLiquid(72, 20, 48, 88, 16, { r: 0.08, g: 0.08, b: 0.09, a: 0.52, blur: 6, refract: 10, adapt: -1.0, tid: -2 })
      );
      return { gpu: s, gl: s };
    });

    // V16: Progressive .soft scroll-edge glass (kind 5, a_pad.z = -1.0)
    await runParityCase(report.vectors, 'V16_progressive_soft_scroll_edge', () => {
      const bg = makeBackdropStripes(W, Hh, [0.9, 0.2, 0.15], [0.1, 0.4, 0.9]);
      const soft = makeFrosted(0, 0, W, 80, 0, { r: 0.95, g: 0.96, b: 0.98, a: 0.45, blur: 10, padZ: -1.0 });
      soft[52] = 0; soft[53] = 0; soft[54] = 80; soft[55] = 80; // fade bottom over 80pt
      const s = pack(...bg, soft);
      return { gpu: s, gl: s };
    });

    await runParityCase(report.vectors, 'V17_analytic_arc', () => {
      const arc = makeInst(32, 32, 64, 64, 10);
      arc[4] = 2; arc[6] = 2;
      arc[8] = arc[9] = arc[10] = arc[11] = 1;
      arc[12] = arc[14] = 1; arc[15] = 0;
      arc[36] = arc[37] = 32; arc[38] = 20;
      const s = pack(arc);
      const check = ({ px }) => px[4 * (128 * 256 + 168)] === 255 &&
        px[4 * (128 * 256 + 88)] === 0 && px[4 * (88 * 256 + 126)] === 255;
      return { gpu: s, gl: s, check: (gpu, gl) => check(gpu) && check(gl) };
    });

    // V17: VS_AD adaptive ink over dark & light glass (kind 10 + kind 0 adaptive tint)
    await runParityCase(report.vectors, 'V17_vs_ad_adaptive_ink', () => {
      const bg = pack(
        makeRect(0, 0, 64, Hh, 0.05, 0.06, 0.08, 1),
        makeRect(64, 0, 64, Hh, 0.95, 0.96, 0.98, 1)
      );
      const g1 = makeLiquid(8, 20, 48, 88, 16, { r: 0.1, g: 0.1, b: 0.12, a: 0.35, blur: 6, adapt: -1.0, tid: -1 });
      const line1 = makeInst(16, 40, 32, 4, 10);
      line1[8] = 0.1; line1[9] = 0.1; line1[10] = 0.1; line1[11] = 1;
      line1[12] = 48; line1[13] = 44; line1[14] = 3; line1[15] = 1;
      line1[21] = 32; line1[22] = 64; line1[23] = 24;
      const g2 = makeLiquid(72, 20, 48, 88, 16, { r: 0.98, g: 0.98, b: 0.99, a: 0.35, blur: 6, adapt: -1.0, tid: -2 });
      const line2 = makeInst(80, 40, 32, 4, 10);
      line2[8] = 0.9; line2[9] = 0.9; line2[10] = 0.9; line2[11] = 1;
      line2[12] = 112; line2[13] = 44; line2[14] = 3; line2[15] = 1;
      line2[21] = 96; line2[22] = 64; line2[23] = 24;
      const s = pack(
        makeRect(0, 0, 64, Hh, 0.05, 0.06, 0.08, 1),
        makeRect(64, 0, 64, Hh, 0.95, 0.96, 0.98, 1),
        g1, line1, g2, line2
      );
      return { gpu: s, gl: s };
    });

    // V18: Surface layers (kind 16 gradient + kind 2 sharp & soft inset shadow)
    await runParityCase(report.vectors, 'V18_surface_gradient_and_inset_shadow', () => {
      const grad = makeInst(8, 8, 112, 48, 16);
      grad[4] = 12; grad[36] = grad[37] = grad[38] = grad[39] = 12;
      grad[8] = 0.1; grad[9] = 0.3; grad[10] = 0.95; grad[11] = 1;
      grad[12] = 0.95; grad[13] = 0.2; grad[14] = 0.4; grad[15] = 1;
      grad[21] = 1; grad[22] = 0.5;
      const shSharp = makeInst(8, 66, 50, 50, 2);
      shSharp[4] = 10; shSharp[36] = shSharp[37] = shSharp[38] = shSharp[39] = 10;
      shSharp[7] = 0; shSharp[8] = 0; shSharp[9] = 0; shSharp[10] = 0; shSharp[11] = 0.45;
      shSharp[12] = -1; shSharp[13] = 2; shSharp[14] = 2; shSharp[15] = 3;
      const shSoft = makeInst(68, 66, 50, 50, 2);
      shSoft[4] = 10; shSoft[36] = shSoft[37] = shSoft[38] = shSoft[39] = 10;
      shSoft[7] = 5; shSoft[8] = 0; shSoft[9] = 0; shSoft[10] = 0; shSoft[11] = 0.45;
      shSoft[12] = -1; shSoft[13] = 0; shSoft[14] = 3; shSoft[15] = 2;
      const s = pack(makeRect(0, 0, W, Hh, 0.95, 0.95, 0.97, 1), grad, shSharp, shSoft);
      return { gpu: s, gl: s };
    });

    // V18b: kind 2 inset shadows alone (the ONE_KIND == 2 specialized pipeline), blur 0 and blur > 0: the blur 0 edge
    // is crisp (no NaN from a sigma 0 Gaussian) and both match WebGL2's short-circuit ?: branch
    await runParityCase(report.vectors, 'V18b_inset_shadow_zero_and_soft_blur_kind2_only', () => {
      const inset = (x, blur) => {
        const o = makeInst(x, 32, 50, 50, 2);
        o[4] = 10; o[36] = o[37] = o[38] = o[39] = 10;
        o[7] = blur; o[8] = 0; o[9] = 0; o[10] = 0; o[11] = 0.6;
        o[12] = -1; o[13] = 2; o[14] = 2; o[15] = 3;
        return o;
      };
      const s = pack(inset(8, 0), inset(68, 4));
      const check = (pxGpu, pxGl) => {
        const ok = (P) => {
          if (!P || !P.px || P.w !== W * SC) return false;
          const at = (x, y) => pxAt(P.px, P.w, x * SC, y * SC);
          const bg = at(2, 2);
          // sharp: logical x 10 lies in the box's left band left of the hole (8 + 2 + 3 = 13), x 33 in the hole
          const band0 = at(10, 57), mid0 = at(33, 57);
          // soft: the same band of the blurred one is still darker than its open middle
          const band4 = at(70, 57), mid4 = at(93, 57);
          return band0[0] < bg[0] - 80 && nearRgba(mid0, bg, 3) && band4[0] < bg[0] - 20 && nearRgba(mid4, bg, 3);
        };
        return ok(pxGpu) && ok(pxGl);
      };
      return { gpu: s, gl: s, check };
    }, [0.95, 0.95, 0.97]);

    // V19: Frame snapshot FBO layer + circular clip_out cutout
    await runParityCase(report.vectors, 'V19_frame_snapshot_and_circular_clip_out', (Hg, Hl) => {
      const lb = pack(makeRect(0, 0, 64, 32, 1, 0.15, 0.1, 1), makeRect(0, 32, 64, 32, 0.1, 0.25, 1, 1));
      Hg.layerRender(19, 128, 128, 2, lb.buf, lb.n);
      Hl.layerRender(19, 128, 128, 2, lb.buf, lb.n);
      const pic = makeLayerImg(16, 16, 96, 96, 19);
      pic[40] = 40; pic[41] = 40; pic[42] = 88; pic[43] = 88;
      pic[44] = -24; pic[45] = -24; pic[46] = -24; pic[47] = -24;
      pic[48] = -1; pic[49] = -1; pic[50] = -1; pic[51] = -1;
      const s = pack(makeRect(0, 0, W, Hh, 0.15, 0.15, 0.18, 1), pic);
      return { gpu: s, gl: s };
    });

    // V20: kind 17 3D perspective quad
    await runParityCase(report.vectors, 'V20_kind17_perspective_quad', (Hg, Hl) => {
      const p17 = makeInst(16, 16, 96, 96, 17);
      p17[4] = 12; p17[36] = p17[37] = p17[38] = p17[39] = 12;
      p17[8] = 1; p17[9] = 1; p17[10] = 1; p17[11] = 1;
      p17[12] = 0; p17[13] = 0; p17[14] = 1; p17[15] = 1;
      p17[20] = LAYER_TEX + 19;
      p17[32] = 18; p17[33] = 12; p17[34] = 110; p17[35] = 24;
      p17[52] = 114; p17[53] = 112; p17[54] = 14; p17[55] = 104;
      p17[56] = 1.0; p17[57] = 1.25; p17[58] = 1.3; p17[59] = 0.95;
      const s = pack(makeRect(0, 0, W, Hh, 0.1, 0.12, 0.15, 1), p17);
      return { gpu: s, gl: s };
    });

    // V21: Custom fragment shader + RGBA16F ping-pong (isolated WebGPU iframe -> one-way fallback wgpu-custom-shader)
    {
      const fIso = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgpu');
      const wIso = fIso.contentWindow, Hiso = wIso.__mbhost;
      await Hiso.renderInitAsync(W, Hh, 2);
      const wasWgpu = Hiso.backendKind() === 'webgpu';
      const shInit = 'vec4 invar_frag(vec2 uv) { return vec4(-0.5, 0.25, uv.x, uv.y); }';
      const shStep = 'vec4 invar_frag(vec2 uv) { vec4 p = invar_tex0(uv); float g = uv.y < 0.5 ? (p.g + invar_u(0).x) : p.a; return vec4(p.r + 1.0, g, p.b, 1.0); }';
      for (const H of [Hiso, Hgl]) {
        H.shaderCreate(210, shInit);
        H.shaderCreate(211, shStep);
        H.shaderRun(210, 210, 64, 64, new Float64Array(0), 0, new Int32Array(0), 0, 1); // F16
        H.shaderRun(211, 211, 64, 64, new Float64Array([0.5, 0, 0, 0]), 4, new Int32Array([LAYER_TEX + 210]), 1, 0);
      }
      const s = pack(makeLayerImg(0, 0, W, Hh, 211));
      presentGl(Hiso, s.buf, s.n, 0, 0, 0);
      presentGl(Hgl, s.buf, s.n, 0, 0, 0);
      const pxIso = Hiso.renderPixels();
      const pxGl = Hgl.renderPixels();
      const d = diffPixels(pxIso, pxGl);
      const fbReason = Hiso.backendInfo().fallbackReason;
      const nowBackend = Hiso.backendKind();
      if (wIso.__uncaptured.length) report.uncapturedErrors.push(...wIso.__uncaptured);
      const pass = wasWgpu && nowBackend === 'webgl2' && fbReason === 'wgpu-custom-shader' &&
        wIso.__uncaptured.length === 0 && d.maxDiff <= 1;
      Hiso.stop(); fIso.remove();
      report.vectors.push({ name: 'V21_custom_shader_f16_pingpong', pass, diffPixels: d.diffPixels, totalPixels: d.totalPixels, maxDiff: d.maxDiff, backend: 'webgl2(wgpu-custom-shader)' });
      if (!pass) { report.ok = false; report.errors.push('V21 failed: ' + JSON.stringify({ wasWgpu, nowBackend, fbReason, d })); }
    }

    // V22: 2-pass border_over Porter-Duff inverse compensation parity
    await runParityCase(report.vectors, 'V22_border_over_inverse_comp', () => {
      const fill = makeRect(20, 20, 88, 88, 0.2, 0.55, 0.9, 0.7, 16);
      fill[6] = 3.0; fill[15] = -0.6; // border_over inverse compensation
      const ring = makeRect(20, 20, 88, 88, 0, 0, 0, 0, 16);
      ring[6] = 3.0; ring[12] = 0.95; ring[13] = 0.95; ring[14] = 1.0; ring[15] = 0.6;
      const s = pack(makeRect(0, 0, W, Hh, 0.12, 0.14, 0.18, 1), fill, ring);
      return { gpu: s, gl: s };
    });

    // V23: Multi-kind interleaved batching (ONE_KIND = -1, SHORT_CLIP = true):
    // kind 2 shadow -> kind 0 bordered rounded card -> kind 11 atlas icon -> kind 1 glyph ->
    // kind 16 linear gradient pill -> semi-transparent overlapping kind 0 -> kind 1 glyph
    await runParityCase(report.vectors, 'V23_multikind_interleaved_batching', (Hg, Hl) => {
      const solid16 = new Uint8Array(16 * 16 * 4);
      for (let pi = 0; pi < 16 * 16; pi++) {
        solid16[pi * 4 + 0] = 255; solid16[pi * 4 + 1] = 255; solid16[pi * 4 + 2] = 255;
        solid16[pi * 4 + 3] = ((pi % 16) + ((pi / 16) | 0)) % 2 === 0 ? 235 : 140;
      }
      Hg.atlasPut(0, 0, 16, 16, solid16);
      Hl.atlasPut(0, 0, 16, 16, solid16);

      const bg = makeRect(0, 0, W, Hh, 0.10, 0.11, 0.14, 1);
      const sh = makeInst(14, 18, 100, 92, 2);
      sh[4] = 14; sh[7] = 5; sh[8] = 0; sh[9] = 0; sh[10] = 0; sh[11] = 0.35;
      sh[36] = sh[37] = sh[38] = sh[39] = 14;
      const card = makeRect(14, 14, 100, 92, 0.18, 0.20, 0.25, 1, 14);
      card[6] = 1.5; card[12] = 0.45; card[13] = 0.50; card[14] = 0.62; card[15] = 0.9;
      const ico = makeInst(24, 24, 16, 16, 11);
      ico[8] = 0.30; ico[9] = 0.78; ico[10] = 0.96; ico[11] = 1.0;
      ico[12] = 0; ico[13] = 0; ico[14] = 16; ico[15] = 16;
      const gl1 = makeInst(46, 25, 16, 14, 1);
      gl1[8] = 0.95; gl1[9] = 0.96; gl1[10] = 0.98; gl1[11] = 1.0;
      gl1[12] = 0; gl1[13] = 0; gl1[14] = 16; gl1[15] = 16;
      const pill = makeInst(24, 52, 80, 22, 16);
      pill[4] = 11; pill[8] = 0.22; pill[9] = 0.48; pill[10] = 0.95; pill[11] = 0.92;
      pill[12] = 0.68; pill[13] = 0.24; pill[14] = 0.85; pill[15] = 0.92;
      pill[21] = 1; pill[22] = 0;
      pill[36] = pill[37] = pill[38] = pill[39] = 11;
      const overlay = makeRect(54, 44, 52, 48, 0.96, 0.42, 0.22, 0.45, 10);
      const gl2 = makeInst(64, 60, 16, 14, 1);
      gl2[8] = 1.0; gl2[9] = 0.98; gl2[10] = 0.85; gl2[11] = 0.9;
      gl2[12] = 0; gl2[13] = 0; gl2[14] = 16; gl2[15] = 16;
      const s = pack(bg, sh, card, ico, gl1, pill, overlay, gl2);
      return { gpu: s, gl: s };
    });

    // V24: Multi-kind interleaved batching with rounded clip & scissor (ONE_KIND = -1, SHORT_CLIP = false)
    await runParityCase(report.vectors, 'V24_multikind_rounded_clip_and_alpha', () => {
      const bg = makeRect(0, 0, W, Hh, 0.08, 0.09, 0.12, 1);
      const clipBox = (inst) => {
        inst[16] = 18; inst[17] = 18; inst[18] = 110; inst[19] = 110;
        inst[24] = 22; inst[25] = 22; inst[26] = 22; inst[27] = 22;
        inst[60] = 18; inst[61] = 18; inst[62] = 110; inst[63] = 110;
        return inst;
      };
      const sh = clipBox(makeInst(8, 12, 112, 104, 2));
      sh[4] = 16; sh[7] = 6; sh[8] = 0; sh[9] = 0; sh[10] = 0; sh[11] = 0.4;
      sh[36] = sh[37] = sh[38] = sh[39] = 16;
      const grad = clipBox(makeInst(10, 10, 108, 108, 16));
      grad[4] = 8; grad[8] = 0.16; grad[9] = 0.52; grad[10] = 0.88; grad[11] = 0.95;
      grad[12] = 0.82; grad[13] = 0.25; grad[14] = 0.56; grad[15] = 0.95;
      grad[21] = 1; grad[22] = 1;
      grad[36] = grad[37] = grad[38] = grad[39] = 8;
      const badge = clipBox(makeRect(28, 34, 72, 60, 0.12, 0.14, 0.18, 0.65, 12));
      badge[6] = 2; badge[12] = 0.95; badge[13] = 0.85; badge[14] = 0.4; badge[15] = 0.85;
      const ico = clipBox(makeInst(42, 48, 16, 16, 11));
      ico[8] = 0.98; ico[9] = 0.98; ico[10] = 1.0; ico[11] = 0.95;
      ico[12] = 0; ico[13] = 0; ico[14] = 16; ico[15] = 16;
      const gl = clipBox(makeInst(64, 50, 16, 14, 1));
      gl[8] = 0.40; gl[9] = 0.95; gl[10] = 0.72; gl[11] = 0.95;
      gl[12] = 0; gl[13] = 0; gl[14] = 16; gl[15] = 16;
      const s = pack(bg, sh, grad, badge, ico, gl);
      return { gpu: s, gl: s };
    });

    // V25: PR9 P1-1 — kind=9 hole edge + through liquid glass (must stay on rgb10a2unorm RenderPass, maxDiff <= 1)
    await runParityCase(report.vectors, 'V25_kind9_hole_edge_liquid_through', () => {
      const hole = makeInst(30, 30, 68, 68, 9); hole[4] = 8; hole[11] = 1; hole[36] = hole[37] = hole[38] = hole[39] = 8;
      const glass = makeLiquid(16, 16, 96, 96, 10, { blur: 2, a: 0.35, sat: -1, adapt: -1 });
      const s = pack(makeRect(0, 0, W, Hh, 0.2, 0.6, 0.9, 1), hole, glass);
      return { gpu: s, gl: s };
    });

    // V26: PR9 P1-2 — dual-scale wide blur over high-contrast horizontal stripes (cs_blur_hv_wide bilinear mix before pow, maxDiff <= 1)
    await runParityCase(report.vectors, 'V26_dual_scale_wide_high_contrast_stripes', () => {
      const items = [makeRect(0, 0, W, Hh, 1.0, 1.0, 1.0, 1)];
      for (let y = 0; y < Hh; y += 36) {
        items.push(makeRect(0, y, W, 12, 0.0, 0.0, 0.0, 1));
      }
      items.push(makeLiquid(4, 4, 120, 120, 10, { blur: 3, a: 0.12, chroma: 0 }));
      const s = pack(...items);
      return { gpu: s, gl: s };
    });

    // ==================== 17 HOST E2E CHECKS (H1..H17) ====================
    // H1: layerRender + async layerReadStart/Take + WebGL2 layerReadRgba 0-diff
    {
      const lb = pack(makeRect(0, 0, 64, 32, 1, 0, 0, 1), makeRect(0, 32, 64, 32, 0, 0, 1, 1));
      const rcGpu = Hgpu.layerRender(1, 64, 64, 1.0, lb.buf, lb.n);
      const rcGl = Hgl.layerRender(1, 64, 64, 1.0, lb.buf, lb.n);
      const resGpu = await readLayerAsync(Hgpu, wGpu, 1, 64, 64);
      const glPx = new Uint8Array(64 * 64 * 4);
      const nGl = Hgl.layerReadRgba(1, glPx);
      const d = diffPixels(resGpu, { w: 64, h: 64, px: glPx });
      const top = resGpu.px ? pxAt(resGpu.px, 64, 32, 8) : null;
      const bot = resGpu.px ? pxAt(resGpu.px, 64, 32, 56) : null;
      const pass = rcGpu === 1 && rcGl === 1 && resGpu.eventState === 64 * 64 * 4 && resGpu.n === 64 * 64 * 4 && nGl === 64 * 64 * 4 &&
        d.diffPixels === 0 && d.maxDiff === 0 && top && bot && nearRgba(top, [255, 0, 0, 255]) && nearRgba(bot, [0, 0, 255, 255]) &&
        Hgpu.backendKind() === 'webgpu';
      report.hostE2E.push({ name: 'H1_layerRender_and_async_readRgba', pass, diffPixels: d.diffPixels, totalPixels: d.totalPixels, maxDiff: d.maxDiff, backend: Hgpu.backendKind() });
      if (!pass) { report.ok = false; report.errors.push('H1 failed: ' + JSON.stringify({ rcGpu, rcGl, nGpu: resGpu.n, nGl, d, top, bot })); }
    }

    // H2: viewPlace corners inside hole
    {
      const vid = Hgpu.viewOpen(1, '');
      const els = wGpu.document.querySelectorAll('video');
      const el = els.length ? els[els.length - 1] : null;
      let ok = vid > 0 && !!el;
      if (ok) {
        Hgpu.viewPlace(vid, 10, 10, 200, 150, 10, 10, 210, 160, 1, 24, 40, -24, 6);
        const radii = el.style.borderRadius.split(' ').map((t) => parseFloat(t));
        ok = radii.length === 4 && radii.every((r) => r > 0);
        Hgpu.viewClose(vid);
      }
      const pass = ok && Hgpu.backendKind() === 'webgpu';
      report.hostE2E.push({ name: 'H2_viewPlace_corners_inside_hole', pass, diffPixels: 0, totalPixels: 0, maxDiff: 0, backend: Hgpu.backendKind() });
      if (!pass) { report.ok = false; report.errors.push('H2 failed'); }
    }

    // H3: layerRender_flipLayerUVs_full
    {
      const lb = pack(makeLayerImg(0, 0, 64, 64, 1, 0, 0, 1, 1));
      const rcGpu = Hgpu.layerRender(2, 64, 64, 1.0, lb.buf, lb.n);
      const rcGl = Hgl.layerRender(2, 64, 64, 1.0, lb.buf, lb.n);
      const resGpu = await readLayerAsync(Hgpu, wGpu, 2, 64, 64);
      const glPx = new Uint8Array(64 * 64 * 4);
      Hgl.layerReadRgba(2, glPx);
      const d = diffPixels(resGpu, { w: 64, h: 64, px: glPx });
      const pass = rcGpu === 1 && rcGl === 1 && d.maxDiff <= 1 && Hgpu.backendKind() === 'webgpu';
      report.hostE2E.push({ name: 'H3_layerRender_flipLayerUVs_full', pass, diffPixels: d.diffPixels, totalPixels: d.totalPixels, maxDiff: d.maxDiff, backend: Hgpu.backendKind() });
      if (!pass) { report.ok = false; report.errors.push('H3 failed: ' + JSON.stringify(d)); }
    }

    // H4: layerRender_flipLayerUVs_subrect
    {
      const lb = pack(makeLayerImg(0, 0, 64, 64, 1, 0, 0, 1, 0.5));
      const rcGpu = Hgpu.layerRender(3, 64, 64, 1.0, lb.buf, lb.n);
      const rcGl = Hgl.layerRender(3, 64, 64, 1.0, lb.buf, lb.n);
      const resGpu = await readLayerAsync(Hgpu, wGpu, 3, 64, 64);
      const glPx = new Uint8Array(64 * 64 * 4);
      Hgl.layerReadRgba(3, glPx);
      const d = diffPixels(resGpu, { w: 64, h: 64, px: glPx });
      const pass = rcGpu === 1 && rcGl === 1 && d.maxDiff <= 1 && Hgpu.backendKind() === 'webgpu';
      report.hostE2E.push({ name: 'H4_layerRender_flipLayerUVs_subrect', pass, diffPixels: d.diffPixels, totalPixels: d.totalPixels, maxDiff: d.maxDiff, backend: Hgpu.backendKind() });
      if (!pass) { report.ok = false; report.errors.push('H4 failed: ' + JSON.stringify(d)); }
    }

    // H5: layerRender_liquid_glass_donor
    {
      const lb = pack(makeLayerImg(0, 0, 64, 64, 1), makeLiquid(8, 8, 48, 48, 12));
      const rcGpu = Hgpu.layerRender(4, 64, 64, 1.0, lb.buf, lb.n);
      const rcGl = Hgl.layerRender(4, 64, 64, 1.0, lb.buf, lb.n);
      const resGpu = await readLayerAsync(Hgpu, wGpu, 4, 64, 64);
      const glPx = new Uint8Array(64 * 64 * 4);
      Hgl.layerReadRgba(4, glPx);
      const d = diffPixels(resGpu, { w: 64, h: 64, px: glPx });
      // RGB maxDiff<=2 (WebGPU rgba8unorm 8-bit RGB vs WebGL2 RGB10_A2 10-bit RGB quantization), alpha maxDiff<=1
      const pass = rcGpu === 1 && rcGl === 1 && d.maxRgbDiff <= 2 && d.maxADiff <= 1 && Hgpu.backendKind() === 'webgpu';
      report.hostE2E.push({ name: 'H5_layerRender_liquid_glass_donor', pass, diffPixels: d.diffPixels, totalPixels: d.totalPixels, maxDiff: d.maxDiff, backend: Hgpu.backendKind() });
      if (!pass) { report.ok = false; report.errors.push('H5 failed: ' + JSON.stringify(d)); }
    }

    // H6: shader_explicit_lod (isolated WebGPU iframe -> one-way fallback wgpu-custom-shader)
    {
      const fIso = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgpu');
      const wIso = fIso.contentWindow, Hiso = wIso.__mbhost;
      attachOutsideTracker(Hiso, wIso);
      await Hiso.renderInitAsync(W, Hh, 2);
      const wasWgpu = Hiso.backendKind() === 'webgpu';
      const sSrc = 'vec4 invar_frag(vec2 uv) { return vec4(step(0.5, uv.y), 0.0, 0.0, 1.0); }';
      const sProbe = 'vec4 invar_frag(vec2 uv) { vec2 p = vec2(0.25, 0.0); return vec4(invar_tex0_lod(p, 0.0).r, invar_tex1_lod(p, 2.0).r, invar_tex2_lod(p, 1.5).r, invar_tex3_lod(p, 2.0).a); }';
      const inputs = new Int32Array(4).fill(LAYER_TEX + 6);
      for (const H of [Hiso, Hgl]) {
        H.shaderCreate(102, sSrc);
        H.shaderCreate(103, sProbe);
        H.shaderRun(102, 6, 2, 4, [], 0, [], 0, 2);
        H.shaderRun(103, 7, 1, 1, [], 0, inputs, 4, 0);
      }
      const glPx = new Uint8Array(4);
      Hgl.layerReadRgba(7, glPx);
      const resIso = await readLayerAsync(Hiso, wIso, 7, 1, 1);
      const d = diffPixels(resIso, { w: 1, h: 1, px: glPx });
      const fbReason = Hiso.backendInfo().fallbackReason;
      const nowBackend = Hiso.backendKind();
      if (wIso.__uncaptured.length) report.uncapturedErrors.push(...wIso.__uncaptured);
      const pass = wasWgpu && nowBackend === 'webgl2' && fbReason === 'wgpu-custom-shader' &&
        resIso.px && d.maxDiff <= 1 && nearRgba(resIso.px, [0, 128, 64, 255]);
      Hiso.stop(); fIso.remove();
      report.hostE2E.push({ name: 'H6_shader_explicit_lod', pass: !!pass, diffPixels: d.diffPixels, totalPixels: d.totalPixels, maxDiff: d.maxDiff, backend: 'webgl2(wgpu-custom-shader)' });
      if (!pass) { report.ok = false; report.errors.push('H6 failed: ' + JSON.stringify({ wasWgpu, nowBackend, fbReason, iso: resIso.px ? [...resIso.px] : null, gl: [...glPx], d })); }
    }

    // H7: shader_level_zero (isolated WebGPU iframe -> one-way fallback wgpu-custom-shader)
    {
      const fIso = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgpu');
      const wIso = fIso.contentWindow, Hiso = wIso.__mbhost;
      attachOutsideTracker(Hiso, wIso);
      await Hiso.renderInitAsync(W, Hh, 2);
      const wasWgpu = Hiso.backendKind() === 'webgpu';
      const sSrc = 'vec4 invar_frag(vec2 uv) { return vec4(step(0.5, fract(uv.y * 4.0)), 0.0, 0.0, 1.0); }';
      const sProbe = 'vec4 invar_frag(vec2 uv) { vec2 p = uv * 2.0 - vec2(0.9375, 0.9375); return vec4(invar_tex0(p).r, invar_tex1(p).r, invar_tex2(p).r, 1.0 - invar_tex3(p).r); }';
      const inputs = new Int32Array(4).fill(LAYER_TEX + 6);
      for (const H of [Hiso, Hgl]) {
        H.shaderCreate(104, sSrc);
        H.shaderCreate(105, sProbe);
        H.shaderRun(104, 6, 8, 8, [], 0, [], 0, 2);
        H.shaderRun(105, 7, 1, 1, [], 0, inputs, 4, 0);
      }
      const glPx = new Uint8Array(4);
      Hgl.layerReadRgba(7, glPx);
      const resIso = await readLayerAsync(Hiso, wIso, 7, 1, 1);
      const d = diffPixels(resIso, { w: 1, h: 1, px: glPx });
      const fbReason = Hiso.backendInfo().fallbackReason;
      const nowBackend = Hiso.backendKind();
      if (wIso.__uncaptured.length) report.uncapturedErrors.push(...wIso.__uncaptured);
      const pass = wasWgpu && nowBackend === 'webgl2' && fbReason === 'wgpu-custom-shader' &&
        resIso.px && d.maxDiff <= 1 && nearRgba(resIso.px, [0, 0, 0, 255]);
      Hiso.stop(); fIso.remove();
      report.hostE2E.push({ name: 'H7_shader_level_zero', pass: !!pass, diffPixels: d.diffPixels, totalPixels: d.totalPixels, maxDiff: d.maxDiff, backend: 'webgl2(wgpu-custom-shader)' });
      if (!pass) { report.ok = false; report.errors.push('H7 failed: ' + JSON.stringify({ wasWgpu, nowBackend, fbReason, iso: resIso.px ? [...resIso.px] : null, gl: [...glPx], d })); }
    }

    // H8: shader_run_present_and_destroy (isolated WebGPU iframe -> one-way fallback wgpu-custom-shader + shaderDestroy/layerDestroy)
    {
      const fIso = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgpu');
      const wIso = fIso.contentWindow, Hiso = wIso.__mbhost;
      await Hiso.renderInitAsync(W, Hh, 2);
      const wasWgpu = Hiso.backendKind() === 'webgpu';
      const shSrc = 'vec4 invar_frag(vec2 uv) { vec4 c = invar_tex0(uv); return vec4(c.b, invar_u(0).g, c.r, 1.0); }';
      const badIso = Hiso.shaderCreate(999, '#version 300 es\\nprecision highp float;\\nvoid main() {}');
      const fbReason = Hiso.backendInfo().fallbackReason;
      const nowBackend = Hiso.backendKind();
      const srcLayer = pack(makeRect(0, 0, 64, 32, 1, 0, 0, 1), makeRect(0, 32, 64, 32, 0, 0, 1, 1));
      for (const H of [Hiso, Hgl]) {
        H.layerRender(1, 64, 64, 1, srcLayer.buf, srcLayer.n);
        H.shaderCreate(101, shSrc);
        H.shaderRun(101, 5, 64, 64, new Float64Array([0, 0.5, 0, 1]), 4, new Int32Array([LAYER_TEX + 1]), 1, 0);
      }
      const s = pack(makeLayerImg(0, 0, W, Hh, 5));
      presentGl(Hiso, s.buf, s.n, 0, 0, 0);
      presentGl(Hgl, s.buf, s.n, 0, 0, 0);
      const pxIso = Hiso.renderPixels();
      const pxGl = Hgl.renderPixels();
      const d = diffPixels(pxIso, pxGl);
      Hiso.shaderDestroy(101); Hgl.shaderDestroy(101);
      const runAfterDestroyIso = Hiso.shaderRun(101, 5, 64, 64, new Float64Array([0, 0.5, 0, 1]), 4, new Int32Array([LAYER_TEX + 1]), 1, 0);
      const runAfterDestroyGl = Hgl.shaderRun(101, 5, 64, 64, new Float64Array([0, 0.5, 0, 1]), 4, new Int32Array([LAYER_TEX + 1]), 1, 0);
      Hiso.layerDestroy(5); Hgl.layerDestroy(5);
      const readAfterDestroyIso = Hiso.layerReadStart(5);
      const readAfterDestroyGl = Hgl.layerReadStart(5);
      if (wIso.__uncaptured.length) report.uncapturedErrors.push(...wIso.__uncaptured);
      const pass = wasWgpu && nowBackend === 'webgl2' && fbReason === 'wgpu-custom-shader' &&
        badIso === 0 && d.maxDiff <= 1 && runAfterDestroyIso === 0 && runAfterDestroyGl === 0 &&
        readAfterDestroyIso === 0 && readAfterDestroyGl === 0;
      Hiso.stop(); fIso.remove();
      report.hostE2E.push({ name: 'H8_shader_run_present_and_destroy', pass, diffPixels: d.diffPixels, totalPixels: d.totalPixels, maxDiff: d.maxDiff, backend: 'webgl2(wgpu-custom-shader)' });
      if (!pass) { report.ok = false; report.errors.push('H8 failed: ' + JSON.stringify({ wasWgpu, nowBackend, fbReason, badIso, d, runAfterDestroyIso, runAfterDestroyGl, readAfterDestroyIso, readAfterDestroyGl })); }
    }

    // H9: shared_frosted_picture
    await runParityCase(report.hostE2E, 'H9_shared_frosted_picture', (Hg, Hl) => {
      const red = pack(makeRect(0, 0, 8, 8, 1, 0, 0, 1));
      Hg.layerRender(31, 8, 8, 1, red.buf, red.n);
      Hl.layerRender(31, 8, 8, 1, red.buf, red.n);
      const p0 = makeFrosted(12, 12, 104, 104, 8, { r: 0.1, g: 0.1, b: 0.12, a: 0.1, sat: 1, blur: 2, tid: -31 });
      const mid = makeLayerImg(48, 48, 32, 32, 31);
      const p2 = makeFrosted(38, 38, 52, 52, 8, { r: 0.1, g: 0.1, b: 0.12, a: 0.1, sat: 1, blur: 2, tid: -31 });
      const s = pack(p0, mid, p2);
      return { gpu: s, gl: s };
    }, [0.9, 0.9, 0.9]);

    // H10: kind4_picture_takes_ring
    await runParityCase(report.hostE2E, 'H10_kind4_picture_takes_ring', (Hg, Hl) => {
      const dark = pack(makeRect(0, 0, 32, 32, 0.08, 0.1, 0.12, 1));
      Hg.layerRender(33, 32, 32, 1, dark.buf, dark.n);
      Hl.layerRender(33, 32, 32, 1, dark.buf, dark.n);
      const pic = makeLayerImg(16, 16, 96, 96, 33);
      pic[4] = 16; pic[36] = pic[37] = pic[38] = pic[39] = 16;
      pic[6] = 1.0; pic[8] = 0.85; pic[9] = 0.88; pic[10] = 0.92; pic[21] = 0.9;
      const s = pack(makeRect(0, 0, W, Hh, 1, 1, 1, 1), pic);
      return { gpu: s, gl: s };
    });

    // H11: kind4_template_and_multiply_tint
    await runParityCase(report.hostE2E, 'H11_kind4_template_and_multiply_tint', (Hg, Hl) => {
      const picTpl = makeLayerImg(12, 16, 48, 96, 33);
      picTpl[8] = 0.2; picTpl[9] = 0.7; picTpl[10] = 0.95; picTpl[22] = -1.0;
      const picMul = makeLayerImg(68, 16, 48, 96, 1);
      picMul[8] = 0.5; picMul[9] = 0.8; picMul[10] = 0.6;
      const s = pack(makeRect(0, 0, W, Hh, 0.95, 0.95, 0.95, 1), picTpl, picMul);
      return { gpu: s, gl: s };
    });

    // H12: liquid_bubble_tail_routing
    await runParityCase(report.hostE2E, 'H12_liquid_bubble_tail_routing', () => {
      const bg = makeBackdropStripes(W, Hh, [0.15, 0.45, 0.85], [0.9, 0.75, 0.25]);
      const bubble = makeLiquid(20, 24, 88, 72, 18, { r: 1, g: 1, b: 1, a: 0.25, blur: 5, refract: 10, merge: -2.0 });
      const s = pack(...bg, bubble);
      return { gpu: s, gl: s };
    });

    // H13: partial_redraw_ground_clear (prime partial cv on both backends, then partial dirty redraw clears dirty rect to ground)
    {
      const base = pack(makeRect(0, 0, W, Hh, 0.9, 0.2, 0.2, 1));
      await presentGpu(Hgpu, base.buf, base.n, 0.1, 0.1, 0.1);
      presentGl(Hgl, base.buf, base.n, 0.1, 0.1, 0.1);
      // First partial frame allocates WebGL2 cv and copies base into it
      Hgpu.renderDirty(0, 0, 16, 16);
      Hgl.renderDirty(0, 0, 16, 16);
      const stGpu1 = Hgpu.present(base.buf, base.n, 0.1, 0.1, 0.1);
      const stGl1 = Hgl.present(base.buf, base.n, 0.1, 0.1, 0.1);
      // Now redraw only [20..68]x[20..68] with a smaller green rect; [20..24] inside dirty must clear to ground [0.1,0.1,0.1]
      Hgpu.renderDirty(20, 20, 48, 48);
      Hgl.renderDirty(20, 20, 48, 48);
      const next = pack(makeRect(24, 24, 40, 40, 0.2, 0.8, 0.3, 1));
      const stGpu2 = Hgpu.present(next.buf, next.n, 0.1, 0.1, 0.1);
      const stGl2 = Hgl.present(next.buf, next.n, 0.1, 0.1, 0.1);
      // Read WebGL2 synchronously before awaiting WebGPU to avoid canvas auto-clear across frames.
      const pxGl = Hgl.renderPixels();
      const pxGpu = await Hgpu.renderPixelsAsync();
      const d = diffPixels(pxGpu, pxGl);
      const groundPx = pxAt(pxGpu.px, pxGpu.w, 42, 42);
      const stOk = stGpu1 !== 'deferred' && stGpu1 !== 'fallback' && stGpu2 !== 'deferred' && stGpu2 !== 'fallback' && stGl1 !== 'deferred' && stGl2 !== 'deferred';
      const pass = stOk && d.maxDiff <= 1 && nearRgba(groundPx, [26, 26, 26, 255], 2) && Hgpu.backendKind() === 'webgpu';
      report.hostE2E.push({ name: 'H13_partial_redraw_ground_clear', pass, diffPixels: d.diffPixels, totalPixels: d.totalPixels, maxDiff: d.maxDiff, backend: Hgpu.backendKind() });
      if (!pass) { report.ok = false; report.errors.push('H13 failed: ' + JSON.stringify({ d, groundPx, stGpu1, stGpu2, stGl1, stGl2 })); }
    }

    // H14: present_hole_destination_out
    await runParityCase(report.hostE2E, 'H14_present_hole_destination_out', () => {
      const hole = makeInst(28, 28, 72, 72, 9); hole[4] = 16; hole[11] = 1; hole[36] = hole[37] = hole[38] = hole[39] = 16;
      const s = pack(makeRect(0, 0, W, Hh, 0.2, 0.4, 0.8, 1), hole, makeRect(48, 48, 32, 32, 1, 0.9, 0.1, 1));
      return { gpu: s, gl: s };
    });

    // H14b: a native view seen in part (a fade on its way): its hole takes out as much of what is under it as it is
    // opaque, half of a white ground at 0.5 (the frame black behind it, its alpha half left)
    for (const al of [0.75, 0.5, 0.25, 0]) {
      await runParityCase(report.hostE2E, 'H14b_hole_fades_' + al, () => {
        const hole = makeInst(28, 28, 72, 72, 9); hole[4] = 16; hole[11] = al; hole[36] = hole[37] = hole[38] = hole[39] = 16;
        const s = pack(makeRect(0, 0, W, Hh, 1, 1, 1, 1), hole);
        const left = Math.round(255 * (1 - al));
        const check = (pxGpu, pxGl) => [pxGpu, pxGl].every((P) => P && P.px &&
          nearRgba(pxAt(P.px, P.w, 64 * SC, 64 * SC), [left, left, left, left], 1));
        return { gpu: s, gl: s, check };
      });
    }

    // H15: smooth_fades_partial
    await runParityCase(report.hostE2E, 'H15_smooth_fades_partial', () => {
      const r1 = makeRect(12, 12, 104, 48, 0.1, 0.6, 0.95, 1, 8);
      r1[52] = 12; r1[53] = -20; r1[54] = 60; r1[55] = -20;
      const r2 = makeRect(12, 68, 104, 48, 0.95, 0.35, 0.2, 1, 8);
      r2[56] = 12; r2[57] = -24; r2[58] = 116; r2[59] = -24;
      const s = pack(makeRect(0, 0, W, Hh, 0.95, 0.95, 0.95, 1), r1, r2);
      return { gpu: s, gl: s };
    });

    // H16: smooth_fades_picture
    await runParityCase(report.hostE2E, 'H16_smooth_fades_picture', () => {
      const pic = makeLayerImg(16, 16, 96, 96, 1);
      pic[52] = 16; pic[53] = -24; pic[54] = 112; pic[55] = -24;
      const s = pack(makeRect(0, 0, W, Hh, 0.9, 0.9, 0.92, 1), pic);
      return { gpu: s, gl: s };
    });

    // H17: glyph_clips_partial (kind 1 clipped to rounded rect)
    await runParityCase(report.hostE2E, 'H17_glyph_clips_partial', () => {
      const g = makeInst(20, 20, 88, 88, 1);
      g[8] = 0.1; g[9] = 0.1; g[10] = 0.15; g[11] = 1;
      g[12] = 0; g[13] = 0; g[14] = 16 / 4096; g[15] = 16 / 4096;
      g[16] = 28; g[17] = 28; g[18] = 100; g[19] = 100;
      g[24] = 14; g[25] = 14; g[26] = 14; g[27] = 14;
      g[60] = 28; g[61] = 28; g[62] = 100; g[63] = 100;
      const s = pack(makeRect(0, 0, W, Hh, 0.96, 0.96, 0.98, 1), g);
      return { gpu: s, gl: s };
    });

    // ==================== EXTRA PR 3 OPTICAL, MESH & ASYNC EXPORT GATES ====================
    // E1: kind 8 foreground refractive lens
    await runParityCase(report.extras, 'E1_kind8_foreground_refractive_lens', () => {
      const lens = makeInst(20, 20, 88, 88, 8);
      lens[4] = 20; lens[36] = lens[37] = lens[38] = lens[39] = 20;
      lens[7] = 3.0; lens[11] = 1.0; lens[12] = 2; lens[14] = 8.0; lens[15] = 1.0;
      const child1 = makeRect(24, 24, 40, 80, 0.95, 0.25, 0.15, 1, 6);
      const child2 = makeRect(64, 24, 40, 80, 0.15, 0.45, 0.95, 1, 6);
      const s = pack(makeRect(0, 0, W, Hh, 0.12, 0.14, 0.18, 1), lens, child1, child2);
      return { gpu: s, gl: s };
    });

    // E2: kind 14/15 blur layer push/pop (blurred + passthrough)
    await runParityCase(report.extras, 'E2_kind14_15_blur_layer_push_pop', () => {
      const pushBlur = makeInst(12, 12, 48, 104, 14); pushBlur[7] = 5.0;
      const popBlur = makeInst(12, 12, 48, 104, 15); popBlur[11] = 1.0;
      const pushPass = makeInst(68, 12, 48, 104, 14); pushPass[6] = 1.0; pushPass[7] = 0.0;
      const popPass = makeInst(68, 12, 48, 104, 15); popPass[11] = 0.85;
      const s = pack(
        makeRect(0, 0, W, Hh, 0.1, 0.12, 0.15, 1),
        pushBlur, makeRect(18, 22, 36, 84, 0.95, 0.4, 0.15, 1, 8), popBlur,
        pushPass, makeRect(74, 22, 36, 84, 0.2, 0.85, 0.45, 1, 8), popPass
      );
      return { gpu: s, gl: s };
    });

    // E3: kind 6 merged liquid glass (2 capsules)
    await runParityCase(report.extras, 'E3_kind6_merged_liquid_glass', () => {
      const bg = makeBackdropStripes(W, Hh, [0.1, 0.55, 0.95], [0.95, 0.85, 0.2]);
      const c1 = makeLiquid(16, 36, 56, 56, 28, { r: 1, g: 1, b: 1, a: 0.22, blur: 5, refract: 12, merge: 14, tid: -5 });
      const c2 = makeLiquid(56, 36, 56, 56, 28, { r: 1, g: 1, b: 1, a: 0.22, blur: 5, refract: 12, merge: 14, tid: -5 });
      const s = pack(...bg, c1, c2);
      return { gpu: s, gl: s };
    });

    // E4: H.meshDrawBatch all 7 blend modes (bm = 0..6) in 7 non-overlapping regions over preserved base (clear=0), textured t0 & non-zero baseVertex
    await runParityCase(report.extras, 'E4_meshDrawBatch_all_7_blend_modes', (Hg, Hl) => {
      // 8 vertices: [0..3] full quad for base fill; [4..7] unit cell [0..16]x[0..64] shifted via transform per bm (exercising baseVertex=4)
      const verts = new Float32Array([
        0, 0, 0, 0,   128, 0, 1, 0,   128, 64, 1, 1,   0, 64, 0, 1,
        0, 0, 0, 0,    16, 0, 1, 0,    16, 64, 1, 1,   0, 64, 0, 1,
      ]);
      const indices = new Uint32Array([0, 1, 2, 0, 2, 3]);
      // Pass 1 (clear=1): fill all 7 strips with known base color [0.4, 0.5, 0.6, 0.8]
      const baseCmd = new Float64Array(24);
      baseCmd[0] = 0; baseCmd[1] = 6; baseCmd[2] = 0; baseCmd[3] = 0; baseCmd[4] = 0; baseCmd[5] = 0; baseCmd[6] = 0;
      baseCmd[7] = 0.8; baseCmd[8] = 64; baseCmd[9] = 32; baseCmd[10] = 1 / 64; baseCmd[11] = 1 / 32;
      baseCmd[20] = 0.4; baseCmd[21] = 0.5; baseCmd[22] = 0.6;
      const rcGpu1 = Hg.meshDrawBatch(40, 128, 64, 1, verts, 8, indices, 6, baseCmd, 1);
      const rcGl1 = Hl.meshDrawBatch(40, 128, 64, 1, verts, 8, indices, 6, baseCmd, 1);
      // Pass 2 (clear=0, preserve target): 7 non-overlapping 16px strips (x = m*18), each testing one bm=0..6 with baseVertex=4
      const cmds = new Float64Array(7 * 24);
      const colors = [
        [0.8, 0.2, 0.2, 0.5], // bm 0 premul (also textured with layer 1)
        [0.5, 0.8, 0.25, 1.0], // bm 1 multiply
        [0.3, 0.2, 0.1, 0.2], // bm 2 additive
        [0.95, 0.1, 0.1, 1.0], // bm 3 max R only
        [0.1, 0.9, 0.1, 1.0], // bm 4 max G only
        [0.1, 0.1, 0.92, 1.0], // bm 5 max B only
        [0.1, 0.1, 0.1, 0.96], // bm 6 max A only
      ];
      const texLayer1 = 12582912 + 1;
      for (let m = 0; m < 7; m++) {
        const b = m * 24;
        cmds[b + 0] = 0; cmds[b + 1] = 6; cmds[b + 2] = 4; // non-zero baseVertex=4
        cmds[b + 3] = m === 0 ? texLayer1 : 0; cmds[b + 4] = 0;
        cmds[b + 5] = m; cmds[b + 6] = m === 1 ? 1 : 0;
        cmds[b + 7] = colors[m][3];
        // Map local [0..16] -> x in [m*18 .. m*18+16] on 128x64: NDC x = (x_local + m*18)/64 - 1
        cmds[b + 8] = 64 - m * 18; cmds[b + 9] = 32; cmds[b + 10] = 1 / 64; cmds[b + 11] = 1 / 32;
        cmds[b + 20] = colors[m][0]; cmds[b + 21] = colors[m][1]; cmds[b + 22] = colors[m][2];
      }
      const rcGpu2 = Hg.meshDrawBatch(40, 128, 64, 0, verts, 8, indices, 6, cmds, 7);
      const rcGl2 = Hl.meshDrawBatch(40, 128, 64, 0, verts, 8, indices, 6, cmds, 7);
      const s = pack(makeLayerImg(0, 0, W, Hh, 40));
      return { gpu: s, gl: s, check: () => rcGpu1 === 1 && rcGl1 === 1 && rcGpu2 === 1 && rcGl2 === 1 };
    });

    // E5: Strictly event-driven OUTSIDE_LAYER_READ (26) parity + Cancel + fallbackToWebGL2 (-1) + H.stop() (no re-entry)
    {
      // 1. Event 26 fires on both WebGPU and WebGL2 with byteLen, Take yields 0-diff
      const resGlAsync = await readLayerAsync(Hgl, wGl, 1, 64, 64);
      const resGpuAsync = await readLayerAsync(Hgpu, wGpu, 1, 64, 64);
      const d = diffPixels(resGpuAsync, resGlAsync);

      // 2. Cancel prevents event 26 and leaves Take === 0
      const evCountBeforeCancel = wGpu.__outsideEvents.length;
      const reqCancel = Hgpu.layerReadStart(1);
      Hgpu.layerReadCancel(reqCancel);
      await new Promise((r) => setTimeout(r, 30));
      const cancelFiredEv26 = wGpu.__outsideEvents.slice(evCountBeforeCancel).some((e) => e.kind === 26 && e.id === reqCancel);
      const afterCancel = Hgpu.layerReadTake(reqCancel, new Uint8Array(64 * 64 * 4));

      // 3. Live-instance fallbackToWebGL2 cancels pending layer read and notifies OUTSIDE_LAYER_READ = 26 with state = -1
      const fFb = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgpu');
      const wFb = fFb.contentWindow, Hfb = wFb.__mbhost;
      attachOutsideTracker(Hfb, wFb);
      await Hfb.renderInitAsync(64, 64, 1);
      const lb = pack(makeRect(0, 0, 32, 32, 1, 0, 0, 1));
      Hfb.layerRender(1, 32, 32, 1, lb.buf, lb.n);
      const reqFb = Hfb.layerReadStart(1);
      Hfb.present(makeInst(0, 0, 16, 16, 99), 1, 0, 0, 0); // triggers fallbackToWebGL2 synchronously
      const fbState = await wFb.__waitLayerRead(reqFb, 500);
      const fbKind = Hfb.backendKind();
      Hfb.stop(); fFb.remove();

      // 4. H.stop() teardown must NOT re-enter outside(26, ...)
      const fSt = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgpu');
      const wSt = fSt.contentWindow, Hst = wSt.__mbhost;
      attachOutsideTracker(Hst, wSt);
      await Hst.renderInitAsync(64, 64, 1);
      Hst.layerRender(1, 32, 32, 1, lb.buf, lb.n);
      const reqStop = Hst.layerReadStart(1);
      Hst.stop();
      await new Promise((r) => setTimeout(r, 30));
      const stopFiredEv26 = wSt.__outsideEvents.some((e) => e.kind === 26 && e.id === reqStop);
      fSt.remove();

      const pass = resGpuAsync.eventState === 64 * 64 * 4 && resGlAsync.eventState === 64 * 64 * 4 &&
        d.diffPixels === 0 && d.maxDiff === 0 &&
        reqCancel > 0 && !cancelFiredEv26 && afterCancel === 0 &&
        reqFb > 0 && fbKind === 'webgl2' && fbState === -1 &&
        reqStop > 0 && !stopFiredEv26 &&
        Hgpu.backendKind() === 'webgpu';
      report.extras.push({ name: 'E5_async_layer_read_and_cancel_parity', pass, diffPixels: d.diffPixels, totalPixels: d.totalPixels, maxDiff: d.maxDiff, backend: Hgpu.backendKind() });
      if (!pass) {
        report.ok = false;
        report.errors.push('E5 failed: ' + JSON.stringify({
          gpuEv: resGpuAsync.eventState, glEv: resGlAsync.eventState, d,
          reqCancel, cancelFiredEv26, afterCancel, reqFb, fbKind, fbState, reqStop, stopFiredEv26,
        }));
      }
    }

    // E6: P1-1 regression — 520+ interleaved draws after frosted glass (UBO growth must never poison glassSlots)
    {
      const items = [
        makeRect(0, 0, W, Hh, 0.6, 0.36, 0.75, 1),
        makeFrosted(6, 6, 116, 116, 12, { r: 1, g: 1, b: 1, a: 0.25, blur: 8, tid: -7 }),
      ];
      for (let i = 0; i < 260; i++) {
        items.push(makeLayerImg((i % 100), 0, 1, 1, 1));
        items.push(makeRect((i % 100), 1, 1, 1, 0.2, 0.8, 0.4, 1));
      }
      const s = pack(...items);
      // Run 2 consecutive frames to verify glass slot reuse on frame 2 is also 0-diff
      await presentGpu(Hgpu, s.buf, s.n, 0, 0, 0);
      presentGl(Hgl, s.buf, s.n, 0, 0, 0);
      await presentGpu(Hgpu, s.buf, s.n, 0, 0, 0);
      presentGl(Hgl, s.buf, s.n, 0, 0, 0);
      const pxGl = Hgl.renderPixels();
      const pxGpu = await Hgpu.renderPixelsAsync();
      const d = diffPixels(pxGpu, pxGl);
      const pass = d.maxDiff <= 1 && Hgpu.backendKind() === 'webgpu';
      report.extras.push({ name: 'E6_ubo_grow_glass_slot_integrity', pass, diffPixels: d.diffPixels, totalPixels: d.totalPixels, maxDiff: d.maxDiff, backend: Hgpu.backendKind() });
      if (!pass) { report.ok = false; report.errors.push('E6 failed: ' + JSON.stringify(d)); }
    }

    // E7: P1-2 regression — interactive H.run() directSwap invalidates quiet when a layer texture updates
    {
      const fDs = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgpu');
      const wDs = fDs.contentWindow, Hds = wDs.__mbhost;
      Hds.run('ds-test', () => {}, () => {}, () => {}, () => {}, () => {});
      await Hds.ready;
      const redL = pack(makeRect(0, 0, 64, 64, 1, 0, 0, 1));
      const blueL = pack(makeRect(0, 0, 64, 64, 0, 0, 1, 1));
      Hds.layerRender(50, 64, 64, 1, redL.buf, redL.n);
      const scene = pack(makeLayerImg(0, 0, 64, 64, 50));
      for (let k = 0; k < 30; k++) {
        Hds.renderDirty(0, 0, -1, -1);
        if (Hds.present(scene.buf, scene.n, 0, 0, 0) !== 'deferred') break;
        await new Promise((r) => setTimeout(r, 15));
      }
      // Empty damage before layer update -> must hit quiet
      Hds.renderDirty(0, 0, 0, 0);
      const stQuiet = Hds.present(scene.buf, scene.n, 0, 0, 0);
      // Update same layer ID to blue -> next empty-damage present must NOT return quiet
      Hds.layerRender(50, 64, 64, 1, blueL.buf, blueL.n);
      Hds.renderDirty(0, 0, 0, 0);
      const stAfterUpdate = Hds.present(scene.buf, scene.n, 0, 0, 0);
      const readAfter = await Hds.renderPixelsAsync();
      const center = readAfter ? pxAt(readAfter.px, readAfter.w, 16, 16) : null;
      const pass = stQuiet === 'quiet' && stAfterUpdate !== 'quiet' && stAfterUpdate !== 'deferred' &&
        center !== null && center[2] > 240 && center[0] < 15 && Hds.backendKind() === 'webgpu';
      Hds.stop(); fDs.remove();
      report.extras.push({ name: 'E7_direct_swap_layer_update_invalidates_quiet', pass, diffPixels: pass ? 0 : 1, totalPixels: 1, maxDiff: pass ? 0 : 255, backend: 'webgpu' });
      if (!pass) { report.ok = false; report.errors.push('E7 failed: ' + JSON.stringify({ stQuiet, stAfterUpdate, center })); }
    }

    // E8: Full native GLSL ES 3.0 compliance after one-way WebGPU -> WebGL2 fallback (wgpu-custom-shader)
    {
      const fIso = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgpu');
      const wIso = fIso.contentWindow, Hiso = wIso.__mbhost;
      await Hiso.renderInitAsync(W, Hh, 2);
      const wasWgpu = Hiso.backendKind() === 'webgpu';
      const glslFull =
        'float sideEff(inout float c, float v) { c += 1.0; return v; } ' +
        'vec4 invar_frag(vec2 uv) { ' +
        'float cnt = 0.0; ' +
        'for (int i = 0; i < 2; ++i) { cnt += 0.25; } ' +
        'mat2 m = mat2(1.0, 0.0, 0.0, 1.0); mat2 n = mat2(m); mat2 k = mat2(vec2(1.0, 0.0), 0.0, 1.0); ' +
        'vec2 p = (k * n) * uv.st; ' +
        'float dy = clamp(0.5 + 4.0 * dFdy(p.y), 0.0, 1.0); ' +
        'float hx = float(0xFF) / 255.0; ' +
        'float re = roundEven(p.x * 3.0) / 3.0; ' +
        'float rf = reflect(sideEff(cnt, 0.5), 1.0); ' +
        'float ff = faceforward(vec2(0.8, 0.2), vec2(p.x - 0.5, 0.1), vec2(1.0, 0.0)).x; ' +
        'ivec2 iv = ivec2(1, 2) << 1; ' +
        'vec4 va = vec4(1.0, 2.0, 3.0, 4.0); vec4 vb = vec4(1.0, 2.0, 3.0, 4.0); ' +
        'float eq = (va == vb) ? mod(sideEff(cnt, 1.5), 1.0) : 0.0; ' +
        'return vec4(clamp(dy * 0.5 + re * 0.5, 0.0, 1.0), clamp(hx * 0.5 + eq, 0.0, 1.0), clamp(float(iv.x) / 4.0 + 0.1 * rf + 0.1 * ff, 0.0, 1.0), 1.0); ' +
        '}';
      const okG = Hiso.shaderCreate(61, glslFull);
      const okL = Hgl.shaderCreate(61, glslFull);
      const fbReason = Hiso.backendInfo().fallbackReason;
      const nowBackend = Hiso.backendKind();
      const runG = Hiso.shaderRun(61, 61, 16, 16, new Float64Array(0), 0, new Int32Array(0), 0, 0);
      const runL = Hgl.shaderRun(61, 61, 16, 16, new Float64Array(0), 0, new Int32Array(0), 0, 0);
      const pxG = new Uint8Array(16 * 16 * 4);
      const pxL = new Uint8Array(16 * 16 * 4);
      Hiso.layerReadRgba(61, pxG);
      Hgl.layerReadRgba(61, pxL);
      const dFull = diffPixels({ px: pxG, w: 16, h: 16 }, { px: pxL, w: 16, h: 16 });

      // Invalid GLSL variants synchronously return 0 and preserve existing validated green handle across replacements
      const redFill = pack(makeRect(0, 0, 8, 8, 1, 0, 0, 1));
      const greenOk = Hiso.shaderCreate(63, 'vec4 invar_frag(vec2 uv) { return vec4(0.0, 1.0, 0.0, 1.0); }');
      const greenRun1 = Hiso.shaderRun(63, 63, 8, 8, new Float64Array(0), 0, new Int32Array(0), 0, 0);
      const greenPx1Buf = new Uint8Array(8 * 8 * 4);
      Hiso.layerReadRgba(63, greenPx1Buf);
      const greenPx1 = pxAt(greenPx1Buf, 8, 0, 0);
      Hiso.layerRender(63, 8, 8, 1, redFill.buf, redFill.n);
      const badShaders = [
        'float invar_frag(vec2 uv) { return 1.0; }',
        'vec4 invar_frag(vec2 uv) { return vec4(no_such_var, 0.0, 0.0, 1.0); }',
        'vec4 invar_frag(vec2 uv) { return 1.0; }',
        'vec4 invar_frag(vec2 uv) { vec4 c = 1.0; return c; }',
        'vec4 invar_frag(vec2 uv) { return uv.xyzw; }',
        'vec4 invar_frag(vec2 uv) { const float a = 1.0; a = 2.0; return vec4(a); }',
        'vec4 invar_frag(vec2 uv) { const float uninit; return vec4(1.0); }',
        'vec4 helper(const float x) { x = 2.0; return vec4(x); } vec4 invar_frag(vec2 uv) { return helper(1.0); }',
        'vec4 invar_frag(vec2 uv) { break; return vec4(1.0); }',
      ];
      const badRcs = badShaders.map((src) => Hiso.shaderCreate(63, src));
      const midRedBuf = new Uint8Array(8 * 8 * 4);
      Hiso.layerReadRgba(63, midRedBuf);
      const midRedPx = pxAt(midRedBuf, 8, 0, 0);
      const greenRun2 = Hiso.shaderRun(63, 63, 8, 8, new Float64Array(0), 0, new Int32Array(0), 0, 0);
      const greenPx2Buf = new Uint8Array(8 * 8 * 4);
      Hiso.layerReadRgba(63, greenPx2Buf);
      const greenPx2 = pxAt(greenPx2Buf, 8, 0, 0);
      if (wIso.__uncaptured.length) report.uncapturedErrors.push(...wIso.__uncaptured);
      Hiso.shaderDestroy(61); Hgl.shaderDestroy(61);
      Hiso.shaderDestroy(63); Hiso.layerDestroy(63);
      Hiso.stop(); fIso.remove();
      const pass = wasWgpu && nowBackend === 'webgl2' && fbReason === 'wgpu-custom-shader' &&
        okG === 1 && okL === 1 && runG === 1 && runL === 1 && dFull.maxDiff <= 1 &&
        greenOk === 1 && greenRun1 === 1 && greenPx1[1] > 240 && greenPx1[0] < 15 &&
        badRcs.every((rc) => rc === 0) &&
        midRedPx[0] > 240 && midRedPx[1] < 15 &&
        greenRun2 === 1 && greenPx2[1] > 240 && greenPx2[0] < 15 && wIso.__uncaptured.length === 0;
      report.extras.push({ name: 'E8_custom_shader_webgl2_glsl_compliance', pass, diffPixels: dFull.diffPixels, totalPixels: dFull.totalPixels, maxDiff: dFull.maxDiff, backend: 'webgl2(wgpu-custom-shader)' });
      if (!pass) { report.ok = false; report.errors.push('E8 failed: ' + JSON.stringify({ wasWgpu, nowBackend, fbReason, okG, okL, runG, runL, dFull, greenOk, greenRun1, greenPx1, badRcs, midRedPx, greenRun2, greenPx2 })); }
    }

    // E9: Native WebGPU meshDrawBatch over layerRender target + pre-selected WebGL2 mipmapped ShaderTarget overwrite
    {
      // Part A: Native WebGPU meshDrawBatch overwriting a layerRender target (0 diff vs WebGL2)
      const redFill = pack(makeRect(0, 0, 16, 16, 1, 0, 0, 1));
      Hgpu.layerRender(64, 16, 16, 1, redFill.buf, redFill.n);
      Hgl.layerRender(64, 16, 16, 1, redFill.buf, redFill.n);
      const verts = new Float32Array([0, 0, 0, 0, 16, 0, 1, 0, 16, 16, 1, 1, 0, 16, 0, 1]);
      const idxs = new Uint32Array([0, 1, 2, 0, 2, 3]);
      const cmd = new Float64Array(24);
      cmd[0] = 0; cmd[1] = 6; cmd[2] = 0; cmd[5] = 0; cmd[7] = 1.0;
      cmd[8] = 8; cmd[9] = 8; cmd[10] = 1 / 8; cmd[11] = 1 / 8;
      cmd[20] = 0.0; cmd[21] = 0.85; cmd[22] = 0.2;
      const mGpu = Hgpu.meshDrawBatch(64, 16, 16, 1, verts, 4, idxs, 6, cmd, 1);
      const mGl = Hgl.meshDrawBatch(64, 16, 16, 1, verts, 4, idxs, 6, cmd, 1);
      const outGpu = await Hgpu.layerReadRgbaAsync(64);
      const outGl = new Uint8Array(16 * 16 * 4);
      Hgl.layerReadRgba(64, outGl);
      const dNative = diffPixels(outGpu, { px: outGl, w: 16, h: 16 });
      Hgpu.layerDestroy(64); Hgl.layerDestroy(64);

      // Part B: Pre-selected WebGL2 mipmapped ShaderTarget overwritten by meshDrawBatch + mip regeneration
      const fIso = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgl2');
      const wIso = fIso.contentWindow, Hiso = wIso.__mbhost;
      await Hiso.renderInitAsync(W, Hh, 2);
      const glslFill = 'vec4 invar_frag(vec2 uv) { return vec4(1.0, 0.0, 0.0, 1.0); }';
      const glslLod2 = 'vec4 invar_frag(vec2 uv) { return invar_tex0_lod(uv, 2.0); }';
      Hiso.shaderCreate(64, glslFill); Hgl.shaderCreate(64, glslFill);
      Hiso.shaderCreate(65, glslLod2); Hgl.shaderCreate(65, glslLod2);
      const r1G = Hiso.shaderRun(64, 64, 16, 16, new Float64Array(0), 0, new Int32Array(0), 0, 2);
      const r1L = Hgl.shaderRun(64, 64, 16, 16, new Float64Array(0), 0, new Int32Array(0), 0, 2);
      const mG = Hiso.meshDrawBatch(64, 16, 16, 1, verts, 4, idxs, 6, cmd, 1);
      const mL = Hgl.meshDrawBatch(64, 16, 16, 1, verts, 4, idxs, 6, cmd, 1);
      const tid64 = new Int32Array([12582912 + 64]);
      const sG = Hiso.shaderRun(65, 65, 4, 4, new Float64Array(0), 0, tid64, 1, 0);
      const sL = Hgl.shaderRun(65, 65, 4, 4, new Float64Array(0), 0, tid64, 1, 0);
      const outG = new Uint8Array(4 * 4 * 4);
      const outL = new Uint8Array(4 * 4 * 4);
      Hiso.layerReadRgba(65, outG);
      Hgl.layerReadRgba(65, outL);
      const dMip = diffPixels({ px: outG, w: 4, h: 4 }, { px: outL, w: 4, h: 4 });
      const px0 = pxAt(outG, 4, 2, 2);
      Hiso.shaderDestroy(64); Hgl.shaderDestroy(64);
      Hiso.shaderDestroy(65); Hgl.shaderDestroy(65);
      Hiso.stop(); fIso.remove();
      const pass = Hgpu.backendKind() === 'webgpu' && mGpu === 1 && mGl === 1 && dNative.maxDiff <= 1 &&
        r1G === 1 && r1L === 1 && mG === 1 && mL === 1 && sG === 1 && sL === 1 &&
        dMip.maxDiff <= 1 && px0[1] > 200 && px0[0] < 15;
      report.extras.push({ name: 'E9_mesh_draw_batch_native_and_mipmapped_target', pass, diffPixels: dNative.diffPixels + dMip.diffPixels, totalPixels: dNative.totalPixels + dMip.totalPixels, maxDiff: Math.max(dNative.maxDiff, dMip.maxDiff), backend: Hgpu.backendKind() });
      if (!pass) { report.ok = false; report.errors.push('E9 failed: ' + JSON.stringify({ mGpu, mGl, dNative, r1G, r1L, mG, mL, sG, sL, dMip, px0 })); }
    }

    // E10: P1-5 + R3 P2-1 + R4 P2-1 regression — interactive directSwap -> renderPixelsAsync triggers true presentFromCache replay,
    // verifying exact same-size pixel parity against WebGL2 (zeroed pxReplay fails!) AND Frame 2 veil live-slot continuity
    // (switching backdrop dark->bright after cache replay must smoothly ease by dt=16ms rather than snapping as isNew=true).
    {
      const fV = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgpu');
      const fGl2 = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgl2');
      fV.style.width = W + 'px'; fV.style.height = Hh + 'px';
      fGl2.style.width = W + 'px'; fGl2.style.height = Hh + 'px';
      const wV = fV.contentWindow, Hv = wV.__mbhost;
      const wGl2 = fGl2.contentWindow, Hgl2 = wGl2.__mbhost;
      Object.defineProperty(wV, 'devicePixelRatio', { value: 2, configurable: true });
      Object.defineProperty(wGl2, 'devicePixelRatio', { value: 2, configurable: true });
      const cV = wV.document.getElementById('c');
      cV.style.width = W + 'px'; cV.style.height = Hh + 'px';
      const cGl2 = wGl2.document.getElementById('c');
      cGl2.style.width = W + 'px'; cGl2.style.height = Hh + 'px';
      Hv.run('veil-replay-gpu', () => {}, () => {}, () => {}, () => {}, () => {});
      Hgl2.run('veil-replay-gl', () => {}, () => {}, () => {}, () => {}, () => {});
      await Hv.ready;
      await Hgl2.ready;
      // Upload a solid white 16x16 glyph tile at (0, 0) in both atlases so bare kind 7 renders visible adaptive ink.
      const whiteTile = new Uint8Array(16 * 16 * 4);
      whiteTile.fill(255);
      Hv.atlasPut(0, 0, 16, 16, whiteTile);
      Hgl2.atlasPut(0, 0, 16, 16, whiteTile);
      const makeBareFrame = (bgR, bgG, bgB) => {
        const bg = makeRect(0, 0, W, Hh, bgR, bgG, bgB, 1);
        const frost = makeFrosted(8, 8, 112, 112, 16, { blur: 10, a: 0.25, tid: -8 });
        const bare = makeInst(24, 24, 80, 40, 7);
        bare[6] = 77; // positive who on each app frame -> rewritten to negative slot id in f32
        bare[8] = 0.1; bare[9] = 0.1; bare[10] = 0.1; bare[11] = 1;
        bare[12] = 0; bare[13] = 0; bare[14] = 16 / 4096; bare[15] = 16 / 4096;
        bare[23] = -1.0; // bare adaptive flag
        return pack(bg, frost, bare);
      };
      const sDark = makeBareFrame(0.05, 0.06, 0.08);
      const sDarkGl = makeBareFrame(0.05, 0.06, 0.08);
      const waitPresented = async (H, buf, n) => {
        for (let k = 0; k < 80; k++) {
          H.renderDirty(0, 0, -1, -1);
          const st = H.present(buf, n, 0, 0, 0);
          if (st === 'presented' && !H.isShaderWaiting()) return true;
          await new Promise((r) => setTimeout(r, 15));
        }
        return false;
      };
      // Frame 1 on directSwap (cv === null): assigns veil slot (-1) in f32 over dark backdrop
      const f1GpuOk = await waitPresented(Hv, sDark.buf, sDark.n);
      const f1GlOk = await waitPresented(Hgl2, sDarkGl.buf, sDarkGl.n);
      // R5 P2-1: synchronously read WebGL2 before awaiting WebGPU renderPixelsAsync()
      const pxGl = Hgl2.renderPixels();
      // renderPixelsAsync() on directSwap (cv === null) forces wgpuPresentInternal(true, ...) cache replay!
      const pxReplay = await Hv.renderPixelsAsync();
      const d1 = diffPixels(pxReplay, pxGl);
      const replayCenter = pxReplay ? pxAt(pxReplay.px, pxReplay.w, 64, 64) : null;
      const nonBlack = replayCenter !== null && (replayCenter[0] + replayCenter[1] + replayCenter[2]) > 30;
      // Frame 2 (R4 P2-1): advance virtual clock by 16ms and flip backdrop to bright white while keeping who=77.
      // If cache replay evicted who=77, WebGPU would treat Frame 2 as isNew=true and snap ink instead of easing like WebGL2!
      wV.__stepClock(16);
      wGl2.__stepClock(16);
      const sBright = makeBareFrame(0.95, 0.96, 0.98);
      const sBrightGl = makeBareFrame(0.95, 0.96, 0.98);
      const f2GpuOk = await waitPresented(Hv, sBright.buf, sBright.n);
      const f2GlOk = await waitPresented(Hgl2, sBrightGl.buf, sBrightGl.n);
      const pxGl2 = Hgl2.renderPixels();
      const pxReplay2 = await Hv.renderPixelsAsync();
      const d2 = diffPixels(pxReplay2, pxGl2);
      const replayBackend = Hv.backendKind();
      if (wV.__uncaptured.length) report.uncapturedErrors.push(...wV.__uncaptured);
      if (wGl2.__uncaptured.length) report.uncapturedErrors.push(...wGl2.__uncaptured);
      Hv.stop(); fV.remove();
      Hgl2.stop(); fGl2.remove();
      const pass = f1GpuOk && f1GlOk && f2GpuOk && f2GlOk &&
        replayBackend === 'webgpu' && pxReplay !== null && pxReplay2 !== null &&
        pxReplay.w === pxGl.w && pxReplay.h === pxGl.h && nonBlack &&
        d1.maxDiff <= 1 && d2.maxDiff <= 1;
      report.extras.push({ name: 'E10_presentFromCache_preserves_veil_slot', pass, diffPixels: d1.diffPixels + d2.diffPixels, totalPixels: d1.totalPixels + d2.totalPixels, maxDiff: Math.max(d1.maxDiff, d2.maxDiff), backend: replayBackend });
      if (!pass) { report.ok = false; report.errors.push('E10 failed: ' + JSON.stringify({ f1GpuOk, f1GlOk, f2GpuOk, f2GlOk, replayBackend, d1, d2, replayCenter, rw: pxReplay?.w, rh: pxReplay?.h, gw: pxGl.w, gh: pxGl.h })); }
    }

    // E11: P2-3 regression — event 26 fires at most once even if fallback occurs after read completed but before Take
    {
      const fEv = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgpu');
      const wEv = fEv.contentWindow, Hev = wEv.__mbhost;
      attachOutsideTracker(Hev, wEv);
      await Hev.renderInitAsync(64, 64, 1);
      const lb = pack(makeRect(0, 0, 16, 16, 0.2, 0.6, 0.9, 1));
      Hev.layerRender(1, 16, 16, 1, lb.buf, lb.n);
      const reqId = Hev.layerReadStart(1);
      const st1 = await wEv.__waitLayerRead(reqId, 1000);
      // Do NOT call layerReadTake; trigger fallbackToWebGL2 via kind 99
      Hev.present(makeInst(0, 0, 16, 16, 99), 1, 0, 0, 0);
      await new Promise((r) => setTimeout(r, 40));
      const evs = wEv.__outsideEvents.filter((e) => e.kind === 26 && e.id === reqId);
      if (wEv.__uncaptured.length) report.uncapturedErrors.push(...wEv.__uncaptured);
      const pass = st1 === 16 * 16 * 4 && evs.length === 1 && Hev.backendKind() === 'webgl2';
      Hev.stop(); fEv.remove();
      report.extras.push({ name: 'E11_event26_single_terminal_on_fallback', pass, diffPixels: pass ? 0 : 1, totalPixels: 1, maxDiff: pass ? 0 : 1, backend: 'webgl2' });
      if (!pass) { report.ok = false; report.errors.push('E11 failed: ' + JSON.stringify({ st1, evs })); }
    }

    // E12: P2-6 + R2 P2-1 regression — INVAR_BLUR_FUSED=0 parity (both WebGPU and WebGL2 read INVAR_BLUR_FUSED)
    {
      const fG0 = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgpu&INVAR_BLUR_FUSED=0');
      const fL0 = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgl2&INVAR_BLUR_FUSED=0');
      const wG0 = fG0.contentWindow;
      const Hg0 = wG0.__mbhost, Hl0 = fL0.contentWindow.__mbhost;
      await Hg0.renderInitAsync(W, Hh, 2);
      Hl0.renderInit(W, Hh, 2);
      const bg = makeBackdropStripes(W, Hh, [0.1, 0.4, 0.9], [0.95, 0.5, 0.2]);
      const fr = makeFrosted(16, 16, 96, 96, 18, { blur: 10, a: 0.3, tid: -1 });
      const s = pack(...bg, fr);
      await presentGpu(Hg0, s.buf, s.n, 0, 0, 0);
      presentGl(Hl0, s.buf, s.n, 0, 0, 0);
      const pxL0 = Hl0.renderPixels();
      const pxG0 = await Hg0.renderPixelsAsync();
      const d = diffPixels(pxG0, pxL0);
      if (wG0.__uncaptured.length) report.uncapturedErrors.push(...wG0.__uncaptured);
      const pass = d.maxDiff <= 1 && Hg0.env('INVAR_BLUR_FUSED') === '0' && Hl0.env('INVAR_BLUR_FUSED') === '0' && Hg0.backendKind() === 'webgpu';
      Hg0.stop(); Hl0.stop(); fG0.remove(); fL0.remove();
      report.extras.push({ name: 'E12_blur_fused_off_parity', pass, diffPixels: d.diffPixels, totalPixels: d.totalPixels, maxDiff: d.maxDiff, backend: 'webgpu' });
      if (!pass) { report.ok = false; report.errors.push('E12 failed: ' + JSON.stringify(d)); }
    }

    // E13: R2 P1-1 regression — (A) 4094 instances w/ blur push/pop + 2 disjoint 2x2 dirty regions; (B) 4096 rects + 90 disjoint 2x2 dirty regions
    {
      const fM = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgpu');
      const wM = fM.contentWindow, Hm = wM.__mbhost;
      await Hm.renderInitAsync(W, Hh, 2);
      // Part A: kind 14 passthrough + 4092 1x1 rects + kind 15 = 4094 instances
      const pushP = makeInst(0, 0, W, Hh, 14); pushP[6] = 1.0; pushP[7] = 0.0;
      const popP = makeInst(0, 0, W, Hh, 15); popP[11] = 1.0;
      const itemsA = [pushP];
      for (let i = 0; i < 4092; i++) itemsA.push(makeRect((i % 120), ((i / 120) | 0) % 120, 1, 1, 0.2, 0.7, 0.4, 1));
      itemsA.push(popP);
      const sA = pack(...itemsA);
      await presentGpu(Hm, sA.buf, sA.n, 0, 0, 0);
      Hm.renderDirty(0, 0, 2, 2);
      Hm.renderDirty(64, 64, 2, 2);
      const stA = Hm.present(sA.buf, sA.n, 0, 0, 0);
      await Hm.renderPixelsAsync();
      // Part B: 4096 consecutive rects + 90 disjoint 2x2 dirty regions (must stay on WebGPU, no UBO overflow)
      const itemsB = [];
      for (let i = 0; i < 4096; i++) itemsB.push(makeRect((i % 120), ((i / 120) | 0) % 120, 1, 1, 0.3, 0.5, 0.9, 1));
      const sB = pack(...itemsB);
      await presentGpu(Hm, sB.buf, sB.n, 0, 0, 0);
      for (let r = 0; r < 90; r++) Hm.renderDirty((r % 15) * 8, ((r / 15) | 0) * 8, 2, 2);
      const stB = Hm.present(sB.buf, sB.n, 0, 0, 0);
      await Hm.renderPixelsAsync();
      const uncapM = wM.__uncaptured.length;
      if (uncapM) report.uncapturedErrors.push(...wM.__uncaptured);
      const pass = stA !== 'fallback' && stA !== 'deferred' && stB !== 'fallback' && stB !== 'deferred' &&
        uncapM === 0 && Hm.backendKind() === 'webgpu';
      Hm.stop(); fM.remove();
      report.extras.push({ name: 'E13_multi_dirty_blur_pop_and_90_regions', pass, diffPixels: pass ? 0 : 1, totalPixels: 1, maxDiff: pass ? 0 : 1, backend: 'webgpu' });
      if (!pass) { report.ok = false; report.errors.push('E13 failed: ' + JSON.stringify({ stA, stB, uncapM })); }
    }

    // E14: H.shaderCreate one-way fallback contract — pre-init/invalid returns 0 without fallback/fatal;
    // pending & active webgpu trigger one-way fallbackToWebGL2('wgpu-custom-shader'), compile & run in the same call,
    // and defer OUTSIDE_GPU_RESET / OUTSIDE_LAYER_READ via microtask (zero synchronous WASM re-entry).
    {
      // Part 1: Pre-init (!canvas) & invalid args on both webgl2 and webgpu -> returns 0, 0 invar:fatal, H.run() works
      const preInitResults = [];
      for (const mode of ['webgl2', 'webgpu']) {
        const fP = await loadIframe('/iframe?INVAR_WEB_BACKEND=' + mode);
        const wP = fP.contentWindow, Hp = wP.__mbhost;
        let fatalCount = 0;
        wP.addEventListener('invar:fatal', () => { fatalCount++; });
        const preRc = Hp.shaderCreate(1, 'vec4 invar_frag(vec2 uv) { return vec4(1.0); }');
        const badPreRc = Hp.shaderCreate(0, '');
        Hp.run('pre-init-' + mode, () => {}, () => {}, () => {}, () => {}, () => {});
        await Hp.ready;
        const badActiveRc = Hp.shaderCreate(0, '');
        const blue = pack(makeRect(0, 0, 64, 64, 0.2, 0.4, 0.8, 1));
        for (let k = 0; k < 60; k++) {
          Hp.renderDirty(0, 0, -1, -1);
          if (Hp.present(blue.buf, blue.n, 0, 0, 0) === 'presented') break;
          await new Promise((r) => setTimeout(r, 15));
        }
        const px = Hp.backendKind() === 'webgpu' ? await Hp.renderPixelsAsync() : Hp.renderPixels();
        const cpx = px ? pxAt(px.px, px.w, 32, 32) : null;
        const ok = preRc === 0 && badPreRc === 0 && badActiveRc === 0 && fatalCount === 0 && Hp.backendKind() === mode &&
          cpx !== null && nearRgba(cpx, [51, 102, 204, 255], 1);
        if (wP.__uncaptured.length) report.uncapturedErrors.push(...wP.__uncaptured);
        Hp.stop(); fP.remove();
        preInitResults.push({ mode, ok, preRc, badPreRc, badActiveRc, fatalCount, cpx });
      }

      // Part 2: Pending WebGPU state -> H.shaderCreate falls back to webgl2, returns 1, and runs without sync re-entry
      const fPend = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgpu');
      const wPend = fPend.contentWindow, Hpend = wPend.__mbhost;
      let pendFatal = 0, pendSyncOutside = 0;
      let inPendCreate = false;
      wPend.addEventListener('invar:fatal', () => { pendFatal++; });
      Hpend.setOutside(() => { if (inPendCreate) pendSyncOutside++; });
      Hpend.run('pending-fallback', () => {}, () => {}, () => {}, () => {}, () => {});
      const pendBefore = Hpend.backendKind();
      inPendCreate = true;
      const pendSc = Hpend.shaderCreate(1, 'vec4 invar_frag(vec2 uv) { return vec4(0.0, 1.0, 0.0, 1.0); }');
      inPendCreate = false;
      await Hpend.ready;
      const pendRun = Hpend.shaderRun(1, 10, 4, 4, new Float64Array(0), 0, new Int32Array(0), 0, 0);
      const pendBuf = new Uint8Array(4 * 4 * 4);
      Hpend.layerReadRgba(10, pendBuf);
      const pendPx = pxAt(pendBuf, 4, 2, 2);
      const pendOk = pendBefore === 'pending' && pendSc === 1 && pendSyncOutside === 0 && pendFatal === 0 &&
        Hpend.backendKind() === 'webgl2' && Hpend.backendInfo().fallbackReason === 'wgpu-custom-shader' &&
        pendRun === 1 && nearRgba(pendPx, [0, 255, 0, 255], 1);
      if (wPend.__uncaptured.length) report.uncapturedErrors.push(...wPend.__uncaptured);
      Hpend.stop(); fPend.remove();

      // Part 3: Active WebGPU state with offscreen layer 47 & in-flight layerReadStart -> H.shaderCreate falls back
      // to webgl2, compiles in same call, zero sync OUTSIDE_GPU_RESET/OUTSIDE_LAYER_READ re-entry;
      // shaderRun sampling missing pre-fallback layer 47 returns 0 (never binds standTex); recreating layer 47 on
      // WebGL2 then succeeds with exact green pixels; async events deliver OUTSIDE_GPU_RESET(id=1) & cancel.
      const fAct = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgpu');
      const wAct = fAct.contentWindow, Hact = wAct.__mbhost;
      let actFatal = 0, inActCreate = false;
      const syncEvents = [], asyncEvents = [];
      wAct.addEventListener('invar:fatal', () => { actFatal++; });
      Hact.setOutside((k, id, s) => {
        if (inActCreate) syncEvents.push([k, id, s]);
        else asyncEvents.push([k, id, s]);
      });
      await Hact.renderInitAsync(64, 64, 1);
      const greenL = pack(makeRect(0, 0, 8, 8, 0, 1, 0, 1));
      Hact.layerRender(47, 8, 8, 1, greenL.buf, greenL.n);
      const inflightReq = Hact.layerReadStart(47);
      inActCreate = true;
      const actSc = Hact.shaderCreate(445, 'vec4 invar_frag(vec2 uv) { return invar_tex0(uv); }');
      inActCreate = false;
      const missingRun = Hact.shaderRun(445, 48, 8, 8, new Float64Array(0), 0, new Int32Array([LAYER_TEX + 47]), 1, 0);
      Hact.layerRender(47, 8, 8, 1, greenL.buf, greenL.n);
      const actRun = Hact.shaderRun(445, 48, 8, 8, new Float64Array(0), 0, new Int32Array([LAYER_TEX + 47]), 1, 0);
      const actBuf = new Uint8Array(8 * 8 * 4);
      Hact.layerReadRgba(48, actBuf);
      const actPx = pxAt(actBuf, 8, 4, 4);
      await new Promise((r) => queueMicrotask(r));
      await new Promise((r) => setTimeout(r, 10));
      const sawAsyncReset = asyncEvents.some((e) => e[0] === 22 && e[1] === 1);
      const sawAsyncCancel = asyncEvents.some((e) => e[0] === 26 && e[1] === inflightReq && e[2] === -1);
      const actUncap = wAct.__uncaptured.length;
      if (actUncap) report.uncapturedErrors.push(...wAct.__uncaptured);
      const actOk = inflightReq > 0 && actSc === 1 && missingRun === 0 && actRun === 1 && actFatal === 0 && actUncap === 0 &&
        Hact.backendKind() === 'webgl2' && Hact.backendInfo().fallbackReason === 'wgpu-custom-shader' &&
        nearRgba(actPx, [0, 255, 0, 255], 1) && syncEvents.length === 0 && sawAsyncReset && sawAsyncCancel;
      Hact.stop(); fAct.remove();

      const pass = preInitResults.every((r) => r.ok) && pendOk && actOk;
      report.extras.push({ name: 'E14_custom_shader_fallback_no_sync_reentry', pass, diffPixels: pass ? 0 : 1, totalPixels: 1, maxDiff: pass ? 0 : 1, backend: 'webgl2(wgpu-custom-shader)' });
      if (!pass) { report.ok = false; report.errors.push('E14 failed: ' + JSON.stringify({ preInitResults, pendOk, pendBefore, pendSc, pendSyncOutside, pendFatal, pendRun, pendPx, actOk, inflightReq, actSc, missingRun, actRun, actPx, syncEvents, asyncEvents, actFatal, actUncap })); }
    }

    // E15: R9 P1 regression — adaptive glass & bare veil settling under continuous empty damage (renderDirty(0,0,0,0))
    // and disjoint partial damage (corner 8x8) must converge to quiet within ~27-35 frames and match WebGL2 (maxDiff <= 1).
    {
      const runAdaptiveDamageCase = async (disjointCorner) => {
        const fG = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgpu');
        const fL = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgl2');
        fG.style.width = W + 'px'; fG.style.height = Hh + 'px';
        fL.style.width = W + 'px'; fL.style.height = Hh + 'px';
        const wG = fG.contentWindow, Hg = wG.__mbhost;
        const wL = fL.contentWindow, Hl = wL.__mbhost;
        Object.defineProperty(wG, 'devicePixelRatio', { value: 2, configurable: true });
        Object.defineProperty(wL, 'devicePixelRatio', { value: 2, configurable: true });
        const cG = wG.document.getElementById('c');
        cG.style.width = W + 'px'; cG.style.height = Hh + 'px';
        const cL = wL.document.getElementById('c');
        cL.style.width = W + 'px'; cL.style.height = Hh + 'px';
        Hg.run('ad-dmg-gpu', () => {}, () => {}, () => {}, () => {}, () => {});
        Hl.run('ad-dmg-gl', () => {}, () => {}, () => {}, () => {}, () => {});
        await Hg.ready;
        await Hl.ready;
        const solid = new Uint8Array(16 * 16);
        solid.fill(255);
        Hg.atlasPut(0, 0, 16, 16, solid);
        Hl.atlasPut(0, 0, 16, 16, solid);
        const makeScene = (bgVal, cornerR) => {
          const bg = makeRect(0, 0, W, Hh, bgVal, bgVal, bgVal, 1);
          // Place frost/glass/bare at x,y >= 48 with blur=6 (reach=18px -> 48-18=30 > 8), and put corner AFTER bare
          // so disjoint corner updates at (0,0,8,8) never perturb frost/glass's backdrop hash.
          const frost = makeFrosted(48, 48, 72, 72, 12, { blur: 6, a: 0.25, tid: -8 });
          const glass = makeLiquid(52, 52, 28, 28, 10, { r: 1, g: 1, b: 1, a: 0.35, blur: 6, refract: 10, adapt: -1.0, tid: -9 });
          const bare = makeInst(84, 52, 32, 32, 7);
          bare[6] = 88;
          bare[8] = 0.1; bare[9] = 0.1; bare[10] = 0.1; bare[11] = 1;
          bare[12] = 0; bare[13] = 0; bare[14] = 16 / 4096; bare[15] = 16 / 4096;
          bare[21] = 100; bare[22] = 68; bare[23] = -(16 * 4096 + 16);
          const corner = makeRect(0, 0, 8, 8, cornerR, 0.2, 0.4, 1);
          return pack(bg, frost, glass, bare, corner);
        };
        const waitPres = async (H, buf, n) => {
          for (let k = 0; k < 80; k++) {
            H.renderDirty(0, 0, -1, -1);
            const st = H.present(buf, n, 0, 0, 0);
            if (st === 'presented' && !H.isShaderWaiting()) return true;
            await new Promise((r) => setTimeout(r, 15));
          }
          return false;
        };
        // Frame 1: dark backdrop (establishes initial adaptive state)
        const sDarkG = makeScene(0.04, 0.1), sDarkL = makeScene(0.04, 0.1);
        const f1G = await waitPres(Hg, sDarkG.buf, sDarkG.n);
        const f1L = await waitPres(Hl, sDarkL.buf, sDarkL.n);
        // Frame 2: flip backdrop black -> white (triggers AD_SETTLE_SEC=0.42s & VEIL_SETTLE_SEC=0.5s)
        wG.__stepClock(16); wL.__stepClock(16);
        const sWhiteG = makeScene(0.96, 0.1), sWhiteL = makeScene(0.96, 0.1);
        const f2G = await waitPres(Hg, sWhiteG.buf, sWhiteG.n);
        const f2L = await waitPres(Hl, sWhiteL.buf, sWhiteL.n);
        // Frames 3..42 (40 frames x 16ms = 640ms > 500ms): empty damage or disjoint corner damage
        let quietFrameG = -1, quietFrameL = -1;
        for (let f = 1; f <= 42; f++) {
          wG.__stepClock(16); wL.__stepClock(16);
          const cr = disjointCorner ? (0.1 + 0.02 * f) : 0.1;
          const sg = makeScene(0.96, cr), sl = makeScene(0.96, cr);
          if (disjointCorner) {
            Hg.renderDirty(0, 0, 8, 8);
            Hl.renderDirty(0, 0, 8, 8);
          } else {
            Hg.renderDirty(0, 0, 0, 0);
            Hl.renderDirty(0, 0, 0, 0);
          }
          const stG = Hg.present(sg.buf, sg.n, 0, 0, 0);
          const stL = Hl.present(sl.buf, sl.n, 0, 0, 0);
          if (stG === 'quiet' && quietFrameG < 0) quietFrameG = f;
          if (stL === 'quiet' && quietFrameL < 0) quietFrameL = f;
        }
        // Final empty-damage probe to confirm both backends have settled to 'quiet' (even after disjoint corner frames)
        wG.__stepClock(16); wL.__stepClock(16);
        const crFinal = disjointCorner ? (0.1 + 0.02 * 42) : 0.1;
        const sfG = makeScene(0.96, crFinal), sfL = makeScene(0.96, crFinal);
        Hg.renderDirty(0, 0, 0, 0); Hl.renderDirty(0, 0, 0, 0);
        const finalStG = Hg.present(sfG.buf, sfG.n, 0, 0, 0);
        const finalStL = Hl.present(sfL.buf, sfL.n, 0, 0, 0);
        // Synchronously read WebGL2 before awaiting WebGPU
        const pxL = Hl.renderPixels();
        const pxG = await Hg.renderPixelsAsync();
        const d = diffPixels(pxG, pxL);
        const veilPxG = pxG ? pxAt(pxG.px, pxG.w, 200, 136) : null;
        const veilPxL = pxL ? pxAt(pxL.px, pxL.w, 200, 136) : null;
        const uncap = wG.__uncaptured.length;
        if (uncap) report.uncapturedErrors.push(...wG.__uncaptured);
        const backendG = Hg.backendKind();
        Hg.stop(); fG.remove();
        Hl.stop(); fL.remove();
        const settledInRange = disjointCorner
          ? (finalStG === 'quiet' && finalStL === 'quiet')
          : (quietFrameG >= 25 && quietFrameG <= 38 && quietFrameL >= 25 && quietFrameL <= 38 && finalStG === 'quiet' && finalStL === 'quiet');
        const ok = f1G && f1L && f2G && f2L && backendG === 'webgpu' && uncap === 0 &&
          settledInRange && d.maxDiff <= 1 && veilPxG !== null && veilPxG[0] < 80;
        return { ok, disjointCorner, quietFrameG, quietFrameL, finalStG, finalStL, d, veilPxG, veilPxL, backendG, uncap };
      };
      const resEmpty = await runAdaptiveDamageCase(false);
      const resDisjoint = await runAdaptiveDamageCase(true);
      const pass = resEmpty.ok && resDisjoint.ok;
      report.extras.push({ name: 'E15_adaptive_settle_empty_and_disjoint_damage', pass, diffPixels: resEmpty.d.diffPixels + resDisjoint.d.diffPixels, totalPixels: resEmpty.d.totalPixels + resDisjoint.d.totalPixels, maxDiff: Math.max(resEmpty.d.maxDiff, resDisjoint.d.maxDiff), backend: 'webgpu' });
      if (!pass) { report.ok = false; report.errors.push('E15 failed: ' + JSON.stringify({ resEmpty, resDisjoint })); }
    }

    // E16: glyph straddling the straight edge of a rounded clip (a_clip wider than a_rclip, rc > 0, rs = 1).
    // plainClip() returns true away from corners, so WebGPU must require strict containment inside a_rclip
    // before routing to WGPU_GLYPH_WGSL / SHORT_CLIP=true; otherwise pixels leak outside a_rclip.
    {
      const solid16 = new Uint8Array(16 * 16 * 4);
      solid16.fill(255);
      Hgpu.atlasPut(0, 0, 16, 16, solid16);
      Hgl.atlasPut(0, 0, 16, 16, solid16);
      const makeClippedGlyph = (x, y, w, h, r, gCol, bCol) => {
        const g = makeInst(x, y, w, h, 1);
        g[8] = r; g[9] = gCol; g[10] = bCol; g[11] = 1;
        g[12] = 0; g[13] = 0; g[14] = 16; g[15] = 16;
        g[16] = 0; g[17] = 0; g[18] = W; g[19] = Hh;
        g[24] = 12; g[25] = 12; g[26] = 12; g[27] = 12;
        g[28] = 1; g[29] = 1; g[30] = 1; g[31] = 1;
        g[60] = 10; g[61] = 30; g[62] = 118; g[63] = 118;
        return g;
      };
      const gEdge = makeClippedGlyph(50, 20, 20, 24, 0.9, 0.15, 0.15);
      const gInside = makeClippedGlyph(50, 56, 20, 20, 0.15, 0.2, 0.85);
      const s = pack(makeRect(0, 0, W, Hh, 0.96, 0.96, 0.98, 1), gEdge, gInside);
      Hgl.present(s.buf, s.n, 0, 0, 0);
      const pxL = Hgl.renderPixels();
      Hgpu.present(s.buf, s.n, 0, 0, 0);
      const pxG = await Hgpu.renderPixelsAsync();
      const d = diffPixels(pxG, pxL);
      const pxAbove = pxG ? pxAt(pxG.px, pxG.w, 60 * 2, 24 * 2) : null;
      const pxEdgeIn = pxG ? pxAt(pxG.px, pxG.w, 60 * 2, 36 * 2) : null;
      const pxCtrl = pxG ? pxAt(pxG.px, pxG.w, 60 * 2, 66 * 2) : null;
      const clippedOk = !!pxAbove && pxAbove[0] > 230 && pxAbove[1] > 230 && pxAbove[2] > 230;
      const redOk = !!pxEdgeIn && pxEdgeIn[0] > 200 && pxEdgeIn[1] < 60 && pxEdgeIn[2] < 60;
      const blueOk = !!pxCtrl && pxCtrl[2] > 180 && pxCtrl[0] < 60;
      const pass = d.diffPixels === 0 && clippedOk && redOk && blueOk && Hgpu.backendKind() === 'webgpu';
      report.extras.push({ name: 'E16_glyph_on_rclip_straight_edge', pass, diffPixels: d.diffPixels, totalPixels: d.totalPixels, maxDiff: d.maxDiff, backend: Hgpu.backendKind() });
      if (!pass) { report.ok = false; report.errors.push('E16 failed: ' + JSON.stringify({ d, pxAbove, pxEdgeIn, pxCtrl })); }
    }

    // E17: PR7 rounded solid cards (uniform, 4-corner, negative circular, translucent non-integer, plain-clipped) +
    //      real H.run (rendering=false) repeated directSwap -> partial dirty -> scrollShift parity vs cold WebGL2.
    {
      const W = 128, Hh = 128;
      const makeCard = (x, y, w, h, r, g, b, a, rr, clip = null) => {
        const it = makeRect(x, y, w, h, r, g, b, a);
        it[36] = rr[0]; it[37] = rr[1]; it[38] = rr[2]; it[39] = rr[3];
        if (clip) { it[16] = clip[0]; it[17] = clip[1]; it[18] = clip[2]; it[19] = clip[3]; }
        return it;
      };
      const s0 = pack(
        makeRect(0, 0, W, Hh, 0.95, 0.96, 0.98, 1),
        makeCard(10.35, 10.25, 48, 36, 0.18, 0.45, 0.88, 0.9333, [12, 12, 12, 12]),
        makeCard(68, 10, 48, 36, 0.85, 0.28, 0.36, 0.88, [4, 14, 8, 18]),
        makeCard(10, 58, 48, 36, 0.22, 0.68, 0.42, 1, [-10, -10, -10, -10]),
        makeCard(68, 58, 48, 36, 0.55, 0.32, 0.78, 1, [16, 16, 16, 16], [76, 62, 108, 88])
      );
      const s1 = pack(
        makeRect(0, 0, W, Hh, 0.95, 0.96, 0.98, 1),
        makeCard(10.35, 10.25, 48, 36, 0.92, 0.52, 0.14, 0.9333, [12, 12, 12, 12]),
        makeCard(68, 10, 48, 36, 0.85, 0.28, 0.36, 0.88, [4, 14, 8, 18]),
        makeCard(10, 58, 48, 36, 0.22, 0.68, 0.42, 1, [-10, -10, -10, -10]),
        makeCard(68, 58, 48, 36, 0.55, 0.32, 0.78, 1, [16, 16, 16, 16], [76, 62, 108, 88])
      );
      const s2 = pack(
        makeRect(0, 0, W, Hh, 0.95, 0.96, 0.98, 1),
        makeCard(10.35, 22.25, 48, 36, 0.92, 0.52, 0.14, 0.9333, [12, 12, 12, 12]),
        makeCard(68, 22, 48, 36, 0.85, 0.28, 0.36, 0.88, [4, 14, 8, 18]),
        makeCard(10, 70, 48, 36, 0.22, 0.68, 0.42, 1, [-10, -10, -10, -10]),
        makeCard(68, 70, 48, 36, 0.55, 0.32, 0.78, 1, [16, 16, 16, 16], [76, 74, 108, 100])
      );
      // Use a dedicated H.run iframe (rendering=false) to exercise true directSwap -> directSwap -> partial -> scrollShift
      const fLive = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgpu');
      fLive.style.width = W + 'px'; fLive.style.height = Hh + 'px';
      const wLive = fLive.contentWindow;
      const liveDpr = wLive.devicePixelRatio || 1;
      const cLive = wLive.document.getElementById('c');
      cLive.style.width = W + 'px'; cLive.style.height = Hh + 'px';
      const Hlive = wLive.__mbhost;
      let directSwapFrames = 0;
      const origGetCur = wLive.GPUCanvasContext.prototype.getCurrentTexture;
      const origBeginRP = wLive.GPUCommandEncoder.prototype.beginRenderPass;
      const swapViews = new WeakSet();
      const frameTargets = [];
      let curFramePasses = null;
      wLive.GPUCanvasContext.prototype.getCurrentTexture = function() {
        const tex = origGetCur.call(this);
        if (tex && !tex.__e17Wrapped) {
          tex.__e17Wrapped = true;
          const origCV = tex.createView.bind(tex);
          tex.createView = (...a) => { const v = origCV(...a); swapViews.add(v); return v; };
        }
        return tex;
      };
      wLive.GPUCommandEncoder.prototype.beginRenderPass = function(desc) {
        if (curFramePasses && desc && desc.colorAttachments && desc.colorAttachments[0]) {
          curFramePasses.push(swapViews.has(desc.colorAttachments[0].view) ? 'swap' : 'offscreen');
        }
        return origBeginRP.call(this, desc);
      };
      let step = 0;
      let doneLive;
      const liveP = new Promise((r) => { doneLive = r; });
      Hlive.run('e17-live', () => {
        if (step === 0) {
          // Frame 0: whole frame -> directSwap #1 (1 pass directly to swap, 0 offscreen/blit passes)
          curFramePasses = [];
          const r0 = Hlive.present(s0.buf, s0.n, 0.95, 0.96, 0.98);
          if (r0 !== 'deferred') { frameTargets.push(curFramePasses); directSwapFrames++; step = 1; Hlive.requestFrame(); }
          curFramePasses = null;
        } else if (step === 1) {
          // Frame 1: whole frame -> directSwap #2 (1 pass directly to swap, 0 offscreen/blit passes)
          curFramePasses = [];
          Hlive.renderDirty(0, 0, -1, -1);
          const r1 = Hlive.present(s0.buf, s0.n, 0.95, 0.96, 0.98);
          if (r1 !== 'deferred') { frameTargets.push(curFramePasses); directSwapFrames++; step = 2; Hlive.requestFrame(); }
          curFramePasses = null;
        } else if (step === 2) {
          // Frame 2: partial dirty -> materializes cv + blit to swap
          curFramePasses = [];
          Hlive.renderDirty(8, 8, 52, 40);
          Hlive.present(s1.buf, s1.n, 0.95, 0.96, 0.98);
          frameTargets.push(curFramePasses);
          curFramePasses = null;
          step = 3; Hlive.requestFrame();
        } else if (step === 3) {
          // Frame 3: scroll shift down by +12pt (+12*liveDpr px)
          curFramePasses = [];
          Hlive.renderScrollShift(0, 0, W, Hh, 0, Math.round(12 * liveDpr));
          Hlive.renderDirty(0, 0, W, 14);
          Hlive.present(s2.buf, s2.n, 0.95, 0.96, 0.98);
          frameTargets.push(curFramePasses);
          curFramePasses = null;
          step = 4; doneLive();
        }
      }, () => {}, () => {}, () => {}, () => {});
      await Hlive.ready;
      await Promise.race([liveP, new Promise((_, rej) => setTimeout(() => rej(new Error('E17 live timeout')), 8000))]);
      const pxG = await Hlive.renderPixelsAsync();
      wLive.GPUCanvasContext.prototype.getCurrentTexture = origGetCur;
      wLive.GPUCommandEncoder.prototype.beginRenderPass = origBeginRP;
      const liveBackend = Hlive.backendKind();
      Hlive.stop();
      fLive.remove();

      await Hgl.renderInitAsync(W, Hh, liveDpr);
      Hgl.present(s2.buf, s2.n, 0.95, 0.96, 0.98);
      const pxL = Hgl.renderPixels();
      const d = diffPixels(pxG, pxL);
      const f0Direct = frameTargets[0] && frameTargets[0].length === 1 && frameTargets[0][0] === 'swap';
      const f1Direct = frameTargets[1] && frameTargets[1].length === 1 && frameTargets[1][0] === 'swap';
      // Frame 3 is shown straight from the kept canvas: drawn on the swap texture alone (E28: what it shows).
      const f3Direct = frameTargets[3] && frameTargets[3].length > 0 && frameTargets[3].every((t) => t === 'swap');
      const pass = directSwapFrames === 2 && f0Direct && f1Direct && f3Direct && d.maxDiff <= 1 && d.diffPixels === 0 && liveBackend === 'webgpu';
      report.extras.push({ name: 'E17_pr7_rounded_card_directswap_partial_shift', pass, diffPixels: d.diffPixels, totalPixels: d.totalPixels, maxDiff: d.maxDiff, backend: liveBackend });
      if (!pass) { report.ok = false; report.errors.push('E17 failed: ' + JSON.stringify({ directSwapFrames, frameTargets, ...d })); }
    }

    // E18: PR9 P1-3 — POP_BLUR_LAYER (kind=14/15) shrinking from large to smaller near right/bottom edge
    //      verifies 2-texel clearBorder prevents stale blPy bleed in Catmull-Rom 4x4 bicubic upsampling.
    {
      await Hgl.renderInitAsync(W, Hh, 2);
      const pushBig = makeInst(4, 4, 118, 118, 14); pushBig[7] = 6.0;
      const popBig = makeInst(4, 4, 118, 118, 15); popBig[11] = 1.0;
      const bigScene = pack(
        makeRect(0, 0, W, Hh, 0.05, 0.06, 0.08, 1),
        pushBig, makeRect(8, 8, 110, 110, 1.0, 0.95, 0.1, 1, 0), popBig
      );
      await presentGpu(Hgpu, bigScene.buf, bigScene.n, 0.05, 0.06, 0.08);
      presentGl(Hgl, bigScene.buf, bigScene.n, 0.05, 0.06, 0.08);

      const pushSmall = makeInst(58, 58, 42, 42, 14); pushSmall[7] = 6.0;
      const popSmall = makeInst(58, 58, 42, 42, 15); popSmall[11] = 1.0;
      const smallScene = pack(
        makeRect(0, 0, W, Hh, 0.05, 0.06, 0.08, 1),
        pushSmall, makeRect(62, 62, 34, 34, 0.1, 0.3, 0.95, 1, 6), popSmall
      );
      const pxG = await presentGpu(Hgpu, smallScene.buf, smallScene.n, 0.05, 0.06, 0.08);
      const pxL = presentGl(Hgl, smallScene.buf, smallScene.n, 0.05, 0.06, 0.08);
      const d = diffPixels(pxG, pxL);
      const pass = d.maxDiff <= 1 && Hgpu.backendKind() === 'webgpu';
      report.extras.push({ name: 'E18_blur_layer_shrink_right_bottom_border', pass, diffPixels: d.diffPixels, totalPixels: d.totalPixels, maxDiff: d.maxDiff, backend: Hgpu.backendKind() });
      if (!pass) { report.ok = false; report.errors.push('E18 failed: ' + JSON.stringify(d)); }
    }

    // E19: PR10 Stage 3 — >= 2048 mixed primitives (shadows, borders, rotated, nested inst.clip,
    //      semi-transparent overlapping Z-order, 1px boundary nodes, ~85% offscreen/clipped)
    //      verified against both WebGL2 and WebGPU with INVAR_WEB_GPU_DRIVEN=0 (0 false-cull, exact Z-order,
    //      and asserts compute cull dispatchWorkgroups + drawIndirect actually engaged).
    {
      await Hgl.renderInitAsync(W, Hh, 2);
      const items = [];
      // Batch 1 (>= 1024): 1100 offscreen/clipped drop shadows + 65 visible drop shadows (kind=2)
      for (let i = 0; i < 1100; i++) {
        const sh = makeInst(i % 2 === 0 ? W + 60 + (i % 80) * 10 : 20, i % 2 === 0 ? Hh + 60 : 20, 40, 40, 2);
        sh[4] = 8; sh[7] = 6; sh[8] = 0; sh[9] = 0; sh[10] = 0; sh[11] = 0.5;
        if (i % 2 === 1) { sh[16] = 50; sh[17] = 50; sh[18] = 40; sh[19] = 40; } // empty clip
        items.push(sh);
      }
      for (let i = 0; i < 65; i++) {
        const col = i % 10;
        const row = (i / 10) | 0;
        const sh = makeInst(8 + col * 12, 10 + (row % 8) * 14, 22, 16, 2);
        sh[4] = 5; sh[7] = 3.5; sh[8] = 0; sh[9] = 0; sh[10] = 0; sh[11] = 0.25;
        sh[36] = sh[37] = sh[38] = sh[39] = 5;
        items.push(sh);
      }
      // Batch 2 (>= 1024): 1200 offscreen/clip-rejected + 1px boundary + 195 visible mixed (bordered, rotated, nested clip, Z-order)
      for (let i = 0; i < 1200; i++) {
        if (i % 2 === 0) {
          items.push(makeRect(W + 40 + (i % 100) * 12, Hh + 40 + Math.floor(i / 100) * 12, 24, 18, 0.9, 0.1, 0.1, 1, 4));
        } else {
          const r = makeRect(10 + (i % 20) * 4, 10 + (i % 15) * 4, 20, 20, 0.9, 0.9, 0.1, 1, 4);
          r[16] = 200; r[17] = 200; r[18] = 220; r[19] = 220;
          items.push(r);
        }
      }
      // 1px viewport boundary nodes (must NOT be false-culled!)
      items.push(makeRect(-19, 10, 20, 40, 1.0, 0.2, 0.2, 1, 0));       // 1px inside left edge
      items.push(makeRect(W - 1, 10, 20, 40, 0.2, 1.0, 0.2, 1, 0));    // 1px inside right edge
      items.push(makeRect(40, -19, 40, 20, 0.2, 0.4, 1.0, 1, 0));      // 1px inside top edge
      items.push(makeRect(40, Hh - 1, 40, 20, 1.0, 0.8, 0.1, 1, 0));   // 1px inside bottom edge
      for (let i = 0; i < 195; i++) {
        const col = i % 10;
        const row = (i / 10) | 0;
        const x = 8 + col * 12;
        const y = 8 + (row % 8) * 14;
        if (i % 3 === 0) {
          const card = makeRect(x, y, 24, 18, 0.2 + (col / 15), 0.35, 0.75 - (col / 20), 0.72, 6);
          card[6] = 1.5; card[12] = 0.95; card[13] = 0.95; card[14] = 0.98; card[15] = 0.85;
          card[16] = 6; card[17] = 6; card[18] = W - 6; card[19] = Hh - 6;
          items.push(card);
        } else if (i % 3 === 1) {
          const rot = makeRect(x + 4, y + 4, 18, 12, 0.9 - (col / 15), 0.25 + (row % 5) * 0.12, 0.4, 0.55, 3);
          rot[32] = 0.45; rot[33] = x + 13; rot[34] = y + 10;
          items.push(rot);
        } else {
          items.push(makeRect(x + 2, y + 2, 20, 14, 0.15, 0.75 - (row % 6) * 0.08, 0.55 + (col / 25), 0.48, 4));
        }
      }
      const bigMixed = pack(...items);

      let cullDispatches = 0;
      let indirectDraws = 0;
      const origDisp = wGpu.GPUComputePassEncoder.prototype.dispatchWorkgroups;
      const origDiRp = wGpu.GPURenderPassEncoder.prototype.drawIndirect;
      const origDiRb = wGpu.GPURenderBundleEncoder.prototype.drawIndirect;
      wGpu.GPUComputePassEncoder.prototype.dispatchWorkgroups = function(...a) { cullDispatches++; return origDisp.apply(this, a); };
      wGpu.GPURenderPassEncoder.prototype.drawIndirect = function(...a) { indirectDraws++; return origDiRp.apply(this, a); };
      wGpu.GPURenderBundleEncoder.prototype.drawIndirect = function(...a) { indirectDraws++; return origDiRb.apply(this, a); };

      // Warm up Hgpu so async compute cull & cull render pipelines finish compiling and engage
      let pxG = null;
      for (let k = 0; k < 8; k++) {
        pxG = await presentGpu(Hgpu, bigMixed.buf, bigMixed.n, 0.07, 0.08, 0.10);
        if (cullDispatches >= 3 && indirectDraws >= 1) break;
        await new Promise((r) => setTimeout(r, 25));
      }
      wGpu.GPUComputePassEncoder.prototype.dispatchWorkgroups = origDisp;
      wGpu.GPURenderPassEncoder.prototype.drawIndirect = origDiRp;
      wGpu.GPURenderBundleEncoder.prototype.drawIndirect = origDiRb;
      const pxL = presentGl(Hgl, bigMixed.buf, bigMixed.n, 0.07, 0.08, 0.10);

      // Also compare against WebGPU with INVAR_WEB_GPU_DRIVEN=0 in an isolated iframe
      const fOff = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgpu&INVAR_WEB_GPU_DRIVEN=0');
      const wOff = fOff.contentWindow;
      const Hoff = wOff.__mbhost;
      await Hoff.renderInitAsync(W, Hh, 2);
      const pxOff = await presentGpu(Hoff, bigMixed.buf, bigMixed.n, 0.07, 0.08, 0.10);
      const offBackend = Hoff.backendKind();
      const offUncap = wOff.__uncaptured.length;
      Hoff.stop();
      fOff.remove();

      const dGl = diffPixels(pxG, pxL);
      const dOff = diffPixels(pxG, pxOff);
      const pass = cullDispatches >= 3 && indirectDraws >= 1 && dGl.maxDiff <= 1 && dOff.maxDiff <= 1 && Hgpu.backendKind() === 'webgpu' && offBackend === 'webgpu' && offUncap === 0;
      report.extras.push({ name: 'E19_stage3_compute_cull_2048_mixed_parity', pass, diffPixels: Math.max(dGl.diffPixels, dOff.diffPixels), totalPixels: dGl.totalPixels, maxDiff: Math.max(dGl.maxDiff, dOff.maxDiff), backend: Hgpu.backendKind() });
      if (!pass) { report.ok = false; report.errors.push('E19 failed: ' + JSON.stringify({ cullDispatches, indirectDraws, dGl, dOff, offBackend, offUncap })); }
    }

    // E20: PR10 Stage 3 — GPURenderBundle reuse + 1-node local update (must reflect new color, zero stale replay)
    {
      const fBun = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgpu');
      const wBun = fBun.contentWindow;
      const Hbun = wBun.__mbhost;
      let executeBundlesCalls = 0;
      const origExB = wBun.GPURenderPassEncoder.prototype.executeBundles;
      wBun.GPURenderPassEncoder.prototype.executeBundles = function(bundles) {
        executeBundlesCalls += bundles ? bundles.length : 0;
        return origExB.call(this, bundles);
      };
      const items = [];
      for (let i = 0; i < 64; i++) {
        items.push(makeRect((i % 8) * 16 + 2, Math.floor(i / 8) * 16 + 2, 12, 12, 0.15, 0.35, 0.75, 1, 3));
      }
      const s = pack(...items);
      let step = 0;
      let doneBun;
      const bunP = new Promise((r) => { doneBun = r; });
      Hbun.run('e20-bundle', () => {
        if (step === 0) {
          const st0 = Hbun.present(s.buf, s.n, 0.08, 0.09, 0.11);
          if (st0 === 'presented' || st0 === 'pending-scope') { step = 1; Hbun.requestFrame(); }
          else Hbun.requestFrame();
        } else if (step === 1) {
          // Validated solid frame -> records & executes GPURenderBundle
          Hbun.present(s.buf, s.n, 0.08, 0.09, 0.11);
          step = 2;
          Hbun.requestFrame();
        } else if (step === 2) {
          // Mutate 1 node (index 9) from blue to bright red -> hits cached bundle + <=256B incremental upload
          s.buf[9 * 64 + 8] = 0.98;
          s.buf[9 * 64 + 9] = 0.12;
          s.buf[9 * 64 + 10] = 0.08;
          Hbun.present(s.buf, s.n, 0.08, 0.09, 0.11);
          step = 3;
          doneBun();
        }
      }, () => {}, () => {}, () => {}, () => {});
      await Hbun.ready;
      await Promise.race([bunP, new Promise((_, rej) => setTimeout(() => rej(new Error('E20 timeout')), 8000))]);
      const pxG = await Hbun.renderPixelsAsync();
      wBun.GPURenderPassEncoder.prototype.executeBundles = origExB;
      const bunBackend = Hbun.backendKind();
      const bunUncap = wBun.__uncaptured.length;
      const bunW = wBun.document.getElementById('c').width;
      const bunH = wBun.document.getElementById('c').height;
      const bunDpr = wBun.devicePixelRatio || 1;
      Hbun.stop();
      fBun.remove();

      await Hgl.renderInitAsync(Math.round(bunW / bunDpr), Math.round(bunH / bunDpr), bunDpr);
      Hgl.present(s.buf, s.n, 0.08, 0.09, 0.11);
      const pxL = Hgl.renderPixels();
      const d = diffPixels(pxG, pxL);
      const pass = executeBundlesCalls >= 2 && d.maxDiff <= 1 && bunBackend === 'webgpu' && bunUncap === 0;
      report.extras.push({ name: 'E20_stage3_render_bundle_reuse_and_local_update', pass, diffPixels: d.diffPixels, totalPixels: d.totalPixels, maxDiff: d.maxDiff, backend: bunBackend });
      if (!pass) { report.ok = false; report.errors.push('E20 failed: ' + JSON.stringify({ executeBundlesCalls, bunBackend, bunUncap, ...d })); }
    }

    // E21: PR10 R2 — rotated local clip (rot.w == 0) in single 1025-instance compute-culled batch
    //      All 1025 instances share rotated basic batch (0..1023 offscreen, 1024 visible target);
    //      verifies cull UBO range covers target index 1024 ([0, 1025)) and exact 0-diff vs WebGL2.
    {
      await Hgl.renderInitAsync(W, Hh, 2);
      const target = makeRect(84, 54, 24, 20, 0.15, 0.88, 0.35, 1, 4);
      target[16] = 80; target[17] = 50; target[18] = 112; target[19] = 78;
      target[32] = Math.PI * 0.5; target[33] = 64; target[34] = 64; target[35] = 0;
      const filler = target.slice();
      filler[0] = 300; filler[1] = 300;
      const items = [];
      for (let i = 0; i < 1024; i++) items.push(filler);
      items.push(target);
      const s = pack(...items);

      let cullDispatches = 0;
      let indirectDraws = 0;
      const cullRanges = [];
      const origDisp = wGpu.GPUComputePassEncoder.prototype.dispatchWorkgroups;
      const origDiRp = wGpu.GPURenderPassEncoder.prototype.drawIndirect;
      const origDiRb = wGpu.GPURenderBundleEncoder.prototype.drawIndirect;
      const origWb = wGpu.GPUQueue.prototype.writeBuffer;
      wGpu.GPUComputePassEncoder.prototype.dispatchWorkgroups = function(...a) { cullDispatches++; return origDisp.apply(this, a); };
      wGpu.GPURenderPassEncoder.prototype.drawIndirect = function(...a) { indirectDraws++; return origDiRp.apply(this, a); };
      wGpu.GPURenderBundleEncoder.prototype.drawIndirect = function(...a) { indirectDraws++; return origDiRb.apply(this, a); };
      wGpu.GPUQueue.prototype.writeBuffer = function(buf, off, data, dataOff, size) {
        if (data instanceof wGpu.Uint32Array && data.length >= 64 && data[1] >= 1024 && data[1] <= 65536 && data[2] === Math.ceil(data[1] / 256)) {
          for (let i = 0; i < data.length; i += 64) cullRanges.push([data[i], data[i + 1]]);
        }
        return origWb.apply(this, arguments);
      };
      let pxG = null;
      for (let k = 0; k < 8; k++) {
        cullRanges.length = 0;
        pxG = await presentGpu(Hgpu, s.buf, s.n, 0.06, 0.07, 0.09);
        if (cullDispatches >= 3 && indirectDraws >= 1 && cullRanges.some(([fi, cnt]) => fi <= 1024 && fi + cnt > 1024)) break;
        await new Promise((r) => setTimeout(r, 20));
      }
      wGpu.GPUComputePassEncoder.prototype.dispatchWorkgroups = origDisp;
      wGpu.GPURenderPassEncoder.prototype.drawIndirect = origDiRp;
      wGpu.GPURenderBundleEncoder.prototype.drawIndirect = origDiRb;
      wGpu.GPUQueue.prototype.writeBuffer = origWb;
      const pxL = presentGl(Hgl, s.buf, s.n, 0.06, 0.07, 0.09);
      const d = diffPixels(pxG, pxL);
      const targetCovered = cullRanges.some(([fi, cnt]) => fi <= 1024 && fi + cnt > 1024);
      const pass = cullDispatches >= 3 && indirectDraws >= 1 && targetCovered && d.maxDiff <= 1 && Hgpu.backendKind() === 'webgpu';
      report.extras.push({ name: 'E21_stage3_cull_rotated_local_clip_parity', pass, diffPixels: d.diffPixels, totalPixels: d.totalPixels, maxDiff: d.maxDiff, backend: Hgpu.backendKind(), cullRanges });
      if (!pass) { report.ok = false; report.errors.push('E21 failed: ' + JSON.stringify({ cullDispatches, indirectDraws, targetCovered, cullRanges, ...d })); }
    }

    // E22: PR10 R2 — inverted rect.zw (< 0) rotated glyph (1025 same-batch kind=1) + negative-sigma kind=2 shadow (1025 same-batch kind=2)
    //      Verifies cull UBO covers target index 1024 for both batches, physical pixel (0, 128) renders [255,0,0,255], and 0-diff vs WebGL2.
    {
      await Hgl.renderInitAsync(W, Hh, 2);
      const whiteAtlas = new Uint8Array(16 * 16 * 4).fill(255);
      Hgpu.atlasPut(0, 0, 16, 16, whiteAtlas);
      Hgl.atlasPut(0, 0, 16, 16, whiteAtlas);

      // Sub-batch A: 1025 rotated kind=1 glyphs (0..1023 offscreen, 1024 inverted rect (0.31, 64.25, -16, -16) rotated -pi/4)
      const negGlyph = makeInst(0.31, 64.25, -16, -16, 1);
      negGlyph[8] = 1; negGlyph[9] = 0; negGlyph[10] = 0; negGlyph[11] = 1;
      negGlyph[12] = 0; negGlyph[13] = 0; negGlyph[14] = 16; negGlyph[15] = 16;
      negGlyph[32] = -Math.PI * 0.25; negGlyph[33] = 0.31; negGlyph[34] = 64.25; negGlyph[35] = 1;
      const blankGlyph = negGlyph.slice();
      blankGlyph[0] = -400;

      // Sub-batch B: 1025 kind=2 negative-sigma shadows (0..1023 offscreen, 1024 visible at (30, 30, 50, 40), p.w = -5.0)
      const visSh = makeInst(30, 30, 50, 40, 2);
      visSh[4] = 6; visSh[7] = -5.0; visSh[8] = 0; visSh[9] = 0; visSh[10] = 0; visSh[11] = 0.45;
      visSh[36] = visSh[37] = visSh[38] = visSh[39] = 6;
      const offSh = visSh.slice();
      offSh[0] = W + 200; offSh[1] = Hh + 200;

      const items = [];
      for (let i = 0; i < 1024; i++) items.push(offSh);
      items.push(visSh);       // index 1024
      for (let i = 0; i < 1024; i++) items.push(blankGlyph);
      items.push(negGlyph);    // index 2049
      const s = pack(...items);

      let cullDispatches = 0;
      let indirectDraws = 0;
      const cullRanges = [];
      const origDisp = wGpu.GPUComputePassEncoder.prototype.dispatchWorkgroups;
      const origDiRp = wGpu.GPURenderPassEncoder.prototype.drawIndirect;
      const origDiRb = wGpu.GPURenderBundleEncoder.prototype.drawIndirect;
      const origWb = wGpu.GPUQueue.prototype.writeBuffer;
      wGpu.GPUComputePassEncoder.prototype.dispatchWorkgroups = function(...a) { cullDispatches++; return origDisp.apply(this, a); };
      wGpu.GPURenderPassEncoder.prototype.drawIndirect = function(...a) { indirectDraws++; return origDiRp.apply(this, a); };
      wGpu.GPURenderBundleEncoder.prototype.drawIndirect = function(...a) { indirectDraws++; return origDiRb.apply(this, a); };
      wGpu.GPUQueue.prototype.writeBuffer = function(buf, off, data, dataOff, size) {
        if (data instanceof wGpu.Uint32Array && data.length >= 64 && data[1] >= 1024 && data[1] <= 65536 && data[2] === Math.ceil(data[1] / 256)) {
          for (let i = 0; i < data.length; i += 64) cullRanges.push([data[i], data[i + 1]]);
        }
        return origWb.apply(this, arguments);
      };
      let pxG = null;
      const bothCovered = () =>
        cullRanges.some(([fi, cnt]) => fi <= 1024 && fi + cnt > 1024) &&
        cullRanges.some(([fi, cnt]) => fi <= 2049 && fi + cnt > 2049);
      for (let k = 0; k < 8; k++) {
        cullRanges.length = 0;
        pxG = await presentGpu(Hgpu, s.buf, s.n, 0.85, 0.88, 0.92);
        if (cullDispatches >= 6 && indirectDraws >= 2 && bothCovered()) break;
        await new Promise((r) => setTimeout(r, 20));
      }
      wGpu.GPUComputePassEncoder.prototype.dispatchWorkgroups = origDisp;
      wGpu.GPURenderPassEncoder.prototype.drawIndirect = origDiRp;
      wGpu.GPURenderBundleEncoder.prototype.drawIndirect = origDiRb;
      wGpu.GPUQueue.prototype.writeBuffer = origWb;
      const pxL = presentGl(Hgl, s.buf, s.n, 0.85, 0.88, 0.92);
      const d = diffPixels(pxG, pxL);
      const p0128 = pxG ? [pxG.px[(128 * pxG.w + 0) * 4], pxG.px[(128 * pxG.w + 0) * 4 + 1], pxG.px[(128 * pxG.w + 0) * 4 + 2], pxG.px[(128 * pxG.w + 0) * 4 + 3]] : null;
      const edgePxOk = !!p0128 && p0128[0] === 255 && p0128[1] === 0 && p0128[2] === 0 && p0128[3] === 255;
      const targetsCovered = bothCovered();
      const pass = cullDispatches >= 6 && indirectDraws >= 2 && targetsCovered && edgePxOk && d.maxDiff <= 1 && Hgpu.backendKind() === 'webgpu';
      report.extras.push({ name: 'E22_stage3_cull_negative_rect_and_shadow_parity', pass, diffPixels: d.diffPixels, totalPixels: d.totalPixels, maxDiff: d.maxDiff, backend: Hgpu.backendKind(), cullRanges, p0128 });
      if (!pass) { report.ok = false; report.errors.push('E22 failed: ' + JSON.stringify({ cullDispatches, indirectDraws, targetsCovered, edgePxOk, p0128, cullRanges, ...d })); }
    }

    // E23: PR10 R2 — bare adaptive text (kind=7) after dropping glass over white background (hasVeil guard)
    {
      await Hgl.renderInitAsync(W, Hh, 2);
      const bg = makeRect(0, 0, W, Hh, 0.98, 0.98, 0.99, 1, 0);
      const fg = makeInst(12, 12, 104, 104, 5);
      fg[4] = 14; fg[6] = 1.1; fg[7] = 10; fg[8] = 0.05; fg[9] = 0.05; fg[10] = 0.08; fg[11] = 0.7;
      fg[15] = 1; fg[20] = -1; fg[36] = fg[37] = fg[38] = fg[39] = 14;
      const bare = makeInst(24, 48, 80, 24, 7);
      bare[6] = 1.0; bare[8] = 0.95; bare[9] = 0.95; bare[10] = 0.95; bare[11] = 1.0;
      bare[12] = 0; bare[13] = 0; bare[14] = 16; bare[15] = 16;
      bare[21] = 64; bare[22] = 60; bare[23] = -1.0;

      const withGlass = pack(bg, fg, bare);
      for (let k = 0; k < 2; k++) {
        await presentGpu(Hgpu, withGlass.buf, withGlass.n, 0.98, 0.98, 0.99);
        presentGl(Hgl, withGlass.buf, withGlass.n, 0.98, 0.98, 0.99);
      }
      // Drop glass -> bare text over white background must adapt to dark ink (identical to WebGL2)
      const withoutGlass = pack(bg, bare);
      const pxG = await presentGpu(Hgpu, withoutGlass.buf, withoutGlass.n, 0.98, 0.98, 0.99);
      const pxL = presentGl(Hgl, withoutGlass.buf, withoutGlass.n, 0.98, 0.98, 0.99);
      const d = diffPixels(pxG, pxL);
      const pass = d.maxDiff <= 1 && Hgpu.backendKind() === 'webgpu';
      report.extras.push({ name: 'E23_stage3_bare_text_drop_glass_parity', pass, diffPixels: d.diffPixels, totalPixels: d.totalPixels, maxDiff: d.maxDiff, backend: Hgpu.backendKind() });
      if (!pass) { report.ok = false; report.errors.push('E23 failed: ' + JSON.stringify(d)); }
    }

    // E24: Stage 3b zero-rescan — 2048-node retained Float32Array canvas:
    //      (a) color/position mutation hits zero-rescan fast path (dPrescan===0 && dScanRun===0,
    //          single dirty subarray slice <=128 floats, 0 re-recorded bundles, <=512 B instBuf upload,
    //          0-diff swapchain readback vs WebGL2)
    //      (b) structural mutations (rclip, rotation, kind switch) force exit & bundle re-record
    //          (dPrescan>0 && dScanRun>0) with per-step swapchain readback parity vs WebGL2 (0 stale replay)
    //      (c) renderPixelsAsync() cache readback matches WebGL2 with 0-diff
    {
      const f3b = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgpu&probe_scan=1');
      const w3b = f3b.contentWindow;
      const H3b = w3b.__mbhost;
      const scanCounts = w3b.__scanCounts;
      let dev3b = null;
      let ctx3b = null;
      let bundleCreates = 0;
      let executeBundlesCalls = 0;
      let cullDispatches = 0;
      const instWriteSizes = [];
      let trackingWrites = false;
      const origCfg = w3b.GPUCanvasContext.prototype.configure;
      const origRbe = w3b.GPUDevice.prototype.createRenderBundleEncoder;
      const origExB = w3b.GPURenderPassEncoder.prototype.executeBundles;
      const origDisp = w3b.GPUComputePassEncoder.prototype.dispatchWorkgroups;
      const origWb = w3b.GPUQueue.prototype.writeBuffer;
      w3b.GPUCanvasContext.prototype.configure = function(cfg) {
        dev3b = cfg && cfg.device;
        ctx3b = this;
        const usage = ((cfg && cfg.usage) || 0x10) | 0x01; // RENDER_ATTACHMENT | COPY_SRC
        return origCfg.call(this, Object.assign({}, cfg, { usage }));
      };
      w3b.GPUDevice.prototype.createRenderBundleEncoder = function(...a) {
        bundleCreates++;
        return origRbe.apply(this, a);
      };
      w3b.GPURenderPassEncoder.prototype.executeBundles = function(bundles) {
        executeBundlesCalls += bundles ? bundles.length : 0;
        return origExB.call(this, bundles);
      };
      w3b.GPUComputePassEncoder.prototype.dispatchWorkgroups = function(...a) {
        cullDispatches++;
        return origDisp.apply(this, a);
      };
      w3b.GPUQueue.prototype.writeBuffer = function(buf, off, data, dataOff, size) {
        if (trackingWrites) {
          const bytes = size !== undefined ? size * (data.BYTES_PER_ELEMENT || 1) : (data && data.byteLength) || 0;
          instWriteSizes.push(bytes);
        }
        return origWb.apply(this, arguments);
      };
      const captureSwap3b = () => {
        const tex = ctx3b.getCurrentTexture();
        const tw = tex.width, th = tex.height;
        const bpr = Math.ceil(tw / 64) * 256;
        const dst = dev3b.createBuffer({ size: th * bpr, usage: 0x09 }); // MAP_READ | COPY_DST
        const enc = dev3b.createCommandEncoder();
        enc.copyTextureToBuffer({ texture: tex }, { buffer: dst, bytesPerRow: bpr }, [tw, th, 1]);
        dev3b.queue.submit([enc.finish()]);
        const isBgra = typeof tex.format === 'string' && tex.format.startsWith('bgra');
        return dst.mapAsync(1).then(() => {
          const mapped = new Uint8Array(dst.getMappedRange());
          const px = new Uint8Array(tw * th * 4);
          for (let y = 0; y < th; y++) px.set(mapped.subarray(y * bpr, y * bpr + tw * 4), y * tw * 4);
          if (isBgra) {
            for (let i = 0; i < px.length; i += 4) { const tmp = px[i]; px[i] = px[i + 2]; px[i + 2] = tmp; }
          }
          dst.unmap();
          dst.destroy();
          return { px, w: tw, h: th };
        });
      };

      const items = [];
      for (let i = 0; i < 2048; i++) {
        const vis = i < 64;
        const x = vis ? ((i % 8) * 15 + 4) : (600 + (i % 32) * 16);
        const y = vis ? (Math.floor(i / 8) * 15 + 4) : (600 + Math.floor(i / 32) * 16);
        items.push(makeRect(x, y, 12, 12, 0.16, 0.36, 0.78, 1, 2));
      }
      const f32Buf = new w3b.Float32Array(items.length * INST);
      for (let i = 0; i < items.length; i++) f32Buf.set(items[i], i * INST);
      const n3b = items.length;
      const subarrayRanges = [];
      let trackingSubarray = false;
      const origSubarray = f32Buf.subarray.bind(f32Buf);
      f32Buf.subarray = (s, e) => {
        if (trackingSubarray) subarrayRanges.push([s, e]);
        return origSubarray(s, e);
      };

      let step = 0;
      let warmCount = 0;
      let bundlesBeforeHit = 0;
      let execsBeforeHit = 0;
      let hitZeroRescanOk = false;
      let hitSubarrayOk = false;
      let hitWriteBytes = -1;
      let hitCullDispatches = 0;
      let rclipRebuilt = false;
      let rotRebuilt = false;
      let kindRebuilt = false;
      const stepScanCounts = { warm: null, step1: null, step2: null, step3: null, step4: null };
      const stepReads = [];
      const stepSnaps = [];
      let done3b;
      const p3b = new Promise((r) => { done3b = r; });

      H3b.run('e24-stage3b', () => {
        if (step === 0) {
          const st0 = H3b.present(f32Buf, n3b, 0.08, 0.09, 0.11);
          if (st0 === 'presented' || st0 === 'pending-scope') {
            warmCount++;
            if (warmCount >= 6 && executeBundlesCalls >= 2 && cullDispatches >= 3) {
              stepScanCounts.warm = { prescan: scanCounts.prescan, scanRun: scanCounts.scanRun };
              step = 1;
              bundlesBeforeHit = bundleCreates;
              execsBeforeHit = executeBundlesCalls;
            }
          }
          setTimeout(() => H3b.requestFrame(), 15);
        } else if (step === 1) {
          // (a) Color + position mutation on 2 visible nodes -> MUST hit zero-rescan fast path!
          f32Buf[9 * INST + 0] = 21;
          f32Buf[9 * INST + 8] = 0.96; f32Buf[9 * INST + 9] = 0.14; f32Buf[9 * INST + 10] = 0.10;
          f32Buf[10 * INST + 8] = 0.12; f32Buf[10 * INST + 9] = 0.92; f32Buf[10 * INST + 10] = 0.32;
          instWriteSizes.length = 0;
          subarrayRanges.length = 0;
          const c0 = cullDispatches;
          const ps0 = scanCounts.prescan, sr0 = scanCounts.scanRun;
          trackingWrites = true;
          trackingSubarray = true;
          H3b.present(f32Buf, n3b, 0.08, 0.09, 0.11);
          trackingSubarray = false;
          trackingWrites = false;
          const dPrescan = scanCounts.prescan - ps0;
          const dScanRun = scanCounts.scanRun - sr0;
          stepScanCounts.step1 = { dPrescan, dScanRun };
          hitCullDispatches = cullDispatches - c0;
          hitWriteBytes = instWriteSizes.reduce((a, b) => a + b, 0);
          hitSubarrayOk = subarrayRanges.length === 1 && (subarrayRanges[0][1] - subarrayRanges[0][0]) <= 128;
          hitZeroRescanOk = hitSubarrayOk &&
            dPrescan === 0 && dScanRun === 0 &&
            (bundleCreates === bundlesBeforeHit) &&
            (executeBundlesCalls === execsBeforeHit + 1) &&
            hitCullDispatches >= 3 &&
            hitWriteBytes > 0 && hitWriteBytes <= 512;
          stepSnaps.push({ label: 'step1_hit', buf: new Float32Array(f32Buf) });
          stepReads.push(captureSwap3b());
          step = 2;
          H3b.requestFrame();
        } else if (step === 2) {
          // (b1) Structural mutation: rounded clip (rclip) on visible node 12
          const b0 = bundleCreates;
          const ps0 = scanCounts.prescan, sr0 = scanCounts.scanRun;
          f32Buf[12 * INST + 24] = 5; f32Buf[12 * INST + 25] = 5; f32Buf[12 * INST + 26] = 5; f32Buf[12 * INST + 27] = 5;
          f32Buf[12 * INST + 60] = 62; f32Buf[12 * INST + 61] = 18; f32Buf[12 * INST + 62] = 74; f32Buf[12 * INST + 63] = 30;
          H3b.present(f32Buf, n3b, 0.08, 0.09, 0.11);
          const dPrescan = scanCounts.prescan - ps0;
          const dScanRun = scanCounts.scanRun - sr0;
          stepScanCounts.step2 = { dPrescan, dScanRun };
          rclipRebuilt = bundleCreates > b0 && dPrescan > 0 && dScanRun > 0;
          stepSnaps.push({ label: 'step2_rclip', buf: new Float32Array(f32Buf) });
          stepReads.push(captureSwap3b());
          step = 3;
          H3b.requestFrame();
        } else if (step === 3) {
          // (b2) Structural mutation: rotation on visible node 13
          const b0 = bundleCreates;
          const ps0 = scanCounts.prescan, sr0 = scanCounts.scanRun;
          f32Buf[13 * INST + 32] = 0.45;
          f32Buf[13 * INST + 33] = f32Buf[13 * INST + 0] + 6;
          f32Buf[13 * INST + 34] = f32Buf[13 * INST + 1] + 6;
          H3b.present(f32Buf, n3b, 0.08, 0.09, 0.11);
          const dPrescan = scanCounts.prescan - ps0;
          const dScanRun = scanCounts.scanRun - sr0;
          stepScanCounts.step3 = { dPrescan, dScanRun };
          rotRebuilt = bundleCreates > b0 && dPrescan > 0 && dScanRun > 0;
          stepSnaps.push({ label: 'step3_rot', buf: new Float32Array(f32Buf) });
          stepReads.push(captureSwap3b());
          step = 4;
          H3b.requestFrame();
        } else if (step === 4) {
          // (b3) Structural mutation: kind switch (0 -> 16 linear gradient) on visible node 14
          const b0 = bundleCreates;
          const ps0 = scanCounts.prescan, sr0 = scanCounts.scanRun;
          f32Buf[14 * INST + 5] = 16;
          f32Buf[14 * INST + 8] = 0.95; f32Buf[14 * INST + 9] = 0.55; f32Buf[14 * INST + 10] = 0.12;
          f32Buf[14 * INST + 12] = 0.20; f32Buf[14 * INST + 13] = 0.15; f32Buf[14 * INST + 14] = 0.90; f32Buf[14 * INST + 15] = 1;
          f32Buf[14 * INST + 21] = 1; f32Buf[14 * INST + 22] = 0;
          H3b.present(f32Buf, n3b, 0.08, 0.09, 0.11);
          const dPrescan = scanCounts.prescan - ps0;
          const dScanRun = scanCounts.scanRun - sr0;
          stepScanCounts.step4 = { dPrescan, dScanRun };
          kindRebuilt = bundleCreates > b0 && dPrescan > 0 && dScanRun > 0;
          stepSnaps.push({ label: 'step4_kind', buf: new Float32Array(f32Buf) });
          stepReads.push(captureSwap3b());
          step = 5;
          done3b();
        }
      }, () => {}, () => {}, () => {}, () => {});
      await H3b.ready;
      await Promise.race([p3b, new Promise((_, rej) => setTimeout(() => rej(new Error('E24 timeout')), 12000))]);
      const stepPxG = await Promise.all(stepReads);
      // (c) renderPixelsAsync() cache readback
      const pxG = await H3b.renderPixelsAsync();
      w3b.GPUCanvasContext.prototype.configure = origCfg;
      w3b.GPUDevice.prototype.createRenderBundleEncoder = origRbe;
      w3b.GPURenderPassEncoder.prototype.executeBundles = origExB;
      w3b.GPUComputePassEncoder.prototype.dispatchWorkgroups = origDisp;
      w3b.GPUQueue.prototype.writeBuffer = origWb;
      const b3bBackend = H3b.backendKind();
      const b3bUncap = w3b.__uncaptured.length;
      const b3bW = w3b.document.getElementById('c').width;
      const b3bH = w3b.document.getElementById('c').height;
      const b3bDpr = w3b.devicePixelRatio || 1;
      H3b.stop();
      f3b.remove();

      await Hgl.renderInitAsync(Math.round(b3bW / b3bDpr), Math.round(b3bH / b3bDpr), b3bDpr);
      const stepDiffs = [];
      let maxStepDiff = 0;
      let totalStepDiffPixels = 0;
      let pxLFinal = null;
      for (let si = 0; si < stepSnaps.length; si++) {
        Hgl.present(stepSnaps[si].buf, n3b, 0.08, 0.09, 0.11);
        const pxLStep = Hgl.renderPixels();
        const ds = diffPixels(stepPxG[si], pxLStep);
        stepDiffs.push({ label: stepSnaps[si].label, diffPixels: ds.diffPixels, maxDiff: ds.maxDiff });
        if (ds.diffPixels < 0 || ds.maxDiff > maxStepDiff) maxStepDiff = ds.diffPixels < 0 ? 255 : ds.maxDiff;
        if (ds.diffPixels > 0) totalStepDiffPixels += ds.diffPixels;
        if (si === stepSnaps.length - 1) pxLFinal = pxLStep;
      }
      const d = diffPixels(pxG, pxLFinal);
      const probeActiveOk = !!(stepScanCounts.warm && stepScanCounts.warm.prescan > 0 && stepScanCounts.warm.scanRun > 0);
      const allStepsOk = stepDiffs.length === 4 && stepDiffs.every((sd) => sd.diffPixels >= 0 && sd.maxDiff <= 1);
      const pass = probeActiveOk && hitZeroRescanOk && rclipRebuilt && rotRebuilt && kindRebuilt && allStepsOk &&
        d.diffPixels >= 0 && d.maxDiff <= 1 && b3bBackend === 'webgpu' && b3bUncap === 0;
      report.extras.push({
        name: 'E24_stage3b_zero_rescan_structural_invalidation',
        pass, diffPixels: d.diffPixels + totalStepDiffPixels, totalPixels: d.totalPixels,
        maxDiff: Math.max(d.maxDiff, maxStepDiff),
        backend: b3bBackend, probeActiveOk, hitZeroRescanOk, hitSubarrayOk, hitWriteBytes, hitCullDispatches,
        rclipRebuilt, rotRebuilt, kindRebuilt, stepScanCounts, stepDiffs,
      });
      if (!pass) {
        report.ok = false;
        report.errors.push('E24 failed: ' + JSON.stringify({
          probeActiveOk, hitZeroRescanOk, hitSubarrayOk, hitWriteBytes, hitCullDispatches,
          rclipRebuilt, rotRebuilt, kindRebuilt, stepScanCounts, stepDiffs, b3bBackend, b3bUncap, ...d,
        }));
      }
    }

    // E28: what the canvas itself shows, on each backend, against a cold whole frame: scrolled frames shown straight from
    //      the kept canvas, a frame that scrolls nothing after them, and one partly drawn at another scale with as many
    //      pixels, for which what is kept is of no use.
    for (const backend of ['webgl2', 'webgpu']) {
      const f28 = await loadIframe('/iframe?INVAR_WEB_BACKEND=' + backend);
      const w28 = f28.contentWindow, H28 = w28.__mbhost, c28 = w28.document.getElementById('c');
      const d0 = w28.devicePixelRatio || 1, size0 = 128;
      f28.style.width = f28.style.height = c28.style.width = c28.style.height = size0 + 'px';
      const cardsAt = (size, dy, hue) => {
        const items = [makeRect(0, 0, size, size, 0.95, 0.96, 0.98, 1)];
        for (let i = 0; i < 6; i++) {
          const it = makeRect(6.25, 4 + i * 24 + dy, size - 14.5, 18, 0.2 + 0.1 * i, i === 2 ? hue : 0.4, 0.9 - 0.1 * i, 0.9);
          it[36] = it[37] = it[38] = it[39] = 7;
          items.push(it);
        }
        return pack(...items);
      };
      // [size, scale, scene, what is told of it]
      const px = (n) => Math.round(n * d0) / d0;
      const frames28 = [
        [size0, d0, cardsAt(size0, 0, 0.4), (H) => H.renderDirty(0, 0, -1, -1)],
        [size0, d0, cardsAt(size0, px(-5), 0.4), (H) => { H.renderScrollShift(0, 0, size0, size0, 0, px(-5) * d0); H.renderDirty(0, size0 - 7, size0, 7); }],
        [size0, d0, cardsAt(size0, px(-12), 0.4), (H) => { H.renderScrollShift(0, 0, size0, size0, 0, px(-7) * d0); H.renderDirty(0, size0 - 9, size0, 9); }],
        [size0, d0, cardsAt(size0, px(-12), 0.8), (H) => H.renderDirty(0, 38, size0, 22)],
        [size0, d0, cardsAt(size0, px(-4), 0.8), (H) => { H.renderScrollShift(0, 0, size0, size0, 0, px(8) * d0); H.renderDirty(0, 0, size0, 10); }],
        [size0 / 2, d0 * 2, cardsAt(size0 / 2, 0, 0.8), (H) => H.renderDirty(0, 0, 8, 8)],
      ];
      const shown28 = [];
      let at28 = 0, done28;
      const all28 = new Promise((r) => { done28 = r; });
      H28.run('e28-' + backend, () => {
        if (at28 >= frames28.length) return;
        const [, , scene, tell] = frames28[at28];
        tell(H28);
        if (H28.present(scene.buf, scene.n, 0.95, 0.96, 0.98) === 'deferred') { H28.requestFrame(); return; }
        // Taken in the same task as the present: a canvas is cleared once shown.
        const c2 = w28.document.createElement('canvas');
        c2.width = c28.width; c2.height = c28.height;
        const x2 = c2.getContext('2d');
        x2.drawImage(c28, 0, 0);
        shown28.push({ w: c2.width, h: c2.height, px: x2.getImageData(0, 0, c2.width, c2.height).data });
        at28++;
        if (at28 === frames28.length) { done28(); return; }
        const [size, scale] = frames28[at28];
        if (scale !== (w28.devicePixelRatio || 1)) {
          Object.defineProperty(w28, 'devicePixelRatio', { get: () => scale, configurable: true });
          c28.style.width = c28.style.height = size + 'px';
        }
        H28.requestFrame();
      }, () => {}, () => {}, () => {}, () => {});
      await H28.ready;
      await Promise.race([all28, new Promise((_, rej) => setTimeout(() => rej(new Error('E28 timeout: ' + backend + ' at ' + at28)), 8000))]);
      const kind28 = H28.backendKind();
      H28.stop();
      f28.remove();
      const diffs28 = [];
      for (let i = 0; i < frames28.length; i++) {
        const [size, scale, scene] = frames28[i];
        await Hgl.renderInitAsync(size, size, scale);
        diffs28.push(diffPixels(shown28[i], presentGl(Hgl, scene.buf, scene.n, 0.95, 0.96, 0.98)));
      }
      // (a cold frame of the other backend's rounds an edge by 1 apart)
      const pass = kind28 === backend && diffs28.every((d) => d.diffPixels >= 0 && d.maxDiff <= 1);
      report.extras.push({ name: 'E28_scrolled_and_rescaled_frames_shown_' + backend, pass, diffPixels: Math.max(...diffs28.map((d) => d.diffPixels)),
        totalPixels: diffs28[0].totalPixels, maxDiff: Math.max(...diffs28.map((d) => d.maxDiff)), backend: kind28 });
      if (!pass) { report.ok = false; report.errors.push('E28 failed: ' + JSON.stringify({ backend, kind28, diffs28 })); }
    }

    // E27: the glass pipelines held, the first frame is shown at once, short of its glass, and told as waiting
    // (H.isShaderWaiting); let come, the window's own next frame has it, and a picture read back then is the frame drawn
    // with its glass from the start.
    {
      let letCome;
      const gate = new Promise((r) => { letCome = r; });
      let held = 0;
      const rest = () => new Promise((r) => setTimeout(r, 15));
      const words = makeInst(40, 48, 48, 24, 7);
      words[6] = 91; words[8] = words[9] = words[10] = 0.1; words[11] = 1;
      words[14] = 16 / 4096; words[15] = 16 / 4096; words[21] = 64; words[22] = 60; words[23] = -(16 * 4096 + 16);
      const scene = () => pack(makeRect(0, 0, W, Hh, 0.9, 0.1, 0.1, 1), makeFrosted(8, 8, 60, 60, 12, { blur: 6, a: 0.25, tid: -8 }),
        makeLiquid(24, 36, 80, 56, 14, { r: 1, g: 1, b: 1, a: 0.35, blur: 6, refract: 10, adapt: -1.0, tid: -9 }), words);
      const page = async (hold) => {
        const f = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgpu');
        f.style.width = W + 'px'; f.style.height = Hh + 'px';
        const w = f.contentWindow, H = w.__mbhost;
        Object.defineProperty(w, 'devicePixelRatio', { value: 2, configurable: true });
        const c = w.document.getElementById('c');
        c.style.width = W + 'px'; c.style.height = Hh + 'px';
        const origCpa = w.GPUDevice.prototype.createRenderPipelineAsync;
        w.GPUDevice.prototype.createRenderPipelineAsync = function(desc) {
          const pipe = origCpa.call(this, desc);
          if (!hold || ![5, 6, 13, 20, 21].includes((desc.fragment.constants || {}).ONE_KIND)) return pipe;
          held++;
          return gate.then(() => pipe);
        };
        // (given on the window's frames alone, as an app's is)
        const p = { f, w, H, s: null, told: [] };
        H.run('late-glass', () => { if (p.s) p.told.push(H.present(p.s.buf, p.s.n, 0, 0, 0)); }, () => {}, () => {}, () => {}, () => {});
        await H.ready;
        const solid = new Uint8Array(16 * 16);
        solid.fill(255);
        H.atlasPut(0, 0, 16, 16, solid);
        return p;
      };
      const give = async (p) => {
        p.s = scene();
        p.H.renderDirty(0, 0, -1, -1);
        p.H.requestFrame();
        for (let k = 0; k < 80 && !p.told.includes('presented'); k++) await rest();
        return p.told.includes('presented');
      };
      const late = await page(true), H27 = late.H;
      const shown = await give(late);
      const waited = H27.isShaderWaiting();
      const short = await H27.renderPixelsAsync();
      letCome();
      for (let k = 0; k < 200 && H27.isShaderWaiting(); k++) await rest();
      const done = !H27.isShaderWaiting();
      const px = await H27.renderPixelsAsync();
      // (kept as a picture, a frame waits for its glass: never drawn short of it)
      const pRef = await page(false);
      pRef.H.refFrame('e27');
      const shownRef = await give(pRef);
      const ref = await pRef.H.renderPixelsAsync();
      const dShort = diffPixels(short, ref), d = diffPixels(px, ref);
      const uncap = late.w.__uncaptured.length + pRef.w.__uncaptured.length;
      const pass = shown && waited && done && shownRef && held > 0 && dShort.maxDiff > 0 && d.maxDiff === 0 && uncap === 0 &&
        H27.backendKind() === 'webgpu' && pRef.H.backendKind() === 'webgpu';
      report.extras.push({ name: 'E27_late_glass_is_drawn_once_it_comes', pass, diffPixels: d.diffPixels, totalPixels: d.totalPixels, maxDiff: d.maxDiff, backend: H27.backendKind() });
      if (!pass) { report.ok = false; report.errors.push('E27 failed: ' + JSON.stringify({ shown, waited, done, shownRef, held, dShort, d, told: late.told, refTold: pRef.told, errs: [...late.w.__uncaptured, ...pRef.w.__uncaptured] })); }
      for (const p of [late, pRef]) { p.H.stop(); p.f.remove(); }
    }

    // E25: WebGL2 overdraw/damage optimizations parity + active-trigger proof:
    //      05d2ca47 (disjoint opacity layer skip), 2c483f6f (fastRect alpha=0 edge trim),
    //      4f4e7521 (opaque viewport endpoint clear + prefix skip), 498e81ba (large rounded flat interior).
    {
      const f25 = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgpu&INVAR_STRIPS=pieces');
      const w25 = f25.contentWindow;
      const H25 = w25.__mbhost;
      const pipeEp = new WeakMap();
      let texAllocs = 0;
      const passes25 = [];
      const draws25 = [];
      let tracking25 = false;
      const origCp = w25.GPUDevice.prototype.createRenderPipeline;
      const origCpa = w25.GPUDevice.prototype.createRenderPipelineAsync;
      const origCt = w25.GPUDevice.prototype.createTexture;
      const origBrp = w25.GPUCommandEncoder.prototype.beginRenderPass;
      const origSp = w25.GPURenderPassEncoder.prototype.setPipeline;
      const origDr = w25.GPURenderPassEncoder.prototype.draw;
      const passCurEp = new WeakMap();
      const passRec25 = new WeakMap();
      w25.GPUDevice.prototype.createRenderPipeline = function(desc) {
        const p = origCp.call(this, desc);
        if (p) pipeEp.set(p, desc && desc.fragment ? desc.fragment.entryPoint : 'unknown');
        return p;
      };
      w25.GPUDevice.prototype.createRenderPipelineAsync = function(desc) {
        return origCpa.call(this, desc).then((p) => {
          if (p) pipeEp.set(p, desc && desc.fragment ? desc.fragment.entryPoint : 'unknown');
          return p;
        });
      };
      w25.GPUDevice.prototype.createTexture = function(desc) {
        if (tracking25) texAllocs++;
        return origCt.call(this, desc);
      };
      w25.GPUCommandEncoder.prototype.beginRenderPass = function(desc) {
        const att = desc && desc.colorAttachments && desc.colorAttachments[0];
        const pass = origBrp.call(this, desc);
        if (tracking25 && att) {
          const rec = { loadOp: att.loadOp, isBlit: false, clearValue: att.clearValue ? { r: att.clearValue.r, g: att.clearValue.g, b: att.clearValue.b, a: att.clearValue.a } : null };
          passes25.push(rec);
          passRec25.set(pass, rec);
        }
        return pass;
      };
      w25.GPURenderPassEncoder.prototype.setPipeline = function(p) {
        passCurEp.set(this, pipeEp.get(p) || 'unknown');
        return origSp.call(this, p);
      };
      w25.GPURenderPassEncoder.prototype.draw = function(vc, ic, fv, fi) {
        if (tracking25) {
          const rec = passRec25.get(this);
          if (rec && vc === 3) rec.isBlit = true;
          draws25.push({ ep: passCurEp.get(this) || 'unknown', vc, ic, fi });
        }
        return origDr.call(this, vc, ic, fv, fi);
      };

      const W25 = 320, H25h = 256, SC25 = 2;
      await H25.renderInitAsync(W25, H25h, SC25);
      await Hgl.renderInitAsync(W25, H25h, SC25);

      const floorWhite = makeRect(0, 0, W25, H25h, 1, 1, 1, 1, 0);
      const prefixWhite = makeRect(-10, 12, 240, 180, 1, 1, 1, 1, 0);
      const transLead = makeRect(0, 0, W25, H25h, 0, 0, 0, 0, 0);
      // 288x224 CSS @ 2x = 576x448 physical (~240k flat px >= 11*16384 under INVAR_STRIPS=pieces)
      const bigRounded = makeRect(16, 16, 288, 224, 0.18, 0.42, 0.86, 1, 24);
      const accentCard = makeRect(48, 48, 80, 48, 0.92, 0.35, 0.22, 1, 8);
      const transTrail = makeRect(0, 0, W25, H25h, 0, 0, 0, 0, 0);
      const sceneA = pack(floorWhite, prefixWhite, transLead, bigRounded, accentCard, transTrail);

      // Phase A: whole frame verifying Opt #2 (alpha=0 edge trim), Opt #3 (white clear + prefix skip), Opt #4 (fs_flat interior)
      passes25.length = 0; draws25.length = 0; texAllocs = 0;
      H25.renderDirty(0, 0, -1, -1);
      tracking25 = true;
      H25.present(sceneA.buf, sceneA.n, 0, 0, 1);
      tracking25 = false;
      const pxA_gpu = await H25.renderPixelsAsync();
      const pxA_gl = presentGl(Hgl, sceneA.buf, sceneA.n, 0, 0, 1);
      const dA = diffPixels(pxA_gpu, pxA_gl);

      const clearPassA = passes25.find((p) => p.loadOp === 'clear' && !p.isBlit);
      const opt3ClearOk = !!(clearPassA && clearPassA.clearValue &&
        clearPassA.clearValue.r === 1 && clearPassA.clearValue.g === 1 &&
        clearPassA.clearValue.b === 1 && clearPassA.clearValue.a === 1);
      const sceneDrawsA = draws25.filter((dr) => dr.vc === 6);
      const opt23TrimOk = sceneDrawsA.length > 0 &&
        sceneDrawsA.every((dr) => dr.fi >= 3 && dr.fi + dr.ic <= 5);
      const opt4FlatOk = sceneDrawsA.some((dr) => dr.ep === 'fs_flat' && dr.fi === 3) &&
        sceneDrawsA.some((dr) => dr.ep === 'fs_rect' && dr.fi === 3);

      // Phase B: prime partial cv on both backends with sceneA (0 blur layer tex yet), then partial dirty
      //          disjoint from isolated opacity layer (Opt #1) -> 0 offscreen tex, 0 offscreen clear passes, 0-diff
      H25.renderDirty(0, 0, 16, 16);
      Hgl.renderDirty(0, 0, 16, 16);
      H25.present(sceneA.buf, sceneA.n, 0, 0, 1);
      Hgl.present(sceneA.buf, sceneA.n, 0, 0, 1);

      const openLayer = makeInst(220, 170, 60, 48, 14);
      openLayer[6] = 1;
      const layerChild = makeRect(224, 174, 52, 40, 0.12, 0.78, 0.34, 1, 6);
      const layerShadow = makeInst(224, 174, 52, 40, 2);
      layerShadow[7] = 3; layerShadow[11] = 0.22;
      const closeLayer = makeInst(220, 170, 60, 48, 15);
      closeLayer[11] = 0.6;
      closeLayer.fill(0, 40, INST);
      // (cut to a rounded rect, as a control in a card is, and an empty group last: neither makes a layer here)
      closeLayer.fill(24, 24, 28);
      closeLayer.set([220, 170, 280, 218], 60);
      const emptyClose = closeLayer.slice();
      const transLead2 = makeRect(0, 0, W25, H25h, 0, 0, 0, 0, 0);
      const accentDot = makeRect(30, 30, 12, 12, 0.95, 0.78, 0.12, 1, 2);
      const transTrail2 = makeRect(0, 0, W25, H25h, 0, 0, 0, 0, 0);
      const sceneB = pack(floorWhite, prefixWhite, transLead, bigRounded, accentCard, transTrail,
        openLayer, layerChild, layerShadow, closeLayer, transLead2, accentDot, transTrail2, openLayer, emptyClose);

      passes25.length = 0; draws25.length = 0; texAllocs = 0;
      H25.renderDirty(20, 20, 40, 40);
      Hgl.renderDirty(20, 20, 40, 40);
      tracking25 = true;
      H25.present(sceneB.buf, sceneB.n, 0, 0, 1);
      tracking25 = false;
      Hgl.present(sceneB.buf, sceneB.n, 0, 0, 1);
      const pxBDisjoint_gl = Hgl.renderPixels();
      const pxBDisjoint_gpu = await H25.renderPixelsAsync();
      const dBDisjoint = diffPixels(pxBDisjoint_gpu, pxBDisjoint_gl);
      const opt1DisjointOk = texAllocs === 0 && passes25.filter((p) => p.loadOp === 'clear' && !p.isBlit).length === 0;
      const regionDrawsB = draws25.filter((dr) => dr.vc === 6 && dr.fi < sceneB.n);
      const opt2RegionTrimOk = regionDrawsB.some((dr) => dr.fi === 11 && dr.ic === 1) &&
        !regionDrawsB.some((dr) => dr.fi <= 5 && dr.fi + dr.ic > 5) &&
        !regionDrawsB.some((dr) => dr.fi === 10 || dr.fi + dr.ic > 12);

      // Phase C: partial dirty intersecting isolated opacity layer -> allocates blTex, renders+composites, 0-diff
      passes25.length = 0; draws25.length = 0; texAllocs = 0;
      H25.renderDirty(220, 170, 60, 48);
      Hgl.renderDirty(220, 170, 60, 48);
      tracking25 = true;
      H25.present(sceneB.buf, sceneB.n, 0, 0, 1);
      tracking25 = false;
      Hgl.present(sceneB.buf, sceneB.n, 0, 0, 1);
      const pxBHit_gl = Hgl.renderPixels();
      const pxBHit_gpu = await H25.renderPixelsAsync();
      const dBHit = diffPixels(pxBHit_gpu, pxBHit_gl);
      const opt1HitOk = texAllocs >= 1 && passes25.filter((p) => p.loadOp === 'clear' && !p.isBlit).length === 1;

      // Phase D: the layer is on the page already and something changes off it, then in it. The part drawn over the kept
      //          frame is held to a whole redraw of the same scene, on each backend by itself: two partial draws agree
      //          also where both leave the old pixels. The whole redraw has no empty group: that one is to change nothing.
      const recolored = (row) => { const c = row.slice(); c[8] = 0.9; c[9] = 0.1; c[10] = 0.6; return c; };
      const layerScene = (dot, child, ...tail) => pack(floorWhite, prefixWhite, transLead, bigRounded, accentCard, transTrail,
        openLayer, child, layerShadow, closeLayer, transLead2, dot, transTrail2, ...tail);
      const coldDiffs = {};
      let coldOk = true;
      for (const [backend, host] of [['webgpu', H25], ['webgl2', Hgl]]) {
        const shown = async (scene, x, y, w, h) => {
          host.renderDirty(x, y, w, h);
          host.present(scene.buf, scene.n, 0, 0, 1);
          return backend === 'webgpu' ? host.renderPixelsAsync() : host.renderPixels();
        };
        for (const [where, dot, child, box] of [
          ['off', recolored(accentDot), layerChild, [20, 20, 40, 40]],
          ['in', accentDot, recolored(layerChild), [214, 164, 72, 60]],
        ]) {
          const before = await shown(layerScene(accentDot, layerChild, openLayer, emptyClose), 0, 0, -1, -1);
          passes25.length = 0;
          tracking25 = backend === 'webgpu';
          const part = await shown(layerScene(dot, child, openLayer, emptyClose), ...box);
          tracking25 = false;
          const layers = passes25.filter((p) => p.loadOp === 'clear' && !p.isBlit).length;
          const whole = await shown(layerScene(dot, child), 0, 0, -1, -1);
          const d = diffPixels(part, whole), changed = diffPixels(before, whole).diffPixels;
          coldDiffs[backend + ':' + where] = { diffPixels: d.diffPixels, maxDiff: d.maxDiff, changed, layers };
          coldOk = coldOk && d.diffPixels === 0 && changed > 0 && (backend !== 'webgpu' || layers === (where === 'in' ? 1 : 0));
        }
      }

      w25.GPUDevice.prototype.createRenderPipeline = origCp;
      w25.GPUDevice.prototype.createRenderPipelineAsync = origCpa;
      w25.GPUDevice.prototype.createTexture = origCt;
      w25.GPUCommandEncoder.prototype.beginRenderPass = origBrp;
      w25.GPURenderPassEncoder.prototype.setPipeline = origSp;
      w25.GPURenderPassEncoder.prototype.draw = origDr;
      const b25Backend = H25.backendKind();
      const b25Uncap = w25.__uncaptured.length;
      H25.stop();
      f25.remove();
      await Hgl.renderInitAsync(W, Hh, SC);

      const totalDiffPx = Math.max(0, dA.diffPixels) + Math.max(0, dBDisjoint.diffPixels) + Math.max(0, dBHit.diffPixels);
      const totalPx25 = dA.totalPixels + dBDisjoint.totalPixels + dBHit.totalPixels;
      const maxDiff25 = Math.max(dA.maxDiff, dBDisjoint.maxDiff, dBHit.maxDiff);
      const pass = opt3ClearOk && opt23TrimOk && opt2RegionTrimOk && opt4FlatOk && opt1DisjointOk && opt1HitOk && coldOk &&
        dA.diffPixels === 0 && dBDisjoint.diffPixels === 0 && dBHit.diffPixels === 0 &&
        b25Backend === 'webgpu' && b25Uncap === 0;
      report.extras.push({
        name: 'E25_webgl2_overdraw_opts_parity',
        pass,
        diffPixels: totalDiffPx,
        totalPixels: totalPx25,
        maxDiff: maxDiff25,
        backend: b25Backend,
        opt1DisjointOk, opt1HitOk, opt23TrimOk, opt2RegionTrimOk, opt3ClearOk, opt4FlatOk,
        diffs: { whole: dA, disjoint: dBDisjoint, hit: dBHit, partAgainstWhole: coldDiffs },
      });
      if (!pass) {
        report.ok = false;
        report.errors.push('E25 failed: ' + JSON.stringify({
          opt1DisjointOk, opt1HitOk, opt23TrimOk, opt2RegionTrimOk, opt3ClearOk, opt4FlatOk,
          coldDiffs, dA, dBDisjoint, dBHit, b25Backend, b25Uncap, sceneDrawsA, regionDrawsB,
        }));
      }
    }

    // E26: Idempotent glassLightAngle preserves WebGPU partial damage & scroll-shift (Steps 1 & 2: 0 px diff vs WebGL2),
    //      while changing glassLightAngle invalidates cvOk on both backends and redraws liquid glass at the new angle
    //      (Step 3: maxDiff <= 1, maxADiff === 0 vs WebGL2).
    {
      const f26 = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgpu');
      const w26 = f26.contentWindow;
      const H26 = w26.__mbhost;
      const dpr26 = 2;
      const origBrp26 = w26.GPUCommandEncoder.prototype.beginRenderPass;
      let framePasses, d1, d2, d3, angleChangedDiff, b26Backend, b26Uncap;
      try {
        await H26.renderInitAsync(W, Hh, dpr26);
        await Hgl.renderInitAsync(W, Hh, dpr26);

        framePasses = [];
        let curPasses = null;
        w26.GPUCommandEncoder.prototype.beginRenderPass = function(desc) {
          const pass = origBrp26.call(this, desc);
          if (curPasses) {
            const att = desc && desc.colorAttachments && desc.colorAttachments[0];
            const rec = { loadOp: att ? att.loadOp : null, scissors: [] };
            curPasses.push(rec);
            const origSc = pass.setScissorRect.bind(pass);
            pass.setScissorRect = (x, y, w, h) => { rec.scissors.push([x, y, w, h]); return origSc(x, y, w, h); };
          }
          return pass;
        };

        const makeBaseScene = (topColor) => pack(
          makeRect(0, 0, W, Hh, 0.94, 0.95, 0.97, 1, 0),
          makeRect(10, 10, 44, 34, topColor[0], topColor[1], topColor[2], 1, 6),
          makeRect(24, 60, 180, 28, 0.20, 0.45, 0.85, 1, 6),
          makeRect(24, 96, 180, 28, 0.85, 0.35, 0.25, 1, 6),
          makeRect(24, 132, 180, 28, 0.22, 0.68, 0.42, 1, 6),
        );
        const makeShiftedScene = (dyPt) => pack(
          makeRect(0, 0, W, Hh, 0.94, 0.95, 0.97, 1, 0),
          makeRect(10, 10, 44, 34, 0.92, 0.55, 0.12, 1, 6),
          makeRect(24, 60 + dyPt, 180, 28, 0.20, 0.45, 0.85, 1, 6),
          makeRect(24, 96 + dyPt, 180, 28, 0.85, 0.35, 0.25, 1, 6),
          makeRect(24, 132 + dyPt, 180, 28, 0.22, 0.68, 0.42, 1, 6),
        );
        const makeGlassScene = () => pack(
          makeRect(0, 0, W, Hh, 0.12, 0.16, 0.24, 1, 0),
          makeRect(8, 8, 52, 52, 0.92, 0.32, 0.24, 1, 8),
          makeRect(68, 8, 52, 52, 0.18, 0.72, 0.88, 1, 8),
          makeRect(8, 68, 112, 52, 0.28, 0.76, 0.42, 1, 8),
          makeLiquid(24, 24, 80, 80, 18, { rim: 0.9, bevel: 12.0, refract: 12.0, blur: 6.0, a: 0.14 }),
        );

        // Step 0: full base frame at angle 0.4 -> materializes cv
        const s0 = makeBaseScene([0.18, 0.32, 0.78]);
        H26.glassLightAngle(0.4); Hgl.glassLightAngle(0.4);
        curPasses = [];
        H26.present(s0.buf, s0.n, 0.94, 0.95, 0.97);
        framePasses.push(curPasses); curPasses = null;
        Hgl.present(s0.buf, s0.n, 0.94, 0.95, 0.97);

        // Step 1: no-op glassLightAngle(0.4) + partial renderDirty -> must use loadOp='load' + partial scissor & 0 px diff
        const s1 = makeBaseScene([0.92, 0.55, 0.12]);
        H26.glassLightAngle(0.4); Hgl.glassLightAngle(0.4);
        H26.renderDirty(8, 8, 52, 40); Hgl.renderDirty(8, 8, 52, 40);
        curPasses = [];
        H26.present(s1.buf, s1.n, 0.94, 0.95, 0.97);
        framePasses.push(curPasses); curPasses = null;
        Hgl.present(s1.buf, s1.n, 0.94, 0.95, 0.97);
        const pxL1 = Hgl.renderPixels();
        const pxG1 = await H26.renderPixelsAsync();
        d1 = diffPixels(pxG1, pxL1);

        // Step 2: no-op glassLightAngle(0.4) + renderScrollShift + partial renderDirty -> must shift-copy + loadOp='load' & 0 px diff
        const dyPt = 16;
        const s2 = makeShiftedScene(dyPt);
        H26.glassLightAngle(0.4); Hgl.glassLightAngle(0.4);
        H26.renderScrollShift(0, 56, W, Hh - 56, 0, dyPt * dpr26);
        Hgl.renderScrollShift(0, 56, W, Hh - 56, 0, dyPt * dpr26);
        H26.renderDirty(0, 56, W, dyPt + 4); Hgl.renderDirty(0, 56, W, dyPt + 4);
        curPasses = [];
        H26.present(s2.buf, s2.n, 0.94, 0.95, 0.97);
        framePasses.push(curPasses); curPasses = null;
        Hgl.present(s2.buf, s2.n, 0.94, 0.95, 0.97);
        const pxL2 = Hgl.renderPixels();
        const pxG2 = await H26.renderPixelsAsync();
        d2 = diffPixels(pxG2, pxL2);

        // Step 3: glass scene at angle 0.4, prime partial cvOk=true on BOTH backends, then change angle to 2.2
        //         with a disjoint 8x8 partial renderDirty -> both backends must invalidate cvOk and redraw the full glass
        const sg = makeGlassScene();
        await presentGpu(H26, sg.buf, sg.n, 0.12, 0.16, 0.24);
        presentGl(Hgl, sg.buf, sg.n, 0.12, 0.16, 0.24);
        // Prime cvOk=true on both backends via partial renderDirty at unchanged angle 0.4
        H26.renderDirty(0, 0, 8, 8); Hgl.renderDirty(0, 0, 8, 8);
        H26.present(sg.buf, sg.n, 0.12, 0.16, 0.24);
        Hgl.present(sg.buf, sg.n, 0.12, 0.16, 0.24);
        const pxG3Before = await H26.renderPixelsAsync();

        H26.glassLightAngle(2.2); Hgl.glassLightAngle(2.2);
        H26.renderDirty(0, 0, 8, 8); Hgl.renderDirty(0, 0, 8, 8);
        curPasses = [];
        H26.present(sg.buf, sg.n, 0.12, 0.16, 0.24);
        framePasses.push(curPasses); curPasses = null;
        Hgl.present(sg.buf, sg.n, 0.12, 0.16, 0.24);
        const pxL3After = Hgl.renderPixels();
        const pxG3After = await H26.renderPixelsAsync();
        d3 = diffPixels(pxG3After, pxL3After);
        angleChangedDiff = diffPixels(pxG3Before, pxG3After);

        b26Backend = H26.backendKind();
        b26Uncap = w26.__uncaptured.length;
        report.uncapturedErrors.push(...w26.__uncaptured);
      } finally {
        w26.GPUCommandEncoder.prototype.beginRenderPass = origBrp26;
        try { H26.stop(); } catch {}
        f26.remove();
        Hgl.glassLightAngle(0);
        await Hgl.renderInitAsync(W, Hh, SC);
      }

      const partialOk = framePasses[1] && framePasses[1].length === 2 &&
        framePasses[1][0].loadOp === 'load' &&
        framePasses[1][0].scissors.some(([, , sw, sh]) => sw < W * dpr26 || sh < Hh * dpr26);
      const shiftOk = framePasses[2] && framePasses[2].length === 3 &&
        framePasses[2][1].loadOp === 'load';
      const changeInvalidatedOk = framePasses[3] && framePasses[3].length >= 2 &&
        framePasses[3][0].loadOp === 'clear' && angleChangedDiff.diffPixels > 0;
      const totalDiff26 = d1.diffPixels + d2.diffPixels + d3.diffPixels;
      const totalPx26 = d1.totalPixels + d2.totalPixels + d3.totalPixels;
      const maxDiff26 = Math.max(d1.maxDiff, d2.maxDiff, d3.maxDiff);
      const pass = partialOk && shiftOk && changeInvalidatedOk &&
        d1.diffPixels === 0 && d2.diffPixels === 0 &&
        d3.maxDiff <= 1 && d3.maxADiff === 0 &&
        b26Backend === 'webgpu' && b26Uncap === 0;
      report.extras.push({
        name: 'E26_noop_glass_light_angle_preserves_partial_damage',
        pass,
        diffPixels: totalDiff26,
        totalPixels: totalPx26,
        maxDiff: maxDiff26,
        backend: b26Backend,
        partialOk, shiftOk, changeInvalidatedOk,
        angleChangedPixels: angleChangedDiff.diffPixels,
        diffs: { partial: d1, shift: d2, angleChange: d3 },
      });
      if (!pass) {
        report.ok = false;
        report.errors.push('E26 failed: ' + JSON.stringify({
          partialOk, shiftOk, changeInvalidatedOk,
          angleChangedPixels: angleChangedDiff.diffPixels,
          d1, d2, d3, b26Backend, b26Uncap, framePasses,
        }));
      }
    }

    // E28: Ordered 8x8 Bayer dither / checkerboard (kind == 16, p.z > 0) WebGPU vs WebGL2 parity,
    // binary transition check, exact 2-row checkerboard check, and partial-dirty / shifted box invariance.
    {
      const makeDither = (x, y, w, h, r, c0, c1, cell, start, span, dx, dy) => {
        const it = makeInst(x, y, w, h, 16);
        it[4] = r;
        it[6] = cell; it[7] = start;
        it[8] = c0[0]; it[9] = c0[1]; it[10] = c0[2]; it[11] = c0[3];
        it[12] = c1[0]; it[13] = c1[1]; it[14] = c1[2]; it[15] = c1[3];
        it[20] = 0; it[21] = span > 0 ? dx * span : 0; it[22] = span > 0 ? dy * span : 0;
        it[36] = r; it[37] = r; it[38] = r; it[39] = r;
        return it;
      };
      const makeDitherScene = (ox, oy) => pack(
        makeRect(0, 0, W, Hh, 24 / 255, 24 / 255, 30 / 255, 1),
        makeDither(ox, oy, 96, 32, 6, [30 / 255, 100 / 255, 240 / 255, 1], [245 / 255, 230 / 255, 211 / 255, 1], 1.0, 0.55, 0.40, 1.0, 0.0),
        makeDither(ox, oy + 40, 64, 4, 0, [1, 1, 1, 1], [17 / 255, 24 / 255, 39 / 255, 1], 2.0, 0.5, 0.0, 1.0, 0.0),
        makeDither(ox, oy + 52, 64, 16, 0, [1, 1, 1, 1], [0, 0, 0, 0], 2.0, 0.25, 0.5, 1.0, 0.0),
      );
      Hgpu.renderDirty(0, 0, -1, -1); Hgl.renderDirty(0, 0, -1, -1);
      const s0 = makeDitherScene(8, 12);
      const s1 = makeDitherScene(21, 19); // non-periodic shift (+13, +7) pt
      await presentGpu(Hgpu, s0.buf, s0.n, 24 / 255, 24 / 255, 30 / 255);
      const pxL0 = presentGl(Hgl, s0.buf, s0.n, 24 / 255, 24 / 255, 30 / 255);
      const pxG0 = await Hgpu.renderPixelsAsync();
      const dParity0 = diffPixels(pxG0, pxL0);

      // Partial dirty shifted frame on both backends (do not use presentGpu/Gl which force full dirty -1,-1)
      Hgpu.renderDirty(6, 10, 114, 80); Hgl.renderDirty(6, 10, 114, 80);
      for (let attempt = 0; attempt < 40; attempt++) {
        if (Hgpu.present(s1.buf, s1.n, 24 / 255, 24 / 255, 30 / 255) !== 'deferred') break;
        await new Promise((res) => setTimeout(res, 15));
      }
      Hgl.present(s1.buf, s1.n, 24 / 255, 24 / 255, 30 / 255);
      const pxLPartial = Hgl.renderPixels();
      const pxGPartial = await Hgpu.renderPixelsAsync();

      // Cold full frame for s1 (force full dirty redraw on both backends without tearing down GL state)
      Hgpu.renderDirty(0, 0, -1, -1); Hgl.renderDirty(0, 0, -1, -1);
      await presentGpu(Hgpu, s1.buf, s1.n, 24 / 255, 24 / 255, 30 / 255);
      const pxLCold = presentGl(Hgl, s1.buf, s1.n, 24 / 255, 24 / 255, 30 / 255);
      const pxGCold = await Hgpu.renderPixelsAsync();

      const dParity1 = diffPixels(pxGCold, pxLCold);
      const dPartG = diffPixels(pxGPartial, pxGCold);
      const dPartL = diffPixels(pxLPartial, pxLCold);

      // renderPixels() returns top-down rows
      const rowS = pxGCold.w * 4;
      const close3 = (px, idx, c, tol = 2) =>
        Math.abs(px[idx] - c[0]) <= tol && Math.abs(px[idx + 1] - c[1]) <= tol && Math.abs(px[idx + 2] - c[2]) <= tol;
      // Check box-local invariance across non-periodic shift (+13, +7)pt at SC
      let shimmer = 0;
      let nonBgMoved = 0;
      const dxPx = Math.round(13 * SC), dyPx = Math.round(7 * SC);
      for (let y = 0; y < Math.round(32 * SC); y++) {
        for (let x = 0; x < Math.round(96 * SC); x++) {
          const i0 = (Math.round(12 * SC) + y) * rowS + (Math.round(8 * SC) + x) * 4;
          const i1 = (Math.round(12 * SC) + dyPx + y) * rowS + (Math.round(8 * SC) + dxPx + x) * 4;
          if (pxG0.px[i0] !== pxGCold.px[i1] || pxG0.px[i0 + 1] !== pxGCold.px[i1 + 1] || pxG0.px[i0 + 2] !== pxGCold.px[i1 + 2]) shimmer++;
          if (pxG0.px[i0] !== 24 || pxG0.px[i0 + 1] !== 24 || pxG0.px[i0 + 2] !== 30) nonBgMoved++;
        }
      }
      // Check exact 2-row checkerboard at s1 checker box (21, 59), cell=2pt with exact RGBA (never confuse bg (24,24,30) with dark (17,24,39))
      let checkerBad = 0;
      for (let cy = 0; cy < 2; cy++) {
        for (let cx = 0; cx < 16; cx++) {
          const sx = Math.round((21 + cx * 2 + 1) * SC);
          const sy = Math.round((59 + cy * 2 + 1) * SC);
          const idx = sy * rowS + sx * 4;
          const wantTo = ((cx + cy) & 1) === 0;
          if (wantTo ? !close3(pxGCold.px, idx, [17, 24, 39], 1) : !close3(pxGCold.px, idx, [255, 255, 255], 1)) checkerBad++;
        }
      }
      // Check transparent-end dither box at s1 (21, 71): left edge exact white, right edge exact composited bg (24, 24, 30)
      let transBad = 0;
      for (let py = 2; py < Math.round(16 * SC) - 2; py++) {
        const yIdx = (Math.round(71 * SC) + py) * rowS;
        const leftIdx = yIdx + Math.round((21 + 4) * SC) * 4;
        const rightIdx = yIdx + Math.round((21 + 58) * SC) * 4;
        if (!close3(pxGCold.px, leftIdx, [255, 255, 255], 1)) transBad++;
        if (!close3(pxGCold.px, rightIdx, [24, 24, 30], 1)) transBad++;
      }
      // Every 2pt cell (4x4 physical px at 2x) inside the cell=2.0 horizontal ramp at s1 (21, 71) 64x16pt must be 100% uniform.
      let cellSplitGpu = 0, cellSplitGl = 0, cellWhite = 0, cellBg = 0;
      for (let cy = 0; cy < 8; cy++) {
        for (let cx = 0; cx < 32; cx++) {
          const x0 = Math.round((21 + cx * 2) * SC);
          const y0 = Math.round((71 + cy * 2) * SC);
          const i00 = y0 * rowS + x0 * 4;
          if (close3(pxGCold.px, i00, [255, 255, 255], 1)) cellWhite++;
          else if (close3(pxGCold.px, i00, [24, 24, 30], 1)) cellBg++;
          for (let dy = 0; dy < 4; dy++) {
            for (let dx = 0; dx < 4; dx++) {
              const ii = (y0 + dy) * rowS + (x0 + dx) * 4;
              if (pxGCold.px[ii] !== pxGCold.px[i00] || pxGCold.px[ii + 1] !== pxGCold.px[i00 + 1] ||
                  pxGCold.px[ii + 2] !== pxGCold.px[i00 + 2] || pxGCold.px[ii + 3] !== pxGCold.px[i00 + 3]) cellSplitGpu++;
              if (pxLCold.px[ii] !== pxLCold.px[i00] || pxLCold.px[ii + 1] !== pxLCold.px[i00 + 1] ||
                  pxLCold.px[ii + 2] !== pxLCold.px[i00 + 2] || pxLCold.px[ii + 3] !== pxLCold.px[i00 + 3]) cellSplitGl++;
            }
          }
        }
      }

      // 3x non-dyadic 2px shift (x = 0 -> 2/3 pt) on 64x16 pt default black->white dither across full 192x48 px
      let shift3xGpu = 0, shift3xGl = 0, parity3x = 0, black3x = 0, white3x = 0;
      const W3 = 80, H3 = 32, SC3 = 3;
      await Hgpu.renderInitAsync(W3, H3, SC3);
      Hgl.renderInit(W3, H3, SC3);
      const s3a = pack(
        makeRect(0, 0, W3, H3, 24 / 255, 24 / 255, 30 / 255, 1),
        makeDither(0, 4, 64, 16, 0, [0, 0, 0, 1], [1, 1, 1, 1], 1.0, 0.0, 1.0, 1.0, 0.0),
      );
      const s3b = pack(
        makeRect(0, 0, W3, H3, 24 / 255, 24 / 255, 30 / 255, 1),
        makeDither(2 / 3, 4, 64, 16, 0, [0, 0, 0, 1], [1, 1, 1, 1], 1.0, 0.0, 1.0, 1.0, 0.0),
      );
      Hgpu.renderDirty(0, 0, -1, -1); Hgl.renderDirty(0, 0, -1, -1);
      await presentGpu(Hgpu, s3a.buf, s3a.n, 24 / 255, 24 / 255, 30 / 255);
      const p3La = presentGl(Hgl, s3a.buf, s3a.n, 24 / 255, 24 / 255, 30 / 255);
      const p3Ga = await Hgpu.renderPixelsAsync();
      Hgpu.renderDirty(0, 0, -1, -1); Hgl.renderDirty(0, 0, -1, -1);
      await presentGpu(Hgpu, s3b.buf, s3b.n, 24 / 255, 24 / 255, 30 / 255);
      const p3Lb = presentGl(Hgl, s3b.buf, s3b.n, 24 / 255, 24 / 255, 30 / 255);
      const p3Gb = await Hgpu.renderPixelsAsync();
      parity3x = diffPixels(p3Ga, p3La).diffPixels + diffPixels(p3Gb, p3Lb).diffPixels;
      const r3 = p3Ga.w * 4;
      for (let py = 0; py < 48; py++) {
        for (let px = 0; px < 192; px++) {
          const ia = (12 + py) * r3 + px * 4;
          const ib = (12 + py) * r3 + (2 + px) * 4;
          if (p3Ga.px[ia] !== p3Gb.px[ib] || p3Ga.px[ia + 1] !== p3Gb.px[ib + 1] || p3Ga.px[ia + 2] !== p3Gb.px[ib + 2]) shift3xGpu++;
          if (p3La.px[ia] !== p3Lb.px[ib] || p3La.px[ia + 1] !== p3Lb.px[ib + 1] || p3La.px[ia + 2] !== p3Lb.px[ib + 2]) shift3xGl++;
          if (close3(p3Ga.px, ia, [0, 0, 0], 1)) black3x++;
          else if (close3(p3Ga.px, ia, [255, 255, 255], 1)) white3x++;
        }
      }
      // Restore 2x viewport for subsequent tests
      await Hgpu.renderInitAsync(W, Hh, SC);
      Hgl.renderInit(W, Hh, SC);

      const pass = dParity0.diffPixels === 0 && dParity1.diffPixels === 0 &&
        dPartG.diffPixels === 0 && dPartL.diffPixels === 0 &&
        shimmer === 0 && nonBgMoved > 4000 && checkerBad === 0 && transBad === 0 &&
        cellSplitGpu === 0 && cellSplitGl === 0 && cellWhite > 20 && cellBg > 20 &&
        shift3xGpu === 0 && shift3xGl === 0 && parity3x === 0 && black3x > 100 && white3x > 100;
      report.extras.push({
        name: 'E28_dither_kind16_parity',
        pass,
        diffPixels: dParity0.diffPixels + dParity1.diffPixels + dPartG.diffPixels + dPartL.diffPixels + parity3x,
        totalPixels: dParity0.totalPixels,
        maxDiff: Math.max(dParity0.maxDiff, dParity1.maxDiff, dPartG.maxDiff, dPartL.maxDiff),
        backend: 'webgpu',
        shimmer,
        nonBgMoved,
        checkerBad,
        transBad,
        cellSplitGpu,
        cellSplitGl,
        cellWhite,
        cellBg,
        shift3xGpu,
        shift3xGl,
        parity3x,
        black3x,
        white3x,
        diffs: { parity0: dParity0, parity1: dParity1, partialGpu: dPartG, partialGl: dPartL },
      });
      if (!pass) {
        report.ok = false;
        report.errors.push('E28 failed: ' + JSON.stringify({ dParity0, dParity1, dPartG, dPartL, shimmer, nonBgMoved, checkerBad, transBad, shift3xGpu, shift3xGl, parity3x }));
      }
    }

    // A real capture track, sampled as a rounded kind-4 picture. The only
    // explicit damage is far from it. Compare each update to a whole draw.
    for (const [H, win, backend] of [[Hgpu, wGpu, 'webgpu'], [Hgl, wGl, 'webgl2']]) {
      const source = win.document.createElement('canvas');
      source.width = 64; source.height = 48;
      const ctx = source.getContext('2d');
      const media = source.captureStream(0), track = media.getVideoTracks()[0];
      const player = win.document.createElement('video');
      player.muted = player.playsInline = true;
      player.srcObject = media;
      const id = H.streamOpen(), image = makeLayerImg(32, 32, 64, 64, 0);
      image[20] = 4194304 + id;
      image[4] = image[36] = image[37] = image[38] = image[39] = 12;
      let scene = pack(image);
      const check = (ok, step) => { if (!ok) throw new Error(backend + ' external video: ' + step); };
      const draw = async (partial) => {
        H.renderDirty(0, 0, partial ? 4 : -1, partial ? 4 : -1);
        const state = H.present(scene.buf, scene.n, 0, 0, 0);
        check(state !== 'deferred' && H.backendKind() === backend, state);
        return H.renderPixelsAsync();
      };
      const send = async (color) => {
        const shown = new Promise(resolve => player.requestVideoFrameCallback(resolve));
        ctx.fillStyle = color;
        ctx.fillRect(0, 0, source.width, source.height);
        track.requestFrame();
        await shown;
      };
      const verify = (step, expected, partial, full, clipped, notified = true) => {
        const d = diffPixels(partial, full);
        const pixels = partial || full;
        const center = pxAt(pixels.px, pixels.w, 64 * SC, 64 * SC);
        const corner = pxAt(pixels.px, pixels.w, 32 * SC, 32 * SC);
        const pass = notified && d.diffPixels === 0 && nearRgba(center, expected, 8) &&
          (!clipped || nearRgba(corner, [0, 0, 0, 255]));
        report.hostE2E.push({ name: 'external_video_' + step, backend, pass, center, corner, ...d });
        if (!pass) {
          report.ok = false;
          report.errors.push(backend + ' ' + step + ' ' + JSON.stringify({ center, corner, notified, d }));
        }
      };
      const compare = async (step, expected, clipped = true) => {
        verify(step, expected, await draw(true), await draw(false), clipped);
      };
      try {
        check(H.streamBindVideo(id, player, 1), 'bind');
        await draw(false);
        check(!H.streamVideoStats(id).ready, 'not ready');
        const playing = player.play();
        await send('#ff0000');
        await playing;
        await compare('first', [255, 0, 0, 255]);
        check(H.streamNext(id).endsWith(' 64 48'), 'initial size');
        await send('#00ff00');
        await compare('update', [0, 255, 0, 255]);
        check(H.streamNext(id) === '', 'no UI event on update');
        source.width = 96; source.height = 72;
        await send('#0000ff');
        await compare('resize', [0, 0, 255, 255]);
        check(H.streamNext(id).endsWith(' 96 72'), 'new size');
        H.streamUnbindVideo(id, 1);
        await compare('unbind', [0, 0, 0, 255]);
        check(!player.paused && player.srcObject === media, 'borrowed player');
        await send('#ff00ff');
        check(H.streamBindVideo(id, player, 2), 'rebind');
        H.streamUnbindVideo(id, 1);
        await compare('rebind', [255, 0, 255, 255]);
        check(H.streamVideoStats(id).framesUploaded === 1, 'duplicate upload');

        // The host owns only the muted player it creates for a raw capture track.
        const create = win.document.createElement;
        let owned;
        try {
          win.document.createElement = function(tag, ...args) {
            const el = create.call(this, tag, ...args);
            if (tag === 'video') owned = el;
            return el;
          };
          check(H.streamBindVideo(id, media, 3), 'capture track');
        } finally {
          win.document.createElement = create;
        }
        check(owned.muted && owned.srcObject === media, 'muted player');
        const shown = new Promise(resolve => owned.requestVideoFrameCallback(resolve));
        await send('#00ffff');
        await shown;
        await compare('capture', [0, 255, 255, 255]);
        H.streamUnbindVideo(id);
        check(owned.paused && !owned.srcObject && track.readyState === 'live', 'release player');

        // Hold a real player at HAVE_METADATA between notification and upload.
        // Exercise both an early draw and the media event during the seek.
        check(H.streamBindVideo(id, player), 'borrow again');
        await draw(false);
        H.streamNext(id);
        await send('#ff0000');
        Object.defineProperty(player, 'readyState', { configurable: true, value: 1 });
        try {
          await compare('seek_pending', [0, 255, 255, 255]);
          player.dispatchEvent(new win.Event('seeked'));
          await compare('seek_wait', [0, 255, 255, 255]);
        } finally {
          delete player.readyState;
        }
        player.dispatchEvent(new win.Event('seeked'));
        await compare('seek_resume', [255, 0, 0, 255]);
        if (H.streamNext(id) !== '') {
          report.ok = false;
          report.errors.push(backend + ' seek changed the reported size');
        }

        const push = makeInst(24, 24, 80, 80, 14), pop = makeInst(24, 24, 80, 80, 15);
        push[7] = 5; pop[11] = 1;
        const lens = makeInst(20, 20, 88, 88, 8);
        lens[7] = 3; lens[11] = 1; lens[12] = 1; lens[14] = 8; lens[15] = 1;
        for (const [name, capture, color, expected] of [
          ['blur', pack(push, image, pop), '#00ff00', [0, 255, 0, 255]],
          ['lens', pack(lens, image), '#0000ff', [0, 0, 255, 255]],
        ]) {
          scene = capture;
          await presentGpu(H, scene.buf, scene.n, 0, 0, 0);
          await draw(true); // establish the partial surface before changing pixels
          await send(color);
          await compare(name, expected, false);
        }

        // A retained offscreen layer is rebuilt by its owner only on a frame notice.
        const layer = 391, contents = pack(image);
        const rebuild = () => check(H.layerRender(layer, W * SC, Hh * SC, SC, contents.buf, contents.n), 'layer');
        scene = pack(makeLayerImg(0, 0, W, Hh, layer));
        try {
          rebuild();
          await draw(false);
          check(H.streamNext(id) === '', 'no ordinary frame notice');
          await send('#ff00ff');
          const updateLayer = async (step, expected) => {
            const notice = H.streamNext(id);
            if (notice.startsWith('f ')) rebuild();
            const partial = await draw(true);
            rebuild();
            verify(step, expected, partial, await draw(false), true, notice.startsWith('f '));
          };
          await updateLayer('layer_update', [255, 0, 255, 255]);
          H.streamUnbindVideo(id);
          await updateLayer('layer_clear', [0, 0, 0, 255]);
          check(H.streamBindVideo(id, player), 'layer rebind');
          H.streamUnbindVideo(id);
          check(H.streamBindVideo(id, player), 'rebind before draining clear');
          H.streamNext(id);
        } finally {
          H.layerDestroy(layer);
        }
        scene = contents;
        await draw(false);
        await send('#0000ff');
        check(H.streamNext(id) === '', 'released layer');
        await compare('layer_release', [0, 0, 255, 255]);

        if (backend === 'webgl2') {
          // Trigger actual glass eviction. In offscreen mode service the host's
          // frame request explicitly, never present a new frame without a wake.
          const glass = pack(image, makeLiquid(16, 16, 96, 96, 20, { blur: 6, tid: -1 }));
          await presentGpu(H, glass.buf, glass.n, 0, 0, 0);
          for (let i = 0; i < 180; i++) {
            H.renderDirty(0, 0, i ? 4 : -1, i ? 4 : -1);
            H.present(scene.buf, scene.n, 0, 0, 0);
          }
          const request = H.requestFrame;
          let woke = false;
          H.requestFrame = () => { woke = true; request(); };
          try {
            await send('#ff0000');
          } finally {
            H.requestFrame = request;
          }
          const partial = woke ? await draw(true) : null;
          verify('idle_glass', [255, 0, 0, 255], partial, await draw(false), true, woke);
        }
      } finally {
        H.streamClose(id);
        player.pause();
        player.srcObject = null;
        track.stop();
      }
    }

    report.uncapturedErrors.push(...wGpu.__uncaptured);
    report.hostLogs = wGpu.__hostLogs.slice();
    report.fallbackReason = Hgpu.backendInfo().fallbackReason;
    if (Hgpu.backendKind() !== 'webgpu' || report.fallbackReason !== null) {
      report.ok = false;
      report.errors.push('Main Hgpu iframe left webgpu: backend=' + Hgpu.backendKind() + ', reason=' + report.fallbackReason);
    }
    if (report.uncapturedErrors.length > 0) {
      report.ok = false;
      report.errors.push('WebGPU uncapturederror count: ' + report.uncapturedErrors.length);
    }

    Hgpu.stop();
    Hgl.stop();
    fGpu.remove();
    fGl.remove();
  } catch (err) {
    report.ok = false;
    report.errors.push(String(err && err.stack || err));
  }

  await fetch('/result', { method: 'POST', headers: { 'content-type': 'application/json' }, body: JSON.stringify(report) });
})();
</script></body></html>`;
}

async function main() {
  const chromeBin = findChrome();
  if (!chromeBin) {
    console.error('Could not find Chrome/Chromium binary. Set CHROME_BIN.');
    process.exit(1);
  }
  const hostJs = fs.readFileSync(HOST_JS_PATH, 'utf8');
  const hostWebgpuJs = fs.readFileSync(HOST_WEBGPU_JS_PATH, 'utf8');
  // WGSL select() evaluates both arms: blur 0 inset shadows must not reach mb_shadow (sigma 0), and the bare ink of a
  // glyph must not read the backdrop for both inks, so neither call may sit inside a select().
  {
    // comments blanked to spaces (newlines kept, so line numbers hold): a call or paren in a comment counts for nothing
    const src = hostWebgpuJs.replace(/\/\*[\s\S]*?\*\/|\/\/[^\n]*/g, (c) => c.replace(/[^\n]/g, ' '));
    const eager = [];
    for (const m of src.matchAll(/\bselect\s*\(/g)) {
      let i = m.index + m[0].length, depth = 1;
      while (depth > 0 && i < src.length) {
        const c = src[i++];
        if (c === '(') depth++;
        else if (c === ')') depth--;
      }
      const args = src.slice(m.index, i);
      if (/\b(mb_shadow|mb_adaptive_ink_at|mb_bare_ink_held)\s*\(/.test(args)) {
        eager.push('line ' + src.slice(0, m.index).split('\n').length);
      }
    }
    if (eager.length) throw new Error('web/host_webgpu.js evaluates mb_shadow / ink helpers eagerly in select(): ' + eager.join(', '));
    const branched = hostWebgpuJs.match(/if \(v_p\.w > 0\.0\) \{\s*sa = inb \* \(1\.0 - mb_shadow\(q, hh, hr, v_p\.w\)\);/g) || [];
    if (branched.length !== 2) throw new Error('Expected 2 branched inset shadows (basic + core ONE_KIND == 2) in web/host_webgpu.js, got ' + branched.length);
  }
  const prescanRe = /function\s+prescanFrame\s*\([^)]*\)\s*\{/g;
  const scanRunRe = /function\s+scanBatchRun\s*\([^)]*\)\s*\{/g;
  const prescanMatches = hostWebgpuJs.match(prescanRe) || [];
  const scanRunMatches = hostWebgpuJs.match(scanRunRe) || [];
  if (prescanMatches.length !== 1 || scanRunMatches.length !== 1) {
    throw new Error(`Expected exactly 1 prescanFrame and 1 scanBatchRun definition in web/host_webgpu.js, got prescan=${prescanMatches.length}, scanRun=${scanRunMatches.length}`);
  }
  const hostWebgpuJsProbed = hostWebgpuJs
    .replace(prescanRe, "$& if (typeof window !== 'undefined' && window.__scanCounts) window.__scanCounts.prescan++;")
    .replace(scanRunRe, "$& if (typeof window !== 'undefined' && window.__scanCounts) window.__scanCounts.scanRun++;");
  let resolveResult, rejectResult;
  const resultPromise = new Promise((res, rej) => { resolveResult = res; rejectResult = rej; });

  const server = http.createServer((req, res) => {
    const u = new URL(req.url, 'http://127.0.0.1');
    if (u.pathname === '/') {
      res.writeHead(200, { 'content-type': 'text/html; charset=utf-8' });
      res.end(buildHarnessHtml());
      return;
    }
    if (u.pathname === '/iframe') {
      res.writeHead(200, { 'content-type': 'text/html; charset=utf-8' });
      res.end(buildIframeHtml(u.searchParams.get('probe_scan') === '1'));
      return;
    }
    if (u.pathname === '/host.js') {
      res.writeHead(200, { 'content-type': 'application/javascript; charset=utf-8' });
      res.end(hostJs);
      return;
    }
    if (u.pathname === '/host_webgpu.js') {
      res.writeHead(200, { 'content-type': 'application/javascript; charset=utf-8' });
      res.end(u.searchParams.get('probe_scan') === '1' ? hostWebgpuJsProbed : hostWebgpuJs);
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
  const userDataDir = fs.mkdtempSync(path.join(os.tmpdir(), 'invar-wgpu-parity-'));
  const isHeadlessShell = path.basename(chromeBin).includes('headless');
  const args = [
    ...(isHeadlessShell ? [] : ['--headless=new']),
    '--enable-unsafe-webgpu',
    '--use-gl=angle',
    ...(process.platform === 'darwin'
      ? ['--use-angle=metal']
      : ['--use-angle=swiftshader', '--enable-unsafe-swiftshader']),
    '--enable-webgl',
    '--ignore-gpu-blocklist',
    '--no-first-run',
    '--no-default-browser-check',
    `--user-data-dir=${userDataDir}`,
    url,
  ];

  const child = spawn(chromeBin, args, { stdio: ['ignore', 'ignore', 'pipe'] });
  const timer = setTimeout(() => rejectResult(new Error('Timeout waiting for Chrome WebGPU parity test')), 90000);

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
    console.log(`Uncaptured WebGPU errors: ${report.uncapturedErrors.length}`);
    const printGroup = (title, list) => {
      const passed = list.filter((x) => x.pass).length;
      console.log(`\n${title} (${passed}/${list.length}):`);
      for (const r of list) {
        console.log(`  ${r.pass ? 'PASS' : 'FAIL'} ${r.name}: diffPixels=${r.diffPixels}/${r.totalPixels}, maxDiff=${r.maxDiff}, backend=${r.backend}`);
      }
    };
    printGroup('V1..V22 Optical & Shader Vectors', report.vectors);
    printGroup('H1..H17 Host E2E', report.hostE2E);
    printGroup('Extra PR3 Optical / Mesh / Async Export', report.extras);
    if (report.errors.length) {
      console.error('\nFallback reason:', report.fallbackReason);
      if (report.hostLogs && report.hostLogs.length) {
        console.error('Host logs:\n  ' + report.hostLogs.join('\n  '));
      }
      console.error('\nErrors:\n  ' + report.errors.join('\n  '));
    }
  }
  process.exit(report.ok ? 0 : 1);
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
