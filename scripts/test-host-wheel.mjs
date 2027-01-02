#!/usr/bin/env node
// Web host wheel handler (web/host.js onInput(el, 'wheel', ...)): Shift + vertical wheel is
// normalized to horizontal scrolling where the browser has not already mapped it to deltaX
// (Windows / Linux), matching the Windows and Linux native hosts while keeping modifier bits and
// existing preventDefault() / deltaMode behavior intact.
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { fileURLToPath } from "node:url";
import { dirname, join } from "node:path";
import vm from "node:vm";

const root = join(dirname(fileURLToPath(import.meta.url)), "..");
const hostSrc = readFileSync(join(root, "web/host.js"), "utf8");

// Confirm there is a single wheel listener in web/host.js that dispatches cb.wheel
// (the other two 'wheel' listeners in slotPage/setupPage only sync modsNow passively) and extract it verbatim.
const marker = "      onInput(el, 'wheel', (e) => {";
const start = hostSrc.indexOf(marker);
assert.ok(start >= 0, "web/host.js registers a wheel listener via onInput");
assert.equal(hostSrc.indexOf("onInput(el, 'wheel'", start + marker.length), -1, "single cb.wheel listener in web/host.js");
const endMarker = "      }, withSignal({ passive: false }, signal));";
const end = hostSrc.indexOf(endMarker, start);
assert.ok(end > start, "wheel listener ends as expected");
const wheelSnippet = hostSrc.slice(start, end + endMarker.length);

const cssH = 720;
const sentinelSignal = { aborted: false };
let registered = null;
const told = [];
let nextWheelKept = true;

const ctx = vm.createContext({
  el: {},
  signal: sentinelSignal,
  cssH,
  pos: (e) => [e.clientX ?? 12, e.clientY ?? 34],
  prewarmPlan: { wheelUntil: 0 },
  PREWARM_DELAY_MS: 250,
  glyphAheadWheelUntil: 0,
  GLYPH_AHEAD_WHEEL_MS: 120,
  performance: { now: () => 1000 },
  H: { wheelKept: false },
  cb: {
    wheel: (x, y, dx, dy, phase) => {
      told.push({ x, y, dx, dy, phase, wheelKeptAtCall: ctx.H.wheelKept });
      ctx.H.wheelKept = nextWheelKept;
    },
  },
  withSignal: (opts, signal) => ({ ...opts, signal }),
  handleWheelPinch: () => false,
  endWheelPinch: () => {},
  onInput: (_el, type, fn, opts) => {
    registered = { type, fn, opts };
  },
});

vm.runInContext(wheelSnippet, ctx, { filename: "web/host.js#wheel" });
assert.ok(registered && registered.type === "wheel", "wheel handler registered");
assert.equal(registered.opts.passive, false, "wheel listener stays non-passive");
assert.equal(registered.opts.signal, sentinelSignal, "wheel listener forwards AbortSignal");

function sendWheel(init = {}, wheelKept = true) {
  nextWheelKept = wheelKept;
  ctx.H.wheelKept = false;
  let prevented = false;
  const before = told.length;
  const ev = {
    clientX: 12,
    clientY: 34,
    deltaX: 0,
    deltaY: 0,
    deltaMode: 0,
    shiftKey: false,
    ctrlKey: false,
    altKey: false,
    metaKey: false,
    preventDefault() { prevented = true; },
    ...init,
  };
  registered.fn(ev);
  assert.equal(told.length, before + 1, "cb.wheel called exactly once per wheel event");
  return { ...told.at(-1), prevented };
}

// 1. Windows/Linux pixel-mode Shift + vertical wheel (deltaMode 0): mapped to horizontal, shift bit kept.
{
  const down = sendWheel({ shiftKey: true, deltaMode: 0, deltaX: 0, deltaY: 100 });
  assert.deepEqual(
    { dx: down.dx, dy: down.dy, phase: down.phase, prevented: down.prevented },
    { dx: 100, dy: 0, phase: 1 << 4, prevented: true },
    "Shift + wheel down (deltaMode 0) scrolls right",
  );
  assert.equal((down.phase >>> 4) & 1, 1, "shift modifier bit stays set");
  assert.equal(down.wheelKeptAtCall, true, "wheelKept resets to true before cb.wheel");

  const up = sendWheel({ shiftKey: true, deltaMode: 0, deltaX: 0, deltaY: -100 });
  assert.deepEqual(
    { dx: up.dx, dy: up.dy, phase: up.phase, prevented: up.prevented },
    { dx: -100, dy: 0, phase: 1 << 4, prevented: true },
    "Shift + wheel up (deltaMode 0) scrolls left",
  );

  const negZero = sendWheel({ shiftKey: true, deltaMode: 0, deltaX: -0, deltaY: 100 });
  assert.equal(negZero.dx, 100);
  assert.equal(Object.is(negZero.dy, 0), true, "dy is +0 after conversion");
}

// 2. Firefox line-mode Shift + vertical wheel (deltaMode 1): scaled by 16 and keeps notch phase 4.
{
  const line = sendWheel({ shiftKey: true, deltaMode: 1, deltaX: 0, deltaY: 3 });
  assert.deepEqual(
    { dx: line.dx, dy: line.dy, phase: line.phase, prevented: line.prevented },
    { dx: 48, dy: 0, phase: 4 | (1 << 4), prevented: true },
    "Shift + line-mode wheel (deltaMode 1) scales to 48 and preserves phase 4",
  );
}

// 3. Page-mode Shift + vertical wheel (deltaMode 2): scaled by cssH.
{
  const page = sendWheel({ shiftKey: true, deltaMode: 2, deltaX: 0, deltaY: 1 });
  assert.deepEqual(
    { dx: page.dx, dy: page.dy, phase: page.phase, prevented: page.prevented },
    { dx: cssH, dy: 0, phase: 1 << 4, prevented: true },
    "Shift + page-mode wheel (deltaMode 2) scales by cssH",
  );
}

// 4. macOS browser Shift + wheel with non-zero deltaX: passed through without double conversion.
{
  const horiz = sendWheel({ shiftKey: true, deltaMode: 0, deltaX: 100, deltaY: 0 });
  assert.deepEqual(
    { dx: horiz.dx, dy: horiz.dy, phase: horiz.phase, prevented: horiz.prevented },
    { dx: 100, dy: 0, phase: 1 << 4, prevented: true },
    "already-horizontal Shift + wheel kept as-is",
  );

  const diag = sendWheel({ shiftKey: true, deltaMode: 0, deltaX: 50, deltaY: 10 });
  assert.deepEqual(
    { dx: diag.dx, dy: diag.dy, phase: diag.phase, prevented: diag.prevented },
    { dx: 50, dy: 10, phase: 1 << 4, prevented: true },
    "Shift + wheel with both deltaX and deltaY kept as-is",
  );
}

// 5. Ctrl+Shift, Alt+Shift, Meta+Shift + vertical wheel: not converted; Ctrl respects wheelKept.
{
  const ctrlKept = sendWheel({ shiftKey: true, ctrlKey: true, deltaX: 0, deltaY: 100 }, true);
  assert.deepEqual(
    { dx: ctrlKept.dx, dy: ctrlKept.dy, phase: ctrlKept.phase, prevented: ctrlKept.prevented },
    { dx: 0, dy: 100, phase: (1 | 2 | 16) << 4, prevented: true },
    "Ctrl+Shift + wheel stays vertical and prevents default when wheelKept is true",
  );

  const ctrlFree = sendWheel({ shiftKey: true, ctrlKey: true, deltaX: 0, deltaY: 100 }, false);
  assert.deepEqual(
    { dx: ctrlFree.dx, dy: ctrlFree.dy, phase: ctrlFree.phase, prevented: ctrlFree.prevented },
    { dx: 0, dy: 100, phase: (1 | 2 | 16) << 4, prevented: false },
    "Ctrl+Shift + wheel leaves default to browser when wheelKept is false",
  );

  const alt = sendWheel({ shiftKey: true, altKey: true, deltaX: 0, deltaY: 100 });
  assert.deepEqual(
    { dx: alt.dx, dy: alt.dy, phase: alt.phase, prevented: alt.prevented },
    { dx: 0, dy: 100, phase: (1 | 4) << 4, prevented: true },
    "Alt+Shift + wheel stays vertical",
  );

  const meta = sendWheel({ shiftKey: true, metaKey: true, deltaX: 0, deltaY: 100 });
  assert.deepEqual(
    { dx: meta.dx, dy: meta.dy, phase: meta.phase, prevented: meta.prevented },
    { dx: 0, dy: 100, phase: (1 | 8) << 4, prevented: true },
    "Meta+Shift + wheel stays vertical",
  );
}

// 6. Plain vertical and horizontal wheels without Shift: unchanged.
{
  const vert = sendWheel({ deltaMode: 0, deltaX: 0, deltaY: 100 });
  assert.deepEqual(
    { dx: vert.dx, dy: vert.dy, phase: vert.phase, prevented: vert.prevented },
    { dx: 0, dy: 100, phase: 0, prevented: true },
    "plain vertical wheel unchanged",
  );

  const horiz = sendWheel({ deltaMode: 0, deltaX: 40, deltaY: 0 });
  assert.deepEqual(
    { dx: horiz.dx, dy: horiz.dy, phase: horiz.phase, prevented: horiz.prevented },
    { dx: 40, dy: 0, phase: 0, prevented: true },
    "plain horizontal wheel unchanged",
  );
}

// 7. Shift + 0/0 zero-delta wheel: no error, stays 0, 0.
{
  const zero = sendWheel({ shiftKey: true, deltaMode: 0, deltaX: 0, deltaY: 0 });
  assert.deepEqual(
    { dx: zero.dx, dy: zero.dy, phase: zero.phase, prevented: zero.prevented },
    { dx: 0, dy: 0, phase: 1 << 4, prevented: true },
    "Shift + zero-delta wheel stays 0, 0",
  );
}

assert.equal(ctx.prewarmPlan.wheelUntil, 1250, "wheel updates prewarm deferral deadline");
assert.equal(ctx.glyphAheadWheelUntil, 1120, "wheel updates glyph ahead deadline");

console.log("test-host-wheel: ok (7 cases)");
