#!/usr/bin/env node
/**
 * Real-GPU Headless Chromium E2E test for `host_gpu3d` Gap 2 across BOTH
 * WebGPU (primary) and WebGL2 (fallback) via `web/host.js` + `web/host_webgpu.js`.
 *
 * Usage:
 *   node scripts/test-host-gpu3d-web.mjs [--json]
 *   CHROME_BIN=/path/to/chrome-headless-shell node scripts/test-host-gpu3d-web.mjs
 *   GPU3D_WARM_FILE=/path/to/file: written once the first WebGPU frame is read back (or the run ends without one), so
 *     a caller can keep other work off the CPU until the pipelines that frame needs are compiled.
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
const WARM_FILE = process.env.GPU3D_WARM_FILE || '';
const FIRST_FRAME_STEP = 'webgpu:first-frame';

// Renamed into place: whoever waits for the file never reads half of it.
function writeWarmFile(text) {
  if (!WARM_FILE) return;
  try {
    const part = `${WARM_FILE}.${process.pid}.part`;
    fs.writeFileSync(part, text + '\n');
    fs.renameSync(part, WARM_FILE);
  } catch (e) {
    console.error(`GPU3D_WARM_FILE not written: ${e && e.message || e}`);
  }
}

// MB the machine has read from its disks since boot, -1 where that is not known (only Linux says it).
function diskReadMB() {
  try {
    const disks = new Set(fs.readdirSync('/sys/block').filter((d) => !/^(loop|ram|zram|dm-|sr)/.test(d)));
    const rows = fs.readFileSync('/proc/diskstats', 'utf8').split('\n').map((ln) => ln.trim().split(/\s+/));
    return rows.reduce((sum, f) => sum + (disks.has(f[2]) ? Number(f[5]) * 512 / 1e6 : 0), 0);
  } catch { return -1; }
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
  try {
    entries = fs.readdirSync(cacheDir);
  } catch {
    return null;
  }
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
      path.join(base, 'chrome-linux', 'headless_shell'),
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
  for (const c of candidates) if (isExecutable(c)) return c;
  return null;
}

function findChromeBinary() {
  if (process.env.CHROME_BIN) {
    if (isExecutable(process.env.CHROME_BIN)) return process.env.CHROME_BIN;
    throw new Error(`CHROME_BIN is not executable: ${process.env.CHROME_BIN}`);
  }
  const home = os.homedir();
  for (const dir of [path.join(home, 'Library', 'Caches', 'ms-playwright'), path.join(home, '.cache', 'ms-playwright')]) {
    const found = findInPlaywrightCache(dir);
    if (found) return found;
  }
  for (const c of ['/Applications/Google Chrome.app/Contents/MacOS/Google Chrome', '/Applications/Chromium.app/Contents/MacOS/Chromium']) {
    if (isExecutable(c)) return c;
  }
  for (const name of ['google-chrome', 'chromium', 'chromium-browser', 'chrome-headless-shell']) {
    const res = spawnSync('which', [name], { encoding: 'utf8' });
    if (res.status === 0 && isExecutable(res.stdout.trim())) return res.stdout.trim();
  }
  throw new Error('No Chromium/Chrome binary found. Set CHROME_BIN.');
}

const IFRAME_HTML = `<!doctype html>
<html>
<head><meta charset="utf-8"><title>gpu3d iframe</title></head>
<body>
<canvas id="c" style="position:fixed;left:0;top:0;width:64px;height:64px"></canvas>
<textarea id="ime"></textarea>
<script src="/host.js"></script>
<script>
window.__ready = true;
</script>
</body>
</html>`;

const IFRAME_WRAP_HTML = `<!doctype html>
<html>
<head><meta charset="utf-8"><title>gpu3d iframe wrap</title></head>
<body>
<canvas id="c" style="position:fixed;left:0;top:0;width:64px;height:64px"></canvas>
<textarea id="ime"></textarea>
<script>
(() => {
  const rejectProbe = new URLSearchParams(location.search).get('REJECT_PROBE') === '1';
  const maskF32Filter = new URLSearchParams(location.search).get('MASK_F32_FILTER') === '1';
  window.__probeIntercepted = false;
  window.__pipes = [];
  window.__releaseProbe = null;
  window.__f32Masked = false;
  if (navigator.gpu && typeof navigator.gpu.requestAdapter === 'function') {
    const origReqAd = navigator.gpu.requestAdapter.bind(navigator.gpu);
    navigator.gpu.requestAdapter = async (...args) => {
      const ad = await origReqAd(...args);
      if (!ad) return ad;
      if (maskF32Filter) {
        const origHas = ad.features && ad.features.has ? ad.features.has.bind(ad.features) : () => false;
        const fakeFeatures = { has: (feat) => feat === 'float32-filterable' ? false : origHas(feat) };
        Object.defineProperty(ad, 'features', { value: fakeFeatures, configurable: true });
        window.__f32Masked = true;
      }
      const origReqDev = ad.requestDevice.bind(ad);
      ad.requestDevice = async (...dArgs) => {
        if (maskF32Filter && dArgs[0] && Array.isArray(dArgs[0].requiredFeatures)) {
          dArgs[0] = Object.assign({}, dArgs[0], {
            requiredFeatures: dArgs[0].requiredFeatures.filter((x) => x !== 'float32-filterable'),
          });
        }
        const dev = await origReqDev(...dArgs);
        // Each pipeline compiled off thread and how long it took: what a 'deferred' frame waits for.
        const origAsync = dev.createRenderPipelineAsync.bind(dev);
        dev.createRenderPipelineAsync = (desc) => {
          const c = desc.fragment && desc.fragment.constants;
          const job = { what: desc.label || (c ? 'kind ' + c.ONE_KIND + (c.SHORT_CLIP ? ' clip' : '') : desc.fragment?.entryPoint || 'pipeline'), t0: performance.now(), ms: -1 };
          const p = origAsync(desc);
          const end = () => { job.ms = Math.round(performance.now() - job.t0); };
          job.done = p.then(() => { end(); job.ok = true; }, end);
          window.__pipes.push(job);
          return p;
        };
        if (rejectProbe || !maskF32Filter) {
          let armed = false;
          let popDelayLeft = 0;
          const origCrp = dev.createRenderPipeline.bind(dev);
          const origPop = dev.popErrorScope.bind(dev);
          dev.createRenderPipeline = (desc) => {
            if (!window.__probeIntercepted && desc && desc.label === 'invar-gpu3d-depth-resolve-4x') {
              armed = true;
              popDelayLeft = 3;
            }
            return origCrp(desc);
          };
          window.__lastDevice = dev;
          dev.popErrorScope = () => {
            const p = origPop();
            if (armed && popDelayLeft > 0) {
              popDelayLeft--;
              if (popDelayLeft === 0) {
                armed = false;
                window.__probeIntercepted = true;
                return new Promise((res, rej) => {
                  window.__releaseProbe = () => {
                    if (rejectProbe) rej(new Error('synthetic probe reject'));
                    else p.then(res, rej);
                  };
                });
              }
            }
            return p;
          };
        } else {
          window.__lastDevice = dev;
        }
        return dev;
      };
      return ad;
    };
  }
})();
</script>
<script src="/host.js"></script>
<script>window.__ready = true;</script>
</body>
</html>`;

const MAIN_HTML = `<!doctype html>
<html>
<head><meta charset="utf-8"><title>gpu3d E2E</title></head>
<body>
<script>
(() => {
  const INST = 64;
  const LAYER_TEX = 12582912;
  const LAYER_DEPTH_TEX = 16777216;
  const CAP_SUPPORTED = 1, CAP_MSAA_4X = 2, CAP_FLOAT = 4, CAP_FLOAT_MSAA = 8, CAP_DEPTH_SAMPLE = 16, CAP_DEPTH_RESOLVE_4X = 32;
  const TGT_F16 = 1, TGT_DEPTH = 2, TGT_MSAA_4X = 4, TGT_MIPMAPS = 8;

  class Enc {
    constructor() { this.chunks = []; this.len = 0; }
    i32(v) { const b = new ArrayBuffer(4); new DataView(b).setInt32(0, v, true); this.chunks.push(new Uint8Array(b)); this.len += 4; }
    f32(v) { const b = new ArrayBuffer(4); new DataView(b).setFloat32(0, v, true); this.chunks.push(new Uint8Array(b)); this.len += 4; }
    bool(v) { this.i32(v ? 1 : 0); }
    str(s) {
      const u = new TextEncoder().encode(s || '');
      this.i32(u.length);
      if (u.length) { this.chunks.push(u); this.len += u.length; }
    }
    bytes(u) { this.i32(u.byteLength); this.chunks.push(u); this.len += u.byteLength; }
    finish() {
      const out = new Uint8Array(this.len);
      let off = 0;
      for (const c of this.chunks) { out.set(c, off); off += c.byteLength; }
      return out;
    }
  }

  function encPipeline({
    glslVs = '', glslFs = '',
    wgsl = '', wgslVs = 'vs_main', wgslFs = 'fs_main',
    uniformBlocks = [], textureBindings = [],
    streams = [{ stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }] }],
    colorFormat = 0, hasDepth = false, sampleCount = 1,
    topology = 0, cullMode = 0, frontFace = 0,
    depthTest = false, depthWrite = false, depthCompare = 0,
    blendEnabled = false,
    srcRgb = 1, dstRgb = 0, opRgb = 0, srcAlpha = 1, dstAlpha = 0, opAlpha = 0,
    polyOffset = false, polyFactor = 0, polyUnits = 0,
  }) {
    const allAttrs = [];
    const attrStream = [];
    streams.forEach((st, si) => st.attrs.forEach((a) => { allAttrs.push(a); attrStream.push(si); }));
    const e = new Enc();
    e.str(glslVs); e.str(glslFs); e.str(''); e.str('vs_main'); e.str('fs_main');
    e.i32(uniformBlocks.length);
    for (const [slot, name] of uniformBlocks) { e.i32(slot); e.str(name); }
    e.i32(textureBindings.length);
    for (const [ts, ss, name] of textureBindings) { e.i32(ts); e.i32(ss); e.str(name); }
    e.i32(streams[0].stride);
    e.i32(allAttrs.length);
    for (const a of allAttrs) { e.i32(a.loc); e.i32(a.fmt); e.i32(a.off); }
    e.i32(colorFormat); e.bool(hasDepth); e.i32(sampleCount);
    e.i32(topology); e.i32(cullMode); e.i32(frontFace);
    e.bool(depthTest); e.bool(depthWrite); e.i32(depthCompare);
    e.bool(blendEnabled);
    e.i32(srcRgb); e.i32(dstRgb); e.i32(opRgb); e.i32(srcAlpha); e.i32(dstAlpha); e.i32(opAlpha);
    // v0.2
    e.bool(polyOffset); e.f32(polyFactor); e.f32(polyUnits);
    e.i32(streams.length);
    for (const st of streams) { e.i32(st.stride); e.i32(st.stepMode); }
    for (const si of attrStream) e.i32(si);
    // v0.4 empty HLSL + v0.5 WGSL
    if (wgsl) {
      e.str(''); e.str(''); e.str('');
      e.str(wgsl); e.str(wgslVs); e.str(wgslFs);
    }
    return e.finish();
  }

  function encBatch(descs) {
    const e = new Enc();
    e.i32(descs.length);
    for (const d of descs) e.bytes(d);
    return e.finish();
  }

  function encPass({ clearColor = null, clearDepth = null, viewport = [0, 0, 64, 64], draws = [] }) {
    const e = new Enc();
    if (clearColor) { e.i32(1); for (let i = 0; i < 4; i++) e.f32(clearColor[i]); }
    else { e.i32(0); for (let i = 0; i < 4; i++) e.f32(0); }
    if (clearDepth !== null) { e.i32(1); e.f32(clearDepth); }
    else { e.i32(0); e.f32(1); }
    for (let i = 0; i < 4; i++) e.i32(viewport[i]);
    e.i32(draws.length);
    for (const d of draws) {
      e.i32(d.pipe);
      e.i32(d.vbs.length);
      for (const v of d.vbs) e.i32(v);
      e.i32(d.ib || 0);
      e.i32(d.ibU32 ? 1 : 0);
      e.i32(d.count);
      e.i32(d.first || 0);
      e.i32(d.inst === undefined ? 1 : d.inst);
      const us = d.uniforms || [];
      e.i32(us.length);
      for (const [slot, bid] of us) { e.i32(slot); e.i32(bid); }
      const ts = d.textures || [];
      e.i32(ts.length);
      for (const [tslot, sslot, tid, sid] of ts) { e.i32(tslot); e.i32(sslot); e.i32(tid); e.i32(sid); }
      if (d.scissor) { e.i32(1); for (let i = 0; i < 4; i++) e.i32(d.scissor[i]); }
      else { e.i32(0); e.i32(0); e.i32(0); e.i32(0); e.i32(0); }
    }
    return e.finish();
  }

  function setLayerImage(arr, x, y, w, h, layerId, off = 0) {
    arr[off + 0] = x; arr[off + 1] = y; arr[off + 2] = w; arr[off + 3] = h;
    arr[off + 4] = 0; arr[off + 5] = 4; arr[off + 6] = 0; arr[off + 7] = 0;
    arr[off + 8] = 1; arr[off + 9] = 1; arr[off + 10] = 1; arr[off + 11] = 1;
    arr[off + 12] = 0; arr[off + 13] = 0; arr[off + 14] = 1; arr[off + 15] = 1;
    arr[off + 16] = 0; arr[off + 17] = 0; arr[off + 18] = 1e9; arr[off + 19] = 1e9;
    arr[off + 20] = LAYER_TEX + layerId; arr[off + 21] = 0; arr[off + 22] = 0; arr[off + 23] = 0;
    arr[off + 40] = 0; arr[off + 41] = 0; arr[off + 42] = 1e9; arr[off + 43] = 1e9;
  }

  const pxAt = (buf, w, x, y) => {
    if (!buf) return [-1, -1, -1, -1];
    const i = (y * w + x) * 4;
    return [buf[i], buf[i + 1], buf[i + 2], buf[i + 3]];
  };
  const near = (a, b, tol = 3) => a.every((v, i) => Math.abs(v - b[i]) <= tol);
  const t0 = performance.now();
  const mark = (step) => {
    try {
      const msg = step + ' @' + Math.round(performance.now() - t0) + 'ms';
      if (navigator && typeof navigator.sendBeacon === 'function') {
        navigator.sendBeacon('/progress?s=' + encodeURIComponent(msg));
      } else {
        fetch('/progress?s=' + encodeURIComponent(msg), { method: 'POST', keepalive: true }).catch(() => {});
      }
    } catch {}
  };
  const waitUntil = async (fn, maxMs = 2000, stepMs = 15) => {
    const end = performance.now() + maxMs;
    while (!fn() && performance.now() < end) {
      await new Promise((r) => setTimeout(r, stepMs));
    }
    return !!fn();
  };

  // A pipeline is compiled off the main thread or a step a frame: made, then waited for. 1 once ready, 0 when it is not
  // taken or its compile fails.
  const settled = async (H, ids, maxMs = 45000) => {
    ids = Array.from(ids);
    const from = performance.now();
    await waitUntil(() => ids.every((id) => H.gpu3dPipelineStatus(id) !== 0), maxMs, 4);
    const st = ids.map((id) => H.gpu3dPipelineStatus(id));
    if (st.every((s) => s === 1)) return 1;
    mark('pipelines ' + ids.join() + ' after ' + Math.round(performance.now() - from) + 'ms: ' + st.join());
    return 0;
  };
  const makePipe = async (H, id, desc) => (H.gpu3dPipelineCreate(id, desc) === 1 ? settled(H, [id]) : 0);
  // A pass run until it no longer waits for a pipeline: the first one that samples a depth texture as a color has its
  // pipeline compiled once more (WebGPU). What it answered last.
  const ranOnce = async (H, pipeId, run) => {
    for (;;) {
      const ran = run();
      if (ran === 1 || H.gpu3dLastError() !== 4) return ran;
      if (H.gpu3dPipelineStatus(pipeId) !== 0 || !await settled(H, [pipeId])) return ran;
    }
  };
  const makePipes = async (H, ids, descs) => (H.gpu3dPipelinesCreate(ids, descs) === 1 ? settled(H, ids) : 0);

  // Presents until the frame is submitted. While it is 'deferred' it waits for a pipeline still compiling (iframe-wrap's
  // list) to end, not for a fixed time. A stuck compile is the host's to end: past INVAR_WEBGPU_TIMEOUT_MS (45 s here) it
  // goes to WebGL2, which ends this too, with nothing presented there; the limit is only for a frame deferred with nothing
  // compiling.
  async function presentCompiled(w, H, present) {
    const deadline = performance.now() + 60000;
    let status = present();
    while (status === 'deferred') {
      const going = w.__pipes.filter((j) => j.ms < 0);
      await Promise.race([...going.map((j) => j.done), new Promise((r) => setTimeout(r, going.length ? 500 : 25))]);
      if (H.backendKind() !== 'webgpu' || performance.now() >= deadline) break;
      status = present();
    }
    return status;
  }
  const wgpuShown = (H, status) => H.backendKind() === 'webgpu' && (status === 'presented' || status === 'pending-scope');
  // The pipelines compiled so far, slowest first, those still compiling before them.
  const pipesSaid = (w) => {
    const now = w.performance.now(); // (the iframe's clock, as t0)
    const ms = (j) => (j.ms < 0 ? Math.round(now - j.t0) : j.ms);
    const list = w.__pipes.slice().sort((a, b) => (a.ms < 0) === (b.ms < 0) ? ms(b) - ms(a) : a.ms < 0 ? -1 : 1);
    return list.length + ' [' + list.slice(0, 8).map((j) => j.what + ' ' + ms(j) + 'ms' + (j.ms < 0 ? ' still compiling' : '')).join(', ') + ']';
  };

  async function loadIframe(src) {
    const f = document.createElement('iframe');
    f.style.cssText = 'position:fixed;left:0;top:0;width:64px;height:64px;border:0;';
    f.src = src;
    document.body.appendChild(f);
    await new Promise((res, rej) => {
      const to = setTimeout(() => rej(new Error('iframe load timeout: ' + src)), 15000);
      f.addEventListener('load', () => { clearTimeout(to); res(); }, { once: true });
    });
    return f;
  }

  // Why the host left WebGPU (e.g. 'wgpu-pipeline-timeout:<pipeline>'), with what it logged about its pipelines.
  const fallbackSaid = (H, logs) => {
    let reason = '';
    try { reason = String(H.backendInfo().fallbackReason || ''); } catch {}
    const said = logs.filter((l) => /wgpu-pipeline-|pipeline.*(timeout|timed out|overdue)/i.test(l)).slice(-4);
    return (reason ? ' fallbackReason=' + reason : '') + (said.length ? ' logs=' + JSON.stringify(said) : '');
  };

  async function readCanvas(H, isWgpu, cw = 256, ch = 256) {
    if (isWgpu) {
      const res = await H.renderPixelsAsync();
      return res && res.px ? res.px : null;
    }
    const px = new Uint8Array(cw * ch * 4);
    const out = H.renderPixels();
    if (out && out.px) return out.px;
    if (out instanceof Uint8Array) return out;
    return px;
  }

  async function runBackendSuite(mode, onFirstFrame) {
    const W = 64, Hpx = 64;
    const GRID = 4, CW = W * GRID, CH = Hpx * GRID;
    const isWgpu = mode === 'webgpu';
    const qs = isWgpu ? 'INVAR_WEB_BACKEND=webgpu&INVAR_WEBGPU_TIMEOUT_MS=45000&REJECT_PROBE=0' : 'INVAR_WEB_BACKEND=webgl2';
    mark(mode + ':loadIframe');
    const f = await loadIframe((isWgpu ? '/iframe-wrap?' : '/iframe?') + qs);
    const w = f.contentWindow;
    const H = w.__mbhost;
    const checks = [];
    const capChecks = [];
    const logs = [];
    const errors = [];
    w.addEventListener('error', (e) => errors.push(String(e.message || e.error || e)));
    w.addEventListener('unhandledrejection', (e) => errors.push(String(e.reason || e)));
    const origLog = H.log;
    if (origLog) H.log = (s) => { logs.push(String(s)); origLog(s); };
    const said = w.console.error;
    w.console.error = (...a) => { mark('console: ' + a.join(' ').slice(0, 300)); said.apply(w.console, a); };
    const expectedLogIndices = new Set();
    const markExpectedLogsFrom = (startIdx) => {
      for (let i = startIdx; i < logs.length; i++) expectedLogIndices.add(i);
    };
    const record = (name, ok, detail) => { checks.push({ name, ok: !!ok, detail }); mark(mode + ':' + name + '=' + (ok ? 'OK' : 'FAIL')); };

    let capsDuringPending = -1;
    if (isWgpu) {
      w.addEventListener('invar:backend', (ev) => {
        if (ev && ev.detail && ev.detail.backend === 'webgpu') {
          capsDuringPending = H.gpu3dCaps();
          setTimeout(() => { if (typeof w.__releaseProbe === 'function') w.__releaseProbe(); }, 20);
        }
      });
    }
    mark(mode + ':renderInit');
    if (isWgpu) {
      await H.renderInitAsync(CW, CH, 1, { warmPipelines: 'none' });
      mark(mode + ':renderInitDone');
      if (H.backendKind() === 'webgpu') {
        await waitUntil(() => (H.gpu3dCaps() & CAP_DEPTH_RESOLVE_4X) !== 0, 15000, 10);
      }
    } else {
      H.renderInit(CW, CH, 1);
    }
    const actualBackend = H.backendKind();
    if (isWgpu && actualBackend === 'webgpu') {
      const capsAfterProbe = H.gpu3dCaps();
      const probeIntercepted = !!w.__probeIntercepted;
      capChecks.push({
        name: 'wgpu_depth_resolve_cap_gated_until_validated',
        ok: probeIntercepted && (capsDuringPending & CAP_DEPTH_RESOLVE_4X) === 0 && (capsAfterProbe & CAP_DEPTH_RESOLVE_4X) !== 0,
        detail: { probeIntercepted, capsDuringPending, capsAfter: capsAfterProbe },
      });
      mark('cap-gates:wgpu_depth_resolve_cap_gated_until_validated');
    } else if (isWgpu) {
      capChecks.push({ name: 'wgpu_depth_resolve_cap_gated_until_validated', ok: false, detail: { actual: actualBackend } });
    }
    let backendInfo = null;
    try { backendInfo = typeof H.backendInfo === 'function' ? H.backendInfo() : null; } catch (e) { backendInfo = { err: String(e) }; }
    let diag = null;
    if (actualBackend !== mode) {
      diag = { backendInfo, hasNavigatorGpu: !!(w.navigator && w.navigator.gpu), adapter: null, adapterErr: null };
      if (w.navigator && w.navigator.gpu && typeof w.navigator.gpu.requestAdapter === 'function') {
        try {
          const ad = await w.navigator.gpu.requestAdapter({ powerPreference: 'high-performance' })
            || await w.navigator.gpu.requestAdapter({});
          diag.adapter = ad ? {
            info: ad.info ? {
              vendor: ad.info.vendor, architecture: ad.info.architecture,
              device: ad.info.device, description: ad.info.description,
              isFallbackAdapter: ad.info.isFallbackAdapter,
            } : null,
            limits: ad.limits ? {
              maxTextureDimension2D: ad.limits.maxTextureDimension2D,
              maxTextureArrayLayers: ad.limits.maxTextureArrayLayers,
              maxStorageBufferBindingSize: ad.limits.maxStorageBufferBindingSize,
              maxUniformBufferBindingSize: ad.limits.maxUniformBufferBindingSize,
              maxBufferSize: ad.limits.maxBufferSize,
            } : null,
          } : null;
        } catch (e) { diag.adapterErr = String(e); }
      }
    }
    record('backend_selected', actualBackend === mode, { actualBackend, expected: mode, ...(diag ? { diag } : {}) });
    if (actualBackend !== mode) {
      f.remove();
      return { mode, actualBackend, caps: 0, checks, capChecks, logs, errors };
    }

    // Instrument WebGL2 to ensure zero readPixels / texImage2D inside gpu3dPassRun + present!
    let glReadsDuring3d = 0, glUploadsDuring3d = 0, trackGl = false;
    if (!isWgpu) {
      const cv = w.document.getElementById('c');
      const gl = cv.getContext('webgl2');
      if (gl) {
        const origRead = gl.readPixels.bind(gl);
        const origTexImg = gl.texImage2D.bind(gl);
        gl.readPixels = (...a) => { if (trackGl) glReadsDuring3d++; return origRead(...a); };
        gl.texImage2D = (...a) => { if (trackGl) glUploadsDuring3d++; return origTexImg(...a); };
      }
    }

    const caps = H.gpu3dCaps();
    const hasSup = (caps & CAP_SUPPORTED) !== 0;
    const hasMsaa = (caps & CAP_MSAA_4X) !== 0;
    const hasF16 = (caps & CAP_FLOAT) !== 0;
    const hasF16Msaa = (caps & CAP_FLOAT_MSAA) !== 0;
    const hasDepthSmp = (caps & CAP_DEPTH_SAMPLE) !== 0;
    const hasDepthRes4x = (caps & CAP_DEPTH_RESOLVE_4X) !== 0;
    record('caps_honest', hasSup && hasDepthSmp, { caps, hasMsaa, hasF16, hasF16Msaa, hasDepthSmp, hasDepthRes4x });

    const cropTile = (buf, slot) => {
      if (!buf) return null;
      const out = new Uint8Array(W * Hpx * 4);
      const ox = (slot % GRID) * W, oy = Math.floor(slot / GRID) * Hpx;
      for (let y = 0; y < Hpx; y++) {
        const srcOff = ((oy + y) * CW + ox) * 4;
        out.set(buf.subarray(srcOff, srcOff + W * 4), y * W * 4);
      }
      return out;
    };
    const presentBatch = async (lids, stopGlTrack = false) => {
      const inst = new Float64Array(INST * lids.length);
      for (let i = 0; i < lids.length; i++) {
        setLayerImage(inst, (i % GRID) * W, Math.floor(i / GRID) * Hpx, W, Hpx, lids[i], i * INST);
      }
      let full;
      if (isWgpu) {
        // Only 'deferred' (2D pipelines still compiling on first use) is submitted again; a submitted frame is read once.
        const status = await presentCompiled(w, H, () => H.present(inst, lids.length, 0, 0, 0));
        const at = 'layers [' + lids.join(',') + '] present=' + status + ' backend=' + H.backendKind() + ' ' + pipesSaid(w) + fallbackSaid(H, logs);
        if (!wgpuShown(H, status)) throw new Error('not presented: ' + at);
        full = await readCanvas(H, true, CW, CH);
        if (!full) throw new Error('empty readback: ' + at);
      } else {
        H.present(inst, lids.length, 0, 0, 0);
        if (stopGlTrack) trackGl = false;
        full = await readCanvas(H, false, CW, CH);
      }
      const out = new Map();
      for (let i = 0; i < lids.length; i++) out.set(lids[i], cropTile(full, i));
      return out;
    };
    const presentLayer = async (lid, stopGlTrack = false) => (await presentBatch([lid], stopGlTrack)).get(lid);

    // ---- Shaders ----
    // 1. Uniform + instancing + depth occlusion (2 streams: stream0=vec3 pos, stream1=vec4 offset+color_bias)
    const glslVsU = \`#version 300 es
layout(location=0) in vec3 a_pos;
layout(location=1) in vec4 a_inst;
layout(std140) uniform U { vec4 u_col; };
out vec4 v_col;
void main() {
  gl_Position = vec4(a_pos.xy + a_inst.xy, a_pos.z, 1.0);
  v_col = vec4(u_col.rgb * a_inst.z + vec3(0.0, 0.0, a_inst.w), 1.0);
}\`;
    const glslFsU = \`#version 300 es
precision highp float;
in vec4 v_col;
out vec4 o;
void main() { o = v_col; }\`;
    const wgslU = \`
struct U { col: vec4<f32> };
@group(0) @binding(0) var<uniform> u: U;
struct VOut { @builtin(position) pos: vec4<f32>, @location(0) col: vec4<f32> };
@vertex fn vs_main(@location(0) p: vec3<f32>, @location(1) inst: vec4<f32>) -> VOut {
  var o: VOut;
  o.pos = vec4<f32>(p.xy + inst.xy, p.z, 1.0);
  o.col = vec4<f32>(u.col.rgb * inst.z + vec3<f32>(0.0, 0.0, inst.w), 1.0);
  return o;
}
@fragment fn fs_main(v: VOut) -> @location(0) vec4<f32> { return v.col; }\`;

    // 2. Simple position+color shader for depth-write & MSAA tests
    const glslVsFlat = \`#version 300 es
layout(location=0) in vec3 a_pos;
layout(location=1) in vec4 a_col;
out vec4 v_col;
void main() { gl_Position = vec4(a_pos, 1.0); v_col = a_col; }\`;
    const glslFsFlat = \`#version 300 es
precision highp float;
in vec4 v_col;
out vec4 o;
void main() { o = v_col; }\`;
    const wgslFlat = \`
struct VOut { @builtin(position) pos: vec4<f32>, @location(0) col: vec4<f32> };
@vertex fn vs_main(@location(0) p: vec3<f32>, @location(1) c: vec4<f32>) -> VOut {
  var o: VOut;
  o.pos = vec4<f32>(p, 1.0);
  o.col = c;
  return o;
}
@fragment fn fs_main(v: VOut) -> @location(0) vec4<f32> { return v.col; }\`;

    // 3. Textured quad sampling color layer texture
    const glslVsTex = \`#version 300 es
layout(location=0) in vec2 a_pos;
layout(location=1) in vec2 a_uv;
out vec2 v_uv;
void main() { gl_Position = vec4(a_pos, 0.0, 1.0); v_uv = a_uv; }\`;
    const glslFsTex = \`#version 300 es
precision highp float;
uniform sampler2D u_tex;
in vec2 v_uv;
out vec4 o;
void main() { o = texture(u_tex, v_uv); }\`;
    const wgslTex = \`
@group(0) @binding(16) var t0: texture_2d<f32>;
@group(0) @binding(32) var s0: sampler;
struct VOut { @builtin(position) pos: vec4<f32>, @location(0) uv: vec2<f32> };
@vertex fn vs_main(@location(0) p: vec2<f32>, @location(1) uv: vec2<f32>) -> VOut {
  var o: VOut;
  o.pos = vec4<f32>(p, 0.0, 1.0);
  o.uv = uv;
  return o;
}
@fragment fn fs_main(v: VOut) -> @location(0) vec4<f32> { return textureSample(t0, s0, v.uv); }\`;

    // 4. Depth-texture reader shader (uses texelLoad/texelFetch + textureSample variant)
    const glslFsDepth = \`#version 300 es
precision highp float;
uniform sampler2D u_depth;
in vec2 v_uv;
out vec4 o;
void main() {
  ivec2 c = ivec2(clamp(v_uv * 64.0, vec2(0.0), vec2(63.0)));
  float d = texelFetch(u_depth, c, 0).r;
  o = vec4(d, d, d, 1.0);
}\`;
    const wgslDepth = \`
@group(0) @binding(16) var d0: texture_depth_2d;
@group(0) @binding(32) var s0: sampler;
struct VOut { @builtin(position) pos: vec4<f32>, @location(0) uv: vec2<f32> };
@vertex fn vs_main(@location(0) p: vec2<f32>, @location(1) uv: vec2<f32>) -> VOut {
  var o: VOut;
  o.pos = vec4<f32>(p, 0.0, 1.0);
  o.uv = uv;
  return o;
}
@fragment fn fs_main(v: VOut) -> @location(0) vec4<f32> {
  let d = textureSample(d0, s0, v.uv);
  return vec4<f32>(d, d, d, 1.0);
}\`;

    // ---- Create buffers & samplers ----
    // Near quad on upper-left (-0.9..0.1, 0.0..0.9, z=0.2), drawn first; far full-screen quad z=0.8 drawn second!
    const nearPos = new Float32Array([
      -0.8, 0.8, 0.2,  -0.8, 0.0, 0.2,   0.0, 0.0, 0.2,   0.0, 0.8, 0.2,
    ]);
    const idx16 = new Uint16Array([0, 1, 2, 0, 2, 3]);
    const idx32 = new Uint32Array([0, 1, 2, 0, 2, 3]);
    const instData = new Float32Array([
      0.0, 0.0, 1.0, 0.0, // instance 0: top-left, u_col * 1 + (0,0,0)
      0.8, 0.0, 0.0, 1.0, // instance 1: shifted right, pure blue
    ]);
    const uniInit = new Float32Array([0.0, 1.0, 0.0, 1.0]); // initial green, updated partially to red!
    const uniRedPatch = new Float32Array([1.0, 0.0]);
    const fsQuad = new Float32Array([
      -1, 1, 0, 0,   -1, -1, 0, 1,   1, -1, 1, 1,
      -1, 1, 0, 0,    1, -1, 1, 1,   1,  1, 1, 0,
    ]);
    // Depth split geometry: left half z=0.25 (red), right half z=0.75 (green)
    const depthSplitVerts = new Float32Array([
      -1,  1, 0.25, 1, 0, 0, 1,  -1, -1, 0.25, 1, 0, 0, 1,   0, -1, 0.25, 1, 0, 0, 1,
      -1,  1, 0.25, 1, 0, 0, 1,   0, -1, 0.25, 1, 0, 0, 1,   0,  1, 0.25, 1, 0, 0, 1,
       0,  1, 0.75, 0, 1, 0, 1,   0, -1, 0.75, 0, 1, 0, 1,   1, -1, 0.75, 0, 1, 0, 1,
       0,  1, 0.75, 0, 1, 0, 1,   1, -1, 0.75, 0, 1, 0, 1,   1,  1, 0.75, 0, 1, 0, 1,
    ]);
    // Far full-screen blue quad (z=0.8) drawn AFTER left z=0.25 & right z=0.75 -> must NOT occlude either!
    const farFullQuad = new Float32Array([
      -1,  1, 0.8, 0, 0, 1, 1,  -1, -1, 0.8, 0, 0, 1, 1,   1, -1, 0.8, 0, 0, 1, 1,
      -1,  1, 0.8, 0, 0, 1, 1,   1, -1, 0.8, 0, 0, 1, 1,   1,  1, 0.8, 0, 0, 1, 1,
    ]);
    // Diagonal triangle for MSAA edge coverage test
    const diagTri = new Float32Array([
      -0.8, 0.8, 0.5, 1, 0, 0, 1,
      -0.8, -0.8, 0.5, 1, 0, 0, 1,
       0.8, -0.8, 0.5, 1, 0, 0, 1,
    ]);

    record('buf_create_all',
      H.gpu3dBufferCreate(1, 0, new Uint8Array(nearPos.buffer)) &&
      H.gpu3dBufferCreate(2, 1, new Uint8Array(idx16.buffer)) &&
      H.gpu3dBufferCreate(3, 2, new Uint8Array(idx32.buffer)) &&
      H.gpu3dBufferCreate(4, 0, new Uint8Array(instData.buffer)) &&
      H.gpu3dBufferCreate(5, 3, new Uint8Array(uniInit.buffer)) &&
      H.gpu3dBufferCreate(6, 0, new Uint8Array(fsQuad.buffer)) &&
      H.gpu3dBufferCreate(7, 0, new Uint8Array(depthSplitVerts.buffer)) &&
      H.gpu3dBufferCreate(8, 0, new Uint8Array(farFullQuad.buffer)) &&
      H.gpu3dBufferCreate(9, 0, new Uint8Array(diagTri.buffer)),
      {}
    );
    // Partial uniform update: green -> red!
    record('buf_update_partial', H.gpu3dBufferUpdate(5, 0, new Uint8Array(uniRedPatch.buffer)) === 1, {});
    record('samp_create',
      H.gpu3dSamplerCreate(1, 0, 0, 0, 0, 0) === 1 && // Nearest Clamp
      H.gpu3dSamplerCreate(2, 0, 0, 1, 1, 0) === 1,   // Linear Clamp
      {}
    );

    // ---- Test 1: Atomic batch pipeline creation + partial failure rollback ----
    const dInst = encPipeline({
      glslVs: glslVsU, glslFs: glslFsU, wgsl: wgslU,
      uniformBlocks: [[0, 'U']],
      streams: [
        { stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }] },
        { stride: 16, stepMode: 1, attrs: [{ loc: 1, fmt: 3, off: 0 }] },
      ],
      hasDepth: true, depthTest: true, depthWrite: true, depthCompare: 2,
    });
    const dDepthSplit = encPipeline({
      glslVs: glslVsFlat, glslFs: glslFsFlat, wgsl: wgslFlat,
      streams: [{ stride: 28, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }, { loc: 1, fmt: 3, off: 12 }] }],
      hasDepth: true, depthTest: true, depthWrite: true, depthCompare: 2,
    });
    const dTex = encPipeline({
      glslVs: glslVsTex, glslFs: glslFsTex, wgsl: wgslTex,
      textureBindings: [[0, 0, 'u_tex']],
      streams: [{ stride: 16, stepMode: 0, attrs: [{ loc: 0, fmt: 1, off: 0 }, { loc: 1, fmt: 1, off: 8 }] }],
    });
    const dReadDepth = encPipeline({
      glslVs: glslVsTex, glslFs: glslFsDepth, wgsl: wgslDepth,
      textureBindings: [[0, 0, 'u_depth']],
      streams: [{ stride: 16, stepMode: 0, attrs: [{ loc: 0, fmt: 1, off: 0 }, { loc: 1, fmt: 1, off: 8 }] }],
    });
    const dBad = isWgpu
      ? encPipeline({ glslVs: glslVsTex, glslFs: glslFsTex, wgsl: '' }) // empty WGSL rejected on WebGPU
      : encPipeline({ glslVs: '#version 300 es\\nINVALID', glslFs: glslFsTex, wgsl: wgslTex });

    record('batch_empty_ok', H.gpu3dPipelinesCreate(new Int32Array(0), encBatch([])) === 1, {});
    record('batch_dup_rejected', H.gpu3dPipelinesCreate(new Int32Array([10, 10]), encBatch([dInst, dDepthSplit])) === 0, {});
    record('batch_ok', await makePipes(H, new Int32Array([1, 2, 3, 4]), encBatch([dInst, dDepthSplit, dTex, dReadDepth])) === 1, {});
    // Partial failure must fail atomically and keep pipeline 1 working!
    record('batch_partial_fail', await makePipes(H, new Int32Array([1, 99]), encBatch([dDepthSplit, dBad])) === 0, {});

    // ---- Test 2: Instancing + partial uniform update + multi-stream + scissor + shader_view composition (zero GL readPixels/texImage2D) ----
    if (!isWgpu) { glReadsDuring3d = 0; glUploadsDuring3d = 0; trackGl = true; }
    const passInstOk = H.gpu3dPassRun(1, W, Hpx, TGT_DEPTH, encPass({
      clearColor: [0, 0, 0, 1],
      clearDepth: 1.0,
      viewport: [0, 0, W, Hpx],
      draws: [{
        pipe: 1, vbs: [1, 4], ib: 2, ibU32: false, count: 6, first: 0, inst: 2,
        uniforms: [[0, 5]],
      }],
    }));
    const instCanvas = await presentLayer(1, true);
    if (onFirstFrame) {
      // From the first of the pipelines compiled for it to the last, those still compiling for later left out.
      const done = w.__pipes.filter((j) => j.ms >= 0);
      onFirstFrame(Math.round(Math.max(...done.map((j) => j.t0 + j.ms)) - Math.min(...done.map((j) => j.t0))));
    }
    const pxInst0 = pxAt(instCanvas, W, 16, 16); // instance 0 top-left: red
    const pxInst1 = pxAt(instCanvas, W, 44, 16); // instance 1 top-right: blue
    const pxBgBot = pxAt(instCanvas, W, 32, 56); // bottom: clear black
    record('instanced_uniform_present',
      passInstOk === 1 && near(pxInst0, [255, 0, 0, 255]) && near(pxInst1, [0, 0, 255, 255]) && near(pxBgBot, [0, 0, 0, 255]),
      { passInstOk, pxInst0, pxInst1, pxBgBot }
    );
    if (!isWgpu) {
      record('webgl2_zero_readback_upload', glReadsDuring3d === 0 && glUploadsDuring3d === 0, { glReadsDuring3d, glUploadsDuring3d });
    }

    // ---- Test 1b: WebGPU async batch rollback & overlapping pending ID guard ----
    // Runs after first presentLayer so ww.cv exists and readCanvas(H, true) really flushes the queue.
    let pendingTest1b = null;
    if (isWgpu) {
      const dBadEntry = encPipeline({
        glslVs: glslVsFlat, glslFs: glslFsFlat, wgsl: wgslFlat, wgslVs: 'vs_nonexistent', wgslFs: 'fs_main',
        streams: [{ stride: 28, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }, { loc: 1, fmt: 3, off: 12 }] }],
      });
      const logStart = logs.length;
      const asyncNewBatchAccepted = H.gpu3dPipelinesCreate(new Int32Array([50, 51]), encBatch([dDepthSplit, dBadEntry]));
      // Overwrite existing pipeline 1 alongside invalid entry point: accepted while settled.
      const asyncOverwriteAccepted = H.gpu3dPipelinesCreate(new Int32Array([1, 99]), encBatch([dDepthSplit, dBadEntry]));
      // Overlapping pending ID 1 while the previous batch for ID 1 is still unsettled must fail synchronously.
      const asyncOverlapRejected = H.gpu3dPipelinesCreate(new Int32Array([1, 201]), encBatch([dDepthSplit, dBadEntry]));
      // Flush the WebGPU device queue + wait for both batch rollbacks to settle.
      await readCanvas(H, true, CW, CH);
      await waitUntil(() => logs.slice(logStart).filter((l) => /pipeline batch rolled back/i.test(l)).length >= 2, 10000, 15);
      await new Promise((r) => setTimeout(r, 30));
      const newLogs = logs.slice(logStart);
      markExpectedLogsFrom(logStart);
      const p50After = H.gpu3dPassRun(16, W, Hpx, TGT_DEPTH, encPass({
        clearColor: [0, 0, 0, 1], clearDepth: 1.0,
        draws: [{ pipe: 50, vbs: [7], count: 12, inst: 1 }],
      }));
      const p51After = H.gpu3dPassRun(16, W, Hpx, 0, encPass({
        clearColor: [0, 0, 0, 1],
        draws: [{ pipe: 51, vbs: [7], count: 12, inst: 1 }],
      }));
      const p99After = H.gpu3dPassRun(16, W, Hpx, 0, encPass({
        clearColor: [0, 0, 0, 1],
        draws: [{ pipe: 99, vbs: [7], count: 12, inst: 1 }],
      }));
      const p201After = H.gpu3dPassRun(16, W, Hpx, 0, encPass({
        clearColor: [0, 0, 0, 1],
        draws: [{ pipe: 201, vbs: [7], count: 12, inst: 1 }],
      }));
      const p1RestoredOk = H.gpu3dPassRun(16, W, Hpx, TGT_DEPTH, encPass({
        clearColor: [0, 0, 0, 1], clearDepth: 1.0,
        draws: [{ pipe: 1, vbs: [1, 4], ib: 2, ibU32: false, count: 6, first: 0, inst: 2, uniforms: [[0, 5]] }],
      }));
      const rollbackCount = newLogs.filter((l) => /pipeline batch rolled back/i.test(l)).length;
      // After rollback settles, ID 1 is no longer pending so replacing it with a valid batch succeeds.
      const logSettleStart = logs.length;
      const rebindAfterSettle = await makePipes(H, new Int32Array([1]), encBatch([dInst]));
      markExpectedLogsFrom(logSettleStart);
      pendingTest1b = { asyncNewBatchAccepted, asyncOverwriteAccepted, asyncOverlapRejected, rollbackCount, p50After, p51After, p99After, p201After, p1RestoredOk, rebindAfterSettle };
    }

    // ---- Test 1c: WebGPU cross-chunk atomic batch rollback via gpu3dBatchGroupSet ----
    let crossChunkCheck = null;
    if (isWgpu) {
      const dBadEntry = encPipeline({
        glslVs: glslVsFlat, glslFs: glslFsFlat, wgsl: wgslFlat, wgslVs: 'vs_nonexistent', wgslFs: 'fs_main',
        streams: [{ stride: 28, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }, { loc: 1, fmt: 3, off: 12 }] }],
      });
      const base250Ok = await makePipe(H, 250, dInst);
      const ids256 = new Int32Array(256);
      ids256[0] = 250;
      const descs256 = [dDepthSplit];
      for (let i = 1; i < 256; i++) {
        ids256[i] = 299 + i;
        descs256.push(dDepthSplit);
      }
      const x1LogStart = logs.length;
      H.gpu3dBatchGroupSet(100);
      const x1c1 = H.gpu3dPipelinesCreate(ids256, encBatch(descs256));
      const x1c2 = H.gpu3dPipelinesCreate(new Int32Array([555]), encBatch([dBadEntry]));
      H.gpu3dBatchGroupSet(0);
      const x1OverlapRejected = H.gpu3dPipelinesCreate(new Int32Array([300]), encBatch([dDepthSplit]));
      await readCanvas(H, true, CW, CH);
      await waitUntil(() => logs.slice(x1LogStart).some((l) => /pipeline batch rolled back/i.test(l)), 15000, 15);
      await new Promise((r) => setTimeout(r, 20));
      markExpectedLogsFrom(x1LogStart);
      const p300After = H.gpu3dPassRun(17, W, Hpx, TGT_DEPTH, encPass({ clearColor: [0, 0, 0, 1], clearDepth: 1.0, draws: [{ pipe: 300, vbs: [7], count: 12, inst: 1 }] }));
      const p554After = H.gpu3dPassRun(17, W, Hpx, TGT_DEPTH, encPass({ clearColor: [0, 0, 0, 1], clearDepth: 1.0, draws: [{ pipe: 554, vbs: [7], count: 12, inst: 1 }] }));
      const p555After = H.gpu3dPassRun(17, W, Hpx, TGT_DEPTH, encPass({ clearColor: [0, 0, 0, 1], clearDepth: 1.0, draws: [{ pipe: 555, vbs: [7], count: 12, inst: 1 }] }));
      const p250Restored1 = H.gpu3dPassRun(17, W, Hpx, TGT_DEPTH, encPass({
        clearColor: [0, 0, 0, 1], clearDepth: 1.0,
        draws: [{ pipe: 250, vbs: [1, 4], ib: 2, ibU32: false, count: 6, first: 0, inst: 2, uniforms: [[0, 5]] }],
      }));

      // Byte-budget-style 2-chunk async failure (distinct group 101)
      const x2LogStart = logs.length;
      H.gpu3dBatchGroupSet(101);
      const x2c1 = H.gpu3dPipelinesCreate(new Int32Array([250, 600]), encBatch([dDepthSplit, dDepthSplit]));
      const x2c2 = H.gpu3dPipelinesCreate(new Int32Array([601]), encBatch([dBadEntry]));
      H.gpu3dBatchGroupSet(0);
      await readCanvas(H, true, CW, CH);
      await waitUntil(() => logs.slice(x2LogStart).some((l) => /pipeline batch rolled back/i.test(l)), 15000, 15);
      await new Promise((r) => setTimeout(r, 20));
      markExpectedLogsFrom(x2LogStart);
      const p600After = H.gpu3dPassRun(17, W, Hpx, TGT_DEPTH, encPass({ clearColor: [0, 0, 0, 1], clearDepth: 1.0, draws: [{ pipe: 600, vbs: [7], count: 12, inst: 1 }] }));
      const p601After = H.gpu3dPassRun(17, W, Hpx, TGT_DEPTH, encPass({ clearColor: [0, 0, 0, 1], clearDepth: 1.0, draws: [{ pipe: 601, vbs: [7], count: 12, inst: 1 }] }));
      const p250Restored2 = H.gpu3dPassRun(17, W, Hpx, TGT_DEPTH, encPass({
        clearColor: [0, 0, 0, 1], clearDepth: 1.0,
        draws: [{ pipe: 250, vbs: [1, 4], ib: 2, ibU32: false, count: 6, first: 0, inst: 2, uniforms: [[0, 5]] }],
      }));

      // Synchronous chunk-2 failure inside group 102 immediately rolls back chunk 1 without awaiting.
      const x3LogStart = logs.length;
      H.gpu3dBatchGroupSet(102);
      const x3c1 = H.gpu3dPipelinesCreate(new Int32Array([250, 610]), encBatch([dDepthSplit, dDepthSplit]));
      const x3c2 = H.gpu3dPipelinesCreate(new Int32Array([611]), encBatch([dBad]));
      H.gpu3dBatchGroupSet(0);
      markExpectedLogsFrom(x3LogStart);
      const p610After = H.gpu3dPassRun(17, W, Hpx, TGT_DEPTH, encPass({ clearColor: [0, 0, 0, 1], clearDepth: 1.0, draws: [{ pipe: 610, vbs: [7], count: 12, inst: 1 }] }));
      const p611After = H.gpu3dPassRun(17, W, Hpx, TGT_DEPTH, encPass({ clearColor: [0, 0, 0, 1], clearDepth: 1.0, draws: [{ pipe: 611, vbs: [7], count: 12, inst: 1 }] }));
      const p250Restored3 = H.gpu3dPassRun(17, W, Hpx, TGT_DEPTH, encPass({
        clearColor: [0, 0, 0, 1], clearDepth: 1.0,
        draws: [{ pipe: 250, vbs: [1, 4], ib: 2, ibU32: false, count: 6, first: 0, inst: 2, uniforms: [[0, 5]] }],
      }));

      crossChunkCheck = {
        base250Ok, x1c1, x1c2, x1OverlapRejected, p300After, p554After, p555After, p250Restored1,
        x2c1, x2c2, p600After, p601After, p250Restored2,
        x3c1, x3c2, p610After, p611After, p250Restored3,
      };
    }

    // ---- Test 3: Depth occlusion [0, 1] + 1x depth texture sampling (read together with layer 16 in one presentBatch!) ----
    const passDepthOk = H.gpu3dPassRun(2, W, Hpx, TGT_DEPTH, encPass({
      clearColor: [0, 0, 0, 1],
      clearDepth: 1.0,
      viewport: [0, 0, W, Hpx],
      draws: [
        { pipe: 2, vbs: [7], count: 12, inst: 1 }, // left z=0.25 red, right z=0.75 green
        { pipe: 2, vbs: [8], count: 6, inst: 1 },  // far full-screen z=0.8 blue -> occluded!
      ],
    }));
    const passTexOk = H.gpu3dPassRun(3, W, Hpx, 0, encPass({
      clearColor: [0, 0, 0, 1],
      draws: [{ pipe: 3, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_TEX + 2, 1]] }],
    }));
    const passDsOk = H.gpu3dPassRun(4, W, Hpx, 0, encPass({
      clearColor: [0, 0, 0, 1],
      draws: [{ pipe: 4, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_DEPTH_TEX + 2, 1]] }],
    }));
    const batchB = await presentBatch(isWgpu ? [16, 17, 2, 3, 4] : [2, 3, 4]);
    if (pendingTest1b) {
      const p1Canvas = batchB.get(16);
      const t = pendingTest1b;
      record('batch_async_nonempty_bad_entrypoint_rollback',
        t.asyncNewBatchAccepted === 1 && t.asyncOverwriteAccepted === 1 && t.asyncOverlapRejected === 0 &&
        t.rollbackCount === 2 && t.p50After === 0 && t.p51After === 0 && t.p99After === 0 && t.p201After === 0 &&
        t.p1RestoredOk === 1 && t.rebindAfterSettle === 1 &&
        near(pxAt(p1Canvas, W, 16, 16), [255, 0, 0, 255]) && near(pxAt(p1Canvas, W, 44, 16), [0, 0, 255, 255]),
        { ...t, p1Tl: pxAt(p1Canvas, W, 16, 16), p1Tr: pxAt(p1Canvas, W, 44, 16) }
      );
    }
    if (crossChunkCheck) {
      const c250 = batchB.get(17);
      const x = crossChunkCheck;
      record('batch_group_cross_chunk_rollback',
        x.base250Ok === 1 &&
        x.x1c1 === 1 && x.x1c2 === 1 && x.x1OverlapRejected === 0 &&
        x.p300After === 0 && x.p554After === 0 && x.p555After === 0 && x.p250Restored1 === 1 &&
        x.x2c1 === 1 && x.x2c2 === 1 && x.p600After === 0 && x.p601After === 0 && x.p250Restored2 === 1 &&
        x.x3c1 === 1 && x.x3c2 === 0 && x.p610After === 0 && x.p611After === 0 && x.p250Restored3 === 1 &&
        near(pxAt(c250, W, 16, 16), [255, 0, 0, 255]) && near(pxAt(c250, W, 44, 16), [0, 0, 255, 255]),
        { ...x, p250Tl: pxAt(c250, W, 16, 16), p250Tr: pxAt(c250, W, 44, 16) }
      );
    }
    const occCanvas = batchB.get(2);
    const occL = pxAt(occCanvas, W, 16, 32);
    const occR = pxAt(occCanvas, W, 48, 32);
    record('depth_occlusion_01',
      passDepthOk === 1 && near(occL, [255, 0, 0, 255]) && near(occR, [0, 255, 0, 255]),
      { passDepthOk, occL, occR }
    );
    const texCanvas = batchB.get(3);
    const texL = pxAt(texCanvas, W, 16, 32);
    const texR = pxAt(texCanvas, W, 48, 32);
    record('color_texture_sample',
      passTexOk === 1 && near(texL, [255, 0, 0, 255]) && near(texR, [0, 255, 0, 255]),
      { passTexOk, texL, texR }
    );
    const expDepthByte = (z) => Math.round((isWgpu ? z : z * 0.5 + 0.5) * 255);
    const expD025 = expDepthByte(0.25);
    const expD075 = expDepthByte(0.75);
    const dsCanvas = batchB.get(4);
    const dsL = pxAt(dsCanvas, W, 16, 32);
    const dsR = pxAt(dsCanvas, W, 48, 32);
    record('depth_sample_1x',
      passDsOk === 1 && Math.abs(dsL[0] - expD025) <= 6 && Math.abs(dsR[0] - expD075) <= 6 && dsL[0] < dsR[0],
      { passDsOk, dsL, dsR, expD025, expD075 }
    );

    // ---- Test 3a: Binding LAYER_DEPTH_TEX to a float texture_2d<f32> slot with textureSample (1x & 4x) ----
    {
      const glslFsDepthFloat = \`#version 300 es
precision highp float;
uniform sampler2D u_tex;
in vec2 v_uv;
out vec4 o;
void main() {
  float v = texture(u_tex, v_uv).r;
  o = vec4(v, 0.0, 0.0, 1.0);
}\`;
      const wgslDepthFloat = \`
struct VOut { @builtin(position) pos: vec4f, @location(0) uv: vec2f };
@vertex fn vs_main(@location(0) p: vec2f, @location(1) uv: vec2f) -> VOut {
  var o: VOut;
  o.pos = vec4f(p, 0.0, 1.0);
  o.uv = uv;
  return o;
}
@group(0) @binding(16) var t0: texture_2d<f32>;
@group(0) @binding(32) var s0: sampler;
@fragment fn fs_main(in: VOut) -> @location(0) vec4f {
  let v = textureSample(t0, s0, in.uv).r;
  return vec4f(v, 0.0, 0.0, 1.0);
}\`;
      const dFloatTexPipe = encPipeline({
        glslVs: glslVsTex, glslFs: glslFsDepthFloat, wgsl: wgslDepthFloat,
        textureBindings: [[0, 0, 'u_tex']],
        streams: [{ stride: 16, stepMode: 0, attrs: [{ loc: 0, fmt: 1, off: 0 }, { loc: 1, fmt: 1, off: 8 }] }],
      });
      const p151Ok = await makePipe(H, 151, dFloatTexPipe) === 1;
      const p152Ok = await makePipe(H, 152, dFloatTexPipe) === 1;
      const colSrcOk = H.gpu3dPassRun(150, W, Hpx, 0, encPass({
        clearColor: [1, 0, 0, 1], draws: [],
      })) === 1;
      const depth1xSrcOk = H.gpu3dPassRun(151, W, Hpx, TGT_DEPTH, encPass({
        clearColor: [0, 0, 0, 1], clearDepth: 1.0,
        draws: [{ pipe: 2, vbs: [7], count: 12, inst: 1 }],
      })) === 1;
      const runFloatTex = (dst, tid, sid, pipeId) => ranOnce(H, pipeId, () => H.gpu3dPassRun(dst, W, Hpx, 0, encPass({
        clearColor: [0, 0, 0, 1],
        draws: [{ pipe: pipeId, vbs: [6], count: 6, inst: 1, textures: [[0, 0, tid, sid]] }],
      })));
      // Order A (pipe 151): color first -> 1x depth -> color again
      const colA1 = await runFloatTex(152, LAYER_TEX + 150, 2, 151) === 1;
      const depA1 = await runFloatTex(153, LAYER_DEPTH_TEX + 151, 1, 151) === 1;
      const colA2 = await runFloatTex(154, LAYER_TEX + 150, 2, 151) === 1;
      // Order B (pipe 152): 1x depth first -> color -> 1x depth again
      const depB1 = await runFloatTex(155, LAYER_DEPTH_TEX + 151, 1, 152) === 1;
      const colB1 = await runFloatTex(156, LAYER_TEX + 150, 2, 152) === 1;
      const depB2 = await runFloatTex(157, LAYER_DEPTH_TEX + 151, 1, 152) === 1;
      // Linear sampler (id 2) with depth in float slot must fail explicitly (WebGPU).
      const linLogStart = logs.length;
      const linRej = isWgpu ? (await runFloatTex(158, LAYER_DEPTH_TEX + 151, 2, 151) === 0) : true;
      if (isWgpu) markExpectedLogsFrom(linLogStart);
      // 4x MSAA depth resolve -> float slot
      let dep4xSrcOk = true, dep4xReadOk = true, dep4xLinRej = true;
      if (hasMsaa && hasDepthRes4x) {
        const p4xSplit = await makePipe(H, 153, encPipeline({
          glslVs: glslVsFlat, glslFs: glslFsFlat, wgsl: wgslFlat,
          streams: [{ stride: 28, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }, { loc: 1, fmt: 3, off: 12 }] }],
          hasDepth: true, sampleCount: 4, depthTest: true, depthWrite: true, depthCompare: 2,
        })) === 1;
        dep4xSrcOk = p4xSplit && H.gpu3dPassRun(159, W, Hpx, TGT_DEPTH | TGT_MSAA_4X, encPass({
          clearColor: [0, 0, 0, 1], clearDepth: 1.0,
          draws: [{ pipe: 153, vbs: [7], count: 12, inst: 1 }],
        })) === 1;
        dep4xReadOk = await runFloatTex(160, LAYER_DEPTH_TEX + 159, 1, 151) === 1;
        const l4Start = logs.length;
        dep4xLinRej = isWgpu ? (await runFloatTex(161, LAYER_DEPTH_TEX + 159, 2, 151) === 0) : true;
        if (isWgpu) markExpectedLogsFrom(l4Start);
      }
      const dfLids = hasMsaa && hasDepthRes4x ? [152, 153, 154, 155, 156, 157, 160] : [152, 153, 154, 155, 156, 157];
      const dfBatch = await presentBatch(dfLids);
      const pColA1 = pxAt(dfBatch.get(152), W, 32, 32);
      const pDepA1L = pxAt(dfBatch.get(153), W, 16, 32), pDepA1R = pxAt(dfBatch.get(153), W, 48, 32);
      const pColA2 = pxAt(dfBatch.get(154), W, 32, 32);
      const pDepB1L = pxAt(dfBatch.get(155), W, 16, 32), pDepB1R = pxAt(dfBatch.get(155), W, 48, 32);
      const pColB1 = pxAt(dfBatch.get(156), W, 32, 32);
      const pDepB2L = pxAt(dfBatch.get(157), W, 16, 32), pDepB2R = pxAt(dfBatch.get(157), W, 48, 32);
      const pDep4xL = (hasMsaa && hasDepthRes4x) ? pxAt(dfBatch.get(160), W, 16, 32) : [expD025, 0, 0, 255];
      const pDep4xR = (hasMsaa && hasDepthRes4x) ? pxAt(dfBatch.get(160), W, 48, 32) : [expD075, 0, 0, 255];
      const dfOk = p151Ok && p152Ok && colSrcOk && depth1xSrcOk &&
        colA1 && depA1 && colA2 && depB1 && colB1 && depB2 && linRej &&
        dep4xSrcOk && dep4xReadOk && dep4xLinRej &&
        near(pColA1, [255, 0, 0, 255]) && near(pColA2, [255, 0, 0, 255]) && near(pColB1, [255, 0, 0, 255]) &&
        Math.abs(pDepA1L[0] - expD025) <= 6 && Math.abs(pDepA1R[0] - expD075) <= 6 &&
        Math.abs(pDepB1L[0] - expD025) <= 6 && Math.abs(pDepB1R[0] - expD075) <= 6 &&
        Math.abs(pDepB2L[0] - expD025) <= 6 && Math.abs(pDepB2R[0] - expD075) <= 6 &&
        Math.abs(pDep4xL[0] - expD025) <= 6 && Math.abs(pDep4xR[0] - expD075) <= 6;
      record('depth_sample_float_slot_1x_4x', dfOk, {
        p151Ok, p152Ok, colSrcOk, depth1xSrcOk,
        colA1, depA1, colA2, depB1, colB1, depB2, linRej,
        dep4xSrcOk, dep4xReadOk, dep4xLinRej,
        pColA1, pDepA1L, pDepA1R, pColA2, pDepB1L, pDepB1R, pColB1, pDepB2L, pDepB2R, pDep4xL, pDep4xR,
        expD025, expD075,
      });
    }

    // ---- Test 4: Depth texture guardrails & fail-closed invalidation ----
    const selfDepth = H.gpu3dPassRun(2, W, Hpx, TGT_DEPTH, encPass({
      clearColor: [0, 0, 0, 1], clearDepth: 1.0,
      draws: [{ pipe: 4, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_DEPTH_TEX + 2, 1]] }],
    }));
    const sentinelDepth = H.gpu3dPassRun(4, W, Hpx, 0, encPass({
      clearColor: [0, 0, 0, 1],
      draws: [{ pipe: 4, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_DEPTH_TEX, 1]] }],
    }));
    // Re-create layer 2 depth, then test invalidation via shaderRun, meshDrawBatch, layerUploadRgba, layerRender, has_depth=false, fail, destroy.
    const rebuildDepth2 = () => H.gpu3dPassRun(2, W, Hpx, TGT_DEPTH, encPass({
      clearColor: [0, 0, 0, 1], clearDepth: 1.0,
      draws: [{ pipe: 2, vbs: [7], count: 12, inst: 1 }],
    }));
    const trySample2 = () => H.gpu3dPassRun(4, W, Hpx, 0, encPass({
      clearColor: [0, 0, 0, 1],
      draws: [{ pipe: 4, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_DEPTH_TEX + 2, 1]] }],
    }));

    rebuildDepth2();
    const shBlocked = H.shaderCreate(77, 'vec4 invar_frag(vec2 uv) { return invar_tex0(uv); }',
      'fn invar_frag(uv: vec2<f32>) -> vec4<f32> { return invar_tex0(uv); }');
    const shDepthBlocked = H.shaderRun(77, 5, 16, 16, new Float64Array(0), 0, new Int32Array([LAYER_DEPTH_TEX + 2]), 1, 0);
    const meshDepthBlocked = H.meshDrawBatch(5, 16, 16, 1, new Float32Array(0), 0, new Int32Array(0), 0,
      (() => { const c = new Float32Array(24); c[0]=0; c[1]=3; c[2]=0; c[3]=LAYER_DEPTH_TEX+2; return c; })(), 1);
    H.shaderDestroy(77);

    // has_depth=false invalidates
    rebuildDepth2();
    const pNoDepth = encPipeline({
      glslVs: glslVsTex, glslFs: glslFsTex, wgsl: wgslTex,
      textureBindings: [[0, 0, 'u_tex']],
      streams: [{ stride: 16, stepMode: 0, attrs: [{ loc: 0, fmt: 1, off: 0 }, { loc: 1, fmt: 1, off: 8 }] }],
    });
    await makePipe(H, 10, pNoDepth);
    H.gpu3dPassRun(2, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [] }));
    const afterNoDepth = trySample2();

    // layerUploadRgba invalidates
    rebuildDepth2();
    H.layerUploadRgba(2, W, Hpx, new Uint8Array(W * Hpx * 4));
    const afterUpload = trySample2();

    // layerRender invalidates
    rebuildDepth2();
    H.layerRender(2, W, Hpx, 1.0, new Float64Array(0), 0);
    const afterLayerRender = trySample2();

    // meshDrawBatch invalidates
    rebuildDepth2();
    H.meshDrawBatch(2, W, Hpx, 1, new Float32Array(0), 0, new Int32Array(0), 0, new Float32Array(0), 0);
    const afterMesh = trySample2();

    // shaderRun invalidates
    rebuildDepth2();
    H.shaderCreate(78, 'vec4 invar_frag(vec2 uv) { return vec4(1.0); }',
      'fn invar_frag(uv: vec2<f32>) -> vec4<f32> { return vec4<f32>(1.0); }');
    H.shaderRun(78, 2, W, Hpx, new Float64Array(0), 0, new Int32Array(0), 0, 0);
    H.shaderDestroy(78);
    const afterShaderRun = trySample2();

    // failed pass invalidates
    rebuildDepth2();
    const failRes = H.gpu3dPassRun(2, W, Hpx, TGT_DEPTH, encPass({ clearColor: [0, 0, 0, 1] })); // missing clearDepth
    const afterFailPass = trySample2();

    // maxDim+1 failure invalidates existing depth and recovers cleanly after rewrite
    let realMaxDim = 8192;
    if (isWgpu) {
      const ad = await w.navigator.gpu.requestAdapter({});
      if (ad && ad.limits && ad.limits.maxTextureDimension2D) realMaxDim = ad.limits.maxTextureDimension2D;
    } else {
      const cv = w.document.getElementById('c');
      const gl = cv.getContext('webgl2');
      if (gl) realMaxDim = gl.getParameter(gl.MAX_TEXTURE_SIZE) | 0;
    }
    rebuildDepth2();
    const beforeMaxDimSample = trySample2();
    const maxDimFail = H.gpu3dPassRun(2, realMaxDim + 1, Hpx, TGT_DEPTH, encPass({
      clearColor: [0, 0, 0, 1], clearDepth: 1.0,
      viewport: [0, 0, realMaxDim + 1, Hpx],
      draws: [{ pipe: 2, vbs: [7], count: 12, inst: 1 }],
    }));
    const batchCLids = [];
    const afterBatchC = [];
    const afterMaxDimFail = trySample2();
    const rewriteAfterMaxDim = rebuildDepth2();
    const recoverAfterMaxDim = H.gpu3dPassRun(25, W, Hpx, 0, encPass({
      clearColor: [0, 0, 0, 1],
      draws: [{ pipe: 4, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_DEPTH_TEX + 2, 1]] }],
    }));
    batchCLids.push(25);
    afterBatchC.push((bc) => {
      const recoverCanvas = bc.get(25);
      record('maxdim_fail_invalidates_depth_and_recovers',
        beforeMaxDimSample === 1 && maxDimFail === 0 && afterMaxDimFail === 0 &&
        rewriteAfterMaxDim === 1 && recoverAfterMaxDim === 1 &&
        Math.abs(pxAt(recoverCanvas, W, 16, 32)[0] - expD025) <= 6 &&
        Math.abs(pxAt(recoverCanvas, W, 48, 32)[0] - expD075) <= 6,
        { realMaxDim, beforeMaxDimSample, maxDimFail, afterMaxDimFail, rewriteAfterMaxDim, recoverAfterMaxDim, recL: pxAt(recoverCanvas, W, 16, 32), recR: pxAt(recoverCanvas, W, 48, 32) }
      );
    });

    // missing UBO / missing texture / OOB index buffer rejected and invalidate depth immediately (no rewrite, no await)
    rebuildDepth2();
    const beforeMissUbo = trySample2();
    const missUbo = H.gpu3dPassRun(2, W, Hpx, TGT_DEPTH, encPass({
      clearColor: [0, 0, 0, 1], clearDepth: 1.0,
      draws: [{ pipe: 1, vbs: [1, 4], ib: 2, ibU32: false, count: 6, first: 0, inst: 1, uniforms: [] }],
    }));
    const afterMissUbo = trySample2();

    rebuildDepth2();
    const beforeMissTex = trySample2();
    const missTex = H.gpu3dPassRun(2, W, Hpx, 0, encPass({
      clearColor: [0, 0, 0, 1],
      draws: [{ pipe: 3, vbs: [6], count: 6, inst: 1, textures: [] }],
    }));
    const afterMissTex = trySample2();

    rebuildDepth2();
    const beforeIbOobFirst = trySample2();
    const ibOobFirst = H.gpu3dPassRun(2, W, Hpx, TGT_DEPTH, encPass({
      clearColor: [0, 0, 0, 1], clearDepth: 1.0,
      draws: [{ pipe: 1, vbs: [1, 4], ib: 2, ibU32: false, count: 6, first: 2, inst: 1, uniforms: [[0, 5]] }],
    }));
    const afterIbOobFirst = trySample2();

    rebuildDepth2();
    const beforeIbOobCount = trySample2();
    const ibOobCount = H.gpu3dPassRun(2, W, Hpx, TGT_DEPTH, encPass({
      clearColor: [0, 0, 0, 1], clearDepth: 1.0,
      draws: [{ pipe: 1, vbs: [1, 4], ib: 2, ibU32: false, count: 8, first: 0, inst: 1, uniforms: [[0, 5]] }],
    }));
    const afterIbOobCount = trySample2();
    record('required_bindings_and_index_bounds',
      beforeMissUbo === 1 && missUbo === 0 && afterMissUbo === 0 &&
      beforeMissTex === 1 && missTex === 0 && afterMissTex === 0 &&
      beforeIbOobFirst === 1 && ibOobFirst === 0 && afterIbOobFirst === 0 &&
      beforeIbOobCount === 1 && ibOobCount === 0 && afterIbOobCount === 0,
      { beforeMissUbo, missUbo, afterMissUbo, beforeMissTex, missTex, afterMissTex, beforeIbOobFirst, ibOobFirst, afterIbOobFirst, beforeIbOobCount, ibOobCount, afterIbOobCount }
    );

    // WebGPU sync undersized UBO invalidation (no await, no rewrite) + late async scope error preserving newer depth.
    if (isWgpu) {
      const wgslBigUbo = \`
struct BigU { a: vec4<f32>, b: vec4<f32> };
@group(0) @binding(0) var<uniform> u: BigU;
struct VOut { @builtin(position) pos: vec4<f32>, @location(0) col: vec4<f32> };
@vertex fn vs_main(@location(0) p: vec3<f32>, @location(1) c: vec4<f32>) -> VOut {
  var o: VOut;
  o.pos = vec4<f32>(p, 1.0);
  o.col = c + u.b;
  return o;
}
@fragment fn fs_main(v: VOut) -> @location(0) vec4<f32> { return v.col; }\`;
      const pBigUbo = encPipeline({
        glslVs: glslVsFlat, glslFs: glslFsFlat, wgsl: wgslBigUbo,
        uniformBlocks: [[0, 'BigU']],
        streams: [{ stride: 28, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }, { loc: 1, fmt: 3, off: 12 }] }],
        hasDepth: true, depthTest: true, depthWrite: true, depthCompare: 2,
      });
      const pBigOk = await makePipe(H, 60, pBigUbo);
      const smallUboOk = H.gpu3dBufferCreate(60, 3, new Uint8Array(new Float32Array([1, 2, 3, 4]).buffer)); // 16 bytes < 32 bytes required
      // 1) Undersized UBO fails synchronously, invalidates A's depth immediately without await, and recovers after rewrite.
      const prime20 = H.gpu3dPassRun(20, W, Hpx, TGT_DEPTH, encPass({
        clearColor: [0, 0, 0, 1], clearDepth: 1.0,
        draws: [{ pipe: 2, vbs: [7], count: 12, inst: 1 }],
      }));
      const sampleBeforeSmall = H.gpu3dPassRun(21, W, Hpx, 0, encPass({
        clearColor: [0, 0, 0, 1],
        draws: [{ pipe: 4, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_DEPTH_TEX + 20, 1]] }],
      }));
      const submitSmall = H.gpu3dPassRun(20, W, Hpx, TGT_DEPTH, encPass({
        clearColor: [0, 0, 0, 1], clearDepth: 1.0,
        draws: [{ pipe: 60, vbs: [7], count: 12, inst: 1, uniforms: [[0, 60]] }],
      }));
      // Immediately sample A's depth without await or rewrite: must be rejected.
      const sampleAfterSmallNoAwait = H.gpu3dPassRun(21, W, Hpx, 0, encPass({
        clearColor: [0, 0, 0, 1],
        draws: [{ pipe: 4, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_DEPTH_TEX + 20, 1]] }],
      }));
      const rewrite20 = H.gpu3dPassRun(20, W, Hpx, TGT_DEPTH, encPass({
        clearColor: [0, 0, 0, 1], clearDepth: 1.0,
        draws: [{ pipe: 2, vbs: [7], count: 12, inst: 1 }],
      }));
      const sampleRecover20 = H.gpu3dPassRun(21, W, Hpx, 0, encPass({
        clearColor: [0, 0, 0, 1],
        draws: [{ pipe: 4, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_DEPTH_TEX + 20, 1]] }],
      }));
      batchCLids.push(21);
      afterBatchC.push((bc) => {
        const s21Canvas = bc.get(21);
        record('webgpu_undersized_ubo_sync_invalidates_depth',
          pBigOk === 1 && smallUboOk === 1 && prime20 === 1 && sampleBeforeSmall === 1 &&
          submitSmall === 0 && sampleAfterSmallNoAwait === 0 && rewrite20 === 1 && sampleRecover20 === 1 &&
          Math.abs(pxAt(s21Canvas, W, 16, 32)[0] - 64) <= 6 &&
          Math.abs(pxAt(s21Canvas, W, 48, 32)[0] - 191) <= 6,
          { pBigOk, smallUboOk, prime20, sampleBeforeSmall, submitSmall, sampleAfterSmallNoAwait, rewrite20, sampleRecover20, l: pxAt(s21Canvas, W, 16, 32), r: pxAt(s21Canvas, W, 48, 32) }
        );
      });

      // 1b) Whitespace in var <uniform>, const array length, and unverified uniform fail-closed on hasDepth (all sync, no await).
      const wgslSpaceVar = \`
struct BigU { a: vec4<f32>, b: vec4<f32> };
@group(0) @binding(0) var <uniform> u: BigU;
struct VOut { @builtin(position) pos: vec4<f32>, @location(0) col: vec4<f32> };
@vertex fn vs_main(@location(0) p: vec3<f32>, @location(1) c: vec4<f32>) -> VOut {
  var o: VOut;
  o.pos = vec4<f32>(p, 1.0);
  o.col = c + u.b;
  return o;
}
@fragment fn fs_main(v: VOut) -> @location(0) vec4<f32> { return v.col; }\`;
      const wgslConstArr = \`
const N = 2;
@group(0) @binding(0) var<uniform> u: array<vec4f, N>;
struct VOut { @builtin(position) pos: vec4<f32>, @location(0) col: vec4<f32> };
@vertex fn vs_main(@location(0) p: vec3<f32>, @location(1) c: vec4<f32>) -> VOut {
  var o: VOut;
  o.pos = vec4<f32>(p, 1.0);
  o.col = c + u[1];
  return o;
}
@fragment fn fs_main(v: VOut) -> @location(0) vec4<f32> { return v.col; }\`;
      const wgslUnverified = \`
const N: u32 = max(1u, 2u);
@group(0) @binding(0) var<uniform> u: array<vec4<f32>, N>;
struct VOut { @builtin(position) pos: vec4<f32>, @location(0) col: vec4<f32> };
@vertex fn vs_main(@location(0) p: vec3<f32>, @location(1) c: vec4<f32>) -> VOut {
  var o: VOut;
  o.pos = vec4<f32>(p, 1.0);
  o.col = c + u[1];
  return o;
}
@fragment fn fs_main(v: VOut) -> @location(0) vec4<f32> { return v.col; }\`;
      const mkUboPipe = (wgsl) => encPipeline({
        glslVs: glslVsFlat, glslFs: glslFsFlat, wgsl,
        uniformBlocks: [[0, 'U']],
        streams: [{ stride: 28, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }, { loc: 1, fmt: 3, off: 12 }] }],
        hasDepth: true, depthTest: true, depthWrite: true, depthCompare: 2,
      });
      const pSpaceOk = await makePipe(H, 61, mkUboPipe(wgslSpaceVar));
      const pConstOk = await makePipe(H, 62, mkUboPipe(wgslConstArr));
      const pUnverOk = await makePipe(H, 63, mkUboPipe(wgslUnverified));
      const bigUboOk = H.gpu3dBufferCreate(61, 3, new Uint8Array(new Float32Array([0, 0, 0, 0, 0, 0, 0, 0]).buffer)); // 32 bytes
      const testSyncFailDepth = (pipeId, uboId) => {
        const wOk = H.gpu3dPassRun(20, W, Hpx, TGT_DEPTH, encPass({
          clearColor: [0, 0, 0, 1], clearDepth: 1.0, draws: [{ pipe: 2, vbs: [7], count: 12, inst: 1 }],
        }));
        const before = H.gpu3dPassRun(21, W, Hpx, 0, encPass({
          clearColor: [0, 0, 0, 1], draws: [{ pipe: 4, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_DEPTH_TEX + 20, 1]] }],
        }));
        const sub = H.gpu3dPassRun(20, W, Hpx, TGT_DEPTH, encPass({
          clearColor: [0, 0, 0, 1], clearDepth: 1.0, draws: [{ pipe: pipeId, vbs: [7], count: 12, inst: 1, uniforms: [[0, uboId]] }],
        }));
        const after = H.gpu3dPassRun(21, W, Hpx, 0, encPass({
          clearColor: [0, 0, 0, 1], draws: [{ pipe: 4, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_DEPTH_TEX + 20, 1]] }],
        }));
        return { wOk, before, sub, after };
      };
      const rSpace = testSyncFailDepth(61, 60);
      const rConst = testSyncFailDepth(62, 60);
      const rUnver = testSyncFailDepth(63, 61);
      // Restore layer 20 depth for the late-error test immediately below.
      const restoreAfterGuards = H.gpu3dPassRun(20, W, Hpx, TGT_DEPTH, encPass({
        clearColor: [0, 0, 0, 1], clearDepth: 1.0, draws: [{ pipe: 2, vbs: [7], count: 12, inst: 1 }],
      }));
      record('webgpu_uniform_layout_bypasses_fail_closed',
        pSpaceOk === 1 && pConstOk === 1 && pUnverOk === 1 && bigUboOk === 1 && restoreAfterGuards === 1 &&
        rSpace.wOk === 1 && rSpace.before === 1 && rSpace.sub === 0 && rSpace.after === 0 &&
        rConst.wOk === 1 && rConst.before === 1 && rConst.sub === 0 && rConst.after === 0 &&
        rUnver.wOk === 1 && rUnver.before === 1 && rUnver.sub === 0 && rUnver.after === 0,
        { pSpaceOk, pConstOk, pUnverOk, bigUboOk, restoreAfterGuards, rSpace, rConst, rUnver }
      );

      // 1c) Nested block comments, function-local const shadowing, and module-scope ambiguity (all sync, no await).
      const wgslNestedComment = \`
@group(0) @binding(0) var<uniform> u: array<vec4f, 2>;
/* outer /* inner */ @group(0) @binding(0) var<uniform> u: vec4f; */
struct VOut { @builtin(position) pos: vec4<f32>, @location(0) col: vec4<f32> };
@vertex fn vs_main(@location(0) p: vec3<f32>, @location(1) c: vec4<f32>) -> VOut {
  var o: VOut;
  o.pos = vec4<f32>(p, 1.0);
  o.col = c + u[1];
  return o;
}
@fragment fn fs_main(v: VOut) -> @location(0) vec4<f32> { return v.col; }\`;
      const wgslLocalShadow = \`
const N = 2;
@group(0) @binding(0) var<uniform> u: array<vec4f, N>;
fn other() { const N = 1; }
struct VOut { @builtin(position) pos: vec4<f32>, @location(0) col: vec4<f32> };
@vertex fn vs_main(@location(0) p: vec3<f32>, @location(1) c: vec4<f32>) -> VOut {
  var o: VOut;
  o.pos = vec4<f32>(p, 1.0);
  o.col = c + u[1];
  return o;
}
@fragment fn fs_main(v: VOut) -> @location(0) vec4<f32> { return v.col; }\`;
      const wgslAmbGroup = \`
@group(max(0u, 0u)) @binding(0) var<uniform> u: array<vec4<f32>, 2>;
struct VOut { @builtin(position) pos: vec4<f32>, @location(0) col: vec4<f32> };
@vertex fn vs_main(@location(0) p: vec3<f32>, @location(1) c: vec4<f32>) -> VOut {
  var o: VOut;
  o.pos = vec4<f32>(p, 1.0);
  o.col = c + u[1];
  return o;
}
@fragment fn fs_main(v: VOut) -> @location(0) vec4<f32> { return v.col; }\`;
      const wgslDupConst = \`
const N = 2;
const N = 1;
@group(0) @binding(0) var<uniform> u: array<vec4f, N>;
struct VOut { @builtin(position) pos: vec4<f32>, @location(0) col: vec4<f32> };
@vertex fn vs_main(@location(0) p: vec3<f32>, @location(1) c: vec4<f32>) -> VOut {
  var o: VOut;
  o.pos = vec4<f32>(p, 1.0);
  o.col = c + u[1];
  return o;
}
@fragment fn fs_main(v: VOut) -> @location(0) vec4<f32> { return v.col; }\`;
      const wgslUnclosedComment = \`
@group(0) @binding(0) var<uniform> u: array<vec4f, 2>;
/* unclosed outer /* inner */
struct VOut { @builtin(position) pos: vec4<f32>, @location(0) col: vec4<f32> };
@vertex fn vs_main(@location(0) p: vec3<f32>, @location(1) c: vec4<f32>) -> VOut {
  var o: VOut;
  o.pos = vec4<f32>(p, 1.0);
  o.col = c + u[1];
  return o;
}
@fragment fn fs_main(v: VOut) -> @location(0) vec4<f32> { return v.col; }\`;
      const testGoodAndBadUbo = (pipeId) => {
        const goodSub = H.gpu3dPassRun(20, W, Hpx, TGT_DEPTH, encPass({
          clearColor: [0, 0, 0, 1], clearDepth: 1.0, draws: [{ pipe: pipeId, vbs: [7], count: 12, inst: 1, uniforms: [[0, 61]] }],
        }));
        const goodSample = H.gpu3dPassRun(21, W, Hpx, 0, encPass({
          clearColor: [0, 0, 0, 1], draws: [{ pipe: 4, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_DEPTH_TEX + 20, 1]] }],
        }));
        const badSub = H.gpu3dPassRun(20, W, Hpx, TGT_DEPTH, encPass({
          clearColor: [0, 0, 0, 1], clearDepth: 1.0, draws: [{ pipe: pipeId, vbs: [7], count: 12, inst: 1, uniforms: [[0, 60]] }],
        }));
        const badSample = H.gpu3dPassRun(21, W, Hpx, 0, encPass({
          clearColor: [0, 0, 0, 1], draws: [{ pipe: 4, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_DEPTH_TEX + 20, 1]] }],
        }));
        return { goodSub, goodSample, badSub, badSample };
      };
      const pNestedOk = await makePipe(H, 64, mkUboPipe(wgslNestedComment));
      const pShadowOk = await makePipe(H, 65, mkUboPipe(wgslLocalShadow));
      const pAmbGroupOk = await makePipe(H, 66, mkUboPipe(wgslAmbGroup));
      const rNested = testGoodAndBadUbo(64);
      const rShadow = testGoodAndBadUbo(65);
      const rAmbGroup = testSyncFailDepth(66, 61);
      // Table-driven WGSL §3.1 line breaks (LF, CRLF, CR, VT, FF, NEL, LS, PS): '// first<LB> b: vec4f,' must not swallow field b.
      const wgslLineBreaks = [
        ['LF', '\\n'],
        ['CRLF', '\\r\\n'],
        ['CR', '\\r'],
        ['VT', '\\u000b'],
        ['FF', '\\u000c'],
        ['NEL', '\\u0085'],
        ['LS', '\\u2028'],
        ['PS', '\\u2029'],
      ];
      const lbResults = [];
      for (let i = 0; i < wgslLineBreaks.length; i++) {
        const [label, lb] = wgslLineBreaks[i];
        const wgslLb =
          'struct U { a: vec4f, // first' + lb + ' b: vec4f,\\n};\\n' +
          '@group(0) @binding(0) var<uniform> u: U;\\n' +
          'struct VOut { @builtin(position) pos: vec4<f32>, @location(0) col: vec4<f32> };\\n' +
          '@vertex fn vs_main(@location(0) p: vec3<f32>, @location(1) c: vec4<f32>) -> VOut {\\n' +
          '  var o: VOut;\\n' +
          '  o.pos = vec4<f32>(p, 1.0);\\n' +
          '  o.col = c + u.b;\\n' +
          '  return o;\\n' +
          '}\\n' +
          '@fragment fn fs_main(v: VOut) -> @location(0) vec4<f32> { return v.col; }';
        const pipeId = 70 + i;
        const ok = await makePipe(H, pipeId, mkUboPipe(wgslLb));
        lbResults.push({ label, ok, ...testGoodAndBadUbo(pipeId) });
      }
      const wgslAliasStruct = \`
alias U = vec4f;
struct U { a: vec4f, b: vec4f };
@group(0) @binding(0) var<uniform> u: U;
struct VOut { @builtin(position) pos: vec4<f32>, @location(0) col: vec4<f32> };
@vertex fn vs_main(@location(0) p: vec3<f32>, @location(1) c: vec4<f32>) -> VOut {
  var o: VOut;
  o.pos = vec4<f32>(p, 1.0);
  o.col = c + u.b;
  return o;
}
@fragment fn fs_main(v: VOut) -> @location(0) vec4<f32> { return v.col; }\`;
      const wgslTexThenUni = \`
@group(0) @binding(0) var t: texture_2d<f32>;
@group(0) @binding(0) var<uniform> u: array<vec4f, 2>;
struct VOut { @builtin(position) pos: vec4<f32>, @location(0) col: vec4<f32> };
@vertex fn vs_main(@location(0) p: vec3<f32>, @location(1) c: vec4<f32>) -> VOut {
  var o: VOut;
  o.pos = vec4<f32>(p, 1.0);
  o.col = c + u[1];
  return o;
}
@fragment fn fs_main(v: VOut) -> @location(0) vec4<f32> { return v.col; }\`;
      const wgslUniThenTex = \`
@group(0) @binding(0) var<uniform> u: array<vec4f, 2>;
@group(0) @binding(0) var t: texture_2d<f32>;
struct VOut { @builtin(position) pos: vec4<f32>, @location(0) col: vec4<f32> };
@vertex fn vs_main(@location(0) p: vec3<f32>, @location(1) c: vec4<f32>) -> VOut {
  var o: VOut;
  o.pos = vec4<f32>(p, 1.0);
  o.col = c + u[1];
  return o;
}
@fragment fn fs_main(v: VOut) -> @location(0) vec4<f32> { return v.col; }\`;
      const wgslBodyParenMismatch = \`
@group(0) @binding(0) var<uniform> u: array<vec4f, 2>;
fn other() { let x = (1; }
struct VOut { @builtin(position) pos: vec4<f32>, @location(0) col: vec4<f32> };
@vertex fn vs_main(@location(0) p: vec3<f32>, @location(1) c: vec4<f32>) -> VOut {
  var o: VOut;
  o.pos = vec4<f32>(p, 1.0);
  o.col = c + u[1];
  return o;
}
@fragment fn fs_main(v: VOut) -> @location(0) vec4<f32> { return v.col; }\`;
      // Invalid WGSL cases (duplicate module const, unclosed block comment, alias/struct collision,
      // same-slot texture/uniform collision in both orders, unbalanced paren in fn body):
      // assert real creation and sync fail-closed without await, then flush expected async compile errors.
      const ambLogStart = logs.length;
      const pDupConstOk = H.gpu3dPipelineCreate(67, mkUboPipe(wgslDupConst));
      const pUnclosedOk = H.gpu3dPipelineCreate(68, mkUboPipe(wgslUnclosedComment));
      const pAliasStructOk = H.gpu3dPipelineCreate(80, mkUboPipe(wgslAliasStruct));
      const pTexUniOk = H.gpu3dPipelineCreate(81, mkUboPipe(wgslTexThenUni));
      const pUniTexOk = H.gpu3dPipelineCreate(82, mkUboPipe(wgslUniThenTex));
      const pBodyParenOk = H.gpu3dPipelineCreate(83, mkUboPipe(wgslBodyParenMismatch));
      const rDupConst = testSyncFailDepth(67, 61);
      const rUnclosed = testSyncFailDepth(68, 61);
      const rAliasStruct = testSyncFailDepth(80, 61);
      const rTexUni = testSyncFailDepth(81, 61);
      const rUniTex = testSyncFailDepth(82, 61);
      const rBodyParen = testSyncFailDepth(83, 61);
      await readCanvas(H, true, CW, CH);
      await new Promise((r) => setTimeout(r, 20));
      markExpectedLogsFrom(ambLogStart);
      const restoreAfterLex = H.gpu3dPassRun(20, W, Hpx, TGT_DEPTH, encPass({
        clearColor: [0, 0, 0, 1], clearDepth: 1.0, draws: [{ pipe: 2, vbs: [7], count: 12, inst: 1 }],
      }));
      const allLbOk = lbResults.length === 8 && lbResults.every((r) =>
        r.ok === 1 && r.goodSub === 1 && r.goodSample === 1 && r.badSub === 0 && r.badSample === 0
      );
      const isSyncFail = (r) => r.wOk === 1 && r.before === 1 && r.sub === 0 && r.after === 0;
      record('webgpu_wgsl_module_scanner_and_ambiguity_fail_closed',
        pNestedOk === 1 && pShadowOk === 1 && pAmbGroupOk === 1 &&
        pDupConstOk === 1 && pUnclosedOk === 1 && pAliasStructOk === 1 &&
        pTexUniOk === 1 && pUniTexOk === 1 && pBodyParenOk === 1 &&
        restoreAfterLex === 1 && allLbOk &&
        rNested.goodSub === 1 && rNested.goodSample === 1 && rNested.badSub === 0 && rNested.badSample === 0 &&
        rShadow.goodSub === 1 && rShadow.goodSample === 1 && rShadow.badSub === 0 && rShadow.badSample === 0 &&
        isSyncFail(rAmbGroup) && isSyncFail(rDupConst) && isSyncFail(rUnclosed) &&
        isSyncFail(rAliasStruct) && isSyncFail(rTexUni) && isSyncFail(rUniTex) && isSyncFail(rBodyParen),
        {
          pNestedOk, pShadowOk, pAmbGroupOk, pDupConstOk, pUnclosedOk, pAliasStructOk,
          pTexUniOk, pUniTexOk, pBodyParenOk, restoreAfterLex, lbResults,
          rNested, rShadow, rAmbGroup, rDupConst, rUnclosed, rAliasStruct, rTexUni, rUniTex, rBodyParen,
        }
      );

      // 2) WebGPU depthSubmitSeq: late async error on submit #1 must NOT clobber submit #2's depth on the same attachments.
      const dev = w.__lastDevice;
      const pushedFilters = [];
      let resolveLateErr = null;
      const origPush = dev && dev.pushErrorScope.bind(dev);
      const origPop = dev && dev.popErrorScope.bind(dev);
      let armedLatePop = false;
      if (dev && origPush && origPop) {
        dev.pushErrorScope = (f) => { pushedFilters.push(f); return origPush(f); };
        dev.popErrorScope = () => {
          const p = origPop();
          if (armedLatePop) {
            armedLatePop = false;
            return new Promise((res) => {
              resolveLateErr = () => p.then(() => res({ message: 'synthetic late pass error' }), () => res({ message: 'synthetic late pass error' }));
            });
          }
          return p;
        };
      }
      const seqLogStart = logs.length;
      armedLatePop = true;
      const submit1 = H.gpu3dPassRun(20, W, Hpx, TGT_DEPTH, encPass({
        clearColor: [0, 0, 0, 1], clearDepth: 1.0,
        draws: [{ pipe: 2, vbs: [7], count: 12, inst: 1 }],
      }));
      if (dev && origPush && origPop) {
        dev.pushErrorScope = origPush;
        dev.popErrorScope = origPop;
      }
      const submit2 = H.gpu3dPassRun(20, W, Hpx, TGT_DEPTH, encPass({
        clearColor: [0, 0, 0, 1], clearDepth: 1.0,
        draws: [{ pipe: 2, vbs: [7], count: 12, inst: 1 }],
      }));
      if (resolveLateErr) resolveLateErr();
      await waitUntil(() => logs.slice(seqLogStart).some((l) => /synthetic late pass error/i.test(l)), 10000, 15);
      await new Promise((r) => setTimeout(r, 20));
      const seqLogs = logs.slice(seqLogStart);
      markExpectedLogsFrom(seqLogStart);
      const sawPassScopeErr = seqLogs.some((l) => /pass scope error.*synthetic late pass error/i.test(l));
      const sample20 = H.gpu3dPassRun(22, W, Hpx, 0, encPass({
        clearColor: [0, 0, 0, 1],
        draws: [{ pipe: 4, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_DEPTH_TEX + 20, 1]] }],
      }));
      batchCLids.push(22);
      afterBatchC.push((bc) => {
        const s22Canvas = bc.get(22);
        record('webgpu_late_pass_error_preserves_newer_depth',
          submit1 === 1 && submit2 === 1 &&
          pushedFilters.join(',') === 'out-of-memory,validation,internal' &&
          sawPassScopeErr && sample20 === 1 &&
          Math.abs(pxAt(s22Canvas, W, 16, 32)[0] - 64) <= 6 &&
          Math.abs(pxAt(s22Canvas, W, 48, 32)[0] - 191) <= 6,
          { submit1, submit2, pushedFilters, sawPassScopeErr, sample20, l: pxAt(s22Canvas, W, 16, 32), r: pxAt(s22Canvas, W, 48, 32) }
        );
      });
    }

    // layerDestroy invalidates
    rebuildDepth2();
    H.layerDestroy(2);
    const afterDestroy = trySample2();

    record('depth_guards_and_invalidation',
      selfDepth === 0 && sentinelDepth === 0 &&
      shBlocked === 1 && shDepthBlocked === 0 && meshDepthBlocked === 0 &&
      afterNoDepth === 0 && afterUpload === 0 && afterLayerRender === 0 &&
      afterMesh === 0 && afterShaderRun === 0 && failRes === 0 &&
      afterFailPass === 0 && afterDestroy === 0,
      { selfDepth, sentinelDepth, shDepthBlocked, meshDepthBlocked, afterNoDepth, afterUpload, afterLayerRender, afterMesh, afterShaderRun, failRes, afterFailPass, afterDestroy }
    );

    // ---- Test 5: 4x MSAA rendering + honest 4x depth resolve ----
    if (hasMsaa) {
      const pMsaa = encPipeline({
        glslVs: glslVsFlat, glslFs: glslFsFlat, wgsl: wgslFlat,
        streams: [{ stride: 28, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }, { loc: 1, fmt: 3, off: 12 }] }],
        hasDepth: true, sampleCount: 4, depthTest: true, depthWrite: true, depthCompare: 2,
      });
      const pmOk = await makePipe(H, 20, pMsaa);
      const noClearRejected = H.gpu3dPassRun(6, W, Hpx, TGT_DEPTH | TGT_MSAA_4X, encPass({
        clearDepth: 1.0, draws: [{ pipe: 20, vbs: [9], count: 3, inst: 1 }],
      }));
      const msaaOk = H.gpu3dPassRun(6, W, Hpx, TGT_DEPTH | TGT_MSAA_4X, encPass({
        clearColor: [0, 0, 0, 1], clearDepth: 1.0,
        draws: [{ pipe: 20, vbs: [7], count: 12, inst: 1 }],
      }));
      batchCLids.push(6);
      afterBatchC.push((bc) => {
        const msaaCanvas = bc.get(6);
        const mL = pxAt(msaaCanvas, W, 16, 32);
        const mR = pxAt(msaaCanvas, W, 48, 32);
        record('msaa_4x_render',
          pmOk === 1 && noClearRejected === 0 && msaaOk === 1 &&
          near(mL, [255, 0, 0, 255]) && near(mR, [0, 255, 0, 255]),
          { pmOk, noClearRejected, msaaOk, mL, mR }
        );
      });
      const sample4x = H.gpu3dPassRun(7, W, Hpx, 0, encPass({
        clearColor: [0, 0, 0, 1],
        draws: [{ pipe: 4, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_DEPTH_TEX + 6, 1]] }],
      }));
      if (hasDepthRes4x) {
        batchCLids.push(7);
        afterBatchC.push((bc) => {
          const d4Canvas = bc.get(7);
          const d4L = pxAt(d4Canvas, W, 16, 32);
          const d4R = pxAt(d4Canvas, W, 48, 32);
          record('depth_resolve_4x_sample',
            sample4x === 1 && Math.abs(d4L[0] - expD025) <= 6 && Math.abs(d4R[0] - expD075) <= 6,
            { sample4x, d4L, d4R, expD025, expD075 }
          );
        });
      } else {
        record('depth_resolve_4x_honest_reject', sample4x === 0, { sample4x });
      }
    }

    // ---- Test 6: Float16 target + mipmaps ----
    if (hasF16) {
      const pF16 = encPipeline({
        glslVs: glslVsFlat, glslFs: glslFsFlat, wgsl: wgslFlat,
        streams: [{ stride: 28, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }, { loc: 1, fmt: 3, off: 12 }] }],
        colorFormat: 3,
      });
      const pfOk = await makePipe(H, 21, pF16);
      const runF16 = H.gpu3dPassRun(8, W, Hpx, TGT_F16 | TGT_MIPMAPS, encPass({
        clearColor: [0, 0, 0, 1], draws: [{ pipe: 21, vbs: [7], count: 12, inst: 1 }],
      }));
      batchCLids.push(8);
      afterBatchC.push((bc) => {
        const f16Canvas = bc.get(8);
        record('float16_mipmaps_target',
          pfOk === 1 && runF16 === 1 && near(pxAt(f16Canvas, W, 16, 32), [255, 0, 0, 255]),
          { pfOk, runF16, px: pxAt(f16Canvas, W, 16, 32) }
        );
      });
    }

    // ---- Test 7: Scissor + out-of-bounds scissor clamp + viewport + index32 + blend + cull + polygon offset + preserve + resize + gpu3dReset ----
    const scOk = H.gpu3dPassRun(9, W, Hpx, 0, encPass({
      clearColor: [0, 0, 0, 1],
      viewport: [0, 0, W, Hpx],
      draws: [
        { pipe: 3, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_TEX + 3, 1]], scissor: [0, 0, 32, 32] },
        { pipe: 3, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_TEX + 3, 1]], scissor: [-10, -10, 8, 8] }, // clamped empty/tiny, must not fail
        { pipe: 3, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_TEX + 3, 1]], scissor: [80, 80, 20, 20] }, // fully outside, skipped cleanly
      ],
    }));
    batchCLids.push(9);
    afterBatchC.push((bc) => {
      const scCanvas = bc.get(9);
      record('scissor_top_left_and_oob_clamp',
        scOk === 1 && near(pxAt(scCanvas, W, 16, 16), [255, 0, 0, 255]) && near(pxAt(scCanvas, W, 48, 48), [0, 0, 0, 255]),
        { scOk, tl: pxAt(scCanvas, W, 16, 16), br: pxAt(scCanvas, W, 48, 48) }
      );
    });

    // index32 + premul blend + cull + polyOffset(LineList & TriangleList) + fresh/preserve clearColor=None
    const pBlendIdx = encPipeline({
      glslVs: glslVsU, glslFs: glslFsU, wgsl: wgslU,
      uniformBlocks: [[0, 'U']],
      streams: [
        { stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }] },
        { stride: 16, stepMode: 1, attrs: [{ loc: 1, fmt: 3, off: 0 }] },
      ],
      hasDepth: true, depthTest: true, depthWrite: true, depthCompare: 2,
      blendEnabled: true, srcRgb: 1, dstRgb: 5, opRgb: 0, srcAlpha: 1, dstAlpha: 5, opAlpha: 0,
      polyOffset: true, polyFactor: 1.0, polyUnits: 1.0,
      cullMode: 2, frontFace: 0, // Back, CCW (nearPos is CCW: TL->BL->BR->TR)
    });
    const pMinMaxLine = encPipeline({
      glslVs: glslVsFlat, glslFs: glslFsFlat, wgsl: wgslFlat,
      streams: [{ stride: 28, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }, { loc: 1, fmt: 3, off: 12 }] }],
      topology: 1, hasDepth: true, depthTest: false, depthWrite: false, depthCompare: 0,
      blendEnabled: true, srcRgb: 4, dstRgb: 5, opRgb: 4, srcAlpha: 4, dstAlpha: 5, opAlpha: 4, // Max with non-one factors (WebGPU normalizes)
      polyOffset: true, polyFactor: 2.0, polyUnits: 2.0,
    });
    const pNoDepthDraw = encPipeline({
      glslVs: glslVsFlat, glslFs: glslFsFlat, wgsl: wgslFlat,
      streams: [{ stride: 28, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }, { loc: 1, fmt: 3, off: 12 }] }],
    });
    const extraPipesOk = await makePipes(H, new Int32Array([30, 31, 32]), encBatch([pBlendIdx, pMinMaxLine, pNoDepthDraw]));
    const idx32Ok = H.gpu3dPassRun(10, W, Hpx, TGT_DEPTH, encPass({
      clearColor: [0, 0, 0, 1], clearDepth: 1.0,
      draws: [
        { pipe: 30, vbs: [1, 4], ib: 3, ibU32: true, count: 3, first: 3, inst: 1, uniforms: [[0, 5]] }, // upper-right triangle of nearPos via index32+first=3
        { pipe: 31, vbs: [7], count: 2, inst: 1 },
      ],
    }));
    batchCLids.push(10);
    afterBatchC.push((bc) => {
      const idx32Canvas = bc.get(10);
      record('index32_first_cull_blend_polyoffset',
        extraPipesOk === 1 && idx32Ok === 1 && near(pxAt(idx32Canvas, W, 24, 16), [255, 0, 0, 255]),
        { extraPipesOk, idx32Ok, px: pxAt(idx32Canvas, W, 24, 16) }
      );
    });

    // Fresh 1x no-depth target with clear_color=None auto-clears to transparent; subsequent pass with clear_color=None preserves pixels!
    const freshNoClear = H.gpu3dPassRun(11, W, Hpx, 0, encPass({
      draws: [{ pipe: 32, vbs: [7], count: 6, inst: 1 }], // left half red only
    }));
    const preserveNoClear = H.gpu3dPassRun(11, W, Hpx, 0, encPass({
      draws: [{ pipe: 32, vbs: [7], count: 6, first: 6, inst: 1 }], // right half green, must keep left red!
    }));
    batchCLids.push(11);
    afterBatchC.push((bc) => {
      const presCanvas = bc.get(11);
      record('fresh_and_preserve_no_clear',
        freshNoClear === 1 && preserveNoClear === 1 &&
        near(pxAt(presCanvas, W, 16, 32), [255, 0, 0, 255]) &&
        near(pxAt(presCanvas, W, 48, 32), [0, 255, 0, 255]),
        { freshNoClear, preserveNoClear, l: pxAt(presCanvas, W, 16, 32), r: pxAt(presCanvas, W, 48, 32) }
      );
    });

    // Preserve 3D rows when an uncleared 2D mesh touches only the top left.
    {
      const bands = depthSplitVerts.slice();
      for (let i = 0; i < bands.length; i += 7) {
        const x = bands[i];
        bands[i] = bands[i + 1];
        bands[i + 1] = -x;
        bands[i + 5] = bands[i + 4];
        bands[i + 4] = 0;
      }
      const made = H.gpu3dBufferCreate(145, 0, new Uint8Array(bands.buffer));
      const drawn = H.gpu3dPassRun(145, W, Hpx, TGT_DEPTH, encPass({
        clearColor: [0, 0, 0, 1], clearDepth: 1,
        draws: [{ pipe: 2, vbs: [145], count: 12, inst: 1 }],
      }));
      const cmd = new Float32Array(24);
      cmd.set([0, 6, 0, 0, 0, 0, 0, 1, W / 2, Hpx / 2, 2 / W, 2 / Hpx]);
      cmd[21] = 1;
      const corner = new Float32Array([0,0,0,0, 8,0,1,0, 8,8,1,1, 0,8,0,1]);
      const mesh = H.meshDrawBatch(145, W, Hpx, 0, corner, 4, new Int32Array(idx32), 6, cmd, 1);
      const pixels = await presentLayer(145);
      const top = pxAt(pixels, W, 32, 12), bottom = pxAt(pixels, W, 32, 52), mark = pxAt(pixels, W, 4, 4);
      record('mesh_preserves_3d_rows', made && drawn && mesh && near(top, [255,0,0,255]) &&
        near(bottom, [0,0,255,255]) && near(mark, [0,255,0,255]), { made, drawn, mesh, top, bottom, mark });
      H.layerDestroy(145);
      H.gpu3dBufferDestroy(145);
    }

    // Top-vs-bottom orientation check on WebGPU (top half red z=0.25, bottom half green z=0.75)
    if (isWgpu) {
      const tbVerts = new Float32Array([
        -1,  1, 0.25, 1, 0, 0, 1,  -1,  0, 0.25, 1, 0, 0, 1,   1,  0, 0.25, 1, 0, 0, 1,
        -1,  1, 0.25, 1, 0, 0, 1,   1,  0, 0.25, 1, 0, 0, 1,   1,  1, 0.25, 1, 0, 0, 1,
        -1,  0, 0.75, 0, 1, 0, 1,  -1, -1, 0.75, 0, 1, 0, 1,   1, -1, 0.75, 0, 1, 0, 1,
        -1,  0, 0.75, 0, 1, 0, 1,   1, -1, 0.75, 0, 1, 0, 1,   1,  0, 0.75, 0, 1, 0, 1,
      ]);
      H.gpu3dBufferCreate(12, 0, new Uint8Array(tbVerts.buffer));
      const tbOk = H.gpu3dPassRun(12, W, Hpx, TGT_DEPTH, encPass({
        clearColor: [0, 0, 0, 1], clearDepth: 1.0,
        draws: [{ pipe: 2, vbs: [12], count: 12, inst: 1 }],
      }));
      const tbColorSampleOk = H.gpu3dPassRun(13, W, Hpx, 0, encPass({
        clearColor: [0, 0, 0, 1],
        draws: [{ pipe: 3, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_TEX + 12, 1]] }],
      }));
      const tbDepthSampleOk = H.gpu3dPassRun(14, W, Hpx, 0, encPass({
        clearColor: [0, 0, 0, 1],
        draws: [{ pipe: 4, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_DEPTH_TEX + 12, 1]] }],
      }));
      batchCLids.push(13, 14);
      afterBatchC.push((bc) => {
        const tbC = bc.get(13);
        const tbD = bc.get(14);
        record('webgpu_top_left_color_and_depth_uv',
          tbOk === 1 && tbColorSampleOk === 1 && tbDepthSampleOk === 1 &&
          near(pxAt(tbC, W, 32, 12), [255, 0, 0, 255]) && near(pxAt(tbC, W, 32, 52), [0, 255, 0, 255]) &&
          Math.abs(pxAt(tbD, W, 32, 12)[0] - 64) <= 6 && Math.abs(pxAt(tbD, W, 32, 52)[0] - 191) <= 6,
          { topC: pxAt(tbC, W, 32, 12), botC: pxAt(tbC, W, 32, 52), topD: pxAt(tbD, W, 32, 12), botD: pxAt(tbD, W, 32, 52) }
        );
      });
    }

    // Resize invalidates old depth attachment cleanly
    rebuildDepth2();
    H.gpu3dPassRun(2, 32, 32, 0, encPass({ viewport: [0, 0, 32, 32], clearColor: [0, 0, 0, 1], draws: [] }));
    const afterResizeNoDepth = trySample2();
    record('resize_invalidates_depth', afterResizeNoDepth === 0, { afterResizeNoDepth });

    // ---- Test 8: depthTest=false && depthWrite=true writes depth unconditionally (both backends) ----
    const dWriteNoTest = encPipeline({
      glslVs: glslVsFlat, glslFs: glslFsFlat, wgsl: wgslFlat,
      streams: [{ stride: 28, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }, { loc: 1, fmt: 3, off: 12 }] }],
      hasDepth: true, depthTest: false, depthWrite: true, depthCompare: 2, // Less ignored when depthTest=false
    });
    const dwPipeOk = await makePipe(H, 40, dWriteNoTest);
    const z01Quad = new Float32Array([
      -1,  1, 0.1, 1, 0, 0, 1,  -1, -1, 0.1, 1, 0, 0, 1,   1, -1, 0.1, 1, 0, 0, 1,
      -1,  1, 0.1, 1, 0, 0, 1,   1, -1, 0.1, 1, 0, 0, 1,   1,  1, 0.1, 1, 0, 0, 1,
    ]);
    const z04Quad = new Float32Array([
      -1,  1, 0.4, 0, 1, 0, 1,  -1, -1, 0.4, 0, 1, 0, 1,   1, -1, 0.4, 0, 1, 0, 1,
      -1,  1, 0.4, 0, 1, 0, 1,   1, -1, 0.4, 0, 1, 0, 1,   1,  1, 0.4, 0, 1, 0, 1,
    ]);
    H.gpu3dBufferCreate(40, 0, new Uint8Array(z01Quad.buffer));
    H.gpu3dBufferCreate(41, 0, new Uint8Array(z04Quad.buffer));
    const dwPassOk = H.gpu3dPassRun(17, W, Hpx, TGT_DEPTH, encPass({
      clearColor: [0, 0, 0, 1], clearDepth: 1.0,
      draws: [
        { pipe: 2, vbs: [40], count: 6, inst: 1 },  // writes z=0.1 with depthTest=true
        { pipe: 40, vbs: [41], count: 6, inst: 1 }, // must overwrite with z=0.4 despite depthCompare=Less
      ],
    }));
    const dwSampleOk = H.gpu3dPassRun(18, W, Hpx, 0, encPass({
      clearColor: [0, 0, 0, 1],
      draws: [{ pipe: 4, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_DEPTH_TEX + 17, 1]] }],
    }));
    batchCLids.push(18);
    const expD04 = expDepthByte(0.4);
    afterBatchC.push((bc) => {
      const dwCanvas = bc.get(18);
      const dwPx = pxAt(dwCanvas, W, 32, 32);
      record('depth_write_without_test',
        dwPipeOk === 1 && dwPassOk === 1 && dwSampleOk === 1 && Math.abs(dwPx[0] - expD04) <= 6,
        { dwPipeOk, dwPassOk, dwSampleOk, dwPx, expD04 }
      );
    });

    // ---- Test 9: 2-byte unaligned Index16 buffer_update (including non-multiple-of-4 buffer size) ----
    const quadPos = new Float32Array([
      -1,  1, 0,  -1, -1, 0,   1, -1, 0,   1,  1, 0,
    ]);
    const tri6 = new Uint16Array([0, 1, 2]); // 6 bytes total -> allocSize 8 on WebGPU
    H.gpu3dBufferCreate(42, 0, new Uint8Array(quadPos.buffer));
    H.gpu3dBufferCreate(43, 1, new Uint8Array(tri6.buffer));
    const u1 = H.gpu3dBufferUpdate(43, 2, new Uint8Array(new Uint16Array([3]).buffer)); // [0, 3, 2] -> top-right triangle
    const dPosOnly = encPipeline({
      glslVs: \`#version 300 es
layout(location=0) in vec3 a_pos;
void main() { gl_Position = vec4(a_pos, 1.0); }\`,
      glslFs: \`#version 300 es
precision highp float;
out vec4 o;
void main() { o = vec4(1.0, 0.0, 0.0, 1.0); }\`,
      wgsl: \`
@vertex fn vs_main(@location(0) p: vec3<f32>) -> @builtin(position) vec4<f32> {
  return vec4<f32>(p, 1.0);
}
@fragment fn fs_main() -> @location(0) vec4<f32> { return vec4<f32>(1.0, 0.0, 0.0, 1.0); }\`,
      streams: [{ stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }] }],
    });
    const pPosOnlyOk = await makePipe(H, 41, dPosOnly);
    const triRun1 = H.gpu3dPassRun(19, W, Hpx, 0, encPass({
      clearColor: [0, 0, 0, 1],
      draws: [{ pipe: 41, vbs: [42], ib: 43, ibU32: false, count: 3, first: 0, inst: 1 }],
    }));
    const u2 = H.gpu3dBufferUpdate(43, 4, new Uint8Array(new Uint16Array([1]).buffer)); // [0, 3, 1] -> top-left triangle
    const triRun2 = H.gpu3dPassRun(26, W, Hpx, 0, encPass({
      clearColor: [0, 0, 0, 1],
      draws: [{ pipe: 41, vbs: [42], ib: 43, ibU32: false, count: 3, first: 0, inst: 1 }],
    }));
    batchCLids.push(19, 26);
    afterBatchC.push((bc) => {
      const triC1 = bc.get(19);
      const triC2 = bc.get(26);
      record('buf_update_unaligned_index16',
        pPosOnlyOk === 1 && u1 === 1 && triRun1 === 1 &&
        near(pxAt(triC1, W, 48, 16), [255, 0, 0, 255]) && near(pxAt(triC1, W, 16, 48), [0, 0, 0, 255]) &&
        u2 === 1 && triRun2 === 1 &&
        near(pxAt(triC2, W, 16, 16), [255, 0, 0, 255]) && near(pxAt(triC2, W, 48, 48), [0, 0, 0, 255]),
        { pPosOnlyOk, u1, triRun1, c1Tr: pxAt(triC1, W, 48, 16), c1Bl: pxAt(triC1, W, 16, 48), u2, triRun2, c2Tl: pxAt(triC2, W, 16, 16), c2Br: pxAt(triC2, W, 48, 48) }
      );
    });
    const batchC = await presentBatch(batchCLids);
    for (const fn of afterBatchC) fn(batchC);

    // ---- Test 9b: Gap 1b gpu3dBackendName() + gpu3dTextureCreate/Destroy (5 formats, CPU mipmaps, top-left, isolation) ----
    {
      const GPU3D_TEX_BASE = 20971520;
      const bname = H.gpu3dBackendName();
      const expectName = isWgpu ? 'webgpu' : 'webgl2';
      const f32ToF16 = (val) => {
        const f32 = new Float32Array([val]);
        const u32 = new Uint32Array(f32.buffer)[0];
        const s = (u32 >>> 16) & 0x8000;
        const e = ((u32 >>> 23) & 0xff) - 127 + 15;
        const m = u32 & 0x007fffff;
        if (e <= 0) return s;
        if (e >= 31) return s | 0x7c00;
        return s | (e << 10) | (m >>> 13);
      };
      const glslTexVs = \`#version 300 es
layout(location=0) in vec2 a_pos;
layout(location=1) in vec2 a_uv;
out vec2 v_uv;
void main() { v_uv = a_uv; gl_Position = vec4(a_pos, 0.0, 1.0); }\`;
      const glslTexFs = \`#version 300 es
precision highp float;
uniform sampler2D u_tex;
in vec2 v_uv;
out vec4 o;
void main() { o = texture(u_tex, v_uv); }\`;
      const glslTexM1Fs = \`#version 300 es
precision highp float;
uniform sampler2D u_tex;
in vec2 v_uv;
out vec4 o;
void main() { o = textureLod(u_tex, v_uv, 1.0); }\`;
      const wgslTexSample = \`
@group(0) @binding(16) var t0: texture_2d<f32>;
@group(0) @binding(32) var s0: sampler;
struct VOut { @builtin(position) pos: vec4<f32>, @location(0) uv: vec2<f32> };
@vertex fn vs_main(@location(0) p: vec2<f32>, @location(1) uv: vec2<f32>) -> VOut {
  var o: VOut; o.pos = vec4<f32>(p, 0.0, 1.0); o.uv = uv; return o;
}
@fragment fn fs_main(v: VOut) -> @location(0) vec4<f32> { return textureSample(t0, s0, v.uv); }
@fragment fn fs_m1(v: VOut) -> @location(0) vec4<f32> { return textureSampleLevel(t0, s0, v.uv, 1.0); }\`;
      const texStreams = [{ stride: 16, stepMode: 0, attrs: [{ loc: 0, fmt: 1, off: 0 }, { loc: 1, fmt: 1, off: 8 }] }];
      const pT0Ok = await makePipe(H, 90, encPipeline({
        glslVs: glslTexVs, glslFs: glslTexFs, wgsl: wgslTexSample, wgslFs: 'fs_main',
        textureBindings: [[0, 0, 'u_tex']], streams: texStreams,
      }));
      const pT1Ok = await makePipe(H, 91, encPipeline({
        glslVs: glslTexVs, glslFs: glslTexM1Fs, wgsl: wgslTexSample, wgslFs: 'fs_m1',
        textureBindings: [[0, 0, 'u_tex']], streams: texStreams,
      }));
      // Top-left (-1,+1)->uv(0,0), bottom-right (+1,-1)->uv(1,1)
      const fsqUv = new Float32Array([
        -1,  1, 0, 0,  -1, -1, 0, 1,   1, -1, 1, 1,
        -1,  1, 0, 0,   1, -1, 1, 1,   1,  1, 1, 0,
      ]);
      H.gpu3dBufferCreate(90, 0, new Uint8Array(fsqUv.buffer));
      H.gpu3dSamplerCreate(90, 0, 0, 0, 0, 0); // nearest
      H.gpu3dSamplerCreate(91, 0, 0, 1, 2, 0); // linear + mip linear

      const tb = new Uint8Array([255, 0, 0, 255,  255, 0, 0, 255,  0, 0, 255, 255,  0, 0, 255, 255]);
      const srgbGray = new Uint8Array([128, 128, 128, 255, 128, 128, 128, 255, 128, 128, 128, 255, 128, 128, 128, 255]);
      const srgbHalf = new Uint8Array([255, 0, 0, 255, 0, 0, 0, 255, 255, 0, 0, 255, 0, 0, 0, 255]);
      const rg16 = new Uint16Array([f32ToF16(0.5), f32ToF16(0.75), f32ToF16(0.5), f32ToF16(0.75),
                                    f32ToF16(0.5), f32ToF16(0.75), f32ToF16(0.5), f32ToF16(0.75)]);
      const rgba16 = new Uint16Array([
        f32ToF16(0.25), f32ToF16(0.5), f32ToF16(0.75), f32ToF16(1.0),
        f32ToF16(0.25), f32ToF16(0.5), f32ToF16(0.75), f32ToF16(1.0),
        f32ToF16(0.25), f32ToF16(0.5), f32ToF16(0.75), f32ToF16(1.0),
        f32ToF16(0.25), f32ToF16(0.5), f32ToF16(0.75), f32ToF16(1.0),
      ]);
      const rgba32 = new Float32Array([
        0.2, 0.4, 0.6, 1.0,  0.2, 0.4, 0.6, 1.0,
        0.2, 0.4, 0.6, 1.0,  0.2, 0.4, 0.6, 1.0,
      ]);
      const tc1 = H.gpu3dTextureCreate(1, 2, 2, 0, true, tb);
      const tc2 = H.gpu3dTextureCreate(2, 2, 2, 1, false, srgbGray);
      const tc3 = H.gpu3dTextureCreate(3, 2, 2, 1, true, srgbHalf);
      const tc4 = H.gpu3dTextureCreate(4, 2, 2, 2, true, new Uint8Array(rg16.buffer));
      const tc5 = H.gpu3dTextureCreate(5, 2, 2, 3, true, new Uint8Array(rgba16.buffer));
      const tc6RejMip = H.gpu3dTextureCreate(6, 2, 2, 6, true, new Uint8Array(rgba32.buffer));
      const tc6 = H.gpu3dTextureCreate(6, 2, 2, 6, false, new Uint8Array(rgba32.buffer));
      const tcBadLen = H.gpu3dTextureCreate(7, 2, 2, 0, false, tb.subarray(0, 12));
      const tcBadId = H.gpu3dTextureCreate(4194304, 2, 2, 0, false, tb);

      const r1 = H.gpu3dPassRun(90, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [{ pipe: 90, vbs: [90], count: 6, inst: 1, textures: [[0, 0, GPU3D_TEX_BASE + 1, 90]] }] }));
      const r1m = H.gpu3dPassRun(91, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [{ pipe: 91, vbs: [90], count: 6, inst: 1, textures: [[0, 0, GPU3D_TEX_BASE + 1, 91]] }] }));
      const r2 = H.gpu3dPassRun(92, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [{ pipe: 90, vbs: [90], count: 6, inst: 1, textures: [[0, 0, GPU3D_TEX_BASE + 2, 90]] }] }));
      const r3m = H.gpu3dPassRun(93, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [{ pipe: 91, vbs: [90], count: 6, inst: 1, textures: [[0, 0, GPU3D_TEX_BASE + 3, 91]] }] }));
      const r4 = H.gpu3dPassRun(94, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [{ pipe: 90, vbs: [90], count: 6, inst: 1, textures: [[0, 0, GPU3D_TEX_BASE + 4, 91]] }] }));
      const r5 = H.gpu3dPassRun(95, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [{ pipe: 90, vbs: [90], count: 6, inst: 1, textures: [[0, 0, GPU3D_TEX_BASE + 5, 91]] }] }));
      const r6 = H.gpu3dPassRun(96, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [{ pipe: 90, vbs: [90], count: 6, inst: 1, textures: [[0, 0, GPU3D_TEX_BASE + 6, 90]] }] }));
      const r6RejLin = H.gpu3dPassRun(96, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [{ pipe: 90, vbs: [90], count: 6, inst: 1, textures: [[0, 0, GPU3D_TEX_BASE + 6, 91]] }] }));
      const rBase0Rej = H.gpu3dPassRun(96, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [{ pipe: 90, vbs: [90], count: 6, inst: 1, textures: [[0, 0, GPU3D_TEX_BASE, 90]] }] }));
      const rOverRej = H.gpu3dPassRun(96, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [{ pipe: 90, vbs: [90], count: 6, inst: 1, textures: [[0, 0, GPU3D_TEX_BASE + 4194304, 90]] }] }));

      // 2D path must ignore/reject GPU3D_TEX_BASE (draws blank instead of sampling Gpu3dTexture).
      const inst2d = new Float64Array(INST);
      inst2d[0] = 0; inst2d[1] = 0; inst2d[2] = W; inst2d[3] = Hpx;
      inst2d[20] = GPU3D_TEX_BASE + 1;
      inst2d[32] = 0;
      H.present(inst2d, 1, 0, 1, 0);
      const px2d = await readCanvas(H, isWgpu, W, Hpx);
      const twoDIsolated = pxAt(px2d, W, 32, 12)[0] < 32;

      // Cross-slot sampler pairing & duplicate-sslot conflict validation (matches native pion_gpu.c).
      const glslCrossFs = \`#version 300 es
precision highp float;
uniform sampler2D u_t0;
uniform sampler2D u_t1;
in vec2 v_uv;
out vec4 o;
void main() { o = vec4(texture(u_t0, v_uv).rgb, texture(u_t1, v_uv).a); }\`;
      const wgslCross = \`
@group(0) @binding(16) var t0: texture_2d<f32>;
@group(0) @binding(17) var t1: texture_2d<f32>;
@group(0) @binding(32) var s0: sampler;
@group(0) @binding(33) var s1: sampler;
struct VOut { @builtin(position) pos: vec4<f32>, @location(0) uv: vec2<f32> };
@vertex fn vs_main(@location(0) p: vec2<f32>, @location(1) uv: vec2<f32>) -> VOut {
  var o: VOut; o.pos = vec4<f32>(p, 0.0, 1.0); o.uv = uv; return o;
}
@fragment fn fs_cross(v: VOut) -> @location(0) vec4<f32> {
  return vec4<f32>(textureSample(t0, s1, v.uv).rgb, textureSample(t1, s0, v.uv).a);
}\`;
      const wgslShared = \`
@group(0) @binding(16) var t0: texture_2d<f32>;
@group(0) @binding(17) var t1: texture_2d<f32>;
@group(0) @binding(32) var s0: sampler;
struct VOut { @builtin(position) pos: vec4<f32>, @location(0) uv: vec2<f32> };
@vertex fn vs_main(@location(0) p: vec2<f32>, @location(1) uv: vec2<f32>) -> VOut {
  var o: VOut; o.pos = vec4<f32>(p, 0.0, 1.0); o.uv = uv; return o;
}
@fragment fn fs_shared(v: VOut) -> @location(0) vec4<f32> {
  return vec4<f32>(textureSample(t0, s0, v.uv).rgb, textureSample(t1, s0, v.uv).a);
}\`;
      const pCrossOk = await makePipe(H, 92, encPipeline({
        glslVs: glslTexVs, glslFs: glslCrossFs, wgsl: wgslCross, wgslFs: 'fs_cross',
        textureBindings: [[0, 1, 'u_t0'], [1, 0, 'u_t1']], streams: texStreams,
      }));
      const pSharedOk = await makePipe(H, 93, encPipeline({
        glslVs: glslTexVs, glslFs: glslCrossFs, wgsl: wgslShared, wgslFs: 'fs_shared',
        textureBindings: [[0, 0, 'u_t0'], [1, 0, 'u_t1']], streams: texStreams,
      }));
      // Draw binds (t0,s0,F32,nearest) + (t1,s1,RGBA8,linear), pipeline pairs (t0,s1) + (t1,s0) -> F32+linear rejected!
      const crossBad = H.gpu3dPassRun(97, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [{ pipe: 92, vbs: [90], count: 6, inst: 1, textures: [[0, 0, GPU3D_TEX_BASE + 6, 90], [1, 1, GPU3D_TEX_BASE + 1, 91]] }] }));
      // Draw binds (t0,s0,F32,linear) + (t1,s1,RGBA8,nearest), pipeline pairs (t0,s1) + (t1,s0) -> F32+nearest allowed!
      const crossGood = H.gpu3dPassRun(97, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [{ pipe: 92, vbs: [90], count: 6, inst: 1, textures: [[0, 0, GPU3D_TEX_BASE + 6, 91], [1, 1, GPU3D_TEX_BASE + 1, 90]] }] }));
      // Same sslot with conflicting sid rejected; same sslot with identical sid accepted.
      const dupConflict = H.gpu3dPassRun(98, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [{ pipe: 93, vbs: [90], count: 6, inst: 1, textures: [[0, 0, GPU3D_TEX_BASE + 1, 90], [1, 0, GPU3D_TEX_BASE + 2, 91]] }] }));
      const dupSame = H.gpu3dPassRun(98, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [{ pipe: 93, vbs: [90], count: 6, inst: 1, textures: [[0, 0, GPU3D_TEX_BASE + 1, 90], [1, 0, GPU3D_TEX_BASE + 2, 90]] }] }));

      // WebGL2 UNPACK_ROW_LENGTH / UNPACK_SKIP_ROWS / UNPACK_SKIP_PIXELS save/zero/restore isolation.
      let unpackIsolated = true;
      if (!isWgpu) {
        const gl = w.document.getElementById('c').getContext('webgl2');
        const oldRL = gl.getParameter(gl.UNPACK_ROW_LENGTH);
        const oldSR = gl.getParameter(gl.UNPACK_SKIP_ROWS);
        const oldSP = gl.getParameter(gl.UNPACK_SKIP_PIXELS);
        gl.pixelStorei(gl.UNPACK_ROW_LENGTH, 4);
        gl.pixelStorei(gl.UNPACK_SKIP_ROWS, 1);
        gl.pixelStorei(gl.UNPACK_SKIP_PIXELS, 1);
        const tcSkip = H.gpu3dTextureCreate(8, 2, 2, 0, false, tb);
        const keptRL = gl.getParameter(gl.UNPACK_ROW_LENGTH);
        const keptSR = gl.getParameter(gl.UNPACK_SKIP_ROWS);
        const keptSP = gl.getParameter(gl.UNPACK_SKIP_PIXELS);
        gl.pixelStorei(gl.UNPACK_ROW_LENGTH, oldRL);
        gl.pixelStorei(gl.UNPACK_SKIP_ROWS, oldSR);
        gl.pixelStorei(gl.UNPACK_SKIP_PIXELS, oldSP);
        const rSkip = H.gpu3dPassRun(99, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [{ pipe: 90, vbs: [90], count: 6, inst: 1, textures: [[0, 0, GPU3D_TEX_BASE + 8, 90]] }] }));
        unpackIsolated = tcSkip === 1 && keptRL === 4 && keptSR === 1 && keptSP === 1 && rSkip === 1;
      }

      const tBatch = await presentBatch(isWgpu ? [90, 91, 92, 93, 94, 95, 96, 97, 98] : [90, 91, 92, 93, 94, 95, 96, 97, 98, 99]);
      const pTop = pxAt(tBatch.get(90), W, 32, 12);
      const pBot = pxAt(tBatch.get(90), W, 32, 52);
      const pMip = pxAt(tBatch.get(91), W, 32, 32);
      const pSrgb = pxAt(tBatch.get(92), W, 32, 32);
      const pSrgbM1 = pxAt(tBatch.get(93), W, 32, 32);
      const pRg16 = pxAt(tBatch.get(94), W, 32, 32);
      const pRgba16 = pxAt(tBatch.get(95), W, 32, 32);
      const pRgba32 = pxAt(tBatch.get(96), W, 32, 32);
      const pCross = pxAt(tBatch.get(97), W, 32, 32);
      const pSharedTop = pxAt(tBatch.get(98), W, 32, 12);
      const pSkipTop = isWgpu ? [255, 0, 0, 255] : pxAt(tBatch.get(99), W, 32, 12);
      if (!isWgpu) H.gpu3dTextureDestroy(8);

      // Destroy fails closed.
      H.gpu3dTextureDestroy(1);
      const r1AfterDel = H.gpu3dPassRun(90, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [{ pipe: 90, vbs: [90], count: 6, inst: 1, textures: [[0, 0, GPU3D_TEX_BASE + 1, 90]] }] }));

      record('gap1b_backend_name_and_textures',
        bname === expectName && pT0Ok === 1 && pT1Ok === 1 && pCrossOk === 1 && pSharedOk === 1 &&
        tc1 === 1 && tc2 === 1 && tc3 === 1 && tc4 === 1 && tc5 === 1 &&
        tc6RejMip === 0 && tc6 === 1 && tcBadLen === 0 && tcBadId === 0 &&
        r1 === 1 && r1m === 1 && r2 === 1 && r3m === 1 && r4 === 1 && r5 === 1 && r6 === 1 &&
        r6RejLin === 0 && rBase0Rej === 0 && rOverRej === 0 && r1AfterDel === 0 && twoDIsolated &&
        crossBad === 0 && crossGood === 1 && dupConflict === 0 && dupSame === 1 && unpackIsolated &&
        near(pTop, [255, 0, 0, 255], 6) && near(pBot, [0, 0, 255, 255], 6) &&
        near(pMip, [128, 0, 128, 255], 8) &&
        pSrgb[0] >= 48 && pSrgb[0] <= 64 &&
        pSrgbM1[0] >= 118 && pSrgbM1[0] <= 138 &&
        pRg16[0] >= 120 && pRg16[0] <= 136 && pRg16[1] >= 184 && pRg16[1] <= 198 &&
        pRgba16[0] >= 58 && pRgba16[0] <= 70 && pRgba16[1] >= 120 && pRgba16[1] <= 136 && pRgba16[2] >= 184 && pRgba16[2] <= 198 &&
        pRgba32[0] >= 45 && pRgba32[0] <= 58 && pRgba32[1] >= 96 && pRgba32[1] <= 108 && pRgba32[2] >= 146 && pRgba32[2] <= 160 &&
        pCross[0] >= 45 && pCross[0] <= 58 && pCross[1] >= 96 && pCross[1] <= 108 && pCross[2] >= 146 && pCross[2] <= 160 &&
        near(pSharedTop, [255, 0, 0, 255], 6) && near(pSkipTop, [255, 0, 0, 255], 6),
        { bname, expectName, pT0Ok, pT1Ok, pCrossOk, pSharedOk, tc1, tc2, tc3, tc4, tc5, tc6RejMip, tc6, tcBadLen, tcBadId,
          r1, r1m, r2, r3m, r4, r5, r6, r6RejLin, rBase0Rej, rOverRej, r1AfterDel, twoDIsolated,
          crossBad, crossGood, dupConflict, dupSame, unpackIsolated,
          pTop, pBot, pMip, pSrgb, pSrgbM1, pRg16, pRgba16, pRgba32, pCross, pSharedTop, pSkipTop }
      );
    }

    // ---- Test 10: WebGL2 host 2D baseline restoration (success + fail), pre-draw UBO check & subsequent 2D rendering ----
    if (!isWgpu) {
      const cv = w.document.getElementById('c');
      const gl = cv.getContext('webgl2');
      const dFb = gl.createFramebuffer();
      const rFb = gl.createFramebuffer();
      const dRb = gl.createRenderbuffer();
      const dVao = gl.createVertexArray();
      const dVbo = gl.createBuffer();
      const dEbo = gl.createBuffer();
      const dUbo = gl.createBuffer();
      const dUboIndexed = gl.createBuffer();
      gl.bindBuffer(gl.UNIFORM_BUFFER, dUboIndexed);
      gl.bufferData(gl.UNIFORM_BUFFER, new Uint8Array(512), gl.STATIC_DRAW);
      const dTex0 = gl.createTexture();
      const dTex2 = gl.createTexture();
      const dSamp2 = gl.createSampler();
      const dVs = gl.createShader(gl.VERTEX_SHADER);
      gl.shaderSource(dVs, '#version 300 es\\nvoid main(){gl_Position=vec4(0.0,0.0,0.0,1.0);}');
      gl.compileShader(dVs);
      const dFs = gl.createShader(gl.FRAGMENT_SHADER);
      gl.shaderSource(dFs, '#version 300 es\\nprecision highp float;out vec4 o;void main(){o=vec4(1.0);}');
      gl.compileShader(dFs);
      const dProg = gl.createProgram();
      gl.attachShader(dProg, dVs); gl.attachShader(dProg, dFs); gl.linkProgram(dProg);
      gl.deleteShader(dVs); gl.deleteShader(dFs);

      const dFbTex = gl.createTexture();
      gl.bindTexture(gl.TEXTURE_2D, dFbTex);
      gl.texStorage2D(gl.TEXTURE_2D, 1, gl.RGBA8, 8, 8);
      gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, dFb);
      gl.framebufferTexture2D(gl.DRAW_FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, dFbTex, 0);
      gl.bindFramebuffer(gl.READ_FRAMEBUFFER, rFb);
      gl.bindRenderbuffer(gl.RENDERBUFFER, dRb);
      gl.bindVertexArray(dVao);
      gl.bindBuffer(gl.ARRAY_BUFFER, dVbo);
      gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, dEbo);
      gl.bindBufferRange(gl.UNIFORM_BUFFER, 0, dUboIndexed, 256, 256);
      gl.bindBuffer(gl.UNIFORM_BUFFER, dUbo);
      gl.useProgram(dProg);
      gl.activeTexture(gl.TEXTURE0);
      gl.bindTexture(gl.TEXTURE_2D, dTex0);
      gl.activeTexture(gl.TEXTURE2);
      gl.bindTexture(gl.TEXTURE_2D, dTex2);
      gl.bindSampler(2, dSamp2);
      gl.viewport(1, 2, 30, 31);
      gl.enable(gl.SCISSOR_TEST);
      gl.scissor(3, 4, 20, 21);
      gl.enable(gl.DEPTH_TEST);
      gl.depthMask(true);
      gl.depthFunc(gl.GREATER);
      gl.enable(gl.POLYGON_OFFSET_FILL);
      gl.polygonOffset(1.5, 2.5);
      gl.enable(gl.CULL_FACE);
      gl.cullFace(gl.FRONT);
      gl.frontFace(gl.CW);
      gl.disable(gl.BLEND);
      gl.blendEquationSeparate(gl.FUNC_SUBTRACT, gl.FUNC_REVERSE_SUBTRACT);
      gl.blendFuncSeparate(gl.SRC_ALPHA, gl.ONE, gl.DST_ALPHA, gl.ONE_MINUS_SRC_ALPHA);
      gl.colorMask(true, false, true, false);
      gl.clearColor(0.1, 0.2, 0.3, 0.4);
      gl.clearDepth(0.25);

      const snap = () => {
        const prevA = gl.getParameter(gl.ACTIVE_TEXTURE);
        gl.activeTexture(gl.TEXTURE0);
        const t0 = gl.getParameter(gl.TEXTURE_BINDING_2D);
        gl.activeTexture(gl.TEXTURE2);
        const t2 = gl.getParameter(gl.TEXTURE_BINDING_2D);
        const s2 = gl.getParameter(gl.SAMPLER_BINDING);
        gl.activeTexture(prevA);
        return {
          drawFb: gl.getParameter(gl.DRAW_FRAMEBUFFER_BINDING),
          readFb: gl.getParameter(gl.READ_FRAMEBUFFER_BINDING),
          rb: gl.getParameter(gl.RENDERBUFFER_BINDING),
          vao: gl.getParameter(gl.VERTEX_ARRAY_BINDING),
          vbo: gl.getParameter(gl.ARRAY_BUFFER_BINDING),
          ebo: gl.getParameter(gl.ELEMENT_ARRAY_BUFFER_BINDING),
          ubo: gl.getParameter(gl.UNIFORM_BUFFER_BINDING),
          uboSlot0: gl.getIndexedParameter(gl.UNIFORM_BUFFER_BINDING, 0),
          uboSlot0Start: gl.getIndexedParameter(gl.UNIFORM_BUFFER_START, 0),
          uboSlot0Size: gl.getIndexedParameter(gl.UNIFORM_BUFFER_SIZE, 0),
          prog: gl.getParameter(gl.CURRENT_PROGRAM),
          activeTex: prevA,
          t0, t2, s2,
          scissorTest: gl.isEnabled(gl.SCISSOR_TEST),
          depthTest: gl.isEnabled(gl.DEPTH_TEST),
          depthMask: gl.getParameter(gl.DEPTH_WRITEMASK),
          depthFunc: gl.getParameter(gl.DEPTH_FUNC),
          polyFill: gl.isEnabled(gl.POLYGON_OFFSET_FILL),
          polyFactor: gl.getParameter(gl.POLYGON_OFFSET_FACTOR),
          polyUnits: gl.getParameter(gl.POLYGON_OFFSET_UNITS),
          cullFace: gl.isEnabled(gl.CULL_FACE),
          cullMode: gl.getParameter(gl.CULL_FACE_MODE),
          frontFace: gl.getParameter(gl.FRONT_FACE),
          blend: gl.isEnabled(gl.BLEND),
          blendEqRgb: gl.getParameter(gl.BLEND_EQUATION_RGB),
          blendEqAlpha: gl.getParameter(gl.BLEND_EQUATION_ALPHA),
          blendSrcRgb: gl.getParameter(gl.BLEND_SRC_RGB),
          blendDstRgb: gl.getParameter(gl.BLEND_DST_RGB),
          blendSrcAlpha: gl.getParameter(gl.BLEND_SRC_ALPHA),
          blendDstAlpha: gl.getParameter(gl.BLEND_DST_ALPHA),
          colorMask: Array.from(gl.getParameter(gl.COLOR_WRITEMASK)),
          clearColor: Array.from(gl.getParameter(gl.COLOR_CLEAR_VALUE)).map((v) => Math.round(v * 100)),
          clearDepth: Math.round(gl.getParameter(gl.DEPTH_CLEAR_VALUE) * 100),
        };
      };
      const baselineDiff = (st) => {
        const bad = [];
        if (st.drawFb !== null) bad.push('drawFb');
        if (st.readFb !== null) bad.push('readFb');
        if (st.rb !== null) bad.push('rb');
        if (st.vao !== null) bad.push('vao');
        if (st.vbo !== null) bad.push('vbo');
        if (st.ebo !== null) bad.push('ebo');
        if (st.ubo !== null) bad.push('ubo');
        if (st.uboSlot0 !== null) bad.push('uboSlot0');
        if (st.uboSlot0Start !== 0) bad.push('uboSlot0Start:' + st.uboSlot0Start);
        if (st.uboSlot0Size !== 0) bad.push('uboSlot0Size:' + st.uboSlot0Size);
        if (st.prog !== null) bad.push('prog');
        if (st.activeTex !== gl.TEXTURE0) bad.push('activeTex:' + st.activeTex);
        if (st.s2 !== dSamp2) bad.push('s2');
        if (st.scissorTest !== false) bad.push('scissorTest');
        if (st.depthTest !== false) bad.push('depthTest');
        if (st.depthMask !== false) bad.push('depthMask');
        if (st.depthFunc !== gl.LESS) bad.push('depthFunc:' + st.depthFunc);
        if (st.polyFill !== false) bad.push('polyFill');
        if (st.polyFactor !== 0) bad.push('polyFactor:' + st.polyFactor);
        if (st.polyUnits !== 0) bad.push('polyUnits:' + st.polyUnits);
        if (st.cullFace !== false) bad.push('cullFace');
        if (st.cullMode !== gl.BACK) bad.push('cullMode:' + st.cullMode);
        if (st.frontFace !== gl.CCW) bad.push('frontFace:' + st.frontFace);
        if (st.blend !== true) bad.push('blend');
        if (st.blendEqRgb !== gl.FUNC_ADD) bad.push('blendEqRgb');
        if (st.blendEqAlpha !== gl.FUNC_ADD) bad.push('blendEqAlpha');
        if (st.blendSrcRgb !== gl.ONE) bad.push('blendSrcRgb');
        if (st.blendDstRgb !== gl.ONE_MINUS_SRC_ALPHA) bad.push('blendDstRgb');
        if (st.blendSrcAlpha !== gl.ONE) bad.push('blendSrcAlpha');
        if (st.blendDstAlpha !== gl.ONE_MINUS_SRC_ALPHA) bad.push('blendDstAlpha');
        if (!st.colorMask.every((v) => v === true)) bad.push('colorMask:' + st.colorMask);
        if (!st.clearColor.every((v) => v === 0)) bad.push('clearColor:' + st.clearColor);
        if (st.clearDepth !== 100) bad.push('clearDepth:' + st.clearDepth);
        return bad;
      };
      const isHostBaseline = (st) => baselineDiff(st).length === 0;

      const okPass = H.gpu3dPassRun(22, W, Hpx, TGT_DEPTH, encPass({
        clearColor: [0, 0, 0, 1], clearDepth: 1.0,
        draws: [{ pipe: 1, vbs: [1, 4], ib: 2, ibU32: false, count: 6, first: 0, inst: 2, uniforms: [[0, 5]] }],
      }));
      const afterOkState = snap();
      const okErr = gl.getError();
      const failPass = H.gpu3dPassRun(22, W, Hpx, TGT_DEPTH, encPass({
        clearColor: [0, 0, 0, 1], clearDepth: 1.0,
        draws: [{ pipe: 1, vbs: [1, 4], ib: 2, ibU32: false, count: 8, first: 0, inst: 1, uniforms: [[0, 5]] }],
      }));
      const afterFailState = snap();
      const failErr = gl.getError();
      // Pre-draw UBO size validation: 32-byte std140 UBO block bound to a 16-byte buffer is rejected before drawArraysInstanced.
      const glslBigUboVs = \`#version 300 es
layout(location=0) in vec3 a_pos;
layout(location=1) in vec4 a_col;
layout(std140) uniform BigU { vec4 a; vec4 b; };
out vec4 v_col;
void main() { gl_Position = vec4(a_pos, 1.0); v_col = a_col + b; }\`;
      const pBigGl = encPipeline({
        glslVs: glslBigUboVs, glslFs: glslFsFlat,
        uniformBlocks: [[0, 'BigU']],
        streams: [{ stride: 28, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }, { loc: 1, fmt: 3, off: 12 }] }],
        hasDepth: true, depthTest: true, depthWrite: true, depthCompare: 2,
      });
      const pBigGlOk = await makePipe(H, 61, pBigGl);
      const uSmallGlOk = H.gpu3dBufferCreate(61, 3, new Uint8Array(new Float32Array([1, 2, 3, 4]).buffer));
      const prime22 = H.gpu3dPassRun(22, W, Hpx, TGT_DEPTH, encPass({
        clearColor: [0, 0, 0, 1], clearDepth: 1.0,
        draws: [{ pipe: 1, vbs: [1, 4], ib: 2, ibU32: false, count: 6, first: 0, inst: 2, uniforms: [[0, 5]] }],
      }));
      const failDrawLogStart = logs.length;
      const failDrawPass = H.gpu3dPassRun(22, W, Hpx, TGT_DEPTH, encPass({
        clearColor: [0, 0, 0, 1], clearDepth: 1.0,
        draws: [{ pipe: 61, vbs: [7], count: 6, inst: 1, uniforms: [[0, 61]] }],
      }));
      const afterFailDrawState = snap();
      const failDrawErr = gl.getError();
      const failDrawLogged = logs.slice(failDrawLogStart).some((l) => /webgl2 gpu3d UBO size too small/i.test(l));
      markExpectedLogsFrom(failDrawLogStart);
      const afterFailDrawSample = H.gpu3dPassRun(4, W, Hpx, 0, encPass({
        clearColor: [0, 0, 0, 1],
        draws: [{ pipe: 4, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_DEPTH_TEX + 22, 1]] }],
      }));
      // Pre-draw vertex/instance stream bounds checks (non-indexed vertex count and instance count exceed buffer size).
      const streamLogStart = logs.length;
      const shortVbPass = H.gpu3dPassRun(22, W, Hpx, TGT_DEPTH, encPass({
        clearColor: [0, 0, 0, 1], clearDepth: 1.0,
        draws: [{ pipe: 2, vbs: [7], count: 13, inst: 1 }],
      }));
      const shortInstPass = H.gpu3dPassRun(22, W, Hpx, TGT_DEPTH, encPass({
        clearColor: [0, 0, 0, 1], clearDepth: 1.0,
        draws: [{ pipe: 1, vbs: [1, 4], ib: 2, ibU32: false, count: 6, first: 0, inst: 3, uniforms: [[0, 5]] }],
      }));
      markExpectedLogsFrom(streamLogStart);
      const streamErr = gl.getError();

      gl.activeTexture(gl.TEXTURE2); gl.bindSampler(2, null); gl.bindTexture(gl.TEXTURE_2D, null);
      gl.activeTexture(gl.TEXTURE0);
      gl.deleteFramebuffer(dFb); gl.deleteFramebuffer(rFb); gl.deleteRenderbuffer(dRb); gl.deleteVertexArray(dVao);
      gl.deleteBuffer(dVbo); gl.deleteBuffer(dEbo); gl.deleteBuffer(dUbo); gl.deleteBuffer(dUboIndexed);
      gl.deleteTexture(dTex0); gl.deleteTexture(dTex2); gl.deleteTexture(dFbTex); gl.deleteSampler(dSamp2); gl.deleteProgram(dProg);

      const post2d = await presentLayer(1);
      const twoDOk = near(pxAt(post2d, W, 16, 16), [255, 0, 0, 255]) && near(pxAt(post2d, W, 44, 16), [0, 0, 255, 255]);
      record('webgl2_host_2d_baseline_and_2d_ok',
        okPass === 1 && failPass === 0 && pBigGlOk === 1 && uSmallGlOk === 1 && prime22 === 1 &&
        failDrawPass === 0 && failDrawLogged && afterFailDrawSample === 0 &&
        shortVbPass === 0 && shortInstPass === 0 && streamErr === gl.NO_ERROR &&
        okErr === gl.NO_ERROR && failErr === gl.NO_ERROR && failDrawErr === gl.NO_ERROR &&
        isHostBaseline(afterOkState) && isHostBaseline(afterFailState) && isHostBaseline(afterFailDrawState) && twoDOk,
        { okPass, failPass, pBigGlOk, uSmallGlOk, prime22, failDrawPass, failDrawLogged, afterFailDrawSample, shortVbPass, shortInstPass, streamErr, okErr, failErr, failDrawErr, okBaseline: isHostBaseline(afterOkState), okDiff: baselineDiff(afterOkState), failBaseline: isHostBaseline(afterFailState), failDiff: baselineDiff(afterFailState), failDrawBaseline: isHostBaseline(afterFailDrawState), failDrawDiff: baselineDiff(afterFailDrawState), twoDOk }
      );

      // ---- Test 10b: Steady-state zero synchronous WebGL2 queries (12 draws, buffer updates, texture/sampler, depth, 4x MSAA, mipmaps) ----
      const uboDyn = new Float32Array([0.0, 1.0, 0.0, 1.0]);
      const vbDyn = new Float32Array([
        -1, 1, 0, 1, 0, 0, 1,  -1, -1, 0, 1, 0, 0, 1,   1, -1, 0, 1, 0, 0, 1,
        -1, 1, 0, 1, 0, 0, 1,   1, -1, 0, 1, 0, 0, 1,   1,  1, 0, 1, 0, 0, 1,
      ]);
      const ibDyn = new Uint16Array([0, 1, 2, 0, 2, 3]);
      const texRed = new Uint8Array([
        255, 0, 0, 255,  255, 0, 0, 255,
        255, 0, 0, 255,  255, 0, 0, 255,
      ]);
      const zBufOk =
        H.gpu3dBufferCreate(190, 3, new Uint8Array(uboDyn.buffer)) === 1 &&
        H.gpu3dBufferCreate(191, 0, new Uint8Array(vbDyn.buffer)) === 1 &&
        H.gpu3dBufferCreate(192, 1, new Uint8Array(ibDyn.buffer)) === 1 &&
        H.gpu3dTextureCreate(190, 2, 2, 0, false, texRed) === 1;
      const pZ12 = encPipeline({
        glslVs: glslVsU, glslFs: glslFsU,
        uniformBlocks: [[0, 'U']],
        streams: [
          { stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }] },
          { stride: 16, stepMode: 1, attrs: [{ loc: 1, fmt: 3, off: 0 }] },
        ],
        hasDepth: true, depthTest: true, depthWrite: true, depthCompare: 2,
      });
      const pZMsaa = encPipeline({
        glslVs: glslVsFlat, glslFs: glslFsFlat,
        streams: [{ stride: 28, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }, { loc: 1, fmt: 3, off: 12 }] }],
        hasDepth: true, sampleCount: 4, depthTest: true, depthWrite: true, depthCompare: 2,
      });
      const pZMip = encPipeline({
        glslVs: glslVsTex, glslFs: glslFsTex,
        textureBindings: [[0, 0, 'u_tex']],
        streams: [{ stride: 16, stepMode: 0, attrs: [{ loc: 0, fmt: 1, off: 0 }, { loc: 1, fmt: 1, off: 8 }] }],
      });
      const zPipesOk = await makePipes(H, 
        new Int32Array([190, 191, 192]),
        encBatch([pZ12, pZMsaa, pZMip])
      ) === 1;
      const draws12 = [];
      for (let i = 0; i < 12; i++) {
        draws12.push({
          pipe: 190, vbs: [1, 4], ib: 192, ibU32: false, count: 6, first: 0, inst: 1,
          uniforms: [[0, 190]],
          scissor: [(i % 4) * 16, Math.floor(i / 4) * 16, 16, 16],
        });
      }
      const runSteadyFrame = (flip) => {
        uboDyn[0] = flip ? 1.0 : 0.0;
        uboDyn[1] = flip ? 0.0 : 1.0;
        const uOk = H.gpu3dBufferUpdate(190, 0, new Uint8Array(uboDyn.buffer)) === 1;
        const vOk = H.gpu3dBufferUpdate(191, 0, new Uint8Array(vbDyn.buffer)) === 1;
        const iOk = H.gpu3dBufferUpdate(192, 0, new Uint8Array(ibDyn.buffer)) === 1;
        const p1 = H.gpu3dPassRun(190, W, Hpx, TGT_DEPTH, encPass({
          clearColor: [0, 0, 0, 1], clearDepth: 1.0, viewport: [0, 0, W, Hpx], draws: draws12,
        })) === 1;
        const p2 = hasMsaa ? (H.gpu3dPassRun(191, W, Hpx, TGT_DEPTH | TGT_MSAA_4X, encPass({
          clearColor: [0, 0, 0, 1], clearDepth: 1.0, viewport: [0, 0, W, Hpx],
          draws: [{ pipe: 191, vbs: [191], count: 6, inst: 1 }],
        })) === 1) : true;
        const p3 = H.gpu3dPassRun(192, W, Hpx, TGT_MIPMAPS, encPass({
          clearColor: [0, 0, 0, 1], viewport: [0, 0, W, Hpx],
          draws: [{ pipe: 192, vbs: [6], count: 6, inst: 1, textures: [[0, 0, 20971520 + 190, 1]] }],
        })) === 1;
        return uOk && vOk && iOk && p1 && p2 && p3;
      };
      // Warm up (2 frames) so context caps, attachments, and orientation are cached.
      const warmOk = runSteadyFrame(false) && runSteadyFrame(true);
      const syncCounts = {
        getError: 0,
        getParameter: 0,
        getParameterRoundTrip: 0,
        getIndexedParameter: 0,
        isEnabled: 0,
        checkFramebufferStatus: 0,
        finish: 0,
        readPixels: 0,
      };
      const roundTripParams = new Set([
        gl.SCISSOR_BOX, gl.COLOR_WRITEMASK, gl.COLOR_CLEAR_VALUE, gl.DEPTH_CLEAR_VALUE,
        gl.DEPTH_WRITEMASK, gl.DEPTH_FUNC, gl.POLYGON_OFFSET_FACTOR, gl.POLYGON_OFFSET_UNITS,
        gl.CULL_FACE_MODE, gl.FRONT_FACE, gl.BLEND_EQUATION_RGB, gl.BLEND_EQUATION_ALPHA,
        gl.BLEND_SRC_RGB, gl.BLEND_DST_RGB, gl.BLEND_SRC_ALPHA, gl.BLEND_DST_ALPHA,
      ]);
      const oGetErr = gl.getError;
      const oGetParam = gl.getParameter;
      const oGetIdxParam = gl.getIndexedParameter;
      const oIsEnabled = gl.isEnabled;
      const oCheckFb = gl.checkFramebufferStatus;
      const oFinish = gl.finish;
      const oReadPx = gl.readPixels;
      let countActive = false;
      gl.getError = function () { if (countActive) syncCounts.getError++; return oGetErr.apply(this, arguments); };
      gl.getParameter = function (p) {
        if (countActive) {
          syncCounts.getParameter++;
          if (roundTripParams.has(p)) syncCounts.getParameterRoundTrip++;
        }
        return oGetParam.apply(this, arguments);
      };
      gl.getIndexedParameter = function () { if (countActive) syncCounts.getIndexedParameter++; return oGetIdxParam.apply(this, arguments); };
      gl.isEnabled = function () { if (countActive) syncCounts.isEnabled++; return oIsEnabled.apply(this, arguments); };
      gl.checkFramebufferStatus = function () { if (countActive) syncCounts.checkFramebufferStatus++; return oCheckFb.apply(this, arguments); };
      gl.finish = function () { if (countActive) syncCounts.finish++; return oFinish.apply(this, arguments); };
      gl.readPixels = function () { if (countActive) syncCounts.readPixels++; return oReadPx.apply(this, arguments); };
      let steadyOk = true;
      try {
        countActive = true;
        for (let f = 0; f < 5; f++) {
          if (!runSteadyFrame((f & 1) === 0)) { steadyOk = false; break; }
        }
      } finally {
        countActive = false;
        gl.getError = oGetErr;
        gl.getParameter = oGetParam;
        gl.getIndexedParameter = oGetIdxParam;
        gl.isEnabled = oIsEnabled;
        gl.checkFramebufferStatus = oCheckFb;
        gl.finish = oFinish;
        gl.readPixels = oReadPx;
      }
      // Verify output pixels after the last steady frame (f = 4 -> flip=true -> red).
      const zBatch = await presentBatch(hasMsaa ? [190, 191, 192] : [190, 192]);
      const z190 = pxAt(zBatch.get(190), W, 8, 8);
      const z191 = hasMsaa ? pxAt(zBatch.get(191), W, 32, 32) : [255, 0, 0, 255];
      const z192 = pxAt(zBatch.get(192), W, 32, 32);
      const postSteadyErr = gl.getError();
      const zeroSync =
        syncCounts.getError === 0 &&
        syncCounts.getParameter === 0 &&
        syncCounts.getParameterRoundTrip === 0 &&
        syncCounts.getIndexedParameter === 0 &&
        syncCounts.isEnabled === 0 &&
        syncCounts.checkFramebufferStatus === 0 &&
        syncCounts.finish === 0 &&
        syncCounts.readPixels === 0;
      record('webgl2_steady_state_zero_sync',
        zBufOk && zPipesOk && warmOk && steadyOk && zeroSync &&
        postSteadyErr === gl.NO_ERROR &&
        near(z190, [255, 0, 0, 255]) && near(z191, [255, 0, 0, 255]) && near(z192, [255, 0, 0, 255]),
        { zBufOk, zPipesOk, warmOk, steadyOk, syncCounts, postSteadyErr, z190, z191, z192 }
      );
      // Verify opt-in INVAR_GPU3D_DEBUG=1 re-enables getError checks without breaking valid frames.
      const prevSearch = w.location.search;
      w.history.replaceState(null, '', w.location.pathname + '?INVAR_GPU3D_DEBUG=1');
      let dbgGetErr = 0;
      const oGetErr2 = gl.getError;
      gl.getError = function () { dbgGetErr++; return oGetErr2.apply(this, arguments); };
      let dbgOk = false;
      try {
        dbgOk = runSteadyFrame(true);
      } finally {
        gl.getError = oGetErr2;
        w.history.replaceState(null, '', w.location.pathname + prevSearch);
      }
      record('webgl2_debug_mode_checks_errors', dbgOk && dbgGetErr > 0, { dbgOk, dbgGetErr });

      // ---- Test 10c: Indexed draw bounds checks for u16 and u32 (valid slice, OOB slice, bad->good, good->bad) ----
      const idxLogStart = logs.length;
      const runIdxDraw = (ibId, isU32, first, count) => H.gpu3dPassRun(190, W, Hpx, TGT_DEPTH, encPass({
        clearColor: [0, 0, 0, 1], clearDepth: 1.0, viewport: [0, 0, W, Hpx],
        draws: [{ pipe: 190, vbs: [1, 4], ib: ibId, ibU32: isU32, count, first, inst: 1, uniforms: [[0, 190]] }],
      }));
      // u16: [0, 1, 99, 0, 2, 3] against nearPos (4 verts: 0..3)
      const u16BadBuf = new Uint16Array([0, 1, 99, 0, 2, 3]);
      const u16GoodPatch = new Uint16Array([2]);
      const u16BadPatch = new Uint16Array([99]);
      const u16AltBadPatch = new Uint16Array([88]);
      const u16SliceBadPatch = new Uint16Array([99]);
      const u16SliceGoodPatch = new Uint16Array([2]);
      const u16UpBadOk = H.gpu3dBufferUpdate(192, 0, new Uint8Array(u16BadBuf.buffer)) === 1;
      const u16ValidSliceOk = runIdxDraw(192, false, 3, 3) === 1;
      const u16ValidSliceErr = gl.getError();
      const u16OobFullRej = runIdxDraw(192, false, 0, 6) === 0;
      const u16OobFullErr = gl.getError();
      const u16OobHeadRej = runIdxDraw(192, false, 0, 3) === 0;
      const u16OobHeadErr = gl.getError();
      // Still bad with a different OOB value in [0,3), and cached valid slice [3,6) invalidates on overlap.
      const u16AltPatchOk = H.gpu3dBufferUpdate(192, 2 * 2, new Uint8Array(u16AltBadPatch.buffer)) === 1;
      const u16OobAltRej = runIdxDraw(192, false, 0, 3) === 0;
      const u16SliceBreakOk = H.gpu3dBufferUpdate(192, 4 * 2, new Uint8Array(u16SliceBadPatch.buffer)) === 1;
      const u16SliceBreakRej = runIdxDraw(192, false, 3, 3) === 0;
      const u16SlicePatchOk = H.gpu3dBufferUpdate(192, 4 * 2, new Uint8Array(u16SliceGoodPatch.buffer)) === 1;
      const u16ValidAfterPatchOk = runIdxDraw(192, false, 3, 3) === 1;
      // Bad -> good: shrinking the sole max index lets the full draw pass again.
      const u16FixOk = H.gpu3dBufferUpdate(192, 2 * 2, new Uint8Array(u16GoodPatch.buffer)) === 1;
      const u16FullAfterFixOk = runIdxDraw(192, false, 0, 6) === 1;
      const u16FixErr = gl.getError();
      // Good -> bad: raising an index rejects [0,6) while [3,3) remains valid.
      const u16BreakOk = H.gpu3dBufferUpdate(192, 2 * 2, new Uint8Array(u16BadPatch.buffer)) === 1;
      const u16FullAfterBreakRej = runIdxDraw(192, false, 0, 6) === 0;
      const u16ValidAfterBreakOk = runIdxDraw(192, false, 3, 3) === 1;
      const u16BreakErr = gl.getError();

      // u32: [0, 1, 0xFFFFFFFE, 0, 2, 3] against nearPos (4 verts: 0..3); 0xFFFFFFFF is primitive restart.
      const u32BadBuf = new Uint32Array([0, 1, 0xfffffffe, 0, 2, 3]);
      const u32GoodPatch = new Uint32Array([2]);
      const u32BadPatch = new Uint32Array([0xfffffffe]);
      const u32CreateOk = H.gpu3dBufferCreate(193, 2, new Uint8Array(u32BadBuf.buffer)) === 1;
      const u32ValidSliceOk = runIdxDraw(193, true, 3, 3) === 1;
      const u32ValidSliceErr = gl.getError();
      const u32OobFullRej = runIdxDraw(193, true, 0, 6) === 0;
      const u32OobFullErr = gl.getError();
      const u32OobHeadRej = runIdxDraw(193, true, 0, 3) === 0;
      const u32OobHeadErr = gl.getError();
      // Bad -> good
      const u32FixOk = H.gpu3dBufferUpdate(193, 2 * 4, new Uint8Array(u32GoodPatch.buffer)) === 1;
      const u32FullAfterFixOk = runIdxDraw(193, true, 0, 6) === 1;
      const u32FixErr = gl.getError();
      // Good -> bad
      const u32BreakOk = H.gpu3dBufferUpdate(193, 2 * 4, new Uint8Array(u32BadPatch.buffer)) === 1;
      const u32FullAfterBreakRej = runIdxDraw(193, true, 0, 6) === 0;
      const u32ValidAfterBreakOk = runIdxDraw(193, true, 3, 3) === 1;
      const u32BreakErr = gl.getError();
      // Trailing unused bytes at the end of index buffers stay accepted (compatible with GL baseline).
      const u16TailCreateOk = H.gpu3dBufferCreate(194, 1, new Uint8Array(13)) === 1;
      const u32TailCreateOk = H.gpu3dBufferCreate(195, 2, new Uint8Array(25)) === 1;
      const u16Tail6Ok = runIdxDraw(194, false, 0, 6) === 1;
      const u16Tail7Rej = runIdxDraw(194, false, 0, 7) === 0;
      const u16TailPatchOk = H.gpu3dBufferUpdate(194, 12, new Uint8Array([0xff])) === 1;
      const u16Tail6AfterPatchOk = runIdxDraw(194, false, 0, 6) === 1;
      const u32Tail6Ok = runIdxDraw(195, true, 0, 6) === 1;
      const u32Tail7Rej = runIdxDraw(195, true, 0, 7) === 0;
      const u32TailPatchOk = H.gpu3dBufferUpdate(195, 24, new Uint8Array([0xff])) === 1;
      const u32Tail6AfterPatchOk = runIdxDraw(195, true, 0, 6) === 1;
      const uTailErr = gl.getError();
      // Full replacement drops stale max and clears cached slices in one pass.
      const u16FullRepOk = H.gpu3dBufferUpdate(192, 0, new Uint8Array(new Uint16Array([0, 1, 2, 0, 2, 3]).buffer)) === 1;
      const u16FullRepDrawOk = runIdxDraw(192, false, 0, 6) === 1;
      const u16FullRepBadOk = H.gpu3dBufferUpdate(192, 0, new Uint8Array(new Uint16Array([0, 1, 99, 0, 2, 3]).buffer)) === 1;
      const u16FullRepSliceRej = runIdxDraw(192, false, 0, 6) === 0;
      const u16FullRepSliceValid = runIdxDraw(192, false, 3, 3) === 1;
      // Restore buffer 192 and verify valid steady draws remain error-free.
      const u16RestoreOk = H.gpu3dBufferUpdate(192, 0, new Uint8Array(ibDyn.buffer)) === 1;
      const u16FinalDrawOk = runIdxDraw(192, false, 0, 6) === 1;
      markExpectedLogsFrom(idxLogStart);
      record('webgl2_index_bounds_u16_u32',
        u16UpBadOk && u16ValidSliceOk && u16OobFullRej && u16OobHeadRej &&
        u16AltPatchOk && u16OobAltRej && u16SliceBreakOk && u16SliceBreakRej && u16SlicePatchOk && u16ValidAfterPatchOk &&
        u16FixOk && u16FullAfterFixOk && u16BreakOk && u16FullAfterBreakRej && u16ValidAfterBreakOk &&
        u32CreateOk && u32ValidSliceOk && u32OobFullRej && u32OobHeadRej &&
        u32FixOk && u32FullAfterFixOk && u32BreakOk && u32FullAfterBreakRej && u32ValidAfterBreakOk &&
        u16TailCreateOk && u32TailCreateOk && u16Tail6Ok && u16Tail7Rej && u16TailPatchOk && u16Tail6AfterPatchOk &&
        u32Tail6Ok && u32Tail7Rej && u32TailPatchOk && u32Tail6AfterPatchOk && uTailErr === 0 &&
        u16FullRepOk && u16FullRepDrawOk && u16FullRepBadOk && u16FullRepSliceRej && u16FullRepSliceValid &&
        u16RestoreOk && u16FinalDrawOk &&
        u16ValidSliceErr === 0 && u16OobFullErr === 0 && u16OobHeadErr === 0 && u16FixErr === 0 && u16BreakErr === 0 &&
        u32ValidSliceErr === 0 && u32OobFullErr === 0 && u32OobHeadErr === 0 && u32FixErr === 0 && u32BreakErr === 0,
        {
          u16ValidSliceOk, u16OobFullRej, u16OobHeadRej, u16OobAltRej, u16ValidAfterPatchOk,
          u16FullAfterFixOk, u16FullAfterBreakRej, u16ValidAfterBreakOk,
          u32CreateOk, u32ValidSliceOk, u32OobFullRej, u32OobHeadRej,
          u32FullAfterFixOk, u32FullAfterBreakRej, u32ValidAfterBreakOk,
          u16TailCreateOk, u32TailCreateOk, u16Tail6Ok, u16Tail7Rej, u16TailPatchOk, u16Tail6AfterPatchOk,
          u32Tail6Ok, u32Tail7Rej, u32TailPatchOk, u32Tail6AfterPatchOk, uTailErr,
          u16FullRepOk, u16FullRepDrawOk, u16FullRepBadOk, u16FullRepSliceRej, u16FullRepSliceValid,
          u16RestoreOk, u16FinalDrawOk,
          u16ValidSliceErr, u16OobFullErr, u16OobHeadErr, u16FixErr, u16BreakErr,
          u32ValidSliceErr, u32OobFullErr, u32OobHeadErr, u32FixErr, u32BreakErr,
        }
      );

      // ---- Test 10d: Table-driven GL parity matrix (attributes, active UBOs, last vertex, primitive restart, trailing bytes; u16 + u32, debug off) ----
      const matLogStart = logs.length;
      const tblBufOk =
        H.gpu3dBufferCreate(301, 0, new Uint8Array(new Float32Array([-1, 1, 0, -1, -1, 0, 1, -1, 0, 1, 1, 0]).buffer)) === 1 && // 48B (4 vec3)
        H.gpu3dBufferCreate(302, 0, new Uint8Array(60)) === 1 && // 60B (stride16 vec3 -> 4 verts, no trailing pad)
        H.gpu3dBufferCreate(303, 0, new Uint8Array(59)) === 1 && // 59B (stride16 vec3 -> 3 verts)
        H.gpu3dBufferCreate(304, 0, new Uint8Array(4)) === 1 &&  // 4B (0 vec3)
        H.gpu3dBufferCreate(305, 3, new Uint8Array(16)) === 1 && // 16B UBO
        H.gpu3dBufferCreate(306, 3, new Uint8Array(32)) === 1 && // 32B UBO
        H.gpu3dBufferCreate(310, 1, new Uint8Array(new Uint16Array([0, 1, 2, 0, 2, 3]).buffer)) === 1 &&
        H.gpu3dBufferCreate(311, 2, new Uint8Array(new Uint32Array([0, 1, 2, 0, 2, 3]).buffer)) === 1 &&
        H.gpu3dBufferCreate(312, 1, new Uint8Array(new Uint16Array([0, 1, 99, 0, 2, 3]).buffer)) === 1 &&
        H.gpu3dBufferCreate(313, 2, new Uint8Array(new Uint32Array([0, 1, 99, 0, 2, 3]).buffer)) === 1 &&
        H.gpu3dBufferCreate(314, 1, new Uint8Array(new Uint16Array([0xffff, 0xffff, 0xffff]).buffer)) === 1 &&
        H.gpu3dBufferCreate(315, 2, new Uint8Array(new Uint32Array([0xffffffff, 0xffffffff, 0xffffffff]).buffer)) === 1 &&
        H.gpu3dBufferCreate(316, 1, new Uint8Array(new Uint16Array([0, 1, 2, 0xffff, 0, 1, 3]).buffer)) === 1 &&
        H.gpu3dBufferCreate(317, 2, new Uint8Array(new Uint32Array([0, 1, 2, 0xffffffff, 0, 1, 3]).buffer)) === 1 &&
        H.gpu3dBufferCreate(318, 1, new Uint8Array(new Uint16Array([0, 1, 2, 0xfffe]).buffer)) === 1 &&
        H.gpu3dBufferCreate(319, 2, new Uint8Array(new Uint32Array([0, 1, 2, 0xfffffffe]).buffer)) === 1 &&
        H.gpu3dBufferCreate(320, 1, new Uint8Array(new Uint16Array([0, 1, 2, 0xffff]).buffer)) === 1 &&
        H.gpu3dBufferCreate(321, 2, new Uint8Array(new Uint32Array([0, 1, 2, 0xffffffff]).buffer)) === 1 &&
        H.gpu3dBufferCreate(322, 1, new Uint8Array(13)) === 1 && // 6 u16 + 1 trailing byte
        H.gpu3dBufferCreate(323, 2, new Uint8Array(25)) === 1 && // 6 u32 + 1 trailing byte
        H.gpu3dBufferCreate(324, 1, new Uint8Array(new Uint16Array([0, 1, 2, 0xffff, 0, 1, 3]).buffer)) === 1 &&
        H.gpu3dBufferCreate(325, 2, new Uint8Array(new Uint32Array([0, 1, 2, 0xffffffff, 0, 1, 3]).buffer)) === 1;
      const fsT = '#version 300 es\\nprecision highp float;\\nout vec4 o;\\nvoid main() { o = vec4(1.0); }';
      const vsTF = '#version 300 es\\nlayout(location=0) in vec3 p;\\nvoid main() { gl_Position = vec4(p, 1.0); }';
      const vsTU = '#version 300 es\\nlayout(location=0) in uvec3 p;\\nvoid main() { gl_Position = vec4(vec3(p), 1.0); }';
      const vsTI = '#version 300 es\\nlayout(location=0) in ivec3 p;\\nvoid main() { gl_Position = vec4(vec3(p), 1.0); }';
      const vsTF2 = '#version 300 es\\nlayout(location=0) in vec3 p;\\nlayout(location=1) in vec3 q;\\nvoid main() { gl_Position = vec4(p + q, 1.0); }';
      const vsTU2 = '#version 300 es\\nlayout(location=0) in vec3 p;\\nlayout(location=1) in uvec2 q;\\nvoid main() { gl_Position = vec4(p + vec3(q, 0.0), 1.0); }';
      const vsTI2 = '#version 300 es\\nlayout(location=0) in vec3 p;\\nlayout(location=1) in ivec2 q;\\nvoid main() { gl_Position = vec4(p + vec3(q, 0.0), 1.0); }';
      const vsTMat = '#version 300 es\\nlayout(location=0) in mat2 m;\\nvoid main() { gl_Position = vec4(m[0], m[1]); }';
      const vsTUbo = '#version 300 es\\nlayout(location=0) in vec3 p;\\nlayout(std140) uniform U { vec4 u; };\\nvoid main() { gl_Position = vec4(p, 1.0) + u; }';
      const vsTUbo2 = '#version 300 es\\nlayout(location=0) in vec3 p;\\nlayout(std140) uniform U { vec4 u; };\\nlayout(std140) uniform Other { vec4 a; vec4 b; };\\nvoid main() { gl_Position = vec4(p, 1.0) + u + a + b; }';
      const tblPipes = [
        [301, { glslVs: vsTF, glslFs: fsT, streams: [{ stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }] }] }],
        [302, { glslVs: vsTF, glslFs: fsT, streams: [{ stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 4, off: 0 }] }] }],
        [303, { glslVs: vsTU, glslFs: fsT, streams: [{ stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }] }] }],
        [304, { glslVs: vsTU, glslFs: fsT, streams: [{ stride: 4, stepMode: 0, attrs: [{ loc: 0, fmt: 4, off: 0 }] }] }],
        [305, { glslVs: vsTI, glslFs: fsT, streams: [{ stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }] }] }],
        [306, { glslVs: vsTI, glslFs: fsT, streams: [{ stride: 4, stepMode: 0, attrs: [{ loc: 0, fmt: 4, off: 0 }] }] }],
        [307, { glslVs: vsTF, glslFs: fsT, streams: [{ stride: 4, stepMode: 0, attrs: [{ loc: 0, fmt: 0, off: 0 }] }] }],
        [308, { glslVs: vsTF2, glslFs: fsT, streams: [{ stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }] }] }],
        [309, { glslVs: vsTU2, glslFs: fsT, streams: [{ stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }] }] }],
        [310, { glslVs: vsTI2, glslFs: fsT, streams: [{ stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }] }] }],
        [311, { glslVs: vsTMat, glslFs: fsT, streams: [{ stride: 16, stepMode: 0, attrs: [{ loc: 0, fmt: 1, off: 0 }, { loc: 1, fmt: 1, off: 8 }] }] }],
        [312, { glslVs: vsTMat, glslFs: fsT, streams: [{ stride: 16, stepMode: 0, attrs: [{ loc: 0, fmt: 1, off: 0 }, { loc: 1, fmt: 4, off: 8 }] }] }],
        [313, { glslVs: vsTUbo, glslFs: fsT, uniformBlocks: [[0, 'U']], streams: [{ stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }] }] }],
        [314, { glslVs: vsTUbo, glslFs: fsT, uniformBlocks: [[1, 'U']], streams: [{ stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }] }] }],
        [315, { glslVs: vsTUbo, glslFs: fsT, uniformBlocks: [], streams: [{ stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }] }] }],
        [316, { glslVs: vsTUbo, glslFs: fsT, uniformBlocks: [[1, 'Other']], streams: [{ stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }] }] }],
        [317, { glslVs: vsTUbo, glslFs: fsT, uniformBlocks: [[0, 'Other']], streams: [{ stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }] }] }],
        [318, { glslVs: vsTUbo2, glslFs: fsT, uniformBlocks: [[0, 'U']], streams: [{ stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }] }] }],
        [319, { glslVs: vsTF, glslFs: fsT, streams: [{ stride: 16, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }] }] }],
        [320, { glslVs: vsTF, glslFs: fsT, streams: [{ stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }, { loc: 1, fmt: 2, off: 0 }] }] }],
        [321, { glslVs: glslVsU, glslFs: glslFsU, uniformBlocks: [[0, 'U']], streams: [{ stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 4, off: 0 }] }, { stride: 16, stepMode: 1, attrs: [{ loc: 1, fmt: 3, off: 0 }] }], hasDepth: true }],
        [322, { glslVs: glslVsU, glslFs: glslFsU, uniformBlocks: [], streams: [{ stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }] }, { stride: 16, stepMode: 1, attrs: [{ loc: 1, fmt: 3, off: 0 }] }], hasDepth: true }],
        [323, { glslVs: glslVsU, glslFs: glslFsU, uniformBlocks: [[1, 'Other']], streams: [{ stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }] }, { stride: 16, stepMode: 1, attrs: [{ loc: 1, fmt: 3, off: 0 }] }], hasDepth: true }],
      ];
      let tblPipeOk = true;
      for (const [id, desc] of tblPipes) {
        if (H.gpu3dPipelineCreate(id, encPipeline(desc)) !== 1) tblPipeOk = false;
      }
      if (!await settled(H, tblPipes.map(([id]) => id))) tblPipeOk = false;
      const tblCases = [
        { name: 'f_on_vec3', draw: { pipe: 301, vbs: [301], count: 3 }, expect: 1 },
        { name: 'u_on_vec3', draw: { pipe: 302, vbs: [301], count: 3 }, expect: 0 },
        { name: 'f_on_uvec3', draw: { pipe: 303, vbs: [301], count: 3 }, expect: 0 },
        { name: 'u_on_uvec3', draw: { pipe: 304, vbs: [301], count: 3 }, expect: 1 },
        { name: 'f_on_ivec3', draw: { pipe: 305, vbs: [301], count: 3 }, expect: 0 },
        { name: 'u_on_ivec3', draw: { pipe: 306, vbs: [301], count: 3 }, expect: 0 },
        { name: 'float_on_vec3', draw: { pipe: 307, vbs: [301], count: 3 }, expect: 1 },
        { name: 'missing_float_attr', draw: { pipe: 308, vbs: [301], count: 3 }, expect: 1 },
        { name: 'missing_uvec2_attr', draw: { pipe: 309, vbs: [301], count: 3 }, expect: 0 },
        { name: 'missing_ivec2_attr', draw: { pipe: 310, vbs: [301], count: 3 }, expect: 0 },
        { name: 'mat2_valid', draw: { pipe: 311, vbs: [301], count: 3 }, expect: 1 },
        { name: 'mat2_col1_uint', draw: { pipe: 312, vbs: [301], count: 3 }, expect: 0 },
        { name: 'extra_unused_attr_vb4', draw: { pipe: 320, vbs: [304], count: 1 }, expect: 0 },
        { name: 'count0_bad_attr', draw: { pipe: 302, vbs: [301], count: 0 }, expect: 1 },
        { name: 'inst0_bad_attr', draw: { pipe: 302, vbs: [301], count: 3, inst: 0 }, expect: 1 },
        { name: 'ubo_valid_slot0', draw: { pipe: 313, vbs: [301], count: 3, uniforms: [[0, 305]] }, expect: 1 },
        { name: 'ubo_valid_slot1', draw: { pipe: 314, vbs: [301], count: 3, uniforms: [[1, 305]] }, expect: 1 },
        { name: 'ubo_omitted', draw: { pipe: 315, vbs: [301], count: 3 }, expect: 0 },
        { name: 'ubo_wrong_slot1', draw: { pipe: 316, vbs: [301], count: 3, uniforms: [[1, 305]] }, expect: 0 },
        { name: 'ubo_wrong_slot0_16B', draw: { pipe: 317, vbs: [301], count: 3, uniforms: [[0, 305]] }, expect: 1 },
        { name: 'ubo_omit_other32_slot0_16B', draw: { pipe: 318, vbs: [301], count: 3, uniforms: [[0, 305]] }, expect: 0 },
        { name: 'ubo_omit_other32_slot0_32B', draw: { pipe: 318, vbs: [301], count: 3, uniforms: [[0, 306]] }, expect: 1 },
        { name: 'ubo_unlisted_draw_slot0', draw: { pipe: 315, vbs: [301], count: 3, uniforms: [[0, 305]] }, expect: 0 },
        { name: 'count0_bad_ubo', draw: { pipe: 315, vbs: [301], count: 0 }, expect: 1 },
        { name: 'test10b_fmt4_on_vec3', tgtFlags: TGT_DEPTH, draw: { pipe: 321, vbs: [1, 4], ib: 192, ibU32: false, count: 3, first: 3, uniforms: [[0, 190]] }, expect: 0 },
        { name: 'test10b_omit_U', tgtFlags: TGT_DEPTH, draw: { pipe: 322, vbs: [1, 4], ib: 192, ibU32: false, count: 3, first: 3 }, expect: 0 },
        { name: 'test10b_other_at_slot1', tgtFlags: TGT_DEPTH, draw: { pipe: 323, vbs: [1, 4], ib: 192, ibU32: false, count: 3, first: 3, uniforms: [[1, 305]] }, expect: 0 },
      ];
      for (const isU32 of [false, true]) {
        const tag = isU32 ? 'u32' : 'u16';
        const o = isU32 ? 1 : 0;
        tblCases.push(
          { name: tag + '_valid_full', draw: { pipe: 301, vbs: [301], ib: 310 + o, ibU32: isU32, count: 6 }, expect: 1 },
          { name: tag + '_valid_slice', draw: { pipe: 301, vbs: [301], ib: 312 + o, ibU32: isU32, first: 3, count: 3 }, expect: 1 },
          { name: tag + '_oob_full', draw: { pipe: 301, vbs: [301], ib: 312 + o, ibU32: isU32, count: 6 }, expect: 0 },
          { name: tag + '_last_vert_60B', draw: { pipe: 319, vbs: [302], ib: 316 + o, ibU32: isU32, count: 7 }, expect: 1 },
          { name: tag + '_last_vert_59B_idx3', draw: { pipe: 319, vbs: [303], ib: 316 + o, ibU32: isU32, count: 7 }, expect: 0 },
          { name: tag + '_last_vert_59B_idx2', draw: { pipe: 319, vbs: [303], ib: 320 + o, ibU32: isU32, count: 4 }, expect: 1 },
          { name: tag + '_all_restart_vb4', draw: { pipe: 301, vbs: [304], ib: 314 + o, ibU32: isU32, count: 3 }, expect: 1 },
          { name: tag + '_all_restart_vb48', draw: { pipe: 301, vbs: [301], ib: 314 + o, ibU32: isU32, count: 3 }, expect: 1 },
          { name: tag + '_restart_mixed', draw: { pipe: 301, vbs: [301], ib: 316 + o, ibU32: isU32, count: 7 }, expect: 1 },
          { name: tag + '_restart_m1', draw: { pipe: 301, vbs: [301], ib: 318 + o, ibU32: isU32, count: 4 }, expect: 0 },
          { name: tag + '_trailing_6', draw: { pipe: 301, vbs: [301], ib: 322 + o, ibU32: isU32, count: 6 }, expect: 1 },
          { name: tag + '_trailing_7', draw: { pipe: 301, vbs: [301], ib: 322 + o, ibU32: isU32, count: 7 }, expect: 0 },
        );
      }
      const tblFails = [];
      for (const tc of tblCases) {
        const flags = tc.tgtFlags || 0;
        const got = H.gpu3dPassRun(195, W, Hpx, flags, encPass({
          clearColor: [0, 0, 0, 1], clearDepth: flags & TGT_DEPTH ? 1.0 : null,
          viewport: [0, 0, W, Hpx], draws: [tc.draw],
        }));
        const err = gl.getError();
        if (got !== tc.expect || err !== gl.NO_ERROR) {
          tblFails.push({ name: tc.name, got, expect: tc.expect, err });
        }
      }
      // Patching a max index down to restart must also succeed via whole-buffer rescan (u16 and u32).
      const patchToRestartOk =
        H.gpu3dBufferUpdate(324, 2 * 2, new Uint8Array(new Uint16Array([0xffff]).buffer)) === 1 &&
        H.gpu3dBufferUpdate(324, 6 * 2, new Uint8Array(new Uint16Array([0xffff]).buffer)) === 1 &&
        H.gpu3dPassRun(195, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], viewport: [0, 0, W, Hpx], draws: [{ pipe: 301, vbs: [301], ib: 324, ibU32: false, count: 7 }] })) === 1 &&
        H.gpu3dBufferUpdate(325, 2 * 4, new Uint8Array(new Uint32Array([0xffffffff]).buffer)) === 1 &&
        H.gpu3dBufferUpdate(325, 6 * 4, new Uint8Array(new Uint32Array([0xffffffff]).buffer)) === 1 &&
        H.gpu3dPassRun(195, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], viewport: [0, 0, W, Hpx], draws: [{ pipe: 301, vbs: [301], ib: 325, ibU32: true, count: 7 }] })) === 1 &&
        gl.getError() === gl.NO_ERROR;
      markExpectedLogsFrom(matLogStart);
      record('webgl2_draw_validation_table_u16_u32',
        tblBufOk && tblPipeOk && tblFails.length === 0 && patchToRestartOk,
        { tblBufOk, tblPipeOk, total: tblCases.length, tblFails, patchToRestartOk }
      );

      // ---- Test 10e: GL-judged extra texture/output/unused-stream parity (cold and warm) ----
      const extraLogStart = logs.length;
      const more = {};
      const moreExpect = {
        normal: 1, unsignedSampler: 0, signedSampler: 0, shadowOnColor: 0,
        unsignedOutput: 0, twoTypes: 0, unusedSmallfalse: 1, unusedSmalltrue: 1,
      };
      const trialExtra = async (key, fs, bindings = [[0, 0, 'u_tex']]) => {
        const ok = await makePipe(H, 540, encPipeline({
          glslVs: glslVsTex, glslFs: fs, textureBindings: bindings,
          streams: [{ stride: 16, stepMode: 0, attrs: [{ loc: 0, fmt: 1, off: 0 }, { loc: 1, fmt: 1, off: 8 }] }],
        }));
        const pre = gl.getError();
        const runP = () => H.gpu3dPassRun(540, W, Hpx, 0, encPass({
          clearColor: [0, 0, 0, 1],
          draws: [{ pipe: 540, vbs: [6], count: 6, inst: 1, textures: [[0, 0, 20971520 + 190, 1]] }],
        }));
        const cold = runP(), coldErr = gl.getError();
        const warm = runP(), warmErr = gl.getError();
        more[key] = [ok, pre, cold, coldErr, warm, warmErr];
      };
      await trialExtra('normal', glslFsTex);
      await trialExtra('unsignedSampler', glslFsTex.replace('sampler2D', 'highp usampler2D').replace('texture(u_tex, v_uv)', 'vec4(texture(u_tex, v_uv))'));
      await trialExtra('signedSampler', glslFsTex.replace('sampler2D', 'highp isampler2D').replace('texture(u_tex, v_uv)', 'vec4(texture(u_tex, v_uv))'));
      await trialExtra('shadowOnColor', glslFsTex.replace('sampler2D', 'highp sampler2DShadow').replace('texture(u_tex, v_uv)', 'vec4(texture(u_tex, vec3(v_uv,0.5)))'));
      await trialExtra('unsignedOutput', glslFsTex.replace('out vec4 o', 'out highp uvec4 o').replace('texture(u_tex, v_uv)', 'uvec4(texture(u_tex, v_uv))'));
      await trialExtra('twoTypes', glslFsTex.replace('in vec2 v_uv;', 'uniform highp samplerCube second; in vec2 v_uv;').replace('texture(u_tex, v_uv)', 'texture(u_tex,v_uv)+texture(second, vec3(v_uv,1.0))'));
      for (const inst of [false, true]) {
        const streams = [{ stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }] }, { stride: 16, stepMode: inst ? 1 : 0, attrs: [{ loc: 1, fmt: 3, off: 0 }] }];
        const ok = await makePipe(H, 541, encPipeline({ glslVs: vsTF, glslFs: fsT, streams }));
        const pre = gl.getError();
        const runP = () => H.gpu3dPassRun(541, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [{ pipe: 541, vbs: [301, 304], count: 3, inst: 1 }] }));
        const cold = runP(), coldErr = gl.getError();
        const warm = runP(), warmErr = gl.getError();
        more['unusedSmall' + inst] = [ok, pre, cold, coldErr, warm, warmErr];
      }
      const moreFails = [];
      for (const [k, exp] of Object.entries(moreExpect)) {
        const v = more[k]; // (an output no target takes: its draw ahead leaves an error, which nothing here asks for)
        if (!v || v[0] !== 1 || v[1] !== (k === 'unsignedOutput' ? gl.INVALID_OPERATION : 0) || v[2] !== exp || v[3] !== 0 || v[4] !== exp || v[5] !== 0) {
          moreFails.push({ k, exp, got: v });
        }
      }
      markExpectedLogsFrom(extraLogStart);
      record('webgl2_extra_gl_parity_cold_warm', moreFails.length === 0, { more, moreFails });

      // ---- Test 10f: Signature cache transitions (empty draws, same-ID replacement, UBO resize, transient error recovery) ----
      const cacheLogStart = logs.length;
      const cacheRows = {}, cacheSetup = [];
      const cacheCheck = (label, fn) => { cacheRows[label] = [fn(), gl.getError()]; };
      const cachePass = (target, draws, flags = 0) => H.gpu3dPassRun(target, W, Hpx, flags, encPass({
        clearColor: [0, 0, 0, 1], clearDepth: (flags & TGT_DEPTH) ? 1 : null, draws,
      }));
      const cacheUB = (b) => ({ pipe: 190, vbs: [1, 4], ib: 192, count: 6, inst: 1, uniforms: [[0, b]] });
      cacheCheck('depthSource', () => cachePass(560, [cacheUB(190)], TGT_DEPTH));
      const cColor = 20971520 + 190, cDepth = LAYER_DEPTH_TEX + 560;
      const cPipe = async (fs) => cacheSetup.push(await makePipe(H, 561, encPipeline({
        glslVs: glslVsTex, glslFs: fs, textureBindings: [[0, 0, 'u_tex']],
        streams: [{ stride: 16, stepMode: 0, attrs: [{ loc: 0, fmt: 1, off: 0 }, { loc: 1, fmt: 1, off: 8 }] }],
      })));
      const cSampler = (cmp, min = 0) => cacheSetup.push(H.gpu3dSamplerCreate(561, 0, 0, 0, min, cmp));
      const cTex = (t = cColor, count = 6, inst = 1) => ({ pipe: 561, vbs: [6], count, inst, textures: [[0, 0, t, 561]] });
      const cRun = (name, ...ds) => cacheCheck(name, () => cachePass(562, ds));
      cSampler(0);
      const cShadow = glslFsTex.replace('sampler2D', 'highp sampler2DShadow').replace('texture(u_tex, v_uv)', 'vec4(texture(u_tex, vec3(v_uv,0.5)))');
      await cPipe(cShadow);
      cRun('zero', cTex(cColor, 0)); cRun('zeroInst', cTex(cColor, 6, 0));
      const failLogBefore = logs.length;
      cRun('actual', cTex());
      const failLogAfterFirst = logs.length;
      cRun('repeatBad', cTex());
      const failLogAfterSecond = logs.length;
      cSampler(2);
      cRun('shadowDepthCmp', cTex(cDepth)); cRun('warmShadow', cTex(cDepth));
      cRun('shadowColorCmp', cTex()); cRun('recoverShadow', cTex(cDepth));
      cRun('mixedPass', cTex(cDepth), cTex()); cRun('recoverMixed', cTex(cDepth));
      cSampler(0); cRun('noCmp', cTex(cDepth));
      cSampler(2); cRun('restoredCmp', cTex(cDepth));
      await cPipe(glslFsTex);
      cRun('replaceProgram', cTex(cDepth)); cSampler(0); cRun('nonCmp', cTex(cDepth));
      cRun('normalColor', cTex()); cSampler(2); cRun('colorCmp', cTex());
      cSampler(0); cRun('recoverColor', cTex());
      for (const [i, size] of [4, 16, 16, 4, 16].entries()) {
        cacheSetup.push(H.gpu3dBufferCreate(566, 3, new Uint8Array(size)));
        cacheCheck('ubo' + i, () => cachePass(564, [cacheUB(566)], TGT_DEPTH));
      }
      await cPipe(glslFsTex);
      const origDrawAI = gl.drawArraysInstanced;
      let injected = 0;
      try {
        gl.drawArraysInstanced = function (m, f, c, i) { injected++; return origDrawAI.call(this, m, f, -1, i); };
        cRun('transient', cTex());
      } finally {
        gl.drawArraysInstanced = origDrawAI;
      }
      cRun('retry', cTex()); cRun('retryWarm', cTex());
      // GL implementations differ on whether sampler2D + RGBA8 + COMPARE_REF_TO_TEXTURE raises GL_INVALID_OPERATION.
      const colorCmpExpectOk = (() => {
        const prevProg = gl.getParameter(gl.CURRENT_PROGRAM);
        const prevFb = gl.getParameter(gl.DRAW_FRAMEBUFFER_BINDING);
        const prevAct = gl.getParameter(gl.ACTIVE_TEXTURE);
        gl.activeTexture(gl.TEXTURE0);
        const prevTex = gl.getParameter(gl.TEXTURE_BINDING_2D);
        const prevSamp = gl.getParameter(gl.SAMPLER_BINDING);
        const vs = gl.createShader(gl.VERTEX_SHADER);
        const fs = gl.createShader(gl.FRAGMENT_SHADER);
        const prog = gl.createProgram();
        const tex = gl.createTexture();
        const samp = gl.createSampler();
        const fbTex = gl.createTexture();
        const fb = gl.createFramebuffer();
        let err = 0;
        try {
          gl.shaderSource(vs, '#version 300 es\\nvoid main(){gl_Position=vec4(0,0,0,1);gl_PointSize=1.0;}');
          gl.compileShader(vs);
          gl.shaderSource(fs, '#version 300 es\\nprecision highp float;uniform sampler2D s;out vec4 o;void main(){o=texture(s,vec2(0.5));}');
          gl.compileShader(fs);
          gl.attachShader(prog, vs); gl.attachShader(prog, fs); gl.linkProgram(prog);
          gl.useProgram(prog);
          gl.bindTexture(gl.TEXTURE_2D, fbTex);
          gl.texStorage2D(gl.TEXTURE_2D, 1, gl.RGBA8, 2, 2);
          gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, fb);
          gl.framebufferTexture2D(gl.DRAW_FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, fbTex, 0);
          gl.bindTexture(gl.TEXTURE_2D, tex);
          gl.texStorage2D(gl.TEXTURE_2D, 1, gl.RGBA8, 2, 2);
          gl.samplerParameteri(samp, gl.TEXTURE_MIN_FILTER, gl.NEAREST);
          gl.samplerParameteri(samp, gl.TEXTURE_MAG_FILTER, gl.NEAREST);
          gl.samplerParameteri(samp, gl.TEXTURE_COMPARE_MODE, gl.COMPARE_REF_TO_TEXTURE);
          gl.samplerParameteri(samp, gl.TEXTURE_COMPARE_FUNC, gl.LESS);
          gl.bindSampler(0, samp);
          while (gl.getError() !== gl.NO_ERROR) {}
          gl.drawArrays(gl.POINTS, 0, 1);
          err = gl.getError();
          while (gl.getError() !== gl.NO_ERROR) {}
        } finally {
          gl.bindSampler(0, prevSamp);
          gl.bindTexture(gl.TEXTURE_2D, prevTex);
          gl.activeTexture(prevAct);
          gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, prevFb);
          gl.useProgram(prevProg);
          gl.deleteFramebuffer(fb); gl.deleteTexture(fbTex); gl.deleteSampler(samp);
          gl.deleteTexture(tex); gl.deleteProgram(prog); gl.deleteShader(vs); gl.deleteShader(fs);
        }
        return err === gl.NO_ERROR ? 1 : 0;
      })();
      const cacheExpect = {
        depthSource: [1, 0], zero: [1, 0], zeroInst: [1, 0], actual: [0, 0], repeatBad: [0, 0],
        shadowDepthCmp: [1, 0], warmShadow: [1, 0], shadowColorCmp: [0, 0], recoverShadow: [1, 0],
        mixedPass: [0, 0], recoverMixed: [1, 0], noCmp: [0, 0], restoredCmp: [1, 0],
        replaceProgram: [0, 0], nonCmp: [1, 0], normalColor: [1, 0], colorCmp: [colorCmpExpectOk, 0], recoverColor: [1, 0],
        ubo0: [0, 0], ubo1: [1, 0], ubo2: [1, 0], ubo3: [0, 0], ubo4: [1, 0],
        transient: [0, 0], retry: [1, 0], retryWarm: [1, 0],
      };
      const cacheFails = [];
      for (const [k, exp] of Object.entries(cacheExpect)) {
        const got = cacheRows[k];
        if (!got || got[0] !== exp[0] || got[1] !== exp[1]) cacheFails.push({ k, exp, got });
      }
      const loggedOnce = (failLogAfterFirst - failLogBefore) === 1 && (failLogAfterSecond - failLogAfterFirst) === 0;
      markExpectedLogsFrom(cacheLogStart);
      record('webgl2_sig_cache_transitions',
        cacheSetup.every((x) => x === 1) && injected === 1 && loggedOnce && cacheFails.length === 0,
        { cacheFails, injected, loggedOnce, firstLogDelta: failLogAfterFirst - failLogBefore, secondLogDelta: failLogAfterSecond - failLogAfterFirst }
      );

      // ---- Test 10g: Exact cold-hit vs warm-hit sync counts, feedback loop guard, and signature retention (65 and 4097 draws) ----
      const countGl = (fn) => {
        const c = { getError: 0, getParameter: 0, getIndexedParameter: 0, isEnabled: 0, checkFramebufferStatus: 0, finish: 0, readPixels: 0 };
        const oe = gl.getError, op = gl.getParameter, oi = gl.getIndexedParameter, oen = gl.isEnabled, ocf = gl.checkFramebufferStatus, ofn = gl.finish, orp = gl.readPixels;
        gl.getError = function () { c.getError++; return oe.apply(this, arguments); };
        gl.getParameter = function () { c.getParameter++; return op.apply(this, arguments); };
        gl.getIndexedParameter = function () { c.getIndexedParameter++; return oi.apply(this, arguments); };
        gl.isEnabled = function () { c.isEnabled++; return oen.apply(this, arguments); };
        gl.checkFramebufferStatus = function () { c.checkFramebufferStatus++; return ocf.apply(this, arguments); };
        gl.finish = function () { c.finish++; return ofn.apply(this, arguments); };
        gl.readPixels = function () { c.readPixels++; return orp.apply(this, arguments); };
        let res;
        try { res = fn(); } finally {
          gl.getError = oe; gl.getParameter = op; gl.getIndexedParameter = oi; gl.isEnabled = oen; gl.checkFramebufferStatus = ocf; gl.finish = ofn; gl.readPixels = orp;
        }
        return { res, c };
      };
      const isExactSync = (c, errN) =>
        c.getError === errN && c.getParameter === 0 && c.getIndexedParameter === 0 && c.isEnabled === 0 &&
        c.checkFramebufferStatus === 0 && c.finish === 0 && c.readPixels === 0;
      const p570Ok = await makePipe(H, 570, encPipeline({
        glslVs: vsTF, glslFs: fsT,
        streams: [{ stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }] }],
      })) === 1;
      const coldDraw = countGl(() => H.gpu3dPassRun(195, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [{ pipe: 570, vbs: [301], ib: 310, ibU32: false, count: 6 }] })));
      const warmDraw = countGl(() => H.gpu3dPassRun(195, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [{ pipe: 570, vbs: [301], ib: 310, ibU32: false, count: 6 }] })));
      const coldU32 = countGl(() => H.gpu3dPassRun(195, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [{ pipe: 570, vbs: [301], ib: 311, ibU32: true, count: 6 }] })));
      const warmU32 = countGl(() => H.gpu3dPassRun(195, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [{ pipe: 570, vbs: [301], ib: 311, ibU32: true, count: 6 }] })));
      // Feedback loop checks (self color and self depth).
      const fbLogStart = logs.length;
      const fbColorRej = H.gpu3dPassRun(195, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [{ pipe: 561, vbs: [6], count: 6, textures: [[0, 0, LAYER_TEX + 195, 561]] }] })) === 0;
      const fbDepthRej = H.gpu3dPassRun(560, W, Hpx, TGT_DEPTH, encPass({ clearColor: [0, 0, 0, 1], clearDepth: 1, draws: [{ pipe: 561, vbs: [6], count: 6, textures: [[0, 0, LAYER_DEPTH_TEX + 560, 561]] }] })) === 0;
      const fbErr = gl.getError();
      markExpectedLogsFrom(fbLogStart);
      // Verify successful signatures remain cached for the pipeline's lifetime across 64/65/64 and 4096/4097/4096 replays.
      const fs6 = '#version 300 es\\nprecision highp float;\\nuniform sampler2D t0,t1,t2,t3,t4,t5;\\nin vec2 v_uv;\\nout vec4 o;\\nvoid main(){o=(texture(t0,v_uv)+texture(t1,v_uv)+texture(t2,v_uv)+texture(t3,v_uv)+texture(t4,v_uv)+texture(t5,v_uv))/6.0;}';
      const capTexOk =
        H.gpu3dTextureCreate(570, 2, 2, 0, false, texRed) === 1 &&
        H.gpu3dTextureCreate(571, 2, 2, 1, false, texRed) === 1 &&
        H.gpu3dSamplerCreate(570, 0, 0, 0, 0, 0) === 1 &&
        await makePipe(H, 575, encPipeline({
          glslVs: glslVsTex, glslFs: fs6,
          textureBindings: [[0, 0, 't0'], [1, 0, 't1'], [2, 0, 't2'], [3, 0, 't3'], [4, 0, 't4'], [5, 0, 't5']],
          streams: [{ stride: 16, stepMode: 0, attrs: [{ loc: 0, fmt: 1, off: 0 }, { loc: 1, fmt: 1, off: 8 }] }],
        })) === 1;
      let capAllOk = true;
      for (let mask = 0; mask < 64; mask++) {
        const textures = [];
        for (let b = 0; b < 6; b++) textures.push([b, 0, 20971520 + ((mask & (1 << b)) ? 571 : 570), 570]);
        if (H.gpu3dPassRun(195, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [{ pipe: 575, vbs: [6], count: 6, textures }] })) !== 1) capAllOk = false;
      }
      const tex64 = [];
      for (let b = 0; b < 6; b++) tex64.push([b, 0, 20971520 + 570, 570]);
      const cap65Cold = countGl(() => H.gpu3dPassRun(195, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [{ pipe: 575, vbs: [6], ib: 310, ibU32: false, count: 6, textures: tex64 }] })));
      const cap65Warm = countGl(() => H.gpu3dPassRun(195, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [{ pipe: 575, vbs: [6], ib: 310, ibU32: false, count: 6, textures: tex64 }] })));
      // Replay the whole 64/65/64 working set in one pass so a low eviction cap cannot hide behind repeating entry 65 alone.
      const replayDraws = [];
      for (let mask = 0; mask < 64; mask++) {
        const textures = [];
        for (let b = 0; b < 6; b++) textures.push([b, 0, 20971520 + ((mask & (1 << b)) ? 571 : 570), 570]);
        replayDraws.push({ pipe: 575, vbs: [6], count: 6, textures });
      }
      replayDraws.push({ pipe: 575, vbs: [6], ib: 310, ibU32: false, count: 6, textures: tex64 });
      const replayRuns = [];
      let replayOk = true;
      for (const n of [64, 65, 64]) {
        const frame = encPass({ clearColor: [0, 0, 0, 1], draws: replayDraws.slice(0, n) });
        const submit = () => H.gpu3dPassRun(195, W, Hpx, 0, frame);
        submit(); submit();
        const timings = [];
        for (let i = 0; i < 7; i++) {
          const t0 = performance.now();
          const r = countGl(submit);
          const ms = +(performance.now() - t0).toFixed(2);
          const err = gl.getError();
          if (r.res !== 1 || !isExactSync(r.c, 0) || err !== 0) replayOk = false;
          timings.push([r.res, r.c.getError, ms, err]);
        }
        replayRuns.push({ n, maxErr: Math.max(...timings.map((t) => t[1])), medianMs: timings.map((t) => t[2]).sort((a, b) => a - b)[3], timings });
      }
      // Also replay 4097 distinct format combinations (same pipeline, 6 slots, 4 textures, 1 sampler)
      // on a 1x1 target so the full signature space stays cached with zero per-frame GL queries.
      const s4097SetupOk =
        H.gpu3dTextureCreate(572, 2, 2, 2, false, new Uint8Array(16)) === 1 &&
        H.gpu3dTextureCreate(573, 2, 2, 3, false, new Uint8Array(32)) === 1;
      const draws4097 = [];
      for (let mask = 0; mask < 4096; mask++) {
        const textures = [];
        for (let b = 0; b < 6; b++) textures.push([b, 0, 20971520 + 570 + ((mask >>> (2 * b)) & 3), 570]);
        draws4097.push({ pipe: 575, vbs: [6], count: 6, textures });
      }
      draws4097.push({ pipe: 575, vbs: [6], ib: 310, ibU32: false, count: 6, textures: tex64 });
      const frame4097 = encPass({ clearColor: [0, 0, 0, 1], viewport: [0, 0, 1, 1], draws: draws4097 });
      const frame4096 = encPass({ clearColor: [0, 0, 0, 1], viewport: [0, 0, 1, 1], draws: draws4097.slice(0, 4096) });
      const submit4097 = () => H.gpu3dPassRun(576, 1, 1, 0, frame4097);
      const submit4096 = () => H.gpu3dPassRun(576, 1, 1, 0, frame4096);
      const warm4097Ok = submit4097() === 1;
      const runs4097 = [];
      let replay4097Ok = warm4097Ok;
      for (const [n, submit, reps] of [[4097, submit4097, 2], [4096, submit4096, 1]]) {
        const timings = [];
        for (let i = 0; i < reps; i++) {
          const t0 = performance.now();
          const r = countGl(submit);
          const ms = +(performance.now() - t0).toFixed(2);
          const err = gl.getError();
          if (r.res !== 1 || !isExactSync(r.c, 0) || err !== 0) replay4097Ok = false;
          timings.push([r.res, r.c.getError, ms, err]);
        }
        runs4097.push({ n, maxErr: Math.max(...timings.map((t) => t[1])), timings });
      }
      record('webgl2_sig_cold_warm_and_cap_counts',
        p570Ok && coldDraw.res === 1 && warmDraw.res === 1 && coldU32.res === 1 && warmU32.res === 1 &&
        isExactSync(coldDraw.c, 2) && isExactSync(warmDraw.c, 0) &&
        isExactSync(coldU32.c, 2) && isExactSync(warmU32.c, 0) &&
        fbColorRej && fbDepthRej && fbErr === 0 &&
        capTexOk && capAllOk && cap65Cold.res === 1 && cap65Warm.res === 1 &&
        isExactSync(cap65Cold.c, 2) && isExactSync(cap65Warm.c, 0) &&
        replayOk && s4097SetupOk && replay4097Ok,
        {
          p570Ok, coldDraw, warmDraw, coldU32, warmU32,
          fbColorRej, fbDepthRej, fbErr,
          capTexOk, capAllOk, cap65Cold, cap65Warm,
          replayOk, replayRuns, s4097SetupOk, replay4097Ok, runs4097,
        }
      );
    }

    // WebGL2 standard GL [-1, 1] depth, top-left origin, winding, point/frag coords, 2D/readback/shader/mesh topDown contract
    if (!isWgpu) {
      const cv = w.document.getElementById('c');
      const gl = cv.getContext('webgl2');
      // 1) Invalid buffer usage rejected (Vertex buffer as Index).
      const badUsage = H.gpu3dPassRun(15, W, Hpx, TGT_DEPTH, encPass({
        clearColor: [0, 0, 0, 1], clearDepth: 1.0,
        draws: [{ pipe: 1, vbs: [1, 4], ib: 1, ibU32: false, count: 6, inst: 1, uniforms: [[0, 5]] }],
      }));
      record('reject_bad_buffer_usage', badUsage === 0, { badUsage });

      // 2) Wrapper rejects shaders missing #version 300 es; accepts inline comment on #version line, block comment on next line, and no trailing newline.
      const noVerRejected = await makePipe(H, 120, encPipeline({
        glslVs: 'layout(location=0) in vec3 a_pos;\\nvoid main() { gl_Position = vec4(a_pos, 1.0); }',
        glslFs: glslFsFlat,
      }));
      const commentVsOk = await makePipe(H, 121, encPipeline({
        glslVs: '#version 300 es /* hdr */\\n/* multi\\nline */ layout(location=0) in vec3 a_pos;\\nlayout(location=1) in vec4 a_col;\\nout vec4 v_col;\\nvoid main() { gl_Position = vec4(a_pos, 1.0); v_col = a_col; }',
        glslFs: glslFsFlat,
        streams: [{ stride: 28, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }, { loc: 1, fmt: 3, off: 12 }] }],
        hasDepth: true, depthTest: true, depthWrite: true, depthCompare: 2,
      }));

      // 3) Standard OpenGL [-1, 1] depth test (negative z in [-1, 0) unclipped and ordered correctly, z < -1 clipped).
      const negZBaseVerts = new Float32Array([
        // Left half: z = -0.5 red -> GL depth 0.25 (~64/255)
        -1,  1, -0.5, 1, 0, 0, 1,  -1, -1, -0.5, 1, 0, 0, 1,   0, -1, -0.5, 1, 0, 0, 1,
        -1,  1, -0.5, 1, 0, 0, 1,   0, -1, -0.5, 1, 0, 0, 1,   0,  1, -0.5, 1, 0, 0, 1,
        // Right half: z = +0.5 green -> GL depth 0.75 (~191/255)
         0,  1,  0.5, 0, 1, 0, 1,   0, -1,  0.5, 0, 1, 0, 1,   1, -1,  0.5, 0, 1, 0, 1,
         0,  1,  0.5, 0, 1, 0, 1,   1, -1,  0.5, 0, 1, 0, 1,   1,  1,  0.5, 0, 1, 0, 1,
        // Top-left patch: z = -0.9 yellow -> GL depth 0.05 (~13/255)
        -1,  1, -0.9, 1, 1, 0, 1,  -1,  0.5, -0.9, 1, 1, 0, 1,  -0.5,  0.5, -0.9, 1, 1, 0, 1,
        -1,  1, -0.9, 1, 1, 0, 1,  -0.5,  0.5, -0.9, 1, 1, 0, 1,  -0.5,  1, -0.9, 1, 1, 0, 1,
        // Bottom-left patch: z = -1.2 white -> MUST be clipped outside [-1, 1]
        -1, -0.5, -1.2, 1, 1, 1, 1,  -1, -1, -1.2, 1, 1, 1, 1,  -0.5, -1, -1.2, 1, 1, 1, 1,
        -1, -0.5, -1.2, 1, 1, 1, 1,  -0.5, -1, -1.2, 1, 1, 1, 1,  -0.5, -0.5, -1.2, 1, 1, 1, 1,
        // Full-screen mid plane drawn last: z = +0.2 cyan -> depth 0.60 (~153/255); occludes +0.5, NOT -0.5 / -0.9
        -1,  1,  0.2, 0, 1, 1, 1,  -1, -1,  0.2, 0, 1, 1, 1,   1, -1,  0.2, 0, 1, 1, 1,
        -1,  1,  0.2, 0, 1, 1, 1,   1, -1,  0.2, 0, 1, 1, 1,   1,  1,  0.2, 0, 1, 1, 1,
      ]);
      H.gpu3dBufferCreate(120, 0, new Uint8Array(negZBaseVerts.buffer));
      const negZOk = H.gpu3dPassRun(120, W, Hpx, TGT_DEPTH, encPass({
        clearColor: [0, 0, 0, 1], clearDepth: 1.0,
        draws: [{ pipe: 121, vbs: [120], count: 30, inst: 1 }],
      }));
      const negZDepthOk = H.gpu3dPassRun(121, W, Hpx, 0, encPass({
        clearColor: [0, 0, 0, 1],
        draws: [{ pipe: 4, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_DEPTH_TEX + 120, 1]] }],
      }));
      const negZRead = new Uint8Array(W * Hpx * 4);
      const negZReadN = H.layerReadRgba(120, negZRead);
      const negZDepthRead = new Uint8Array(W * Hpx * 4);
      const negZDepthReadN = H.layerReadRgba(121, negZDepthRead);
      record('webgl2_gl_depth_neg1_to_1',
        noVerRejected === 0 && commentVsOk === 1 && negZOk === 1 && negZDepthOk === 1 &&
        negZReadN === W * Hpx * 4 && negZDepthReadN === W * Hpx * 4 &&
        near(pxAt(negZRead, W, 16, 40), [255, 0, 0, 255]) &&
        near(pxAt(negZRead, W, 48, 32), [0, 255, 255, 255]) &&
        near(pxAt(negZRead, W, 8, 8), [255, 255, 0, 255]) &&
        near(pxAt(negZRead, W, 8, 56), [255, 0, 0, 255]) &&
        Math.abs(pxAt(negZDepthRead, W, 16, 40)[0] - 64) <= 6 &&
        Math.abs(pxAt(negZDepthRead, W, 8, 8)[0] - 13) <= 6 &&
        Math.abs(pxAt(negZDepthRead, W, 48, 32)[0] - 153) <= 6,
        {
          noVerRejected, commentVsOk, negZOk, negZDepthOk,
          left: pxAt(negZRead, W, 16, 40), right: pxAt(negZRead, W, 48, 32),
          tl: pxAt(negZRead, W, 8, 8), bl: pxAt(negZRead, W, 8, 56),
          dLeft: pxAt(negZDepthRead, W, 16, 40)[0], dTl: pxAt(negZDepthRead, W, 8, 8)[0], dRight: pxAt(negZDepthRead, W, 48, 32)[0],
        }
      );

      // 4) Top-left origin parity suite: color/depth UV, Gpu3dTexture, viewport, scissor, gl_FragCoord.y, gl_PointCoord.y,
      //    CCW/CW winding, 2D present(), layerReadRgba (RGBA8 + RGBA16F), shaderRun/meshDrawBatch sampling, and topDown reset.
      const tbRBVerts = new Float32Array([
        // Top half: red, z = -0.5 -> GL depth 0.25 (~64)
        -1,  1, -0.5, 1, 0, 0, 1,  -1,  0, -0.5, 1, 0, 0, 1,   1,  0, -0.5, 1, 0, 0, 1,
        -1,  1, -0.5, 1, 0, 0, 1,   1,  0, -0.5, 1, 0, 0, 1,   1,  1, -0.5, 1, 0, 0, 1,
        // Bottom half: blue, z = +0.5 -> GL depth 0.75 (~191)
        -1,  0,  0.5, 0, 0, 1, 1,  -1, -1,  0.5, 0, 0, 1, 1,   1, -1,  0.5, 0, 0, 1, 1,
        -1,  0,  0.5, 0, 0, 1, 1,   1, -1,  0.5, 0, 0, 1, 1,   1,  0,  0.5, 0, 0, 1, 1,
      ]);
      const fsqSolidRed = new Float32Array([
        -1, 1, 0, 1, 0, 0, 1,  -1, -1, 0, 1, 0, 0, 1,   1, -1, 0, 1, 0, 0, 1,
        -1, 1, 0, 1, 0, 0, 1,   1, -1, 0, 1, 0, 0, 1,   1,  1, 0, 1, 0, 0, 1,
      ]);
      const fsqSolidGreen = new Float32Array([
        -1, 1, 0, 0, 1, 0, 1,  -1, -1, 0, 0, 1, 0, 1,   1, -1, 0, 0, 1, 0, 1,
        -1, 1, 0, 0, 1, 0, 1,   1, -1, 0, 0, 1, 0, 1,   1,  1, 0, 0, 1, 0, 1,
      ]);
      // Winding test: triangle 0 is CCW (TL->BL->BR, red), triangle 1 is CW (TL->TR->BR, green) in clip-space y-up.
      const windVerts = new Float32Array([
        -0.8,  0.8, 0, 1, 0, 0, 1,  -0.8, -0.8, 0, 1, 0, 0, 1,   0.8, -0.8, 0, 1, 0, 0, 1,
        -0.8,  0.8, 0, 0, 1, 0, 1,   0.8,  0.8, 0, 0, 1, 0, 1,   0.8, -0.8, 0, 0, 1, 0, 1,
      ]);
      const ptVert = new Float32Array([0, 0, 0]);
      H.gpu3dBufferCreate(122, 0, new Uint8Array(tbRBVerts.buffer));
      H.gpu3dBufferCreate(123, 0, new Uint8Array(fsqSolidRed.buffer));
      H.gpu3dBufferCreate(124, 0, new Uint8Array(fsqSolidGreen.buffer));
      H.gpu3dBufferCreate(125, 0, new Uint8Array(windVerts.buffer));
      H.gpu3dBufferCreate(126, 0, new Uint8Array(ptVert.buffer));
      const pFragCoord = encPipeline({
        glslVs: glslVsFlat,
        glslFs: '#version 300 es\\nprecision highp float;\\nout vec4 o;\\nvoid main() { o = vec4(0.0, gl_FragCoord.y / 64.0, 0.0, 1.0); }',
        streams: [{ stride: 28, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }, { loc: 1, fmt: 3, off: 12 }] }],
      });
      const ptSize = Math.min(32, (gl.getParameter(gl.ALIASED_POINT_SIZE_RANGE) || [1, 32])[1]);
      const pPoint = encPipeline({
        glslVs: '#version 300 es\\nlayout(location=0) in vec3 a_pos;\\nvoid main() { gl_Position = vec4(a_pos, 1.0); gl_PointSize = ' + ptSize.toFixed(1) + '; }',
        glslFs: '#version 300 es\\nprecision highp float;\\nout vec4 o;\\nvoid main() { o = gl_PointCoord.y < 0.5 ? vec4(1.0, 0.0, 0.0, 1.0) : vec4(0.0, 0.0, 1.0, 1.0); }',
        streams: [{ stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }] }],
        topology: 2,
      });
      const pCullCcw = encPipeline({
        glslVs: glslVsFlat, glslFs: glslFsFlat,
        streams: [{ stride: 28, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }, { loc: 1, fmt: 3, off: 12 }] }],
        cullMode: 2, frontFace: 0,
      });
      const pCullCw = encPipeline({
        glslVs: glslVsFlat, glslFs: glslFsFlat,
        streams: [{ stride: 28, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }, { loc: 1, fmt: 3, off: 12 }] }],
        cullMode: 2, frontFace: 1,
      });
      const pNoDepthFlat = encPipeline({
        glslVs: glslVsFlat, glslFs: glslFsFlat,
        streams: [{ stride: 28, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }, { loc: 1, fmt: 3, off: 12 }] }],
      });
      const pF16TopDown = encPipeline({
        glslVs: glslVsFlat, glslFs: glslFsFlat,
        streams: [{ stride: 28, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }, { loc: 1, fmt: 3, off: 12 }] }],
        colorFormat: 3,
      });
      const tlPipesOk = await makePipes(H, 
        new Int32Array([122, 123, 124, 125, 126]),
        encBatch([pFragCoord, pPoint, pCullCcw, pCullCw, pNoDepthFlat])
      );
      const tlF16PipeOk = hasF16 ? await makePipe(H, 127, pF16TopDown) : 1;

      const tlBaseOk = H.gpu3dPassRun(122, W, Hpx, TGT_DEPTH, encPass({
        clearColor: [0, 0, 0, 1], clearDepth: 1.0,
        draws: [{ pipe: 2, vbs: [122], count: 12, inst: 1 }],
      }));
      const tlColorSampleOk = H.gpu3dPassRun(123, W, Hpx, 0, encPass({
        clearColor: [0, 0, 0, 1],
        draws: [{ pipe: 3, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_TEX + 122, 1]] }],
      }));
      const tlDepthSampleOk = H.gpu3dPassRun(124, W, Hpx, 0, encPass({
        clearColor: [0, 0, 0, 1],
        draws: [{ pipe: 4, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_DEPTH_TEX + 122, 1]] }],
      }));
      const tlTexOk = H.gpu3dTextureCreate(122, 2, 2, 0, false, new Uint8Array([
        255, 0, 0, 255,  255, 0, 0, 255,
        0, 0, 255, 255,  0, 0, 255, 255,
      ]));
      const tlTexSampleOk = H.gpu3dPassRun(125, W, Hpx, 0, encPass({
        clearColor: [0, 0, 0, 1],
        draws: [{ pipe: 3, vbs: [6], count: 6, inst: 1, textures: [[0, 0, 20971520 + 122, 1]] }],
      }));
      const tlVpOk = H.gpu3dPassRun(126, W, Hpx, 0, encPass({
        clearColor: [0, 0, 0, 1], viewport: [0, 0, W / 2, Hpx / 2],
        draws: [{ pipe: 126, vbs: [123], count: 6, inst: 1 }],
      }));
      const tlScOk = H.gpu3dPassRun(127, W, Hpx, 0, encPass({
        clearColor: [0, 0, 0, 1], viewport: [0, 0, W, Hpx],
        draws: [{ pipe: 126, vbs: [124], count: 6, inst: 1, scissor: [W / 2, 0, W / 2, Hpx / 2] }],
      }));
      const tlFcOk = H.gpu3dPassRun(128, W, Hpx, 0, encPass({
        clearColor: [0, 0, 0, 1],
        draws: [{ pipe: 122, vbs: [123], count: 6, inst: 1 }],
      }));
      const tlPtOk = H.gpu3dPassRun(129, W, Hpx, 0, encPass({
        clearColor: [0, 0, 0, 1],
        draws: [{ pipe: 123, vbs: [126], count: 1, inst: 1 }],
      }));
      const tlCcwOk = H.gpu3dPassRun(130, W, Hpx, 0, encPass({
        clearColor: [0, 0, 0, 1],
        draws: [{ pipe: 124, vbs: [125], count: 6, inst: 1 }],
      }));
      const tlCwOk = H.gpu3dPassRun(131, W, Hpx, 0, encPass({
        clearColor: [0, 0, 0, 1],
        draws: [{ pipe: 125, vbs: [125], count: 6, inst: 1 }],
      }));
      const tlF16Ok = hasF16 ? H.gpu3dPassRun(132, W, Hpx, TGT_F16, encPass({
        clearColor: [0, 0, 0, 1],
        draws: [{ pipe: 127, vbs: [122], count: 12, inst: 1 }],
      })) : 1;
      const tlF16Read = new Uint8Array(W * Hpx * 4);
      const tlF16ReadOk = !hasF16 || (
        H.layerReadRgba(132, tlF16Read) === W * Hpx * 4 &&
        near(pxAt(tlF16Read, W, 32, 12), [255, 0, 0, 255]) &&
        near(pxAt(tlF16Read, W, 32, 52), [0, 0, 255, 255])
      );
      const tlBaseRead = new Uint8Array(W * Hpx * 4);
      const tlBaseReadN = H.layerReadRgba(122, tlBaseRead);

      // Sample topDown=true layer 122 from shaderRun & meshDrawBatch (both t0 color & t1 mask).
      const shSampleCreated = H.shaderCreate(120, 'vec4 invar_frag(vec2 uv) { return invar_tex0(uv); }', '');
      const shSampleOk = H.shaderRun(120, 133, W, Hpx, new Float64Array(0), 0, new Int32Array([LAYER_TEX + 122]), 1, 0);
      H.shaderDestroy(120);
      const meshVerts = new Float32Array([0, 0, 0, 0,  0, Hpx, 0, 1,  W, Hpx, 1, 1,  W, 0, 1, 0]);
      const meshIdx = new Int32Array([0, 1, 2, 0, 2, 3]);
      const mkMeshCmd = (t0, t1, sel1r, tr, tg, tb) => {
        const c = new Float32Array(24);
        c[0] = 0; c[1] = 6; c[2] = 0; c[3] = t0; c[4] = t1; c[5] = 0; c[6] = 0; c[7] = 1;
        c[8] = W / 2; c[9] = Hpx / 2; c[10] = 2 / W; c[11] = 2 / Hpx;
        c[12] = sel1r; c[20] = tr; c[21] = tg; c[22] = tb;
        return c;
      };
      const meshSampleOk = H.meshDrawBatch(134, W, Hpx, 1, meshVerts, 4, meshIdx, 6, mkMeshCmd(LAYER_TEX + 122, 0, 0, 1, 1, 1), 1);
      const meshMaskOk = H.meshDrawBatch(135, W, Hpx, 1, meshVerts, 4, meshIdx, 6, mkMeshCmd(0, LAYER_TEX + 122, 1, 0, 1, 0), 1);

      const tlBatch1 = await presentBatch([122, 123, 124, 125, 126, 127, 128, 129, 130, 131, 133, 134, 135]);
      H.gpu3dTextureDestroy(122);

      // Non-3D overwrite resets L.topDown = false on layer 122 across layerUploadRgba, shaderRun, layerRender, meshDrawBatch.
      const upBytes = new Uint8Array(W * Hpx * 4);
      for (let y = 0; y < Hpx; y++) {
        const c = y < Hpx / 2 ? [0, 255, 0, 255] : [255, 255, 0, 255];
        for (let x = 0; x < W; x++) {
          const i = (y * W + x) * 4;
          upBytes[i] = c[0]; upBytes[i + 1] = c[1]; upBytes[i + 2] = c[2]; upBytes[i + 3] = c[3];
        }
      }
      const ovUpOk = H.layerUploadRgba(122, W, Hpx, upBytes);
      const ovUpRead = new Uint8Array(W * Hpx * 4);
      const ovUpReadN = H.layerReadRgba(122, ovUpRead);
      const ovUpPres = await presentLayer(122);

      H.gpu3dPassRun(122, W, Hpx, TGT_DEPTH, encPass({ clearColor: [0, 0, 0, 1], clearDepth: 1.0, draws: [{ pipe: 2, vbs: [122], count: 12, inst: 1 }] }));
      H.shaderCreate(121, 'vec4 invar_frag(vec2 uv) { return uv.y < 0.5 ? vec4(0.0, 1.0, 1.0, 1.0) : vec4(1.0, 0.0, 1.0, 1.0); }', '');
      const ovShOk = H.shaderRun(121, 122, W, Hpx, new Float64Array(0), 0, new Int32Array(0), 0, 0);
      H.shaderDestroy(121);
      const ovShRead = new Uint8Array(W * Hpx * 4);
      const ovShReadN = H.layerReadRgba(122, ovShRead);
      const ovShPres = await presentLayer(122);

      const lrTopYellow = new Float64Array(INST);
      lrTopYellow[0] = 0; lrTopYellow[1] = 0; lrTopYellow[2] = W; lrTopYellow[3] = Hpx / 2;
      lrTopYellow[8] = 1; lrTopYellow[9] = 1; lrTopYellow[10] = 0; lrTopYellow[11] = 1;
      lrTopYellow[16] = 0; lrTopYellow[17] = 0; lrTopYellow[18] = 1e9; lrTopYellow[19] = 1e9;
      H.gpu3dPassRun(122, W, Hpx, TGT_DEPTH, encPass({ clearColor: [0, 0, 0, 1], clearDepth: 1.0, draws: [{ pipe: 2, vbs: [122], count: 12, inst: 1 }] }));
      const ovLrOk = H.layerRender(122, W, Hpx, 1.0, lrTopYellow, 1);
      const ovLrRead = new Uint8Array(W * Hpx * 4);
      const ovLrReadN = H.layerReadRgba(122, ovLrRead);
      const ovLrPres = await presentLayer(122);

      H.gpu3dPassRun(122, W, Hpx, TGT_DEPTH, encPass({ clearColor: [0, 0, 0, 1], clearDepth: 1.0, draws: [{ pipe: 2, vbs: [122], count: 12, inst: 1 }] }));
      const meshTopVerts = new Float32Array([0, 0, 0, 0,  0, Hpx / 2, 0, 1,  W, Hpx / 2, 1, 1,  W, 0, 1, 0]);
      const ovMeshOk = H.meshDrawBatch(122, W, Hpx, 1, meshTopVerts, 4, meshIdx, 6, mkMeshCmd(0, 0, 0, 0, 1, 0), 1);
      const ovMeshRead = new Uint8Array(W * Hpx * 4);
      const ovMeshReadN = H.layerReadRgba(122, ovMeshRead);
      const ovMeshPres = await presentLayer(122);

      const bBase = tlBatch1.get(122), bCol = tlBatch1.get(123), bDep = tlBatch1.get(124), bTex = tlBatch1.get(125);
      const bVp = tlBatch1.get(126), bSc = tlBatch1.get(127), bFc = tlBatch1.get(128), bPt = tlBatch1.get(129);
      const bCcw = tlBatch1.get(130), bCw = tlBatch1.get(131), bSh = tlBatch1.get(133), bMesh = tlBatch1.get(134), bMask = tlBatch1.get(135);
      const ptOff = Math.max(2, Math.floor(ptSize * 0.25));
      const topLeftOk =
        tlPipesOk === 1 && tlF16PipeOk === 1 && tlBaseOk === 1 && tlColorSampleOk === 1 && tlDepthSampleOk === 1 &&
        tlTexOk === 1 && tlTexSampleOk === 1 && tlVpOk === 1 && tlScOk === 1 && tlFcOk === 1 && tlPtOk === 1 &&
        tlCcwOk === 1 && tlCwOk === 1 && tlF16Ok === 1 && tlF16ReadOk && tlBaseReadN === W * Hpx * 4 &&
        shSampleCreated === 1 && shSampleOk === 1 && meshSampleOk === 1 && meshMaskOk === 1 &&
        near(pxAt(bBase, W, 32, 12), [255, 0, 0, 255]) && near(pxAt(bBase, W, 32, 52), [0, 0, 255, 255]) &&
        near(pxAt(tlBaseRead, W, 32, 12), [255, 0, 0, 255]) && near(pxAt(tlBaseRead, W, 32, 52), [0, 0, 255, 255]) &&
        near(pxAt(bCol, W, 32, 12), [255, 0, 0, 255]) && near(pxAt(bCol, W, 32, 52), [0, 0, 255, 255]) &&
        Math.abs(pxAt(bDep, W, 32, 12)[0] - 64) <= 6 && Math.abs(pxAt(bDep, W, 32, 52)[0] - 191) <= 6 &&
        near(pxAt(bTex, W, 32, 12), [255, 0, 0, 255]) && near(pxAt(bTex, W, 32, 52), [0, 0, 255, 255]) &&
        near(pxAt(bVp, W, 16, 16), [255, 0, 0, 255]) && near(pxAt(bVp, W, 48, 16), [0, 0, 0, 255]) &&
        near(pxAt(bVp, W, 16, 48), [0, 0, 0, 255]) && near(pxAt(bVp, W, 48, 48), [0, 0, 0, 255]) &&
        near(pxAt(bSc, W, 48, 16), [0, 255, 0, 255]) && near(pxAt(bSc, W, 16, 16), [0, 0, 0, 255]) &&
        near(pxAt(bSc, W, 16, 48), [0, 0, 0, 255]) && near(pxAt(bSc, W, 48, 48), [0, 0, 0, 255]) &&
        pxAt(bFc, W, 32, 4)[1] < 40 && pxAt(bFc, W, 32, 59)[1] > 210 &&
        near(pxAt(bPt, W, 32, 32 - ptOff), [255, 0, 0, 255]) && near(pxAt(bPt, W, 32, 32 + ptOff), [0, 0, 255, 255]) &&
        near(pxAt(bCcw, W, 16, 48), [255, 0, 0, 255]) && near(pxAt(bCcw, W, 48, 16), [0, 0, 0, 255]) &&
        near(pxAt(bCw, W, 48, 16), [0, 255, 0, 255]) && near(pxAt(bCw, W, 16, 48), [0, 0, 0, 255]) &&
        near(pxAt(bSh, W, 32, 12), [255, 0, 0, 255]) && near(pxAt(bSh, W, 32, 52), [0, 0, 255, 255]) &&
        near(pxAt(bMesh, W, 32, 12), [255, 0, 0, 255]) && near(pxAt(bMesh, W, 32, 52), [0, 0, 255, 255]) &&
        near(pxAt(bMask, W, 32, 12), [0, 255, 0, 255]) && near(pxAt(bMask, W, 32, 52), [0, 0, 0, 255]) &&
        ovUpOk === 1 && ovUpReadN === W * Hpx * 4 &&
        near(pxAt(ovUpRead, W, 32, 12), [0, 255, 0, 255]) && near(pxAt(ovUpRead, W, 32, 52), [255, 255, 0, 255]) &&
        near(pxAt(ovUpPres, W, 32, 12), [0, 255, 0, 255]) && near(pxAt(ovUpPres, W, 32, 52), [255, 255, 0, 255]) &&
        ovShOk === 1 && ovShReadN === W * Hpx * 4 &&
        near(pxAt(ovShRead, W, 32, 12), [0, 255, 255, 255]) && near(pxAt(ovShRead, W, 32, 52), [255, 0, 255, 255]) &&
        near(pxAt(ovShPres, W, 32, 12), [0, 255, 255, 255]) && near(pxAt(ovShPres, W, 32, 52), [255, 0, 255, 255]) &&
        ovLrOk === 1 && ovLrReadN === W * Hpx * 4 &&
        near(pxAt(ovLrRead, W, 32, 12), [255, 255, 0, 255]) && pxAt(ovLrRead, W, 32, 52)[3] === 0 &&
        near(pxAt(ovLrPres, W, 32, 12), [255, 255, 0, 255]) && near(pxAt(ovLrPres, W, 32, 52), [0, 0, 0, 255]) &&
        ovMeshOk === 1 && ovMeshReadN === W * Hpx * 4 &&
        near(pxAt(ovMeshRead, W, 32, 12), [0, 255, 0, 255]) && pxAt(ovMeshRead, W, 32, 52)[3] === 0 &&
        near(pxAt(ovMeshPres, W, 32, 12), [0, 255, 0, 255]) && near(pxAt(ovMeshPres, W, 32, 52), [0, 0, 0, 255]);
      record('webgl2_top_left_color_and_depth_uv', topLeftOk, {
        tlPipesOk, tlF16PipeOk, tlBaseOk, tlColorSampleOk, tlDepthSampleOk, tlTexOk, tlTexSampleOk,
        tlVpOk, tlScOk, tlFcOk, tlPtOk, tlCcwOk, tlCwOk, tlF16Ok, tlF16ReadOk,
        shSampleCreated, shSampleOk, meshSampleOk, meshMaskOk,
        baseTop: pxAt(bBase, W, 32, 12), baseBot: pxAt(bBase, W, 32, 52),
        readTop: pxAt(tlBaseRead, W, 32, 12), readBot: pxAt(tlBaseRead, W, 32, 52),
        colTop: pxAt(bCol, W, 32, 12), colBot: pxAt(bCol, W, 32, 52),
        depTop: pxAt(bDep, W, 32, 12)[0], depBot: pxAt(bDep, W, 32, 52)[0],
        texTop: pxAt(bTex, W, 32, 12), texBot: pxAt(bTex, W, 32, 52),
        vpTl: pxAt(bVp, W, 16, 16), vpTr: pxAt(bVp, W, 48, 16), vpBl: pxAt(bVp, W, 16, 48), vpBr: pxAt(bVp, W, 48, 48),
        scTr: pxAt(bSc, W, 48, 16), scTl: pxAt(bSc, W, 16, 16), scBl: pxAt(bSc, W, 16, 48), scBr: pxAt(bSc, W, 48, 48),
        fcTopG: pxAt(bFc, W, 32, 4)[1], fcBotG: pxAt(bFc, W, 32, 59)[1],
        ptSize, ptTop: pxAt(bPt, W, 32, 32 - ptOff), ptBot: pxAt(bPt, W, 32, 32 + ptOff),
        ccwBl: pxAt(bCcw, W, 16, 48), ccwTr: pxAt(bCcw, W, 48, 16),
        cwTr: pxAt(bCw, W, 48, 16), cwBl: pxAt(bCw, W, 16, 48),
        shTop: pxAt(bSh, W, 32, 12), shBot: pxAt(bSh, W, 32, 52),
        meshTop: pxAt(bMesh, W, 32, 12), meshBot: pxAt(bMesh, W, 32, 52),
        maskTop: pxAt(bMask, W, 32, 12), maskBot: pxAt(bMask, W, 32, 52),
        ovUpOk, ovUpReadTop: pxAt(ovUpRead, W, 32, 12), ovUpPresTop: pxAt(ovUpPres, W, 32, 12),
        ovShOk, ovShReadTop: pxAt(ovShRead, W, 32, 12), ovShPresTop: pxAt(ovShPres, W, 32, 12),
        ovLrOk, ovLrReadTop: pxAt(ovLrRead, W, 32, 12), ovLrReadBot: pxAt(ovLrRead, W, 32, 52), ovLrPresBot: pxAt(ovLrPres, W, 32, 52),
        ovMeshOk, ovMeshReadTop: pxAt(ovMeshRead, W, 32, 12), ovMeshReadBot: pxAt(ovMeshRead, W, 32, 52), ovMeshPresBot: pxAt(ovMeshPres, W, 32, 52),
      });

      // 5) P1 regressions: non-3D bottom-up layer sampled by 3D pass, and 1x hasCc=false 3D scissor preserve over bottom-up layer.
      const rbBytes = new Uint8Array(W * Hpx * 4);
      for (let y = 0; y < Hpx; y++) {
        const c = y < Hpx / 2 ? [255, 0, 0, 255] : [0, 0, 255, 255];
        for (let x = 0; x < W; x++) {
          const i = (y * W + x) * 4;
          rbBytes[i] = c[0]; rbBytes[i + 1] = c[1]; rbBytes[i + 2] = c[2]; rbBytes[i + 3] = c[3];
        }
      }
      // 5a) shaderRun bottom-up source -> 3D sample v=0.2 (red) / v=0.8 (blue), source stays upright in 2D & readback.
      const shSrcCreated = H.shaderCreate(122, 'vec4 invar_frag(vec2 uv) { return uv.y < 0.5 ? vec4(1.0, 0.0, 0.0, 1.0) : vec4(0.0, 0.0, 1.0, 1.0); }', '');
      const shSrcOk = H.shaderRun(122, 136, W, Hpx, new Float64Array(0), 0, new Int32Array(0), 0, 0);
      const sampleShOk = H.gpu3dPassRun(137, W, Hpx, 0, encPass({
        clearColor: [0, 0, 0, 1],
        draws: [{ pipe: 3, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_TEX + 136, 1]] }],
      }));
      const src136Read = new Uint8Array(W * Hpx * 4);
      const src136ReadN = H.layerReadRgba(136, src136Read);
      const out137Read = new Uint8Array(W * Hpx * 4);
      const out137ReadN = H.layerReadRgba(137, out137Read);
      // 5b) layerUploadRgba bottom-up source -> 3D sample (also under masked colorMask + scissor to prove blit ignores caller mask/scissor).
      const upSrcOk = H.layerUploadRgba(138, W, Hpx, rbBytes);
      const prevCm = gl.getParameter(gl.COLOR_WRITEMASK);
      const prevScEn = gl.isEnabled(gl.SCISSOR_TEST);
      const prevScBox = gl.getParameter(gl.SCISSOR_BOX);
      gl.colorMask(true, false, true, false);
      gl.enable(gl.SCISSOR_TEST);
      gl.scissor(0, 0, 4, 4);
      const sampleUpOk = H.gpu3dPassRun(139, W, Hpx, 0, encPass({
        clearColor: [0, 0, 0, 1],
        draws: [{ pipe: 3, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_TEX + 138, 1]] }],
      }));
      const postCm = gl.getParameter(gl.COLOR_WRITEMASK);
      const postScEn = gl.isEnabled(gl.SCISSOR_TEST);
      const postScBox = gl.getParameter(gl.SCISSOR_BOX);
      const dirtyStateRestored =
        postCm[0] === true && postCm[1] === true && postCm[2] === true && postCm[3] === true &&
        postScEn === false;
      gl.colorMask(prevCm[0], prevCm[1], prevCm[2], prevCm[3]);
      if (prevScEn) gl.enable(gl.SCISSOR_TEST);
      else gl.disable(gl.SCISSOR_TEST);
      gl.scissor(prevScBox[0], prevScBox[1], prevScBox[2], prevScBox[3]);
      const src138Read = new Uint8Array(W * Hpx * 4);
      const src138ReadN = H.layerReadRgba(138, src138Read);
      const out139Read = new Uint8Array(W * Hpx * 4);
      const out139ReadN = H.layerReadRgba(139, out139Read);

      const buSampleBatch = await presentBatch([136, 137, 138, 139]);
      const p136 = buSampleBatch.get(136), p137 = buSampleBatch.get(137);
      const p138 = buSampleBatch.get(138), p139 = buSampleBatch.get(139);
      // v=0.2 -> y=13, v=0.8 -> y=51
      record('webgl2_non3d_bottom_up_sampled_by_3d',
        shSrcCreated === 1 && shSrcOk === 1 && sampleShOk === 1 && upSrcOk === 1 && sampleUpOk === 1 &&
        dirtyStateRestored &&
        src136ReadN === W * Hpx * 4 && out137ReadN === W * Hpx * 4 &&
        src138ReadN === W * Hpx * 4 && out139ReadN === W * Hpx * 4 &&
        near(pxAt(out137Read, W, 32, 13), [255, 0, 0, 255]) && near(pxAt(out137Read, W, 32, 51), [0, 0, 255, 255]) &&
        near(pxAt(p137, W, 32, 13), [255, 0, 0, 255]) && near(pxAt(p137, W, 32, 51), [0, 0, 255, 255]) &&
        near(pxAt(src136Read, W, 32, 12), [255, 0, 0, 255]) && near(pxAt(src136Read, W, 32, 52), [0, 0, 255, 255]) &&
        near(pxAt(p136, W, 32, 12), [255, 0, 0, 255]) && near(pxAt(p136, W, 32, 52), [0, 0, 255, 255]) &&
        near(pxAt(out139Read, W, 32, 13), [255, 0, 0, 255]) && near(pxAt(out139Read, W, 32, 51), [0, 0, 255, 255]) &&
        near(pxAt(p139, W, 32, 13), [255, 0, 0, 255]) && near(pxAt(p139, W, 32, 51), [0, 0, 255, 255]) &&
        near(pxAt(src138Read, W, 32, 12), [255, 0, 0, 255]) && near(pxAt(src138Read, W, 32, 52), [0, 0, 255, 255]) &&
        near(pxAt(p138, W, 32, 12), [255, 0, 0, 255]) && near(pxAt(p138, W, 32, 52), [0, 0, 255, 255]),
        {
          shSrcOk, sampleShOk, upSrcOk, sampleUpOk, dirtyStateRestored,
          postCm: Array.from(postCm), postScEn, postScBox: Array.from(postScBox),
          s136ReadTop: pxAt(src136Read, W, 32, 12), s136PresTop: pxAt(p136, W, 32, 12),
          o137ReadTop: pxAt(out137Read, W, 32, 13), o137ReadBot: pxAt(out137Read, W, 32, 51),
          o137PresTop: pxAt(p137, W, 32, 13), o137PresBot: pxAt(p137, W, 32, 51),
          s138ReadTop: pxAt(src138Read, W, 32, 12), s138PresTop: pxAt(p138, W, 32, 12),
          o139ReadTop: pxAt(out139Read, W, 32, 13), o139ReadBot: pxAt(out139Read, W, 32, 51),
          o139PresTop: pxAt(p139, W, 32, 13), o139PresBot: pxAt(p139, W, 32, 51),
        }
      );

      // 5c) layerUploadRgba bottom-up target -> 1x hasCc=false 3D pass with left-half scissor green & zero-draw preserve pass.
      const presUpOk = H.layerUploadRgba(140, W, Hpx, rbBytes);
      const presPassOk = H.gpu3dPassRun(140, W, Hpx, 0, encPass({
        clearColor: null,
        viewport: [0, 0, W, Hpx],
        draws: [{ pipe: 126, vbs: [124], count: 6, inst: 1, scissor: [0, 0, W / 2, Hpx] }],
      }));
      const pres140Read = new Uint8Array(W * Hpx * 4);
      const pres140ReadN = H.layerReadRgba(140, pres140Read);

      const noopUpOk = H.layerUploadRgba(141, W, Hpx, rbBytes);
      const noopPassOk = H.gpu3dPassRun(141, W, Hpx, 0, encPass({ clearColor: null, draws: [] }));
      const noop141Read = new Uint8Array(W * Hpx * 4);
      const noop141ReadN = H.layerReadRgba(141, noop141Read);

      const presBatch = await presentBatch([140, 141]);
      const p140 = presBatch.get(140), p141 = presBatch.get(141);
      record('webgl2_non3d_bottom_up_3d_preserve_scissor',
        presUpOk === 1 && presPassOk === 1 && pres140ReadN === W * Hpx * 4 &&
        noopUpOk === 1 && noopPassOk === 1 && noop141ReadN === W * Hpx * 4 &&
        near(pxAt(pres140Read, W, 16, 16), [0, 255, 0, 255]) && near(pxAt(pres140Read, W, 16, 48), [0, 255, 0, 255]) &&
        near(pxAt(pres140Read, W, 48, 12), [255, 0, 0, 255]) && near(pxAt(pres140Read, W, 48, 52), [0, 0, 255, 255]) &&
        near(pxAt(p140, W, 16, 16), [0, 255, 0, 255]) && near(pxAt(p140, W, 16, 48), [0, 255, 0, 255]) &&
        near(pxAt(p140, W, 48, 12), [255, 0, 0, 255]) && near(pxAt(p140, W, 48, 52), [0, 0, 255, 255]) &&
        near(pxAt(noop141Read, W, 32, 12), [255, 0, 0, 255]) && near(pxAt(noop141Read, W, 32, 52), [0, 0, 255, 255]) &&
        near(pxAt(p141, W, 32, 12), [255, 0, 0, 255]) && near(pxAt(p141, W, 32, 52), [0, 0, 255, 255]),
        {
          presUpOk, presPassOk, noopUpOk, noopPassOk,
          r140L: pxAt(pres140Read, W, 16, 16), r140RT: pxAt(pres140Read, W, 48, 12), r140RB: pxAt(pres140Read, W, 48, 52),
          p140L: pxAt(p140, W, 16, 16), p140RT: pxAt(p140, W, 48, 12), p140RB: pxAt(p140, W, 48, 52),
          r141T: pxAt(noop141Read, W, 32, 12), r141B: pxAt(noop141Read, W, 32, 52),
          p141T: pxAt(p141, W, 32, 12), p141B: pxAt(p141, W, 32, 52),
        }
      );

      // 5d) Fresh shaderRun(mipmaps=true) targets (never sampled as 3D input first) -> 1x TGT_MIPMAPS hasCc=false preserve.
      const mipShOk = H.shaderRun(122, 142, W, Hpx, new Float64Array(0), 0, new Int32Array(0), 0, 2);
      const mipPassOk = H.gpu3dPassRun(142, W, Hpx, TGT_MIPMAPS, encPass({
        clearColor: null,
        viewport: [0, 0, W, Hpx],
        draws: [{ pipe: 126, vbs: [124], count: 6, inst: 1, scissor: [0, 0, W / 2, Hpx] }],
      }));
      const mip142Read = new Uint8Array(W * Hpx * 4);
      const mip142ReadN = H.layerReadRgba(142, mip142Read);

      const mipNoopShOk = H.shaderRun(122, 143, W, Hpx, new Float64Array(0), 0, new Int32Array(0), 0, 2);
      H.shaderDestroy(122);
      const mipNoopPassOk = H.gpu3dPassRun(143, W, Hpx, TGT_MIPMAPS, encPass({ clearColor: null, draws: [] }));
      const mip143Read = new Uint8Array(W * Hpx * 4);
      const mip143ReadN = H.layerReadRgba(143, mip143Read);

      const mipBatch = await presentBatch([142, 143]);
      const p142 = mipBatch.get(142), p143 = mipBatch.get(143);
      record('webgl2_shader_mipmap_preserve_scissor',
        mipShOk === 1 && mipPassOk === 1 && mip142ReadN === W * Hpx * 4 &&
        mipNoopShOk === 1 && mipNoopPassOk === 1 && mip143ReadN === W * Hpx * 4 &&
        near(pxAt(mip142Read, W, 16, 16), [0, 255, 0, 255]) && near(pxAt(mip142Read, W, 16, 48), [0, 255, 0, 255]) &&
        near(pxAt(mip142Read, W, 48, 12), [255, 0, 0, 255]) && near(pxAt(mip142Read, W, 48, 52), [0, 0, 255, 255]) &&
        near(pxAt(p142, W, 16, 16), [0, 255, 0, 255]) && near(pxAt(p142, W, 16, 48), [0, 255, 0, 255]) &&
        near(pxAt(p142, W, 48, 12), [255, 0, 0, 255]) && near(pxAt(p142, W, 48, 52), [0, 0, 255, 255]) &&
        near(pxAt(mip143Read, W, 32, 12), [255, 0, 0, 255]) && near(pxAt(mip143Read, W, 32, 52), [0, 0, 255, 255]) &&
        near(pxAt(p143, W, 32, 12), [255, 0, 0, 255]) && near(pxAt(p143, W, 32, 52), [0, 0, 255, 255]),
        {
          mipShOk, mipPassOk, mipNoopShOk, mipNoopPassOk,
          r142L: pxAt(mip142Read, W, 16, 16), r142RT: pxAt(mip142Read, W, 48, 12), r142RB: pxAt(mip142Read, W, 48, 52),
          p142L: pxAt(p142, W, 16, 16), p142RT: pxAt(p142, W, 48, 12), p142RB: pxAt(p142, W, 48, 52),
          r143T: pxAt(mip143Read, W, 32, 12), r143B: pxAt(mip143Read, W, 32, 52),
          p143T: pxAt(p143, W, 32, 12), p143B: pxAt(p143, W, 32, 52),
        }
      );

      // 5e) Alternating shaderRun + 3D sample on the same layer reuses L.flip (zero alloc / checkFb / delete during steady flips).
      const shAltA = H.shaderCreate(123, 'vec4 invar_frag(vec2 uv) { return uv.y < 0.5 ? vec4(1.0, 0.0, 0.0, 1.0) : vec4(0.0, 0.0, 1.0, 1.0); }', '');
      const shAltB = H.shaderCreate(124, 'vec4 invar_frag(vec2 uv) { return uv.y < 0.5 ? vec4(0.0, 1.0, 0.0, 1.0) : vec4(1.0, 1.0, 0.0, 1.0); }', '');
      const altFlipOnce = (useB, mipFlags) => {
        const sOk = H.shaderRun(useB ? 124 : 123, 144, W, Hpx, new Float64Array(0), 0, new Int32Array(0), 0, mipFlags);
        const pOk = H.gpu3dPassRun(145, W, Hpx, 0, encPass({
          clearColor: [0, 0, 0, 1],
          draws: [{ pipe: 3, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_TEX + 144, 1]] }],
        }));
        return sOk === 1 && pOk === 1;
      };
      const altWarmOk = shAltA === 1 && shAltB === 1 && altFlipOnce(false, 0) && altFlipOnce(true, 0);
      const oCreateTex = gl.createTexture, oTexStore = gl.texStorage2D, oCreateFb = gl.createFramebuffer;
      const oDelTex = gl.deleteTexture, oDelFb = gl.deleteFramebuffer, oCheckFb = gl.checkFramebufferStatus;
      const altCounts = { createTex: 0, texStore: 0, createFb: 0, delTex: 0, delFb: 0, checkFb: 0, getError: 0, getParameter: 0, getIndexedParameter: 0, isEnabled: 0, finish: 0, readPixels: 0 };
      const oGetErrA = gl.getError, oGetParamA = gl.getParameter, oGetIdxA = gl.getIndexedParameter;
      const oIsEnA = gl.isEnabled, oFinA = gl.finish, oReadA = gl.readPixels;
      let altTrack = false;
      gl.createTexture = function () { if (altTrack) altCounts.createTex++; return oCreateTex.apply(this, arguments); };
      gl.texStorage2D = function () { if (altTrack) altCounts.texStore++; return oTexStore.apply(this, arguments); };
      gl.createFramebuffer = function () { if (altTrack) altCounts.createFb++; return oCreateFb.apply(this, arguments); };
      gl.deleteTexture = function () { if (altTrack) altCounts.delTex++; return oDelTex.apply(this, arguments); };
      gl.deleteFramebuffer = function () { if (altTrack) altCounts.delFb++; return oDelFb.apply(this, arguments); };
      gl.checkFramebufferStatus = function () { if (altTrack) altCounts.checkFb++; return oCheckFb.apply(this, arguments); };
      gl.getError = function () { if (altTrack) altCounts.getError++; return oGetErrA.apply(this, arguments); };
      gl.getParameter = function () { if (altTrack) altCounts.getParameter++; return oGetParamA.apply(this, arguments); };
      gl.getIndexedParameter = function () { if (altTrack) altCounts.getIndexedParameter++; return oGetIdxA.apply(this, arguments); };
      gl.isEnabled = function () { if (altTrack) altCounts.isEnabled++; return oIsEnA.apply(this, arguments); };
      gl.finish = function () { if (altTrack) altCounts.finish++; return oFinA.apply(this, arguments); };
      gl.readPixels = function () { if (altTrack) altCounts.readPixels++; return oReadA.apply(this, arguments); };
      let altOk = true;
      try {
        altTrack = true;
        for (let i = 0; i < 5; i++) {
          if (!altFlipOnce((i & 1) === 0, 0)) { altOk = false; break; }
        }
      } finally {
        altTrack = false;
        gl.createTexture = oCreateTex; gl.texStorage2D = oTexStore; gl.createFramebuffer = oCreateFb;
        gl.deleteTexture = oDelTex; gl.deleteFramebuffer = oDelFb; gl.checkFramebufferStatus = oCheckFb;
        gl.getError = oGetErrA; gl.getParameter = oGetParamA; gl.getIndexedParameter = oGetIdxA;
        gl.isEnabled = oIsEnA; gl.finish = oFinA; gl.readPixels = oReadA;
      }
      // Last frame i=4 -> useB=true (green top, yellow bottom).
      const altRead144 = new Uint8Array(W * Hpx * 4);
      const altRead145 = new Uint8Array(W * Hpx * 4);
      const altR144 = H.layerReadRgba(144, altRead144) === W * Hpx * 4;
      const altR145 = H.layerReadRgba(145, altRead145) === W * Hpx * 4;
      const altPres = await presentBatch([144, 145]);
      // Repeat with mipmapped shaderRun(flags=2) alternating with 3D sample.
      const altMipWarmOk = altFlipOnce(false, 2) && altFlipOnce(true, 2);
      const altMipCounts = { createTex: 0, texStore: 0, createFb: 0, checkFb: 0 };
      gl.createTexture = function () { if (altTrack) altMipCounts.createTex++; return oCreateTex.apply(this, arguments); };
      gl.texStorage2D = function () { if (altTrack) altMipCounts.texStore++; return oTexStore.apply(this, arguments); };
      gl.createFramebuffer = function () { if (altTrack) altMipCounts.createFb++; return oCreateFb.apply(this, arguments); };
      gl.checkFramebufferStatus = function () { if (altTrack) altMipCounts.checkFb++; return oCheckFb.apply(this, arguments); };
      let altMipOk = true;
      try {
        altTrack = true;
        for (let i = 0; i < 4; i++) {
          if (!altFlipOnce((i & 1) === 1, 2)) { altMipOk = false; break; }
        }
      } finally {
        altTrack = false;
        gl.createTexture = oCreateTex; gl.texStorage2D = oTexStore; gl.createFramebuffer = oCreateFb;
        gl.checkFramebufferStatus = oCheckFb;
      }
      const altMipRead = new Uint8Array(W * Hpx * 4);
      const altMipReadOk = H.layerReadRgba(145, altMipRead) === W * Hpx * 4;
      // Destroying layer 144 while active must delete BOTH primary and spare flip texture/framebuffer.
      let destroyDelTex = 0, destroyDelFb = 0;
      gl.deleteTexture = function () { destroyDelTex++; return oDelTex.apply(this, arguments); };
      gl.deleteFramebuffer = function () { destroyDelFb++; return oDelFb.apply(this, arguments); };
      H.layerDestroy(144);
      gl.deleteTexture = oDelTex;
      gl.deleteFramebuffer = oDelFb;
      // Flush any earlier idle flip targets from Tests 5a-5d before measuring layer 146's exact 60-frame reclaim.
      const idleEmpty = new Float64Array(0);
      for (let f = 0; f < 60; f++) H.present(idleEmpty, 0, 0, 0, 0);
      // Single flip then idle: spare L.flip must be reclaimed at frame 60 without extra allocations.
      const idleStartOk = H.shaderRun(123, 146, W, Hpx, new Float64Array(0), 0, new Int32Array(0), 0, 0) === 1 &&
        H.gpu3dPassRun(147, W, Hpx, 0, encPass({
          clearColor: [0, 0, 0, 1],
          draws: [{ pipe: 3, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_TEX + 146, 1]] }],
        })) === 1;
      let idleDelTexBefore = 0, idleDelFbBefore = 0;
      gl.deleteTexture = function () { idleDelTexBefore++; return oDelTex.apply(this, arguments); };
      gl.deleteFramebuffer = function () { idleDelFbBefore++; return oDelFb.apply(this, arguments); };
      for (let f = 0; f < 59; f++) H.present(idleEmpty, 0, 0, 0, 0);
      let idleDelTexAt60 = 0, idleDelFbAt60 = 0;
      gl.deleteTexture = function () { idleDelTexAt60++; return oDelTex.apply(this, arguments); };
      gl.deleteFramebuffer = function () { idleDelFbAt60++; return oDelFb.apply(this, arguments); };
      H.present(idleEmpty, 0, 0, 0, 0);
      let idleDestroyDelTex = 0, idleDestroyDelFb = 0;
      gl.deleteTexture = function () { idleDestroyDelTex++; return oDelTex.apply(this, arguments); };
      gl.deleteFramebuffer = function () { idleDestroyDelFb++; return oDelFb.apply(this, arguments); };
      H.layerDestroy(146);
      gl.deleteTexture = oDelTex;
      gl.deleteFramebuffer = oDelFb;
      // Live-context gpu3dReset followed by a 2D flip and lazy init via gpu3dCaps must keep the new spare tracked.
      const resetClearOk = H.gpu3dPassRun(148, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [] })) === 1;
      H.gpu3dReset();
      const resetFlipOk = H.shaderRun(123, 148, W, Hpx, new Float64Array(0), 0, new Int32Array(0), 0, 0) === 1;
      const resetCapsOk = H.gpu3dCaps() !== 0;
      let resetIdleDelTexBefore = 0, resetIdleDelFbBefore = 0;
      gl.deleteTexture = function () { resetIdleDelTexBefore++; return oDelTex.apply(this, arguments); };
      gl.deleteFramebuffer = function () { resetIdleDelFbBefore++; return oDelFb.apply(this, arguments); };
      for (let f = 0; f < 59; f++) H.present(idleEmpty, 0, 0, 0, 0);
      let resetIdleDelTexAt60 = 0, resetIdleDelFbAt60 = 0;
      gl.deleteTexture = function () { resetIdleDelTexAt60++; return oDelTex.apply(this, arguments); };
      gl.deleteFramebuffer = function () { resetIdleDelFbAt60++; return oDelFb.apply(this, arguments); };
      H.present(idleEmpty, 0, 0, 0, 0);
      let resetIdleDelTexAfter = 0, resetIdleDelFbAfter = 0;
      gl.deleteTexture = function () { resetIdleDelTexAfter++; return oDelTex.apply(this, arguments); };
      gl.deleteFramebuffer = function () { resetIdleDelFbAfter++; return oDelFb.apply(this, arguments); };
      for (let f = 0; f < 60; f++) H.present(idleEmpty, 0, 0, 0, 0);
      let resetDestroyDelTex = 0, resetDestroyDelFb = 0;
      gl.deleteTexture = function () { resetDestroyDelTex++; return oDelTex.apply(this, arguments); };
      gl.deleteFramebuffer = function () { resetDestroyDelFb++; return oDelFb.apply(this, arguments); };
      H.layerDestroy(148);
      gl.deleteTexture = oDelTex;
      gl.deleteFramebuffer = oDelFb;
      H.shaderDestroy(123);
      H.shaderDestroy(124);
      const altZeroAlloc =
        altCounts.createTex === 0 && altCounts.texStore === 0 && altCounts.createFb === 0 &&
        altCounts.delTex === 0 && altCounts.delFb === 0 && altCounts.checkFb === 0 &&
        altMipCounts.createTex === 0 && altMipCounts.texStore === 0 && altMipCounts.createFb === 0 &&
        altMipCounts.checkFb === 0;
      const altZeroSync =
        altCounts.getError === 0 && altCounts.getParameter === 0 && altCounts.getIndexedParameter === 0 &&
        altCounts.isEnabled === 0 && altCounts.finish === 0 && altCounts.readPixels === 0;
      record('webgl2_orient_layer_reuses_flip_target',
        altWarmOk && altOk && altMipWarmOk && altMipOk && altZeroAlloc && altZeroSync &&
        altR144 && altR145 && altMipReadOk &&
        destroyDelTex === 2 && destroyDelFb === 2 &&
        idleStartOk && idleDelTexBefore === 0 && idleDelFbBefore === 0 &&
        idleDelTexAt60 === 1 && idleDelFbAt60 === 1 &&
        idleDestroyDelTex === 1 && idleDestroyDelFb === 1 &&
        resetClearOk && resetFlipOk && resetCapsOk &&
        resetIdleDelTexBefore === 0 && resetIdleDelFbBefore === 0 &&
        resetIdleDelTexAt60 === 1 && resetIdleDelFbAt60 === 1 &&
        resetIdleDelTexAfter === 0 && resetIdleDelFbAfter === 0 &&
        resetDestroyDelTex === 1 && resetDestroyDelFb === 1 &&
        near(pxAt(altRead144, W, 32, 12), [0, 255, 0, 255]) && near(pxAt(altRead144, W, 32, 52), [255, 255, 0, 255]) &&
        near(pxAt(altRead145, W, 32, 13), [0, 255, 0, 255]) && near(pxAt(altRead145, W, 32, 51), [255, 255, 0, 255]) &&
        near(pxAt(altPres.get(144), W, 32, 12), [0, 255, 0, 255]) && near(pxAt(altPres.get(145), W, 32, 51), [255, 255, 0, 255]) &&
        near(pxAt(altMipRead, W, 32, 13), [0, 255, 0, 255]) && near(pxAt(altMipRead, W, 32, 51), [255, 255, 0, 255]),
        { altWarmOk, altOk, altMipWarmOk, altMipOk, altZeroSync, altCounts, altMipCounts, destroyDelTex, destroyDelFb,
          idleStartOk, idleDelTexBefore, idleDelFbBefore, idleDelTexAt60, idleDelFbAt60, idleDestroyDelTex, idleDestroyDelFb,
          resetClearOk, resetFlipOk, resetCapsOk, resetIdleDelTexBefore, resetIdleDelFbBefore,
          resetIdleDelTexAt60, resetIdleDelFbAt60, resetIdleDelTexAfter, resetIdleDelFbAfter,
          resetDestroyDelTex, resetDestroyDelFb,
          r144T: pxAt(altRead144, W, 32, 12), r144B: pxAt(altRead144, W, 32, 52),
          r145T: pxAt(altRead145, W, 32, 13), r145B: pxAt(altRead145, W, 32, 51),
          mipT: pxAt(altMipRead, W, 32, 13), mipB: pxAt(altMipRead, W, 32, 51) }
      );
    } else {
      const badUsage = H.gpu3dPassRun(15, W, Hpx, TGT_DEPTH, encPass({
        clearColor: [0, 0, 0, 1], clearDepth: 1.0,
        draws: [{ pipe: 1, vbs: [1, 4], ib: 1, ibU32: false, count: 6, inst: 1, uniforms: [[0, 5]] }],
      }));
      record('reject_bad_buffer_usage', badUsage === 0, { badUsage });
    }

    // Reuse already-initialized WebGPU device to verify createCommandEncoder throw invalidates depth synchronously.
    if (isWgpu) {
      const dev = w.__lastDevice;
      if (dev && typeof dev.createCommandEncoder === 'function') {
        const writeOk = H.gpu3dPassRun(27, W, Hpx, TGT_DEPTH, encPass({
          clearColor: [0, 0, 0, 1], clearDepth: 1.0, draws: [{ pipe: 2, vbs: [7], count: 12, inst: 1 }],
        }));
        const sampleBefore = H.gpu3dPassRun(28, W, Hpx, 0, encPass({
          clearColor: [0, 0, 0, 1], draws: [{ pipe: 4, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_DEPTH_TEX + 27, 1]] }],
        }));
        const origCreateEnc = dev.createCommandEncoder.bind(dev);
        dev.createCommandEncoder = () => { throw new Error('synthetic encoder OOM'); };
        let threwOut = false;
        let passRes = -1;
        const throwLogStart = logs.length;
        try {
          passRes = H.gpu3dPassRun(27, W, Hpx, TGT_DEPTH, encPass({
            clearColor: [0, 0, 0, 1], clearDepth: 1.0, draws: [{ pipe: 2, vbs: [7], count: 12, inst: 1 }],
          }));
        } catch { threwOut = true; }
        dev.createCommandEncoder = origCreateEnc;
        markExpectedLogsFrom(throwLogStart);
        const sampleAfterNoAwait = H.gpu3dPassRun(28, W, Hpx, 0, encPass({
          clearColor: [0, 0, 0, 1], draws: [{ pipe: 4, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_DEPTH_TEX + 27, 1]] }],
        }));
        const recoverOk = H.gpu3dPassRun(27, W, Hpx, TGT_DEPTH, encPass({
          clearColor: [0, 0, 0, 1], clearDepth: 1.0, draws: [{ pipe: 2, vbs: [7], count: 12, inst: 1 }],
        }));
        const sampleRecover = H.gpu3dPassRun(28, W, Hpx, 0, encPass({
          clearColor: [0, 0, 0, 1], draws: [{ pipe: 4, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_DEPTH_TEX + 27, 1]] }],
        }));
        capChecks.push({
          name: 'wgpu_pass_throw_invalidates_depth_and_recovers',
          ok: writeOk === 1 && sampleBefore === 1 && !threwOut && passRes === 0 && sampleAfterNoAwait === 0 && recoverOk === 1 && sampleRecover === 1,
          detail: { writeOk, sampleBefore, threwOut, passRes, sampleAfterNoAwait, recoverOk, sampleRecover },
        });
        mark('cap-gates:wgpu_pass_throw_invalidates_depth_and_recovers');
      } else {
        capChecks.push({ name: 'wgpu_pass_throw_invalidates_depth_and_recovers', ok: false, detail: { hasDev: !!dev } });
      }
    }

    // What WebGPU finds wrong after the call has answered reaches the app: a resource's failure (OUTSIDE_GPU3D_FAILED, the
    // pairs taken), a pass's (OUTSIDE_LAYER_LOST). The device's own errors, of a usage of 0 and of a uniform over its limit.
    if (isWgpu) {
      const dev = w.__lastDevice;
      const lateLogStart = logs.length;
      const told = [];
      H.setOutside((kind, id) => { if (kind === 27 || kind === 30) told.push([kind, id]); });
      const take = (max = 4) => {
        const out = new w.Int32Array(max * 2);
        return Array.from(out.subarray(0, H.gpu3dTakeFailures(out, max) * 2));
      };
      const spoiled = (name, fn) => {
        const orig = dev[name].bind(dev);
        dev[name] = (d) => orig({ ...d, usage: 0 });
        try { return fn(); } finally { dev[name] = orig; }
      };
      const bytes = new Uint8Array(new Float32Array(16));
      const badBuffer = (id) => spoiled('createBuffer', () => H.gpu3dBufferCreate(id, 0, bytes));
      const said = async (n) => { await waitUntil(() => told.length >= n, 10000, 10); return told.splice(0); };
      // Not told: made well, let go of, made again as the same id, of before a reset. (The device answers in order: by the
      // time the bad one after them is told, they have been.)
      const quiet = [H.gpu3dBufferCreate(901, 0, bytes), badBuffer(902), badBuffer(903)];
      H.gpu3dBufferDestroy(902);
      quiet.push(H.gpu3dBufferCreate(903, 0, bytes), badBuffer(904), badBuffer(905));
      const madeTold = await said(2);
      const some = take(1), rest = take(), none = take();
      const live = [901, 903, 904, 905].map((id) => H.gpu3dBufferUpdate(id, 0, bytes));
      const badTex = spoiled('createTexture', () => H.gpu3dTextureCreate(906, 2, 2, 0, false, new Uint8Array(16)));
      const texTold = await said(1);
      const texTaken = take();
      const badTex2 = spoiled('createTexture', () => H.gpu3dTextureCreate(907, 2, 2, 0, false, new Uint8Array(16)));
      await said(1);
      H.gpu3dTextureDestroy(907);  // (told, and let go of before it was taken)
      const texGone = take();
      record('wgpu_late_resource_failures_told',
        quiet.every((r) => r === 1) && JSON.stringify(madeTold) === '[[30,0],[30,0]]' &&
        some.join() === '0,904' && rest.join() === '0,905' && none.length === 0 && live.join() === '1,1,0,0' &&
        badTex === 1 && badTex2 === 1 && JSON.stringify(texTold) === '[[30,0]]' && texTaken.join() === '3,906' &&
        texGone.length === 0,
        { quiet, madeTold, some, rest, none, live, badTex, badTex2, texTold, texTaken, texGone });

      const over = dev.limits.maxUniformBufferBindingSize + 16;
      const overOk = H.gpu3dBufferCreate(910, 3, new Uint8Array(over));
      const drawWith = (lid, ub) => H.gpu3dPassRun(lid, W, Hpx, TGT_DEPTH, encPass({
        clearColor: [0, 0, 0, 1], clearDepth: 1.0,
        draws: [{ pipe: 1, vbs: [1, 4], ib: 2, ibU32: false, count: 6, first: 0, inst: 2, uniforms: [[0, ub]] }],
      }));
      const passes = [drawWith(160, 5), drawWith(161, 910)];
      H.layerDestroy(161);
      passes.push(drawWith(162, 910));
      const passTold = await said(1);
      const depthGone = H.gpu3dPassRun(163, W, Hpx, 0, encPass({
        clearColor: [0, 0, 0, 1], draws: [{ pipe: 4, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_DEPTH_TEX + 162, 1]] }],
      }));
      passes.push(drawWith(162, 5));
      await dev.queue.onSubmittedWorkDone();
      await new Promise((r) => setTimeout(r, 30));
      record('wgpu_late_pass_failure_told',
        overOk === 1 && passes.every((r) => r === 1) && JSON.stringify(passTold) === '[[27,162]]' && depthGone === 0 &&
        told.length === 0 && take().length === 0,
        { overOk, passes, passTold, depthGone, told });
      badBuffer(911);
      H.gpu3dReset();
      await dev.queue.onSubmittedWorkDone();
      await new Promise((r) => setTimeout(r, 30));
      record('wgpu_failure_of_before_a_reset_not_told', told.length === 0 && take().length === 0, { told });
      H.setOutside(null);
      markExpectedLogsFrom(lateLogStart);
    }

    H.gpu3dReset();
    const afterReset = H.gpu3dPassRun(9, W, Hpx, 0, encPass({
      clearColor: [0, 0, 0, 1],
      draws: [{ pipe: 3, vbs: [6], count: 6, inst: 1, textures: [[0, 0, LAYER_TEX + 3, 1]] }],
    }));
    let resetRevalidateOk = true;
    let resetRevalidateDetail = null;
    if (!isWgpu) {
      const gl = w.document.getElementById('c').getContext('webgl2');
      const rOk =
        H.gpu3dBufferCreate(580, 0, new Uint8Array(new Float32Array([-1, 1, 0, -1, -1, 0, 1, -1, 0]).buffer)) === 1 &&
        await makePipe(H, 580, encPipeline({
          glslVs: '#version 300 es\\nlayout(location=0) in vec3 p;\\nvoid main() { gl_Position = vec4(p, 1.0); }',
          glslFs: '#version 300 es\\nprecision highp float;\\nout vec4 o;\\nvoid main() { o = vec4(1.0); }',
          streams: [{ stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }] }],
        })) === 1;
      // Prime target 580 first so coldDraw measures only the post-reset signature probe.
      const prime = H.gpu3dPassRun(580, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [] }));
      const countErrs = (fn) => {
        const oe = gl.getError, op = gl.getParameter, oen = gl.isEnabled;
        let e = 0, p = 0, en = 0;
        gl.getError = function () { e++; return oe.apply(this, arguments); };
        gl.getParameter = function () { p++; return op.apply(this, arguments); };
        gl.isEnabled = function () { en++; return oen.apply(this, arguments); };
        let res;
        try { res = fn(); } finally { gl.getError = oe; gl.getParameter = op; gl.isEnabled = oen; }
        return { res, e, p, en };
      };
      const cold = countErrs(() => H.gpu3dPassRun(580, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [{ pipe: 580, vbs: [580], count: 3 }] })));
      const warm = countErrs(() => H.gpu3dPassRun(580, W, Hpx, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [{ pipe: 580, vbs: [580], count: 3 }] })));
      resetRevalidateOk = rOk && prime === 1 && cold.res === 1 && cold.e === 2 && cold.p === 0 && cold.en === 0 && warm.res === 1 && warm.e === 0 && warm.p === 0 && warm.en === 0;
      resetRevalidateDetail = { rOk, prime, cold, warm };
    }
    record('reset_invalidates_handles', afterReset === 0 && resetRevalidateOk, { afterReset, resetRevalidateDetail });

    if (isWgpu) {
      // The host compiled 2D pipelines ahead beside all of the above, on the same device.
      const ahead = w.__pipes.filter((j) => j.what === 'fs_rect' || j.what === 'fs_flat');
      await Promise.race([Promise.all(ahead.map((j) => j.done)), new Promise((r) => setTimeout(r, 10000))]);
      record('wgpu_compiles_ahead_beside_3d', ahead.length === 2 && ahead.every((j) => j.ok), { pipes: pipesSaid(w) });
    }

    // Wait briefly so any async WebGPU validation scopes settle before finishing!
    if (isWgpu) { await readCanvas(H, true, CW, CH); await new Promise((r) => setTimeout(r, 30)); }
    const scopeErrs = logs.filter((l, i) => !expectedLogIndices.has(i) && /scope error|WGSL error|pass error|batch rolled back/i.test(l));
    record('zero_async_gpu_errors', errors.length === 0 && scopeErrs.length === 0, { errors, scopeErrs });

    f.remove();
    return { mode, actualBackend, caps, checks, capChecks, logs, errors, pipes: isWgpu ? pipesSaid(w) : '' };
  }

  async function runWgpuRejectProbeGate() {
    mark('cap-gates:load-probe-true');
    // Share the 2nd WebGPU iframe with the masked float32-filterable check so CI stays within its timeout
    // without paying for a 3rd cold SwiftShader WebGPU device initialization.
    const f = await loadIframe('/iframe-wrap?INVAR_WEB_BACKEND=webgpu&INVAR_WEBGPU_TIMEOUT_MS=45000&REJECT_PROBE=1&MASK_F32_FILTER=1');
    const w = f.contentWindow;
    const H = w.__mbhost;
    let capsDuringPending = -1;
    const logs = [];
    const origLog = H.log;
    if (origLog) H.log = (s) => { logs.push(String(s)); origLog(s); };
    w.addEventListener('invar:backend', (ev) => {
      if (ev && ev.detail && ev.detail.backend === 'webgpu') {
        capsDuringPending = H.gpu3dCaps();
        setTimeout(() => { if (typeof w.__releaseProbe === 'function') w.__releaseProbe(); }, 20);
      }
    });
    await H.renderInitAsync(64, 64, 1, { warmPipelines: 'none' });
    const actual = H.backendKind();
    let rejCheck;
    let nf32Check;
    if (actual !== 'webgpu') {
      rejCheck = { name: 'wgpu_depth_resolve_cap_reject_stays_zero', ok: false, detail: { actual } };
      nf32Check = { name: 'wgpu_no_float32_filterable_rgba32f_nearest', ok: false, detail: { actual } };
    } else {
      await waitUntil(() => logs.some((l) => /depth resolve 4x unavailable/i.test(l)), 15000, 15);
      const capsAfter = H.gpu3dCaps();
      const probeIntercepted = !!w.__probeIntercepted;
      const logged = logs.some((l) => /depth resolve 4x unavailable/i.test(l));
      rejCheck = {
        name: 'wgpu_depth_resolve_cap_reject_stays_zero',
        ok: probeIntercepted && (capsDuringPending & CAP_DEPTH_RESOLVE_4X) === 0 && (capsAfter & CAP_DEPTH_RESOLVE_4X) === 0 && logged,
        detail: { probeIntercepted, capsDuringPending, capsAfter, logged },
      };
      mark('cap-gates:wgpu_depth_resolve_cap_reject_stays_zero');

      const nf32LogStart = logs.length;
      const devHasF32 = !!(w.__lastDevice && w.__lastDevice.features && w.__lastDevice.features.has('float32-filterable'));
      const bname = H.gpu3dBackendName();
      const fsq = new Float32Array([-1, 1, 0, 0, -1, -1, 0, 1, 1, -1, 1, 1, -1, 1, 0, 0, 1, -1, 1, 1, 1, 1, 1, 0]);
      H.gpu3dBufferCreate(1, 0, new Uint8Array(fsq.buffer));
      H.gpu3dSamplerCreate(1, 0, 0, 0, 0, 0); // nearest
      H.gpu3dSamplerCreate(2, 0, 0, 1, 2, 0); // linear
      const wgsl = \`
@group(0) @binding(16) var t0: texture_2d<f32>;
@group(0) @binding(32) var s0: sampler;
struct VOut { @builtin(position) pos: vec4<f32>, @location(0) uv: vec2<f32> };
@vertex fn vs_main(@location(0) p: vec2<f32>, @location(1) uv: vec2<f32>) -> VOut {
  var o: VOut; o.pos = vec4<f32>(p, 0.0, 1.0); o.uv = uv; return o;
}
@fragment fn fs_main(v: VOut) -> @location(0) vec4<f32> { return textureSample(t0, s0, v.uv); }\`;
      const pipeOk = await makePipe(H, 1, encPipeline({
        wgsl, wgslFs: 'fs_main', textureBindings: [[0, 0, 'u_tex']],
        streams: [{ stride: 16, stepMode: 0, attrs: [{ loc: 0, fmt: 1, off: 0 }, { loc: 1, fmt: 1, off: 8 }] }],
      }));
      const f32Data = new Float32Array([0.2, 0.4, 0.6, 1.0, 0.2, 0.4, 0.6, 1.0, 0.2, 0.4, 0.6, 1.0, 0.2, 0.4, 0.6, 1.0]);
      const texOk = H.gpu3dTextureCreate(1, 2, 2, 6, false, new Uint8Array(f32Data.buffer));
      const linRej = H.gpu3dPassRun(1, 64, 64, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [{ pipe: 1, vbs: [1], count: 6, inst: 1, textures: [[0, 0, 20971521, 2]] }] }));
      const runOk = await ranOnce(H, 1, () => H.gpu3dPassRun(1, 64, 64, 0, encPass({ clearColor: [0, 0, 0, 1], draws: [{ pipe: 1, vbs: [1], count: 6, inst: 1, textures: [[0, 0, 20971521, 1]] }] })));
      const inst = new Float64Array(INST);
      setLayerImage(inst, 0, 0, 64, 64, 1);
      let out = null;
      let lastPres = '';
      lastPres = String(await presentCompiled(w, H, () => H.present(inst, 1, 0, 0, 0)));
      const shown = wgpuShown(H, lastPres);
      const pipes = pipesSaid(w);
      if (shown) out = await readCanvas(H, true, 64, 64);
      await new Promise((r) => setTimeout(r, 30));
      const px = pxAt(out, 64, 32, 32);
      const nf32Logs = logs.slice(nf32LogStart);
      const noScopeErr = !nf32Logs.some((l) => /scope error|unfilterable variant error/i.test(l));
      nf32Check = {
        name: 'wgpu_no_float32_filterable_rgba32f_nearest',
        ok: shown && !!w.__f32Masked && !devHasF32 && bname === 'webgpu' && pipeOk === 1 && texOk === 1 && linRej === 0 && runOk === 1 &&
            noScopeErr && px[0] >= 45 && px[0] <= 58 && px[1] >= 96 && px[1] <= 108 && px[2] >= 146 && px[2] <= 160,
        detail: { f32Masked: !!w.__f32Masked, devHasF32, bname, pipeOk, texOk, linRej, runOk, noScopeErr, lastPres, shown, pipes, gotOut: !!out, backendNow: H.backendKind(), capsNow: H.gpu3dCaps(), px, logs: nf32Logs },
      };
      mark('cap-gates:wgpu_no_float32_filterable_rgba32f_nearest');
    }
    f.remove();
    return { rejCheck, nf32Check };
  }

  async function runWebgl2HalfFloatGate() {
    mark('cap-gates:load-half-float');
    const f = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgl2');
    const w = f.contentWindow;
    const H = w.__mbhost;
    const origGetCtx = w.HTMLCanvasElement.prototype.getContext;
    let maskedFloat = false;
    let hasNativeHalfFloat = false;
    let wrapHit = false;
    w.HTMLCanvasElement.prototype.getContext = function(type, ...args) {
      const ctx = origGetCtx.call(this, type, ...args);
      if (type === 'webgl2' && ctx && !ctx.__halfFloatWrapped) {
        ctx.__halfFloatWrapped = true;
        wrapHit = true;
        const origExt = ctx.getExtension.bind(ctx);
        const hasRealFloat = !!origExt('EXT_color_buffer_float');
        hasNativeHalfFloat = !!origExt('EXT_color_buffer_half_float');
        if (hasRealFloat) {
          maskedFloat = true;
          ctx.getExtension = (n) => {
            if (n === 'EXT_color_buffer_float') return null;
            if (n === 'EXT_color_buffer_half_float') return {};
            return origExt(n);
          };
        }
      }
      return ctx;
    };
    H.renderInit(64, 64, 1);
    const caps = H.gpu3dCaps();
    const q = new Float32Array([-1, 1, 0,  -1, -1, 0,  1, -1, 0,  -1, 1, 0,  1, -1, 0,  1, 1, 0]);
    H.gpu3dBufferCreate(1, 0, new Uint8Array(q.buffer));
    const pF16 = encPipeline({
      glslVs: '#version 300 es\\nlayout(location=0) in vec3 a_pos;\\nvoid main(){gl_Position=vec4(a_pos,1.0);}',
      glslFs: '#version 300 es\\nprecision highp float;\\nout vec4 o;\\nvoid main(){o=vec4(0.0,1.0,0.0,1.0);}',
      streams: [{ stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }] }],
      colorFormat: 3,
    });
    const pipeOk = await makePipe(H, 1, pF16);
    const runOk = H.gpu3dPassRun(1, 64, 64, TGT_F16, encPass({
      clearColor: [0, 0, 0, 1], draws: [{ pipe: 1, vbs: [1], count: 6, inst: 1 }],
    }));
    const inst = new Float64Array(INST);
    setLayerImage(inst, 0, 0, 64, 64, 1);
    H.present(inst, 1, 0, 0, 0);
    const f16Px = await readCanvas(H, false, 64, 64);
    const px = pxAt(f16Px, 64, 32, 32);
    const modeLabel = maskedFloat ? 'masked-float-to-half-float' : (hasNativeHalfFloat ? 'native-half-float' : 'no-float-ext');
    mark('cap-gates:webgl2_half_float_only_f16_target');
    f.remove();
    return {
      name: 'webgl2_half_float_only_f16_target',
      ok: wrapHit && (maskedFloat || hasNativeHalfFloat) && (caps & CAP_FLOAT) !== 0 && pipeOk === 1 && runOk === 1 && near(px, [0, 255, 0, 255]),
      detail: { modeLabel, wrapHit, maskedFloat, hasNativeHalfFloat, caps, pipeOk, runOk, px },
    };
  }

  // A 3D layer shown in a window beside the page: each pass is seen there too (WebGL2, where that window has a context and
  // so a copy of its own), the same size or not, and wherever it is asked for.
  async function runPopupGate() {
    mark('cap-gates:webgl2_popup');
    const f = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgl2');
    const w = f.contentWindow, H = w.__mbhost;
    const errors = [];
    w.addEventListener('error', (e) => errors.push(String(e.message || e)));
    const inst = new Float64Array(INST);
    setLayerImage(inst, 0, 0, 64, 64, 1);
    const clear = (rgb, size) => H.gpu3dPassRun(1, size, size, 0, encPass({ clearColor: [...rgb, 1], viewport: [0, 0, size, size] }));
    // What each window's last frame showed, and how many there were. 'whole': its frames are said to have changed.
    const px = {}, count = {};
    let inPopup = null, whole = true;
    H.run('popup', () => {
      const wid = H.windows(4);
      if (wid !== 0 && inPopup) { inPopup(); inPopup = null; }
      H.renderDirty(0, 0, whole ? -1 : 0, whole ? -1 : 0);
      if (H.present(inst, 1, 0, 0, 0) === 'deferred') return;
      // (a frame with nothing to draw leaves nothing to read back, and what the window shows)
      const p = H.renderPixels(), at = p ? pxAt(p.px, p.w, 8, 8) : [0, 0, 0, 0];
      if (at[3] > 0) px[wid] = at;
      count[wid] = (count[wid] || 0) + 1;
    }, () => {}, () => {}, () => {}, () => {});
    const steps = [];
    const drawn = async (ran = () => true) => {
      const was = { ...count };
      H.requestFrame();
      await waitUntil(() => ran() && [0, wid].every((i) => (count[i] || 0) >= (was[i] || 0) + 2 || (H.requestFrame(), false)), 8000, 20);
    };
    const step = async (name, rgb, size, how = {}) => {
      whole = !how.quiet;
      if (how.quiet) await drawn();
      let ran = -1;
      const pass = () => { ran = clear(rgb, size); };
      if (how.inPopup) inPopup = pass;
      else pass();
      await drawn(() => ran >= 0);
      const want = [...rgb.map((v) => v * 255), 255];
      steps.push({ name, ok: ran === 1 && [0, wid].every((i) => px[i] && near(px[i], want)), ran, page: px[0], popup: px[wid], want });
    };
    clear([1, 0, 0], 64);
    const wid = H.windows(1, 0, '{"w":240,"h":180}');
    if (wid > 0) {
      await step('first', [1, 0, 0], 64);
      await step('again', [0, 1, 0], 64);
      await step('resized', [0, 0, 1], 32);
      await step('nothing else told', [1, 1, 0], 32, { quiet: true });
      await step('resized, nothing else told', [0, 1, 1], 48, { quiet: true });
      await step('asked for in its own frame', [1, 0, 1], 48, { inPopup: true });
    }
    if (wid > 0) H.windows(3, wid);
    H.stop();
    f.remove();
    return { name: 'webgl2_popup_shows_each_pass', ok: wid > 0 && steps.length === 6 && steps.every((s) => s.ok) && !errors.length, detail: { wid, steps, errors } };
  }

  // Pipelines compiled aside, each step held and counted: on WebGPU ('webgpu'), on WebGL2 with a driver that says when it
  // is through ('khr'), and with one that does not ('fence').
  async function runAsideGate(kind) {
    const wgpu = kind === 'webgpu', khr = kind === 'khr';
    mark('aside-' + kind + ':load');
    const f = await loadIframe(wgpu ? '/iframe-wrap?INVAR_WEB_BACKEND=webgpu&INVAR_WEBGPU_TIMEOUT_MS=45000' : '/iframe?INVAR_WEB_BACKEND=webgl2');
    const w = f.contentWindow;
    const H = w.__mbhost;
    const logs = [];
    const origLog = H.log;
    H.log = (s) => { logs.push(String(s)); origLog(s); };
    const origErr = w.console.error;
    w.console.error = (...a) => { logs.push(a.join(' ')); };
    const out = [];
    const check = (name, ok, detail) => { out.push({ name: 'aside_' + kind + '_' + name, ok: !!ok, detail }); mark('aside-' + kind + ':' + name); };
    // What is seen of it. 'held': nothing asked for ends. 'early': answers asked for before the end, each a wait for it.
    const seen = { held: false, asked: [], early: [], draws: [], sync: [], sources: 0, batch: [], uneven: [] };
    let frame = 0, stop = false, waiting = [];
    // One step, one callback of the page's: which of them this is.
    let turns = 0, turn = 0;
    const thisTurn = () => {
      if (!turn) {
        turn = ++turns;
        w.queueMicrotask(() => { turn = 0; });
      }
      return turn;
    };
    const raf = w.requestAnimationFrame.bind(w), now = w.performance.now.bind(w.performance);
    let skew = 0;
    w.requestAnimationFrame = (fn) => raf((t) => { if (!seen.noFrames) fn(t); });
    w.performance.now = () => now() + skew;
    const tick = () => {
      frame++;
      const st = seen.batch.map((id) => H.gpu3dPipelineStatus(id));
      if (st.some((s) => s !== st[0])) seen.uneven.push(st.join());
      if (!stop) raf(tick);
    };
    raf(tick);
    const frames = async (n) => { const to = frame + n; await waitUntil(() => frame >= to, 5000, 2); };
    const letGo = () => { seen.held = false; for (const go of waiting.splice(0)) go(); };
    const busiest = (list) => Math.max(0, ...Object.values(list.reduce((m, at) => { m[at] = (m[at] || 0) + 1; return m; }, {})));
    if (!wgpu) {
      const getCtx = w.HTMLCanvasElement.prototype.getContext;
      w.HTMLCanvasElement.prototype.getContext = function (type, ...args) {
        const gl = getCtx.call(this, type, ...args);
        if (type !== 'webgl2' || !gl || gl.__aside) return gl;
        gl.__aside = true;
        const ours = new Set(), ready = new Set(), programs = new Set(); // ('ready': through, as far as the host was told)
        const on = (name, fn) => { const orig = gl[name].bind(gl); gl[name] = (...a) => fn(orig, ...a); };
        on('getExtension', (orig, n) => (n !== 'KHR_parallel_shader_compile' ? orig(n) : khr ? { COMPLETION_STATUS_KHR: 0x91B1 } : null));
        on('shaderSource', (orig, sh, src) => { if (/ASIDE/.test(src)) { ours.add(sh); seen.sources++; } return orig(sh, src); });
        on('attachShader', (orig, p, sh) => { if (ours.has(sh)) { ours.add(p); programs.add(p); } return orig(p, sh); });
        on('linkProgram', (orig, p) => { if (ours.has(p)) seen.asked.push(thisTurn()); return orig(p); });
        on('getProgramParameter', (orig, p, what) => {
          if (what === 0x91B1) {
            const done = !(ours.has(p) && seen.held);
            if (done) ready.add(p);
            return done;
          }
          if (ours.has(p) && (khr || seen.held) && !ready.has(p)) seen.early.push('program ' + what);
          ready.add(p);
          return orig(p, what);
        });
        for (const name of ['getShaderParameter', 'getShaderInfoLog', 'getProgramInfoLog', 'getUniformLocation', 'getActiveUniform', 'getUniformBlockIndex', 'useProgram']) {
          on(name, (orig, o, ...a) => { if (seen.held && ours.has(o) && !ready.has(o)) seen.early.push(name); return orig(o, ...a); });
        }
        on('getSyncParameter', (orig, sync, what) => (seen.held && !khr && what === gl.SYNC_STATUS ? gl.UNSIGNALED : orig(sync, what)));
        let used = null;
        on('useProgram', (orig, p) => { used = p; return orig(p); });
        on('drawArraysInstanced', (orig, ...a) => { if (seen.stepping && programs.has(used)) seen.draws.push(thisTurn()); return orig(...a); });
        for (const name of ['getError', 'readPixels', 'finish', 'getBufferSubData', 'checkFramebufferStatus']) {
          on(name, (orig, ...a) => { if (seen.stepping) seen.sync.push(name); return orig(...a); });
        }
        on('getParameter', (orig, what) => { if (seen.stepping && what === gl.CURRENT_PROGRAM) seen.sync.push('getParameter'); return orig(what); });
        return gl;
      };
      H.renderInit(64, 64, 1);
    } else {
      // (the host lets a device it destroyed itself be: one destroyed here is to look taken away)
      const lost = Object.getOwnPropertyDescriptor(w.GPUDevice.prototype, 'lost');
      Object.defineProperty(w.GPUDevice.prototype, 'lost', { ...lost, get() { return lost.get.call(this).then(() => ({ reason: 'unknown', message: '' })); } });
      await H.renderInitAsync(64, 64, 1, { warmPipelines: 'none' });
      const dev = w.__lastDevice;
      const made = dev && dev.createRenderPipelineAsync, now = dev && dev.createRenderPipeline;
      const ours = (d) => /gpu3d/.test(String(d.label || '')) || /ASIDE/.test(String(d.vertex.entryPoint));
      if (dev) {
        dev.createRenderPipelineAsync = (d) => {
          if (!ours(d)) return made.call(dev, d);
          seen.asked.push(frame);
          const p = made.call(dev, d);
          p.catch(() => {});
          if (seen.refuse) return p.then(() => { throw new Error('refused'); });
          return seen.held ? new Promise((go) => waiting.push(go)).then(() => p) : p;
        };
        // What is wrong with a shader is told late: it has to be what the log says all the same.
        const late = (p) => (seen.late ? p.then(async (v) => { await frames(3); return v; }) : p);
        const mod = dev.createShaderModule, popScope = dev.popErrorScope;
        dev.createShaderModule = (d) => {
          const m = mod.call(dev, d), info = m.getCompilationInfo;
          m.getCompilationInfo = () => late(info.call(m));
          return m;
        };
        dev.popErrorScope = () => late(popScope.call(dev));
        dev.createRenderPipeline = (d) => { if (ours(d)) seen.early.push('createRenderPipeline'); return now.call(dev, d); };
      }
    }
    const actual = H.backendKind();
    check('backend', actual === (wgpu ? 'webgpu' : 'webgl2'), { actual });
    if (actual !== (wgpu ? 'webgpu' : 'webgl2')) { stop = true; f.remove(); return out; }

    let asks = 0;
    const askFrame = H.requestFrame;
    H.requestFrame = (...a) => { asks++; return askFrame(...a); };
    const pipe = (rgb, bad) => encPipeline({
      glslVs: '#version 300 es\\n// ASIDE\\nlayout(location=0) in vec3 p; void main(){gl_Position=vec4(p,1.0);}',
      glslFs: '#version 300 es\\n// ASIDE\\nprecision highp float; out vec4 o; void main(){o=vec4(' + rgb + ',1.0)' + (bad ? ' + nothing' : '') + ';}',
      wgsl: '@vertex fn vs_ASIDE(@location(0) p: vec3<f32>) -> @builtin(position) vec4<f32> { return vec4<f32>(p, 1.0); }\\n'
        + '@fragment fn fs_main() -> @location(0) vec4<f32> { return vec4<f32>(' + rgb + ',1.0)' + (bad ? ' + nothing' : '') + '; }',
      wgslVs: 'vs_ASIDE',
      streams: [{ stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }] }],
    });
    H.gpu3dBufferCreate(1, 0, new Uint8Array(new Float32Array([-1, 1, 0, -1, -1, 0, 1, -1, 0, -1, 1, 0, 1, -1, 0, 1, 1, 0]).buffer));
    const draw = (pipeId, more = {}) => {
      const ran = H.gpu3dPassRun(1, 64, 64, 0, encPass({ clearColor: [0, 0, 1, 1], draws: [{ pipe: pipeId, vbs: [1], count: 6, inst: 1, ...more }] }));
      return ran + '/' + H.gpu3dLastError();
    };
    const shown = async () => {
      const inst = new Float64Array(INST);
      setLayerImage(inst, 0, 0, 64, 64, 1);
      if (wgpu) await presentCompiled(w, H, () => H.present(inst, 1, 0, 0, 0));
      else H.present(inst, 1, 0, 0, 0);
      return pxAt(await readCanvas(H, wgpu, 64, 64), 64, 32, 32);
    };
    const statuses = (ids) => ids.map((id) => H.gpu3dPipelineStatus(id)).join();
    // (it samples its texture 0 as a color)
    const readsDepth = () => encPipeline({
      wgsl: '@group(0) @binding(16) var t0: texture_2d<f32>;\\n@group(0) @binding(32) var s0: sampler;\\n'
        + '@vertex fn vs_ASIDE(@location(0) p: vec3<f32>) -> @builtin(position) vec4<f32> { return vec4<f32>(p, 1.0); }\\n'
        + '@fragment fn fs_main(@builtin(position) at: vec4<f32>) -> @location(0) vec4<f32> { return vec4<f32>(textureSample(t0, s0, at.xy / 64.0).r, 0.0, 0.0, 1.0); }',
      wgslVs: 'vs_ASIDE', textureBindings: [[0, 0, 't0']],
      streams: [{ stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }] }],
    });

    // Ready at once is no part of it: a green one, waited for, is what the target shows below.
    const green = await makePipe(H, 1, pipe('0.0,1.0,0.0'));
    const greenRan = draw(1), greenPx = await shown();
    check('ready_draws', green === 1 && greenRan === '1/0' && near(greenPx, [0, 255, 0, 255]), { green, greenRan, greenPx });

    // Held: taken at once, 'waits' in between. The target keeps what it has, and what is wrong is still said.
    seen.held = seen.stepping = true;
    seen.asked.length = 0;
    seen.draws.length = 0;
    const asksHeld = asks;
    const took = H.gpu3dPipelinesCreate(new Int32Array([2, 3, 4]), encBatch([pipe('1.0,0.0,0.0'), pipe('1.0,1.0,0.0'), pipe('1.0,0.0,1.0')]));
    const tookOne = H.gpu3dPipelineCreate(5, pipe('0.0,1.0,1.0'));
    const again = H.gpu3dPipelineCreate(5, pipe('0.0,1.0,1.0'));
    await frames(6);
    const heldSt = statuses([1, 2, 3, 4, 5]), heldAsks = asks - asksHeld, askedHeld = seen.asked.slice();
    const waits = draw(2), badVb = draw(2, { vbs: [77] }), noPipe = draw(9);
    seen.stepping = false;
    const greenRanAgain = draw(1);
    const waits2 = draw(2), keptPx = await shown();
    check('held_waits', took === 1 && tookOne === 1 && again === 0 && heldSt === '1,0,0,0,0' && (wgpu || heldAsks === 0) && waits === '0/4' && waits2 === '0/4' &&
      badVb === '0/2' && noPipe === '0/2' && greenRanAgain === '1/0' && near(keptPx, [0, 255, 0, 255]),
      { took, tookOne, again, heldSt, heldAsks, waits, waits2, badVb, noPipe, greenRanAgain, keptPx });

    // Let go: ready, a frame asked for, and drawn with.
    seen.stepping = true;
    const asksGo = asks;
    seen.batch = [2, 3, 4];
    if (wgpu) {
      waiting.shift()();
      await frames(6);
    }
    letGo();
    const ends = await settled(H, [2, 3, 4, 5]);
    seen.batch = [];
    const goAsks = asks - asksGo;
    seen.stepping = false;
    const redRan = draw(2), redPx = await shown();
    check('ends_wake', ends === 1 && !seen.uneven.length && goAsks >= 1 && redRan === '1/0' && near(redPx, [255, 0, 0, 255]), { ends, uneven: seen.uneven, goAsks, redRan, redPx });
    // (without the extension nothing says when a compile is through: one asked for a frame, one batch after the other)
    check('main_thread_asks_nothing', !seen.early.length && !seen.sync.length && busiest(seen.draws) <= 1 && (wgpu || seen.draws.length === 4) &&
      askedHeld.length === (kind === 'fence' ? 3 : 4) && (kind !== 'fence' || busiest(askedHeld) <= 1),
      { early: seen.early, sync: seen.sync, draws: seen.draws, asked: askedHeld });

    if (wgpu) {
      // A depth texture sampled as a color takes the pipeline compiled once more: that is waited for like the first time.
      const reads = (id) => makePipe(H, id, readsDepth());
      H.gpu3dSamplerCreate(1, 0, 0, 0, 0, 0);
      H.gpu3dSamplerCreate(2, 0, 0, 1, 2, 0);
      const from = (tid, samp = 1) => ({ textures: [[0, 0, tid, samp]] });
      const deep = from(LAYER_DEPTH_TEX + 2), color = from(LAYER_TEX + 2);
      const made = [await reads(6), await reads(7), await reads(8)].join();
      const deepRan = H.gpu3dPassRun(2, 64, 64, TGT_DEPTH, encPass({ clearColor: [1, 0, 0, 1], clearDepth: 0.5 }));
      const was = [draw(1), await shown()];
      seen.held = true;
      seen.asked.length = seen.early.length = 0;
      const first = draw(6, deep), firstSt = statuses([6]), next = draw(6, deep), linear = draw(6, from(LAYER_DEPTH_TEX + 2, 2));
      const kept = await shown(), asked = seen.asked.length, early = seen.early.slice();
      const other = draw(6, color), otherPx = await shown();
      const asksVar = asks;
      letGo();
      const varEnd = await settled(H, [6]), varAsks = asks - asksVar, ran = draw(6, deep), ranPx = await shown();
      check('variant_waits', made === '1,1,1' && deepRan === 1 && was[0] === '1/0' && first === '0/4' && firstSt === '0' && next === '0/4' && linear === '0/2' &&
        asked === 1 && !early.length && near(kept, [0, 255, 0, 255]) && other === '1/0' && near(otherPx, [255, 0, 0, 255]) &&
        varEnd === 1 && varAsks >= 1 && ran === '1/0' && near(ranPx, [128, 0, 0, 255]),
        { made, deepRan, was, first, firstSt, next, linear, asked, early, kept, other, otherPx, varEnd, varAsks, ran, ranPx });
      // It fails: said by the next pass, and the pipeline draws the rest as before. Let go of as it compiles: nothing after.
      const logsVar = logs.length;
      seen.refuse = true;
      const failing = draw(7, deep);
      const failEnd = await settled(H, [7]), failed = draw(7, deep), goesOn = draw(7, color);
      seen.refuse = false;
      seen.held = true;
      const leaving = draw(8, deep);
      H.gpu3dPipelineDestroy(8);
      letGo();
      await frames(3);
      const left = statuses([8]), leftRan = draw(8, deep);
      check('variant_fails', failing === '0/4' && failEnd === 1 && failed === '0/2' && goesOn === '1/0' && leaving === '0/4' && left === '-1' && leftRan === '0/2' &&
        logs.slice(logsVar).some((l) => /variant error: refused/.test(l)),
        { failing, failEnd, failed, goesOn, leaving, left, leftRan, logs: logs.slice(logsVar) });
    }

    if (wgpu) {
      // One pass that takes two versions of its pipeline: both compiled at once, the pass drawn when both are there.
      const twoPipe = await makePipe(H, 9, encPipeline({
        wgsl: '@group(0) @binding(16) var t0: texture_2d<f32>;\\n@group(0) @binding(17) var t1: texture_2d<f32>;\\n'
          + '@group(0) @binding(32) var s0: sampler;\\n@group(0) @binding(33) var s1: sampler;\\n'
          + '@vertex fn vs_ASIDE(@location(0) p: vec3<f32>) -> @builtin(position) vec4<f32> { return vec4<f32>(p, 1.0); }\\n'
          + '@fragment fn fs_main(@builtin(position) at: vec4<f32>) -> @location(0) vec4<f32> { return vec4<f32>(textureSample(t0, s0, at.xy / 64.0).r, 0.0, textureSample(t1, s1, at.xy / 64.0).r, 1.0); }',
        wgslVs: 'vs_ASIDE', textureBindings: [[0, 0, 't0'], [1, 1, 't1']],
        streams: [{ stride: 12, stepMode: 0, attrs: [{ loc: 0, fmt: 2, off: 0 }] }],
      }));
      const two = () => H.gpu3dPassRun(1, 64, 64, 0, encPass({
        clearColor: [0, 0, 1, 1],
        draws: [[LAYER_TEX + 2, LAYER_DEPTH_TEX + 2], [LAYER_DEPTH_TEX + 2, LAYER_DEPTH_TEX + 2]].map(([a, b]) =>
          ({ pipe: 9, vbs: [1], count: 6, inst: 1, textures: [[0, 0, a, 1], [1, 1, b, 1]] })),
      })) + '/' + H.gpu3dLastError();
      draw(1);
      seen.held = true;
      seen.asked.length = seen.early.length = 0;
      const twoFirst = two(), twoAsked = seen.asked.length;
      await waitUntil(() => waiting.length === 2, 5000, 2);
      waiting.shift()();
      await frames(6);
      const twoHalf = statuses([9]) + ' ' + two();
      letGo();
      const twoEnd = await settled(H, [9]), twoRan = two(), twoPx = await shown();
      check('two_variants_wait', twoPipe === 1 && twoFirst === '0/4' && twoAsked === 2 && !seen.early.length && twoHalf === '0 0/4' && twoEnd === 1 &&
        twoRan === '1/0' && near(twoPx, [128, 0, 128, 255]) && seen.asked.length === 2,
        { twoPipe, twoFirst, twoAsked, early: seen.early.slice(), twoHalf, twoEnd, twoRan, twoPx, asked: seen.asked.length });
    }

    // A batch fails as a whole, and what it was to replace is there again.
    const logsBad = logs.length;
    const asksBad = asks;
    seen.late = true;
    const tookBad = H.gpu3dPipelinesCreate(new Int32Array([1, 11, 12]), encBatch([pipe('1.0,1.0,1.0'), pipe('1.0,1.0,1.0'), pipe('1.0,1.0,1.0', true)]));
    const badSt0 = statuses([1, 11, 12]);
    await waitUntil(() => H.gpu3dPipelineStatus(12) < 0, 45000, 4);
    seen.late = false;
    const badSt = statuses([1, 11, 12]), backRan = draw(1), backPx = await shown(), failedRan = draw(12);
    check('batch_fails_whole', tookBad === 1 && badSt0 === '0,0,0' && badSt === '1,-1,-1' && asks > asksBad && failedRan === '0/2' &&
      backRan === '1/0' && near(backPx, [0, 255, 0, 255]) && logs.slice(logsBad).some((l) => /nothing/.test(l)),
      { tookBad, badSt0, badSt, backRan, backPx, failedRan, logs: logs.slice(logsBad) });

    // Released as it compiles: its batch goes on. Reset as it compiles: nothing of it comes after.
    seen.held = true;
    H.gpu3dPipelinesCreate(new Int32Array([21, 22]), encBatch([pipe('0.5,0.0,0.0'), pipe('0.0,0.0,0.0')]));
    await frames(2);
    H.gpu3dPipelineDestroy(21);
    const relSt = statuses([21, 22]);
    letGo();
    const relEnd = await settled(H, [22]);
    const relRan = draw(22) + ' ' + draw(21);
    seen.held = true;
    H.gpu3dPipelinesCreate(new Int32Array([31, 32]), encBatch([pipe('0.5,0.0,0.0'), pipe('0.0,0.0,0.0')]));
    await frames(2);
    H.gpu3dReset();
    const resetSt = statuses([22, 31, 32]), asksReset = asks;
    letGo();
    await frames(4);
    const resetEnd = statuses([22, 31, 32]), resetAsks = asks - asksReset;
    H.gpu3dBufferCreate(1, 0, new Uint8Array(new Float32Array([-1, 1, 0, -1, -1, 0, 1, -1, 0, -1, 1, 0, 1, -1, 0, 1, 1, 0]).buffer));
    const after = await makePipe(H, 31, pipe('0.0,1.0,0.0')), afterRan = draw(31);
    check('released_and_reset', relSt === '-1,0' && relEnd === 1 && relRan === '1/0 0/2' && resetSt === '-1,-1,-1' && resetEnd === '-1,-1,-1' && (wgpu || resetAsks === 0) && after === 1 && afterRan === '1/0',
      { relSt, relEnd, relRan, resetSt, resetEnd, resetAsks, after, afterRan });

    if (!wgpu) {
      // No frame comes (a hidden page, a GPU too busy for one): it is compiled all the same.
      seen.noFrames = true;
      H.gpu3dPipelineCreate(41, pipe('0.0,1.0,0.0'));
      const unseen = await settled(H, [41], 20000);
      seen.noFrames = false;
      // A driver that never says it is through: asked in the end.
      seen.held = true;
      H.gpu3dPipelineCreate(42, pipe('0.0,1.0,0.0'));
      await frames(6);
      const mute0 = H.gpu3dPipelineStatus(42);
      for (let i = 0; i < 4 && H.gpu3dPipelineStatus(42) === 0; i++) {
        skew += 21000;
        await frames(6);
      }
      const mute = H.gpu3dPipelineStatus(42), muteRan = draw(42);
      letGo();
      check('no_frame_no_answer', unseen === 1 && mute0 === 0 && mute === 1 && muteRan === '1/0', { unseen, mute0, mute, muteRan });
    }
    if (wgpu) {
      // The device goes as one more version is compiled: nothing comes of it, and nothing waits for it.
      const lostPipe = await makePipe(H, 51, readsDepth());
      H.gpu3dSamplerCreate(1, 0, 0, 0, 0, 0);
      const lostDeep = H.gpu3dPassRun(2, 64, 64, TGT_DEPTH, encPass({ clearColor: [1, 0, 0, 1], clearDepth: 0.5 }));
      const thrown = [], asksLost = seen.asked.length, logsLost = logs.length;
      w.addEventListener('unhandledrejection', (e) => thrown.push(String(e.reason)));
      w.addEventListener('error', (e) => thrown.push(String(e.message)));
      seen.held = true;
      const lostFirst = draw(51, { textures: [[0, 0, LAYER_DEPTH_TEX + 2, 1]] }), lostAsked = seen.asked.length - asksLost;
      w.__lastDevice.destroy();
      await waitUntil(() => H.backendKind() !== 'webgpu', 10000, 4);
      const lostKind = H.backendKind(), lostSt = statuses([51]);
      await frames(2);
      const asksGone = asks;
      letGo();
      await frames(6);
      const goneAsks = asks - asksGone, goneSt = statuses([51]), goneSaid = logs.slice(logsLost).filter((l) => /variant error/.test(l));
      const again = await makePipe(H, 51, pipe('0.0,1.0,0.0'));
      H.gpu3dBufferCreate(1, 0, new Uint8Array(new Float32Array([-1, 1, 0, -1, -1, 0, 1, -1, 0, -1, 1, 0, 1, -1, 0, 1, 1, 0]).buffer));
      const againRan = draw(51);
      check('variant_device_lost', lostPipe === 1 && lostDeep === 1 && lostFirst === '0/4' && lostAsked === 1 && lostKind === 'webgl2' && lostSt === '-1' &&
        goneSt === '-1' && goneAsks === 0 && !goneSaid.length && !thrown.length && again === 1 && againRan === '1/0',
        { lostPipe, lostDeep, lostFirst, lostAsked, lostKind, lostSt, goneSt, goneAsks, goneSaid, thrown, again, againRan });
    }
    stop = true;
    w.console.error = origErr;
    f.remove();
    if (wgpu) out.push(await runShotVariantGate(readsDepth()));
    return out;
  }

  // A page that shows one moment of the app draws each of its frames with what is there: nothing is compiled aside, the
  // version of a pipeline for a depth texture sampled as a color no more than the pipeline.
  async function runShotVariantGate(blob) {
    mark('aside-shot:load');
    const f = await loadIframe('/iframe-wrap?INVAR_WEB_BACKEND=webgpu&INVAR_WEBGPU_TIMEOUT_MS=45000&shot_at=100000');
    const w = f.contentWindow, H = w.__mbhost;
    await H.renderInitAsync(64, 64, 1, { warmPipelines: 'none' });
    const kind = H.backendKind(), dev = w.__lastDevice, made = { aside: 0, now: 0 };
    const ours = (d) => /ASIDE/.test(String(d.vertex.entryPoint));
    const aside = dev.createRenderPipelineAsync, now = dev.createRenderPipeline;
    dev.createRenderPipelineAsync = (d) => { if (ours(d)) made.aside++; return aside.call(dev, d); };
    dev.createRenderPipeline = (d) => { if (ours(d)) made.now++; return now.call(dev, d); };
    H.gpu3dBufferCreate(1, 0, new Uint8Array(new Float32Array([-1, 1, 0, -1, -1, 0, 1, -1, 0, -1, 1, 0, 1, -1, 0, 1, 1, 0]).buffer));
    H.gpu3dSamplerCreate(1, 0, 0, 0, 0, 0);
    H.gpu3dPipelineCreate(6, blob);
    const st = H.gpu3dPipelineStatus(6), base = made.now;
    const deep = H.gpu3dPassRun(2, 64, 64, TGT_DEPTH, encPass({ clearColor: [1, 0, 0, 1], clearDepth: 0.5 }));
    const ran = H.gpu3dPassRun(1, 64, 64, 0, encPass({ clearColor: [0, 0, 1, 1], draws: [{ pipe: 6, vbs: [1], count: 6, inst: 1, textures: [[0, 0, LAYER_DEPTH_TEX + 2, 1]] }] }));
    const err = H.gpu3dLastError(), variants = made.now - base;
    f.remove();
    return { name: 'aside_shot_variant_at_once', ok: kind === 'webgpu' && st === 1 && deep === 1 && ran === 1 && err === 0 && variants === 1 && made.aside === 0,
      detail: { kind, st, base, deep, ran, err, variants, aside: made.aside } };
  }

  (async () => {
    const capChecks = [];
    const safeRun = async (mode, fn) => {
      try { return await fn(); }
      catch (e) { return { mode, fatal: String(e && e.stack || e), checks: [], capChecks: [], logs: [], errors: [String(e)] }; }
    };
    const safeAside = async (kind) => {
      try { return await runAsideGate(kind); }
      catch (e) { return [{ name: 'aside_' + kind, ok: false, detail: { err: String(e && e.stack || e) } }]; }
    };
    let resolveWgpuFirstFrame;
    const wgpuFirstFrame = new Promise((r) => { resolveWgpuFirstFrame = r; });
    const [wgpuLane, glLane] = await Promise.all([
      (async () => {
        const res = await safeRun('webgpu', () => runBackendSuite('webgpu', (compileMs) => {
          mark('${FIRST_FRAME_STEP} compile=' + compileMs + 'ms');
          resolveWgpuFirstFrame();
        })).finally(resolveWgpuFirstFrame); // (a suite that ends without a frame lets WebGL2 go too)
        // Run the 2nd WebGPU iframe (probe-reject + masked float32-filterable) right after the
        // main WebGPU suite finishes so both lanes stay balanced after wgpuFirstFrame.
        let rejCheck, nf32Check;
        try { ({ rejCheck, nf32Check } = await runWgpuRejectProbeGate()); }
        catch (e) {
          const err = String(e && e.stack || e);
          rejCheck = { name: 'wgpu_depth_resolve_cap_reject_stays_zero', ok: false, detail: { err } };
          nf32Check = { name: 'wgpu_no_float32_filterable_rgba32f_nearest', ok: false, detail: { err } };
        }
        return { res, rejCheck, nf32Check, aside: await safeAside('webgpu') };
      })(),
      (async () => {
        // Spawn WebGL2 only after the first WebGPU frame: that frame needs two 2D pipelines the software renderer
        // compiles on the CPU, within INVAR_WEBGPU_TIMEOUT_MS, and WebGL2 runs in the same Chrome GPU process.
        await wgpuFirstFrame;
        const res = await safeRun('webgl2', () => runBackendSuite('webgl2'));
        let hfCheck;
        try { hfCheck = await runWebgl2HalfFloatGate(); }
        catch (e) { hfCheck = { name: 'webgl2_half_float_only_f16_target', ok: false, detail: { err: String(e && e.stack || e) } }; }
        let popCheck;
        try { popCheck = await runPopupGate(); }
        catch (e) { popCheck = { name: 'webgl2_popup_shows_each_pass', ok: false, detail: { err: String(e && e.stack || e) } }; }
        return { res, hfCheck, popCheck, aside: [...await safeAside('khr'), ...await safeAside('fence')] };
      })(),
    ]);
    if (wgpuLane.res.capChecks) capChecks.push(...wgpuLane.res.capChecks);
    capChecks.push(wgpuLane.rejCheck);
    capChecks.push(wgpuLane.nf32Check);
    capChecks.push(glLane.hfCheck);
    capChecks.push(glLane.popCheck);
    const results = [
      wgpuLane.res,
      glLane.res,
      { mode: 'aside', actualBackend: 'mixed', caps: 0, checks: [...wgpuLane.aside, ...glLane.aside], logs: [], errors: [] },
      { mode: 'cap-gates', actualBackend: 'mixed', caps: 0, checks: capChecks, logs: [], errors: [] },
    ];
    const ok = results.every((r) => !r.fatal && r.checks.length > 0 && r.checks.every((c) => c.ok));
    await fetch('/result', { method: 'POST', body: JSON.stringify({ ok, results }) });
  })();
})();
</script>
</body>
</html>`;

async function main() {
  const chromeBin = findChromeBinary();
  let resolveResult, rejectResult;
  const resultPromise = new Promise((res, rej) => { resolveResult = res; rejectResult = rej; });
  const tStart = Date.now();
  let lastStep = 'starting-server';
  let firstFrameMs = -1; // from the start of this script to the first WebGPU frame read back
  const stepLog = [];
  // Where the time to the first WebGPU frame went, on one line: Chrome read cold from the disk is most of it, and shows
  // in the MB read.
  const readMB0 = diskReadMB();
  let readMB = -1, pageMs = -1, initMs = -1, compileMs = -1;
  const firstFrameSaid = () => {
    const ms = (v) => (v < 0 ? 'not reached' : v + 'ms');
    if (firstFrameMs < 0) readMB = diskReadMB();
    return 'First WebGPU frame: ' + (firstFrameMs < 0 ? `none in ${Date.now() - tStart}ms` : `${firstFrameMs}ms`)
      + ` (page requested at ${ms(pageMs)}, WebGPU ready at ${ms(initMs)}, compiling ${ms(compileMs)}`
      + (readMB0 < 0 || readMB < 0 ? '' : `, ${Math.round(readMB - readMB0)}MB read from disk`) + ')';
  };

  // The host as it is, but that of the 2D pipelines it compiles ahead behind the first frame it stops after the first
  // two: SwiftShader, on the CPU, would still be compiling the rest when the last check ends, and no check draws with them.
  const AHEAD = 'st.prewarmTimer = setTimeout(step, 32);';
  const hostWebgpuSrc = fs.readFileSync(HOST_WEBGPU_JS_PATH, 'utf8');
  if (hostWebgpuSrc.split(AHEAD).length !== 2) throw new Error('Cannot locate where web/host_webgpu.js goes on compiling ahead');
  const hostWebgpuJs = hostWebgpuSrc.replace(AHEAD, '');

  const server = http.createServer((req, res) => {
    const rawUrl = req.url || '/';
    const qIdx = rawUrl.indexOf('?');
    const u = qIdx >= 0 ? rawUrl.slice(0, qIdx) : rawUrl;
    if (u === '/progress') {
      const qs = qIdx >= 0 ? new URLSearchParams(rawUrl.slice(qIdx + 1)) : null;
      const s = qs && qs.get('s');
      if (s) {
        lastStep = s;
        if (firstFrameMs < 0 && s.startsWith(FIRST_FRAME_STEP + ' ')) {
          firstFrameMs = Date.now() - tStart;
          compileMs = Number((/compile=(\d+)ms/.exec(s) || [])[1] ?? -1);
          readMB = diskReadMB();
          writeWarmFile(`first-frame ${firstFrameMs}ms`);
        }
        if (initMs < 0 && s.startsWith('webgpu:renderInitDone ')) initMs = Date.now() - tStart;
        const line = `+${Date.now() - tStart}ms ${s}`;
        stepLog.push(line);
        if (process.env.GPU3D_TRACE === '1') console.error('TRACE ' + line);
        if (stepLog.length > 40) stepLog.shift();
      }
      res.writeHead(204);
      res.end();
      return;
    }
    if (u === '/') {
      if (pageMs < 0) pageMs = Date.now() - tStart;
      res.writeHead(200, { 'content-type': 'text/html; charset=utf-8' });
      res.end(MAIN_HTML);
      return;
    }
    if (u === '/iframe') {
      res.writeHead(200, { 'content-type': 'text/html; charset=utf-8' });
      res.end(IFRAME_HTML);
      return;
    }
    if (u === '/iframe-wrap') {
      res.writeHead(200, { 'content-type': 'text/html; charset=utf-8' });
      res.end(IFRAME_WRAP_HTML);
      return;
    }
    if (u === '/host.js') {
      res.writeHead(200, { 'content-type': 'application/javascript; charset=utf-8' });
      res.end(fs.readFileSync(HOST_JS_PATH));
      return;
    }
    if (u === '/host_webgpu.js') {
      res.writeHead(200, { 'content-type': 'application/javascript; charset=utf-8' });
      res.end(hostWebgpuJs);
      return;
    }
    if (u === '/result' && req.method === 'POST') {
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
  const userDataDir = fs.mkdtempSync(path.join(os.tmpdir(), 'invar-gpu3d-web-'));
  const isHeadlessShell = path.basename(chromeBin).includes('headless');
  const args = [
    ...(isHeadlessShell ? [] : ['--headless=new']),
    '--enable-unsafe-webgpu',
    '--use-gl=angle',
    ...(process.platform === 'darwin'
      ? ['--use-angle=metal']
      // (SwiftShader compiles on the CPU: each WebGL2 program once, for the first draw with it, not as it is linked too)
      : ['--use-angle=swiftshader', '--enable-unsafe-swiftshader',
        '--disable-angle-features=warmUpPipelineCacheAtLink,supportsGraphicsPipelineLibrary']),
    ...(process.platform === 'linux'
      ? ['--enable-features=Vulkan', '--use-vulkan=swiftshader', '--disable-dev-shm-usage']
      : []),
    '--enable-webgl',
    '--disable-popup-blocking',
    '--ignore-gpu-blocklist',
    '--no-first-run',
    '--no-default-browser-check',
    '--disable-background-networking',
    `--user-data-dir=${userDataDir}`,
    `http://127.0.0.1:${port}/`,
  ];
  const child = spawn(chromeBin, args, { stdio: ['ignore', 'ignore', 'pipe'] });
  const stderrChunks = [];
  child.stderr.on('data', (d) => stderrChunks.push(d));
  const timeoutMs = Number(process.env.WEB_SHADER_TIMEOUT_MS || 60000);
  const timer = setTimeout(() => {
    const stderrTail = Buffer.concat(stderrChunks).toString('utf8').slice(-2000).trim();
    const msg = [
      `Timeout after ${timeoutMs}ms waiting for Chrome gpu3d test (lastStep=${lastStep})`,
      stepLog.length ? 'Recent steps:\n  ' + stepLog.slice(-15).join('\n  ') : '',
      stderrTail ? 'Chrome stderr:\n' + stderrTail : '',
    ].filter(Boolean).join('\n');
    rejectResult(new Error(msg));
  }, timeoutMs);

  let report;
  try {
    report = await resultPromise;
  } finally {
    clearTimeout(timer);
    if (firstFrameMs < 0) writeWarmFile('no-first-frame');
    // (stderr with --json, whose stdout is the report alone)
    (JSON_MODE ? console.error : console.log)(firstFrameSaid());
    try { child.kill('SIGTERM'); } catch {}
    server.close();
    try { fs.rmSync(userDataDir, { recursive: true, force: true }); } catch {}
  }
  const elapsedMs = Date.now() - tStart;

  if (JSON_MODE) {
    console.log(JSON.stringify({ ...report, firstFrameMs, elapsedMs }, null, 2));
  } else {
    for (const r of report.results) {
      console.log(`\n[${r.mode}] actualBackend=${r.actualBackend || 'error'} caps=0x${(r.caps || 0).toString(16)}`);
      if (r.fatal) console.log(`  FATAL: ${r.fatal}`);
      if (r.pipes) console.log(`  2D pipelines: ${r.pipes}`);
      for (const c of r.checks) {
        console.log(`  ${c.ok ? 'PASS' : 'FAIL'} ${c.name}${c.ok ? '' : ' ' + JSON.stringify(c.detail)}`);
      }
      if (r.logs && r.logs.length) console.log('  logs:', r.logs);
    }
    console.log(`\nElapsed: ${elapsedMs}ms`);
    if (!report.ok) {
      console.log('\nSteps:\n  ' + stepLog.join('\n  '));
      const stderrTail = Buffer.concat(stderrChunks).toString('utf8').slice(-2000).trim();
      if (stderrTail) console.log('\nChrome stderr:\n' + stderrTail);
    }
  }
  process.exit(report.ok ? 0 : 1);
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
