#!/usr/bin/env node
// Tests for Web host H.pdfProvider seam: sync fallback when unset, async open/render,
// WebGL contextLost/contextRestored recovery, imageFree cancellation, and error ticket settlement.
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import test from 'node:test';
import vm from 'node:vm';

const source = readFileSync(new URL('../web/host.js', import.meta.url), 'utf8');

function makeMockGl({ maxTex = 4096, contextLost = false } = {}) {
  const texUploads = [];
  const deletedTexs = [];
  let nextTex = 1;
  const state = { maxTex, contextLost };

  const gl = new Proxy(
    {
      NO_ERROR: 0,
      MAX_TEXTURE_SIZE: 0x0d33,
      UNPACK_PREMULTIPLY_ALPHA_WEBGL: 0x9241,
      UNPACK_ALIGNMENT: 0x0cf5,
      TEXTURE_2D: 0x0de1,
      RGBA: 0x1908,
      UNSIGNED_BYTE: 0x1401,
    },
    {
      get(target, name) {
        if (name in target) return target[name];
        if (name === 'isContextLost') return () => state.contextLost;
        if (name === 'getShaderParameter' || name === 'getProgramParameter') return () => true;
        if (name === 'getParameter') return (p) => (p === target.MAX_TEXTURE_SIZE ? state.maxTex : null);
        if (name === 'getError') return () => 0;
        if (name === 'createTexture') return () => ({ id: nextTex++ });
        if (name === 'deleteTexture') return (t) => { if (t) deletedTexs.push(t.id); };
        if (name === 'texImage2D') {
          return (_target, _level, _internal, w, h, _border, _fmt, _type, px) => {
            texUploads.push({ w, h, bytes: px ? px.byteLength : 0 });
          };
        }
        return () => {};
      },
    }
  );
  return { gl, state, texUploads, deletedTexs };
}

function bootHost(opts = {}) {
  const element = () => ({
    style: {},
    listeners: new Map(),
    setAttribute() {},
    appendChild() {},
    remove() {},
    addEventListener(name, f) {
      this.listeners.set(name, [...(this.listeners.get(name) || []), f]);
    },
    dispatch(name, e = {}) {
      for (const f of this.listeners.get(name) || []) f(e);
    },
  });
  const mockGl = makeMockGl(opts);
  const outsideEvents = [];
  const canvas = {
    ...element(),
    width: 0,
    height: 0,
    getContext: () => mockGl.gl,
    getBoundingClientRect: () => ({ width: 200, height: 200, left: 0, top: 0 }),
  };
  const ime = element();
  const body = element();
  const head = element();
  const document = {
    title: 'main',
    body,
    head,
    documentElement: head,
    createElement: () => ({ ...element(), getContext: () => ({}) }),
    getElementById: (id) => (id === 'c' ? canvas : ime),
    addEventListener() {},
  };
  const win = {
    ...element(),
    document,
    navigator: { platform: 'MacIntel' },
    location: { search: '' },
    URLSearchParams,
    Intl,
    Blob,
    devicePixelRatio: 1,
    performance: { now: () => 0 },
    queueMicrotask,
    setTimeout,
    requestAnimationFrame() {},
    getComputedStyle: () => ({ backgroundColor: '' }),
  };
  win.window = win;
  win.globalThis = win;
  win.self = win;

  vm.runInNewContext(source, {
    window: win,
    document,
    navigator: win.navigator,
    location: win.location,
    globalThis: win,
    self: win,
    console,
    URLSearchParams,
    Intl,
    Blob,
    queueMicrotask,
    setTimeout,
    clearTimeout,
    requestAnimationFrame: win.requestAnimationFrame,
    getComputedStyle: win.getComputedStyle,
    performance: win.performance,
    devicePixelRatio: 1,
    Uint8Array,
    Float32Array,
    Float64Array,
    Int32Array,
    DataView,
    ArrayBuffer,
    Map,
    Set,
    Promise,
    Math,
    Number,
    String,
    Object,
    Array,
    Error,
  });
  const H = win.__mbhost;
  H.setOutside((k, id, st) => outsideEvents.push({ k, id, st }));
  H.run(() => {});
  return { H, canvas, mockGl, outsideEvents };
}

const flush = () => new Promise((r) => setTimeout(r, 10));

test('H.pdfOpen returns 0 synchronously when H.pdfProvider is unset', () => {
  const { H } = bootHost();
  assert.equal(H.pdfOpen(new Uint8Array([0x25, 0x50, 0x44, 0x46])), 0);
  assert.equal(H.pdfPages(0), -1);
});

test('async PDF open, page render, WebGL contextRestored recovery, and close', async () => {
  const { H, canvas, mockGl, outsideEvents } = bootHost();
  const renderCalls = [];
  const closedHandles = [];
  H.pdfProvider = {
    async open() {
      return { handle: 'h1', pages: 2, sizes: new Float64Array([612, 792, 400, 300]) };
    },
    async render(handle, page, maxPx) {
      renderCalls.push({ handle, page, maxPx });
      return { w: 4, h: 4, ow: 612, oh: 792, rgba: new Uint8Array(4 * 4 * 4).fill(255) };
    },
    close(handle) {
      closedHandles.push(handle);
    },
  };

  const doc = H.pdfOpen(new Uint8Array([1, 2, 3]));
  assert.ok(doc > 0);
  assert.equal(H.pdfPages(doc), -2);
  await flush();

  assert.equal(H.pdfPages(doc), 2);
  const sz = new Float64Array(2);
  H.pdfPageSize(doc, 1, sz);
  assert.deepEqual([...sz], [400, 300]);
  assert.ok(outsideEvents.some((e) => e.k === 23 && e.id === doc && e.st === 1));

  // Render page 0
  const imgId = H.pdfPageLoad(doc, 0, 8192);
  await flush();
  assert.equal(renderCalls.length, 1);
  assert.equal(renderCalls[0].maxPx, 4096, 'maxPx must be clamped to 4096');
  const info = new Float64Array(4);
  assert.equal(H.imageInfo(imgId, info), 1);
  assert.deepEqual([...info], [4, 4, 612, 792]);
  assert.equal(mockGl.texUploads.length, 1);

  // Trigger WebGL contextLost + contextRestored: PDF page must re-render cleanly
  mockGl.state.contextLost = true;
  canvas.dispatch('webglcontextlost', { preventDefault() {} });
  mockGl.state.contextLost = false;
  canvas.dispatch('webglcontextrestored', {});
  await flush();

  assert.equal(renderCalls.length, 2, 'contextRestored must re-render PDF page');
  assert.equal(H.imageInfo(imgId, info), 1);
  assert.equal(mockGl.texUploads.length, 2);

  H.pdfClose(doc);
  assert.deepEqual(closedHandles, ['h1']);
  assert.equal(H.pdfPages(doc), -1);
});

test('imageFree cancels queued PDF renders and provider failures settle tickets', async () => {
  const { H, outsideEvents } = bootHost();
  let releaseFirst;
  const renderedPages = [];
  H.pdfProvider = {
    async open() {
      return { handle: 'h2', pages: 3, sizes: new Float64Array([100, 100, 100, 100, 100, 100]) };
    },
    render(_handle, page) {
      renderedPages.push(page);
      if (page === 0) {
        return new Promise((resolve) => {
          releaseFirst = () => resolve({ w: 2, h: 2, rgba: new Uint8Array(16).fill(255) });
        });
      }
      return Promise.reject(new Error('render trap'));
    },
    close() {},
  };

  const doc = H.pdfOpen(new Uint8Array([1]));
  await flush();

  const id0 = H.pdfPageLoad(doc, 0, 512);
  const id1 = H.pdfPageLoad(doc, 1, 512);
  const id2 = H.pdfPageLoad(doc, 2, 512);
  // Cancel queued id1 before first render completes
  H.imageFree(id1);
  await flush();
  releaseFirst();
  await flush();

  assert.deepEqual(renderedPages, [0, 2], 'cancelled queued page 1 must never hit provider');
  assert.ok(outsideEvents.some((e) => e.k === 1 && e.id === id0 && e.st === 1));
  assert.ok(outsideEvents.some((e) => e.k === 1 && e.id === id2 && e.st === -1));

  // Open failure settles OUTSIDE_PDF(-1)
  H.pdfProvider = {
    async open() {
      throw new Error('corrupt pdf');
    },
    async render() {
      throw new Error('unreachable');
    },
    close() {},
  };
  const badDoc = H.pdfOpen(new Uint8Array([9, 9]));
  await flush();
  assert.equal(H.pdfPages(badDoc), -1);
  assert.ok(outsideEvents.some((e) => e.k === 23 && e.id === badDoc && e.st === -1));
});

test('pdfClose while open is pending closes late handle without firing OUTSIDE_PDF', async () => {
  const { H, outsideEvents } = bootHost();
  let resolveOpen;
  const closed = [];
  H.pdfProvider = {
    open() {
      return new Promise((r) => {
        resolveOpen = r;
      });
    },
    async render() {
      throw new Error('unused');
    },
    close(h) {
      closed.push(h);
    },
  };

  const doc = H.pdfOpen(new Uint8Array([1]));
  await flush();
  H.pdfClose(doc);
  resolveOpen({ handle: 'late-h', pages: 1, sizes: new Float64Array([100, 100]) });
  await flush();

  assert.deepEqual(closed, ['late-h']);
  assert.equal(outsideEvents.filter((e) => e.k === 23 && e.id === doc).length, 0);
});
