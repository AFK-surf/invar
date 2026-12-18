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
    'const INST=64,f32=new Float32Array(64);' +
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
    'const INST=64,f32=new Float32Array(64);' +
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
    const f = new Float32Array(64);
    f[4] = 36 * sign;
    f.set([36 * sign, 0, 12 * sign, 0], 36);
    assert.deepEqual(pack(f), [36 * sign, 0, 12 * sign, 0], `merged glass per-corner radii sign=${sign} must be preserved`);
  }
}

// 4: H.viewPlace cuts the element by a circle inside its hole's corner (mb_sd_box: a smooth corner for a positive
// radius, a circle for a negative one, both at most min(w,h)/2), 1.5 device pixels in, and clears on zero
{
  const vp = source.indexOf('H.viewPlace = ');
  const lineStart = source.indexOf('const cap = Math.max(0, Math.min(w, h) / 2)', vp);
  const rsStart = source.indexOf('const rs = [r0, r1, r2, r3]', lineStart);
  const lineEnd = source.indexOf('\n', rsStart);
  assert.ok(vp >= 0 && lineStart > vp && rsStart > lineStart && lineEnd > rsStart, 'H.viewPlace corner lines not found in web/host.js');
  const evalPlace = new Function(
    'w', 'h', 'r0', 'r1', 'r2', 'r3', 'k', 'dpr',
    source.slice(lineStart, lineEnd) +
      `; return { rs, borderRadius: round ? rs.map((r) => r / k + 'px').join(' ') : '', overflow: round ? 'hidden' : '' };`
  );
  // (the hole's corner, as corner.sl draws it: |x|^n + |y|^n = R^n about its centre, R in from both edges)
  const holeCorner = (told, room) => {
    const r = Math.min(Math.abs(told), room);
    const sm = told < 0 ? 0 : Math.min(Math.max((room - r) / (0.25 * r), 0), 1);
    const n = 2 + 0.8284271247461903 * sm, R = Math.min(r * (1 + 0.25 * sm), room);
    const pts = [];
    for (let j = 0; j <= 2000; j++) {
      const th = Math.PI / 2 * j / 2000, c = Math.cos(th), s = Math.sin(th);
      const rho = R / Math.pow(Math.pow(c, n) + Math.pow(s, n), 1 / n);
      pts.push([R - rho * c, R - rho * s]);
    }
    return { r, pts };
  };
  // every point of the hole's curve at least the gap inside the element's circle of radius rp
  const inside = (pts, rp, gap) => pts.every(([x, y]) => !(x < rp && y < rp) || rp - Math.hypot(rp - x, rp - y) >= gap - 1e-9);
  for (const [w, h, told, dpr] of [[120, 96, -36, 1], [120, 96, 36, 1], [120, 96, 36, 3], [600, 600, 240, 3],
    [600, 600, -240, 3], [120, 96, -80, 2], [120, 96, 80, 2], [200, 150, 6, 1]]) {
    const room = Math.min(w, h) / 2, got = evalPlace(w, h, told, 0, told, 0, 1, dpr);
    const { r, pts } = holeCorner(told, room);
    assert.equal(got.overflow, 'hidden', `r=${told}: rounded`);
    assert.equal(got.rs[1], 0, `r=${told}: a square corner stays square`);
    assert.ok(got.rs[0] > 0 && got.rs[0] < r, `r=${told} @${dpr}x: inside the hole's radius ${r}, got ${got.rs[0]}`);
    assert.ok(inside(pts, got.rs[0], 1.5 / dpr), `r=${told} @${dpr}x: the hole's curve 1.5 device px inside the element's corner`);
    assert.equal(got.rs[2], got.rs[0], `r=${told}: each corner its own, the same told the same`);
  }
  // a smooth corner reaches further into the corner than a circle of its radius: its element cut further in
  assert.ok(evalPlace(600, 600, 240, 0, 0, 0, 1, 3).rs[0] < evalPlace(600, 600, -240, 0, 0, 0, 1, 3).rs[0],
    'smooth (positive) corner cut further in than a circular (negative) one');
  // what CSS is given: in the element's own pixels (over its scale k)
  const scaled = evalPlace(600, 600, -240, 0, 0, 0, 2, 3);
  assert.equal(scaled.borderRadius, scaled.rs.map((x) => x / 2 + 'px').join(' '));
  assert.deepEqual(evalPlace(120, 96, 0, 0, 0, 0, 1, 1), { rs: [0, 0, 0, 0], borderRadius: '', overflow: '' });
}

// 4: a picture square to the rounded clip it fills (kind 4, no own radii, the clip rounded) keeps its edge hard
// only where that rounded clip (floats 60..63, rclip) lies inside it, never by the square scissor (16..19, clip);
// the same test as apple_metal_core.h:2081, gles_render.h:2018 and win_render.cpp:2674.
{
  const edgeGuards = (src) => {
    const lines = src.split('\n');
    const out = [];
    for (let i = 0; i < lines.length; i++) {
      if (!/\bedge = 1\.0\b/.test(lines[i])) continue;
      const guard = lines.slice(Math.max(0, i - 6), i + 1).join('\n');
      if (/max\(max\((?:in\.)?v_rc\.x/.test(guard)) out.push({ line: i + 1, guard });
    }
    return out;
  };
  const gpuSource = fs.readFileSync(path.join(root, 'web/host_webgpu.js'), 'utf8');
  for (const [file, src, count, want] of [
    ['web/host.js', source, 1, /greaterThanEqual\(v_rclip\.xy, v_rect\.xy\)\) && all\(lessThanEqual\(v_rclip\.zw,/],
    ['web/host_webgpu.js', gpuSource, 2, /all\(in\.v_rclip\.xy >= in\.v_rect\.xy\) && all\(in\.v_rclip\.zw <=/],
  ]) {
    const found = edgeGuards(src);
    assert.equal(found.length, count, `${file}: expected ${count} picture edge guard(s), found ${found.length}`);
    for (const { line, guard } of found) {
      assert.match(guard, want, `${file}:${line}: picture edge must test the rounded clip (rclip)`);
      assert.doesNotMatch(guard, /\b(?:in\.)?v_clip\./, `${file}:${line}: picture edge reads the square clip`);
      // (axis-aligned, it asks the rounded clip in pixels, quantized as the hosts draw it: damage span_pic_inside)
      assert.match(guard, /axis_aligned/, `${file}:${line}: picture edge must branch on axis_aligned`);
      assert.match(guard, /mb_qpx4\((?:in\.)?v_rclip, u_?\.?scale\)\.xy >= (?:in\.)?v_rot\.zw|greaterThanEqual\(mb_qpx4\(v_rclip, u_scale\)\.xy, v_rot\.zw\)/,
        `${file}:${line}: axis-aligned picture edge must test the quantized rounded clip (mb_qpx4) against its pixel origin`);
      assert.match(guard, /mb_qpx4\((?:in\.)?v_rclip, u_?\.?scale\)\.zw - (?:in\.)?v_rot\.zw <= size_px|lessThanEqual\(mb_qpx4\(v_rclip, u_scale\)\.zw - v_rot\.zw, size_px\)/,
        `${file}:${line}: axis-aligned picture edge must test the quantized rounded clip's far edge (zw) within its pixel size`);
    }
  }
  const qpx = (src) => (src.match(/fn mb_qpx\(c: f32, s: f32\) -> f32|highp float mb_qpx\(highp float c, highp float s\)/g) || []).length;
  assert.ok(qpx(source) >= 1, 'WebGL2: mb_qpx must be defined');
  assert.ok(qpx(gpuSource) >= 2, `WebGPU: both shaders must define mb_qpx (found ${qpx(gpuSource)})`);
  assert.match(source, /a_rclip = texelFetch\(u_inst, inst_at \+ ivec2\(15, 0\), 0\);/, 'WebGL2: a_rclip must be texel 15 (floats 60..63)');
  assert.match(source, /flat out vec4 v_rclip;/, 'WebGL2: v_rclip vertex output missing');
  assert.match(source, /flat in vec4 v_rclip;/, 'WebGL2: v_rclip fragment input missing');
  assert.match(source, /v_rclip = a_rclip;/, 'WebGL2: v_rclip must be fed from a_rclip');
  const n = (re) => (gpuSource.match(re) || []).length;
  const decl = n(/@location\(\d+\) @interpolate\(flat\) v_rclip: vec4<f32>,/g);
  const feed = n(/out\.v_rclip = a_rclip;/g);
  const load = n(/let a_rclip = inst\.rclip;/g);
  assert.ok(decl >= 2 && feed >= 2 && load >= 2,
    `WebGPU: both picture shaders must declare and feed v_rclip (decl ${decl}, feed ${feed}, load ${load})`);
}

console.log('test-host-circular-corners: PASS');
