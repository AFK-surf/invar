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

function supersetHarness({ w = 400, h = 240, dpr = 1 } = {}) {
  const { H } = makeHost({ w, h, dpr, instrument: source => source
    .replace('  globalThis.__mbhost = H;', `
      H.capLog = [];
      H.adUpdateRuns = 0;
      H.readGmap = () => Array.from(gmap);
      H.readGuvc = () => Array.from(guvc);
      globalThis.__mbhost = H;`)
    .replace('    if (adRan) adRunUpdates(adPend, adCurDt);', `
      if (adRan) { H.adUpdateRuns++; adRunUpdates(adPend, adCurDt); }`)
    .replace('    rememberCapture(start, s);', `
      rememberCapture(start, s);
      H.capLog.push({
        tid: f32[start * INST + 20] | 0,
        reblurred,
        req: { px0: m.px0, pb0: m.pb0, w: m.w, h: m.h },
        slot: s.grab ? { px0: s.grab.px0, pb0: s.grab.pb0, w: s.grab.w, h: s.grab.h, bw: s.bw, bh: s.bh } : null,
        valid: s.valid,
      });`) });
  const run = (shapes, dirty = null) => {
    H.capLog.length = 0;
    if (dirty) {
      for (const [x, y, dw, dh] of dirty) H.renderDirty(x, y, dw, dh);
    } else {
      H.renderDirty(0, 0, -1, -1);
    }
    assert.equal(H.present(new Float64Array(shapes.flatMap(a => [...a])), shapes.length, 1, 1, 1), 'presented');
    return H.capLog.slice();
  };
  return { H, run };
}

test('superset cache: moving clear lens over static backdrop inflates once and hits sub-rect with exact uvc clamp', () => {
  const { H, run } = supersetHarness({ w: 400, h: 240, dpr: 1 });
  const bg = inst(0, 0, 400, 240, 0);
  bg[8] = 0.2; bg[9] = 0.4; bg[10] = 0.6;
  const clearLens = (x) => {
    const a = liquid(x, 80, 56, 36, -1);
    a[7] = 0; a[11] = 0; a[14] = 0;
    return a;
  };
  // Frame 1: cold miss, tight capture (no inflation on frame 1).
  const f1 = run([bg, clearLens(40)]);
  assert.equal(f1[0].reblurred, true);
  assert.equal(f1[0].slot.w, f1[0].req.w);
  // Frame 2: lens moves right over unchanged backdrop -> inflates superset once.
  const f2 = run([bg, clearLens(64)]);
  assert.equal(f2[0].reblurred, true);
  assert.ok(f2[0].slot.w > f2[0].req.w, `expected inflated superset width > ${f2[0].req.w}, got ${f2[0].slot.w}`);
  // Frames 3..8: travel right and reverse left inside the superset -> 100% cache hit, exact sub-rect uvc clamp.
  for (const x of [88, 120, 160, 210, 150, 72]) {
    const fn = run([bg, clearLens(x)]);
    assert.equal(fn[0].reblurred, false, `expected superset sub-rect hit at x=${x}`);
    const req = fn[0].req, slot = fn[0].slot;
    const ox = req.px0 - slot.px0, ob = req.pb0 - slot.pb0;
    const uvc = H.readGuvc();
    assert.ok(Math.abs(uvc[0] - (ox + 0.5) / slot.bw) < 1e-6);
    assert.ok(Math.abs(uvc[1] - (ob + 0.5) / slot.bh) < 1e-6);
    assert.ok(Math.abs(uvc[2] - (ox + req.w - 0.5) / slot.bw) < 1e-6);
    assert.ok(Math.abs(uvc[3] - (ob + req.h - 0.5) / slot.bh) < 1e-6);
  }
});

test('superset cache: dynamic backdrop change inside superset invalidates cleanly', () => {
  const { run } = supersetHarness({ w: 400, h: 240, dpr: 1 });
  const bg = inst(0, 0, 400, 240, 0);
  const badge = (c) => { const r = inst(220, 90, 24, 24, 0); r[8] = c; r[9] = 0.2; r[10] = 0.2; return r; };
  const clearLens = (x) => { const a = liquid(x, 80, 56, 36, -1); a[7] = 0; a[11] = 0; a[14] = 0; return a; };
  run([bg, badge(0.2), clearLens(40)]);
  run([bg, badge(0.2), clearLens(64)]); // inflates superset covering x=220
  assert.equal(run([bg, badge(0.2), clearLens(96)])[0].reblurred, false);
  // Mutate badge inside superset (even though lens at x=96 does not overlap badge at x=220 yet).
  assert.equal(run([bg, badge(0.9), clearLens(96)])[0].reblurred, true, 'change inside superset must invalidate');
});

test('superset cache: nested child capture change inside superset invalidates parent', () => {
  const { run } = supersetHarness({ w: 400, h: 240, dpr: 1 });
  const bg = inst(0, 0, 400, 240, 0);
  const dot = (c) => { const r = inst(200, 88, 20, 20, 0); r[8] = c; r[9] = 0.1; r[10] = 0.1; return r; };
  const child = () => { const a = liquid(190, 80, 48, 36, -1); a[7] = 4; return a; };
  const parent = (x) => { const a = liquid(x, 80, 56, 36, -2); a[7] = 0; a[11] = 0; a[14] = 0; return a; };
  run([bg, dot(0.1), child(), parent(40)]);
  run([bg, dot(0.1), child(), parent(64)]); // parent inflates over child at x=190
  const hit = run([bg, dot(0.1), child(), parent(92)]).find(c => c.tid === -2);
  assert.equal(hit.reblurred, false);
  const inv = run([bg, dot(0.95), child(), parent(92)]).find(c => c.tid === -2);
  assert.equal(inv.reblurred, true, 'nested child capture change inside superset must invalidate parent');
});

test('superset cache: partial dirty redraw clamps superset strictly to cut', () => {
  const { run } = supersetHarness({ w: 400, h: 240, dpr: 1 });
  const bg = inst(0, 0, 400, 240, 0);
  const clearLens = (x) => { const a = liquid(x, 80, 56, 36, -1); a[7] = 0; a[11] = 0; a[14] = 0; return a; };
  // Frame 1 (partial dirty -> allocates retained cv and performs whole initial draw)
  run([bg, clearLens(40)], [[20, 60, 100, 80]]);
  // Frame 2 (true partial redraw with cvOk=true and cut tightly around [50..160] x [60..140]):
  // superset must never exceed cut bounds.
  const f2 = run([bg, clearLens(72)], [[50, 60, 110, 80]]);
  assert.equal(f2[0].reblurred, true);
  assert.ok(f2[0].slot.px0 >= 49 && f2[0].slot.px0 + f2[0].slot.w <= 161,
    `partial-redraw superset must stay within cut [49..161], got [${f2[0].slot.px0}..${f2[0].slot.px0 + f2[0].slot.w}]`);
});

test('superset cache: all-miss changing backdrop never inflates capture size', () => {
  const { run } = supersetHarness({ w: 400, h: 240, dpr: 1 });
  const clearLens = (x) => { const a = liquid(x, 80, 56, 36, -1); a[7] = 0; a[11] = 0; a[14] = 0; return a; };
  // Case A: static glass over scrolling/changing backdrop.
  for (let i = 0; i < 4; i++) {
    const bg = inst(0, 0, 400, 240, 0);
    bg[8] = 0.2 + i * 0.2;
    const f = run([bg, clearLens(60)]);
    assert.equal(f[0].reblurred, true);
    assert.equal(f[0].slot.w, f[0].req.w);
    assert.equal(f[0].slot.h, f[0].req.h);
  }
  // Case B: moving glass while backdrop also changes every frame.
  for (let i = 0; i < 4; i++) {
    const bg = inst(0, 0, 400, 240, 0);
    bg[9] = 0.25 + i * 0.2;
    const f = run([bg, clearLens(60 + i * 24)]);
    assert.equal(f[0].reblurred, true);
    assert.equal(f[0].slot.w, f[0].req.w);
    assert.equal(f[0].slot.h, f[0].req.h);
  }
});

test('superset cache: moving adaptive regular glass over cached superset triggers adaptive update', () => {
  const { H, run } = supersetHarness({ w: 400, h: 240, dpr: 1 });
  const bgL = inst(0, 0, 200, 240, 0); bgL[8] = bgL[9] = bgL[10] = 0.92;
  const bgR = inst(200, 0, 200, 240, 0); bgR[8] = bgR[9] = bgR[10] = 0.08;
  const regGlass = (x) => { const a = liquid(x, 80, 64, 44, -1); a[7] = 6; a[11] = 0.35; a[14] = -1; return a; };
  run([bgL, bgR, regGlass(40)]);
  run([bgL, bgR, regGlass(56)]); // inflates superset covering both halves
  // Let adaptive settling run a frame, then move across the cached superset: must hit blur cache AND run adUpdate.
  const before = H.adUpdateRuns;
  const f3 = run([bgL, bgR, regGlass(100)]);
  assert.equal(f3[0].reblurred, false, 'moving adaptive regular glass should hit inflated superset blur');
  assert.ok(H.adUpdateRuns > before, 'moving adaptive glass over cached superset must re-run adaptive luminance update');
});

test('superset cache: disjoint move with changed prev backdrop does not poison slot fingerprint', () => {
  const { run } = supersetHarness({ w: 600, h: 250, dpr: 1 });
  const clearLens = (x) => { const a = liquid(x, 80, 56, 36, -1); a[7] = 0; a[11] = 0; a[14] = 0; return a; };
  const bg = (r) => { const b = inst(0, 0, 600, 250, 0); b[8] = r; b[9] = 0.2; b[10] = 0.25; return b; };
  const red = () => { const r = inst(334, 84, 24, 24, 0); r[8] = 0.95; r[9] = 0.1; r[10] = 0.1; return r; };
  // Frame 1: cache prev at x=40 over bg(0.2).
  run([bg(0.2), clearLens(40)]);
  // Frame 2: jump disjointly to x=318 over bg(0.3) + red block at x=334 (slotFind underDirty=false,
  // maybeInflateGrab overwrites underNow with prev.grab and returns null).
  const f2 = run([bg(0.3), red(), clearLens(318)]);
  assert.equal(f2[0].reblurred, true);
  assert.equal(f2[0].slot.w, f2[0].req.w, 'disjoint jump with changed prev must not inflate');
  // Frame 3: stay at x=318 with red block still present -> must HIT unpoisoned slot.
  const f3 = run([bg(0.3), red(), clearLens(318)]);
  assert.equal(f3[0].reblurred, false, 'frame 3 at unchanged new rect must hit unpoisoned slot');
  // Frame 4: remove red block at x=334 -> must INVALIDATE (would false-hit if f2 kept prev fingerprint).
  const f4 = run([bg(0.3), clearLens(318)]);
  assert.equal(f4[0].reblurred, true, 'frame 4 after removing red block under new rect must invalidate');
});

test('superset cache: slow 0.25pt drift accumulates from last sampled box and triggers adaptive update', () => {
  const { H, run } = supersetHarness({ w: 400, h: 240, dpr: 1 });
  const bgL = inst(0, 0, 200, 240, 0); bgL[8] = bgL[9] = bgL[10] = 0.92;
  const bgR = inst(200, 0, 200, 240, 0); bgR[8] = bgR[9] = bgR[10] = 0.08;
  const regGlass = (x) => { const a = liquid(x, 80, 64, 44, -1); a[7] = 6; a[11] = 0.35; a[14] = -1; return a; };
  run([bgL, bgR, regGlass(150)]);
  run([bgL, bgR, regGlass(154)]); // inflates superset
  // Advance enough frames for adaptive settleLeft to reach 0.
  for (let i = 0; i < 40; i++) run([bgL, bgR, regGlass(154)]);
  const settledRuns = H.adUpdateRuns;
  // Creep 0.25pt/frame: first two steps (0.25, 0.50) stay <= 0.5pt; third step (0.75pt > 0.5pt) must trigger!
  run([bgL, bgR, regGlass(154.25)]);
  run([bgL, bgR, regGlass(154.50)]);
  run([bgL, bgR, regGlass(154.75)]);
  assert.ok(H.adUpdateRuns > settledRuns, 'cumulative 0.75pt slow drift must trigger adaptive update');
});

test('superset cache: wide strip moving vertically respects maxArea budget', () => {
  const { run } = supersetHarness({ w: 4096, h: 2160, dpr: 1 });
  const bg = inst(0, 0, 4096, 2160, 0);
  const strip = (y) => { const a = liquid(16, y, 4064, 96, -1); a[7] = 0; a[11] = 0; a[14] = 0; return a; };
  run([bg, strip(400)]);
  const f2 = run([bg, strip(460)]);
  const maxArea = Math.max(f2[0].req.w * f2[0].req.h * 8, 524288);
  assert.ok(f2[0].slot.w * f2[0].slot.h <= maxArea,
    `inflated area ${f2[0].slot.w * f2[0].slot.h} must not exceed maxArea ${maxArea}`);
});

test('superset cache: dual-scale glass (blur=1.2/1.8/2.25/3.0 @ 1x & 2x) stays exact-rect while non-dual blur=6 inflates', () => {
  for (const dpr of [1, 2]) {
    const { run } = supersetHarness({ w: 360, h: 180, dpr });
    const bg = inst(0, 0, 360, 180, 0);
    for (const [idx, b] of [1.2, 1.8, 2.25, 3.0].entries()) {
      const tid = -(10 + idx);
      const dual = (x) => { const a = liquid(x, 60, 100, 60, tid); a[7] = b; a[11] = 0.35; a[14] = 0; return a; };
      run([bg, dual(60)]);
      const f2 = run([bg, dual(60 + 1 / dpr)]);
      assert.equal(f2[0].reblurred, true);
      assert.equal(f2[0].slot.w, f2[0].req.w, `dpr=${dpr} dual-scale blur=${b} must not inflate`);
      const f3 = run([bg, dual(60 + 3 / dpr)]);
      assert.equal(f3[0].reblurred, true, `dpr=${dpr} dual-scale blur=${b} moving must not sub-rect hit`);
    }
    const g6 = (x) => { const a = liquid(x, 60, 100, 60, -20); a[7] = 6.0; a[11] = 0.35; a[14] = 0; return a; };
    run([bg, g6(60)]);
    const g2 = run([bg, g6(60 + 1 / dpr)]);
    assert.equal(g2[0].reblurred, true);
    assert.ok(g2[0].slot.w > g2[0].req.w, `dpr=${dpr} non-dual blur=6.0 glass should inflate`);
    const g3 = run([bg, g6(60 + 3 / dpr)]);
    assert.equal(g3[0].reblurred, false, `dpr=${dpr} non-dual blur=6.0 glass should hit inflated superset`);
  }
});

test('superset cache: tiny blurred glass sharing tid=-1 does not pin or inflate from oversized (>8x) full-page slot', () => {
  const { run } = supersetHarness({ w: 400, h: 300, dpr: 2 });
  const bg = inst(0, 0, 400, 300, 0);
  const full = () => { const a = liquid(2, 2, 396, 296, -1); a[7] = 1.0; a[11] = 0.0; a[14] = 0; return a; };
  const tiny = () => { const a = liquid(180, 130, 20, 20, -1); a[7] = 1.0; a[11] = 0.0; a[14] = 0; return a; };
  run([bg, full()]);
  const f2 = run([bg, tiny()]);
  assert.equal(f2[0].reblurred, true, 'tiny 20x20 blurred glass must not reuse a >8x larger full-page slot');
  assert.equal(f2[0].slot.w, f2[0].req.w, 'tiny 20x20 blurred glass must not inflate from an unrelated >8x slot');
  const f3 = run([bg, tiny()]);
  assert.equal(f3[0].reblurred, false, 'next frame of tiny glass must hit its own compact slot');
});
