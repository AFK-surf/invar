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

function makeHost(onMeasure = null, fontLog = null, load = null) {
  const events = [];
  const fonts = [];
  const docFonts = {
    add(f) { if (!fonts.includes(f)) fonts.push(f); },
    delete(f) { const i = fonts.indexOf(f); if (i >= 0) fonts.splice(i, 1); },
    has(f) { return fonts.includes(f); },
    [Symbol.iterator]() { return [...fonts][Symbol.iterator](); },
  };
  class FontFace {
    constructor(family, src, desc = {}) {
      if (src instanceof ArrayBuffer && src.byteLength === 0) throw new TypeError('detached buffer');
      this.family = family; this.src = src; this.desc = desc;
    }
    load() { return load ? load(this) : Promise.resolve(this); }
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
    dispatchEvent(ev) { events.push(ev); return true; },
  };
  win.window = win;
  vm.runInNewContext(source, win, { filename: 'host.js' });
  const ours = (face) => fonts.filter((f) => f.family === `mbface${face}`);
  return { H: win.__mbhost, fonts, ours, events };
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

test('font metrics and cap height share one H without forcing a fallback run', () => {
  const asked = [];
  const { H } = makeHost((s) => {
    asked.push(s);
    return { fontBoundingBoxAscent: 15, fontBoundingBoxDescent: 4, actualBoundingBoxAscent: 0 };
  });
  const out = new Float64Array(6);
  H.fontMetrics(16, 400, 0, out);
  assert.deepEqual([...out], [15, 4, 23, 15, 4, 0]);
  assert.equal(H.fontCapHeight(16, 400, 0), -1);
  assert.deepEqual(asked, ['H']);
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
  assert.deepEqual(asked, ['H'], 'one Latin probe supplies both the font box and cap height');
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

test('invar:face: told once a face\'s file settles (ok / not ok, faceAdd, faceAddBytes, faceAddAsync), never for one let go of', async () => {
  // each load held until the test settles it: by its src, a URL's ending in fail.woff2 rejected
  const held = [];
  const load = (ff) => new Promise((resolve, reject) => {
    held.push(() => (/fail\.woff2/.test(String(ff.src)) ? reject(new Error('bad font')) : resolve(ff)));
  });
  const { H, events, ours } = makeHost(null, null, load);
  const face = () => events.filter((e) => e.type === 'invar:face').map((e) => e.detail);
  const release = async () => { for (const f of held.splice(0)) f(); await settle(); };

  H.faceAdd(3, 'https://example.com/ok.woff2', 400);
  H.faceAddBytes(4, new Uint8Array(4), 700);
  const asyncOk = H.faceAddAsync(5, 'https://example.com/ok.woff2', 0);
  assert.equal(face().length, 0, 'nothing told before the files settle');
  await release();
  assert.equal(await asyncOk, true);
  assert.deepEqual(face().map((d) => ({ ...d })), [
    { face: 3, weight: 400, ok: true },
    { face: 4, weight: 700, ok: true },
    { face: 5, weight: 0, ok: true },
  ]);
  assert.equal(ours(3).length + ours(4).length + ours(5).length, 3, 'all three put in place');

  events.length = 0;
  H.faceAdd(6, 'https://example.com/fail.woff2', 400);
  const asyncBad = H.faceAddAsync(7, 'https://example.com/fail.woff2', 400);
  await release();
  assert.equal(await asyncBad, false);
  const bad = face();
  assert.deepEqual(bad.map((d) => [d.face, d.weight, d.ok]), [[6, 400, false], [7, 400, false]]);
  assert.ok(bad.every((d) => d.error instanceof Error && d.error.message === 'bad font'), 'the load\'s error given');
  assert.equal(ours(6).length + ours(7).length, 0, 'nothing put in place');

  // let go of mid-load (faceClear): neither a load nor a failure told, nothing put in place
  events.length = 0;
  H.faceAdd(8, 'https://example.com/ok.woff2', 400);
  H.faceAddBytes(9, new Uint8Array(4), 400);
  H.faceAdd(10, 'https://example.com/fail.woff2', 400);
  const asyncGone = H.faceAddAsync(11, 'https://example.com/ok.woff2', 400);
  for (const f of [8, 9, 10, 11]) H.faceClear(f);
  await release();
  assert.equal(await asyncGone, false);
  assert.deepEqual(face(), [], 'no stale invar:face for a face let go of');
  assert.equal(ours(8).length + ours(9).length + ours(11).length, 0);

  // a face added again after it was let go of: only the new file told
  H.faceAdd(12, 'https://example.com/ok.woff2', 400);
  H.faceClear(12);
  H.faceAdd(12, 'https://example.com/ok.woff2', 700);
  await release();
  assert.deepEqual(face().map((d) => [d.face, d.weight, d.ok]), [[12, 700, true]]);
  assert.equal(ours(12).length, 1);

  // faceAddAsync + synchronous faceSetLigatures concurrency (initial-first, replacement-first, 404-fail, faceClear, already-settled)
  // 1) initial-first: stale initial resolves before replacement; invar:face fires once when replacement installs
  events.length = 0;
  const asyncInitFirst = H.faceAddAsync(13, 'https://example.com/ok.woff2', 400);
  const init13 = held.shift();
  H.faceSetLigatures(13, false);
  const repl13 = held.shift();
  init13();
  await settle();
  assert.deepEqual(face(), [], 'initial-first: stale initial must not emit invar:face');
  assert.equal(ours(13).length, 0, 'initial-first: stale initial must not install');
  repl13();
  await settle();
  assert.equal(await asyncInitFirst, true, 'initial-first: faceAddAsync resolves true');
  assert.deepEqual(face().map((d) => ({ ...d })), [{ face: 13, weight: 400, ok: true }], 'initial-first: invar:face emitted once');
  assert.equal(ours(13).length, 1, 'initial-first: replacement FontFace installed');

  // 2) replacement-first: replacement resolves before initial; invar:face fires once, stale initial ignored
  events.length = 0;
  const asyncReplFirst = H.faceAddAsync(14, 'https://example.com/ok.woff2', 500);
  const init14 = held.shift();
  H.faceSetLigatures(14, false);
  const repl14 = held.shift();
  repl14();
  await settle();
  init14();
  await settle();
  assert.equal(await asyncReplFirst, true, 'replacement-first: faceAddAsync resolves true');
  assert.deepEqual(face().map((d) => ({ ...d })), [{ face: 14, weight: 500, ok: true }], 'replacement-first: invar:face emitted once');
  assert.equal(ours(14).length, 1, 'replacement-first: replacement FontFace installed');

  // 3) 404-fail: both initial and replacement reject; invar:face fires once with ok:false + error
  events.length = 0;
  const asyncFail = H.faceAddAsync(15, 'https://example.com/fail.woff2', 600);
  const init15 = held.shift();
  H.faceSetLigatures(15, false);
  const repl15 = held.shift();
  init15();
  await settle();
  assert.deepEqual(face(), [], '404-fail: stale initial reject must not emit prematurely');
  repl15();
  await settle();
  assert.equal(await asyncFail, false, '404-fail: faceAddAsync resolves false');
  assert.equal(face().length, 1, '404-fail: invar:face emitted once');
  assert.deepEqual([face()[0].face, face()[0].weight, face()[0].ok], [15, 600, false]);
  assert.ok(face()[0].error instanceof Error && face()[0].error.message === 'bad font');
  assert.equal(ours(15).length, 0);

  // 4) faceClear mid-load settles faceAddAsync(false) synchronously without waiting for hung loads and emits nothing
  events.length = 0;
  const asyncCleared = H.faceAddAsync(16, 'https://example.com/ok.woff2', 400);
  H.faceSetLigatures(16, false);
  H.faceClear(16);
  assert.equal(await asyncCleared, false, 'faceClear settles pending faceAddAsync immediately');
  assert.deepEqual(face(), [], 'faceClear emits no invar:face');
  await release();
  assert.deepEqual(face(), [], 'orphaned loads settling after faceClear emit no invar:face');

  // 5) already-settled face toggling ligatures later does NOT re-emit invar:face
  events.length = 0;
  const asyncSettled = H.faceAddAsync(17, 'https://example.com/ok.woff2', 400);
  await release();
  assert.equal(await asyncSettled, true);
  assert.deepEqual(face().map((d) => [d.face, d.weight, d.ok]), [[17, 400, true]]);
  events.length = 0;
  H.faceSetLigatures(17, false);
  await release();
  assert.deepEqual(face(), [], 'toggling ligatures on already-settled face does not re-emit invar:face');
  assert.equal(ours(17).length, 1);

  // 6) synchronous new FontFace throw (e.g. detached ArrayBuffer) emits invar:face ok:false and returns false
  events.length = 0;
  const syncThrowRes = H.faceAddAsync(18, new ArrayBuffer(0), 400);
  assert.equal(await syncThrowRes, false, 'sync FontFace throw resolves false');
  assert.equal(face().length, 1, 'sync FontFace throw emits invar:face once');
  assert.deepEqual([face()[0].face, face()[0].weight, face()[0].ok], [18, 400, false]);
  assert.ok(face()[0].error instanceof TypeError && face()[0].error.message === 'detached buffer');

  // 7) pending weight 400 replacement under faceSetLigatures installs & settles immediately without waiting on hung weight 700
  events.length = 0;
  H.faceAdd(19, 'https://example.com/ok700.woff2', 700);
  const _init700 = held.shift();
  const p400 = H.faceAddAsync(19, 'https://example.com/ok400.woff2', 400);
  const _init400 = held.shift();
  H.faceSetLigatures(19, false);
  const _repl700 = held.shift();
  const repl400 = held.shift();
  repl400();
  await settle();
  assert.equal(await p400, true, 'weight 400 settles true without waiting on hung weight 700');
  assert.deepEqual(face().map((d) => ({ ...d })), [{ face: 19, weight: 400, ok: true }], 'invar:face fires once for weight 400 immediately');
  assert.equal(ours(19).length, 1, 'weight 400 replacement FontFace installed immediately');
});
