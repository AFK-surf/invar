#!/usr/bin/env node
// Web host text shaping, per-font cache, glyph bounds cache, and direct WebGL2 upload tests.
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import test from 'node:test';
import vm from 'node:vm';
import { attachHostBridge } from '../web/pion_host_bridge.mjs';
// (the glyphs drawn ahead in idle time, run with these: CI runs this file)
import './test-host-glyph-ahead.mjs';

const source = readFileSync(new URL('../web/host.js', import.meta.url), 'utf8');
// (the browser's ImageData, as host.js makes a glyph's trimmed picture: glyphTrim)
class TestImageData {
  constructor(w, h) { this.width = w; this.height = h; this.data = new Uint8ClampedArray(w * h * 4); }
}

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
    return { width: modelWidth(s), actualBoundingBoxLeft: 2, actualBoundingBoxRight: 6, actualBoundingBoxAscent: 12, actualBoundingBoxDescent: 4 };
  } };
  const document = { createElement: () => ({ ...element(), getContext: () => ctx2d }),
    getElementById: () => element(), addEventListener() {} };
  const win = { ...element(), document, navigator: { platform: 'MacIntel' }, location: { search: '' }, URLSearchParams, ImageData: TestImageData,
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
  const win = { ...element(), document, navigator: { platform: 'MacIntel' }, location: { search: '' }, URLSearchParams, ImageData: TestImageData,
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
  const win = { ...element(), document, navigator: { platform: 'MacIntel' }, location: { search: '' }, URLSearchParams, ImageData: TestImageData,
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

test('glyphs read back once each (trimmed to their ink), cache bounds across 4 subpixel phases, and color glyphs still scan pixels', async () => {
  const element = () => ({ style: {}, addEventListener() {}, setAttribute() {}, removeAttribute() {}, appendChild() {}, remove() {} });
  let measureCalls = 0, getImageDataCalls = 0, rowViews = 0;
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
      data.subarray = function (...args) {
        rowViews++;
        return Uint8ClampedArray.prototype.subarray.apply(this, args);
      };
      data.set([4, 8, 12, 16], (w * 9 + 3) * 4);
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
    ...element(), document, navigator: { platform: 'MacIntel' }, location: { search: '' }, URLSearchParams, ImageData: TestImageData,
    Intl, queueMicrotask, devicePixelRatio: 2, performance: { now: () => 0 }, requestAnimationFrame() {},
    FontFace: class { constructor(family) { this.family = family; } load() { return Promise.resolve(this); } },
  };
  win.window = win;
  vm.runInNewContext(source, win, { filename: 'host.js' });
  const H = win.__mbhost;
  H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
  const out = new Float64Array(8);

  // Monochrome Han char across all 4 subpixel phases: 1 measureText, one read back a phase (its picture trimmed to its
  // ink, glyphTrim), uploaded as read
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
  assert.equal(getImageDataCalls, 4, 'each phase read back once');
  assert.equal(uploadedCalls.length, 4);
  const rc = canvases[1];
  for (const call of uploadedCalls) assert.ok(call.src !== rc && call.src.data, 'a glyph uploads its picture as read');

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

  // Ink at the top left and nine rows below it, with a transparent rim.
  const pixels = uploadedCalls.at(-1).src;
  assert.deepEqual([pixels.width, pixels.height], [6, 12]);
  const expected = new Uint8ClampedArray(6 * 12 * 4);
  expected.set([255, 128, 0, 255], 7 * 4);
  expected.set([4, 8, 12, 16], (6 * 10 + 4) * 4);
  assert.deepEqual(pixels.data, expected);
  assert.equal(rowViews, 0, 'small glyphs do not allocate a subarray for every row');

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

  // Monochrome custom face (slot 8): first alphanumeric probes its colour, then subsequent ASCII letters & punctuation are
  // taken as monochrome unscanned (a white pixel: scanned, it would say colour)
  let emitColor = false;
  let probed8 = Infinity;
  const origGetImg = ctx2d.getImageData;
  ctx2d.getImageData = (x, y, w, h) => {
    if (emitColor) return origGetImg(x, y, w, h);
    getImageDataCalls++;
    const data = new Uint8ClampedArray(w * h * 4);
    data[3] = 255; // pure black opaque pixel (monochrome)
    if (getImageDataCalls > probed8) data[0] = data[1] = data[2] = 255;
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
  probed8 = getImageDataCalls;
  H.glyph(k8b, out);
  assert.equal(out[6], 0, 'a subsequent ASCII letter is not scanned for colour');
  H.glyph(k8p, out);
  assert.equal(getImageDataCalls, gBefore8 + 3, 'each glyph read back once');
  assert.equal(out[6], 0, 'punctuation is not scanned for colour');
  probed8 = Infinity;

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

test('H.glyphPut puts the glyph\'s picture as read in every window whether winActive is 0 or 1', async () => {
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
      const data = new Uint8ClampedArray(w * h * 4);
      data[3] = 255;
      return { data, width: w, height: h };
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
    ...element(), document, navigator: { platform: 'MacIntel' }, location: { search: '' }, URLSearchParams, ImageData: TestImageData,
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

  // Case 1: winActive === 0 -> both receive the picture as read
  const k0 = H.textKey('A', 16, 400, 0);
  H.glyph(k0, out);
  H.glyphPut(k0, 0, 0);
  assert.equal(mainUploads.length, 1);
  assert.equal(popupUploads.length, 1);
  assert.ok(mainUploads[0] !== rc && mainUploads[0].data, 'winActive=0: main window receives ImageData');
  assert.equal(popupUploads[0], mainUploads[0], 'winActive=0: popup receives the same picture');
  assert.equal(getImageDataCalls, 1);

  // Case 2: winActive === 1 (inside popup frame) -> both receive the picture as read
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
  assert.ok(mainUploads[0] !== rc && mainUploads[0].data, 'winActive=1: main window receives ImageData');
  assert.equal(popupUploads[0], mainUploads[0], 'winActive=1: active popup receives the same picture, never main rc');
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
  const win = { ...element(), document, navigator: { platform: 'MacIntel' }, location: { search: '' }, URLSearchParams, ImageData: TestImageData,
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
  // (a mask: its colour its cover in all four; its ink a pixel in from its corner, trimmed with a pixel of room)
  assert.deepEqual([w, h], [4, 3]);
  assert.deepEqual([...pic.slice((w + 1) * 4, (w + 3) * 4)], [128, 128, 128, 128, 255, 255, 255, 255]);
  assert.deepEqual([...pic.slice(0, w * 4)], new Array(w * 4).fill(0));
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
    getImageData: (x, y, w, h) => { const data = new Uint8ClampedArray(w * h * 4); data[3] = 255; return { data, width: w, height: h }; },
  };
  const document = { ...element(), fonts: new Set(), body: element(), title: '',
    createElement: () => ({ ...element(), width: 0, height: 0, getContext: () => ctx2d }),
    getElementById: (id) => id === 'c' ? mainCanvas : element() };
  const win = { ...element(), document, navigator: { platform: 'MacIntel' }, location: { search: '' }, URLSearchParams, ImageData: TestImageData,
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

// A WebGL2 context for the atlas's refusals (#990): its errors queued as GL keeps them (getError reads one off, each
// read counted), lost or not, an upload that throws or leaves an out of memory behind it, pages made (texStorage3D)
// that run out of memory.
const GL_NO_ERROR = 0, GL_INVALID_OPERATION = 0x0502, GL_OUT_OF_MEMORY = 0x0505;
function faultyGl() {
  const st = { errors: [], lost: false, oomNext: 0, storageOomNext: 0, throwNext: 0, uploads: 0, errorReads: 0 };
  const gl = new Proxy({}, { get(_, name) {
    if (name === 'st') return st;
    if (name === 'NO_ERROR') return GL_NO_ERROR;
    if (name === 'OUT_OF_MEMORY') return GL_OUT_OF_MEMORY;
    if (name === 'INVALID_OPERATION') return GL_INVALID_OPERATION;
    if (name === 'CONTEXT_LOST_WEBGL') return 0x9242;
    if (name === 'getError') return () => (st.errorReads++, st.errors.length ? st.errors.shift() : GL_NO_ERROR);
    if (name === 'isContextLost') return () => st.lost;
    if (name === 'createTexture') return () => {
      if (!st.noTexture) return {};
      st.noTexture = false;
      return null;
    };
    if (name === 'getShaderParameter' || name === 'getProgramParameter') return () => true;
    if (name === 'checkFramebufferStatus') return () => 1;
    if (name === 'texStorage3D') return () => {
      if (st.storageOomNext > 0) { st.storageOomNext--; st.errors.push(GL_OUT_OF_MEMORY); }
    };
    if (name === 'texSubImage3D') return () => {
      if (st.throwNext > 0) { st.throwNext--; throw new TypeError('texSubImage3D: overload resolution failed'); }
      st.uploads++;
      if (st.oomNext > 0) { st.oomNext--; st.errors.push(GL_OUT_OF_MEMORY); }
    };
    if (typeof name === 'string' && /^[A-Z0-9_]+$/.test(name)) return 1;
    return () => ({});
  } });
  return gl;
}

// The page (and a popup beside it where `popup`), its frames drawn by the test (frame()), the app's frame `onFrame`.
async function atlasHost({ popup = false, onFrame = () => {}, storageOom = 0, popupStorageOom = 0, noPopupTexture = false } = {}) {
  const element = () => ({
    style: {}, attributes: [],
    addEventListener() {}, removeEventListener() {}, setAttribute() {}, removeAttribute() {}, appendChild() {}, remove() {},
    getBoundingClientRect: () => ({ width: 256, height: 256, left: 0, top: 0 }),
  });
  const mainGl = faultyGl(), popupGl = faultyGl();
  mainGl.st.storageOomNext = storageOom;
  popupGl.st.storageOomNext = popupStorageOom;
  popupGl.st.noTexture = noPopupTexture;
  const clock = { t: 0 };
  // (the page's timers held for the test to run: fireTimers)
  const timers = [];
  const timerIds = [];
  let nextTimerId = 1;
  const ctx2d = {
    font: '', fillStyle: '', textBaseline: '',
    measureText: () => ({ width: 10, actualBoundingBoxLeft: 1, actualBoundingBoxRight: 9, actualBoundingBoxAscent: 11, actualBoundingBoxDescent: 3 }),
    clearRect() {}, fillText() {},
    getImageData: (x, y, w, h) => { const data = new Uint8ClampedArray(w * h * 4); data[3] = 255; return { data, width: w, height: h }; },
  };
  const canvasHeard = new Map(), popupHeard = new Map();
  const mainCanvas = { ...element(), width: 0, height: 0, getContext: () => mainGl,
    addEventListener(name, f) { canvasHeard.set(name, [...(canvasHeard.get(name) || []), f]); } };
  const document = {
    ...element(), fonts: new Set(), body: element(), head: element(), documentElement: element(), title: '',
    createElement: () => ({ ...element(), width: 0, height: 0, getContext: () => ctx2d }),
    getElementById: (id) => id === 'c' ? mainCanvas : element(),
  };
  let popupRaf = null;
  const popupWin = {
    ...element(), devicePixelRatio: 1, closed: false, screenX: 0, screenY: 0,
    document: { ...element(), body: element(), head: element(), documentElement: element(), title: '',
      createElement: () => ({ ...element(), width: 0, height: 0, getContext: (kind) => kind === 'webgl2' ? popupGl : ctx2d,
        addEventListener(name, f) { popupHeard.set(name, f); } }) },
    requestAnimationFrame(fn) { popupRaf = fn; return 1; },
    cancelAnimationFrame() {},
    close() { this.closed = true; },
  };
  const rafs = [];
  const win = {
    ...element(), document, navigator: { platform: 'MacIntel' }, location: { search: '' }, URLSearchParams, ImageData: TestImageData,
    Intl, queueMicrotask, devicePixelRatio: 1, performance: { now: () => clock.t },
    setTimeout: (f) => { const id = nextTimerId++; timerIds.push(id); timers.push(f); return id; },
    clearTimeout: (id) => { const i = timerIds.indexOf(id); if (i >= 0) { timerIds.splice(i, 1); timers.splice(i, 1); } },
    requestAnimationFrame(fn) { rafs.push(fn); return rafs.length; },
    cancelAnimationFrame() {},
    getComputedStyle: () => ({ backgroundColor: '#fff' }),
    open: () => { popupWin.closed = false; return popupWin; },
  };
  win.window = win;
  vm.runInNewContext(source, win, { filename: 'host.js' });
  const H = win.__mbhost;
  const out = new Float64Array(8);
  // a glyph drawn and put at x, y (H.glyph then H.glyphPut, as text.pion asks)
  const put = (ch, x, y) => {
    const k = H.textKey(ch, 16, 400, 0);
    H.glyph(k, out);
    return H.glyphPut(k, x, y);
  };
  H.run('test', () => onFrame(put), () => {}, () => {}, () => {}, () => {});
  await new Promise((r) => setTimeout(r, 0));
  if (popup) assert.equal(H.windows(1, '{}'), 1, 'popup window opened');
  // the page's frame asked for drawn (false where none is asked)
  const frame = () => {
    const f = rafs.pop();
    rafs.length = 0;
    if (!f) return false;
    f(16);
    return true;
  };
  frame();
  // the page's context given back (its webglcontextrestored)
  const restore = () => { for (const f of canvasHeard.get('webglcontextrestored') || []) f({}); };
  const fireTimers = () => { const due = timers.splice(0); for (const f of due) f(); return due.length; };
  return { H, mainGl, popupGl, put, frame, rafs, clock, restore, timers, fireTimers,
    restorePopup: () => popupHeard.get('webglcontextrestored')({}),
    popupFrame: () => { const f = popupRaf; popupRaf = null; if (f) f(16); return !!f; } };
}

test('H.glyphPut refused as WebGL loses the context or the upload throws: the generation moves on and a frame is asked for (#990)', async () => {
  const { H, mainGl, put, rafs, frame } = await atlasHost();
  rafs.length = 0;
  let gen = H.atlasGeneration();
  const reads = mainGl.st.errorReads;
  // (as it went: a glyph put cleanly, nothing asked)
  assert.notEqual(put('A', 0, 0), false);
  assert.equal(H.atlasGeneration(), gen);
  assert.equal(rafs.length, 0);
  // an error left in the context (another's, or an out of memory GL kept after a put into the pages made already,
  // which allocates nothing) is not read: getError is a synchronous GPU round trip on WebGL2
  mainGl.st.errors.push(GL_INVALID_OPERATION);
  assert.notEqual(put('B', 20, 0), false);
  mainGl.st.oomNext = 1;
  assert.notEqual(put('C', 40, 0), false);
  assert.equal(H.atlasGeneration(), gen);
  assert.equal(mainGl.st.errorReads, reads, 'no getError for a glyph\'s put');
  // the context lost: nothing uploaded, refused
  mainGl.st.lost = true;
  const ups = mainGl.st.uploads;
  const lost = put('D', 60, 0);
  assert.ok(H.atlasGeneration() > gen, 'a lost context: the generation moved on');
  assert.equal(lost, false, 'a lost context refuses the put');
  assert.equal(mainGl.st.uploads, ups, 'nothing uploaded to a lost context');
  assert.equal(rafs.length, 1, 'a frame asked for to put them again');
  mainGl.st.lost = false;
  // A clean retry, then a separate failure.
  assert.equal(frame(), true);
  H.requestFrame();
  assert.equal(frame(), true);
  gen = H.atlasGeneration();
  mainGl.st.throwNext = 1;
  const threw = put('E', 80, 0);
  assert.ok(H.atlasGeneration() > gen, 'an upload that throws: the generation moved on');
  assert.equal(threw, false, 'an upload that throws refuses the put');
  // and then a clean put again
  gen = H.atlasGeneration();
  assert.notEqual(put('F', 100, 0), false);
  assert.equal(H.atlasGeneration(), gen);
  assert.equal(mainGl.st.errorReads, reads, 'no getError for any of them');
});

test('H.glyphPut in a frame reads no GL error, asks one frame however many are refused, none more while each refuses (#990)', async () => {
  let plan = { puts: 0, fail: false };
  let mainGl = null;
  const said = [];
  const host = await atlasHost({ onFrame: (put) => {
    if (plan.fail) mainGl.st.throwNext = plan.puts;
    for (let i = 0; i < plan.puts; i++) said.push(put(String.fromCharCode(65 + i), i * 20, 0));
  } });
  mainGl = host.mainGl;
  const { H, frame, rafs } = host;
  rafs.length = 0;

  // a frame of 5 glyphs put cleanly: no getError at all, not even once as it ends
  plan = { puts: 5, fail: false };
  const reads = mainGl.st.errorReads;
  H.requestFrame();
  let gen = H.atlasGeneration();
  assert.equal(frame(), true);
  assert.equal(mainGl.st.errorReads, reads, 'no getError for the frame\'s 5 puts');
  assert.equal(H.atlasGeneration(), gen);
  assert.equal(rafs.length, 0, 'nothing more asked');
  assert.ok(said.every((v) => v === true));

  // a frame whose puts threw: refused there, the generation moved on, one frame asked
  plan = { puts: 5, fail: true };
  said.length = 0;
  H.requestFrame();
  gen = H.atlasGeneration();
  assert.equal(frame(), true);
  assert.ok(said.every((v) => v === false), 'each refused');
  assert.equal(H.atlasGeneration(), gen + 1, 'five refusals invalidate the atlas just once');
  assert.equal(rafs.length, 1, 'a frame asked for to put them again');
  // that frame refused too: nothing more asked (no frame drawn without end while the puts fail)
  for (let i = 2; i <= 5; i++) {
    if (i > 2) H.requestFrame(); // an unrelated input or timer
    assert.equal(frame(), true);
    assert.equal(said.length, i * 5);
    assert.ok(said.every((v) => v === false));
    assert.equal(H.atlasGeneration(), gen + 1, `no new generation in frame ${i}`);
    assert.equal(rafs.length, 0, 'not asked again while each frame refuses');
  }
  // a frame with none refused, then one refused: asked again
  plan = { puts: 2, fail: false };
  H.requestFrame();
  assert.equal(frame(), true);
  plan = { puts: 2, fail: true };
  H.requestFrame();
  assert.equal(frame(), true);
  assert.equal(H.atlasGeneration(), gen + 2, 'a clean frame arms a new generation');
  assert.equal(rafs.length, 1, 'a refusal after a clean frame asks again');
  assert.equal(mainGl.st.errorReads, reads, 'no getError in any of these frames');
});

test('clean popup frames do not rearm the main window, and the popup gets its own retry', async () => {
  let host, failing = false, refused = 0;
  host = await atlasHost({ popup: true, onFrame: (put) => {
    if (!failing) return;
    host.mainGl.st.throwNext = 1;
    assert.equal(put('A', 0, 0), false);
    refused++;
  } });
  const { H, frame, popupFrame, rafs } = host;
  const gen = H.atlasGeneration();
  for (let i = 0; i < 5; i++) {
    H.requestFrame();
    failing = true;
    assert.equal(frame(), true);
    assert.equal(rafs.length, i ? 0 : 1);
    failing = false;
    assert.equal(popupFrame(), true);
    assert.equal(refused, i + 1);
    assert.equal(H.atlasGeneration(), gen + 1);
  }
  H.requestFrame();
  failing = true;
  assert.equal(popupFrame(), true);
  assert.equal(refused, 6);
  assert.equal(H.atlasGeneration(), gen + 2);
  assert.equal(frame(), true);
  assert.equal(refused, 7);
  assert.equal(H.atlasGeneration(), gen + 2);
  assert.equal(rafs.length, 0);
});

test('a new popup copies glyphs the page took while the old popup was lost', async () => {
  const { H, put, frame, mainGl, popupGl } = await atlasHost({ popup: true });
  popupGl.st.lost = true;
  assert.equal(put('A', 0, 0), false);
  assert.equal(frame(), true);
  assert.equal(put('A', 0, 0), false);
  assert.equal(mainGl.st.uploads, 2);
  assert.equal(H.windows(3, 1), 1);
  await Promise.resolve();
  popupGl.st.lost = false;
  assert.equal(H.windows(1, 0, '{}'), 1);
  assert.equal(popupGl.st.uploads, 1, 'the page copied the glyph to the empty atlas');
});

test('a restored WebGL context replaces a refused atlas and has its own retry, in either window', async () => {
  for (const popup of [false, true]) {
    const { H, mainGl, popupGl, put, frame, rafs, restore, restorePopup } = await atlasHost({ popup });
    const gl = popup ? popupGl : mainGl;
    gl.st.lost = true;
    assert.equal(put('A', 0, 0), false);
    assert.equal(frame(), true);
    assert.equal(put('B', 32, 0), false);
    assert.equal(rafs.length, 0);
    const gen = H.atlasGeneration();
    gl.st.lost = false;
    if (popup) {
      gl.st.throwNext = 1; // even copying the page's pixels into the new texture can fail
      restorePopup();
      assert.equal(gl.st.throwNext, 0);
    } else restore();
    assert.equal(H.atlasGeneration(), gen + 1, 'the empty atlas needs all glyphs');
    assert.equal(rafs.length, 1);
    assert.equal(frame(), true);
    const uploads = gl.st.uploads;
    assert.equal(put('A', 0, 0), true);
    assert.equal(gl.st.uploads, uploads + 1);
    gl.st.throwNext = 1;
    const restored = H.atlasGeneration();
    assert.equal(put('B', 32, 0), false);
    assert.equal(H.atlasGeneration(), restored + 1, 'the old refusal no longer suppresses a retry');
    assert.equal(rafs.length, 1);
  }
});

test('glyphs and covers put in a frame read no GL error (a synchronous GPU round trip on WebGL2)', async () => {
  let mainGl = null, H = null, said = null;
  const px = new Uint8Array(24).fill(9);
  const host = await atlasHost({ onFrame: (put) => {
    if (!said) return;
    said.glyph = put('A', 0, 0);
    said.cover = H.atlasPut(0, 64, 6, 4, px);
    said.glyph2 = put('B', 20, 0);
  } });
  ({ mainGl, H } = host);
  host.rafs.length = 0;
  said = {};
  const reads = mainGl.st.errorReads, gen = H.atlasGeneration();
  H.requestFrame();
  host.frame();
  assert.equal(said.glyph, true);
  assert.equal(said.cover, true);
  assert.equal(said.glyph2, true);
  assert.equal(mainGl.st.errorReads, reads, 'zero getError for H.glyphPut, H.atlasPut and the frame\'s end');
  assert.equal(H.atlasGeneration(), gen);
  assert.equal(host.rafs.length, 0, 'nothing more asked');
});

test('the atlas grown still reads GL\'s out of memory as its pages are made (texStorage3D), and only then (#990)', async () => {
  let mainGl = null, H = null, go = 0, grew = [];
  const host = await atlasHost({ onFrame: (put) => {
    if (!go) return;
    assert.notEqual(put('A', 0, 0), false);
    if (go === 2) mainGl.st.storageOomNext = 1;
    grew.push(H.atlasPages(false, go + 1));
  } });
  ({ mainGl, H } = host);
  go = 1;
  let reads = mainGl.st.errorReads;
  H.requestFrame();
  host.frame();
  assert.deepEqual(grew, [true]);
  assert.ok(mainGl.st.errorReads > reads, 'pages made: GL asked whether it ran out of memory');
  assert.equal(H.atlasPagesNow(false), 2);
  go = 2;
  H.requestFrame();
  host.frame();
  assert.deepEqual(grew, [true, false], 'pages GL ran out of memory for: refused');
  assert.equal(H.atlasPagesNow(false), 2, 'the atlas kept as it was');
});

// The atlas's pages made where GL runs out of memory (texStorage3D, atlasMake): as the page's context is first made,
// a popup's, or the page's given back after it was lost. No texture kept, GL's errors read off there; each put then
// refused (the generation moved on, one frame asked), and the atlas made again at the next put ATLAS_AGAIN_MS (500 ms)
// on, every glyph put again once it is. Puts themselves read no GL error.
async function atlasOomRecovers(host, gl, label) {
  const { H, put, rafs, clock } = host;
  assert.equal(gl.st.errors.length, 0, `${label}: GL's out of memory read off as the pages were made`);
  rafs.length = 0;
  let gen = H.atlasGeneration();
  assert.equal(put('A', 0, 0), false, `${label}: a glyph put with no atlas is refused`);
  assert.ok(H.atlasGeneration() > gen, `${label}: the generation moved on`);
  assert.equal(rafs.length, 1, `${label}: a frame asked for`);
  assert.equal(gl.st.errors.length, 0, `${label}: the retry's out of memory read off too`);
  // (not tried again within ATLAS_AGAIN_MS)
  const reads = gl.st.errorReads;
  assert.equal(put('B', 20, 0), false);
  assert.equal(H.atlasGeneration(), gen + 1, `${label}: a second refusal left the generation alone`);
  assert.equal(gl.st.errorReads, reads, `${label}: no GL error read for a put while it waits to try again`);
  assert.equal(H.atlasPut(0, 64, 6, 4, new Uint8Array(24)), false, `${label}: a cover refused too`);
  // ATLAS_AGAIN_MS on, GL has the memory: made again, every glyph put again, this one taken
  clock.t += 600;
  gen = H.atlasGeneration();
  assert.equal(put('C', 40, 0), true, `${label}: the atlas made again takes the glyph`);
  assert.equal(H.atlasGeneration(), gen + 1, `${label}: every glyph put again in it`);
  const after = gl.st.errorReads;
  assert.equal(put('D', 60, 0), true);
  assert.equal(H.atlasPut(0, 64, 6, 4, new Uint8Array(24)), true);
  assert.equal(gl.st.errorReads, after, `${label}: puts into the atlas made read no GL error`);
  gl.st.throwNext = 1;
  assert.equal(put('E', 80, 0), false);
  assert.equal(H.atlasGeneration(), gen + 2, `${label}: a remade atlas has its own retry`);
}

test('the page\'s atlas GL ran out of memory for as its context was first made: puts refused, made again later (#990)', async () => {
  // 5 initial fallback sides (4096..256) + 5 descending retry sides in atlasAgain before recovery
  const host = await atlasHost({ storageOom: 10 });
  await atlasOomRecovers(host, host.mainGl, 'first made');
});

test('a popup\'s atlas GL ran out of memory for as it opened: puts refused for every window, made again later (#990)', async () => {
  const host = await atlasHost({ popup: true, popupStorageOom: 2 });
  await atlasOomRecovers(host, host.popupGl, 'popup');
});

test('the page\'s atlas GL ran out of memory for as its lost context was given back: puts refused, made again later (#990)', async () => {
  const host = await atlasHost();
  assert.notEqual(host.put('A', 0, 0), false);
  // 5 initial fallback sides (4096..256) + 5 descending retry sides in atlasAgain before recovery
  host.mainGl.st.storageOomNext = 10;
  host.restore();
  host.frame();  // (the frame asked for as it is given back)
  await atlasOomRecovers(host, host.mainGl, 'given back');
});

test('a popup opened with no atlas (out of memory) gets the page\'s glyphs back as the atlas is grown: every glyph put again (#990)', async () => {
  const host = await atlasHost({ popup: true, popupStorageOom: 1 });
  const { H, mainGl, popupGl, put, clock } = host;
  // (popupStorageOom: the popup's first atlas refused; the page's glyph put before it was opened is in the page's alone)
  clock.t += 600;
  host.frame();
  host.popupFrame();
  const reads = mainGl.st.errorReads, popupReads = popupGl.st.errorReads;
  const gen = H.atlasGeneration();
  assert.equal(H.atlasPages(false, 2), true);
  assert.ok(H.atlasGeneration() > gen, 'the popup given an atlas, empty: every glyph put again in every window');
  const m = mainGl.st.uploads, p = popupGl.st.uploads;
  assert.equal(put('B', 20, 0), true);
  assert.equal(mainGl.st.uploads - m, 1);
  assert.equal(popupGl.st.uploads - p, 1, 'put in the popup\'s atlas too');
  const putReads = [mainGl.st.errorReads, popupGl.st.errorReads];
  assert.equal(put('C', 40, 0), true);
  assert.deepEqual([mainGl.st.errorReads, popupGl.st.errorReads], putReads, 'a put reads no GL error');
  assert.ok(mainGl.st.errorReads >= reads && popupGl.st.errorReads >= popupReads);
});

test('a popup whose createTexture returned null gets its atlas on a timer even without new puts', async () => {
  const { H, clock, fireTimers, rafs, popupGl, put } = await atlasHost({ popup: true, noPopupTexture: true });
  const gen = H.atlasGeneration();
  clock.t += 600;
  fireTimers();
  assert.equal(H.atlasGeneration(), gen + 1);
  assert.equal(rafs.length, 1);
  const n = popupGl.st.uploads;
  assert.equal(put('A', 0, 0), true);
  assert.equal(popupGl.st.uploads, n + 1);
});

test('a popup opened with no atlas gets one on a timer though nothing is put, the page\'s glyphs put again; tried on while GL stays short (#990)', async () => {
  const host = await atlasHost({ popup: true, popupStorageOom: 2 });
  const { H, popupGl, put, clock, rafs } = host;
  host.frame();
  host.popupFrame();
  rafs.length = 0;
  let gen = H.atlasGeneration();
  // the first try (GL still short): nothing made, nothing asked, tried again later
  clock.t += 600;
  assert.ok(host.fireTimers() >= 1, 'a try at the atlas on a timer');
  assert.equal(H.atlasGeneration(), gen, 'nothing made: nothing put again');
  assert.equal(rafs.length, 0, 'no frame asked while GL is short');
  assert.equal(popupGl.st.errors.length, 0, 'its out of memory read off');
  assert.ok(host.timers.length >= 1, 'tried again later');
  // the next: made, every glyph put again and a frame asked for, with no put to bring it about
  clock.t += 600;
  host.fireTimers();
  assert.ok(H.atlasGeneration() > gen, 'the popup\'s atlas made: every glyph put again');
  assert.equal(rafs.length, 1, 'a frame asked for to put them');
  const p = popupGl.st.uploads, reads = popupGl.st.errorReads;
  assert.equal(put('A', 0, 0), true);
  assert.equal(popupGl.st.uploads - p, 1, 'put in the popup\'s atlas');
  assert.equal(popupGl.st.errorReads, reads, 'a put reads no GL error');
  gen = H.atlasGeneration();
  clock.t += 600;
  host.fireTimers();
  assert.equal(H.atlasGeneration(), gen, 'nothing more once every window has its atlas');
});

test('H.glyphPut and H.atlasPut with a popup beside the page: one window refusing refuses the put, every window put again (#990)', async () => {
  const { H, mainGl, popupGl, put, rafs, frame } = await atlasHost({ popup: true });
  rafs.length = 0;
  let gen = H.atlasGeneration();
  const reads = mainGl.st.errorReads, popupReads = popupGl.st.errorReads;
  // both take it
  let m = mainGl.st.uploads, p = popupGl.st.uploads;
  assert.notEqual(put('A', 0, 0), false);
  assert.equal(mainGl.st.uploads - m, 1);
  assert.equal(popupGl.st.uploads - p, 1);
  assert.equal(H.atlasGeneration(), gen);
  // the page's takes it, the popup's upload throws: refused, the generation moved on for both
  popupGl.st.throwNext = 1;
  const threw = put('B', 20, 0);
  assert.ok(H.atlasGeneration() > gen, 'the popup\'s upload that threw: the generation moved on for every window');
  assert.equal(threw, false, 'the popup\'s upload that threw refuses the put');
  assert.equal(rafs.length, 1, 'a frame asked for to put them again');
  assert.equal(frame(), true);
  H.requestFrame();
  assert.equal(frame(), true);
  // the popup's context lost: refused, the page's still put
  gen = H.atlasGeneration();
  popupGl.st.lost = true;
  m = mainGl.st.uploads;
  const lost = put('C', 40, 0);
  assert.ok(H.atlasGeneration() > gen, 'the popup\'s lost context: the generation moved on for every window');
  assert.equal(lost, false, 'the popup\'s lost context refuses the put');
  assert.equal(mainGl.st.uploads - m, 1, 'the page\'s put all the same');
  popupGl.st.lost = false;

  // a cover: the popup's refusal says false, nothing marked put
  const px = new Uint8Array(24).fill(200);
  assert.equal(H.atlasPut(0, 64, 6, 4, px), true);
  popupGl.st.throwNext = 1;
  assert.equal(H.atlasPut(10, 64, 6, 4, px), false, 'a cover the popup\'s upload threw for');
  popupGl.st.lost = true;
  assert.equal(H.atlasPut(20, 64, 6, 4, px), false, 'a cover the popup\'s lost context did not take');
  popupGl.st.lost = false;
  assert.equal(H.atlasPut(30, 64, 6, 4, px), true);
  assert.equal(mainGl.st.errorReads, reads, 'no getError in the page\'s context');
  assert.equal(popupGl.st.errorReads, popupReads, 'no getError in the popup\'s context');
});

test('H.atlasPut says false where WebGL lost the context or threw, reads no GL error, and asks no frame (#990)', async () => {
  const { H, mainGl, rafs } = await atlasHost();
  rafs.length = 0;
  const reads = mainGl.st.errorReads;
  const px = new Uint8Array(24).fill(100);
  const gen = H.atlasGeneration();
  assert.equal(H.atlasPut(5, 7, 6, 4, px), true);
  mainGl.st.errors.push(GL_INVALID_OPERATION);
  assert.equal(H.atlasPut(15, 7, 6, 4, px), true, 'another\'s INVALID_OPERATION is not read');
  mainGl.st.lost = true;
  assert.equal(H.atlasPut(35, 7, 6, 4, px), false, 'a lost context refuses the cover');
  mainGl.st.lost = false;
  mainGl.st.throwNext = 1;
  assert.equal(H.atlasPut(45, 7, 6, 4, px), false, 'an upload that throws refuses the cover');
  assert.equal(H.atlasPut(55, 7, 6, 4, px), true);
  assert.equal(mainGl.st.errorReads, reads, 'no getError for a cover\'s put');
  assert.equal(rafs.length, 0, 'a cover refused asks no frame: the app asks for it again (halo.pion)');
  assert.equal(H.atlasGeneration(), gen, 'refused covers leave the glyph generation alone');
});

test('a glyph\'s picture trimmed to its ink with a pixel of room round it (glyphTrim): placed where it was drawn, none where it has no ink', () => {
  const element = () => ({ style: {}, addEventListener() {}, setAttribute() {}, removeAttribute() {}, appendChild() {}, remove() {} });
  const uploads = [];
  const gl = new Proxy({}, { get(_, name) {
    if (name === 'getShaderParameter' || name === 'getProgramParameter') return () => true;
    if (name === 'texSubImage3D') return (...args) => uploads.push({ w: args[5], h: args[6], src: args.at(-1) });
    if (typeof name === 'string' && /^[A-Z0-9_]+$/.test(name)) return 1;
    return () => ({});
  } });
  const mainCanvas = { ...element(), width: 0, height: 0, getContext: () => gl,
    getBoundingClientRect: () => ({ width: 256, height: 256, left: 0, top: 0 }) };
  // ink (drawn in black) where `inked` says, by default on columns 4..6 and rows 3..5 of the picture; the canvas's
  // bounds as `bounds` says
  let inked = (c, r) => c >= 4 && c <= 6 && r >= 3 && r <= 5 ? (r === 3 ? 1 : 200) : 0;
  let bounds = { width: 10, actualBoundingBoxLeft: 1, actualBoundingBoxRight: 9, actualBoundingBoxAscent: 11, actualBoundingBoxDescent: 3 };
  const ctx2d = {
    font: '', fillStyle: '', textBaseline: '',
    measureText() { return bounds; },
    clearRect() {}, fillText() {},
    getImageData(x, y, w, h) {
      const data = new Uint8ClampedArray(w * h * 4);
      for (let r = 0; r < h; r++) for (let c = 0; c < w; c++) data[(r * w + c) * 4 + 3] = inked(c, r);
      return { data, width: w, height: h };
    },
  };
  const document = { ...element(), fonts: new Set(), body: element(), title: '',
    createElement: () => ({ ...element(), width: 0, height: 0, getContext: () => ctx2d }),
    getElementById: (id) => id === 'c' ? mainCanvas : element() };
  const win = { ...element(), document, navigator: { platform: 'MacIntel' }, location: { search: '' }, URLSearchParams, ImageData: TestImageData,
    Intl, queueMicrotask, devicePixelRatio: 2, performance: { now: () => 0 }, requestAnimationFrame() {} };
  win.window = win;
  vm.runInNewContext(source, win, { filename: 'host.js' });
  const H = win.__mbhost;
  H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
  const out = new Float64Array(8);
  // (drawn with two pixels of room: left at floor(-1 * 2) - 2 = -4, top 2 + ceil(11 * 2) = 24 above the baseline)
  const k = H.textKey('中', 16, 400, 0);
  H.glyph(k, out);
  assert.deepEqual([out[2] * 2, out[3] * 2], [5, 5], 'its ink 3 by 3 (a cover of 1 its ink too), a pixel round it');
  assert.deepEqual([out[4] * 2, out[5] * 2], [-4 + 3, -24 + 2], 'moved by the columns and rows taken off');
  H.glyphPut(k, 0, 0);
  const up = uploads.at(-1);
  assert.deepEqual([up.w, up.h], [5, 5]);
  const a = (x, y) => up.src.data[(y * 5 + x) * 4 + 3];
  for (let i = 0; i < 5; i++) {
    assert.equal(a(i, 0) + a(i, 4) + a(0, i) + a(4, i), 0, 'a pixel of room each side');
  }
  assert.deepEqual([a(1, 1), a(2, 2), a(3, 3)], [1, 200, 200], 'its ink kept where it was');
  // ink reaching the picture's top left corner (a canvas's antialiasing past its bounds): a pixel of room added there
  inked = (c, r) => c <= 2 && r <= 1 ? 90 : 0;
  const ke = H.textKey('中', 18, 400, 0);
  H.glyph(ke, out);
  assert.deepEqual([out[2] * 2, out[3] * 2], [5, 4], 'its ink 3 by 2, a pixel round it');
  assert.deepEqual([out[4] * 2, out[5] * 2], [-4 - 1, -24 - 1], 'moved a pixel up and left');
  H.glyphPut(ke, 0, 0);
  const ue = uploads.at(-1);
  assert.deepEqual([ue.src.data[3], ue.src.data[(1 * 5 + 1) * 4 + 3], ue.src.data[(2 * 5 + 3) * 4 + 3]], [0, 90, 90]);
  // a glyph 510 pixels wide (drawn 514 with its room): trimmed to 512, kept; one wider: none
  bounds = { width: 255, actualBoundingBoxLeft: 0, actualBoundingBoxRight: 255, actualBoundingBoxAscent: 11, actualBoundingBoxDescent: 3 };
  inked = (c, r) => c >= 2 && c <= 511 && r >= 2 && r <= 10 ? 255 : 0;
  const kw = H.textKey('一', 400, 400, 0);
  H.glyph(kw, out);
  assert.deepEqual([out[2] * 2, out[3] * 2], [512, 11], 'a glyph 510 wide kept, 512 with its room');
  inked = (c, r) => c >= 1 && c <= 511 && r >= 2 && r <= 10 ? 255 : 0;
  const kw2 = H.textKey('一', 401, 400, 0);
  H.glyph(kw2, out);
  assert.equal(out[2], 0, '511 wide: 513 with its room, none');
  bounds = { width: 10, actualBoundingBoxLeft: 1, actualBoundingBoxRight: 9, actualBoundingBoxAscent: 11, actualBoundingBoxDescent: 3 };
  inked = () => 0;
  const kb = H.textKey('中', 17, 400, 0);
  H.glyph(kb, out);
  assert.equal(out[2], 0, 'no ink: no picture');
  assert.equal(H.glyphPut(kb, 0, 0), false);
});

test('H.glyphPut skips UNPACK_PREMULTIPLY_ALPHA_WEBGL for monochrome glyphs and toggles+restores it for color glyphs', () => {
  const element = () => ({ style: {}, addEventListener() {}, setAttribute() {}, removeAttribute() {}, appendChild() {}, remove() {} });
  const premulCalls = [];
  const gl = new Proxy({}, { get(_, name) {
    if (name === 'UNPACK_PREMULTIPLY_ALPHA_WEBGL') return 0x9241;
    if (name === 'pixelStorei') return (k, v) => { if (k === 0x9241) premulCalls.push(v); };
    if (name === 'getShaderParameter' || name === 'getProgramParameter') return () => true;
    if (typeof name === 'string' && /^[A-Z0-9_]+$/.test(name)) return 1;
    return () => ({});
  } });
  const mainCanvas = { ...element(), width: 0, height: 0, getContext: () => gl,
    getBoundingClientRect: () => ({ width: 256, height: 256, left: 0, top: 0 }) };
  let colorMode = false;
  const bounds = { width: 10, actualBoundingBoxLeft: 1, actualBoundingBoxRight: 9, actualBoundingBoxAscent: 11, actualBoundingBoxDescent: 3 };
  const ctx2d = {
    font: '', fillStyle: '', textBaseline: '',
    measureText() { return bounds; },
    clearRect() {}, fillText() {},
    getImageData(x, y, w, h) {
      const data = new Uint8ClampedArray(w * h * 4);
      const idx = (3 * w + 4) * 4;
      if (colorMode) { data[idx] = 240; data[idx + 1] = 180; data[idx + 2] = 40; }
      data[idx + 3] = 200;
      return { data, width: w, height: h };
    },
  };
  const document = { ...element(), fonts: new Set(), body: element(), title: '',
    createElement: () => ({ ...element(), width: 0, height: 0, getContext: () => ctx2d }),
    getElementById: (id) => id === 'c' ? mainCanvas : element() };
  const win = { ...element(), document, navigator: { platform: 'MacIntel' }, location: { search: '' }, URLSearchParams, ImageData: TestImageData,
    Intl, queueMicrotask, devicePixelRatio: 2, performance: { now: () => 0 }, requestAnimationFrame() {} };
  win.window = win;
  vm.runInNewContext(source, win, { filename: 'host.js' });
  const H = win.__mbhost;
  H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
  const out = new Float64Array(8);

  // Monochrome glyph: zero UNPACK_PREMULTIPLY_ALPHA_WEBGL calls
  colorMode = false;
  const km = H.textKey('A', 16, 400, 0);
  H.glyph(km, out);
  assert.equal(out[6], 0, 'monochrome glyph color=0');
  assert.equal(H.glyphPut(km, 0, 0), true);
  assert.deepEqual(premulCalls, [], 'monochrome glyph skips UNPACK_PREMULTIPLY_ALPHA_WEBGL toggle');

  // Color glyph (emoji): enables then restores UNPACK_PREMULTIPLY_ALPHA_WEBGL
  colorMode = true;
  const kc = H.textKey('😀', 16, 400, 0);
  H.glyph(kc, out);
  assert.equal(out[6], 1, 'emoji glyph color=1');
  assert.equal(H.glyphPut(kc, 16, 0), true);
  assert.deepEqual(premulCalls, [true, false], 'color glyph enables and restores UNPACK_PREMULTIPLY_ALPHA_WEBGL');
});

test('glyph ink bridge returns baseline-relative boxes and rejects incomplete output', () => {
  const saved = globalThis.__mbhost;
  globalThis.__mbhost = browser().H;
  try {
    const memory = new WebAssembly.Memory({initial: 1});
    const rt = {getMemory: () => memory, getExports: () => ({}), imports: {pion_rt: {}},
      readUtf8: (p, n) => new TextDecoder().decode(new Uint8Array(memory.buffer, Number(p), Number(n)))};
    const { bridge } = attachHostBridge(rt);
    new Uint8Array(memory.buffer, 8, 2).set([65, 32]);
    const measure = (length, cap) => bridge.mb_web_glyph_ink_bbox(8n, BigInt(length), 16, 400, 0, 64n, cap);
    assert.equal(measure(0, 6), -1);
    assert.equal(measure(0, 7), 0);
    assert.equal(measure(2, 7), -1);
    assert.equal(measure(2, 14), 2);
    assert.deepEqual(Array.from(new Float64Array(memory.buffer, 64, 14)),
      [0, 1, 8, -2, -12, 6, 4, 1, 1, 4, 0, 0, 0, 0]);
    new Uint8Array(memory.buffer, 8, 3).set(new TextEncoder().encode('　'));
    assert.equal(measure(3, 7), 1);
    assert.deepEqual(Array.from(new Float64Array(memory.buffer, 64, 7)), [0, 1, 16, 0, 0, 0, 0]);
    assert.equal(bridge.invar_hostapi_get_native_glyph_ink_bbox(), 0n);
    assert.equal(bridge.invar_hostapi_call_native_glyph_ink_bbox(), -1);
  } finally {
    globalThis.__mbhost = saved;
  }
});

async function atlasFallbackHost({ max2d = 0, max3d = 0, maxLayers = 256, failSides = {}, onFrame = null } = {}) {
  let curMax2d = max2d;
  let curMax3d = max3d;
  let curFailSides = { ...failSides };
  let curNow = 1000;
  const texStorageCalls = [];
  const shaderSources = [];
  const uploads = [];
  const copies = [];
  const errors = [];
  const timers = [];
  const timerIds = [];
  let nextTimerId = 1;
  const rafs = [];
  const canvasHeard = new Map();
  let lost = false;
  let nextId = 1;
  const GL_MAX_TEXTURE_SIZE = 0x0d33;
  const GL_MAX_3D_TEXTURE_SIZE = 0x8073;
  const GL_MAX_ARRAY_TEXTURE_LAYERS = 0x88ff;
  const gl = new Proxy({}, { get(_, name) {
    if (name === 'NO_ERROR') return 0;
    if (name === 'INVALID_OPERATION') return GL_INVALID_OPERATION;
    if (name === 'OUT_OF_MEMORY') return GL_OUT_OF_MEMORY;
    if (name === 'MAX_TEXTURE_SIZE') return GL_MAX_TEXTURE_SIZE;
    if (name === 'MAX_3D_TEXTURE_SIZE') return GL_MAX_3D_TEXTURE_SIZE;
    if (name === 'MAX_ARRAY_TEXTURE_LAYERS') return GL_MAX_ARRAY_TEXTURE_LAYERS;
    if (name === 'TEXTURE_2D_ARRAY') return 0x8c1a;
    if (name === 'getParameter') return (p) => {
      if (p === GL_MAX_TEXTURE_SIZE) return curMax2d || null;
      if (p === GL_MAX_3D_TEXTURE_SIZE) return curMax3d || null;
      if (p === GL_MAX_ARRAY_TEXTURE_LAYERS) return maxLayers;
      return null;
    };
    if (name === 'getError') return () => errors.length ? errors.shift() : 0;
    if (name === 'isContextLost') return () => lost;
    if (name === 'createTexture') return () => ({ id: nextId++ });
    if (name === 'createBuffer' || name === 'createFramebuffer' || name === 'createVertexArray' ||
        name === 'createShader' || name === 'createProgram') return () => ({ id: nextId++ });
    if (name === 'getShaderParameter' || name === 'getProgramParameter') return () => true;
    if (name === 'checkFramebufferStatus') return () => 1;
    if (name === 'getShaderInfoLog' || name === 'getProgramInfoLog') return () => '';
    if (name === 'getUniformLocation') return () => ({});
    if (name === 'getAttribLocation') return () => 0;
    if (name === 'getUniformBlockIndex') return () => 0;
    if (name === 'getExtension') return () => null;
    if (name === 'shaderSource') return (_sh, src) => { shaderSources.push(String(src)); };
    if (name === 'texStorage3D') return (_t, _l, _fmt, w, h, d) => {
      texStorageCalls.push([w, h, d]);
      if (curFailSides[w]) errors.push(curFailSides[w]);
    };
    if (name === 'texSubImage3D') return (_t, _l, x, y, z, w, h) => { uploads.push([x, y, z, w, h]); };
    if (name === 'copyTexSubImage3D') return (_t, _l, x, y, z, sx, sy, w, h) => { copies.push([x, y, z, sx, sy, w, h]); };
    if (typeof name === 'string' && /^[A-Z0-9_]+$/.test(name)) return 1;
    return () => {};
  } });
  const element = () => ({
    style: {}, attributes: [],
    addEventListener() {}, removeEventListener() {}, setAttribute() {}, removeAttribute() {}, appendChild() {}, remove() {},
    getBoundingClientRect: () => ({ width: 256, height: 256, left: 0, top: 0 }),
  });
  const ctx2d = {
    font: '', fillStyle: '', textBaseline: '',
    measureText: () => ({ width: 10, actualBoundingBoxLeft: 1, actualBoundingBoxRight: 9, actualBoundingBoxAscent: 11, actualBoundingBoxDescent: 3 }),
    clearRect() {}, fillText() {},
    getImageData: (_x, _y, w, h) => { const data = new Uint8ClampedArray(w * h * 4); data[3] = 255; return { data, width: w, height: h }; },
  };
  const canvas = { ...element(), width: 256, height: 256, getContext: () => gl,
    addEventListener(name, f) { canvasHeard.set(name, [...(canvasHeard.get(name) || []), f]); } };
  const document = {
    ...element(), fonts: new Set(), body: element(), head: element(), documentElement: element(), title: '',
    createElement: () => ({ ...element(), width: 0, height: 0, getContext: () => ctx2d }),
    getElementById: (id) => id === 'c' ? canvas : element(),
  };
  const win = {
    ...element(), document, navigator: { platform: 'MacIntel' }, location: { search: '' }, URLSearchParams, ImageData: TestImageData,
    Intl, queueMicrotask, devicePixelRatio: 1, performance: { now: () => curNow },
    setTimeout: (f) => { const id = nextTimerId++; timerIds.push(id); timers.push(f); return id; },
    clearTimeout: (id) => { const i = timerIds.indexOf(id); if (i >= 0) { timerIds.splice(i, 1); timers.splice(i, 1); } },
    requestAnimationFrame(fn) { rafs.push(fn); return rafs.length; },
    cancelAnimationFrame() {},
    getComputedStyle: () => ({ backgroundColor: '#fff' }),
  };
  win.window = win;
  vm.runInNewContext(source, win, { filename: 'host.js' });
  const H = win.__mbhost;
  const out = new Float64Array(8);
  const put = (ch, x, y) => {
    const k = H.textKey(ch, 16, 400, 0);
    H.glyph(k, out);
    return H.glyphPut(k, x, y);
  };
  H.run('test', onFrame || (() => {}), () => {}, () => {}, () => {}, () => {});
  await new Promise((r) => setTimeout(r, 0));
  const restore = () => { for (const f of canvasHeard.get('webglcontextrestored') || []) f({}); };
  return {
    H, texStorageCalls, shaderSources, uploads, copies, timers, rafs, put, restore,
    setLost: (v) => { lost = v; },
    setLimits: ({ max2d: m2, max3d: m3 }) => { if (m2 !== undefined) curMax2d = m2; if (m3 !== undefined) curMax3d = m3; },
    setFailSides: (f) => { curFailSides = { ...f }; },
    setNow: (v) => { curNow = v; },
  };
}

test('WebGL2 atlas falls back by MAX_TEXTURE_SIZE, MAX_3D_TEXTURE_SIZE, and OOM before shaders compile', async () => {
  // 1. max2d=2048 clamps straight to 2048 without trying 4096; fragment shader reads textureSize(u_atlas, 0)
  //    dynamically (no MB_ATLAS_SIDE macro) while leaving unrelated 4096.0 bit-packing literals intact.
  {
    const host = await atlasFallbackHost({ max2d: 2048, max3d: 2048 });
    const inst = new Float64Array(64);
    inst[0] = 0; inst[1] = 0; inst[2] = 16; inst[3] = 16; inst[5] = 1;
    inst[8] = 1; inst[9] = 1; inst[10] = 1; inst[11] = 1;
    inst[12] = 10; inst[13] = 0; inst[14] = 12; inst[15] = 12;
    inst[16] = -1e9; inst[17] = -1e9; inst[18] = 1e9; inst[19] = 1e9;
    host.H.present(inst, 1, 256, 256, 1);
    assert.deepEqual(host.texStorageCalls, [[2048, 2048, 1]]);
    assert.equal(host.H.atlasSize(false), 2048);
    assert.equal(host.H.atlasPagesMost(false), 8);
    const atlasFs = host.shaderSources.filter((s) => /textureSize\(\s*u_atlas\s*,\s*0\s*\)/.test(s));
    assert.ok(atlasFs.length > 0, 'glyph fragment shader reads dynamic textureSize(u_atlas, 0)');
    assert.ok(atlasFs.every((s) => !s.includes('MB_ATLAS_SIDE')), 'MB_ATLAS_SIDE removed in favor of textureSize');
    assert.ok(atlasFs.some((s) => s.includes('4096.0')), 'unrelated 4096.0 bit-packing literals preserved');
    for (const s of atlasFs) {
      const start = s.search(/textureSize\(\s*u_atlas\s*,\s*0\s*\)/);
      const endRel = start >= 0 ? s.slice(start).search(/texture\(\s*u_atlas\s*,\s*vec3\(\s*uv\s*,\s*layer\s*\)\s*\)/) : -1;
      assert.ok(start >= 0 && endRel > 0, 'GLSL atlas sampling block present');
      const compact = s.slice(start, start + endRel).replace(/\s+/g, '');
      assert.ok(compact.includes('floor(v_c2.y/atlas_sz.y)'), 'GLSL layer divisor uses atlas_sz.y');
      assert.ok(compact.includes('v_c2.y-layer*atlas_sz.y'), 'GLSL layer wrap uses atlas_sz.y');
      assert.ok(compact.includes(')/atlas_sz;'), 'GLSL uv divisor uses atlas_sz');
      assert.ok(!compact.includes('4096'), 'GLSL atlas sampling block has no hardcoded 4096');
    }
    const allAtlasSamples = host.shaderSources.reduce((n, s) => n + (s.match(/texture\(\s*u_atlas\b/g) || []).length, 0);
    assert.equal(allAtlasSamples, atlasFs.length, 'every GLSL u_atlas sample uses dynamic textureSize');
    assert.equal(host.H.atlasPages(false, 2), true);
    assert.equal(host.H.atlasPagesNow(false), 2);
    assert.deepEqual(host.copies, [[0, 0, 0, 0, 0, 2048, 2048]]);
    assert.equal(host.put('A', 2048, 0), false, 'rejects glyph past 2048 page width');
    assert.equal(host.put('A', 10, 2048), true, 'accepts glyph on page 1 at y=2048');
    assert.deepEqual(host.uploads[0].slice(0, 3), [10, 0, 1]);
    assert.equal(host.H.atlasPut(2040, 0, 16, 4, new Uint8Array(64)), false);
    assert.equal(host.H.atlasPut(12, 2060, 4, 4, new Uint8Array(16)), true);
    assert.deepEqual(host.uploads[1], [12, 12, 1, 4, 4]);
    // Raising MAX_TEXTURE_SIZE to 4096 after atlasSize(false) was read must NOT jump back to 4096 on contextRestored.
    host.setLimits({ max2d: 4096, max3d: 4096 });
    host.texStorageCalls.length = 0;
    host.restore();
    assert.deepEqual(host.texStorageCalls, [[2048, 2048, 1]]);
    assert.equal(host.H.atlasSize(false), 2048);
    assert.equal(host.H.atlasPagesNow(false), 1);
    // Grow to 2 pages at 2048, then call renderInit directly from multi-page state:
    // renderInit must reset BOTH atlasPagesN (1) and atlasSizeRead/atlasSide (re-probing 4096).
    assert.equal(host.H.atlasPages(false, 2), true);
    assert.equal(host.H.atlasPagesNow(false), 2);
    host.texStorageCalls.length = 0;
    host.H.renderInit(256, 256, 1);
    assert.equal(host.H.atlasPagesNow(false), 1);
    assert.deepEqual(host.texStorageCalls, [[4096, 4096, 1]]);
    assert.equal(host.H.atlasSize(false), 4096);
  }
  // 2. max2d=4096, max3d=2048 where texStorage3D(4096) fails INVALID_OPERATION jumps straight to 2048
  {
    const host = await atlasFallbackHost({
      max2d: 4096,
      max3d: 2048,
      failSides: { 4096: GL_INVALID_OPERATION },
    });
    assert.deepEqual(host.texStorageCalls, [[4096, 4096, 1], [2048, 2048, 1]]);
    assert.equal(host.H.atlasSize(false), 2048);
    assert.equal(host.timers.length, 0, 'intermediate failure must not arm atlasWatch');
  }
  // 3. OOM at 4096 and 2048 settles at 1024 with 32 max pages
  {
    const host = await atlasFallbackHost({
      max2d: 4096,
      max3d: 4096,
      failSides: { 4096: GL_OUT_OF_MEMORY, 2048: GL_OUT_OF_MEMORY },
    });
    assert.deepEqual(host.texStorageCalls, [[4096, 4096, 1], [2048, 2048, 1], [1024, 1024, 1]]);
    assert.equal(host.H.atlasSize(false), 1024);
    assert.equal(host.H.atlasPagesMost(false), 32);
    assert.equal(host.timers.length, 0);
  }
  // 4. Failing all sides down to 256 returns null, arms atlasWatch, and later recovers descending to 2048
  {
    const host = await atlasFallbackHost({
      max2d: 4096,
      max3d: 4096,
      failSides: { 4096: GL_OUT_OF_MEMORY, 2048: GL_OUT_OF_MEMORY, 1024: GL_OUT_OF_MEMORY, 512: GL_OUT_OF_MEMORY, 256: GL_OUT_OF_MEMORY },
    });
    assert.deepEqual(host.texStorageCalls.map((c) => c[0]), [4096, 2048, 1024, 512, 256]);
    assert.equal(host.timers.length, 1, 'atlasWatch armed once all sides fail');
    // Relax 2048 while keeping 4096 failing -> atlasAgain must probe 4096 -> 2048 and succeed at 2048
    host.texStorageCalls.length = 0;
    host.setFailSides({ 4096: GL_OUT_OF_MEMORY });
    host.setNow(2000);
    host.timers.shift()();
    assert.deepEqual(host.texStorageCalls, [[4096, 4096, 1], [2048, 2048, 1]]);
    assert.equal(host.H.atlasSize(false), 2048);
    assert.equal(host.put('A', 10, 0), true, 'glyph upload succeeds after descending atlasAgain recovery');
    assert.deepEqual(host.uploads[0].slice(0, 3), [10, 0, 0]);
  }
  // 5. renderInit resets pages even when max2d stays 2048 (no 2048x2 -> 4096x2 jump)
  {
    const host = await atlasFallbackHost({ max2d: 2048, max3d: 2048 });
    assert.equal(host.H.atlasPages(false, 2), true);
    assert.equal(host.H.atlasPagesNow(false), 2);
    host.texStorageCalls.length = 0;
    host.H.renderInit(256, 256, 1);
    assert.equal(host.H.atlasPagesNow(false), 1);
    assert.deepEqual(host.texStorageCalls, [[2048, 2048, 1]]);
  }
  // 6. Unreported max2d (0 / null) keeps 4096
  {
    const host = await atlasFallbackHost({ max2d: 0, max3d: 0 });
    assert.deepEqual(host.texStorageCalls, [[4096, 4096, 1]]);
    assert.equal(host.H.atlasSize(false), 4096);
  }
  // 7. H.stop() cancels atlasWatch timer and prevents further allocation even if stale callback fires
  {
    const host = await atlasFallbackHost({
      max2d: 4096,
      max3d: 4096,
      failSides: { 4096: GL_OUT_OF_MEMORY, 2048: GL_OUT_OF_MEMORY, 1024: GL_OUT_OF_MEMORY, 512: GL_OUT_OF_MEMORY, 256: GL_OUT_OF_MEMORY },
    });
    assert.equal(host.timers.length, 1, 'atlasWatch armed after all sides fail');
    const staleTimer = host.timers[0];
    host.H.stop();
    assert.equal(host.timers.length, 0, 'H.stop() must clear pending atlasWatch timer');
    host.texStorageCalls.length = 0;
    for (let t = 1; t <= 3; t++) {
      host.setNow(t * 1000);
      staleTimer();
      host.put('A', 10, 0);
      host.H.atlasPut(10, 0, 4, 4, new Uint8Array(16));
    }
    assert.equal(host.texStorageCalls.length, 0, 'stopped host must never re-allocate atlas');
    assert.equal(host.timers.length, 0, 'stopped host must never re-arm atlasWatch');
  }
});
