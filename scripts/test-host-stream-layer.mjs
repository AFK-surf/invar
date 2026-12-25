#!/usr/bin/env node
// Tests for Web stream underlay <canvas> layers (kind 4), H.streamLayers(), H.streamPicture(),
// coalesced OUTSIDE_STREAMED (12) microtask delivery with zero requestFrame() churn,
// lazy GPU upload fallback (texSourceOf), remote pointer overlay, and lifecycle cleanup.
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import test from 'node:test';
import vm from 'node:vm';
import { attachHostBridge } from '../web/pion_host_bridge.mjs';
import { createPionRuntime } from '../web/pion_wasm_rt_web.mjs';
import { INST, inst, liquid, makeHost } from './test-host-present-lib.mjs';

const HOST_SRC = readFileSync(new URL('../web/host.js', import.meta.url), 'utf8');
const WGPU_SRC = readFileSync(new URL('../web/host_webgpu.js', import.meta.url), 'utf8');
const flushMicrotasks = () => new Promise((resolve) => setImmediate(resolve));

function mkPicture(w = 640, h = 360, tag = 0) {
  return {
    displayWidth: w,
    displayHeight: h,
    width: w,
    height: h,
    tag,
    closed: 0,
    close() { this.closed++; },
  };
}

function makeLayerBrowser() {
  const created = [];
  const draws2d = [];
  const texUploads = [];
  const blobUrls = new Map();
  const revokedUrls = [];
  let nextBlobUrl = 0;
  let activeTexUnit = 0;
  let rafCalls = 0;
  let contextLost2d = false;

  const mkEl = (tag = 'div') => {
    const el = {
      tagName: tag.toUpperCase(),
      style: {},
      children: [],
      listeners: new Map(),
      removed: false,
      setAttribute() {},
      appendChild(c) { this.children.push(c); return c; },
      insertBefore(c) { this.children.push(c); return c; },
      remove() { this.removed = true; },
      addEventListener(name, f) { this.listeners.set(name, [...(this.listeners.get(name) || []), f]); },
      removeEventListener(name, f) { this.listeners.set(name, (this.listeners.get(name) || []).filter((x) => x !== f)); },
    };
    if (tag === 'canvas') {
      let _w = 0, _h = 0;
      let ctx2d = null;
      const resetCtxState = () => { if (ctx2d) ctx2d.globalCompositeOperation = 'source-over'; };
      Object.defineProperty(el, 'width', {
        get() { return _w; },
        set(v) { _w = v; resetCtxState(); },
        enumerable: true,
      });
      Object.defineProperty(el, 'height', {
        get() { return _h; },
        set(v) { _h = v; resetCtxState(); },
        enumerable: true,
      });
      el.getContext = (type) => {
        if (type !== '2d') return null;
        if (!ctx2d) {
          ctx2d = {
            globalCompositeOperation: 'source-over',
            isContextLost: () => contextLost2d,
            drawImage(src, x, y, w, h) {
              draws2d.push({ el, src, x, y, w, h, gco: this.globalCompositeOperation });
            },
            measureText: () => ({ width: 8 }),
          };
        }
        return ctx2d;
      };
    }
    return el;
  };

  const gl = new Proxy({ TEXTURE0: 0x84c0, TEXTURE1: 0x84c1, TEXTURE_2D: 0x0de1, RGBA: 0x1908, UNSIGNED_BYTE: 0x1401 }, {
    get(target, name) {
      if (name in target) return target[name];
      if (name === 'getShaderParameter' || name === 'getProgramParameter') return () => true;
      if (name === 'isContextLost') return () => false;
      if (name === 'getParameter') return () => 8192;
      if (name === 'activeTexture') return (u) => { activeTexUnit = u; };
      if (name === 'createTexture') return () => ({ id: texUploads.length + 1 });
      if (name === 'texImage2D') return (_t, _l, _ifmt, _fmt, _type, src) => {
        texUploads.push({ src, unit: activeTexUnit });
      };
      return () => ({});
    },
  });

  const mainCanvas = {
    ...mkEl('canvas'),
    getContext: () => gl,
    getBoundingClientRect: () => ({ width: 640, height: 360, left: 0, top: 0 }),
  };
  const document = {
    title: 'stream-layer',
    body: mkEl('body'),
    head: mkEl('head'),
    documentElement: mkEl('html'),
    hidden: false,
    createElement(tag) {
      const el = mkEl(tag);
      created.push(el);
      return el;
    },
    getElementById: (id) => (id === 'c' ? mainCanvas : mkEl('textarea')),
    addEventListener() {},
  };

  const rafQueue = [];
  const flushRafs = () => {
    while (rafQueue.length) {
      const f = rafQueue.shift();
      try { f(16); } catch {}
    }
  };
  const win = {
    ...mkEl('window'),
    document,
    navigator: { platform: 'MacIntel', webdriver: false },
    location: { search: '' },
    URLSearchParams,
    Intl,
    Blob,
    URL: {
      createObjectURL(blob) {
        const u = `blob:mock-${++nextBlobUrl}`;
        blobUrls.set(u, blob);
        return u;
      },
      revokeObjectURL(u) {
        revokedUrls.push(u);
        blobUrls.delete(u);
      },
    },
    console,
    devicePixelRatio: 2,
    performance: { now: () => 0 },
    queueMicrotask,
    requestAnimationFrame(f) { rafCalls++; rafQueue.push(f); return rafCalls; },
    cancelAnimationFrame() {},
    getComputedStyle: () => ({ backgroundColor: '', fontSize: '16px' }),
  };
  win.window = win;
  const instrumented = HOST_SRC.replace('  globalThis.__mbhost = H;', `
    H._texSourceOf = texSourceOf;
    H._uploadVideo = uploadVideo;
    H._views = views;
    H._streams = streams;
    H._STREAM_TEX = STREAM_TEX;
    globalThis.__mbhost = H;`);
  vm.runInNewContext(instrumented, win, { filename: 'host.js' });
  const H = win.__mbhost;
  H.run('stream-layer', () => {}, () => {}, () => {}, () => {}, () => {});
  const outsideEvents = [];
  H.setOutside((kind, id, state) => outsideEvents.push([kind, id, state]));
  const resetCounts = () => { rafCalls = 0; draws2d.length = 0; texUploads.length = 0; outsideEvents.length = 0; };
  return {
    H,
    gl,
    document,
    created,
    draws2d,
    texUploads,
    blobUrls,
    revokedUrls,
    outsideEvents,
    getRafCalls: () => rafCalls,
    flushRafs,
    setContextLost2d: (v) => { contextLost2d = v; },
    resetCounts,
  };
}

test('H.streamLayers returns 2 (sRGB underlay) and mb_web_st_layers forwards it', () => {
  const { H } = makeLayerBrowser();
  assert.equal(H.streamLayers(), 2);

  const memory = new WebAssembly.Memory({ initial: 1 });
  const { bridge } = attachHostBridge(createPionRuntime({ memory }));
  const prev = globalThis.__mbhost;
  globalThis.__mbhost = H;
  try {
    assert.equal(bridge.mb_web_st_layers(), 2);
  } finally {
    if (prev === undefined) delete globalThis.__mbhost;
    else globalThis.__mbhost = prev;
  }
});

test('H.viewOpen(4, sid) validates stream id, creates underlay canvas, and rejects duplicates or closed streams', () => {
  const { H } = makeLayerBrowser();
  assert.equal(H.viewOpen(4, ''), 0);
  assert.equal(H.viewOpen(4, '0'), 0);
  assert.equal(H.viewOpen(4, '-1'), 0);
  assert.equal(H.viewOpen(4, '999'), 0);
  assert.equal(H.viewOpen(4, 'abc'), 0);

  const sid = H.streamOpen();
  const vid = H.viewOpen(4, String(sid));
  assert.ok(vid > 0, 'kind-4 view should open for live stream');
  // Duplicate layer view on the same stream is rejected.
  assert.equal(H.viewOpen(4, String(sid)), 0);

  const v = H._views.get(vid);
  assert.equal(v.kind, 4);
  assert.equal(v.state, 1);
  assert.equal(v.info[6], 1);
  assert.equal(v.el.tagName, 'CANVAS');
  assert.match(v.el.style.cssText, /pointer-events:none/);
  assert.match(v.clip.style.cssText, /background:#000/);

  // Closing the view detaches stream.layerView so a new one can open; closing the stream rejects new opens.
  H.viewClose(vid);
  assert.equal(H._streams.get(sid).layerView, null);
  const vid2 = H.viewOpen(4, String(sid));
  assert.ok(vid2 > 0);
  H.streamClose(sid);
  assert.equal(H.viewOpen(4, String(sid)), 0);
  H.viewClose(vid2);
});

test('H.streamPicture validates inputs, closes rejected pictures, and delivers coalesced OUTSIDE_STREAMED with 0 requestFrame()', async () => {
  const { H, draws2d, texUploads, outsideEvents, getRafCalls, flushRafs, resetCounts } = makeLayerBrowser();

  // Rejected picture for non-existent stream is closed immediately.
  const orphan = mkPicture(320, 180, 0);
  assert.equal(H.streamPicture(999, 1, orphan), false);
  assert.equal(orphan.closed, 1);

  const sid = H.streamOpen();
  const zeroPic = mkPicture(0, 0, -1);
  assert.equal(H.streamPicture(sid, 1, zeroPic), false);
  assert.equal(zeroPic.closed, 1);

  const vid = H.viewOpen(4, String(sid));
  H.viewPlace(vid, 10, 20, 640, 360, 10, 20, 650, 380, true);
  // Drain startup microtasks & initial frame request from H.run() so pending=false before testing.
  await flushMicrotasks();
  flushRafs();
  resetCounts();

  // Burst 3 pictures in one turn: coalesced into 1 OUTSIDE_STREAMED (12) microtask, ZERO requestFrame().
  const f1 = mkPicture(640, 360, 1);
  const f2 = mkPicture(640, 360, 2);
  const f3 = mkPicture(640, 360, 3);
  assert.equal(H.streamPicture(sid, 10, f1), true);
  assert.equal(H.streamPicture(sid, 20, f2), true);
  assert.equal(H.streamPicture(sid, 30, f3), true);
  assert.equal(getRafCalls(), 0, 'layered stream must not call requestFrame() on incoming frames');

  await flushMicrotasks();
  assert.deepEqual(outsideEvents, [[12, sid, 0]], 'multiple frames in one turn coalesce to one OUTSIDE_STREAMED');
  assert.equal(getRafCalls(), 0, 'OUTSIDE_STREAMED delivery must not trigger requestFrame()');
  assert.equal(H.streamNext(sid), 'f 10 640 360');
  assert.equal(H.streamNext(sid), 'f 20 640 360');
  assert.equal(H.streamNext(sid), 'f 30 640 360');
  assert.equal(H.streamNext(sid), '');

  // Latching ts=30 closes skipped f1/f2, draws f3 directly to underlay <canvas> with copy mode, and skips GPU upload.
  H.streamShow(sid, 30);
  assert.equal(f1.closed, 1);
  assert.equal(f2.closed, 1);
  assert.equal(f3.closed, 0);
  assert.equal(draws2d.length, 1);
  assert.equal(draws2d[0].src, f3);
  assert.equal(draws2d[0].w, 640);
  assert.equal(draws2d[0].h, 360);
  assert.equal(draws2d[0].gco, 'copy');
  assert.equal(texUploads.length, 0, 'visible underlay skips eager WebGL2 texImage2D upload');

  // Resolution switch resets canvas dimensions; drawStreamLayer must re-apply globalCompositeOperation = 'copy'.
  const f4 = mkPicture(1280, 720, 4);
  assert.equal(H.streamPicture(sid, 40, f4), true);
  await flushMicrotasks();
  assert.equal(H.streamNext(sid), 'f 40 1280 720');
  H.streamShow(sid, 40);
  assert.equal(f3.closed, 1);
  assert.equal(draws2d.length, 2);
  assert.equal(draws2d[1].w, 1280);
  assert.equal(draws2d[1].h, 720);
  assert.equal(draws2d[1].gco, 'copy', 'resizing canvas must restore globalCompositeOperation=copy before drawImage');
  assert.equal(texUploads.length, 0);

  // Lazy fallback: drawing the stream as a GPU texture (STREAM_TEX + sid) uploads lazily on TEXTURE1.
  const srcObj = H._texSourceOf(H._STREAM_TEX + sid);
  assert.equal(srcObj.shown, f4);
  assert.equal(texUploads.length, 1, 'texSourceOf lazily uploads unuploaded shown frame');
  assert.equal(texUploads[0].src, f4);
  assert.equal(texUploads[0].unit, 0x84c1, 'uploadStream must activate TEXTURE1 before binding so TEXTURE0 is never clobbered');
  // Second texSourceOf with unchanged shownGen does not re-upload.
  H._texSourceOf(H._STREAM_TEX + sid);
  assert.equal(texUploads.length, 1);

  // Closing the kind-4 view restores requestFrame() delivery on subsequent stream pictures.
  H.viewClose(vid);
  resetCounts();
  const f5 = mkPicture(1280, 720, 5);
  assert.equal(H.streamPicture(sid, 50, f5), true);
  assert.equal(getRafCalls(), 1, 'after viewClose, stream reverts to requestFrame() delivery');
  await flushMicrotasks();
  assert.deepEqual(outsideEvents, [], 'no OUTSIDE_STREAMED after layer view closes');

  H.streamClose(sid);
  assert.equal(f4.closed, 1);
  assert.equal(f5.closed, 1);
});

test('frosted glass over a kind-4 hole keeps the hole unpromoted (0 GPU uploads) so the pointer stays visible, while a hidden underlay uploads eagerly', () => {
  const { H } = makeHost({
    w: 320,
    h: 240,
    dpr: 1,
    instrument: (src) => `
      globalThis.Blob = globalThis.Blob || class { constructor(parts, opts) { this.parts = parts; this.type = opts?.type || ''; } };
      globalThis.URL = globalThis.URL || { createObjectURL: () => 'blob:mock-ptr', revokeObjectURL() {} };
    ` + src.replace('  globalThis.__mbhost = H;', `
      if (document && document.body && !document.body.insertBefore) {
        document.body.insertBefore = (c) => c;
      }
      H._views = views;
      H._streams = streams;
      H._VIEW_TEX = VIEW_TEX;
      globalThis.__mbhost = H;`),
  });
  const sid = H.streamOpen();
  const vid = H.viewOpen(4, String(sid));
  H.viewPlace(vid, 0, 0, 320, 240, 0, 0, 320, 240, true);
  H.streamPointer(sid, new Uint8Array([0x89, 0x50, 0x4e, 0x47, 1, 2, 3, 4]), 20, 20, 2, 2);
  H.streamPointerAt(sid, 0.8, 0.8, 1);
  const f1 = mkPicture(320, 240, 1);
  assert.equal(H.streamPicture(sid, 1, f1), true);
  H.streamShow(sid, 1);

  const v = H._views.get(vid);
  const s = H._streams.get(sid);
  assert.equal(v.inPicture, undefined);
  assert.equal(s.uploadedGen, 0, 'visible kind-4 underlay skips eager GPU upload');

  // Present a frame with a kind-9 hole for the kind-4 view partially covered by frosted liquid glass (kind 6):
  // per stream.pion ("a glass over it frosts the canvas alone"), kind-4 must NOT be promoted by withVideoPictures
  // into an opaque GPU picture on the main canvas (which would occlude the underlay pointer <img>).
  const hole = inst(0, 0, 320, 240, 9);
  hole[20] = H._VIEW_TEX + vid;
  const glass = liquid(20, 20, 60, 40, -1);
  glass[7] = 9;
  const shapes = [hole, glass];
  H.renderDirty(0, 0, -1, -1);
  assert.equal(H.present(new Float64Array(shapes.flatMap((a) => [...a])), shapes.length, 1, 1, 1), 'presented');
  assert.ok(!v.inPicture, 'frosted glass over a kind-4 hole must NOT promote it into an opaque GPU picture');
  assert.equal(v.tex, undefined, 'kind-4 view must perform 0 GPU texture uploads on frosted glass');
  assert.equal(s.uploadedGen, 0, 'stream must perform 0 GPU uploads while underlay is visible');
  assert.ok(v.pointerEl && v.pointerEl.style.display === 'block', 'remote pointer <img> remains visible on underlay');

  // When the underlay is hidden, streamShow must upload directly to the stream GPU texture.
  H.viewPlace(vid, 0, 0, 320, 240, 0, 0, 320, 240, false);
  const prevGen = s.uploadedGen;
  const f2 = mkPicture(320, 240, 2);
  H.streamPicture(sid, 2, f2);
  H.streamShow(sid, 2);
  assert.equal(s.uploadedGen, s.shownGen, 'hidden layer must upload shown frame eagerly');
  assert.ok(s.uploadedGen > prevGen);

  H.viewClose(vid);
  H.streamClose(sid);
});

test('WebGPU device loss resets stream.uploadedGen in lockstep with host.js', () => {
  assert.match(WGPU_SRC, /for \(const s of streams\.values\(\)\) \{[\s\S]{0,160}s\.uploadedGen = 0;/,
    'destroyWgpuDevice must reset uploadedGen so texSourceOf lazily re-uploads after recovery');
  assert.match(HOST_SRC, /if \(s && s\.shown && s\.uploadedGen !== s\.shownGen\) uploadStream\(s\);/,
    'texSourceOf must lazily upload unuploaded shown stream frames');
});

test('H.streamPointer and H.streamPointerAt render, position, move, hide, and clean up over kind-4 underlay', () => {
  const { H, blobUrls, revokedUrls, draws2d } = makeLayerBrowser();
  const pngA = new Uint8Array([0x89, 0x50, 0x4e, 0x47, 1, 2, 3, 4]);
  const pngB = new Uint8Array([0x89, 0x50, 0x4e, 0x47, 5, 6, 7, 8]);

  // 1) Set pointer image + position BEFORE viewOpen(4): preserved and applied once placed.
  const sid = H.streamOpen();
  H.streamPointer(sid, pngA, 24, 24, 4, 6);
  H.streamPointerAt(sid, 0.5, 0.25, 1);
  assert.equal(blobUrls.size, 1);
  const urlA = [...blobUrls.keys()][0];

  const vid = H.viewOpen(4, String(sid));
  const v = H._views.get(vid);
  assert.ok(v.pointerEl, 'pointer <img> should be created inside clip on viewOpen when pointer was set beforehand');
  assert.equal(v.pointerEl.tagName, 'IMG');
  assert.equal(v.pointerEl.src, urlA);
  assert.equal(v.pointerEl.style.display, 'none', 'hidden until viewPlace gives placed rect');
  assert.equal(v.clip.children.at(-1), v.pointerEl, 'pointer <img> must sit above underlay <canvas> inside clip');

  // Place at (100, 50, 400, 200) clipped at (120, 60, 500, 250):
  // left = (100 - 120) + 0.5 * 400 - 4 = 176px, top = (50 - 60) + 0.25 * 200 - 6 = 34px.
  H.viewPlace(vid, 100, 50, 400, 200, 120, 60, 500, 250, true);
  assert.equal(v.pointerEl.style.display, 'block');
  assert.equal(v.pointerEl.style.left, '176px');
  assert.equal(v.pointerEl.style.top, '34px');
  assert.equal(v.pointerEl.style.width, '24px');
  assert.equal(v.pointerEl.style.height, '24px');

  // 2) Move pointer without changing image: updates coordinates, does not re-create blob URL.
  H.streamPointerAt(sid, 0.75, 0.5, 1);
  assert.equal(v.pointerEl.style.left, '276px');
  assert.equal(v.pointerEl.style.top, '84px');
  assert.equal(blobUrls.size, 1);

  // 3) Re-placing the layer (zoom/pan) automatically repositions the pointer.
  H.viewPlace(vid, 10, 20, 800, 400, 10, 20, 810, 420, true);
  assert.equal(v.pointerEl.style.left, '596px'); // 0 + 0.75 * 800 - 4
  assert.equal(v.pointerEl.style.top, '194px'); // 0 + 0.5 * 400 - 6

  // 4) Replace pointer image: revokes old blob URL, applies new image & hotspot.
  H.streamPointer(sid, pngB, 32, 16, 8, 2);
  assert.deepEqual(revokedUrls, [urlA]);
  assert.equal(blobUrls.size, 1);
  const urlB = [...blobUrls.keys()][0];
  assert.equal(v.pointerEl.src, urlB);
  assert.equal(v.pointerEl.style.width, '32px');
  assert.equal(v.pointerEl.style.height, '16px');
  assert.equal(v.pointerEl.style.left, '592px'); // 0.75 * 800 - 8
  assert.equal(v.pointerEl.style.top, '198px'); // 0.5 * 400 - 2

  // 5) Hide pointer via streamPointerAt(..., 0) or non-finite coords, then show again.
  H.streamPointerAt(sid, 0.25, 0.5, 0);
  assert.equal(v.pointerEl.style.display, 'none');
  H.streamPointerAt(sid, Number.NaN, 0.5, 1);
  assert.equal(v.pointerEl.style.display, 'none');
  H.streamPointerAt(sid, 0.25, 0.5, 1);
  assert.equal(v.pointerEl.style.display, 'block');
  assert.equal(v.pointerEl.style.left, '192px');

  // 6) Clear pointer image with empty PNG: hides pointer and revokes blob URL.
  H.streamPointer(sid, new Uint8Array(0), 0, 0, 0, 0);
  assert.equal(v.pointerEl.style.display, 'none');
  assert.equal(blobUrls.size, 0);
  assert.equal(revokedUrls.length, 2);

  // 7) Bridge forwarding: mb_web_st_pointer & mb_web_st_pointer_at call H.streamPointer / H.streamPointerAt.
  const memory = new WebAssembly.Memory({ initial: 1 });
  const u8 = new Uint8Array(memory.buffer);
  u8.set(pngA, 64);
  const { bridge } = attachHostBridge(createPionRuntime({ memory }));
  const prev = globalThis.__mbhost;
  globalThis.__mbhost = H;
  try {
    bridge.mb_web_st_pointer(sid, 64, pngA.length, 20, 20, 2, 3);
    bridge.mb_web_st_pointer_at(sid, 0.5, 0.5, 1);
    assert.equal(v.pointerEl.style.display, 'block');
    assert.equal(v.pointerEl.style.left, '398px'); // 0.5 * 800 - 2
    assert.equal(v.pointerEl.style.top, '197px'); // 0.5 * 400 - 3
  } finally {
    if (prev === undefined) delete globalThis.__mbhost;
    else globalThis.__mbhost = prev;
  }

  // 8) contextrestored redraws the paused shown frame on kind-4 canvas.
  const pic = mkPicture(320, 180, 77);
  H.streamPicture(sid, 100, pic);
  H.streamShow(sid, 100);
  const beforeDraws = draws2d.length;
  for (const fn of v.el.listeners.get('contextrestored') || []) fn();
  assert.equal(draws2d.length, beforeDraws + 1, 'contextrestored must redraw current shown frame');

  // 9) viewClose removes pointerEl cleanly; streamClose revokes remaining blob URL.
  const pEl = v.pointerEl;
  H.viewClose(vid);
  assert.equal(pEl.removed, true);
  assert.equal(v.pointerEl, null);
  // Re-opening a view reuses the stream's live pointer; streamClose removes it and revokes the URL.
  const vid2 = H.viewOpen(4, String(sid));
  const v2 = H._views.get(vid2);
  const pEl2 = v2.pointerEl;
  assert.ok(pEl2);
  H.streamClose(sid);
  assert.equal(pEl2.removed, true);
  assert.equal(blobUrls.size, 0, 'streamClose must revoke pointer blob URL');
  H.viewClose(vid2);
});
