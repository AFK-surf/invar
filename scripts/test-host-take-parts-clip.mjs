#!/usr/bin/env node
// Tests for web/host.js takeParts off-canvas dirty rect filtering (C3):
// dirty rectangles lying completely outside [0, W) x [0, Hh) in physical pixels must be
// skipped before the +-1px AA padding so off-canvas trailing shift strips (e.g. DPR=3.25
// W=1140 x=1140/3.25) are never pulled back into the canvas to merge into a full-screen clear,
// while any rectangle touching even a sub-pixel inside [0, W) x [0, Hh) (e.g. W=904 with
// x*dpr=903.9999999999999, or W=1138 with 350*3.25=1137.5) is strictly preserved.
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import test from 'node:test';
import vm from 'node:vm';

const source = readFileSync(new URL('../web/host.js', import.meta.url), 'utf8');

function extractFn(name) {
  const i = source.indexOf('  function ' + name + '(');
  assert.ok(i >= 0, `missing function ${name} in web/host.js`);
  return source.slice(i, source.indexOf('\n  }', i) + 4);
}

const takePartsSrc = extractFn('takeParts');
const closeSrc = ['partsMergeable', 'trimStripParts', 'closeGlassParts'].map(extractFn).join('\n');
const shiftBundleSrc = closeSrc + '\n' + ['takeParts', 'shiftStretched', 'shiftBlitTrimmed', 'canvasShiftBlit']
  .map(extractFn)
  .join('\n');

function runTakeParts({ W, Hh, dpr, dirty }) {
  const ctx = {
    dirty: dirty.map((r) => r.slice()),
    dirtyWhole: false,
    dirtyTold: true,
    missing: false,
    canvas: { width: W, height: Hh },
    dpr,
  };
  vm.runInNewContext(`${takePartsSrc}\nvar out = takeParts(true, null, 0);`, ctx);
  return JSON.parse(JSON.stringify(ctx.out));
}

function runShiftPipeline({ W, Hh, dpr, cssW, cssH, dirty, shift }) {
  const [x, y, cw, ch, dx, dy] = shift;
  const blits = [];
  const ctx = {
    captureKeys: new Map(),
    rememberCapture() {},
    dirty: dirty.map((r) => r.slice()),
    dirtyWhole: false,
    dirtyTold: true,
    missing: false,
    canvas: { width: W, height: Hh },
    dpr,
    cssW,
    cssH,
    shiftCx: x,
    shiftCy: y,
    shiftCw: cw,
    shiftCh: ch,
    shiftDxPx: dx,
    shiftDyPx: dy,
    gl: { disable() {}, bindFramebuffer() {}, blitFramebuffer(...a) { blits.push(a.slice(0, 8)); } },
    rtW: () => W,
    rtH: () => Hh,
    cutOn: false,
    f32: new Float32Array(64),
    INST: 64,
    resetsGlassBinding: () => false,
  };
  vm.runInNewContext(
    `${shiftBundleSrc}\nvar parts = takeParts(true, null, 0);\ncloseGlassParts(parts, 1, null, null);\nvar ok = canvasShiftBlit(1, 2, parts);`,
    ctx
  );
  return { parts: JSON.parse(JSON.stringify(ctx.parts)), ok: ctx.ok, blits };
}

test('W=1140 at DPR=3.25 drops off-canvas right strip x=1140/3.25 and preserves real shift blit', () => {
  const W = 1140, Hh = 2123, dpr = 3.25;
  const cssW = Math.fround(W * Math.fround(1 / dpr));
  const cssH = Math.fround(Hh * Math.fround(1 / dpr));
  const edgeX = W / dpr; // 350.7692307692308, edgeX * 3.25 === 1140
  assert.equal(edgeX * dpr, W);
  const sideStrip = [edgeX, 0, cssW - edgeX, (Hh - 20) / dpr];

  assert.deepEqual(runTakeParts({ W, Hh, dpr, dirty: [sideStrip] }), [], 'off-canvas right strip must be skipped');

  const res = runShiftPipeline({
    W, Hh, dpr, cssW, cssH,
    dirty: [
      [0, 0, cssW, 200.8],
      [0, (Hh - 20) / dpr, cssW, cssH - (Hh - 20) / dpr],
      sideStrip,
    ],
    shift: [0, 0, cssW, cssH, 0, -20],
  });
  assert.equal(res.ok, true);
  assert.equal(res.parts.length, 2, 'top & bottom strips must not merge into full screen');
  assert.equal(res.blits.length, 1, 'real scroll shift blit must execute');
});

test('W=904 counterexample: (904/3.25)*3.25 = 903.9999999999999 < 904 is strictly preserved', () => {
  const W = 904, Hh = 1600, dpr = 3.25;
  const x = W / dpr;
  assert.equal(x * dpr, 903.9999999999999, 'IEEE-754 double (904/3.25)*3.25 rounds strictly below 904');
  assert.ok(x * dpr < W);
  const out = runTakeParts({ W, Hh, dpr, dirty: [[x, 10, 0.001, 100]] });
  assert.equal(out.length, 1, 'C3 naturally preserves W=904 strip because x*dpr < 904');
  assert.equal(out[0][0], 902);
  assert.equal(out[0][0] + out[0][2], W);
});

test('W=1137.5 boundary at DPR=3.25: x=350 (1137.5px) kept on W=1138, off-canvas x=1138/3.25 dropped', () => {
  const dpr = 3.25, Hh = 2000;
  // 350 * 3.25 = 1137.5 -> rounds to W=1138; pixel 1137 is real!
  assert.equal(350 * dpr, 1137.5);
  const kept = runTakeParts({ W: 1138, Hh, dpr, dirty: [[350, 0, 0.1, 200]] });
  assert.equal(kept.length, 1, 'x*dpr=1137.5 < 1138 must be preserved');
  assert.equal(kept[0][0], 1136);
  assert.equal(kept[0][0] + kept[0][2], 1138);

  // If canvas were W=1137, x*dpr=1137.5 >= 1137 is completely outside -> dropped
  const dropped = runTakeParts({ W: 1137, Hh, dpr, dirty: [[350, 0, 0.1, 200]] });
  assert.equal(dropped.length, 0, 'x*dpr=1137.5 >= 1137 is completely off-canvas');
});

test('x*dpr = W - eps kept; bottom y*dpr >= Hh dropped vs Hh - eps kept; left/top negative coords', () => {
  const W = 1140, Hh = 2123, dpr = 3.25;

  // Right edge: W - eps kept, W dropped
  assert.equal(runTakeParts({ W, Hh, dpr, dirty: [[(W - 1e-6) / dpr, 0, 1, 100]] }).length, 1);
  assert.equal(runTakeParts({ W, Hh, dpr, dirty: [[W / dpr, 0, 1, 100]] }).length, 0);

  // Bottom edge: Hh - eps kept, Hh dropped
  const botKept = runTakeParts({ W, Hh, dpr, dirty: [[0, (Hh - 1e-6) / dpr, 100, 1]] });
  assert.equal(botKept.length, 1, 'y*dpr = Hh - eps must be preserved');
  assert.equal(botKept[0][1], 0, 'GL bottom row y=0 covered');
  assert.equal(runTakeParts({ W, Hh, dpr, dirty: [[0, Hh / dpr, 100, 1]] }).length, 0, 'y*dpr >= Hh dropped');

  // Left edge negative coords: (x+w)*dpr <= 0 dropped, (x+w)*dpr = +eps kept
  assert.equal(runTakeParts({ W, Hh, dpr, dirty: [[-10, 0, 10, 100]] }).length, 0, '(x+w)*dpr === 0 dropped');
  assert.equal(runTakeParts({ W, Hh, dpr, dirty: [[-10, 0, 9.5, 100]] }).length, 0, '(x+w)*dpr < 0 dropped');
  const leftKept = runTakeParts({ W, Hh, dpr, dirty: [[-10, 0, 10 + 1e-6 / dpr, 100]] });
  assert.equal(leftKept.length, 1, '(x+w)*dpr = +eps must be preserved');
  assert.equal(leftKept[0][0], 0);

  // Top edge negative coords: (y+h)*dpr <= 0 dropped, (y+h)*dpr = +eps kept
  assert.equal(runTakeParts({ W, Hh, dpr, dirty: [[0, -10, 100, 10]] }).length, 0, '(y+h)*dpr === 0 dropped');
  assert.equal(runTakeParts({ W, Hh, dpr, dirty: [[0, -10, 100, 9.5]] }).length, 0, '(y+h)*dpr < 0 dropped');
  const topKept = runTakeParts({ W, Hh, dpr, dirty: [[0, -10, 100, 10 + 1e-6 / dpr]] });
  assert.equal(topKept.length, 1, '(y+h)*dpr = +eps must be preserved');
  assert.equal(topKept[0][1] + topKept[0][3], Hh);
});

// The parts closed over glass whose captures are `glass` (x0, y0, x1, y1 in GL pixels), none of them kept.
function runClose({ W, Hh, parts, glass = [] }) {
  const INST = 64, f32 = new Float32Array(INST * Math.max(1, glass.length));
  glass.forEach((_, i) => { f32[i * INST + 5] = 5; f32[i * INST + 20] = -1 - i; });
  const ctx = {
    parts: parts.map((p) => p.slice()),
    n: Math.max(1, glass.length),
    captureKeys: new Map(),
    cutOn: false,
    f32,
    INST,
    rtW: () => W,
    rtH: () => Hh,
    resetsGlassBinding: () => false,
    grabOf: (i) => ({ px0: glass[i][0] + 1, pb0: glass[i][1] + 1, w: glass[i][2] - glass[i][0] - 2, h: glass[i][3] - glass[i][1] - 2 }),
  };
  vm.runInNewContext(`${closeSrc}\ncloseGlassParts(parts, n, null, null);`, ctx);
  return JSON.parse(JSON.stringify(ctx.parts));
}

const partsArea = (parts) => parts.reduce((sum, p) => sum + p[2] * p[3], 0);

test('W=1141 of 351 at DPR=3.25: the last column kept apart from the two bars, not one part of the whole canvas', () => {
  // 351 * 3.25 = 1140.75: the last pixel column is real and cannot be moved, so each scrolled frame draws it again.
  const W = 1141, Hh = 2327, dpr = 3.25, cssW = 351, cssH = 716;
  const res = runShiftPipeline({
    W, Hh, dpr, cssW, cssH,
    dirty: [
      [0, 0, cssW, 34.5],
      [350.77, 23.4, 0.23, 692.6],
      [0, 705, cssW, 11],
      [303, 255, 13, 10],
    ],
    shift: [0, 0, cssW, cssH, 0, -76],
  });
  assert.equal(res.ok, true);
  assert.equal(res.parts.length, 4);
  assert.ok(partsArea(res.parts) < 0.1 * W * Hh, `little drawn again: ${partsArea(res.parts) / (W * Hh)}`);
  assert.ok(res.blits.some((b) => (b[6] - b[4]) * (b[7] - b[5]) > 0.8 * W * Hh), 'the rest moved');
});

test('a strip reaching into a bar is cut to it, whichever comes first; overlapping parts near in size are one', () => {
  const bar = [0, 0, 300, 80], strip = [299, 0, 1, 600];
  assert.deepEqual(runClose({ W: 300, Hh: 600, parts: [bar, strip] }), [bar, [299, 80, 1, 520]]);
  assert.deepEqual(runClose({ W: 300, Hh: 600, parts: [strip, bar] }), [[299, 80, 1, 520], bar]);
  assert.deepEqual(runClose({ W: 300, Hh: 600, parts: [[10, 100, 20, 20], [25, 110, 20, 20]] }), [[10, 100, 35, 30]]);
});

test('glass a part reaches is still drawn whole: the bar grows over its capture, then the strip is cut to the bar', () => {
  const strip = [299, 0, 1, 600], glass = [[0, 0, 300, 52], [0, 50, 300, 115]];
  for (const order of [glass, [...glass].reverse()]) {
    for (const flip of [false, true]) {
      const parts = [[0, 0, 300, 44], strip];
      const out = runClose({ W: 300, Hh: 600, parts: flip ? parts.reverse() : parts, glass: order });
      if (flip) out.reverse();
      assert.deepEqual(out, [[0, 0, 300, 115], [299, 115, 1, 485]]);
    }
  }
  // (a strip alone across glass takes it all: a capture is never drawn cut)
  assert.deepEqual(runClose({ W: 300, Hh: 600, parts: [strip], glass: [[0, 200, 300, 260]] }), [[0, 0, 300, 600]]);
});
