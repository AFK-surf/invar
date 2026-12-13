#!/usr/bin/env node
// Web host text shaping, per-font cache, glyph bounds cache, and direct WebGL2 upload tests.
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import test from 'node:test';
import vm from 'node:vm';

const source = readFileSync(new URL('../web/host.js', import.meta.url), 'utf8');

// Model widths: Han/CJK punctuation = 16, ASCII = 8, space = 4, ZWNJ = 0 (joining no pair),
// plus kerning / punctuation-trimming pairs.
const PAIRS = { AV: -1, To: -0.75, '，「': -8, '」。': -8, '字，': -0.25, '」字': -0.5, '国A': -0.5, 'A国': -0.25 };
const own = (ch) => (ch === '\u200C' ? 0 : ch === ' ' ? 4 : ch.codePointAt(0) < 0x80 ? 8 : 16);
function modelWidth(s) {
  const cs = [...s];
  let w = 0;
  for (let i = 0; i < cs.length; i++) {
    w += own(cs[i]);
    if (i > 0) w += PAIRS[cs[i - 1] + cs[i]] || 0;
  }
  return w;
}

function browser() {
  const element = () => ({
    style: {}, listeners: new Map(),
    addEventListener(name, f) { this.listeners.set(name, [...(this.listeners.get(name) || []), f]); },
    dispatch(name, e) { for (const f of this.listeners.get(name) || []) f(e); },
  });
  const measured = { calls: 0, chars: 0 };
  const ctx2d = { font: '', measureText(s) {
    measured.calls++;
    measured.chars += [...s].length;
    return { width: modelWidth(s), actualBoundingBoxAscent: 12, actualBoundingBoxDescent: 4 };
  } };
  const document = { createElement: () => ({ ...element(), getContext: () => ctx2d }),
    getElementById: () => element(), addEventListener() {} };
  const win = { ...element(), document, navigator: { platform: 'MacIntel' }, location: { search: '' }, URLSearchParams,
    Intl, queueMicrotask, devicePixelRatio: 1, performance: { now: () => 0 }, requestAnimationFrame() {} };
  win.window = win;
  vm.runInNewContext(source, win, { filename: 'host.js' });
  return { H: win.__mbhost, measured };
}

function prefixAdvances(text) {
  const segs = [...new Intl.Segmenter(undefined, { granularity: 'grapheme' }).segment(text)].map((s) => s.segment);
  const blank = (c) => /^\s+$/.test(c);
  const xs = [];
  let word = 0;
  for (let i = 0; i < segs.length; i++) {
    if (blank(segs[i])) { word = i + 1; continue; }
    xs[i] = modelWidth(segs.slice(word, i + 1).join('')) - modelWidth(segs[i]);
  }
  const out = [];
  word = 0;
  for (let i = 0; i < segs.length; i++) {
    const c = segs[i];
    if (blank(c)) { out.push(modelWidth(c)); word = i + 1; continue; }
    const last = i + 1 >= segs.length || blank(segs[i + 1]);
    const end = last ? modelWidth(segs.slice(word, i + 1).join('')) : xs[i + 1];
    out.push(Math.max(0, end - xs[i]));
  }
  return out;
}

function shaped(H, text, style = 0) {
  const out = new Float64Array(4 * (text.length + 1));
  const n = H.shape(text, 16, 400, style, out);
  const advances = [];
  for (let k = 0; k < n; k++) advances.push(out[k * 4 + 2]);
  return advances;
}

const HAN = '天地玄黄宇宙洪荒日月盈昃辰宿列张寒来暑往秋收冬藏闰余成岁律吕调阳云腾致雨露结为霜金生丽水玉出昆冈剑号巨阙珠称夜光';

test('500 Han characters with no space are measured cluster by cluster, not as prefixes', () => {
  const text = Array.from({ length: 500 }, (_, i) => HAN[i % HAN.length]).join('');
  const b = browser();
  const advances = shaped(b.H, text);
  assert.equal(advances.length, 500);
  assert.deepEqual(advances, prefixAdvances(text), 'each advances as the prefixes had it');
  assert.ok(b.measured.calls < 1200, `measureText called ${b.measured.calls} times`);
  assert.ok(b.measured.chars < 3 * 500, `${b.measured.chars} characters measured`);
});

test('Han beside punctuation, Latin and spaces advances as the prefixes had it', () => {
  for (const text of [
    '天地，「玄黄」。宇宙洪荒',
    '我的字，「引号」字和标点',
    '中国AVTo国A国 To AVA 英文Tokyo混排',
    'AVATAR Total 国A V',
    '𠀀𠀁𪚥龘㐀豈 字字',
    '',
    '字',
  ]) {
    const b = browser();
    assert.deepEqual(shaped(b.H, text), prefixAdvances(text), JSON.stringify(text));
  }
});

test('words with no ligatures (letter spacing) are measured the same way', () => {
  const text = '天地玄黄AV宇宙，「洪荒」';
  const b = browser();
  const advances = shaped(b.H, text, 8);
  const segs = [...text];
  assert.deepEqual(advances, segs.map((c) => own(c)));
});

test('long unbroken ASCII URL/path/JSON is measured in O(L), not O(L^2), with exact advances', () => {
  const url = 'https://example.com/o/0123456789ABCDEFGHJKMNPQRS/0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef/AVTo';
  const b = browser();
  const advances = shaped(b.H, url);
  assert.deepEqual(advances, prefixAdvances(url));
  assert.ok(b.measured.chars < 4 * url.length, `expected O(L) chars measured, got ${b.measured.chars}`);
  const b2 = browser();
  const prose = 'AVATAR Total To AVATAR Total To';
  assert.deepEqual(shaped(b2.H, prose), prefixAdvances(prose));
  const afterFirst = b2.measured.calls;
  assert.deepEqual(shaped(b2.H, prose), prefixAdvances(prose));
  assert.equal(b2.measured.calls, afterFirst, 'warm repeated words make 0 measureText calls');
});

test('3-char ligature width divergence triggers exact prefix fallback and caches the fallback', () => {
  const trigramWidth = (s) => {
    let w = modelWidth(s);
    for (let i = 0; i + 2 < s.length; i++) {
      if (s.slice(i, i + 3) === 'ffi') w -= 2.5;
    }
    return w;
  };
  const element = () => ({
    style: {}, listeners: new Map(),
    addEventListener(name, f) { this.listeners.set(name, [...(this.listeners.get(name) || []), f]); },
  });
  let calls = 0;
  const ctx2d = { font: '', measureText(s) {
    calls++;
    return { width: trigramWidth(s), actualBoundingBoxAscent: 12, actualBoundingBoxDescent: 4 };
  } };
  const document = { createElement: () => ({ ...element(), getContext: () => ctx2d }),
    getElementById: () => element(), addEventListener() {} };
  const win = { ...element(), document, navigator: { platform: 'MacIntel' }, location: { search: '' }, URLSearchParams,
    Intl, queueMicrotask, devicePixelRatio: 1, performance: { now: () => 0 }, requestAnimationFrame() {} };
  win.window = win;
  vm.runInNewContext(source, win, { filename: 'host.js' });
  const H = win.__mbhost;

  const word = 'office';
  const expected = (() => {
    const xs = [];
    for (let i = 0; i < word.length; i++) xs[i] = trigramWidth(word.slice(0, i + 1)) - trigramWidth(word[i]);
    return xs.map((x, i) => Math.max(0, (i + 1 < word.length ? xs[i + 1] : trigramWidth(word)) - x));
  })();
  assert.deepEqual(shaped(H, word), expected, '3-char ligature falls back to exact prefix advances');
  const callsAfterFirst = calls;
  assert.deepEqual(shaped(H, word), expected, 'cached fallback stays exact');
  assert.equal(calls, callsAfterFirst, 'warm fallback word makes 0 measureText calls');
});

test('style & 8 (no ligatures) and style & 32 (tabular digits) stay isolated across wordAdv cache', () => {
  const b = browser();
  assert.deepEqual(shaped(b.H, 'AV', 0), [7, 8]);
  assert.deepEqual(shaped(b.H, 'AV', 8), [8, 8]);
  assert.deepEqual(shaped(b.H, 'AV', 0), [7, 8]);
  const element = () => ({ style: {}, addEventListener() {} });
  let tabCalls = 0;
  const ctx2d = { font: '', measureText(s) {
    tabCalls++;
    let w = 0;
    for (const ch of s) w += ch === '1' ? 5 : ch === '8' ? 10 : 8;
    return { width: w, actualBoundingBoxAscent: 12, actualBoundingBoxDescent: 4 };
  } };
  const document = { createElement: () => ({ ...element(), getContext: () => ctx2d }),
    getElementById: () => element(), addEventListener() {} };
  const win = { ...element(), document, navigator: { platform: 'MacIntel' }, location: { search: '' }, URLSearchParams,
    Intl, queueMicrotask, devicePixelRatio: 1, performance: { now: () => 0 }, requestAnimationFrame() {} };
  win.window = win;
  vm.runInNewContext(source, win, { filename: 'host.js' });
  const H = win.__mbhost;
  assert.deepEqual(shaped(H, '18A', 0), [5, 10, 8]);
  assert.deepEqual(shaped(H, '18A', 32), [10, 10, 8]);
  assert.deepEqual(shaped(H, '18A', 0), [5, 10, 8]);
  const beforeDigits = tabCalls;
  shaped(H, '1111111111', 32);
  assert.ok(tabCalls - beforeDigits <= 2, `tabWidth should be cached per font, saw ${tabCalls - beforeDigits} calls`);
});

test('monochrome glyphs skip getImageData, cache bounds across 4 subpixel phases, and color glyphs still scan pixels', async () => {
  const element = () => ({ style: {}, addEventListener() {}, setAttribute() {}, removeAttribute() {}, appendChild() {}, remove() {} });
  let measureCalls = 0, getImageDataCalls = 0;
  const uploadedCalls = [];
  const gl = new Proxy({}, { get(_, name) {
    if (name === 'getShaderParameter' || name === 'getProgramParameter') return () => true;
    if (name === 'texSubImage3D') return (...args) => uploadedCalls.push({
      x: args[2], y: args[3], page: args[4], w: args[5], h: args[6], depth: args[7], src: args.at(-1),
    });
    if (typeof name === 'string' && /^[A-Z0-9_]+$/.test(name)) return 1;
    return () => ({});
  } });
  const mainCanvas = { ...element(), width: 0, height: 0, getContext: () => gl,
    getBoundingClientRect: () => ({ width: 256, height: 256, left: 0, top: 0 }) };
  const canvases = [];
  const ctx2d = {
    font: '', fillStyle: '', textBaseline: '',
    measureText(s) {
      measureCalls++;
      return { width: 10, actualBoundingBoxLeft: 1, actualBoundingBoxRight: 9, actualBoundingBoxAscent: 11, actualBoundingBoxDescent: 3 };
    },
    clearRect() {},
    fillText() {},
    getImageData(x, y, w, h) {
      getImageDataCalls++;
      const data = new Uint8ClampedArray(w * h * 4);
      // Mark one bright orange pixel to verify color detection
      data[0] = 255; data[1] = 128; data[2] = 0; data[3] = 255;
      return { data, width: w, height: h };
    },
  };
  const fonts = new Set();
  const document = {
    ...element(), fonts, body: element(), title: '',
    createElement: (tag) => {
      const c = { ...element(), width: 0, height: 0, getContext: () => ctx2d };
      if (tag === 'canvas') canvases.push(c);
      return c;
    },
    getElementById: (id) => id === 'c' ? mainCanvas : element(),
  };
  const win = {
    ...element(), document, navigator: { platform: 'MacIntel' }, location: { search: '' }, URLSearchParams,
    Intl, queueMicrotask, devicePixelRatio: 2, performance: { now: () => 0 }, requestAnimationFrame() {},
    FontFace: class { constructor(family) { this.family = family; } load() { return Promise.resolve(this); } },
  };
  win.window = win;
  vm.runInNewContext(source, win, { filename: 'host.js' });
  const H = win.__mbhost;
  H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
  const out = new Float64Array(8);

  // Monochrome Han char across all 4 subpixel phases: 1 measureText, 0 getImageData, uploads rc directly via texSubImage3D
  const baseKey = H.textKey('中', 16, 400, 0);
  measureCalls = 0; getImageDataCalls = 0; uploadedCalls.length = 0;
  for (let sub = 0; sub < 4; sub++) {
    const k = baseKey | (sub << 26);
    H.glyph(k, out);
    assert.equal(out[6], 0, 'Han glyph is monochrome');
    H.glyphPut(k, sub * 40, 0);
    const call = uploadedCalls.at(-1);
    assert.equal(call.page, 0, 'uploaded to atlas layer 0');
    assert.equal(call.x, sub * 40);
    assert.equal(call.y, 0);
    assert.equal(call.w, Math.round(out[2] * 2), 'texSubImage3D width matches rasterized pixel width');
    assert.equal(call.h, Math.round(out[3] * 2), 'texSubImage3D height matches rasterized pixel height');
    assert.equal(call.depth, 1);
  }
  assert.equal(measureCalls, 1, 'bounds cached across all 4 subpixel phases');
  assert.equal(getImageDataCalls, 0, 'monochrome glyph skips getImageData');
  assert.equal(uploadedCalls.length, 4);
  const rc = canvases[1];
  for (const call of uploadedCalls) assert.equal(call.src, rc, 'monochrome glyph uploads rc canvas directly');

  // Color-capable emoji/symbols still run getImageData and detect color=1
  for (const ch of ['🔥', '©', '®', '〰', '〽', '1️⃣']) {
    const prev = getImageDataCalls;
    const k = H.textKey(ch, 16, 400, 0);
    H.glyph(k, out);
    assert.equal(getImageDataCalls, prev + 1, `${ch} must run getImageData`);
    assert.equal(out[6], 1, `${ch} detects color`);
    H.glyphPut(k, 0, 64);
    const call = uploadedCalls.at(-1);
    assert.ok(call.src !== rc && call.src.data, `${ch} uploads ImageData`);
    assert.equal(call.w, Math.round(out[2] * 2));
    assert.equal(call.h, Math.round(out[3] * 2));
  }

  // Face change invalidates cached bounds (boundsGen++)
  H.faceAddBytes(1, new Uint8Array(4), 400);
  await new Promise((r) => setTimeout(r, 0));
  const beforeAfterFace = measureCalls;
  H.glyph(baseKey, out);
  assert.equal(measureCalls, beforeAfterFace + 1, 'face change invalidates cached glyph bounds');

  // Custom face 7: COLR/color font detected on ASCII probe, and faceClear(7) invalidates bounds
  H.faceAddBytes(7, new Uint8Array(4), 400);
  await new Promise((r) => setTimeout(r, 0));
  const k7 = H.textKey('A', 16, 400, 7 << 8);
  const gBefore7 = getImageDataCalls;
  H.glyph(k7, out);
  assert.equal(getImageDataCalls, gBefore7 + 1, 'first ASCII glyph on custom face probes color');
  assert.equal(out[6], 1, 'COLR custom face preserves color=1 on ASCII');
  const k7b = H.textKey('B', 16, 400, 7 << 8);
  H.glyph(k7b, out);
  assert.equal(getImageDataCalls, gBefore7 + 2, 'detected COLR custom face continues scanning');
  assert.equal(out[6], 1);
  H.faceClear(7);
  const mBeforeClear7 = measureCalls;
  H.glyph(k7, out);
  assert.equal(measureCalls, mBeforeClear7 + 1, 'faceClear(7) invalidates cached glyph bounds');

  // Monochrome custom face (slot 8): first alphanumeric probes once, then subsequent ASCII letters & punctuation skip getImageData
  let emitColor = false;
  const origGetImg = ctx2d.getImageData;
  ctx2d.getImageData = (x, y, w, h) => {
    if (emitColor) return origGetImg(x, y, w, h);
    getImageDataCalls++;
    const data = new Uint8ClampedArray(w * h * 4);
    data[3] = 255; // pure black opaque pixel (monochrome)
    return { data, width: w, height: h };
  };
  H.faceAddBytes(8, new Uint8Array(4), 400);
  await new Promise((r) => setTimeout(r, 0));
  const k8a = H.textKey('A', 16, 400, 8 << 8);
  const k8b = H.textKey('B', 16, 400, 8 << 8);
  const k8p = H.textKey('-', 16, 400, 8 << 8);
  const gBefore8 = getImageDataCalls;
  H.glyph(k8a, out);
  assert.equal(getImageDataCalls, gBefore8 + 1, 'first alphanumeric on monochrome custom face probes once');
  assert.equal(out[6], 0);
  H.glyph(k8b, out);
  H.glyph(k8p, out);
  assert.equal(getImageDataCalls, gBefore8 + 1, 'subsequent ASCII letters and punctuation skip getImageData');
  assert.equal(out[6], 0);

  // Clearing slot 8 and loading a COLR face into the same slot must clear faceColorState and re-probe color=1
  H.faceClear(8);
  emitColor = true;
  H.faceAddBytes(8, new Uint8Array(4), 400);
  await new Promise((r) => setTimeout(r, 0));
  const gBefore8Color = getImageDataCalls;
  H.glyph(k8b, out);
  assert.equal(getImageDataCalls, gBefore8Color + 1, 'reloaded face slot re-probes after faceColorState.clear()');
  assert.equal(out[6], 1, 'reloaded COLR face in previously monochrome slot detects color=1');
});

test('unsafe combining BMP code points, CRLF, cap truncation, ideographic space key, \\r key parity, noLig O(L), and single-font eviction', () => {
  const b = browser();
  // U+302A..U+302F, U+FF9E/FF9F, \r\n must fall through to Intl.Segmenter (1 cluster, not 2)
  for (const [str, wantLen] of [['a\u302A', 1], ['a\u302F', 1], ['ｶ\uFF9E', 1], ['ｶ\uFF9F', 1], ['\r\n', 1]]) {
    const out = new Float64Array(16);
    const n = b.H.shape(str, 16, 400, 0, out);
    assert.equal(n, wantLen, `${JSON.stringify(str)} must segment as ${wantLen} cluster`);
  }
  // cap truncation must never return > cap or write past out
  const smallOut = new Float64Array(4 * 3);
  const cn = b.H.shape('HelloWorld', 16, 400, 0, smallOut);
  assert.equal(cn, 3, 'cap truncation caps returned cluster count');
  assert.deepEqual([smallOut[2], smallOut[6], smallOut[10]], prefixAdvances('HelloWorld').slice(0, 3));
  // '\u3000' gets a glyph key (>=0), while ' ', '\t', '\n' get -1
  const wsOut = new Float64Array(4 * 4);
  assert.equal(b.H.shape(' \t\n\u3000', 16, 400, 0, wsOut), 4);
  assert.equal(wsOut[3], -1);
  assert.equal(wsOut[7], -1);
  assert.equal(wsOut[11], -1);
  assert.ok(wsOut[15] >= 0, 'ideographic space U+3000 must receive a glyph key');
  // Standalone '\r' in Segmenter path must match H.textKey('\r')
  const crOut = new Float64Array(8);
  assert.equal(b.H.shape('\r', 16, 400, 0, crOut), 1);
  assert.equal(crOut[3], b.H.textKey('\r', 16, 400, 0), 'standalone \\r key matches H.textKey');

  // noLig (style & 8) on long word with kerning pairs (AVTo) must use ZWNJ pairwise without O(L^2) fallback
  const bNoLig = browser();
  const longNoLig = 'AVTo'.repeat(25);
  const nlAdvs = shaped(bNoLig.H, longNoLig, 8);
  assert.deepEqual(nlAdvs, [...longNoLig].map((c) => own(c)));
  assert.ok(bNoLig.measured.chars < 3 * longNoLig.length, `noLig pairwise must stay O(L), measured ${bNoLig.measured.chars} chars`);

  // Single-font eviction: flooding >16384 unique words in ONE font must evict wordAdv and re-measure evicted word
  const bEvict = browser();
  const evOut = new Float64Array(4 * 32);
  bEvict.H.shape('alpha0', 16, 400, 0, evOut);
  const afterAlpha0 = bEvict.measured.calls;
  bEvict.H.shape('alpha0', 16, 400, 0, evOut);
  assert.equal(bEvict.measured.calls, afterAlpha0, 'alpha0 cached before flood');
  for (let i = 1; i <= 16500; i++) bEvict.H.shape('w' + i, 16, 400, 0, evOut);
  const beforeRe = bEvict.measured.calls;
  bEvict.H.shape('alpha0', 16, 400, 0, evOut);
  assert.ok(bEvict.measured.calls > beforeRe, 'advReserve must evict old wordAdv past ADV_MOST in single font');

  // LRU multi-font eviction must decrement advTotal cleanly: 600 fonts (FONT_STATES_MOST=512) evicts oldest font
  const bLru = browser();
  bLru.H.shape('a', 10, 400, 0, evOut);
  for (let i = 1; i <= 600; i++) bLru.H.shape('a', 10 + i / 1024, 400, 0, evOut);
  const beforeLruRe = bLru.measured.calls;
  bLru.H.shape('a', 10, 400, 0, evOut);
  assert.ok(bLru.measured.calls > beforeLruRe, 'oldest font evicted past FONT_STATES_MOST');
});

test('H.glyphPut uses rc only on window 0 and ImageData on secondary popup whether winActive is 0 or 1', async () => {
  const element = () => ({
    style: {}, attributes: [],
    addEventListener() {}, removeEventListener() {}, setAttribute() {}, removeAttribute() {}, appendChild() {}, remove() {},
    getBoundingClientRect: () => ({ width: 256, height: 256, left: 0, top: 0 }),
  });
  const makeGL = (log) => new Proxy({}, { get(_, name) {
    if (name === 'getShaderParameter' || name === 'getProgramParameter') return () => true;
    if (name === 'checkFramebufferStatus') return () => 1;
    if (name === 'texSubImage3D') return (...args) => log.push(args.at(-1));
    if (typeof name === 'string' && /^[A-Z0-9_]+$/.test(name)) return 1;
    return () => ({});
  } });
  const mainUploads = [], popupUploads = [];
  const mainGL = makeGL(mainUploads);
  const popupGL = makeGL(popupUploads);
  const canvases = [];
  let getImageDataCalls = 0;
  const ctx2d = {
    font: '', fillStyle: '', textBaseline: '',
    measureText: () => ({ width: 10, actualBoundingBoxLeft: 1, actualBoundingBoxRight: 9, actualBoundingBoxAscent: 11, actualBoundingBoxDescent: 3 }),
    clearRect() {},
    fillText() {},
    getImageData(x, y, w, h) {
      getImageDataCalls++;
      return { data: new Uint8ClampedArray(w * h * 4), width: w, height: h };
    },
  };
  const mainCanvas = { ...element(), width: 0, height: 0, getContext: () => mainGL };
  const document = {
    ...element(), fonts: new Set(), body: element(), head: element(), documentElement: element(), title: '',
    createElement: (tag) => {
      const c = { ...element(), width: 0, height: 0, getContext: () => ctx2d };
      if (tag === 'canvas') canvases.push(c);
      return c;
    },
    getElementById: (id) => id === 'c' ? mainCanvas : element(),
  };
  let popupRaf = null;
  const popupDoc = {
    ...element(), body: element(), head: element(), documentElement: element(), title: '',
    createElement: (tag) => ({
      ...element(), width: 0, height: 0,
      getContext: (kind) => kind === 'webgl2' ? popupGL : ctx2d,
    }),
  };
  const popupWin = {
    ...element(), document: popupDoc, devicePixelRatio: 1, closed: false, screenX: 0, screenY: 0,
    requestAnimationFrame(fn) { popupRaf = fn; return 1; },
    cancelAnimationFrame() {},
    close() { this.closed = true; },
  };
  const win = {
    ...element(), document, navigator: { platform: 'MacIntel' }, location: { search: '' }, URLSearchParams,
    Intl, queueMicrotask, devicePixelRatio: 1, performance: { now: () => 0 },
    requestAnimationFrame() { return 1; },
    cancelAnimationFrame() {},
    getComputedStyle: () => ({ backgroundColor: '#fff' }),
    open: () => popupWin,
  };
  win.window = win;
  vm.runInNewContext(source, win, { filename: 'host.js' });
  const H = win.__mbhost;

  let ranPopupFrame = false;
  const out = new Float64Array(8);
  H.run('test', () => {
    if (H.windows(4) === 1 && !ranPopupFrame) {
      ranPopupFrame = true;
      const k = H.textKey('B', 16, 400, 0);
      H.glyph(k, out);
      H.glyphPut(k, 80, 0);
    }
  }, () => {}, () => {}, () => {}, () => {});

  const rc = canvases[1];
  const wid = H.windows(1, '{}');
  assert.equal(wid, 1, 'popup window opened');
  mainUploads.length = 0;
  popupUploads.length = 0;
  getImageDataCalls = 0;

  // Case 1: winActive === 0 -> mainGL receives rc, popupGL receives ImageData
  const k0 = H.textKey('A', 16, 400, 0);
  H.glyph(k0, out);
  H.glyphPut(k0, 0, 0);
  assert.equal(mainUploads.length, 1);
  assert.equal(popupUploads.length, 1);
  assert.equal(mainUploads[0], rc, 'winActive=0: main window uploads rc directly');
  assert.ok(popupUploads[0] !== rc && popupUploads[0].data, 'winActive=0: popup receives ImageData');
  assert.equal(getImageDataCalls, 1);

  // Case 2: winActive === 1 (inside popup frame) -> popupGL receives ImageData, mainGL still receives rc
  mainUploads.length = 0;
  popupUploads.length = 0;
  getImageDataCalls = 0;
  await new Promise((r) => setTimeout(r, 0));
  H.requestFrame();
  assert.equal(typeof popupRaf, 'function', 'popup frame scheduled');
  popupRaf(16);
  assert.equal(ranPopupFrame, true, 'popup frame ran with winActive=1');
  assert.equal(mainUploads.length, 1);
  assert.equal(popupUploads.length, 1);
  assert.equal(mainUploads[0], rc, 'winActive=1: main window still uploads rc directly');
  assert.ok(popupUploads[0] !== rc && popupUploads[0].data, 'winActive=1: active popup receives ImageData, never main rc');
  assert.equal(getImageDataCalls, 1);
});

test('H.atlasPut puts a halo cover (A8) as RGBA in the atlas page, refuses one outside the pages or short; H.glyphPicture gives the held glyph back premultiplied', () => {
  const element = () => ({ style: {}, addEventListener() {}, setAttribute() {}, removeAttribute() {}, appendChild() {}, remove() {} });
  const uploads = [];
  const gl = new Proxy({}, { get(_, name) {
    if (name === 'getShaderParameter' || name === 'getProgramParameter') return () => true;
    if (name === 'texSubImage3D') return (...args) => uploads.push({
      x: args[2], y: args[3], page: args[4], w: args[5], h: args[6], src: args.at(-1),
    });
    if (typeof name === 'string' && /^[A-Z0-9_]+$/.test(name)) return 1;
    return () => ({});
  } });
  const mainCanvas = { ...element(), width: 0, height: 0, getContext: () => gl,
    getBoundingClientRect: () => ({ width: 256, height: 256, left: 0, top: 0 }) };
  const ctx2d = {
    font: '', fillStyle: '', textBaseline: '',
    measureText() { return { width: 10, actualBoundingBoxLeft: 1, actualBoundingBoxRight: 9, actualBoundingBoxAscent: 11, actualBoundingBoxDescent: 3 }; },
    clearRect() {}, fillText() {},
    getImageData(x, y, w, h) {
      const data = new Uint8ClampedArray(w * h * 4);
      // (drawn in black: the first pixel half covered, the second wholly)
      data[3] = 128; data[7] = 255;
      return { data, width: w, height: h };
    },
  };
  const document = { ...element(), fonts: new Set(), body: element(), title: '',
    createElement: () => ({ ...element(), width: 0, height: 0, getContext: () => ctx2d }),
    getElementById: (id) => id === 'c' ? mainCanvas : element() };
  const win = { ...element(), document, navigator: { platform: 'MacIntel' }, location: { search: '' }, URLSearchParams,
    Intl, queueMicrotask, devicePixelRatio: 2, performance: { now: () => 0 }, requestAnimationFrame() {} };
  win.window = win;
  vm.runInNewContext(source, win, { filename: 'host.js' });
  const H = win.__mbhost;
  H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
  const side = H.atlasSize(false);

  const px = new Uint8Array(24).map((_, i) => 10 + i);
  assert.equal(H.atlasPut(5, 7, 6, 4, px), true);
  const up = uploads.at(-1);
  assert.deepEqual([up.x, up.y, up.page, up.w, up.h], [5, 7, 0, 6, 4]);
  for (let i = 0; i < 24; i++) for (let c = 0; c < 4; c++) assert.equal(up.src[i * 4 + c], px[i]);
  const n = uploads.length;
  assert.equal(H.atlasPut(5, side + 7, 6, 4, px), false, 'a page the atlas does not have');
  assert.equal(H.atlasPut(side - 5, 0, 6, 4, px), false, 'past the page\'s right');
  assert.equal(H.atlasPut(0, side - 3, 6, 4, px), false, 'across two pages');
  assert.equal(H.atlasPut(0, 0, 6, 5, px), false, '30 pixels from 24 bytes');
  assert.equal(uploads.length, n, 'nothing refused is uploaded');

  // the held glyph's picture (H.glyph's), premultiplied RGBA; none for another key or into too few bytes
  const k = H.textKey('中', 16, 400, 0);
  const out = new Float64Array(8);
  H.glyph(k, out);
  const w = Math.round(out[2] * 2), h = Math.round(out[3] * 2);
  const pic = new Uint8Array(w * h * 4);
  assert.equal(H.glyphPicture(k, pic), true);
  // (a mask: its colour its cover in all four)
  assert.deepEqual([...pic.slice(0, 8)], [128, 128, 128, 128, 255, 255, 255, 255]);
  assert.equal(H.glyphPicture(k + 1, pic), false);
  assert.equal(H.glyphPicture(k, new Uint8Array(w * h * 4 - 1)), false);
});

test('H.atlasPut expands A8 via reusable u32 scratch buffer across boundary values, size shrinks, and capacity growth', () => {
  const element = () => ({ style: {}, addEventListener() {}, setAttribute() {}, removeAttribute() {}, appendChild() {}, remove() {} });
  const uploads = [];
  const gl = new Proxy({}, { get(_, name) {
    if (name === 'getShaderParameter' || name === 'getProgramParameter') return () => true;
    if (name === 'texSubImage3D') return (...args) => {
      const view = args.at(-1);
      uploads.push({
        x: args[2], y: args[3], page: args[4], w: args[5], h: args[6],
        byteLength: view.byteLength,
        byteOffset: view.byteOffset,
        buffer: view.buffer,
        bytes: new Uint8Array(view),
      });
    };
    if (typeof name === 'string' && /^[A-Z0-9_]+$/.test(name)) return 1;
    return () => ({});
  } });
  const mainCanvas = { ...element(), width: 0, height: 0, getContext: () => gl,
    getBoundingClientRect: () => ({ width: 256, height: 256, left: 0, top: 0 }) };
  const ctx2d = {
    font: '', fillStyle: '', textBaseline: '',
    measureText() { return { width: 10, actualBoundingBoxLeft: 1, actualBoundingBoxRight: 9, actualBoundingBoxAscent: 11, actualBoundingBoxDescent: 3 }; },
    clearRect() {}, fillText() {},
    getImageData: (x, y, w, h) => ({ data: new Uint8ClampedArray(w * h * 4), width: w, height: h }),
  };
  const document = { ...element(), fonts: new Set(), body: element(), title: '',
    createElement: () => ({ ...element(), width: 0, height: 0, getContext: () => ctx2d }),
    getElementById: (id) => id === 'c' ? mainCanvas : element() };
  const win = { ...element(), document, navigator: { platform: 'MacIntel' }, location: { search: '' }, URLSearchParams,
    Intl, queueMicrotask, devicePixelRatio: 2, performance: { now: () => 0 }, requestAnimationFrame() {} };
  win.window = win;
  vm.runInNewContext(source, win, { filename: 'host.js' });
  const H = win.__mbhost;
  H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});

  const assertExpanded = (up, px, label) => {
    const n = up.w * up.h;
    assert.equal(up.byteOffset, 0, `${label}: subarray starts at offset 0`);
    assert.equal(up.byteLength, n * 4, `${label}: subarray length matches w*h*4 with no tail`);
    assert.equal(up.bytes.length, n * 4);
    for (let i = 0; i < n; i++) {
      const c = px[i] & 0xff;
      assert.equal(up.bytes[i * 4], c, `${label}: R[${i}]`);
      assert.equal(up.bytes[i * 4 + 1], c, `${label}: G[${i}]`);
      assert.equal(up.bytes[i * 4 + 2], c, `${label}: B[${i}]`);
      assert.equal(up.bytes[i * 4 + 3], c, `${label}: A[${i}]`);
    }
  };

  // 1. Boundary pixel values including 0, 1, 127, 128, 255 and full 0..255 sweep (256 px <= 1024 initial cap).
  const sweep = new Uint8Array(256);
  for (let i = 0; i < 256; i++) sweep[i] = i;
  assert.equal(H.atlasPut(0, 0, 16, 16, sweep), true);
  const up1 = uploads.at(-1);
  assertExpanded(up1, sweep, '0..255 sweep');
  const buf1 = up1.buffer;

  // 2. Smaller call after larger non-zero call: reuses scratch buffer, exact view length, no dirty tail.
  const small = new Uint8Array([0, 1, 127, 128, 255, 0]);
  assert.equal(H.atlasPut(20, 0, 3, 2, small), true);
  const up2 = uploads.at(-1);
  assertExpanded(up2, small, 'smaller reuse');
  assert.equal(up2.buffer, buf1, 'scratch buffer reused without reallocation');

  // 3. Growth beyond initial 1024-pixel cap (40*40 = 1600 -> grows to 2048 pixels).
  const med = new Uint8Array(40 * 40);
  const edges = [0, 1, 127, 128, 255];
  for (let i = 0; i < med.length; i++) med[i] = edges[i % edges.length];
  assert.equal(H.atlasPut(0, 20, 40, 40, med), true);
  const up3 = uploads.at(-1);
  assertExpanded(up3, med, 'first growth (1600 px)');
  const buf3 = up3.buffer;
  assert.notEqual(buf3, buf1, 'scratch buffer grew for 1600 px');
  assert.ok(buf3.byteLength >= med.length * 4);

  // 4. Second growth (64*64 = 4096 > 2048) followed by shrink reuse.
  const big = new Uint8Array(64 * 64);
  for (let i = 0; i < big.length; i++) big[i] = (i * 73 + 19) & 0xff;
  assert.equal(H.atlasPut(64, 20, 64, 64, big), true);
  const up4 = uploads.at(-1);
  assertExpanded(up4, big, 'second growth (4096 px)');
  const buf4 = up4.buffer;
  assert.notEqual(buf4, buf3, 'scratch buffer grew again for 4096 px');

  const tiny = new Uint8Array([255, 128, 1, 0]);
  assert.equal(H.atlasPut(0, 100, 2, 2, tiny), true);
  const up5 = uploads.at(-1);
  assertExpanded(up5, tiny, 'post-growth shrink reuse');
  assert.equal(up5.buffer, buf4, 'grown scratch buffer reused for smaller upload');
});
