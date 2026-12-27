#!/usr/bin/env node
// The Web host's faces (web/host.js H.faceAdd / faceAddAsync / faceSetLigatures / faceSetFallback / faceClear) against a fake
// FontFace and document.fonts: faces 1 to 31 taken (hostapi's style_face_bits), a face's ligatures turned off and on
// by registering its files again with calt/liga/clig 0 in their place (in the order they were given, none left
// twice), a face let go of taking its files with it, and a face's own glyph keys moving on as its files change.
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import test from 'node:test';
import vm from 'node:vm';

const source = readFileSync(new URL('../web/host.js', import.meta.url), 'utf8');

function makeHost(onMeasure = null, fontLog = null, load = null, onEvent = null) {
  const events = [];
  const fills = [];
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
          measureText: (s) => (onMeasure ? onMeasure(s, font) : { width: 8 }),
          fillRect() {}, scale() {}, clearRect() {},
          fillText(s, x, y) { fills.push({ s, x, y, font }); },
          getImageData: (x, y, w, h) => ({ data: new Uint8ClampedArray(w * h * 4), width: w, height: h }),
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
    dispatchEvent(ev) { events.push(ev); if (onEvent) onEvent(ev); return true; },
  };
  win.window = win;
  vm.runInNewContext(source, win, { filename: 'host.js' });
  const ours = (face) => fonts.filter((f) => f.family === `mbface${face}`);
  return { H: win.__mbhost, fonts, ours, events, fills };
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

// digits one width (style & 32, style_tabular) in a face of the app's own: the face's files loaded again with tnum as
// mbface<f>t (with tnum and pwid as mbface<f>tn where proportional marks are asked too, style & 96), ahead of the
// narrow copy and the face itself, and measured as that copy sets them; the page's own font, or a face before (or
// without) its copy, kept one width by hand (the widest digit, tabW)
const tabularMeasure = (s, font) => {
  // a fake face: proportional digits ('1' narrow) and ','; its tnum copies' figures all 8.4, their ',' 3.5
  const tnum = /"mbface\d+tn?", /.test(font);
  let width = 0;
  for (const c of s) {
    if (/[0-9]/.test(c)) width += tnum ? 8.4 : c === '1' ? 5.5 : 9;
    else if (c === ',') width += tnum ? 3.5 : 4;
    else if (c !== '\u200C') width += 7;
  }
  return { width, actualBoundingBoxLeft: 0, actualBoundingBoxRight: width, actualBoundingBoxAscent: 9,
    actualBoundingBoxDescent: 1 };
};
const advs = (H, text, style, weight = 600) => {
  const out = new Float64Array(64);
  const n = H.shape(text, 13, weight, style, out);
  return Array.from({ length: n }, (_, k) => out[k * 4 + 2]);
};
const family = (fonts, fam) => fonts.filter((f) => f.family === fam);

test('tabular figures: an app\'s face comes with its tnum copy, so its first figures shape and draw no word over', async () => {
  const fontLog = [];
  const { H, fonts } = makeHost(tabularMeasure, fontLog);
  const none = H.atlasGeneration();
  await H.faceAddAsync(1, new ArrayBuffer(8), 600);
  const gen = H.atlasGeneration();
  assert.equal(gen, none + 1, 'the text changed once for the face and its copy');
  assert.deepEqual(advs(H, '12', 32), [8.4, 8.4], 'the copy\'s own advances from the first figure drawn');
  await settle();
  assert.equal(H.atlasGeneration(), gen, 'nothing shaped again for a tabular style asked for');
  const t = family(fonts, 'mbface1t');
  assert.equal(t.length, 1, 'one tnum copy for the one file');
  assert.equal(t[0].desc.unicodeRange, undefined, 'the whole file: its punctuation\'s tabular forms too');
  assert.equal(t[0].desc.weight, '600');
  assert.equal(t[0].desc.featureSettings, '"cv11" 1, "ss01" 1, "tnum" 1', 'the face\'s own features kept, tnum added');
  assert.equal(family(fonts, 'mbface1tn').length, 0, 'the narrow tabular copy only as style & 96 asks');
  assert.deepEqual(advs(H, '1,2', 32), [8.4, 3.5, 8.4], "its tabular ',' too");
  assert.ok(fontLog.some((f) => f.startsWith('600 13px "mbface1t", "mbface1", ')), fontLog.join(' | '));
  assert.deepEqual(advs(H, '12', 0), [5.5, 9], 'not tabular: proportional as before');
});

test('tabular figures of a face tried out (7 and over): its tnum copy loaded only as asked, by hand till then', async () => {
  const { H, fonts } = makeHost(tabularMeasure);
  const style = (9 << 8) | 32;
  await H.faceAddAsync(9, new ArrayBuffer(8), 600);
  await settle();
  assert.equal(family(fonts, 'mbface9t').length, 0, 'not loaded before a tabular style asks for it');
  assert.deepEqual(advs(H, '12', style), [9, 9], 'before it loads: one width by hand, the widest');
  await settle();
  assert.equal(family(fonts, 'mbface9t').length, 1);
  assert.deepEqual(advs(H, '12', style), [8.4, 8.4], 'loaded: the copy\'s own advances');
});

test('tabular with proportional (style & 96): one copy with tnum and pwid, ahead of the narrow one, neither lost', async () => {
  const fontLog = [];
  const { H, fonts } = makeHost(tabularMeasure, fontLog);
  await H.faceAddAsync(1, new ArrayBuffer(8), 600);
  advs(H, '1,2', 96);
  await settle();
  fontLog.length = 0;
  assert.deepEqual(advs(H, '12', 96), [8.4, 8.4]);
  assert.ok(fontLog.some((f) => f.startsWith('600 13px "mbface1tn", "mbface1n", "mbface1", ')), fontLog.join(' | '));
  const [n] = family(fonts, 'mbface1n');
  const [tn] = family(fonts, 'mbface1tn');
  assert.equal(n.desc.featureSettings, '"cv11" 1, "ss01" 1, "pwid" 1', 'the narrow copy as it was');
  assert.equal(tn.desc.featureSettings, '"cv11" 1, "ss01" 1, "tnum" 1, "pwid" 1', 'tabular and narrow both');
  assert.deepEqual(advs(H, '12', 32), [8.4, 8.4], 'style & 32 alone: its own copy, there since the face');
});

test('tabular copies follow their face: ligatures, a weight added later, faceClear; a copy that fails keeps tabW', async () => {
  const { H, fonts } = makeHost(tabularMeasure);
  await H.faceAddAsync(1, new ArrayBuffer(8), 400);
  advs(H, '1', 32, 400);
  advs(H, '1', 96, 400);
  await settle();
  const before = [...family(fonts, 'mbface1t'), ...family(fonts, 'mbface1tn')];
  assert.equal(before.length, 2);
  H.faceSetLigatures(1, false);
  await settle();
  const off = [...family(fonts, 'mbface1t'), ...family(fonts, 'mbface1tn')];
  assert.equal(off.length, 2, 'registered again, the old ones gone');
  assert.ok(off.every((f) => !before.includes(f)));
  assert.equal(off[0].desc.featureSettings, '"cv11" 1, "ss01" 1, "calt" 0, "liga" 0, "clig" 0, "tnum" 1');
  assert.equal(off[1].desc.featureSettings, '"cv11" 1, "ss01" 1, "calt" 0, "liga" 0, "clig" 0, "tnum" 1, "pwid" 1');
  assert.deepEqual(advs(H, '12', 32, 400), [8.4, 8.4]);
  await H.faceAddAsync(1, new ArrayBuffer(8), 700);
  await settle();
  assert.deepEqual(family(fonts, 'mbface1t').map((f) => f.desc.weight), ['400', '700'], 'a weight added later: its copy too');
  assert.deepEqual(family(fonts, 'mbface1tn').map((f) => f.desc.weight), ['400', '700']);
  // the face's files in their order, each one's copies after it, pinned again (CSS last-wins)
  const order = fonts.map((f) => `${f.family}:${f.desc.weight}`);
  assert.ok(order.indexOf('mbface1t:400') < order.indexOf('mbface1:700'), order.join(' '));
  H.faceClear(1);
  assert.equal(family(fonts, 'mbface1t').length + family(fonts, 'mbface1tn').length, 0, 'let go of with their face');
  assert.equal(fonts.length, 0);
  assert.deepEqual(advs(H, '12', 32, 400), [9, 9], 'the page\'s own font: one width by hand');

  // a tabular copy that will not load: the face drawn as before, its digits one width by hand, not asked again
  let tries = 0;
  const load = (ff) => (/t/.test(ff.family.slice(7)) ? (tries++, Promise.reject(new Error('no'))) : Promise.resolve(ff));
  const { H: H2, fonts: fonts2 } = makeHost(tabularMeasure, null, load);
  await H2.faceAddAsync(2, new ArrayBuffer(8), 400);
  const style2 = (2 << 8) | 32;
  advs(H2, '1', style2, 400);
  await settle();
  assert.equal(family(fonts2, 'mbface2t').length, 0);
  assert.deepEqual(advs(H2, '12', style2, 400), [9, 9], 'failed: tabW kept');
  advs(H2, '3', style2, 400);
  await settle();
  assert.equal(tries, 1, 'a copy that failed is not loaded again');
});

// each load held till the test lets it go, by its family and weight ('mbface1t:400')
const heldLoads = () => {
  const held = new Map();
  const load = (ff) => new Promise((resolve, reject) => {
    const k = `${ff.family}:${ff.desc.weight}`;
    if (!held.has(k)) held.set(k, []);
    held.get(k).push({ go: () => resolve(ff), fail: () => reject(new Error('no')) });
  });
  const go = async (k) => { for (const h of held.get(k) || []) h.go(); held.delete(k); await settle(); };
  return { load, go, held };
};

test('a face is drawn with once its tabular copy settled too; a copy that fails keeps neither back', async () => {
  const { load, go, held } = heldLoads();
  const { H, fonts } = makeHost(tabularMeasure, null, load);
  let told = 0;
  const a = H.faceAddAsync(1, new ArrayBuffer(8), 400).then((ok) => { told++; return ok; });
  await go('mbface1:400');
  assert.equal(told, 0, 'its copy still loading: not told, nothing drawn in it yet');
  assert.equal(fonts.length, 0, 'neither in the page alone');
  const gen = H.atlasGeneration();
  await go('mbface1t:400');
  assert.equal(await a, true);
  assert.equal(H.atlasGeneration(), gen + 1, 'the text changed once');
  assert.deepEqual(advs(H, '12', 32, 400), [8.4, 8.4]);
  // (a copy that will not load: the face there all the same)
  const b = H.faceAddAsync(2, new ArrayBuffer(8), 400);
  await go('mbface2:400');
  for (const h of held.get('mbface2t:400')) h.fail();
  assert.equal(await b, true);
  assert.deepEqual(advs(H, '12', (2 << 8) | 32, 400), [9, 9], 'its figures by hand');
  // (a face that will not load leaves its copy to be asked for by the next file of it)
  const c = H.faceAddAsync(3, new ArrayBuffer(8), 400);
  await go('mbface3t:400');
  for (const h of held.get('mbface3:400')) h.fail();
  assert.equal(await c, false);
  held.delete('mbface3:400');
  assert.equal(family(fonts, 'mbface3t').length, 0);
  const d = H.faceAddAsync(3, new ArrayBuffer(8), 400);
  await go('mbface3:400');
  await go('mbface3t:400');
  assert.equal(await d, true);
  assert.deepEqual(advs(H, '12', (3 << 8) | 32, 400), [8.4, 8.4]);
});

test('ligatures turned off while a face loads: it and its tabular copy put in place together, once', async () => {
  const { load, go } = heldLoads();
  const { H, fonts } = makeHost(tabularMeasure, null, load);
  const a = H.faceAddAsync(1, new ArrayBuffer(8), 400);
  H.faceSetLigatures(1, false);
  const gen = H.atlasGeneration();
  await go('mbface1:400');
  await go('mbface1t:400');
  assert.equal(await a, true);
  assert.equal(H.atlasGeneration(), gen + 1, 'the text changed once');
  assert.equal(fonts.length, 2, fonts.map((f) => f.family).join(' '));
  assert.ok(fonts.every((f) => /"calt" 0/.test(f.desc.featureSettings)), 'both without ligatures');
  assert.deepEqual(advs(H, '12', 32, 400), [8.4, 8.4]);
});

test('a face given its CJK companions before its file: its tabular copy has them too as it is first drawn with', async () => {
  const { H, fonts } = makeHost(tabularMeasure);
  H.setCjkFace(1, 100);
  await H.faceAddAsync(1, new ArrayBuffer(8), 600);
  await settle();
  const gen = H.atlasGeneration();
  assert.deepEqual(advs(H, '12', 32), [8.4, 8.4]);
  await settle();
  assert.equal(H.atlasGeneration(), gen, 'nothing shaped again for the first figures');
  assert.equal(family(fonts, 'mbface1t').filter((f) => f.desc.unicodeRange).length, 9);
});

// the CJK companions put in face 1's tabular copy (and how many of them are held, all nine weights of them)
const cjkOfTab = (fonts) => family(fonts, 'mbface1t').filter((f) => f.desc.unicodeRange).length;
// `load` holding what `holds` says of a FontFace, the rest settled at once; `go(k)` / `fail(k)` settle those held under
// the key `holds` gave
const pickedLoads = (holds) => {
  const held = [];
  const load = (ff) => {
    const k = holds(ff);
    return k ? new Promise((resolve, reject) => held.push({ k, resolve: () => resolve(ff), reject })) : Promise.resolve(ff);
  };
  const out = async (k, how) => {
    const now = held.filter((h) => h.k === k);
    assert.ok(now.length > 0, `none held: ${k}`);
    for (const h of now) { held.splice(held.indexOf(h), 1); if (how) h.resolve(); else h.reject(new Error('no')); }
    await settle();
  };
  return { load, go: (k) => out(k, true), fail: (k) => out(k, false) };
};
const isCjkTab = (ff) => ff.family === 'mbface1t' && !!ff.desc.unicodeRange;

test('a face that failed and is given again: its CJK companions in the tabular copy once, not twice', async () => {
  const { load, go, fail } = pickedLoads((ff) => (ff.family === 'mbface1' && !ff.desc.unicodeRange ? 'own' : null));
  const { H, fonts } = makeHost(tabularMeasure, null, load);
  H.setCjkFace(1, 100);
  const a = H.faceAddAsync(1, new ArrayBuffer(8), 400);
  await settle();
  await fail('own');
  assert.equal(await a, false);
  assert.equal(cjkOfTab(fonts), 9);
  const b = H.faceAddAsync(1, new ArrayBuffer(8), 400);
  await go('own');
  assert.equal(await b, true);
  assert.equal(cjkOfTab(fonts), 9, 'the nine there already, no other');
  assert.deepEqual(advs(H, '12', 32, 400), [8.4, 8.4]);
  H.faceClear(1);
  assert.equal(fonts.length, 0, 'all let go of with the face');
});

test('two weights at once: neither is drawn with before the CJK companions they share, though the first asked fails', async () => {
  const { load, go, fail } = pickedLoads((ff) => (isCjkTab(ff) ? 'cjk'
    : ff.family === 'mbface1' && !ff.desc.unicodeRange ? `own${ff.desc.weight}` : null));
  const { H, fonts } = makeHost(tabularMeasure, null, load);
  H.setCjkFace(1, 100);
  await settle();
  let told = 0;
  const a = H.faceAddAsync(1, new ArrayBuffer(8), 400);
  const b = H.faceAddAsync(1, new ArrayBuffer(8), 700).then((ok) => { told++; return ok; });
  await go('own700');
  assert.equal(told, 0, 'the 700 waits for the companions the 400 asked for');
  await fail('own400');
  assert.equal(await a, false);
  assert.equal(told, 0);
  const gen = H.atlasGeneration();
  await go('cjk');
  assert.equal(await b, true);
  assert.equal(H.atlasGeneration(), gen + 1, 'the text changed once');
  assert.equal(cjkOfTab(fonts), 9);
  const all = family(fonts, 'mbface1t');
  assert.equal(all.findIndex((f) => !f.desc.unicodeRange), 0, 'its own file before the companions (last wins)');
  assert.deepEqual(advs(H, '12', 32, 700), [8.4, 8.4]);
});

test('a weight added after the CJK companions were set again: those of the tabular copy still once', async () => {
  const { H, fonts } = makeHost(tabularMeasure);
  await H.faceAddAsync(1, new ArrayBuffer(8), 400);
  H.setCjkFace(1, 100);
  await settle();
  H.setCjkFace(1, 0, ['Noto Sans CJK SC']);
  await settle();
  await H.faceAddAsync(1, new ArrayBuffer(8), 700);
  await settle();
  assert.equal(cjkOfTab(fonts), 9);
  assert.ok(fonts.every((f) => !/PingFang/.test(String(f.src))), 'the old companions gone');
});

test('a file that fails late, after ligatures were turned off: the face and its copy loaded since are kept', async () => {
  const { load, go, fail } = pickedLoads((ff) => (ff.family === 'mbface1'
    ? (/calt/.test(ff.desc.featureSettings) ? 'new' : 'old') : null));
  const { H, fonts } = makeHost(tabularMeasure, null, load);
  const a = H.faceAddAsync(1, new ArrayBuffer(8), 400);
  H.faceSetLigatures(1, false);
  await go('new');
  assert.equal(await a, true);
  const gen = H.atlasGeneration();
  await fail('old');
  assert.deepEqual(advs(H, '12', 32, 400), [8.4, 8.4]);
  await settle();
  assert.equal(H.atlasGeneration(), gen, 'nothing shaped again');
  assert.equal(fonts.length, 2, fonts.map((f) => f.family).join(' '));
});

test('an app\'s face let go of while it and its tabular copy load: none put in place; given again, both', async () => {
  const { load, go } = heldLoads();
  const { H, fonts } = makeHost(tabularMeasure, null, load);
  const a = H.faceAddAsync(1, new ArrayBuffer(8), 400);
  await go('mbface1:400');
  H.faceClear(1);
  assert.equal(await a, false);
  await go('mbface1t:400');
  assert.equal(fonts.length, 0);
  const b = H.faceAddAsync(1, new ArrayBuffer(8), 400);
  await go('mbface1t:400');
  await go('mbface1:400');
  assert.equal(await b, true);
  assert.deepEqual(advs(H, '12', 32, 400), [8.4, 8.4]);
});

test('a tabular copy of a weight that loads after another weight\'s made it drawn with: the words shaped again', async () => {
  const { load, go } = heldLoads();
  const { H, fonts } = makeHost(tabularMeasure, null, load);
  const style = (9 << 8) | 32;
  const a = H.faceAddAsync(9, new ArrayBuffer(8), 400);
  await go('mbface9:400');
  assert.equal(await a, true);
  advs(H, '1', style, 400); // the 400's copy asked for, held
  const b = H.faceAddAsync(9, new ArrayBuffer(8), 700);
  await go('mbface9:700');
  await go('mbface9t:700'); // the 700's copy first, with its face: drawn with
  assert.equal(await b, true);
  assert.deepEqual(advs(H, '12', style, 700), [8.4, 8.4]);
  const genBefore = H.atlasGeneration();
  await go('mbface9t:400');
  assert.ok(H.atlasGeneration() > genBefore, 'the 400\'s copy put in place: the words shaped again');
  const order = fonts.map((f) => `${f.family}:${f.desc.weight}`);
  assert.ok(order.indexOf('mbface9t:400') < order.indexOf('mbface9t:700'), `in the files' order: ${order.join(' ')}`);
});

test('a face\'s CJK companions in its tabular copies\' families too, after its own files; let go of with it', async () => {
  const { H, fonts } = makeHost(tabularMeasure);
  await H.faceAddAsync(1, new ArrayBuffer(8), 600);
  H.setCjkFace(1, 100);
  await settle();
  advs(H, '1', 32);
  advs(H, '1', 96);
  await settle();
  const check = (fam, feats) => {
    const all = family(fonts, fam);
    const cjk = all.filter((f) => f.desc.unicodeRange);
    assert.equal(cjk.length, 9, `${fam}: the nine weights' companions`);
    assert.ok(cjk.every((f) => /U\+4E00-9FFF/.test(f.desc.unicodeRange) && f.desc.featureSettings === feats), fam);
    const own = fonts.indexOf(all.find((f) => !f.desc.unicodeRange));
    assert.ok(cjk.every((f) => fonts.indexOf(f) > own), `${fam}: after the face's own file (last wins)`);
  };
  check('mbface1t', '"tnum" 1');
  check('mbface1tn', '"tnum" 1, "pwid" 1');
  // set again once the copies are drawn with: the new companions in their families, the old gone
  H.setCjkFace(1, 0, ['Noto Sans CJK SC']);
  await settle();
  check('mbface1t', '"tnum" 1');
  check('mbface1tn', '"tnum" 1, "pwid" 1');
  assert.ok(fonts.every((f) => !/PingFang/.test(String(f.src))), 'the old companions gone');
  H.faceClear(1);
  assert.equal(fonts.length, 0, 'all let go of with the face');
});

test('a face let go of while its tabular copy loads: none put in place, none drawn with', async () => {
  const { load, go } = heldLoads();
  const style = (9 << 8) | 32;
  // let go of as its 700 is told (an invar:face listener)
  let clearOn700 = false;
  const onEvent = (ev) => { if (clearOn700 && ev.type === 'invar:face' && ev.detail.weight === 700) H.faceClear(9); };
  const { H, fonts } = makeHost(tabularMeasure, null, load, onEvent);
  const a = H.faceAddAsync(9, new ArrayBuffer(8), 400);
  await go('mbface9:400');
  await a;
  advs(H, '1', style, 400);
  H.faceClear(9);
  await go('mbface9t:400');
  assert.equal(fonts.length, 0);
  const a2 = H.faceAddAsync(9, new ArrayBuffer(8), 400);
  await go('mbface9:400');
  await a2;
  assert.deepEqual(advs(H, '12', style, 400), [9, 9], 'added again: by hand till its new copy loads');
  await go('mbface9t:400');
  assert.deepEqual(advs(H, '12', style, 400), [8.4, 8.4]);
  clearOn700 = true;
  H.faceAdd(9, 'https://example.com/b.woff2', 700);
  await go('mbface9:700');
  await go('mbface9t:700');
  assert.equal(fonts.length, 0, 'let go of as it was told: its copy not loaded after');
  assert.deepEqual(advs(H, '12', style, 700), [9, 9], 'the page\'s own font, by hand');
});

test('a digit\'s picture centred in the widest digit\'s room by hand (tabShift) only till the tabular copy is drawn', async () => {
  const { H, fills } = makeHost(tabularMeasure);
  await H.faceAddAsync(9, new ArrayBuffer(8), 600);
  const out = new Float64Array(8);
  H.glyph(H.textKey('1', 13, 600, (9 << 8) | 32), out);
  // ('1' 5.5 in the widest's 9: moved 1.75 right, the picture's left edge on the whole pixel before its ink)
  assert.equal(fills.at(-1).x, 2.75, 'by hand: tabShift 1.75 past the 2 px of room');
  await settle();
  H.glyph(H.textKey('1', 13, 600, (9 << 8) | 32), out);
  assert.equal(fills.at(-1).x, 2, 'the copy drawn with: no tabShift');
  assert.ok(fills.at(-1).font.includes('"mbface9t", "mbface9", '), fills.at(-1).font);
});

test('faceSetFallback: the face fallen back to listed right after the face, only while loaded; lines its own', async () => {
  const fontLog = [];
  let measures = 0;
  const { H } = makeHost(() => {
    measures++;
    return { fontBoundingBoxAscent: 12, fontBoundingBoxDescent: 4, width: 10 };
  }, fontLog);
  await H.faceAddAsync(3, new ArrayBuffer(8), 400);
  await H.faceAddAsync(9, new ArrayBuffer(8), 400);
  const out = new Float64Array(6);
  const last = () => fontLog[fontLog.length - 1];
  H.fontMetrics(13, 400, 2, out);
  assert.match(last(), /"mbface3", ui-monospace/, `no fallback: ${last()}`);
  H.faceSetFallback(3, 9);
  H.fontMetrics(13, 400, 2, out);
  assert.match(last(), /"mbface3", "mbface9", ui-monospace/, `the face fallen back to right after the face: ${last()}`);
  // (the canvas's box is its first family's: the face's own line)
  assert.deepEqual([...out.slice(0, 3)], [12, 4, Math.round(13 * 1.42)]);
  // set again: nothing measured again
  const n = measures;
  H.faceSetFallback(3, 9);
  H.fontMetrics(13, 400, 2, out);
  assert.equal(measures, n, 'the same fallback set again forgot nothing');
  // to itself, out of range: none
  H.faceSetFallback(3, 3);
  H.fontMetrics(13, 400, 2, out);
  assert.doesNotMatch(last(), /mbface9/, `falling back to itself: none (${last()})`);
  H.faceSetFallback(3, 40);
  H.fontMetrics(13, 400, 2, out);
  assert.doesNotMatch(last(), /mbface40|mbface9/, `out of range: none (${last()})`);
  // a face not loaded: not listed (till it loads)
  H.faceSetFallback(3, 10);
  H.fontMetrics(13, 400, 2, out);
  assert.doesNotMatch(last(), /mbface10/, `a face not loaded is not listed (${last()})`);
  await H.faceAddAsync(10, new ArrayBuffer(8), 400);
  H.fontMetrics(13, 400, 2, out);
  assert.match(last(), /"mbface3", "mbface10", /, `listed once loaded: ${last()}`);
  // the face given up: falls back to nothing
  H.faceClear(3);
  await H.faceAddAsync(3, new ArrayBuffer(8), 400);
  H.fontMetrics(13, 400, 2, out);
  assert.doesNotMatch(last(), /mbface10/, `a face cleared falls back to nothing after (${last()})`);
});

test('faceSetFallback: what falls back to a face changes with it (a face tried out alone, any other every face)', async () => {
  const { H } = makeHost(() => ({ fontBoundingBoxAscent: 12, fontBoundingBoxDescent: 4, width: 10 }));
  await H.faceAddAsync(9, new ArrayBuffer(8), 400);
  await H.faceAddAsync(12, new ArrayBuffer(8), 400);
  await H.faceAddAsync(13, new ArrayBuffer(8), 400);
  H.faceSetFallback(12, 9);
  const k12 = H.textKey('○', 13, 400, 12 << 8);
  const k13 = H.textKey('○', 13, 400, 13 << 8);
  const gen = H.atlasGeneration();
  // (only a face tried out falls back to 9: its keys made anew, every other face's and the generation kept)
  H.faceClear(9);
  assert.equal(H.atlasGeneration(), gen, 'only faces tried out fall back to 9: the generation kept');
  assert.notEqual(H.textKey('○', 13, 400, 12 << 8), k12, 'face 12 falls back to 9: its keys made anew');
  assert.equal(H.textKey('○', 13, 400, 13 << 8), k13, 'face 13 falls back to nothing: its keys kept');
  // the code face falling back to a face tried out: every face changes with it
  await H.faceAddAsync(9, new ArrayBuffer(8), 400);
  await H.faceAddAsync(3, new ArrayBuffer(8), 400);
  H.faceSetFallback(3, 9);
  const gen2 = H.atlasGeneration();
  H.faceClear(9);
  assert.ok(H.atlasGeneration() > gen2, 'the code face falls back to 9: every face\'s generation moved on');
  // a face never loaded but falling back: cleared, it falls back to nothing
  const fontLog = [];
  const { H: H2 } = makeHost(() => ({ fontBoundingBoxAscent: 12, fontBoundingBoxDescent: 4, width: 10 }), fontLog);
  await H2.faceAddAsync(9, new ArrayBuffer(8), 400);
  H2.faceSetFallback(20, 9);
  H2.faceClear(20);
  await H2.faceAddAsync(20, new ArrayBuffer(8), 400);
  H2.fontMetrics(13, 400, 20 << 8, new Float64Array(6));
  assert.doesNotMatch(fontLog[fontLog.length - 1], /mbface9/, 'cleared before it loaded: falls back to nothing');
});

test('faceSetFallback: the code face and a face tried out both falling back: every face changes, and the tried one\'s keys too', async () => {
  const { H } = makeHost(() => ({ fontBoundingBoxAscent: 12, fontBoundingBoxDescent: 4, width: 10 }));
  for (const f of [3, 9, 12, 13]) await H.faceAddAsync(f, new ArrayBuffer(8), 400);
  H.faceSetFallback(3, 9);
  H.faceSetFallback(12, 9);
  const k12 = H.textKey('○', 13, 400, 12 << 8);
  const k13 = H.textKey('○', 13, 400, 13 << 8);
  const gen = H.atlasGeneration();
  H.faceClear(9);
  assert.ok(H.atlasGeneration() > gen, 'the code face falls back to 9: every face\'s generation moved on');
  // (before the keys are swept: face 12's made anew with its own generation, face 13's kept)
  assert.notEqual(H.textKey('○', 13, 400, 12 << 8), k12, 'face 12 falls back to 9 too: its keys made anew');
  assert.equal(H.textKey('○', 13, 400, 13 << 8), k13, 'face 13 falls back to nothing: its keys kept till the sweep');
});

test('faceSetFallback after an explicit CJK companion: the face (its companion within it), then the fallback, then the system\'s', async () => {
  const fontLog = [];
  const { H, fonts } = makeHost(() => ({ fontBoundingBoxAscent: 12, fontBoundingBoxDescent: 4, width: 10 }), fontLog);
  await H.faceAddAsync(3, new ArrayBuffer(8), 400);
  await H.faceAddAsync(9, new ArrayBuffer(8), 400);
  assert.equal(H.setCjkFace(3, 100, ['Noto Sans CJK SC']), true);
  await settle();
  H.faceSetFallback(3, 9);
  const cjk3 = () => fonts.filter((f) => f.family === 'mbface3' && f.desc.unicodeRange);
  assert.ok(cjk3().length > 0, 'face 3\'s CJK companion in its own family');
  const last = () => fontLog[fontLog.length - 1];
  H.fontMetrics(13, 400, 2, new Float64Array(6));
  const f = last();
  const i3 = f.indexOf('"mbface3"');
  const i9 = f.indexOf('"mbface9"');
  const iMono = f.indexOf('ui-monospace');
  assert.ok(i3 >= 0 && i9 > i3 && iMono > i9, `face 3 (with its companion), then 9, then the system's: ${f}`);
  const companions = cjk3().length;
  H.faceClear(9);
  H.fontMetrics(13, 400, 2, new Float64Array(6));
  assert.doesNotMatch(last(), /mbface9/, `face 9 cleared: not listed (${last()})`);
  assert.match(last(), /"mbface3", ui-monospace/, `face 3 then the system's: ${last()}`);
  assert.equal(cjk3().length, companions, 'face 3\'s CJK companion kept');
});

test('faceSetFeatures: defaults on slots 1/2, empty disables defaults, noLig and tab/narrow override, faceClear resets', async () => {
  const { H, fonts } = makeHost(tabularMeasure);
  await H.faceAddAsync(1, new ArrayBuffer(8), 400);
  await H.faceAddAsync(3, new ArrayBuffer(8), 400);
  const featsOf = (fam) => {
    const f = fonts.find((x) => x.family === fam);
    return f && f.desc.featureSettings ? f.desc.featureSettings : '';
  };
  assert.match(featsOf('mbface1'), /"cv11" 1/, 'slot 1 default cv11');
  assert.match(featsOf('mbface1'), /"ss01" 1/, 'slot 1 default ss01');
  assert.equal(featsOf('mbface3'), '', 'slot 3 has no default features');

  // declared=1, spec="" disables cv11/ss01 on slot 1.
  H.faceSetFeatures(1, 1, '');
  await settle();
  assert.equal(featsOf('mbface1'), '', 'empty declared disables slot 1 defaults');
  assert.equal(featsOf('mbface1t'), '"tnum" 1', 'tab copy keeps tnum without cv11/ss01');

  // declared=1 with liga=1,tnum=0; faceSetLigatures(false) overrides liga/calt/clig; tab copy overrides tnum=1.
  H.faceSetFeatures(1, 1, 'calt=1,liga=1,tnum=0,zero=1');
  await settle();
  assert.equal(featsOf('mbface1'), '"calt" 1, "liga" 1, "tnum" 0, "zero" 1', 'declared applied');
  assert.equal(featsOf('mbface1t'), '"calt" 1, "liga" 1, "tnum" 1, "zero" 1', 'tab copy overrides tnum=0');

  H.faceSetLigatures(1, false);
  await settle();
  assert.equal(featsOf('mbface1'), '"calt" 0, "liga" 0, "tnum" 0, "zero" 1, "clig" 0', 'noLig overrides calt/liga/clig');

  // Clearing slot 1 resets both features and noLig back to undeclared defaults.
  H.faceClear(1);
  await H.faceAddAsync(1, new ArrayBuffer(8), 400);
  assert.match(featsOf('mbface1'), /"cv11" 1/, 'faceClear restores undeclared default cv11');
  assert.doesNotMatch(featsOf('mbface1'), /"zero"/, 'faceClear drops declared zero');
});

test('words are set in their face\'s nearest file, never in a weight it has none of: a browser would thicken one itself', async () => {
  const fontLog = [];
  let hold = null;
  const { H, fills } = makeHost(() => ({ fontBoundingBoxAscent: 12, fontBoundingBoxDescent: 4, width: 10, actualBoundingBoxRight: 8,
    actualBoundingBoxAscent: 10 }), fontLog, (f) => (hold && f.src.includes('medium') ? hold.then(() => f) : Promise.resolve(f)));
  // (the weight and first family words of `face` asked in `weight` are measured in)
  const set = (weight, face, style = 0) => {
    H.fontMetrics(16, weight, face << 8 | style, new Float64Array(6));
    const [, w, family] = /^(?:italic )?(\d+) 16px "?([^",]+)/.exec(fontLog.at(-1));
    return `${w} ${family}`;
  };
  // two files: each weight in the nearer one; as near to both, the first given
  let release;
  hold = new Promise((r) => { release = r; });
  H.faceAdd(7, 'https://example.com/regular.woff2', 400);
  H.faceAdd(7, 'https://example.com/medium.woff2', 500);
  await settle();
  assert.equal(set(600, 7), '400 mbface7', 'the medium still on its way: the regular as it is');
  release();
  await settle();
  assert.deepEqual([100, 400, 450, 451, 500, 600, 700, 900].map((w) => set(w, 7)),
    ['400', '400', '400', '500', '500', '500', '500', '500'].map((w) => `${w} mbface7`));
  set(600, 7, 32);
  await settle();
  assert.equal(set(600, 7, 32), '500 mbface7t', 'its tabular copy too');
  // drawn as measured
  const out = new Float64Array(6);
  H.glyph(H.textKey('S', 16, 600, 7 << 8), out);
  assert.match(fills.at(-1).font, /^500 /, `drawn: ${fills.at(-1).font}`);
  // what falls back is drawn at the weight of the letters beside it
  await H.faceAddAsync(8, 'https://example.com/variable.woff2', 0);
  H.faceSetFallback(7, 8);
  set(600, 7);
  assert.match(fontLog.at(-1), /^500 16px "mbface7", "mbface8"/);
  // a variable file: the weight itself, beside a file of one weight too; so a face given none, and one with its CJK alone
  assert.equal(set(600, 8), '600 mbface8');
  await H.faceAddAsync(9, 'https://example.com/regular.woff2', 400);
  await H.faceAddAsync(9, 'https://example.com/variable.woff2', 0);
  assert.equal(set(600, 9), '600 mbface9');
  assert.doesNotMatch(set(600, 0), /mbface/);
  assert.match(fontLog.at(-1), /^600 /);
  H.setCjkFace(10, 100, ['Noto Sans CJK SC']);
  await settle();
  assert.equal(set(600, 10), '600 mbface10');
  // let go of and given again: by its new files alone
  H.faceClear(7);
  await H.faceAddAsync(7, 'https://example.com/bold.woff2', 700);
  assert.equal(set(400, 7), '700 mbface7');
});

test('a file that will not load is no weight of its face', async () => {
  const fontLog = [];
  const { H } = makeHost(null, fontLog, (f) => (f.src.includes('bold') ? Promise.reject(new Error('404')) : Promise.resolve(f)));
  assert.equal(await H.faceAddAsync(7, 'https://example.com/regular.woff2', 400), true);
  assert.equal(await H.faceAddAsync(7, 'https://example.com/bold.woff2', 700), false);
  H.fontMetrics(16, 700, 7 << 8, new Float64Array(6));
  assert.match(fontLog.at(-1), /^400 16px "mbface7"/);
});
