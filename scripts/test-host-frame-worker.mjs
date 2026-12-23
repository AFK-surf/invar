#!/usr/bin/env node
// Web host frames past Chrome on Android's 60 a second (pageFrame, surfaceOf): the frames asked of a worker and the
// canvas's control handed over there and nowhere else; the page's own frames wherever the worker does not answer; each
// frame drawn once; a finger's moves placed at each frame's own time.
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import test from 'node:test';
import vm from 'node:vm';
import { makeGl } from './test-host-present-lib.mjs';

const source = readFileSync(process.env.HOST_JS || new URL('../web/host.js', import.meta.url), 'utf8');
const PHONE = 'Mozilla/5.0 (Linux; Android 10; K) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/155.0.0.0 Mobile Safari/537.36';
const WEBVIEW = 'Mozilla/5.0 (Linux; Android 15; Pixel 9; wv) AppleWebKit/537.36 (KHTML, like Gecko) Version/4.0 Chrome/155.0.0.0 Mobile Safari/537.36';
const FIREFOX = 'Mozilla/5.0 (Android 15; Mobile; rv:150.0) Gecko/150.0 Firefox/150.0';
const DESKTOP = 'Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/155.0.0.0 Safari/537.36';

async function makeHost({ ua = PHONE, search = '', refused = false, noHandover = false, fixedSize = false, gpu } = {}) {
  const { gl } = makeGl(source);
  const element = () => ({
    style: {}, attributes: [], listeners: new Map(), setAttribute() {}, removeAttribute() {}, appendChild() {}, remove() {}, focus() {},
    addEventListener(name, f) { this.listeners.set(name, [...(this.listeners.get(name) || []), f]); },
    removeEventListener() {},
    dispatch(name, e) { for (const f of this.listeners.get(name) || []) f({ preventDefault() {}, ...e }); },
  });
  const surface = { ...element(), width: 0, height: 0, contexts: 0, getContext() { this.contexts++; return gl; } };
  class HTMLCanvasElement {}
  if (!noHandover) HTMLCanvasElement.prototype.transferControlToOffscreen = function () { this.handed = true; return surface; };
  const canvas = Object.assign(new HTMLCanvasElement(), element(), { contexts: 0, setPointerCapture() {},
    getContext() { this.contexts++; return gl; },
    getBoundingClientRect: () => ({ width: 300, height: 600, left: 0, top: 0 }) });
  let own = 1;
  Object.defineProperty(canvas, 'width', { configurable: !fixedSize, get: () => own,
    set(v) { if (canvas.handed) throw new Error('InvalidStateError'); own = v; } });
  Object.defineProperty(canvas, 'height', { configurable: true, get: () => own, set() {} });
  const document = { ...element(), title: '', body: element(), head: element(), documentElement: element(), fonts: new Set(),
    createElement: () => ({ ...element(), getContext: () => ({ measureText: () => ({ width: 8 }) }) }),
    getElementById: (id) => (id === 'c' ? canvas : element()) };
  const clock = { now: 1000 };
  let rafs = [], next = 1, timers = [];
  const workers = [], blobs = [], freed = [];
  const win = { ...element(), document, HTMLCanvasElement, navigator: { platform: 'Linux armv81', userAgent: ua, maxTouchPoints: 5, ...(gpu && { gpu }) },
    location: { search }, URLSearchParams, Intl, queueMicrotask, devicePixelRatio: 2,
    setTimeout(fn, ms) { timers.push({ id: next, fn, at: clock.now + ms }); return next++; }, clearTimeout(id) { timers = timers.filter((t) => t.id !== id); },
    performance: { now: () => clock.now, timeOrigin: 5000 },
    requestAnimationFrame(fn) { rafs.push({ id: next, fn }); return next++; },
    cancelAnimationFrame(id) { rafs = rafs.filter((r) => r.id !== id); },
    getComputedStyle: () => ({ backgroundColor: '' }),
    Blob: class { constructor(parts) { this.text = parts.join(''); } },
    URL: class extends URL { static createObjectURL(b) { blobs.push(b.text); return 'blob:' + (blobs.length - 1); } static revokeObjectURL() { freed.push(1); } },
    Worker: class {
      constructor(url) {
        if (refused) throw new Error('refused');
        this.src = blobs[Number(url.slice(5))]; this.asked = 0; this.ended = false;
        workers.push(this);
      }
      postMessage(n) { if (this.broken) throw new Error('DataCloneError'); this.asked++; this.ask = n; }
      terminate() { this.ended = true; }
    } };
  // (a window beside the page)
  const popup = Object.assign(element(), { getContext: () => gl, setPointerCapture() {}, getBoundingClientRect: () => ({ width: 200, height: 200, left: 50, top: 50 }) });
  win.open = () => {
    const doc = { ...element(), title: '', body: element(), head: element(), documentElement: element(), fonts: new Set(), visibilityState: 'visible', hasFocus: () => false,
      createElement: (tag) => (tag === 'canvas' ? popup : element()) };
    return { ...element(), document: doc, devicePixelRatio: 2, navigator: win.navigator, performance: win.performance, closed: false, screenX: 0, screenY: 0,
      innerWidth: 200, innerHeight: 200, setTimeout: () => 0, clearTimeout() {}, requestAnimationFrame: () => 1, cancelAnimationFrame() {}, getComputedStyle: win.getComputedStyle, focus() {}, close() {} };
  };
  win.window = win;
  vm.runInNewContext(source, win, { filename: 'host.js' });
  const H = win.__mbhost;
  const drawn = [], told = [], hooks = {};
  H.run('test', (...a) => drawn.push(a), (...a) => { told.push(a); if (hooks.onTold) hooks.onTold(); }, () => {}, () => {}, () => {});
  for (let i = 0; i < 20; i++) await Promise.resolve();
  await new Promise((r) => setImmediate(r));
  return Object.assign(hooks, { H, canvas, popup, surface, document, clock, drawn, told, workers, freed,
    rafs: () => rafs.length,
    wait(ms) { clock.now += ms; const due = timers.filter((t) => t.at <= clock.now); timers = timers.filter((t) => t.at > clock.now); for (const t of due) t.fn(); },
    turn() { const due = rafs; rafs = []; for (const r of due) r.fn(clock.now); },
    answer(ts = clock.now, ask = workers[0].ask) { const w = workers[0]; w.asked = 0; w.onmessage({ data: [ask, 5000 + ts] }); } });
}

test('Chrome on Android: the canvas handed over, and frames from a worker once it has answered', async () => {
  const b = await makeHost();
  assert.equal(b.canvas.contexts, 0);
  assert.equal(b.surface.contexts, 1, 'drawn through what was handed over');
  assert.deepEqual([b.surface.width, b.surface.height], [600, 1200]);
  assert.deepEqual([b.canvas.width, b.canvas.height], [600, 1200], 'the element says the size drawn at');
  assert.equal(b.workers.length, 1);
  // the first frame is asked of both: whichever comes first draws it, the other nothing
  assert.equal(b.workers[0].asked, 1);
  assert.equal(b.rafs(), 1);
  b.answer();
  assert.equal(b.drawn.length, 1);
  assert.equal(b.rafs(), 0, 'the page\'s own called off');
  b.H.requestFrame();
  b.H.requestFrame();
  assert.equal(b.workers[0].asked, 1, 'asked once a frame');
  assert.equal(b.rafs(), 0, 'and of the worker alone');
  b.answer();
  assert.equal(b.drawn.length, 2);
  b.answer();
  assert.equal(b.drawn.length, 2, 'nothing asked for, nothing drawn');
  // the page hidden and shown with a frame asked for: the page's own is asked for with the worker's
  b.H.requestFrame();
  assert.equal(b.rafs(), 0);
  const hidden = b.workers[0].ask;
  b.document.dispatch('visibilitychange');
  assert.equal(b.rafs(), 1);
  b.answer(b.clock.now, hidden);
  assert.equal(b.drawn.length, 2, 'an answer from before it was hidden draws nothing');
  b.turn();
  assert.equal(b.drawn.length, 3);
  b.H.requestFrame();
  assert.equal(b.rafs(), 1, 'nor is the worker relied on for it');
  b.answer();
  b.H.requestFrame();
  assert.equal(b.rafs(), 0);
  b.answer();
  // the page shown again: the worker has to answer anew before it is relied on
  b.document.dispatch('visibilitychange');
  b.H.requestFrame();
  assert.equal(b.rafs(), 1);
  b.turn();
  assert.equal(b.drawn.length, 6);
  b.answer();
  assert.equal(b.drawn.length, 6);
});

// A finger on the canvas of a host drawing by the worker's frames, and what the app is told of it.
async function finger() {
  const b = await makeHost();
  b.answer();
  const at = (t, y, more) => ({ pointerType: 'touch', pointerId: 3, clientX: 5, clientY: y, button: 0, timeStamp: t, target: b.canvas, ...more });
  b.say = (name, t, y, more) => b.canvas.dispatch(name, at(t, y, more));
  b.took = () => b.told.splice(0).map(([kind, , y]) => [kind, Math.round(y * 100) / 100]);
  b.say('pointerdown', 1000, 100);
  assert.deepEqual(b.took(), [[10, 100]]);
  return b;
}

test('a finger\'s moves are told by the worker\'s frames, each at its own time between the samples', async () => {
  const b = await finger();
  // the finger at 1 px a ms, sampled each 6 ms; the frames each 8
  let y = [];
  for (let ms = 0, sample = 6; ms <= 80; ms += 8) {
    for (; sample <= ms; sample += 6) b.say('pointerrawupdate', 1000 + sample, 100 + sample);
    if (ms === 0) continue;
    assert.equal(b.rafs(), 0, 'none of the page\'s own frames');
    b.clock.now = 1000 + ms;
    b.answer();
    const told = b.took();
    assert.ok(told.slice(0, -1).every(([k]) => k === 14) && told.every(([k], i) => i + 1 < told.length || k === 11), JSON.stringify(told));
    y.push(told.length ? told.at(-1)[1] : null);
  }
  assert.deepEqual(y.slice(2), [119, 127, 135, 143, 151, 159, 167, 175], 'evenly, 5 ms before each frame');
  // the browser's own word of the same moves says nothing more
  b.say('pointermove', 1081, 181);
  assert.deepEqual(b.took(), []);
});

test('a finger placed past its newest sample rests at that sample; lifted, all it did is told first', async () => {
  const b = await finger();
  b.say('pointerrawupdate', 1008, 108);
  b.say('pointerrawupdate', 1016, 116);
  b.answer(1024);
  assert.deepEqual(b.took(), [[14, 108], [14, 116], [11, 119]]);
  b.answer(1032);
  assert.deepEqual(b.took(), [[11, 116]]);
  b.workers[0].asked = 0;
  b.answer(1040);
  assert.deepEqual([b.took(), b.workers[0].asked], [[], 0], 'and nothing more is asked for it');
  b.say('pointerrawupdate', 1044, 130);
  b.say('pointerrawupdate', 1048, 140, { getCoalescedEvents: () => [{ clientX: 5, clientY: 135, timeStamp: 1046 }, { clientX: 5, clientY: 140, timeStamp: 1048 }] });
  b.say('pointerup', 1049, 141);
  assert.deepEqual(b.took(), [[14, 130], [14, 135], [11, 140], [12, 141]]);
  b.answer(1056);
  assert.deepEqual(b.took(), []);
});

test('another finger down leaves the first where its newest sample was', async () => {
  const b = await finger();
  b.say('pointerrawupdate', 1008, 108);
  b.say('pointerrawupdate', 1016, 116);
  b.answer(1024);
  assert.deepEqual(b.took().at(-1), [11, 119]);
  b.say('pointerdown', 1026, 300, { pointerId: 4 });
  assert.deepEqual(b.took(), [[10, 300]]);
  b.answer(1032);
  assert.deepEqual(b.took(), [[11, 116]]);
  b.say('pointerrawupdate', 1034, 120);
  b.say('pointerdown', 1035, 400, { pointerId: 5 });
  assert.deepEqual(b.took(), [[11, 120], [10, 400]], 'what it did before is told before');
});

test('the app ending itself by a move is told no more, and nothing is asked of the worker let go', async () => {
  const b = await finger();
  b.say('pointerrawupdate', 1008, 108);
  b.say('pointerrawupdate', 1016, 116);
  b.H.requestFrame();
  b.onTold = () => b.H.stop();
  b.answer(1024);
  assert.deepEqual(b.took(), [[14, 108]]);
  assert.equal(b.drawn.length, 1);
});

for (const name of ['pointerup', 'pointerdown', 'pointercancel']) {
  test(`the app ending itself by the moves told before a ${name} is not told of that`, async () => {
    const b = await finger();
    b.say('pointerrawupdate', 1008, 108);
    b.onTold = () => b.H.stop();
    b.say(name, 1010, 110, name === 'pointerdown' ? { pointerId: 4 } : {});
    assert.deepEqual(b.took(), [[11, 108]]);
  });
}

test('the worker failing brings a finger placed past its newest sample back to it', async () => {
  const b = await finger();
  b.say('pointerrawupdate', 1008, 108);
  b.say('pointerrawupdate', 1016, 116);
  b.answer(1024);
  b.took();
  b.workers[0].onerror({});
  assert.deepEqual(b.took(), [[11, 116]]);
});

test('moves are told in the order of their times: two fingers\' together, one\'s with times that go back or stand', async () => {
  const b = await finger();
  b.say('pointerdown', 1001, 300, { pointerId: 4 });
  b.took();
  const times = [];
  b.onTold = () => times.push(b.H.eventTime());
  b.say('pointerrawupdate', 1008, 108);
  b.say('pointerrawupdate', 1016, 116);
  b.say('pointerrawupdate', 1004, 304, { pointerId: 4 });
  b.say('pointerrawupdate', 1012, 312, { pointerId: 4 });
  b.answer(1023);
  assert.deepEqual(b.took().map(([k, y]) => [k, Math.round(y)]), [[14, 304], [14, 108], [14, 312], [14, 116], [11, 316], [11, 118]]);
  assert.deepEqual(times, [...times].sort((p, q) => p - q));
  times.length = 0;
  b.say('pointerrawupdate', 1030, 130);
  b.say('pointerrawupdate', 1026, 134);
  b.say('pointerrawupdate', 1026, 137);
  b.say('pointerup', 1031, 137);
  assert.deepEqual(b.took().filter(([, y]) => y < 200), [[14, 130], [14, 134], [11, 137], [12, 137]]);
  assert.deepEqual(times, [...times].sort((p, q) => p - q));
  times.length = 0;
  b.say('pointerdown', 1100, 100);
  b.say('pointerrawupdate', 1130, 130);
  b.say('pointerrawupdate', 1130, 132);
  b.say('pointerup', 1130, 132);
  assert.deepEqual(b.took().map(([k]) => k), [10, 14, 11, 12]);
  assert.deepEqual(times, [...times].sort((p, q) => p - q), 'nor is its lifting before its moves');
  times.length = 0;
  b.say('pointerdown', 1200, 100);
  b.say('pointerdown', 1220, 300, { pointerId: 4 });
  b.say('pointerrawupdate', 1216, 116);
  b.answer(1228);
  assert.deepEqual(b.took(), [[10, 100], [10, 300], [11, 116]]);
  assert.deepEqual(times, [...times].sort((p, q) => p - q), 'nor a move told late before another finger\'s press');
});

test('a canvas whose size cannot be made to say another\'s is not handed over', async () => {
  const b = await makeHost({ fixedSize: true });
  assert.deepEqual([b.canvas.handed, b.canvas.contexts], [undefined, 1]);
  b.answer();
  assert.equal(b.drawn.length, 1);
});

test('a press in a window beside the page leaves the page\'s finger to the page\'s frames', async () => {
  const b = await finger();
  const wid = b.H.windows(1, 0, JSON.stringify({ w: 200, h: 200 }));
  assert.ok(wid > 0, 'opened');
  b.told.length = 0;
  b.say('pointerrawupdate', 1008, 108);
  b.say('pointerrawupdate', 1016, 116);
  for (const [name, y] of [['pointerdown', 90], ['pointermove', 95], ['pointerup', 95]]) {
    b.popup.dispatch(name, { pointerType: 'touch', pointerId: 3, clientX: 60, clientY: y, button: 0, timeStamp: 1017, target: b.popup });
  }
  assert.deepEqual(b.took(), [[10, 40], [11, 45], [12, 45]], 'its own alone, at its own places');
  b.answer(1024);
  assert.deepEqual(b.took(), [[14, 108], [14, 116], [11, 119]]);
});

test('the worker\'s late answer to an ask the page has met draws nothing of the next', async () => {
  const b = await makeHost();
  const met = b.workers[0].ask;
  b.turn();
  assert.equal(b.drawn.length, 1);
  b.H.requestFrame();
  b.answer(b.clock.now, met);
  assert.equal(b.drawn.length, 1);
  b.answer(b.clock.now + 8);
  assert.equal(b.drawn.length, 2);
});

test('no samples said as they happen, or the worker gone: the browser\'s own moves', async () => {
  const b = await finger();
  b.say('pointermove', 1008, 108);
  assert.deepEqual(b.took(), [[11, 108]]);
  b.say('pointerrawupdate', 1016, 116);
  b.workers[0].onerror({});
  assert.deepEqual(b.took(), [[11, 116]]);
  b.say('pointerrawupdate', 1024, 124);
  assert.deepEqual(b.took(), []);
  b.say('pointermove', 1024, 124);
  assert.deepEqual(b.took(), [[11, 124]]);
});

test('a worker that fails gives its frame to the page', async () => {
  const b = await makeHost();
  b.answer();
  b.H.requestFrame();
  assert.equal(b.rafs(), 0);
  b.workers[0].onerror({});
  assert.equal(b.workers[0].ended, true);
  assert.equal(b.rafs(), 1);
  b.document.dispatch('visibilitychange');
  assert.equal(b.rafs(), 1);
  b.turn();
  assert.equal(b.drawn.length, 2);
  b.H.requestFrame();
  assert.equal(b.rafs(), 1);
  const refused = await makeHost({ refused: true });
  assert.equal(refused.freed.length, 1);
  refused.turn();
  assert.equal(refused.drawn.length, 1);
});

test('a worker gone quiet, or that cannot be asked, stops nothing', async () => {
  const b = await makeHost();
  b.answer();
  b.H.requestFrame();
  b.wait(100);
  b.answer();
  b.H.requestFrame();
  b.wait(60);
  assert.equal(b.rafs(), 0, 'an ask met in time, and one new');
  b.wait(89);
  assert.equal(b.rafs(), 0);
  b.wait(1);
  assert.equal(b.rafs(), 1, '150 ms from its own asking');
  b.turn();
  assert.equal(b.drawn.length, 3);
  b.H.requestFrame();
  assert.equal(b.rafs(), 1, 'the page asked too from then on');
  b.answer();
  b.H.requestFrame();
  assert.equal(b.rafs(), 0, 'until it answers');
  b.answer();
  b.workers[0].broken = true;
  b.H.requestFrame();
  assert.deepEqual([b.workers[0].ended, b.rafs()], [true, 1]);
  b.turn();
  assert.equal(b.drawn.length, 6);
});

test('fingers are let go of as the page is hidden, and by a new press of the same pointer', async () => {
  const b = await finger();
  b.say('pointerrawupdate', 1008, 108);
  b.document.visibilityState = 'hidden';
  b.document.dispatch('visibilitychange');
  assert.deepEqual(b.took(), [[11, 108]]);
  b.say('pointermove', 1010, 110);
  assert.deepEqual(b.took(), [[11, 110]], 'the browser\'s own word is heard again');
  b.say('pointerrawupdate', 1016, 116);
  b.say('pointerdown', 1100, 50);
  assert.deepEqual(b.took(), [[11, 116], [10, 50]]);
  b.answer(1108);
  assert.deepEqual(b.took(), [], 'nothing of the press before');
  b.say('pointermove', 1110, 60);
  assert.deepEqual(b.took(), [[11, 60]]);
});

test('a stopped host ends the worker and draws nothing it answers after', async () => {
  const b = await makeHost();
  b.answer();
  b.H.requestFrame();
  b.H.stop();
  assert.equal(b.workers[0].ended, true);
  b.document.dispatch('visibilitychange');
  assert.equal(b.rafs(), 0);
  b.answer();
  assert.equal(b.drawn.length, 1);
});

test('a context lost is heard on what was handed over', async () => {
  const b = await makeHost();
  assert.equal(b.surface.listeners.has('webglcontextlost'), true);
  assert.equal(b.canvas.listeners.has('webglcontextlost'), false);
  let kept = 0;
  b.surface.dispatch('webglcontextlost', { preventDefault() { kept++; } });
  assert.equal(kept, 1);
});

test('WebGPU given up for WebGL 2 on the same canvas: a context lost is heard on what was handed over, and drawn again', async () => {
  const b = await makeHost({ search: '?INVAR_WEB_BACKEND=webgpu&INVAR_FRAME_WORKER=1', ua: DESKTOP,
    gpu: { requestAdapter: async () => { await new Promise((r) => setImmediate(r)); return null; }, getPreferredCanvasFormat: () => 'bgra8unorm' } });
  assert.equal((await b.H.ready).backend, 'webgl2');
  await new Promise((r) => setImmediate(r));
  assert.equal(b.surface.contexts, 1);
  b.turn();
  const n = b.drawn.length;
  let kept = 0;
  b.surface.dispatch('webglcontextlost', { preventDefault() { kept++; } });
  assert.equal(kept, 1);
  b.surface.dispatch('webglcontextrestored', {});
  b.answer();
  assert.equal(b.drawn.length, n + 1);
});

for (const [name, ua] of [['Edge', PHONE + ' EdgA/155.0.0.0'], ['Opera', PHONE + ' OPR/90.0.0.0'],
  ['Samsung Internet', PHONE.replace('Chrome/', 'SamsungBrowser/30.0 Chrome/')]]) {
  test(`${name} on Android: as Chrome`, async () => {
    const b = await makeHost({ ua });
    assert.deepEqual([b.surface.contexts, b.workers.length], [1, 1]);
  });
}

for (const [what, opts] of [['a desktop', { ua: DESKTOP }], ['a WebView', { ua: WEBVIEW }], ['Firefox', { ua: FIREFOX }],
  ['INVAR_FRAME_WORKER=0', { search: '?INVAR_FRAME_WORKER=0' }], ['a browser with no handing over', { noHandover: true }]]) {
  test(`${what}: the element itself, and the page's own frames`, async () => {
    const b = await makeHost(opts);
    assert.equal(b.canvas.handed, undefined);
    assert.equal(b.canvas.contexts, 1);
    assert.equal(b.canvas.listeners.has('webglcontextlost'), true);
    assert.equal(b.workers.length, 0);
    assert.equal(b.rafs(), 1);
    b.turn();
    assert.equal(b.drawn.length, 1);
  });
}

test('the worker answers one frame an ask, the next of the display\'s, and rests when asked for no more', async () => {
  const b = await makeHost();
  let turns = [], said = [];
  const self = { performance: { timeOrigin: 7000 }, postMessage: (m) => said.push(m), requestAnimationFrame: (f) => turns.push(f) };
  vm.runInNewContext(b.workers[0].src, self);
  const turn = (ts) => { const due = turns; turns = []; for (const f of due) f(ts); };
  self.onmessage({ data: 1 });
  turn(8);
  assert.equal(JSON.stringify(said), JSON.stringify([[1, 7008]]));
  self.onmessage({ data: 2 });
  assert.equal(turns.length, 1, 'its turns run on: none asked for twice');
  turn(16);
  assert.equal(JSON.stringify(said), JSON.stringify([[1, 7008], [2, 7016]]));
  let ran = 0;
  while (turns.length && ran < 100) { ran++; turn(24); }
  assert.equal(said.length, 2);
  assert.ok(ran > 1 && ran < 30, `rests after ${ran} turns`);
  self.onmessage({ data: 3 });
  turn(400);
  assert.equal(JSON.stringify(said.at(-1)), "[3,7400]");
});
