#!/usr/bin/env node
// Unit test for Web host circular-corner (negative radius) handling:
// 1. isSimpleRect / isRedundantClearRect reject negative radii.
// 2. mbBands / mbPieces / mbInside split negative-radius rects without placing corner-arc exterior pixels in flat strips.
// 3. Merged liquid glass per-corner packing preserves negative per-corner radii (e.g. [-36, 0, -12, 0]).
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const source = fs.readFileSync(path.join(root, 'web/host.js'), 'utf8');

// 1 & 2: bands + isSimpleRect + isRedundantClearRect
{
  const start = source.indexOf('  const MB_BAND_COST');
  const end = source.indexOf('  function drawBanded', start);
  assert.ok(start >= 0 && end > start, 'bands/simple-rect section not found in web/host.js');
  const evalBands = new Function(
    'r',
    'const INST=60,f32=new Float32Array(60);' +
      source.slice(start, end) +
      `
    f32[2]=320; f32[3]=240; f32[11]=1;
    f32[4]=r; f32.fill(r,36,40); f32[18]=640; f32[19]=480;
    const n = mbBands(0, 1, 2, 0, 0, 640, 480, bandOut);
    const strips = Array.from({ length: Math.max(0, n) }, (_, i) => Array.from(bandOut.slice(5 * i, 5 * i + 5)));
    const p88 = strips.find(([l, t, r2, b]) => l <= 8 && t <= 8 && r2 > 8 && b > 8);
    return {
      r,
      simple: isSimpleRect(0),
      redundant: isRedundantClearRect(0, 320, 240, 0, 0, 0),
      strips: n,
      pixel_8_8_flat: p88 ? p88[4] : -1,
    };
    `
  );

  const sq = evalBands(0);
  assert.equal(sq.simple, true, 'r=0 must be simple rect');

  const sm = evalBands(36);
  assert.equal(sm.simple, false, 'r=+36 must NOT be simple rect');
  assert.equal(sm.redundant, false, 'r=+36 must NOT be redundant clear rect');
  assert.ok(sm.strips > 0, 'r=+36 must split into bands');
  assert.equal(sm.pixel_8_8_flat, 0, 'r=+36 pixel (8,8) must NOT be in a flat strip');

  const ci = evalBands(-36);
  assert.equal(ci.simple, false, 'r=-36 must NOT be simple rect');
  assert.equal(ci.redundant, false, 'r=-36 must NOT be redundant clear rect');
  assert.ok(ci.strips > 0, 'r=-36 must split into bands');
  assert.equal(ci.pixel_8_8_flat, 0, 'r=-36 pixel (8,8) must NOT be in a flat strip');

  // Uniform smooth radius (f32[4] > 0, per-corner f32[36..39] = 0) stays on FS_RECT fast path;
  // uniform circular radius (f32[4] < 0, f32[36..39] = 0) must NOT take FS_RECT or redundant clear.
  const evalUniform = new Function(
    'r',
    'const INST=60,f32=new Float32Array(60);' +
      source.slice(start, end) +
      `
    f32[2]=320; f32[3]=240; f32[11]=1;
    f32[4]=r; f32[18]=640; f32[19]=480;
    return { simple: isSimpleRect(0), redundant: isRedundantClearRect(0, 320, 240, 0, 0, 0) };
    `
  );
  assert.deepEqual(evalUniform(36), { simple: true, redundant: false }, 'uniform smooth r=+36 stays simple rect, not redundant clear');
  assert.deepEqual(evalUniform(-36), { simple: false, redundant: false }, 'uniform circular r=-36 must NOT be simple rect or redundant clear');
}

// 3: merged liquid glass per-corner packing
{
  const grab = source.indexOf('const mShape = grabShape');
  const start = source.indexOf('if (Math.max(Math.abs(f32[b + 36])', grab);
  const stop = source.indexOf('mN++;', start);
  assert.ok(grab >= 0 && start > grab && stop > start, 'merged glass packing block not found in web/host.js');
  const pack = new Function(
    'f32',
    'const b=0,mN=0,mRad=new Float32Array(4);' + source.slice(start, stop) + 'return Array.from(mRad);'
  );
  for (const sign of [1, -1]) {
    const f = new Float32Array(60);
    f[4] = 36 * sign;
    f.set([36 * sign, 0, 12 * sign, 0], 36);
    assert.deepEqual(pack(f), [36 * sign, 0, 12 * sign, 0], `merged glass per-corner radii sign=${sign} must be preserved`);
  }
}

// 4: H.viewPlace maps negative (circular) radii to positive CSS borderRadius (clamped to min(w,h)/2) and clears on zero
{
  const vp = source.indexOf('H.viewPlace = ');
  const lineStart = source.indexOf('const cap = Math.max(0, Math.min(w, h) / 2);', vp);
  const rsStart = source.indexOf('const rs = [r0, r1, r2, r3]', lineStart);
  const lineEnd = source.indexOf('\n', rsStart);
  assert.ok(vp >= 0 && lineStart > vp && rsStart > lineStart && lineEnd > rsStart, 'H.viewPlace corner lines not found in web/host.js');
  const evalPlace = new Function(
    'w', 'h', 'r0', 'r1', 'r2', 'r3', 'k',
    source.slice(lineStart, lineEnd) +
      `; return { borderRadius: round ? rs.map((r) => r / k + 'px').join(' ') : '', overflow: round ? 'hidden' : '' };`
  );
  assert.deepEqual(evalPlace(120, 96, -36, 0, -12, 0, 1), { borderRadius: '36px 0px 12px 0px', overflow: 'hidden' });
  assert.deepEqual(evalPlace(120, 96, 36, 0, 12, 0, 1), { borderRadius: '36px 0px 12px 0px', overflow: 'hidden' });
  assert.deepEqual(evalPlace(120, 96, -80, 0, 0, 0, 1), { borderRadius: '48px 0px 0px 0px', overflow: 'hidden' });
  assert.deepEqual(evalPlace(120, 96, 80, 0, 0, 0, 1), { borderRadius: '80px 0px 0px 0px', overflow: 'hidden' });
  assert.deepEqual(evalPlace(120, 96, 0, 0, 0, 0, 1), { borderRadius: '', overflow: '' });
}

console.log('test-host-circular-corners: PASS');
