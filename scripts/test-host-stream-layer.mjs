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
    HTMLVideoElement: Video,
    MediaStream: FakeMedia,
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
    flushRafs, rafQueue,
    setContextLost2d: (v) => { contextLost2d = v; },
    resetCounts,
  };
}

class Video extends EventTarget {
  readyState = 0;
  videoWidth = 0;
  videoHeight = 0;
  currentTime = 0;
  paused = true;
  pending = null;
  requestVideoFrameCallback(callback) {
    assert.equal(this.pending, null);
    this.pending = callback;
    return 0;
  }
  cancelVideoFrameCallback(id) { assert.equal(id, 0); this.pending = null; }
  show(w, h) {
    this.readyState = 2;
    this.videoWidth = w;
    this.videoHeight = h;
    const callback = this.pending;
    this.pending = null;
    callback();
  }
}

class FakeMedia {}

test('rejected playback releases the owned video, reports once and allows immediate reuse', async () => {
  const { H, document } = makeLayerBrowser();
  const id = H.streamOpen(), media = new FakeMedia();
  const owned = new Video();
  owned.play = () => Promise.reject(new Error('play denied'));
  owned.pause = () => { owned.paused = true; };
  document.createElement = () => owned;
  assert.equal(H.streamBindVideo(id, media), true);
  await flushMicrotasks();
  assert.equal(owned.srcObject, null);
  assert.equal(owned.pending, null);
  assert.equal(H.streamNext(id), 'b');
  assert.equal(H.streamNext(id), '');
  assert.equal(H.streamBindVideo(id, media), true);
  await flushMicrotasks();
  const borrowed = new Video();
  assert.equal(H.streamBindVideo(id, borrowed), true);
  assert.equal(H.streamNext(id), '');
  borrowed.show(40, 30);
  assert.match(H.streamNext(id), /^f [0-9]+ 40 30$/);
  H.streamUnbindVideo(id);
  assert.equal(H.streamBindVideo(id, media), true);
  await flushMicrotasks();
  assert.equal(H.streamPicture(id, 4, mkPicture()), true);
  H.streamUnbindVideo(id);
  assert.equal(H.streamNext(id), 'f 4 640 360');
  H.streamClose(id);
});

test('external videos share one context, update lazily, fence late frames and release on close or stop', () => {
  const { H, gl, texUploads, resetCounts } = makeLayerBrowser();
  const players = Array.from({ length: 17 }, () => [H.streamOpen(), new Video()]);
  const deleted = [];
  gl.deleteTexture = t => deleted.push(t);
  resetCounts();
  for (const [id, video] of players) {
    assert.equal(H.streamBindVideo(id, video, 3), true);
    assert.equal(H._texSourceOf(H._STREAM_TEX + id), null);
    video.show(0, 240);
    assert.equal(H.streamNext(id), '');
    video.show(320, 240);
    assert.equal(H.streamNext(id), 'f 1 320 240');
    const texture = H._texSourceOf(H._STREAM_TEX + id).tex;
    assert.equal(H._texSourceOf(H._STREAM_TEX + id).tex, texture);
    video.show(320, 240);
    video.show(320, 240);
    assert.equal(H.streamNext(id), '');
    assert.equal(H._texSourceOf(H._STREAM_TEX + id).tex, texture);
    assert.equal(H.streamVideoStats(id).framesUploaded, 2);
    assert.equal(texUploads.at(-1).src, video);
  }
  assert.equal(texUploads.length, 34);
  const [id, old] = players[0], late = old.pending;
  const next = new Video();
  old.show(640, 480);
  H.streamUnbindVideo(id, 3);
  assert.equal(old.pending, null);
  assert.equal(H.streamNext(id), '');
  assert.equal(H.streamBindVideo(id, next, 4), true);
  assert.equal(H.streamBindVideo(id, old, 3), false);
  H.streamUnbindVideo(id, 3);
  late();
  old.dispatchEvent(new Event('playing'));
  assert.equal(old.pending, null);
  assert.equal(H._texSourceOf(H._STREAM_TEX + id), null);
  next.show(160, 120);
  assert.equal(H.streamNext(id), 'f 5 160 120');
  H._texSourceOf(H._STREAM_TEX + id);
  assert.equal(texUploads.at(-1).src, next);
  const pic = mkPicture();
  assert.equal(H.streamPicture(id, 1, pic), false);
  assert.equal(pic.closed, 1);
  H.streamClose(id);
  assert.equal(next.pending, null);
  H.stop();
  assert.ok(players.every(([, video]) => !video.pending));
  assert.equal(new Set(deleted).size, 18);
});

test('Wasm video bridge resolves an element by id and the fallback sleeps when paused', () => {
  const { H, rafQueue, texUploads, resetCounts } = makeLayerBrowser();
  const memory = new WebAssembly.Memory({ initial: 1 });
  const { bridge } = attachHostBridge(createPionRuntime({ memory }));
  new Uint8Array(memory.buffer, 64, 5).set(new TextEncoder().encode('video'));
  const video = new Video(), id = H.streamOpen();
  Object.assign(video, { requestVideoFrameCallback: undefined, videoWidth: 80, videoHeight: 60, readyState: 2 });
  const previous = globalThis.__mbhost, doc = globalThis.document;
  globalThis.__mbhost = H;
  globalThis.document = { getElementById: name => name === 'video' ? video : null };
  try {
    resetCounts();
    assert.equal(bridge.mb_web_st_bind_video(id, 64n, 4n), 0);
    assert.equal(bridge.mb_web_st_bind_video(id, 64n, 5n), 1);
    const sample = () => H._texSourceOf(H._STREAM_TEX + id);
    sample();
    const idle = rafQueue.length;
    video.paused = false;
    video.dispatchEvent(new Event('playing'));
    rafQueue.pop()();
    sample();
    assert.equal(texUploads.length, 1);
    video.currentTime = 1;
    video.paused = true;
    rafQueue.pop()();
    sample();
    assert.equal(texUploads.length, 2);
    assert.equal(rafQueue.length, idle);
    bridge.mb_web_st_unbind_video(id);
    assert.equal(sample().tex, null);
    video.dispatchEvent(new Event('seeked'));
    assert.equal(sample().tex, null);
    H.streamClose(id);
  } finally {
    if (previous === undefined) delete globalThis.__mbhost; else globalThis.__mbhost = previous;
    if (doc === undefined) delete globalThis.document; else globalThis.document = doc;
  }
});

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

test('same-rAF coalescing: visible streamShow defers to next rAF (0 UI frames when idle, 0 extra rAFs when UI frame pending)', async () => {
  const { H, document, draws2d, getRafCalls, flushRafs, resetCounts } = makeLayerBrowser();
  let frameCalls = 0;
  H.run('stream-raf', () => { frameCalls++; }, () => {}, () => {}, () => {}, () => {});
  document.visibilityState = 'visible';

  const sid = H.streamOpen();
  const vid = H.viewOpen(4, String(sid));
  H.viewPlace(vid, 0, 0, 640, 360, 0, 0, 640, 360, true);
  await flushMicrotasks();
  flushRafs();
  resetCounts();
  frameCalls = 0;

  // 1) UI idle (pending=false): two rapid streamShow calls coalesce into 1 underlay rAF and 0 cb.frame() calls.
  const f1 = mkPicture(640, 360, 1);
  const f2 = mkPicture(640, 360, 2);
  H.streamPicture(sid, 10, f1);
  H.streamPicture(sid, 20, f2);
  H.streamShow(sid, 10);
  H.streamShow(sid, 20);
  assert.equal(draws2d.length, 0, 'visible streamShow outside a frame must defer draw to rAF');
  assert.equal(getRafCalls(), 1, 'multiple streamShow calls in one turn coalesce into 1 rAF');
  flushRafs();
  assert.equal(frameCalls, 0, 'underlay rAF must not run UI cb.frame()');
  assert.equal(draws2d.length, 1, 'coalesced rAF draws the latest shown frame once');
  assert.equal(draws2d[0].src, f2);

  // 2) UI frame already pending (pending=true): streamShow schedules 0 extra rAFs and flushes inside tick().
  resetCounts();
  frameCalls = 0;
  H.requestFrame();
  assert.equal(getRafCalls(), 1);
  const f3 = mkPicture(640, 360, 3);
  H.streamPicture(sid, 30, f3);
  H.streamShow(sid, 30);
  assert.equal(getRafCalls(), 1, 'streamShow while pending=true must not schedule a separate rAF');
  assert.equal(draws2d.length, 0);
  flushRafs();
  assert.equal(frameCalls, 1, 'main UI frame runs once');
  assert.equal(draws2d.length, 1, 'underlay flushes inside the same tick() callback');
  assert.equal(draws2d[0].src, f3);

  H.viewClose(vid);
  H.streamClose(sid);
});

test('WebGL2 Catmull-Rom physical-pixel underlay: sizes to placed*dpr, redraws on resize, and releases GL resources on viewClose', async () => {
  const gl2Calls = {
    uploads: [],
    draws: 0,
    viewports: [],
    deletedTex: 0,
    deletedProg: 0,
    deletedVao: 0,
    lostCtx: 0,
    shaderSrcs: [],
  };
  const mkGl2 = () => ({
    VERTEX_SHADER: 0x8b31,
    FRAGMENT_SHADER: 0x8b30,
    LINK_STATUS: 0x8b82,
    TEXTURE0: 0x84c0,
    TEXTURE_2D: 0x0de1,
    TEXTURE_MIN_FILTER: 0x2801,
    TEXTURE_MAG_FILTER: 0x2800,
    TEXTURE_WRAP_S: 0x2802,
    TEXTURE_WRAP_T: 0x2803,
    LINEAR: 0x2601,
    CLAMP_TO_EDGE: 0x812f,
    RGBA: 0x1908,
    UNSIGNED_BYTE: 0x1401,
    TRIANGLES: 0x0004,
    UNPACK_PREMULTIPLY_ALPHA_WEBGL: 0x9241,
    drawingBufferColorSpace: 'srgb',
    unpackColorSpace: 'srgb',
    isContextLost: () => false,
    getParameter: () => 8192,
    createShader: () => ({}),
    shaderSource: (_s, src) => gl2Calls.shaderSrcs.push(src),
    compileShader() {},
    createProgram: () => ({}),
    attachShader() {},
    linkProgram() {},
    deleteShader() {},
    getProgramParameter: () => true,
    deleteProgram: () => { gl2Calls.deletedProg++; },
    createTexture: () => ({}),
    deleteTexture: () => { gl2Calls.deletedTex++; },
    createVertexArray: () => ({}),
    deleteVertexArray: () => { gl2Calls.deletedVao++; },
    bindVertexArray() {},
    activeTexture() {},
    bindTexture() {},
    texParameteri() {},
    pixelStorei() {},
    texImage2D: (_t, _l, _i, _f, _ty, src) => gl2Calls.uploads.push(src),
    getUniformLocation: (_p, name) => name,
    viewport: (x, y, w, h) => gl2Calls.viewports.push([x, y, w, h]),
    useProgram() {},
    uniform1i() {},
    uniform2f() {},
    uniform1f() {},
    drawArrays: () => { gl2Calls.draws++; },
    getExtension: (name) => (name === 'WEBGL_lose_context' ? { loseContext: () => { gl2Calls.lostCtx++; } } : null),
  });

  const { H } = makeLayerBrowser();
  const sid = H.streamOpen();
  const vid = H.viewOpen(4, String(sid));
  const v = H._views.get(vid);
  const gl2 = mkGl2();
  const origGetContext = v.el.getContext.bind(v.el);
  v.el.getContext = (type, opts) => (type === 'webgl2' ? gl2 : origGetContext(type, opts));

  // Place at 640x360 CSS on dpr=2 -> physical 1280x720 canvas for 640x360 video (Catmull-Rom upscale).
  H.viewPlace(vid, 0, 0, 640, 360, 0, 0, 640, 360, true);
  const f1 = mkPicture(640, 360, 11);
  H.streamPicture(sid, 10, f1);
  H.streamShow(sid, 10);
  assert.equal(v.el.width, 1280);
  assert.equal(v.el.height, 720);
  assert.equal(gl2Calls.draws, 1);
  assert.deepEqual(gl2Calls.viewports.at(-1), [0, 0, 1280, 720]);
  assert.equal(gl2Calls.uploads.length, 1);
  assert.ok(gl2Calls.shaderSrcs.some((s) => s.includes('mb_sample_pic')), 'WebGL2 underlay must use Catmull-Rom shader');

  // Resizing via viewPlace redraws paused frame at new physical dimensions without re-uploading texture.
  H.viewPlace(vid, 0, 0, 800, 450, 0, 0, 800, 450, true);
  assert.equal(v.el.width, 1600);
  assert.equal(v.el.height, 900);
  assert.equal(gl2Calls.draws, 2);
  assert.equal(gl2Calls.uploads.length, 1, 'resize redraw must reuse already-uploaded texture for same shownGen');

  // Closing the view frees WebGL2 objects and releases the context slot.
  H.viewClose(vid);
  assert.equal(gl2Calls.deletedTex, 1);
  assert.equal(gl2Calls.deletedProg, 1);
  assert.equal(gl2Calls.deletedVao, 1);
  assert.equal(gl2Calls.lostCtx, 1);
  H.streamClose(sid);
});

test('WebGPU stream underlay contract: Catmull-Rom WGSL, skipInvalidate upload, clear loadOp, and fallback cleanup', () => {
  assert.match(WGPU_SRC, /function wgpuUploadStream\(s, video = null, skipInvalidate = false\)/);
  assert.match(WGPU_SRC, /if \(!video && !skipInvalidate\) invalidateWgpuSurfaces\(true\);/);
  assert.match(WGPU_SRC, /function wgpuDrawStreamLayer\(s, v, targetW, targetH, wantP3Override\)/);
  assert.match(WGPU_SRC, /loadOp:\s*'clear'/);
  assert.doesNotMatch(WGPU_SRC, /loadOp:\s*'dont-care'/);
  assert.match(WGPU_SRC, /st\.streamLayerPipe && st\.streamLayerPipe\.ubo/);
  assert.match(WGPU_SRC, /v\.wgpuCtx\.unconfigure\(\)/);
  assert.match(HOST_SRC, /replaceStreamLayerCanvas\(lv\)/, 'fallbackToWebGL2 must replace WebGPU-bound kind-4 canvas');
  const glFn = HOST_SRC.slice(HOST_SRC.indexOf('function glDrawStreamLayer('), HOST_SRC.indexOf('const dirtyStreamLayers ='));
  assert.doesNotMatch(glFn, /powerPreference/, 'kind-4 WebGL2 underlay must not force powerPreference: high-performance');
});

test('kind-4 underlay: 2D move skip, WebGL2 context cap + link-fail 2D fallback, and H.stop guard', async () => {
  const { H, flushRafs, draws2d, resetCounts } = makeLayerBrowser();
  // 1. 2D fallback moves must not redraw a still picture.
  const sid2d = H.streamOpen();
  const vid2d = H.viewOpen(4, String(sid2d));
  H.viewPlace(vid2d, 0, 0, 640, 360, 0, 0, 640, 360, true);
  H.streamPicture(sid2d, 1, mkPicture(1920, 1080, 1));
  H.streamShow(sid2d, 1);
  flushRafs();
  assert.equal(draws2d.length, 1);
  resetCounts();
  for (let i = 1; i <= 10; i++) {
    H.viewPlace(vid2d, i, 0, 640, 360, i, 0, 640 + i, 360, true);
    flushRafs();
  }
  assert.equal(draws2d.length, 0, 'moving a 2D-fallback kind-4 layer without resizing must not redraw');
  H.viewClose(vid2d);
  H.streamClose(sid2d);

  // 2. WebGL2 context cap (max 4 concurrent kind-4 WebGL2 contexts) and slot release on viewClose.
  let gl2Created = 0;
  let gl2Lost = 0;
  const mkSimpleGl2 = (linkOk = true, shaderCounter = null) => ({
    VERTEX_SHADER: 0x8b31, FRAGMENT_SHADER: 0x8b30, LINK_STATUS: 0x8b82,
    TEXTURE0: 0x84c0, TEXTURE_2D: 0x0de1, TEXTURE_MIN_FILTER: 0x2801, TEXTURE_MAG_FILTER: 0x2800,
    TEXTURE_WRAP_S: 0x2802, TEXTURE_WRAP_T: 0x2803, LINEAR: 0x2601, CLAMP_TO_EDGE: 0x812f,
    RGBA: 0x1908, UNSIGNED_BYTE: 0x1401, TRIANGLES: 0x0004, UNPACK_PREMULTIPLY_ALPHA_WEBGL: 0x9241,
    drawingBufferColorSpace: 'srgb', unpackColorSpace: 'srgb',
    isContextLost: () => false, getParameter: () => 8192,
    createShader: () => { if (shaderCounter) shaderCounter.n++; return {}; },
    shaderSource() {}, compileShader() {}, createProgram: () => ({}), attachShader() {},
    linkProgram() {}, deleteShader() {}, getProgramParameter: () => linkOk,
    deleteProgram() {}, createTexture: () => ({}), deleteTexture() {},
    createVertexArray: () => ({}), deleteVertexArray() {}, bindVertexArray() {},
    activeTexture() {}, bindTexture() {}, texParameteri() {}, pixelStorei() {},
    texImage2D() {}, getUniformLocation: (_p, name) => name, viewport() {},
    useProgram() {}, uniform1i() {}, uniform2f() {}, uniform1f() {}, drawArrays() {},
    getExtension: () => ({ loseContext() { gl2Lost++; } }),
  });
  const opened = [];
  resetCounts();
  for (let i = 0; i < 6; i++) {
    const sid = H.streamOpen();
    const vid = H.viewOpen(4, String(sid));
    const v = H._views.get(vid);
    const orig = v.el.getContext.bind(v.el);
    v.el.getContext = (type, opts) => {
      if (type === 'webgl2') {
        assert.equal(opts && opts.powerPreference, undefined, 'must not pass powerPreference');
        gl2Created++;
        return mkSimpleGl2(true);
      }
      return orig(type, opts);
    };
    H.viewPlace(vid, 0, 0, 320, 180, 0, 0, 320, 180, true);
    H.streamPicture(sid, 1, mkPicture(640, 360, i));
    H.streamShow(sid, 1);
    opened.push({ sid, vid, v });
  }
  flushRafs();
  assert.equal(gl2Created, 4, 'kind-4 WebGL2 contexts must be capped at 4');
  assert.equal(draws2d.length, 2, 'layers beyond the cap must fall back cleanly to 2D');
  for (const { sid, vid } of opened) { H.viewClose(vid); H.streamClose(sid); }
  assert.equal(gl2Lost, 4, 'viewClose must release every kind-4 WebGL2 context');

  // 3. WebGL2 link failure replaces canvas, locks 2D fallback, compiles shaders once, draws every frame.
  resetCounts();
  const shaderCounter = { n: 0 };
  const sidFail = H.streamOpen();
  const vidFail = H.viewOpen(4, String(sidFail));
  const vFail = H._views.get(vidFail);
  const origFail = vFail.el.getContext.bind(vFail.el);
  const firstCanvas = vFail.el;
  vFail.el.getContext = (type, opts) => (type === 'webgl2' ? mkSimpleGl2(false, shaderCounter) : origFail(type, opts));
  H.viewPlace(vidFail, 0, 0, 640, 360, 0, 0, 640, 360, true);
  for (let k = 1; k <= 5; k++) {
    H.streamPicture(sidFail, k, mkPicture(640, 360, k));
    H.streamShow(sidFail, k);
    flushRafs();
  }
  assert.notEqual(vFail.el, firstCanvas, 'link failure must replace the WebGL2-bound canvas');
  assert.equal(shaderCounter.n, 2, 'link failure must lock 2D fallback and never recompile shaders');
  assert.equal(draws2d.length, 5, 'all 5 frames must render via 2D fallback with zero black frames');

  // 4. H.stop() releases active kind-4 WebGL2 contexts and suppresses subsequent draws.
  const sidStop = H.streamOpen();
  const vidStop = H.viewOpen(4, String(sidStop));
  const vStop = H._views.get(vidStop);
  const origStop = vStop.el.getContext.bind(vStop.el);
  vStop.el.getContext = (type, opts) => (type === 'webgl2' ? mkSimpleGl2(true) : origStop(type, opts));
  H.viewPlace(vidStop, 0, 0, 640, 360, 0, 0, 640, 360, true);
  H.streamPicture(sidStop, 1, mkPicture(640, 360, 1));
  H.streamShow(sidStop, 1);
  flushRafs();
  const lostBeforeStop = gl2Lost;
  H.stop();
  assert.equal(gl2Lost, lostBeforeStop + 1, 'H.stop() must release remaining kind-4 WebGL2 contexts');
  resetCounts();
  const sFail = H._streams.get(sidFail);
  sFail.decoded.push({ ts: 99, frame: mkPicture(640, 360, 99), w: 640, h: 360 });
  H.streamShow(sidFail, 99);
  flushRafs();
  assert.equal(draws2d.length, 0, 'H.stop() must suppress subsequent stream layer draws');
});

test('kind-4 underlay: same-vsync cadence (present and page rAF), paused dpr resize, and popup dpr/gamut isolation', async () => {
  // Real-semantics rAF clock where a rAF queued inside a frame runs on the NEXT vsync.
  let now = 1000, seq = 0, vs = 0, inRaf = false;
  const q = new Map();
  const clock = {
    raf(fn) { const id = ++seq; q.set(id, fn); return id; },
    caf(id) { q.delete(id); },
    pendingCount: () => q.size,
    shownAt: () => (inRaf ? vs : vs + 1),
    async frame() {
      now += 1000 / 60;
      vs++;
      inRaf = true;
      for (const [id, fn] of [...q]) {
        if (!q.has(id)) continue;
        q.delete(id);
        fn(now);
        await flushMicrotasks();
      }
      inRaf = false;
      return vs;
    },
  };
  const draws = [];
  const decoders = [];
  let glLost = 0;
  class VideoDecoder {
    static async isConfigSupported() { return { supported: true }; }
    constructor(o) { this.o = o; this.state = 'configured'; decoders.push(this); }
    configure() {}
    decode() {}
    close() { this.state = 'closed'; }
  }
  class EncodedVideoChunk { constructor(o) { Object.assign(this, o); } }

  const mkCanvas = (tag = 'div', box = { width: 640, height: 360 }) => {
    const el = {
      tagName: tag.toUpperCase(), style: {}, children: [], listeners: new Map(), attributes: [],
      setAttribute() {}, appendChild(c) { this.children.push(c); return c; },
      insertBefore(c) { this.children.push(c); return c; }, remove() {},
      addEventListener(n, f) { this.listeners.set(n, [...(this.listeners.get(n) || []), f]); },
      removeEventListener() {},
      getBoundingClientRect: () => ({ width: box.width, height: box.height, left: 0, top: 0 }),
    };
    if (tag === 'canvas') {
      let _w = 0, _h = 0, ctxGl = null;
      Object.defineProperty(el, 'width', { get: () => _w, set: (v) => { _w = v; }, enumerable: true });
      Object.defineProperty(el, 'height', { get: () => _h, set: (v) => { _h = v; }, enumerable: true });
      el.getContext = (type) => {
        if (type !== 'webgl2') return null;
        if (!ctxGl) {
          let lastTs = null;
          const target = {
            VERTEX_SHADER: 0x8b31, FRAGMENT_SHADER: 0x8b30, LINK_STATUS: 0x8b82,
            TEXTURE0: 0x84c0, TEXTURE1: 0x84c1, TEXTURE_2D: 0x0de1, RGBA: 0x1908, UNSIGNED_BYTE: 0x1401,
            TEXTURE_MIN_FILTER: 0x2801, TEXTURE_MAG_FILTER: 0x2800, TEXTURE_WRAP_S: 0x2802, TEXTURE_WRAP_T: 0x2803,
            LINEAR: 0x2601, CLAMP_TO_EDGE: 0x812f, TRIANGLES: 0x0004, UNPACK_PREMULTIPLY_ALPHA_WEBGL: 0x9241,
            drawingBufferColorSpace: 'srgb', unpackColorSpace: 'srgb',
          };
          ctxGl = new Proxy(target, {
            get(t, k) {
              if (k in t) return t[k];
              if (k === 'getShaderParameter' || k === 'getProgramParameter') return () => true;
              if (k === 'isContextLost') return () => false;
              if (k === 'getParameter') return () => 8192;
              if (k === 'texImage2D') return (...a) => {
                const src = a[a.length - 1];
                lastTs = src && (src.timestamp != null ? src.timestamp : src.tag);
              };
              if (k === 'drawArrays') return () => {
                draws.push({ el, ts: lastTs, w: _w, h: _h, cs: t.drawingBufferColorSpace, vs: clock.shownAt() });
              };
              if (k === 'getExtension') return () => ({ loseContext() { glLost++; } });
              return () => ({});
            },
          });
        }
        return ctxGl;
      };
    }
    return el;
  };
  const mkDoc = (title) => {
    const c = mkCanvas('canvas');
    return {
      title, body: mkCanvas('body'), head: mkCanvas('head'), documentElement: mkCanvas('html'),
      hidden: false, visibilityState: 'visible',
      createElement: (t) => mkCanvas(t),
      getElementById: (id) => (id === 'c' ? c : mkCanvas('textarea')),
      addEventListener() {}, removeEventListener() {},
    };
  };
  const doc = mkDoc('sync-main');
  let childWin = null;
  const win = {
    ...mkCanvas('window'), document: doc, innerWidth: 640, innerHeight: 360, closed: false,
    navigator: { platform: 'MacIntel', webdriver: false }, location: { search: '?INVAR_WEB_BACKEND=webgl2' },
    URLSearchParams, Intl, Blob, URL: { createObjectURL: () => 'blob:x', revokeObjectURL() {} },
    console, devicePixelRatio: 1, performance: { now: () => now, timeOrigin: 0 },
    matchMedia: (qStr) => ({ matches: qStr.includes('p3'), addEventListener() {}, removeEventListener() {} }),
    open: () => {
      const cdoc = mkDoc('sync-popup');
      childWin = {
        ...mkCanvas('window', { width: 600, height: 400 }), document: cdoc,
        innerWidth: 600, innerHeight: 400, closed: false, screenX: 100, screenY: 100,
        devicePixelRatio: 1, performance: { now: () => now, timeOrigin: 0 },
        matchMedia: () => ({ matches: false, addEventListener() {}, removeEventListener() {} }),
        requestAnimationFrame: (f) => clock.raf(f), cancelAnimationFrame: (i) => clock.caf(i),
        getComputedStyle: () => ({ backgroundColor: '', fontSize: '16px' }),
        focus() {}, close() { this.closed = true; },
      };
      childWin.window = childWin;
      return childWin;
    },
    queueMicrotask, requestAnimationFrame: (f) => clock.raf(f), cancelAnimationFrame: (i) => clock.caf(i),
    getComputedStyle: () => ({ backgroundColor: '', fontSize: '16px' }),
    VideoDecoder, EncodedVideoChunk,
  };
  win.window = win;
  const instrumented = HOST_SRC.replace('  globalThis.__mbhost = H;', '  H._views = views; globalThis.__mbhost = H;');
  vm.runInNewContext(instrumented, win, { filename: 'host.js' });
  const H = win.__mbhost;
  let onFrame = () => {};
  H.run('sync-main', (...a) => onFrame(...a), () => {}, () => {}, () => {}, () => {});
  H.setOutside((kind, id) => {
    if (kind !== 12) return;
    for (let e; (e = H.streamNext(id));) {
      const w = e.split(' ');
      if (w[0] === 'f') H.streamShow(id, +w[1]);
    }
  });
  await clock.frame();

  // 1. Paced H.264 frames emitted inside present() rAF all draw on the same vsync (0 drops).
  const sid = H.streamOpen();
  const vid = H.viewOpen(4, String(sid));
  const v = H._views.get(vid);
  H.viewPlace(vid, 0, 0, 640, 360, 0, 0, 640, 360, true);
  await clock.frame();
  H.streamH264(sid, [1, 0x64, 0, 0x2a, 1, 2, 3, 4], 1920, 1080);
  draws.length = 0;
  for (let k = 0; k < 20; k++) {
    const ts = Math.round(k * (1000 / 60) * 1000);
    H.streamFrame(sid, [0], k === 0, ts);
    decoders.at(-1).o.output({ timestamp: ts, displayWidth: 1920, displayHeight: 1080, width: 1920, height: 1080, close() {} });
    await flushMicrotasks();
    await clock.frame();
  }
  const drawnOnLayer = new Set(draws.filter((d) => d.el === v.el && d.ts != null).map((d) => d.ts));
  assert.equal(drawnOnLayer.size, 20, 'all 20 60fps frames emitted inside present() rAF must reach the underlay');

  // 2. A page calling H.streamPicture + H.streamShow from its own rAF callback delivers frames without dropping every other one, and settles once playback stops.
  const sidRaf = H.streamOpen();
  const vidRaf = H.viewOpen(4, String(sidRaf));
  const vRaf = H._views.get(vidRaf);
  H.viewPlace(vidRaf, 0, 0, 640, 360, 0, 0, 640, 360, true);
  await clock.frame();
  draws.length = 0;
  let sent = 0;
  const pushFromPageRaf = () => {
    if (sent >= 20) return;
    clock.raf(pushFromPageRaf);
    sent++;
    H.streamPicture(sidRaf, sent, mkPicture(1920, 1080, sent));
    H.streamShow(sidRaf, sent);
  };
  clock.raf(pushFromPageRaf);
  for (let k = 0; k < 22; k++) await clock.frame();
  const drawnFromPageRaf = new Set(draws.filter((d) => d.el === vRaf.el && d.ts != null).map((d) => d.ts));
  assert.ok(drawnFromPageRaf.size >= 19, `page-rAF H.streamPicture must not drop every other frame (got ${drawnFromPageRaf.size}/20)`);
  // After playback stops, at most one trailing flush rAF runs and then the queue goes idle.
  await clock.frame();
  await clock.frame();
  assert.equal(clock.pendingCount(), 0, 'streamLayerRaf must settle to idle after pictures stop arriving');
  H.viewClose(vidRaf);
  H.streamClose(sidRaf);

  // 3. Paused stream redraws to physical 1280x720 when dpr changes 1 -> 2.
  assert.deepEqual([v.el.width, v.el.height], [640, 360]);
  win.devicePixelRatio = 2;
  H.requestFrame();
  await clock.frame();
  assert.deepEqual([v.el.width, v.el.height], [1280, 720], 'paused kind-4 underlay must resize on dpr 1->2');

  // 4. Popup window isolates its own dpr (1 vs main 2) and color gamut (srgb vs main display-p3).
  H.setColorGamut(1);
  await clock.frame();
  const popWid = H.windows(1, 0, '{"w":600,"h":400}');
  assert.ok(popWid > 0, 'popup window must open');
  let sidMain = 0, vidMain = 0, sidPop = 0, vidPop = 0;
  onFrame = () => {
    const cur = H.windows(4);
    if (cur === 0 && !vidMain) {
      sidMain = H.streamOpen();
      vidMain = H.viewOpen(4, String(sidMain));
      H.viewPlace(vidMain, 0, 0, 300, 150, 0, 0, 300, 150, true);
    } else if (cur === popWid && !vidPop) {
      sidPop = H.streamOpen();
      vidPop = H.viewOpen(4, String(sidPop));
      H.viewPlace(vidPop, 0, 0, 300, 150, 0, 0, 300, 150, true);
    }
  };
  H.requestFrame();
  await clock.frame();
  await clock.frame();
  assert.ok(vidMain > 0 && vidPop > 0, 'both main and popup kind-4 layers must be created in their own windows');
  draws.length = 0;
  H.streamPicture(sidMain, 1, mkPicture(640, 360, 101));
  H.streamShow(sidMain, 1);
  H.streamPicture(sidPop, 1, mkPicture(640, 360, 202));
  H.streamShow(sidPop, 1);
  await clock.frame();
  const vMain = H._views.get(vidMain);
  const vPop = H._views.get(vidPop);
  const dMain = draws.filter((d) => d.el === vMain.el).at(-1);
  const dPop = draws.filter((d) => d.el === vPop.el).at(-1);
  assert.deepEqual([dMain.w, dMain.h, dMain.cs], [600, 300, 'display-p3'], 'main window underlay must use dpr=2 and display-p3');
  assert.deepEqual([dPop.w, dPop.h, dPop.cs], [300, 150, 'srgb'], 'popup window underlay must isolate dpr=1 and srgb');

  // 5. H.stop() releases all remaining kind-4 WebGL2 contexts across windows.
  const lostBefore = glLost;
  H.stop();
  assert.ok(glLost >= lostBefore + 3, `H.stop() must release remaining kind-4 WebGL2 contexts (lost ${glLost - lostBefore})`);
});
