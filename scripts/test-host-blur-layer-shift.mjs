#!/usr/bin/env node
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import test from 'node:test';
import { INST, inst, makeHost } from './test-host-present-lib.mjs';

function makeBlurShiftHost({ w = 360, h = 640, dpr = 3, env = null } = {}) {
  const envMap = env || {};
  const { H, gl } = makeHost({
    w,
    h,
    dpr,
    instrument: (source) => source
      .replace('  globalThis.__mbhost = H;', `
        H.__blPasses = 0;
        globalThis.__mbhost = H;`)
      .replace(
        /  function postPass\([^)]*\)\s*\{/,
        (m) => `${m}\n    if (clear && H.__blPasses !== undefined) H.__blPasses++;`,
      ),
  });
  const origEnv = H.env;
  H.env = (k) => (k in envMap ? envMap[k] : origEnv(k));
  return { H, gl };
}

function present(H, shapes) {
  H.__blPasses = 0;
  H.renderDirty(0, 0, -1, -1);
  const flat = new Float64Array(shapes.length * INST);
  for (let i = 0; i < shapes.length; i++) flat.set(shapes[i], i * INST);
  assert.equal(H.present(flat, shapes.length, 0.95, 0.95, 0.97), 'presented');
  return H.__blPasses;
}

function blurScene(y, { h = 140, childClip = null, extraStatic = false } = {}) {
  const bg = inst(0, 0, 360, 640, 0);
  bg[8] = 0.1; bg[9] = 0.08; bg[10] = 0.27;
  const push = inst(24, y, 312, h, 14);
  push[7] = 24;
  const blob1 = inst(40, y + 16, 120, 100, 0);
  blob1[4] = 50; blob1[8] = 1.0; blob1[9] = 0.4; blob1[10] = 0.3;
  const blob2 = inst(180, y + 24, 110, 90, 0);
  blob2[4] = 45; blob2[8] = 0.1; blob2[9] = 0.8; blob2[10] = 0.9;
  if (childClip) {
    blob1.set(childClip, 16);
    blob2.set(childClip, 16);
  }
  const pop = inst(24, y, 312, h, 15);
  pop[7] = 24;
  const shapes = [bg, push, blob1, blob2];
  if (extraStatic) {
    const still = inst(24, 220, 312, 140, 0);
    still[8] = 0.2; still[9] = 0.2; still[10] = 0.5;
    shapes.push(still);
  }
  shapes.push(pop);
  return shapes;
}

test('WebGL2 blPyCache reuses blurred pyramid across rigid integer-pixel vertical shifts (0 postPasses)', () => {
  const { H } = makeBlurShiftHost({ w: 360, h: 640, dpr: 3 });
  const dpr = 3;
  const y0 = 260;
  // Cold frame builds the blur pyramid
  const cold = present(H, blurScene(y0));
  assert.ok(cold >= 4, `expected cold blur passes >= 4, got ${cold}`);
  // Rigid integer device-pixel shifts (30px, 60px, 90px) -> 0 blur passes (blPyCache shift hit!)
  for (const dpx of [30, 60, 90]) {
    const hot = present(H, blurScene(y0 - dpx / dpr));
    assert.equal(hot, 0, `expected 0 blur passes on rigid integer shift dpx=${dpx}, got ${hot}`);
  }
});

test('WebGL2 blPyCache rejects fractional pixel shift, viewport-edge clip size change, static child, and static clip', () => {
  const dpr = 3;
  const y0 = 260;

  // 1) Fractional device-pixel shift (30.5px) -> must re-blur
  {
    const { H } = makeBlurShiftHost({ w: 360, h: 640, dpr });
    assert.ok(present(H, blurScene(y0)) >= 4);
    assert.ok(present(H, blurScene(y0 - 30.5 / dpr)) >= 4, 'fractional pixel shift must miss blPyCache');
  }

  // 2) Viewport-edge clipping changes blur layer pixel height -> must re-blur
  {
    const { H } = makeBlurShiftHost({ w: 360, h: 640, dpr });
    assert.ok(present(H, blurScene(y0)) >= 4);
    assert.ok(present(H, blurScene(-20)) >= 4, 'viewport-edge clipped blur layer must miss blPyCache');
  }

  // 3) Static child inside blur layer (no isStillSolidGround exemption!) -> must re-blur
  {
    const { H } = makeBlurShiftHost({ w: 360, h: 640, dpr });
    assert.ok(present(H, blurScene(y0, { extraStatic: true })) >= 4);
    assert.ok(present(H, blurScene(y0 - 30 / dpr, { extraStatic: true })) >= 4, 'static child inside blur layer must miss blPyCache');
  }

  // 4) Static clip on child inside blur layer (all clips forced strict=true!) -> must re-blur
  {
    const { H } = makeBlurShiftHost({ w: 360, h: 640, dpr });
    const staticClip = [0, 0, 360, 640];
    assert.ok(present(H, blurScene(y0, { childClip: staticClip })) >= 4);
    assert.ok(present(H, blurScene(y0 - 30 / dpr, { childClip: staticClip })) >= 4, 'static clip on blur-layer child must miss blPyCache');
  }

  // 5) INVAR_BLUR_SHIFT=0 disables rigid shift reuse
  {
    const { H } = makeBlurShiftHost({ w: 360, h: 640, dpr, env: { INVAR_BLUR_SHIFT: '0' } });
    assert.ok(present(H, blurScene(y0)) >= 4);
    assert.ok(present(H, blurScene(y0 - 30 / dpr)) >= 4, 'INVAR_BLUR_SHIFT=0 must disable shift reuse');
  }
});

test('WebGL2 blur shift preserves which pixel centers pass a hard clip edge', () => {
  function clippedFrame(H, y, top) {
    const shapes = blurScene(y, { childClip: [20, top, 335, y + 130] });
    shapes[1][7] = shapes.at(-1)[7] = 2;
    return present(H, shapes);
  }

  const { H } = makeBlurShiftHost({ dpr: 1 });
  assert.ok(clippedFrame(H, 260, 310.5) > 0);
  assert.equal(clippedFrame(H, 250, 300.5), 0);
  assert.ok(clippedFrame(H, 250, 300.50006103515625) > 0,
    'crossing the pixel center must rebuild the pyramid');

  const { H: scaled } = makeBlurShiftHost({ dpr: 3 });
  assert.ok(clippedFrame(scaled, 18, 34.16666793823242) > 0);
  assert.ok(clippedFrame(scaled, 8, 24.166667938232422) > 0,
    'float32 division moves the new pixel center below the translated clip');
});

test('WebGPU matchesWgpuBlur stays in lockstep with shared blurBitsShiftEq helper', () => {
  const wgpuSrc = readFileSync(new URL('../web/host_webgpu.js', import.meta.url), 'utf8');
  assert.ok(wgpuSrc.includes('blurBitsShiftEq,'), 'host_webgpu.js must destructure blurBitsShiftEq from B');
  assert.ok(
    wgpuSrc.includes('return blurBitsShiftEq(c.bits, L.bits, dpx, dpy, sc) && !st.lost;'),
    'matchesWgpuBlur must call shared blurBitsShiftEq for rigid integer shifts',
  );
  assert.ok(
    wgpuSrc.includes("H.env('INVAR_BLUR_SHIFT') === '0'"),
    'matchesWgpuBlur must respect INVAR_BLUR_SHIFT=0',
  );
});
