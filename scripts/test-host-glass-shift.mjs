#!/usr/bin/env node
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import test from 'node:test';
import { INST, inst, liquid, makeHost } from './test-host-present-lib.mjs';

function makeShiftHost({ w = 351, h = 653, dpr = 3.25, env = null } = {}) {
  const envMap = env || {};
  const { H, gl } = makeHost({
    w,
    h,
    dpr,
    instrument: (source) => source
      .replace('  globalThis.__mbhost = H;', `
        H.__captures = [];
        globalThis.__mbhost = H;`)
      .replace('    rememberCapture(start, s);', `
        rememberCapture(start, s);
        H.__captures.push({ grab: s.grab, reblurred, valid: s.valid, tid: f32[start * INST + 20], px0: m.px0, pb0: m.pb0, w: m.w, h: m.h, top: m.top });`),
  });
  const origEnv = H.env;
  H.env = (k) => (k in envMap ? envMap[k] : origEnv(k));
  return { H, gl };
}

function present(H, shapes) {
  H.__captures.length = 0;
  H.renderDirty(0, 0, -1, -1);
  const flat = new Float64Array(shapes.length * INST);
  for (let i = 0; i < shapes.length; i++) flat.set(shapes[i], i * INST);
  assert.equal(H.present(flat, shapes.length, 0.95, 0.95, 0.97), 'presented');
  return Array.from(H.__captures, (c) => c.reblurred);
}

function cardScene(y, { bgExtra = null, layerH = null, fixedClip = false, groundFn = null, clipRect = null, rclip = null } = {}) {
  // Full-viewport static solid ground (covers ceil(351 * 3.25) / 3.25 = 351.077pt)
  const ground = inst(0, 0, 352, 654, 0);
  ground[8] = 0.95; ground[9] = 0.95; ground[10] = 0.97;
  if (groundFn) groundFn(ground);
  // Moving card + accent stripe + liquid glass button
  const card = inst(16, y - 20, 319, 140, 0);
  card[4] = 16; card[8] = 0.15; card[9] = 0.25; card[10] = 0.45;
  const badge = inst(30, y, 80, 32, 0);
  badge[4] = 8; badge[8] = 0.85; badge[9] = 0.35; badge[10] = 0.2;
  if (fixedClip) {
    // Fixed scroller viewport clip that strictly encloses card & badge
    card.set([0, 0, 352, 654], 16);
    badge.set([0, 0, 352, 654], 16);
  }
  if (clipRect) {
    card.set(clipRect, 16);
    badge.set(clipRect, 16);
  }
  if (rclip) {
    card.set(rclip.rect, 60);
    card.set(rclip.radii, 24);
  }
  const glass = liquid(240, y, 80, 32, -1);
  glass[7] = 10;
  const shapes = [ground, card, badge];
  if (bgExtra) shapes.push(bgExtra);
  if (layerH !== null) {
    const push = inst(16, y - 10, 319, layerH, 14);
    push[7] = 12;
    const inner = inst(24, y - 4, 300, Math.max(8, layerH - 12), 0);
    inner[8] = 0.2; inner[9] = 0.6; inner[10] = 0.4;
    const pop = inst(16, y - 10, 319, layerH, 15);
    pop[7] = 12;
    shapes.push(push, inner, pop);
  }
  shapes.push(glass);
  return shapes;
}

test('WebGL2 rigid integer-device-pixel shift reuses glass LRU slot across multi-frame scroll at 3.25x DPR', () => {
  const { H } = makeShiftHost({ w: 351, h: 653, dpr: 3.25 });
  const dpr = 3.25;
  const y0 = 360.15;
  // Frame 0: cold blur
  assert.deepEqual(present(H, cardScene(y0, { fixedClip: true })), [true]);
  // Frames 1..5: integer device-pixel vertical shifts (37px, 73px, 110px, 147px, 184px) -> 0 reblurs
  for (const dpx of [37, 73, 110, 147, 184]) {
    const y = y0 - dpx / dpr;
    assert.deepEqual(
      present(H, cardScene(y, { fixedClip: true })),
      [false],
      `expected rigid shift hit at dpx=${dpx}`,
    );
  }
});

test('WebGL2 rejects fractional device-pixel shift (strict 0-LSB, zero sub-pixel relaxation)', () => {
  const { H } = makeShiftHost({ w: 351, h: 653, dpr: 3.25 });
  const dpr = 3.25;
  const y0 = 360;
  assert.deepEqual(present(H, cardScene(y0)), [true]);
  // Half a device pixel off (36.5px) must strictly miss
  assert.deepEqual(present(H, cardScene(y0 - 36.5 / dpr)), [true]);
});

test('WebGL2 rejects shift when capture box is clipped at viewport edge, blur layer h grows, or non-ground stays still', () => {
  const { H } = makeShiftHost({ w: 351, h: 653, dpr: 3.25 });
  const dpr = 3.25;

  // 1) Viewport-edge clipping changes grab box height (y=20pt -> capY0-margin < 0) -> strict miss
  assert.deepEqual(present(H, cardScene(300.15)), [true]);
  assert.deepEqual(present(H, cardScene(300.15 - 910 / dpr)), [true]);

  // 2) Underlying PUSH_BLUR_LAYER / POP_BLUR_LAYER height change (Now Playing scroll-in) -> strict miss
  assert.deepEqual(present(H, cardScene(360, { layerH: 90 })), [true]);
  assert.deepEqual(present(H, cardScene(360 - 37 / dpr, { layerH: 101.3846 })), [true]);

  // 3) Non-ground static element behind moving glass -> strict miss
  const staticSticker = inst(250, 320, 40, 40, 0);
  staticSticker[4] = 8; staticSticker[8] = 0.9; staticSticker[9] = 0.1; staticSticker[10] = 0.1;
  assert.deepEqual(present(H, cardScene(320, { bgExtra: staticSticker })), [true]);
  assert.deepEqual(present(H, cardScene(320 - 37 / dpr, { bgExtra: staticSticker })), [true]);
});

test('INVAR_GLASS_SHIFT=0 disables rigid shift reuse', () => {
  const { H } = makeShiftHost({ w: 351, h: 653, dpr: 3.25, env: { INVAR_GLASS_SHIFT: '0' } });
  const dpr = 3.25;
  assert.deepEqual(present(H, cardScene(360)), [true]);
  assert.deepEqual(present(H, cardScene(360 - 37 / dpr)), [true]);
});

test('WebGPU wgpuSlotSame and wgpuSlotKeep stay in lockstep with shared rigid-shift helpers', () => {
  const wgpuSrc = readFileSync(new URL('../web/host_webgpu.js', import.meta.url), 'utf8');
  assert.ok(wgpuSrc.includes('grabShiftSame,'), 'host_webgpu.js must destructure grabShiftSame from B');
  assert.ok(wgpuSrc.includes('underShiftSame,'), 'host_webgpu.js must destructure underShiftSame from B');
  assert.ok(wgpuSrc.includes('grabShiftSame(s, m, start, key[2])'), 'wgpuSlotSame must check grabShiftSame');
  assert.ok(wgpuSrc.includes('underShiftSame(s.under, s.refs, start, shift[0], shift[1], m, s.grab, key[2], key[0], key[1])'), 'wgpuSlotSame must check underShiftSame');
  assert.ok(wgpuSrc.includes('s.gx = B.f32[ga];') && wgpuSrc.includes('s.gkind = B.f32[ga + 5];'), 'wgpuSlotKeep must store glass origin/size/kind');
});

test('WebGL2 rejects static kind 16 linear gradient ground', () => {
  const { H } = makeShiftHost({ w: 351, h: 653, dpr: 3.25 });
  const dpr = 3.25;
  const y0 = 360.15;
  const gradGround = (g) => { g[5] = 16; };
  assert.deepEqual(present(H, cardScene(y0, { groundFn: gradGround })), [true]);
  assert.deepEqual(present(H, cardScene(y0 - 37 / dpr, { groundFn: gradGround })), [true]);
});

test('WebGL2 rejects static kind 0 ground with fade (slot 53) or per-corner radius (slot 36)', () => {
  const dpr = 3.25;
  const y0 = 360.15;
  {
    const { H } = makeShiftHost({ w: 351, h: 653, dpr });
    const fadeGround = (g) => { g[52] = 0; g[53] = 24; };
    assert.deepEqual(present(H, cardScene(y0, { groundFn: fadeGround })), [true]);
    assert.deepEqual(present(H, cardScene(y0 - 37 / dpr, { groundFn: fadeGround })), [true]);
  }
  {
    const { H } = makeShiftHost({ w: 351, h: 653, dpr });
    const cornerGround = (g) => { g[36] = 12; };
    assert.deepEqual(present(H, cardScene(y0, { groundFn: cornerGround })), [true]);
    assert.deepEqual(present(H, cardScene(y0 - 37 / dpr, { groundFn: cornerGround })), [true]);
  }
});

test('WebGL2 rejects static clip edge indented 0.5px inside capture box (catches reverse floor/ceil)', () => {
  const { H } = makeShiftHost({ w: 351, h: 653, dpr: 3.25 });
  const dpr = 3.25;
  const y0 = 360.15;
  // Probe exact capture box top edge by0 (points) at frame 1 (shifted up by 37px)
  assert.deepEqual(present(H, cardScene(y0)), [true]);
  assert.deepEqual(present(H, cardScene(y0 - 37 / dpr)), [false]);
  const c1 = H.__captures[0];
  const by0 = (c1.top - c1.pb0 - c1.h) / dpr;
  // Static clip top edge at by0 + 0.5px is strictly inside the shifted capture box -> must reject
  const { H: H2 } = makeShiftHost({ w: 351, h: 653, dpr });
  const indentClip = [0, by0 + 0.5 / dpr, 352, 654];
  assert.deepEqual(present(H2, cardScene(y0, { clipRect: indentClip })), [true]);
  assert.deepEqual(present(H2, cardScene(y0 - 37 / dpr, { clipRect: indentClip })), [true]);
});

test('WebGL2 rejects static rounded clip whose corner reach (1.75*r + 1) intrudes into capture box', () => {
  const { H } = makeShiftHost({ w: 351, h: 653, dpr: 3.25 });
  const dpr = 3.25;
  const y0 = 360.15;
  assert.deepEqual(present(H, cardScene(y0)), [true]);
  assert.deepEqual(present(H, cardScene(y0 - 37 / dpr)), [false]);
  const c1 = H.__captures[0];
  const by0 = (c1.top - c1.pb0 - c1.h) / dpr;
  // r = 20 => reach = 1.75*20 + 1 = 36pt. Straight top edge at by0 - 5pt is outside by0 but within corner reach -> must reject
  const { H: H2 } = makeShiftHost({ w: 351, h: 653, dpr });
  const intrudingRclip = { rect: [0, by0 - 5, 352, 654], radii: [20, 20, 20, 20] };
  assert.deepEqual(present(H2, cardScene(y0, { rclip: intrudingRclip })), [true]);
  assert.deepEqual(present(H2, cardScene(y0 - 37 / dpr, { rclip: intrudingRclip })), [true]);
});

test('WebGL2 reblurs when the capture-local visible rectangle changes across a shift', () => {
  // Non-progressive captures currently expose the full box. Vary the cached
  // rectangle independently to exercise each field of the reuse contract.
  for (const [field, delta] of [['visX', 1], ['visY', 1], ['visW', -1], ['visH', -1]]) {
    const { H } = makeShiftHost();
    assert.deepEqual(present(H, cardScene(360.15)), [true]);
    H.__captures[0].grab[field] += delta;
    assert.deepEqual(present(H, cardScene(360.15 - 37 / 3.25)), [true], field);
  }
});

test('WebGL2 reblurs when a translated atlas tile changes its u coordinate', () => {
  const { H } = makeShiftHost();
  function scene(y, u) {
    const tile = inst(246, y, 24, 16, 11);
    tile.set([u, 0, 24, 16], 12);
    return cardScene(y, { bgExtra: tile });
  }
  assert.deepEqual(present(H, scene(360.15, 0)), [true]);
  assert.deepEqual(present(H, scene(360.15 - 37 / 3.25, 24)), [true]);
});

function captureTop(y) {
  const { H } = makeShiftHost({ dpr: 1 });
  present(H, cardScene(y));
  const { top, pb0, h } = H.__captures[0];
  return top - pb0 - h;
}

test('WebGL2 reblurs a moving blur layer with a fixed child clip in its halo', () => {
  const { H } = makeShiftHost({ dpr: 1 });
  const clipTop = captureTop(200) - 2;
  function scene(y) {
    const shapes = cardScene(y, { layerH: 90 });
    const inner = shapes.at(-3);
    inner[17] = clipTop;
    inner[1] = y - 60;
    inner[3] = 150;
    return shapes;
  }
  assert.deepEqual(present(H, scene(200)), [true]);
  assert.deepEqual(present(H, scene(210)), [true]);
});

test('WebGL2 reblurs when a moving blur layer halo is clamped at the viewport top', () => {
  const { H } = makeShiftHost({ dpr: 1 });
  function scene(y) {
    const shapes = cardScene(y, { layerH: 150 });
    shapes.at(-4)[1] = shapes.at(-2)[1] = y - 90;
    return shapes;
  }
  assert.deepEqual(present(H, scene(100)), [true]);
  assert.deepEqual(present(H, scene(110)), [true]);
});

test('WebGL2 reblurs when adaptive ink samples beyond a fixed ground edge', () => {
  const { H } = makeShiftHost({ dpr: 1 });
  const by0 = captureTop(200);
  function scene(y) {
    const text = inst(248, y, 24, 16, 7);
    text.set([260, by0 + y - 200, 20], 21);
    const shapes = cardScene(y, { bgExtra: text });
    shapes[0][1] = by0;
    return shapes;
  }
  assert.deepEqual(present(H, scene(200)), [true]);
  assert.deepEqual(present(H, scene(210)), [true]);
});

test('WebGL2 shift reuse requires unchanged local notch parameters', () => {
  function scene(y, notchY) {
    const shape = inst(246, y, 32, 24, 0);
    shape.set([8, notchY, 4], 21);
    return cardScene(y, { bgExtra: shape });
  }
  const results = [6, 16].map(notchY => {
    const { H } = makeShiftHost({ dpr: 1 });
    assert.deepEqual(present(H, scene(200, 6)), [true]);
    return present(H, scene(210, notchY))[0];
  });
  assert.deepEqual(results, [false, true]);
});
