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
const closeSrc = ['instTid', 'partsMergeable', 'trimStripParts', 'closeGlassParts'].map(extractFn).join('\n');
const shiftBundleSrc = closeSrc + '\n' + ['takeParts', 'shiftStretched', 'shiftBlitTrimmed', 'canvasShiftBlit', 'rideNext', 'rideJoin', 'rideShown']
  .map(extractFn)
  .join('\n') + '\n' + /const RIDE_DRAWN[^\n]*|const partsArea = [^\n]*/g[Symbol.match](source).join('\n');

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
    `${shiftBundleSrc}\nvar parts = takeParts(true, null, 0);\ncloseGlassParts(parts, 1, null, null);\nvar ok = canvasShiftBlit(1, 2, parts, rideNext(null, true, parts));`,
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

// A window scrolled for real, pixel by pixel: rows of a list under a bar and a badge that do not move, a dot of it that
// changes by itself, a lamp beside it that seldom does; what each frame tells (the strip come in, the bar and badge where they are and where they were
// carried to, the dot, the lamp as it changes) is all the host knows.
function runRide({ seed, frames, W = 160, Hh = 240, box = [6, 10, 154, 232] }) {
  let r = seed;
  const rand = (n) => { r = (Math.imul(r, 1103515245) + 12345) >>> 0; return (r >>> 8) % n; };
  const [bx0, by0, bx1, by1] = box, bar = [0, 0, W, 24], badge = [100, 160, 108, 168];
  let off = 1000, dot = 0, lamp = 0;
  const inR = (q, x, y) => x >= q[0] && x < q[2] && y >= q[1] && y < q[3];
  const pixel = (x, y) => {
    if (inR(bar, x, y)) return 1;
    if (inR(badge, x, y)) return 2;
    if (x === 1 && y === 90) return -10 - lamp;
    if (!inR(box, x, y)) return 3;
    const row = y - by0 + off;
    return row === 1100 && x === 10 ? 1e9 + dot : 1000 + row * W + x;
  };
  const fresh = () => Array.from({ length: W * Hh }, (_, i) => pixel(i % W, Math.floor(i / W)));
  const bufs = { cv: fresh(), cv2: fresh().fill(-1), screen: fresh() };
  let read, drawn;
  const ctx = {
    canvas: { width: W, height: Hh }, dpr: 1, cssW: W, cssH: Hh, refFrameName: null, rendering: false, shotAt: -1,
    dirty: [], dirtyWhole: false, dirtyTold: true, missing: false,
    shiftCx: bx0, shiftCy: by0, shiftCw: bx1 - bx0, shiftCh: by1 - by0, shiftDxPx: 0, shiftDyPx: 0,
    gl: {
      disable() {}, READ_FRAMEBUFFER: 1, DRAW_FRAMEBUFFER: 2,
      bindFramebuffer(t, fb) { if (t === 1) read = fb; else if (t === 2) drawn = fb; },
      blitFramebuffer(sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1) {
        for (let y = dy0; y < dy1; y++) for (let x = dx0; x < dx1; x++) {
          const sx = x + sx0 - dx0, sy = y + sy0 - dy0;
          assert.ok(sx >= 0 && sx < W && sy >= 0 && sy < Hh, 'moved from inside cv');
          bufs[drawn][(Hh - 1 - y) * W + x] = bufs[read][(Hh - 1 - sy) * W + sx];
        }
      },
    },
  };
  vm.createContext(ctx);
  vm.runInContext(`${shiftBundleSrc}
    var ride = null;
    function next(doShift) {
      const parts = takeParts(true, null, 0);
      const was = ride;
      ride = doShift || was ? rideNext(was, doShift, parts) : null;
      const all = ride ? ride.parts : parts, direct = !!ride && doShift && rideShown(ride, all);
      return { ride, all, direct };
    }`, ctx);
  let straight = 0, level = 0;
  for (let k = 0; k < frames; k++) {
    const doShift = rand(8) !== 0;
    let d = doShift ? rand(13) - 4 : 0;
    if (doShift && d === 0) d = 1;
    off += d;
    dot++;
    ctx.shiftDyPx = -d;
    ctx.dirtyTold = true;
    ctx.dirty = [[bar[0], bar[1], bar[2], bar[3]], [badge[0], badge[1], 8, 8], [10, by0 + 1100 - off, 1, 1]]
      .filter(([, y]) => y < Hh && y >= 0);
    if (rand(4) === 0) {
      lamp++;
      ctx.dirty.push([1, 90, 1, 1]);
    }
    if (doShift) {
      ctx.dirty.push([badge[0], badge[1] - d, 8, 8], [0, bar[1] - d + 1, W, bar[3]]);
      ctx.dirty.push(d > 0 ? [bx0, by1 - d, bx1 - bx0, d] : [bx0, by0, bx1 - bx0, -d]);
    }
    const { ride, all, direct } = ctx.next(doShift);
    let to = 'cv';
    if (ride) {
      to = direct ? 'screen' : 'cv2';
      bufs[to].fill(-1);
      ctx.moved = null;
      vm.runInContext(`moved = canvasShiftBlit('cv', ${JSON.stringify(to)}, ride.parts, ride)`, ctx);
      assert.equal(ctx.moved, true);
    }
    for (const [x, y, w, h] of all) {
      for (let j = y; j < y + h; j++) for (let i = x; i < x + w; i++) bufs[to][(Hh - 1 - j) * W + i] = pixel(i, Hh - 1 - j);
    }
    if (direct) straight++;
    else {
      level++;
      if (ride) { [bufs.cv, bufs.cv2] = [bufs.cv2, bufs.cv]; ctx.ride = null; }
      bufs.screen = bufs.cv.slice();
    }
    const want = fresh(), bad = bufs.screen.findIndex((v, i) => v !== want[i]);
    assert.equal(bad, -1, `frame ${k} of seed ${seed}, at ${bad % W}, ${Math.floor(bad / W)}`);
  }
  return { straight, level };
}

test('frames scrolled straight from cv show what each frame drawn whole would, however they scroll and stop', () => {
  let straight = 0, level = 0;
  for (let seed = 1; seed <= 20; seed++) {
    const n = runRide({ seed, frames: 40 });
    straight += n.straight;
    level += n.level;
  }
  assert.ok(straight > 100 && level > 100, `both ways of showing a frame taken: ${straight} straight, ${level} level`);
});

test('another box scrolled than the one cv lags behind in: all drawn again, not a part', () => {
  const ctx = { canvas: { width: 100, height: 100 }, dpr: 1, shiftCx: 0, shiftCy: 0, shiftCw: 100, shiftCh: 100, shiftDxPx: 0, shiftDyPx: -5 };
  vm.runInNewContext(`${shiftBundleSrc}
    var a = rideNext(null, true, [[0, 0, 100, 5]]);
    shiftCy = 10; shiftCh = 90;
    var b = rideNext(a, true, [[0, 0, 100, 5]]);
    var c = rideNext(a, false, [[0, 50, 10, 10]]);`, ctx);
  assert.equal(ctx.b, null);
  assert.equal(ctx.c.dy, 5);
  assert.deepEqual(JSON.parse(JSON.stringify(ctx.c.parts)), [[0, 0, 100, 5], [0, 50, 10, 10]]);
});

test('many parts told after a scroll are not held against each other, and bring cv level', () => {
  const ctx = {
    canvas: { width: 400, height: 400 }, dpr: 1, shiftCx: 0, shiftCy: 0, shiftCw: 400, shiftCh: 400, shiftDxPx: 0, shiftDyPx: -5,
    refFrameName: null, rendering: false, shotAt: -1, many: Array.from({ length: 200 }, (_, i) => [i % 20 * 20, Math.floor(i / 20) * 20, 4, 4]),
  };
  vm.runInNewContext(`${shiftBundleSrc}
    var a = rideNext(null, true, [[0, 0, 400, 5]]);
    var b = rideNext(a, true, many), few = rideNext(a, true, many.slice(0, 3));
    var shown = [rideShown(a, a.parts), rideShown(b, b.parts), rideShown(few, few.parts)];`, ctx);
  assert.ok(ctx.b.parts.length > 200, `left as they are: ${ctx.b.parts.length}`);
  assert.equal(ctx.few.parts.length, 1);
  assert.deepEqual([...ctx.shown], [true, false, true]);
});
