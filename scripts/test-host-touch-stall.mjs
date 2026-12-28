#!/usr/bin/env node
// Deterministic unit tests for web/host.js post-stall touch-hold grace and worker=1 sample alignment:
//   - Module A: fingersDue() flushes arrived pre-slop and post-stall samples up to displayTime(ts, now)
//     before cb.frame(), while preserving ts - 5 ms interpolation for steady-state post-slop scrolling.
//   - Module B: H.touchHoldWaitMs() returns 0 on idle pages and non-touch input, grants a single <= 70 ms
//     post-stall grace window per press across all stall signals (longtask, frame lag, wake timer lag,
//     event lag), never delays cb.frame(), skips grace on continuously saturated pages (stallStreak >= 3),
//     and resets cleanly on pointerdown/pointerup/pointercancel/slop/H.stop/shotAt.
//   - Lifecycle: multi-touch, blur/hidden, frame-worker error recovery, iOS frameInGesture.
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";
import vm from "node:vm";

const root = join(dirname(fileURLToPath(import.meta.url)), "..");
const hostSrc = readFileSync(join(root, "web/host.js"), "utf8");
const hostScript = new vm.Script(hostSrc, { filename: "web/host.js" });
const noop = () => {};

function makeGl(canvas) {
  const consts = new Map();
  const answers = {
    getError: () => 0,
    getExtension: () => null,
    getShaderParameter: () => true,
    getProgramParameter: () => true,
    getShaderInfoLog: () => "",
    getProgramInfoLog: () => "",
    getParameter: () => 4096,
    getUniformLocation: () => ({}),
    getAttribLocation: () => 0,
    getUniformBlockIndex: () => 0,
    isContextLost: () => false,
    checkFramebufferStatus: () => gl.FRAMEBUFFER_COMPLETE,
    getSupportedExtensions: () => [],
    getContextAttributes: () => ({ alpha: true }),
  };
  const gl = new Proxy({ canvas, drawingBufferWidth: 1, drawingBufferHeight: 1 }, {
    get(t, k) {
      if (k in t) return t[k];
      if (typeof k !== "string") return undefined;
      if (/^[A-Z0-9_]+$/.test(k)) {
        if (!consts.has(k)) consts.set(k, consts.size + 1);
        return consts.get(k);
      }
      return answers[k] || (() => ({}));
    },
  });
  return gl;
}

class FakeTarget {
  constructor() { this._ls = new Map(); }
  addEventListener(type, fn, opts) {
    const o = typeof opts === "boolean" ? { capture: opts } : (opts || {});
    if (o.signal?.aborted) return;
    let arr = this._ls.get(type);
    if (!arr) { arr = []; this._ls.set(type, arr); }
    const entry = { fn, capture: !!o.capture };
    arr.push(entry);
    if (o.signal) {
      o.signal.addEventListener("abort", () => {
        const i = arr.indexOf(entry);
        if (i >= 0) arr.splice(i, 1);
      });
    }
  }
  removeEventListener(type, fn) {
    const arr = this._ls.get(type);
    if (!arr) return;
    const i = arr.findIndex((e) => e.fn === fn);
    if (i >= 0) arr.splice(i, 1);
  }
  dispatch(type, ev = {}) {
    ev.type = type;
    ev.target ??= this;
    ev.preventDefault ??= noop;
    ev.stopPropagation ??= noop;
    const arr = this._ls.get(type);
    if (!arr) return;
    for (const e of [...arr]) e.fn(ev);
  }
}

async function makeEnv({ worker = false, ios = false, shotAt = null, longtask = true, requestInPointer = false } = {}) {
  let now = 1000;
  let nextTimer = 1, nextRaf = 1;
  const timers = new Map();
  const rafs = new Map();
  const microtasks = [];
  const workers = [];
  const longtaskObs = [];

  class FakePerfObserver {
    static supportedEntryTypes = longtask ? ["longtask"] : [];
    constructor(cb) { this._cb = cb; }
    observe() { longtaskObs.push(this._cb); }
    disconnect() {}
  }

  class FakeWorker {
    constructor() {
      this.onmessage = null;
      this.onerror = null;
      this.terminated = false;
      this.posted = [];
      workers.push(this);
    }
    postMessage(data) { this.posted.push(data); }
    terminate() { this.terminated = true; }
  }

  const canvas = Object.assign(new FakeTarget(), {
    id: "c",
    width: 400,
    height: 720,
    style: {},
    getBoundingClientRect: () => ({ left: 0, top: 0, width: 400, height: 720 }),
    getContext: (kind) => (kind === "webgl2" ? makeGl(canvas) : null),
    setPointerCapture: noop,
    releasePointerCapture: noop,
    transferControlToOffscreen: worker ? () => Object.assign(new FakeTarget(), { width: 400, height: 720, getContext: (k) => (k === "webgl2" ? makeGl(canvas) : null) }) : undefined,
  });
  const ime = Object.assign(new FakeTarget(), {
    id: "ime",
    value: "",
    style: {},
    focus: () => { doc.activeElement = ime; },
    blur: () => { if (doc.activeElement === ime) doc.activeElement = doc.body; },
    setSelectionRange: noop,
  });
  const doc = Object.assign(new FakeTarget(), {
    visibilityState: "visible",
    activeElement: null,
    body: Object.assign(new FakeTarget(), { appendChild: noop }),
    head: Object.assign(new FakeTarget(), { appendChild: noop }),
    documentElement: { style: {} },
    hasFocus: () => true,
    getElementById: (id) => (id === "c" ? canvas : id === "ime" ? ime : null),
    createElement: (tag) => Object.assign(new FakeTarget(), {
      tagName: tag.toUpperCase(),
      style: {},
      width: 1,
      height: 1,
      getContext: () => ({
        font: "",
        measureText: (s) => ({ width: s.length * 8, actualBoundingBoxAscent: 10, actualBoundingBoxDescent: 3 }),
        clearRect: noop,
        fillText: noop,
        getImageData: () => ({ data: new Uint8ClampedArray(4) }),
      }),
      remove: noop,
      click: noop,
      setAttribute: noop,
      focus: noop,
      blur: noop,
      setSelectionRange: noop,
    }),
  });
  doc.activeElement = doc.body;

  const qs = `?INVAR_FRAME_WORKER=${worker ? 1 : 0}&INVAR_WEB_BACKEND=webgl2${shotAt !== null ? `&shot_at=${shotAt}` : ""}`;
  const win = Object.assign(new FakeTarget(), {
    devicePixelRatio: 1,
    innerWidth: 400,
    innerHeight: 720,
    location: { search: qs, href: `http://localhost/${qs}`, protocol: "http:" },
    navigator: {
      userAgent: ios
        ? "Mozilla/5.0 (iPhone; CPU iPhone OS 18_0 like Mac OS X) AppleWebKit/605.1.15"
        : "Mozilla/5.0 (Linux; Android 15) AppleWebKit/537.36 Chrome/159.0.0.0 Mobile Safari/537.36",
      platform: ios ? "iPhone" : "Linux armv81",
      maxTouchPoints: 5,
      clipboard: {},
    },
    performance: { now: () => now, timeOrigin: 100000 },
    document: doc,
    screen: { orientation: { angle: 0 } },
    visualViewport: Object.assign(new FakeTarget(), { width: 400, height: 720, offsetTop: 0, offsetLeft: 0 }),
    HTMLCanvasElement: function () {},
    Worker: worker ? FakeWorker : undefined,
    Blob: class { constructor(parts) { this.parts = parts; } },
    URL: { createObjectURL: () => "blob:fake", revokeObjectURL: noop },
    PerformanceObserver: FakePerfObserver,
    AbortController,
    ResizeObserver: class { observe() {} disconnect() {} },
    matchMedia: () => ({ matches: false, addEventListener: noop, removeEventListener: noop }),
    setTimeout: (fn, ms = 0) => {
      const id = nextTimer++;
      timers.set(id, { at: now + Math.max(0, Number(ms) || 0), fn });
      return id;
    },
    clearTimeout: (id) => { timers.delete(id); },
    requestAnimationFrame: (fn) => {
      const id = nextRaf++;
      rafs.set(id, fn);
      return id;
    },
    cancelAnimationFrame: (id) => { rafs.delete(id); },
    queueMicrotask: (fn) => { microtasks.push(fn); },
    getComputedStyle: () => ({}),
    console,
    Math,
    Number,
    String,
    Boolean,
    Array,
    Object,
    Map,
    Set,
    WeakMap,
    Promise,
    Date,
    Float32Array,
    Uint8Array,
    Uint8ClampedArray,
    Int32Array,
    Uint32Array,
    ArrayBuffer,
    DataView,
    TextEncoder,
    TextDecoder,
    URLSearchParams,
    Error,
    RangeError,
    TypeError,
    JSON,
    Infinity,
    NaN,
    isFinite,
    isNaN,
    parseInt,
    parseFloat,
  });
  win.window = win;
  win.self = win;
  win.globalThis = win;
  if (worker) win.HTMLCanvasElement.prototype.transferControlToOffscreen = canvas.transferControlToOffscreen;
  doc.defaultView = win;

  const ctx = vm.createContext(win);
  hostScript.runInContext(ctx);
  const H = win.__mbhost;

  const frames = [];
  const ptrs = [];
  let holdDue = null;
  let longs = 0;
  let downX = 0, downY = 0;

  H.run(
    "test",
    (w, h, d, t) => {
      frames.push({ t, now });
      if (holdDue !== null && t >= holdDue) {
        const wait = H.touchHoldWaitMs();
        if (wait > 0) {
          H.wakeAfter(wait);
        } else {
          longs++;
          holdDue = null;
        }
      }
      if (holdDue !== null && holdDue > t) H.wakeAfter(holdDue - t);
    },
    (kind, x, y, id) => {
      const at = H.eventTime();
      ptrs.push({ kind, x, y, id, at, now });
      if (kind === 10) {
        downX = x; downY = y;
        holdDue = at + 400;
        if (requestInPointer) H.requestFrame();
      } else if (kind === 12 || kind === 13 || Math.abs(x - downX) > 8 || Math.abs(y - downY) > 8) {
        holdDue = null;
      }
    },
    noop,
    noop,
    noop,
  );

  const flushMicrotasks = () => {
    while (microtasks.length) microtasks.shift()();
  };
  const stepTimers = () => {
    let ran = true;
    while (ran) {
      ran = false;
      for (const [id, t] of [...timers]) {
        if (t.at <= now) {
          timers.delete(id);
          t.fn();
          ran = true;
        }
      }
      flushMicrotasks();
    }
  };
  const fireRaf = (ts = now) => {
    const list = [...rafs.entries()];
    rafs.clear();
    for (const [, fn] of list) fn(ts);
    flushMicrotasks();
  };
  const fireWorker = (ts = now) => {
    const w = workers[0];
    assert.ok(w && w.posted.length > 0, "worker has an ask");
    const ask = w.posted[w.posted.length - 1][0];
    w.onmessage({ data: [ask, win.performance.timeOrigin + ts] });
    flushMicrotasks();
  };
  const emitLongtask = (startTime, duration) => {
    for (const cb of longtaskObs) cb({ getEntries: () => [{ startTime, duration }] });
  };
  const touchEv = (x, y, timeStamp = now, pid = 1) => ({
    pointerId: pid,
    pointerType: "touch",
    isPrimary: pid === 1,
    button: 0,
    clientX: x,
    clientY: y,
    timeStamp,
    view: win,
  });

  // Settle initial ready frame.
  await H.ready;
  await Promise.resolve();
  flushMicrotasks();
  if (rafs.size) fireRaf(now);
  frames.length = 0;

  return {
    H, win, doc, canvas, ime, workers, timers, rafs, frames, ptrs,
    get now() { return now; },
    set now(v) { now = v; },
    get longs() { return longs; },
    setHold(ms) { holdDue = ms; },
    flushMicrotasks, stepTimers, fireRaf, fireWorker, emitLongtask, touchEv,
  };
}

// 1. Idle page: H.touchHoldWaitMs() is 0, long press fires on time with zero extra delay.
{
  const e = await makeEnv();
  const t0 = e.now;
  e.canvas.dispatch("pointerdown", e.touchEv(100, 200, t0));
  assert.equal(e.H.touchHoldWaitMs(), 0, "idle press has 0 grace wait");
  for (let dt = 16; dt <= 400; dt += 16) {
    e.H.requestFrame();
    e.now = t0 + dt;
    e.fireRaf(e.now);
  }
  assert.equal(e.longs, 1, "idle hold fires on time");
}

// 2. Post-stall grace: cb.frame() is NEVER delayed, long press waits up to 70 ms, late swipe at +57 ms cancels it.
{
  const e = await makeEnv();
  const t0 = e.now;
  e.canvas.dispatch("pointerdown", e.touchEv(100, 200, t0));
  e.H.requestFrame();
  // 310 ms stall ends at t0 + 410 ms.
  e.now = t0 + 410;
  e.emitLongtask(t0 + 100, 310);
  const fBefore = e.frames.length;
  e.fireRaf(t0 + 116);
  assert.equal(e.frames.length, fBefore + 1, "cb.frame() runs immediately with zero stall");
  assert.equal(e.longs, 0, "long press deferred during post-stall grace");
  assert.ok(e.H.touchHoldWaitMs() > 0 && e.H.touchHoldWaitMs() <= 70, "grace wait is within (0, 70]");
  // Late swipe arrives +57 ms after stall end (within 70 ms grace) with timestamp before hold threshold.
  e.now = t0 + 467;
  e.canvas.dispatch("pointermove", e.touchEv(100, 140, t0 + 360));
  e.now = t0 + 490;
  e.H.requestFrame();
  e.fireRaf(e.now);
  assert.equal(e.longs, 0, "late swipe within 60 ms cancels long press");
}

// 3. Post-stall still hold: fires right after grace expires (once per press, never loops).
{
  const e = await makeEnv();
  const t0 = e.now;
  e.canvas.dispatch("pointerdown", e.touchEv(100, 200, t0));
  e.H.requestFrame();
  e.now = t0 + 410;
  e.emitLongtask(t0 + 100, 310);
  e.fireRaf(t0 + 116);
  assert.equal(e.longs, 0, "deferred on first frame after stall");
  // Even if another stall arrives right after grace expires, the one-shot cap lets the hold fire.
  e.now = t0 + 485;
  e.emitLongtask(t0 + 430, 55);
  e.H.requestFrame();
  e.fireRaf(e.now);
  assert.equal(e.longs, 1, "still hold fires once grace expires");
}

// 4. Continuously saturated busy page (3+ back-to-back long tasks): skips grace so real holds are never pushed late.
{
  const e = await makeEnv();
  let t = e.now;
  for (let i = 0; i < 4; i++) {
    e.emitLongtask(t, 160);
    t += 160;
  }
  e.now = t;
  e.canvas.dispatch("pointerdown", e.touchEv(100, 200, t));
  assert.equal(e.H.touchHoldWaitMs(), 0, "saturated busy page returns 0 grace");
}

// 5. No-PerformanceObserver fallback (Safari/WebKit): late wakeAfter timer triggers grace.
{
  const e = await makeEnv({ longtask: false });
  const t0 = e.now;
  e.canvas.dispatch("pointerdown", e.touchEv(100, 200, t0));
  e.H.wakeAfter(400);
  // Stall across wake timer target (t0 + 367 -> fires at t0 + 415).
  e.now = t0 + 415;
  e.stepTimers();
  e.fireRaf(e.now);
  assert.equal(e.longs, 0, "wakeAfter late timer detects stall without PerformanceObserver");
  assert.ok(e.H.touchHoldWaitMs() > 0, "grace active after late wake timer");
}

// 6. Module A (worker=1): pre-slop and post-stall pointerrawupdate samples flush before cb.frame().
{
  const e = await makeEnv({ worker: true });
  const t0 = e.now;
  e.canvas.dispatch("pointerdown", e.touchEv(100, 200, t0));
  // Queue a small tremble, then a swipe at t0 + 360 during a 310 ms stall.
  e.canvas.dispatch("pointerrawupdate", e.touchEv(101, 201, t0 + 120));
  e.canvas.dispatch("pointerrawupdate", e.touchEv(100, 130, t0 + 360));
  e.H.requestFrame();
  // Worker answers with stale display ts (t0 + 116) while now is t0 + 410 (behind >= 50 ms).
  e.now = t0 + 410;
  e.fireWorker(t0 + 116);
  const swipeDelivered = e.ptrs.some((p) => p.kind === 11 && p.y === 130);
  assert.ok(swipeDelivered, "worker=1 flushes arrived swipe sample before cb.frame()");
  assert.equal(e.longs, 0, "worker=1 does not false long-press when swipe sample is in hand");
}

// 7. Module A (worker=1): pre-slop sample with timeStamp between ts - 5 and ts flushes before cb.frame().
{
  const e = await makeEnv({ worker: true });
  const t0 = e.now;
  e.canvas.dispatch("pointerdown", e.touchEv(100, 200, t0));
  e.now = t0 + 400;
  // Swipe sample at ts - 2 ms (would have been held back by ts - 5 ms interpolation).
  e.canvas.dispatch("pointerrawupdate", e.touchEv(100, 140, t0 + 398));
  e.H.requestFrame();
  e.fireWorker(t0 + 400);
  assert.equal(e.longs, 0, "pre-slop sample within [ts-5, ts] is delivered before cb.frame()");
}

// 8. Non-touch (mouse) press, shot_at deterministic mode, and H.stop() all return 0 grace.
{
  const e = await makeEnv();
  const t0 = e.now;
  e.emitLongtask(t0, 120);
  e.now = t0 + 125;
  e.canvas.dispatch("pointerdown", { pointerId: 1, pointerType: "mouse", isPrimary: true, button: 0, clientX: 50, clientY: 50, timeStamp: e.now, view: e.win });
  assert.equal(e.H.touchHoldWaitMs(), 0, "mouse press never gets touch hold grace");

  const eShot = await makeEnv({ shotAt: 500 });
  eShot.emitLongtask(1000, 120);
  eShot.now = 1125;
  eShot.canvas.dispatch("pointerdown", eShot.touchEv(100, 200, eShot.now));
  assert.equal(eShot.H.touchHoldWaitMs(), 0, "shot_at mode always returns 0 grace");

  const eStop = await makeEnv();
  eStop.emitLongtask(1000, 120);
  eStop.now = 1125;
  eStop.canvas.dispatch("pointerdown", eStop.touchEv(100, 200, eStop.now));
  assert.ok(eStop.H.touchHoldWaitMs() > 0);
  eStop.H.stop();
  assert.equal(eStop.H.touchHoldWaitMs(), 0, "H.stop() clears grace");
}

// 9. Frame-worker error recovery & iOS frameInGesture immediate execution.
{
  const e = await makeEnv({ worker: true });
  e.H.requestFrame();
  const w = e.workers[0];
  assert.ok(w, "frame worker created");
  w.onerror({ preventDefault: noop });
  assert.ok(e.rafs.size > 0, "page rAF takes over immediately on worker error");
  const before = e.frames.length;
  e.now += 16;
  e.fireRaf(e.now);
  assert.equal(e.frames.length, before + 1, "frames continue after worker error");

  const eIos = await makeEnv({ ios: true, requestInPointer: true });
  const f0 = eIos.frames.length;
  eIos.canvas.dispatch("pointerdown", eIos.touchEv(100, 200, eIos.now));
  assert.ok(eIos.frames.length > f0, "iOS frameInGesture runs synchronously inside pointerdown");
}

console.log("test-host-touch-stall: OK (9 cases)");
