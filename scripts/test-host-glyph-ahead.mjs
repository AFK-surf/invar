#!/usr/bin/env node
// Web host glyphs drawn ahead in idle time (H.glyphsAhead, hostapi's glyphs_ahead): what H.glyph takes from them is
// byte for byte what it draws cold; never drawn without requestIdleCallback; let go of as text, the scale or the atlas's
// generation changes and as the host stops; never drawn while the page is busy; never asks for a frame; bounded, in
// count and bytes kept and in glyphs and milliseconds a slice.
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import test from 'node:test';
import vm from 'node:vm';

// (HOST_JS: another build of it, the minified one a release serves)
const source = readFileSync(process.env.HOST_JS || new URL('../web/host.js', import.meta.url), 'utf8');
class TestImageData {
  constructor(a, w, h) {
    if (typeof a === 'number') { h = w; w = a; a = new Uint8ClampedArray(w * h * 4); }
    this.width = w; this.height = h; this.data = a;
  }
}

// A small hash of what was drawn, so each glyph's picture is its own and the same each time it is drawn.
const hash = (s) => {
  let h = 2166136261;
  for (let i = 0; i < s.length; i++) h = Math.imul(h ^ s.charCodeAt(i), 16777619);
  return h >>> 0;
};

async function makeHost({ idle = true, dpr = 2, big = false, red = '', fillMs = 0, worker = null, code = source } = {}) {
  const element = () => ({
    style: {}, listeners: new Map(), setAttribute() {}, removeAttribute() {}, appendChild() {}, remove() {},
    addEventListener(name, f) { this.listeners.set(name, [...(this.listeners.get(name) || []), f]); },
    removeEventListener(name, f) { this.listeners.set(name, (this.listeners.get(name) || []).filter((x) => x !== f)); },
    dispatch(name, e) { for (const f of this.listeners.get(name) || []) f(e); },
  });
  const counts = { fontFaces: 0, fillText: 0, getImageData: 0, measureText: 0, rafs: 0, requestFrame: 0, idleAsked: 0, idleCancelled: 0 };
  const uploads = [];
  let lost = false;
  const gl = new Proxy({}, { get(_, name) {
    if (name === 'getShaderParameter' || name === 'getProgramParameter') return () => true;
    if (name === 'isContextLost') return () => lost;
    if (name === 'texSubImage3D') return (...args) => uploads.push({ x: args[2], y: args[3], w: args[5], h: args[6], src: args.at(-1) });
    if (typeof name === 'string' && /^[A-Z0-9_]+$/.test(name)) return 1;
    return () => ({});
  } });
  const canvas = { ...element(), width: 0, height: 0, getContext: () => gl, setPointerCapture() {},
    getBoundingClientRect: () => ({ width: 256, height: 256, left: 0, top: 0 }) };
  // (salt: what a canvas that draws text otherwise adds to what it drew)
  // (left: how far left of its start it says a text's ink is; boom: what it cannot draw)
  const makeCtx = (counts, fillMs = 0, { salt = () => '', left = () => 1, boom = '' } = {}) => {
   let last = null;
   return {
    font: '', fillStyle: '', textBaseline: '',
    measureText(s) {
      counts.measureText++;
      return { width: 10, actualBoundingBoxLeft: left(s), actualBoundingBoxRight: big ? 200 : 9,
        actualBoundingBoxAscent: big ? 200 : 11, actualBoundingBoxDescent: 3 };
    },
    clearRect() {},
    // (fillMs: what each glyph's drawing takes on the page's clock)
    fillText(s, x, y) { if (boom.includes(s)) throw new Error('boom'); counts.fillText++; last = { s, x, y, font: this.font }; clock.now += fillMs; },
    getImageData(x, y, w, h) {
      counts.getImageData++;
      const data = new Uint8ClampedArray(w * h * 4);
      const seed = hash(`${salt(last)}${last.font}|${last.s}|${last.x}|${last.y}|${w}x${h}`);
      // ink inside a pixel of room, its cover from the seed
      for (let yy = 2; yy < h - 2; yy++) {
        for (let xx = 2; xx < w - 2; xx++) {
          const i = (yy * w + xx) * 4;
          data[i + 3] = (seed >>> ((xx + yy) % 24)) & 0xff | 1;
          // (a colour glyph's: red where it is drawn)
          if (red.includes(last.s)) { data[i] = 255; data[i + 3] = 255; }
        }
      }
      return { data, width: w, height: h };
    },
   };
  };
  const salt = { now: () => '', left: () => 1 };
  const ctx2d = makeCtx(counts, fillMs, { salt: (l) => salt.now(l), left: (s) => salt.left(s) });
  const fonts = new Set();
  const document = {
    ...element(), fonts, body: element(), title: '',
    createElement: () => ({ ...element(), width: 0, height: 0, getContext: () => ctx2d }),
    getElementById: (id) => id === 'c' ? canvas : element(),
  };
  const clock = { now: 1000 };
  const idleQ = [];
  const timers = [];
  const rafQ = [];
  let nextId = 1;
  const win = {
    ...element(), document, navigator: { platform: 'Linux x86_64' }, location: { search: '' }, URLSearchParams,
    ImageData: TestImageData, Intl, queueMicrotask, devicePixelRatio: dpr, performance: { now: () => clock.now },
    requestAnimationFrame(fn) { counts.rafs++; const id = nextId++; rafQ.push({ id, fn }); return id; },
    cancelAnimationFrame(id) { const i = rafQ.findIndex((r) => r.id === id); if (i >= 0) rafQ.splice(i, 1); },
    setTimeout(fn, ms = 0) { const id = nextId++; timers.push({ id, fn, ms }); return id; },
    clearTimeout(id) { const i = timers.findIndex((t) => t.id === id); if (i >= 0) timers.splice(i, 1); },
    FontFace: class { constructor(family) { counts.fontFaces++; this.family = family; } load() { return Promise.resolve(this); } },
  };
  if (idle) {
    win.requestIdleCallback = (fn, opts) => {
      counts.idleAsked++;
      assert.equal(opts, undefined, 'idle time asked for with no timeout');
      const id = nextId++;
      idleQ.push({ id, fn });
      return id;
    };
    win.cancelIdleCallback = (id) => {
      const i = idleQ.findIndex((t) => t.id === id);
      if (i >= 0) { idleQ.splice(i, 1); counts.idleCancelled++; }
    };
  }
  // A worker of its own realm, given only what one has; its messages wait for pump().
  const workers = [];
  if (worker) {
    const blobs = new Map();
    win.Blob = class { constructor(parts) { this.text = parts.join(''); } };
    win.URL = class extends URL {
      static createObjectURL(b) { blobs.set('blob:1', b.text); return 'blob:1'; }
      static revokeObjectURL() {}
    };
    win.OffscreenCanvas = class {};
    win.Worker = class {
      constructor(url) {
        if (worker.refused) throw new Error('refused');
        const w = this, src = blobs.get(url);
        Object.assign(this, { inbox: [], outbox: [], counts: { fillText: 0, getImageData: 0, measureText: 0 }, faces: [], ended: false });
        const self = this.self = {
          URL, Uint8ClampedArray, ImageData: TestImageData, fonts: new Set(), postMessage: (m) => w.outbox.push(m),
          OffscreenCanvas: class {
            constructor(cw, ch) { this.width = cw; this.height = ch; }
            getContext() { return makeCtx(w.counts, 0, worker); }
          },
          FontFace: class {
            constructor(...a) { this.args = a; w.faces.push(a); }
            load() { return worker.noFace ? Promise.reject(new Error('no face')) : Promise.resolve(this); }
          },
        };
        self.self = self;
        vm.runInNewContext(src, self, { filename: 'glyph-worker.js' });
        workers.push(this);
      }
      postMessage(m) { this.inbox.push(structuredClone(m)); }
      terminate() { this.ended = true; }
    };
  }
  // What is with the worker answered, and what that asks for, till nothing is.
  const pump = async ({ hold = false } = {}) => {
    for (const w of workers) {
      while ((w.inbox.length || w.outbox.length) && !w.ended) {
        while (w.inbox.length) w.self.onmessage({ data: w.inbox.shift() });
        for (let i = 0; i < 5; i++) await new Promise((r) => setImmediate(r));
        if (hold) return;
        while (w.outbox.length && !w.ended) w.onmessage({ data: w.outbox.shift() });
      }
    }
  };
  win.window = win;
  vm.runInNewContext(code, win, { filename: 'host.js' });
  const H = win.__mbhost;
  let onFrame = null;
  H.run('glyph-ahead', (...a) => { if (onFrame) onFrame(...a); }, () => {}, () => {}, () => {}, () => {});
  // (every frame asked for, by the host's own calls too: they go through H.requestFrame)
  const requestFrame = H.requestFrame;
  H.requestFrame = (...a) => { counts.requestFrame++; return requestFrame(...a); };
  const runIdle = (timeRemaining = 50) => {
    const t = idleQ.shift();
    if (!t) return false;
    t.fn({ didTimeout: false, timeRemaining: () => timeRemaining });
    return true;
  };
  const runTimers = () => {
    const ts = timers.splice(0);
    for (const t of ts) t.fn();
    return ts.length;
  };
  const runRaf = () => {
    const r = rafQ.shift();
    if (!r) return false;
    r.fn(clock.now);
    return true;
  };
  const resetCounts = () => { for (const k of Object.keys(counts)) counts[k] = 0; uploads.length = 0; };
  // (the host knows what it decodes a few tasks after H.run, and asks for its first frame: drawn here)
  for (let i = 0; i < 5; i++) await new Promise((r) => setImmediate(r));
  while (rafQ.length) runRaf();
  resetCounts();
  return {
    H, win, canvas, counts, uploads, clock, idleQ, timers, rafQ, runIdle, runTimers, runRaf, resetCounts, workers, pump, salt,
    setLost(v) { lost = v; }, setOnFrame(f) { onFrame = f; },
  };
}

// (the host's own object, made in its realm: compared as a plain one)
const stats = (H) => ({ ...H.glyphAheadStats() });
const keysOf = (H, text, size = 16) => [...text].map((ch, i) => H.textKey(ch, size, 400, 0) | ((i & 3) << 26));
const glyphOf = (H, key, x, sc = 2) => {
  const out = new Float64Array(8);
  H.glyph(key, out);
  const pic = new Uint8Array(Math.round(out[2] * sc) * Math.round(out[3] * sc) * 4);
  const picOk = H.glyphPicture(key, pic);
  assert.ok(picOk, 'a picture held');
  return { out: Array.from(out), pic: Array.from(pic), put: H.glyphPut(key, x, 0) };
};

test('no requestIdleCallback (Safari): not able, asked for nothing, nothing scheduled or kept', async () => {
  const b = await makeHost({ idle: false });
  assert.equal(b.H.glyphsAheadAble(), false);
  const keys = Int32Array.from(keysOf(b.H, 'abc'));
  b.resetCounts();
  b.H.glyphsAhead(keys, keys.length);
  assert.deepEqual(stats(b.H), { entries: 0, bytes: 0, queued: 0, idle: false, timer: false });
  assert.equal(b.timers.length, 0);
  assert.equal(b.counts.fillText + b.counts.getImageData + b.counts.requestFrame, 0);
});

test('a glyph drawn ahead is taken with no drawing, byte for byte as drawn cold, and never disturbs the one held', async () => {
  const text = '中文Ag';
  const cold = await makeHost();
  const warm = await makeHost();
  const keysC = keysOf(cold.H, text), keysW = keysOf(warm.H, text);
  assert.deepEqual(keysC, keysW);
  assert.equal(warm.H.glyphsAheadAble(), true);

  // the first glyph drawn now and held, not yet put; the rest drawn ahead while it is held
  const first = glyphOf(cold.H, keysC[0], 0);
  const coldRest = keysC.slice(1).map((k, i) => glyphOf(cold.H, k, 40 * (i + 1)));

  const outW = new Float64Array(8);
  warm.H.glyph(keysW[0], outW);
  warm.H.glyphsAhead(Int32Array.from(keysW.slice(1)), keysW.length - 1);
  assert.equal(stats(warm.H).queued, keysW.length - 1);
  warm.clock.now += 1000;
  warm.resetCounts();
  while (warm.runIdle()) {}
  assert.equal(warm.counts.fillText, keysW.length - 1, 'drawn ahead in idle time');
  assert.equal(stats(warm.H).entries, keysW.length - 1);
  // the held glyph, put after the others were drawn ahead: as cold
  const pic = new Uint8Array(first.pic.length);
  assert.equal(warm.H.glyphPicture(keysW[0], pic), true, 'the held glyph is still held');
  assert.deepEqual(Array.from(outW), first.out);
  assert.deepEqual(Array.from(pic), first.pic);
  assert.equal(warm.H.glyphPut(keysW[0], 0, 0), first.put);

  warm.resetCounts();
  const warmRest = keysW.slice(1).map((k, i) => glyphOf(warm.H, k, 40 * (i + 1)));
  assert.equal(warm.counts.fillText, 0, 'taken: no fillText');
  assert.equal(warm.counts.getImageData, 0, 'taken: no getImageData');
  assert.equal(warm.counts.measureText, 0, 'taken: no measureText');
  assert.deepEqual(warmRest, coldRest, 'out[0..6], glyphPicture and glyphPut as drawn cold');
  const coldUp = cold.uploads.map((u) => ({ ...u, src: Array.from(u.src.data) }));
  const warmUp = warm.uploads.map((u) => ({ ...u, src: Array.from(u.src.data) }));
  assert.deepEqual(warmUp, coldUp.slice(1), 'the atlas given the same bytes');
  assert.deepEqual(stats(warm.H), { entries: 0, bytes: 0, queued: 0, idle: false, timer: false }, 'each taken once');

  // taken once: asked again, it is drawn again
  warm.resetCounts();
  glyphOf(warm.H, keysW[1], 0);
  assert.equal(warm.counts.fillText, 1);
  assert.equal(warm.counts.requestFrame, 0);
});

test('text, a face, the scale, the atlas generation and stopping let go of what was drawn ahead and the idle time asked', async () => {
  const fill = (b, text = 'abcdef') => {
    b.H.glyphsAhead(Int32Array.from(keysOf(b.H, text)), text.length);
    b.clock.now += 1000;
    b.runIdle();
    b.H.glyphsAhead(Int32Array.from(keysOf(b.H, text + 'xyz')), text.length + 3);
    const s = stats(b.H);
    assert.ok(s.entries > 0 && s.queued > 0 && s.idle, 'kept, queued and idle time asked');
  };
  const cleared = (b, why) => {
    assert.deepEqual(stats(b.H), { entries: 0, bytes: 0, queued: 0, idle: false, timer: false }, why);
    assert.equal(b.idleQ.length, 0, `${why}: idle callback cancelled`);
  };

  // the scale changing (resize as a frame starts: textChanged)
  {
    const b = await makeHost();
    fill(b);
    b.win.devicePixelRatio = 3;
    b.H.requestFrame();
    b.runRaf();
    cleared(b, 'dpr change');
  }
  // faces let go of: one of the app's (textChanged) and a tried one (textChangedFor)
  for (const face of [3, 9]) {
    const b = await makeHost();
    await b.H.faceAddAsync(face, 'https://example.com/a.woff2', 400);
    fill(b);
    b.H.faceClear(face);
    cleared(b, `faceClear(${face})`);
  }
  // the atlas's generation moved on by a refused put (putRefused)
  {
    const b = await makeHost();
    const k = keysOf(b.H, 'q')[0];
    b.H.glyph(k, new Float64Array(8));
    fill(b);
    const gen = b.H.atlasGeneration();
    b.setLost(true);
    assert.equal(b.H.glyphPut(k, 0, 0), false);
    assert.equal(b.H.atlasGeneration(), gen + 1);
    cleared(b, 'putRefused');
  }
  // stopping
  {
    const b = await makeHost();
    fill(b);
    b.H.stop();
    cleared(b, 'H.stop');
    assert.equal(b.H.glyphsAheadAble(), false, 'a stopped host draws none ahead');
    b.H.glyphsAhead(Int32Array.from(keysOf(b.H, 'mn')), 2);
    assert.equal(stats(b.H).queued, 0);
  }
  // drawn ahead at one scale, asked after it changed: drawn anew at the new one, as cold
  {
    const b = await makeHost();
    b.H.glyphsAhead(Int32Array.from(keysOf(b.H, 'z')), 1);
    b.clock.now += 1000;
    b.runIdle();
    assert.equal(stats(b.H).entries, 1);
    b.win.devicePixelRatio = 3;
    b.H.requestFrame();
    b.runRaf();
    assert.equal(stats(b.H).entries, 0);
    const cold = await makeHost({ dpr: 3 });
    const want = glyphOf(cold.H, keysOf(cold.H, 'z')[0], 0, 3);
    b.resetCounts();
    assert.deepEqual(glyphOf(b.H, keysOf(b.H, 'z')[0], 0, 3), want, 'drawn again at the new scale');
    assert.equal(b.counts.fillText, 1);
  }
});

test('busy pages draw nothing ahead, and the whole lifecycle never asks for a frame', async () => {
  const b = await makeHost();
  const keys = Int32Array.from(keysOf(b.H, Array.from({ length: 40 }, (_, i) => String.fromCodePoint(0x4e00 + i)).join('')));
  // (what drawing ahead does asks for no frame: counted round each of its steps)
  const noFrame = (what, f) => {
    const rf = b.counts.requestFrame, rafs = b.counts.rafs;
    const r = f();
    assert.equal(b.counts.requestFrame, rf, `${what}: no H.requestFrame`);
    assert.equal(b.counts.rafs, rafs, `${what}: no requestAnimationFrame`);
    return r;
  };
  b.resetCounts();
  noFrame('glyphsAhead', () => b.H.glyphsAhead(keys, keys.length));
  const busyRound = (why) => {
    assert.equal(noFrame(why, () => b.runIdle()), true, `${why}: idle slice ran`);
    assert.equal(b.counts.fillText + b.counts.getImageData, 0, `${why}: nothing drawn`);
    assert.equal(b.timers.length, 1, `${why}: tried again after a wait`);
    assert.equal(b.timers[0].ms, 120);
    noFrame(why, () => b.runTimers());
    assert.equal(b.idleQ.length, 1, `${why}: idle time asked again after the wait`);
  };
  // a frame shown under 120 ms ago
  b.clock.now = 5000;
  b.H.present(new Float32Array(64), 1, 1, 1, 1);
  // Drain the post-first-present idle prewarm micro-slices before asserting glyph-ahead's own idle slot.
  while (b.idleQ.length > 1) {
    const item = b.idleQ.pop();
    noFrame('idle prewarm', () => item.fn({ timeRemaining: () => 16 }));
  }
  b.clock.now += 60;
  busyRound('just presented');
  b.clock.now += 200;
  // a pointer down
  b.canvas.dispatch('pointerdown', { pointerId: 7, pointerType: 'mouse', button: 0, clientX: 4, clientY: 4,
    preventDefault() {}, stopPropagation() {} });
  busyRound('pointer down');
  b.canvas.dispatch('pointerup', { pointerId: 7, pointerType: 'mouse', button: 0, clientX: 4, clientY: 4,
    preventDefault() {}, stopPropagation() {} });
  // a wheel turned in the last 150 ms (WebGL2 or WebGPU alike: not the shader prewarm's plan)
  b.canvas.dispatch('wheel', { deltaMode: 0, deltaX: 0, deltaY: 40, clientX: 4, clientY: 4, preventDefault() {} });
  b.clock.now += 100;
  busyRound('wheel');
  b.clock.now += 100;
  // idle time given while a frame is drawn
  // (a frame that took half a display frame leaves none of it to them)
  b.setOnFrame(() => { noFrame('in a frame', () => b.runIdle()); b.clock.now += 10; });
  b.H.requestFrame();
  b.runRaf();
  b.setOnFrame(null);
  assert.equal(b.counts.fillText, 0, 'in a frame: nothing drawn');
  noFrame('after the frame', () => b.runTimers());
  // quiet: drawn, 32 a slice at most, and only with 3 ms of idle time left
  noFrame('short idle', () => b.runIdle(2));
  assert.equal(b.counts.fillText, 0, 'under 3 ms of idle time: nothing drawn');
  assert.equal(b.idleQ.length, 0, 'short idle time: not asked again at once');
  assert.equal(b.timers.length, 1, 'short idle time: asked again after a wait');
  assert.equal(b.timers[0].ms, 120);
  noFrame('after the wait', () => b.runTimers());
  noFrame('idle', () => b.runIdle());
  assert.equal(b.counts.fillText, 32, '32 glyphs a slice');
  assert.equal(b.idleQ.length, 1, 'drawn some: the next idle time asked at once');
  assert.equal(b.timers.length, 0);
  noFrame('idle', () => b.runIdle());
  assert.equal(b.counts.fillText, 40);
  assert.equal(b.idleQ.length + b.timers.length, 0, 'nothing more asked once all are drawn');
  // taken, the last one too: still no frame asked
  noFrame('taken', () => { for (const k of keys) b.H.glyph(k, new Float64Array(8)); });
  assert.equal(b.counts.fillText, 40, 'all taken');
});

test('scrolling, a light frame draws what waits in what is left of half a display frame, a heavy one none', async () => {
  const b = await makeHost({ fillMs: 1 });
  const chars = Array.from({ length: 40 }, (_, i) => String.fromCodePoint(0x4e00 + i)).join('');
  const keys = Int32Array.from(keysOf(b.H, chars));
  b.H.glyphsAhead(keys, keys.length);
  b.resetCounts();
  // each glyph takes a millisecond, each frame `ms` of its own, sixty frames a second, a finger down all along
  b.canvas.dispatch('pointerdown', { pointerId: 7, pointerType: 'touch', button: 0, clientX: 4, clientY: 4,
    preventDefault() {}, stopPropagation() {} });
  while (b.rafQ.length) b.runRaf();
  b.resetCounts();
  const frame = (ms) => {
    const was = b.counts.fillText, asked = b.counts.requestFrame;
    b.setOnFrame(() => { b.clock.now += ms; });
    b.H.requestFrame();
    const at = b.clock.now;
    b.runRaf();
    assert.equal(b.counts.requestFrame, asked + 1, 'no frame asked for by what it draws');
    assert.equal(b.rafQ.length, 0);
    b.clock.now = at + 1000 / 60;
    return b.counts.fillText - was;
  };
  assert.equal(frame(9), 0, 'a frame over half its time: none');
  assert.equal(frame(2), 7, 'a light one: till half of it is gone');
  assert.equal(frame(6), 3);
  for (let i = 0; i < 10; i++) frame(1);
  assert.equal(b.counts.fillText, 40, 'all drawn, once each');
  for (const k of keys) b.H.glyph(k, new Float64Array(8));
  assert.equal(b.counts.fillText, 40, 'each taken as drawn ahead');
});

// Forty glyphs waiting, a millisecond each, and a finger down; `drawn(f)`: how many `f` drew.
async function scrolling() {
  const b = await makeHost({ fillMs: 1 });
  const keys = Int32Array.from(keysOf(b.H, Array.from({ length: 40 }, (_, i) => String.fromCodePoint(0x4e00 + i)).join('')));
  b.canvas.dispatch('pointerdown', { pointerId: 7, pointerType: 'touch', button: 0, clientX: 4, clientY: 4,
    preventDefault() {}, stopPropagation() {} });
  while (b.rafQ.length) b.runRaf();
  const turn = (after, ms) => {
    b.clock.now += after;
    b.setOnFrame(() => { b.clock.now += ms; });
    const at = b.clock.now, was = b.counts.fillText;
    b.runRaf();
    b.clock.now = at;
    return b.counts.fillText - was;
  };
  return { b, turn, ask: () => b.H.glyphsAhead(keys, keys.length) };
}

test('a wake come late gives the frame it draws no longer to draw ahead in', async () => {
  const { b, turn, ask } = await scrolling();
  ask();
  b.H.wakeAfter(100);
  b.runTimers();
  assert.equal(turn(20, 2), 0, 'not due yet');
  // (the page stalled between two of the display's frames: 80 ms apart)
  assert.equal(turn(80, 2), 7, 'what is left of half a frame, not of half the stall');
});

test('at 120 frames a second half a frame is 4 ms, turns missed or not', async () => {
  const { b, turn, ask } = await scrolling();
  for (let i = 0; i < 90; i++) {
    b.H.requestFrame();
    turn(i % 3 === 2 ? 1000 / 60 : 1000 / 120, 1);
  }
  ask();
  b.H.requestFrame();
  assert.equal(turn(1000 / 120, 1), 4, 'a third of its turns missed: no longer for that');
});

test('what the host does before the app draws counts as the frame\'s', async () => {
  const { b, turn, ask } = await scrolling();
  ask();
  b.H.requestFrame();
  b.canvas.getBoundingClientRect = () => { b.clock.now += 9; return { left: 0, top: 0, width: 100, height: 100 }; };
  b.win.dispatch?.('resize', {});
  const n = turn(16, 1);
  assert.equal(n, 0, `${n} drawn`);
});

test('bounded: 1024 glyphs and 8 MB at most, the oldest let go of first, none drawn twice', async () => {
  const b = await makeHost();
  const chars = Array.from({ length: 1072 }, (_, i) => String.fromCodePoint(0x4e00 + i)).join('');
  const keys = keysOf(b.H, chars);
  // (asked in two goes: the queue holds 1024 at most)
  b.clock.now += 1000;
  b.resetCounts();
  b.H.glyphsAhead(Int32Array.from(keys.slice(0, 300)), 300);
  while (b.runIdle()) {}
  b.H.glyphsAhead(Int32Array.from(keys.slice(300)), keys.length - 300);
  while (b.runIdle()) {}
  let s = stats(b.H);
  assert.equal(b.counts.fillText, 1072, 'never stalls: every glyph asked is drawn');
  assert.equal(b.counts.requestFrame + b.counts.rafs, 0, 'no frame asked');
  assert.equal(s.entries, 1024, 'at most 1024 kept');
  assert.equal(s.queued, 0);
  assert.equal(s.idle || s.timer, false, 'nothing more asked once all are drawn');
  // the oldest 48 let go of: drawn again when asked; the newest taken with no drawing
  const out = new Float64Array(8);
  b.resetCounts();
  for (let i = 0; i < 48; i++) b.H.glyph(keys[i], out);
  assert.equal(b.counts.fillText, 48, 'the oldest were let go of');
  for (let i = 48; i < 1072; i++) b.H.glyph(keys[i], out);
  assert.equal(b.counts.fillText, 48, 'the newest 1024 kept');
  assert.equal(stats(b.H).entries, 0);
  assert.equal(b.idleQ.length + b.timers.length, 0, 'let go of, not asked again: none drawn twice');

  // the queue: at most 1024 waiting
  const q = await makeHost();
  const many = Array.from({ length: 1200 }, (_, i) => q.H.textKey(String.fromCodePoint(0x5000 + i), 16, 400, 0));
  q.H.glyphsAhead(Int32Array.from(many), many.length);
  assert.equal(stats(q.H).queued, 1024);

  // bytes: never over 8 MB, the oldest let go of as large glyphs come
  const big = await makeHost({ big: true });
  const bigKeys = keysOf(big.H, chars.slice(0, 64));
  big.H.glyphsAhead(Int32Array.from(bigKeys), bigKeys.length);
  big.clock.now += 1000;
  big.resetCounts();
  let most = 0;
  while (big.runIdle()) most = Math.max(most, stats(big.H).bytes);
  const bs = stats(big.H);
  assert.equal(big.counts.fillText, 64, 'all drawn');
  assert.ok(most <= 8 * 1024 * 1024, `never over 8 MB: ${most}`);
  assert.ok(bs.entries < 64 && bs.entries > 0, 'kept by bytes, below the count');
  big.resetCounts();
  big.H.glyph(bigKeys[0], out);
  assert.equal(big.counts.fillText, 1, 'the oldest large one was let go of');
  big.H.glyph(bigKeys[63], out);
  assert.equal(big.counts.fillText, 1, 'the newest kept');
  assert.ok(stats(big.H).bytes < bs.bytes, 'taking one gives its bytes back');
});

test('drawn ahead, a face\'s colour state is told as the frames take glyphs, not as they are drawn ahead', async () => {
  // face 1 (the app's words): 'B' drawn in colour. Drawn cold, B first finds its face's state empty and is read.
  const run = async (warm, ahead = 'A') => {
    const b = await makeHost({ red: 'B' });
    await b.H.faceAddAsync(1, 'https://example.com/a.woff2', 400);
    for (let i = 0; i < 5; i++) await new Promise((r) => setImmediate(r));
    while (b.runRaf()) {}
    b.clock.now += 1000;
    const A = b.H.textKey('A', 16, 400, 0), B = b.H.textKey('B', 16, 400, 0);
    if (warm) {
      const ks = [...ahead].map((c) => (c === 'A' ? A : B));
      b.H.glyphsAhead(Int32Array.from(ks), ks.length);
      b.runIdle();
      assert.equal(stats(b.H).entries, ks.length, `${ahead} drawn ahead`);
    }
    // (the frames take B, then A: A's drawing ahead must not have told the face its letters have no colour)
    return [glyphOf(b.H, B, 0), glyphOf(b.H, A, 40)];
  };
  const cold = await run(false), warm = await run(true);
  assert.equal(cold[0].out[6], 1, 'B is a colour glyph');
  assert.deepEqual(warm, cold, 'B and A as drawn cold: colour, picture and put');
  // the colour glyph drawn ahead itself, and both: taken as drawn cold
  assert.deepEqual(await run(true, 'B'), cold, 'B drawn ahead');
  assert.deepEqual(await run(true, 'AB'), cold, 'A and B drawn ahead');
});

test('a glyph whose face\'s tabular or narrow copy is not loaded yet is left to its frame: no load, no frame', async () => {
  const b = await makeHost();
  await b.H.faceAddAsync(9, 'https://example.com/a.woff2', 400);
  for (let i = 0; i < 5; i++) await new Promise((r) => setImmediate(r));
  while (b.runRaf()) {}
  b.clock.now += 1000;
  // (a face tried out, 9: an app's own, under 7, comes with its tabular copy)
  const face = 9 << 8;
  const keys = [['1', 32], ['A', 64], ['2', 96]].map(([c, style]) => b.H.textKey(c, 16, 400, face | style));
  b.resetCounts();
  b.H.glyphsAhead(Int32Array.from(keys), keys.length);
  while (b.runIdle()) {}
  b.runTimers();
  for (let i = 0; i < 5; i++) await new Promise((r) => setImmediate(r));
  assert.equal(b.counts.fillText, 0, 'none drawn ahead');
  assert.equal(b.counts.fontFaces, 0, 'no tnum or pwid copy loaded');
  assert.equal(b.counts.requestFrame + b.counts.rafs, 0, 'no frame asked');
  assert.deepEqual(stats(b.H), { entries: 0, bytes: 0, queued: 0, idle: false, timer: false });
  // drawn by its frame: the copy asked for then, as before
  b.H.glyph(keys[0], new Float64Array(8));
  assert.ok(b.counts.fontFaces > 0, 'the frame that draws it loads the copy');
});

test('a hidden page draws nothing ahead and waits, without polling, to be seen again', async () => {
  const b = await makeHost();
  const doc = b.win.document;
  const keys = Int32Array.from(keysOf(b.H, 'abc'));
  b.clock.now += 1000;
  doc.hidden = true;
  b.resetCounts();
  b.H.glyphsAhead(keys, keys.length);
  b.runIdle();
  assert.equal(b.counts.fillText, 0, 'hidden: nothing drawn');
  assert.equal(b.idleQ.length + b.timers.length, 0, 'hidden: no idle time or timer asked');
  assert.equal((doc.listeners.get('visibilitychange') || []).length >= 1, true);
  const seen = () => (doc.listeners.get('visibilitychange') || []).length;
  const withWait = seen();
  b.H.glyphsAhead(Int32Array.from(keysOf(b.H, 'def')), 3);
  b.runIdle();
  assert.equal(seen(), withWait, 'one listener however often asked');
  doc.dispatch('visibilitychange', {});
  assert.equal(b.idleQ.length, 0, 'still hidden: still waiting');
  doc.hidden = false;
  doc.dispatch('visibilitychange', {});
  assert.equal(seen(), withWait - 1, 'listener gone once seen');
  assert.equal(b.idleQ.length, 1, 'seen: idle time asked again');
  while (b.runIdle()) {}
  assert.equal(b.counts.fillText, 6, 'drawn once seen');
  assert.equal(b.counts.requestFrame + b.counts.rafs, 0);
  // stopped while hidden and waiting: its listener let go of
  doc.hidden = true;
  b.H.glyphsAhead(Int32Array.from(keysOf(b.H, 'ghi')), 3);
  b.runIdle();
  assert.equal(seen(), withWait);
  b.H.stop();
  assert.equal(seen(), withWait - 1, 'H.stop lets go of the listener');
});

test('keys with bits no glyph key has are not asked for', async () => {
  const b = await makeHost();
  const k = keysOf(b.H, 'a')[0];
  b.H.glyphsAhead(Int32Array.of(k | (1 << 28), k | (1 << 30), k | (1 << 31), -1, k), 5);
  assert.equal(stats(b.H).queued, 1, 'only the key itself');
});

test('a slice begins no glyph once 5 ms have gone, however much idle time is left; the one being drawn may run past', async () => {
  const han = (n) => Array.from({ length: n }, (_, i) => String.fromCodePoint(0x4e00 + i)).join('');
  // 2 ms a glyph: 3 drawn (6 ms) of the 32 a slice may, with 50 ms of idle time left, and the next asked at once
  {
    const b = await makeHost({ fillMs: 2 });
    const keys = Int32Array.from(keysOf(b.H, han(40)));
    b.clock.now += 1000;
    b.resetCounts();
    b.H.glyphsAhead(keys, keys.length);
    assert.equal(b.runIdle(50), true);
    assert.equal(b.counts.fillText, 3, '5 ms reached after the third');
    assert.equal(stats(b.H).entries, 3);
    assert.equal(stats(b.H).queued, 37);
    assert.equal(b.idleQ.length, 1, 'the next idle time asked at once');
    assert.equal(b.timers.length, 0, 'no wait');
    while (b.runIdle(50)) {}
    assert.equal(b.counts.fillText, 40, 'all drawn, slice by slice');
    assert.equal(b.counts.idleAsked, 14, '3 a slice: 14 slices');
    assert.equal(b.counts.requestFrame + b.counts.rafs, 0, 'no frame asked');
  }
  // 6 ms a glyph, over the slice's 5 alone: one drawn each slice, never stuck, the next asked at once
  {
    const b = await makeHost({ fillMs: 6 });
    const keys = Int32Array.from(keysOf(b.H, han(5)));
    b.clock.now += 1000;
    b.resetCounts();
    b.H.glyphsAhead(keys, keys.length);
    assert.equal(b.runIdle(50), true);
    assert.equal(b.counts.fillText, 1, 'one drawn, however long it takes');
    assert.equal(b.idleQ.length, 1, 'the next idle time asked at once');
    assert.equal(b.timers.length, 0, 'no wait');
    let slices = 1;
    while (b.runIdle(50)) slices++;
    assert.equal(slices, 5, 'one a slice');
    assert.equal(b.counts.fillText, 5);
    assert.deepEqual(stats(b.H), { entries: 5, bytes: stats(b.H).bytes, queued: 0, idle: false, timer: false });
    assert.equal(b.counts.requestFrame + b.counts.rafs, 0, 'no frame asked');
  }
  // exactly 5 ms a glyph: 5 ms gone is the limit reached (<, not <=), one a slice, the next asked at once
  {
    const b = await makeHost({ fillMs: 5 });
    const keys = Int32Array.from(keysOf(b.H, han(4)));
    b.clock.now += 1000;
    b.resetCounts();
    b.H.glyphsAhead(keys, keys.length);
    assert.equal(b.runIdle(50), true);
    assert.equal(b.counts.fillText, 1, 'one drawn: 5 ms gone, no second begun');
    assert.equal(b.idleQ.length, 1, 'the next idle time asked at once');
    assert.equal(b.timers.length, 0, 'no wait');
    while (b.runIdle(50)) {}
    assert.equal(b.counts.fillText, 4);
    assert.equal(b.counts.requestFrame + b.counts.rafs, 0, 'no frame asked');
  }
  // the idle time left falling from 3 ms to 2 within a slice: it stops there, and asks the next at once (drew one)
  {
    const b = await makeHost();
    const keys = Int32Array.from(keysOf(b.H, han(4)));
    b.clock.now += 1000;
    b.resetCounts();
    b.H.glyphsAhead(keys, keys.length);
    const t = b.idleQ.shift();
    t.fn({ didTimeout: false, timeRemaining: () => (b.counts.fillText === 0 ? 3 : 2) });
    assert.equal(b.counts.fillText, 1, 'one drawn with 3 ms left, none with 2');
    assert.equal(stats(b.H).queued, 3);
    assert.equal(b.idleQ.length, 1, 'the next idle time asked at once');
    assert.equal(b.timers.length, 0, 'no wait');
    assert.equal(b.counts.requestFrame + b.counts.rafs, 0, 'no frame asked');
  }
});

// ---- drawn by the worker ----
const askAhead = (b, text) => { const k = keysOf(b.H, text); b.H.glyphsAhead(Int32Array.from(k), k.length); return k; };

test('the worker draws what is asked ahead, byte for byte as drawn cold, with the faces the page has', async () => {
  const text = '\u4E2D\u6587Ag';
  const cold = await makeHost(), b = await makeHost({ worker: {} });
  await b.H.faceAddAsync(3, 'https://example.com/a.woff2', 400);
  b.resetCounts();
  const keysC = keysOf(cold.H, text), keys = askAhead(b, text);
  assert.equal(stats(b.H).queued, 0, 'all with the worker');
  await b.pump();
  const [w] = b.workers;
  assert.equal(b.workers.length, 1);
  assert.equal(w.self.fonts.size, b.win.document.fonts.size);
  assert.ok(w.faces.length > 0 && w.faces.every((f) => f[1] === 'url("https://example.com/a.woff2")'), JSON.stringify(w.faces));
  assert.equal(stats(b.H).entries, keys.length);
  assert.equal(b.counts.fillText, 2, 'drawn here: one of each kind, to hold the worker\'s against');
  b.resetCounts();
  assert.deepEqual(keys.map((k, i) => glyphOf(b.H, k, 40 * i)), keysC.map((k, i) => glyphOf(cold.H, k, 40 * i)));
  assert.equal(b.counts.fillText + b.counts.getImageData + b.counts.measureText, 0, 'taken: nothing drawn here');
  assert.equal(b.counts.requestFrame, 0);
  // asked again: its kinds are known, nothing drawn here
  askAhead(b, 'xyz');
  await b.pump();
  assert.equal(b.counts.fillText, 0);
  assert.equal(stats(b.H).entries, 3);
});

test('where the worker\'s bounds of one glyph are not the page\'s, though the first of its kind the same, it and its like are drawn here', async () => {
  const text = 'Agqz';
  const cold = await makeHost(), b = await makeHost({ worker: { left: (c) => c === 'q' ? 2 : 1, salt: (l) => l.s === 'q' ? 'other' : '' } });
  const keysC = keysOf(cold.H, text), keys = askAhead(b, text);
  await b.pump();
  assert.equal(stats(b.H).entries, 2, 'those before it, held to the page\'s each');
  b.clock.now += 1000;
  while (b.runIdle()) await b.pump();
  assert.equal(stats(b.H).entries, 4);
  assert.deepEqual(keys.map((k, i) => glyphOf(b.H, k, 40 * i)), keysC.map((k, i) => glyphOf(cold.H, k, 40 * i)));
});

test('a face the page itself adds, its first of the kind held already: what the worker draws without it is not used', async () => {
  for (const when of ['before it is asked', 'while the worker has it', 'once it is kept']) {
    const b = await makeHost({ worker: {} });
    askAhead(b, 'A');
    await b.pump();
    assert.equal(stats(b.H).entries, 1);
    // (of `q` alone: drawn otherwise by the page from now on, and once kept, in other bounds too)
    const left = (s) => s === 'q' && when === 'once it is kept' ? 4 : 1;
    const add = () => { b.win.document.fonts.add({ family: 'mbface0' }); b.salt.now = (l) => l.s === 'q' ? 'theirs' : ''; b.salt.left = left; };
    if (when === 'before it is asked') add();
    const [k] = askAhead(b, 'q');
    if (when === 'while the worker has it') add();
    await b.pump();
    if (when === 'once it is kept') {
      assert.equal(stats(b.H).entries, 2);
      add();
    } else {
      assert.equal(b.workers[0].ended, true, when);
      assert.equal(stats(b.H).queued, 1, when);
      b.clock.now += 1000;
      while (b.runIdle()) {}
    }
    const cold = await makeHost();
    cold.salt.now = b.salt.now;
    cold.salt.left = left;
    assert.deepEqual(glyphOf(b.H, k, 0), glyphOf(cold.H, keysOf(cold.H, 'q')[0], 0), when);
  }
});

test('a face of the page\'s own set otherwise in place, the same object in the same order: what the worker draws is not used', async () => {
  for (const when of ['before it is asked', 'while the worker has it', 'once it is kept']) {
    const b = await makeHost({ worker: {} });
    await b.H.faceAddAsync(3, 'https://example.com/a.woff2', 400);
    askAhead(b, 'A');
    await b.pump();
    assert.equal(stats(b.H).entries, 1);
    const fonts = [...b.win.document.fonts];
    assert.ok(fonts.length > 0);
    const set = () => { fonts[0].unicodeRange = 'U+0041'; b.salt.now = (l) => l.s === 'q' ? 'fallen back' : ''; };
    if (when === 'before it is asked') set();
    const [k] = askAhead(b, 'q');
    if (when === 'while the worker has it') set();
    await b.pump();
    if (when === 'once it is kept') {
      assert.equal(stats(b.H).entries, 2);
      set();
    }
    assert.deepEqual([...b.win.document.fonts], fonts);
    const cold = await makeHost();
    cold.salt.now = b.salt.now;
    assert.deepEqual(glyphOf(b.H, k, 0), glyphOf(cold.H, keysOf(cold.H, 'q')[0], 0), when);
  }
});

test('a face added between two glyphs shown in one callback, or two frames: the second is not the worker\'s', async () => {
  for (const how of ['one callback', 'two frames']) {
    const cold = await makeHost(), b = await makeHost({ worker: {} });
    const now = (l) => l.s === 'q' ? 'theirs' : '', left = (s) => s === 'q' ? 4 : 1;
    const keysC = keysOf(cold.H, 'Aq');
    const wantA = glyphOf(cold.H, keysC[0], 0);
    Object.assign(cold.salt, { now, left });
    const wantQ = glyphOf(cold.H, keysC[1], 40);
    const [a, q] = askAhead(b, 'Aq');
    await b.pump();
    assert.equal(stats(b.H).entries, 2);
    const add = () => { b.win.document.fonts.add({ family: 'mbface0' }); Object.assign(b.salt, { now, left }); };
    const got = [];
    b.resetCounts();
    if (how === 'one callback') {
      got.push(glyphOf(b.H, a, 0));
      add();
      got.push(glyphOf(b.H, q, 40));
    } else {
      let next = () => got.push(glyphOf(b.H, a, 0));
      b.setOnFrame(() => next());
      b.H.requestFrame();
      b.runRaf();
      add();
      next = () => got.push(glyphOf(b.H, q, 40));
      b.H.requestFrame();
      b.runRaf();
    }
    assert.equal(b.counts.fillText, 1, how);
    assert.deepEqual(got, [wantA, wantQ], how);
  }
});

test('the page\'s faces are looked at once in a frame, however many glyphs it takes', async () => {
  const b = await makeHost({ worker: {} });
  const keys = askAhead(b, 'ABCDEF');
  await b.pump();
  assert.equal(stats(b.H).entries, 6);
  let looked = 0;
  const fonts = b.win.document.fonts, each = fonts[Symbol.iterator].bind(fonts);
  fonts[Symbol.iterator] = () => { looked++; return each(); };
  b.setOnFrame(() => { looked = 0; for (const k of keys) b.H.glyph(k, new Float64Array(8)); assert.equal(looked, 1); looked = -1; });
  b.H.requestFrame();
  b.runRaf();
  assert.equal(looked, -1);
  assert.equal(stats(b.H).entries, 0);
});

test('what a face may have one of and not the next is drawn here, never by the worker: another face\'s there would not be seen', async () => {
  // (drawn otherwise there, in the same bounds)
  const own = 'a\u4E2D\u3042\uFF0C\uD55C', here = '\u015f\u00e9\u0634\u2026\u3400\u2500\u{1F600}';
  const cold = await makeHost(), b = await makeHost({ worker: { salt: (l) => here.includes(l.s) ? 'other' : '' } });
  const keysC = keysOf(cold.H, own + here), keys = askAhead(b, own + here);
  await b.pump();
  assert.equal(b.workers[0].counts.fillText, 5 + 5, 'its own, and one of each kind');
  assert.equal(stats(b.H).entries, 5);
  assert.equal(stats(b.H).queued, 7);
  b.clock.now += 1000;
  while (b.runIdle()) {}
  assert.equal(stats(b.H).entries, 12);
  assert.deepEqual(keys.map((k, i) => glyphOf(b.H, k, 40 * i)), keysC.map((k, i) => glyphOf(cold.H, k, 40 * i)));
});

test('the atlas\'s generation moved on with the first message out: asked again, all kept, and nothing sent round and round', async () => {
  const b = await makeHost({ worker: {} });
  const q = keysOf(b.H, 'q')[0];
  b.H.glyph(q, new Float64Array(8));
  askAhead(b, 'abc');
  b.setLost(true);
  assert.equal(b.H.glyphPut(q, 0, 0), false, 'refused');
  b.setLost(false);
  // (asked again before the old answer is back, and after)
  askAhead(b, 'abc');
  await b.pump();
  askAhead(b, 'abcd');
  await b.pump();
  assert.equal(stats(b.H).entries, 4);
  assert.equal(stats(b.H).queued, 0);
  assert.ok(b.workers[0].counts.fillText < 20, `the worker drew ${b.workers[0].counts.fillText}`);
});

test('asked while another window is in place: waits, and is given to the worker as the page is', async (t) => {
  const at = '  let winActive = 0, winsOpen = 0;';
  if (!source.includes(at)) return t.skip('a minified build: no name to set');
  const b = await makeHost({ worker: {}, code: source.replace(at, `${at} globalThis.__winAt = (n) => { winActive = n; };`) });
  b.win.__winAt(1);
  askAhead(b, 'abc');
  assert.equal(b.workers.length, 0);
  assert.equal(stats(b.H).queued, 3);
  b.win.__winAt(0);
  b.runIdle();
  await b.pump();
  assert.equal(stats(b.H).entries, 3);
  assert.equal(b.workers[0].counts.fillText, 4);
});

test('the worker throwing over a later message ends it, and all it had is drawn here', async () => {
  const b = await makeHost({ worker: { boom: 'y' } });
  askAhead(b, 'abc');
  await b.pump();
  assert.equal(stats(b.H).entries, 3);
  askAhead(b, 'xyz');
  askAhead(b, 'uvw');
  await b.pump();
  assert.equal(b.workers[0].ended, true);
  assert.equal(stats(b.H).queued, 6);
  b.clock.now += 1000;
  while (b.runIdle()) {}
  assert.equal(stats(b.H).entries, 9);
  assert.equal(b.workers.length, 1, 'not begun again');
});

test('each picture kept holds its own memory alone, and what is with the worker is bounded in bytes too', async () => {
  const b = await makeHost({ worker: {} });
  const made = [];
  b.win.ImageData = class extends TestImageData { constructor(...a) { super(...a); made.push(this); } };
  askAhead(b, 'abc');
  await b.pump();
  assert.ok(made.length >= 3);
  for (const img of made) assert.equal(img.data.buffer.byteLength, img.width * img.height * 4);
  // 400 px glyphs, a megabyte each at most: one a message, and no more than 8 MB of them out at once
  const big = await makeHost({ worker: {} });
  const keys = keysOf(big.H, 'abcdefghijklmnopqrstuvwxyz', 200);
  big.H.glyphsAhead(Int32Array.from(keys), keys.length);
  const out = big.workers[0].inbox.filter((m) => m.glyphs);
  assert.ok(out.every((m) => m.glyphs.length === 1), JSON.stringify(out.map((m) => m.glyphs.length)));
  assert.ok(out.length <= 9 && out.length > 4, `${out.length} out`);
  await big.pump();
  assert.equal(stats(big.H).queued, 0, 'the rest as those come back');
});

test('a kind of glyph the worker draws otherwise is drawn here', async () => {
  const text = '\u4E2D\u6587Ag';
  const cold = await makeHost(), b = await makeHost({ worker: { salt: (l) => l.s.charCodeAt(0) >= 0x2000 ? 'other' : '' } });
  const keysC = keysOf(cold.H, text), keys = askAhead(b, text);
  await b.pump();
  assert.equal(stats(b.H).entries, 2, 'the Latin ones kept');
  assert.equal(stats(b.H).queued, 2, 'the Han ones wait to be drawn here');
  b.clock.now += 1000;
  while (b.runIdle()) {}
  assert.equal(stats(b.H).entries, 4);
  assert.deepEqual(keys.map((k, i) => glyphOf(b.H, k, 40 * i)), keysC.map((k, i) => glyphOf(cold.H, k, 40 * i)));
});

test('what the worker drew before text, the scale or a face changed is dropped', async () => {
  const change = {
    dpr: (b) => { b.win.devicePixelRatio = 3; b.H.requestFrame(); b.runRaf(); },
    face: (b) => b.H.faceClear(3),
    stop: (b) => b.H.stop(),
  };
  for (const [why, does] of Object.entries(change)) {
    const b = await makeHost({ worker: {} });
    await b.H.faceAddAsync(3, 'https://example.com/a.woff2', 400);
    askAhead(b, 'abc');
    await b.pump({ hold: true });
    assert.ok(b.workers[0].outbox.length > 0);
    does(b);
    await b.pump();
    assert.equal(stats(b.H).entries, 0, why);
    assert.equal(b.workers[0].ended, why === 'stop', why);
    if (why === 'stop') continue;
    // asked again: drawn as things are now
    const keys = askAhead(b, 'abc');
    await b.pump();
    assert.equal(stats(b.H).entries, 3, why);
    const cold = await makeHost({ dpr: b.win.devicePixelRatio });
    const sc = b.win.devicePixelRatio;
    assert.deepEqual(keys.map((k, i) => glyphOf(b.H, k, 40 * i, sc)), keysOf(cold.H, 'abc').map((k, i) => glyphOf(cold.H, k, 40 * i, sc)), why);
  }
});

test('a glyph shown while the worker has it is drawn at once, and the worker\'s let go', async () => {
  const b = await makeHost({ worker: {} });
  const [k] = askAhead(b, 'a');
  b.resetCounts();
  glyphOf(b.H, k, 0);
  assert.equal(b.counts.fillText, 1);
  await b.pump();
  assert.equal(stats(b.H).entries, 0);
});

test('no worker to be had, one that fails, or a face not made here: drawn here in idle time as before', async () => {
  const cases = {
    refused: { worker: { refused: true } },
    'no face': { worker: { noFace: true }, face: true },
    error: { worker: {}, does: (b) => b.workers[0].onerror({ preventDefault() {} }) },
    'a stylesheet\'s face': { worker: {}, before: (b) => b.win.document.fonts.add({ family: 'theirs' }) },
  };
  for (const [why, { worker, face, before, does }] of Object.entries(cases)) {
    const b = await makeHost({ worker });
    if (face) await b.H.faceAddAsync(3, 'https://example.com/a.woff2', 400);
    if (before) before(b);
    askAhead(b, 'abc');
    if (does) does(b);
    await b.pump();
    for (const w of b.workers) assert.equal(w.ended, true, why);
    assert.equal(stats(b.H).queued, 3, why);
    b.clock.now += 1000;
    while (b.runIdle()) {}
    assert.equal(stats(b.H).entries, 3, why);
  }
});

test('what was let go of still counts till the worker has answered it: no more than 8 MB out through any number of changes', async () => {
  const b = await makeHost({ worker: {} });
  const text = 'abcdefghijklmnopqrstuvwxyz';
  const q = keysOf(b.H, 'q')[0];
  const out = () => b.workers[0].inbox.filter((m) => m.glyphs).length;
  let first = 0;
  for (let i = 0; i < 6; i++) {
    const keys = keysOf(b.H, text, 200);
    b.H.glyphsAhead(Int32Array.from(keys), keys.length);
    if (i === 0) first = out();
    assert.equal(out(), first, `a megabyte each: ${out()} out after ${i} changes`);
    b.H.glyph(q, new Float64Array(8));
    b.setLost(true);
    assert.equal(b.H.glyphPut(q, 0, 0), false);
    b.setLost(false);
  }
  assert.ok(first > 4 && first <= 9, `${first}`);
  // answered: room again
  const keys = keysOf(b.H, text, 200);
  b.H.glyphsAhead(Int32Array.from(keys), keys.length);
  await b.pump();
  assert.equal(stats(b.H).queued, 0);
  assert.ok(stats(b.H).entries > 0);
});
