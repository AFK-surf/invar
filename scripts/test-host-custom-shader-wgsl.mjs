#!/usr/bin/env node
// Tests for custom fragment shaders on the Web host's WebGPU backend (WGSL from `ShaderSource::wgsl`), run against
// the code itself with stand-in devices: an error found asynchronously for a shader destroyed and made again under
// the same id, or on an earlier device, drops nothing; a module or pipeline WebGPU will not make at the first draw
// falls back to WebGL2; a shader made while the backend was pending, landing on a WebGPU module without custom
// shaders, falls back to WebGL2 at its first draw and keeps its GLSL for it.
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import test from 'node:test';

const webgpuSrc = readFileSync(new URL('../web/host_webgpu.js', import.meta.url), 'utf8');
const hostSrc = readFileSync(new URL('../web/host.js', import.meta.url), 'utf8');

// `src` from `from` up to `to` (the first `to` at or after `toAt`, else after `from`)
function slice(src, from, to, toAt = -1) {
  const a = src.indexOf(from);
  const b = src.indexOf(to, Math.max(a, toAt));
  assert.ok(a >= 0 && b > a, `slice ${from} .. ${to}`);
  return src.slice(a, b);
}

// The custom shader functions of createWebGPUBackend, over a stand-in device.
function customBackend({ pipelineThrows = false } = {}) {
  const body = slice(webgpuSrc, '    const CUSTOM_PRE =', '    function wgpuRenderInfo()');
  let resolveFirst;
  const firstInfo = new Promise((r) => { resolveFirst = r; });
  let modules = 0;
  const counts = { falls: 0, destroyed: 0 };
  const B = { deviceGen: 1, activeBackendKind: 'webgpu', stopped: false };
  const st = { device: { limits: {} } };
  const customShaders = new Map();
  const device = {
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createShaderModule: () => ({ getCompilationInfo: () => (++modules === 1 ? firstInfo : Promise.resolve({ messages: [] })) }),
    createBuffer: () => ({ destroy: () => { counts.destroyed++; } }),
    createRenderPipeline: () => {
      if (pipelineThrows) throw new Error('injected pipeline failure');
      return {};
    },
  };
  const fns = new Function(
    'device', 'B', 'st', 'H', 'fallbackToWebGL2', 'inWin', 'WGPU_BUF_UNIFORM', 'WGPU_BUF_COPY_DST', 'LAYER_TEX', 'customShaders', 'layers',
    body + '; return { create: wgpuShaderCreate, run: wgpuShaderRun, destroy: wgpuShaderDestroy };',
  )(device, B, st, { log: () => {} }, () => { counts.falls++; return true; }, (_, fn) => fn(), 1, 2, 12582912, customShaders, new Map());
  return { ...fns, B, counts, customShaders, failFirstModule: (msg) => resolveFirst({ messages: [{ type: 'error', message: msg, lineNum: 1, linePos: 1 }] }) };
}

const settle = () => new Promise((r) => setTimeout(r, 0));

test('an async compile error of a shader destroyed and made again under its id drops nothing', async () => {
  const b = customBackend();
  const old = { id: 1, wgsl: 'fn invar_frag(a_uv: vec2<f32>) -> vec4<f32> { return vec4<f32>(1.0); }', src: 'glsl' };
  assert.equal(b.create(old), true);
  b.customShaders.set(1, old);
  b.destroy(old);
  b.customShaders.delete(1);
  const fresh = { ...old };
  assert.equal(b.create(fresh), true);
  b.customShaders.set(1, fresh);
  b.failFirstModule('error from the destroyed module');
  await settle();
  await settle();
  assert.equal(b.counts.falls, 0);
  assert.equal(b.counts.destroyed, 1);
});

test('an async compile error from an earlier device drops nothing', async () => {
  const b = customBackend();
  const sh = { id: 2, wgsl: 'x', src: 'glsl' };
  b.create(sh);
  b.customShaders.set(2, sh);
  b.B.deviceGen++;
  b.failFirstModule('error from the old device');
  await settle();
  await settle();
  assert.equal(b.counts.falls, 0);
});

test('an async compile error of the live shader falls back to WebGL2 once', async () => {
  const b = customBackend();
  const sh = { id: 3, wgsl: 'x', src: 'glsl' };
  b.create(sh);
  b.customShaders.set(3, sh);
  b.failFirstModule('bad WGSL');
  await settle();
  await settle();
  assert.equal(b.counts.falls, 1);
});

test('a pipeline WebGPU will not make at the first draw falls back to WebGL2 (-1: drawn from glsl)', () => {
  const b = customBackend({ pipelineThrows: true });
  const sh = { id: 4, wgsl: 'x', src: 'glsl' };
  assert.equal(b.run(sh, 1, 8, 8, [], 0, [], 0, 0), -1);
  assert.equal(b.counts.falls, 1);
});

test('a shader made while pending, on a WebGPU module without custom shaders, falls back at its first draw', () => {
  const body = slice(hostSrc, '  function wgpuCustomBackend()', '    const nt =', hostSrc.indexOf('  H.shaderRun =')) + 'return 99; });';
  const H = {};
  const customShaders = new Map();
  const state = { kind: 'pending', falls: 0 };
  const run = new Function('H', 'customShaders', 'wgpuState', 'stopped', 'canvas', 'inWin', 'fallbackToWebGL2', 'state', 'gl',
    body.replaceAll('activeBackendKind', 'state.kind') + '; return H;');
  run(H, customShaders, { backend: {} }, false, {}, (_, fn) => fn(), () => { state.falls++; state.kind = 'webgl2'; return true; }, state, {});
  assert.equal(H.shaderCreate(1, 'glsl', 'wgsl'), 1);
  assert.equal(state.falls, 0);
  state.kind = 'webgpu';
  // falls back, then goes on to the WebGL2 path (99 here) with the kept GLSL
  assert.equal(H.shaderRun(1, 1, 8, 8, [], 0, [], 0, 0), 99);
  assert.equal(state.falls, 1);
  assert.equal(customShaders.get(1).src, 'glsl');
});

test('no WGSL: making the shader on WebGPU falls back to WebGL2 at once', () => {
  const body = slice(hostSrc, '  function wgpuCustomBackend()', '  H.shaderDestroy =');
  const H = {};
  const customShaders = new Map();
  const state = { kind: 'webgpu', falls: 0 };
  new Function('H', 'customShaders', 'wgpuState', 'stopped', 'canvas', 'inWin', 'fallbackToWebGL2', 'state', 'gl', 'canvasContextAcquired', 'buildCustomShader',
    body.replaceAll('activeBackendKind', 'state.kind'))(
    H, customShaders, { backend: { shaderCreate: () => true, shaderRun: () => 1 } }, false, {}, (_, fn) => fn(),
    () => { state.falls++; state.kind = 'webgl2'; return true; }, state, { deleteProgram() {} }, true, () => true);
  assert.equal(H.shaderCreate(5, 'glsl', ''), 1);
  assert.equal(state.falls, 1);
  assert.equal(customShaders.get(5).src, 'glsl');
  // (now on WebGL2: the next one compiles from its GLSL, no second fallback)
  assert.equal(H.shaderCreate(6, 'glsl2', 'wgsl'), 1);
  assert.equal(state.falls, 1);
});
