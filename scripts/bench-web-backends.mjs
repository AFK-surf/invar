#!/usr/bin/env node
/**
 * Real-GPU hardware timer benchmark comparing WebGPU vs WebGL2 across 13 scenarios
 * (2880x1800 @ 2x and 3840x2160 @ 2x, real rAF cadence, 1.8s window, >= 3 interleaved rounds).
 *
 * Hardware GPU timers (never substituted with wall-clock time):
 *   - WebGPU: timestamp-query (GPUQuerySet + render pass timestampWrites + resolveQuerySet)
 *   - WebGL2: EXT_disjoint_timer_query_webgl2 (TIME_ELAPSED_EXT)
 *
 * Usage:
 *   node scripts/bench-web-backends.mjs [--rounds=3] [--window-ms=1800] [--json]
 *   CHROME_BIN=/path/to/chrome-headless-shell node scripts/bench-web-backends.mjs
 */

import fs from 'node:fs';
import http from 'node:http';
import os from 'node:os';
import path from 'node:path';
import zlib from 'node:zlib';
import { spawn, spawnSync } from 'node:child_process';
import { fileURLToPath } from 'node:url';

const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
const REPO_ROOT = path.resolve(__dirname, '..');
const HOST_JS_PATH = path.join(REPO_ROOT, 'web', 'host.js');
const HOST_WEBGPU_JS_PATH = path.join(REPO_ROOT, 'web', 'host_webgpu.js');

const JSON_MODE = process.argv.includes('--json');
const GPU_DRIVEN_OFF = process.env.INVAR_BENCH_GPU_DRIVEN === '0';
function argNum(prefix, def) {
  const hit = process.argv.find((a) => a.startsWith(prefix + '='));
  if (!hit) return def;
  const v = Number(hit.slice(prefix.length + 1));
  return Number.isFinite(v) && v > 0 ? v : def;
}
const ROUNDS = Math.max(1, Math.round(argNum('--rounds', 3)));
const WINDOW_MS = Math.round(argNum('--window-ms', 1800));
const FILTER = (() => {
  const hit = process.argv.find((a) => a.startsWith('--filter='));
  return hit ? hit.slice('--filter='.length) : '';
})();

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
  return null;
}

function buildIframeHtml() {
  return `<!doctype html><html><body style="margin:0;overflow:hidden;background:#000">
<canvas id="c" style="width:100vw;height:100vh;display:block"></canvas>
<script>
  Object.defineProperty(window, 'devicePixelRatio', { value: 2, configurable: true });
  window.__bench = {
    drawCalls: 0,
    allDrawCalls: 0,
    computeDispatches: 0,
    allComputeDispatches: 0,
    bundleExecs: 0,
    allBundleExecs: 0,
    bundleDrawCounts: new WeakMap(),
    adRafCount: 0,
    gpuDevice: null,
    glCtx: null,
    glTimerExt: null,
    wgpuHasTimestamp: false,
    // Per-frame WebGPU timestamp collection
    wgpuQuerySet: null,
    wgpuResolveBuf: null,
    wgpuReadRing: [],
    wgpuReadIdx: 0,
    wgpuPassPairs: 0,
    wgpuMaxPairs: 512,
    wgpuPendingReads: [],
    _submittedSlots: [],
    gpuSamplesMs: [],
    gpuSpanSamplesMs: [],
    glPendingQueries: [],
    glDisjoint: false,
    glUncollectedQueries: 0,
    glInvalidQueries: 0,
    droppedTimerSlots: 0,
    timerMapFailures: 0,
    emptyTimerIntervals: 0,
    timerSubmits: 0,
    truncatedEncoders: 0,
    shiftedBlits: 0,
    shiftedCopies: 0,
    uncapturedErrors: 0,
    collecting: false,
    flushPendingTs() {
      while (this._submittedSlots.length > 0) {
        const slot = this._submittedSlots.shift();
        const cnt = slot._pendingCount;
        const p = slot.buf.mapAsync(GPUMapMode.READ).then(() => {
          const u64 = new BigUint64Array(slot.buf.getMappedRange(0, cnt * 8));
          // Merge overlapping TBDR render-pass intervals (GPU Union) + track full span [min(s)..max(e)].
          const intervals = [];
          let minS = null, maxE = null;
          for (let i = 0; i < cnt; i += 2) {
            const s = u64[i], e = u64[i + 1];
            if (e > s) {
              intervals.push([s, e]);
              if (minS === null || s < minS) minS = s;
              if (maxE === null || e > maxE) maxE = e;
            }
          }
          slot.buf.unmap();
          slot.busy = false;
          if (intervals.length === 0) {
            this.emptyTimerIntervals++;
            return;
          }
          intervals.sort((a, b) => (a[0] < b[0] ? -1 : a[0] > b[0] ? 1 : (a[1] < b[1] ? -1 : 1)));
          let unionNs = 0n;
          let curS = intervals[0][0], curE = intervals[0][1];
          for (let i = 1; i < intervals.length; i++) {
            const [ns, ne] = intervals[i];
            if (ns <= curE) {
              if (ne > curE) curE = ne;
            } else {
              unionNs += (curE - curS);
              curS = ns; curE = ne;
            }
          }
          unionNs += (curE - curS);
          this.gpuSamplesMs.push(Number(unionNs) / 1e6);
          this.gpuSpanSamplesMs.push(minS !== null && maxE !== null ? Number(maxE - minS) / 1e6 : 0);
        }, () => {
          this.timerMapFailures++;
          slot.busy = false;
        });
        this.wgpuPendingReads.push(p);
      }
    },
  };

  // Count host-initiated rAFs (adRaf / internal wakeups) vs benchmark driver rAFs
  const origRaf = window.requestAnimationFrame.bind(window);
  window.__driverRaf = origRaf;
  window.requestAnimationFrame = (cb) => {
    if (window.__bench.collecting) window.__bench.adRafCount++;
    return origRaf(cb);
  };

  // Wrap WebGL2 getContext for EXT_disjoint_timer_query_webgl2 + draw call counting
  const origGetCtx = HTMLCanvasElement.prototype.getContext;
  HTMLCanvasElement.prototype.getContext = function(type, opts) {
    const ctx = origGetCtx.call(this, type, opts);
    if (type === 'webgl2' && ctx && !ctx.__benchWrapped) {
      ctx.__benchWrapped = true;
      window.__bench.glCtx = ctx;
      window.__bench.glTimerExt = ctx.getExtension('EXT_disjoint_timer_query_webgl2');
      for (const fn of ['drawArrays', 'drawArraysInstanced', 'drawElements', 'drawElementsInstanced']) {
        const orig = ctx[fn].bind(ctx);
        ctx[fn] = (...a) => {
          window.__bench.allDrawCalls++;
          if (window.__bench.collecting) window.__bench.drawCalls++;
          return orig(...a);
        };
      }
      if (typeof ctx.blitFramebuffer === 'function') {
        const origBlit = ctx.blitFramebuffer.bind(ctx);
        ctx.blitFramebuffer = (sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, mask, filter) => {
          if (sx0 !== dx0 || sy0 !== dy0) window.__bench.shiftedBlits++;
          return origBlit(sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, mask, filter);
        };
      }
    }
    return ctx;
  };

  // Wrap WebGPU adapter/device for timestamp-query + draw call counting
  if (navigator.gpu && navigator.gpu.requestAdapter) {
    const origReq = navigator.gpu.requestAdapter.bind(navigator.gpu);
    navigator.gpu.requestAdapter = async (...a) => {
      const ad = await origReq(...a);
      if (ad && !ad.__benchWrapped) {
        ad.__benchWrapped = true;
        const origDev = ad.requestDevice.bind(ad);
        ad.requestDevice = async (desc) => {
          const hasTs = !!(ad.features && ad.features.has('timestamp-query'));
          const nextDesc = desc ? { ...desc } : {};
          if (hasTs) {
            const feats = Array.isArray(nextDesc.requiredFeatures) ? nextDesc.requiredFeatures.slice() : [];
            if (!feats.includes('timestamp-query')) feats.push('timestamp-query');
            nextDesc.requiredFeatures = feats;
          }
          const dev = await origDev(nextDesc);
          const B = window.__bench;
          B.gpuDevice = dev;
          if (typeof dev.addEventListener === 'function') {
            dev.addEventListener('uncapturederror', () => { B.uncapturedErrors++; });
          }
          B.wgpuHasTimestamp = !!(dev.features && dev.features.has('timestamp-query'));
          if (B.wgpuHasTimestamp) {
            const slots = B.wgpuMaxPairs * 2;
            B.wgpuQuerySet = dev.createQuerySet({ type: 'timestamp', count: slots });
            B.wgpuResolveBuf = dev.createBuffer({
              size: slots * 8,
              usage: GPUBufferUsage.QUERY_RESOLVE | GPUBufferUsage.COPY_SRC,
            });
            B.wgpuReadRing = Array.from({ length: 16 }, () => ({
              buf: dev.createBuffer({ size: slots * 8, usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ }),
              busy: false,
            }));
          }
          if (typeof dev.createRenderBundleEncoder === 'function') {
            const origRbe = dev.createRenderBundleEncoder.bind(dev);
            dev.createRenderBundleEncoder = (...ra) => {
              const rbe = origRbe(...ra);
              let recordedDraws = 0;
              if (typeof rbe.draw === 'function') {
                const oD = rbe.draw.bind(rbe);
                rbe.draw = (...pa) => { recordedDraws++; return oD(...pa); };
              }
              if (typeof rbe.drawIndexed === 'function') {
                const oDI = rbe.drawIndexed.bind(rbe);
                rbe.drawIndexed = (...pa) => { recordedDraws++; return oDI(...pa); };
              }
              if (typeof rbe.drawIndirect === 'function') {
                const oDInd = rbe.drawIndirect.bind(rbe);
                rbe.drawIndirect = (...pa) => { recordedDraws++; return oDInd(...pa); };
              }
              if (typeof rbe.drawIndexedIndirect === 'function') {
                const oDIInd = rbe.drawIndexedIndirect.bind(rbe);
                rbe.drawIndexedIndirect = (...pa) => { recordedDraws++; return oDIInd(...pa); };
              }
              const oFin = rbe.finish.bind(rbe);
              rbe.finish = (...fa) => {
                const bundle = oFin(...fa);
                if (bundle && typeof bundle === 'object') B.bundleDrawCounts.set(bundle, recordedDraws);
                return bundle;
              };
              return rbe;
            };
          }
          const origEnc = dev.createCommandEncoder.bind(dev);
          dev.createCommandEncoder = (...ea) => {
            const enc = origEnc(...ea);
            let encPairs = 0;
            let encTotalPasses = 0;
            const origRP = enc.beginRenderPass.bind(enc);
            enc.beginRenderPass = (rpDesc) => {
              let useDesc = rpDesc;
              if (B.collecting && B.wgpuHasTimestamp && B.wgpuQuerySet) {
                encTotalPasses++;
                if (encPairs < B.wgpuMaxPairs) {
                  const base = encPairs * 2;
                  encPairs++;
                  useDesc = {
                    ...rpDesc,
                    timestampWrites: {
                      querySet: B.wgpuQuerySet,
                      beginningOfPassWriteIndex: base,
                      endOfPassWriteIndex: base + 1,
                    },
                  };
                }
              }
              const pass = origRP(useDesc);
              let passScissor = null;
              const oSc = pass.setScissorRect.bind(pass);
              pass.setScissorRect = (x, y, w, h) => { passScissor = [x, y, w, h]; return oSc(x, y, w, h); };
              const oD = pass.draw.bind(pass);
              pass.draw = (...pa) => {
                B.allDrawCalls++;
                if (B.collecting) B.drawCalls++;
                if (pa[0] === 3 && (pa[1] === undefined || pa[1] === 1) && passScissor && (passScissor[0] > 0 || passScissor[1] > 0)) {
                  B.shiftedCopies++;
                }
                return oD(...pa);
              };
              const oDI = pass.drawIndexed.bind(pass);
              pass.drawIndexed = (...pa) => { B.allDrawCalls++; if (B.collecting) B.drawCalls++; return oDI(...pa); };
              if (typeof pass.drawIndirect === 'function') {
                const oDInd = pass.drawIndirect.bind(pass);
                pass.drawIndirect = (...pa) => { B.allDrawCalls++; if (B.collecting) B.drawCalls++; return oDInd(...pa); };
              }
              if (typeof pass.executeBundles === 'function') {
                const oExB = pass.executeBundles.bind(pass);
                pass.executeBundles = (bundles) => {
                  const nB = bundles ? bundles.length : 0;
                  B.allBundleExecs += nB;
                  if (B.collecting) B.bundleExecs += nB;
                  let totalBundleDraws = 0;
                  if (bundles) {
                    for (let bi = 0; bi < bundles.length; bi++) {
                      const dCnt = B.bundleDrawCounts.get(bundles[bi]);
                      totalBundleDraws += (typeof dCnt === 'number' ? dCnt : 1);
                    }
                  }
                  B.allDrawCalls += totalBundleDraws;
                  if (B.collecting) B.drawCalls += totalBundleDraws;
                  return oExB(bundles);
                };
              }
              return pass;
            };
            const origCP = enc.beginComputePass ? enc.beginComputePass.bind(enc) : null;
            if (origCP) {
              enc.beginComputePass = (cpDesc) => {
                let useDesc = cpDesc;
                if (B.collecting && B.wgpuHasTimestamp && B.wgpuQuerySet) {
                  encTotalPasses++;
                  if (encPairs < B.wgpuMaxPairs) {
                    const base = encPairs * 2;
                    encPairs++;
                    useDesc = {
                      ...(cpDesc || {}),
                      timestampWrites: {
                        querySet: B.wgpuQuerySet,
                        beginningOfPassWriteIndex: base,
                        endOfPassWriteIndex: base + 1,
                      },
                    };
                  }
                }
                const pass = origCP(useDesc);
                const oDisp = pass.dispatchWorkgroups.bind(pass);
                pass.dispatchWorkgroups = (...pa) => {
                  B.allComputeDispatches++;
                  if (B.collecting) B.computeDispatches++;
                  return oDisp(...pa);
                };
                return pass;
              };
            }
            const origCopyT2T = enc.copyTextureToTexture.bind(enc);
            enc.copyTextureToTexture = (src, dst, size) => {
              const so = (src && src.origin) || [0, 0, 0];
              const do0 = (dst && dst.origin) || [0, 0, 0];
              const sx = Array.isArray(so) ? so[0] : (so.x || 0);
              const sy = Array.isArray(so) ? so[1] : (so.y || 0);
              const dx = Array.isArray(do0) ? do0[0] : (do0.x || 0);
              const dy = Array.isArray(do0) ? do0[1] : (do0.y || 0);
              if (sx !== dx || sy !== dy) B.shiftedCopies++;
              return origCopyT2T(src, dst, size);
            };
            const origFinish = enc.finish.bind(enc);
            enc.finish = (...fa) => {
              if (B.collecting && B.wgpuHasTimestamp && encTotalPasses > encPairs) {
                B.truncatedEncoders++;
              }
              if (B.collecting && B.wgpuHasTimestamp && encPairs > 0) {
                const count = encPairs * 2;
                const bytes = count * 8;
                let slot = null;
                for (let k = 0; k < B.wgpuReadRing.length; k++) {
                  const idx = (B.wgpuReadIdx + k) % B.wgpuReadRing.length;
                  if (!B.wgpuReadRing[idx].busy) {
                    slot = B.wgpuReadRing[idx];
                    B.wgpuReadIdx = (idx + 1) % B.wgpuReadRing.length;
                    break;
                  }
                }
                if (slot) {
                  enc.resolveQuerySet(B.wgpuQuerySet, 0, count, B.wgpuResolveBuf, 0);
                  enc.copyBufferToBuffer(B.wgpuResolveBuf, 0, slot.buf, 0, bytes);
                  slot.busy = true;
                  slot._pendingCount = count;
                  B._pendingSlotToMap = slot;
                } else {
                  B.droppedTimerSlots++;
                }
              }
              return origFinish(...fa);
            };
            return enc;
          };
          const origSubmit = dev.queue.submit.bind(dev.queue);
          dev.queue.submit = (cbs) => {
            const res = origSubmit(cbs);
            const slot = B._pendingSlotToMap;
            if (slot) {
              B._pendingSlotToMap = null;
              B.timerSubmits++;
              B._submittedSlots.push(slot);
            }
            return res;
          };
          return dev;
        };
      }
      return ad;
    };
  }
</script>
<script src="/host.js"></script>
</body></html>`;
}

function buildHarnessHtml(rounds, windowMs, filter = '') {
  return `<!doctype html><html><body><script>
(async () => {
  const INST = 64;
  const ROUNDS = ${rounds};
  const WINDOW_MS = ${windowMs};
  const FILTER = ${JSON.stringify(filter)};

  function loadIframe(src, cssW, cssH) {
    return new Promise((res, rej) => {
      const f = document.createElement('iframe');
      f.style.width = cssW + 'px';
      f.style.height = cssH + 'px';
      f.onload = () => res(f);
      f.onerror = () => rej(new Error('iframe load fail: ' + src));
      f.src = src;
      document.body.appendChild(f);
    });
  }

  function makeInst(x, y, w, h, kind) {
    const a = new Float64Array(INST);
    a[0] = x; a[1] = y; a[2] = w; a[3] = h; a[5] = kind; a[15] = 1;
    a[16] = -1e9; a[17] = -1e9; a[18] = 1e9; a[19] = 1e9;
    a[40] = -1e9; a[41] = -1e9; a[42] = 1e9; a[43] = 1e9;
    return a;
  }
  function makeRect(x, y, w, h, r, g, b, a = 1, rad = 0) {
    const o = makeInst(x, y, w, h, 0);
    o[4] = rad; o[8] = r; o[9] = g; o[10] = b; o[11] = a;
    if (rad !== 0) { o[36] = o[37] = o[38] = o[39] = rad; }
    return o;
  }
  function makeLiquid(x, y, w, h, rad, opts = {}) {
    const o = makeInst(x, y, w, h, 6);
    o[4] = rad; o[6] = opts.sat ?? 1; o[7] = opts.blur ?? 8;
    o[8] = opts.r ?? 1; o[9] = opts.g ?? 1; o[10] = opts.b ?? 1; o[11] = opts.a ?? 0.35;
    o[12] = opts.rim ?? 0.6; o[13] = opts.bevel ?? 8; o[14] = opts.adapt ?? 0; o[15] = 1;
    o[20] = opts.tid ?? -1; o[21] = opts.refract ?? 12; o[22] = opts.chroma ?? 0.04; o[23] = opts.merge ?? 0;
    o[36] = o[37] = o[38] = o[39] = rad;
    return o;
  }
  function makeFrosted(x, y, w, h, rad, opts = {}) {
    const o = makeInst(x, y, w, h, 5);
    o[4] = rad; o[6] = opts.sat ?? 1.2; o[7] = opts.blur ?? 12;
    o[8] = opts.r ?? 1; o[9] = opts.g ?? 1; o[10] = opts.b ?? 1; o[11] = opts.a ?? 0.32;
    o[15] = 1; o[20] = opts.tid ?? -1; o[22] = opts.padZ ?? 0;
    o[36] = o[37] = o[38] = o[39] = rad;
    return o;
  }
  function pack(items) {
    const buf = new Float64Array(items.length * INST);
    for (let i = 0; i < items.length; i++) buf.set(items[i], i * INST);
    return { buf, n: items.length };
  }
  function makeGrid(cssW, cssH, count, offsetY, darkMode = false) {
    const items = [];
    const cols = 12;
    const cw = cssW / cols;
    const ch = 44;
    for (let i = 0; i < count; i++) {
      const col = i % cols;
      const row = (i / cols) | 0;
      const x = col * cw + 4;
      const y = ((row * ch + offsetY) % (cssH + ch)) - ch;
      if (darkMode) {
        const bright = ((row + col) % 6 === 0);
        items.push(makeRect(x, y, cw - 8, ch - 6, bright ? 0.92 : 0.10, bright ? 0.94 : 0.11, bright ? 0.97 : 0.14, 1, 8));
      } else {
        items.push(makeRect(x, y, cw - 8, ch - 6, 0.15 + 0.7 * (col / cols), 0.25 + 0.6 * ((row % 7) / 7), 0.85 - 0.5 * (col / cols), 1, 8));
      }
    }
    return items;
  }

  // Pre-build 16 cyclic frames per scenario so H.present timing excludes all JS scene building!
  function buildScenarioBank(sc) {
    const frames = [];
    const W = sc.cssW, Hh = sc.cssH;
    const nFrames = sc.idle ? 1 : 16;
    for (let f = 0; f < nFrames; f++) {
      const oy = f * 12;
      let items;
      if (sc.type === 'solid') {
        items = makeGrid(W, Hh, 600, oy, false);
      } else if (sc.type === 'frosted') {
        items = makeGrid(W, Hh, 300, oy, false);
        const pw = (W - 120) / 2, ph = (Hh - 120) / 2;
        items.push(makeFrosted(40, 40, pw, ph, 20, { blur: 12, tid: -1 }));
        items.push(makeFrosted(80 + pw, 40, pw, ph, 20, { blur: 12, tid: -2 }));
        items.push(makeFrosted(40, 80 + ph, pw, ph, 20, { blur: 12, tid: -3 }));
        items.push(makeFrosted(80 + pw, 80 + ph, pw, ph, 20, { blur: 12, tid: -4 }));
      } else if (sc.type === 'progressive') {
        items = makeGrid(W, Hh, 300, oy, false);
        const soft = makeFrosted(0, 0, W, 160, 0, { blur: 14, padZ: -1.0, tid: -1 });
        soft[52] = 0; soft[53] = 0; soft[54] = 160; soft[55] = 160;
        items.push(soft);
      } else if (sc.type === 'liquid') {
        items = makeGrid(W, Hh, 300, oy, false);
        items.push(makeLiquid(W * 0.15, Hh * 0.15, W * 0.70, Hh * 0.70, 32, { blur: 8, a: 0.35, refract: 12, tid: -1 }));
      } else if (sc.type === 'droplet') {
        items = makeGrid(W, Hh, 300, oy, false);
        items.push(makeLiquid(W * 0.25, Hh * 0.25, W * 0.50, Hh * 0.50, 96, { blur: -64.0, a: 0.03, rim: 1.0, bevel: 14, refract: 16, chroma: 0.16, merge: -1, tid: -1 }));
      } else if (sc.type === 'merged') {
        items = makeGrid(W, Hh, 300, oy, false);
        items.push(makeLiquid(W * 0.20, Hh * 0.28, W * 0.32, Hh * 0.44, 80, { blur: 6, a: 0.25, refract: 12, merge: 28, tid: -1 }));
        items.push(makeLiquid(W * 0.48, Hh * 0.28, W * 0.32, Hh * 0.44, 80, { blur: 6, a: 0.25, refract: 12, merge: 28, tid: -1 }));
      } else if (sc.type === 'dark_adaptive') {
        items = makeGrid(W, Hh, 300, oy, true);
        items.push(makeLiquid(W * 0.18, Hh * 0.20, W * 0.64, Hh * 0.60, 28, { r: 0.08, g: 0.08, b: 0.10, a: 0.40, blur: 8, adapt: -1.0, tid: -1 }));
        const line = makeInst(W * 0.25, Hh * 0.48, W * 0.50, 8, 10);
        line[8] = 0.1; line[9] = 0.1; line[10] = 0.1; line[11] = 1;
        line[12] = W * 0.75; line[13] = Hh * 0.48 + 8; line[14] = 4; line[15] = 1;
        line[21] = W * 0.50; line[22] = Hh * 0.50; line[23] = 48;
        items.push(line);
      } else if (sc.type === 'lens_blur') {
        items = makeGrid(W, Hh, 240, oy, false);
        const pushB = makeInst(40, 40, W * 0.42, Hh - 80, 14); pushB[7] = 6.0;
        const popB = makeInst(40, 40, W * 0.42, Hh - 80, 15); popB[11] = 1.0;
        items.push(pushB, makeRect(60, 60, W * 0.42 - 40, Hh - 120, 0.9, 0.35, 0.2, 1, 20), popB);
        const lens = makeInst(W * 0.52, 60, W * 0.42, Hh - 120, 8);
        lens[4] = 32; lens[36] = lens[37] = lens[38] = lens[39] = 32;
        lens[7] = 4.0; lens[11] = 1.0; lens[12] = 2; lens[14] = 12.0; lens[15] = 1.0;
        items.push(
          lens,
          makeRect(W * 0.54, 80, W * 0.18, Hh - 160, 0.2, 0.8, 0.4, 1, 10),
          makeRect(W * 0.74, 80, W * 0.18, Hh - 160, 0.2, 0.4, 0.95, 1, 10)
        );
      } else if (sc.type === 'liquid_4k') {
        items = makeGrid(W, Hh, 320, oy, false);
        items.push(makeLiquid(80, 80, W * 0.42, Hh - 160, 32, { blur: 8, a: 0.35, refract: 12, tid: -1 }));
        items.push(makeLiquid(W * 0.52, 80, W * 0.42, Hh - 160, 32, { r: 0.08, g: 0.08, b: 0.10, a: 0.42, blur: 8, adapt: -1.0, tid: -2 }));
      } else if (sc.type === 'multi_glass_4k') {
        items = makeGrid(W, Hh, 360, oy, false);
        // 10 dynamic frosted & liquid glass cards (5x2 grid) over scrolling 4K backdrop
        const cols = 5, rows = 2;
        const padX = 28, padY = 36, gapX = 20, gapY = 24;
        const cw = (W - padX * 2 - gapX * (cols - 1)) / cols;
        const ch = (Hh - padY * 2 - gapY * (rows - 1)) / rows;
        for (let gi = 0; gi < cols * rows; gi++) {
          const col = gi % cols;
          const row = (gi / cols) | 0;
          const gx = padX + col * (cw + gapX);
          const gy = padY + row * (ch + gapY);
          if (row === 0) {
            items.push(makeFrosted(gx, gy, cw, ch, 20, { blur: 14, tid: -(gi + 1) }));
          } else {
            items.push(makeLiquid(gx, gy, cw, ch, 24, { blur: 3, a: 0.34, refract: 12, tid: -(gi + 1) }));
          }
        }
      } else if (sc.type === 'interleaved_solid_cards') {
        items = [];
        const cols = 2;
        const rows = 12;
        const cw = (W - 48) / cols;
        const ch = 78;
        const totalH = rows * (ch + 10);
        for (let i = 0; i < cols * rows; i++) {
          const col = i % cols;
          const row = (i / cols) | 0;
          const x = 16 + col * (cw + 16);
          const y = ((row * (ch + 10) + oy) % totalH) - ch * 0.5;
          // 1) kind=2 drop shadow
          const sh = makeInst(x, y + 2, cw, ch, 2);
          sh[4] = 12; sh[7] = 4; sh[8] = 0; sh[9] = 0; sh[10] = 0; sh[11] = 0.18;
          sh[36] = sh[37] = sh[38] = sh[39] = 12;
          items.push(sh);
          // 2) kind=0 rounded card body with 1pt border
          const card = makeRect(x, y, cw, ch, 0.14, 0.15, 0.18, 1, 12);
          card[6] = 1; card[12] = 0.28; card[13] = 0.30; card[14] = 0.36; card[15] = 0.9;
          items.push(card);
          // 3) kind=11 status icon (atlas mask)
          const ico = makeInst(x + 12, y + 12, 16, 16, 11);
          ico[8] = 0.35; ico[9] = 0.72; ico[10] = 0.98; ico[11] = 1;
          ico[12] = 0; ico[13] = 0; ico[14] = 16; ico[15] = 16;
          items.push(ico);
          // 4) kind=1 title glyphs (12)
          for (let g = 0; g < 12; g++) {
            const gl = makeInst(x + 36 + g * 9, y + 13, 8, 14, 1);
            gl[8] = 0.92; gl[9] = 0.94; gl[10] = 0.97; gl[11] = 1;
            gl[12] = 0; gl[13] = 0; gl[14] = 16; gl[15] = 16;
            items.push(gl);
          }
          // 5) kind=16 linear gradient status pill
          const pill = makeInst(x + cw - 96, y + 10, 84, 20, 16);
          pill[4] = 10; pill[8] = 0.22; pill[9] = 0.45; pill[10] = 0.92; pill[11] = 0.95;
          pill[12] = 0.42; pill[13] = 0.28; pill[14] = 0.88; pill[15] = 0.95;
          pill[21] = 1; pill[22] = 0;
          pill[36] = pill[37] = pill[38] = pill[39] = 10;
          items.push(pill);
          // 6) kind=1 pill label glyphs (5)
          for (let g = 0; g < 5; g++) {
            const gl = makeInst(x + cw - 84 + g * 9, y + 14, 7, 12, 1);
            gl[8] = 1; gl[9] = 1; gl[10] = 1; gl[11] = 1;
            gl[12] = 0; gl[13] = 0; gl[14] = 16; gl[15] = 16;
            items.push(gl);
          }
          // 7) kind=0 hairline divider
          items.push(makeRect(x + 12, y + 40, cw - 24, 1, 0.26, 0.28, 0.34, 0.8, 0));
          // 8) kind=1 subtitle/metadata glyphs (16)
          for (let g = 0; g < 16; g++) {
            const gl = makeInst(x + 12 + g * 8, y + 50, 7, 12, 1);
            gl[8] = 0.65; gl[9] = 0.68; gl[10] = 0.74; gl[11] = 1;
            gl[12] = 0; gl[13] = 0; gl[14] = 16; gl[15] = 16;
            items.push(gl);
          }
        }
      } else if (sc.type === 'large_retained_20k' || sc.type === 'large_retained_50k') {
        const totalNodes = sc.type === 'large_retained_50k' ? 50000 : 20000;
        const visRatio = sc.type === 'large_retained_50k' ? 0.04 : 0.10;
        const shadowCount = Math.floor(totalNodes * 0.10);
        const mainCount = totalNodes - shadowCount;
        const visShadows = Math.floor(shadowCount * visRatio);
        const visMain = Math.floor(mainCount * visRatio);
        items = [];
        // Retained UI canvas/table/kanban:
        //   Layer 1: drop shadows (kind=2, ~10% of total, 90%/96% offscreen)
        //   Layer 2: interleaved rounded bordered cards (kind=0), glyphs (kind=1), and gradient badges (kind=16)
        // Per-frame local hover/highlight updates only 2 visible nodes.
        const cols = 20;
        const cw = (W - 40) / cols;
        const ch = 26;
        const visRows = Math.max(1, Math.floor((Hh - 40) / ch));
        for (let i = 0; i < shadowCount; i++) {
          const isVis = i < visShadows;
          const col = i % cols;
          const row = (i / cols) | 0;
          const x = 20 + col * cw;
          const y = isVis ? (20 + (row % visRows) * ch) : (Hh + 200 + row * ch);
          const sh = makeInst(x + 2, y + 4, cw - 6, ch - 4, 2);
          sh[4] = 6; sh[7] = 3; sh[8] = 0; sh[9] = 0; sh[10] = 0; sh[11] = 0.16;
          sh[36] = sh[37] = sh[38] = sh[39] = 6;
          items.push(sh);
        }
        const hovA = (f * 7) % visMain;
        const hovB = (f * 7 + 1) % visMain;
        for (let i = 0; i < mainCount; i++) {
          const isVis = i < visMain;
          const col = i % cols;
          const row = (i / cols) | 0;
          const x = 20 + col * cw;
          const y = isVis ? (20 + (row % visRows) * ch) : (Hh + 200 + row * ch);
          const hovered = isVis && (i === hovA || i === hovB);
          const m = i % 3;
          if (m === 0) {
            const card = makeRect(x + 2, y + 2, cw - 6, ch - 4, hovered ? 0.28 : 0.14, hovered ? 0.48 : 0.16, hovered ? 0.92 : 0.20, 1, 6);
            card[6] = 1; card[12] = 0.30; card[13] = 0.34; card[14] = 0.42; card[15] = 0.9;
            items.push(card);
          } else if (m === 1) {
            const gl = makeInst(x + 8, y + 6, 8, 12, 1);
            gl[8] = hovered ? 1.0 : 0.90; gl[9] = hovered ? 0.98 : 0.92; gl[10] = hovered ? 0.45 : 0.96; gl[11] = 1;
            gl[12] = 0; gl[13] = 0; gl[14] = 16; gl[15] = 16;
            items.push(gl);
          } else {
            const badge = makeInst(x + 22, y + 6, Math.max(8, cw - 30), ch - 12, 16);
            badge[4] = 4; badge[8] = hovered ? 0.95 : 0.22; badge[9] = hovered ? 0.45 : 0.42; badge[10] = hovered ? 0.22 : 0.85; badge[11] = 1;
            badge[12] = 0.40; badge[13] = 0.28; badge[14] = 0.88; badge[15] = 1;
            badge[21] = 1; badge[22] = 0;
            badge[36] = badge[37] = badge[38] = badge[39] = 4;
            items.push(badge);
          }
        }
      }
      frames.push(pack(items));
    }
    return frames;
  }

  const scenarios = [
    { name: 'S01_solid_idle_2880',              cssW: 1440, cssH: 900,  dpr: 2, type: 'solid',         idle: true,  scrollShift: false },
    { name: 'S02_solid_scroll_2880',            cssW: 1440, cssH: 900,  dpr: 2, type: 'solid',         idle: false, scrollShift: true  },
    { name: 'S03_frosted_idle_2880',            cssW: 1440, cssH: 900,  dpr: 2, type: 'frosted',       idle: true,  scrollShift: false },
    { name: 'S04_frosted_scroll_2880',          cssW: 1440, cssH: 900,  dpr: 2, type: 'frosted',       idle: false, scrollShift: false },
    { name: 'S05_progressive_soft_scroll_2880', cssW: 1440, cssH: 900,  dpr: 2, type: 'progressive',   idle: false, scrollShift: false },
    { name: 'S06_liquid_idle_2880',             cssW: 1440, cssH: 900,  dpr: 2, type: 'liquid',        idle: true,  scrollShift: false },
    { name: 'S07_liquid_scroll_2880',           cssW: 1440, cssH: 900,  dpr: 2, type: 'liquid',        idle: false, scrollShift: false },
    { name: 'S08_liquid_droplet_scroll_2880',   cssW: 1440, cssH: 900,  dpr: 2, type: 'droplet',       idle: false, scrollShift: false },
    { name: 'S09_liquid_merged_scroll_2880',    cssW: 1440, cssH: 900,  dpr: 2, type: 'merged',        idle: false, scrollShift: false },
    { name: 'S10_dark_adaptive_scroll_2880',    cssW: 1440, cssH: 900,  dpr: 2, type: 'dark_adaptive', idle: false, scrollShift: false },
    { name: 'S11_lens_and_blur_layer_2880',     cssW: 1440, cssH: 900,  dpr: 2, type: 'lens_blur',     idle: false, scrollShift: false },
    { name: 'S12_frosted_scroll_4K_3840',       cssW: 1920, cssH: 1080, dpr: 2, type: 'frosted',       idle: false, scrollShift: false },
    { name: 'S13_liquid_scroll_4K_3840',        cssW: 1920, cssH: 1080, dpr: 2, type: 'liquid_4k',     idle: false, scrollShift: false },
    { name: 'S14_interleaved_solid_cards_2880', cssW: 1440, cssH: 900,  dpr: 2, type: 'interleaved_solid_cards', idle: false, scrollShift: false, needsAtlas: true },
    { name: 'S15_multi_glass_blur_4K',          cssW: 1920, cssH: 1080, dpr: 2, type: 'multi_glass_4k', idle: false, scrollShift: false },
    { name: 'S16_large_retained_canvas_20k',    cssW: 1440, cssH: 900,  dpr: 2, type: 'large_retained_20k', idle: false, scrollShift: false, needsAtlas: true, largeRetained: true },
    { name: 'S17_large_retained_canvas_50k',    cssW: 1440, cssH: 900,  dpr: 2, type: 'large_retained_50k', idle: false, scrollShift: false, needsAtlas: true, largeRetained: true },
  ].filter((sc) => !FILTER || sc.name.includes(FILTER));

  // Pre-build all scenario frame banks before any timing starts
  for (const sc of scenarios) sc.bank = buildScenarioBank(sc);

  function pct(arr, p) {
    if (!arr.length) return null;
    const s = arr.slice().sort((a, b) => a - b);
    return s[Math.min(s.length - 1, Math.floor(s.length * p))];
  }
  function mean(arr) {
    if (!arr.length) return null;
    let s = 0; for (const v of arr) s += v;
    return s / arr.length;
  }

  function cmpRgba(a, b) {
    if (!a || !b || a.length !== b.length) return { diffPixels: -1, maxDiff: 255 };
    let diffPixels = 0, maxDiff = 0;
    for (let i = 0; i < a.length; i += 4) {
      const d = Math.max(Math.abs(a[i] - b[i]), Math.abs(a[i + 1] - b[i + 1]), Math.abs(a[i + 2] - b[i + 2]), Math.abs(a[i + 3] - b[i + 3]));
      if (d > 0) diffPixels++;
      if (d > maxDiff) maxDiff = d;
    }
    return { diffPixels, maxDiff };
  }

  async function verifyScrollShiftParity(backendKind, sc) {
    const f = await loadIframe('/iframe?INVAR_WEB_BACKEND=' + backendKind, sc.cssW, sc.cssH);
    const w = f.contentWindow;
    const H = w.__mbhost;
    const B = w.__bench;
    const isGpu = backendKind === 'webgpu';
    if (isGpu) await H.renderInitAsync(sc.cssW, sc.cssH, sc.dpr);
    else H.renderInit(sc.cssW, sc.cssH, sc.dpr);
    const fr0 = sc.bank[0], fr1 = sc.bank[1], frLast = sc.bank[sc.bank.length - 1];
    // Warm up full frame + 16x16 partial frame (matching timed window warmup so GL allocates valid cv and enters real scrollShift copy path)
    for (let k = 0; k < 40; k++) {
      H.renderDirty(0, 0, -1, -1);
      if (H.present(fr0.buf, fr0.n, 0.08, 0.09, 0.11) !== 'deferred') {
        H.renderDirty(0, 0, 16, 16);
        H.present(fr0.buf, fr0.n, 0.08, 0.09, 0.11);
        break;
      }
      await new Promise((r) => setTimeout(r, 15));
    }
    B.shiftedBlits = 0;
    B.shiftedCopies = 0;
    H.renderScrollShift(0, 0, sc.cssW, sc.cssH, 0, 12 * sc.dpr);
    H.renderDirty(0, 0, sc.cssW, 12);
    H.present(fr1.buf, fr1.n, 0.08, 0.09, 0.11);
    const shiftedOps = isGpu ? B.shiftedCopies : B.shiftedBlits;
    const shiftPx = isGpu ? (await H.renderPixelsAsync()).px : H.renderPixels().px;
    // Cold full redraw of frame 1
    H.renderDirty(0, 0, -1, -1);
    H.present(fr1.buf, fr1.n, 0.08, 0.09, 0.11);
    const fullPx = isGpu ? (await H.renderPixelsAsync()).px : H.renderPixels().px;
    const cmp = cmpRgba(shiftPx, fullPx);
    // Wrap-around check: frame 15 -> full redraw frame 0
    H.renderDirty(0, 0, -1, -1);
    H.present(frLast.buf, frLast.n, 0.08, 0.09, 0.11);
    H.renderDirty(0, 0, -1, -1);
    H.present(fr0.buf, fr0.n, 0.08, 0.09, 0.11);
    const wrapPx = isGpu ? (await H.renderPixelsAsync()).px : H.renderPixels().px;
    H.renderDirty(0, 0, -1, -1);
    H.present(fr0.buf, fr0.n, 0.08, 0.09, 0.11);
    const ref0Px = isGpu ? (await H.renderPixelsAsync()).px : H.renderPixels().px;
    const wrapCmp = cmpRgba(wrapPx, ref0Px);
    const ok = H.backendKind() === backendKind && shiftedOps > 0 && cmp.diffPixels === 0 && wrapCmp.diffPixels === 0;
    H.stop();
    f.remove();
    return { ok, backend: H.backendKind(), shiftedOps, ...cmp, wrapDiffPixels: wrapCmp.diffPixels };
  }

  function drainGlQueries(B, finalDrain = false) {
    const gl = B.glCtx, ext = B.glTimerExt;
    if (!gl || !ext) return;
    while (B.glPendingQueries.length > 0) {
      const q = B.glPendingQueries[0];
      if (!gl.getQueryParameter(q, gl.QUERY_RESULT_AVAILABLE)) break;
      B.glPendingQueries.shift();
      const disjoint = gl.getParameter(ext.GPU_DISJOINT_EXT);
      const ns = gl.getQueryParameter(q, gl.QUERY_RESULT);
      gl.deleteQuery(q);
      if (disjoint) B.glDisjoint = true;
      else if (ns > 0) B.gpuSamplesMs.push(ns / 1e6);
      else B.glInvalidQueries++;
    }
    if (finalDrain && B.glPendingQueries.length > 0) {
      B.glUncollectedQueries += B.glPendingQueries.length;
      while (B.glPendingQueries.length > 0) {
        const q = B.glPendingQueries.shift();
        try { gl.deleteQuery(q); } catch {}
      }
    }
  }

  async function runScenarioWindow(backendKind, sc) {
    const gpuExtra = (backendKind === 'webgpu' && ${JSON.stringify(GPU_DRIVEN_OFF)}) ? '&INVAR_WEB_GPU_DRIVEN=0' : '';
    const f = await loadIframe('/iframe?INVAR_WEB_BACKEND=' + backendKind + gpuExtra, sc.cssW, sc.cssH);
    const w = f.contentWindow;
    const H = w.__mbhost;
    const B = w.__bench;
    const isGpu = backendKind === 'webgpu';
    H.run('bench', () => {}, () => {}, () => {}, () => {}, () => {});
    await H.ready;
    if (sc.needsAtlas) {
      const solid16 = new Uint8Array(16 * 16 * 4);
      for (let pi = 0; pi < 16 * 16; pi++) {
        solid16[pi * 4 + 0] = 255; solid16[pi * 4 + 1] = 255; solid16[pi * 4 + 2] = 255; solid16[pi * 4 + 3] = 220;
      }
      H.atlasPut(0, 0, 16, 16, solid16);
    }
    const backendBefore = H.backendKind();
    const renderer = H.backendInfo().renderer;
    const hasGpuTimer = isGpu ? B.wgpuHasTimestamp : !!B.glTimerExt;

    // Warm up lazy pipelines & canvas cache outside the timed window
    for (let k = 0; k < 40; k++) {
      const fr = sc.bank[0];
      H.renderDirty(0, 0, -1, -1);
      const st = H.present(fr.buf, fr.n, 0.08, 0.09, 0.11);
      if (st !== 'deferred') {
        if (sc.scrollShift || sc.idle) {
          H.renderDirty(0, 0, sc.idle ? 0 : 16, sc.idle ? 0 : 16);
          H.present(fr.buf, fr.n, 0.08, 0.09, 0.11);
        }
        if (isGpu && sc.largeRetained) {
          for (let w = 0; w < 4; w++) {
            await new Promise((r) => setTimeout(r, 25));
            H.renderDirty(0, 0, -1, -1);
            H.present(fr.buf, fr.n, 0.08, 0.09, 0.11);
          }
        }
        break;
      }
      await new Promise((r) => setTimeout(r, 15));
    }
    if (isGpu && B.gpuDevice) await B.gpuDevice.queue.onSubmittedWorkDone();
    else if (!isGpu && B.glCtx) B.glCtx.finish();

    // Reset counters and run real rAF window (WINDOW_MS)
    B.drawCalls = 0;
    B.computeDispatches = 0;
    B.bundleExecs = 0;
    B.adRafCount = 0;
    B.gpuSamplesMs = [];
    B.gpuSpanSamplesMs = [];
    B.wgpuPendingReads = [];
    B._submittedSlots = [];
    B.glPendingQueries = [];
    B.glDisjoint = false;
    B.glUncollectedQueries = 0;
    B.glInvalidQueries = 0;
    B.droppedTimerSlots = 0;
    B.timerMapFailures = 0;
    B.emptyTimerIntervals = 0;
    B.timerSubmits = 0;
    B.truncatedEncoders = 0;
    B.uncapturedErrors = 0;
    B.collecting = true;

    await fetch('/ioreg-start', { method: 'POST' });
    const cpuSubmitMs = [];
    let deliveredFrames = 0;
    let submittedFrames = 0;
    let quietFrames = 0;
    let frameIdx = 0;
    const tWinStart = performance.now();

    await new Promise((resolve) => {
      const tick = () => {
        const now = performance.now();
        if (now - tWinStart >= WINDOW_MS && deliveredFrames >= 5) {
          resolve();
          return;
        }
        const bankPos = frameIdx % sc.bank.length;
        const fr = sc.bank[bankPos];
        frameIdx++;
        if (sc.idle) {
          // Quiet dirty frame: nothing changed
          H.renderDirty(0, 0, 0, 0);
        } else if (sc.scrollShift) {
          if (bankPos === 0) {
            H.renderDirty(0, 0, -1, -1);
          } else {
            H.renderScrollShift(0, 0, sc.cssW, sc.cssH, 0, 12 * sc.dpr);
            H.renderDirty(0, 0, sc.cssW, 12);
          }
        } else {
          H.renderDirty(0, 0, -1, -1);
        }

        let glQ = null;
        if (!isGpu && B.glCtx && B.glTimerExt) {
          drainGlQueries(B);
          glQ = B.glCtx.createQuery();
          B.glCtx.beginQuery(B.glTimerExt.TIME_ELAPSED_EXT, glQ);
        }
        const drawsBefore = B.drawCalls;
        const t0 = performance.now();
        const st = H.present(fr.buf, fr.n, 0.08, 0.09, 0.11);
        const dt = performance.now() - t0;
        if (isGpu) B.flushPendingTs();
        if (glQ) {
          B.glCtx.endQuery(B.glTimerExt.TIME_ELAPSED_EXT);
          B.glPendingQueries.push(glQ);
        }
        const isQuiet = st === 'quiet' || (!isGpu && st !== 'deferred' && st !== 'fallback' && B.drawCalls === drawsBefore);
        if (isQuiet) {
          quietFrames++;
          deliveredFrames++;
          cpuSubmitMs.push(dt);
        } else if (st !== 'deferred' && st !== 'fallback') {
          submittedFrames++;
          deliveredFrames++;
          cpuSubmitMs.push(dt);
        }
        w.__driverRaf(tick);
      };
      w.__driverRaf(tick);
    });

    const backendAfterWindow = H.backendKind();
    const devGpuRes = await (await fetch('/ioreg-stop', { method: 'POST' })).json();
    B.collecting = false;
    const px1 = new Uint8Array(4);
    if (isGpu && B.gpuDevice) {
      B.flushPendingTs();
      await B.gpuDevice.queue.onSubmittedWorkDone();
      await Promise.all(B.wgpuPendingReads);
    } else if (!isGpu && B.glCtx && B.glTimerExt) {
      B.glCtx.readPixels(0, 0, 1, 1, B.glCtx.RGBA, B.glCtx.UNSIGNED_BYTE, px1);
      drainGlQueries(B, true);
    }

    // 30-frame continuous batch throughput (single true GPU sync at end: onSubmittedWorkDone vs 1x1 gl.readPixels)
    const BATCH_N = 30;
    let batchFailed = false;
    let batchSubmitted = 0;
    let batchQuiet = 0;
    const tBatch0 = performance.now();
    for (let bi = 0; bi < BATCH_N; bi++) {
      const bankPos = bi % sc.bank.length;
      const fr = sc.bank[bankPos];
      if (sc.idle) H.renderDirty(0, 0, 0, 0);
      else if (sc.scrollShift) {
        if (bankPos === 0) H.renderDirty(0, 0, -1, -1);
        else {
          H.renderScrollShift(0, 0, sc.cssW, sc.cssH, 0, 12 * sc.dpr);
          H.renderDirty(0, 0, sc.cssW, 12);
        }
      } else H.renderDirty(0, 0, -1, -1);
      const bDrawsBefore = B.allDrawCalls;
      const bst = H.present(fr.buf, fr.n, 0.08, 0.09, 0.11);
      const bQuiet = bst === 'quiet' || (!isGpu && bst !== 'deferred' && bst !== 'fallback' && B.allDrawCalls === bDrawsBefore);
      if (bst === 'fallback' || bst === 'deferred') batchFailed = true;
      else if (bQuiet) batchQuiet++;
      else batchSubmitted++;
    }
    if (isGpu && B.gpuDevice) {
      await B.gpuDevice.queue.onSubmittedWorkDone();
    } else if (!isGpu && B.glCtx) {
      B.glCtx.readPixels(0, 0, 1, 1, B.glCtx.RGBA, B.glCtx.UNSIGNED_BYTE, px1);
    }
    const rawBatchMsPerFrame = (performance.now() - tBatch0) / BATCH_N;
    const backendAfterBatch = H.backendKind();

    const backendOk = backendBefore === backendKind && backendAfterWindow === backendKind && backendAfterBatch === backendKind;
    const errorsOk = B.uncapturedErrors === 0;
    const invalidReasons = [];
    if (!backendOk) invalidReasons.push('backend-mismatch');
    if (!errorsOk) invalidReasons.push('uncaptured-error');
    if (sc.idle) {
      if (!(quietFrames > 0 && submittedFrames === 0)) invalidReasons.push('idle-not-quiet');
      if (!(batchQuiet === BATCH_N && batchSubmitted === 0 && !batchFailed)) invalidReasons.push('idle-batch-not-quiet');
    } else {
      if (!(submittedFrames > 0)) invalidReasons.push('no-submitted-frames');
      if (B.timerMapFailures > 0) invalidReasons.push('timer-map-failure');
      if (B.emptyTimerIntervals > 0) invalidReasons.push('empty-timer-intervals');
      if (B.droppedTimerSlots > 0) invalidReasons.push('dropped-timer-slots');
      if (B.truncatedEncoders > 0) invalidReasons.push('wgpu-timer-truncated');
      if (B.glDisjoint) invalidReasons.push('gl-disjoint');
      if (B.glUncollectedQueries > 0) invalidReasons.push('gl-uncollected-queries');
      if (B.glInvalidQueries > 0) invalidReasons.push('gl-invalid-queries');
      if (hasGpuTimer) {
        if (isGpu && (B.gpuSamplesMs.length < submittedFrames || B.gpuSamplesMs.length !== B.timerSubmits)) {
          invalidReasons.push('wgpu-missing-samples');
        }
        if (!isGpu && B.gpuSamplesMs.length < submittedFrames) {
          invalidReasons.push('gl-missing-samples');
        }
      }
      if (!(batchSubmitted === BATCH_N && batchQuiet === 0 && !batchFailed)) invalidReasons.push('batch-incomplete');
    }
    const valid = invalidReasons.length === 0;
    const gpuTotalMs = valid
      ? (hasGpuTimer && B.gpuSamplesMs.length ? B.gpuSamplesMs.reduce((a, b) => a + b, 0) : (sc.idle ? 0 : null))
      : null;
    const out = {
      expectedBackend: backendKind,
      backendBefore,
      backendAfterWindow,
      backendAfterBatch,
      actualBackend: backendAfterBatch,
      renderer,
      timerScope: isGpu ? 'wgpu-renderpass-union' : 'webgl2-time-elapsed-present',
      hasGpuTimer,
      valid,
      invalidReasons,
      deliveredFrames,
      submittedFrames,
      quietFrames,
      batchSubmitted,
      batchQuiet,
      adRafCount: B.adRafCount,
      drawsPerFrame: deliveredFrames > 0 ? B.drawCalls / deliveredFrames : 0,
      computeDispatchesPerFrame: deliveredFrames > 0 ? B.computeDispatches / deliveredFrames : 0,
      bundleExecsPerFrame: deliveredFrames > 0 ? B.bundleExecs / deliveredFrames : 0,
      cpuP50: valid ? pct(cpuSubmitMs, 0.50) : null,
      cpuP95: valid ? pct(cpuSubmitMs, 0.95) : null,
      batchMsPerFrame: valid ? rawBatchMsPerFrame : null,
      batchFailed,
      devGpuPct: valid ? devGpuRes.mean : null,
      devGpuPctRaw: devGpuRes.mean,
      gpuSamplesCount: B.gpuSamplesMs.length,
      timerSubmits: B.timerSubmits,
      timerMapFailures: B.timerMapFailures,
      emptyTimerIntervals: B.emptyTimerIntervals,
      truncatedEncoders: B.truncatedEncoders,
      glDisjoint: B.glDisjoint,
      glUncollectedQueries: B.glUncollectedQueries,
      glInvalidQueries: B.glInvalidQueries,
      droppedTimerSlots: B.droppedTimerSlots,
      uncapturedErrors: B.uncapturedErrors,
      gpuTotalMs,
      gpuP50: valid && hasGpuTimer && B.gpuSamplesMs.length ? pct(B.gpuSamplesMs, 0.50) : null,
      gpuP95: valid && hasGpuTimer && B.gpuSamplesMs.length ? pct(B.gpuSamplesMs, 0.95) : null,
      gpuMean: valid && hasGpuTimer && B.gpuSamplesMs.length ? mean(B.gpuSamplesMs) : null,
      gpuSpanP50: valid && isGpu && hasGpuTimer && B.gpuSpanSamplesMs.length ? pct(B.gpuSpanSamplesMs, 0.50) : null,
    };

    H.stop();
    f.remove();
    return out;
  }

  const idleBeforeRes = await (await fetch('/ioreg-idle')).json();
  const s02Sc = scenarios.find((s) => s.scrollShift);
  const s02Parity = s02Sc ? {
    gl: await verifyScrollShiftParity('webgl2', s02Sc),
    gpu: await verifyScrollShiftParity('webgpu', s02Sc),
  } : null;

  // Interleaved rounds: GL -> GPU -> GL -> GPU -> GL -> GPU
  const perScenario = scenarios.map((sc) => ({ name: sc.name, res: sc.cssW * sc.dpr + 'x' + sc.cssH * sc.dpr, idle: sc.idle, gl: [], gpu: [] }));
  let meta = {
    wgpuInfo: '', wglInfo: '', wgpuTimer: false, wglTimer: false,
    crossOriginIsolated: self.crossOriginIsolated,
    idleDevGpuBefore: idleBeforeRes.mean,
    s02Parity,
  };

  for (let round = 0; round < ROUNDS; round++) {
    for (let i = 0; i < scenarios.length; i++) {
      const rGl = await runScenarioWindow('webgl2', scenarios[i]);
      perScenario[i].gl.push(rGl);
      if (!meta.wglInfo) { meta.wglInfo = rGl.renderer; meta.wglTimer = rGl.hasGpuTimer; }

      const rGpu = await runScenarioWindow('webgpu', scenarios[i]);
      perScenario[i].gpu.push(rGpu);
      if (!meta.wgpuInfo) { meta.wgpuInfo = rGpu.renderer; meta.wgpuTimer = rGpu.hasGpuTimer; }
    }
  }

  function agg(runs) {
    const validRuns = runs.filter((r) => r.valid);
    const invalidRuns = runs.length - validRuns.length;
    const src = validRuns.length ? validRuns : runs;
    const med = (fn) => pct(src.map(fn).filter((v) => v !== null && v !== undefined), 0.50);
    const hasT = src.every((r) => r.hasGpuTimer);
    return {
      backend: runs.every((r) => r.actualBackend === runs[0].expectedBackend) ? runs[0].expectedBackend : runs.map((r) => r.actualBackend).join(','),
      hasGpuTimer: hasT,
      validRuns: validRuns.length,
      invalidRuns,
      deliveredFrames: med((r) => r.deliveredFrames),
      submittedFrames: med((r) => r.submittedFrames),
      quietFrames: med((r) => r.quietFrames),
      adRafCount: med((r) => r.adRafCount),
      drawsPerFrame: med((r) => r.drawsPerFrame),
      computeDispatchesPerFrame: med((r) => r.computeDispatchesPerFrame),
      bundleExecsPerFrame: med((r) => r.bundleExecsPerFrame),
      cpuP50: med((r) => r.cpuP50),
      cpuP95: med((r) => r.cpuP95),
      batchMsPerFrame: med((r) => r.batchMsPerFrame),
      devGpuPct: validRuns.length && validRuns.some((r) => r.devGpuPct !== null) ? pct(validRuns.map((r) => r.devGpuPct).filter((v) => v !== null && v !== undefined), 0.50) : null,
      gpuSamplesCount: med((r) => r.gpuSamplesCount),
      gpuTotalMs: hasT ? med((r) => r.gpuTotalMs) : null,
      gpuP50: hasT ? med((r) => r.gpuP50) : null,
      gpuP95: hasT ? med((r) => r.gpuP95) : null,
      gpuMean: hasT ? med((r) => r.gpuMean) : null,
      gpuSpanP50: hasT && src.some((r) => r.gpuSpanP50 !== null) ? med((r) => r.gpuSpanP50) : null,
    };
  }

  const summary = perScenario.map((s) => ({
    name: s.name,
    res: s.res,
    idle: s.idle,
    gl: agg(s.gl),
    gpu: agg(s.gpu),
    glRuns: s.gl,
    gpuRuns: s.gpu,
  }));

  await fetch('/result', {
    method: 'POST',
    headers: { 'content-type': 'application/json' },
    body: JSON.stringify({ meta, rounds: ROUNDS, windowMs: WINDOW_MS, summary }),
  });
})();
</script></body></html>`;
}

async function main() {
  const chromeBin = findChrome();
  if (!chromeBin) {
    console.error('Could not find Chrome/Chromium binary. Set CHROME_BIN.');
    process.exit(1);
  }
  const chromeVerOut = spawnSync(chromeBin, ['--version'], { encoding: 'utf8' });
  const chromeVersion = (chromeVerOut.stdout || chromeVerOut.stderr || '').trim();
  const hostBuf = fs.readFileSync(HOST_JS_PATH);
  const hostWebgpuJs = fs.readFileSync(HOST_WEBGPU_JS_PATH, 'utf8');
  const hostJs = hostBuf.toString('utf8');
  const hostSizes = {
    rawBytes: hostBuf.byteLength,
    gzip9Bytes: zlib.gzipSync(hostBuf, { level: 9 }).byteLength,
    br5Bytes: zlib.brotliCompressSync(hostBuf, {
      params: { [zlib.constants.BROTLI_PARAM_QUALITY]: 5 },
    }).byteLength,
  };
  const loadBefore = os.loadavg().map((v) => Number(v.toFixed(2)));

  let resolveRes, rejectRes;
  const resP = new Promise((r, j) => { resolveRes = r; rejectRes = j; });
  const headers = {
    'Cross-Origin-Opener-Policy': 'same-origin',
    'Cross-Origin-Embedder-Policy': 'require-corp',
    'Cross-Origin-Resource-Policy': 'same-origin',
  };

  let ioregTimer = null;
  let ioregSamples = [];
  function sampleDevGpuPct() {
    if (process.platform !== 'darwin') return;
    const r = spawnSync('ioreg', ['-r', '-d', '1', '-w', '0', '-c', 'IOAccelerator'], { encoding: 'utf8' });
    if (r.status === 0 && r.stdout) {
      const m = r.stdout.match(/"Device Utilization %"=(\d+)/);
      if (m) ioregSamples.push(Number(m[1]));
    }
  }

  const server = http.createServer((req, res) => {
    const u = new URL(req.url, 'http://127.0.0.1');
    if (u.pathname === '/') {
      res.writeHead(200, { ...headers, 'content-type': 'text/html; charset=utf-8' });
      res.end(buildHarnessHtml(ROUNDS, WINDOW_MS, FILTER));
      return;
    }
    if (u.pathname === '/iframe') {
      res.writeHead(200, { ...headers, 'content-type': 'text/html; charset=utf-8' });
      res.end(buildIframeHtml());
      return;
    }
    if (u.pathname === '/host.js') {
      res.writeHead(200, { ...headers, 'content-type': 'application/javascript; charset=utf-8' });
      res.end(hostJs);
      return;
    }
    if (u.pathname === '/host_webgpu.js') {
      res.writeHead(200, { ...headers, 'content-type': 'application/javascript; charset=utf-8' });
      res.end(hostWebgpuJs);
      return;
    }
    if (req.method === 'GET' && u.pathname === '/ioreg-idle') {
      const samples = [];
      if (process.platform === 'darwin') {
        for (let k = 0; k < 3; k++) {
          const r = spawnSync('ioreg', ['-r', '-d', '1', '-w', '0', '-c', 'IOAccelerator'], { encoding: 'utf8' });
          if (r.status === 0 && r.stdout) {
            const m = r.stdout.match(/"Device Utilization %"=(\d+)/);
            if (m) samples.push(Number(m[1]));
          }
        }
      }
      const meanVal = samples.length ? samples.reduce((a, b) => a + b, 0) / samples.length : null;
      res.writeHead(200, { ...headers, 'content-type': 'application/json' });
      res.end(JSON.stringify({ mean: meanVal, samples: samples.length }));
      return;
    }
    if (req.method === 'POST' && u.pathname === '/ioreg-start') {
      if (ioregTimer) clearInterval(ioregTimer);
      ioregSamples = [];
      if (process.platform === 'darwin') {
        sampleDevGpuPct();
        ioregTimer = setInterval(sampleDevGpuPct, 120);
      }
      res.writeHead(200, headers);
      res.end('ok');
      return;
    }
    if (req.method === 'POST' && u.pathname === '/ioreg-stop') {
      if (ioregTimer) { clearInterval(ioregTimer); ioregTimer = null; }
      const meanVal = ioregSamples.length
        ? ioregSamples.reduce((a, b) => a + b, 0) / ioregSamples.length
        : null;
      res.writeHead(200, { ...headers, 'content-type': 'application/json' });
      res.end(JSON.stringify({ mean: meanVal, samples: ioregSamples.length }));
      return;
    }
    if (req.method === 'POST' && u.pathname === '/result') {
      const c = [];
      req.on('data', (d) => c.push(d));
      req.on('end', () => {
        res.writeHead(200, headers);
        res.end('ok');
        try { resolveRes(JSON.parse(Buffer.concat(c).toString('utf8'))); }
        catch (e) { rejectRes(e); }
      });
      return;
    }
    res.writeHead(404, headers);
    res.end();
  });

  await new Promise((r) => server.listen(0, '127.0.0.1', r));
  const { port } = server.address();
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'invar-wgpu-hwbench-'));
  const isHeadlessShell = path.basename(chromeBin).includes('headless');
  const args = [
    ...(isHeadlessShell ? [] : ['--headless=new']),
    '--enable-unsafe-webgpu',
    '--enable-dawn-features=allow_unsafe_apis',
    '--use-gl=angle',
    ...(process.platform === 'darwin'
      ? ['--use-angle=metal']
      : ['--use-angle=swiftshader', '--enable-unsafe-swiftshader']),
    '--enable-webgl',
    '--ignore-gpu-blocklist',
    '--no-first-run',
    '--no-default-browser-check',
    `--user-data-dir=${dir}`,
    `http://127.0.0.1:${port}/`,
  ];

  const child = spawn(chromeBin, args, { stdio: ['ignore', 'ignore', 'pipe'] });
  const timeoutMs = Math.max(120000, ROUNDS * 13 * WINDOW_MS * 3 + 60000);
  const timer = setTimeout(() => rejectRes(new Error('Benchmark timeout')), timeoutMs);

  let data;
  try {
    data = await resP;
  } finally {
    clearTimeout(timer);
    if (ioregTimer) { clearInterval(ioregTimer); ioregTimer = null; }
    try { child.kill('SIGTERM'); } catch {}
    server.close();
    try { fs.rmSync(dir, { recursive: true, force: true }); } catch {}
  }

  const loadAfter = os.loadavg().map((v) => Number(v.toFixed(2)));
  const out = {
    chromeVersion,
    loadBefore,
    loadAfter,
    hostSizes,
    metricScopes: {
      wgpuGpuTimer: 'Merged render-pass and compute-pass timestamp intervals (ms) within a single WebGPU command encoder (excludes standalone copy/writeBuffer work outside passes; per-encoder count may exceed display frames when auxiliary submits occur).',
      glGpuTimer: 'EXT_disjoint_timer_query_webgl2 TIME_ELAPSED_EXT (ms) bracketing the entire WebGL2 H.present() call.',
      batchMsPerFrame: '30-frame continuous batch throughput (ms/frame) with a single trailing GPU sync (queue.onSubmittedWorkDone vs 1x1 gl.readPixels), not per-frame display latency.',
      devGpuPct: 'Whole-device IOAccelerator Device Utilization % sampled every 120ms over the timed window (null on invalid runs; raw value preserved in devGpuPctRaw; not app power draw).',
    },
    ...data,
  };

  const invalidTotal = out.summary.reduce((acc, r) => acc + (r.gl.invalidRuns || 0) + (r.gpu.invalidRuns || 0), 0);
  const s02Ok = !out.meta.s02Parity || (out.meta.s02Parity.gl.ok && out.meta.s02Parity.gpu.ok);

  if (JSON_MODE) {
    console.log(JSON.stringify({ ...out, invalidTotal, s02Ok }, null, 2));
    if (invalidTotal > 0 || !s02Ok) process.exit(1);
    return;
  }

  const fmt = (v) => (v === null || v === undefined ? 'null' : v.toFixed(3));
  const pctStr = (a, b) => {
    if (a === null || b === null || !(b > 0)) return 'N/A';
    const d = ((a - b) / b) * 100;
    return (d >= 0 ? '+' : '') + d.toFixed(1) + '%';
  };
  console.log(`Chrome: ${chromeVersion}`);
  console.log(`WebGPU: ${out.meta.wgpuInfo} (timestamp-query=${out.meta.wgpuTimer})`);
  console.log(`WebGL2: ${out.meta.wglInfo} (EXT_disjoint_timer_query_webgl2=${out.meta.wglTimer})`);
  const idleStr = out.meta.idleDevGpuBefore !== null && out.meta.idleDevGpuBefore !== undefined
    ? out.meta.idleDevGpuBefore.toFixed(1) + '%'
    : 'N/A';
  console.log(`crossOriginIsolated=${out.meta.crossOriginIsolated} | idleDevGpuBefore=${idleStr} | rounds=${out.rounds} (interleaved GL->GPU) | window=${out.windowMs}ms | invalidRuns=${invalidTotal}`);
  if (out.meta.s02Parity) {
    console.log(`S02 scrollShift vs full parity: GL diffPixels=${out.meta.s02Parity.gl.diffPixels} (shiftedBlits=${out.meta.s02Parity.gl.shiftedOps}, wrapDiff=${out.meta.s02Parity.gl.wrapDiffPixels}) | GPU diffPixels=${out.meta.s02Parity.gpu.diffPixels} (shiftedCopies=${out.meta.s02Parity.gpu.shiftedOps}, wrapDiff=${out.meta.s02Parity.gpu.wrapDiffPixels})`);
  }
  console.log(`loadavg: before=[${loadBefore.join(', ')}] after=[${loadAfter.join(', ')}]`);
  console.log(`web/host.js size: raw=${(hostSizes.rawBytes / 1024).toFixed(1)} KB (${hostSizes.rawBytes} B) | gzip-9=${(hostSizes.gzip9Bytes / 1024).toFixed(1)} KB (${hostSizes.gzip9Bytes} B) | br-q5=${(hostSizes.br5Bytes / 1024).toFixed(1)} KB (${hostSizes.br5Bytes} B)\n`);

  console.log('| Scenario | Res | WGPU RenderPass Union p50/p95/total (ms) | GL TIME_ELAPSED_EXT p50/p95/total (ms) | p50 Δ | 30f Batch Throughput (ms/f) GPU / GL (Δ) | IOAccelerator DevGPU% GPU / GL (Δ) | CPU p50 (ms) GPU / GL (Δ) | Draws/f GPU / GL | Samples (GPU/GL) | Invalid |');
  console.log('|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|');
  const fmt1 = (v) => (v === null || v === undefined ? 'null' : v.toFixed(1));
  for (const r of out.summary) {
    const inv = (r.gpu.invalidRuns || 0) + (r.gl.invalidRuns || 0);
    console.log(
      `| ${r.name} | ${r.res} | ${fmt(r.gpu.gpuP50)}/${fmt(r.gpu.gpuP95)}/${fmt(r.gpu.gpuTotalMs)} | ${fmt(r.gl.gpuP50)}/${fmt(r.gl.gpuP95)}/${fmt(r.gl.gpuTotalMs)} | ${pctStr(r.gpu.gpuP50, r.gl.gpuP50)} | ${fmt(r.gpu.batchMsPerFrame)} / ${fmt(r.gl.batchMsPerFrame)} (${pctStr(r.gpu.batchMsPerFrame, r.gl.batchMsPerFrame)}) | ${fmt1(r.gpu.devGpuPct)}% / ${fmt1(r.gl.devGpuPct)}% (${pctStr(r.gpu.devGpuPct, r.gl.devGpuPct)}) | ${fmt(r.gpu.cpuP50)} / ${fmt(r.gl.cpuP50)} (${pctStr(r.gpu.cpuP50, r.gl.cpuP50)}) | ${fmt1(r.gpu.drawsPerFrame)} / ${fmt1(r.gl.drawsPerFrame)} | ${r.gpu.gpuSamplesCount}/${r.gl.gpuSamplesCount} | ${inv} |`
    );
  }
  console.log('\nScope notes:');
  console.log('- WGPU RenderPass Union merges render-pass timestamp intervals within a single command encoder (excludes standalone copy/writeBuffer work outside render passes); GL TIME_ELAPSED_EXT brackets the entire present() call.');
  console.log('- 30f Batch measures 30-frame continuous throughput with a single trailing GPU sync (not per-frame display latency); IOAccelerator DevGPU% samples whole-device GPU utilization (not app power draw).');
  if (invalidTotal > 0 || !s02Ok) {
    console.error(`\nBENCHMARK INVALID: invalidRuns=${invalidTotal}, s02ParityOk=${s02Ok}`);
    process.exit(1);
  }
}

main().catch((e) => {
  console.error(e);
  process.exit(1);
});
