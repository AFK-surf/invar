#!/usr/bin/env node
// Web host: how long a finger's hold come due still waits for what the finger did while the page's thread was stuck
// (web/host.js holdBegins / holdBeat / holdLeaves / H.touchHoldWaitMs): nothing on a page going on as it should, a rest after the
// thread is free again, once for a press; and no beat left once the finger is gone.
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { fileURLToPath } from "node:url";
import { dirname, join } from "node:path";
import vm from "node:vm";

const src = readFileSync(join(dirname(fileURLToPath(import.meta.url)), "..", "web/host.js"), "utf8");
const from = src.indexOf("  const HOLD_BEAT_MS"), last = src.indexOf("  H.touchHoldWaitMs = ");
const to = src.indexOf("\n  };\n", last) + 5;
assert.ok(from >= 0 && last > from && to > last, "web/host.js has the hold's wait");

// A page's clock and its beat, which comes late when the thread is stuck and then once, as a timer's does.
function page() {
  const p = { now: 1000, beat: null, due: 0, H: {} };
  const ctx = vm.createContext({
    Math, H: p.H, shotAt: -1,
    performance: { now: () => p.now },
    setTimeout(f, ms) { p.beat = f; p.due = p.now + ms; return 1; },
    clearTimeout() { p.beat = null; },
  });
  vm.runInContext(`let stopped = false;\n${src.slice(from, to)}\nglobalThis.begins = holdBegins; globalThis.leaves = holdLeaves; globalThis.stop = () => { stopped = true; holdEnds(); };`, ctx);
  p.down = (at = p.now) => ctx.begins(0, 1, at);
  p.up = () => ctx.leaves(0, 1);
  p.stop = ctx.stop;
  const beats = () => { if (p.beat && p.now >= p.due) { const f = p.beat; p.beat = null; f(); } };
  p.free = (ms) => { for (const end = p.now + ms; p.now < end;) { p.now += 1; beats(); } };
  p.stuck = (ms, told = true) => { p.now += ms; if (told) beats(); };
  p.wait = () => p.H.touchHoldWaitMs();
  return p;
}

{ // a page that is never stuck: no wait, whenever asked
  const p = page(); p.down();
  for (let i = 0; i < 100; i++) { p.free(16); assert.equal(p.wait(), 0); }
}
for (const beats of [true, false]) { // stuck past the hold: a rest from when it is free, a frame before the beat or after
  const p = page(); p.down(); p.free(30); p.stuck(700, beats);
  assert.equal(p.wait(), 100);
  p.free(60); assert.equal(p.wait(), 40);
  p.free(40); assert.equal(p.wait(), 0);
}
{ // the first frame late, the thread long free by it: the whole rest from there, and none once that is long ago
  let p = page(); p.down(); p.free(20); p.stuck(370); p.free(170);
  assert.equal(p.wait(), 100);
  p.free(60); assert.equal(p.wait(), 40);
  p.free(40); assert.equal(p.wait(), 0);
  p = page(); p.down(); p.stuck(200); p.free(260); assert.equal(p.wait(), 0);
}
{ // stuck as it came down
  const p = page(); p.down(p.now - 300);
  assert.equal(p.wait(), 100);
}
{ // stuck again and again: one rest, never another for this press
  const p = page(); p.down(); p.stuck(450); assert.equal(p.wait(), 100);
  p.stuck(200); assert.equal(p.wait(), 0);
  for (let i = 0; i < 10; i++) { p.stuck(200); assert.equal(p.wait(), 0); }
  p.up(); p.free(50); p.down(); p.stuck(450); assert.equal(p.wait(), 100, "the next press has its own");
}
{ // no finger (a mouse, a finger gone): no wait and no beat
  const p = page(); assert.equal(p.wait(), 0);
  p.down(); p.up(); p.free(50); assert.equal(p.beat, null); p.stuck(500); assert.equal(p.wait(), 0);
  p.down(); p.stop(); assert.equal(p.beat, null); assert.equal(p.wait(), 0);
}
console.log("test-host-touch-hold: ok");
