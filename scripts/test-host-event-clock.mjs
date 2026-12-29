#!/usr/bin/env node
// Web host pointer event times (web/host.js evWin / evClock / ptr): an event that comes in a window opened beside the
// page carries a timeStamp on that window's own performance clock, whose timeOrigin is later than the page's. Its time
// is told the app on the page's clock (H.now's, a frame's tickSlot's), so a press in the second window is never read as
// before the frames drawn around it; the page's own events, coalesced samples' fallback times and windows that give
// no timeOrigin are told as they were.
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { fileURLToPath } from "node:url";
import { dirname, join } from "node:path";
import vm from "node:vm";

const root = join(dirname(fileURLToPath(import.meta.url)), "..");
const hostSrc = readFileSync(join(root, "web/host.js"), "utf8");

// The functions as host.js has them, whole, from their `function` line to the first line closing them at their indent.
function take(name) {
  const start = hostSrc.indexOf(`  function ${name}(`);
  assert.ok(start >= 0, `web/host.js defines ${name}`);
  const end = hostSrc.indexOf("\n  }\n", start);
  assert.ok(end > start, `${name} ends`);
  return hostSrc.slice(start, end + 4);
}

const page = { performance: { timeOrigin: 1_000_000 } };
page.window = page;
const ctx = vm.createContext({ window: page, performance: page.performance, Number });
const told = [];
vm.runInContext(
  [
    take("evWin"),
    take("evClock"),
    "  let rectValid = true, rectLeft = 0, rectTop = 0;",
    "  function pos(e) { return [e.clientX - rectLeft, e.clientY - rectTop]; }",
    "  let cb = null, stopped = false, winActive = 0, fingersSaidAt = -1, toldAt = -1, FRAME_WORKER = false, PAGE_FINGERS = false, H = {};",
    take("ptr").replace("  let evT = -1;\n", ""),
    "  globalThis.setCb = (c) => { cb = c; };",
    "  globalThis.ptr = ptr; globalThis.evClock = evClock; globalThis.evWin = evWin;",
  ].join("\n").replace("  function ptr(", "  let evT = -1;\n  globalThis.evNow = () => evT;\n  function ptr("),
  ctx,
);
ctx.setCb({ pointer: (kind, x, y, button) => told.push({ kind, x, y, button, t: ctx.evNow() }) });

// A window opened 250.5 ms after the page: its clock reads 250.5 ms less than the page's at the same instant.
const beside = { performance: { timeOrigin: 1_000_250.5 } };
const besideDoc = { defaultView: beside };

// 1. the page's own event: its time as it is
ctx.ptr(0, { clientX: 3, clientY: 4, timeStamp: 1000, view: page }, 0);
assert.deepEqual(told.at(-1), { kind: 0, x: 3, y: 4, button: 0, t: 1000 });

// 2. an event of the window beside it, by its view: on the page's clock
ctx.ptr(0, { clientX: 5, clientY: 6, timeStamp: 1000, view: beside }, 0);
assert.equal(told.at(-1).t, 1250.5, "a second window's press told on the page's clock");

// 3. by its target's document where the event has no view (a pointer event made by script)
ctx.ptr(1, { clientX: 1, clientY: 1, timeStamp: 40, view: null, target: { ownerDocument: besideDoc } }, 0);
assert.equal(told.at(-1).t, 290.5, "its target's document's window");

// 4. a coalesced sample with no time of its own: its event's time, its event's window
ctx.ptr(14, { clientX: 1, clientY: 1, timeStamp: 0, view: null }, 7, 500, beside);
assert.equal(told.at(-1).t, 750.5, "a coalesced sample's fallback time on the page's clock");
assert.equal(told.at(-1).button, 7);

// 5. a window giving no timeOrigin (an old engine), or no time at all: as it was, never NaN
const bare = { performance: {} };
ctx.ptr(0, { clientX: 0, clientY: 0, timeStamp: 33, view: bare }, 0);
assert.equal(told.at(-1).t, 33);
ctx.ptr(0, { clientX: 0, clientY: 0, timeStamp: 0, view: beside }, 0);
assert.equal(told.at(-1).t, 0, "no time: none made up");

// 6. two windows' presses at the same instant read alike on the page's clock (the second window's later origin)
const instant = 1_002_000;
ctx.ptr(0, { clientX: 0, clientY: 0, timeStamp: instant - page.performance.timeOrigin, view: page }, 0);
const a = told.at(-1).t;
ctx.ptr(0, { clientX: 0, clientY: 0, timeStamp: instant - beside.performance.timeOrigin, view: beside }, 0);
assert.equal(told.at(-1).t, a, "the same instant in either window, the same time");

// 7. no time is left set once the app has handled the event
assert.equal(ctx.evNow(), -1);

console.log("test-host-event-clock: ok (7 cases)");
