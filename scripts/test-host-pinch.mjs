#!/usr/bin/env node
// Desktop Web pinch wiring (web/host.js, web/pion_host_bridge.mjs, packages/host_web/src/host_web.pion):
// - Safari gesturestart/gesturechange/gestureend claim, incremental magnification, mods without wheel_pinch bit 16,
//   preventDefault, and duplicate wheel+ctrlKey suppression while a Safari pinch is claimed.
// - Safari gesturestart declined leaves default behavior intact and allows wheel+ctrlKey fallback to cb.wheel.
// - Chromium/Firefox wheel+ctrlKey synthesized pinch session (Began -> Changed -> idle Ended), fail-open fallback to
//   cb.wheel when unclaimed, and cleanup on non-ctrl wheel, pointerdown, Control keyup, blur, pagehide,
//   visibilitychange(hidden), and AbortSignal abort.
// - Re-entrancy during Began swallows cleanly without leaking to cb.wheel.
// - Static export check for host_web.pion and pion_host_bridge.mjs.
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";
import vm from "node:vm";

const root = join(dirname(fileURLToPath(import.meta.url)), "..");
const hostSrc = readFileSync(join(root, "web/host.js"), "utf8");
const bridgeSrc = readFileSync(join(root, "web/pion_host_bridge.mjs"), "utf8");
const hostWebPion = readFileSync(join(root, "packages/host_web/src/host_web.pion"), "utf8");

// Static wiring checks across host_web.pion and pion_host_bridge.mjs.
assert.ok(hostWebPion.includes("mut pinch : (Int, Int, Double, Double, Double, Int) -> Bool"), "host_web WebCbSlots.pinch");
assert.ok(hostWebPion.includes('extern "C" fn web_cb_pinch(wid : Int, phase : Int, wx : Double, wy : Double, mag : Double, mods : Int) -> Int = "web_pinch"'), "host_web exports web_pinch");
assert.ok(hostWebPion.includes("h.set_pinch = fn(f) { cb_slots.pinch = f }"), "host_web sets h.set_pinch");
assert.ok(bridgeSrc.includes("H.setPinch(") && bridgeSrc.includes("exp.web_pinch("), "pion_host_bridge wires H.setPinch -> exp.web_pinch");
assert.ok(hostSrc.includes("H.setPinch = (f) => { pinchHandler = f; };"), "web/host.js exposes H.setPinch");

function sliceBetween(src, startMarker, endMarker, label) {
  const start = src.indexOf(startMarker);
  assert.ok(start >= 0, `missing start marker for ${label}`);
  const end = src.indexOf(endMarker, start);
  assert.ok(end > start, `missing end marker for ${label}`);
  return src.slice(start, end);
}

const pinchHelpers = sliceBetween(
  hostSrc,
  "    const PINCH_WHEEL_IDLE_MS = 160;",
  "    // The browser's own menu:",
  "pinch helpers",
);

const wheelStartMarker = "      onInput(el, 'wheel', (e) => {";
const wheelStart = hostSrc.indexOf(wheelStartMarker);
assert.ok(wheelStart >= 0, "missing wheel listener");
const gestureEndMarker = "      if (signal && typeof signal.addEventListener === 'function') {";
const gestureEnd = hostSrc.indexOf(gestureEndMarker, wheelStart);
assert.ok(gestureEnd > wheelStart, "missing gesture abort hook");
const abortBlockEnd = hostSrc.indexOf("      }", gestureEnd) + "      }".length;
const wheelAndGestureSnippet = hostSrc.slice(wheelStart, abortBlockEnd);

function makeHarness({ handler = null, wid = 7, wheelKept = true } = {}) {
  const listeners = new Map();
  const signalListeners = new Map();
  const timers = [];
  const pinchCalls = [];
  const wheelCalls = [];
  const inWinCalls = [];
  let nowMs = 1000;
  let nextTimerId = 1;
  let nextWheelKept = wheelKept;

  const signal = {
    aborted: false,
    addEventListener(name, fn) {
      if (!signalListeners.has(name)) signalListeners.set(name, []);
      signalListeners.get(name).push(fn);
    },
  };
  const win = {
    setTimeout(fn, ms) {
      const id = nextTimerId++;
      timers.push({ id, fn, ms, cleared: false });
      return id;
    },
    clearTimeout(id) {
      for (const t of timers) {
        if (t.id === id) t.cleared = true;
      }
    },
  };

  const activePointers = new Map();
  const ctx = vm.createContext({
    el: {},
    win,
    wid,
    signal,
    cssH: 720,
    activePointers,
    pinchHandler: handler
      ? (phase, x, y, mag, mods) => {
          pinchCalls.push({ phase, x, y, mag, mods });
          return handler(phase, x, y, mag, mods);
        }
      : null,
    pos: (e) => [e.clientX ?? 100, e.clientY ?? 80],
    modsOf: (e) => (e.shiftKey ? 1 : 0) | (e.ctrlKey ? 2 : 0) | (e.altKey ? 4 : 0) | (e.metaKey ? 8 : 0),
    prewarmPlan: { wheelUntil: 0 },
    PREWARM_DELAY_MS: 250,
    glyphAheadWheelUntil: 0,
    GLYPH_AHEAD_WHEEL_MS: 120,
    performance: { now: () => nowMs },
    H: { wheelKept: false },
    cb: {
      wheel: (x, y, dx, dy, phase) => {
        wheelCalls.push({ x, y, dx, dy, phase });
        ctx.H.wheelKept = nextWheelKept;
      },
    },
    inWin: (w, fn) => {
      inWinCalls.push(w);
      return fn();
    },
    withSignal: (opts, s) => ({ ...opts, signal: s }),
    onInput: (_el, type, fn, opts) => {
      listeners.set(type, { fn, opts });
    },
  });

  vm.runInContext(
    `${pinchHelpers}\n${wheelAndGestureSnippet}\nthis.__api = { endWheelPinch, endSafariPinch };`,
    ctx,
    { filename: "web/host.js#pinch" },
  );

  const emit = (type, init = {}) => {
    const entry = listeners.get(type);
    assert.ok(entry, `listener ${type} registered`);
    let prevented = false;
    const ev = {
      clientX: 100,
      clientY: 80,
      deltaX: 0,
      deltaY: 0,
      deltaMode: 0,
      scale: 1,
      shiftKey: false,
      ctrlKey: false,
      altKey: false,
      metaKey: false,
      cancelable: true,
      preventDefault() { prevented = true; },
      ...init,
    };
    entry.fn(ev);
    return { prevented };
  };

  const fireTimers = () => {
    const pending = timers.filter((t) => !t.cleared);
    for (const t of pending) {
      t.cleared = true;
      t.fn();
    }
  };

  const abortSignal = () => {
    signal.aborted = true;
    for (const fn of signalListeners.get("abort") || []) fn();
  };

  return {
    ctx,
    listeners,
    timers,
    pinchCalls,
    wheelCalls,
    inWinCalls,
    emit,
    fireTimers,
    abortSignal,
    setNow: (ms) => { nowMs = ms; },
    setWheelKept: (v) => { nextWheelKept = v; },
    endWheelPinch: (p) => ctx.__api.endWheelPinch(p),
    endSafariPinch: (p) => ctx.__api.endSafariPinch(p),
    activePointers,
  };
}

function near(a, b, eps = 1e-9) {
  assert.ok(Math.abs(a - b) <= eps, `expected ${a} ~= ${b}`);
}

// 1. Listeners registered with non-passive + AbortSignal.
{
  const h = makeHarness();
  for (const name of ["wheel", "gesturestart", "gesturechange", "gestureend"]) {
    const entry = h.listeners.get(name);
    assert.ok(entry, `${name} registered`);
    assert.equal(entry.opts.passive, false, `${name} non-passive`);
    assert.ok(entry.opts.signal, `${name} carries AbortSignal`);
  }
}

// 2. Safari gesture* claimed: incremental mag, mods without bit 16, duplicate wheel+ctrlKey suppressed.
{
  const h = makeHarness({ handler: () => true });
  const s = h.emit("gesturestart", { clientX: 50, clientY: 60, scale: 1.0, shiftKey: true, ctrlKey: true });
  assert.equal(s.prevented, true);
  assert.deepEqual(h.pinchCalls, [{ phase: 1, x: 50, y: 60, mag: 0, mods: 3 }]);

  const dup = h.emit("wheel", { clientX: 52, clientY: 62, deltaY: -40, ctrlKey: true });
  assert.equal(dup.prevented, true, "duplicate Safari wheel+ctrlKey prevented");
  assert.equal(h.wheelCalls.length, 0, "duplicate Safari wheel+ctrlKey does not hit cb.wheel");
  assert.equal(h.pinchCalls.length, 1, "duplicate Safari wheel+ctrlKey does not double-emit pinch");

  const c1 = h.emit("gesturechange", { clientX: 54, clientY: 64, scale: 1.5, ctrlKey: true });
  assert.equal(c1.prevented, true);
  assert.equal(h.pinchCalls[1].phase, 2);
  near(h.pinchCalls[1].mag, 0.5);
  assert.equal(h.pinchCalls[1].mods, 2);

  const c2 = h.emit("gesturechange", { clientX: 56, clientY: 66, scale: 1.2, altKey: true });
  assert.equal(c2.prevented, true);
  near(h.pinchCalls[2].mag, 1.2 / 1.5 - 1);
  assert.equal(h.pinchCalls[2].mods, 4);

  const e = h.emit("gestureend", { clientX: 56, clientY: 66, scale: 1.2 });
  assert.equal(e.prevented, true);
  assert.deepEqual(h.pinchCalls[3], { phase: 3, x: 56, y: 66, mag: 0, mods: 0 });
  assert.equal(h.ctx.prewarmPlan.wheelUntil, 1250);
  assert.equal(h.ctx.glyphAheadWheelUntil, 1120);
}

// 3. Safari gesturestart declined: no preventDefault, wheel+ctrlKey falls back to cb.wheel.
{
  const h = makeHarness({ handler: () => false, wheelKept: false });
  const s = h.emit("gesturestart", { scale: 1.0 });
  assert.equal(s.prevented, false);
  const c = h.emit("gesturechange", { scale: 1.25 });
  assert.equal(c.prevented, false);
  assert.equal(h.pinchCalls.length, 1, "declined Safari gesture skips gesturechange");
  const w = h.emit("wheel", { ctrlKey: true, deltaY: -30 });
  assert.equal(w.prevented, false, "unclaimed wheel+ctrlKey respects wheelKept=false");
  assert.equal(h.wheelCalls.length, 1);
  assert.equal(h.wheelCalls[0].phase, (2 | 16) << 4, "fallback wheel keeps wheel_mod_pinch bit 16");
}

// 4. Chromium/Firefox wheel+ctrlKey claimed -> Began + Changed, idle timer emits Ended inside inWin(wid).
{
  const h = makeHarness({ handler: () => true, wid: 42 });
  const w1 = h.emit("wheel", { clientX: 120, clientY: 90, deltaY: -50, ctrlKey: true, shiftKey: true });
  assert.equal(w1.prevented, true);
  assert.equal(h.wheelCalls.length, 0);
  assert.equal(h.pinchCalls.length, 2);
  assert.deepEqual(h.pinchCalls[0], { phase: 1, x: 120, y: 90, mag: 0, mods: 3 });
  assert.equal(h.pinchCalls[1].phase, 2);
  near(h.pinchCalls[1].mag, Math.exp(0.5) - 1);
  assert.equal(h.pinchCalls[1].mods, 3, "pinch mods exclude bit 16");

  const w2 = h.emit("wheel", { clientX: 122, clientY: 92, deltaY: 50, ctrlKey: true });
  assert.equal(w2.prevented, true);
  assert.equal(h.pinchCalls.length, 3);
  near(h.pinchCalls[2].mag, Math.exp(-0.5) - 1);
  assert.equal(h.timers.filter((t) => !t.cleared).length, 1, "previous idle timer replaced");
  assert.equal(h.timers.at(-1).ms, 160);

  h.fireTimers();
  assert.deepEqual(h.pinchCalls[3], { phase: 3, x: 122, y: 92, mag: 0, mods: 2 });
  assert.deepEqual(h.inWinCalls, [42], "idle Ended runs inside inWin(wid)");
}

// 5. Non-ctrl wheel ends active wheelPinch before dispatching cb.wheel; explicit end/abort emit Ended/Cancelled.
{
  const h = makeHarness({ handler: () => true });
  h.emit("wheel", { clientX: 10, clientY: 20, deltaY: -20, ctrlKey: true });
  assert.equal(h.pinchCalls.length, 2);
  const plain = h.emit("wheel", { clientX: 10, clientY: 20, deltaY: 30 });
  assert.equal(plain.prevented, true);
  assert.deepEqual(h.pinchCalls[2], { phase: 3, x: 10, y: 20, mag: 0, mods: 2 });
  assert.equal(h.wheelCalls.length, 1);

  h.emit("wheel", { clientX: 15, clientY: 25, deltaY: -20, ctrlKey: true });
  h.endWheelPinch(3);
  assert.equal(h.pinchCalls.at(-1).phase, 3);

  h.emit("wheel", { clientX: 16, clientY: 26, deltaY: -20, ctrlKey: true });
  h.abortSignal();
  assert.equal(h.pinchCalls.at(-1).phase, 4);

  h.emit("gesturestart", { clientX: 17, clientY: 27, scale: 1.0 });
  h.abortSignal();
  assert.equal(h.pinchCalls.at(-1).phase, 4);
}

// 6. Re-entrant cancel during wheel+ctrlKey Began absorbs event without leaking to cb.wheel.
{
  let h = null;
  h = makeHarness({
    handler: (phase) => {
      if (phase === 1) h.endWheelPinch(4);
      return true;
    },
  });
  const w = h.emit("wheel", { deltaY: -40, ctrlKey: true });
  assert.equal(w.prevented, true);
  assert.equal(h.wheelCalls.length, 0, "re-entrant cancel does not fall back to cb.wheel");
  assert.equal(h.pinchCalls.length, 1);
}

// 7. Extreme deltaY is clamped cleanly without Infinity/NaN.
{
  const h = makeHarness({ handler: () => true });
  h.emit("wheel", { deltaY: -100000, ctrlKey: true });
  assert.equal(Number.isFinite(h.pinchCalls[1].mag), true);
  h.emit("wheel", { deltaY: Number.NaN, ctrlKey: true });
  assert.equal(h.pinchCalls[2].mag, 0);
}

// 8. host.js registers blur, pagehide, visibilitychange, pointerdown, and Control keyup pinch cleanups.
assert.ok(hostSrc.includes("endWheelPinch(3);\n        e.preventDefault();"), "pointerdown ends wheel pinch");
assert.ok(hostSrc.includes("if (e.key === 'Control' || e.code === 'ControlLeft' || e.code === 'ControlRight') endWheelPinch(3);"), "Control keyup ends wheel pinch");
assert.ok(hostSrc.includes("on(win, 'blur', () => { endWheelPinch(4); endSafariPinch(4); menuAsk = null; resetKeys(); });"), "blur cancels pinches");
assert.ok(hostSrc.includes("on(win, 'pagehide', () => { endWheelPinch(4); endSafariPinch(4);"), "pagehide cancels pinches");
assert.ok(hostSrc.includes("if (doc.hidden) { endWheelPinch(4); endSafariPinch(4); resetKeys(); holdLeaves(wid); }"), "visibilitychange(hidden) cancels pinches");

// 9. iOS Safari: active touch pointer suppresses gesturestart/change/end (touches.pion owns touch pinch).
{
  const h = makeHarness({ handler: () => true });
  h.activePointers.set(1, { isTouch: true });
  const s = h.emit("gesturestart", { clientX: 60, clientY: 60, scale: 1.0 });
  const c = h.emit("gesturechange", { clientX: 70, clientY: 70, scale: 1.5 });
  const e = h.emit("gestureend", { clientX: 70, clientY: 70, scale: 1.5 });
  assert.equal(s.prevented, false);
  assert.equal(c.prevented, false);
  assert.equal(e.prevented, false);
  assert.equal(h.pinchCalls.length, 0, "gesture* must not double-emit while a touch pointer is active");
}

// 10. Overlapping Safari gesturestart without gestureend cancels the prior pinch (phase=4) before beginning anew.
{
  const h = makeHarness({ handler: () => true });
  h.emit("gesturestart", { clientX: 30, clientY: 40, scale: 1.0 });
  h.emit("gesturechange", { clientX: 35, clientY: 45, scale: 1.4 });
  h.emit("gesturestart", { clientX: 80, clientY: 90, scale: 1.0 });
  assert.deepEqual(h.pinchCalls[0], { phase: 1, x: 30, y: 40, mag: 0, mods: 0 });
  assert.equal(h.pinchCalls[1].phase, 2);
  assert.deepEqual(h.pinchCalls[2], { phase: 4, x: 35, y: 45, mag: 0, mods: 0 });
  assert.deepEqual(h.pinchCalls[3], { phase: 1, x: 80, y: 90, mag: 0, mods: 0 });
  h.emit("gestureend", { clientX: 82, clientY: 92, scale: 1.1 });
  assert.deepEqual(h.pinchCalls[4], { phase: 3, x: 82, y: 92, mag: 0, mods: 0 });
}

console.log("test-host-pinch: ok (10 cases)");
