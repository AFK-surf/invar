#!/usr/bin/env node
// What web/host.js's H.present hands the GPU each frame: nothing for a frame told unchanged, nothing again for the
// frame drawn again as adaptive glass eases, only the rows of the shapes' pieces that changed, and glass captures
// blurred again only as what is under them changes, on a dense canvas under many glass islands.
import assert from 'node:assert/strict';
import test from 'node:test';
import { INST, inst, liquid, makeGl, makeHost, shiftGroup, presentDamaged, presentQuiet, whiteboard } from './test-host-present-lib.mjs';

const small = (o = {}) => whiteboard({ elements: 120, glyphs: 6, ...o });
// (a card's box: whiteboard's grid)
const cardRect = (e, pan = 0) => [20 + (e % 22) * 130 - pan * 0.7, 30 + Math.floor(e / 22) * 110 - pan * 0.4, 116, 92];
// (the frame's instances as the GPU is given them: f32, its ground after them as H.present puts it)
const asF32 = (frame) => Float32Array.from(frame.buf.subarray(0, frame.n * INST));
// A present identifies the canvas texture even when its attachment was set up before recording.
function captureBlits({ gl, ops, colorAttachments }) {
  let readFb, drawFb, cvTex, unit, tex0, mode;
  let copies = 0;
  const downsampleSources = [];
  for (const [op, a, b, c, d] of ops) {
    switch (op) {
      case 'bindFramebuffer':
        if (a !== gl.DRAW_FRAMEBUFFER) readFb = b;
        if (a !== gl.READ_FRAMEBUFFER) drawFb = b;
        break;
      case 'blitFramebuffer':
        if (drawFb === null) cvTex = colorAttachments.get(readFb);
        else if (d - b > 1) copies++;
        break;
      case 'activeTexture': unit = a; break;
      case 'bindTexture':
        if (unit === gl.TEXTURE0 && a === gl.TEXTURE_2D) tex0 = b;
        break;
      case 'useProgram': mode = null; break;
      case 'uniform4f':
        if (a.u === 'u_a') mode = d;
        break;
      case 'drawArrays':
        if (mode === 1 || mode === 8) downsampleSources.push(tex0);
        break;
    }
  }
  return copies + (cvTex ? downsampleSources.filter(t => t === cvTex).length : 0);
}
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
  H.renderDirty(0, 0, 0, 0);
  const unread = new Proxy({}, { get() { throw new Error('quiet frame scanned for groups'); } });
  assert.equal(H.present(unread, frame.n, 0, 0, 0), 'quiet');
  assert.equal(gl.stats.calls, 0, 'not a call to the context');
  assert.equal(gl.stats.bufferData + gl.stats.bufferSubData + gl.stats.inst, 0, 'no instance bytes');
  assert.equal(gl.stats.texSub, 0, 'no pieces');
  const tinted = small({ tint: 27 });
  gl.reset();
  presentDamaged(H, tinted, [cardRect(27)]);
  assert.ok(gl.stats.draws > 0, 'the changed part drawn');
  assert.equal(gl.stats.inst, (tinted.n + 1) * INST * 4, 'the frame and its ground uploaded once');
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
  assert.ok(first.gl.stats.draws > 0 && first.gl.stats.inst > 0, 'the first frame drawn');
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
  H.groupSet(83, frame.buf, new Int32Array(frame.n), frame.n);
  const header = new Float32Array(frame.n * INST);
  header[5] = 13;
  header[12] = 83;
  header[14] = frame.n;
  presentDamaged(H, { buf: header, n: frame.n });
  H.groupSet(83, null, null, 0);
  assert.ok(rafs.length > 0, 'the words ease: a frame asked for');
  let eased = 0;
  for (let i = 0; i < 4 && rafs.length; i++) {
    gl.reset();
    rafs.shift()();
    assert.equal(gl.stats.bufferData + gl.stats.bufferSubData + gl.stats.inst, 0, 'the instances not uploaded again');
    assert.equal(gl.stats.texSub, 0, 'the pieces not uploaded again');
    if (gl.stats.draws > 0) eased++;
  }
  assert.ok(eased > 0, 'drawn again as the words ease');
  assert.deepEqual(gl.held.inst.subarray(0, frame.n * INST).subarray(INST * 3), asF32(frame).subarray(INST * 3),
    'the GPU still holds the frame');
});

test('glass captures over a dense canvas: kept while what is under them stays, blurred again as it moves', () => {
  const frame = whiteboard({ elements: 160, glyphs: 6 });
  const { H, gl } = settled(frame);
  gl.recording(true);
  // (a part away from the glass: no capture is in it)
  presentDamaged(H, frame, [cardRect(27)]);
  assert.ok(gl.ops.some((o) => o[0] === 'drawArraysInstanced'), 'the part drawn');
  assert.equal(captureBlits(gl), 0, 'no capture for a part away from the glass');
  // (a part over the first island and all it captures, nothing under it changed: its blur kept)
  const island = [170, 0, 210, 90];
  gl.recording(true);
  presentDamaged(H, frame, [island]);
  assert.equal(captureBlits(gl), 0, 'the island\'s blur kept');
  // (a card under it changed: blurred again, and kept again after)
  const tinted = whiteboard({ elements: 160, glyphs: 6, tint: 1 });
  gl.recording(true);
  presentDamaged(H, tinted, [island]);
  assert.ok(captureBlits(gl) > 0, 'blurred again over what changed');
  gl.recording(true);
  presentDamaged(H, tinted, [island]);
  assert.equal(captureBlits(gl), 0, 'and kept again');
  // (the canvas moved under every island: each blurred again; the same frame again: all kept)
  const moved = whiteboard({ elements: 160, glyphs: 6, pan: 9 });
  gl.recording(true);
  presentDamaged(H, moved);
  assert.ok(captureBlits(gl) >= 10, `every island blurred again (${captureBlits(gl)})`);
  gl.recording(true);
  presentDamaged(H, moved);
  assert.equal(captureBlits(gl), 0, 'every island kept');
});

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
  assert.equal(captureBlits(gl), 0);
  assert.ok(gl.ops.some(([op, , , w, h]) => op === 'scissor' && w === 14 && h === 46));
  frame.buf[INST + 8] = 0.8;
  gl.recording(true);
  presentDamaged(H, frame, dirty);
  assert.equal(captureBlits(gl), 1);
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
    assert.equal(captureBlits(gl), 1);
    presentDamaged(H, frame, [[0, 0, 1, 1]]);
    frame.buf[4 * INST + 8] = 0.95;
    gl.recording(true);
    presentDamaged(H, frame, [[88, 152, 6, 22]]);
    assert.equal(captureBlits(gl), 0);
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
    assert.equal(captureBlits(gl), 1);
    const scissor = gl.ops.filter(([op]) => op === 'scissor').at(-1);
    assert.ok(scissor[3] >= 160 && scissor[4] >= 40);
  }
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
    if (rounded) {
      // (its rounded rect the clip's whole, its square cut that grown by a point: scene.pion's push_box_clip)
      rcard[24] = rcard[25] = rcard[26] = rcard[27] = 6;
      rcard[60] = seam; rcard[61] = 0; rcard[62] = W; rcard[63] = Hh;
      rcard[16] = seam - 1; rcard[17] = -1; rcard[18] = W + 1; rcard[19] = Hh + 1;
    }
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
  assert.equal(captureBlits(gl), 2, 'cold frame blurs both panes');
  gl.reset();
  gl.recording(true);
  presentDamaged(H, makeSplit(18));
  assert.equal(captureBlits(gl), 1, 'scrolling right pane only re-blurs right pane; left pane hits cache');
  // Unclipped neighbor at seam must invalidate left pane (2 blurs)
  presentDamaged(H, makeSplit(8, { unclipped: true, tint: 0.25 }));
  gl.reset();
  gl.recording(true);
  presentDamaged(H, makeSplit(8, { unclipped: true, tint: 0.9 }));
  assert.equal(captureBlits(gl), 2, 'unclipped neighbor at seam invalidates left pane');
  // Rounded-clipped neighbor at seam must conservatively invalidate left pane (2 blurs)
  presentDamaged(H, makeSplit(8, { rounded: true, tint: 0.25 }));
  gl.reset();
  gl.recording(true);
  presentDamaged(H, makeSplit(8, { rounded: true, tint: 0.9 }));
  assert.equal(captureBlits(gl), 2, 'rounded-clipped neighbor at seam invalidates left pane');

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
    assert.equal(captureBlits(h2.gl), 1, 'cross-pane lens child change invalidates left glass');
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
    assert.equal(captureBlits(h3.gl), 2, 'bare-text-widened upstream glass propagates to downstream glass');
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
    assert.equal(captureBlits(h4.gl), 6, '6-glass overlapping chain invalidates all 6 layers');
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
    assert.equal(captureBlits(h5.gl), 0, 'forward 6-hop glass chain converges and caches with 0 re-blurs on static redraw');
    h5.gl.reset();
    h5.gl.recording(true);
    presentDamaged(h5.H, makeFwdChain(false));
    assert.ok(captureBlits(h5.gl) >= 2, 'edit at far end of forward 6-hop chain invalidates both end and 7th glass');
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
    assert.equal(captureBlits(h6.gl), 2, 'cold frame blurs both visible glass slots (2 blurs)');
    h6.gl.reset();
    h6.gl.recording(true);
    presentDamaged(h6.H, f);
    assert.equal(captureBlits(h6.gl), 0, 'glass over static LAYER_TEX hits blur cache (0 re-blurs)');
    // Unrelated layer update must not invalidate either glass slot
    lUnrel[8] = 1;
    assert.equal(h6.H.layerRender(100, 8, 8, 2, lUnrel, 1), 1, 'unrelated layer update succeeds');
    h6.gl.reset();
    h6.gl.recording(true);
    presentDamaged(h6.H, f);
    assert.equal(captureBlits(h6.gl), 0, 'unrelated layerRender leaves static glass blur cache intact (0 re-blurs)');
    // Relevant layer update invalidates only g1 (1 re-blur, g2 remains cached)
    l0[8] = 0; l0[10] = 1;
    assert.equal(h6.H.layerRender(99, 240, 240, 2, l0, 1), 1, 'layerRender update succeeds');
    h6.gl.reset();
    h6.gl.recording(true);
    presentDamaged(h6.H, f);
    assert.equal(captureBlits(h6.gl), 1, 'relevant layerRender invalidates only dependent glass (1 re-blur)');
    // Unrelated layer destroy must not invalidate either glass slot
    h6.H.layerDestroy(100);
    h6.gl.reset();
    h6.gl.recording(true);
    presentDamaged(h6.H, f);
    assert.equal(captureBlits(h6.gl), 0, 'unrelated layerDestroy leaves static glass blur cache intact (0 re-blurs)');
    h6.H.layerDestroy(99);
  }
});

test('partial redraw clears the scissored dirty rect with gl.clear rather than drawing with a stale program', async () => {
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

  // Non-zero renderScrollShift is shown straight from cv: one scroll-blit + scissored partial redraw of exposed strip (dpr=1)
  gl.reset();
  gl.recording(true);
  const shifted = await shiftGroup(H, f.buf, f.n, W, Hh, -32);
  H.renderDirty(0, Hh - 32, W, 32);
  H.present(shifted, f.n, 18 / 255, 24 / 255, 26 / 255);
  const shiftBlits = gl.ops.filter((o) => o[0] === 'blitFramebuffer');
  assert.equal(shiftBlits.length, 1, 'a scrolled frame moves the window once, not into cv2 and then to the window');
  assert.ok(gl.ops.findIndex((o) => o[0] === 'clear') < gl.ops.findIndex((o) => o[0] === 'blitFramebuffer'),
    'the window is cleared before it is drawn to: Chromium clears it at the first draw otherwise');
  // Shifted interior blit: dy_px = -32 (upward scroll -> dy_gl = +32), trimmed against bottom exposed strip [0, 33)
  assert.ok(shiftBlits.some((o) => o[1] === 0 && o[2] === 1 && o[3] === W && o[4] === Hh - 32 &&
    o[5] === 0 && o[6] === 33 && o[7] === W && o[8] === Hh),
    'scroll-blit shifts interior by dy_gl=+32 and trims out the redrawn exposed strip');
  const shiftScissors = gl.ops.filter((o) => o[0] === 'scissor');
  assert.ok(shiftScissors.length > 0 && shiftScissors.every((s) => s[1] === 0 && s[2] === 0 && s[3] === W && s[4] === 33),
    'scroll-shift only scissor-redraws the exact newly exposed strip [0, 0, W, 33]');

  // Scrolled on: still from cv, by how far it has gone in all, with all that has come in since drawn again
  gl.reset();
  gl.recording(true);
  H.renderScrollShift(0, 0, W, Hh, 0, -20);
  H.renderDirty(0, Hh - 20, W, 20);
  H.present(shifted, f.n, 18 / 255, 24 / 255, 26 / 255);
  const onBlits = gl.ops.filter((o) => o[0] === 'blitFramebuffer');
  assert.equal(onBlits.length, 1);
  assert.deepEqual(onBlits[0].slice(1, 9), [0, 1, W, Hh - 52, 0, 53, W, Hh], 'moved by both scrolls together');
  assert.ok(gl.ops.filter((o) => o[0] === 'scissor').every((s) => s[2] === 0 && s[4] === 53), 'both strips drawn');

  // A frame that scrolls nothing brings cv level: into cv2, then the whole of it shown
  gl.reset();
  gl.recording(true);
  H.renderDirty(0, 0, W, 10);
  H.present(shifted, f.n, 18 / 255, 24 / 255, 26 / 255);
  const levelBlits = gl.ops.filter((o) => o[0] === 'blitFramebuffer');
  assert.equal(levelBlits.length, 2);
  assert.deepEqual(levelBlits[1].slice(1, 9), [0, 0, W, Hh, 0, 0, W, Hh]);
  gl.reset();
  gl.recording(true);
  H.renderDirty(0, 0, W, 10);
  H.present(shifted, f.n, 18 / 255, 24 / 255, 26 / 255);
  assert.ok(gl.ops.filter((o) => o[0] === 'scissor').every((s) => s[4] <= 11), 'level: only the new part drawn');

  // Double renderScrollShift in one frame fails open to whole-frame redraw (keeping cv hot)
  gl.reset();
  gl.recording(true);
  H.renderScrollShift(0, 0, W, Hh, 0, -16);
  H.renderScrollShift(0, 0, W, Hh, 0, -16);
  H.renderDirty(0, Hh - 16, W, 16);
  H.present(f.buf, f.n, 18 / 255, 24 / 255, 26 / 255);
  assert.strictEqual(gl.ops.findIndex((o) => o[0] === 'scissor'), -1,
    'double renderScrollShift fails open to whole-frame redraw');

  // Bridge fail-open: when a host lacks renderScrollShift but has renderDirty, mb_web_scroll_shift must call renderDirty(0,0,-1,-1)
  const { attachHostBridge } = await import('../web/pion_host_bridge.mjs');
  const bridgeDirty = [];
  const prevMbHost = globalThis.__mbhost;
  globalThis.__mbhost = {
    renderDirty(x, y, w, h) { bridgeDirty.push([x, y, w, h]); },
  };
  try {
    const rt = { imports: { pion_rt: {} } };
    attachHostBridge(rt);
    rt.imports.pion_rt.mb_web_scroll_shift(0, 0, W, Hh, 0, 0);
    assert.strictEqual(bridgeDirty.length, 0, 'zero scroll shift on legacy bridge host does not call renderDirty');
    rt.imports.pion_rt.mb_web_scroll_shift(0, 0, W, Hh, 0, -32);
    assert.deepStrictEqual(bridgeDirty, [[0, 0, -1, -1]], 'non-zero scroll shift on legacy bridge host fails open to whole-frame renderDirty');
  } finally {
    globalThis.__mbhost = prevMbHost;
  }
});

test('once cv is allocated, dirtyWhole keeps cvOk valid so the next partial frame avoids a second whole redraw', () => {
  const W = 320, Hh = 200;
  const f = { buf: new Float64Array(2 * INST), n: 2 };
  f.buf.set(inst(0, 0, W, Hh, 0), 0);
  f.buf.set(inst(20, 20, 40, 40, 0), INST);
  const { H, gl } = makeHost({ w: W, h: Hh });
  // Frame 1 (cold whole): no cv allocated yet, draws directly to default FB (0 blits)
  gl.recording(true);
  presentDamaged(H, f);
  assert.equal(gl.stats.blits, 0, 'cold whole frame before cv exists draws directly to default FB');
  // Frame 2 (partial): allocates cv and builds baseline
  presentDamaged(H, f, [[20, 20, 40, 40]]);
  // Frame 3 (dirtyWhole): draws whole into existing cv (keeping cvOk=true)
  gl.reset();
  gl.recording(true);
  presentDamaged(H, f);
  assert.equal(gl.ops.filter((o) => o[0] === 'scissor').length, 0, 'dirtyWhole draws whole frame');
  assert.equal(gl.stats.blits, 1, 'dirtyWhole keeps existing cv updated and blits to default FB');
  // Frame 4 (partial right after dirtyWhole): immediately uses scissored partial redraw on cv!
  gl.reset();
  gl.recording(true);
  presentDamaged(H, f, [[20, 20, 40, 40]]);
  const scissors = gl.ops.filter((o) => o[0] === 'scissor');
  assert.ok(scissors.length > 0 && scissors[0][3] < W * 2 && scissors[0][4] < Hh * 2,
    'partial frame right after dirtyWhole uses scissor instead of a second whole redraw');
});

// A page, a liquid capsule over it (`adaptive`: its tint following what is behind it) and, where `words`, bare adaptive
// words beside it, the capsule's capture serving them (their ink eased: veil); where `stream`, a picture of that
// stream under the capsule. Its frames presented to a host whose clock the test moves, each a background `bg`.
const STREAM_TEX = 4194304;
function settleScene({ adaptive = true, words = false, stream = 0 } = {}) {
  const W = 400, Hh = 300;
  const page = inst(0, 0, W, Hh, 0);
  page[8] = page[9] = page[10] = 1;
  const parts = [page];
  if (stream) parts.push(inst(180, 0, 160, 60, 0, STREAM_TEX + stream));
  const pill = liquid(200, 10, 120, 36, -1);
  if (!adaptive) pill[14] = 0;
  parts.push(pill);
  if (words) {
    const w = inst(20, 10, 16, 16, 7);
    w[6] = 7; w[14] = 16; w[15] = 16; w[21] = 28; w[22] = 18; w[23] = -(8 * 4096 + 8);
    parts.push(w);
  }
  return (bg) => {
    page[8] = bg;
    const f = { buf: new Float64Array(parts.length * INST), n: parts.length };
    parts.forEach((p, i) => f.buf.set(p, i * INST));
    return f;
  };
}
function settleHost() {
  const host = makeHost({ w: 400, h: 300 });
  const clock = { now: 100 };
  host.win.navigator.webdriver = true; // draw synchronously without deferring on mock shader fences
  host.win.performance.now = () => clock.now;
  host.win.createImageBitmap = async () => ({ width: 4, height: 4, close() {} });
  const g = host.gl.gl;
  // (each a synchronous round trip to the GPU process in Chromium, CommandBufferHelper::Finish: 100 ms to 1 s of the
  // main thread each on a real page, so the settling loop must never call them)
  const sync = { getBufferSubData: 0, getError: 0, readPixels: 0, finish: 0, clientWaitSync: 0 };
  for (const name of Object.keys(sync)) g[name] = () => { sync[name]++; return 0; };
  // (a context with everything an async PBO + fence read back would take, its fences signalled at once)
  Object.assign(g, { SYNC_GPU_COMMANDS_COMPLETE: 0x9117, SYNC_STATUS: 0x9114, UNSIGNALED: 0x9118, SIGNALED: 0x9119,
    PIXEL_PACK_BUFFER: 0x88eb, STREAM_READ: 0x88e1 });
  g.fenceSync = () => ({});
  g.getSyncParameter = () => g.SIGNALED;
  // the frames asked for by settling drawn, 16 ms apart, till none is asked (or 2 s): when the last one drew, in ms
  // from now
  // `each` (if given) run before each frame, `quiet` (if given) presented told unchanged every frame as well, as an
  // app that presents each frame though nothing of it changed
  const pump = ({ each = null, quiet = null } = {}) => {
    const start = clock.now;
    let lastDrawn = -1;
    while ((host.rafs.length || quiet) && clock.now - start < 2000) {
      clock.now += 16;
      if (each) each(clock.now - start);
      host.gl.reset();
      if (quiet) presentQuiet(host.H, quiet);
      const f = host.rafs.shift();
      if (f) f();
      if (host.gl.stats.draws > 0) lastDrawn = clock.now - start;
      else if (quiet && !host.rafs.length && clock.now - start > 1000) break;
    }
    return lastDrawn;
  };
  return { ...host, clock, sync, pump };
}
const noSync = { getBufferSubData: 0, getError: 0, readPixels: 0, finish: 0, clientWaitSync: 0 };

test('adaptive glass settles by time on WebGL2 (AD_SETTLE_SEC, 0.42 s): no getBufferSubData, getError or readPixels', () => {
  const frame = settleScene();
  const { H, gl, rafs, clock, sync, pump } = settleHost();
  presentDamaged(H, frame(1.0));
  assert.equal(rafs.length, 0, 'a new slot settles at once, no frame asked');
  clock.now = 201;
  presentDamaged(H, frame(0.8));
  assert.equal(rafs.length, 1, 'what is behind it changed: frames asked while it eases');
  const last = pump();
  assert.equal(rafs.length, 0, 'settling ends by itself');
  assert.ok(last >= 420 - 16 && last <= 420 + 32, `eased for AD_SETTLE_SEC, no longer (last eased frame at ${last} ms)`);
  assert.deepEqual(sync, noSync, 'no synchronous GPU read in the settling loop');
  // settled (adSettling false): a frame told unchanged now draws nothing at all
  gl.reset();
  presentQuiet(H, frame(0.8));
  assert.equal(gl.stats.draws, 0, 'settled: a frame told unchanged draws nothing');
  assert.equal(rafs.length, 0);
});

test('bare adaptive words settle by time on WebGL2 (VEIL_SETTLE_SEC, 0.5 s): no getBufferSubData, getError or readPixels', () => {
  const frame = settleScene({ adaptive: false, words: true });
  const { H, gl, rafs, clock, sync, pump } = settleHost();
  presentDamaged(H, frame(1.0));
  assert.equal(rafs.length, 0, 'new words settle at once, no frame asked');
  clock.now = 201;
  presentDamaged(H, frame(0.8));
  assert.equal(rafs.length, 1, 'what is behind them changed: frames asked while their ink eases');
  const last = pump();
  assert.equal(rafs.length, 0, 'settling ends by itself');
  assert.ok(last >= 500 - 16 && last <= 500 + 32, `eased for VEIL_SETTLE_SEC, no longer (last eased frame at ${last} ms)`);
  assert.deepEqual(sync, noSync, 'no synchronous GPU read in the settling loop');
  gl.reset();
  presentQuiet(H, frame(0.8));
  assert.equal(gl.stats.draws, 0, 'settled: a frame told unchanged draws nothing');
  assert.equal(rafs.length, 0);
});

// A still stream under the glass: its capture is never kept (unstableUnder), so each frame settling draws blurs it
// again; that is no change of what is behind it, or settling would never end. A frame the stream shows is one.
for (const [what, opts, sec] of [['adaptive glass', { adaptive: true }, 420], ['bare adaptive words', { adaptive: false, words: true }, 500]]) {
  test(`${what} over a still stream stops settling after ${sec} ms, and settles again as the stream shows a frame`, async () => {
    const { H, rafs, clock, sync, pump } = settleHost();
    const id = H.streamOpen();
    const frame = settleScene({ ...opts, stream: id });
    const show = async (ts) => {
      H.streamJpeg(id, new Uint8Array([0xff, 0xd8]), ts);
      for (let i = 0; i < 4; i++) await Promise.resolve();
      H.streamShow(id, ts);
    };
    await show(1);
    presentDamaged(H, frame(1.0));
    clock.now = 201;
    presentDamaged(H, frame(0.8));
    assert.ok(rafs.length >= 1, 'eases');
    let last = pump();
    assert.equal(rafs.length, 0, 'settling over a still stream ends by itself');
    assert.ok(last <= sec + 32, `stopped once its time was past (last eased frame at ${last} ms)`);
    // the stream shows a frame, the app presents it: what is behind changed, settling again, and stopping again
    await show(2);
    clock.now += 16;
    presentDamaged(H, frame(0.8));
    assert.ok(rafs.length >= 1, 'a frame of the stream shown: eases again');
    last = pump();
    assert.equal(rafs.length, 0, 'and stops again');
    assert.ok(last >= sec - 16 && last <= sec + 32, `eased for its time again (last eased frame at ${last} ms)`);
    assert.deepEqual(sync, noSync, 'no synchronous GPU read in the settling loop');
  });

  test(`${what} over a still stream stops settling after ${sec} ms though the app presents every frame told unchanged`, async () => {
    const { H, rafs, clock, pump } = settleHost();
    const id = H.streamOpen();
    const frame = settleScene({ ...opts, stream: id });
    presentDamaged(H, frame(1.0));
    clock.now = 201;
    presentDamaged(H, frame(0.8));
    assert.ok(rafs.length >= 1, 'eases');
    const last = pump({ quiet: frame(0.8) });
    assert.equal(rafs.length, 0, 'settling ends by itself');
    assert.ok(last >= sec - 16 && last <= sec + 32, `eased for its time, no longer (last eased frame at ${last} ms)`);
  });

  test(`${what} over a stream settles again as the stream shows a frame while it settles, nothing else presented`, async () => {
    const { H, rafs, clock, pump } = settleHost();
    const id = H.streamOpen();
    const frame = settleScene({ ...opts, stream: id });
    let shown = false;
    presentDamaged(H, frame(1.0));
    clock.now = 201;
    presentDamaged(H, frame(0.8));
    assert.ok(rafs.length >= 1, 'eases');
    // (a frame of the stream shown 200 ms in, as H.streamShow does: no frame presented by the app for it)
    H.streamJpeg(id, new Uint8Array([0xff, 0xd8]), 7);
    for (let i = 0; i < 4; i++) await Promise.resolve();
    const last = pump({ each: (t) => { if (!shown && t >= 200) { shown = true; H.streamShow(id, 7); } } });
    assert.ok(shown);
    assert.equal(rafs.length, 0, 'settling ends by itself');
    assert.ok(last >= 200 + sec - 16 && last <= 200 + sec + 48,
      `settled again from the frame the stream showed (last eased frame at ${last} ms)`);
  });
}

test('viewPlace reads layout for VIEWAT only for a shown view with INVAR_DRAW_LOG=1', () => {
  const { H, win, canvas } = makeHost({ dpr: 2 });
  const doc = win.document, create = doc.createElement;
  const reads = [], logs = [];
  const rect = (name, box) => () => { reads.push(name); return box; };
  doc.body.insertBefore = () => {};
  win.TextEncoder = TextEncoder;
  doc.createElement = tag => {
    const el = create(tag);
    el.getBoundingClientRect = tag === 'video'
      ? rect('video', { left: 12, top: 10, width: 160, height: 90 })
      : rect('clip', { left: 12, top: 20, right: 172, bottom: 100 });
    return el;
  };
  const id = H.viewOpen(1, 'video/mp4');
  canvas.getBoundingClientRect = rect('canvas', { left: 10, top: 20 });
  win.getComputedStyle = () => {
    reads.push('style');
    return { borderTopLeftRadius: '1px', borderTopRightRadius: '4px',
      borderBottomRightRadius: '2.5px', borderBottomLeftRadius: '3px' };
  };
  H.log = line => logs.push(line);
  const place = shown => H.viewPlace(id, 2, -10, 160, 90, 2, 0, 162, 80, shown);
  place(true);
  win.location.search = '?INVAR_DRAW_LOG=0';
  place(true);
  win.location.search = '?INVAR_DRAW_LOG=1';
  place(false);
  assert.deepEqual(reads, []);
  assert.deepEqual(logs, []);
  place(true);
  assert.deepEqual(reads, ['video', 'clip', 'canvas', 'style']);
  assert.deepEqual(logs, [`VIEWAT ${id} 4.0000 -20.0000 320.0000 180.0000 4.0000 0.0000 324.0000 160.0000 ` +
    '8.0000 2.0000 8.0000 5.0000 6.0000']);
});

const videoScene = (...rows) => ({ buf: Float64Array.from(rows.flatMap(r => [...r])), n: rows.length });
function videoFixture() {
  const { H, gl, win, rafs } = makeHost({ shadow: true });
  const doc = win.document, create = doc.createElement;
  doc.body.insertBefore = () => {};
  win.TextEncoder = TextEncoder;
  let callback;
  const video = Object.assign(create(), { videoWidth: 160, videoHeight: 90, readyState: 4,
    paused: true, currentTime: 0, buffered: [], pause() {}, requestVideoFrameCallback(f) { callback = f; } });
  doc.createElement = tag => tag === 'video' ? video : create(tag);
  const id = H.viewOpen(1, 'video/mp4');
  H.log = null;
  H.viewPlace(id, 0, -10, 160, 90, 0, 0, 160, 80, true);
  const hole = inst(0, 0, 160, 80, 9, 8388608 + id);
  hole[13] = 1 / 9; hole[14] = 1; hole[15] = 8 / 9;
  hole[36] = 9; hole[37] = -12;
  const glass = liquid(40, 20, 80, 40, -1);
  const frame = videoScene(hole, glass);
  gl.recording(true);
  const fire = name => video.listeners.get(name).forEach(fn => fn());
  const tick = () => rafs.splice(0).forEach(f => f(16));
  const uploads = () => gl.ops.filter(op => op[0] === 'texImage2D' && op.at(-1) === video).length;
  const step = presentedFrames => callback(0, { presentedFrames });
  return { H, gl, video, id, hole, glass, frame, fire, step, tick, uploads };
}

test('only a visible video behind a later capture becomes its picture, preserving UVs and corners', () => {
  const { H, gl, id, hole, glass, frame, uploads } = videoFixture();
  const page = H.viewOpen(2, '<p>Page</p>');
  const other = hole.slice(); other[20] = 8388608 + page;
  const clipped = hole.slice(); clipped[16] = 158;
  for (const f of [videoScene(hole), videoScene(glass, hole), videoScene(clipped, glass), videoScene(other, glass),
    videoScene(hole, liquid(300, 60, 80, 40, -1))]) presentDamaged(H, f);
  assert.equal(uploads(), 0);
  presentDamaged(H, frame);
  assert.equal(uploads(), 1);
  assert.equal(frame.buf[5], 9);
  const expected = Float32Array.from(hole); expected[5] = 4;
  assert.deepEqual(gl.held.inst.slice(0, INST), expected);
  presentDamaged(H, frame, [[300, 300, 4, 4]]);
  presentQuiet(H, frame);
  assert.equal(uploads(), 1);
  const frost = glass.slice(); frost[5] = 5;
  presentDamaged(H, videoScene(hole, frost));
  assert.equal(gl.held.inst[5], 4);
  assert.equal(uploads(), 1);
  H.viewClose(id);
  assert.ok(gl.ops.some(op => op[0] === 'deleteTexture'));
});

test('new decoded frames redraw the cached scene without another app present, even when stood is unchanged', () => {
  const { H, gl, video, frame, hole, fire, step, tick, uploads } = videoFixture();
  video.readyState = 1;
  presentDamaged(H, frame);
  assert.equal(gl.held.inst[5], 9);
  video.readyState = 4;
  fire('loadeddata'); tick(); tick();
  assert.equal(uploads(), 1);
  assert.equal(gl.held.inst[5], 4);
  video.paused = false;
  fire('playing');
  step(10); tick(); tick();
  assert.equal(uploads(), 2);
  step(10); tick();
  assert.equal(uploads(), 2);
  step(11); step(12); tick(); tick();
  assert.equal(uploads(), 3);
  presentDamaged(H, videoScene(hole), [[400, 400, 1, 1]]);
  assert.equal(gl.held.inst[5], 9);
  step(13); tick(); tick();
  assert.equal(uploads(), 3);
  presentDamaged(H, frame, [[400, 400, 1, 1]]);
  assert.equal(uploads(), 4);
});

test('failed video upload leaves a hole on cached draws and recovers on the next seek', () => {
  const { H, gl, video, frame, fire, tick, uploads } = videoFixture();
  presentDamaged(H, frame);
  const upload = gl.gl.texImage2D;
  let failures = 0;
  gl.gl.texImage2D = (...args) => {
    if (args.at(-1) === video) { failures++; throw new Error('unavailable'); }
    upload(...args);
  };
  fire('seeked'); tick(); tick();
  assert.equal(gl.held.inst[5], 9);
  tick(); tick();
  presentDamaged(H, frame);
  assert.equal(gl.held.inst[5], 9);
  assert.equal(failures, 1);
  gl.gl.texImage2D = upload;
  fire('seeked'); tick(); tick();
  assert.equal(gl.held.inst[5], 4);
  assert.equal(uploads(), 2);
});

test('hiding a playing view removes its cached picture without waiting for another app frame', () => {
  const { H, gl, frame, id, tick, uploads } = videoFixture();
  presentDamaged(H, frame);
  H.viewPlace(id, 0, 0, 160, 90, 0, 0, 0, 0, false);
  tick(); tick();
  assert.equal(gl.held.inst[5], 9);
  assert.equal(uploads(), 1);
});

test('a permanently denied video stays a hole across subsequent decoded frames', () => {
  const { H, gl, video, frame, step, fire, tick } = videoFixture();
  const upload = gl.gl.texImage2D;
  let attempts = 0;
  gl.gl.texImage2D = (...args) => {
    if (args.at(-1) === video) { attempts++; throw new DOMException('Not permitted', 'SecurityError'); }
    upload(...args);
  };
  presentDamaged(H, frame);
  video.paused = false;
  fire('playing');
  step(1); tick(); tick();
  step(2); tick();
  presentDamaged(H, frame);
  assert.equal(attempts, 1);
  assert.equal(gl.held.inst[5], 9);
});

test('unchanged plain blur reuses only the last intact pyramid, with a fresh composite', () => {
  const { H, win, gl, canvas } = makeHost({ w: 800, h: 600, dpr: 1, instrument: source => source
    .replace('function winSave(s) {', 'window.state = { winSave, winLoad, resizeOnly }; function winSave(s) {')
    .replace(/function postPass\([^)]*\) {/, '$& if (window.failPost) return false;') });
  const open = inst(150, 150, 30, 30, 14), close = inst(0, 0, 0, 0, 15);
  open[7] = 36;
  const fill = inst(150, 150, 30, 30, 0), shadow = inst(150, 150, 30, 30, 2);
  shadow[7] = 4;
  const rows = [open, shadow, fill, fill, fill, fill, close];
  const button = inst(160, 160, 24, 12, 0);
  button[11] = 0.6;
  const damage = [[158, 158, 28, 16]];
  function draw(layer = rows, dirty = null) {
    button[8] = 1 - button[8];
    const buf = Float64Array.from([...layer, button].flatMap(r => Array.from(r)));
    gl.recording(true);
    presentDamaged(H, { buf, n: layer.length + 1 }, dirty);
    const count = name => gl.ops.filter(([op]) => op === name).length;
    return [count('drawArrays'), captureBlits(gl), count('clear')];
  }
  const save = () => { const s = {}; win.state.winSave(s); return s; };
  const empty = save();
  // Both frames clear the canvas and screen. Only the cold one clears the layer and pyramid.
  assert.deepEqual(draw(rows, damage), [5, 1, 9]);
  const first = save();
  assert.deepEqual(draw(rows, damage), [0, 0, 2]);
  assert.equal(gl.ops.filter(([op]) => op === 'drawArraysInstanced').length, 2); // composite, button
  let unit, img;
  const composites = [];
  close[11] = 0.5;
  close[16] = 155;
  close[42] = 200;
  assert.equal(draw()[0], 0);
  for (const [op, a, b, , , , data] of gl.ops) {
    if (op === 'activeTexture') unit = a;
    if (op === 'bindTexture' && unit === gl.gl.TEXTURE1) img = b;
    if (op === 'texSubImage2D' && data.length === INST && data[5] === 4)
      composites.push([img, data[11], data[16], data[42]]);
  }
  assert.deepEqual(composites, [[first.blPy[3].t, 0.5, 155, 200]]);
  close[42] = 0;
  for (const [row, slot, v] of [[fill, 8, 0.6], [fill, 0, 151], [fill, 16, 152], [fill, 4, 4],
    [fill, 12, -0], [open, 7, 35], [open, 0, 151], [open, 2, 32]]) {
    const old = row[slot];
    row[slot] = v;
    assert.equal(draw()[0], 5, 'changed slot ' + slot);
    row[slot] = old;
    assert.equal(draw()[0], 5);
  }
  for (const child of [inst(150, 150, 10, 10, 4, 1), inst(150, 150, 10, 10, 1),
    liquid(150, 150, 10, 10, -2), inst(150, 150, 10, 10, 8),
    Object.assign(fill.slice(), { 23: -3 }), Object.assign(fill.slice(), { 32: 1 })]) {
    const other = [open, child, close];
    draw(other);
    assert.ok(draw(other)[0] >= 5);
  }
  const nested = [open, ...rows, close];
  draw(nested);
  assert.equal(draw(nested)[0], 10);
  const pair = [...rows, open, fill, close];
  draw(pair);
  assert.equal(draw(pair)[0], 10);
  const long = [open, ...Array(9).fill(fill), close];
  draw(long);
  assert.equal(draw(long)[0], 5);
  draw(rows, damage);
  const far = inst(430, 20, 340, 40, 14);
  far[7] = 4;
  assert.equal(draw([far, fill, close, ...rows], damage)[0], 5, 'off-cut growth');
  canvas.width++;
  assert.equal(draw()[0], 5);
  canvas.height++;
  assert.equal(draw()[0], 5);
  // Keep the framebuffer and expanded bounds identical while changing only scale.
  const full = inst(0, 0, 800, 600, 14);
  full[7] = 36;
  const scaled = [full, fill, close];
  assert.equal(draw(scaled)[1], 0, 'full-screen plain blur has no glass capture');
  const w = canvas.width, h = canvas.height;
  win.devicePixelRatio = 2;
  win.state.resizeOnly();
  canvas.width = w; canvas.height = h;
  assert.equal(draw(scaled)[0], 5);
  win.failPost = true;
  draw([open, fill, close]);
  win.failPost = false;
  assert.equal(draw([open, fill, close])[0], 5);
  const second = save();
  win.state.winLoad(empty);
  assert.equal(draw([open, fill, close])[0], 5, 'a fresh window cannot reuse another pyramid');
  assert.notEqual(save().blPy[3].t, second.blPy[3].t);
  draw(rows);
  win.state.winLoad(second);
  assert.equal(draw([open, fill, close])[0], 0);
  for (const f of canvas.listeners.get('webglcontextlost')) f({ preventDefault() {} });
  assert.equal(save().blPyCache, null);
  win.state.winLoad(first);
  H.stop();
  assert.equal(save().blPyCache, null);
});

test('left-aligned blur draws plain children into the first pyramid level, including on partial redraw', () => {
  const { H, gl, win } = makeHost({ w: 380, h: 723, dpr: 3, instrument: source => source
    .replace(/function postPass\([^)]*\) {/, '$& if (window.failPost) return false;') });
  const g = gl.gl, attachments = new Map();
  const begin = (x = 19, y = 550, h = 173, sigma = 36) => {
    const b = inst(x, y, 342, h, 14);
    b[6] = 1; b[7] = sigma;
    return b;
  };
  const fill = inst(30, 600, 90, 55, 0), end = inst(0, 0, 0, 0, 15);
  function draw(rows, dirty) {
    const buf = new Float64Array(rows.length * INST);
    rows.forEach((row, i) => buf.set(row, i * INST));
    gl.recording(true);
    presentDamaged(H, { buf, n: rows.length }, dirty);
    // Track both binding points: showing the retained canvas is a separate blit to null.
    let read, target, texture, child, source, composite, unit, image;
    const copies = [], screen = [];
    for (const [op, a, b, c, d, ...rest] of gl.ops) {
      if (op === 'bindFramebuffer') {
        if (a !== g.DRAW_FRAMEBUFFER) read = b;
        if (a !== g.READ_FRAMEBUFFER) target = b;
      }
      if (op === 'framebufferTexture2D') attachments.set(d, target);
      if (op === 'activeTexture') unit = a;
      if (op === 'bindTexture') {
        texture = b;
        if (unit === g.TEXTURE1) image = b;
      }
      if (op === 'drawArraysInstanced' && !child) child = target;
      if (op === 'drawArrays' && !source) source = attachments.get(texture);
      if (op === 'drawArraysInstanced') composite = attachments.get(image);
      if (op === 'blitFramebuffer') (target === null ? screen : copies).push({
        read, target, rect: [a, b, c, d, ...rest.slice(0, 4)],
      });
    }
    return { child, source, copies, screen, composite };
  }
  function direct(rows, dirty) {
    const r = draw(rows, dirty);
    assert.equal(r.copies.length, 0, 'no layer-to-pyramid copy');
    assert.ok(r.child);
    assert.equal(r.child, r.source, 'first downsample reads the child draw target');
    return r;
  }
  const layer = [begin(), fill, end];
  direct(layer);
  const large = direct([begin(19, 425, 298), ...Array(8).fill(fill), end]);
  assert.ok(gl.ops.some(([op, x, y, w, h]) => op === 'scissor' && x === 0 && y === 0 && w === 1140 && h === 1224));
  assert.equal(direct(layer).child, large.child, 'reuse the larger pyramid when the layer shrinks');
  const damage = [[30, 600, 60, 40]];
  // Keep testing the direct write path on misses.
  fill[8] = 0.3;
  direct(layer, damage);
  fill[8] = 0.4;
  const part = direct(layer, damage);
  assert.equal(part.screen.length, 1);
  assert.ok(part.screen[0].read && part.screen[0].read !== part.child);
  assert.deepEqual(part.screen[0].rect, [0, 0, 1140, 2169, 0, 0, 1140, 2169]);
  assert.ok(gl.ops.some(([op, x, y, w, h]) => op === 'scissor' && w < 1140 && h < 849));

  assert.equal(draw(layer, damage).source, undefined, 'unchanged direct blur skips downsampling');
  const scissors = () => gl.ops.filter(([op]) => op === 'scissor').map(op => op.slice(1));
  const tops = () => gl.ops.filter(([op, loc]) => op === 'uniform1f' && loc.u === 'u_top').map(op => op[2]);
  const rounded = inst(0, 170, 380, 530, 0);
  rounded.fill(46, 36, 40);
  for (const [open, child, bottom, height] of [
    [begin(19, 425), fill, 45, 1179],
    [begin(19, 550, 50), fill, 39, 810],
    [begin(19, 247 + 2 / 3, 342), rounded, 70, 1686],
  ]) {
    const rows = [open, child, end];
    direct(rows);
    const views = gl.ops.filter(([op]) => op === 'viewport').map(op => op.slice(1));
    assert.ok(views.some(([, y, w, h]) => y === -bottom && w === 1140 && h === 2169));
    assert.deepEqual(views.at(-1), [0, 0, 1140, 2169]);
    assert.deepEqual(scissors()[0], [0, 0, 1140, height]);
    assert.deepEqual(tops(), [2169 - bottom, 2169]);
    const hit = draw(rows);
    assert.equal(hit.source, undefined);
    assert.equal(hit.copies.length, 0);
    assert.deepEqual(tops(), [2169]);
  }

  // Force a miss inside an existing partial canvas. The child bands use local
  // scissors, then the composite restores the original damage in canvas space.
  const shifted = [begin(19, 425), rounded, end];
  const partial = direct(shifted, damage);
  const cuts = scissors();
  assert.ok(cuts.length > 5);
  assert.deepEqual(cuts.slice(-3, -1), [[0, 21, 1140, 5], [0, 0, 1140, 1179]]);
  assert.deepEqual(cuts.at(-1), cuts[0]);
  assert.ok(cuts[0][2] < 1140);
  assert.deepEqual(tops(), [2124, 2169]);
  assert.equal(partial.screen.length, 1);
  assert.ok(partial.screen[0].read !== partial.child);

  // A failed first pass composites the child's level zero without caching it.
  rounded[8] = 0.5;
  win.failPost = true;
  const failed = draw(shifted);
  assert.equal(failed.source, undefined);
  assert.ok(failed.child && failed.child === failed.composite);
  assert.equal(failed.copies.length, 0);
  assert.deepEqual(tops(), [2124, 2169]);
  win.failPost = false;
  direct(shifted);
  assert.equal(draw(shifted).source, undefined);

  const offset = begin(19, 425);
  for (const [rows, x, y] of [
    [[begin(111), fill, end], 3, 0],
    ...[[5, 2], [6, 1], [20, 1], [21, 1], [22, 1], [23, -3], [32, 1], [35, 1],
      [53, 5], [55, -5], [57, 5], [59, -5]].map(([slot, value]) =>
      [[offset, Object.assign(fill.slice(), { [slot]: value }), end], 0, 45]),
    [[begin(), ...Array(9).fill(fill), end], 0, 0],
    [[begin(), fill, inst(30, 600, 90, 55, 0, 1), end], 0, 0],
    [[begin(), fill, inst(30, 600, 90, 55, 1), end], 0, 0],
  ]) {
    const { child, source, copies } = draw(rows);
    assert.equal(copies.length, 1);
    assert.deepEqual(copies[0].rect.slice(0, 2), [x, y]);
    assert.deepEqual(copies[0].rect.slice(4, 6), [0, 0]);
    assert.ok(child && source && child !== source);
    assert.equal(copies[0].read, child);
    assert.equal(copies[0].target, source);
  }
  assert.equal(draw([begin(), ...layer, end]).copies.length, 2);
  assert.equal(draw([offset, ...shifted, end]).copies.length, 2);
  assert.equal(draw([begin(), end]).copies.length, 1);
  const pass = draw([begin(19, 550, 173, 0), fill, end]);
  assert.equal(pass.copies.length, 0);
  assert.equal(pass.source, undefined);
});

test('only adjacent top-level blur markers with two reversed clips omit the layer work', () => {
  // The album cover beyond the bottom and top edges, still inside the blur margin.
  function pair(y, sigma = 36) {
    return [14, 15].map(kind => {
      const row = inst(20, y, 340, 340, kind);
      row[7] = sigma;
      row.fill(1, 8, 12);
      row.set([0, 0, -1, -1], 16);
      return row;
    });
  }
  function draw(rows, partial = false) {
    const { H, gl } = makeHost({ w: 380, h: 723, dpr: 3 });
    const frame = { buf: new Float64Array(rows.length * INST), n: rows.length };
    rows.forEach((row, i) => frame.buf.set(row, i * INST));
    if (partial) presentDamaged(H, frame);
    gl.recording(true);
    presentDamaged(H, frame, partial ? [[0, 0, 380, 30]] : null);
    return gl.ops.filter(([op, x, y, w, h]) =>
      (op === 'blitFramebuffer' && !(x === 0 && y === 0 && w === 1140 && h === 2169)) ||
      op === 'drawArrays' || op === 'drawArraysInstanced').map(([op]) => op);
  }
  const copy = 'blitFramebuffer', composite = 'drawArraysInstanced';
  const work = [copy, ...Array(5).fill('drawArrays'), composite];
  const top = -343.3333435058594;
  const [open, close] = pair(top);
  for (const clip of [[0, 0, 380, 723], [0, 0, 0, 0], [1, 2, 1, 5], [1, 2, 3, 2]]) {
    const [a, b] = pair(top);
    a.set(clip, 16);
    b.set(clip, 16);
    assert.deepEqual(draw([a, b]), work);
    assert.deepEqual(draw([open, b]), work);
    assert.deepEqual(draw([a, close]), work);
  }
  for (const side of [0, 1]) {
    const projected = pair(top);
    projected[side][44] = 1;
    assert.deepEqual(draw(projected), work);
    const rounded = pair(top);
    rounded[side][5] += 0.25;
    assert.deepEqual(draw(rounded), work);
  }
  const fill = inst(40, 12, 20, 20, 0);
  assert.deepEqual(draw([open, open, close, close]), [...work, ...work]);
  // A plain child still draws, runs all five passes and composites, without the copy.
  assert.deepEqual(draw([open, fill, close]), [composite, ...Array(5).fill('drawArrays'), composite]);
  const rotated = fill.slice();
  rotated[32] = 0.1;
  assert.deepEqual(draw([open, rotated, close]), [composite, ...work]);
  const opacity = pair(10, 0);
  opacity[0][6] = 1;
  // An empty opacity group is a clear layer drawn over the page: left out, and kept as soon as it holds something.
  assert.deepEqual(draw(opacity), []);
  assert.deepEqual(draw([opacity[0], fill, opacity[1]]), [composite, composite]);
  for (const y of [829.6666870117188, 729.6666870117188, top, -444.6666564941406]) {
    assert.deepEqual(draw(pair(y)), [], 'empty cover at y=' + y);
  }
  assert.deepEqual(draw([open, close], true), []);
  const normal = inst(20, 10, 340, 340, 14);
  normal[7] = 36;
  const before = liquid(5, 5, 35, 20, -1), after = liquid(90, 5, 35, 20, -2);
  assert.deepEqual(draw([before, ...opacity, after]), draw([before, ...pair(top, 0), after]));
  const follow = [after, normal, fill, inst(0, 0, 0, 0, 15)];
  for (const partial of [false, true]) {
    // An inactive pair also resets the glass binding without changing the target.
    assert.deepEqual(draw([before, open, close, ...follow], partial),
      draw([before, ...pair(top, 0), ...follow], partial));
  }
});

test('a clipped blur keeps the pyramid size sampled by later layers across 256 pixels', () => {
  const { H, gl } = makeHost({ w: 380, h: 723, dpr: 3 });
  function draw(rows) {
    gl.recording(true);
    presentDamaged(H, { buf: Float64Array.from(rows.flatMap(r => Array.from(r))), n: rows.length });
    return gl.ops.filter(([op, , , format]) => op === 'texStorage2D' && format === gl.gl.RGBA8)
      .map(([, , , , w, h]) => [w, h]);
  }
  const empty = [14, 15].map(kind => {
    const row = inst(20, 100, 340, 340, kind);
    row[7] = 36;
    row.set([0, 0, -1, -1], 16);
    return row;
  });
  assert.deepEqual(draw(empty), [[1140, 2169], [1140, 1792], [570, 896], [285, 448], [143, 224], [1140, 1792], [570, 896], [285, 448], [143, 224]]);
  assert.equal(gl.ops.filter(([op]) => op === 'framebufferTexture2D').length, 9);
  // At 3x with 14 points of margin on either side, the padded sizes are 255 and 258.
  for (const size of [57, 58, 57]) {
    const markers = [14, 15].map(kind => {
      const row = inst(121, 231, size, size, kind);
      row[7] = 4;
      return row;
    });
    const left = inst(121, 231, size * 0.58, size, 0);
    const right = inst(121 + size * 0.57, 232, size * 0.43, size - 2, 0);
    assert.deepEqual(draw([markers[0], left, right, markers[1]]), []);
    assert.ok(!gl.ops.some(([op]) => op === 'framebufferTexture2D'));
    const step = gl.ops.find(([op, loc, , , mode]) => op === 'uniform4f' && loc.u === 'u_a' && mode === 1);
    assert.deepEqual(step.slice(2, 4), [1 / 1140, 1 / 1792]);
    const upload = gl.ops.find(([op, , , , , , data]) => op === 'texSubImage2D' && data.length === INST && data[5] === 4);
    const px = (size + 28) * 3;
    assert.deepEqual(Array.from(upload[6].slice(12, 16)),
      [0, Math.fround(px / 1792), Math.fround(px / 1140), Math.fround(-px / 1792)]);
  }
});

test('partial redraw skips distant effects but keeps the progressive donor and popup', () => {
  const { H, win, gl } = makeHost({ w: 800, h: 600, dpr: 1, instrument: source => source
    .replace(/function capture\([^)]*\) {/, '$& window.captures.push(start);')
    .replace(/function drawRun\([^)]*\) {/, '$& window.runs.push(first);')
    .replace(/function postPass\([^)]*\) {/, '$& window.posts++;')
    .replace('const d = donors.get(runDonor);', '$& if (d) window.served.push(runDonor);') });
  win.navigator.webdriver = true;
  const lens = inst(400, 360, 320, 80, 8);
  lens[7] = 6; lens[12] = 1;
  const open = inst(400, 200, 320, 80, 14);
  open[7] = 6;
  const remote = liquid(490, 500, 100, 36, -1);
  remote[14] = 0;
  const edge = inst(0, 0, 350, 50, 5, -2);
  edge[6] = 1; edge[7] = 4; edge[11] = 0; edge[15] = 1; edge[22] = -1;
  const popup = liquid(200, 10, 120, 36, -3);
  const words = inst(20, 10, 16, 16, 7);
  words[6] = 7; words[14] = words[15] = 16;
  words[21] = 28; words[22] = 18; words[23] = -(8 * 4096 + 8);
  const rows = [lens, inst(400, 360, 320, 80, 0), open, inst(400, 200, 320, 80, 0),
    inst(400, 200, 320, 80, 15), remote, edge, popup, words];
  function draw(rects) {
    win.runs = []; win.captures = []; win.served = []; win.posts = 0;
    gl.recording(true);
    presentDamaged(H, { buf: Float64Array.from(rows.flatMap(r => Array.from(r))), n: rows.length }, rects);
    return [win.captures, win.runs, win.posts, win.served];
  }
  const full = draw([[0, 0, 800, 600]]);
  assert.deepEqual(full.slice(0, 2), [[5, 6, 7], [1, 0, 3, 5, 6, 7, 8]]);
  assert.ok(full[2] > 0);
  assert.deepEqual(draw([[20, 10, 300, 35]]), [[6, 7], [6, 7, 8], 0, [-2]]);
});

test('an off-cut blur grows the pyramid before the first visible blur samples it', () => {
  const { H, gl } = makeHost({ w: 800, h: 600, dpr: 1 });
  function layer(x, width) {
    const open = inst(x, 50, width, 60, 14);
    open[7] = 4;
    return [open, inst(x, 50, width, 60, 0), inst(x, 50, width, 60, 15)];
  }
  const rows = [...layer(400, 320), ...layer(40, 57)];
  presentDamaged(H, { buf: new Float64Array(0), n: 0 }, [[0, 0, 800, 600]]);
  gl.recording(true);
  presentDamaged(H, { buf: Float64Array.from(rows.flatMap(r => Array.from(r))), n: rows.length }, [[20, 20, 110, 110]]);
  const composites = gl.ops.filter(([op, , , , , , data]) =>
    op === 'texSubImage2D' && data.length === INST && data[5] === 4);
  assert.equal(composites.length, 1);
  assert.equal(composites[0][6][14], Math.fround((57 + 28) / 512));
});

test('merged glass uses the whole group for each cut and only measures distant captures once', () => {
  const { H, win } = makeHost({ w: 800, h: 600, dpr: 1, instrument: source => source
    .replace(/function grabOf\([^)]*\) {/, '$& window.grabs.push(start);')
    .replace(/function drawRun\([^)]*\) {/, '$& window.runs.push(first);') });
  win.navigator.webdriver = true;
  const rows = [liquid(40, 20, 60, 30, -1), liquid(120, 20, 60, 30, -1), liquid(510, 450, 80, 30, -2)];
  for (const row of rows) row[14] = 0;
  rows[0][23] = rows[1][23] = 4;
  const frame = { buf: Float64Array.from(rows.flatMap(r => Array.from(r))), n: rows.length };
  function draw(rects) {
    win.grabs = []; win.runs = [];
    presentDamaged(H, frame, rects);
    return win.runs;
  }
  assert.deepEqual(draw([[0, 0, 800, 600]]), [0, 2]);
  assert.deepEqual(draw([[150, 30, 4, 4], [700, 200, 4, 4]]), [0]);
  assert.equal(win.grabs.filter(start => start === 2).length, 1);
  assert.deepEqual(draw([[150, 30, 4, 4], [530, 460, 4, 4]]), [0, 2]);
});

test('retained groups expand before presentation, with float32 moves, cuts and lens accounting', async () => {
  const { H } = makeHost({ instrument: src => src.replace('const status = renderBackend.present(buf, n, r, g, b);',
    'H.flat = buf; H.count = n; const status = "presented";') });
  const { attachHostBridge } = await import('../web/pion_host_bridge.mjs');
  const mem = new WebAssembly.Memory({ initial: 1 });
  const prev = globalThis.__mbhost;
  const { bridge } = attachHostBridge({ imports: { pion_rt: {} }, getMemory: () => mem });
  const head = (id, n = 1, dx = 0, dy = 0) => {
    const h = new Float32Array(INST);
    h.set([dx, dy]); h[5] = 13; h.set([id, 0, n, 9], 12);
    return h;
  };
  const show = (h, n = 1) => {
    const frame = new Float32Array(n * INST);
    frame.set(h);
    H.present(frame, n, 1, 1, 1);
    return H.flat;
  };
  try {
    globalThis.__mbhost = {};
    assert.equal(bridge.mb_web_groups_here(), 0);
    globalThis.__mbhost = H;
    assert.equal(bridge.mb_web_groups_here(), 1);
    const row = Float32Array.from(inst(-0, 1.3, 10, 10, 11));
    row.set([7, 8, 9, 10], 12);
    row.set([-10, -20, 50, 60], 16);
    row.set([1, 2, 3, 4], 40);
    row.set([5, 6, 7, 8], 60);
    new Float32Array(mem.buffer, 8, INST).set(row);
    new Float64Array(mem.buffer, 512, 1)[0] = 0x3dfff;
    bridge.mb_web_group_set(1, 8, 512, 1);
    mem.grow(1);
    const nested = head(1, 1, 0.2, -0.2);
    nested.set([-4, -8, 100, 100], 16);
    H.groupSet(2, nested, [0], 1);
    const top = head(2, 1, 0.1, -0.1);
    top.set([-6, -9, 40, 80], 16);
    const expected = row.slice(), dx = Math.fround(top[0] + nested[0]);
    for (const j of [0, 33, 40, 42, 56, 58, 60, 62]) expected[j] += dx;
    for (const j of [1, 19, 34, 41, 43, 52, 54, 61, 63]) expected[j] -= dx;
    expected.set([-4, -8, 40], 16);
    const flat = show(top);
    assert.equal(H.count, 1);
    assert.deepEqual(Array.from(new Uint32Array(flat.buffer, flat.byteOffset, INST)), Array.from(new Uint32Array(expected.buffer)));
    assert.equal(show(head(1)), flat);
    assert.ok(Object.is(flat[0], 0), 'adding +0 must clear a negative zero');
    const slice = head(1);
    slice[13] = 1;
    show(slice); assert.equal(H.count, 0);
    for (let i = 3; i <= 9; i++) H.groupSet(i, head(i - 1), [0], 1);
    show(head(8)); assert.equal(H.count, 1);
    show(head(9)); assert.equal(H.count, 0);
    H.groupSet(9, head(9), [0], 1);
    show(head(9)); assert.equal(H.count, 0);
    bridge.mb_web_group_drop(1);
    show(top); assert.equal(H.count, 0);
    const tail = new Float32Array(3 * INST);
    tail.set(inst(200, 200, 1, 1, 0)); tail.set(inst(200, 200, 1, 1, 12), INST);
    tail.set(inst(0, 0, 1, 1, 17), 2 * INST);
    new Uint32Array(tail.buffer)[INST + 47] = 0x7fa12345;
    H.groupSet(1, tail, [0, 0, 256], 3);
    const cut = head(1, 3, 1, 2);
    cut.set([0, 0, 20, 20], 16);
    const kept = show(cut, 3);
    assert.equal(H.count, 2);
    assert.equal(kept[5], 12);
    assert.equal(new Uint32Array(kept.buffer)[47], 0x7fa12345);
    assert.deepEqual(Array.from(kept.slice(INST + 32, INST + 40)), [1, 2, 1, 2, 1, 2, 1, 2]);
    const lens = new Float32Array(2 * INST);
    lens[5] = 8; lens[12] = 2; lens.set(cut, INST);
    show(lens, 4); assert.equal(H.count, 4);
    H.groupSet(1, null, null, 0);
    show(lens, 4); assert.equal(H.count, 3);
    assert.ok(H.flat.slice(INST, 3 * INST).every(x => x === 0));
  } finally { globalThis.__mbhost = prev; }
});

test('pure glass LRU cache hit skips mainState and only rebinds TEXTURE2', () => {
  const { H, gl } = makeHost({ w: 390, h: 844, dpr: 2 });
  const bg = inst(0, 0, 390, 844, 0);
  bg[8] = 0.96; bg[9] = 0.96; bg[10] = 0.98; bg[11] = 1;
  const g1 = liquid(20, 740, 160, 56, -1);
  g1[7] = 6; g1[11] = 0.404; g1[14] = 0; // non-adaptive regular liquid
  const g2 = liquid(200, 740, 70, 56, -2);
  g2[7] = 6; g2[11] = 0.404; g2[14] = 0;
  const g3 = liquid(290, 740, 70, 56, -3);
  g3[7] = 6; g3[11] = 0.404; g3[14] = 0;
  const mover = inst(20, 40, 30, 30, 0);
  mover[8] = 0.2; mover[9] = 0.5; mover[10] = 0.9; mover[11] = 1;
  const pack = (rows) => ({ buf: Float64Array.from(rows.flatMap(r => Array.from(r))), n: rows.length });
  // Frame 1: cold misses populate all three LRU glass slots.
  presentDamaged(H, pack([bg, mover, g1, g2, g3]));
  // Frame 2: move only the distant top box; all three bottom glass islands hit LRU with zero reblur/ad/veil work.
  mover[0] = 24;
  gl.recording(true);
  presentDamaged(H, pack([bg, mover, g1, g2, g3]));
  const blitOps = gl.ops.filter(([op]) => op === 'blitFramebuffer');
  assert.equal(blitOps.length, 0, 'steady-state LRU hits emit zero backdrop blits');
  const vpOps = gl.ops.filter(([op]) => op === 'viewport');
  const vaoOps = gl.ops.filter(([op]) => op === 'bindVertexArray');
  const useOps = gl.ops.filter(([op]) => op === 'useProgram');
  // Frame entry does 1 clear + 1 initial mainState() (2 viewport/bindVertexArray); none of the 3 LRU hits re-run mainState().
  assert.equal(vpOps.length, 2, `expected 2 viewport calls (0 from 3 LRU hits), got ${vpOps.length}`);
  assert.equal(vaoOps.length, 2, `expected 2 bindVertexArray calls (0 from 3 LRU hits), got ${vaoOps.length}`);
  // Keeping progNow across pure LRU hits also elides redundant useProgram calls between consecutive glass captures.
  assert.equal(useOps.length, 2, `expected 2 useProgram calls (1 UI + 1 glass), got ${useOps.length}`);
  const tex2Binds = gl.ops.filter(([op, arg], idx) =>
    op === 'activeTexture' && arg === gl.gl.TEXTURE2 && gl.ops[idx + 1]?.[0] === 'bindTexture');
  assert.equal(tex2Binds.length, 4, 'initial mainState + 3 LRU hits each bind TEXTURE2 once');
});

test('ensureLevels 512px minimum floor avoids 256 -> 512 pyramid reallocation when a clear lens lifts', () => {
  const { H, gl } = makeHost({ w: 393, h: 852, dpr: 3 });
  const bg = inst(0, 0, 393, 852, 0);
  bg[8] = 0.96; bg[9] = 0.96; bg[10] = 0.98; bg[11] = 1;
  const pack = (rows) => ({ buf: Float64Array.from(rows.flatMap(r => Array.from(r))), n: rows.length });
  // Frame 1: small clear lens (58x38pt -> ~220px at 3x; 512px floor sizes lv at 512x512 instead of 256x256).
  const lensSmall = liquid(40, 740, 58, 38, -1);
  lensSmall[7] = 0; lensSmall[11] = 0; lensSmall[14] = 0;
  gl.recording(true);
  presentDamaged(H, pack([bg, lensSmall]));
  const initRgba8 = gl.ops.filter(([op, , , format]) => op === 'texStorage2D' && format === gl.gl.RGBA8)
    .map(([, , , , w, h]) => [w, h]);
  assert.ok(initRgba8.some(([w, h]) => w === 512 && h === 512),
    `expected 512x512 floor on initial clear-lens pyramid, got ${JSON.stringify(initRgba8)}`);
  // Frame 2: lens lifts to 86x56pt (~310px at 3x -> stays inside 512px floor, zero lv tear-down/reallocation).
  const lensLifted = liquid(40, 732, 86, 56, -1);
  lensLifted[7] = 0; lensLifted[11] = 0; lensLifted[14] = 0;
  gl.recording(true);
  presentDamaged(H, pack([bg, lensLifted]));
  const deletes = gl.ops.filter(([op]) => op === 'deleteTexture');
  assert.equal(deletes.length, 0, `expected 0 pyramid deleteTexture calls across 220px -> 310px lift, got ${deletes.length}`);
  const rgb10Allocs = gl.ops.filter(([op, , , format]) => op === 'texStorage2D' && format === gl.gl.RGB10_A2);
  assert.equal(rgb10Allocs.length, 0, `expected 0 pyramid RGB10_A2 reallocations on lift, got ${rgb10Allocs.length}`);
});

test('groupSet lazily computes and caches allCullable and copy, and converts masks identically', () => {
  const replaceOnce = (src, from, to) => {
    assert.ok(src.includes(from), `missing instrumentation anchor: ${from}`);
    return src.replace(from, to);
  };
  const { H } = makeHost({
    instrument: src => {
      src = replaceOnce(src, 'const status = renderBackend.present(buf, n, r, g, b);',
        'H.flat = buf; H.count = n; const status = "presented";');
      src = replaceOnce(src, 'const groups = new Map();',
        'const groups = new Map(); H.allCullCalls = 0; H.copyCalls = 0; H.emitCalls = 0; H.groupGet = (id) => groups.get(id);');
      src = replaceOnce(src, 'function groupCalcBounds(g) {',
        'function groupCalcBounds(g) { H.allCullCalls++;');
      src = replaceOnce(src, 'function groupCalcCopy(g) {',
        'function groupCalcCopy(g) { H.copyCalls++;');
      src = replaceOnce(src, 'function groupEmit(a, b, mask, dx, dy, h0, h1, h2, h3, hasH, cut) {',
        'function groupEmit(a, b, mask, dx, dy, h0, h1, h2, h3, hasH, cut) { H.emitCalls++;');
      return src;
    },
  });
  const reset = () => { H.allCullCalls = 0; H.copyCalls = 0; H.emitCalls = 0; };
  const head = (id, n = 1, dx = 0, dy = 0, fade = 0, cut = null) => {
    const h = new Float32Array(INST);
    h[0] = dx; h[1] = dy; h[5] = 13; h[11] = fade; h[12] = id; h[13] = 0; h[14] = n;
    if (cut) h.set(cut, 16);
    return h;
  };
  const show = (h, n = h.length / INST) => {
    const frame = new Float32Array(n * INST);
    frame.set(h);
    H.present(frame, n, 1, 1, 1);
    return H.flat;
  };
  const quad = (x = 10, y = 20, w = 30, h = 40, kind = 0) => {
    const r = Float32Array.from(inst(x, y, w, h, kind));
    r.set([0, 0, 100, 100], 16);
    return r;
  };
  const pack = (rows) => {
    const a = new Float32Array(rows.length * INST);
    rows.forEach((r, i) => a.set(r, i * INST));
    return a;
  };

  // 1. Unclipped non-faded scroll never triggers bounds or copy scans; groupSet stays lazy.
  const scrollRows = pack([quad(0, 0, 10, 10, 0), quad(10, 10, 20, 20, 16)]);
  H.groupSet(10, scrollRows, new Float64Array([1, 2]), 2);
  assert.equal(H.groupGet(10).allCullable, -1);
  assert.equal(H.groupGet(10).copy, -1);
  reset();
  show(head(10, 2, 0, 3.5, 0), 2);
  assert.equal(H.allCullCalls, 0);
  assert.equal(H.copyCalls, 0);
  assert.equal(H.emitCalls, 2);
  assert.equal(H.groupGet(10).allCullable, -1);
  assert.equal(H.groupGet(10).copy, -1);

  // Clipped scroll lazily computes bounds once and caches it.
  reset();
  show(head(10, 2, 0, 0, 0.5, [0, 0, 50, 50]), 2);
  show(head(10, 2, -1, 0, 0, [0, 0, 50, 50]), 2);
  assert.equal(H.allCullCalls, 1);
  assert.equal(H.copyCalls, 0);
  assert.equal(H.emitCalls, 4);
  assert.equal(H.groupGet(10).allCullable, 1);
  assert.equal(H.groupGet(10).copy, -1);

  // 2. Lazy allCullable: fade >= 1 culls finite cullable groups using cached bounds.
  reset();
  show(head(10, 2, 0, 0, 1), 2);
  assert.equal(H.count, 0);
  assert.equal(H.allCullCalls, 0, 'cached allCullable from clipped scroll must not rescan');
  assert.equal(H.copyCalls, 0);
  assert.equal(H.emitCalls, 0);
  assert.equal(H.groupGet(10).allCullable, 1);
  assert.equal(H.groupGet(10).copy, -1);
  reset();
  show(head(10, 2, 0, 0, 1), 2);
  assert.equal(H.count, 0);
  assert.equal(H.allCullCalls, 0, 'cached allCullable must not rescan');

  // Uncullable (rotated / lens) and non-finite (coord / clip / grow) stay visible and cache 0.
  const rot = quad(); rot[32] = 0.5;
  const lens = quad(0, 0, 10, 10, 8); lens[12] = 1;
  const nanX = quad(); nanX[0] = NaN;
  const infClip = quad(); infClip[18] = Infinity;
  const infShadow = quad(0, 0, 10, 10, 2); infShadow[7] = Infinity;
  for (const [id, row] of [[11, rot], [12, lens], [13, nanX], [14, infClip], [15, infShadow]]) {
    H.groupSet(id, row, [0], 1);
    reset();
    show(head(id, 1, 0, 0, 1), 1);
    assert.equal(H.count, 1, `group ${id} must not be culled`);
    assert.equal(H.allCullCalls, 1);
    assert.equal(H.groupGet(id).allCullable, 0);
    reset();
    show(head(id, 1, 0, 0, 1), 1);
    assert.equal(H.count, 1);
    assert.equal(H.allCullCalls, 0, `group ${id} cached 0 must not rescan`);
  }

  // depth > 0 and lensLeft > 0 must not trigger allCullable evaluation.
  H.groupSet(16, quad(), [0], 1);
  const outer = head(16, 1, 0, 0, 1);
  H.groupSet(17, outer, [0], 1);
  reset();
  show(head(17, 1, 0, 0, 1), 1);
  assert.equal(H.count, 1);
  assert.equal(H.groupGet(16).allCullable, -1, 'nested group at depth > 0 stays lazy');
  const underLens = new Float32Array(2 * INST);
  underLens[5] = 8; underLens[12] = 1; underLens.set(head(16, 1, 0, 0, 1), INST);
  reset();
  show(underLens, 2);
  assert.equal(H.groupGet(16).allCullable, -1, 'group under lensLeft > 0 stays lazy');

  // 3. Lazy copy: clean stationary group uses expanded.set fast path and caches 1.
  const clean = pack([quad(1, 2, 30, 40, 0), quad(5, 6, 10, 10, 16)]);
  clean[10] = Infinity; // +Infinity is allowed by Object.is(x, -0) || Number.isNaN(x) === false
  H.groupSet(20, clean, [0, 0], 2);
  reset();
  const cleanOut = show(head(20, 2, 0, 0, 0), 2);
  assert.equal(H.count, 2);
  assert.equal(H.copyCalls, 1);
  assert.equal(H.emitCalls, 0, 'clean stationary group must take fast copy');
  assert.equal(H.allCullCalls, 0);
  assert.equal(H.groupGet(20).copy, 1);
  assert.deepEqual(
    Array.from(new Uint32Array(cleanOut.buffer, cleanOut.byteOffset, 2 * INST)),
    Array.from(new Uint32Array(clean.buffer)),
  );
  reset();
  show(head(20, 2, 0, 0, 0), 2);
  assert.equal(H.copyCalls, 0, 'cached copy must not rescan');
  assert.equal(H.emitCalls, 0);

  // -0.0 in moved slot clears to +0.0 via groupEmit.
  const negZero = quad(0, 2, 10, 10, 0); negZero[0] = -0;
  H.groupSet(21, negZero, [0], 1);
  reset();
  const nzOut = show(head(21, 1, 0, 0, 0), 1);
  assert.equal(H.copyCalls, 1);
  assert.equal(H.emitCalls, 1);
  assert.equal(H.groupGet(21).copy, 0);
  assert.ok(Object.is(nzOut[0], 0));

  // -0.0 and NaN payloads (positive quiet/signaling and negative NaN) fall back to groupEmit preserving bits.
  for (const [id, bits] of [[22, 0x80000000], [23, 0x7fa12345], [24, 0xffc00001]]) {
    const row = quad(1, 2, 10, 10, 0);
    new Uint32Array(row.buffer)[48] = bits;
    H.groupSet(id, row, [0], 1);
    reset();
    const out = show(head(id, 1, 0, 0, 0), 1);
    assert.equal(H.copyCalls, 1);
    assert.equal(H.emitCalls, 1, `group ${id} payload bits 0x${bits.toString(16)} must use groupEmit`);
    assert.equal(H.groupGet(id).copy, 0);
    assert.equal(new Uint32Array(out.buffer, out.byteOffset, INST)[48], bits);
  }

  // Lens kind (8 and 7.6 rounding to 8) must use groupEmit so lensLeft updates.
  for (const [id, k] of [[25, 8], [26, 7.6]]) {
    const row = quad(0, 0, 10, 10, k); row[12] = 2;
    H.groupSet(id, row, [0], 1);
    const frame = new Float32Array(3 * INST);
    frame.set(head(id, 1, 0, 0, 0), 0);
    frame.set(head(999, 2, 0, 0, 0), INST);
    reset();
    show(frame, 3);
    assert.equal(H.copyCalls, 1);
    assert.equal(H.emitCalls, 1, `lens kind ${k} must use groupEmit`);
    assert.equal(H.groupGet(id).copy, 0);
    assert.equal(H.count, 3, 'lensLeft must pad the 2 missing child slots');
    assert.ok(H.flat.subarray(INST, 3 * INST).every(x => x === 0));
  }

  // groupOutside must use groupEmit and cull the outside instance.
  const outside = quad(200, 200, 10, 10, 0);
  outside.set([0, 0, 20, 20], 16);
  H.groupSet(27, outside, [0], 1);
  reset();
  show(head(27, 1, 0, 0, 0), 1);
  assert.equal(H.copyCalls, 1);
  assert.equal(H.emitCalls, 1);
  assert.equal(H.groupGet(27).copy, 0);
  assert.equal(H.count, 0);

  // 4. masks conversion equivalence across Float64Array / Int32Array / Array (exact and oversized).
  const vals = [0, -0, NaN, Infinity, -Infinity, 1.9, -1.9, 2147483647, 2147483648, -2147483648, -2147483649,
    4294967296 + 5, -(4294967296 + 5), 1e20, -1e20, 0x3dfff];
  const n = vals.length;
  const rows = pack(Array.from({ length: n }, () => quad()));
  const ref = new Int32Array(n);
  for (let i = 0; i < n; i++) ref[i] = vals[i];
  const sparse = new Array(n + 4);
  for (let i = 0; i < n; i += 2) sparse[i] = vals[i];
  const refSparse = new Int32Array(n);
  for (let i = 0; i < n; i++) refSparse[i] = sparse[i];
  const cases = [
    ['f64-exact', new Float64Array(vals), ref],
    ['f64-over', new Float64Array([...vals, 99, 100]), ref],
    ['i32-exact', Int32Array.from(ref), ref],
    ['i32-over', Int32Array.from([...ref, 77, 88]), ref],
    ['arr-exact', [...vals], ref],
    ['arr-over', [...vals, 55, 66], ref],
    ['arr-sparse-over', sparse, refSparse],
  ];
  for (const [label, moves, expected] of cases) {
    H.groupSet(30, rows, moves, n);
    assert.deepEqual(Array.from(H.groupGet(30).masks), Array.from(expected), `masks mismatch for ${label}`);
  }
  const shifted = quad(10, 20, 30, 40, 0);
  shifted.set([10, 20, 50, 60], 16);
  H.groupSet(31, shifted, new Float64Array([1, 0]), 1);
  const movedOut = show(head(31, 1, 5, 0, 0), 1);
  assert.equal(movedOut[16], 15, 'oversized Float64Array moves mask must shift clip x0');
});

test('expandGroups bounds culling, allUnclipped bulk path, short-buffer guard and 10k random parity', () => {
  const replaceOnce = (src, from, to) => {
    assert.ok(src.includes(from), `missing instrumentation anchor: ${from}`);
    return src.replace(from, to);
  };
  const { H } = makeHost({
    instrument: src => {
      src = replaceOnce(src, 'const status = renderBackend.present(buf, n, r, g, b);',
        'H.flat = buf; H.count = n; const status = "presented";');
      src = replaceOnce(src, 'const groups = new Map();',
        'const groups = new Map(); H.boundsCalls = 0; H.emitCalls = 0; H.groupGet = (id) => groups.get(id);');
      src = replaceOnce(src, 'function groupCalcBounds(g) {',
        'function groupCalcBounds(g) { H.boundsCalls++;');
      src = replaceOnce(src, 'function groupEmit(a, b, mask, dx, dy, h0, h1, h2, h3, hasH, cut) {',
        'function groupEmit(a, b, mask, dx, dy, h0, h1, h2, h3, hasH, cut) { H.emitCalls++;');
      return src;
    },
  });
  const reset = () => { H.boundsCalls = 0; H.emitCalls = 0; };
  const head = (id, n = 1, dx = 0, dy = 0, fade = 0, cut = null, first = 0) => {
    const h = new Float32Array(INST);
    h[0] = dx; h[1] = dy; h[5] = 13; h[11] = fade; h[12] = id; h[13] = first; h[14] = n;
    if (cut) h.set(cut, 16);
    return h;
  };
  const show = (buf, n = buf.length / INST) => {
    H.present(buf, n, 1, 1, 1);
    return H.flat;
  };
  const pack = (rows) => {
    const a = new Float32Array(rows.length * INST);
    rows.forEach((r, i) => a.set(r, i * INST));
    return a;
  };
  const quad = (x, y, w, h, kind = 0, clip = [-1e5, -1e5, 1e5, 1e5]) => {
    const r = Float32Array.from(inst(x, y, w, h, kind));
    r.set(clip, 16);
    return r;
  };
  const bitsOf = (arr, count) => Array.from(new Uint32Array(arr.buffer, arr.byteOffset, count * INST));

  // 1. O(1) whole-group clip skip (all 4 edges + inverted clip) never calls groupEmit.
  const boxRows = pack([quad(10, 20, 30, 40, 0), quad(50, 60, 20, 10, 16)]);
  H.groupSet(1, boxRows, [0, 0], 2);
  for (const cut of [
    [100, 0, 200, 200],  // group left of h0 - 2
    [-200, 0, -50, 200], // group right of h2 + 2
    [0, 100, 200, 200],  // group above h1 - 2
    [0, -200, 200, -50], // group below h3 + 2
    [50, 0, 40, 100],    // inverted h2 < h0
    [0, 50, 100, 40],    // inverted h3 < h1
  ]) {
    reset();
    show(pack([head(1, 2, 0, 0, 0, cut), new Float32Array(INST)]), 2);
    assert.equal(H.count, 0, `expected whole-group cull for cut=${JSON.stringify(cut)}`);
    assert.equal(H.emitCalls, 0);
  }
  assert.equal(H.boundsCalls, 0, 'bounds stay cached across repeated clip checks');

  // 2. allUnclipped bulk path with (m & 0xF) === 0xF, (m & 0xF) === 0, partial slice, -0.0 and NaN payload.
  const unclipA = quad(10, 20, 30, 40, 0, [5, 15, 45, 65]);
  const unclipB = quad(0, 20, 20, 20, 1, [-1e5, -1e5, 1e5, 1e5]);
  unclipB[0] = -0;
  new Uint32Array(unclipB.buffer)[48] = 0x7fa12345;
  new Uint32Array(unclipB.buffer)[49] = 0xffc00001;
  unclipB[33] = 3; unclipB[34] = 4; unclipB[40] = 1; unclipB[41] = 2; unclipB[42] = 3; unclipB[43] = 4;
  unclipB[52] = 5; unclipB[54] = 6; unclipB[56] = 7; unclipB[58] = 8;
  unclipB[60] = 9; unclipB[61] = 10; unclipB[62] = 11; unclipB[63] = 12;
  const unclipC = quad(10, 10, 10, 10, 10, [-1e5, -1e5, 1e5, 1e5]);
  H.groupSet(2, pack([unclipA, unclipB, unclipC]), [0xF, 0x3DFF0, 0], 3);
  reset();
  const fullOut = show(pack([head(2, 3, 2, -1, 0, [-50, -50, 200, 200]), new Float32Array(INST), new Float32Array(INST)]), 3);
  assert.equal(H.count, 3);
  assert.equal(H.emitCalls, 0, 'allUnclipped group must take bulk fast path');
  assert.equal(H.groupGet(2).allUnclipped, 1);
  assert.equal(fullOut[0], 12);
  assert.equal(fullOut[16], 7);
  assert.ok(Object.is(fullOut[INST], 2));
  assert.equal(new Uint32Array(fullOut.buffer, fullOut.byteOffset, 3 * INST)[INST + 48], 0x7fa12345);
  assert.equal(new Uint32Array(fullOut.buffer, fullOut.byteOffset, 3 * INST)[INST + 49], 0xffc00001);
  assert.deepEqual(Array.from(fullOut.subarray(INST + 40, INST + 44)), [3, 1, 5, 3]);
  assert.deepEqual(Array.from(fullOut.subarray(INST + 60, INST + 64)), [11, 9, 13, 11]);
  assert.equal(fullOut[INST + 33], 5); assert.equal(fullOut[INST + 34], 3);
  assert.equal(fullOut[INST + 52], 4); assert.equal(fullOut[INST + 54], 5);
  assert.equal(fullOut[INST + 56], 9); assert.equal(fullOut[INST + 58], 10);

  // Partial slice with dx = 0 clears -0.0 in moved slot and clamps clip.
  reset();
  const sliceOut = show(head(2, 1, 0, 0, 0, [0, 0, 100, 100], 1), 1);
  assert.equal(H.count, 1);
  assert.equal(H.emitCalls, 0, 'partial slice of allUnclipped group still takes bulk fast path');
  assert.ok(Object.is(sliceOut[0], 0), 'moved -0.0 + 0 must become +0.0');
  assert.deepEqual(Array.from(sliceOut.subarray(16, 20)), [0, 0, 100, 100]);

  // 3. Cancellation guard (> 1e5), partial mask, and rounded-clip guard disable allUnclipped.
  const huge = quad(100001, 0, 10, 10, 1, [-1e6, -1e6, 1e6, 1e6]);
  const partialMask = quad(0, 0, 10, 10, 1, [-1e5, -1e5, 1e5, 1e5]);
  const round1 = quad(0, 0, 10, 10, 1, [-1e5, -1e5, 1e5, 1e5]); round1[24] = 0.01;
  const round2 = quad(0, 0, 10, 10, 1, [-1e5, -1e5, 1e5, 1e5]); round2[44] = 0.01;
  const tightNoMove = quad(0, 0, 10, 10, 1, [-99999, -1e5, 1e5, 1e5]);
  for (const [id, row, mask, cut] of [
    [3, huge, 0, [0, 0, 200000, 100]],
    [4, partialMask, 5, [-100, -100, 100, 100]],
    [5, round1, 0, [-100, -100, 100, 100]],
    [6, round2, 0, [-100, -100, 100, 100]],
    [7, tightNoMove, 0, [-100, -100, 100, 100]],
  ]) {
    H.groupSet(id, row, [mask], 1);
    reset();
    show(head(id, 1, 0, 0, 0, cut), 1);
    assert.equal(H.groupGet(id).allUnclipped, 0, `group ${id} must disable allUnclipped`);
    assert.equal(H.emitCalls, 1, `group ${id} must fall back to groupEmit`);
  }

  // Negative/NaN radius does not trigger round-clip rejection in groupOutside or allUnclipped.
  const nanRad = quad(10, 10, 10, 10, 1, [-1e5, -1e5, 1e5, 1e5]);
  nanRad[24] = NaN; nanRad[44] = -5;
  H.groupSet(8, nanRad, [0], 1);
  reset();
  show(head(8, 1, 0, 0, 0, [0, 0, 100, 100]), 1);
  assert.equal(H.groupGet(8).allUnclipped, 1);
  assert.equal(H.emitCalls, 0);

  // Shifted past +1e5 stays out of allUnclipped.
  reset();
  show(head(2, 1, 100000, 0, 0, [0, 0, 200000, 200000], 0), 1);
  assert.equal(H.emitCalls, 1);

  // Float64 non-associativity boundary near ±1e8 falls back to groupEmit cleanly.
  const boundary = quad(1e8 - 16, 0, 0, 0, 2, [-1e9, -1e9, 1e9, 1e9]);
  boundary[7] = 1; // grow = 5, exact float32 x = 99999984 -> maxX + dx = -11
  H.groupSet(9, boundary, [0], 1);
  reset();
  show(head(9, 1, -1e8, 0, 0, [-8.99995, -10, 100, 10]), 1);
  assert.equal(H.count, 0);
  assert.equal(H.emitCalls, 1, 'boundary within 2.0001 margin falls back to groupEmit');

  // Unaligned Float32Array (byteOffset % 8 === 4) and Float64Array inputs preserve bits.
  const backing = new ArrayBuffer((2 * INST + 1) * 4);
  const unaligned = new Float32Array(backing, 4, 2 * INST);
  unaligned.set(quad(1, 2, 10, 10, 12), 0);
  new Uint32Array(backing, 4, 2 * INST)[48] = 0x7fa54321;
  unaligned.set(head(2, 1, 1, 2, 0, [-50, -50, 200, 200], 2), INST);
  const uaOut = show(unaligned, 2);
  assert.equal(H.count, 2);
  assert.equal(new Uint32Array(uaOut.buffer, uaOut.byteOffset, 2 * INST)[48], 0x7fa54321);
  const f64In = new Float64Array(2 * INST);
  f64In.set(unaligned.subarray(0, INST), 0);
  f64In.set(head(2, 1, 1, 2, 0, [-50, -50, 200, 200], 2), INST);
  const f64Out = show(f64In, 2);
  assert.equal(H.count, 2);
  assert.equal(f64Out[INST], 11);

  // Short buf (64 floats = 1 slot) with kind-13 header and n=2 must not throw RangeError.
  const shortBuf = new Float32Array(INST);
  shortBuf.set(head(2, 2, 0, 0, 0, [-50, -50, 200, 200], 0), 0);
  const shortOut = show(shortBuf, 2);
  assert.equal(H.count, 2);
  assert.equal(shortOut[0], 10);

  // 4. 10,000-frame seeded random bit-exactness parity against the unoptimized reference.
  const ref = (() => {
    const groups = new Map();
    let expanded = new Float32Array(0), written = 0, lensLeft = 0;
    const headers = new Float32Array(20 * 8);
    const cuts = [16, 60, 40];
    const growOf = (a, b) => {
      if (a[b + 32] !== 0 || a[b + 20] !== 0 || a[b + 23] !== 0 ||
          a[b + 53] !== 0 || a[b + 55] !== 0 || a[b + 57] !== 0 || a[b + 59] !== 0) return -1;
      switch (Math.trunc(Math.fround(a[b + 5] + 0.5))) {
        case 0: return a[b + 21] !== 0 || a[b + 22] !== 0 ? -1 : 1;
        case 16: return 1;
        case 1: case 3: case 10: case 11: return 0;
        case 2: return Math.abs(a[b + 7]) * 3 + 2;
        default: return -1;
      }
    };
    const outsideOf = (a, b, grow) => {
      const x = a[b], y = a[b + 1], w = a[b + 2], h = a[b + 3];
      let x0 = Math.min(x, x + w) - grow, y0 = Math.min(y, y + h) - grow;
      let x1 = Math.max(x, x + w) + grow, y1 = Math.max(y, y + h) + grow;
      if (a[b + 18] < a[b + 16] || a[b + 19] < a[b + 17]) return true;
      for (const j of cuts) {
        const r = b + (j === 60 ? 24 : 44);
        if (j !== 16 && !(a[r] > 0 || a[r + 1] > 0 || a[r + 2] > 0 || a[r + 3] > 0)) continue;
        const p = b + j;
        x0 = Math.max(x0, a[p] - 2); y0 = Math.max(y0, a[p + 1] - 2);
        x1 = Math.min(x1, Math.max(a[p], a[p + 2]) + 2);
        y1 = Math.min(y1, Math.max(a[p + 1], a[p + 3]) + 2);
        if (x1 < x0 || y1 < y0) return true;
      }
      return false;
    };
    const cutOf = (a, b, h, p) => {
      for (let j = 16; j < 20; j++) if (j < 18 ? a[b + j] < h[p + j] : a[b + j] > h[p + j]) a[b + j] = h[p + j];
    };
    const emit = (a, b, mask, h, p, cut) => {
      const dx = h ? h[p] : 0, dy = h ? h[p + 1] : 0;
      const grow = lensLeft ? -1 : growOf(a, b);
      if (grow >= 0 && cut) {
        const x = a[b], y = a[b + 1], w = a[b + 2], ht = a[b + 3];
        if (h[p + 18] < h[p + 16] || h[p + 19] < h[p + 17] ||
            Math.max(x, x + w) + dx + grow < h[p + 16] - 2 || Math.min(x, x + w) + dx - grow > h[p + 18] + 2 ||
            Math.max(y, y + ht) + dy + grow < h[p + 17] - 2 || Math.min(y, y + ht) + dy - grow > h[p + 19] + 2) return;
      }
      const o = written * INST, f = expanded;
      f.set(a.subarray(b, b + INST), o);
      if (h) {
        f[o] += dx; f[o + 1] += dy;
        for (let j = 0; j < 4; j++) {
          const d = j & 1 ? dy : dx;
          if (mask & (1 << j)) f[o + 16 + j] += d;
          if (mask & (16 << j)) f[o + 40 + j] += d;
          if (mask & (16384 << j)) f[o + 60 + j] += d;
        }
        if (f[o + 5] === 17) {
          for (let j = 32; j < 40; j += 2) { f[o + j] += dx; f[o + j + 1] += dy; }
        } else {
          if (mask & 256) { f[o + 33] += dx; f[o + 34] += dy; }
          if (mask & 512) f[o + 52] += dy;
          if (mask & 1024) f[o + 54] += dy;
          if (mask & 2048) f[o + 56] += dx;
          if (mask & 4096) f[o + 58] += dx;
        }
        if (cut) cutOf(f, o, h, p);
      }
      if (grow >= 0 && outsideOf(f, o, grow)) return;
      written++;
      if (lensLeft) lensLeft--;
      else if (Math.round(f[o + 5]) === 8) lensLeft = Math.max(0, Math.trunc(Math.fround(f[o + 12] + 0.5)));
    };
    const out = (h, p, room, depth) => {
      const n = Math.min(room, Math.max(1, h[p + 14] | 0));
      const g = depth < 8 && groups.get(h[p + 12] | 0);
      const first = h[p + 13] | 0;
      let used = 0;
      if (g && (g.heads || (first >= 0 && first <= g.n - n))) {
        const cut = !!(h[p + 16] || h[p + 17] || h[p + 18] || h[p + 19]);
        for (let i = g.heads ? 0 : first; i < g.n && used < n; i++) {
          const b = i * INST;
          if (g.a[b + 5] !== 13) { emit(g.a, b, g.masks[i], h, p, cut); used++; continue; }
          const q = depth * 20;
          headers.set(g.a.subarray(b, b + 20), q);
          headers[q] += h[p]; headers[q + 1] += h[p + 1]; headers[q + 15] += h[p + 15];
          if (cut) {
            if (headers[q + 16] || headers[q + 17] || headers[q + 18] || headers[q + 19]) cutOf(headers, q, h, p);
            else headers.set(h.subarray(p + 16, p + 20), q + 16);
          }
          used += out(headers, q, n - used, depth + 1);
        }
      }
      const pad = Math.min(n - used, lensLeft);
      if (pad) { expanded.fill(0, written * INST, (written + pad) * INST); written += pad; lensLeft -= pad; }
      return n;
    };
    const fade = (start, amt) => {
      const f = expanded, keep = 1 - amt;
      let depth = 0;
      for (let i = start; i < written; i++) {
        const b = i * INST, k = f[b + 5];
        if (k === 14) { depth++; continue; }
        if (k === 15) depth = Math.max(0, depth - 1);
        if (depth) continue;
        f[b + 11] *= keep;
        if (k === 0 || k === 16) f[b + 15] *= keep;
        else if ((k === 1 && f[b + 4] > 0.5) || (k === 11 && f[b + 23] === 0 && (f[b + 21] || f[b + 22]))) f[b + 39] *= keep;
      }
    };
    return {
      groupSet(id, instBuf, moves, n) {
        const a = new Float32Array(n * INST), masks = new Int32Array(n);
        a.set(instBuf.subarray(0, a.length));
        for (let i = 0; i < n; i++) masks[i] = moves[i];
        let heads = false;
        for (let i = 0; i < n; i++) if (a[i * INST + 5] === 13) { heads = true; break; }
        groups.set(id, { a, masks, n, heads });
      },
      expand(buf, n) {
        let first = 0;
        while (first < n && buf[first * INST + 5] !== 13) first++;
        if (first >= n) return { flat: buf, count: n };
        if (expanded.length < n * INST) expanded = new Float32Array(2 * n * INST);
        written = lensLeft = 0;
        for (let i = 0; i < n;) {
          const b = i * INST;
          if (buf[b + 5] !== 13) { emit(buf, b, 0, null, 0, false); i++; }
          else { const start = written; i += out(buf, b, n - i, 0); if (buf[b + 11]) fade(start, buf[b + 11]); }
        }
        return { flat: expanded, count: written };
      },
    };
  })();

  let seed = 0x12345678;
  const rng = () => {
    seed = (Math.imul(seed ^ (seed >>> 15), 2246822519) + 3266489917) >>> 0;
    return seed;
  };
  const rInt = (lo, hi) => lo + (rng() % (hi - lo + 1));
  const rFloat = () => {
    const mode = rng() % 20;
    if (mode === 0) return -0;
    if (mode === 1) return 0;
    if (mode === 2) return Infinity;
    if (mode === 3) return -Infinity;
    if (mode === 4) return NaN;
    if (mode === 5) return (rInt(-1, 1)) * 1e5;
    if (mode === 6) return (rInt(-1, 1)) * 1e8;
    return rInt(-200, 400) + (rng() % 16) / 16;
  };
  const kinds = [0, 1, 2, 3, 4, 8, 7.6, 10, 11, 12, 14, 15, 16, 17];
  const nanBits = [0x7fa12345, 0x7fc00001, 0xffc00001, 0x80000000];
  const randLeaf = (maxId) => {
    const r = new Float32Array(INST);
    const ru = new Uint32Array(r.buffer);
    r[0] = rFloat(); r[1] = rFloat(); r[2] = rFloat(); r[3] = rFloat();
    r[4] = rng() % 2;
    r[5] = kinds[rng() % kinds.length];
    r[7] = (rng() % 8 === 0) ? rFloat() : (rng() % 6);
    r[11] = (rng() % 4 === 0) ? 1 : (rng() % 5) / 4;
    r[12] = rInt(0, 3);
    r[15] = rFloat();
    if (rng() % 3 === 0) {
      r.set([-1e5, -1e5, 1e5, 1e5], 16);
    } else if (rng() % 2 === 0) {
      r[16] = rInt(-100, 100); r[17] = rInt(-100, 100);
      r[18] = r[16] + rInt(-10, 300); r[19] = r[17] + rInt(-10, 300);
    } else {
      r[16] = rFloat(); r[17] = rFloat(); r[18] = rFloat(); r[19] = rFloat();
    }
    if (rng() % 6 === 0) r[20] = rFloat();
    if (rng() % 8 === 0) r[21] = rInt(-1, 1);
    if (rng() % 8 === 0) r[22] = rInt(-1, 1);
    if (rng() % 8 === 0) r[23] = rInt(-1, 1);
    if (rng() % 4 === 0) r[24 + (rng() % 4)] = rFloat();
    if (rng() % 4 === 0) r[44 + (rng() % 4)] = rFloat();
    if (rng() % 8 === 0) r[32] = rFloat();
    r[33] = rFloat(); r[34] = rFloat();
    for (let j = 40; j < 44; j++) r[j] = rFloat();
    for (let j = 52; j < 64; j += (rng() % 2 ? 2 : 1)) r[j] = rFloat();
    if (rng() % 3 === 0) ru[48 + (rng() % 4)] = nanBits[rng() % nanBits.length];
    if (maxId > 0 && rng() % 5 === 0) {
      const h = head(rInt(100, maxId), rInt(0, 4), rFloat(), rFloat(), 0, rng() % 2 ? [rFloat(), rFloat(), rFloat(), rFloat()] : null, rInt(-1, 2));
      h[15] = rInt(0, 5);
      return h;
    }
    return r;
  };
  const maskPool = [0, 0xF, 0x5, 0xF0, 0x3C000, 0x1F00, 0x3DFFF, 0x3DFF0, 0x100, 0x200, 0x400, 0x800, 0x1000];
  for (let id = 100; id < 112; id++) {
    const gn = rInt(1, 5);
    const rows = Array.from({ length: gn }, () => randLeaf(id > 102 ? 105 : 0));
    const masks = Array.from({ length: gn }, () => maskPool[rng() % maskPool.length]);
    const packed = pack(rows);
    H.groupSet(id, packed, masks, gn);
    ref.groupSet(id, packed, masks, gn);
  }
  for (let f = 0; f < 10000; f++) {
    if (f % 200 === 0) {
      const id = 100 + (rng() % 12);
      const gn = rInt(1, 5);
      const rows = Array.from({ length: gn }, () => randLeaf(id > 102 ? 105 : 0));
      const masks = Array.from({ length: gn }, () => maskPool[rng() % maskPool.length]);
      const packed = pack(rows);
      H.groupSet(id, packed, masks, gn);
      ref.groupSet(id, packed, masks, gn);
    }
    const total = rInt(1, 10);
    const frame = new Float32Array(total * INST);
    for (let i = 0; i < total;) {
      if (rng() % 2 === 0) {
        frame.set(randLeaf(0), i * INST);
        i++;
      } else {
        const span = rInt(1, total - i);
        const gid = rng() % 10 === 0 ? 999 : rInt(100, 111);
        const cut = rng() % 3 === 0 ? null
          : rng() % 2 === 0 ? [rInt(-50, 50), rInt(-50, 50), rInt(50, 250), rInt(50, 250)]
          : [rFloat(), rFloat(), rFloat(), rFloat()];
        const fade = rng() % 4 === 0 ? 1 : rng() % 3 === 0 ? 0.5 : 0;
        const dx = rng() % 3 === 0 ? 0 : rFloat();
        const dy = rng() % 3 === 0 ? 0 : rFloat();
        const h = head(gid, span, dx, dy, fade, cut, rInt(-1, 3));
        h[15] = rInt(0, 5);
        frame.set(h, i * INST);
        i += span;
      }
    }
    const expected = ref.expand(frame, total);
    const actual = show(frame, total);
    assert.equal(H.count, expected.count, `frame ${f} count mismatch`);
    if (H.count > 0) {
      assert.deepEqual(bitsOf(actual, H.count), bitsOf(expected.flat, expected.count), `frame ${f} bit mismatch`);
    }
  }
});

async function makeIdleHost({ ua = 'Mozilla/5.0 (Macintosh; Intel Mac OS X 14_0)', platform = 'MacIntel',
  search = '', webdriver = false, fenceSync = true, shadow = false, dpr = 2, w = 390, h = 844,
  useIdle = true, allowPopups = false, getSyncStatus = null, workerCtor = null } = {}) {
  const { readFileSync } = await import('node:fs');
  const vm = await import('node:vm');
  const { makeGl } = await import('./test-host-present-lib.mjs');
  const source = readFileSync(process.env.INVAR_HOST_JS || new URL('../web/host.js', import.meta.url), 'utf8');
  const attachGlHelpers = (target, onCheckFb = null) => {
    let checkFbMode = 'ok';
    let boundFb = null;
    let boundTex = null;
    const origCheckFb = target.gl.checkFramebufferStatus;
    target.gl.checkFramebufferStatus = (...a) => {
      if (onCheckFb) onCheckFb();
      if (checkFbMode === 'throw') throw new Error('checkFramebufferStatus failed');
      if (checkFbMode === 'fail') return 0;
      return origCheckFb(...a);
    };
    const origBindFb = target.gl.bindFramebuffer;
    target.gl.bindFramebuffer = (t, fb) => { boundFb = fb; return origBindFb(t, fb); };
    const origBindTex = target.gl.bindTexture;
    target.gl.bindTexture = (t, tex) => { if (t === target.gl.TEXTURE_2D) boundTex = tex; return origBindTex(t, tex); };
    if (fenceSync) {
      target.gl.fenceSync = () => ({});
      target.gl.getSyncParameter = () => (getSyncStatus ? getSyncStatus(target.gl) : 0x911a); // ALREADY_SIGNALED
      target.gl.deleteSync = () => {};
      target.gl.SYNC_GPU_COMMANDS_COMPLETE = 0x9117;
      target.gl.SYNC_STATUS = 0x9114;
      target.gl.UNSIGNALED = 0x9118;
      target.gl.SIGNALED = 0x9119;
      target.gl.ALREADY_SIGNALED = 0x911a;
      target.gl.CONDITION_SATISFIED = 0x911c;
      target.gl.TIMEOUT_EXPIRED = 0x911b;
      target.gl.WAIT_FAILED = 0x911d;
    }
    return {
      setCheckFbMode: (m) => { checkFbMode = m; },
      getBoundFb: () => boundFb,
      getBoundTex: () => boundTex,
    };
  };
  const main = makeGl(source, shadow);
  let checkFbCalls = 0;
  const mainState = attachGlHelpers(main, () => { checkFbCalls++; });
  const counts = { fillText: 0, getImageData: 0, idleAsked: 0, idleCancelled: 0 };
  const make2d = () => {
    let text = '';
    return {
      font: '', fillStyle: '', textBaseline: '', textAlign: '',
      save() {}, restore() {}, clearRect() {}, scale() {}, translate() {},
      measureText: (s) => ({ width: (s || '').length * 8, actualBoundingBoxAscent: 12, actualBoundingBoxDescent: 4,
        actualBoundingBoxLeft: 0, actualBoundingBoxRight: (s || '').length * 8,
        fontBoundingBoxAscent: 14, fontBoundingBoxDescent: 4 }),
      fillText(s) { text = s; counts.fillText++; },
      getImageData(x, y, cw, ch) {
        counts.getImageData++;
        const data = new Uint8ClampedArray(cw * ch * 4);
        if (cw > 2 && ch > 2 && text) data[((1 * cw) + 1) * 4 + 3] = 255;
        return { data, width: cw, height: ch };
      },
    };
  };
  const element = () => ({
    style: {}, attributes: [], listeners: new Map(),
    setAttribute() {}, removeAttribute() {}, appendChild() {}, remove() {}, focus() {},
    addEventListener(name, f) { this.listeners.set(name, [...(this.listeners.get(name) || []), f]); },
    removeEventListener(name, f) { this.listeners.set(name, (this.listeners.get(name) || []).filter((x) => x !== f)); },
    dispatch(name, ev = {}) { for (const f of [...(this.listeners.get(name) || [])]) f(ev); },
  });
  const canvas = { ...element(), width: 0, height: 0, getContext: () => main.gl,
    getBoundingClientRect: () => ({ width: w, height: h, left: 0, top: 0 }) };
  const ime = element();
  const document = {
    ...element(), title: 'main', body: element(), head: element(), documentElement: element(), hidden: false,
    fonts: new Set(),
    createElement: () => ({ ...element(), width: 0, height: 0, getContext: make2d }),
    getElementById: (id) => (id === 'c' ? canvas : ime),
  };
  const rafs = [];
  const idles = [];
  const timers = [];
  const popups = [];
  let nextId = 1;
  let now = 1000;
  const win = {
    ...element(), document,
    navigator: { platform, userAgent: ua, webdriver },
    location: { search },
    URLSearchParams, Intl, Blob, devicePixelRatio: dpr,
    ...(workerCtor ? {
      Worker: workerCtor,
      OffscreenCanvas: class {},
      URL: { createObjectURL: () => 'blob:mock-glyph-worker', revokeObjectURL() {} },
    } : {}),
    ImageData: class {
      constructor(a, cw, ch) {
        if (typeof a === 'number') { this.width = a; this.height = cw; this.data = new Uint8ClampedArray(a * cw * 4); }
        else { this.data = a; this.width = cw; this.height = ch; }
      }
    },
    performance: { now: () => now },
    queueMicrotask,
    requestAnimationFrame(f) { const id = nextId++; rafs.push({ id, f }); return id; },
    cancelAnimationFrame(id) { const i = rafs.findIndex((r) => r.id === id); if (i >= 0) rafs.splice(i, 1); },
    ...(useIdle ? {
      requestIdleCallback(f) { counts.idleAsked++; const id = nextId++; idles.push({ id, f }); return id; },
      cancelIdleCallback(id) { const i = idles.findIndex((r) => r.id === id); if (i >= 0) { idles.splice(i, 1); counts.idleCancelled++; } },
    } : {}),
    setTimeout(f, ms = 0) { const id = nextId++; timers.push({ id, f, ms }); return id; },
    clearTimeout(id) { const i = timers.findIndex((r) => r.id === id); if (i >= 0) timers.splice(i, 1); },
    getComputedStyle: () => ({ backgroundColor: '' }),
    ...(allowPopups ? {
      open() {
        const pgl = makeGl(source, shadow);
        attachGlHelpers(pgl);
        const pcanvas = { ...element(), width: 0, height: 0, getContext: () => pgl.gl,
          getBoundingClientRect: () => ({ width: 200, height: 200, left: 0, top: 0 }) };
        const pdoc = { ...element(), title: '', body: element(), head: element(), documentElement: element(),
          createElement: (tag) => (tag === 'canvas' ? pcanvas : { ...element(), width: 0, height: 0, getContext: make2d }) };
        const prafs = [];
        const pwin = {
          ...element(), closed: false, innerWidth: 200, innerHeight: 200, screenX: 0, screenY: 0,
          devicePixelRatio: 1, document: pdoc, focus() {}, close() { this.closed = true; },
          requestAnimationFrame(f) { const id = nextId++; prafs.push({ id, f }); return id; },
          cancelAnimationFrame(id) { const i = prafs.findIndex((r) => r.id === id); if (i >= 0) prafs.splice(i, 1); },
        };
        const entry = { win: pwin, canvas: pcanvas, gl: pgl, rafs: prafs };
        popups.push(entry);
        return pwin;
      },
    } : {}),
  };
  win.window = win;
  vm.runInNewContext(source, win, { filename: 'host.js' });
  const H = win.__mbhost;
  return {
    H, gl: main, canvas, win, rafs, idles, timers, counts, popups,
    getCheckFbCalls: () => checkFbCalls,
    resetCheckFbCalls: () => { checkFbCalls = 0; },
    setCheckFbMode: mainState.setCheckFbMode,
    getBoundFb: mainState.getBoundFb,
    getBoundTex: mainState.getBoundTex,
    advanceNow: (ms) => { now += ms; },
  };
}

test('frameInGesture skips glyphAheadAfterFrame while ordinary rAF tick drains it', async () => {
  const { H, canvas, rafs, idles, counts } = await makeIdleHost({
    ua: 'Mozilla/5.0 (iPhone; CPU iPhone OS 18_0 like Mac OS X)',
    platform: 'iPhone',
  });
  H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
  await Promise.resolve();
  await Promise.resolve();
  const shapeOut = new Float64Array(16);
  const shaped = H.shape('AB', 16, 400, 0, shapeOut);
  assert.ok(shaped >= 1);
  const k0 = shapeOut[0] | 0;
  H.glyphsAhead(new Int32Array([k0]), 1);
  assert.equal(H.glyphAheadStats().queued, 1);
  assert.equal(H.glyphAheadStats().entries, 0);

  // Touch pointerdown runs frameInGesture() while a rAF is pending: must NOT drain aheadQueue.
  const imgBefore = counts.getImageData;
  H.requestFrame();
  assert.ok(rafs.length > 0);
  canvas.dispatch('pointerdown', {
    pointerId: 1, pointerType: 'touch', clientX: 20, clientY: 20, button: 0, buttons: 1,
    preventDefault() {},
  });
  assert.equal(counts.getImageData, imgBefore, 'pointerdown gesture tick must not rasterize glyphs ahead');
  assert.equal(H.glyphAheadStats().queued, 1);
  assert.equal(H.glyphAheadStats().entries, 0);

  // Release pointer and run a normal rAF tick: glyphAheadAfterFrame drains normally.
  canvas.dispatch('pointerup', {
    pointerId: 1, pointerType: 'touch', clientX: 20, clientY: 20, button: 0, buttons: 0,
    preventDefault() {},
  });
  rafs.length = 0;
  H.requestFrame();
  assert.ok(rafs.length > 0);
  rafs.shift().f(1016);
  assert.ok(H.glyphAheadStats().entries >= 1 || counts.getImageData > imgBefore,
    'ordinary rAF tick must still run glyphAheadAfterFrame');
  // Drain any queued idle callbacks cleanly.
  idles.length = 0;
  H.stop();
});

test('idle prewarm schedules after mainPresentedOnce, allocates cv2, steps wasm to 0, yields, and cancels on stop', async () => {
  const host = await makeIdleHost();
  const { H, canvas, idles, counts } = host;
  const steps = [];
  H.setIdlePrewarm((step) => {
    steps.push(step);
    return step < 3 ? 1 : 0;
  });
  H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
  assert.equal(idles.length, 0, 'must not schedule before first present');

  const frame = small();
  presentDamaged(H, frame);
  assert.equal(idles.length, 1, 'schedules first idle slice after mainPresentedOnce');
  // Trigger a partial frame so cv exists before JS-1 checks cv && !cv2.
  presentDamaged(H, frame, [[0, 0, 1, 1]]);
  host.resetCheckFbCalls();

  // Yield when deadline.timeRemaining() < 4.
  idles.shift().f({ timeRemaining: () => 2 });
  assert.equal(host.getCheckFbCalls(), 0, 'must yield when idle budget < 4ms');
  assert.equal(steps.length, 0);
  assert.equal(idles.length, 1);

  // Yield when a pointer is active.
  canvas.dispatch('pointerdown', {
    pointerId: 7, pointerType: 'touch', clientX: 10, clientY: 10, button: 0, buttons: 1,
    preventDefault() {},
  });
  idles.shift().f({ timeRemaining: () => 16 });
  assert.equal(host.getCheckFbCalls(), 0, 'must yield while pointer is active');
  assert.equal(steps.length, 0);
  assert.equal(idles.length, 1);
  canvas.dispatch('pointerup', {
    pointerId: 7, pointerType: 'touch', clientX: 10, clientY: 10, button: 0, buttons: 0,
    preventDefault() {},
  });

  // Slice 1: JS-1 (cv2 preallocation via ensureCanvas2 -> checkFramebufferStatus).
  idles.shift().f({ timeRemaining: () => 16 });
  assert.equal(host.getCheckFbCalls(), 1, 'JS-1 must preallocate cv2 once');
  assert.equal(steps.length, 0, 'at most one small step per idle slice');
  assert.equal(idles.length, 1);

  // Slice 2: JS-2 (pure JS scroll helper prewarm, zero checkFramebufferStatus, zero wasm step).
  idles.shift().f({ timeRemaining: () => 16 });
  assert.equal(host.getCheckFbCalls(), 1, 'JS-2 must not allocate framebuffers');
  assert.equal(steps.length, 0, 'JS-2 and wasm steps run in separate slices');
  assert.equal(idles.length, 1);

  // Slices 3..6: Wasm steps 0, 1, 2, 3 (returns 0 on step 3 and stops).
  for (let i = 0; i < 4; i++) {
    idles.shift().f({ timeRemaining: () => 16 });
    assert.deepEqual(steps, Array.from({ length: i + 1 }, (_, k) => k));
    assert.equal(idles.length, i < 3 ? 1 : 0);
  }
  assert.equal(idles.length, 0, 'must stop scheduling after callback returns 0');

  // Calling H.stop() on a fresh host cancels pending idle handle and prevents further calls.
  const stopHost = await makeIdleHost();
  let calledAfterStop = 0;
  stopHost.H.setIdlePrewarm(() => { calledAfterStop++; return 1; });
  stopHost.H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
  presentDamaged(stopHost.H, frame);
  assert.equal(stopHost.idles.length, 1);
  const cancelledBefore = stopHost.counts.idleCancelled;
  stopHost.H.stop();
  assert.equal(stopHost.counts.idleCancelled, cancelledBefore + 1, 'H.stop must cancel idle handle');
  assert.equal(stopHost.idles.length, 0);
  assert.equal(calledAfterStop, 0);

  // shot_at disables idle prewarm completely.
  const shotHost = await makeIdleHost({ search: '?shot_at=100' });
  let shotSteps = 0;
  shotHost.H.setIdlePrewarm(() => { shotSteps++; return 1; });
  shotHost.H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
  presentDamaged(shotHost.H, frame);
  assert.equal(shotHost.idles.length, 0, 'shotAt >= 0 must not schedule idle prewarm');
  assert.equal(shotSteps, 0);

  // window.__done aborts a scheduled idle prewarm before running.
  const doneHost = await makeIdleHost();
  let doneSteps = 0;
  doneHost.H.setIdlePrewarm(() => { doneSteps++; return 1; });
  doneHost.H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
  presentDamaged(doneHost.H, frame);
  assert.equal(doneHost.idles.length, 1);
  doneHost.win.__done = true;
  doneHost.idles.shift().f({ timeRemaining: () => 16 });
  assert.equal(doneSteps, 0);
  assert.equal(doneHost.idles.length, 0);

  // window.__shot aborts a scheduled idle prewarm before running.
  const wshotHost = await makeIdleHost();
  let wshotSteps = 0;
  wshotHost.H.setIdlePrewarm(() => { wshotSteps++; return 1; });
  wshotHost.H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
  presentDamaged(wshotHost.H, frame);
  assert.equal(wshotHost.idles.length, 1);
  wshotHost.win.__shot = { frame: 1, t: 0 };
  wshotHost.idles.shift().f({ timeRemaining: () => 16 });
  assert.equal(wshotSteps, 0);
  assert.equal(wshotHost.idles.length, 0);

  // navigator.webdriver disables cv2 preallocation (canPrewarm() is false).
  const wdHost = await makeIdleHost({ webdriver: true });
  wdHost.H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
  presentDamaged(wdHost.H, frame);
  presentDamaged(wdHost.H, frame, [[0, 0, 1, 1]]);
  wdHost.resetCheckFbCalls();
  wdHost.idles.shift().f({ timeRemaining: () => 16 });
  assert.equal(wdHost.getCheckFbCalls(), 0, 'cv2 must not preallocate when canPrewarm() is false');
  wdHost.H.stop();

  // When cv does not exist yet (first whole frame only), JS-1 skips ensureCanvas2.
  const noCvHost = await makeIdleHost();
  noCvHost.H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
  presentDamaged(noCvHost.H, frame);
  noCvHost.resetCheckFbCalls();
  noCvHost.idles.shift().f({ timeRemaining: () => 16 });
  assert.equal(noCvHost.getCheckFbCalls(), 0, 'JS-1 must skip ensureCanvas2 before cv exists');
  noCvHost.H.stop();
});

test('bridge wires web_idle_prewarm through fail-stop enter and stops on throw', async () => {
  const { attachHostBridge } = await import('../web/pion_host_bridge.mjs');
  const prev = globalThis.__mbhost;
  let registered = null;
  let isStopped = false;
  const seen = [];
  globalThis.__mbhost = {
    run: () => {},
    stopped: () => isStopped,
    stop: () => { isStopped = true; },
    setIdlePrewarm: (fn) => { registered = fn; },
    requestFrame: () => {},
  };
  try {
    const rt = {
      imports: { pion_rt: {} },
      readUtf8: () => 'app',
      getMemory: () => null,
      getExports: () => ({
        web_idle_prewarm: (step) => {
          seen.push(step);
          if (step === 1) throw new Error('boom');
          return 1;
        },
      }),
    };
    const { bridge } = attachHostBridge(rt);
    bridge.mb_web_run(0n, 0n);
    assert.equal(typeof registered, 'function');
    assert.equal(registered(0), 1);
    const origErr = console.error;
    console.error = () => {};
    try {
      assert.equal(registered(1), 0, 'throw in web_idle_prewarm must return 0 and stop');
    } finally {
      console.error = origErr;
    }
    assert.equal(isStopped, true);
    assert.equal(registered(2), 0, 'stopped bridge must return 0 without re-entering wasm');
    assert.deepEqual(seen, [0, 1]);
  } finally {
    globalThis.__mbhost = prev;
  }
});

test('idle prewarm Phase 0 restores null FRAMEBUFFER and TEXTURE_2D bindings on success and failure', async () => {
  const frame = small();
  for (const mode of ['ok', 'fail', 'throw']) {
    const host = await makeIdleHost();
    host.H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
    presentDamaged(host.H, frame);
    presentDamaged(host.H, frame, [[0, 0, 1, 1]]);
    host.resetCheckFbCalls();
    host.setCheckFbMode(mode);
    if (mode === 'throw') {
      assert.doesNotThrow(() => host.idles.shift().f({ timeRemaining: () => 16 }));
    } else {
      host.idles.shift().f({ timeRemaining: () => 16 });
    }
    assert.equal(host.getCheckFbCalls(), 1, `${mode}: Phase 0 ran ensureCanvas2`);
    assert.equal(host.getBoundFb(), null, `${mode}: FRAMEBUFFER restored to null`);
    assert.equal(host.getBoundTex(), null, `${mode}: TEXTURE_2D restored to null`);
    host.H.stop();
  }
});

test('idle prewarm yields to secondary window activePointers and shaderWaitRaf and resumes on release/close', async () => {
  let auxWid = 0;
  let popupPresented = false;
  let allowPopupPresent = false;
  let syncReady = true;
  const host = await makeIdleHost({
    useIdle: false,
    allowPopups: true,
    getSyncStatus: (g) => (syncReady || g === host.gl.gl ? 0x911a : 0x9118),
  });
  const { H, rafs, timers, popups } = host;
  const frame = small();
  const steps = [];
  H.setIdlePrewarm((step) => {
    steps.push(step);
    return step < 4 ? 1 : 0;
  });
  H.run('test', () => {
    const w = H.windows(4, 0, '');
    if (w === 0) presentDamaged(H, frame);
    else if (auxWid && w === auxWid && allowPopupPresent && !popupPresented) {
      popupPresented = true;
      presentDamaged(H, frame);
    }
  }, () => {}, () => {}, () => {}, () => {});
  await Promise.resolve();
  await Promise.resolve();
  while (rafs.length > 0) rafs.shift().f(1000);
  assert.equal(timers.length, 1, 'schedules fallback setTimeout idle prewarm after mainPresentedOnce');

  auxWid = H.windows(1, 0, JSON.stringify({ title: 'aux', w: 200, h: 200 }));
  assert.ok(auxWid > 0);
  const popup = popups[0];
  while (rafs.length > 0) rafs.shift().f(1000);
  while (popup.rafs.length > 0) popup.rafs.shift().f(1000);

  // Secondary window holds a pointer: main idle prewarm must defer without re-polling.
  popup.canvas.dispatch('pointerdown', {
    pointerId: 42, pointerType: 'touch', clientX: 10, clientY: 10, button: 0, buttons: 1,
    preventDefault() {},
  });
  const prewarmTimers = () => timers.filter((t) => t.ms === 16);
  assert.equal(prewarmTimers().length, 1);
  const heldTimer = prewarmTimers()[0];
  timers.splice(timers.indexOf(heldTimer), 1);
  heldTimer.f();
  assert.equal(steps.length, 0, 'must not advance idle prewarm while popup pointer is held');
  assert.equal(prewarmTimers().length, 0, 'fallback defers cleanly without busy polling');

  // Releasing the secondary window pointer resumes idle prewarm automatically.
  popup.canvas.dispatch('pointerup', {
    pointerId: 42, pointerType: 'touch', clientX: 10, clientY: 10, button: 0, buttons: 0,
    preventDefault() {},
  });
  assert.equal(prewarmTimers().length, 1, 'releasing popup pointer resumes deferred idle prewarm');

  // Secondary window waits on a shader fence: main idle prewarm must defer until wait resolves or window closes.
  syncReady = false;
  allowPopupPresent = true;
  H.requestFrame();
  while (rafs.length > 0) rafs.shift().f(1016);
  assert.ok(popup.rafs.length > 0);
  popup.rafs.shift().f(1016);
  assert.ok(popup.rafs.length > 0, 'popup scheduled shaderWaitRaf');
  const nextTimer = prewarmTimers()[0];
  timers.splice(timers.indexOf(nextTimer), 1);
  nextTimer.f();
  assert.equal(steps.length, 0, 'must not advance idle prewarm while popup shaderWaitRaf is active');
  assert.equal(prewarmTimers().length, 0, 'fallback defers cleanly during popup shaderWaitRaf');

  // Closing the popup clears its wait (on microtask) and resumes main idle prewarm to completion.
  H.windows(3, auxWid, '');
  await Promise.resolve();
  assert.equal(prewarmTimers().length, 1, 'closing popup resumes deferred idle prewarm');
  let guard = 0;
  while (prewarmTimers().length > 0 && guard++ < 20) {
    const t = prewarmTimers()[0];
    timers.splice(timers.indexOf(t), 1);
    t.f();
  }
  assert.deepEqual(steps, [0, 1, 2, 3, 4], 'idle prewarm completes all wasm steps after popup closes');
  H.stop();
});

test('idle prewarm resumes after shaderWaitRaf clears without requestIdleCallback or user input', async () => {
  let syncReady = false;
  const host = await makeIdleHost({
    useIdle: false,
    getSyncStatus: () => (syncReady ? 0x911a : 0x9118),
  });
  const { H, rafs, timers } = host;
  const frame = small();
  const steps = [];
  H.setIdlePrewarm((step) => {
    steps.push(step);
    return step < 4 ? 1 : 0;
  });
  H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
  // First present succeeds once fence is ready, setting mainPresentedOnce and arming fallback timer.
  syncReady = true;
  presentDamaged(H, frame);
  const prewarmTimers = () => timers.filter((t) => t.ms === 16);
  assert.equal(prewarmTimers().length, 1);

  // Subsequent frame defers on shaderWaitRaf.
  syncReady = false;
  const f2 = { ...frame, buf: frame.buf.slice() };
  f2.buf[5] = 2; // distinct kind so a new program link waits on fence
  presentDamaged(H, f2);
  assert.ok(rafs.length > 0, 'scheduled shaderWaitRaf');

  // Fallback idle slice sees shaderWaitRaf and defers (no busy re-poll).
  const firstTimer = prewarmTimers()[0];
  timers.splice(timers.indexOf(firstTimer), 1);
  firstTimer.f();
  assert.equal(steps.length, 0);
  assert.equal(prewarmTimers().length, 0, 'deferred without polling while shaderWaitRaf active');

  // Fence finishes: shaderWaitRaf runs presentCached(true) and resumes idle prewarm with zero further input.
  syncReady = true;
  rafs.shift().f(1016);
  assert.equal(prewarmTimers().length, 1, 'shaderWaitRaf completion resumes deferred idle prewarm');
  let guard = 0;
  while (prewarmTimers().length > 0 && guard++ < 20) {
    const t = prewarmTimers()[0];
    timers.splice(timers.indexOf(t), 1);
    t.f();
  }
  assert.deepEqual(steps, [0, 1, 2, 3, 4], 'all wasm steps run to completion after shader wait clears');
  H.stop();
});

test('nested frameInGesture preserves inGestureTick guard until outer gesture tick ends', async () => {
  const { H, canvas, rafs, idles, counts } = await makeIdleHost({
    ua: 'Mozilla/5.0 (iPhone; CPU iPhone OS 18_0 like Mac OS X)',
    platform: 'iPhone',
  });
  let inOuterFrame = false;
  let nested = false;
  H.run('test', () => {
    if (inOuterFrame && !nested) {
      nested = true;
      H.requestFrame();
      canvas.dispatch('pointerdown', {
        pointerId: 2, pointerType: 'touch', clientX: 25, clientY: 25, button: 0, buttons: 1,
        preventDefault() {},
      });
    }
  }, () => {}, () => {}, () => {}, () => {});
  await Promise.resolve();
  await Promise.resolve();
  while (rafs.length > 0) rafs.shift().f(1000);
  const shapeOut = new Float64Array(16);
  const shaped = H.shape('AB', 16, 400, 0, shapeOut);
  assert.ok(shaped >= 1);
  H.glyphsAhead(new Int32Array([shapeOut[0] | 0]), 1);
  const imgBefore = counts.getImageData;
  inOuterFrame = true;
  H.requestFrame();
  canvas.dispatch('pointerdown', {
    pointerId: 1, pointerType: 'touch', clientX: 20, clientY: 20, button: 0, buttons: 1,
    preventDefault() {},
  });
  assert.equal(nested, true, 'inner gesture tick executed inside outer frame callback');
  assert.equal(counts.getImageData, imgBefore, 'outer gesture tick remained guarded after inner frameInGesture');
  assert.equal(H.glyphAheadStats().queued, 1);
  idles.length = 0;
  rafs.length = 0;
  H.stop();
});

test('scheduleShaderWait !lastKept early exit clears stale shaderDeferred after visibilitychange and resumes idle prewarm', async () => {
  let auxWid = 0;
  let allowPopupPresent = false;
  let popupPresented = false;
  let syncReady = true;
  const host = await makeIdleHost({
    useIdle: false,
    allowPopups: true,
    getSyncStatus: (g) => (syncReady || g === host.gl.gl ? 0x911a : 0x9118),
  });
  const { H, rafs, timers, popups, win } = host;
  const frame = small();
  const steps = [];
  H.setIdlePrewarm((step) => {
    steps.push(step);
    return step < 4 ? 1 : 0;
  });
  H.run('test', () => {
    const w = H.windows(4, 0, '');
    if (w === 0) presentDamaged(H, frame);
    else if (auxWid && w === auxWid && allowPopupPresent && !popupPresented) {
      popupPresented = true;
      presentDamaged(H, frame);
    }
  }, () => {}, () => {}, () => {}, () => {});
  await Promise.resolve();
  await Promise.resolve();
  while (rafs.length > 0) rafs.shift().f(1000);

  auxWid = H.windows(1, 0, JSON.stringify({ title: 'aux', w: 200, h: 200 }));
  assert.ok(auxWid > 0);
  const popup = popups[0];
  while (rafs.length > 0) rafs.shift().f(1000);
  while (popup.rafs.length > 0) popup.rafs.shift().f(1000);

  // Popup defers on shader fence (sets shaderWaitRaf + shaderDeferred = true).
  syncReady = false;
  allowPopupPresent = true;
  H.requestFrame();
  while (rafs.length > 0) rafs.shift().f(1016);
  popup.rafs.shift().f(1016);
  assert.ok(popup.rafs.length > 0, 'popup scheduled shaderWaitRaf');

  // Control: while page stays visible and popup is still waiting, fallback prewarm stays deferred.
  const prewarmTimers = () => timers.filter((t) => t.ms === 16);
  const t0 = prewarmTimers()[0];
  timers.splice(timers.indexOf(t0), 1);
  t0.f();
  assert.equal(steps.length, 0);
  assert.equal(prewarmTimers().length, 0, 'stays deferred while popup shader wait is live');

  // Hide and re-show main document (trimRender frees popup lastKept); popup shaderWaitRaf exits via !lastKept.
  win.document.hidden = true;
  win.document.dispatch('visibilitychange');
  win.document.hidden = false;
  win.document.dispatch('visibilitychange');
  while (popup.rafs.length > 0) popup.rafs.shift().f(1032);
  while (rafs.length > 0) rafs.shift().f(1032);
  assert.equal(prewarmTimers().length, 1, '!lastKept early exit cleared stale shaderDeferred and resumed idle prewarm');

  let guard = 0;
  while (prewarmTimers().length > 0 && guard++ < 20) {
    const t = prewarmTimers()[0];
    timers.splice(timers.indexOf(t), 1);
    t.f();
  }
  assert.deepEqual(steps, [0, 1, 2, 3, 4], 'idle prewarm finishes all wasm steps after visibilitychange !lastKept exit');
  H.windows(3, auxWid, '');
  await Promise.resolve();
  H.stop();
});

test('contextmenu releasing activePointers resumes deferred idle prewarm without pointerup on main and secondary windows', async () => {
  for (const usePopup of [false, true]) {
    const host = await makeIdleHost({ useIdle: false, allowPopups: usePopup });
    const { H, canvas, rafs, timers, popups, win } = host;
    const frame = small();
    const steps = [];
    H.setIdlePrewarm((step) => {
      steps.push(step);
      return step < 4 ? 1 : 0;
    });
    H.run('test', () => {
      if (H.windows(4, 0, '') === 0) presentDamaged(H, frame);
    }, () => {
      H.menuKept = false;
    }, () => {}, () => {}, () => {});
    await Promise.resolve();
    await Promise.resolve();
    while (rafs.length > 0) rafs.shift().f(1000);

    let targetCanvas = canvas;
    let targetWin = win;
    let auxWid = 0;
    if (usePopup) {
      auxWid = H.windows(1, 0, JSON.stringify({ title: 'aux', w: 200, h: 200 }));
      assert.ok(auxWid > 0);
      while (rafs.length > 0) rafs.shift().f(1000);
      while (popups[0].rafs.length > 0) popups[0].rafs.shift().f(1000);
      targetCanvas = popups[0].canvas;
      targetWin = popups[0].win;
    }

    targetCanvas.dispatch('pointerdown', {
      pointerId: 9, pointerType: 'mouse', clientX: 20, clientY: 20, button: 2, buttons: 2,
      preventDefault() {},
    });
    const prewarmTimers = () => timers.filter((t) => t.ms === 16);
    assert.equal(prewarmTimers().length, 1);
    const deferred = prewarmTimers()[0];
    timers.splice(timers.indexOf(deferred), 1);
    deferred.f();
    assert.equal(steps.length, 0, `${usePopup ? 'popup' : 'main'}: deferred while right-button held`);
    assert.equal(prewarmTimers().length, 0);

    // Browser takes over contextmenu and deletes activePointers[9] without sending pointerup.
    targetWin.dispatch('contextmenu', { defaultPrevented: false, target: targetCanvas, preventDefault() {} });
    assert.equal(prewarmTimers().length, 1, `${usePopup ? 'popup' : 'main'}: contextmenu resumed deferred idle prewarm`);
    let guard = 0;
    while (prewarmTimers().length > 0 && guard++ < 20) {
      const t = prewarmTimers()[0];
      timers.splice(timers.indexOf(t), 1);
      t.f();
    }
    assert.deepEqual(steps, [0, 1, 2, 3, 4], `${usePopup ? 'popup' : 'main'}: completed all wasm steps after contextmenu`);
    if (auxWid) { H.windows(3, auxWid, ''); await Promise.resolve(); }
    H.stop();
  }
});

test('idle prewarm step 7 waits for aheadQueue and aheadSent drain before invoking wasm', async () => {
  // Part A: aheadQueue non-empty (main-thread idle drain).
  {
    const host = await makeIdleHost();
    const { H, idles } = host;
    const frame = small();
    const steps = [];
    H.setIdlePrewarm((step) => {
      steps.push(step);
      return step < 7 ? 1 : 0;
    });
    H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
    presentDamaged(H, frame);
    const shapeOut = new Float64Array(16);
    assert.ok(H.shape('A', 16, 400, 0, shapeOut) >= 1);
    const kA = shapeOut[0] | 0;

    // Advance JS-1, JS-2, and Wasm steps 0..6.
    for (let i = 0; i < 9; i++) {
      idles.shift().f({ timeRemaining: () => 16 });
    }
    assert.deepEqual(steps, [0, 1, 2, 3, 4, 5, 6]);
    const step7Idle = idles.shift();
    assert.ok(step7Idle, 'step 7 idle slice scheduled');

    // Enqueue glyph ahead so aheadQueue is non-empty; advance clock past GLYPH_AHEAD_QUIET_MS.
    H.glyphsAhead(new Int32Array([kA]), 1);
    assert.equal(H.glyphAheadStats().queued, 1);
    const aheadIdle = idles.shift();
    host.advanceNow(200);

    // Step 7 must pause without calling cbFn(7) while aheadQueue is non-empty.
    step7Idle.f({ timeRemaining: () => 16 });
    assert.deepEqual(steps, [0, 1, 2, 3, 4, 5, 6], 'step 7 must wait for aheadQueue');

    // Draining aheadQueue via glyphAheadSlice resumes step 7 automatically.
    aheadIdle.f({ timeRemaining: () => 16 });
    assert.equal(H.glyphAheadStats().queued, 0);
    assert.equal(H.glyphAheadStats().entries, 1);
    assert.equal(idles.length, 1, 'draining aheadQueue re-scheduled idle prewarm');
    idles.shift().f({ timeRemaining: () => 16 });
    assert.deepEqual(steps, [0, 1, 2, 3, 4, 5, 6, 7], 'step 7 runs once aheadQueue drained');
    H.stop();
  }

  // Part B: aheadSent non-empty (mock Worker drain).
  {
    const workers = [];
    class MockWorker {
      constructor() {
        this.messages = [];
        this.onmessage = null;
        this.onerror = null;
        this.onmessageerror = null;
        workers.push(this);
      }
      postMessage(msg) { this.messages.push(msg); }
      terminate() { this.terminated = true; }
    }
    const host = await makeIdleHost({ workerCtor: MockWorker });
    const { H, idles } = host;
    const frame = small();
    const steps = [];
    H.setIdlePrewarm((step) => {
      steps.push(step);
      return step < 7 ? 1 : 0;
    });
    H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
    presentDamaged(H, frame);
    const shapeOut = new Float64Array(16);
    assert.ok(H.shape('A', 16, 400, 0, shapeOut) >= 1);
    const kA = shapeOut[0] | 0;

    for (let i = 0; i < 9; i++) {
      idles.shift().f({ timeRemaining: () => 16 });
    }
    assert.deepEqual(steps, [0, 1, 2, 3, 4, 5, 6]);
    const step7Idle = idles.shift();

    H.glyphsAhead(new Int32Array([kA]), 1);
    assert.equal(workers.length, 1, 'mock worker created');
    assert.equal(H.glyphAheadStats().queued, 0, 'worker took the ASCII glyph out of aheadQueue into aheadSent');
    const drawMsg = workers[0].messages.find((m) => Array.isArray(m.glyphs));
    assert.ok(drawMsg, 'worker received draw batch');

    // Step 7 must pause while aheadSent is non-empty.
    step7Idle.f({ timeRemaining: () => 16 });
    assert.deepEqual(steps, [0, 1, 2, 3, 4, 5, 6], 'step 7 must wait for aheadSent');

    // Worker replies with mismatched bounds so probe returns false and falls back to aheadQueue,
    // which must STILL keep step 7 paused until glyphAheadSlice drains aheadQueue into aheadCache.
    const meta = drawMsg.glyphs.flatMap(() => [0, 0, 0, 0, -1, -1, -1, -1, -1]);
    const px = new Uint8ClampedArray(0);
    workers[0].onmessage({ data: { id: drawMsg.id, meta, px } });
    assert.equal(H.glyphAheadStats().queued, 1, 'unmatched probe returns key to aheadQueue');
    assert.deepEqual(steps, [0, 1, 2, 3, 4, 5, 6], 'step 7 still paused until aheadQueue drains');

    host.advanceNow(200);
    const drainIdle = idles.shift();
    drainIdle.f({ timeRemaining: () => 16 });
    assert.equal(H.glyphAheadStats().queued, 0);
    assert.equal(H.glyphAheadStats().entries, 1);
    assert.equal(idles.length, 1, 'step 7 resumed after worker+fallback drain');
    idles.shift().f({ timeRemaining: () => 16 });
    assert.deepEqual(steps, [0, 1, 2, 3, 4, 5, 6, 7], 'step 7 runs only after worker and aheadQueue are drained');
    H.stop();
  }
});

test('idle prewarm step 7 stops without calling wasm when aheadCache is empty', async () => {
  const host = await makeIdleHost();
  const { H, idles } = host;
  const frame = small();
  const steps = [];
  H.setIdlePrewarm((step) => {
    steps.push(step);
    return step < 7 ? 1 : 0;
  });
  H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
  presentDamaged(H, frame);
  for (let i = 0; i < 9; i++) {
    idles.shift().f({ timeRemaining: () => 16 });
  }
  assert.deepEqual(steps, [0, 1, 2, 3, 4, 5, 6]);
  assert.equal(H.glyphAheadStats().entries, 0);
  idles.shift().f({ timeRemaining: () => 16 });
  assert.deepEqual(steps, [0, 1, 2, 3, 4, 5, 6], 'step 7 skipped when aheadCache is empty');
  assert.equal(idles.length, 0, 'idle prewarm stopped cleanly');
  H.stop();
});

test('idleGlyphCacheOnly returns out[0] = -1 with zero rasterization on miss and restores TEXTURE_2D null', async () => {
  const host = await makeIdleHost();
  const { H, idles, counts, gl } = host;
  const frame = small();
  const shapeOut = new Float64Array(16);
  const outHit = new Float64Array(8);
  const outMiss = new Float64Array(8);
  let kHit = 0;
  let kMiss = 0;
  let fillDuringStep7 = -1;
  let imgDuringStep7 = -1;
  let hitResult = null;
  let missResult = null;
  const dummyTex = { mockTex: true };

  H.setIdlePrewarm((step) => {
    if (step === 7) {
      const f0 = counts.fillText;
      const g0 = counts.getImageData;
      gl.gl.bindTexture(gl.gl.TEXTURE_2D, dummyTex);
      H.glyph(kHit, outHit);
      H.glyph(kMiss, outMiss);
      fillDuringStep7 = counts.fillText - f0;
      imgDuringStep7 = counts.getImageData - g0;
      hitResult = Array.from(outHit);
      missResult = Array.from(outMiss);
      return 0;
    }
    return 1;
  });
  H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
  presentDamaged(H, frame);
  assert.ok(H.shape('AB', 16, 400, 0, shapeOut) >= 2);
  kHit = shapeOut[0] | 0;
  kMiss = shapeOut[2] | 0;
  assert.notEqual(kHit, kMiss);

  // Pre-populate aheadCache with kHit only; kMiss stays absent.
  H.glyphsAhead(new Int32Array([kHit]), 1);
  host.advanceNow(200);
  // Drain aheadQueue on the idle slice created by H.glyphsAhead (after the step-0 prewarm idle slice).
  while (H.glyphAheadStats().queued > 0) {
    idles.shift().f({ timeRemaining: () => 16 });
  }
  assert.equal(H.glyphAheadStats().entries, 1);

  let guard = 0;
  while (idles.length > 0 && guard++ < 20) {
    idles.shift().f({ timeRemaining: () => 16 });
  }
  assert.equal(fillDuringStep7, 0, 'step 7 must call fillText 0 times');
  assert.equal(imgDuringStep7, 0, 'step 7 must call getImageData 0 times');
  assert.equal(hitResult[0], 0, 'cached aheadCache key returns out[0] === 0');
  assert.ok(hitResult[2] > 0, 'cached aheadCache key returns positive glyph width');
  assert.equal(missResult[0], -1, 'uncached key under idleGlyphCacheOnly returns out[0] === -1');
  assert.deepEqual(missResult.slice(1), [0, 0, 0, 0, 0, 0, 0], 'uncached key clears out[1..7]');
  assert.equal(host.getBoundTex(), null, 'WebGL2 TEXTURE_2D binding restored to null after step 7');
  H.stop();
});

test('idleGlyphCacheOnly restores TEXTURE_2D null even when step 7 throws', async () => {
  const host = await makeIdleHost();
  const { H, idles, gl } = host;
  const frame = small();
  const shapeOut = new Float64Array(16);
  let threw = false;
  H.setIdlePrewarm((step) => {
    if (step === 7) {
      gl.gl.bindTexture(gl.gl.TEXTURE_2D, { dirty: true });
      threw = true;
      throw new Error('boom');
    }
    return 1;
  });
  H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
  presentDamaged(H, frame);
  assert.ok(H.shape('A', 16, 400, 0, shapeOut) >= 1);
  H.glyphsAhead(new Int32Array([shapeOut[0] | 0]), 1);
  host.advanceNow(200);
  while (H.glyphAheadStats().queued > 0) {
    idles.shift().f({ timeRemaining: () => 16 });
  }
  let guard = 0;
  while (idles.length > 0 && guard++ < 20) {
    idles.shift().f({ timeRemaining: () => 16 });
  }
  assert.equal(threw, true);
  assert.equal(host.getBoundTex(), null, 'WebGL2 TEXTURE_2D binding restored to null after step 7 throws');
  H.stop();
});

test('idle prewarm step 7 worker wait times out cleanly after 5000ms without hanging', async () => {
  const workers = [];
  class HangingWorker {
    constructor() {
      this.messages = [];
      this.onmessage = null;
      this.onerror = null;
      this.onmessageerror = null;
      workers.push(this);
    }
    postMessage(msg) { this.messages.push(msg); }
    terminate() { this.terminated = true; }
  }
  const host = await makeIdleHost({ workerCtor: HangingWorker });
  const { H, idles, timers } = host;
  const frame = small();
  const steps = [];
  H.setIdlePrewarm((step) => {
    steps.push(step);
    return step < 7 ? 1 : 0;
  });
  H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
  presentDamaged(H, frame);
  const shapeOut = new Float64Array(16);
  assert.ok(H.shape('A', 16, 400, 0, shapeOut) >= 1);
  const kA = shapeOut[0] | 0;

  for (let i = 0; i < 9; i++) {
    idles.shift().f({ timeRemaining: () => 16 });
  }
  assert.deepEqual(steps, [0, 1, 2, 3, 4, 5, 6]);
  const step7Idle = idles.shift();

  H.glyphsAhead(new Int32Array([kA]), 1);
  const drawMsg = workers[0].messages.find((m) => Array.isArray(m.glyphs));
  assert.ok(drawMsg, 'worker received draw batch');

  // Step 7 enters waitAhead and arms the 5000ms fallback timer.
  step7Idle.f({ timeRemaining: () => 16 });
  const waitTimers = timers.filter((t) => t.ms === 5000);
  assert.equal(waitTimers.length, 1, '5000ms wait timeout timer armed');
  assert.deepEqual(steps, [0, 1, 2, 3, 4, 5, 6]);

  // Fire timeout: prewarm terminates cleanly and clears the timer.
  const wt = waitTimers[0];
  timers.splice(timers.indexOf(wt), 1);
  wt.f();
  assert.equal(timers.filter((t) => t.ms === 5000).length, 0, 'wait timer cleared');
  assert.equal(idles.length, 0, 'no idle slice left scheduled');

  // A late worker response may schedule glyphAheadSlice to drain the fallback queue,
  // but must not revive the timed-out idle prewarm pass.
  const meta = drawMsg.glyphs.flatMap(() => [0, 0, 0, 0, -1, -1, -1, -1, -1]);
  workers[0].onmessage({ data: { id: drawMsg.id, meta, px: new Uint8ClampedArray(0) } });
  host.advanceNow(200);
  let guard = 0;
  while (idles.length > 0 && guard++ < 10) {
    idles.shift().f({ timeRemaining: () => 16 });
  }
  assert.equal(H.glyphAheadStats().queued, 0, 'fallback aheadQueue drained');
  assert.equal(idles.length, 0, 'no prewarm idle slice left after late reply');
  assert.deepEqual(steps, [0, 1, 2, 3, 4, 5, 6], 'step 7 never ran after timeout');
  H.stop();
});

test('setIdlePrewarm during waitAhead clears old wait timer and starts replacement callback at step 0', async () => {
  const host = await makeIdleHost();
  const { H, idles, timers } = host;
  const frame = small();
  const oldSteps = [];
  H.setIdlePrewarm((step) => {
    oldSteps.push(step);
    return step < 7 ? 1 : 0;
  });
  H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
  presentDamaged(H, frame);
  const shapeOut = new Float64Array(16);
  assert.ok(H.shape('A', 16, 400, 0, shapeOut) >= 1);
  const kA = shapeOut[0] | 0;

  for (let i = 0; i < 9; i++) {
    idles.shift().f({ timeRemaining: () => 16 });
  }
  assert.deepEqual(oldSteps, [0, 1, 2, 3, 4, 5, 6]);
  const step7Idle = idles.shift();

  H.glyphsAhead(new Int32Array([kA]), 1);
  const aheadIdle = idles.shift();
  step7Idle.f({ timeRemaining: () => 16 });
  assert.equal(timers.filter((t) => t.ms === 5000).length, 1, 'wait timer active during waitAhead');

  // Clear with null, then register a new callback: must clear wait timer and start at step 0 (not 7).
  H.setIdlePrewarm(null);
  assert.equal(timers.filter((t) => t.ms === 5000).length, 0, 'setIdlePrewarm(null) clears wait timer');
  assert.equal(idles.length, 0, 'setIdlePrewarm(null) clears pending idle handle');

  const newSteps = [];
  H.setIdlePrewarm((step) => {
    newSteps.push(step);
    return step < 2 ? 1 : 0;
  });
  // Draining the old aheadQueue must not interfere with the new callback starting at step 0.
  host.advanceNow(200);
  aheadIdle.f({ timeRemaining: () => 16 });
  let guard = 0;
  while (idles.length > 0 && guard++ < 10) {
    idles.shift().f({ timeRemaining: () => 16 });
  }
  assert.deepEqual(oldSteps, [0, 1, 2, 3, 4, 5, 6], 'old callback never resumed at step 7');
  assert.deepEqual(newSteps, [0, 1, 2], 'replacement callback started cleanly at step 0');
  H.stop();
});

test('rotation, visualViewport resize, delayed orientation rect, and tap self-heal update canvas backing size', async () => {
  const vm = globalThis.process.getBuiltinModule('node:vm');
  const fs = globalThis.process.getBuiltinModule('node:fs');
  const source = fs.readFileSync(new URL('../web/host.js', import.meta.url), 'utf8');
  const glMock = makeGl(source);
  const makeTarget = () => ({
    style: {}, attributes: [], listeners: new Map(), setAttribute() {}, appendChild() {}, remove() {},
    addEventListener(name, f) { this.listeners.set(name, [...(this.listeners.get(name) || []), f]); },
    dispatch(name, e = {}) { for (const f of this.listeners.get(name) || []) f({ preventDefault() {}, ...e }); },
  });
  let rect = { width: 412, height: 783, left: 0, top: 0 };
  let now = 0;
  let angle = 0;
  let roCount = 0;
  const screenOri = { ...makeTarget(), get angle() { return angle; } };
  const visualViewport = { ...makeTarget(), width: 412, height: 783, offsetTop: 0, offsetLeft: 0, scale: 1 };
  const canvas = { ...makeTarget(), width: 0, height: 0, getContext: () => glMock.gl, getBoundingClientRect: () => ({ ...rect }) };
  const ime = makeTarget();
  const docEl = { ...makeTarget(), clientWidth: 412, clientHeight: 783 };
  const document = { title: 'main', body: makeTarget(), head: makeTarget(), documentElement: docEl,
    createElement: () => ({ ...makeTarget(), getContext: () => ({ measureText: () => ({ width: 8 }) }) }),
    getElementById: (id) => (id === 'c' ? canvas : ime), addEventListener() {} };
  const rafs = [];
  const win = { ...makeTarget(), document, screen: { orientation: screenOri }, visualViewport,
    ResizeObserver: class { observe() { roCount++; } unobserve() {} disconnect() {} },
    navigator: { platform: 'Linux armv81', userAgent: 'Android Chrome', webdriver: false },
    location: { search: '' }, URLSearchParams, Intl, Blob, devicePixelRatio: 2,
    performance: { now: () => now }, queueMicrotask,
    setTimeout: () => 0, clearTimeout() {},
    requestAnimationFrame(f) { rafs.push(f); return rafs.length; }, cancelAnimationFrame() {},
    getComputedStyle: () => ({ backgroundColor: '' }) };
  win.window = win;
  const wrapped = source.replace('globalThis.__mbhost = H;', 'window.__dbg = { get cvOk() { return cvOk; }, get sizeDirty() { return sizeDirty; } }; globalThis.__mbhost = H;');
  vm.runInNewContext(wrapped, win, { filename: 'host.js' });
  const H = win.__mbhost;
  const frameHeights = [];
  H.run('test', (_w, h) => { frameHeights.push(h); }, () => {}, () => {}, () => {}, () => {});
  // Wait for h264Asked microtask so known = true.
  await Promise.resolve();
  await Promise.resolve();
  const drain = () => {
    let n = 0;
    while (rafs.length && n++ < 10) rafs.shift()(now);
  };
  const presentSolid = () => {
    const buf = new Float64Array(64);
    buf[2] = rect.width; buf[3] = rect.height; buf[11] = 1;
    // First whole frame seeds draw state; a partial dirty frame allocates cv and marks cvOk.
    H.renderDirty(0, 0, -1, -1);
    H.present(buf, 1, 1, 1, 1);
    H.renderDirty(0, 0, 10, 10);
    return H.present(buf, 1, 1, 1, 1);
  };
  assert.equal(roCount, 1);
  assert.equal(canvas.width, 824);
  assert.equal(canvas.height, 1566);
  // Seed cvOk via a full present.
  presentSolid();
  assert.equal(win.__dbg.cvOk, true);

  // 1) screen.orientation.change fires without win.resize or ResizeObserver.
  angle = 90;
  rect = { width: 863, height: 304, left: 0, top: 0 };
  docEl.clientWidth = 863;
  visualViewport.width = 863; visualViewport.height = 304;
  screenOri.dispatch('change');
  assert.equal(win.__dbg.sizeDirty, true, 'screen.orientation.change marks sizeDirty');
  H.renderDirty(0, 0, 0, 0);
  assert.notEqual(presentSolidQuiet(H), 'quiet', 'pending resize blocks quiet fast-path');
  drain();
  assert.equal(canvas.width, 1726, 'canvas.width updated from screen.orientation.change');
  assert.equal(canvas.height, 608, 'canvas.height updated from screen.orientation.change');
  assert.equal(win.__dbg.cvOk, false, 'cvOk invalidated on orientation resize');
  presentSolid();
  assert.equal(win.__dbg.cvOk, true);

  // 2a) visualViewport.resize on rotation (no win.resize / RO / orientationchange).
  rect = { width: 412, height: 783, left: 0, top: 0 };
  docEl.clientWidth = 412;
  visualViewport.width = 412; visualViewport.height = 783;
  visualViewport.dispatch('resize');
  drain();
  assert.equal(canvas.width, 824, 'visualViewport.resize updates rotated canvas.width');
  assert.equal(canvas.height, 1566, 'visualViewport.resize updates rotated canvas.height');
  presentSolid();
  assert.equal(win.__dbg.cvOk, true);

  // 2b) Pure soft-keyboard visualViewport.resize preserves cvOk and canvas size.
  visualViewport.height = 470;
  visualViewport.dispatch('resize');
  drain();
  assert.equal(canvas.width, 824);
  assert.equal(canvas.height, 1566);
  assert.equal(win.__dbg.cvOk, true, 'soft-keyboard visualViewport.resize preserves cvOk');
  visualViewport.height = 783;
  visualViewport.dispatch('resize');
  drain();

  // 3a) orientationchange fires while rect is still stale; rechecks across frames until rect flips.
  now = 2000;
  angle = 0;
  screenOri.dispatch('change'); // angle 90 -> 0 while rect is still 412x783 (no change yet)
  assert.ok(rafs.length > 0, 'orientationchange schedules frame');
  rafs.shift()(now);
  assert.ok(rafs.length > 0, 'stale rect keeps bounded orientation recheck scheduled');
  now += 16;
  rafs.shift()(now);
  assert.ok(rafs.length > 0, 'still rechecking while rect is stale');
  rect = { width: 863, height: 304, left: 0, top: 0 };
  docEl.clientWidth = 863;
  visualViewport.width = 863; visualViewport.height = 304;
  now += 16;
  rafs.shift()(now);
  assert.equal(canvas.width, 1726, 'orientation recheck catches delayed rect swap');
  assert.equal(canvas.height, 608);
  assert.equal(rafs.length, 0, 'orientation recheck stops immediately after rect swaps');

  // 3b) Bounded termination when rect never flips (e.g., locked split-screen).
  now = 5000;
  angle = 90;
  screenOri.dispatch('change');
  let ticks = 0;
  while (rafs.length && ticks < 250) { now += 16; rafs.shift()(now); ticks++; }
  assert.ok(ticks > 1 && ticks <= 185, `orientation recheck bounded, got ${ticks} ticks`);
  assert.equal(rafs.length, 0, 'orientation recheck stops after bound');

  // 3c) Square canvas clears immediately without polling.
  rect = { width: 400, height: 400, left: 0, top: 0 };
  visualViewport.width = 400; visualViewport.height = 400; docEl.clientWidth = 400;
  visualViewport.dispatch('resize');
  drain();
  now = 10000;
  angle = 0;
  screenOri.dispatch('change');
  assert.equal(rafs.length, 1);
  rafs.shift()(now);
  assert.equal(rafs.length, 0, 'square canvas does not keep polling');

  // 3d) 180-degree flip does not arm polling.
  rect = { width: 412, height: 783, left: 0, top: 0 };
  visualViewport.width = 412; visualViewport.height = 783; docEl.clientWidth = 412;
  visualViewport.dispatch('resize');
  drain();
  now = 12000;
  angle = 180;
  screenOri.dispatch('change');
  assert.equal(rafs.length, 1);
  rafs.shift()(now);
  assert.equal(rafs.length, 0, '180-degree flip does not keep polling');

  // 4) pointerdown self-heals stale size even when all resize/orientation/viewport events were dropped.
  rect = { width: 863, height: 304, left: 0, top: 0 };
  canvas.dispatch('pointerdown', { pointerId: 1, pointerType: 'touch', button: 0, clientX: 100, clientY: 100 });
  assert.equal(win.__dbg.sizeDirty, true, 'pointerdown self-heals stale canvas rect');
  drain();
  assert.equal(canvas.width, 1726, 'canvas.width healed on tap');
  assert.equal(canvas.height, 608, 'canvas.height healed on tap');

  // Minimal mock rect without width/height must not spuriously mark sizeDirty.
  const origRect = canvas.getBoundingClientRect;
  canvas.getBoundingClientRect = () => ({ left: 0, top: 0 });
  canvas.dispatch('pointerdown', { pointerId: 2, pointerType: 'mouse', button: 0, clientX: 10, clientY: 10 });
  assert.equal(win.__dbg.sizeDirty, false, 'rect without width/height does not mark sizeDirty');
  canvas.getBoundingClientRect = origRect;

  // 5) visualViewport.scroll on idle RAF queue schedules a frame with updated imeInset height
  //    without setting sizeDirty or invalidating cvOk.
  rect = { width: 412, height: 783, left: 0, top: 0 };
  docEl.clientWidth = 412;
  visualViewport.width = 412; visualViewport.height = 470; visualViewport.offsetTop = 0;
  visualViewport.dispatch('resize');
  drain();
  presentSolid();
  assert.equal(win.__dbg.cvOk, true);
  assert.equal(rafs.length, 0);
  visualViewport.offsetTop = 100;
  visualViewport.dispatch('scroll');
  assert.equal(win.__dbg.sizeDirty, false, 'visualViewport.scroll does not mark sizeDirty');
  assert.equal(rafs.length, 1, 'visualViewport.scroll schedules a frame when idle');
  rafs.shift()(now);
  assert.equal(frameHeights.at(-1), 570, 'frame after visualViewport.scroll sees updated usable height');
  assert.equal(win.__dbg.cvOk, true, 'visualViewport.scroll preserves cvOk');

  // 6) Angle flips 90 deg BEFORE visualViewport.resize (stale rect), then height-only URL-bar
  //    resize happens, then orientationchange fires, then delayed width swap arrives.
  rect = { width: 412, height: 783, left: 0, top: 0 };
  docEl.clientWidth = 412;
  visualViewport.width = 412; visualViewport.height = 783; visualViewport.offsetTop = 0;
  angle = 0;
  visualViewport.dispatch('resize');
  drain();
  now = 15000;
  angle = 90;
  // visualViewport.resize fires FIRST while getBoundingClientRect is still portrait.
  visualViewport.dispatch('resize');
  rafs.shift()(now);
  assert.ok(rafs.length > 0, 'angle flip before orientationchange arms recheck instead of consuming lastOriAngle');
  // Height-only URL-bar collapse must not cancel the pending 90-degree turn recheck.
  rect = { width: 412, height: 839, left: 0, top: 0 };
  visualViewport.height = 839;
  now += 16;
  rafs.shift()(now);
  assert.ok(rafs.length > 0, 'height-only cssChanged does not prematurely cancel 90-degree recheck');
  // orientationchange arrives afterwards with rect still portrait-wide.
  screenOri.dispatch('change');
  now += 16;
  rafs.shift()(now);
  assert.ok(rafs.length > 0, 'recheck remains active after orientationchange with stale width');
  // Delayed landscape rect arrives.
  rect = { width: 863, height: 304, left: 0, top: 0 };
  docEl.clientWidth = 863;
  visualViewport.width = 863; visualViewport.height = 304;
  now += 16;
  rafs.shift()(now);
  assert.equal(canvas.width, 1726, 'delayed landscape width swap caught after early visualViewport.resize');
  assert.equal(canvas.height, 608);
  assert.equal(rafs.length, 0, 'recheck stops once width updates');

  // 7) Turning back to original angle before layout swaps cancels wasted recheck polling.
  now = 20000;
  angle = 0;
  visualViewport.dispatch('resize');
  rafs.shift()(now);
  assert.ok(rafs.length > 0, 'recheck armed for 90->0');
  angle = 90;
  now += 16;
  rafs.shift()(now);
  assert.equal(rafs.length, 0, 'reverting orientation cancels pending recheck');

  H.stop();
  function presentSolidQuiet(host) {
    const buf = new Float64Array(64);
    buf[2] = rect.width; buf[3] = rect.height; buf[11] = 1;
    return host.present(buf, 1, 1, 1, 1);
  }
});
