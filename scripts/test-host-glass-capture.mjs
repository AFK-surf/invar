#!/usr/bin/env node
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import test from 'node:test';
import vm from 'node:vm';
import { INST, inst, liquid, makeHost } from './test-host-present-lib.mjs';

// Exercise the actual capture and adaptive passes in the host VM. Its clock stays at zero,
// so adNextDt uses the fixed 1/60 s step even when replaying a cached frame.
function scene({ missing = false, shared = false } = {}) {
  const { H } = makeHost({ w: 320, h: 260, instrument: source => source
    .replace('  globalThis.__mbhost = H;', `
      H.changeTexture = () => { for (const s of adSlots) if (s.active) s.lastBd = {}; };
      H.left = () => adSlots.filter(s => s.active).map(s => s.settleLeft);
      H.replay = () => { dirtyTold = true; dirtyWhole = false; dirty = []; return presentCached(true); };
      H.captures = [];
      globalThis.__mbhost = H;`)
    .replace('    rememberCapture(start, s);', `
      rememberCapture(start, s);
      H.captures.push({ reblurred, valid: s.valid });
      if (${missing}) captureKeys.clear();`) });
  function frame(color, ids) {
    const bg = inst(0, 0, 320, 260, 0);
    bg[8] = bg[9] = bg[10] = color;
    const glass = (x, id) => {
      const a = liquid(x, 50, 75, 60, id);
      a[7] = 9;
      return a;
    };
    const shapes = [bg, glass(20, ids[0])];
    if (shared) shapes.push(glass(55, ids[0]));
    shapes.push(glass(104, ids[1]));
    if (ids.length > 2) shapes.push(glass(188, ids[2]));
    H.captures.length = 0;
    H.renderDirty(0, 0, -1, -1);
    assert.equal(H.present(new Float64Array(shapes.flatMap(a => [...a])), shapes.length, 1, 1, 1), 'presented');
    return Array.from(H.captures, c => c.reblurred);
  }
  return { H, frame };
}

for (const shared of [false, true]) {
  test(`renumbering nested captures preserves the blur and settled slots (shared=${shared})`, () => {
    const { H, frame } = scene({ shared });
    assert.deepEqual(frame(0.18, [-1, -2, -3]), [true, true, true]);
    assert.deepEqual(frame(0.18, [-2, -3, -4]), [false, false, false]);
    assert.deepEqual([...H.left()], shared ? [0, 0, 0, 0] : [0, 0, 0]);
  });
}

test('a different texture for the same verified capture does not restart settling', () => {
  const { H, frame } = scene();
  frame(0.18, [-1, -2]);
  H.changeTexture();
  assert.deepEqual(frame(0.18, [-1, -2]), [false, false]);
  assert.deepEqual([...H.left()], [0, 0]);
});

test('changed background restarts all three settling timers for 420 ms', () => {
  const { H, frame } = scene();
  frame(0.18, [-1, -2, -3]);
  assert.deepEqual(frame(0.82, [-1, -2, -3]), [true, true, true]);
  assert.deepEqual([...H.left()], [0.42, 0.42, 0.42]);
});

test('an unresolved child misses the cache but replay cannot extend settling forever', () => {
  const { H, frame } = scene({ missing: true });
  frame(0.16, [-1, -2]);
  frame(0.86, [-1, -2]);
  assert.deepEqual(Array.from(H.captures, c => c.valid), [true, false]);
  assert.deepEqual([...H.left()], [0.42, 0.42]);
  for (let i = 0; i < 32; i++) H.replay();
  assert.deepEqual([...H.left()], [0, 0]);
});

const source = readFileSync(new URL('../web/host.js', import.meta.url), 'utf8');
function extract(name) {
  const i = source.indexOf('  function ' + name + '(');
  assert.ok(i >= 0, 'missing ' + name);
  return source.slice(i, source.indexOf('\n  }', i) + 4);
}

for (const conflict of [false, true]) {
  test((conflict ? 'conflicting captures' : 'a self reference') + ' cannot seed a cache entry', () => {
    const f32 = new Float32Array(3 * INST);
    f32[20] = f32[INST + 20] = -1;
    f32[2 * INST + 20] = conflict ? -2 : -1;
    const ctx = { INST, f32, captureKeys: new Map(), underIdx: [0], underPicked: 1, underNowN: INST, underRowsN: 0 };
    vm.runInNewContext(['rememberCapture', 'slotKeep'].map(extract).join('\n'), ctx);
    ctx.rememberCapture(0, { valid: true, key: [] });
    if (conflict) ctx.rememberCapture(1, { valid: true, key: [] });
    const slot = { valid: false };
    ctx.slotKeep(slot, { shape: [], rad: [], n: 0 }, [], 2);
    assert.equal(slot.valid, false);
  });
}

test('partial redraw rejects a parent when an independent capture reuses a child ID', () => {
  const captures = [];
  const { H } = makeHost({ w: 800, h: 500, dpr: 2, instrument: source => source
    .replace('    rememberCapture(start, s);', `
      rememberCapture(start, s);
      H.record(f32[start * INST + 20], reblurred, damageHits.has(start));`) });
  H.record = (tid, reblurred, damageHit) => captures.push({ tid, reblurred, damageHit });
  function draw(child, parent, split) {
    const shapes = [inst(0, 0, 800, 500, 0), liquid(20, 50, 75, 60, child)];
    H.renderDirty(60, 60, 90, 30);
    if (split) {
      shapes.push(liquid(650, 350, 75, 60, -5));
      H.renderDirty(650, 350, 75, 60);
    }
    shapes.push(liquid(55, 50, 75, 60, child), liquid(104, 50, 75, 60, parent));
    captures.length = 0;
    assert.equal(H.present(new Float64Array(shapes.flatMap(a => [...a])), shapes.length, 1, 1, 1), 'presented');
    return captures.find(c => c.tid === parent);
  }
  draw(-1, -2, false);
  assert.deepEqual(draw(-1, -2, false), { tid: -2, reblurred: false, damageHit: true });
  assert.deepEqual(draw(-3, -4, true), { tid: -4, reblurred: true, damageHit: false });
});
