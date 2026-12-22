#!/usr/bin/env node
/**
 * Real-GPU headless Chromium CDP verification for Web Display P3 wide-gamut
 * support across BOTH WebGPU and forced WebGL2 backends, distinguishing
 * P3-capable vs non-P3 (sRGB) displays via CDP Emulation.setEmulatedMedia.
 *
 * Zero external npm dependencies.
 *
 * Usage:
 *   node scripts/check-web-color-gamut.mjs [--json]
 *   CHROME_BIN=/path/to/chrome-headless-shell node scripts/check-web-color-gamut.mjs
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

function isExecutable(p) {
  try { fs.accessSync(p, fs.constants.X_OK); return fs.statSync(p).isFile(); } catch { return false; }
}

function findChrome() {
  if (process.env.CHROME_BIN) {
    if (isExecutable(process.env.CHROME_BIN)) return process.env.CHROME_BIN;
    throw new Error(`CHROME_BIN is not executable: ${process.env.CHROME_BIN}`);
  }
  for (const cache of [path.join(os.homedir(), '.cache', 'ms-playwright'), path.join(os.homedir(), 'Library', 'Caches', 'ms-playwright')]) {
    if (!fs.existsSync(cache)) continue;
    const dirs = fs.readdirSync(cache)
      .filter((d) => d.startsWith('chromium_headless_shell-') || /^chromium-\d+/.test(d))
      .sort((a, b) => b.localeCompare(a, undefined, { numeric: true }));
    for (const d of dirs) {
      for (const rel of [
        'chrome-headless-shell-mac-arm64/chrome-headless-shell',
        'chrome-headless-shell-linux64/chrome-headless-shell',
        'chrome-linux/chrome',
        'chrome-linux64/chrome',
      ]) {
        const p = path.join(cache, d, rel);
        if (isExecutable(p)) return p;
      }
    }
  }
  for (const name of ['google-chrome', 'chromium', 'chromium-browser', 'chrome-headless-shell']) {
    const r = spawnSync('which', [name], { encoding: 'utf8' });
    if (r.status === 0 && isExecutable(r.stdout.trim())) return r.stdout.trim();
  }
  throw new Error('No Chromium/Chrome headless binary found. Set CHROME_BIN.');
}

// Build a self-contained ICC v2 Display P3 profile (D50-adapted Bradford XYZ primaries + sRGB TRC).
function buildDisplayP3IccProfile() {
  const s15Fixed16 = (v) => Math.round(v * 65536);
  const xyzTag = (x, y, z) => {
    const b = Buffer.alloc(20);
    b.write('XYZ ', 0, 'ascii');
    b.writeInt32BE(s15Fixed16(x), 8);
    b.writeInt32BE(s15Fixed16(y), 12);
    b.writeInt32BE(s15Fixed16(z), 16);
    return b;
  };
  // sRGB parametric curve type 3 (ICC v4 / Skia / qcms supported; also valid via 256-entry curv table for v2)
  const curvTag = () => {
    const n = 256;
    const b = Buffer.alloc(12 + n * 2);
    b.write('curv', 0, 'ascii');
    b.writeUInt32BE(n, 8);
    for (let i = 0; i < n; i++) {
      const c = i / (n - 1);
      const lin = c <= 0.04045 ? c / 12.92 : Math.pow((c + 0.055) / 1.055, 2.4);
      b.writeUInt16BE(Math.max(0, Math.min(65535, Math.round(lin * 65535))), 12 + i * 2);
    }
    return b;
  };
  const descTag = (str) => {
    const ascii = Buffer.from(str + '\0', 'ascii');
    const b = Buffer.alloc(12 + ascii.length + 78);
    b.write('desc', 0, 'ascii');
    b.writeUInt32BE(ascii.length, 8);
    ascii.copy(b, 12);
    return b;
  };
  const textTag = (str) => {
    const ascii = Buffer.from(str + '\0', 'ascii');
    const b = Buffer.alloc(8 + ascii.length);
    b.write('text', 0, 'ascii');
    ascii.copy(b, 8);
    return b;
  };

  // Display P3 D50-adapted primaries (Bradford chromatic adaptation from D65)
  const trc = curvTag();
  const tags = [
    ['desc', descTag('Display P3')],
    ['cprt', textTag('Public Domain')],
    ['wtpt', xyzTag(0.950455, 1.000000, 1.089050)],
    ['rXYZ', xyzTag(0.515121, 0.241196, -0.001053)],
    ['gXYZ', xyzTag(0.291977, 0.692245, 0.041885)],
    ['bXYZ', xyzTag(0.157104, 0.066574, 0.784073)],
    ['rTRC', trc],
    ['gTRC', trc],
    ['bTRC', trc],
  ];

  const headerSize = 128;
  const tableSize = 4 + tags.length * 12;
  let offset = (headerSize + tableSize + 3) & ~3;
  const uniqueBuffers = new Map();
  const entries = [];
  const dataChunks = [];
  for (const [sig, buf] of tags) {
    let off = uniqueBuffers.get(buf);
    if (off === undefined) {
      off = offset;
      uniqueBuffers.set(buf, off);
      const pad = (4 - (buf.length % 4)) % 4;
      dataChunks.push(buf);
      if (pad) dataChunks.push(Buffer.alloc(pad));
      offset += buf.length + pad;
    }
    entries.push({ sig, off, len: buf.length });
  }

  const totalSize = offset;
  const header = Buffer.alloc(headerSize);
  header.writeUInt32BE(totalSize, 0);
  header.write('appl', 4, 'ascii');
  header.writeUInt32BE(0x02100000, 8); // ICC v2.1
  header.write('mntr', 12, 'ascii');
  header.write('RGB ', 16, 'ascii');
  header.write('XYZ ', 20, 'ascii');
  header.write('acsp', 36, 'ascii');
  header.write('APPL', 40, 'ascii');
  // PCS illuminant D50
  header.writeInt32BE(s15Fixed16(0.96420288), 68);
  header.writeInt32BE(s15Fixed16(1.0), 72);
  header.writeInt32BE(s15Fixed16(0.82490540), 76);

  const table = Buffer.alloc(tableSize);
  table.writeUInt32BE(tags.length, 0);
  entries.forEach((e, i) => {
    const p = 4 + i * 12;
    table.write(e.sig, p, 'ascii');
    table.writeUInt32BE(e.off, p + 4);
    table.writeUInt32BE(e.len, p + 8);
  });
  const prePad = (4 - ((headerSize + tableSize) % 4)) % 4;
  return Buffer.concat([header, table, Buffer.alloc(prePad), ...dataChunks]);
}

const CRC_TABLE = (() => {
  const t = new Uint32Array(256);
  for (let n = 0; n < 256; n++) {
    let c = n;
    for (let k = 0; k < 8; k++) c = (c & 1) ? (0xedb88320 ^ (c >>> 1)) : (c >>> 1);
    t[n] = c >>> 0;
  }
  return t;
})();

function crc32(buf) {
  let c = 0xffffffff;
  for (let i = 0; i < buf.length; i++) c = CRC_TABLE[(c ^ buf[i]) & 0xff] ^ (c >>> 8);
  return (c ^ 0xffffffff) >>> 0;
}

function pngChunk(type, data) {
  const len = Buffer.alloc(4);
  len.writeUInt32BE(data.length, 0);
  const t = Buffer.from(type, 'ascii');
  const crc = Buffer.alloc(4);
  crc.writeUInt32BE(crc32(Buffer.concat([t, data])), 0);
  return Buffer.concat([len, t, data, crc]);
}

function makeSolidPng(w, h, r, g, b, a, iccProfile = null) {
  const sig = Buffer.from([137, 80, 78, 71, 13, 10, 26, 10]);
  const ihdr = Buffer.alloc(13);
  ihdr.writeUInt32BE(w, 0);
  ihdr.writeUInt32BE(h, 4);
  ihdr[8] = 8; // bit depth
  ihdr[9] = 6; // RGBA
  const chunks = [sig, pngChunk('IHDR', ihdr)];
  if (iccProfile) {
    const name = Buffer.from('Display P3\0\0', 'ascii'); // name + NUL + compression method 0
    chunks.push(pngChunk('iCCP', Buffer.concat([name, zlib.deflateSync(iccProfile)])));
  }
  const raw = Buffer.alloc(h * (1 + w * 4));
  for (let y = 0; y < h; y++) {
    const row = y * (1 + w * 4);
    raw[row] = 0;
    for (let x = 0; x < w; x++) {
      const o = row + 1 + x * 4;
      raw[o] = r; raw[o + 1] = g; raw[o + 2] = b; raw[o + 3] = a;
    }
  }
  chunks.push(pngChunk('IDAT', zlib.deflateSync(raw)));
  chunks.push(pngChunk('IEND', Buffer.alloc(0)));
  return Buffer.concat(chunks);
}

const DISPLAY_P3_ICC = buildDisplayP3IccProfile();
const P3_RED_PNG = makeSolidPng(16, 16, 255, 0, 0, 255, DISPLAY_P3_ICC);
const P3_MID_PNG = makeSolidPng(16, 16, 200, 80, 60, 255, DISPLAY_P3_ICC);

function buildIframeHtml() {
  return `<!doctype html><html><head><meta charset="utf-8"><style>
    html,body{margin:0;padding:0;overflow:hidden;background:#000}
    #c{position:fixed;inset:0;width:192px;height:128px;display:block}
  </style></head><body>
    <canvas id="c"></canvas>
    <textarea id="ime"></textarea>
    <script>
      // Observe WebGL2 context colorSpace & WebGPU configure colorSpace without altering host behavior
      const origGetCtx = HTMLCanvasElement.prototype.getContext;
      window.__wglCtx = null;
      window.__wgpuConfigs = [];
      HTMLCanvasElement.prototype.getContext = function(kind, opts) {
        const ctx = origGetCtx.call(this, kind, opts);
        if (kind === 'webgl2' && ctx) window.__wglCtx = ctx;
        if (kind === 'webgpu' && ctx && !ctx.__p3Wrapped) {
          ctx.__p3Wrapped = true;
          const origCfg = ctx.configure.bind(ctx);
          ctx.configure = function(cfg) {
            window.__wgpuConfigs.push({ colorSpace: cfg && cfg.colorSpace ? cfg.colorSpace : 'default' });
            return origCfg(cfg);
          };
        }
        return ctx;
      };
    </script>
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
function makeRawPremulSolid(w, h, r, g, b, a) {
  const bytes = new Uint8Array(16 + w * h * 4);
  bytes.set([0x4d, 0x42, 0x52, 0x41, 0x57, 0x50, 0x52, 0x45], 0);
  const dv = new DataView(bytes.buffer);
  dv.setUint32(8, w, true);
  dv.setUint32(12, h, true);
  for (let o = 16; o < bytes.length; o += 4) {
    bytes[o] = r; bytes[o + 1] = g; bytes[o + 2] = b; bytes[o + 3] = a;
  }
  return bytes;
}
function loadIframe(src) {
  return new Promise((resolve, reject) => {
    const f = document.createElement('iframe');
    f.src = src;
    f.style.cssText = 'width:192px;height:128px;border:0;position:fixed;left:0;top:0';
    f.onload = () => resolve(f);
    f.onerror = () => reject(new Error('iframe load error: ' + src));
    document.body.appendChild(f);
  });
}
async function waitImageReady(H, id) {
  const info = new Int32Array(4);
  for (let i = 0; i < 200; i++) {
    const st = H.imageInfo(id, info);
    if (st === 1) return { w: info[0], h: info[1] };
    if (st < 0) throw new Error('image failed to load: ' + id);
    await new Promise((r) => setTimeout(r, 10));
  }
  throw new Error('image timeout: ' + id);
}
function samplePixel(fb, x, y) {
  const o = (y * fb.w + x) * 4;
  return [fb.px[o], fb.px[o + 1], fb.px[o + 2], fb.px[o + 3]];
}

window.__p3 = {
  frames: {},
  async initBackends() {
    const fGpu = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgpu');
    const fGl = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgl2');
    const fOffGpu = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgpu');
    const fOffGl = await loadIframe('/iframe?INVAR_WEB_BACKEND=webgl2');
    await fGpu.contentWindow.__mbhost.renderInitAsync(192, 128, 1);
    fGl.contentWindow.__mbhost.renderInit(192, 128, 1);
    await fOffGpu.contentWindow.__mbhost.renderInitAsync(192, 128, 1);
    fOffGl.contentWindow.__mbhost.renderInit(192, 128, 1);
    this.frames = { gpu: fGpu, gl: fGl, offGpu: fOffGpu, offGl: fOffGl };
    return {
      gpuBackend: fGpu.contentWindow.__mbhost.backendKind(),
      gpuInfo: fGpu.contentWindow.__mbhost.backendInfo().renderer,
      glBackend: fGl.contentWindow.__mbhost.backendKind(),
      glInfo: fGl.contentWindow.__mbhost.backendInfo().renderer,
      mediaP3: window.matchMedia('(color-gamut: p3)').matches,
      gpuDefaultGamut: fGpu.contentWindow.__mbhost.surfaceGamut(),
      glDefaultGamut: fGl.contentWindow.__mbhost.surfaceGamut(),
      glDefaultDBCS: fGl.contentWindow.__wglCtx ? fGl.contentWindow.__wglCtx.drawingBufferColorSpace : null,
      gpuDefaultConfigs: fGpu.contentWindow.__wgpuConfigs.slice(),
    };
  },
  optInOnSrgb() {
    const Hgpu = this.frames.gpu.contentWindow.__mbhost;
    const Hgl = this.frames.gl.contentWindow.__mbhost;
    const rGpu = Hgpu.setColorGamut(1);
    const rGl = Hgl.setColorGamut(1);
    return {
      mediaP3: window.matchMedia('(color-gamut: p3)').matches,
      setGpu: rGpu,
      setGl: rGl,
      gpuGamut: Hgpu.surfaceGamut(),
      glGamut: Hgl.surfaceGamut(),
      glDBCS: this.frames.gl.contentWindow.__wglCtx ? this.frames.gl.contentWindow.__wglCtx.drawingBufferColorSpace : null,
    };
  },
  async waitMediaSettle() {
    const waitWin = (w) => new Promise((r) => w.requestAnimationFrame(() => w.requestAnimationFrame(r)));
    await Promise.all([
      waitWin(window),
      waitWin(this.frames.gpu.contentWindow),
      waitWin(this.frames.gl.contentWindow),
      waitWin(this.frames.offGpu.contentWindow),
      waitWin(this.frames.offGl.contentWindow),
    ]);
  },
  async stateSnapshot() {
    await this.waitMediaSettle();
    const gpuW = this.frames.gpu.contentWindow;
    const glW = this.frames.gl.contentWindow;
    const offGpuW = this.frames.offGpu.contentWindow;
    const offGlW = this.frames.offGl.contentWindow;
    return {
      mediaP3: window.matchMedia('(color-gamut: p3)').matches,
      gpuGamut: gpuW.__mbhost.surfaceGamut(),
      glGamut: glW.__mbhost.surfaceGamut(),
      glDBCS: glW.__wglCtx ? glW.__wglCtx.drawingBufferColorSpace : null,
      glUPCS: glW.__wglCtx ? glW.__wglCtx.unpackColorSpace : null,
      gpuLastCfg: gpuW.__wgpuConfigs[gpuW.__wgpuConfigs.length - 1] || null,
      offGpuGamut: offGpuW.__mbhost.surfaceGamut(),
      offGlGamut: offGlW.__mbhost.surfaceGamut(),
      offGlDBCS: offGlW.__wglCtx ? offGlW.__wglCtx.drawingBufferColorSpace : null,
      offGpuHasP3Cfg: offGpuW.__wgpuConfigs.some((c) => c.colorSpace === 'display-p3'),
    };
  },
  async renderP3Scene() {
    const p3RedBytes = new Uint8Array(await (await fetch('/p3-red.png')).arrayBuffer());
    const p3MidBytes = new Uint8Array(await (await fetch('/p3-mid.png')).arrayBuffer());
    const rawSrgbRed = makeRawPremulSolid(16, 16, 255, 0, 0, 255);

    const runBackend = async (win, isGpu) => {
      const H = win.__mbhost;
      const rawId = H.imageLoadBytes(rawSrgbRed, 0);
      const p3RedId = H.imageLoadBytes(p3RedBytes, 0);
      const p3MidId = H.imageLoadBytes(p3MidBytes, 0);
      await Promise.all([waitImageReady(H, rawId), waitImageReady(H, p3RedId), waitImageReady(H, p3MidId)]);
      win.__p3MidId = p3MidId;

      // Exact sRGB (255, 0, 0) in Display P3 nonlinear floats: ~(0.917488, 0.200287, 0.138561)
      const SR = 0.917488, SG = 0.200287, SB = 0.138561;

      // Render offscreen layer 1 with sRGB-red-in-P3 solid box (must NOT double-convert when composited!)
      const lBox = makeInst(0, 0, 64, 64, 0);
      lBox[8] = SR; lBox[9] = SG; lBox[10] = SB; lBox[11] = 1;
      const lrOk = H.layerRender(1, 64, 64, 1, lBox, 1);

      // Tile 0 (0,0): pure Display P3 red (1, 0, 0)
      const t0 = makeInst(0, 0, 64, 64, 0);
      t0[8] = 1; t0[9] = 0; t0[10] = 0; t0[11] = 1;

      // Tile 1 (64,0): sRGB red expressed in P3 floats
      const t1 = makeInst(64, 0, 64, 64, 0);
      t1[8] = SR; t1[9] = SG; t1[10] = SB; t1[11] = 1;

      // Tile 2 (128,0): raw sRGB Uint8Array image (gamutP3=0 -> bit 2 srgb->p3)
      const t2 = makeInst(128, 0, 64, 64, 4);
      t2[8] = 1; t2[9] = 1; t2[10] = 1; t2[11] = 1;
      t2[14] = 1; t2[15] = 1; t2[20] = rawId;

      // Tile 3 (0,64): real Display P3 ICC PNG pure red (gamutP3=1 -> zero double-convert)
      const t3 = makeInst(0, 64, 64, 64, 4);
      t3[8] = 1; t3[9] = 1; t3[10] = 1; t3[11] = 1;
      t3[14] = 1; t3[15] = 1; t3[20] = p3RedId;

      // Tile 4 (64,64): offscreen layerRender composite (zero double-convert)
      const t4 = makeInst(64, 64, 64, 64, 4);
      t4[8] = 1; t4[9] = 1; t4[10] = 1; t4[11] = 1;
      t4[14] = 1; t4[15] = 1; t4[20] = LAYER_TEX + 1;

      // Tile 5 (128,64): blur layer (kind 14 -> kind 0 -> kind 15, sigma=0, zero double-convert on bl_tex)
      const bOpen = makeInst(128, 64, 64, 64, 14);
      bOpen[7] = 0; // sigma = 0
      const bChild = makeInst(128, 64, 64, 64, 0);
      bChild[8] = SR; bChild[9] = SG; bChild[10] = SB; bChild[11] = 1;
      const bClose = makeInst(128, 64, 64, 64, 15);
      bClose[7] = 0;

      const scene = pack(t0, t1, t2, t3, t4, bOpen, bChild, bClose);
      H.present(scene.buf, scene.n, 0, 0, 0);
      const fb = isGpu ? await H.renderPixelsAsync() : H.renderPixels();

      // Also draw p3MidId while still on P3 surface to compare against post-sRGB switch
      const midInst = makeInst(0, 0, 64, 64, 4);
      midInst[8] = 1; midInst[9] = 1; midInst[10] = 1; midInst[11] = 1;
      midInst[14] = 1; midInst[15] = 1; midInst[20] = p3MidId;
      H.present(midInst, 1, 0, 0, 0);
      const fbMid = isGpu ? await H.renderPixelsAsync() : H.renderPixels();

      // P1-3: layerUploadRgba on P3 surface records L.gamutP3 = 1 (so flipping to sRGB converts via bit 1)
      const upBytes = new Uint8Array(16 * 16 * 4);
      for (let i = 0; i < upBytes.length; i += 4) {
        upBytes[i] = 200; upBytes[i + 1] = 80; upBytes[i + 2] = 60; upBytes[i + 3] = 255;
      }
      const luOk = H.layerUploadRgba(2, 16, 16, upBytes);
      const luInst = makeInst(0, 0, 64, 64, 4);
      luInst[8] = 1; luInst[9] = 1; luInst[10] = 1; luInst[11] = 1;
      luInst[14] = 1; luInst[15] = 1; luInst[20] = LAYER_TEX + 2;
      H.present(luInst, 1, 0, 0, 0);
      const fbLu = isGpu ? await H.renderPixelsAsync() : H.renderPixels();

      // P1-1: Real Color Emoji (kind == 3) via H.shape + H.glyph + H.glyphPut on P3 surface
      // Must convert sRGB -> Display P3 ONCE on both WebGPU and WebGL2 (no WebGL2 unpackColorSpace double-convert).
      const shOut = new Float64Array(16);
      const gn = H.shape('\u{1F7E5}', 48, 400, 0, shOut);
      const gKey = gn > 0 ? (shOut[0] | 0) : -1;
      const gOut = new Float64Array(8);
      H.glyph(gKey, gOut);
      const gw = Math.round(gOut[2]), gh = Math.round(gOut[3]), gIsColor = gOut[6] | 0;
      const gPutOk = gKey >= 0 && gw > 0 && gh > 0 ? H.glyphPut(gKey, 0, 0) : false;
      const emInst = makeInst(0, 0, gw, gh, 3);
      emInst[8] = 1; emInst[9] = 1; emInst[10] = 1; emInst[11] = 1;
      emInst[12] = 0; emInst[13] = 0; emInst[14] = gw; emInst[15] = gh;
      H.present(emInst, 1, 0, 0, 0);
      const fbEm = isGpu ? await H.renderPixelsAsync() : H.renderPixels();
      const emojiCenter = samplePixel(fbEm, Math.floor(gw / 2), Math.floor(gh / 2));

      return {
        lrOk,
        luOk,
        emojiMeta: { gn, gw, gh, gIsColor, gPutOk },
        tiles: {
          p3SolidRed: samplePixel(fb, 32, 32),
          srgbInP3Solid: samplePixel(fb, 96, 32),
          rawSrgbImage: samplePixel(fb, 160, 32),
          p3IccPngRed: samplePixel(fb, 32, 96),
          layerComposite: samplePixel(fb, 96, 96),
          blurLayerComposite: samplePixel(fb, 160, 96),
          p3MidOnP3: samplePixel(fbMid, 32, 32),
          layerUploadOnP3: samplePixel(fbLu, 32, 32),
          emojiCenterOnP3: emojiCenter,
        },
      };
    };

    const gpu = await runBackend(this.frames.gpu.contentWindow, true);
    const gl = await runBackend(this.frames.gl.contentWindow, false);
    return { gpu, gl };
  },
  async renderP3MidAfterSwitchToSrgb() {
    await this.waitMediaSettle();
    const drawMid = async (win, isGpu) => {
      const H = win.__mbhost;
      const midInst = makeInst(0, 0, 64, 64, 4);
      midInst[8] = 1; midInst[9] = 1; midInst[10] = 1; midInst[11] = 1;
      midInst[14] = 1; midInst[15] = 1; midInst[20] = win.__p3MidId;
      const luInst = makeInst(64, 0, 64, 64, 4);
      luInst[8] = 1; luInst[9] = 1; luInst[10] = 1; luInst[11] = 1;
      luInst[14] = 1; luInst[15] = 1; luInst[20] = LAYER_TEX + 2;
      const sc = pack(midInst, luInst);
      H.present(sc.buf, sc.n, 0, 0, 0);
      const fb = isGpu ? await H.renderPixelsAsync() : H.renderPixels();
      return {
        gamut: H.surfaceGamut(),
        p3MidOnSrgb: samplePixel(fb, 32, 32),
        layerUploadOnSrgb: samplePixel(fb, 96, 32),
      };
    };
    return {
      mediaP3: window.matchMedia('(color-gamut: p3)').matches,
      gpu: await drawMid(this.frames.gpu.contentWindow, true),
      gl: await drawMid(this.frames.gl.contentWindow, false),
    };
  },
};
</script>
</body></html>`;
}

function closeTo(actual, expected, tol = 2) {
  return actual && expected && actual.length === 4 &&
    Math.abs(actual[0] - expected[0]) <= tol &&
    Math.abs(actual[1] - expected[1]) <= tol &&
    Math.abs(actual[2] - expected[2]) <= tol &&
    Math.abs(actual[3] - expected[3]) <= tol;
}

function maxChannelDiff(a, b) {
  return Math.max(Math.abs(a[0] - b[0]), Math.abs(a[1] - b[1]), Math.abs(a[2] - b[2]), Math.abs(a[3] - b[3]));
}

async function main() {
  const chromeBin = findChrome();
  const hostJs = fs.readFileSync(HOST_JS_PATH, 'utf8');
  const hostWebgpuJs = fs.readFileSync(HOST_WEBGPU_JS_PATH, 'utf8');

  const server = http.createServer((req, res) => {
    const u = new URL(req.url, 'http://127.0.0.1');
    if (u.pathname === '/') {
      res.writeHead(200, { 'content-type': 'text/html; charset=utf-8' });
      res.end(buildDriverHtml());
    } else if (u.pathname === '/iframe') {
      res.writeHead(200, { 'content-type': 'text/html; charset=utf-8' });
      res.end(buildIframeHtml());
    } else if (u.pathname === '/host.js') {
      res.writeHead(200, { 'content-type': 'application/javascript; charset=utf-8' });
      res.end(hostJs);
    } else if (u.pathname === '/host_webgpu.js') {
      res.writeHead(200, { 'content-type': 'application/javascript; charset=utf-8' });
      res.end(hostWebgpuJs);
    } else if (u.pathname === '/p3-red.png') {
      res.writeHead(200, { 'content-type': 'image/png' });
      res.end(P3_RED_PNG);
    } else if (u.pathname === '/p3-mid.png') {
      res.writeHead(200, { 'content-type': 'image/png' });
      res.end(P3_MID_PNG);
    } else {
      res.writeHead(404);
      res.end();
    }
  });

  await new Promise((r) => server.listen(0, '127.0.0.1', r));
  const origin = `http://127.0.0.1:${server.address().port}`;
  const userDir = fs.mkdtempSync(path.join(os.tmpdir(), 'invar-p3-web-'));
  const isHeadlessShell = path.basename(chromeBin).includes('headless');
  const ownGroup = process.platform !== 'win32';
  const child = spawn(chromeBin, [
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
    '--remote-debugging-port=0',
    `--user-data-dir=${userDir}`,
    'about:blank',
  ], { detached: ownGroup, stdio: ['ignore', 'ignore', 'pipe'] });

  let stderr = '';
  child.stderr.on('data', (d) => { stderr += d; });
  let ws = null;
  let closed = false;
  const cleanup = () => {
    if (closed) return;
    closed = true;
    try { if (ws) ws.close(); } catch {}
    try {
      if (ownGroup && Number.isInteger(child.pid) && child.pid > 1) process.kill(-child.pid, 'SIGKILL');
      else child.kill('SIGKILL');
    } catch { try { child.kill('SIGKILL'); } catch {} }
    server.close();
    try { fs.rmSync(userDir, { recursive: true, force: true }); } catch {}
  };

  const deadline = Date.now() + 60000;
  try {
    let port = 0;
    while (!port && Date.now() < deadline) {
      const f = path.join(userDir, 'DevToolsActivePort');
      if (fs.existsSync(f)) port = Number(fs.readFileSync(f, 'utf8').split('\n')[0]) || 0;
      if (!port) await new Promise((r) => setTimeout(r, 50));
    }
    if (!port) throw new Error('DevToolsActivePort timeout\n' + stderr.slice(-600));

    let page = null;
    while (!page && Date.now() < deadline) {
      const targets = await (await fetch(`http://127.0.0.1:${port}/json/list`)).json();
      page = targets.find((t) => t.type === 'page');
      if (!page) await new Promise((r) => setTimeout(r, 50));
    }
    if (!page) throw new Error('No DevTools page target');

    ws = new WebSocket(page.webSocketDebuggerUrl);
    await new Promise((r, j) => { ws.onopen = r; ws.onerror = j; });
    let seq = 0;
    const pending = new Map();
    ws.onmessage = (m) => {
      const msg = JSON.parse(m.data);
      if (msg.id && pending.has(msg.id)) {
        const { r, j } = pending.get(msg.id);
        pending.delete(msg.id);
        if (msg.error) j(new Error(JSON.stringify(msg.error))); else r(msg.result);
      }
    };
    const send = (method, params = {}) => new Promise((r, j) => {
      const id = ++seq;
      pending.set(id, { r, j });
      ws.send(JSON.stringify({ id, method, params }));
    });
    const evaluate = async (expression) => {
      const r = await send('Runtime.evaluate', { expression, returnByValue: true, awaitPromise: true });
      if (r.exceptionDetails) throw new Error(`${expression}: ${JSON.stringify(r.exceptionDetails)}`);
      return r.result.value;
    };

    await send('Page.enable');
    // Phase 1: Emulate a non-P3 (sRGB) display BEFORE navigating
    await send('Emulation.setEmulatedMedia', { features: [{ name: 'color-gamut', value: 'srgb' }] });
    await send('Page.navigate', { url: origin + '/' });
    for (let i = 0; i < 100; i++) {
      const ready = await evaluate('Boolean(window.__p3)');
      if (ready) break;
      await new Promise((r) => setTimeout(r, 50));
    }

    const init = await evaluate('window.__p3.initBackends()');
    const srgbOptIn = await evaluate('window.__p3.optInOnSrgb()');

    // Phase 2: Dynamically flip display to Display P3 via CDP Emulation.setEmulatedMedia
    await send('Emulation.setEmulatedMedia', { features: [{ name: 'color-gamut', value: 'p3' }] });
    const onP3 = await evaluate('window.__p3.stateSnapshot()');

    // Phase 3: Render full 6-tile P3 scene on BOTH WebGPU and WebGL2
    const p3Scene = await evaluate('window.__p3.renderP3Scene()');

    // Phase 4: Dynamically flip back to sRGB and re-render already-decoded P3 mid-gamut PNG (proves GPU bit 1 p3->srgb)
    await send('Emulation.setEmulatedMedia', { features: [{ name: 'color-gamut', value: 'srgb' }] });
    const afterBackToSrgb = await evaluate('window.__p3.renderP3MidAfterSwitchToSrgb()');

    // Phase 5: Flip back to P3 again to verify repeated round-trip
    await send('Emulation.setEmulatedMedia', { features: [{ name: 'color-gamut', value: 'p3' }] });
    const secondP3 = await evaluate('window.__p3.stateSnapshot()');

    const checks = [];
    const check = (name, ok, detail) => { checks.push({ name, ok, detail }); };

    // 1. Default OFF & non-P3 sRGB screen checks
    check('backends_initialized', init.gpuBackend === 'webgpu' && init.glBackend === 'webgl2', init);
    check('srgb_media_emulated', init.mediaP3 === false && srgbOptIn.mediaP3 === false, { initMedia: init.mediaP3, optInMedia: srgbOptIn.mediaP3 });
    check('default_off_untouched', init.gpuDefaultGamut === 0 && init.glDefaultGamut === 0 && init.glDefaultDBCS === 'srgb' && !init.gpuDefaultConfigs.some((c) => c.colorSpace === 'display-p3'), init);
    check('opt_in_on_srgb_stays_srgb_no_false_green', srgbOptIn.setGpu === true && srgbOptIn.setGl === true && srgbOptIn.gpuGamut === 0 && srgbOptIn.glGamut === 0 && srgbOptIn.glDBCS === 'srgb', srgbOptIn);

    // 2. Dynamic matchMedia flip -> P3 active; default OFF control iframes stay OFF even on P3 display
    check('dynamic_switch_srgb_to_p3', onP3.mediaP3 === true && onP3.gpuGamut === 1 && onP3.glGamut === 1 && onP3.glDBCS === 'display-p3' && onP3.glUPCS === 'display-p3' && onP3.gpuLastCfg?.colorSpace === 'display-p3', onP3);
    check('default_off_control_stays_srgb_on_p3_display', onP3.offGpuGamut === 0 && onP3.offGlGamut === 0 && onP3.offGlDBCS === 'srgb' && onP3.offGpuHasP3Cfg === false, onP3);

    // 3. Real GPU pixel verification on BOTH WebGPU and WebGL2
    for (const [label, res] of [['webgpu', p3Scene.gpu], ['webgl2', p3Scene.gl]]) {
      const t = res.tiles;
      check(`${label}_p3_solid_red`, closeTo(t.p3SolidRed, [255, 0, 0, 255], 1), t.p3SolidRed);
      check(`${label}_srgb_red_in_p3_distinct`, closeTo(t.srgbInP3Solid, [234, 51, 35, 255], 2) && t.p3SolidRed[0] - t.srgbInP3Solid[0] >= 18, { p3: t.p3SolidRed, srgb: t.srgbInP3Solid });
      check(`${label}_raw_srgb_image_bit2_converted`, closeTo(t.rawSrgbImage, [234, 51, 35, 255], 2), t.rawSrgbImage);
      check(`${label}_p3_icc_png_decoded_wide_gamut`, closeTo(t.p3IccPngRed, [255, 0, 0, 255], 2) && t.p3IccPngRed[0] - t.rawSrgbImage[0] >= 18, { p3Png: t.p3IccPngRed, rawSrgb: t.rawSrgbImage });
      check(`${label}_layerRender_zero_double_convert`, res.lrOk === 1 && maxChannelDiff(t.layerComposite, t.srgbInP3Solid) <= 1, { layer: t.layerComposite, ref: t.srgbInP3Solid });
      check(`${label}_blurLayer_zero_double_convert`, maxChannelDiff(t.blurLayerComposite, t.srgbInP3Solid) <= 1, { blur: t.blurLayerComposite, ref: t.srgbInP3Solid });
      check(`${label}_p3_mid_on_p3_surface`, closeTo(t.p3MidOnP3, [200, 80, 60, 255], 2), t.p3MidOnP3);
      check(`${label}_layerUploadRgba_on_p3_surface`, res.luOk === 1 && closeTo(t.layerUploadOnP3, [200, 80, 60, 255], 1), { luOk: res.luOk, px: t.layerUploadOnP3 });
      check(`${label}_color_emoji_kind3_rendered`, res.emojiMeta.gPutOk === true && res.emojiMeta.gIsColor === 1 && t.emojiCenterOnP3[3] > 200 && t.emojiCenterOnP3[0] > 160, { meta: res.emojiMeta, px: t.emojiCenterOnP3 });
    }

    // P1-1 specific check: WebGPU vs WebGL2 Color Emoji (kind == 3) must match within <= 2 (proves zero WebGL2 double-convert)
    check('color_emoji_kind3_webgpu_vs_webgl2_no_double_convert',
      maxChannelDiff(p3Scene.gpu.tiles.emojiCenterOnP3, p3Scene.gl.tiles.emojiCenterOnP3) <= 2,
      { gpu: p3Scene.gpu.tiles.emojiCenterOnP3, gl: p3Scene.gl.tiles.emojiCenterOnP3 });

    // 4. WebGPU vs WebGL2 P3 pixel parity across all tiles
    const parityDiffs = {};
    let maxParity = 0;
    for (const k of Object.keys(p3Scene.gpu.tiles)) {
      const d = maxChannelDiff(p3Scene.gpu.tiles[k], p3Scene.gl.tiles[k]);
      parityDiffs[k] = d;
      if (d > maxParity) maxParity = d;
    }
    check('webgpu_vs_webgl2_p3_pixel_parity', maxParity <= 2, { maxParity, parityDiffs });

    // 5. Dynamic switch P3 -> sRGB flips gamut to 0 and converts existing P3 texture via GPU bit 1 (P3 -> sRGB)
    const s2l = (v) => { const c = v / 255; return c <= 0.04045 ? c / 12.92 : Math.pow((c + 0.055) / 1.055, 2.4); };
    const l2s = (v) => {
      const c = Math.max(0, Math.min(1, v));
      return Math.round((c <= 0.0031308 ? c * 12.92 : 1.055 * Math.pow(c, 1 / 2.4) - 0.055) * 255);
    };
    const lr = s2l(200), lg = s2l(80), lb = s2l(60);
    const expectedP3MidInSrgb = [
      l2s(1.2249401763 * lr - 0.2249401763 * lg),
      l2s(-0.0420569547 * lr + 1.0420569547 * lg),
      l2s(-0.0196375546 * lr - 0.0786360456 * lg + 1.0982736002 * lb),
      255,
    ];
    check('dynamic_switch_p3_to_srgb_and_bit1_gpu_convert',
      afterBackToSrgb.mediaP3 === false &&
      afterBackToSrgb.gpu.gamut === 0 &&
      afterBackToSrgb.gl.gamut === 0 &&
      closeTo(afterBackToSrgb.gpu.p3MidOnSrgb, expectedP3MidInSrgb, 1) &&
      closeTo(afterBackToSrgb.gl.p3MidOnSrgb, expectedP3MidInSrgb, 1) &&
      closeTo(afterBackToSrgb.gpu.layerUploadOnSrgb, expectedP3MidInSrgb, 1) &&
      closeTo(afterBackToSrgb.gl.layerUploadOnSrgb, expectedP3MidInSrgb, 1),
      { expected: expectedP3MidInSrgb, actual: afterBackToSrgb });

    // 6. Second round-trip sRGB -> P3
    check('dynamic_switch_roundtrip_p3_again', secondP3.mediaP3 === true && secondP3.gpuGamut === 1 && secondP3.glGamut === 1, secondP3);

    const allOk = checks.every((c) => c.ok);
    const report = { ok: allOk, init, checks };
    if (JSON_MODE) {
      console.log(JSON.stringify(report, null, 2));
    } else {
      console.log(`Web Display P3 Real-GPU Verification (${checks.filter((c) => c.ok).length}/${checks.length} PASS)`);
      console.log(`  WebGPU: ${init.gpuBackend} (${init.gpuInfo})`);
      console.log(`  WebGL2: ${init.glBackend} (${init.glInfo})`);
      for (const c of checks) {
        console.log(`  [${c.ok ? 'PASS' : 'FAIL'}] ${c.name}${c.ok ? '' : ' ' + JSON.stringify(c.detail)}`);
      }
      console.log('  Sampled P3 framebuffer tiles (WebGPU):', JSON.stringify(p3Scene.gpu.tiles));
      console.log('  Sampled P3 framebuffer tiles (WebGL2):', JSON.stringify(p3Scene.gl.tiles));
      console.log(`  Post P3->sRGB switch (P3 mid [200,80,60] -> expected ${JSON.stringify(expectedP3MidInSrgb)}):`, JSON.stringify({ gpu: afterBackToSrgb.gpu.p3MidOnSrgb, gl: afterBackToSrgb.gl.p3MidOnSrgb }));
    }
    cleanup();
    process.exit(allOk ? 0 : 1);
  } catch (err) {
    console.error(err);
    cleanup();
    process.exit(1);
  }
}

main();
