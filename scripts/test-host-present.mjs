#!/usr/bin/env node
// What web/host.js's H.present hands the GPU each frame: nothing for a frame told unchanged, nothing again for the
// frame drawn again as adaptive glass eases, only the rows of the shapes' pieces that changed, and glass captures
// blurred again only as what is under them changes, on a dense canvas under many glass islands.
import assert from 'node:assert/strict';
import test from 'node:test';
import { INST, inst, liquid, makeHost, presentDamaged, presentQuiet, whiteboard } from './test-host-present-lib.mjs';

const small = (o = {}) => whiteboard({ elements: 120, glyphs: 6, ...o });
// (a card's box: whiteboard's grid)
const cardRect = (e, pan = 0) => [20 + (e % 22) * 130 - pan * 0.7, 30 + Math.floor(e / 22) * 110 - pan * 0.4, 116, 92];
// (the frame's instances as the GPU is given them: f32, its ground after them as H.present puts it)
const asF32 = (frame) => Float32Array.from(frame.buf.subarray(0, frame.n * INST));
// (the frame's shapes' pieces: its kind-12 rows, after every instance drawn)
function piecesOf(frame) {
  let d = frame.n;
  while (d > 0 && frame.buf[(d - 1) * INST + 5] === 12) d--;
  return Float32Array.from(frame.buf.subarray(d * INST, frame.n * INST));
}
// (copies made for glass captures: every blit but the partial canvas shown, cv's whole to the screen's, and the adaptive
// ink's state, a row of one pixel a slot)
const captureBlits = (gl, w, h) => gl.ops.filter((o) => o[0] === 'blitFramebuffer' && o[4] - o[2] > 1 &&
  !(o[1] === 0 && o[2] === 0 && o[3] === w && o[4] === h && o[5] === 0 && o[6] === 0 && o[7] === w && o[8] === h)).length;
// (a host whose partial canvas holds the frame: drawn whole, then a part)
function settled(frame, opts = {}) {
  const host = makeHost({ shadow: true, ...opts });
  presentDamaged(host.H, frame);
  presentDamaged(host.H, frame, [[0, 0, 1, 1]]);
  return host;
}

test('a frame told unchanged copies, uploads, draws and shows nothing; the next one changed draws it', () => {
  const frame = small();
  const { H, gl } = settled(frame);
  gl.reset();
  for (let i = 0; i < 3; i++) presentQuiet(H, frame);
  assert.equal(gl.stats.calls, 0, 'not a call to the context');
  assert.equal(gl.stats.bufferData + gl.stats.bufferSubData, 0, 'no instance bytes');
  assert.equal(gl.stats.texSub, 0, 'no pieces');
  const tinted = small({ tint: 27 });
  gl.reset();
  presentDamaged(H, tinted, [cardRect(27)]);
  assert.ok(gl.stats.draws > 0, 'the changed part drawn');
  assert.equal(gl.stats.bufferData, (tinted.n + 1) * INST * 4, 'the frame and its ground uploaded once');
  assert.deepEqual(gl.held.inst.subarray(0, tinted.n * INST), asF32(tinted), 'the GPU holds the new frame');
  // (told unchanged again: what was told before it is not carried over)
  gl.reset();
  presentQuiet(H, tinted);
  assert.equal(gl.stats.calls, 0);
});

test('a frame told unchanged is drawn where the picture is not kept whole', () => {
  const frame = small();
  // (the first frame: no partial canvas yet)
  const first = makeHost({ shadow: true });
  presentQuiet(first.H, frame);
  assert.ok(first.gl.stats.draws > 0 && first.gl.stats.bufferData > 0, 'the first frame drawn');
  // (the canvas resized: the partial canvas made again)
  const resized = settled(frame);
  resized.canvas.width += 2;
  resized.gl.reset();
  presentQuiet(resized.H, frame);
  assert.ok(resized.gl.stats.draws > 0, 'drawn whole after a resize');
  // (an image still to come drawn short: drawn again till it is)
  const withImage = { buf: new Float64Array((frame.n + 1) * INST), n: frame.n + 1 };
  withImage.buf.set(frame.buf.subarray(0, INST), 0);
  withImage.buf.set(inst(300, 300, 64, 64, 4, 77), INST);
  withImage.buf.set(frame.buf.subarray(INST), 2 * INST);
  const missing = settled(withImage);
  missing.gl.reset();
  presentQuiet(missing.H, withImage);
  assert.ok(missing.gl.stats.draws > 0, 'drawn again while an image is missing');
  // (told the whole changed)
  const whole = settled(frame);
  whole.gl.reset();
  presentDamaged(whole.H, frame);
  assert.ok(whole.gl.stats.draws > 0);
});

test('adaptive glass easing draws the frame kept again without copying or uploading it', () => {
  // (a page, a liquid capsule, bare adaptive words beside it: their ink eases over frames, scheduleAdRaf)
  const parts = [inst(0, 0, 400, 300, 0)];
  parts[0][8] = parts[0][9] = parts[0][10] = 1;
  const pill = liquid(300, 8, 80, 30, -2);
  parts.push(pill);
  const words = inst(20, 10, 16, 16, 7);
  words[6] = 7; words[14] = 16; words[15] = 16; words[21] = 28; words[22] = 18; words[23] = -(8 * 4096 + 8);
  parts.push(words);
  const shape = inst(40, 100, 100, 50, 11);
  shape[12] = 0; shape[13] = 6;
  parts.push(shape);
  const row = new Float64Array(INST);
  row.fill(0.25);
  row[5] = 12;
  parts.push(row);
  const frameOf = () => {
    const f = { buf: new Float64Array(parts.length * INST), n: parts.length };
    parts.forEach((p, i) => f.buf.set(p, i * INST));
    return f;
  };
  const before = frameOf();
  // (what is behind the capsule changed: the words' ink eases to it)
  parts[0][8] = 0.2;
  const frame = frameOf();
  const { H, gl, rafs } = makeHost({ w: 400, h: 300, shadow: true });
  presentDamaged(H, before);
  presentDamaged(H, frame);
  assert.ok(rafs.length > 0, 'the words ease: a frame asked for');
  let eased = 0;
  for (let i = 0; i < 4 && rafs.length; i++) {
    gl.reset();
    rafs.shift()();
    assert.equal(gl.stats.bufferData + gl.stats.bufferSubData, 0, 'the instances not uploaded again');
    assert.equal(gl.stats.texSub, 0, 'the pieces not uploaded again');
    if (gl.stats.draws > 0) eased++;
  }
  assert.ok(eased > 0, 'drawn again as the words ease');
  assert.deepEqual(gl.held.inst.subarray(0, frame.n * INST).subarray(INST * 3), asF32(frame).subarray(INST * 3),
    'the GPU still holds the frame');
});

test('glass captures over a dense canvas: kept while what is under them stays, blurred again as it moves', () => {
  const W = 2560, Hh = 1600;
  const frame = whiteboard({ elements: 160, glyphs: 6 });
  const { H, gl } = settled(frame);
  gl.recording(true);
  // (a part away from the glass: no capture is in it)
  presentDamaged(H, frame, [cardRect(27)]);
  assert.ok(gl.ops.some((o) => o[0] === 'drawArraysInstanced'), 'the part drawn');
  assert.equal(captureBlits(gl, W, Hh), 0, 'no capture for a part away from the glass');
  // (a part over the first island and all it captures, nothing under it changed: its blur kept)
  const island = [170, 0, 210, 90];
  gl.recording(true);
  presentDamaged(H, frame, [island]);
  assert.equal(captureBlits(gl, W, Hh), 0, 'the island\'s blur kept');
  // (a card under it changed: blurred again, and kept again after)
  const tinted = whiteboard({ elements: 160, glyphs: 6, tint: 1 });
  gl.recording(true);
  presentDamaged(H, tinted, [island]);
  assert.ok(captureBlits(gl, W, Hh) > 0, 'blurred again over what changed');
  gl.recording(true);
  presentDamaged(H, tinted, [island]);
  assert.equal(captureBlits(gl, W, Hh), 0, 'and kept again');
  // (the canvas moved under every island: each blurred again; the same frame again: all kept)
  const moved = whiteboard({ elements: 160, glyphs: 6, pan: 9 });
  gl.recording(true);
  presentDamaged(H, moved);
  assert.ok(captureBlits(gl, W, Hh) >= 10, `every island blurred again (${captureBlits(gl, W, Hh)})`);
  gl.recording(true);
  presentDamaged(H, moved);
  assert.equal(captureBlits(gl, W, Hh), 0, 'every island kept');
});

// (how many runs of changed pieces two lists of the same length have, a shape's each)
function changedShapes(a, b) {
  let runs = 0, inRun = false;
  for (let i = 0; i < a.length; i += INST) {
    let d = false;
    for (let j = i; j < i + INST; j++) if (a[j] !== b[j]) { d = true; break; }
    if (d && !inRun) runs++;
    inRun = d;
  }
  return runs;
}

test('an overlay keeps its small scissor until the glass needs a new backdrop', () => {
  const W = 320, Hh = 230;
  const cursor = inst(90, 154, 2, 18, 0);
  const parts = [inst(0, 0, W, Hh, 0), inst(90, 154, 2, 18, 0), liquid(55, 145, 190, 40, -1), cursor];
  const frame = { buf: new Float64Array(parts.length * INST), n: parts.length };
  parts.forEach((p, i) => frame.buf.set(p, i * INST));
  const { H, gl } = settled(frame, { w: W, h: Hh });
  const dirty = [[88, 152, 6, 22]];
  frame.buf[3 * INST + 8] = 0.9;
  gl.recording(true);
  presentDamaged(H, frame, dirty);
  assert.equal(captureBlits(gl, W * 2, Hh * 2), 0);
  assert.ok(gl.ops.some(([op, , , w, h]) => op === 'scissor' && w === 14 && h === 46));
  frame.buf[INST + 8] = 0.8;
  gl.recording(true);
  presentDamaged(H, frame, dirty);
  assert.equal(captureBlits(gl, W * 2, Hh * 2), 1);
  assert.ok(gl.ops.some(([op, , , w, h]) => op === 'scissor' && w >= 190 * 2 && h >= 40 * 2));
});

test('shared frosted glass keeps its capture across rects, images and view holes', () => {
  const w = 320, h = 230;
  const layerId = 1;
  for (const middle of [inst(50, 50, 2, 2, 0), inst(50, 50, 2, 2, 4, 12582912 + layerId),
    inst(50, 50, 2, 2, 9, 8388609)]) {
    const { H, gl } = makeHost({ shadow: true, w, h });
    assert.equal(H.layerRender(layerId, 2, 2, 1, inst(0, 0, 2, 2, 0), 1), 1);
    const first = inst(55, 145, 190, 40, 5, -1), shared = inst(90, 155, 80, 20, 5, -1);
    for (const glass of [first, shared]) { glass[6] = 1; glass[7] = 3; glass[15] = 1; }
    const parts = [inst(0, 0, w, h, 0), first, middle, shared, inst(90, 154, 2, 18, 0)];
    const frame = { buf: new Float64Array(parts.length * INST), n: parts.length };
    parts.forEach((p, i) => frame.buf.set(p, i * INST));
    gl.recording(true);
    presentDamaged(H, frame);
    assert.equal(captureBlits(gl, w * 2, h * 2), 1);
    presentDamaged(H, frame, [[0, 0, 1, 1]]);
    frame.buf[4 * INST + 8] = 0.95;
    gl.recording(true);
    presentDamaged(H, frame, [[88, 152, 6, 22]]);
    assert.equal(captureBlits(gl, w * 2, h * 2), 0);
    const scissors = gl.ops.filter(([op]) => op === 'scissor');
    assert.ok(scissors.length > 0);
    for (const rect of scissors) assert.deepEqual(rect.slice(1), [175, 111, 14, 46]);
  }
});

test('lenses and layers end the binding for later glass', () => {
  const w = 320, h = 230;
  const lens = inst(50, 50, 2, 2, 8);
  lens[12] = 1;
  const layer = inst(50, 50, 2, 2, 14);
  layer[6] = 1; // Passthrough layer with its own render target.
  for (const barrier of [[lens, inst(50, 50, 2, 2, 0)], [layer, inst(50, 50, 2, 2, 15)]]) {
    const parts = [inst(0, 0, w, h, 0), liquid(55, 145, 190, 40, -1), ...barrier,
      inst(90, 154, 2, 18, 0), liquid(90, 155, 80, 20, -1)];
    const frame = { buf: new Float64Array(parts.length * INST), n: parts.length };
    parts.forEach((p, i) => frame.buf.set(p, i * INST));
    const { H, gl } = settled(frame, { w, h });
    frame.buf[(parts.length - 2) * INST + 8] = 0.95;
    gl.recording(true);
    presentDamaged(H, frame, [[88, 152, 6, 22]]);
    assert.equal(captureBlits(gl, w * 2, h * 2), 1);
    const scissor = gl.ops.filter(([op]) => op === 'scissor').at(-1);
    assert.ok(scissor[3] >= 160 && scissor[4] >= 40);
  }
});

test('shapes\' pieces: only the rows that changed uploaded, the texture always the frame\'s', () => {
  // (40 shapes of 120 pieces: 6 rows of the texture, one shape's within 2)
  const dense = (o = {}) => small({ segsPer: 120, ...o });
  const frames = [
    dense(),
    dense(),
    dense({ edit: 0 }),
    dense({ edit: 0 }),
    dense(),
    dense({ edit: 117 }),
    dense({ elements: 90 }),
    dense({ elements: 120, edit: 60 }),
    dense({ segsPer: 100 }),
    dense(),
  ];
  const { H, gl } = makeHost({ shadow: true });
  let prev = null;
  for (const [k, frame] of frames.entries()) {
    gl.reset();
    presentDamaged(H, frame);
    const want = piecesOf(frame);
    assert.deepEqual(gl.held.segs.subarray(0, want.length), want, `frame ${k}: the texture holds its pieces`);
    if (prev && prev.length === want.length) {
      let changed = 0;
      for (let i = 0; i < want.length; i++) if (want[i] !== prev[i]) changed++;
      if (changed === 0) assert.equal(gl.stats.texSub, 0, `frame ${k}: unchanged pieces not uploaded`);
      else assert.ok(gl.stats.segsRows <= 2 * changedShapes(prev, want), `frame ${k}: ${gl.stats.segsRows} rows uploaded`);
    }
    prev = want;
  }
});

test('shapes\' pieces over many frames of shapes edited, added and taken away: the texture always the frame\'s', () => {
  // (mulberry32)
  let seed = 0x9e3779b9;
  const rnd = (k) => {
    seed = (seed + 0x6d2b79f5) | 0;
    let t = Math.imul(seed ^ (seed >>> 15), 1 | seed);
    t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
    return (((t ^ (t >>> 14)) >>> 0) % k);
  };
  const { H, gl } = makeHost({ shadow: true });
  let edits = 0;
  for (let f = 0; f < 40; f++) {
    const elements = 60 + rnd(120);
    // (a shape that is there: every third element has one)
    const edit = rnd(4) === 0 ? -1 : 3 * rnd(Math.floor((elements - 1) / 3) + 1);
    if (edit >= 0) edits++;
    const frame = small({ elements, segsPer: 20 + rnd(3) * 40, edit });
    presentDamaged(H, frame);
    const want = piecesOf(frame);
    assert.deepEqual(gl.held.segs.subarray(0, want.length), want, `frame ${f}`);
  }
  assert.ok(edits > 0, `shapes edited in ${edits} frames`);
});

test('shapes sharing their pieces under one glass: each row of them kept and compared once', () => {
  // (a page, 64 shapes reading the same 600 pieces (100 rows), a liquid island over them, the rows after)
  const parts = [inst(0, 0, 640, 480, 0)];
  parts[0][8] = parts[0][9] = parts[0][10] = 0.9;
  for (let k = 0; k < 64; k++) {
    const sh = inst(120 + (k % 8) * 30, 120 + Math.floor(k / 8) * 20, 28, 18, 11);
    sh[12] = 0; sh[13] = 600;
    parts.push(sh);
  }
  parts.push(liquid(100, 100, 300, 200, -1));
  for (let r = 0; r < 100; r++) {
    const row = new Float64Array(INST);
    row.fill((r % 7) / 7);
    row[5] = 12;
    parts.push(row);
  }
  const frame = { buf: new Float64Array(parts.length * INST), n: parts.length };
  parts.forEach((p, i) => frame.buf.set(p, i * INST));
  const allocs = [];
  const { H, gl } = makeHost({ w: 640, h: 480, allocs });
  // (the frame's buffers grown first, by a larger frame with no glass)
  presentDamaged(H, small());
  allocs.length = 0;
  presentDamaged(H, frame);
  // (what the slot keeps: the page and the 64 shapes, then the 100 rows once)
  const once = (1 + 64) * INST + 100 * INST;
  assert.ok(allocs.includes(once), `the slot's copy ${once} floats (made: ${allocs.join(', ')})`);
  assert.ok(Math.max(...allocs) < 64 * 100 * INST, `no copy of the rows once a shape (made: ${allocs.join(', ')})`);
  // (and it is kept: the same frame again blurs nothing again)
  gl.recording(true);
  presentDamaged(H, frame);
  assert.equal(captureBlits(gl, 1280, 960), 0, 'kept');
});

test('frames told unchanged still let glass not drawn for GLASS_IDLE frames go, as frames drawn with no part did', () => {
  const W = 400, Hh = 300;
  const { H, gl } = makeHost({ w: W, h: Hh });
  // (a canvas with glass, then a page with none, its partial canvas made)
  const glassy = small();
  presentDamaged(H, glassy);
  const plain = { buf: new Float64Array(INST), n: 1 };
  plain.buf.set(inst(0, 0, W, Hh, 0));
  presentDamaged(H, plain);
  presentDamaged(H, plain, [[0, 0, 1, 1]]);
  gl.recording(true);
  for (let i = 0; i < 185; i++) presentQuiet(H, plain);
  const freed = gl.ops.filter((o) => o[0] === 'deleteTexture').length;
  assert.ok(freed > 0, `the glass's textures let go (${freed})`);
  assert.equal(gl.ops.filter((o) => o[0] !== 'deleteTexture' && o[0] !== 'deleteFramebuffer').length, 0,
    'nothing else done for frames told unchanged');
});

test('cross-pane clipped progressive glass does not re-blur when adjacent pane scrolls, unless unclipped or rounded-clipped', () => {
  const W = 400, Hh = 200, seam = 160;
  function makeSplit(scrollY, { unclipped = false, rounded = false, tint = 0.25 } = {}) {
    const parts = [];
    const rbg = inst(seam, 0, W - seam, Hh, 0);
    rbg[16] = seam; rbg[17] = 0; rbg[18] = W; rbg[19] = Hh;
    parts.push(rbg);
    const rcard = inst(seam, scrollY, W - seam, 36, 0);
    rcard[8] = tint; rcard[9] = 0.55; rcard[10] = 0.90;
    rcard[16] = unclipped ? 0 : seam; rcard[17] = 0; rcard[18] = W; rcard[19] = Hh;
    if (rounded) { rcard[24] = rcard[25] = rcard[26] = rcard[27] = 6; }
    parts.push(rcard);
    const rscrim = inst(seam, 0, W - seam, 36, 5, -1);
    rscrim[6] = 1.08; rscrim[7] = 8; rscrim[8] = rscrim[9] = rscrim[10] = 0.95; rscrim[11] = 0.2;
    rscrim[15] = 1; rscrim[16] = seam; rscrim[17] = 0; rscrim[18] = W; rscrim[19] = Hh;
    rscrim[22] = -1; rscrim[54] = 36; rscrim[55] = 18;
    parts.push(rscrim);
    const lbg = inst(0, 0, seam, Hh, 0);
    lbg[16] = 0; lbg[17] = 0; lbg[18] = seam; lbg[19] = Hh;
    parts.push(lbg);
    const lcard = inst(6, 6, seam - 12, 24, 0);
    lcard[16] = 0; lcard[17] = 0; lcard[18] = seam; lcard[19] = Hh;
    parts.push(lcard);
    const lscrim = inst(0, 0, seam, 36, 5, -2);
    lscrim[6] = 1.08; lscrim[7] = 8; lscrim[8] = lscrim[9] = lscrim[10] = 0.95; lscrim[11] = 0.2;
    lscrim[15] = 1; lscrim[16] = 0; lscrim[17] = 0; lscrim[18] = seam; lscrim[19] = Hh;
    lscrim[22] = -1; lscrim[54] = 36; lscrim[55] = 18;
    parts.push(lscrim);
    const f = { buf: new Float64Array(parts.length * INST), n: parts.length };
    parts.forEach((p, i) => f.buf.set(p, i * INST));
    return f;
  }
  const { H, gl } = makeHost({ w: W, h: Hh });
  gl.recording(true);
  presentDamaged(H, makeSplit(8));
  assert.equal(captureBlits(gl, W * 2, Hh * 2), 2, 'cold frame blurs both panes');
  gl.reset();
  gl.recording(true);
  presentDamaged(H, makeSplit(18));
  assert.equal(captureBlits(gl, W * 2, Hh * 2), 1, 'scrolling right pane only re-blurs right pane; left pane hits cache');
  // Unclipped neighbor at seam must invalidate left pane (2 blurs)
  presentDamaged(H, makeSplit(8, { unclipped: true, tint: 0.25 }));
  gl.reset();
  gl.recording(true);
  presentDamaged(H, makeSplit(8, { unclipped: true, tint: 0.9 }));
  assert.equal(captureBlits(gl, W * 2, Hh * 2), 2, 'unclipped neighbor at seam invalidates left pane');
  // Rounded-clipped neighbor at seam must conservatively invalidate left pane (2 blurs)
  presentDamaged(H, makeSplit(8, { rounded: true, tint: 0.25 }));
  gl.reset();
  gl.recording(true);
  presentDamaged(H, makeSplit(8, { rounded: true, tint: 0.9 }));
  assert.equal(captureBlits(gl, W * 2, Hh * 2), 2, 'rounded-clipped neighbor at seam invalidates left pane');

  // Cross-pane kind-8 content lens: right-clipped child color change must invalidate left glass
  {
    function makeLens(red) {
      const lens = inst(0, 0, 320, 180, 8);
      lens[7] = 6; lens[12] = 1; lens[16] = 0; lens[17] = 0; lens[18] = W; lens[19] = Hh;
      const child = inst(157, 0, 42, 100, 0);
      child[8] = red ? 1 : 0; child[9] = 0; child[10] = red ? 0 : 1;
      child[16] = seam; child[17] = 0; child[18] = W; child[19] = Hh;
      const lg = inst(0, 0, seam, 90, 5, -1);
      lg[6] = 1.08; lg[7] = 8; lg[8] = lg[9] = lg[10] = 1; lg[11] = 0.2;
      lg[15] = 1; lg[16] = 0; lg[17] = 0; lg[18] = seam; lg[19] = Hh;
      lg[22] = -1; lg[54] = 90; lg[55] = 45;
      const f = { buf: new Float64Array(3 * INST), n: 3 };
      f.buf.set(lens, 0); f.buf.set(child, INST); f.buf.set(lg, 2 * INST);
      return f;
    }
    const h2 = makeHost({ w: W, h: Hh });
    presentDamaged(h2.H, makeLens(true));
    h2.gl.reset();
    h2.gl.recording(true);
    presentDamaged(h2.H, makeLens(false));
    assert.equal(captureBlits(h2.gl, W * 2, Hh * 2), 1, 'cross-pane lens child change invalidates left glass');
  }

  // Upstream progressive glass widened by bare adaptive text must propagate to downstream glass
  {
    function makeBare(red) {
      const c = inst(seam, 0, 120, 100, 0);
      c[8] = red ? 1 : 0; c[9] = 0; c[10] = red ? 0 : 1;
      c[16] = seam; c[17] = 0; c[18] = W; c[19] = Hh;
      const g = inst(0, 0, seam, 90, 5, -1);
      g[6] = 1.08; g[7] = 8; g[8] = g[9] = g[10] = 1; g[11] = 0.2;
      g[15] = 1; g[16] = 0; g[17] = 0; g[18] = seam; g[19] = Hh;
      g[22] = -1; g[54] = 90; g[55] = 45;
      const t = inst(210, 30, 16, 16, 7);
      t[6] = 17; t[14] = 16; t[15] = 16; t[16] = 0; t[17] = 0; t[18] = W; t[19] = Hh;
      t[21] = 218; t[22] = 38; t[23] = -(8 * 4096 + 8);
      const gg = Float64Array.from(g);
      gg[20] = -2;
      const f = { buf: new Float64Array(4 * INST), n: 4 };
      f.buf.set(c, 0); f.buf.set(g, INST); f.buf.set(t, 2 * INST); f.buf.set(gg, 3 * INST);
      return f;
    }
    const h3 = makeHost({ w: W, h: Hh });
    presentDamaged(h3.H, makeBare(true));
    h3.gl.reset();
    h3.gl.recording(true);
    presentDamaged(h3.H, makeBare(false));
    assert.equal(captureBlits(h3.gl, W * 2, Hh * 2), 2, 'bare-text-widened upstream glass propagates to downstream glass');
  }

  // 6-step overlapping progressive glass chain must invalidate all 6 layers (backward scan + fail-closed)
  {
    function makeChain(red) {
      const f = { buf: new Float64Array(7 * INST), n: 7 };
      const c = inst(100, 0, 1, 100, 0);
      c[8] = red ? 1 : 0; c[9] = 0; c[10] = red ? 0 : 1;
      c[16] = 100; c[17] = 0; c[18] = 101; c[19] = Hh;
      f.buf.set(c, 0);
      for (let j = 0; j < 6; j++) {
        const x = 100 + j;
        const g = inst(x, 0, 2, 90, 5, -1 - j);
        g[6] = 1; g[7] = 3; g[8] = g[9] = g[10] = 1; g[11] = 0; g[15] = 1;
        g[16] = x; g[17] = 0; g[18] = x + 2; g[19] = Hh;
        g[22] = -1; g[54] = 90; g[55] = 45;
        f.buf.set(g, (j + 1) * INST);
      }
      return f;
    }
    const h4 = makeHost({ w: W, h: Hh });
    presentDamaged(h4.H, makeChain(true));
    h4.gl.reset();
    h4.gl.recording(true);
    presentDamaged(h4.H, makeChain(false));
    assert.equal(captureBlits(h4.gl, W * 2, Hh * 2), 6, '6-glass overlapping chain invalidates all 6 layers');
  }

  // Forward-order 6-step overlapping glass chain + 7th glass at start must converge (0 blurs on static redraw,
  // and still propagate an edit under the 6th glass all the way to the 7th).
  {
    function makeFwdChain(red) {
      const f = { buf: new Float64Array(8 * INST), n: 8 };
      const c = inst(106, 0, 1, 100, 0);
      c[8] = red ? 1 : 0; c[9] = 0; c[10] = red ? 0 : 1;
      c[16] = 106; c[17] = 0; c[18] = 107; c[19] = Hh;
      f.buf.set(c, 0);
      for (let j = 0; j < 6; j++) {
        const x = 100 + j;
        const g = inst(x, 0, 2, 90, 5, -1 - j);
        g[6] = 1; g[7] = 3; g[8] = g[9] = g[10] = 1; g[11] = 0; g[15] = 1;
        g[16] = x; g[17] = 0; g[18] = x + 2; g[19] = Hh;
        g[22] = -1; g[54] = 90; g[55] = 45;
        f.buf.set(g, (j + 1) * INST);
      }
      // 7th glass overlaps glass #1 (x=100), triggering a 6-hop forward chain 1->2->3->4->5->6
      const g7 = inst(100, 0, 2, 90, 5, -7);
      g7[6] = 1; g7[7] = 3; g7[8] = g7[9] = g7[10] = 1; g7[11] = 0; g7[15] = 1;
      g7[16] = 100; g7[17] = 0; g7[18] = 102; g7[19] = Hh;
      g7[22] = -1; g7[54] = 90; g7[55] = 45;
      f.buf.set(g7, 7 * INST);
      return f;
    }
    const h5 = makeHost({ w: W, h: Hh });
    presentDamaged(h5.H, makeFwdChain(true));
    h5.gl.reset();
    h5.gl.recording(true);
    presentDamaged(h5.H, makeFwdChain(true));
    assert.equal(captureBlits(h5.gl, W * 2, Hh * 2), 0, 'forward 6-hop glass chain converges and caches with 0 re-blurs on static redraw');
    h5.gl.reset();
    h5.gl.recording(true);
    presentDamaged(h5.H, makeFwdChain(false));
    assert.ok(captureBlits(h5.gl, W * 2, Hh * 2) >= 2, 'edit at far end of forward 6-hop chain invalidates both end and 7th glass');
  }

  // Offscreen LAYER_TEX under glass caches on static frames, ignores unrelated layers,
  // and selectively invalidates only glass referencing the updated layer
  {
    const LAYER_TEX = 12582912;
    const h6 = makeHost({ w: W, h: Hh });
    const l0 = new Float64Array(INST);
    l0.set(inst(0, 0, 120, 120, 0), 0);
    l0[8] = 1; l0[9] = 0; l0[10] = 0; l0[11] = 1;
    assert.equal(h6.H.layerRender(99, 240, 240, 2, l0, 1), 1, 'layerRender succeeds');
    const lUnrel = new Float64Array(INST);
    lUnrel.set(inst(0, 0, 4, 4, 0), 0);
    lUnrel[8] = 0; lUnrel[9] = 1; lUnrel[10] = 0; lUnrel[11] = 1;
    assert.equal(h6.H.layerRender(100, 8, 8, 2, lUnrel, 1), 1, 'unrelated layerRender succeeds');
    const f = { buf: new Float64Array(3 * INST), n: 3 };
    const img = inst(10, 10, 100, 100, 4, LAYER_TEX + 99);
    img[12] = 0; img[13] = 0; img[14] = 1; img[15] = 1;
    const g1 = inst(20, 20, 80, 80, 5, -1);
    g1[6] = 1; g1[7] = 4; g1[8] = g1[9] = g1[10] = 1; g1[11] = 0.2; g1[15] = 1;
    const g2 = inst(220, 20, 80, 80, 5, -2);
    g2[6] = 1; g2[7] = 4; g2[8] = g2[9] = g2[10] = 1; g2[11] = 0.2; g2[15] = 1;
    f.buf.set(img, 0); f.buf.set(g1, INST); f.buf.set(g2, 2 * INST);
    h6.gl.reset();
    h6.gl.recording(true);
    presentDamaged(h6.H, f);
    assert.equal(captureBlits(h6.gl, W * 2, Hh * 2), 2, 'cold frame blurs both visible glass slots (2 blurs)');
    h6.gl.reset();
    h6.gl.recording(true);
    presentDamaged(h6.H, f);
    assert.equal(captureBlits(h6.gl, W * 2, Hh * 2), 0, 'glass over static LAYER_TEX hits blur cache (0 re-blurs)');
    // Unrelated layer update must not invalidate either glass slot
    lUnrel[8] = 1;
    assert.equal(h6.H.layerRender(100, 8, 8, 2, lUnrel, 1), 1, 'unrelated layer update succeeds');
    h6.gl.reset();
    h6.gl.recording(true);
    presentDamaged(h6.H, f);
    assert.equal(captureBlits(h6.gl, W * 2, Hh * 2), 0, 'unrelated layerRender leaves static glass blur cache intact (0 re-blurs)');
    // Relevant layer update invalidates only g1 (1 re-blur, g2 remains cached)
    l0[8] = 0; l0[10] = 1;
    assert.equal(h6.H.layerRender(99, 240, 240, 2, l0, 1), 1, 'layerRender update succeeds');
    h6.gl.reset();
    h6.gl.recording(true);
    presentDamaged(h6.H, f);
    assert.equal(captureBlits(h6.gl, W * 2, Hh * 2), 1, 'relevant layerRender invalidates only dependent glass (1 re-blur)');
    // Unrelated layer destroy must not invalidate either glass slot
    h6.H.layerDestroy(100);
    h6.gl.reset();
    h6.gl.recording(true);
    presentDamaged(h6.H, f);
    assert.equal(captureBlits(h6.gl, W * 2, Hh * 2), 0, 'unrelated layerDestroy leaves static glass blur cache intact (0 re-blurs)');
    h6.H.layerDestroy(99);
  }
});

test('partial redraw clears the scissored dirty rect with gl.clear rather than drawing with a stale program', () => {
  const W = 400, Hh = 300;
  const f = { buf: new Float64Array(2 * INST), n: 2 };
  const bg = inst(0, 0, W, Hh, 0);
  bg[8] = 18 / 255; bg[9] = 24 / 255; bg[10] = 26 / 255; bg[11] = 1;
  const glyph = inst(200, 180, 16, 16, 7);
  glyph[8] = 1; glyph[9] = 1; glyph[10] = 1; glyph[11] = 1;
  f.buf.set(bg, 0);
  f.buf.set(glyph, INST);
  const { H, gl } = makeHost({ w: W, h: Hh, dpr: 1, shadow: true });
  // Whole baseline, then first dirty frame builds cv
  H.present(f.buf, f.n, 18 / 255, 24 / 255, 26 / 255);
  H.renderDirty(0, 150, W, 150);
  H.present(f.buf, f.n, 18 / 255, 24 / 255, 26 / 255);
  // Second dirty frame takes the partial redraw path into cv
  gl.reset();
  gl.recording(true);
  H.renderDirty(0, 150, W, 150);
  H.present(f.buf, f.n, 18 / 255, 24 / 255, 26 / 255);
  // No draw call may occur before useProgram is called in the partial pass, and a scissored clear must precede draws
  const firstDrawIdx = gl.ops.findIndex((o) => o[0] === 'drawArraysInstanced' || o[0] === 'drawArrays');
  const firstUseProgIdx = gl.ops.findIndex((o) => o[0] === 'useProgram');
  const firstClearIdx = gl.ops.findIndex((o) => o[0] === 'clear');
  const firstScissorIdx = gl.ops.findIndex((o) => o[0] === 'scissor');
  assert.ok(firstScissorIdx >= 0 && firstClearIdx > firstScissorIdx, 'partial redraw sets scissor before gl.clear');
  assert.ok(firstDrawIdx < 0 || (firstUseProgIdx >= 0 && firstUseProgIdx < firstDrawIdx),
    'partial redraw never invokes drawArraysInstanced before binding a shader program');
  // Partial redraw with n=0 still clears the scissored dirty rect in cv (before the final blit clear) and disables SCISSOR_TEST
  gl.reset();
  gl.recording(true);
  H.renderDirty(0, 150, W, 150);
  H.present(new Float64Array(0), 0, 18 / 255, 24 / 255, 26 / 255);
  const emptyBlitIdx = gl.ops.findIndex((o) => o[0] === 'blitFramebuffer');
  const emptyCvClearColorIdx = gl.ops.findIndex((o) => o[0] === 'clearColor' && Math.abs(o[1] - 18 / 255) < 1e-6 && Math.abs(o[4] - 1) < 1e-6);
  const emptyCvClearIdx = gl.ops.findIndex((o, idx) => idx > emptyCvClearColorIdx && o[0] === 'clear');
  const emptyScissorIdx = gl.ops.findIndex((o) => o[0] === 'scissor');
  assert.ok(emptyScissorIdx >= 0 && emptyCvClearColorIdx > emptyScissorIdx && emptyCvClearIdx > emptyCvClearColorIdx && emptyCvClearIdx < emptyBlitIdx,
    'empty partial redraw clears cv with ground color under scissor before blitting');
  const lastEnableScissor = gl.ops.findLastIndex((o) => o[0] === 'enable' && o[1] === gl.gl.SCISSOR_TEST);
  const lastDisableScissor = gl.ops.findLastIndex((o) => o[0] === 'disable' && o[1] === gl.gl.SCISSOR_TEST);
  assert.ok(lastDisableScissor > lastEnableScissor && lastDisableScissor < emptyBlitIdx, 'empty partial redraw disables SCISSOR_TEST before blitting');
});
