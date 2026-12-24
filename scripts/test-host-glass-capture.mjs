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

test('transparent surface auto-enables through only for top-level kind==6 below 0.999 alpha, never internal layers or kind==5', () => {
  const seen = [];
  const { H } = makeHost({
    w: 240, h: 160, dpr: 1,
    instrument: s => s
      .replace('  globalThis.__mbhost = H;', `
        H.drawFrameForTest = (n, r, g, b, clearA, clearSurface) => drawFrame(n, r, g, b, false, clearA, canvas.width, canvas.height, dpr, clearSurface);
        H.setTestFrame = (arr, n) => { f32.set(arr); uploadedFor = -1; frameUpload(n); };
        globalThis.__mbhost = H;`)
      .replace('    let through = kind === 6 && clearBg;', `
        let through = kind === 6 && clearBg;
        H.recordThrough?.(kind, through, clearBg);`),
  });
  H.recordThrough = (kind, through, clearBg) => seen.push({ kind, through, clearBg });

  const makeScene = (kind, tid) => {
    const a = kind === 6 ? liquid(20, 20, 100, 60, tid) : inst(20, 20, 100, 60, 5);
    a[5] = kind; a[6] = 1; a[7] = 6; a[11] = 0.4; a[20] = tid;
    return new Float32Array(a);
  };
  const liq = makeScene(6, -801);
  const frost = makeScene(5, -802);

  // 1) Top-level transparent surface (clearA=0, clearSurface=true): kind==6 -> through=true, kind==5 -> through=false.
  H.setTestFrame(liq, 1);
  seen.length = 0;
  H.drawFrameForTest(1, 0, 0, 0, 0, true);
  assert.ok(seen.length > 0 && seen.every(x => x.kind === 6 && x.through === true), 'top-level clear kind==6: ' + JSON.stringify(seen));

  H.setTestFrame(frost, 1);
  seen.length = 0;
  H.drawFrameForTest(1, 0, 0, 0, 0, true);
  assert.ok(seen.length > 0 && seen.every(x => x.kind === 5 && x.through === false), 'top-level clear kind==5: ' + JSON.stringify(seen));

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

test('transparent kind==6 runs zero-seam two-pass destination-out (through=2) + SRC_OVER (through=1) per instance on WebGL2 and WebGPU', () => {
  const ops = [];
  const { H } = makeHost({
    w: 240, h: 160, dpr: 1,
    instrument: s => s
      .replace('  globalThis.__mbhost = H;', `
        H.drawFrameForTest = (n, r, g, b, clearA, clearSurface) => drawFrame(n, r, g, b, false, clearA, canvas.width, canvas.height, dpr, clearSurface);
        H.setTestFrame = (arr, n) => { f32.set(arr); uploadedFor = -1; frameUpload(n); };
        globalThis.__mbhost = H;`)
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

  // Opaque surface and frosted kind==5 must never trigger Pass 1 destination-out.
  ops.length = 0;
  H.drawFrameForTest(2, 1, 1, 1, 1, true);
  assert.deepEqual(ops, []);

  const frost = new Float32Array(makeGlass(10, 5, -811));
  H.setTestFrame(frost, 1);
  ops.length = 0;
  H.drawFrameForTest(1, 0, 0, 0, 0, true);
  assert.deepEqual(ops, []);

  // Verify analytical eraseK shader formula in both WebGL2 (divides by cover) and WebGPU (no double-multiply, no eager select 0/0).
  const glSrc = readFileSync(new URL('../web/host.js', import.meta.url), 'utf8');
  assert.match(glSrc, /u_through > 1\.5[\s\S]{0,220}covA - outA[\s\S]{0,80}\/ cover/);
  const wgpuSrc = readFileSync(new URL('../web/host_webgpu.js', import.meta.url), 'utf8');
  assert.match(wgpuSrc, /u\.opt_f\.x > 1\.5[\s\S]{0,220}var eraseK = 0\.0;[\s\S]{0,80}if \(1\.0 - outA > 1e-4\) \{[\s\S]{0,100}covA - outA[\s\S]{0,120}vec4<f32>\(0\.0, 0\.0, 0\.0, eraseK\)/);
  const wgpuEraseBlock = wgpuSrc.match(/if \(u\.opt_f\.x > 1\.5\) \{[\s\S]*?\n    \}/);
  assert.ok(wgpuEraseBlock && !/\bselect\s*\(/.test(wgpuEraseBlock[0]), 'WGSL eraseK branch must guard division with if, not select()');
  assert.match(wgpuSrc, /B\.gthrough = 2;\s*uboDirty = true;\s*if \(drawInstRange\(dstOutPipe,/);
  assert.match(wgpuSrc, /glassPipeline\(gk, curFormat, syncCompile, gShort, 'destout'\)/);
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
      WGPU_ALL_INST_KIND_SET: new Set([0, 5, 6, 8, 9, 12, 14, 15]),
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
      arr[b + 23] = spec.merge ?? 0;
    }
    vm.runInNewContext(prescanSrc, ctx);
    const scan = ctx.prescanFrame(arr, kinds.length, 'bgra8unorm', clearAlpha, clearSurface);
    return { scan, asked, checkedPipes };
  }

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

  // 5) Frosted kind===5 with hole + transparent surface: must never request destout or reserve glassFills.
  const rFrost = runPrescan({
    kinds: [{ kind: 9 }, { kind: 5, tid: -11 }],
    clearAlpha: 0,
    clearSurface: true,
    readyKeys: ['5:bgra8unorm:premul:0:1'],
  });
  assert.equal(rFrost.scan.glassFills, 0);
  assert.ok(!rFrost.asked.includes('5:bgra8unorm:destout:0:1'));
});
