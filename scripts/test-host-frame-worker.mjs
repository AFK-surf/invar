#!/usr/bin/env node
// Web host frames past Chrome on Android's 60 a second (pageFrame, surfaceOf): the frames asked of a worker and the
// canvas's control handed over there and nowhere else; the page's own frames wherever the worker does not answer; each
// frame drawn once and told its display frame's time; a finger's moves placed at each frame's own time.
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import test from 'node:test';
import vm from 'node:vm';
import { makeGl } from './test-host-present-lib.mjs';

const source = readFileSync(process.env.HOST_JS || new URL('../web/host.js', import.meta.url), 'utf8');
const PHONE = 'Mozilla/5.0 (Linux; Android 10; K) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/155.0.0.0 Mobile Safari/537.36';
const WEBVIEW = 'Mozilla/5.0 (Linux; Android 15; Pixel 9; wv) AppleWebKit/537.36 (KHTML, like Gecko) Version/4.0 Chrome/155.0.0.0 Mobile Safari/537.36';
const FIREFOX = 'Mozilla/5.0 (Android 15; Mobile; rv:150.0) Gecko/150.0 Firefox/150.0';
const IPHONE = 'Mozilla/5.0 (iPhone; CPU iPhone OS 18_7 like Mac OS X) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Mobile/15E148 Safari/604.1';
const DESKTOP = 'Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/155.0.0.0 Safari/537.36';

async function makeHost({ ua = PHONE, search = '', refused = false, noHandover = false, fixedSize = false, gpu, coalesced = true } = {}) {
  const { gl } = makeGl(source);
  const element = () => ({
    style: {}, attributes: [], listeners: new Map(), listenerOpts: new Map(), setAttribute() {}, removeAttribute() {}, appendChild() {}, remove() {}, focus() {},
    addEventListener(name, f, opts) {
      this.listeners.set(name, [...(this.listeners.get(name) || []), f]);
      this.listenerOpts.set(name, [...(this.listenerOpts.get(name) || []), opts]);
    },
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
  let rafs = [], next = 1, timers = [], beside = [];
  const workers = [], blobs = [], freed = [], hooks = {};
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
      postMessage(n) { if (this.broken) throw new Error('DataCloneError'); this.asked++; this.ask = n[0]; if (hooks.onAsk) hooks.onAsk(n); }
      terminate() { this.ended = true; }
    } };
  // (a window beside the page)
  const popup = Object.assign(element(), { getContext: () => gl, setPointerCapture() {}, getBoundingClientRect: () => ({ width: 200, height: 200, left: 50, top: 50 }) });
  win.open = () => {
    const doc = { ...element(), title: '', body: element(), head: element(), documentElement: element(), fonts: new Set(), visibilityState: 'visible', hasFocus: () => false,
      createElement: (tag) => (tag === 'canvas' ? popup : element()) };
    return { ...element(), document: doc, devicePixelRatio: 2, navigator: win.navigator, performance: { now: () => clock.now - 300, timeOrigin: 5300 }, closed: false, screenX: 0, screenY: 0,
      innerWidth: 200, innerHeight: 200, setTimeout: () => 0, clearTimeout() {}, requestAnimationFrame: (f) => beside.push(f), cancelAnimationFrame() {}, getComputedStyle: win.getComputedStyle, focus() {}, close() {} };
  };
  win.PointerEvent = class {};
  if (coalesced) win.PointerEvent.prototype.getCoalescedEvents = () => [];
  win.window = win;
  vm.runInNewContext(source, win, { filename: 'host.js' });
  const H = win.__mbhost;
  const drawn = [], told = [];
  H.run('test', (...a) => { drawn.push(a); if (hooks.onDrawn) hooks.onDrawn(); }, (...a) => { told.push(a); if (hooks.onTold) hooks.onTold(); }, () => {}, () => {}, () => {});
  for (let i = 0; i < 20; i++) await Promise.resolve();
  await new Promise((r) => setImmediate(r));
  return Object.assign(hooks, { H, win, canvas, popup, surface, document, clock, drawn, told, workers, freed,
    rafs: () => rafs.length,
    beats: () => timers.filter((t) => String(t.fn).includes('holdBeat')).length,
    wait(ms) { clock.now += ms; const due = timers.filter((t) => t.at <= clock.now); timers = timers.filter((t) => t.at > clock.now); for (const t of due) t.fn(); },
    turn(ts = clock.now) { const due = rafs; rafs = []; for (const r of due) r.fn(ts); },
    // (the window beside the page's own display frame, on its own clock: 300 ms behind the page's)
    turnBeside(ts) { const due = beside; beside = []; for (const f of due) f(ts - 300); },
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

test('a frame\'s time is its display frame\'s, however late in it it is built', async () => {
  for (const ua of [PHONE, DESKTOP]) {
    const b = await makeHost({ ua });
    // the display's next frame at `ts`, built `late` ms into it
    const frame = (ts, late) => {
      b.H.requestFrame();
      b.clock.now = ts + late;
      if (b.workers.length) b.answer(ts); else b.turn(ts);
      return b.drawn.at(-1)[3];
    };
    assert.deepEqual([[1100, 1], [1108, 6], [1116, 0], [1124, 7.5], [1132, 2]].map((f) => frame(...f)),
      [1100, 1108, 1116, 1124, 1132], 'even steps for even frames');
    // read off the clock between frames (a motion set out): no frame's time is before it
    b.clock.now = 1141;
    assert.equal(b.H.now(), 1141);
    assert.equal(frame(1140, 4), 1141);
    assert.equal(frame(1148, 4), 1148, 'and the next is its own again');
    // a time no later than the last frame's, one of long ago or one to come: the clock's own
    assert.equal(frame(1148, 5), 1153);
    assert.equal(frame(1160, 90), 1250);
    assert.equal(frame(1260, -4), 1256);
  }
});

test('a frame waited for (a spinner\'s) is its display frame\'s too, the first at or past its time, in the page and beside it', async () => {
  for (const beside of [false, true]) {
    const b = await makeHost({ ua: DESKTOP });
    b.turn();
    const turn = (ts, late) => { b.clock.now = ts + late; if (beside) b.turnBeside(ts); else b.turn(ts); };
    if (beside) assert.ok(b.H.windows(1, 0, JSON.stringify({ w: 200, h: 200 })) > 0, 'opened');
    else b.H.requestFrame();
    b.onDrawn = () => b.H.wakeAfter(20);
    b.drawn.length = 0;
    turn(1100, 5);
    const at = () => b.drawn.map((d) => d[3]);
    assert.deepEqual(at(), [1100]);
    b.wait(0);
    b.wait(5);
    turn(1112, 6);
    // (come to past the time waited for, drawn for one before it)
    turn(1116, 6);
    assert.deepEqual(at(), [1100], 'not a frame before what is waited for, however late');
    turn(1124, 6);
    assert.deepEqual(at(), [1100, 1124]);
    b.wait(5);
    turn(1144, 3);
    assert.deepEqual(at(), [1100, 1124, 1144]);
  }
});

test('a finger let go is never told as after the frame that glides on from it', async () => {
  const b = await finger();
  b.H.requestFrame();
  b.say('pointerup', 1010, 110);
  b.clock.now = 1013;
  b.answer(1008);
  assert.equal(b.drawn.at(-1)[3], 1010);
  b.H.requestFrame();
  b.clock.now = 1022;
  b.answer(1016);
  assert.equal(b.drawn.at(-1)[3], 1016);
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

test('a finger going one way is never told a place behind the last, however seldom it is sampled', async () => {
  for (const every of [1000 / 60, 1000 / 90, 1000 / 120, 1000 / 240]) for (const phase of [0.5, 2, 4, 6, 8]) for (const late of [0, 6]) {
    const b = await finger();
    // (1 px a ms, the frames a 120 Hz display's; every third sample told `late` after it was taken)
    let i = 0, y = 100, stuck = 0;
    for (let k = 1; k <= 40; k++) {
      const ms = k * 1000 / 120;
      for (;; i++) {
        const at = phase + i * every;
        if (at + (i % 3 === 2 ? late : 0) > ms) break;
        b.say('pointerrawupdate', 1000 + at, 100 + at);
      }
      b.answer(1000 + ms);
      const told = b.took().map(([, v]) => v), what = `${every.toFixed(1)} ms, phase ${phase}, late ${late}, frame ${k}`;
      for (const v of told) {
        assert.ok(v >= y - 0.02, `${what}: from ${y} back to ${v}`);
        y = v;
      }
      stuck = told.length ? 0 : stuck + 1;
      if (k > 4) assert.ok(stuck <= 1 && Math.abs(y - (100 + ms - 5)) <= (late ? 12 : 4), `${what}: told ${y}`);
    }
  }
});

test('a finger with a sample missed waits for the next, come and not yet due, where it is', async () => {
  const b = await finger();
  b.say('pointerrawupdate', 1008, 108);
  b.say('pointerrawupdate', 1016, 116);
  b.answer(1028);
  assert.deepEqual(b.took().at(-1), [11, 120]);
  b.say('pointerrawupdate', 1041, 141);
  b.answer(1044);
  assert.deepEqual(b.took(), []);
  b.answer(1052);
  assert.deepEqual(b.took(), [[11, 141]]);
});

test('a sample come late, just after the one before it, does not bring the finger back', async () => {
  const b = await finger();
  b.say('pointerrawupdate', 1008, 108);
  b.say('pointerrawupdate', 1016, 116);
  b.answer(1028);
  assert.deepEqual(b.took().at(-1), [11, 120]);
  b.say('pointerrawupdate', 1017, 117);
  b.answer(1036);
  assert.deepEqual(b.took(), []);
  b.answer(1044);
  assert.deepEqual(b.took(), [], 'unheard of for 22 ms');
  b.answer(1048);
  assert.deepEqual(b.took(), [[11, 117]], 'and for 26: at rest');
});

test('a finger placed past its newest sample rests at that sample; lifted, all it did is told first', async () => {
  const b = await finger();
  b.say('pointerrawupdate', 1008, 108);
  b.say('pointerrawupdate', 1016, 116);
  b.answer(1024);
  assert.deepEqual(b.took(), [[14, 108], [14, 116], [11, 119]]);
  // (4 ms past it is as far as it goes: it waits there till no sample can still be on its way)
  b.answer(1032);
  assert.deepEqual(b.took(), [[11, 120]]);
  b.answer(1040);
  assert.deepEqual([b.took(), b.workers[0].asked > 0], [[], true]);
  b.answer(1048);
  assert.deepEqual(b.took(), [[11, 116]]);
  b.workers[0].asked = 0;
  b.answer(1056);
  assert.deepEqual([b.took(), b.workers[0].asked], [[], 0], 'and nothing more is asked for it');
  b.say('pointerrawupdate', 1060, 130);
  b.say('pointerrawupdate', 1064, 140, { getCoalescedEvents: () => [{ clientX: 5, clientY: 135, timeStamp: 1062 }, { clientX: 5, clientY: 140, timeStamp: 1064 }] });
  b.say('pointerup', 1065, 141);
  assert.deepEqual(b.took(), [[14, 130], [14, 135], [11, 140], [12, 141]]);
  b.answer(1072);
  assert.deepEqual(b.took(), []);
});

test('a press that stops near where it came down is told no further than the frame of its last sample put it', async () => {
  const b = await finger();
  b.say('pointerrawupdate', 1008, 102);
  b.say('pointerrawupdate', 1016, 107);
  b.answer(1022);
  assert.deepEqual(b.took(), [[14, 102], [14, 107], [11, 107.63]]);
  const told = [];
  for (const ts of [1030, 1038, 1046, 1054]) {
    b.answer(ts);
    told.push(b.took());
  }
  assert.deepEqual(told, [[], [], [[11, 107]], []], 'under the 8 points a drag begins at throughout');
});

test('a finger gone one way is told no further the other way, where it is still near where it came down', async () => {
  for (const across of [false, true]) {
    const b = await finger();
    // (from 5, 100: `far` the way it goes, `near` the other)
    const say = (t, far, near) => b.say('pointerrawupdate', t, 100 + (across ? near : far), { clientX: 5 + (across ? far : near) });
    const took = () => b.told.splice(0).map(([, x, y]) => [x - 5, y - 100].map((v) => Math.round(v * 100) / 100)).map(([x, y]) => (across ? [x, y] : [y, x]));
    say(1008, 10, 2);
    say(1016, 20, 7);
    b.answer(1022);
    assert.deepEqual(took(), [[10, 2], [20, 7], [21.25, 7.63]]);
    b.answer(1030);
    assert.deepEqual(took(), [[25, 7.63]], 'on the way it goes alone');
    b.answer(1038);
    assert.deepEqual(took(), []);
    b.answer(1046);
    assert.deepEqual(took(), [[20, 7]]);
  }
});

test('the thread just stuck, a finger is told nowhere past its newest sample till what it did meanwhile is in', async () => {
  const stuck = async () => {
    const b = await finger();
    b.clock.now = 1020;
    b.say('pointerrawupdate', 1008, 108);
    b.say('pointerrawupdate', 1016, 116);
    b.answer(1024);
    b.took();
    b.clock.now = 1700;
    return b;
  };
  // none comes: at rest where its newest sample was, the thread free a while (HOLD_WAKE_MS), no hold asking
  let b = await stuck();
  for (const at of [1700, 1716, 1796, 1870, 1946]) {
    b.clock.now = at;
    b.answer(at);
    assert.deepEqual([b.took(), b.workers[0].asked > 0], [[], true], `at ${at}`);
  }
  b.clock.now = 1954;
  b.answer(1954);
  assert.deepEqual(b.took(), [[11, 116]]);
  // one comes: told as it was made
  b = await stuck();
  b.answer(1700);
  b.say('pointerrawupdate', 1030, 160);
  b.clock.now = 1708;
  b.answer(1708);
  assert.deepEqual(b.took(), [[11, 160]]);
});

test('the thread just stuck, a sample from before what the finger was told is told at once, as of right after that', async () => {
  // (`told`: at rest at 1055, or placed past its newest sample; `gap`: how long the thread is stuck then)
  for (const rest of [true, false]) for (const gap of [160, 280, 700]) for (const y of [170, 104]) {
    const b = await finger();
    b.say('pointerrawupdate', 1019, 101);
    b.say('pointerrawupdate', 1027, 102);
    for (const at of rest ? [1036, 1044, 1052, 1060] : [1036]) { b.clock.now = at; b.answer(at); }
    const said = b.H.eventTime();
    const times = [];
    b.took();
    b.onTold = () => times.push(b.H.eventTime());
    b.clock.now = 1063 + gap;
    b.say('pointerrawupdate', rest ? 1054 : 1029, y);
    b.clock.now += 5;
    b.answer();
    const what = JSON.stringify([rest, gap, y, times]);
    assert.deepEqual(b.took(), [[11, y]], what);
    assert.ok(times[0] < 1056, `not as of the frame: ${what}`);
    assert.ok(said < 0 || times[0] >= said, what);
    // and nothing more of it but its being let go
    b.clock.now += 8;
    b.answer();
    b.say('pointerup', b.clock.now, 100);
    assert.deepEqual(b.took(), [[12, 100]], what);
  }
});

test('the thread just stuck, a sample come late is told though newer ones came with it, before them and before a let go', async () => {
  // (told up to 1027 or a little past it, then stuck; `gap`: for how long)
  const stuck = async (gap) => {
    const b = await finger();
    b.say('pointerrawupdate', 1019, 101);
    b.say('pointerrawupdate', 1027, 102);
    b.clock.now = 1036;
    b.answer(1036);
    b.took();
    b.clock.now = 1063 + gap;
    return b;
  };
  for (const gap of [160, 700]) {
    // far off and back: the frame, then the finger up
    let b = await stuck(gap);
    const times = [];
    b.onTold = () => times.push(b.H.eventTime());
    b.say('pointerrawupdate', 1029, 170);
    b.say('pointerrawupdate', 1060, 103);
    b.clock.now += 5;
    b.answer();
    assert.deepEqual(b.took().map(([, y]) => y).slice(0, 2), [170, 103], `a frame, ${gap}`);
    assert.deepEqual(times, [...times].sort((p, q) => p - q));
    b = await stuck(gap);
    b.say('pointerrawupdate', 1028, 170);
    b.say('pointerrawupdate', 1029, 103);
    b.say('pointerup', b.clock.now, 103);
    assert.deepEqual(b.took().map(([, y]) => y), [170, 103, 103], `let go, ${gap}`);
  }
  // the newer one but a hair after the last told: after the late one still, and the last to be told
  for (const up of [false, true]) {
    const b = await stuck(160);
    const said = b.H.eventTime();
    b.say('pointerrawupdate', 1062, 104);
    b.clock.now += 5;
    b.answer();
    b.took();
    const times = [];
    b.onTold = () => times.push(b.H.eventTime());
    b.say('pointerrawupdate', 1061, 170);
    b.say('pointerrawupdate', 1062.005, 103);
    if (up) b.say('pointerup', b.clock.now, 103); else { b.clock.now += 5; b.answer(); }
    const told = b.took();
    assert.deepEqual(told.slice(0, 2), [[14, 170], [11, 103]], JSON.stringify([up, said, told]));
    assert.deepEqual(times, [...times].sort((p, q) => p - q));
  }
  // never stuck: left out, as ever
  const b = await stuck(-26);
  b.say('pointerrawupdate', 1029, 170);
  b.say('pointerrawupdate', 1036, 103);
  b.clock.now += 8;
  b.answer();
  assert.ok(!b.took().some(([, y]) => y === 170));
});

test('no beat goes on, and no hold waits, once the page is left or the finger is gone', async () => {
  const gone = {
    pointerup: (b) => b.say('pointerup', 1010, 100),
    pointercancel: (b) => b.say('pointercancel', 1010, 100),
    lostpointercapture: (b) => b.say('lostpointercapture', 1010, 100),
    blur: (b) => b.win.dispatch('blur', {}),
    pagehide: (b) => b.win.dispatch('pagehide', {}),
    freeze: (b) => b.document.dispatch('freeze', {}),
    visibilitychange: (b) => { b.document.hidden = true; b.document.dispatch('visibilitychange', {}); },
  };
  for (const [name, go] of Object.entries(gone)) {
    const b = await finger();
    assert.equal(b.beats(), 1);
    go(b);
    b.wait(40);
    assert.equal(b.beats(), 0, name);
    b.wait(300);
    assert.deepEqual([b.H.touchHoldWaitMs(), b.beats()], [0, 0], name);
    // the next press has its own
    b.say('pointerup', b.clock.now, 100);
    b.say('pointerdown', b.clock.now, 100);
    b.wait(300);
    assert.deepEqual([b.H.touchHoldWaitMs(), b.beats()], [100, 1], name);
  }
  // and none goes on after a press since, the finger never told of again
  for (const [name, go] of Object.entries(gone)) {
    if (name === 'pointerup' || name === 'pointercancel') continue;
    const b = await finger();
    go(b);
    b.say('pointerdown', 1020, 100, { pointerId: 2 });
    b.wait(40);
    assert.equal(b.beats(), 1, name);
    b.say('pointerup', b.clock.now, 100, { pointerId: 2 });
    b.wait(400);
    assert.equal(b.beats(), 0, name);
  }
  // another finger gone, or a word of one not down: this one's goes on, its hold waiting
  for (const down of [false, true]) for (const name of ['pointerup', 'pointercancel', 'lostpointercapture']) {
    const b = await finger();
    if (down) b.say('pointerdown', 1005, 200, { pointerId: 7 });
    b.say(name, 1010, 200, { pointerId: 7 });
    b.wait(40);
    assert.equal(b.beats(), 1, name);
    b.wait(300);
    assert.deepEqual([b.H.touchHoldWaitMs(), b.beats()], [100, 1], name);
    b.say('pointerup', b.clock.now, 100);
    assert.equal(b.beats(), 0, name);
  }
});

test('a finger down in a window beside the page has its beat, whichever window is in place', async () => {
  const beside = async () => {
    const b = await makeHost();
    const wid = b.H.windows(1, 0, JSON.stringify({ w: 200, h: 200 }));
    assert.ok(wid > 0, 'opened');
    b.touch = (name, t) => b.popup.dispatch(name, { pointerType: 'touch', pointerId: 3, clientX: 60, clientY: 90, button: 0, timeStamp: t, target: b.popup });
    b.touch('pointerdown', b.clock.now - 300);
    b.wait(40);
    assert.equal(b.beats(), 1);
    return b;
  };
  let b = await beside();
  b.wait(300);
  assert.deepEqual([b.H.touchHoldWaitMs(), b.beats()], [100, 1]);
  // (the page left is not it)
  b.win.dispatch('blur', {});
  assert.equal(b.beats(), 1);
  b.touch('pointerup', b.clock.now - 300);
  assert.equal(b.beats(), 0);
  // and with a finger on the page too: the beat goes on till both are gone
  b = await beside();
  b.canvas.dispatch('pointerdown', { pointerType: 'touch', pointerId: 4, clientX: 5, clientY: 100, button: 0, timeStamp: b.clock.now, target: b.canvas });
  b.win.dispatch('blur', {});
  b.wait(40);
  assert.equal(b.beats(), 1);
  b.touch('pointercancel', b.clock.now - 300);
  assert.equal(b.beats(), 0);
});

test('a sample come after the finger was brought to rest is told where it was, once', async () => {
  const rested = async () => {
    const b = await finger();
    b.say('pointerrawupdate', 1008, 108);
    b.say('pointerrawupdate', 1016, 116);
    for (const ts of [1024, 1032, 1040, 1048]) b.answer(ts);
    assert.deepEqual(b.took().at(-1), [11, 116]);
    b.frames = (...at) => at.map((ts) => { b.answer(ts); return b.took(); });
    return b;
  };
  // (taken before the time it was brought to rest at, 1043, on its way or back)
  for (const at of [1040, 1036, 1030]) for (const y of [125, 91]) {
    const b = await rested();
    b.say('pointerrawupdate', at, y);
    assert.deepEqual(b.frames(1056, 1064, 1072, 1080, 1088), [[[11, y]], [], [], [], []], `taken at ${at}`);
  }
  // taken after it, and not yet due: nothing till it is
  let b = await rested();
  b.say('pointerrawupdate', 1055, 91);
  assert.deepEqual(b.frames(1056, 1064, 1072, 1080), [[], [[11, 91]], [], []]);
  // one of each
  b = await rested();
  b.say('pointerrawupdate', 1036, 90);
  b.say('pointerrawupdate', 1056, 70);
  assert.deepEqual(b.frames(1056), [[[11, 75]]], 'between the two');
  // another finger down before its frame
  b = await rested();
  b.say('pointerrawupdate', 1042, 140);
  b.say('pointerdown', 1050, 300, { pointerId: 4 });
  assert.deepEqual([b.took(), b.frames(1056, 1064, 1072)], [[[11, 140], [10, 300]], [[], [], []]]);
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
  assert.deepEqual(b.took(), [[11, 120]]);
  b.answer(1048);
  assert.deepEqual(b.took(), [[11, 116]]);
  b.say('pointerrawupdate', 1050, 120);
  b.say('pointerdown', 1051, 400, { pointerId: 5 });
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

for (const [what, opts] of [['a desktop', { ua: DESKTOP }], ['a WebView', { ua: WEBVIEW }],
  ['Android MicroMessenger (no ; wv)', { ua: `${PHONE} MicroMessenger/8.0.50` }],
  ['Android XWEB (no ; wv)', { ua: `${PHONE} XWEB/1260093` }],
  ['Android MMWEBSDK (no ; wv)', { ua: `${PHONE} MMWEBSDK/20240501` }],
  ['Android TBS (no ; wv)', { ua: `${PHONE} TBS/046910` }],
  ['Android QQBrowser (no ; wv)', { ua: `${PHONE} QQBrowser/14.0` }],
  ['Android MQQBrowser (no ; wv)', { ua: `${PHONE} MQQBrowser/14.0` }],
  ['Firefox', { ua: FIREFOX }],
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

test('canvas registers non-passive touchmove that prevents default only when cancelable', async () => {
  for (const ua of [
    PHONE,
    WEBVIEW,
    'Mozilla/5.0 (Linux; Android 14; Pixel 8) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/126.0.6478.188 Mobile Safari/537.36 XWEB/1260093 MicroMessenger/8.0.50',
    'Mozilla/5.0 (iPhone; CPU iPhone OS 17_5 like Mac OS X) AppleWebKit/605.1.15 (KHTML, like Gecko) Mobile/15E148 MicroMessenger/8.0.50',
  ]) {
    const b = await makeHost({ ua });
    const opts = b.canvas.listenerOpts.get('touchmove') || [];
    assert.ok(opts.some((o) => o && o.passive === false), `touchmove must be non-passive for ${ua}`);
    let prevented = 0;
    b.canvas.dispatch('touchmove', { cancelable: true, preventDefault() { prevented++; } });
    assert.equal(prevented, 1, `cancelable touchmove prevented for ${ua}`);
    b.canvas.dispatch('touchmove', { cancelable: false, preventDefault() { prevented++; } });
    assert.equal(prevented, 1, `non-cancelable touchmove ignored for ${ua}`);
  }
});

test('web host runtime files avoid ES2022 .at() calls and glyph worker path runs without String/Array.prototype.at', async () => {
  for (const rel of ['../web/host.js', '../web/host_webgpu.js', '../web/pion_host_bridge.mjs', '../web/pion_wasm_rt_web.mjs']) {
    const code = readFileSync(new URL(rel, import.meta.url), 'utf8');
    assert.equal(/\.at\(/.test(code), false, `${rel} must not use ES2022 .at()`);
  }
  const { gl } = makeGl(source);
  const element = () => ({
    style: {}, attributes: [], listeners: new Map(), setAttribute() {}, removeAttribute() {}, appendChild() {}, remove() {}, focus() {},
    addEventListener(name, f) { this.listeners.set(name, [...(this.listeners.get(name) || []), f]); },
    removeEventListener() {},
  });
  const canvas = Object.assign(element(), {
    getContext: () => gl, setPointerCapture() {},
    getBoundingClientRect: () => ({ width: 300, height: 600, left: 0, top: 0 }),
  });
  const document = {
    ...element(), title: '', body: element(), head: element(), documentElement: element(),
    fonts: new Set(), baseURI: 'https://example.com/',
    createElement: () => ({ ...element(), getContext: () => ({ measureText: () => ({ width: 8 }) }) }),
    getElementById: (id) => (id === 'c' ? canvas : element()),
  };
  const posted = [];
  const win = {
    ...element(), document, navigator: { platform: 'Linux armv81', userAgent: DESKTOP, maxTouchPoints: 0 },
    location: { search: '' }, URLSearchParams, Intl, queueMicrotask, devicePixelRatio: 2,
    OffscreenCanvas: class {},
    requestIdleCallback: () => 1,
    cancelIdleCallback() {},
    setTimeout: () => 1, clearTimeout() {},
    performance: { now: () => 1000, timeOrigin: 5000 },
    requestAnimationFrame: () => 1, cancelAnimationFrame() {},
    getComputedStyle: () => ({ backgroundColor: '' }),
    Blob: class { constructor(parts) { this.text = parts.join(''); } },
    URL: class extends URL { static createObjectURL() { return 'blob:0'; } static revokeObjectURL() {} },
    Worker: class {
      postMessage(msg) { posted.push(msg); }
      terminate() {}
    },
  };
  win.window = win;
  const ctx = vm.createContext(win);
  vm.runInContext('delete String.prototype.at; delete Array.prototype.at;', ctx);
  assert.equal(vm.runInContext('typeof String.prototype.at', ctx), 'undefined');
  assert.equal(vm.runInContext('typeof Array.prototype.at', ctx), 'undefined');
  vm.runInContext(source, ctx, { filename: 'host.js' });
  const H = win.__mbhost;
  H.run('test-no-at', () => {}, () => {}, () => {}, () => {}, () => {});
  const kHan = H.textKey('\u6C49', 16, 400, 0);
  const kKana = H.textKey('\u3044', 16, 400, 0);
  const kPunct = H.textKey('\u3002', 16, 400, 0);
  const kAscii = H.textKey('A', 16, 400, 0);
  H.glyphsAhead([kHan, kKana, kPunct, kAscii], 4);
  const batch = posted.find((m) => m && Array.isArray(m.glyphs));
  assert.ok(batch, 'glyph worker received a batch message without String/Array.prototype.at');
  const chars = batch.glyphs.map((g) => g[0]);
  assert.ok(chars.includes('\u9AA8') && chars.includes('\u6C49'), `expected Han probe \\u9AA8 and \\u6C49 in ${JSON.stringify(chars)}`);
  assert.ok(chars.includes('\u3042') && chars.includes('\u3044'), `expected Kana probe \\u3042 and \\u3044 in ${JSON.stringify(chars)}`);
  assert.ok(chars.includes('\uFF0C') && chars.includes('\u3002'), `expected Punct probe \\uFF0C and \\u3002 in ${JSON.stringify(chars)}`);
  assert.ok(chars.includes('A'), `expected ASCII A in ${JSON.stringify(chars)}`);
  H.stop();
});

test('the worker answers one frame an ask, the next of the display\'s, and rests when asked for no more', async () => {
  const b = await makeHost();
  let turns = [], said = [], now = 0;
  const self = { performance: { timeOrigin: 7000, now: () => now }, postMessage: (m) => said.push(m), requestAnimationFrame: (f) => turns.push(f) };
  vm.runInNewContext(b.workers[0].src, self);
  const turn = (ts) => { now = ts; const due = turns; turns = []; for (const f of due) f(ts); };
  self.onmessage({ data: [1, 0] });
  turn(8);
  assert.equal(JSON.stringify(said), JSON.stringify([[1, 7008]]));
  self.onmessage({ data: [2, 7008] });
  assert.equal(turns.length, 1, 'its turns run on: none asked for twice');
  turn(16);
  assert.equal(JSON.stringify(said), JSON.stringify([[1, 7008], [2, 7016]]));
  let ran = 0;
  while (turns.length && ran < 100) { ran++; turn(24); }
  assert.equal(said.length, 2);
  assert.ok(ran > 1 && ran < 30, `rests after ${ran} turns`);
  now = 390;
  self.onmessage({ data: [3, 7016] });
  turn(400);
  assert.equal(JSON.stringify(said.at(-1)), "[3,7400]");
});

test('a frame asked for just after a turn nobody asked for takes that turn, late, and none twice', async () => {
  const b = await makeHost();
  let turns = [], said = [], now = 0;
  const self = { performance: { timeOrigin: 0, now: () => now }, postMessage: (m) => said.push(m[1]), requestAnimationFrame: (f) => turns.push(f) };
  vm.runInNewContext(b.workers[0].src, self);
  // a display of 8 ms a turn; a page that takes 9 ms a frame and asks for the next as it ends
  let ask = 0, built = 0;
  self.onmessage({ data: [++ask, said.at(-1) ?? -1] });
  for (; now < 400; now++) {
    if (now % 8 === 0) { const due = turns; turns = []; for (const f of due) f(now); }
    if (said.length > built && ask === said.length) { built++; self.end = now + 9; }
    if (self.end === now) self.onmessage({ data: [++ask, said.at(-1) ?? -1] });
  }
  assert.equal(new Set(said).size, said.length, 'a turn answers one ask');
  assert.deepEqual([...said].sort((p, q) => p - q), said);
  assert.ok(said.length >= 40, `${said.length} of 50 turns drawn, not every other`);
  // one long gone is no turn to take: the next is waited for
  now = 1000;
  const n = said.length;
  self.onmessage({ data: [++ask, said.at(-1) ?? -1] });
  if (said.length === n) { const due = turns; turns = []; now = 1008; for (const f of due) f(now); }
  assert.equal(said.at(-1) >= 1000, true);
});

test('a display frame the page drew itself is not drawn again by the worker, whichever is told of it first', async () => {
  // the host and the worker's own source, each on its thread: what one says reaches the other when `deliver` says so
  const run = async (pageFirst) => {
    const b = await makeHost();
    const w = b.workers[0], times = [], asks = [], answers = [];
    let turns = [];
    const self = { performance: { timeOrigin: 5000, now: () => b.clock.now }, postMessage: (m) => answers.push(m), requestAnimationFrame: (f) => turns.push(f) };
    vm.runInNewContext(w.src, self);
    const workerTurn = (ts) => { const due = turns; turns = []; for (const f of due) f(ts); };
    const toWorker = () => { while (asks.length) self.onmessage({ data: asks.shift() }); };
    const toPage = () => { while (answers.length) w.onmessage({ data: answers.shift() }); };
    b.onAsk = (m) => asks.push(m);
    b.onDrawn = () => { times.push(b.drawn.at(-1)[3]); b.H.requestFrame(); };
    // the first ask answered at 1008, the answer still on its way as the page's own frame comes at 1016
    self.onmessage({ data: [w.ask, 4999] });
    b.clock.now = 1008;
    workerTurn(1008);
    b.clock.now = 1016;
    if (!pageFirst) workerTurn(1016);
    b.turn(1016);
    b.clock.now = 1017;
    toWorker();
    if (pageFirst) workerTurn(1016);
    toPage();
    assert.equal(b.drawn.length, 1, 'one display frame, drawn once');
    // and the next is drawn as it comes, by the worker alone, with nothing waited for
    for (const ts of [1024, 1032, 1040]) {
      b.clock.now = ts;
      workerTurn(ts);
      toPage();
      b.clock.now = ts + 1;
      toWorker();
    }
    return [b.drawn.length, times];
  };
  for (const pageFirst of [false, true]) {
    const [n, times] = await run(pageFirst);
    assert.equal(n, 4, 'each of the next three drawn');
    assert.deepEqual(times, [1016, 1024, 1032, 1040]);
  }
});

// A finger on iOS Safari's page at `e(ms)` (`y` px down, `x` across), down at 2000, sampled 4 ms before each of its
// 1000/60 ms frames (whole ms said), each `late` frame told of none and the next of two, as one event (its
// getCoalescedEvents). The app answers a move as ui does where a list follows from more than 6 px down (hostapi's
// finger_followed), till it is told of `b.off`; `sent` the samples, `told` all it was told, `ys` where it was each frame.
async function swipeIOS({ y = (ms) => 500 - ms * 0.6, x = () => 5, late = () => false, coalesced = true, frames = 24, answers = true } = {}) {
  const b = await makeHost({ ua: IPHONE, coalesced });
  b.turn();
  b.clock.now = 2000;
  const e = (ms, more) => ({ pointerType: 'touch', pointerId: 3, clientX: x(ms), clientY: y(ms), button: 0, timeStamp: Math.round(2000 + ms), target: b.canvas, ...more });
  let follows = false;
  b.onTold = () => {
    const [k, x1, y1] = b.told.at(-1);
    if (k !== 11 && k !== 14) follows = false;
    else follows = !b.off && (follows || (Math.abs(y1 - y(0)) > 6 && Math.abs(y1 - y(0)) >= Math.abs(x1 - x(0))));
    if (follows && answers) b.H.fingerFollowed = true;
  };
  b.canvas.dispatch('pointerdown', e(0));
  b.told.length = 0;
  let owed = [], at = null;
  const ys = [], sent = [], told = [];
  for (let i = 1; i <= frames; i++) {
    const ms = i * 1000 / 60;
    owed.push(e(ms - 4));
    b.wait(Math.round(2000 + ms) - b.clock.now);
    if (!late(i)) {
      const list = owed;
      b.canvas.dispatch('pointermove', { ...list.at(-1), ...(coalesced && { getCoalescedEvents: () => list }) });
      sent.push(...list);
      owed = [];
    }
    b.H.requestFrame();
    b.turn(Math.round(2000 + ms));
    for (const m of b.told.splice(0)) { told.push(m); at = m[2]; }
    if (at !== null) ys.push(at);
  }
  return { b, e, ys, sent, told, steps: ys.slice(1).map((v, i) => ys[i] - v) };
}

test('iOS Safari: a finger followed is told by even steps, its moves handed over each frame or two at a time every other', async () => {
  for (const late of [() => false, (i) => i % 2 === 0, (i) => i % 5 === 3]) {
    const { b, steps } = await swipeIOS({ late });
    assert.equal(b.workers.length, 0, 'by the page\'s own frames');
    // (its times said in whole ms, 0.6 px each; slower for a frame or two as it is taken up, never still)
    const from = steps.findIndex((s) => s > 0) + 1;
    for (const [i, s] of steps.slice(from).entries()) assert.ok(i < 5 ? s > 2 : Math.abs(s - 10) < 0.65, `10 px a frame, not ${steps.map((v) => v.toFixed(1))}`);
  }
});

test('iOS Safari: a finger nothing follows is told of each place it was, at once, and of no other', async () => {
  const there = (ms) => Math.min(ms, 200) * 0.3, back = (ms) => (ms < 150 ? ms * 0.4 : Math.max(60 - (ms - 150) * 0.35, 0));
  for (const late of [() => false, (i) => i % 2 === 0]) for (const how of [
    { y: (ms) => 100 + (Math.round(ms / 17) % 3) * 2.5 },  // (a tap or a hold that trembles)
    { x: (ms) => 5 + there(ms), y: (ms) => 100 + Math.min(ms, 80) / 16 },  // (across, 5 px down: a list is not to take it)
    { x: (ms) => 5 + back(ms), y: (ms) => 100 + Math.min(5, back(ms)) },  // (and back)
    { answers: false },
  ]) {
    const { sent, told } = await swipeIOS({ late, ...how });
    assert.deepEqual(told.map(([, x, y]) => [x, y]), sent.map((e) => [e.clientX, e.clientY]));
  }
});

test('iOS Safari: placed by the frames only once what follows it has said so, by a place it was at', async () => {
  // slow enough to be told of 6 px and not past them, and going on by its frames would have been
  const { sent, told } = await swipeIOS({ y: (ms) => 100 + ms * 0.11, late: (i) => i % 2 === 1 });
  const first = told.findIndex(([, , y]) => y - 100 > 6);
  assert.deepEqual(told.slice(0, first + 1).map(([, , y]) => y), sent.slice(0, first + 1).map((e) => e.clientY));
  assert.ok(told.slice(first + 1).some(([, , y]) => !sent.some((e) => e.clientY === y)), 'and by the frames from there');
});

test('iOS Safari: a finger lifted or called off is told all it did first; at rest it is told where it is, and asks for no frame', async () => {
  for (const [name, kind] of [['pointerup', 12], ['pointercancel', 13]]) {
    const { b, e } = await swipeIOS();
    b.canvas.dispatch(name, e(24.5 * 1000 / 60));
    assert.deepEqual(b.told.map(([k, , y]) => [k, y]), [[11, e(396).clientY], [kind, e(24.5 * 1000 / 60).clientY]]);
    b.told.length = 0;
    for (let i = 0; i < 3; i++) { b.wait(17); b.turn(); }
    assert.deepEqual([b.told, b.rafs()], [[], 0]);
  }
  const { b, e } = await swipeIOS();
  for (let i = 0; i < 3; i++) { b.wait(17); b.turn(); }
  assert.equal(b.told.at(-1)[2], e(396).clientY, 'brought to where it is');
  assert.equal(b.rafs(), 0);
});

test('iOS Safari: followed no more, a finger is told where it is, and from there as it moves', async () => {
  const { b, e } = await swipeIOS({ late: (i) => i === 24 });
  b.canvas.dispatch('pointermove', { ...e(410), getCoalescedEvents: () => [e(396), e(410)] });
  b.told.length = 0;
  b.off = true;
  b.wait(17);
  b.turn();
  assert.equal(b.told.at(-1)[2], e(410).clientY, 'all it was heard of');
  const times = b.told.length;
  b.wait(17);
  b.turn();
  assert.equal(b.told.length, times, 'nothing by a frame');
  b.canvas.dispatch('pointermove', e(440));
  assert.deepEqual(b.told.slice(times).map(([k, , y]) => [k, y]), [[11, e(440).clientY]]);
  // and followed again, by the frames again
  b.off = false;
  for (let i = 0; i < 4; i++) {
    b.canvas.dispatch('pointermove', e(460 + i * 1000 / 60));
    b.wait(16);
    b.turn();
  }
  b.told.length = 0;
  b.canvas.dispatch('pointermove', e(540));
  assert.equal(b.told.length, 0);
});

test('iOS Safari: followed no more amid several samples, each of them is told, in order, and of nothing between', async () => {
  for (const [sent, want] of [
    [[[1010, 115], [1014, 120], [1018, 125], [1028, 135]], [[14, 115], [14, 120], [14, 125], [11, 135]]],
    [[[1010, 115], [1030, 135]], [[14, 115], [11, 135]]],
  ]) {
    const b = await makeHost({ ua: IPHONE });
    b.turn();
    const e = ([t, y]) => ({ pointerType: 'touch', pointerId: 3, clientX: 100, clientY: y, button: 0, timeStamp: t, target: b.canvas });
    b.canvas.dispatch('pointerdown', e([1000, 100]));
    b.onTold = () => { b.H.fingerFollowed = true; };
    b.wait(5);
    b.canvas.dispatch('pointermove', e([1005, 110]));
    b.wait(28);
    b.canvas.dispatch('pointermove', { ...e(sent.at(-1)), getCoalescedEvents: () => sent.map(e) });
    b.told.length = 0;
    b.onTold = null;
    b.turn(1033);
    assert.deepEqual(b.told.map(([k, , y]) => [k, y]), want);
  }
});

test('iOS Safari: with nothing followed, two fingers\' moves keep their own times, after a finger that was followed too', async () => {
  const b = await makeHost({ ua: IPHONE });
  b.turn();
  const e = (id, t, y, list) => ({ pointerType: 'touch', pointerId: id, clientX: 100, clientY: y, button: 0, timeStamp: t, target: b.canvas,
    ...(list && { getCoalescedEvents: () => list.map(([t, y]) => e(id, t, y)) }) });
  for (const from of [1000, 2000]) {
    b.wait(from - b.clock.now);
    b.canvas.dispatch('pointerdown', e(3, from, 100));
    b.canvas.dispatch('pointerdown', e(4, from + 1, 200));
    const times = [];
    b.onTold = () => { times.push(b.H.eventTime() - from); };
    b.wait(17);
    b.canvas.dispatch('pointermove', e(3, from + 12, 110, [[from + 6, 105], [from + 12, 110]]));
    b.canvas.dispatch('pointermove', e(4, from + 15, 215, [[from + 8, 208], [from + 15, 215]]));
    assert.deepEqual(times, [6, 12, 8, 15]);
    b.onTold = () => { b.H.fingerFollowed = true; };
    b.canvas.dispatch('pointermove', e(3, from + 17, 130));
    b.canvas.dispatch('pointerup', e(3, from + 30, 130));
    b.canvas.dispatch('pointerup', e(4, from + 31, 215));
  }
});

// Two fingers down at 1000 on iOS Safari's page (3 at 180 down, 4 at 280), each moved once and, as `follows` says, followed;
// `at(id, t, y, list)` an event of one, `rec` what the app is told: [id, kind, y, its time].
async function twoIOS(follows = true) {
  const b = await makeHost({ ua: IPHONE });
  b.turn();
  const rec = [], at = (id, t, y, list) => ({ pointerType: 'touch', pointerId: id, clientX: 100, clientY: y, button: 0, timeStamp: t, target: b.canvas,
    ...(list && { getCoalescedEvents: () => list.map(([t1, y1]) => at(id, t1, y1)) }) });
  const send = (kind, id, t, ...e) => { b.wait(t - b.clock.now); b.canvas.dispatch(`pointer${kind}`, at(id, t, ...e)); };
  b.follows = follows;
  b.onTold = () => {
    const [kind, , y, id] = b.told.at(-1);
    rec.push([id, kind, y, +b.H.eventTime().toFixed(2)]);
    b.H.fingerFollowed = b.follows && (kind === 11 || kind === 14);
  };
  send('down', 3, 1000, 180);
  send('down', 4, 1001, 280);
  send('move', 3, 1005, 160);
  send('move', 4, 1006, 260);
  rec.length = 0;
  return { b, rec, send };
}

test('iOS Safari: one finger of two followed no more, what both did is told as it was made, in order', async () => {
  const { b, rec, send } = await twoIOS();
  send('move', 3, 1010, 150);
  send('move', 4, 1012, 250);
  send('move', 4, 1025, 235);
  send('move', 3, 1030, 130);
  assert.deepEqual(rec, []);
  b.follows = false;
  b.turn(1033);
  assert.deepEqual(rec.map(([id, , y, t]) => [id, y, Math.round(t)]), [[3, 150, 1010], [4, 250, 1012], [4, 235, 1025], [3, 130, 1030]]);
  b.wait(17);
  b.turn();
  assert.deepEqual([rec.length, b.rafs()], [4, 0]);
});

test('iOS Safari: what a finger did is told before the window is left or another is called off, and changes no time after', async () => {
  for (const how of ['blur', 'cancel']) {
    const { b, rec, send } = await twoIOS();
    Object.assign(b.document, { visibilityState: 'visible', hasFocus: () => true });
    b.H.setAppState(() => { rec.push(['left']); b.follows = false; });
    await Promise.resolve();
    rec.length = 0;
    b.follows = true;
    send('move', 3, 1010, 150);
    if (how === 'blur') { b.document.hasFocus = () => false; b.win.dispatch('blur'); } else send('cancel', 4, 1010, 260);
    b.follows = false;
    assert.deepEqual(rec.map((m) => m.slice(0, 3)), [[3, 11, 150], how === 'blur' ? ['left'] : [4, 13, 260]]);
    send('down', 5, 1020, 150);
    send('down', 6, 1021, 200);
    rec.length = 0;
    send('move', 5, 1032, 148, [[1026, 149], [1032, 148]]);
    send('move', 6, 1035, 198, [[1028, 199], [1035, 198]]);
    assert.deepEqual(rec.map((m) => m[3]), [1026, 1032, 1028, 1035]);
  }
});

test('iOS Safari: whatever a finger does, each sample is told at its place and time, all else between two of them, no time after a later one', async () => {
  // [how, its moves (each a time it is handed over and the samples of it), the time and place it is let go]
  for (const [how, moves, up] of [
    ['turned back just before it is let go', [[1012, [[1008, 250]]], [1020, [[1016, 220]]], [1040, [[1023, 235]]]], [1025, 235]],
    ['stopped just before', [[1012, [[1008, 250]]], [1020, [[1016, 220]]], [1040, [[1023, 220]]]], [1025, 220]],
    ['two samples of a whole ms, let go in the same', [[1012, [[1000, 260], [1008, 240]]]], [1008, 240]],
    ['8 ms apart, let go 1 ms after', [1, 2, 3, 4, 5].map((i) => [1000 + i * 8 + 3, [[1000 + i * 8, 280 - i * 15]]]), [1041, 205]],
    ['let go elsewhere', [[1012, [[1008, 250]]], [1036, [[1025, 200]]]], [1040, 180]],
    ['stood long, then moved', [[1012, [[1008, 250]]], [1204, [[1200, 240]]], [1221, [[1217, 230]]]], [1260, 230]],
  ]) for (const beat of [0, 5, 11]) {
    const b = await makeHost({ ua: IPHONE });
    b.turn();
    const e = ([t, y]) => ({ pointerType: 'touch', pointerId: 3, clientX: 100, clientY: y, button: 0, timeStamp: t, target: b.canvas });
    b.canvas.dispatch('pointerdown', e([1000, 280]));
    const told = [];
    b.onTold = () => { const [k, , y] = b.told.at(-1); told.push([y, b.H.eventTime()]); if (k === 11 || k === 14) b.H.fingerFollowed = true; };
    const steps = [...moves.map(([t, l]) => [t, () => b.canvas.dispatch('pointermove', { ...e(l.at(-1)), getCoalescedEvents: () => l.map(e) })]),
      [Math.max(up[0], moves.at(-1)[0]) + 1, () => b.canvas.dispatch('pointerup', e(up))]];
    for (let t = 1000 + beat; t < 1300; t += 1000 / 60) steps.push([t, () => b.turn(Math.round(t))]);
    for (const [t, f] of steps.sort((p, q) => p[0] - q[0])) { if (t > b.clock.now) b.wait(t - b.clock.now); f(); }
    const made = [...moves.flatMap(([, l]) => l), up].map(([t, y]) => [y, t]);
    let k = 0, was = [280, 1000];
    for (const m of told) {
      assert.ok(m[1] >= was[1], `${how}: ${told}`);
      if (k < made.length && m[0] === made[k][0] && m[1] === made[k][1]) k++;
      else {
        const [a, c] = [made[k - 1], made[k]];
        assert.ok(c && Math.abs(a[0] + (c[0] - a[0]) * (m[1] - a[1]) / (c[1] - a[1]) - m[0]) < 1e-6, `${how}: off its way: ${told}`);
      }
      was = m;
    }
    assert.equal(k, made.length, `${how}: ${told}`);
  }
});

test('iOS Safari: a host ended with moves still to tell asks for no frame and tells nothing', async () => {
  const { b, e } = await swipeIOS();
  b.canvas.dispatch('pointermove', e(410));
  b.told.length = 0;
  b.H.stop();
  b.wait(17);
  b.turn();
  assert.deepEqual([b.told, b.rafs()], [[], 0]);
});

test('iOS Safari that does not say what a move was made of: told as it comes', async () => {
  const { steps } = await swipeIOS({ late: (i) => i % 2 === 0, coalesced: false });
  assert.ok(steps.some((s) => s === 0));
});
