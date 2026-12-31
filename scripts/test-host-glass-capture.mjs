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
      H.missing = () => drewMissing;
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

test('WebGL2 only captures the scroll edge alongside a gradient and an arrow shadow', () => {
  const { H } = scene();
  const shape = inst(20, 140, 32, 32, 11);
  shape[14] = shape[15] = 32;
  shape[38] = shape[39] = 1;
  const edge = inst(0, 0, 320, 60, 5, -1);
  edge[7] = 8;
  edge[22] = -1;
  edge[54] = 60;
  edge[55] = 36;
  const shapes = [shape, inst(20, 180, 32, 32, 2, -3), inst(156, 0, 8, 60, 0), edge];
  for (const t0 of [-0.125, -1, -1.25, 1, 1.125]) {
    shape[20] = t0;
    shape[21] = shape[22] = 0.5 - t0;
    H.captures.length = 0;
    H.renderDirty(0, 0, -1, -1);
    assert.equal(H.present(new Float64Array(shapes.flatMap(a => [...a])), shapes.length, 1, 1, 1), 'presented');
    assert.equal(H.captures.length, 1, 'capture count at t0=' + t0);
    assert.equal(H.missing(), false, 'missing image at t0=' + t0);
  }
});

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
    f32[5] = f32[INST + 5] = f32[2 * INST + 5] = 6;
    f32[20] = f32[INST + 20] = -1;
    f32[2 * INST + 20] = conflict ? -2 : -1;
    const ctx = { INST, f32, captureKeys: new Map(), underIdx: [0], underPicked: 1, underNowN: INST, underRowsN: 0 };
    vm.runInNewContext(['instTid', 'rememberCapture', 'slotKeep'].map(extract).join('\n'), ctx);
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

test('transparent surface auto-enables through for top-level kind==6 and progressive kind==5 below 0.999 alpha, never internal layers or non-progressive kind==5', () => {
  const seen = [];
  const { H } = makeHost({
    w: 240, h: 160, dpr: 1,
    instrument: s => s
      .replace('  globalThis.__mbhost = H;', `
        H.drawFrameForTest = (n, r, g, b, clearA, clearSurface) => drawFrame(n, r, g, b, false, clearA, canvas.width, canvas.height, dpr, clearSurface);
        H.setTestFrame = (arr, n) => { f32.set(arr); uploadedFor = -1; frameUpload(n); };
        globalThis.__mbhost = H;`)
      .replace('  function slotFill(m, frameClock) {\n    const L = grabBlurred(m);', `
  function slotFill(m, frameClock) {
    const L = grabBlurred(m);
    H.recordSlotFill?.({ kind: m.kind, progressive: !!m.progressive, through: !!m.through, useRgba8Py: !!m.useRgba8Py, fromBlPy: !!(blPy && L === blPy[4]), isRgba8: !!(L && L.format === gl.RGBA8) });`)
      .replace(/    let through = [^;]+;/, m => `${m}
        H.recordThrough?.(kind, through, clearBg, f32[start * INST + 22] < -0.5);`),
  });
  H.recordThrough = (kind, through, clearBg, prog) => seen.push({ kind, through, clearBg, prog });

  const makeScene = (kind, tid, prog = false) => {
    const a = kind === 6 ? liquid(20, 20, 100, 60, tid) : inst(20, 20, 100, 60, 5);
    a[5] = kind; a[6] = 1; a[7] = 6; a[11] = 0.4; a[20] = tid;
    if (prog) a[22] = -1;
    return new Float32Array(a);
  };
  const liq = makeScene(6, -801);
  const frost = makeScene(5, -802, false);
  const progFrost = makeScene(5, -803, true);

  // 1) Top-level transparent surface (clearA=0, clearSurface=true): kind==6 & progressive kind==5 -> through=true, non-progressive kind==5 -> through=false.
  H.setTestFrame(liq, 1);
  seen.length = 0;
  H.drawFrameForTest(1, 0, 0, 0, 0, true);
  assert.ok(seen.length > 0 && seen.every(x => x.kind === 6 && x.through === true), 'top-level clear kind==6: ' + JSON.stringify(seen));

  H.setTestFrame(frost, 1);
  seen.length = 0;
  H.drawFrameForTest(1, 0, 0, 0, 0, true);
  assert.ok(seen.length > 0 && seen.every(x => x.kind === 5 && x.through === false), 'top-level clear kind==5: ' + JSON.stringify(seen));

  H.setTestFrame(progFrost, 1);
  seen.length = 0;
  H.drawFrameForTest(1, 0, 0, 0, 0, true);
  assert.ok(seen.length > 0 && seen.every(x => x.kind === 5 && x.prog === true && x.through === true), 'top-level clear progressive kind==5: ' + JSON.stringify(seen));

  seen.length = 0;
  H.drawFrameForTest(1, 1, 1, 1, 0.9995, true);
  assert.ok(seen.length > 0 && seen.every(x => x.kind === 5 && x.prog === true && x.through === false), 'alpha=0.9995 progressive kind==5: ' + JSON.stringify(seen));

  seen.length = 0;
  H.drawFrameForTest(1, 1, 1, 1, 1, true);
  assert.ok(seen.length > 0 && seen.every(x => x.kind === 5 && x.prog === true && x.through === false), 'opaque progressive kind==5: ' + JSON.stringify(seen));

  seen.length = 0;
  assert.equal(H.layerRender(78, 240, 160, 1, new Float64Array(progFrost), 1), 1);
  assert.ok(seen.length > 0 && seen.every(x => x.kind === 5 && x.prog === true && x.through === false && x.clearBg === false), 'layerRender progressive kind==5: ' + JSON.stringify(seen));

  // 1b) A native view's hole painted before it on an opaque surface: progressive kind==5 -> through=true (frosted opaque,
  // the hole's nothing is a black band); a hole beyond its reach, or non-progressive kind==5 -> through=false.
  const hole = (x, y) => { const a = inst(x, y, 40, 40, 9); a[20] = 8388608 + 7; return a; };
  const throughOf = (h, g) => {
    const got = [];
    H.recordSlotFill = m => got.push(m.through);
    H.setTestFrame(new Float32Array([...h, ...g]), 2);
    H.drawFrameForTest(2, 1, 1, 1, 1, true);
    H.recordSlotFill = null;
    return got;
  };
  assert.deepEqual(throughOf(hole(40, 30), progFrost), [true], 'progressive kind==5 over a hole');
  assert.deepEqual(throughOf(hole(195, 115), progFrost), [false], 'progressive kind==5 clear of the hole');
  assert.deepEqual(throughOf(hole(40, 30), frost), [false], 'non-progressive kind==5 over a hole');

  // 2) Threshold boundary (clearA=0.9995, clearSurface=true) and opaque (clearA=1): kind==6 -> through=false.
  H.setTestFrame(liq, 1);
  seen.length = 0;
  H.drawFrameForTest(1, 1, 1, 1, 0.9995, true);
  assert.ok(seen.length > 0 && seen.every(x => x.kind === 6 && x.through === false), 'alpha=0.9995 kind==6: ' + JSON.stringify(seen));

  seen.length = 0;
  H.drawFrameForTest(1, 1, 1, 1, 1, true);
  assert.ok(seen.length > 0 && seen.every(x => x.kind === 6 && x.through === false), 'opaque kind==6: ' + JSON.stringify(seen));

  // 3) Internal offscreen layer (H.layerRender clears to alpha=0 with clearSurface=false): kind==6 -> through=false.
  const f64 = new Float64Array(liq);
  seen.length = 0;
  assert.equal(H.layerRender(77, 240, 160, 1, f64, 1), 1);
  assert.ok(seen.length > 0 && seen.every(x => x.kind === 6 && x.through === false && x.clearBg === false), 'layerRender kind==6: ' + JSON.stringify(seen));

  // 4) Confirm WebGPU path wires clearSurface=true for main frame, false for layerRender, and guards grabOf with clearSurface && clearAlpha < 0.999.
  const wgpuSrc = readFileSync(new URL('../web/host_webgpu.js', import.meta.url), 'utf8');
  assert.match(wgpuSrc, /grabOf\(start,\s*end,\s*n,\s*donorOf,\s*false,\s*!!\(clearSurface && clearAlpha < 0\.999\)\)/);
  assert.match(wgpuSrc, /scan\.runs,\s*scan\.runsMeta,\s*true,\s*true/);
  assert.match(wgpuSrc, /null,\s*null,\s*false,\s*false/);
});

test('transparent kind==6 and progressive kind==5 run two-pass destination-out (through=2) + SRC_OVER (through=1) per instance, and progressive+through allocates 8-bit alpha pyramids on WebGL2 and WebGPU', () => {
  const ops = [];
  const blPyAllocs = [];
  const slotFormats = [];
  const { H } = makeHost({
    w: 240, h: 160, dpr: 1,
    instrument: s => s
      .replace('  globalThis.__mbhost = H;', `
        H.drawFrameForTest = (n, r, g, b, clearA, clearSurface) => drawFrame(n, r, g, b, false, clearA, canvas.width, canvas.height, dpr, clearSurface);
        H.setTestFrame = (arr, n) => { f32.set(arr); uploadedFor = -1; frameUpload(n); };
        globalThis.__mbhost = H;`)
      .replace('    gl.bindFramebuffer(gl.FRAMEBUFFER, null);\n  }\n  function blPyScratch(j)', `    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
    H.recordBlPyAllocs?.(blPy.map(x => ({ w: x.w, h: x.h, isRgba8: x.format === gl.RGBA8 })));
  }
  function blPyScratch(j)`)
      .replace('  function slotFill(m, frameClock) {\n    const L = grabBlurred(m);', `
  function slotFill(m, frameClock) {
    const L = grabBlurred(m);
    H.recordSlotFill?.({ kind: m.kind, progressive: !!m.progressive, through: !!m.through, useRgba8Py: !!m.useRgba8Py, fromBlPy: !!(blPy && L === blPy[4]), isRgba8: !!(L && L.format === gl.RGBA8) });`)
      .replace('    return s;\n  }\n\n  function slotShow(m, s)', `    H.recordSlotAfterFill?.({ kind: m.kind, progressive: !!m.progressive, through: !!m.through, isRgba8: s.bf === gl.RGBA8 });
    return s;
  }

  function slotShow(m, s)`)
      .replace('                gl.uniform1f(uThr, 2);\n                gl.blendFunc(gl.ZERO, gl.ONE_MINUS_SRC_ALPHA);\n                drawRun(j, 1);', `
                gl.uniform1f(uThr, 2);
                gl.blendFunc(gl.ZERO, gl.ONE_MINUS_SRC_ALPHA);
                H.recordPass?.('destout', gthrough, j);
                drawRun(j, 1);`)
      .replace('                gl.uniform1f(uThr, saved);\n                gl.blendFunc(gl.ONE, gl.ONE_MINUS_SRC_ALPHA);\n                drawRun(j, 1);', `
                gl.uniform1f(uThr, saved);
                gl.blendFunc(gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
                H.recordPass?.('premul', gthrough, j);
                drawRun(j, 1);`),
  });
  H.recordPass = (blend, thr, idx) => ops.push({ blend, thr, idx });
  const fills = [];
  H.recordSlotFill = (info) => fills.push(info);
  H.recordBlPyAllocs = (arr) => blPyAllocs.push(arr);
  H.recordSlotAfterFill = (info) => slotFormats.push(info);

  const makeGlass = (x, kind, tid) => {
    const a = kind === 6 ? liquid(x, 20, 80, 60, tid) : inst(x, 20, 80, 60, 5);
    a[5] = kind; a[6] = 1; a[7] = 6; a[11] = 0.4; a[20] = tid; a[23] = 0;
    return a;
  };
  const twoLiq = new Float32Array([...makeGlass(10, 6, -810), ...makeGlass(60, 6, -810)]);
  H.setTestFrame(twoLiq, 2);
  ops.length = 0;
  H.drawFrameForTest(2, 0, 0, 0, 0, true);
  assert.deepEqual(ops, [
    { blend: 'destout', thr: 2, idx: 0 },
    { blend: 'premul', thr: 1, idx: 0 },
    { blend: 'destout', thr: 2, idx: 1 },
    { blend: 'premul', thr: 1, idx: 1 },
  ]);

  // Opaque surface and non-progressive frosted kind==5 must never trigger Pass 1 destination-out.
  ops.length = 0;
  H.drawFrameForTest(2, 1, 1, 1, 1, true);
  assert.deepEqual(ops, []);

  const frost = new Float32Array(makeGlass(10, 5, -811));
  H.setTestFrame(frost, 1);
  ops.length = 0;
  H.drawFrameForTest(1, 0, 0, 0, 0, true);
  assert.deepEqual(ops, []);

  // Progressive frosted kind==5 (slot 22 < -0.5) on transparent surface runs two-pass destout + premul
  // and routes its blur pyramid & cache slot through 8-bit RGBA8 blPy, while opaque surface stays single-pass on lv.
  const progA = makeGlass(10, 5, -812);
  progA[22] = -1;
  const progFrost = new Float32Array(progA);
  H.setTestFrame(progFrost, 1);
  ops.length = 0;
  fills.length = 0;
  blPyAllocs.length = 0;
  slotFormats.length = 0;
  H.drawFrameForTest(1, 0, 0, 0, 0, true);
  assert.deepEqual(ops, [
    { blend: 'destout', thr: 2, idx: 0 },
    { blend: 'premul', thr: 1, idx: 0 },
  ]);
  assert.ok(fills.length >= 1, 'expected WebGL2 slotFill for transparent progressive kind==5');
  assert.equal(fills[0].fromBlPy, true, 'WebGL2 progressive+through must read blurred result from blPy[4]');
  assert.equal(fills[0].useRgba8Py, true, 'WebGL2 blurGlass/grabBlurred must share useRgba8Py decision');
  assert.equal(fills[0].isRgba8, true, 'WebGL2 progressive+through pyramid & slot must use 8-bit gl.RGBA8');
  assert.ok(blPyAllocs.length >= 1 && blPyAllocs[0].length === 8, 'WebGL2 ensureBlurPy must allocate all 8 pyramid/scratch levels');
  assert.ok(blPyAllocs[0].every(x => x.isRgba8), 'WebGL2 every blPy levelTex (levels 0..3, full, scratch 1..3) must be 8-bit gl.RGBA8: ' + JSON.stringify(blPyAllocs[0]));
  assert.ok(slotFormats.length >= 1 && slotFormats[0].isRgba8, 'WebGL2 cache slot texture after slotFill must be 8-bit gl.RGBA8');

  const progOpaque = makeGlass(10, 5, -813);
  progOpaque[22] = -1;
  H.setTestFrame(new Float32Array(progOpaque), 1);
  ops.length = 0;
  fills.length = 0;
  H.drawFrameForTest(1, 1, 1, 1, 1, true);
  assert.deepEqual(ops, []);
  assert.ok(fills.length >= 1, 'expected WebGL2 slotFill for opaque progressive kind==5');
  assert.equal(fills[0].fromBlPy, false, 'WebGL2 opaque progressive kind==5 must stay on lv[]');
  assert.equal(fills[0].useRgba8Py, false, 'WebGL2 opaque progressive kind==5 must keep useRgba8Py=false');

  // Verify analytical eraseK shader formula in both WebGL2 (divides by cover) and WebGPU (no double-multiply, no eager select 0/0).
  const glSrc = readFileSync(new URL('../web/host.js', import.meta.url), 'utf8');
  assert.match(glSrc, /u_through > 1\.5[\s\S]{0,220}covA - outA[\s\S]{0,80}\/ cover/);
  const glKind5Start = glSrc.indexOf('    if (kind == 5) {');
  const glKind5End = glSrc.indexOf('    #endif', glKind5Start);
  assert.ok(glKind5Start >= 0 && glKind5End > glKind5Start, 'missing WebGL2 kind==5 branch');
  const glKind5 = glSrc.slice(glKind5Start, glKind5End);
  assert.match(glKind5, /prog_glass && u_through > 0\.5/, 'WebGL2 kind==5 must gate new path on prog_glass && u_through > 0.5');
  assert.match(glKind5, /backdrop4\(/, 'WebGL2 kind==5 through path must sample backdrop4');
  assert.match(glKind5, /ga = min\(max\(ga, max\(g3\.r, max\(g3\.g, g3\.b\)\)\), 1\.0\)/, 'WebGL2 kind==5 through path must legalize premul alpha after saturation');
  assert.match(glKind5, /if \(ga > 0\.0 && ga < 1\.0\) ga = clamp\(ga \+ dn, 0\.0, 1\.0\);[\s\S]{0,80}g3 = clamp\(g3 \+ dn, vec3\(0\.0\), vec3\(ga\)\)/, 'WebGL2 kind==5 through path must apply synchronized dither to ga and g3');
  assert.match(glKind5, /u_through > 1\.5[\s\S]{0,260}covA - outA[\s\S]{0,80}\/ cover/, 'WebGL2 kind==5 Pass 1 eraseK must divide by cover');

  const wgpuSrc = readFileSync(new URL('../web/host_webgpu.js', import.meta.url), 'utf8');
  assert.match(wgpuSrc, /u\.opt_f\.x > 1\.5[\s\S]{0,220}var eraseK = 0\.0;[\s\S]{0,80}if \(1\.0 - outA > 1e-4\) \{[\s\S]{0,100}covA - outA[\s\S]{0,120}vec4<f32>\(0\.0, 0\.0, 0\.0, eraseK\)/);
  const wgpuEraseBlock = wgpuSrc.match(/if \(u\.opt_f\.x > 1\.5\) \{[\s\S]*?\n    \}/);
  assert.ok(wgpuEraseBlock && !/\bselect\s*\(/.test(wgpuEraseBlock[0]), 'WGSL eraseK branch must guard division with if, not select()');
  const wgpuKind5Start = wgpuSrc.indexOf('  if (kind == 5) {');
  const wgpuKind5End = wgpuSrc.indexOf('  if (kind == 16', wgpuKind5Start);
  assert.ok(wgpuKind5Start >= 0 && wgpuKind5End > wgpuKind5Start, 'missing WebGPU kind==5 branch');
  const wgpuKind5 = wgpuSrc.slice(wgpuKind5Start, wgpuKind5End);
  assert.match(wgpuKind5, /prog_glass && u\.opt_f\.x > 0\.5/, 'WebGPU kind==5 must gate new path on prog_glass && u.opt_f.x > 0.5');
  assert.match(wgpuKind5, /backdrop4\(/, 'WebGPU kind==5 through path must sample backdrop4');
  assert.match(wgpuKind5, /ga = min\(max\(ga, max\(g3\.r, max\(g3\.g, g3\.b\)\)\), 1\.0\)/, 'WebGPU kind==5 through path must legalize premul alpha after saturation');
  assert.match(wgpuKind5, /if \(ga > 0\.0 && ga < 1\.0\) \{[\s\S]{0,60}ga = clamp\(ga \+ dn, 0\.0, 1\.0\);[\s\S]{0,80}g3 = clamp\(g3 \+ vec3<f32>\(dn\), vec3<f32>\(0\.0\), vec3<f32>\(ga\)\)/, 'WebGPU kind==5 through path must apply synchronized dither to ga and g3');
  const wgpuK5Erase = wgpuKind5.match(/if \(u\.opt_f\.x > 1\.5\) \{[\s\S]*?return vec4<f32>\(0\.0, 0\.0, 0\.0, eraseK\);[\s\S]*?\}/);
  assert.ok(wgpuK5Erase, 'WebGPU kind==5 must have Pass 1 eraseK branch');
  assert.match(wgpuK5Erase[0], /if \(1\.0 - outA > 1e-4\)/, 'WebGPU kind==5 eraseK division must be guarded with if');
  assert.ok(!/\bselect\s*\(/.test(wgpuK5Erase[0]), 'WebGPU kind==5 eraseK must not use select()');
  assert.match(wgpuSrc, /B\.gthrough = 2;\s*uboDirty = true;\s*if \(drawInstRange\(dstOutPipe,/);
  assert.match(wgpuSrc, /glassPipeline\(gk, curFormat, syncCompile, gShort, 'destout'\)/);

  // Execute WebGPU's actual wgpuBlurGlass -> ensureWgpuLevels path with a stubbed makeWgpuTexEntry
  // in a VM to verify every allocated pyramid/scratch texture format (8-bit rgba8unorm for progressive+through,
  // rgb10a2unorm for non-progressive through, rgba8unorm for opaque progressive).
  const ensureStart = wgpuSrc.indexOf('    function ensureWgpuLevels(');
  const ensureEnd = wgpuSrc.indexOf('    function ensureWgpuLensLevels(', ensureStart);
  assert.ok(ensureStart >= 0 && ensureEnd > ensureStart, 'missing ensureWgpuLevels in web/host_webgpu.js');
  const blurStart = wgpuSrc.indexOf('    function wgpuBlurGlass(');
  const blurEnd = wgpuSrc.indexOf('      const [lw, lh] = grabLevels(m);', blurStart);
  assert.ok(blurStart >= 0 && blurEnd > blurStart, 'missing wgpuBlurGlass header in web/host_webgpu.js');
  const wgpuPySrc = `${wgpuSrc.slice(ensureStart, ensureEnd)}\n${wgpuSrc.slice(blurStart, blurEnd)}\n      return 0;\n    }`;
  function runWgpuBlurAlloc(m, targetFmt = 'bgra8unorm') {
    const created = [];
    const ctx = {
      WGPU_TEX_RENDER: 1, WGPU_TEX_BINDING: 2, WGPU_TEX_STORAGE: 4, WGPU_TEX_COPY_SRC: 8, WGPU_TEX_COPY_DST: 16,
      H: { env: () => null },
      st: { blurCsPipes: null },
      isComputeBlurReady: () => false,
      canComputeBlurSg: () => false,
      deferTexDestroy: () => {},
      makeWgpuTexEntry: (w, h, fmt, usage) => {
        created.push({ w, h, format: fmt, usage });
        return { tex: { format: fmt }, view: {}, fmt, w, h };
      },
      wgpuBlitPass: () => 0,
      Map,
      Math,
    };
    const ww = {};
    vm.runInNewContext(`${wgpuPySrc}\nwgpuBlurGlass({}, {}, ww, {}, '${targetFmt}', 240, 160, m, false);`, { ...ctx, ww, m });
    return { created, keys: [...ww.lvSets.keys()], lvFmts: ww.lv.map(x => x.fmt), tmpFmts: ww.lvTmp.filter(Boolean).map(x => x.fmt) };
  }
  const wgProgThrough = runWgpuBlurAlloc({ w: 120, h: 60, k: 2, top: 160, pb0: 0, px0: 0, sg: 2, contained: false, dualScale: false, through: true, progressive: true });
  assert.deepEqual(wgProgThrough.keys, ['bgra8unorm:rgba8unorm'], 'WebGPU progressive+through must select bgra8unorm:rgba8unorm lvSet');
  assert.equal(wgProgThrough.created.length, 8, 'WebGPU ensureWgpuLevels must allocate 5 lv + 3 lvTmp textures');
  assert.equal(wgProgThrough.created[0].format, 'bgra8unorm', 'WebGPU lv[0] keeps targetFmt under through');
  assert.ok(wgProgThrough.created.slice(1).every(t => t.format === 'rgba8unorm'), 'WebGPU every progressive+through pyramid & scratch texture must be 8-bit rgba8unorm: ' + JSON.stringify(wgProgThrough.created));

  const wgNonProgThrough = runWgpuBlurAlloc({ w: 120, h: 60, k: 2, top: 160, pb0: 0, px0: 0, sg: 2, contained: false, dualScale: false, through: true, progressive: false });
  assert.deepEqual(wgNonProgThrough.keys, ['bgra8unorm:rgb10a2unorm'], 'WebGPU non-progressive through stays on rgb10a2unorm');
  assert.ok(wgNonProgThrough.created.slice(1).every(t => t.format === 'rgb10a2unorm'), 'WebGPU non-progressive through pyramid stays rgb10a2unorm');

  const wgOpaqueProg = runWgpuBlurAlloc({ w: 120, h: 60, k: 2, top: 160, pb0: 0, px0: 0, sg: 2, contained: false, dualScale: false, through: false, progressive: true });
  assert.deepEqual(wgOpaqueProg.keys, ['rgba8unorm:rgba8unorm'], 'WebGPU opaque progressive stays on rgba8unorm');
  assert.ok(wgOpaqueProg.created.every(t => t.format === 'rgba8unorm'), 'WebGPU opaque progressive textures stay rgba8unorm');

  const drawGlassCallMatch = wgpuSrc.match(/const res = drawGlass\(kind, gShort, start, drawCount, end, ([^\n]+)\);/);
  assert.ok(drawGlassCallMatch, 'missing drawGlass call in web/host_webgpu.js');
  const evalWgpuTwoPass = new Function('kind', 'arr', 'start', 'INST', 'B', `return Boolean(${drawGlassCallMatch[1]});`);
  const makeTwoPassArr = (kind, prog) => {
    const arr = new Float32Array(INST);
    arr[5] = kind;
    arr[22] = prog ? -1 : 0;
    return arr;
  };
  assert.equal(evalWgpuTwoPass(5, makeTwoPassArr(5, true), 0, INST, { gthrough: 1 }), true, 'WebGPU progressive kind==5 with through=1 must run two-pass');
  assert.equal(evalWgpuTwoPass(5, makeTwoPassArr(5, false), 0, INST, { gthrough: 1 }), false, 'WebGPU non-progressive kind==5 must stay single-pass');
  assert.equal(evalWgpuTwoPass(5, makeTwoPassArr(5, true), 0, INST, { gthrough: 0 }), false, 'WebGPU opaque progressive kind==5 must stay single-pass');
  assert.equal(evalWgpuTwoPass(6, makeTwoPassArr(6, false), 0, INST, { gthrough: 1 }), true, 'WebGPU kind==6 with through=1 must run two-pass');

  const dgStart = wgpuSrc.indexOf('      const drawGlass = (gk, gShort, from, count, until, throughTwoPass = false) => {');
  const dgEnd = wgpuSrc.indexOf('      const drawBandedWgpu = ', dgStart);
  assert.ok(dgStart >= 0 && dgEnd > dgStart, 'missing drawGlass body in web/host_webgpu.js');
  const drawGlassSrc = wgpuSrc.slice(dgStart, dgEnd);
  function runWgpuDrawGlass({ gk = 5, gShort = false, from = 0, count = 2, until = 2, throughTwoPass = true, destoutReady = true }) {
    const calls = [];
    const ctx = {
      WGPU_GLASS_KIND_SET: new Set([5, 6]),
      curFormat: 'bgra8unorm',
      syncCompile: false,
      st: { standView: {} },
      B: { gthrough: 1 },
      uboDirty: false,
      state: { compInsts: [] },
      n: 4,
      arr: new Float32Array(4 * INST),
      pictureKept: () => false,
      glassStandIn: () => new Float32Array(INST),
      glassPipeline: (_gk, _fmt, _sync, _sc, blend = 'premul') => {
        if (blend === 'destout' && !destoutReady) return null;
        return { name: blend };
      },
      getPipelineFor: (k, _fmt, blend = 'premul') => (k === 0 ? { name: 'plain0' } : { name: blend }),
      drawInstRange: (pipe, _view, _mips, first, cnt) => {
        calls.push({ pipe: pipe.name, thr: ctx.B.gthrough, first, count: cnt });
        return 1;
      },
      Set,
    };
    const res = vm.runInNewContext(`${drawGlassSrc}\ndrawGlass(${gk}, ${gShort}, ${from}, ${count}, ${until}, ${throughTwoPass});`, ctx);
    return { res, calls, gthroughAfter: ctx.B.gthrough, missing: ctx.state.glassMissing ? [...ctx.state.glassMissing] : [] };
  }
  const dgTwoPass = runWgpuDrawGlass({ gk: 5, count: 2, until: 2, throughTwoPass: true, destoutReady: true });
  assert.equal(dgTwoPass.res, 1, 'WebGPU drawGlass two-pass must return 1');
  assert.deepEqual(dgTwoPass.calls, [
    { pipe: 'destout', thr: 2, first: 0, count: 1 },
    { pipe: 'premul', thr: 1, first: 0, count: 1 },
    { pipe: 'destout', thr: 2, first: 1, count: 1 },
    { pipe: 'premul', thr: 1, first: 1, count: 1 },
  ], 'WebGPU drawGlass two-pass must issue destout(2) then premul(1) per instance');
  assert.equal(dgTwoPass.gthroughAfter, 1, 'WebGPU drawGlass must restore B.gthrough after two-pass');

  const dgSingle = runWgpuDrawGlass({ gk: 5, count: 2, until: 2, throughTwoPass: false, destoutReady: true });
  assert.deepEqual(dgSingle.calls, [
    { pipe: 'premul', thr: 1, first: 0, count: 2 },
  ], 'WebGPU drawGlass single-pass must issue one premul draw for both instances');

  const dgMissing = runWgpuDrawGlass({ gk: 5, count: 2, until: 2, throughTwoPass: true, destoutReady: false });
  assert.equal(dgMissing.calls.some(c => c.pipe === 'destout' || c.pipe === 'premul'), false, 'WebGPU drawGlass must not invoke glass pipelines when destout is missing');
  assert.deepEqual(dgMissing.calls, [
    { pipe: 'plain0', thr: 1, first: 5, count: 2 },
  ], 'WebGPU drawGlass must fall back to plain0 stand-in fills when destout is missing');
  assert.ok(dgMissing.missing.includes('5:bgra8unorm:destout:0:1'), 'WebGPU drawGlass must record missing destout pipeline');
});

test('WebGPU prescanFrame reserves glassFills and requests destout + kind0 fallback when only premul is ready', () => {
  const wgpuSrc = readFileSync(new URL('../web/host_webgpu.js', import.meta.url), 'utf8');
  const start = wgpuSrc.indexOf('    function prescanFrame(');
  assert.ok(start >= 0, 'missing prescanFrame');
  const end = wgpuSrc.indexOf('\n    }', start);
  assert.ok(end > start, 'missing end of prescanFrame');
  const prescanSrc = wgpuSrc.slice(start, end + 6);

  function runPrescan({ kinds, clearAlpha = 1, clearSurface = true, readyKeys = [], kept = false, kind0Ready = true, fastRectOn = false }) {
    const ready = new Set(readyKeys);
    if (kind0Ready) ready.add('0:bgra8unorm:premul:0:0');
    const asked = [];
    const checkedPipes = [];
    const ctx = {
      INST,
      BLUR_LAYERS: 4,
      WGPU_ALL_INST_KIND_SET: new Set([0, 2, 5, 6, 8, 9, 11, 12, 14, 15]),
      B: { fastRectOn, dpr: 1, firstFrameSubmitted: true },
      st: { fastPipes: new Map() },
      wgpuMinFlat: () => 16,
      getFastPipeline: (name) => (fastRectOn && name === 'rect' ? { fast: true } : null),
      isBasicPipeKind: k => k === 0 || k === 4,
      isBasicMultiKind: () => false,
      needsFullCoreForInst: () => true,
      resetsGlassBinding: () => true,
      liquidKindFor: () => 6,
      isShortClipInst: () => false,
      pictureKept: () => kept,
      hasPipelineReady: (k, fmt, blend, sc, useCore) => ready.has(`${k}:${fmt}:${blend}:${sc ? 1 : 0}:${useCore ? 1 : 0}`),
      getPipelineFor: (k, fmt, blend, _sync, sc, useCore) => {
        const key = `${k}:${fmt}:${blend}:${sc ? 1 : 0}:${useCore ? 1 : 0}`;
        checkedPipes.push(key);
        return ready.has(key) ? { key } : null;
      },
      ensurePipelineAsync: (k, fmt, blend, _sync, sc, useCore) => {
        asked.push(`${k}:${fmt}:${blend}:${sc ? 1 : 0}:${useCore ? 1 : 0}`);
      },
      glassPipeline: (k, fmt, _sync, sc, blend = 'premul') => {
        const key = `${k}:${fmt}:${blend}:${sc ? 1 : 0}:1`;
        asked.push(key);
        return ready.has(key) ? { key } : null;
      },
      scanBatchRun: (arr, i, n) => {
        const k = Math.round(arr[i * INST + 5]);
        let j = i + 1;
        while (j < n && Math.round(arr[j * INST + 5]) === k && (arr[j * INST + 20] | 0) >= 0) j++;
        return { end: j, bandableCount: 0, multi: false, fastTag: fastRectOn && k === 0 ? 'rect' : null, pipeKind: k, allShort: false, runCore: k === 9 };
      },
      Uint32Array,
      Float32Array,
      Math,
    };
    const arr = new Float32Array(kinds.length * INST);
    for (let i = 0; i < kinds.length; i++) {
      const b = i * INST;
      const spec = kinds[i];
      arr[b + 5] = spec.kind;
      if (spec.childN !== undefined) arr[b + 12] = spec.childN;
      arr[b + 20] = spec.tid ?? 0;
      if (spec.prog) arr[b + 22] = -1;
      arr[b + 23] = spec.merge ?? 0;
    }
    vm.runInNewContext(extract('instTid') + '\n' + prescanSrc, ctx);
    const scan = ctx.prescanFrame(arr, kinds.length, 'bgra8unorm', clearAlpha, clearSurface);
    return { scan, asked, checkedPipes };
  }

  const mixed = runPrescan({ kinds: [
    { kind: 11, tid: -1.25 }, { kind: 2, tid: -3 }, { kind: 11, tid: 1.125 }, { kind: 5, tid: -1, prog: true },
  ] });
  assert.equal(mixed.scan.glassCaptures, 1);

  // Build n=4095 (4093 kind 0 + 1 kind 9 + 1 kind 6) so n + 1 == 4096 hits the initial instBuf capacity exactly;
  // adding 1 standIn requires 4097 > 4096.
  const opaqueWithHole = [];
  for (let i = 0; i < 4093; i++) opaqueWithHole.push({ kind: 0 });
  opaqueWithHole.push({ kind: 9, tid: 0 });
  opaqueWithHole.push({ kind: 6, tid: -10, merge: 0 });
  assert.equal(opaqueWithHole.length, 4095);

  // 1) Opaque canvas with preceding kind===9 hole: fastRect & kind===9 & premul ready, destout & kind0 missing ->
  //    ready===false must come strictly from checkGlass -> checkPipe(0, ...), not prescan init or kind===9.
  const rHole = runPrescan({
    kinds: opaqueWithHole,
    clearAlpha: 1,
    clearSurface: true,
    fastRectOn: true,
    readyKeys: ['6:bgra8unorm:premul:0:1', '9:bgra8unorm:destout:0:1'],
    kind0Ready: false,
  });
  assert.ok(rHole.scan.glassFills >= 1, `expected glassFills>=1, got ${rHole.scan.glassFills}`);
  assert.ok(rHole.asked.includes('6:bgra8unorm:destout:0:1'), 'must request destout pipeline');
  assert.ok(rHole.checkedPipes.includes('0:bgra8unorm:premul:0:0'), 'must prepare kind0 fallback pipeline');
  assert.equal(rHole.scan.ready, false, 'must defer when kind0 fallback is not ready');
  const instNeed = opaqueWithHole.length + 1 + (rHole.scan.blurPops + rHole.scan.glassFills) * 1;
  assert.ok(instNeed >= 4097, `instNeed must exceed 4096 for standIn slot, got ${instNeed}`);
  // Simulate instBuf allocation & writeBuffer for (n + 1 + 1 standIn) instances without out-of-bounds.
  const instBufBytes = instNeed * INST * 4;
  const standInOffset = (opaqueWithHole.length + 1 + 0) * INST * 4;
  assert.ok(standInOffset + INST * 4 <= instBufBytes, 'standIn writeBuffer must fit within instNeed');

  // When kind0 IS ready (with fastRect & kind===9 & premul ready, destout still missing), frame proceeds with standIn safely.
  const rHoleKind0Ok = runPrescan({
    kinds: opaqueWithHole,
    clearAlpha: 1,
    clearSurface: true,
    fastRectOn: true,
    readyKeys: ['6:bgra8unorm:premul:0:1', '9:bgra8unorm:destout:0:1'],
    kind0Ready: true,
  });
  assert.ok(rHoleKind0Ok.scan.glassFills >= 1);
  assert.equal(rHoleKind0Ok.scan.ready, true);

  // 1b) kind===8 (lens) child containing kind===9 hole before liquid glass: must still set seenHole & reserve glassFills.
  const opaqueWithLensHole = [];
  for (let i = 0; i < 4092; i++) opaqueWithLensHole.push({ kind: 0 });
  opaqueWithLensHole.push({ kind: 8, childN: 1 });
  opaqueWithLensHole.push({ kind: 9, tid: 0 });
  opaqueWithLensHole.push({ kind: 6, tid: -12, merge: 0 });
  assert.equal(opaqueWithLensHole.length, 4095);
  const rLensHole = runPrescan({
    kinds: opaqueWithLensHole,
    clearAlpha: 1,
    clearSurface: true,
    fastRectOn: true,
    readyKeys: ['6:bgra8unorm:premul:0:1', '8:bgra8unorm:premul:0:1'],
    kind0Ready: false,
  });
  assert.ok(rLensHole.scan.glassFills >= 1, `lens-child hole must reserve glassFills>=1, got ${rLensHole.scan.glassFills}`);
  assert.ok(rLensHole.asked.includes('6:bgra8unorm:destout:0:1'), 'lens-child hole must request destout pipeline');
  assert.ok(rLensHole.checkedPipes.includes('0:bgra8unorm:premul:0:0'), 'lens-child hole must check kind0 fallback pipeline');
  assert.equal(rLensHole.scan.ready, false, 'lens-child hole must defer when kind0 fallback is not ready');
  assert.ok(opaqueWithLensHole.length + 1 + rLensHole.scan.glassFills >= 4097);

  // 2) Same opaque frame WITHOUT preceding hole: must NOT request destout or reserve glassFills.
  const opaqueNoHole = opaqueWithHole.map(item => (item.kind === 9 ? { kind: 0 } : item));
  const rNoHole = runPrescan({
    kinds: opaqueNoHole,
    clearAlpha: 1,
    clearSurface: true,
    readyKeys: ['6:bgra8unorm:premul:0:1'],
  });
  assert.equal(rNoHole.scan.glassFills, 0);
  assert.ok(!rNoHole.asked.includes('6:bgra8unorm:destout:0:1'));

  // 3) Transparent surface without hole: premul ready, destout missing -> must reserve glassFills>=1 & request destout.
  const rClear = runPrescan({
    kinds: opaqueNoHole,
    clearAlpha: 0,
    clearSurface: true,
    readyKeys: ['6:bgra8unorm:premul:0:1'],
  });
  assert.ok(rClear.scan.glassFills >= 1);
  assert.ok(rClear.asked.includes('6:bgra8unorm:destout:0:1'));

  // 4) pictureKept()==true with hole: checkPipe must NOT skip destout even after premul already checked the same kind bit.
  const rKept = runPrescan({
    kinds: opaqueWithHole,
    clearAlpha: 1,
    clearSurface: true,
    fastRectOn: true,
    readyKeys: ['6:bgra8unorm:premul:0:1', '9:bgra8unorm:destout:0:1'],
    kept: true,
  });
  assert.ok(rKept.checkedPipes.includes('6:bgra8unorm:destout:0:1'), 'pictureKept must check destout despite premul bit');
  assert.equal(rKept.scan.ready, false, 'pictureKept must not report ready when destout is missing');

  // 5) Non-progressive frosted kind===5 with hole + transparent surface: must never request destout or reserve glassFills.
  const rFrost = runPrescan({
    kinds: [{ kind: 9 }, { kind: 5, tid: -11 }],
    clearAlpha: 0,
    clearSurface: true,
    readyKeys: ['5:bgra8unorm:premul:0:1'],
  });
  assert.equal(rFrost.scan.glassFills, 0);
  assert.ok(!rFrost.asked.includes('5:bgra8unorm:destout:0:1'));

  // 6) Progressive frosted kind===5 (slot 22 < -0.5) on transparent surface: must reserve glassFills>=1 & request destout,
  //    but NOT on opaque surface with no hole or internal offscreen layer (clearSurface=false).
  const rProgClear = runPrescan({
    kinds: [{ kind: 5, tid: -13, prog: true }],
    clearAlpha: 0,
    clearSurface: true,
    readyKeys: ['5:bgra8unorm:premul:0:1'],
  });
  assert.ok(rProgClear.scan.glassFills >= 1, `expected glassFills>=1 for progressive kind==5 on clearBg, got ${rProgClear.scan.glassFills}`);
  assert.ok(rProgClear.asked.includes('5:bgra8unorm:destout:0:1'), 'must request destout pipeline for progressive kind==5 on clearBg');

  // (over a native view's hole on an opaque surface too)
  const rProgHole = runPrescan({
    kinds: [{ kind: 9 }, { kind: 5, tid: -14, prog: true }],
    clearAlpha: 1,
    clearSurface: true,
    readyKeys: ['5:bgra8unorm:premul:0:1', '9:bgra8unorm:destout:0:1'],
  });
  assert.ok(rProgHole.scan.glassFills >= 1, `expected glassFills>=1 for progressive kind==5 over a hole, got ${rProgHole.scan.glassFills}`);
  assert.ok(rProgHole.asked.includes('5:bgra8unorm:destout:0:1'), 'must request destout pipeline for progressive kind==5 over a hole');

  const rProgOpaque = runPrescan({
    kinds: [{ kind: 5, tid: -14, prog: true }],
    clearAlpha: 1,
    clearSurface: true,
    readyKeys: ['5:bgra8unorm:premul:0:1', '9:bgra8unorm:destout:0:1'],
  });
  assert.equal(rProgOpaque.scan.glassFills, 0);
  assert.ok(!rProgOpaque.asked.includes('5:bgra8unorm:destout:0:1'));

  const rProgLayer = runPrescan({
    kinds: [{ kind: 5, tid: -15, prog: true }],
    clearAlpha: 0,
    clearSurface: false,
    readyKeys: ['5:bgra8unorm:premul:0:1'],
  });
  assert.equal(rProgLayer.scan.glassFills, 0);
  assert.ok(!rProgLayer.asked.includes('5:bgra8unorm:destout:0:1'));
});
