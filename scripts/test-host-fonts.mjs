#!/usr/bin/env node
// The Web host's faces (web/host.js H.faceAdd / faceAddAsync / faceSetLigatures / faceClear) against a fake
// FontFace and document.fonts: faces 1 to 31 taken (hostapi's style_face_bits), a face's ligatures turned off and on
// by registering its files again with calt/liga/clig 0 in their place (in the order they were given, none left
// twice), a face let go of taking its files with it, and a face's own glyph keys moving on as its files change.
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import test from 'node:test';
import vm from 'node:vm';

const source = readFileSync(new URL('../web/host.js', import.meta.url), 'utf8');

function makeHost(onMeasure = null, fontLog = null) {
  const fonts = [];
  const docFonts = {
    add(f) { if (!fonts.includes(f)) fonts.push(f); },
    delete(f) { const i = fonts.indexOf(f); if (i >= 0) fonts.splice(i, 1); },
    has(f) { return fonts.includes(f); },
    [Symbol.iterator]() { return [...fonts][Symbol.iterator](); },
  };
  class FontFace {
    constructor(family, src, desc = {}) { this.family = family; this.src = src; this.desc = desc; }
    load() { return Promise.resolve(this); }
  }
  const element = () => ({ style: {}, setAttribute() {}, appendChild() {}, addEventListener() {} });
  const document = {
    title: '', fonts: docFonts, body: element(), head: element(), documentElement: element(),
    createElement: () => ({
      ...element(),
      getContext: () => {
        let font = '';
        return {
          get font() { return font; },
          set font(f) { font = f; if (fontLog) fontLog.push(f); },
          measureText: (s) => (onMeasure ? onMeasure(s) : { width: 8 }),
          fillRect() {}, scale() {}, fillText() {},
        };
      },
    }),
    getElementById: () => element(),
    addEventListener() {},
  };
  const win = {
    ...element(), document, FontFace, URLSearchParams, Intl, Blob,
    navigator: { platform: 'MacIntel' }, location: { search: '' }, devicePixelRatio: 1,
    performance: { now: () => 0 }, queueMicrotask, requestAnimationFrame() { return 1; }, cancelAnimationFrame() {},
  };
  win.window = win;
  vm.runInNewContext(source, win, { filename: 'host.js' });
  const ours = (face) => fonts.filter((f) => f.family === `mbface${face}`);
  return { H: win.__mbhost, fonts, ours };
}

const settle = () => new Promise((r) => setImmediate(r));

test('faces 1 to 31 are taken, 0 and 32 not', async () => {
  const { H, ours } = makeHost();
  assert.equal(H.faceAdd(31, 'https://example.com/a.woff2', 400), true);
  assert.equal(H.faceAddBytes(20, new Uint8Array(4), 0), true);
  assert.equal(H.faceAdd(32, 'https://example.com/b.woff2', 400), false);
  assert.equal(H.faceAdd(0, 'https://example.com/c.woff2', 400), false);
  await settle();
  assert.equal(ours(31).length, 1);
  assert.equal(ours(20).length, 1);
});

test('a face\'s ligatures turned off and on again: its files registered again in their order, none twice', async () => {
  const { H, fonts, ours } = makeHost();
  H.faceAdd(9, 'https://example.com/r.woff2', 400);
  H.faceAdd(9, 'https://example.com/b.woff2', 700);
  await settle();
  const before = ours(9);
  assert.equal(before.length, 2);
  H.faceSetLigatures(9, false);
  await settle();
  const off = ours(9);
  assert.equal(off.length, 2, 'one face for each file, the old ones gone');
  assert.ok(off.every((f) => !before.includes(f)), 'every file registered again');
  assert.ok(off.every((f) => /"calt" 0, "liga" 0, "clig" 0/.test(f.desc.featureSettings || '')), 'ligatures off');
  assert.deepEqual(off.map((f) => f.desc.weight), ['400', '700'], 'in the order they were given');
  H.faceSetLigatures(9, true);
  await settle();
  const on = ours(9);
  assert.equal(on.length, 2);
  assert.ok(on.every((f) => !/calt/.test(f.desc.featureSettings || '')), 'ligatures on again');
  H.faceClear(9);
  assert.equal(ours(9).length, 0, 'a face let go of takes its files');
  assert.equal(fonts.length, 0);
});

test('faceAddAsync answers once the face is drawn with, and a face cleared before its file loads stays clear', async () => {
  const { H, ours } = makeHost();
  assert.equal(await H.faceAddAsync(1, new ArrayBuffer(8), 0), true);
  assert.equal(ours(1).length, 1);
  assert.equal(await H.faceAddAsync(40, new ArrayBuffer(8), 0), false, 'no face 40');
  const p = H.faceAddAsync(12, 'https://example.com/late.woff2', 400);
  H.faceClear(12);
  assert.equal(await p, false, 'a file loaded after its face was let go of is not registered');
  assert.equal(ours(12).length, 0);
});

test('H.fontMetrics caches per font string and invalidates on faceAdd / faceClear', async () => {
  let measures = 0;
  let ascent = 12;
  const { H } = makeHost(() => {
    measures++;
    return { fontBoundingBoxAscent: ascent, fontBoundingBoxDescent: 4, width: 10 };
  });
  const out = new Float64Array(6);
  H.fontMetrics(16, 400, 0, out);
  H.fontMetrics(16, 400, 0, out);
  assert.equal(measures, 1, 'repeated fontMetrics hits cache');
  assert.equal(out[0], 12);
  ascent = 15;
  await H.faceAddAsync(1, new ArrayBuffer(8), 400);
  H.fontMetrics(16, 400, 0, out);
  assert.equal(measures, 2, 'faceAddAsync invalidates fontMetricsCache');
  assert.equal(out[0], 15);
  ascent = 11;
  H.faceClear(1);
  H.fontMetrics(16, 400, 0, out);
  assert.equal(measures, 3, 'faceClear invalidates fontMetricsCache');
  assert.equal(out[0], 11);
});

test('H.fontCapHeight: an H\'s ink ascent, kept with the font\'s metrics, let go with them; -1 where the canvas says none', async () => {
  const asked = [];
  let cap = 11.5;
  const { H } = makeHost((s) => {
    asked.push(s);
    return { fontBoundingBoxAscent: 15, fontBoundingBoxDescent: 4, actualBoundingBoxAscent: cap, width: 10 };
  });
  assert.equal(H.fontCapHeight(16, 400, 0), 11.5);
  assert.equal(H.fontCapHeight(16, 400, 0), 11.5, 'asked again: kept');
  assert.deepEqual(asked, ['Hg国', 'H'], 'its metrics measured once, its H once');
  cap = 12;
  await H.faceAddAsync(1, new ArrayBuffer(8), 400);
  assert.equal(H.fontCapHeight(16, 400, 0), 12, 'a face changed: measured again');
  const { H: H2 } = makeHost(() => ({ fontBoundingBoxAscent: 15, fontBoundingBoxDescent: 4, width: 10 }));
  assert.equal(H2.fontCapHeight(16, 400, 0), -1, 'no actualBoundingBoxAscent: not said');
});

test('the code face (style bit 2) asks for any monospace before the proportional CJK sans, measured and drawn', () => {
  const MONO = /const MONO = '([^']*)';/.exec(source)[1].split(',').map((f) => f.trim());
  const mono = MONO.indexOf('monospace');
  assert.ok(mono >= 0, 'MONO ends its code fonts with the generic monospace');
  for (const cjk of ['"PingFang SC"', '"Noto Sans CJK SC"']) {
    // (a CJK sans has Latin of its own, proportional: before monospace it would set ASCII where no code font is)
    assert.ok(MONO.indexOf(cjk) < 0 || MONO.indexOf(cjk) > mono, `${cjk} comes after monospace`);
  }
  const fontLog = [];
  const { H } = makeHost(() => ({ fontBoundingBoxAscent: 12, fontBoundingBoxDescent: 4, width: 10 }), fontLog);
  H.fontMetrics(12, 400, 2, new Float64Array(6));
  H.refBegin(100, 40, 1, 0xffffff);
  H.refText('iW 国', 12, 400, 2, 0, 20, 0, new Float64Array(5));
  const mono2 = fontLog.filter((f) => /monospace/.test(f));
  assert.equal(mono2.length, 2, `measured and drawn in the code face (${fontLog.join(' | ')})`);
  for (const f of mono2) {
    assert.ok(f.endsWith(MONO.join(', ')), `the font string ends with MONO as written: ${f}`);
    assert.ok(f.indexOf('monospace') < f.indexOf('"PingFang SC"'), `monospace before PingFang SC: ${f}`);
  }
});
