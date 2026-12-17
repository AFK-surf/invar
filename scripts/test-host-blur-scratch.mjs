#!/usr/bin/env node
import assert from 'node:assert/strict';
import test from 'node:test';
import { INST, inst, liquid, makeHost } from './test-host-present-lib.mjs';

function makeBlurHost({ w = 360, h = 640, dpr = 3, userAgent = '', maxTouchPoints = 0, env = null } = {}) {
  const passes = [];
  const envMap = env || {};
  const { H, gl, win } = makeHost({
    w,
    h,
    dpr,
    instrument: (source) => source
      .replace(
        '  globalThis.__mbhost = H;',
        `
        H.__blurDiag = () => ({
          lv: lv ? lv.map((l) => ({ w: l.w, h: l.h, format: l.format, t: l.t, fb: l.fb })) : null,
          blPy: blPy ? blPy.map((l) => ({ w: l.w, h: l.h, format: l.format, t: l.t, fb: l.fb })) : null,
          lvW, lvH, blPyW, blPyH, blPyCache: !!blPyCache,
        });
        H.__glassFree = () => glassFree();
        H.__ensureLevels = (ew, eh) => ensureLevels(ew, eh);
        H.__ensureBlurPy = (ew, eh) => ensureBlurPy(ew, eh);
        H.__passes = [];
        globalThis.__mbhost = H;`,
      )
      .replace(
        '  function postPass(src, sw, sh, dst, w, h, mode, sg, dx, dy, clear = false, cArr = null) {',
        `  function postPass(src, sw, sh, dst, w, h, mode, sg, dx, dy, clear = false, cArr = null) {
    if (H.__passes) H.__passes.push({
      mode, sw, sh, w, h, clear,
      srcW: src.w, srcH: src.h, dstW: dst.w, dstH: dst.h,
      dstFb: dst.fb,
      isLv0: !!(lv && dst === lv[0]),
      isLv4: !!(lv && dst === lv[4]),
      isBlPy4: !!(blPy && dst === blPy[4]),
    });`,
      )
      .replace(
        '  function isWebKitBrowser() {',
        `  function isWebKitBrowser() {
    if (globalThis.__testNav) {
      const ua = String(globalThis.__testNav.userAgent || '');
      if (!ua) return false;
      if (/ipad|iphone|ipod/i.test(ua)) return true;
      if (/macintosh/i.test(ua) && Number(globalThis.__testNav.maxTouchPoints || 0) > 1) return true;
      return /applewebkit/i.test(ua) && !/chrome|chromium|edg|opr|opera|firefox|electron/i.test(ua);
    }`,
      ),
  });
  win.__testNav = { userAgent, maxTouchPoints };
  const origEnv = H.env;
  H.env = (k) => (k in envMap ? envMap[k] : origEnv(k));
  return { H, gl, win, passes };
}

function presentShapes(H, shapes) {
  H.renderDirty(0, 0, -1, -1);
  const flat = new Float64Array(shapes.length * INST);
  for (let i = 0; i < shapes.length; i++) flat.set(shapes[i], i * INST);
  assert.equal(H.present(flat, shapes.length, 1, 1, 1), 'presented');
}

function frosted(x, y, w, h, blur, tid) {
  const b = inst(x, y, w, h, 5, tid);
  b[4] = 16; b[7] = blur; b[8] = b[9] = b[10] = 0.96; b[11] = 0.5;
  return b;
}

function progressiveGlass(x, y, w, h, blur, tid) {
  const b = inst(x, y, w, h, 5, tid);
  b[7] = blur; b[8] = b[9] = b[10] = 0.96; b[11] = 0.4;
  // progressive ramp along y (top edge fade)
  b[24] = y; b[25] = h * 0.5;
  return b;
}

function blurLayerPair(x, y, w, h, sigma) {
  const push = inst(x, y, w, h, 14, 0);
  push[7] = sigma;
  const child = inst(x + 8, y + 8, Math.max(10, w - 16), Math.max(10, h - 16), 0, 0);
  child[8] = 0.8; child[9] = 0.3; child[10] = 0.2;
  const pop = inst(x, y, w, h, 15, 0);
  pop[7] = sigma;
  return [push, child, pop];
}

test('lv and blPy allocate per-level scratches matching levels 1..3 and never write reduced passes to full-size scratch', () => {
  const { H } = makeBlurHost({
    w: 380,
    h: 700,
    dpr: 3,
    userAgent: 'Mozilla/5.0 (Linux; Android 15; Pixel 9) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Mobile Safari/537.36',
  });
  const bg = inst(0, 0, 380, 700, 0);
  // 1) dualScale liquid glass (small island -> k >= 1, wide blur on lv[3] + sharp blur on lv[k])
  const liq1 = liquid(20, 40, 120, 44, -1);
  liq1[7] = 12; // large enough for dualScale with sg > dualCut
  // 2) dualScale liquid glass with smaller sg <= dualCut (writes mode 5 directly to lvScratch(k))
  const liq2 = liquid(160, 40, 120, 44, -2);
  liq2[7] = 2.5;
  // 3) progressive blur (uses per-level scratches for j = 1..k, full lv[4] only for mode 4 composite)
  const prog = progressiveGlass(0, 0, 380, 120, 20, -3);
  // 4) frosted glass with k >= 2
  const fr = frosted(20, 160, 160, 80, 24, -4);
  // 5) blur layer (kind 14/15) with large sigma -> k >= 2
  const layer = blurLayerPair(20, 280, 340, 200, 28);

  H.__passes.length = 0;
  presentShapes(H, [bg, liq1, liq2, prog, fr, ...layer]);

  const diag = H.__blurDiag();
  assert.equal(diag.lv.length, 8, 'lv must hold 4 pyramid levels + full scratch + 3 per-level scratches');
  assert.equal(diag.blPy.length, 8, 'blPy must hold 4 pyramid levels + full scratch + 3 per-level scratches');
  for (let j = 1; j <= 3; j++) {
    assert.equal(diag.lv[4 + j].w, diag.lv[j].w, `lv[${4 + j}].w must match lv[${j}].w`);
    assert.equal(diag.lv[4 + j].h, diag.lv[j].h, `lv[${4 + j}].h must match lv[${j}].h`);
    assert.equal(diag.lv[4 + j].format, diag.lv[j].format, `lv[${4 + j}].format must match lv[${j}].format`);
    assert.equal(diag.blPy[4 + j].w, diag.blPy[j].w, `blPy[${4 + j}].w must match blPy[${j}].w`);
    assert.equal(diag.blPy[4 + j].h, diag.blPy[j].h, `blPy[${4 + j}].h must match blPy[${j}].h`);
    assert.equal(diag.blPy[4 + j].format, diag.blPy[j].format, `blPy[${4 + j}].format must match blPy[${j}].format`);
  }

  // Every reduced-level blur pass (modes 2, 5, 6, 7) on lv must target a per-level scratch (never full lv[4] when dst is smaller than lv[0]).
  const reducedLvToFull = H.__passes.filter((p) => p.isLv4 && (p.mode === 2 || p.mode === 5 || p.mode === 6 || p.mode === 7) && (p.w < diag.lv[0].w || p.h < diag.lv[0].h));
  assert.equal(reducedLvToFull.length, 0, `reduced-level glass passes must not target full lv[4]: ${JSON.stringify(reducedLvToFull)}`);

  // Every reduced-level blurLayer pass (mode 2 with clear=true) on blPy must target a per-level scratch (never full blPy[4]).
  const reducedBlPyToFull = H.__passes.filter((p) => p.isBlPy4 && p.mode === 2 && (p.w < diag.blPy[0].w || p.h < diag.blPy[0].h));
  assert.equal(reducedBlPyToFull.length, 0, `reduced-level blurLayer passes must not target full blPy[4]: ${JSON.stringify(reducedBlPyToFull)}`);

  // Confirm we actually exercised reduced-level passes in both glass and blurLayer.
  assert.ok(H.__passes.some((p) => p.mode === 6 && p.dstW === diag.lv[3].w && p.dstH === diag.lv[3].h), 'expected mode 6 on lv[3]/lv[7]');
  assert.ok(H.__passes.some((p) => p.mode === 2 && p.clear && p.dstW < diag.blPy[0].w), 'expected reduced-level blurLayer mode 2 pass');
});

test('non-WebKit calls invalidateFramebuffer on pooled blur levels/scratches, never on lv[0], canvas_fb, or blPyCache hits', () => {
  const { H, gl } = makeBlurHost({
    w: 360,
    h: 640,
    dpr: 3,
    userAgent: 'Mozilla/5.0 (Linux; Android 15; Pixel 9) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Mobile Safari/537.36',
  });
  gl.recording(true);
  const bg = inst(0, 0, 360, 640, 0);
  const liq = liquid(20, 40, 120, 44, -1);
  liq[7] = 12;
  const layer = blurLayerPair(20, 200, 320, 180, 24);
  presentShapes(H, [bg, liq, ...layer]);

  const diag = H.__blurDiag();
  let boundFb = null;
  const invalidatedFbs = [];
  for (const op of gl.ops) {
    if (op[0] === 'bindFramebuffer') boundFb = op[2];
    if (op[0] === 'invalidateFramebuffer') {
      assert.equal(op[1], gl.gl.FRAMEBUFFER);
      assert.deepEqual(Array.from(op[2]), [gl.gl.COLOR_ATTACHMENT0]);
      invalidatedFbs.push(boundFb);
    }
  }
  assert.ok(invalidatedFbs.length > 0, 'non-WebKit must call invalidateFramebuffer on pooled blur passes');
  assert.ok(!invalidatedFbs.includes(null), 'must never invalidate default canvas framebuffer');
  assert.ok(!invalidatedFbs.includes(diag.lv[0].fb), 'must never invalidate lv[0]');

  // Present identical frame again -> blPyCache hits, so blPy must not be re-blurred or invalidated.
  gl.ops.length = 0;
  H.__passes.length = 0;
  presentShapes(H, [bg, liq, ...layer]);
  const blPyFbs = new Set(diag.blPy.map((l) => l.fb));
  boundFb = null;
  let blPyInvalidates = 0;
  for (const op of gl.ops) {
    if (op[0] === 'bindFramebuffer') boundFb = op[2];
    if (op[0] === 'invalidateFramebuffer' && blPyFbs.has(boundFb)) blPyInvalidates++;
  }
  assert.equal(diag.blPyCache, true, 'expected blPyCache to be populated');
  assert.equal(blPyInvalidates, 0, 'blPyCache hit must not run postPass or invalidateFramebuffer on blPy');
});

for (const [label, userAgent, maxTouchPoints] of [
  ['macOS Safari', 'Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/18.2 Safari/605.1.15', 0],
  ['iOS Safari', 'Mozilla/5.0 (iPhone; CPU iPhone OS 18_2 like Mac OS X) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/18.2 Mobile/15E148 Safari/604.1', 5],
  ['iOS Chrome (WebKit)', 'Mozilla/5.0 (iPhone; CPU iPhone OS 18_2 like Mac OS X) AppleWebKit/605.1.15 (KHTML, like Gecko) CriOS/131.0.6778.73 Mobile/15E148 Safari/604.1', 5],
  ['iPadOS desktop UA', 'Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/18.2 Safari/605.1.15', 5],
]) {
  test(`Safari/WebKit (${label}) skips invalidateFramebuffer`, () => {
    const { H, gl } = makeBlurHost({ w: 360, h: 640, dpr: 3, userAgent, maxTouchPoints });
    gl.recording(true);
    const bg = inst(0, 0, 360, 640, 0);
    const liq = liquid(20, 40, 120, 44, -1);
    liq[7] = 12;
    const layer = blurLayerPair(20, 200, 320, 180, 24);
    presentShapes(H, [bg, liq, ...layer]);

    const invCount = gl.ops.filter((op) => op[0] === 'invalidateFramebuffer').length;
    assert.equal(invCount, 0, `${label} must not call invalidateFramebuffer`);
  });
}

test('resize rebuild and glassFree delete all 8 lv and 8 blPy textures and framebuffers without leaks', () => {
  const { H, gl } = makeBlurHost({
    w: 360,
    h: 640,
    dpr: 3,
    userAgent: 'Mozilla/5.0 (Linux; Android 15) AppleWebKit/537.36 Chrome/131.0.0.0 Mobile Safari/537.36',
  });
  gl.recording(true);
  H.__ensureLevels(256, 256);
  H.__ensureBlurPy(256, 256);
  const first = H.__blurDiag();
  assert.equal(first.lv.length, 8);
  assert.equal(first.blPy.length, 8);

  // Grow both pools -> all 8 old lv + 8 old blPy textures & FBOs must be deleted.
  gl.ops.length = 0;
  H.__ensureLevels(900, 900);
  H.__ensureBlurPy(900, 900);
  const deletedTexOnGrow = new Set(gl.ops.filter((op) => op[0] === 'deleteTexture').map((op) => op[1]));
  const deletedFbOnGrow = new Set(gl.ops.filter((op) => op[0] === 'deleteFramebuffer').map((op) => op[1]));
  for (const l of first.lv) {
    assert.ok(deletedTexOnGrow.has(l.t), 'old lv texture leaked on grow');
    assert.ok(deletedFbOnGrow.has(l.fb), 'old lv framebuffer leaked on grow');
  }
  for (const l of first.blPy) {
    assert.ok(deletedTexOnGrow.has(l.t), 'old blPy texture leaked on grow');
    assert.ok(deletedFbOnGrow.has(l.fb), 'old blPy framebuffer leaked on grow');
  }

  // glassFree -> all 8 new lv + 8 new blPy textures & FBOs must be deleted.
  const second = H.__blurDiag();
  gl.ops.length = 0;
  H.__glassFree();
  const deletedTexOnFree = new Set(gl.ops.filter((op) => op[0] === 'deleteTexture').map((op) => op[1]));
  const deletedFbOnFree = new Set(gl.ops.filter((op) => op[0] === 'deleteFramebuffer').map((op) => op[1]));
  for (const l of second.lv) {
    assert.ok(deletedTexOnFree.has(l.t), 'lv texture leaked on glassFree');
    assert.ok(deletedFbOnFree.has(l.fb), 'lv framebuffer leaked on glassFree');
  }
  for (const l of second.blPy) {
    assert.ok(deletedTexOnFree.has(l.t), 'blPy texture leaked on glassFree');
    assert.ok(deletedFbOnFree.has(l.fb), 'blPy framebuffer leaked on glassFree');
  }
  const after = H.__blurDiag();
  assert.equal(after.lv, null);
  assert.equal(after.blPy, null);
});
