#!/usr/bin/env node
// Tests for the Web host's bare adaptive words (slot 23 below 0: one box a text, packages/ui glass.pion
// bare_text_ink): their state over time (VEIL_FS, u_veil on unit 5) made only once bare words come and eased once a
// frame, and words a donor's capture serves (the scroll edge before a liquid capsule: computeDonorPlan) left out of the
// capsule's own capture rather than widening it to their box.
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import test from 'node:test';
import vm from 'node:vm';

const source = readFileSync(new URL('../web/host.js', import.meta.url), 'utf8');

function makeMockGl() {
  let nextId = 1;
  const ops = [];
  const shaderSrc = new Map();
  const progShaders = new Map();
  const gl = new Proxy(
    { VERTEX_SHADER: 0x8b31, FRAGMENT_SHADER: 0x8b30, COMPILE_STATUS: 0x8b81, LINK_STATUS: 0x8b82, NO_ERROR: 0,
      MAX_TEXTURE_SIZE: 0x0d33, FRAMEBUFFER_COMPLETE: 0x8cd5, TRIANGLES: 4 },
    {
      get(target, name) {
        if (name in target) return target[name];
        if (name === 'getExtension') return () => null;
        if (name === 'isContextLost') return () => false;
        if (name === 'getError') return () => 0;
        if (name === 'getParameter') return (p) => (p === 0x0d33 ? 4096 : null);
        if (name === 'checkFramebufferStatus') return () => 0x8cd5;
        if (name === 'createShader') return (type) => ({ id: nextId++, type });
        if (name === 'shaderSource') return (s, src) => { shaderSrc.set(s.id, src); };
        if (name === 'getShaderParameter') return () => true;
        if (name === 'createProgram') return () => { const p = { id: nextId++ }; progShaders.set(p.id, []); return p; };
        if (name === 'attachShader') return (p, s) => { progShaders.get(p.id).push(s); };
        if (name === 'getProgramParameter') return () => true;
        if (name === 'getUniformLocation') return (p, u) => ({ p: p.id, u });
        if (name === 'useProgram') return (p) => { ops.push(['useProgram', p ? p.id : null]); };
        if (name === 'uniform1i') return (loc, v) => { ops.push(['uniform1i', loc && loc.u, v]); };
        if (name === 'blitFramebuffer') return (...a) => { ops.push(['blitFramebuffer', ...a]); };
        if (name === 'scissor') return (...a) => { ops.push(['scissor', ...a]); };
        if (name === 'drawArrays') return (mode, first, count) => { ops.push(['drawArrays', mode, first, count]); };
        return () => ({});
      },
    },
  );
  // (the program whose fragment shader has `marker` in its source, null where none was linked)
  const progOf = (marker) => {
    for (const [pid, shaders] of progShaders) {
      if (shaders.some((s) => (shaderSrc.get(s.id) || '').includes(marker))) return pid;
    }
    return null;
  };
  return { gl, ops, progOf, shaderSrc };
}

function makeBrowser() {
  const element = () => ({
    style: {}, attributes: [], listeners: new Map(), setAttribute() {}, appendChild() {}, remove() {},
    addEventListener(name, f) { this.listeners.set(name, [...(this.listeners.get(name) || []), f]); },
  });
  const main = makeMockGl();
  const canvas = { ...element(), width: 0, height: 0, getContext: () => main.gl,
    getBoundingClientRect: () => ({ width: 200, height: 150, left: 0, top: 0 }) };
  const ime = element();
  const document = { title: 'main', body: element(), head: element(), documentElement: element(),
    createElement: () => ({ ...element(), getContext: () => ({ measureText: () => ({ width: 8 }) }) }),
    getElementById: (id) => (id === 'c' ? canvas : ime), addEventListener() {} };
  const win = { ...element(), document, navigator: { platform: 'MacIntel', webdriver: false }, location: { search: '' },
    URLSearchParams, Intl, Blob, devicePixelRatio: 2, performance: { now: () => 0 }, queueMicrotask,
    requestAnimationFrame() { return 1; }, cancelAnimationFrame() {}, getComputedStyle: () => ({ backgroundColor: '' }) };
  win.window = win;
  vm.runInNewContext(source, win, { filename: 'host.js' });
  const H = win.__mbhost;
  H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
  return { H, gl: main };
}

const INST = 60;
function inst(x, y, w, h, kind, tid = 0) {
  const b = new Float32Array(INST);
  b[0] = x; b[1] = y; b[2] = w; b[3] = h; b[5] = kind;
  b[8] = 0.1; b[9] = 0.1; b[10] = 0.12; b[11] = 1;
  b[16] = -1e9; b[17] = -1e9; b[18] = 1e9; b[19] = 1e9;
  b[20] = tid;
  return b;
}
// a white page, a scroll edge (pure progressive frosted glass) over its top when `edge`, a liquid capsule on the right,
// bare adaptive words on the left (whose 7: their box centred at 28, 18, half 8 × 8)
function scene(edge) {
  const page = inst(0, 0, 200, 150, 0);
  page[8] = page[9] = page[10] = 1;
  const parts = [page];
  if (edge) {
    const e = inst(0, 0, 200, 40, 5, -1);
    e[6] = 1; e[7] = 4; e[11] = 0; e[15] = 1; e[22] = -1;
    parts.push(e);
  }
  const pill = inst(150, 8, 40, 24, 6, -2);
  pill[4] = 12; pill[6] = 1; pill[7] = 2; pill[11] = 0.404; pill[15] = 1; pill[21] = 4;
  parts.push(pill);
  const words = inst(20, 10, 16, 16, 7);
  words[6] = 7; words[14] = 16; words[15] = 16; words[21] = 28; words[22] = 18; words[23] = -(8 * 4096 + 8);
  parts.push(words);
  const buf = new Float32Array(parts.length * INST);
  parts.forEach((p, i) => buf.set(p, i * INST));
  return { buf, n: parts.length };
}
// (the width of each glass capture's copy, in the order the frame made them)
const blitWidths = (ops) => ops.filter((op) => op[0] === 'blitFramebuffer' && op[5] === 0 && op[6] === 0 && op[8] > 1)
  .map((op) => op[7]);

test('the bare words\' state pass is made as bare words first come, eased once a frame, read on unit 5', () => {
  const b = makeBrowser();
  assert.equal(b.gl.progOf('uniform vec4 u_ink;'), null, 'no state pass before any bare words');
  const { buf, n } = scene(true);
  b.H.present(buf, n, 1, 1, 1);
  const veil = b.gl.progOf('uniform vec4 u_ink;');
  assert.ok(veil !== null, 'the state pass linked once bare words came');
  const kind7 = b.gl.progOf('#define ONE_KIND 7\n');
  assert.ok(kind7 !== null && b.gl.shaderSrc.size > 0);
  assert.ok(b.gl.ops.some((op) => op[0] === 'uniform1i' && op[1] === 'u_veil' && op[2] === 5), 'u_veil on unit 5');
  const passes = (ops) => {
    let inVeil = false, n = 0;
    for (const op of ops) {
      if (op[0] === 'useProgram') inVeil = op[1] === veil;
      if (inVeil && op[0] === 'drawArrays' && op[3] === 3) n++;
    }
    return n;
  };
  assert.equal(passes(b.gl.ops), 1, 'one text, one pass a frame');
  b.gl.ops.length = 0;
  b.H.present(buf, n, 1, 1, 1);
  assert.equal(passes(b.gl.ops), 1, 'and one again the next frame');
});

test('words a donor serves are left out of the liquid capsule\'s capture; without a donor they widen it', () => {
  const donor = makeBrowser();
  const a = scene(true);
  donor.H.present(a.buf, a.n, 1, 1, 1);
  const withDonor = blitWidths(donor.gl.ops);
  const alone = makeBrowser();
  const c = scene(false);
  alone.H.present(c.buf, c.n, 1, 1, 1);
  const noDonor = blitWidths(alone.gl.ops);
  assert.equal(withDonor.length, 2, 'the scroll edge\'s capture and the capsule\'s');
  assert.equal(noDonor.length, 1, 'the capsule\'s alone');
  // (the capsule's own: 40pt and its margin at 2x, not reaching the words at x 20)
  assert.ok(withDonor[1] < 2 * 80, `capsule capture ${withDonor[1]}px wide with a donor`);
  assert.ok(noDonor[0] > 2 * 150, `capsule capture ${noDonor[0]}px wide widened to the words without one`);
});
