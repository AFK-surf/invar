import test from 'node:test';
import assert from 'node:assert/strict';
// (custom shader tests for the WebGPU backend, run with these in CI)
import './test-host-custom-shader-wgsl.mjs';
import { readFileSync, existsSync, accessSync, constants as fsConstants, statSync, mkdtempSync, rmSync } from 'node:fs';
import http from 'node:http';
import os from 'node:os';
import path from 'node:path';
import { spawn } from 'node:child_process';
import vm from 'node:vm';
import { makeGl, inst, liquid, shiftGroup } from './test-host-present-lib.mjs';
import { attachHostBridge } from '../web/pion_host_bridge.mjs';

const hostPath = new URL('../web/host.js', import.meta.url);
const hostSource = readFileSync(hostPath, 'utf8');
const wgpuPath = new URL('../web/host_webgpu.js', import.meta.url);
const wgpuSource = readFileSync(wgpuPath, 'utf8');
const bridgePath = new URL('../web/pion_host_bridge.mjs', import.meta.url);
const bridgeSource = readFileSync(bridgePath, 'utf8');

function flushMicrotasks(n = 8) {
  let p = Promise.resolve();
  for (let i = 0; i < n; i++) p = p.then(() => {});
  return p;
}

function makeMockGpu({
  adapterResult = 'ok',
  adapterLimits = null,
  isFallbackAdapter = false,
  infoIsFallbackAdapter = false,
  adapterInfoExtra = null,
  deviceResult = 'ok',
  deviceLimits = null,
  shaderCompileError = false,
  hangCompilationInfo = false,
  hangAdapter = false,
  hangPopErrorScope = false,
  configureThrows = false,
  scopeValidationError = null,
  loseBeforeFrame = false,
  delayDevicePromise = null,
  onCreateTexture = null,
  onPopErrorScope = null,
  onCreateShaderModule = null,
} = {}) {
  let requestAdapterCalls = 0;
  let createShaderModuleCalls = 0;
  let totalDestroyCalls = 0;
  const destroyedDevices = [];
  const createdDevices = [];
  let triggerLost = null;

  const defaultLimits = {
    maxTextureDimension2D: 8192,
    maxTextureArrayLayers: 256,
    maxStorageBufferBindingSize: 128 * 1024 * 1024,
    maxUniformBufferBindingSize: 65536,
    maxBufferSize: 256 * 1024 * 1024,
    minUniformBufferOffsetAlignment: 256,
  };

  function makeDevice() {
    let lostResolve;
    const lost = new Promise((r) => { lostResolve = r; });
    triggerLost = (reason = 'unknown') => lostResolve({ reason, message: 'injected ' + reason });
    const scopes = [];
    const dev = {
      limits: { ...defaultLimits, ...(deviceLimits || {}) },
      lost,
      destroyed: false,
      destroyCalls: 0,
      destroy() {
        this.destroyCalls++;
        totalDestroyCalls++;
        if (!this.destroyed) {
          this.destroyed = true;
          destroyedDevices.push(this);
          lostResolve({ reason: 'destroyed', message: 'destroyed' });
        }
      },
      addEventListener() {},
      pushErrorScope(filter) { scopes.push(filter); },
      async popErrorScope() {
        const filter = scopes.pop();
        if (hangPopErrorScope) return new Promise(() => {});
        if (onPopErrorScope) {
          const r = await onPopErrorScope(filter);
          if (r !== undefined) return r;
        }
        if (filter === 'validation' && scopeValidationError) {
          return { message: scopeValidationError };
        }
        return null;
      },
      createShaderModule(desc) {
        createShaderModuleCalls++;
        if (onCreateShaderModule) onCreateShaderModule(desc);
        return {
          getCompilationInfo() {
            if (hangCompilationInfo) return new Promise(() => {});
            return Promise.resolve({
              messages: shaderCompileError ? [{ type: 'error', message: 'mock WGSL error' }] : [],
            });
          },
        };
      },
      createSampler: () => ({}),
      createBindGroupLayout: () => ({}),
      createPipelineLayout: () => ({}),
      createBindGroup: () => ({}),
      createRenderPipeline: () => ({}),
      async createRenderPipelineAsync() { return {}; },
      createComputePipeline: () => ({}),
      async createComputePipelineAsync() { return {}; },
      createTexture: (desc) => {
        const custom = onCreateTexture ? onCreateTexture(desc) : undefined;
        if (custom && typeof custom === 'object') return custom;
        return {
          createView: () => ({}),
          destroy() {},
        };
      },
      createBuffer: (a) => ({
        size: a?.size,
        destroy() {},
        async mapAsync() {},
        getMappedRange: () => new ArrayBuffer(256),
        unmap() {},
      }),
      createRenderBundleEncoder: () => {
        const cmds = [];
        return {
          setPipeline(p) { cmds.push(['setPipeline', p]); },
          setBindGroup(i, bg, offs) { cmds.push(['setBindGroup', i, bg, offs]); },
          draw(...a) { cmds.push(['draw', a]); },
          drawIndexed(...a) { cmds.push(['drawIndexed', a]); },
          drawIndirect(...a) { cmds.push(['drawIndirect', a]); },
          finish: () => ({ _cmds: cmds }),
        };
      },
      createCommandEncoder: () => ({
        beginRenderPass: () => ({
          setPipeline() {},
          setBindGroup() {},
          setViewport() {},
          setScissorRect() {},
          draw() {},
          drawIndexed() {},
          drawIndirect() {},
          executeBundles(bundles) {
            if (!bundles) return;
            for (const b of bundles) {
              if (!b || !b._cmds) continue;
              for (const [op, a, c, d] of b._cmds) {
                if (op === 'setPipeline') this.setPipeline(a);
                else if (op === 'setBindGroup') this.setBindGroup(a, c, d);
                else if (op === 'draw') this.draw(...a);
                else if (op === 'drawIndexed') this.drawIndexed(...a);
                else if (op === 'drawIndirect') this.drawIndirect(...a);
              }
            }
          },
          end() {},
        }),
        beginComputePass: () => ({
          setPipeline() {},
          setBindGroup() {},
          dispatchWorkgroups() {},
          end() {},
        }),
        copyTextureToTexture() {},
        copyTextureToBuffer() {},
        finish: () => ({}),
      }),
      queue: {
        writeBuffer() {},
        writeTexture() {},
        copyExternalImageToTexture() {},
        submit() {
          if (loseBeforeFrame && triggerLost) {
            queueMicrotask(() => triggerLost('unknown'));
          }
        },
      },
    };
    createdDevices.push(dev);
    return dev;
  }

  const gpu = {
    getPreferredCanvasFormat: () => 'bgra8unorm',
    async requestAdapter() {
      requestAdapterCalls++;
      if (hangAdapter) return new Promise(() => {});
      if (adapterResult === 'null') return null;
      if (adapterResult === 'reject') throw new Error('adapter rejected');
      return {
        isFallbackAdapter,
        info: {
          vendor: 'mock',
          architecture: 'mock-arch',
          device: 'mock-gpu',
          description: 'Mock WebGPU',
          ...(infoIsFallbackAdapter ? { isFallbackAdapter: true } : {}),
          ...(adapterInfoExtra || {}),
        },
        limits: { ...defaultLimits, ...(adapterLimits || {}) },
        async requestDevice() {
          if (delayDevicePromise) {
            await delayDevicePromise;
            return makeDevice();
          }
          if (deviceResult === 'reject') throw new Error('device rejected');
          if (deviceResult === 'null') return null;
          return makeDevice();
        },
      };
    },
  };

  return {
    gpu,
    configureThrows,
    get requestAdapterCalls() { return requestAdapterCalls; },
    get createShaderModuleCalls() { return createShaderModuleCalls; },
    get totalDestroyCalls() { return totalDestroyCalls; },
    get destroyedDevices() { return destroyedDevices; },
    get createdDevices() { return createdDevices; },
    triggerLost: (reason = 'unknown') => { if (triggerLost) triggerLost(reason); },
  };
}

function createEnv({
  search = '?INVAR_WEB_BACKEND=webgpu',
  mockGpu = null,
  nullWebgpuContext = false,
  nullWebgl2 = false,
  gpuGetterThrows = false,
  companionMode = 'ok',
  hostScriptSrc = 'https://example.test/host.js',
  inlineWebgpuUrl = null,
  trackGpuAccess = false,
  probeScan = false,
  hostInstrument = null,
  wgpuInstrument = null,
  navigatorExtra = null,
  windowExtra = null,
  customGpuObj = null,
  wgpuConfigureLog = null,
  wgpuConfigureRejectP3 = false,
  glColorSpaceMode = 'none',
  rich2d = false,
  on2dContext = null,
  onWebgl2Context = null,
} = {}) {
  const scanCounts = { prescan: 0, scanRun: 0 };
  let activeWgpuSource = probeScan
    ? wgpuSource
      .replace(/function\s+prescanFrame\s*\([^)]*\)\s*\{/, '$& if (typeof window !== "undefined" && window.__scanCounts) window.__scanCounts.prescan++;')
      .replace(/function\s+scanBatchRun\s*\([^)]*\)\s*\{/, '$& if (typeof window !== "undefined" && window.__scanCounts) window.__scanCounts.scanRun++;')
    : wgpuSource;
  if (typeof wgpuInstrument === 'function') activeWgpuSource = wgpuInstrument(activeWgpuSource);
  const activeHostSource = typeof hostInstrument === 'function' ? hostInstrument(hostSource) : hostSource;
  const rafs = [];
  const events = [];
  const resizeObservers = [];
  const scriptRequests = [];
  let gpuAccessCount = 0;
  let now = 100;

  const makeEl = (tag = 'div', id = '') => {
    const el = {
      tag,
      id,
      className: '',
      style: { cssText: '' },
      attributes: id ? [{ name: 'id', value: id }] : [],
      children: [],
      parentNode: null,
      listeners: new Map(),
      setAttribute(k, v) {
        const s = String(v);
        if (k === 'id') this.id = s;
        if (k === 'class') this.className = s;
        const idx = this.attributes.findIndex((a) => a.name === k);
        if (idx >= 0) this.attributes[idx].value = s;
        else this.attributes.push({ name: k, value: s });
      },
      getAttribute(k) {
        const a = this.attributes.find((x) => x.name === k);
        return a ? a.value : null;
      },
      hasAttribute(k) { return this.attributes.some((x) => x.name === k); },
      removeAttribute(k) { this.attributes = this.attributes.filter((x) => x.name !== k); },
      appendChild(child) {
        child.parentNode = this;
        this.children.push(child);
        return child;
      },
      insertBefore(child, ref) {
        child.parentNode = this;
        const idx = ref ? this.children.indexOf(ref) : -1;
        if (idx >= 0) this.children.splice(idx, 0, child);
        else this.children.push(child);
        return child;
      },
      replaceChild(next, old) {
        const idx = this.children.indexOf(old);
        assert.ok(idx >= 0, 'replaceChild target must be in parent');
        old.parentNode = null;
        next.parentNode = this;
        this.children[idx] = next;
        return old;
      },
      remove() {
        if (!this.parentNode) return;
        const idx = this.parentNode.children.indexOf(this);
        if (idx >= 0) this.parentNode.children.splice(idx, 1);
        this.parentNode = null;
      },
      addEventListener(name, fn, opts) {
        const entry = { fn, aborted: false };
        if (opts && opts.signal) {
          if (opts.signal.aborted) return;
          opts.signal.addEventListener('abort', () => { entry.aborted = true; });
        }
        const list = this.listeners.get(name) || [];
        list.push(entry);
        this.listeners.set(name, list);
      },
      removeEventListener(name, fn) {
        const list = this.listeners.get(name);
        if (list) this.listeners.set(name, list.filter((e) => e.fn !== fn));
      },
      dispatch(name, ev = {}) {
        const list = this.listeners.get(name) || [];
        for (const entry of list) {
          if (!entry.aborted) entry.fn(ev);
        }
      },
    };
    return el;
  };

  function makeCanvas(id = '') {
    let lockedKind = null;
    const c = makeEl('canvas', id);
    c.width = 640;
    c.height = 400;
    c.setPointerCapture = () => {};
    c.getBoundingClientRect = () => ({ width: 320, height: 200, left: 0, top: 0 });
    c.getContext = (kind) => {
      // Simulate real browser canvas context lock-in!
      if (lockedKind && lockedKind !== kind) return null;
      if (kind === 'webgpu') {
        if (nullWebgpuContext || !mockGpu) return null;
        lockedKind = 'webgpu';
        return {
          configure(cfg) {
            if (wgpuConfigureLog) wgpuConfigureLog.push(cfg ? { ...cfg } : cfg);
            if (wgpuConfigureRejectP3 && cfg && cfg.colorSpace === 'display-p3') {
              throw new TypeError('display-p3 unsupported');
            }
            if (mockGpu.configureThrows) throw new Error('configure failed');
          },
          unconfigure() {},
          getCurrentTexture: () => ({ createView: () => ({}) }),
        };
      }
      if (kind === 'webgl2') {
        if (nullWebgl2) return null;
        lockedKind = 'webgl2';
        const base = makeGl(hostSource, false);
        const g = base.gl;
        let lost = false;
        g.isContextLost = () => lost;
        g._setLost = (v) => { lost = v; };
        g.getParameter = (p) => {
          if (p === g.MAX_TEXTURE_SIZE) return 8192;
          if (p === g.MAX_ARRAY_TEXTURE_LAYERS) return 256;
          return 'Mock WebGL2';
        };
        g.getExtension = () => null;
        if (glColorSpaceMode === 'supported' || glColorSpaceMode === 'readonly-srgb') {
          let dbcs = 'srgb';
          let upcs = 'srgb';
          const writes = [];
          g._colorSpaceWrites = writes;
          Object.defineProperty(g, 'drawingBufferColorSpace', {
            configurable: true,
            enumerable: true,
            get: () => dbcs,
            set: (v) => {
              writes.push({ prop: 'drawingBufferColorSpace', value: v });
              if (glColorSpaceMode === 'supported' && (v === 'srgb' || v === 'display-p3')) dbcs = v;
            },
          });
          Object.defineProperty(g, 'unpackColorSpace', {
            configurable: true,
            enumerable: true,
            get: () => upcs,
            set: (v) => {
              writes.push({ prop: 'unpackColorSpace', value: v });
              if (glColorSpaceMode === 'supported' && (v === 'srgb' || v === 'display-p3')) upcs = v;
            },
          });
        }
        if (onWebgl2Context) onWebgl2Context(g, c);
        return g;
      }
      if (kind === '2d') {
        if (on2dContext) {
          const custom = on2dContext(c);
          if (custom) return custom;
        }
        if (rich2d) {
          return {
            font: '', fillStyle: '', textBaseline: '',
            measureText: () => ({ width: 8, actualBoundingBoxLeft: 1, actualBoundingBoxRight: 7, actualBoundingBoxAscent: 11, actualBoundingBoxDescent: 3 }),
            clearRect() {}, fillText() {}, drawImage() {},
            getImageData: (_x, _y, w, h) => {
              const data = new Uint8ClampedArray(w * h * 4);
              data[3] = 255;
              return { data, width: w, height: h };
            },
          };
        }
        return {
          measureText: () => ({ width: 8 }),
          drawImage() {},
          getImageData: (_x, _y, w, h) => ({ data: new Uint8ClampedArray(w * h * 4) }),
        };
      }
      return null;
    };
    return c;
  }

  const body = makeEl('body');
  const underMarker = makeEl('div', 'under-marker');
  const initialCanvas = makeCanvas('c');
  initialCanvas.className = 'main-canvas';
  initialCanvas.style.cssText = 'position:fixed;inset:0;';
  initialCanvas.setAttribute('data-role', 'stage');
  const coverMarker = makeEl('div', 'cover-marker');
  body.appendChild(underMarker);
  body.appendChild(initialCanvas);
  body.appendChild(coverMarker);
  const ime = makeEl('textarea', 'ime');
  body.appendChild(ime);

  const head = makeEl('head');
  const origHeadAppend = head.appendChild.bind(head);
  let vmCtx = null;
  head.appendChild = (el) => {
    const res = origHeadAppend(el);
    if (el && el.tag === 'script') {
      scriptRequests.push(el.src || '');
      queueMicrotask(() => {
        if (companionMode === '404') {
          if (typeof el.onerror === 'function') el.onerror(new Error('404'));
        } else if (companionMode === 'abi-mismatch' || companionMode === 'abi-v1-stale') {
          if (vmCtx && vmCtx.__mbhost && vmCtx.__mbhost._registerWebGPUFactory) {
            vmCtx.__mbhost._registerWebGPUFactory(companionMode === 'abi-v1-stale' ? 1 : 999, () => ({}));
          }
          if (typeof el.onload === 'function') el.onload();
        } else if (companionMode === 'no-register') {
          if (typeof el.onload === 'function') el.onload();
        } else if (companionMode === 'factory-throws') {
          if (vmCtx && vmCtx.__mbhost && vmCtx.__mbhost._registerWebGPUFactory) {
            vmCtx.__mbhost._registerWebGPUFactory(4, () => { throw new Error('factory boom'); });
          }
          if (typeof el.onload === 'function') el.onload();
        } else if (companionMode === 'incomplete-factory') {
          if (vmCtx && vmCtx.__mbhost && vmCtx.__mbhost._registerWebGPUFactory) {
            vmCtx.__mbhost._registerWebGPUFactory(4, () => ({}));
          }
          if (typeof el.onload === 'function') el.onload();
        } else if (companionMode === 'hang') {
          // Never settles; exercises timeout path
        } else if (companionMode === 'ok') {
          if (vmCtx) vm.runInContext(activeWgpuSource, vmCtx, { filename: 'web/host_webgpu.js' });
          if (typeof el.onload === 'function') el.onload();
        }
      });
    }
    return res;
  };

  const document = {
    title: 'test',
    body,
    head,
    documentElement: makeEl('html'),
    currentScript: hostScriptSrc ? { src: hostScriptSrc } : null,
    createElement: (tag) => (tag === 'canvas' ? makeCanvas() : makeEl(tag)),
    getElementById: (id) => body.children.find((el) => el.id === id) || null,
    addEventListener() {},
  };

  class MockResizeObserver {
    constructor(cb) {
      this.cb = cb;
      this.observed = [];
      this.disconnected = false;
      resizeObservers.push(this);
    }
    observe(el) { this.observed.push(el); }
    disconnect() { this.disconnected = true; }
  }

  const win = {
    ...makeEl('window'),
    document,
    navigator: {
      platform: 'MacIntel',
      webdriver: false,
      ...(navigatorExtra || {}),
      ...(customGpuObj ? { gpu: customGpuObj } : (mockGpu ? { gpu: mockGpu.gpu } : {})),
    },
    location: { search, href: `https://example.test/${search}` },
    URL,
    URLSearchParams,
    Intl,
    Blob,
    AbortController,
    CustomEvent: class CustomEvent {
      constructor(type, init = {}) { this.type = type; this.detail = init.detail; }
    },
    ResizeObserver: MockResizeObserver,
    devicePixelRatio: 2,
    performance: { now: () => now },
    queueMicrotask,
    setTimeout,
    clearTimeout,
    requestAnimationFrame(fn) { rafs.push(fn); return rafs.length; },
    cancelAnimationFrame() {},
    getComputedStyle: () => ({ backgroundColor: '#ffffff' }),
    dispatchEvent(ev) { events.push(ev); return true; },
    ...(windowExtra || {}),
  };
  if (gpuGetterThrows) {
    Object.defineProperty(win.navigator, 'gpu', {
      get() { gpuAccessCount++; throw new Error('blocked'); },
      configurable: true,
    });
  } else if (trackGpuAccess) {
    const gpuVal = mockGpu ? mockGpu.gpu : undefined;
    Object.defineProperty(win.navigator, 'gpu', {
      get() { gpuAccessCount++; return gpuVal; },
      configurable: true,
    });
  }
  win.window = win;
  if (probeScan) win.__scanCounts = scanCounts;
  if (inlineWebgpuUrl !== null) {
    win.__invarWebgpuUrl = inlineWebgpuUrl;
  }

  vmCtx = vm.createContext(win);
  if (companionMode === 'preload') {
    vm.runInContext(activeWgpuSource, vmCtx, { filename: 'web/host_webgpu.js' });
  }
  vm.runInContext(activeHostSource, vmCtx, { filename: 'web/host.js' });
  document.currentScript = null;
  return {
    H: win.__mbhost,
    win,
    body,
    initialCanvas,
    document,
    rafs,
    events,
    scanCounts,
    resizeObservers,
    scriptRequests,
    getGpuAccessCount: () => gpuAccessCount,
    currentCanvas: () => document.getElementById('c'),
    countCanvasesById: (id) => body.children.filter((el) => el.id === id).length,
    canvasIndex: () => body.children.indexOf(document.getElementById('c')),
    underIndex: () => body.children.indexOf(underMarker),
    coverIndex: () => body.children.indexOf(coverMarker),
  };
}

// A window for `env`'s `window.open` to give, its display frames run by `requestAnimationFrame`.
function makePopupWin(env, requestAnimationFrame = (fn) => env.win.requestAnimationFrame(fn)) {
  const pBody = {
    tagName: 'BODY', children: [], style: { cssText: '' },
    appendChild(ch) { this.children.push(ch); ch.parentNode = this; return ch; },
    insertBefore(ch, ref) {
      const i = this.children.indexOf(ref);
      if (i < 0) this.children.push(ch); else this.children.splice(i, 0, ch);
      ch.parentNode = this; return ch;
    },
    removeChild(ch) { const i = this.children.indexOf(ch); if (i >= 0) this.children.splice(i, 1); ch.parentNode = null; },
    replaceChild(next, old) {
      const i = this.children.indexOf(old);
      if (i >= 0) { old.parentNode = null; next.parentNode = this; this.children[i] = next; }
      return old;
    },
  };
  const pDoc = {
    title: '', body: pBody, head: { appendChild() {}, style: {} },
    documentElement: { style: {} },
    createElement: (tag) => env.document.createElement(tag),
    getElementById: (id) => pBody.children.find((el) => el.id === id) || null,
    addEventListener() {},
  };
  const pw = {
    document: pDoc, closed: false, devicePixelRatio: 2,
    innerWidth: 320, innerHeight: 200,
    addEventListener() {}, removeEventListener() {},
    requestAnimationFrame,
    cancelAnimationFrame() {},
    focus() {},
    close() { this.closed = true; },
  };
  return pw;
}

function drawOneRect(H) {
  const b = inst(10, 10, 60, 40, 0);
  b[8] = 0.2; b[9] = 0.5; b[10] = 0.9; b[11] = 1;
  return H.present(b, 1, 1, 1, 1);
}

test('F1: missing navigator.gpu falls back to WebGL2 without replacing #c', async () => {
  const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: null });
  let frameCalls = 0;
  env.H.run('f1', () => { frameCalls++; drawOneRect(env.H); }, () => {}, () => {}, () => {}, () => {});
  const ready = await env.H.ready;
  await flushMicrotasks();
  assert.equal(ready.backend, 'webgl2');
  assert.equal(ready.fallbackReason, 'wgpu-unsupported');
  assert.equal(env.H.backendKind(), 'webgl2');
  assert.equal(env.currentCanvas(), env.initialCanvas, 'must reuse original #c');
  assert.equal(env.rafs.length, 1);
  env.rafs.shift()(16);
  assert.equal(frameCalls, 1);
});

test('F2: null adapter, rejected adapter, rejected device, and timeout + late device destroy', async () => {
  // F2a: null adapter (tries high-performance then {})
  {
    const gpu = makeMockGpu({ adapterResult: 'null' });
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    env.H.run('f2-null', () => {}, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    assert.equal(ready.backend, 'webgl2');
    assert.equal(ready.fallbackReason, 'wgpu-no-adapter');
    assert.equal(gpu.requestAdapterCalls, 2);
    assert.equal(env.currentCanvas(), env.initialCanvas);
  }
  // F2b: requestAdapter rejects
  {
    const gpu = makeMockGpu({ adapterResult: 'reject' });
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    env.H.run('f2-rej', () => {}, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    assert.equal(ready.backend, 'webgl2');
    assert.equal(ready.fallbackReason, 'wgpu-adapter-error');
    assert.equal(env.currentCanvas(), env.initialCanvas);
  }
  // F2c: requestDevice rejects
  {
    const gpu = makeMockGpu({ deviceResult: 'reject' });
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    env.H.run('f2-dev-rej', () => {}, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    assert.equal(ready.backend, 'webgl2');
    assert.equal(ready.fallbackReason, 'wgpu-device-error');
    assert.equal(env.currentCanvas(), env.initialCanvas);
  }
  // F2d: timeout + late-arriving device is immediately destroyed
  {
    let releaseLate;
    const latePromise = new Promise((r) => { releaseLate = r; });
    const gpu = makeMockGpu({ delayDevicePromise: latePromise });
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu&INVAR_WEBGPU_TIMEOUT_MS=20', mockGpu: gpu });
    env.H.run('f2-timeout', () => {}, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    assert.equal(ready.backend, 'webgl2');
    assert.equal(ready.fallbackReason, 'wgpu-timeout');
    assert.equal(env.currentCanvas(), env.initialCanvas);
    releaseLate();
    await flushMicrotasks(12);
    assert.equal(gpu.destroyedDevices.length, 1, 'late-arriving device after timeout must be destroyed');
  }
});

test('F3a: insufficient limits and WGSL compile error fall back without replacing #c', async () => {
  {
    const gpu = makeMockGpu({ adapterLimits: { maxTextureDimension2D: 2048 } });
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    env.H.run('f3a-lim', () => {}, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    assert.equal(ready.backend, 'webgl2');
    assert.equal(ready.fallbackReason, 'wgpu-limits-insufficient');
    assert.equal(env.currentCanvas(), env.initialCanvas);
  }
  {
    const gpu = makeMockGpu({ shaderCompileError: true });
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    env.H.run('f3a-wgsl', () => {}, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    assert.equal(ready.backend, 'webgl2');
    assert.equal(ready.fallbackReason, 'wgpu-shader-compile-error');
    assert.equal(gpu.destroyedDevices.length, 1);
    assert.equal(env.currentCanvas(), env.initialCanvas);
  }
});

test('F3b: null webgpu context reuses #c; configure/scope/pre-frame-lost replaces #c; dual-backend stops cleanly', async () => {
  // getContext('webgpu') === null -> reuse #c
  {
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu, nullWebgpuContext: true });
    env.H.run('f3b-null-ctx', () => {}, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    assert.equal(ready.backend, 'webgl2');
    assert.equal(ready.fallbackReason, 'wgpu-no-context');
    assert.equal(env.currentCanvas(), env.initialCanvas);
  }
  // configure throws after getContext('webgpu') locked #c -> MUST replace #c in place
  {
    const gpu = makeMockGpu({ configureThrows: true });
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    env.H.run('f3b-cfg', () => {}, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    assert.equal(ready.backend, 'webgl2');
    assert.equal(ready.fallbackReason, 'wgpu-configure-error');
    const cur = env.currentCanvas();
    assert.notEqual(cur, env.initialCanvas, 'locked canvas must be replaced');
    assert.equal(env.countCanvasesById('c'), 1, 'zero duplicate #c');
    assert.ok(env.underIndex() < env.canvasIndex() && env.canvasIndex() < env.coverIndex(), 'DOM z-order preserved');
    assert.equal(cur.className, 'main-canvas');
    assert.equal(cur.getAttribute('data-role'), 'stage');
    assert.equal(env.resizeObservers[0].disconnected, true, 'old ResizeObserver must be disconnected');
    assert.equal(env.resizeObservers.at(-1).observed[0], cur, 'new ResizeObserver must observe replacement canvas');
  }
  // async validation error scope -> MUST replace #c
  {
    const gpu = makeMockGpu({ scopeValidationError: 'mock validation failure' });
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    env.H.run('f3b-scope', () => {}, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    assert.equal(ready.backend, 'webgl2');
    assert.match(ready.fallbackReason, /^wgpu-init-scope-error:/);
    assert.notEqual(env.currentCanvas(), env.initialCanvas);
  }
  // device.lost before Frame 1 -> MUST replace #c
  {
    const gpu = makeMockGpu({ loseBeforeFrame: true });
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    env.H.run('f3b-lost-pre', () => {}, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    assert.equal(ready.backend, 'webgl2');
    assert.match(ready.fallbackReason, /^wgpu-lost-before-frame:/);
    assert.notEqual(env.currentCanvas(), env.initialCanvas);
  }
  // Dual-backend failure (WebGPU + WebGL2 both unavailable) -> invar:fatal + stop, no loop
  {
    const gpu = makeMockGpu({ configureThrows: true });
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu, nullWebgl2: true });
    env.H.run('f3b-dual-fail', () => {}, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    assert.equal(ready.backend, 'none');
    assert.equal(env.H.backendKind(), 'none');
    assert.equal(env.H.stopped(), true);
    assert.ok(env.events.some((e) => e.type === 'invar:fatal'), 'must dispatch invar:fatal');
  }
});

test('F4: runtime device.lost replaces #c, recovers resources, rebinds input, ignores destroyed, and never loops back to WebGPU', async () => {
  const gpu = makeMockGpu();
  const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
  const outsideEvents = [];
  const resetSnapshots = [];
  const pointerEvents = [];
  env.H.setOutside((kind, id, state) => {
    outsideEvents.push({ kind, id, state });
    if (kind === 22) resetSnapshots.push({ backend: env.H.backendKind(), layerSupported: env.H.layerSupported() });
  });
  env.H.run(
    'f4',
    () => drawOneRect(env.H),
    (kind, x, y, btn) => pointerEvents.push({ kind, x, y, btn }),
    () => {},
    () => {},
    () => {},
  );
  const ready = await env.H.ready;
  await flushMicrotasks(12);
  assert.equal(ready.backend, 'webgpu');
  assert.equal(env.H.backendKind(), 'webgpu');
  assert.equal(env.H.atlasPages(false, 2), true);
  assert.equal(env.H.atlasPagesNow(false), 2);

  // Present first frame on WebGPU and await first-frame error-scope confirmation
  while (env.rafs.length > 0) env.rafs.shift()(16);
  await flushMicrotasks(12);
  assert.equal(env.H.isShaderWaiting(), false);

  const adapterCallsBeforeLoss = gpu.requestAdapterCalls;
  const oldCanvas = env.currentCanvas();

  // Inject runtime device loss (reason: 'unknown')
  gpu.triggerLost('unknown');
  await flushMicrotasks(12);

  assert.equal(env.H.backendKind(), 'webgl2');
  assert.equal(env.H.backendInfo().fallbackReason, 'wgpu-device-lost:unknown');
  const newCanvas = env.currentCanvas();
  assert.notEqual(newCanvas, oldCanvas, 'must replace #c on runtime device loss');
  assert.equal(env.countCanvasesById('c'), 1);
  assert.equal(env.H.atlasPagesNow(false), 1, 'atlas pages reset to 1');
  assert.equal(outsideEvents.filter((e) => e.kind === 22).length, 1, 'OUTSIDE_GPU_RESET emitted once');
  assert.deepEqual(resetSnapshots, [{ backend: 'webgl2', layerSupported: 1 }], 'OUTSIDE_GPU_RESET must observe live webgl2 backend');
  assert.ok(env.events.some((e) => e.type === 'invar:backend' && e.detail.backend === 'webgl2'));

  // Old canvas listeners are dead; new canvas receives pointer events
  oldCanvas.dispatch('pointermove', { clientX: 50, clientY: 50, pointerType: 'mouse', button: 0 });
  assert.equal(pointerEvents.length, 0, 'aborted old canvas must not deliver input');
  newCanvas.dispatch('pointermove', { clientX: 60, clientY: 70, pointerType: 'mouse', button: 0 });
  assert.equal(pointerEvents.length, 1, 'replacement canvas must deliver input');

  // Subsequent WebGL2 context lost/restored must stay on WebGL2 and never re-probe WebGPU
  newCanvas.dispatch('webglcontextlost', { preventDefault() {} });
  newCanvas.dispatch('webglcontextrestored', {});
  await flushMicrotasks();
  assert.equal(env.H.backendKind(), 'webgl2');
  assert.equal(gpu.requestAdapterCalls, adapterCallsBeforeLoss, 'must never re-probe WebGPU after fallback');
});

test('coalesced touch moves close once per batch and leave no stale pointers on fallback', async () => {
  const gpu = makeMockGpu();
  const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
  const events = [];
  env.H.run('touch-batch', () => drawOneRect(env.H),
    (kind, x, y, id) => events.push([kind, x, y, id, env.H.eventTime()]),
    () => {}, () => {}, () => {});
  await env.H.ready;
  await flushMicrotasks(12);
  const touch = (type, pointerId, timeStamp, samples) => env.currentCanvas().dispatch(type, {
    pointerType: 'touch', pointerId, timeStamp, clientX: 10, clientY: 12, preventDefault() {},
    ...(samples && { getCoalescedEvents: () => samples }),
  });
  touch('pointerdown', 8, 1);
  touch('pointerdown', 9, 2);
  touch('pointermove', 9, 6, [
    { clientX: 15, clientY: 16, timeStamp: 3 },
    { clientX: 17, clientY: 18, timeStamp: 4 },
    { clientX: 19, clientY: 20, timeStamp: 5 },
  ]);
  assert.deepEqual(events.splice(0), [
    [10, 10, 12, 8, 1], [10, 10, 12, 9, 2],
    [14, 15, 16, 9, 3], [14, 17, 18, 9, 4], [11, 19, 20, 9, 5],
  ]);
  touch('pointercancel', 9, 7);
  touch('pointermove', 8, 8, [{ clientX: 21, clientY: 22, timeStamp: 0 }]);
  touch('pointermove', 8, 9, []);
  touch('pointermove', 8, 10);
  touch('pointerup', 8, 11);
  assert.equal(env.H.eventTime(), -1);
  gpu.triggerLost('unknown');
  await flushMicrotasks(12);
  assert.equal(env.H.backendKind(), 'webgl2');
  assert.deepEqual(events, [
    [13, 10, 12, 9, 7], [11, 21, 22, 8, 8], [11, 10, 12, 8, 9],
    [11, 10, 12, 8, 10], [12, 10, 12, 8, 11],
  ], 'fallback must not cancel either finished pointer again');
  env.H.stop();
});

test('F4b: intentional device.destroy() on H.stop() (reason: destroyed) does NOT trigger WebGL2 fallback', async () => {
  const gpu = makeMockGpu();
  const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
  env.H.run('f4-stop', () => drawOneRect(env.H), () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  await flushMicrotasks(12);
  assert.equal(env.H.backendKind(), 'webgpu');
  env.H.stop();
  await flushMicrotasks(12);
  assert.equal(env.H.backendKind(), 'webgpu', 'H.stop() must not trigger fallback');
  assert.equal(env.currentCanvas(), env.initialCanvas);
});

test('F5: ?INVAR_WEB_BACKEND=webgl2 makes 0 requestAdapter calls, early queries are safe, and bridge waits for addOnFirstPresented', async () => {
  const gpu = makeMockGpu();
  const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgl2', mockGpu: gpu });
  // Early synchronous queries before H.run
  assert.equal(env.H.backendKind(), 'pending');
  assert.equal(env.H.layerSupported(), 0);
  assert.equal(env.H.atlasSize(false), 2048);
  assert.ok(env.H.atlasPagesMost(false) >= 2);
  assert.equal(env.H.isShaderWaiting(), false);
  assert.equal(gpu.requestAdapterCalls, 0);

  env.H.run('f5-wgl2', () => drawOneRect(env.H), () => {}, () => {}, () => {}, () => {});
  assert.equal(env.H.backendKind(), 'webgl2');
  assert.equal(gpu.requestAdapterCalls, 0);

  // Verify real pion_host_bridge.mjs defers onFirstFrame across lost GL context until restored present
  let gl0 = null;
  const origGetCtx = env.initialCanvas.getContext.bind(env.initialCanvas);
  const bridgeEnv = createEnv({ search: '?INVAR_WEB_BACKEND=webgl2', mockGpu: gpu });
  const bOrig = bridgeEnv.initialCanvas.getContext.bind(bridgeEnv.initialCanvas);
  bridgeEnv.initialCanvas.getContext = (k, ...rest) => {
    const r = bOrig(k, ...rest);
    if (k === 'webgl2') gl0 = r;
    return r;
  };
  const prevGlobalHost = globalThis.__mbhost;
  globalThis.__mbhost = bridgeEnv.H;
  try {
    let firstFrameCount = 0;
    const exp = { web_frame() { drawOneRect(bridgeEnv.H); } };
    const rt = {
      getMemory: () => ({ buffer: new ArrayBuffer(1024) }),
      getExports: () => exp,
      readUtf8: () => 'bridge-test',
      imports: { pion_rt: {} },
    };
    const { bridge } = attachHostBridge(rt, { onFirstFrame: () => { firstFrameCount++; } });
    bridge.mb_web_run(0n, 0n);
    await flushMicrotasks(8);
    gl0._setLost(true);
    bridgeEnv.initialCanvas.dispatch('webglcontextlost', { preventDefault() {} });
    bridgeEnv.rafs.shift()(16);
    assert.equal(firstFrameCount, 0, 'lost context frame must not fire onFirstFrame');
    gl0._setLost(false);
    bridgeEnv.initialCanvas.dispatch('webglcontextrestored', {});
    await flushMicrotasks(8);
    bridgeEnv.rafs.shift()(32);
    assert.equal(firstFrameCount, 1, 'restored first present must fire onFirstFrame once');
    bridgeEnv.H.requestFrame();
    bridgeEnv.rafs.shift()(48);
    assert.equal(firstFrameCount, 1, 'subsequent frames must not re-fire onFirstFrame');
    bridgeEnv.H.stop();
  } finally {
    globalThis.__mbhost = prevGlobalHost;
  }
});

test('P0-1/P1-4: pipeline rejection, warmup loss, setup throw, and sync renderInit preemption', async () => {
  // Pipeline rejection triggers fallback to WebGL2 cleanly
  {
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    await flushMicrotasks(8);
    gpu.createdDevices[0].createRenderPipelineAsync = async () => { throw new Error('pipe-reject'); };
    let presented = 0;
    env.H.addOnFirstPresented(() => presented++);
    env.H.run('pipe-rej', () => drawOneRect(env.H), () => {}, () => {}, () => {}, () => {});
    await flushMicrotasks(16);
    while (env.rafs.length > 0) env.rafs.shift()(16);
    await flushMicrotasks(16);
    while (env.rafs.length > 0) env.rafs.shift()(32);
    await flushMicrotasks(8);
    assert.equal(env.H.backendKind(), 'webgl2');
    assert.match(env.H.backendInfo().fallbackReason, /^wgpu-pipeline-error:/);
    assert.equal(presented, 1);
    env.H.stop();
  }
  // gpuWaits: null before anything draws; on WebGPU, the pipelines compiling and started
  {
    const gpu = makeMockGpu();
    let release;
    const gate = new Promise((r) => { release = r; });
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: { ...gpu, requestAdapter: async (...a) => {
      const adapter = await gpu.requestAdapter(...a);
      const request = adapter.requestDevice.bind(adapter);
      adapter.requestDevice = async (...d) => {
        const dev = await request(...d);
        dev.createRenderPipelineAsync = async () => { await gate; return {}; };
        return dev;
      };
      return adapter;
    } } });
    assert.equal(env.H.gpuWaits(), null);
    await flushMicrotasks(8);
    const initP = env.H.renderInitAsync(64, 32, 1);
    await flushMicrotasks(8);
    release();
    assert.equal((await initP).backend, 'webgpu');
    await flushMicrotasks(8);
    const [kind, calls, , compiling, started] = env.H.gpuWaits();
    assert.deepEqual([kind, compiling], [2, 0]);
    assert.ok(started > 0, 'the pipelines it warmed');
    gpu.createdDevices[0].createRenderPipeline({});
    assert.deepEqual([env.H.gpuWaits()[1], env.H.gpuWaits()[4]], [calls + 1, started + 1], 'one made on the spot');
    gpu.createdDevices[0].createComputePipelineAsync({});
    assert.equal(env.H.gpuWaits()[3], 1, 'compiling until it is made');
    await flushMicrotasks(8);
    assert.equal(env.H.gpuWaits()[3], 0);
    env.H.stop();
  }
  // Device lost while warming pipelines resolves renderInitAsync instead of hanging
  {
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    await flushMicrotasks(8);
    let release;
    const gate = new Promise((r) => { release = r; });
    gpu.createdDevices[0].createRenderPipelineAsync = () => gate;
    const initP = env.H.renderInitAsync(64, 32, 1);
    await flushMicrotasks(8);
    gpu.triggerLost('unknown');
    await flushMicrotasks(8);
    release({});
    const res = await initP;
    assert.equal(res.backend, 'webgl2');
    assert.equal(env.H.backendKind(), 'webgl2');
    env.H.stop();
  }
  // createSampler throws inside createWebGPUBackend -> falls back cleanly, H.ready settles
  {
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    await flushMicrotasks(8);
    gpu.createdDevices[0].createSampler = () => { throw new Error('sampler-boom'); };
    env.H.run('setup-throw', () => drawOneRect(env.H), () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    assert.equal(ready.backend, 'webgl2');
    assert.equal(env.H.backendKind(), 'webgl2');
    env.H.stop();
  }
  // Sync renderInit preempts in-flight renderInitAsync after canvas was locked
  {
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    await flushMicrotasks(8);
    let releaseScope;
    const scopeGate = new Promise((r) => { releaseScope = r; });
    gpu.createdDevices[0].popErrorScope = async () => { await scopeGate; return null; };
    const asyncP = env.H.renderInitAsync(64, 32, 1);
    await flushMicrotasks(8);
    env.H.renderInit(32, 32, 1);
    assert.equal(env.H.backendKind(), 'webgl2');
    assert.notEqual(env.currentCanvas(), env.initialCanvas, 'preempting locked canvas must replace #c');
    releaseScope();
    const res = await asyncP;
    assert.equal(res.backend, 'webgl2');
    assert.equal(gpu.createdDevices[0].destroyed, true);
    env.H.stop();
  }
});

test('P0-2/P1-5/P1-9: oversized canvas, instance limit, self-aliasing layer, and unsupported optical kinds', async () => {
  const gpu = makeMockGpu({ deviceLimits: { maxStorageBufferBindingSize: 65536, maxTextureDimension2D: 4096 } });
  const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
  await env.H.renderInitAsync(64, 32, 1);
  assert.equal(env.H.backendKind(), 'webgpu');

  // Layer oversized, self-aliasing, instance limit, unsupported kind all return 0 without breaking valid layer
  const validRect = inst(0, 0, 16, 16, 0);
  validRect[8] = 1; validRect[11] = 1;
  assert.equal(env.H.layerRender(5, 16, 16, 1, validRect, 1), 1);
  assert.equal(env.H.layerRender(5, 8192, 16, 1, validRect, 1), 0, 'oversized layer rejected');
  const selfRef = inst(0, 0, 16, 16, 4);
  selfRef[20] = 12582912 + 5;
  assert.equal(env.H.layerRender(5, 16, 16, 1, selfRef, 1), 0, 'self-sampling layer rejected');
  const bigBuf = new Float64Array(300 * 64);
  assert.equal(env.H.layerRender(5, 16, 16, 1, bigBuf, 300), 0, 'over-limit layer rejected');
  for (const k of [5, 6, 8, 14, 15]) {
    assert.equal(env.H.layerRender(5, 16, 16, 1, inst(0, 0, 16, 16, k), 1), 1, `optical kind ${k} supported in layer`);
  }
  assert.equal(env.H.layerRender(5, 16, 16, 1, inst(0, 0, 16, 16, 99), 1), 0, 'unknown future kind 99 rejected in layer');

  // Unknown future kind on main present triggers fallback to WebGL2 instead of silent drop
  env.H.present(inst(0, 0, 32, 32, 99), 1, 1, 1, 1);
  assert.equal(env.H.backendKind(), 'webgl2');
  assert.equal(env.H.backendInfo().fallbackReason, 'wgpu-unsupported-kind:99');
  env.H.stop();

  // Dynamic oversized canvas on main present triggers fallback (never fires premature WebGPU first present)
  const gpu2 = makeMockGpu({ deviceLimits: { maxTextureDimension2D: 4096 } });
  const env2 = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu2 });
  const firstBackends = [];
  env2.H.addOnFirstPresented(() => firstBackends.push(env2.H.backendKind()));
  await env2.H.renderInitAsync(64, 32, 1);
  env2.currentCanvas().width = 9000;
  drawOneRect(env2.H);
  await flushMicrotasks(8);
  assert.equal(env2.H.backendKind(), 'webgl2');
  assert.ok(!firstBackends.includes('webgpu'), 'invalid oversized WebGPU frame must never fire onFirstPresented');
  env2.H.stop();
});

test('P1-6/P1-7/P1-8: pending input/image/popup gating, multi-touch cancel, destroyed without stop, shot_at & refFrame', async () => {
  // Pending keyboard & early MBRAWPRE image & refFrame
  {
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    const raw = new Uint8Array([77, 66, 82, 65, 87, 80, 82, 69, 1, 0, 0, 0, 1, 0, 0, 0, 40, 50, 70, 255]);
    const id = env.H.imageLoadBytes(raw, 0);
    const keys = [];
    let pendingOpenCalls = 0;
    env.win.open = () => { pendingOpenCalls++; return null; };
    env.H.run('early', () => drawOneRect(env.H), () => {}, () => {}, (...a) => keys.push(a), () => {});
    env.win.dispatch('keydown', { code: 'ArrowLeft', key: 'ArrowLeft', preventDefault() {} });
    assert.equal(keys.length, 0, 'keyboard must be gated while pending');
    assert.equal(env.H.windows(1, 0, '{}'), 0, 'popup open must be gated while pending');
    assert.equal(pendingOpenCalls, 0, 'window.open must not be invoked while pending');
    await env.H.ready;
    await flushMicrotasks(12);
    assert.equal(env.H.imageInfo(id, new Int32Array(4)), 1, 'early MBRAWPRE image must succeed after ready');
    assert.equal(env.H.refFrame('snap'), true);
    assert.doesNotThrow(() => drawOneRect(env.H), 'refFrame on WebGPU must not throw synchronously');
    // Destroyed without H.stop() must NOT trigger fallback
    gpu.triggerLost('destroyed');
    await flushMicrotasks(8);
    assert.equal(env.H.backendKind(), 'webgpu');
    env.H.stop();
  }
  // Multi-touch pointerId cancel on F4
  {
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    const ptrs = [];
    env.H.run('touch-f4', () => drawOneRect(env.H), (...a) => ptrs.push(a), () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(12);
    for (const pid of [8, 9]) {
      env.currentCanvas().dispatch('pointerdown', { pointerId: pid, pointerType: 'touch', preventDefault() {}, clientX: 10, clientY: 12 });
    }
    gpu.triggerLost('unknown');
    await flushMicrotasks(12);
    const cancels = ptrs.filter((p) => p[0] === 13).map((p) => p[3]).sort((a, b) => a - b);
    assert.deepEqual(cancels, [8, 9], 'must cancel each active touch pointerId individually');
    env.H.stop();
  }
  // shot_at=0 does not finalize while pipelines are pending
  {
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu&shot_at=0', mockGpu: gpu });
    await flushMicrotasks(8);
    gpu.createdDevices[0].createRenderPipelineAsync = () => new Promise(() => {});
    env.H.run('shot-wait', () => drawOneRect(env.H), () => {}, () => {}, () => {}, () => {});
    await flushMicrotasks(12);
    if (env.rafs.length > 0) env.rafs.shift()(16);
    assert.equal(env.win.__shot, undefined, 'shot_at must not settle while pipelines are pending');
    env.H.stop();
  }
});

test('R2 P1-B/P1-C/P2-1/P2-2: single-flight init, hanging requestDevice preemption, scope reject, unused prewarm failure, zero navigator.gpu getter touch', async () => {
  // P1-B1: hanging requestDevice preempted by sync renderInit settles renderInitAsync immediately
  {
    const never = new Promise(() => {});
    const gpu = makeMockGpu({ delayDevicePromise: never });
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu&INVAR_WEBGPU_TIMEOUT_MS=5000', mockGpu: gpu });
    const asyncP = env.H.renderInitAsync(64, 32, 1);
    await flushMicrotasks(4);
    env.H.renderInit(32, 32, 1);
    const res = await asyncP;
    assert.equal(res.backend, 'webgl2');
    assert.equal(env.H.backendKind(), 'webgl2');
    env.H.stop();
  }
  // P1-B2: concurrent double renderInitAsync shares single-flight init without destroying active device
  {
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    const [r1, r2] = await Promise.all([env.H.renderInitAsync(64, 32, 1), env.H.renderInitAsync(64, 32, 1)]);
    assert.equal(r1.backend, 'webgpu');
    assert.equal(r2.backend, 'webgpu');
    assert.equal(env.H.backendKind(), 'webgpu');
    assert.equal(gpu.destroyedDevices.length, 0);
    env.H.stop();
  }
  // P1-B3: H.stop() during warmup returns { backend: 'none', fallbackReason: 'stopped' }
  {
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    await flushMicrotasks(8);
    gpu.createdDevices[0].createRenderPipelineAsync = () => new Promise(() => {});
    const initP = env.H.renderInitAsync(64, 32, 1);
    await flushMicrotasks(8);
    env.H.stop();
    const res = await initP;
    assert.equal(res.backend, 'none');
    assert.equal(res.fallbackReason, 'stopped');
  }
  // P1-C: popErrorScope rejection on Frame 1 falls back to WebGL2 instead of hanging
  {
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    await flushMicrotasks(8);
    let pops = 0;
    const dev = gpu.createdDevices[0];
    const origPop = dev.popErrorScope.bind(dev);
    dev.popErrorScope = async () => {
      pops++;
      if (pops > 6) throw new Error('scope-rejected');
      return origPop();
    };
    env.H.run('scope-rej', () => drawOneRect(env.H), () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(12);
    while (env.rafs.length > 0) env.rafs.shift()(16);
    await flushMicrotasks(12);
    assert.equal(env.H.backendKind(), 'webgl2');
    assert.equal(env.H.backendInfo().fallbackReason, 'wgpu-scope-rejected');
    env.H.stop();
  }
  // P2-1: background prewarm failure on unused kind 18 does NOT kill active kind 0 WebGPU frame
  {
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    await flushMicrotasks(8);
    gpu.createdDevices[0].createRenderPipelineAsync = async (desc) => {
      if (desc && desc.fragment && desc.fragment.constants && desc.fragment.constants.ONE_KIND === 18) {
        throw new Error('unused-kind18-fail');
      }
      return {};
    };
    env.H.run('unused-prewarm', () => drawOneRect(env.H), () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(16);
    while (env.rafs.length > 0) env.rafs.shift()(16);
    await flushMicrotasks(12);
    assert.equal(env.H.backendKind(), 'webgpu', 'unused background prewarm failure must not trigger fallback');
    env.H.stop();
  }
  // Explicit webgl2 and mobile auto-fallback make 0 reads of navigator.gpu getter
  for (const [search, navigatorExtra] of [
    ['?INVAR_WEB_BACKEND=webgl2', null],
    ['', { platform: 'iPhone', userAgent: 'Mozilla/5.0 (iPhone; CPU iPhone OS 18_0 like Mac OS X) AppleWebKit/605.1.15' }],
  ]) {
    let gpuGetterReads = 0;
    const env = createEnv({ search, mockGpu: null, navigatorExtra });
    Object.defineProperty(env.win.navigator, 'gpu', {
      configurable: true,
      get() { gpuGetterReads++; return undefined; },
    });
    env.H.run('no-gpu-touch', () => drawOneRect(env.H), () => {}, () => {}, () => {}, () => {});
    assert.equal(gpuGetterReads, 0, `search="${search}" must not read navigator.gpu getter`);
    env.H.stop();
  }
});

test('R3 P0: per-job pipeline timeout (retry hang falls back, unused kind 18 hang stays webgpu, offline kind 0 reject falls back)', async () => {
  // 1. kind 0 prewarm reject + on-demand retry hang -> per-job timeout falls back to WebGL2
  {
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu&INVAR_WEBGPU_TIMEOUT_MS=30', mockGpu: gpu });
    await flushMicrotasks(8);
    let k0Calls = 0;
    gpu.createdDevices[0].createRenderPipelineAsync = async (desc) => {
      const k = desc && desc.fragment && desc.fragment.constants ? desc.fragment.constants.ONE_KIND : -1;
      const fsEp = desc && desc.fragment ? desc.fragment.entryPoint : '';
      const fmt = desc && desc.fragment && desc.fragment.targets && desc.fragment.targets[0] ? desc.fragment.targets[0].format : '';
      if (fsEp === 'fs_rect') throw new Error('prewarm-fast-rect-reject');
      if (k === 0 && fmt === 'bgra8unorm') {
        k0Calls++;
        if (k0Calls === 1) throw new Error('prewarm-k0-reject');
        return new Promise(() => {}); // hang on retry
      }
      return {};
    };
    let presented = 0;
    env.H.addOnFirstPresented(() => presented++);
    env.H.run('k0-retry-hang', () => drawOneRect(env.H), () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(12);
    while (env.rafs.length > 0) env.rafs.shift()(16);
    await new Promise((r) => setTimeout(r, 60));
    while (env.rafs.length > 0) env.rafs.shift()(32);
    await flushMicrotasks(8);
    assert.equal(env.H.backendKind(), 'webgl2');
    assert.match(env.H.backendInfo().fallbackReason, /^wgpu-pipeline-timeout:0:/);
    assert.equal(presented, 1);
    env.H.stop();
  }
  // 2. Reverse control: unused kind 18 hangs forever -> times out its own slot WITHOUT falling back active kind 0
  {
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu&INVAR_WEBGPU_TIMEOUT_MS=30', mockGpu: gpu });
    await flushMicrotasks(8);
    gpu.createdDevices[0].createRenderPipelineAsync = async (desc) => {
      const k = desc && desc.fragment && desc.fragment.constants ? desc.fragment.constants.ONE_KIND : -1;
      if (k === 18) return new Promise(() => {});
      return {};
    };
    let presented = 0;
    env.H.addOnFirstPresented(() => presented++);
    env.H.run('unused-k18-hang', () => drawOneRect(env.H), () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(12);
    while (env.rafs.length > 0) env.rafs.shift()(16);
    await new Promise((r) => setTimeout(r, 60));
    assert.equal(env.H.backendKind(), 'webgpu', 'unused kind 18 timeout must not kill active WebGPU');
    assert.equal(presented, 1);
    env.H.stop();
  }
  // 3. Offline renderInitAsync with kind 0 rejected -> immediately falls back to WebGL2
  {
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    await flushMicrotasks(8);
    gpu.createdDevices[0].createRenderPipelineAsync = async (desc) => {
      const k = desc && desc.fragment && desc.fragment.constants ? desc.fragment.constants.ONE_KIND : -1;
      if (k === 0) throw new Error('offline-k0-reject');
      return {};
    };
    const res = await env.H.renderInitAsync(64, 32, 1);
    assert.equal(res.backend, 'webgl2');
    assert.equal(env.H.backendKind(), 'webgl2');
    env.H.stop();
  }
});

// A page with a clear or a frosted glass shape over a ground, on a mock GPU whose glass pipelines (kinds 5, 6, 13, 20, 21)
// come when `glass(desc)` says. `frame()` presents it again, damaged nowhere, as an app at rest does.
async function lateGlassPage({ glass, alpha = 0.6, kind = 6, timeout = 30, plain = null, core = null, popup = false } = {}) {
  const gpu = makeMockGpu();
  const env = createEnv({ search: `?INVAR_WEB_BACKEND=webgpu&INVAR_WEBGPU_TIMEOUT_MS=${timeout}`, mockGpu: gpu });
  await flushMicrotasks(8);
  const d = gpu.createdDevices[0];
  const drawn = []; // the ONE_KIND of each draw of the frame, oldest first
  const seen = { compiles: [], submits: 0, statuses: [], fills: [], past: 0, glass: 0 };
  const kindOf = (desc) => desc?.fragment?.constants?.ONE_KIND ?? desc?.fragment?.entryPoint;
  d.createRenderPipelineAsync = async (desc) => {
    const k = kindOf(desc);
    const pipe = { k, short: !!desc?.fragment?.constants?.SHORT_CLIP };
    if ([5, 6, 13, 20, 21].includes(k)) {
      seen.compiles.push(k);
      return glass ? glass(pipe) : pipe;
    }
    return plain ? plain(pipe) : pipe;
  };
  if (core) {
    const make = d.createShaderModule.bind(d);
    d.createShaderModule = (a) => (a.label === 'invar-core-full' ? core(a) : make(a));
  }
  const encoder = d.createCommandEncoder.bind(d);
  d.createCommandEncoder = () => {
    const e = encoder();
    const begin = e.beginRenderPass;
    e.beginRenderPass = (rd) => {
      let k;
      return Object.assign(begin(rd), {
        setPipeline(p) { k = p.k; },
        draw(_v, _n, _f, first) {
          drawn.push({ k, first });
          if ([5, 6, 13, 20, 21].includes(k)) seen.glass++;
        },
      });
    };
    return e;
  };
  const submit = d.queue.submit;
  d.queue.submit = (...a) => { seen.submits++; return submit(...a); };
  const write = d.queue.writeBuffer;
  d.queue.writeBuffer = (buf, off, data, ...rest) => {
    if (off + (rest[1] ?? data.length - (rest[0] ?? 0)) * data.BYTES_PER_ELEMENT > buf.size) seen.past++;
    if (data?.length === 64 && data.BYTES_PER_ELEMENT === 4 && off > 0) seen.fills.push(Array.from(data));
    return write(buf, off, data, ...rest);
  };
  const ground = inst(0, 0, 640, 400, 0);
  ground[8] = ground[9] = ground[10] = 0.5;
  const g = inst(20, 30, 80, 60, kind, -1);
  g[4] = 12; g[8] = g[9] = g[10] = 0.99; g[11] = alpha; g[13] = 8; g[15] = 1;
  if (kind === 6) { g[6] = 1; g[21] = 6; g[14] = -1; } // (adaptive)
  const buf = new Float32Array(128);
  buf.set(ground, 0); buf.set(g, 64);
  const frame = () => {
    drawn.length = 0;
    env.H.renderDirty(0, 0, 0, 0);
    // (with a second window, the glass is in that one, and the page's own is the ground alone)
    const st = env.H.present(buf, popup && env.H.windows(4, 0, '') === 0 ? 1 : 2, 1, 1, 1);
    seen.statuses.push(st);
    return st;
  };
  let presented = 0;
  env.H.addOnFirstPresented(() => presented++);
  env.H.run('late-glass', frame, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  // Runs the display's frames, as long as any is asked for; how many it ran.
  const settle = async (max = 40) => {
    let ran = 0;
    for (; ran < max; ran++) {
      await flushMicrotasks(16);
      if (env.rafs.length === 0) break;
      env.rafs.splice(0).forEach((f) => f(16 * (ran + 1)));
    }
    await flushMicrotasks(16);
    return ran;
  };
  const glassDraws = () => drawn.filter((x) => [5, 6, 13, 20, 21].includes(x.k)).length;
  return { env, gpu, seen, frame, settle, drawn, glassDraws, buf, presented: () => presented };
}

test('late glass: a frame is drawn without a glass pipeline still compiling, whole once with it, then at rest', async () => {
  for (const [name, kind, alpha, fills] of [['frosted liquid', 6, 0.6, true], ['droplet', 6, 0, false], ['blurred', 5, 0.4, true]]) {
    let come;
    const slow = new Promise((r) => { come = r; });
    const p = await lateGlassPage({ kind, alpha, timeout: 5000, glass: (pipe) => slow.then(() => pipe) });
    await p.settle();
    assert.equal(p.env.H.backendKind(), 'webgpu', name);
    assert.equal(p.presented(), 1, `${name}: the first frame must not wait for the glass`);
    assert.equal(p.env.H.isShaderWaiting(), true, `${name}: the picture is not the final one yet`);
    assert.equal(p.seen.fills.length > 0, fills, `${name}: a plain fill where the glass has a tone of its own`);
    if (fills) {
      const f = p.seen.fills.at(-1);
      assert.deepEqual([...f.slice(0, 6)], [20, 30, 80, 60, 12, 0], `${name}: the shape's own box and corners`);
      assert.deepEqual([...f.slice(36, 40)], [12, 12, 12, 12]);
      assert.ok(f[11] > 0.35 && f[11] <= 1);
    }
    // Nothing changes while it compiles: nothing is drawn.
    const before = p.seen.submits;
    p.frame();
    p.frame();
    assert.equal(p.seen.submits, before, `${name}: at rest while it compiles`);
    assert.equal(p.glassDraws(), 0);
    come();
    await flushMicrotasks(16);
    assert.equal(p.seen.submits, before, `${name}: the frame it asks for is the display's next`);
    assert.equal(p.env.H.isShaderWaiting(), true, `${name}: the picture is still the one short of it`);
    p.drawn.length = 0;
    const seenGlass = p.seen.glass;
    const ran = await p.settle();
    assert.equal(p.seen.glass, seenGlass + 1, `${name}: that frame draws the glass`);
    assert.ok(ran >= 1 && ran <= 3, `${name}: the pipeline's coming asks for a frame`);
    assert.equal(p.env.H.isShaderWaiting(), false);
    const whole = p.seen.submits;
    assert.equal(whole, before + 1, `${name}: that frame is drawn though the app changed nothing, and no other: adaptive glass does not ease again`);
    p.frame();
    p.frame();
    await p.settle();
    assert.equal(p.seen.submits, whole, `${name}: then nothing more`);
    assert.equal(p.env.rafs.length, 0);
    // (a frame damaged at the glass draws it with its pipeline)
    p.drawn.length = 0;
    p.env.H.renderDirty(0, 0, -1, -1);
    p.env.H.present(p.buf, 2, 1, 1, 1);
    assert.equal(p.glassDraws(), 1, `${name}: drawn as glass`);
    p.env.H.stop();
  }
});

test('late glass: a pipeline past its time keeps the page on WebGPU and is still taken when it comes', async () => {
  let come;
  const slow = new Promise((r) => { come = r; });
  const p = await lateGlassPage({ glass: (pipe) => slow.then(() => pipe) });
  await p.settle();
  await new Promise((r) => setTimeout(r, 80));
  await p.settle();
  assert.equal(p.env.H.backendKind(), 'webgpu', 'one glass pipeline past its time must not take the page to WebGL2');
  assert.equal(p.presented(), 1);
  assert.equal(p.env.H.isShaderWaiting(), false, 'nothing is waited for any more');
  const compiles = p.seen.compiles.length;
  for (let i = 0; i < 5; i++) { p.env.H.renderDirty(0, 0, -1, -1); p.env.H.present(p.buf, 2, 1, 1, 1); }
  assert.equal(p.seen.compiles.filter((k) => k === p.seen.compiles[0]).length <= 2, true, 'never asked for again (one more for its short form)');
  assert.ok(p.seen.compiles.length <= compiles + 1);
  const before = p.seen.submits;
  come();
  assert.ok(await p.settle() >= 1);
  assert.ok(p.seen.submits > before, 'drawn again with it');
  p.env.H.renderDirty(0, 0, -1, -1);
  p.drawn.length = 0;
  p.env.H.present(p.buf, 2, 1, 1, 1);
  assert.equal(p.glassDraws(), 1);
  p.env.H.stop();
});

test('late glass: a pipeline that fails leaves the page on WebGPU, drawn without it and not tried again', async () => {
  for (const how of ['reject', 'null']) {
    const p = await lateGlassPage({ glass: async () => { if (how === 'reject') throw new Error('glass-reject'); return null; } });
    await p.settle();
    for (let i = 0; i < 5; i++) {
      p.env.H.renderDirty(0, 0, -1, -1);
      assert.equal(p.env.H.present(p.buf, 2, 1, 1, 1), 'presented', how);
      await flushMicrotasks(16);
    }
    assert.equal(p.env.H.backendKind(), 'webgpu', how);
    assert.equal(p.presented(), 1, how);
    assert.equal(p.env.H.isShaderWaiting(), false, how);
    assert.ok(p.seen.compiles.length <= 2, `${how}: compiled once each (whole and short clip), got ${p.seen.compiles.length}`);
    assert.ok(p.drawn.length > 0 && p.glassDraws() === 0);
    const before = p.seen.submits;
    p.frame();
    await p.settle();
    assert.equal(p.seen.submits, before, `${how}: at rest`);
    p.env.H.stop();
  }
});

test('late glass: a basic pipeline that fails or hangs beside slow glass still falls back to WebGL2, and glass waits behind it', async () => {
  for (const how of ['reject', 'hang']) {
    const p = await lateGlassPage({
      glass: () => new Promise(() => {}),
      plain: (pipe) => {
        if (pipe.k === 'fs_rect') throw new Error('rect-reject');
        if (pipe.k !== 0) return pipe;
        if (how === 'reject') throw new Error('k0-reject');
        return new Promise(() => {});
      },
    });
    await p.settle();
    assert.equal(p.seen.compiles.length, 0, `${how}: glass is not compiled beside a pipeline the frame waits for`);
    await new Promise((r) => setTimeout(r, 80));
    await p.settle();
    assert.equal(p.env.H.backendKind(), 'webgl2', how);
    assert.match(p.env.H.backendInfo().fallbackReason, how === 'hang' ? /^wgpu-pipeline-timeout:0:/ : /^wgpu-pipeline-error:0:/);
    assert.equal(p.presented(), 1, `${how}: drawn on WebGL2`);
    p.env.H.stop();
  }
});

test('late glass: the full shader module slow for glass alone is waited for; needed by the frame itself, it falls back', async () => {
  let come;
  const info = new Promise((r) => { come = () => r({ messages: [] }); });
  const p = await lateGlassPage({ core: () => ({ getCompilationInfo: () => info }) });
  await p.settle();
  await new Promise((r) => setTimeout(r, 80));
  assert.equal(p.env.H.backendKind(), 'webgpu');
  assert.equal(p.presented(), 1);
  come();
  assert.ok(await p.settle() >= 1);
  p.env.H.renderDirty(0, 0, -1, -1);
  p.drawn.length = 0;
  p.env.H.present(p.buf, 2, 1, 1, 1);
  assert.equal(p.glassDraws(), 1, 'glass drawn once the module is there');
  p.env.H.stop();

  const q = await lateGlassPage({ core: () => ({ getCompilationInfo: () => new Promise(() => {}) }) });
  await q.settle();
  const line = inst(10, 10, 40, 40, 10); // (kind 10, no glass, is drawn from the full module too)
  line[4] = 2;
  const buf = new Float32Array(192);
  buf.set(q.buf, 0); buf.set(line, 128);
  q.env.H.renderDirty(0, 0, -1, -1);
  assert.equal(q.env.H.present(buf, 3, 1, 1, 1), 'deferred');
  await new Promise((r) => setTimeout(r, 80));
  assert.equal(q.env.H.backendKind(), 'webgl2', 'what the frame waits for still has its time limit');
  q.env.H.stop();
});

test('late glass: a run of two clips is filled within the buffer while only the short clip form of its pipeline is there', async () => {
  const p = await lateGlassPage({ kind: 5, timeout: 5000, glass: (pipe) => (pipe.short ? pipe : new Promise(() => {})) });
  await p.settle();
  for (const n of [4093, 4094, 4095]) {
    const buf = new Float32Array(n * 64);
    for (let i = 0; i < n - 2; i++) {
      buf.set(inst(0, 0, 640, 400, 0), i * 64);
      buf[i * 64 + 8] = buf[i * 64 + 9] = buf[i * 64 + 10] = 0.5;
    }
    const plain = p.buf.slice(64, 128), cut = plain.slice();
    cut[0] = 120;
    cut[24] = cut[25] = cut[26] = cut[27] = 8; // (clipped by a round box it reaches past: not of the short form)
    cut[16] = 130; cut[17] = 40; cut[18] = 180; cut[19] = 80;
    buf.set(plain, (n - 2) * 64);
    buf.set(cut, (n - 1) * 64);
    const fills = p.seen.fills.length;
    for (let i = 0; i < 2; i++) {
      p.env.H.renderDirty(0, 0, -1, -1);
      assert.equal(p.env.H.present(buf, n, 1, 1, 1), 'presented', `${n}`);
      await flushMicrotasks(16);
    }
    assert.ok(p.seen.fills.length >= fills + 2, `${n}: both shapes filled`);
    assert.equal(p.seen.past, 0, `${n}: nothing written past a buffer's end`);
  }
  assert.equal(p.env.H.backendKind(), 'webgpu');
  p.env.H.stop();
});

test('late glass: a pipeline the picture is not short of draws nothing again', async () => {
  let come;
  const slow = new Promise((r) => { come = r; });
  const p = await lateGlassPage({ glass: async (pipe) => {
    if (pipe.k === 5) return slow.then(() => pipe);
    throw new Error('glass-reject');
  } });
  await p.settle();
  // A frame asks for kind 5 too, and the next is without it: only the failed kind is missing from the picture.
  const two = new Float32Array(192);
  two.set(p.buf, 0); two.set(p.buf.subarray(64, 128), 128);
  two[128 + 5] = 5; two[128 + 20] = -2; two[128] = 200; two[128 + 6] = 0; two[128 + 14] = 0; two[128 + 21] = 0;
  p.env.H.renderDirty(0, 0, -1, -1);
  assert.equal(p.env.H.present(two, 3, 1, 1, 1), 'presented');
  await flushMicrotasks(16);
  p.env.H.renderDirty(0, 0, -1, -1);
  assert.equal(p.env.H.present(p.buf, 2, 1, 1, 1), 'presented');
  assert.ok(p.seen.compiles.includes(5));
  await p.settle();
  const before = p.seen.submits;
  come();
  await p.settle();
  assert.equal(p.seen.submits, before);
  assert.equal(p.env.H.isShaderWaiting(), false);
  p.env.H.stop();
});

test('late glass: one past its time that a reference picture then needs falls back when it still does not come', async () => {
  const p = await lateGlassPage({ glass: () => new Promise(() => {}) });
  await p.settle();
  await new Promise((r) => setTimeout(r, 60));
  assert.equal(p.env.H.backendKind(), 'webgpu');
  assert.equal(p.env.H.isShaderWaiting(), false);
  p.env.H.refFrame('ref');
  p.env.H.renderDirty(0, 0, -1, -1);
  assert.equal(p.env.H.present(p.buf, 2, 1, 1, 1), 'deferred');
  await new Promise((r) => setTimeout(r, 60));
  await flushMicrotasks(16);
  assert.equal(p.env.H.backendKind(), 'webgl2');
  assert.match(p.env.H.backendInfo().fallbackReason, /^wgpu-pipeline-timeout:/);
  p.env.H.stop();
});

test('late glass: a second window short of its glass is waited for till its own frame has it, or it is closed', async () => {
  for (const how of ['comes', 'closed compiling', 'closed before its frame']) {
    let come;
    const slow = new Promise((r) => { come = r; });
    const p = await lateGlassPage({ popup: true, timeout: 5000, glass: (pipe) => slow.then(() => pipe) });
    await p.settle();
    assert.equal(p.env.H.isShaderWaiting(), false, 'no glass in the page');
    const frames = [];
    let child = null;
    p.env.win.open = () => { child = makePopupWin(p.env, (fn) => frames.push(fn)); return child; };
    const wid = p.env.H.windows(1, 0, JSON.stringify({ w: 320, h: 200 }));
    assert.ok(wid > 0 && child);
    const childFrames = async () => {
      frames.splice(0).forEach((f) => f(16));
      await flushMicrotasks(16);
    };
    for (let i = 0; i < 4 && p.seen.compiles.length === 0; i++) { await childFrames(); await p.settle(); }
    assert.ok(p.seen.compiles.length > 0, 'the second window asks for its glass');
    assert.equal(p.env.H.isShaderWaiting(), true);
    const close = async () => {
      p.env.H.windows(3, wid, '');
      assert.equal(p.env.H.isShaderWaiting(), false, `${how}: at once`);
      await p.settle();
      assert.equal(p.env.H.isShaderWaiting(), false, how);
    };
    if (how === 'closed compiling') {
      await close();
    } else {
      frames.length = 0;
      come();
      await p.settle(); // (the page's own frames, not the second window's)
      assert.equal(p.seen.glass, 0);
      assert.equal(p.env.H.windows(4, 0, ''), 0, 'asked in the page');
      assert.equal(p.env.H.isShaderWaiting(), true, 'the second window still shows the fill');
      if (how === 'comes') {
        assert.ok(frames.length > 0, 'its frame is asked for');
        await childFrames();
        assert.equal(p.seen.glass, 1, 'drawn with its glass');
        assert.equal(p.env.H.isShaderWaiting(), false);
      } else {
        await close();
      }
    }
    p.env.H.stop();
  }
});

test('late glass: a picture the short clip form alone completed waits for nothing more', async () => {
  const p = await lateGlassPage({ kind: 5, timeout: 5000, glass: (pipe) => (pipe.short ? pipe : new Promise(() => {})) });
  await p.settle();
  p.env.H.renderDirty(0, 0, -1, -1);
  p.env.H.present(p.buf, 2, 1, 1, 1); // (asks for the short clip form, once there is a first frame)
  await p.settle();
  assert.ok(p.seen.glass > 0);
  assert.equal(p.env.H.isShaderWaiting(), false);
  p.env.H.stop();
});

test('late glass: a frame kept as a reference picture waits for the glass', async () => {
  let come;
  const slow = new Promise((r) => { come = r; });
  const p = await lateGlassPage({ timeout: 5000, glass: (pipe) => slow.then(() => pipe) });
  await p.settle();
  p.env.H.refFrame('ref');
  p.env.H.renderDirty(0, 0, -1, -1);
  assert.equal(p.env.H.present(p.buf, 2, 1, 1, 1), 'deferred');
  come();
  await flushMicrotasks(24);
  p.drawn.length = 0;
  p.env.H.present(p.buf, 2, 1, 1, 1);
  assert.equal(p.glassDraws(), 1);
  p.env.H.stop();
});

test('shot_at advances when frame omits H.present(), and pauses only when H.present() returns deferred', async () => {
  // 1. Frame callback does not call H.present(): shot_at must keep scheduling and finish at deadline
  {
    const env = createEnv({ search: '?shot_at=50' });
    let frameCalls = 0;
    env.H.run('shot-no-present', () => { frameCalls++; }, () => {}, () => {}, () => {}, () => {});
    await new Promise((r) => setTimeout(r, 0));
    assert.ok(env.rafs.length > 0, 'initial shot frame scheduled');
    env.rafs.shift()(16);
    assert.ok(env.rafs.length > 0, 'next shot frame scheduled even when H.present() was not called');
    let guard = 0;
    while (!env.win.__shot && env.rafs.length > 0 && guard++ < 20) {
      env.rafs.shift()(16 * (guard + 1));
    }
    assert.ok(env.win.__shot && env.win.__shot.t >= 50, 'shot_at completes without H.present()');
    assert.ok(frameCalls >= 4);
    env.H.stop();
  }
  // 2. H.present() returns 'deferred' (WebGPU kind 0 pipeline still compiling): shot_at pauses until ready
  {
    const releaseK0s = [];
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu&shot_at=50', mockGpu: gpu });
    await flushMicrotasks(8);
    gpu.createdDevices[0].createRenderPipelineAsync = (desc) => {
      const k = desc && desc.fragment && desc.fragment.constants ? desc.fragment.constants.ONE_KIND : -1;
      const fsEp = desc && desc.fragment ? desc.fragment.entryPoint : '';
      if (k === 0 || fsEp === 'fs_rect') return new Promise((r) => { releaseK0s.push(() => r({})); });
      return Promise.resolve({});
    };
    const statuses = [];
    const origPresent = env.H.present;
    env.H.present = (...args) => {
      const s = origPresent(...args);
      statuses.push(s);
      return s;
    };
    env.H.run('shot-deferred', () => drawOneRect(env.H), () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(8);
    assert.ok(env.rafs.length > 0, 'first WebGPU shot frame scheduled');
    env.rafs.shift()(16);
    assert.equal(statuses[statuses.length - 1], 'deferred', 'first frame must defer while kind 0 compiles');
    assert.equal(env.rafs.length, 0, 'shot_at must pause scheduling while H.present() is deferred');
    assert.equal(env.win.__shot, undefined, 'shot_at must not finish while deferred');
    assert.ok(releaseK0s.length > 0, 'kind 0 pipeline compile was queued');
    for (const fn of releaseK0s) fn();
    await flushMicrotasks(12);
    let guard = 0;
    while (!env.win.__shot && env.rafs.length > 0 && guard++ < 20) {
      env.rafs.shift()(16 * (guard + 1));
    }
    assert.ok(env.win.__shot && env.win.__shot.t >= 50, 'shot_at resumes and completes after pipeline ready');
    env.H.stop();
  }
  // Custom GLSL shaderCreate on active WebGPU triggers one-way fallbackToWebGL2('wgpu-custom-shader'),
  // compiles in the same call, and defers OUTSIDE_GPU_RESET via microtask (zero sync re-entry).
  {
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    // Before canvas bound: returns 0 without fallback
    assert.equal(env.H.shaderCreate(1, 'vec4 invar_frag(vec2 uv){return vec4(1.0);}'), 0);
    assert.equal(env.H.backendKind(), 'pending');
    await env.H.renderInitAsync(64, 32, 1);
    assert.equal(env.H.backendKind(), 'webgpu');
    let inCreate = false;
    const syncOutside = [], asyncOutside = [];
    env.H.setOutside((k, id, s) => {
      if (inCreate) syncOutside.push([k, id, s]);
      else asyncOutside.push([k, id, s]);
    });
    inCreate = true;
    const rc = env.H.shaderCreate(7, 'vec4 invar_frag(vec2 uv){return vec4(1.0);}');
    inCreate = false;
    assert.equal(rc, 1, 'shaderCreate must compile on WebGL2 in the same call');
    assert.equal(env.H.backendKind(), 'webgl2');
    assert.equal(env.H.backendInfo().fallbackReason, 'wgpu-custom-shader');
    assert.equal(syncOutside.length, 0, 'OUTSIDE_GPU_RESET must not synchronously re-enter inside shaderCreate');
    await flushMicrotasks(4);
    assert.ok(asyncOutside.some((e) => e[0] === 22 && e[1] === 1), 'OUTSIDE_GPU_RESET(id=1) delivered asynchronously on microtask');
    env.H.stop();
  }
  // P1-1: Active pointer during WebGPU H.shaderCreate must defer cb.pointer cancel to microtask (zero sync WASM re-entry).
  {
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    let inCreate = false;
    const syncPtrs = [], asyncPtrs = [];
    env.H.run(
      'shader-ptr-defer',
      () => drawOneRect(env.H),
      (...a) => {
        if (inCreate) syncPtrs.push(a);
        else asyncPtrs.push({ args: a, backend: env.H.backendKind() });
      },
      () => {}, () => {}, () => {}
    );
    await env.H.ready;
    await flushMicrotasks(12);
    assert.equal(env.H.backendKind(), 'webgpu');
    env.currentCanvas().dispatch('pointerdown', { pointerId: 8, pointerType: 'touch', preventDefault() {}, clientX: 10, clientY: 12 });
    asyncPtrs.length = 0;
    inCreate = true;
    const rc = env.H.shaderCreate(7, 'vec4 invar_frag(vec2 uv){return vec4(1.0);}');
    inCreate = false;
    assert.equal(rc, 1, 'shaderCreate must return 1 after fallback');
    assert.equal(syncPtrs.length, 0, 'cb.pointer must not synchronously re-enter inside shaderCreate');
    assert.equal(asyncPtrs.length, 0, 'deferred pointer cancel must not fire before microtask flush');
    await flushMicrotasks(4);
    const cancels = asyncPtrs.filter((e) => e.args[0] === 13 && e.args[3] === 8);
    assert.equal(cancels.length, 1, 'touch pointer pid=8 cancel (kind=13) must be delivered once via microtask');
    assert.equal(cancels[0].backend, 'webgl2', 'deferred pointer cancel must observe live webgl2 backend');
    env.H.stop();
  }
  // P1-2: Pre-fallback WebGPU layerReadStart (req1) + same-stack shaderCreate + same-stack new WebGL2 shaderRun &
  // layerReadStart (req2) -> req1 receives -1, OUTSIDE_GPU_RESET arrives with id=1 (does not cancel req2), req2 succeeds.
  {
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    await env.H.renderInitAsync(64, 32, 1);
    assert.equal(env.H.backendKind(), 'webgpu');
    const events = [];
    env.H.setOutside((k, id, s) => events.push([k, id, s]));
    const inst = new Float64Array(32);
    inst[0] = 0; inst[1] = 0; inst[2] = 4; inst[3] = 4; inst[8] = 1; inst[9] = 0; inst[10] = 0; inst[11] = 1;
    assert.equal(env.H.layerRender(31, 4, 4, 1, inst, 1), 1);
    const req1 = env.H.layerReadStart(31);
    assert.ok(req1 > 0, 'pre-fallback WebGPU layerReadStart succeeds');
    const sc = env.H.shaderCreate(9, 'vec4 invar_frag(vec2 uv){return vec4(0.0, 1.0, 0.0, 1.0);}');
    assert.equal(sc, 1);
    const sr = env.H.shaderRun(9, 32, 4, 4, new Float64Array(0), 0, new Int32Array(0), 0, 0);
    assert.equal(sr, 1);
    const req2 = env.H.layerReadStart(32);
    assert.ok(req2 > req1, 'same-stack WebGL2 layerReadStart succeeds');
    await flushMicrotasks(8);
    assert.ok(events.some((e) => e[0] === 26 && e[1] === req1 && e[2] === -1), 'pre-fallback req1 cancelled with -1');
    assert.ok(events.some((e) => e[0] === 22 && e[1] === 1 && e[2] === 0), 'deferred fallback emits OUTSIDE_GPU_RESET with id=1');
    const req2Ev = events.find((e) => e[0] === 26 && e[1] === req2);
    assert.ok(req2Ev && req2Ev[2] === 4 * 4 * 4, 'same-stack WebGL2 req2 completes with full byte length');
    const out = new Uint8Array(4 * 4 * 4);
    assert.equal(env.H.layerReadTake(req2, out), 4 * 4 * 4, 'req2 bytes taken cleanly');
    env.H.stop();
  }
  // R2 P2: Popup with 2 active touch pointers during WebGPU H.shaderCreate fallback — when the 1st deferred
  // pointer cancel closes the popup, the 2nd pointer cancel must NOT be dispatched.
  {
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    let lastPopupWin = null;
    env.win.open = () => { lastPopupWin = makePopupWin(env); return lastPopupWin; };
    const popupCancels = [];
    let popupWid = 0;
    env.H.run(
      'popup-ptr-close',
      () => drawOneRect(env.H),
      (kind, _x, _y, pid) => {
        if (kind === 13 && env.H.windows(4, 0, '') === popupWid) {
          popupCancels.push(pid);
          env.H.windows(3, popupWid, '');
        }
      },
      () => {}, () => {}, () => {}
    );
    await env.H.ready;
    await flushMicrotasks(12);
    popupWid = env.H.windows(1, 0, JSON.stringify({ w: 320, h: 200 }));
    assert.ok(popupWid > 0 && lastPopupWin, 'popup opened on WebGPU');
    const pCanvas = lastPopupWin.document.body.children.find((el) => typeof el.getContext === 'function');
    assert.ok(pCanvas, 'popup canvas created');
    pCanvas.dispatch('pointerdown', { pointerId: 8, pointerType: 'touch', preventDefault() {}, clientX: 10, clientY: 12 });
    pCanvas.dispatch('pointerdown', { pointerId: 9, pointerType: 'touch', preventDefault() {}, clientX: 20, clientY: 22 });
    assert.equal(env.H.shaderCreate(7, 'vec4 invar_frag(vec2 uv){return vec4(1.0);}'), 1);
    assert.equal(popupCancels.length, 0, 'popup pointer cancels must be deferred to microtask');
    await flushMicrotasks(6);
    assert.equal(popupCancels.length, 1, 'closing popup inside 1st deferred cancel must stop 2nd cancel from firing');
    env.H.stop();
  }
});

test('PR4 perf: fromCache partial damage, multi-dirty render-pass coalescing, and CPU cutPt culling', async () => {
  const passLog = [];
  const gpu = makeMockGpu();
  const origRequestAdapter = gpu.gpu.requestAdapter;
  gpu.gpu.requestAdapter = async (opts) => {
    const adapter = await origRequestAdapter(opts);
    if (!adapter) return adapter;
    const origReqDev = adapter.requestDevice.bind(adapter);
    adapter.requestDevice = async (dOpts) => {
      const dev = await origReqDev(dOpts);
      dev.createBuffer = (bDesc) => {
        const sz = Math.max(256, (bDesc && bDesc.size) || 256);
        return {
          destroy() {},
          async mapAsync() {},
          getMappedRange: () => new ArrayBuffer(sz),
          unmap() {},
        };
      };
      const origCreateEnc = dev.createCommandEncoder.bind(dev);
      dev.createCommandEncoder = () => {
        const enc = origCreateEnc();
        enc.beginRenderPass = (desc) => {
          const rec = {
            loadOp: desc.colorAttachments[0].loadOp,
            scissors: [],
            draws: [],
          };
          passLog.push(rec);
          return {
            setPipeline() {},
            setBindGroup() {},
            setViewport() {},
            setScissorRect(x, y, w, h) { rec.scissors.push([x, y, w, h]); },
            draw(vc, ic, fv, fi) { rec.draws.push({ vc, ic, fv, fi }); },
            setVertexBuffer() {},
            setIndexBuffer() {},
            drawIndexed() {},
            end() {},
          };
        };
        return enc;
      };
      return dev;
    };
    return adapter;
  };

  const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
  await env.H.renderInitAsync(300, 200, 2);
  await flushMicrotasks(12);
  assert.equal(env.H.backendKind(), 'webgpu');

  // Build 3 rects in distinct non-overlapping regions on a 300x200 (600x400 px @ 2x) canvas:
  // inst 0: top-left (10,10, 40,40), inst 1: bottom-right (240,140, 40,40), inst 2: middle (120,80, 40,40).
  const frameBuf = new Float32Array(3 * 64);
  const putRect = (idx, x, y, w, h) => {
    const b = idx * 64;
    frameBuf[b + 0] = x; frameBuf[b + 1] = y; frameBuf[b + 2] = w; frameBuf[b + 3] = h;
    frameBuf[b + 5] = 0;
    frameBuf[b + 8] = 0.2 + idx * 0.2; frameBuf[b + 9] = 0.4; frameBuf[b + 10] = 0.6; frameBuf[b + 11] = 1.0;
    frameBuf[b + 16] = 0; frameBuf[b + 17] = 0; frameBuf[b + 18] = 300; frameBuf[b + 19] = 200;
  };
  putRect(0, 10, 10, 40, 40);
  putRect(1, 240, 140, 40, 40);
  putRect(2, 120, 80, 40, 40);

  // Frame 1: initial full present builds cv cleanly (1 scene pass + 1 fullscreen blit present pass).
  passLog.length = 0;
  env.H.present(frameBuf, 3, 0.1, 0.1, 0.1);
  await flushMicrotasks(8);
  assert.equal(passLog.length, 2, 'initial full present must open 1 scene pass + 1 blit present pass');
  assert.equal(passLog[0].loadOp, 'clear', 'initial full present must clear cv');
  const px = await env.H.renderPixelsAsync();
  assert.ok(px && px.w === 600 && px.h === 400, 'renderPixelsAsync must read materialized cv cleanly');

  // Frame 2: two disjoint dirty rects (top-left and bottom-right).
  // Both regions must coalesce into ONE beginRenderPass(loadOp='load') with 2 scissor switches,
  // and CPU cutPt culling must skip runs that do not hit a region.
  passLog.length = 0;
  // Use 2 different kinds so each rect is its own run (inst 0 kind=0, inst 1 kind=16, inst 2 kind=10).
  frameBuf[1 * 64 + 5] = 16; frameBuf[1 * 64 + 21] = 1;
  frameBuf[2 * 64 + 5] = 10; frameBuf[2 * 64 + 4] = 2; frameBuf[2 * 64 + 12] = 0; frameBuf[2 * 64 + 13] = 0; frameBuf[2 * 64 + 14] = 1; frameBuf[2 * 64 + 15] = 1;
  env.H.renderDirty(10, 10, 40, 40);
  env.H.renderDirty(240, 140, 40, 40);
  env.H.present(frameBuf, 3, 0.1, 0.1, 0.1);
  await flushMicrotasks(8);
  assert.equal(passLog.length, 2, 'two disjoint dirty regions must coalesce into a single scene RenderPass (+1 blit present pass)');
  assert.equal(passLog[0].loadOp, 'load', 'partial dirty update must use loadOp=load');
  assert.ok(passLog[0].scissors.length >= 2, 'coalesced pass must switch scissor rect per dirty region');
  // inst 2 (middle 120,80,40,40) does not intersect either dirty rect -> must be culled (inst 2 never drawn).
  const instDrawn = (idx) => passLog[0].draws.some((d) => idx >= d.fi && idx < d.fi + d.ic);
  assert.ok(instDrawn(0), 'top-left inst 0 must be drawn');
  assert.ok(instDrawn(1), 'bottom-right inst 1 must be drawn');
  assert.ok(!instDrawn(2), 'non-intersecting middle inst 2 must be culled by cutPt');

  // Frame 3: missing LAYER_TEX outside dirty rect must NOT be culled by cutPt so missing=true persists
  // and the subsequent empty-dirty frame does NOT return 'quiet'.
  {
    const bufMissing = new Float32Array(2 * 64);
    // inst 0: normal rect in top-left (inside dirty rect)
    bufMissing[0] = 10; bufMissing[1] = 10; bufMissing[2] = 40; bufMissing[3] = 40;
    bufMissing[5] = 0; bufMissing[8] = 0.2; bufMissing[9] = 0.4; bufMissing[10] = 0.6; bufMissing[11] = 1;
    bufMissing[16] = 0; bufMissing[17] = 0; bufMissing[18] = 300; bufMissing[19] = 200;
    // inst 1: missing LAYER_TEX (12582912 + 77) in bottom-right (OUTSIDE top-left dirty rect)
    const b1 = 64;
    bufMissing[b1 + 0] = 240; bufMissing[b1 + 1] = 140; bufMissing[b1 + 2] = 40; bufMissing[b1 + 3] = 40;
    bufMissing[b1 + 5] = 4; bufMissing[b1 + 8] = 1; bufMissing[b1 + 9] = 1; bufMissing[b1 + 10] = 1; bufMissing[b1 + 11] = 1;
    bufMissing[b1 + 12] = 0; bufMissing[b1 + 13] = 0; bufMissing[b1 + 14] = 1; bufMissing[b1 + 15] = 1;
    bufMissing[b1 + 16] = 0; bufMissing[b1 + 17] = 0; bufMissing[b1 + 18] = 300; bufMissing[b1 + 19] = 200;
    bufMissing[b1 + 20] = 12582912 + 77;
    env.H.renderDirty(10, 10, 40, 40);
    env.H.present(bufMissing, 2, 0.1, 0.1, 0.1);
    await flushMicrotasks(8);
    // Next frame with empty dirty must NOT return 'quiet' because inst 1 was a missing LAYER_TEX.
    passLog.length = 0;
    env.H.renderDirty(0, 0, 0, 0);
    env.H.present(bufMissing, 2, 0.1, 0.1, 0.1);
    await flushMicrotasks(8);
    assert.ok(passLog.length >= 1, 'missing LAYER_TEX outside dirty rect must keep missing=true so next empty-dirty frame redraws instead of quiet');
  }

  env.H.stop();

  // P1-1 regression: scheduleAdRaf -> presentFromCache must stop immediately when settling glass/veil is removed
  // via partial dirty update, while continuing to settle when kept.
  {
    let submits = 0;
    const gpu2 = makeMockGpu();
    const origRA2 = gpu2.gpu.requestAdapter;
    gpu2.gpu.requestAdapter = async (opts) => {
      const adapter = await origRA2(opts);
      if (!adapter) return adapter;
      const origRD = adapter.requestDevice.bind(adapter);
      adapter.requestDevice = async (dOpts) => {
        const dev = await origRD(dOpts);
        const origSub = dev.queue.submit.bind(dev.queue);
        dev.queue.submit = (cmds) => { submits++; return origSub(cmds); };
        return dev;
      };
      return adapter;
    };
    const env2 = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu2 });
    const makeGlassScene = (bgR, withGlass) => {
      const n = withGlass ? 2 : 1;
      const buf = new Float32Array(n * 64);
      buf[0] = 0; buf[1] = 0; buf[2] = 300; buf[3] = 200;
      buf[5] = 0; buf[8] = bgR; buf[9] = bgR; buf[10] = bgR; buf[11] = 1;
      buf[16] = 0; buf[17] = 0; buf[18] = 300; buf[19] = 200;
      if (withGlass) {
        const b = 64;
        buf[b + 0] = 20; buf[b + 1] = 20; buf[b + 2] = 100; buf[b + 3] = 40;
        buf[b + 4] = 12; buf[b + 5] = 6; buf[b + 7] = 6;
        buf[b + 8] = 0.9; buf[b + 9] = 0.9; buf[b + 10] = 0.92; buf[b + 11] = 0.5;
        buf[b + 14] = -1; // adaptive glass
        buf[b + 16] = 0; buf[b + 17] = 0; buf[b + 18] = 300; buf[b + 19] = 200;
        buf[b + 20] = -1;
        buf[b + 36] = 12; buf[b + 37] = 12; buf[b + 38] = 12; buf[b + 39] = 12;
      }
      return { buf, n };
    };
    let sceneMode = 'darkGlass';
    let sendDirty = null;
    env2.H.run('ad-remove', () => {
      const s = sceneMode === 'darkGlass'
        ? makeGlassScene(0.05, true)
        : sceneMode === 'lightGlass'
          ? makeGlassScene(0.95, true)
          : makeGlassScene(0.95, false);
      if (sendDirty) { env2.H.renderDirty(...sendDirty); sendDirty = null; }
      env2.H.present(s.buf, s.n, 0, 0, 0);
    }, () => {}, () => {}, () => {}, () => {});
    await env2.H.ready;
    await flushMicrotasks(20);
    const drainRafs = (ts) => {
      const batch = env2.rafs.splice(0);
      for (const fn of batch) fn(ts);
    };
    // Warm all needed pipelines and draw initial darkGlass frame (frame 1 -> directSwap, then frame 2 -> lightGlass triggers adSettling)
    drainRafs(16);
    await flushMicrotasks(20);
    drainRafs(32);
    await flushMicrotasks(20);
    sceneMode = 'lightGlass';
    env2.H.requestFrame();
    drainRafs(48);
    await flushMicrotasks(20);
    // Drive 1 scheduleAdRaf frame while glass is still present -> builds cv and keeps settling
    assert.ok(env2.rafs.length > 0, 'lightGlass backdrop change must schedule adaptive settle rAF');
    const keptSubmitsBefore = submits;
    drainRafs(64);
    await flushMicrotasks(12);
    assert.ok(submits > keptSubmitsBefore, 'kept settling glass must submit via presentFromCache');
    // Now remove the glass via partial dirty update -> settling slot must retire immediately, zero infinite rAF loop!
    sceneMode = 'lightNoGlass';
    sendDirty = [16, 16, 110, 50];
    env2.H.requestFrame();
    drainRafs(80);
    await flushMicrotasks(12);
    const afterRemoveSubmits = submits;
    for (let step = 0; step < 10 && env2.rafs.length > 0; step++) {
      drainRafs(96 + step * 16);
      await flushMicrotasks(8);
    }
    assert.equal(submits, afterRemoveSubmits, 'removing settling glass via partial dirty must retire slot and stop scheduleAdRaf immediately');
    env2.H.stop();
  }

  // P1-2 regression: 510+ alternating non-glass adaptive instances across two glass donors must pre-allocate
  // UBO capacity in tryAllocCapacities without destroying a bound uboBuf mid-encode.
  {
    let destroyedDuringEncode = false;
    let encodingNow = false;
    let submits3 = 0;
    const gpu3 = makeMockGpu();
    const origRA3 = gpu3.gpu.requestAdapter;
    gpu3.gpu.requestAdapter = async (opts) => {
      const adapter = await origRA3(opts);
      if (!adapter) return adapter;
      const origRD = adapter.requestDevice.bind(adapter);
      adapter.requestDevice = async (dOpts) => {
        const dev = await origRD(dOpts);
        const origCB = dev.createBuffer.bind(dev);
        dev.createBuffer = (bDesc) => {
          const buf = origCB(bDesc);
          const origDest = buf.destroy.bind(buf);
          buf.destroy = () => {
            if (encodingNow && bDesc && (bDesc.usage & 0x0040)) destroyedDuringEncode = true;
            return origDest();
          };
          return buf;
        };
        const origCE = dev.createCommandEncoder.bind(dev);
        dev.createCommandEncoder = () => {
          encodingNow = true;
          const enc = origCE();
          const origFin = enc.finish.bind(enc);
          enc.finish = () => { encodingNow = false; return origFin(); };
          return enc;
        };
        const origSub = dev.queue.submit.bind(dev.queue);
        dev.queue.submit = (cmds) => { submits3++; return origSub(cmds); };
        return dev;
      };
      return adapter;
    };
    const env3 = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu3 });
    await env3.H.renderInitAsync(400, 200, 1);
    await flushMicrotasks(16);
    const N = 2 + 520;
    const buf = new Float32Array(N * 64);
    // Left progressive frosted glass donor (tid=-1, slots [6,11,15,22]=[1,0,1,-1]) + Right liquid glass donor (tid=-2)
    const putGlass = (idx, x, tid, kind) => {
      const b = idx * 64;
      buf[b + 0] = x; buf[b + 1] = 0; buf[b + 2] = 190; buf[b + 3] = 200;
      buf[b + 5] = kind; buf[b + 7] = 6; buf[b + 8] = 0.8; buf[b + 9] = 0.8; buf[b + 10] = 0.85; buf[b + 11] = 0.4;
      buf[b + 16] = 0; buf[b + 17] = 0; buf[b + 18] = 400; buf[b + 19] = 200;
      buf[b + 20] = tid;
    };
    putGlass(0, 0, -1, 5);
    buf[6] = 1; buf[11] = 0; buf[15] = 1; buf[22] = -1;
    putGlass(1, 210, -2, 6);
    for (let i = 0; i < 520; i++) {
      const b = (2 + i) * 64;
      buf[b + 0] = (i % 2 === 0) ? 20 : 230;
      buf[b + 1] = 20; buf[b + 2] = 20; buf[b + 3] = 20;
      buf[b + 4] = 2; buf[b + 5] = 10;
      buf[b + 8] = 0.1; buf[b + 9] = 0.1; buf[b + 10] = 0.1; buf[b + 11] = 1;
      buf[b + 12] = 0; buf[b + 13] = 0; buf[b + 14] = 1; buf[b + 15] = 1;
      buf[b + 16] = 0; buf[b + 17] = 0; buf[b + 18] = 400; buf[b + 19] = 200;
      buf[b + 23] = -8; // bare adaptive ink -> alternates donor -1 / -2
    }
    const submitsBefore = submits3;
    env3.H.present(buf, N, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);
    env3.H.present(buf, N, 0.1, 0.1, 0.1);
    await flushMicrotasks(12);
    assert.ok(submits3 > submitsBefore, '520 alternating donor frame must actually encode and submit');
    assert.equal(destroyedDuringEncode, false, '520 alternating donor runs must not grow/destroy uboBuf mid-encode');
    env3.H.stop();
  }
});

test('safeNavigatorGpu: throwing navigator.gpu getter falls back cleanly to WebGL2 without throwing', async () => {
  const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', gpuGetterThrows: true });
  assert.ok(env.H, 'host initialized even when navigator.gpu getter throws');
  env.H.run('safe-gpu', () => {}, () => {}, () => {}, () => {}, () => {});
  const ready = await env.H.ready;
  await flushMicrotasks();
  assert.equal(ready.backend, 'webgl2');
  assert.equal(ready.fallbackReason, 'wgpu-unsupported');
  assert.equal(env.H.backendKind(), 'webgl2');
  assert.equal(env.currentCanvas(), env.initialCanvas, 'must reuse original #c');
  env.H.stop();
});

test('default WebGL2 unavailable: invar:fatal (none, webgl2-failed), ready settles as none, host stopped, input not bound', async () => {
  for (const [search, reason, navigatorExtra] of [
    ['?INVAR_WEB_BACKEND=webgl2', 'webgl2-failed', null],
    ['', 'wgpu-unsupported+webgl2-failed', null],
    ['?INVAR_WEB_BACKEND=webgpu', 'wgpu-unsupported+webgl2-failed', null],
    ['', 'wgpu-mobile-fallback+webgl2-failed', { platform: 'iPhone', userAgent: 'Mozilla/5.0 (iPhone; CPU iPhone OS 18_0 like Mac OS X)' }],
  ]) {
    const env = createEnv({ search, mockGpu: null, nullWebgl2: true, navigatorExtra });
    let frameCalls = 0;
    assert.doesNotThrow(() => env.H.run('no-gl', () => { frameCalls++; }, () => {}, () => {}, () => {}, () => {}));
    const ready = await env.H.ready;
    await flushMicrotasks();
    assert.deepEqual({ ...ready }, { backend: 'none', fallbackReason: reason }, `search="${search}"`);
    assert.equal(env.H.backendKind(), 'none');
    assert.equal(env.H.stopped(), true, 'H.stop() ran');
    const fatal = env.events.filter((e) => e.type === 'invar:fatal');
    assert.equal(fatal.length, 1, 'told once');
    assert.equal(fatal[0].detail.backend, 'none');
    assert.equal(fatal[0].detail.reason, reason);
    assert.match(String(fatal[0].detail.error && fatal[0].detail.error.message), /WebGL2/);
    assert.equal(env.events.some((e) => e.type === 'invar:backend'), false, 'no backend switch told');
    assert.equal(env.initialCanvas.listeners.size, 0, 'setupInput() not run: no canvas listeners');
    assert.equal(env.rafs.length, 0, 'no frame asked for');
    env.H.requestFrame();
    assert.equal(env.rafs.length, 0, 'a stopped host asks for none');
    assert.equal(frameCalls, 0);
  }
  // control: WebGL2 there, the same page runs
  const env = createEnv({ search: '', mockGpu: null });
  env.H.run('gl', () => {}, () => {}, () => {}, () => {}, () => {});
  const ready = await env.H.ready;
  assert.equal(ready.backend, 'webgl2');
  assert.equal(env.H.stopped(), false);
  assert.equal(env.events.some((e) => e.type === 'invar:fatal'), false);
  assert.ok(env.initialCanvas.listeners.size > 0, 'input bound');
  env.H.stop();
});

test('companion split: explicit webgl2 and mobile auto-fallback make 0 host_webgpu.js requests and 0 navigator.gpu accesses', async () => {
  for (const [search, navigatorExtra, expectedReason] of [
    ['?INVAR_WEB_BACKEND=webgl2', null, null],
    ['', { platform: 'iPhone', userAgent: 'Mozilla/5.0 (iPhone; CPU iPhone OS 18_0 like Mac OS X)' }, 'wgpu-mobile-fallback'],
    ['?INVAR_WEB_BACKEND=auto', { platform: 'MacIntel', maxTouchPoints: 5 }, 'wgpu-mobile-fallback'],
  ]) {
    const gpu = makeMockGpu();
    const env = createEnv({ search, mockGpu: gpu, trackGpuAccess: true, navigatorExtra });
    let frameCalls = 0;
    env.H.run('default-gl', () => { frameCalls++; drawOneRect(env.H); }, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    await flushMicrotasks();
    assert.equal(ready.backend, 'webgl2');
    assert.equal(ready.fallbackReason, expectedReason);
    assert.equal(env.scriptRequests.length, 0, `expected 0 companion script requests for search="${search}"`);
    assert.equal(env.getGpuAccessCount(), 0, `expected 0 navigator.gpu accesses for search="${search}"`);
    assert.equal(gpu.requestAdapterCalls, 0);
    env.rafs.shift()(16);
    assert.equal(frameCalls, 1);
    env.H.stop();
  }
});

test('PR6 F6: companion 404, no-register, factory-throws, incomplete-factory, and timeout fall back losslessly to WebGL2 with single destroy()', async () => {
  for (const mode of ['404', 'no-register', 'factory-throws', 'incomplete-factory']) {
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu, companionMode: mode });
    let frameCalls = 0;
    env.H.run(`f6-${mode}`, () => { frameCalls++; drawOneRect(env.H); }, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    await flushMicrotasks();
    assert.equal(ready.backend, 'webgl2', `mode=${mode} must fall back to webgl2`);
    assert.equal(ready.fallbackReason, 'wgpu-module-load-error', `mode=${mode} fallbackReason`);
    assert.equal(env.H.backendKind(), 'webgl2');
    assert.equal(env.currentCanvas(), env.initialCanvas, 'F6 must reuse original #c');
    if (gpu.createdDevices.length > 0) {
      assert.equal(gpu.totalDestroyCalls, 1, `mode=${mode} must call device.destroy() exactly once`);
    }
    assert.equal(env.rafs.length, 1);
    env.rafs.shift()(16);
    assert.equal(frameCalls, 1, `mode=${mode} must still render frame on WebGL2`);
    assert.doesNotThrow(() => env.H.stop(), `mode=${mode} H.stop() must not throw`);
  }
  // Timeout path (hanging companion script)
  {
    const gpu = makeMockGpu();
    const env = createEnv({
      search: '?INVAR_WEB_BACKEND=webgpu&INVAR_WEBGPU_TIMEOUT_MS=40',
      mockGpu: gpu,
      companionMode: 'hang',
    });
    let frameCalls = 0;
    env.H.run('f6-timeout', () => { frameCalls++; drawOneRect(env.H); }, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    await flushMicrotasks();
    assert.equal(ready.backend, 'webgl2');
    assert.equal(ready.fallbackReason, 'wgpu-timeout');
    assert.equal(gpu.totalDestroyCalls, 1, 'companion timeout must call device.destroy() exactly once');
    env.rafs.shift()(16);
    assert.equal(frameCalls, 1);
    env.H.stop();
  }
});

test('PR6 F7: companion ABI mismatch falls back losslessly to WebGL2 and destroys early device once', async () => {
  const gpu = makeMockGpu();
  const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu, companionMode: 'abi-mismatch' });
  let frameCalls = 0;
  env.H.run('f7-abi', () => { frameCalls++; drawOneRect(env.H); }, () => {}, () => {}, () => {}, () => {});
  const ready = await env.H.ready;
  await flushMicrotasks();
  assert.equal(ready.backend, 'webgl2');
  assert.equal(ready.fallbackReason, 'wgpu-module-abi-mismatch');
  assert.equal(env.H.backendKind(), 'webgl2');
  assert.equal(env.currentCanvas(), env.initialCanvas);
  if (gpu.createdDevices.length > 0) {
    assert.equal(gpu.totalDestroyCalls, 1, 'ABI mismatch must call device.destroy() exactly once');
  }
  assert.equal(env.rafs.length, 1);
  env.rafs.shift()(16);
  assert.equal(frameCalls, 1);
  env.H.stop();
});

test('PR6 eager compile timeout, fail-fast vs hanging adapter, and late registration ignore', async () => {
  // 1. Hanging getCompilationInfo(): starts BEFORE H.run(), times out cleanly with wgpu-timeout and 1 destroy()
  {
    const gpu = makeMockGpu({ hangCompilationInfo: true });
    const env = createEnv({
      search: '?INVAR_WEB_BACKEND=webgpu&INVAR_WEBGPU_TIMEOUT_MS=30',
      mockGpu: gpu,
      companionMode: 'ok',
    });
    await flushMicrotasks(12);
    assert.ok(gpu.createShaderModuleCalls >= 1, 'core WGSL compile must start eagerly before H.run()');
    env.H.run('compile-hang', () => { drawOneRect(env.H); }, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    assert.equal(ready.backend, 'webgl2');
    assert.equal(ready.fallbackReason, 'wgpu-timeout');
    assert.equal(gpu.totalDestroyCalls, 1, 'hanging compile timeout must call device.destroy() exactly once');
    env.H.stop();
  }
  // 2. Companion 404 / ABI mismatch / throwing or incomplete factory vs hanging requestAdapter: fail-fast preserves module error (not wgpu-timeout), late reg ignored
  for (const [mode, wantReason] of [
    ['404', 'wgpu-module-load-error'],
    ['abi-mismatch', 'wgpu-module-abi-mismatch'],
    ['factory-throws', 'wgpu-module-load-error'],
    ['incomplete-factory', 'wgpu-module-load-error'],
  ]) {
    const gpu = makeMockGpu({ hangAdapter: true });
    const env = createEnv({
      search: '?INVAR_WEB_BACKEND=webgpu&INVAR_WEBGPU_TIMEOUT_MS=80',
      mockGpu: gpu,
      companionMode: mode,
    });
    env.H.run(`failfast-${mode}`, () => { drawOneRect(env.H); }, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    assert.equal(ready.backend, 'webgl2');
    assert.equal(ready.fallbackReason, wantReason, `mode=${mode} must fail-fast with ${wantReason}, not timeout`);
    // Late registration after settle/fallback must be completely ignored
    env.H._registerWebGPUFactory(4, () => { throw new Error('late factory must never be called'); });
    assert.equal(env.H.backendKind(), 'webgl2');
    env.H.stop();
  }
});

test('PR6 R2 P1 & P2-1: hanging popErrorScope wakes on H.stop / H.renderInit / H.shaderCreate with 1 destroy(), and renderInitAsync GL branch cancels preprobe', async () => {
  // 1a/1b/1c: hanging popErrorScope interrupted by H.stop(), H.renderInit(), H.shaderCreate()
  for (const kind of ['stop', 'renderInit', 'shaderCreate']) {
    const gpu = makeMockGpu({ hangPopErrorScope: true });
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu, companionMode: 'ok' });
    const initP = env.H.renderInitAsync(128, 128, 1);
    await flushMicrotasks(16);
    assert.equal(gpu.createdDevices.length, 1, `${kind}: device must be created before popErrorScope`);
    if (kind === 'stop') {
      env.H.stop();
    } else if (kind === 'renderInit') {
      env.H.renderInit(128, 128, 1);
    } else {
      env.H.shaderCreate(1, 'void main() {}');
    }
    let settled = false;
    let tId = 0;
    const res = await Promise.race([
      initP.then((r) => { settled = true; clearTimeout(tId); return r; }),
      new Promise((_, rej) => { tId = setTimeout(() => rej(new Error(`${kind}: renderInitAsync hung on popErrorScope`)), 200); }),
    ]);
    assert.equal(settled, true, `${kind}: renderInitAsync must resolve immediately`);
    assert.equal(gpu.totalDestroyCalls, 1, `${kind}: device.destroy() must be called exactly once`);
    if (kind === 'stop') {
      assert.equal(res.backend, 'none');
    } else {
      assert.equal(res.backend, 'webgl2');
    }
    env.H.stop();
  }
  // 2. renderInitAsync GL branch cancels an already-started preprobe and destroys its device once
  {
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu, companionMode: 'ok' });
    await flushMicrotasks(16);
    assert.equal(gpu.createdDevices.length, 1, 'preprobe should have created early device');
    env.win.location.search = '?INVAR_WEB_BACKEND=webgl2';
    const res = await env.H.renderInitAsync(128, 128, 1);
    assert.equal(res.backend, 'webgl2');
    assert.equal(gpu.totalDestroyCalls, 1, 'renderInitAsync GL branch must cancel preprobe and destroy device once');
    env.H.stop();
  }
});

test('PR6 preload & URL security: preloaded companion, query forwarding, same-origin __invarWebgpuUrl, cross-origin & query-param rejection', async () => {
  // Preloaded before host.js with working GPU
  {
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu, companionMode: 'preload' });
    assert.equal(env.win.__invarPendingWebGPU, undefined, 'host.js must consume and delete __invarPendingWebGPU');
    assert.equal(env.scriptRequests.length, 0, 'preloaded companion must not trigger a second <script> request');
    env.H.run('preload-ok', () => { drawOneRect(env.H); }, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    assert.equal(ready.backend, 'webgpu');
    assert.equal(ready.fallbackReason, null);
    assert.equal(env.scriptRequests.length, 0);
    env.H.stop();
  }
  // Preloaded before host.js without GPU -> clean fallback
  {
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: null, companionMode: 'preload' });
    assert.equal(env.scriptRequests.length, 0);
    env.H.run('preload-nogpu', () => { drawOneRect(env.H); }, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    assert.equal(ready.backend, 'webgl2');
    assert.equal(ready.fallbackReason, 'wgpu-unsupported');
    env.H.stop();
  }
  // Query forwarding from hostScriptSrc, and INVAR_WEBGPU_SCRIPT_URL query param is IGNORED (XSS protection)
  {
    const gpu = makeMockGpu();
    const env = createEnv({
      search: '?INVAR_WEB_BACKEND=webgpu&INVAR_WEBGPU_SCRIPT_URL=https%3A%2F%2Fevil.test%2Fsteal.js',
      mockGpu: gpu,
      hostScriptSrc: 'https://cdn.example.test/assets/host.js?v=42',
    });
    assert.deepEqual(env.scriptRequests, ['https://cdn.example.test/assets/host_webgpu.js?v=42']);
    env.H.stop();
  }
  // Same-origin globalThis.__invarWebgpuUrl override works
  {
    const gpu = makeMockGpu();
    const env = createEnv({
      search: '?INVAR_WEB_BACKEND=webgpu',
      mockGpu: gpu,
      hostScriptSrc: 'https://example.test/assets/host.12345678.js',
      inlineWebgpuUrl: './assets/host_webgpu.deadbeef.js',
    });
    assert.deepEqual(env.scriptRequests, ['https://example.test/assets/host_webgpu.deadbeef.js']);
    env.H.stop();
  }
  // Cross-origin globalThis.__invarWebgpuUrl is rejected (0 script requests, fallback wgpu-module-load-error)
  {
    const gpu = makeMockGpu();
    const env = createEnv({
      search: '?INVAR_WEB_BACKEND=webgpu',
      mockGpu: gpu,
      inlineWebgpuUrl: 'https://evil.example/host_webgpu.js',
    });
    assert.equal(env.scriptRequests.length, 0, 'cross-origin __invarWebgpuUrl must never inject <script>');
    env.H.run('xorigin', () => { drawOneRect(env.H); }, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    assert.equal(ready.backend, 'webgl2');
    assert.equal(ready.fallbackReason, 'wgpu-module-load-error');
    env.H.stop();
  }
  // Fallback relative path when document.currentScript.src is empty
  {
    const gpu = makeMockGpu();
    const env = createEnv({
      search: '?INVAR_WEB_BACKEND=webgpu',
      mockGpu: gpu,
      hostScriptSrc: '',
    });
    assert.deepEqual(env.scriptRequests, ['./host_webgpu.js']);
    env.H.stop();
  }
});

function findChromeForRealHttpTest() {
  const candidates = [
    process.env.INVAR_CHROME,
    process.env.CHROME_PATH,
    '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome',
    '/Applications/Chromium.app/Contents/MacOS/Chromium',
    '/usr/bin/google-chrome',
    '/usr/bin/chromium',
    '/usr/bin/chromium-browser',
  ].filter(Boolean);
  for (const c of candidates) {
    try {
      accessSync(c, fsConstants.X_OK);
      if (statSync(c).isFile()) return c;
    } catch {}
  }
  return null;
}

test('real-HTTP Chrome E2E: explicit WebGL2 0 requests, desktop default WebGPU, 404 fallback, ABI mismatch fallback, and preload', async (t) => {
  const chrome = findChromeForRealHttpTest();
  if (!chrome) {
    t.skip('No Chrome/Chromium binary available for real-HTTP E2E check');
    return;
  }
  const counts = { webgl2: 0, default: 0, f6: 0, f7: 0, preload: 0, lazy: 0 };
  let resolveResult, rejectResult;
  const resultPromise = new Promise((res, rej) => { resolveResult = res; rejectResult = rej; });

  const buildPage = (mode) => `<!doctype html><html><body>
<canvas id="c" width="128" height="128"></canvas><textarea id="ime"></textarea>
${mode === 'preload' ? '<script src="/host_webgpu.js?m=preload"></script>' : ''}
<script>
window.__errors = [];
window.addEventListener('error', (e) => window.__errors.push(String(e.message || e)));
window.addEventListener('unhandledrejection', (e) => window.__errors.push(String(e.reason || e)));
window.__gpuTouches = 0;
if (${JSON.stringify(mode)} === 'webgl2') {
  try {
    const desc = Object.getOwnPropertyDescriptor(Navigator.prototype, 'gpu') || Object.getOwnPropertyDescriptor(navigator, 'gpu');
    const origGet = desc && desc.get ? desc.get.bind(navigator) : () => (desc ? desc.value : undefined);
    Object.defineProperty(navigator, 'gpu', { configurable: true, get() { window.__gpuTouches++; return origGet(); } });
  } catch {}
}
</script>
<script src="/host.js?m=${mode}"></script>
<script>
(async () => {
  const H = window.__mbhost;
  let frames = 0;
  let firstPresentedCount = 0;
  let resolveFirstPresented = null;
  const firstPresentedP = new Promise((r) => { resolveFirstPresented = r; });
  H.addOnFirstPresented(() => {
    firstPresentedCount++;
    if (resolveFirstPresented) {
      const fn = resolveFirstPresented;
      resolveFirstPresented = null;
      fn();
    }
  });
  H.run('pr6-${mode}', () => {
    frames++;
    const b = new Float32Array(64);
    b[0] = 8; b[1] = 8; b[2] = 40; b[3] = 40; b[5] = 0;
    b[8] = 0.2; b[9] = 0.6; b[10] = 0.9; b[11] = 1;
    b[16] = 0; b[17] = 0; b[18] = 128; b[19] = 128;
    H.present(b, 1, 1, 1, 1);
  }, () => {}, () => {}, () => {}, () => {});
  await H.ready;
  let fpTimer = 0;
  const fpTimedOut = await Promise.race([
    firstPresentedP.then(() => false),
    new Promise((r) => { fpTimer = setTimeout(() => r(true), 15000); }),
  ]);
  clearTimeout(fpTimer);
  const live = H.backendInfo();
  const out = {
    mode: ${JSON.stringify(mode)},
    backend: live.backend,
    fallbackReason: live.fallbackReason,
    firstPresentedCount,
    fpTimedOut,
    frames,
    gpuTouches: window.__gpuTouches,
    pendingLeft: typeof window.__invarPendingWebGPU !== 'undefined',
    errors: window.__errors,
  };
  H.stop();
  parent.postMessage({ pr6Case: out }, '*');
})();
</script></body></html>`;

  const harnessHtml = `<!doctype html><html><body><script>
(async () => {
  let hasRealWebGpu = false;
  try {
    if (navigator.gpu && typeof navigator.gpu.requestAdapter === 'function') {
      const ad = (await navigator.gpu.requestAdapter({ powerPreference: 'high-performance' }).catch(() => null))
        || (await navigator.gpu.requestAdapter({}).catch(() => null));
      const info = ad && ad.info ? [ad.info.vendor, ad.info.architecture, ad.info.device, ad.info.description].filter(Boolean).join(' ') : '';
      const isSoftware = !!(ad && (ad.isFallbackAdapter === true || (ad.info && ad.info.isFallbackAdapter === true) || /llvmpipe|swiftshader|lavapipe|microsoft basic render/i.test(info)));
      hasRealWebGpu = !!(ad && !isSoftware);
    }
  } catch {}
  const cases = [
    ['webgl2', '/page?mode=webgl2&INVAR_WEB_BACKEND=webgl2'],
    ['default', '/page?mode=default'],
    ['f6', '/page?mode=f6&INVAR_WEB_BACKEND=webgpu'],
    ['f7', '/page?mode=f7&INVAR_WEB_BACKEND=webgpu'],
    ['preload', '/page?mode=preload&INVAR_WEB_BACKEND=webgpu'],
    ['lazy', '/page?mode=lazy&INVAR_WEB_BACKEND=webgpu'],
  ];
  const results = { hasRealWebGpu };
  for (const [name, url] of cases) {
    const res = await new Promise((resolve, reject) => {
      const timer = setTimeout(() => reject(new Error('timeout on ' + name)), 20000);
      const fr = document.createElement('iframe');
      const onMsg = (ev) => {
        if (ev.data && ev.data.pr6Case && ev.data.pr6Case.mode === name) {
          clearTimeout(timer);
          window.removeEventListener('message', onMsg);
          fr.remove();
          resolve(ev.data.pr6Case);
        }
      };
      window.addEventListener('message', onMsg);
      fr.src = url;
      document.body.appendChild(fr);
    });
    results[name] = res;
  }
  await fetch('/result', { method: 'POST', headers: { 'content-type': 'application/json' }, body: JSON.stringify(results) });
})();
</script></body></html>`;

  const server = http.createServer((req, res) => {
    const u = new URL(req.url, 'http://127.0.0.1');
    if (u.pathname === '/') {
      res.writeHead(200, { 'content-type': 'text/html; charset=utf-8' });
      res.end(harnessHtml);
      return;
    }
    if (u.pathname === '/page') {
      const mode = u.searchParams.get('mode') || 'default';
      res.writeHead(200, { 'content-type': 'text/html; charset=utf-8' });
      res.end(buildPage(mode));
      return;
    }
    if (u.pathname === '/host.js') {
      res.writeHead(200, { 'content-type': 'application/javascript; charset=utf-8' });
      res.end(hostSource);
      return;
    }
    if (u.pathname === '/host_webgpu.js') {
      const m = u.searchParams.get('m') || 'default';
      if (m in counts) counts[m]++;
      if (m === 'f6') {
        res.writeHead(404, { 'content-type': 'text/plain' });
        res.end('not found');
        return;
      }
      if (m === 'f7') {
        res.writeHead(200, { 'content-type': 'application/javascript; charset=utf-8' });
        res.end('window.__mbhost?._registerWebGPUFactory?.(999, () => ({}));');
        return;
      }
      res.writeHead(200, { 'content-type': 'application/javascript; charset=utf-8' });
      res.end(wgpuSource);
      return;
    }
    if (req.method === 'POST' && u.pathname === '/result') {
      const chunks = [];
      req.on('data', (c) => chunks.push(c));
      req.on('end', () => {
        res.writeHead(200, { 'content-type': 'text/plain' });
        res.end('ok');
        try { resolveResult(JSON.parse(Buffer.concat(chunks).toString('utf8'))); }
        catch (e) { rejectResult(e); }
      });
      return;
    }
    res.writeHead(404);
    res.end();
  });

  await new Promise((r) => server.listen(0, '127.0.0.1', r));
  const { port } = server.address();
  const userDataDir = mkdtempSync(path.join(os.tmpdir(), 'invar-pr6-chrome-'));
  const args = [
    '--headless=new',
    '--use-gl=angle',
    ...(process.platform === 'darwin'
      ? ['--use-angle=metal', '--enable-unsafe-webgpu']
      : ['--use-angle=swiftshader', '--enable-unsafe-swiftshader', '--disable-dev-shm-usage']),
    '--enable-webgl',
    '--ignore-gpu-blocklist',
    '--no-first-run',
    '--no-default-browser-check',
    '--disable-background-networking',
    `--user-data-dir=${userDataDir}`,
    `http://127.0.0.1:${port}/`,
  ];
  if (process.platform === 'linux') args.unshift('--no-sandbox');
  const child = spawn(chrome, args, { stdio: ['ignore', 'pipe', 'pipe'] });
  let chromeTimer = 0;
  try {
    const results = await Promise.race([
      resultPromise,
      new Promise((_, rej) => { chromeTimer = setTimeout(() => rej(new Error('PR6 Chrome E2E timed out after 60s')), 60000); }),
    ]);
    // 1. Explicit WebGL2: 0 requests to /host_webgpu.js, 0 navigator.gpu touches
    assert.equal(counts.webgl2, 0, 'explicit WebGL2 must make 0 HTTP requests to /host_webgpu.js');
    assert.equal(results.webgl2.fpTimedOut, false, 'explicit WebGL2 firstPresented timed out');
    assert.ok(results.webgl2.firstPresentedCount >= 1);
    assert.equal(results.webgl2.backend, 'webgl2');
    assert.equal(results.webgl2.fallbackReason, null);
    assert.equal(results.webgl2.gpuTouches, 0, 'explicit WebGL2 must not access navigator.gpu');
    assert.ok(results.webgl2.frames >= 1);
    assert.deepEqual(results.webgl2.errors, []);

    // 1b. Desktop default (no INVAR_WEB_BACKEND): WebGPU when hardware adapter is available, lossless WebGL2 fallback otherwise
    assert.equal(results.default.fpTimedOut, false, 'desktop default firstPresented timed out');
    assert.ok(results.default.firstPresentedCount >= 1);
    if (results.hasRealWebGpu) {
      assert.equal(results.default.backend, 'webgpu', 'desktop default must activate webgpu on hardware GPU');
      assert.equal(results.default.fallbackReason, null);
      assert.equal(counts.default, 1, 'desktop default must lazy-load /host_webgpu.js once');
    } else {
      assert.equal(results.default.backend, 'webgl2');
      assert.ok(
        results.default.fallbackReason === 'wgpu-unsupported'
          || results.default.fallbackReason === 'wgpu-no-adapter'
          || results.default.fallbackReason === 'wgpu-fallback-adapter',
        `unexpected desktop default fallbackReason without hardware GPU: ${results.default.fallbackReason}`
      );
      if (results.default.fallbackReason === 'wgpu-unsupported') {
        assert.equal(counts.default, 0, 'wgpu-unsupported default must make 0 HTTP requests to /host_webgpu.js');
      } else {
        assert.equal(counts.default, 1, 'desktop default with navigator.gpu must request /host_webgpu.js once');
      }
    }
    assert.ok(results.default.frames >= 1);
    assert.deepEqual(results.default.errors, []);

    // 2. F6 (404): lossless fallback to WebGL2 (when navigator.gpu exists, companion was requested once)
    assert.equal(results.f6.fpTimedOut, false, 'F6 firstPresented timed out');
    assert.ok(results.f6.firstPresentedCount >= 1);
    assert.equal(results.f6.backend, 'webgl2');
    assert.ok(
      results.f6.fallbackReason === 'wgpu-module-load-error' || results.f6.fallbackReason === 'wgpu-unsupported' || results.f6.fallbackReason === 'wgpu-no-adapter',
      `unexpected F6 fallbackReason: ${results.f6.fallbackReason}`
    );
    if (results.f6.fallbackReason !== 'wgpu-unsupported') {
      assert.equal(counts.f6, 1, 'F6 must request /host_webgpu.js exactly once');
    }
    assert.ok(results.f6.frames >= 1);
    assert.deepEqual(results.f6.errors, []);

    // 3. F7 (ABI mismatch): lossless fallback to WebGL2
    assert.equal(results.f7.fpTimedOut, false, 'F7 firstPresented timed out');
    assert.ok(results.f7.firstPresentedCount >= 1);
    assert.equal(results.f7.backend, 'webgl2');
    assert.ok(
      results.f7.fallbackReason === 'wgpu-module-abi-mismatch' || results.f7.fallbackReason === 'wgpu-unsupported' || results.f7.fallbackReason === 'wgpu-no-adapter',
      `unexpected F7 fallbackReason: ${results.f7.fallbackReason}`
    );
    if (results.f7.fallbackReason !== 'wgpu-unsupported') {
      assert.equal(counts.f7, 1, 'F7 must request /host_webgpu.js exactly once');
    }
    assert.ok(results.f7.frames >= 1);
    assert.deepEqual(results.f7.errors, []);

    // 4. Preload: exactly 1 HTTP request (from initial <script>, 0 duplicate from host.js)
    assert.equal(counts.preload, 1, 'preloaded companion must only be fetched once');
    assert.equal(results.preload.pendingLeft, false, '__invarPendingWebGPU must be consumed');
    assert.equal(results.preload.fpTimedOut, false, 'preload firstPresented timed out');
    assert.ok(results.preload.firstPresentedCount >= 1);
    if (results.hasRealWebGpu) {
      assert.equal(results.preload.backend, 'webgpu', `preloaded path must stay webgpu after first present (fallbackReason=${results.preload.fallbackReason})`);
      assert.equal(results.preload.fallbackReason, null);
    } else {
      assert.ok(results.preload.backend === 'webgpu' || results.preload.backend === 'webgl2');
    }
    assert.ok(results.preload.frames >= 1);
    assert.deepEqual(results.preload.errors, []);

    // 5. Lazy WebGPU: normal lazy load path (independently verified against hasRealWebGpu after first present)
    if (results.lazy.fallbackReason !== 'wgpu-unsupported') {
      assert.equal(counts.lazy, 1, 'lazy WebGPU must request /host_webgpu.js exactly once');
    }
    assert.equal(results.lazy.fpTimedOut, false, 'lazy firstPresented timed out');
    assert.ok(results.lazy.firstPresentedCount >= 1);
    if (results.hasRealWebGpu) {
      assert.equal(results.lazy.backend, 'webgpu', `lazy load must stay webgpu after first present (fallbackReason=${results.lazy.fallbackReason})`);
      assert.equal(results.lazy.fallbackReason, null);
    }
    assert.ok(results.lazy.frames >= 1);
    assert.deepEqual(results.lazy.errors, []);
  } finally {
    if (chromeTimer) clearTimeout(chromeTimer);
    try { child.kill('SIGKILL'); } catch {}
    if (typeof server.closeAllConnections === 'function') server.closeAllConnections();
    server.close();
    try { rmSync(userDataDir, { recursive: true, force: true }); } catch {}
  }
});

test('PR7 Opt1: cold start compiles invar-basic only; invar-core-full compiles lazily and falls back on compile error', async () => {
  // 1. Solid frame never compiles invar-core-full
  {
    const shaderLabels = [];
    const gpu = makeMockGpu();
    const origReq = gpu.gpu.requestAdapter.bind(gpu.gpu);
    gpu.gpu.requestAdapter = async () => {
      const a = await origReq();
      const origDev = a.requestDevice.bind(a);
      a.requestDevice = async () => {
        const d = await origDev();
        const origMod = d.createShaderModule.bind(d);
        d.createShaderModule = (desc) => {
          shaderLabels.push(desc && desc.label ? desc.label : 'unknown');
          return origMod(desc);
        };
        return d;
      };
      return a;
    };
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    let frames = 0;
    env.H.run('pr7-basic-only', () => { frames++; drawOneRect(env.H); }, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    await flushMicrotasks(12);
    assert.equal(ready.backend, 'webgpu');
    while (env.rafs.length > 0) env.rafs.shift()(16);
    await flushMicrotasks(12);
    assert.ok(frames >= 1);
    assert.ok(shaderLabels.includes('invar-basic'), 'cold start must compile invar-basic');
    assert.ok(!shaderLabels.includes('invar-core-full'), 'solid UI must not compile invar-core-full');
    env.H.stop();
  }

  // 2. First non-basic kind (kind=10 path) lazily compiles invar-core-full; compile error triggers lossless WebGL2 fallback
  {
    const shaderLabels = [];
    const gpu = makeMockGpu();
    const origReq = gpu.gpu.requestAdapter.bind(gpu.gpu);
    gpu.gpu.requestAdapter = async () => {
      const a = await origReq();
      const origDev = a.requestDevice.bind(a);
      a.requestDevice = async () => {
        const d = await origDev();
        const origMod = d.createShaderModule.bind(d);
        d.createShaderModule = (desc) => {
          const label = desc && desc.label ? desc.label : 'unknown';
          shaderLabels.push(label);
          if (label === 'invar-core-full') {
            return {
              async getCompilationInfo() {
                return { messages: [{ type: 'error', lineNum: 1, linePos: 1, message: 'injected lazy core error' }] };
              },
            };
          }
          return origMod(desc);
        };
        return d;
      };
      return a;
    };
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    let phase = 0;
    env.H.run('pr7-lazy-core-err', () => {
      if (phase === 0) {
        drawOneRect(env.H);
      } else {
        const buf = new Float32Array(64);
        buf[0] = 10; buf[1] = 10; buf[2] = 60; buf[3] = 40;
        buf[4] = 2; buf[5] = 10; // kind=10 requires invar-core-full
        buf[8] = 1; buf[9] = 0.2; buf[10] = 0.2; buf[11] = 1;
        buf[12] = 0; buf[13] = 0; buf[14] = 1; buf[15] = 1;
        buf[16] = 0; buf[17] = 0; buf[18] = 300; buf[19] = 200;
        env.H.present(buf, 1, 0.1, 0.1, 0.1);
      }
    }, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    await flushMicrotasks(12);
    assert.equal(ready.backend, 'webgpu');
    while (env.rafs.length > 0) env.rafs.shift()(16);
    await flushMicrotasks(12);
    assert.equal(env.H.backendKind(), 'webgpu');
    assert.ok(!shaderLabels.includes('invar-core-full'));

    phase = 1;
    env.H.requestFrame();
    while (env.rafs.length > 0) env.rafs.shift()(32);
    await flushMicrotasks(16);
    assert.ok(shaderLabels.includes('invar-core-full'), 'kind=10 must trigger lazy invar-core-full compilation');
    assert.equal(env.H.backendKind(), 'webgl2', 'lazy invar-core-full compile error must fall back to WebGL2');
    assert.equal(env.H.backendInfo().fallbackReason, 'wgpu-shader-compile-error');
    assert.equal(gpu.totalDestroyCalls, 1, 'lazy core compile error fallback must destroy device once');
    env.H.stop();
  }
});

test('PR7 Opt3 & Opt4: cv/swapTex omit COPY_SRC|COPY_DST, directSwap repeats on whole frames, and mipmaps coalesce', async () => {
  const texUsages = [];
  let submitCount = 0;
  let copyTexCount = 0;
  const gpu = makeMockGpu();
  const origReq = gpu.gpu.requestAdapter.bind(gpu.gpu);
  gpu.gpu.requestAdapter = async () => {
    const a = await origReq();
    const origDev = a.requestDevice.bind(a);
    a.requestDevice = async () => {
      const d = await origDev();
      const origTex = d.createTexture.bind(d);
      d.createTexture = (desc) => {
        texUsages.push({ size: desc.size, format: desc.format, usage: desc.usage, mips: desc.mipLevelCount || 1 });
        return origTex(desc);
      };
      const origEnc = d.createCommandEncoder.bind(d);
      d.createCommandEncoder = () => {
        const enc = origEnc();
        const origCopy = enc.copyTextureToTexture.bind(enc);
        enc.copyTextureToTexture = (...args) => { copyTexCount++; return origCopy(...args); };
        return enc;
      };
      const origSubmit = d.queue.submit.bind(d.queue);
      d.queue.submit = (cbs) => { submitCount++; return origSubmit(cbs); };
      return d;
    };
    return a;
  };

  const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
  let frameIdx = 0;
  env.H.run('pr7-opt34', () => {
    frameIdx++;
    if (frameIdx === 2) {
      env.H.renderDirty(10, 10, 40, 40);
    }
    drawOneRect(env.H);
  }, () => {}, () => {}, () => {}, () => {});
  const ready = await env.H.ready;
  await flushMicrotasks(12);
  assert.equal(ready.backend, 'webgpu');

  // Frame 1: whole frame uses directSwap (no cv allocated)
  while (env.rafs.length > 0) env.rafs.shift()(16);
  await flushMicrotasks(12);
  const bgraBefore = texUsages.filter((t) => t.format === 'bgra8unorm');
  assert.equal(bgraBefore.length, 0, 'Frame 1 directSwap must not allocate bgra8unorm cv');

  // Frame 2: partial dirty materializes cv without COPY_SRC (0x01) or COPY_DST (0x02)
  env.H.requestFrame();
  while (env.rafs.length > 0) env.rafs.shift()(32);
  await flushMicrotasks(12);
  const cvTex = texUsages.find((t) => t.format === 'bgra8unorm');
  assert.ok(cvTex, 'partial dirty frame must allocate cv');
  assert.equal(cvTex.usage & 0x03, 0, 'cv texture must omit COPY_SRC and COPY_DST');
  assert.equal(copyTexCount, 0, 'present must use blit pass instead of copyTextureToTexture');

  // Opt 4: 5 RGBA texture uploads (64x64, mips=7) in one tick coalesce into 1 batched mipmap submit (not 5)
  const submitsBefore = submitCount;
  const raw = new Uint8Array(16 + 64 * 64 * 4);
  raw.set([77, 66, 82, 65, 87, 80, 82, 69, 64, 0, 0, 0, 64, 0, 0, 0], 0);
  for (let i = 0; i < 5; i++) {
    env.H.imageLoadBytes(raw, 0);
  }
  assert.equal(submitCount, submitsBefore, 'mipmap generation must not eagerly submit synchronously per image upload');
  await flushMicrotasks(12);
  assert.equal(submitCount, submitsBefore + 1, '5 pending mipmaps must coalesce into 1 single queue.submit');
  env.H.requestFrame();
  while (env.rafs.length > 0) env.rafs.shift()(48);
  await flushMicrotasks(12);
  assert.equal(submitCount, submitsBefore + 2, 'subsequent frame present adds only 1 queue.submit');
  env.H.stop();
});

test('PR7 P1-1 & P1-3: imageFree after upload and bitmap cpuFail before mipmap flush cancel entry with zero createView-after-destroy', async () => {
  for (const mode of ['freeAfterUpload', 'cpuFail']) {
    let created = 0;
    let destroyed = 0;
    let submitCount = 0;
    let passes = 0;
    let createViewAfterDestroy = 0;
    const gpu = makeMockGpu();
    const origReq = gpu.gpu.requestAdapter.bind(gpu.gpu);
    gpu.gpu.requestAdapter = async () => {
      const a = await origReq();
      const origDev = a.requestDevice.bind(a);
      a.requestDevice = async () => {
        const d = await origDev();
        const origTex = d.createTexture.bind(d);
        d.createTexture = (desc) => {
          const tex = origTex(desc);
          created++;
          let isDestroyed = false;
          const origDestroy = tex.destroy ? tex.destroy.bind(tex) : () => {};
          const origView = tex.createView.bind(tex);
          tex.destroy = () => { isDestroyed = true; destroyed++; return origDestroy(); };
          tex.createView = (...va) => {
            if (isDestroyed) createViewAfterDestroy++;
            return origView(...va);
          };
          return tex;
        };
        const origEnc = d.createCommandEncoder.bind(d);
        d.createCommandEncoder = () => {
          const enc = origEnc();
          const origRP = enc.beginRenderPass.bind(enc);
          enc.beginRenderPass = (a2) => { passes++; return origRP(a2); };
          return enc;
        };
        const origSubmit = d.queue.submit.bind(d.queue);
        d.queue.submit = (cbs) => { submitCount++; return origSubmit(cbs); };
        return d;
      };
      return a;
    };

    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    env.win.createImageBitmap = async () => ({ width: 64, height: 64, close() {} });
    env.win.OffscreenCanvas = class { getContext() { return null; } };
    env.H.run(`pr7-p1-1-${mode}`, () => drawOneRect(env.H), () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    await flushMicrotasks(12);
    assert.equal(ready.backend, 'webgpu');
    while (env.rafs.length > 0) env.rafs.shift()(16);
    await flushMicrotasks(12);

    created = 0; destroyed = 0; passes = 0;
    const submitsBefore = submitCount;
    const raw = new Uint8Array(16 + 64 * 64 * 4);
    raw.set([77, 66, 82, 65, 87, 80, 82, 69, 64, 0, 0, 0, 64, 0, 0, 0], 0);
    const id = env.H.imageLoadBytes(mode === 'cpuFail' ? new Uint8Array([137, 80, 78, 71]) : raw, 0);
    if (mode === 'freeAfterUpload') {
      env.win.queueMicrotask(() => env.H.imageFree(id));
    }
    await flushMicrotasks(32);
    assert.equal(created, 1, `${mode}: texture must actually be uploaded before cleanup`);
    assert.equal(destroyed, 1, `${mode}: texture must be destroyed`);
    assert.equal(createViewAfterDestroy, 0, `${mode}: destroyed texture must never receive createView()`);
    assert.equal(passes, 0, `${mode}: cancelled mipmap must encode 0 render passes`);
    assert.equal(submitCount, submitsBefore, `${mode}: cancelled mipmap must produce 0 extra queue.submit calls`);
    assert.equal(env.H.backendKind(), 'webgpu');
    env.H.stop();
  }
});

test('PR7 R2 P1-1/P1-2/P1-4/P1-5/P2-2: stale ABI-1 fallback, kind=8 520-child UBO grow safety, unified fullCoreMod fault paths, and resize readback invalidation', async () => {
  // 1. Stale cached ABI-1 companion must be rejected cleanly with wgpu-module-abi-mismatch
  {
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu, companionMode: 'abi-v1-stale' });
    env.H.run('pr7-abi-v1', () => drawOneRect(env.H), () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    assert.equal(ready.backend, 'webgl2');
    assert.equal(ready.fallbackReason, 'wgpu-module-abi-mismatch');
    env.H.stop();
  }

  // 2. kind=8 with 520 alternating slot23=-1/0 children: zero dead-buffer binds and zero past-end UBO offsets
  {
    const count = 520;
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    await flushMicrotasks(12);
    const d = gpu.createdDevices[0];
    let binds = [];
    let submits = [];
    d.createBindGroup = ({ entries }) => entries[0].resource;
    const origBuf = d.createBuffer.bind(d);
    d.createBuffer = (a) => ({ ...origBuf(a), size: a.size, destroy() { this.dead = true; } });
    const origEnc = d.createCommandEncoder.bind(d);
    d.createCommandEncoder = () => {
      const e = origEnc();
      const rp = e.beginRenderPass.bind(e);
      e.beginRenderPass = (rd) => ({
        ...rp(rd),
        setBindGroup(i, g, o) { if (i === 0 && g && g.size === 624) binds.push([g.buffer, o[0]]); },
      });
      return e;
    };
    d.queue.submit = () => {
      submits.push({
        dead: binds.filter(([b]) => b.dead).length,
        pastEnd: binds.filter(([b, o]) => o + 624 > b.size).length,
      });
      binds = [];
    };
    env.H.run('pr7-lens-520', () => {}, () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(20);
    submits = [];
    const lens = new Float32Array(64);
    lens[0] = 20; lens[1] = 20; lens[2] = 88; lens[3] = 88; lens[5] = 8;
    lens[8] = 1; lens[9] = 1; lens[10] = 1; lens[11] = 1;
    lens[12] = count; lens[14] = 8; lens[15] = 1;
    lens[16] = 0; lens[17] = 0; lens[18] = 300; lens[19] = 200;
    const buf = new Float32Array(64 * (count + 1));
    buf.set(lens, 0);
    for (let i = 1; i <= count; i++) {
      const b = i * 64;
      buf[b] = 25 + (i % 50); buf[b + 1] = 30 + Math.floor(i / 50); buf[b + 2] = 20; buf[b + 3] = 20;
      buf[b + 5] = 0; buf[b + 8] = 0.5; buf[b + 9] = 0.5; buf[b + 10] = 0.5; buf[b + 11] = 1;
      buf[b + 16] = 0; buf[b + 17] = 0; buf[b + 18] = 300; buf[b + 19] = 200;
      buf[b + 23] = (i % 2) ? -1 : 0;
    }
    for (let i = 0; i < 4; i++) {
      env.H.present(buf, count + 1, 1, 1, 1);
      await flushMicrotasks(30);
      if (submits.length > 0) break;
    }
    assert.ok(submits.length >= 1, '520-child lens frame must submit');
    assert.equal(submits[0].dead, 0, 'submitted encoder must bind 0 destroyed UBO buffers');
    assert.equal(submits[0].pastEnd, 0, 'submitted encoder must have 0 out-of-range UBO offsets');
    env.H.stop();
  }

  // 3. Unified fullCoreMod: race (mods===1), asyncThrow (no TypeError), syncThrow/syncReject/syncHang -> webgl2 + destroy===1
  for (const mode of ['race', 'asyncThrow', 'syncThrow', 'syncReject', 'syncHang']) {
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu&INVAR_WEBGPU_TIMEOUT_MS=40', mockGpu: gpu });
    env.H.run(`pr7-core-${mode}`, () => {}, () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(16);
    const d = gpu.createdDevices[0];
    const origMod = d.createShaderModule.bind(d);
    let mods = 0;
    const never = new Promise(() => {});
    d.createShaderModule = (a) => {
      if (a.label !== 'invar-core-full') return origMod(a);
      mods++;
      if (mode.endsWith('Throw')) throw new Error('sync shader fail');
      return {
        getCompilationInfo() {
          if (mode === 'syncReject') return Promise.reject(new Error('rejected'));
          return never;
        },
      };
    };
    const b = new Float32Array(64);
    b[0] = 1; b[1] = 1; b[2] = 10; b[3] = 10; b[4] = 2; b[5] = 10;
    b[8] = 1; b[9] = 0; b[10] = 0; b[11] = 1;
    b[16] = 0; b[17] = 0; b[18] = 100; b[19] = 100;
    if (mode === 'asyncThrow' || mode === 'race') {
      assert.doesNotThrow(() => env.H.present(b, 1, 0, 0, 0), `${mode}: H.present must not throw synchronously`);
    }
    if (mode.startsWith('sync') || mode === 'race') {
      env.H.layerRender(12, 64, 64, 1, b, 1);
    }
    await new Promise((r) => setTimeout(r, 80));
    assert.equal(mods, 1, `${mode}: must create at most 1 invar-core-full module`);
    assert.equal(env.H.backendKind(), 'webgl2', `${mode}: must fall back to webgl2`);
    assert.equal(gpu.totalDestroyCalls, 1, `${mode}: must destroy device exactly once`);
    env.H.stop();
  }

  // 4. Canvas resize via renderInitAsync(90, 60, 1) must invalidate prior 640x400 cv readback
  {
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    env.H.run('pr7-resize-readback', () => {}, () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(16);
    env.H.renderDirty(5, 5, 50, 50);
    drawOneRect(env.H);
    await flushMicrotasks(12);
    const px1 = await env.H.renderPixelsAsync();
    assert.ok(px1 && px1.w === 640 && px1.h === 400);
    await env.H.renderInitAsync(90, 60, 1);
    const px2 = await env.H.renderPixelsAsync();
    assert.equal(px2, null, 'renderPixelsAsync after resize before new present must return null');
    env.H.stop();
  }

  // 5. R2 P1: kind=8 with 510 [0, 9] pairs + glass backdrop -> submitted encoder never samples unwritten texture
  {
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    env.H.run('pr7-r2-lens-glass', () => {}, () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(16);
    const d = gpu.createdDevices[0];
    const origTex = d.createTexture.bind(d);
    let uid = 0;
    d.createTexture = (a) => { const id = ++uid; return { ...origTex(a), createView: () => ({ id }) }; };
    d.createBindGroup = ({ entries }) => entries;
    d.createRenderPipeline = (desc) => desc;
    d.createRenderPipelineAsync = async (desc) => desc;
    const encs = [];
    const origEnc = d.createCommandEncoder.bind(d);
    d.createCommandEncoder = () => {
      const e = origEnc();
      const rec = { written: new Set(), glass: [], submitted: false };
      encs.push(rec);
      return {
        ...e,
        beginRenderPass(a) {
          const p = e.beginRenderPass(a);
          let pipe, back;
          rec.written.add(a.colorAttachments[0].view.id);
          return {
            ...p,
            setPipeline(v) { pipe = v; },
            setBindGroup(i, entries) { if (i === 2) back = entries && entries[0] && entries[0].resource && entries[0].resource.id; },
            draw() { if (pipe && pipe.fragment && pipe.fragment.constants && pipe.fragment.constants.ONE_KIND === 5) rec.glass.push(back); },
          };
        },
        finish() { return rec; },
      };
    };
    d.queue.submit = (arr) => arr.forEach((r) => { r.submitted = true; });

    const mk = (x, y, w, h, k, tid = 0) => {
      const b = new Float32Array(64);
      b[0] = x; b[1] = y; b[2] = w; b[3] = h; b[5] = k;
      b[8] = 0.5; b[9] = 0.5; b[10] = 0.5; b[11] = 1;
      b[16] = 0; b[17] = 0; b[18] = 300; b[19] = 200; b[20] = tid;
      return b;
    };
    const glass = mk(200, 36, 60, 60, 5, -2); glass[6] = 1; glass[7] = 3; glass[11] = 0.3;
    const lens = mk(20, 20, 88, 88, 8); lens[14] = 8; lens[15] = 1;
    const scene = [mk(188, 25, 90, 90, 0), glass, lens];
    for (let i = 1; i <= 510; i++) {
      scene.push(mk(25 + (i % 50), 30 + Math.floor(i / 50), 20, 20, 0), mk(45, 40, 10, 10, 9));
    }
    lens[12] = scene.length - 3;
    const buf = new Float32Array(scene.length * 64);
    scene.forEach((b, i) => buf.set(b, 64 * i));
    for (let i = 0; i < 4; i++) {
      env.H.present(buf, scene.length, 1, 1, 1);
      await flushMicrotasks(30);
      if (encs.some((e) => e.submitted)) break;
    }
    const sub = encs.find((e) => e.submitted);
    assert.ok(sub, '510-pair [0,9] lens + glass frame must submit');
    assert.deepEqual(sub.glass.filter((v) => !sub.written.has(v)), [], 'submitted encoder must never sample unwritten glass texture');
    env.H.stop();
  }

  // 6. R2 P2-1 & P2-2: mipmap submit/createView fault recovery + runtime DPR/size change invalidation
  for (const fault of ['microSubmit', 'layerSubmit', 'meshSubmit', 'createView']) {
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    env.H.run(`pr7-r2-mip-${fault}`, () => {}, () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(16);
    const d = gpu.createdDevices[0];
    const origEnc = d.createCommandEncoder.bind(d);
    const origTex = d.createTexture.bind(d);
    let failed = false, mips = 0;
    d.createTexture = (a) => {
      const t = origTex(a);
      return {
        ...t,
        createView(o) {
          if (!failed && fault === 'createView' && o && o.baseMipLevel === 1) { failed = true; throw new Error('once'); }
          return { mip: o && o.baseMipLevel };
        },
      };
    };
    d.createCommandEncoder = () => {
      const e = origEnc();
      let mip = 0;
      return {
        ...e,
        beginRenderPass(a) { if (a.colorAttachments[0].view && a.colorAttachments[0].view.mip > 0) mip++; return e.beginRenderPass(a); },
        finish: () => ({ mip }),
      };
    };
    d.queue.submit = (arr) => {
      if (!failed && fault.endsWith('Submit')) { failed = true; throw new Error('once'); }
      mips += arr[0].mip;
    };
    const raw = new Uint8Array(16 + 64 * 64 * 4);
    raw.set([77, 66, 82, 65, 87, 80, 82, 69, 64, 0, 0, 0, 64, 0, 0, 0], 0);
    const id = env.H.imageLoadBytes(raw, 0);
    env.win.queueMicrotask(() => {
      const r0 = new Float32Array(64); r0[2] = 15; r0[3] = 15; r0[11] = 1; r0[18] = 32; r0[19] = 32;
      if (fault === 'layerSubmit') env.H.layerRender(8, 32, 32, 1, r0, 1);
      if (fault === 'meshSubmit') env.H.meshDrawBatch(8, 32, 32, 1, null, 0, null, 0, null, 0);
    });
    await flushMicrotasks(32);
    const b = new Float32Array(64); b[2] = 4; b[3] = 4; b[5] = 4; b[11] = 1; b[14] = 1; b[15] = 1; b[18] = 100; b[19] = 100; b[20] = id;
    env.H.present(b, 1, 1, 1, 1);
    await flushMicrotasks(32);
    assert.equal(failed, true, `${fault}: injected fault must trigger`);
    assert.equal(mips, 6, `${fault}: all 6 mip levels must recover and complete`);
    env.H.stop();
  }

  {
    const gpu = makeMockGpu();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    env.H.run('pr7-r2-dpr', () => {}, () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(16);
    env.H.renderDirty(5, 5, 50, 50);
    drawOneRect(env.H);
    await flushMicrotasks(12);
    // An unchanged window skips even the group-header scan until the DPR changes.
    env.H.renderDirty(0, 0, 0, 0);
    const unread = new Proxy({}, { get() { throw new Error('quiet WebGPU frame scanned for groups'); } });
    assert.equal(env.H.present(unread, 1, 1, 1, 1), 'quiet');
    env.win.devicePixelRatio = 1;
    env.currentCanvas().getBoundingClientRect = () => ({ width: 640, height: 400, left: 0, top: 0 });
    env.resizeObservers.at(-1).cb();
    env.rafs.shift()(16);
    await flushMicrotasks(16);
    assert.equal(await env.H.renderPixelsAsync(), null, 'DPR change must invalidate stale cv readback before new present');
    env.H.renderDirty(10, 10, 0, 0);
    const stAfterDpr = drawOneRect(env.H);
    assert.ok(stAfterDpr === 'presented' || stAfterDpr === 'pending-scope', `DPR change must force redraw instead of returning quiet, got ${stAfterDpr}`);
    env.H.stop();
  }
});

test('PR7 P1-2: readCanvasRgbaAsync returns null instead of stale cv when redraw after directSwap defers', async () => {
  let copyToBufCalls = 0;
  let holdKind10 = true;
  const gpu = makeMockGpu();
  const origReq = gpu.gpu.requestAdapter.bind(gpu.gpu);
  gpu.gpu.requestAdapter = async () => {
    const a = await origReq();
    const origDev = a.requestDevice.bind(a);
    a.requestDevice = async () => {
      const d = await origDev();
      const origPipe = d.createRenderPipelineAsync.bind(d);
      d.createRenderPipelineAsync = (desc) => {
        const k = desc && desc.fragment && desc.fragment.constants ? desc.fragment.constants.ONE_KIND : -1;
        if (holdKind10 && k === 10) return new Promise(() => {});
        return origPipe(desc);
      };
      const origEnc = d.createCommandEncoder.bind(d);
      d.createCommandEncoder = () => {
        const enc = origEnc();
        const origCopyBuf = enc.copyTextureToBuffer.bind(enc);
        enc.copyTextureToBuffer = (...a2) => { copyToBufCalls++; return origCopyBuf(...a2); };
        return enc;
      };
      return d;
    };
    return a;
  };

  const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu&INVAR_WEBGPU_TIMEOUT_MS=5000', mockGpu: gpu });
  let phase = 0;
  env.H.run('pr7-p1-2-stale-cv', () => {
    if (phase === 0) {
      // Partial dirty materializes cv (cvOk = true)
      env.H.renderDirty(0, 0, 50, 50);
      drawOneRect(env.H);
    } else if (phase === 1) {
      // Whole frame uses directSwap -> sets cvOk = false while cv still exists
      env.H.renderDirty(0, 0, -1, -1);
      drawOneRect(env.H);
    } else {
      // Whole frame with pending kind=10 -> defers, leaving cvOk = false
      const buf = new Float32Array(64);
      buf[0] = 10; buf[1] = 10; buf[2] = 60; buf[3] = 40;
      buf[4] = 2; buf[5] = 10;
      buf[8] = 1; buf[9] = 0.2; buf[10] = 0.2; buf[11] = 1;
      buf[12] = 0; buf[13] = 0; buf[14] = 1; buf[15] = 1;
      buf[16] = 0; buf[17] = 0; buf[18] = 300; buf[19] = 200;
      env.H.present(buf, 1, 0.1, 0.1, 0.1);
    }
  }, () => {}, () => {}, () => {}, () => {});

  const ready = await env.H.ready;
  await flushMicrotasks(12);
  assert.equal(ready.backend, 'webgpu');

  // Phase 0: materialize cv
  while (env.rafs.length > 0) env.rafs.shift()(16);
  await flushMicrotasks(12);
  // Phase 1: directSwap invalidates cvOk while keeping cv
  phase = 1;
  env.H.requestFrame();
  while (env.rafs.length > 0) env.rafs.shift()(32);
  await flushMicrotasks(12);
  // Phase 2: deferred present keeps lastKept with pending kind=10 and cvOk=false
  phase = 2;
  env.H.requestFrame();
  while (env.rafs.length > 0) env.rafs.shift()(48);
  await flushMicrotasks(12);

  copyToBufCalls = 0;
  const px = await env.H.renderPixelsAsync();
  assert.equal(px, null, 'renderPixelsAsync must return null when redraw after directSwap defers instead of reading stale cv');
  assert.equal(copyToBufCalls, 0, 'must not issue copyTextureToBuffer on stale cv');
  env.H.stop();
});

test('PR7 R3 P2-1: pending/failed mipmaps bind level-0 view during draw and invalidate surfaces once retry completes', async () => {
  const gpu = makeMockGpu();
  let imgTex = null;
  let mipL1Throws = 1;
  const boundViewsPerDraw = [];
  const origReq = gpu.gpu.requestAdapter.bind(gpu.gpu);
  gpu.gpu.requestAdapter = async () => {
    const a = await origReq();
    const origDev = a.requestDevice.bind(a);
    a.requestDevice = async () => {
      const d = await origDev();
      const origTex = d.createTexture.bind(d);
      d.createTexture = (desc) => {
        const t = origTex(desc);
        const tw = desc && desc.size ? (Array.isArray(desc.size) ? desc.size[0] : desc.size.width) : 0;
        const th = desc && desc.size ? (Array.isArray(desc.size) ? desc.size[1] : desc.size.height) : 0;
        if (desc && desc.mipLevelCount > 1 && tw === 64 && th === 64) {
          imgTex = t;
          const origView = t.createView.bind(t);
          t.createView = (vd) => {
            if (vd && vd.baseMipLevel === 1 && mipL1Throws > 0) {
              mipL1Throws--;
              throw new Error('simulated L1 createView fault');
            }
            const v = origView(vd);
            v._vd = vd || null;
            v._tex = t;
            return v;
          };
        }
        return t;
      };
      const origBg = d.createBindGroup.bind(d);
      d.createBindGroup = (desc) => {
        const bg = origBg(desc);
        if (desc && Array.isArray(desc.entries)) {
          for (const e of desc.entries) {
            if (e && e.resource && e.resource._tex === imgTex) {
              bg._sampledImgView = e.resource._vd;
            }
          }
        }
        return bg;
      };
      const origEnc = d.createCommandEncoder.bind(d);
      d.createCommandEncoder = () => {
        const enc = origEnc();
        const origBegin = enc.beginRenderPass.bind(enc);
        enc.beginRenderPass = (desc) => {
          const p = origBegin(desc);
          let curImgView = undefined;
          const origSetBg = p.setBindGroup.bind(p);
          p.setBindGroup = (slot, bg, ...rest) => {
            if (bg && bg._sampledImgView !== undefined) curImgView = bg._sampledImgView;
            return origSetBg(slot, bg, ...rest);
          };
          const origDraw = p.draw.bind(p);
          p.draw = (vc, ...rest) => {
            if (vc === 6 && curImgView !== undefined) boundViewsPerDraw.push(curImgView);
            return origDraw(vc, ...rest);
          };
          return p;
        };
        return enc;
      };
      return d;
    };
    return a;
  };

  const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
  env.H.run('pr7-r3-mip-view0', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  await flushMicrotasks(16);

  const raw = new Uint8Array(16 + 64 * 64 * 4);
  raw.set([77, 66, 82, 65, 87, 80, 82, 69, 64, 0, 0, 0, 64, 0, 0, 0], 0);
  raw.fill(200, 16);
  const tid = env.H.imageLoadBytes(raw, 0);
  assert.ok(tid > 0, 'imageLoadBytes must return positive texture id');

  const drawImg = () => {
    const b = inst(10, 10, 64, 64, 4);
    b[8] = 1; b[9] = 1; b[10] = 1; b[11] = 1;
    b[12] = 0; b[13] = 0; b[14] = 1; b[15] = 1;
    b[20] = tid;
    return env.H.present(b, 1, 0, 0, 0);
  };

  // Frame 1 runs in the microtask right after upload queues pendingMipmaps (before flush):
  // L1 createView throws during coalesced mipmap pass; draw must bind level-0 view only.
  let st1 = null;
  env.win.queueMicrotask(() => {
    assert.ok(imgTex !== null, '64x64 mipmapped image must be created on upload microtask');
    env.H.renderDirty(0, 0, 100, 100);
    st1 = drawImg();
  });
  await flushMicrotasks(20);
  assert.ok(st1 === 'presented' || st1 === 'pending-scope', `frame 1 must present, got ${st1}`);
  assert.equal(boundViewsPerDraw.length, 1, 'frame 1 must sample the image once');
  assert.ok(boundViewsPerDraw[0] && boundViewsPerDraw[0].baseMipLevel === 0 && boundViewsPerDraw[0].mipLevelCount === 1, 'frame 1 must bind level-0 view while mipmaps are pending');
  assert.ok(env.rafs.length > 0, 'completed mipmap retry must request a redraw frame');

  // Frame 2 with empty dirty: must NOT return quiet, and must now bind the full mipmap view (null descriptor).
  env.H.renderDirty(10, 10, 0, 0);
  const st2 = drawImg();
  assert.ok(st2 === 'presented' || st2 === 'pending-scope', `frame 2 after mip retry must redraw, got ${st2}`);
  assert.equal(boundViewsPerDraw.length, 2, 'frame 2 must redraw the image');
  assert.equal(boundViewsPerDraw[1], null, 'frame 2 must bind full mipmap view once mipmaps are ready');
  env.H.stop();

  // Negative control: if creating the single-level L0 view always throws while mipmaps are
  // pending/degraded, neither present() nor layerRender() may fall back to the multi-level view.
  for (const mode of ['frame', 'layer']) {
    const gpu2 = makeMockGpu();
    let multiLevelImageDraws = 0;
    const origReq2 = gpu2.gpu.requestAdapter.bind(gpu2.gpu);
    gpu2.gpu.requestAdapter = async () => {
      const a = await origReq2();
      const origDev = a.requestDevice.bind(a);
      a.requestDevice = async () => {
        const d = await origDev();
        const origTex = d.createTexture.bind(d);
        d.createTexture = (desc) => {
          const t = origTex(desc);
          const mipCount = (desc && desc.mipLevelCount) || 1;
          const origView = t.createView.bind(t);
          t.createView = (vd) => {
            if (mipCount > 1 && vd && vd.baseMipLevel === 0 && vd.mipLevelCount === 1) {
              throw new Error('simulated persistent L0 view fault');
            }
            if (mipCount > 1 && vd && vd.baseMipLevel === 1) {
              throw new Error('simulated persistent L1 view fault');
            }
            const v = origView(vd);
            v._levels = (vd && vd.mipLevelCount) || mipCount;
            v._isImg = mipCount > 1;
            return v;
          };
          return t;
        };
        const origBg = d.createBindGroup.bind(d);
        d.createBindGroup = (desc) => {
          const bg = origBg(desc);
          if (desc && Array.isArray(desc.entries)) {
            for (const e of desc.entries) {
              if (e && e.resource && e.resource._isImg) bg._imgLevels = e.resource._levels;
            }
          }
          return bg;
        };
        const origEnc = d.createCommandEncoder.bind(d);
        d.createCommandEncoder = () => {
          const enc = origEnc();
          const origBegin = enc.beginRenderPass.bind(enc);
          enc.beginRenderPass = (desc) => {
            const p = origBegin(desc);
            let curLevels = 0;
            const origSetBg = p.setBindGroup.bind(p);
            p.setBindGroup = (slot, bg, ...rest) => {
              if (bg && bg._imgLevels) curLevels = bg._imgLevels;
              return origSetBg(slot, bg, ...rest);
            };
            const origDraw = p.draw.bind(p);
            p.draw = (vc, ...rest) => {
              if (vc === 6 && curLevels > 1) multiLevelImageDraws++;
              return origDraw(vc, ...rest);
            };
            return p;
          };
          return enc;
        };
        return d;
      };
      return a;
    };

    const env2 = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu2 });
    env2.H.run(`pr7-r4-l0-fault-${mode}`, () => {}, () => {}, () => {}, () => {}, () => {});
    await env2.H.ready;
    await flushMicrotasks(16);

    const raw2 = new Uint8Array(16 + 64 * 64 * 4);
    raw2.set([77, 66, 82, 65, 87, 80, 82, 69, 64, 0, 0, 0, 64, 0, 0, 0], 0);
    raw2.fill(200, 16);
    const tid2 = env2.H.imageLoadBytes(raw2, 0);
    const b2 = inst(0, 0, 4, 4, 4);
    b2[8] = 1; b2[9] = 1; b2[10] = 1; b2[11] = 1;
    b2[12] = 0; b2[13] = 0; b2[14] = 1; b2[15] = 1;
    b2[20] = tid2;

    let layerRes = -1;
    env2.win.queueMicrotask(() => {
      if (mode === 'frame') {
        env2.H.present(b2, 1, 1, 1, 1);
      } else {
        layerRes = env2.H.layerRender(8, 32, 32, 1, b2, 1);
      }
    });
    await flushMicrotasks(32);

    assert.equal(multiLevelImageDraws, 0, `${mode}: must never draw with multi-level view when L0 view creation fails`);
    if (mode === 'frame') {
      assert.equal(env2.H.backendKind(), 'webgl2', 'frame L0 view failure must fall back cleanly to WebGL2');
    } else {
      assert.equal(layerRes, 0, 'layerRender L0 view failure must roll back and return 0');
    }
    env2.H.stop();
  }
});

test('PR8 multi-kind batching: interleaved basic kinds merge into 1 ONE_KIND=-1 draw while large fastRect runs stay on fastRect and cold start omits ONE_KIND=-1', async () => {
  const createdPipelines = [];
  const drawsByPass = [];
  const mock = makeMockGpu();
  const origReqAdapter = mock.gpu.requestAdapter.bind(mock.gpu);
  mock.gpu.requestAdapter = async (...a) => {
    const adapter = await origReqAdapter(...a);
    const origReqDev = adapter.requestDevice.bind(adapter);
    adapter.requestDevice = async (...da) => {
      const dev = await origReqDev(...da);
      const tagPipe = (desc, pipe) => {
        const ep = desc && desc.fragment && desc.fragment.entryPoint;
        const c = desc && desc.fragment && desc.fragment.constants;
        const label = ep === 'fs_rect' ? 'fastRect'
          : ep === 'fs_glyph' ? 'fastGlyph'
          : (c && typeof c.ONE_KIND === 'number' ? `ONE_KIND=${c.ONE_KIND}:SC=${c.SHORT_CLIP ? 1 : 0}` : (ep || 'other'));
        createdPipelines.push(label);
        if (pipe && typeof pipe === 'object') pipe._tag = label;
        return pipe;
      };
      const origCreatePipe = dev.createRenderPipeline.bind(dev);
      dev.createRenderPipeline = (desc) => tagPipe(desc, origCreatePipe(desc));
      const origCreatePipeAsync = dev.createRenderPipelineAsync.bind(dev);
      dev.createRenderPipelineAsync = async (desc) => tagPipe(desc, await origCreatePipeAsync(desc));

      const origCreateEnc = dev.createCommandEncoder.bind(dev);
      dev.createCommandEncoder = () => {
        const enc = origCreateEnc();
        const origBegin = enc.beginRenderPass.bind(enc);
        enc.beginRenderPass = (desc) => {
          const p = origBegin(desc);
          const rec = [];
          drawsByPass.push(rec);
          let curPipeTag = '';
          const origSetPipe = p.setPipeline.bind(p);
          p.setPipeline = (pipe) => {
            curPipeTag = (pipe && pipe._tag) || '';
            return origSetPipe(pipe);
          };
          const origDraw = p.draw.bind(p);
          p.draw = (vc, ic, fv, fi) => {
            rec.push({ vc, ic, fi, pipe: curPipeTag });
            return origDraw(vc, ic, fv, fi);
          };
          return p;
        };
        return enc;
      };
      return dev;
    };
    return adapter;
  };

  const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock });
  env.H.run('pr8-multikind', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  await flushMicrotasks(24);
  assert.equal(env.H.backendKind(), 'webgpu');

  // 1) Cold-start minimal warmup must NOT eagerly compile ONE_KIND=-1 before an interleaved frame appears.
  assert.ok(!createdPipelines.some((t) => t.startsWith('ONE_KIND=-1')),
    `cold-start minimal warmup must not compile ONE_KIND=-1 (saw: ${createdPipelines.join(', ')})`);

  // 2) Pure large homogeneous fastRect run (80 rects) must stay on fastRect in 1 draw call.
  const rectBuf = new Float32Array(80 * 64);
  for (let i = 0; i < 80; i++) {
    const b = i * 64;
    rectBuf[b + 0] = (i % 10) * 20; rectBuf[b + 1] = ((i / 10) | 0) * 20;
    rectBuf[b + 2] = 16; rectBuf[b + 3] = 16;
    rectBuf[b + 5] = 0;
    rectBuf[b + 8] = 0.2; rectBuf[b + 9] = 0.5; rectBuf[b + 10] = 0.9; rectBuf[b + 11] = 1.0;
    rectBuf[b + 16] = 0; rectBuf[b + 17] = 0; rectBuf[b + 18] = 300; rectBuf[b + 19] = 200;
  }
  drawsByPass.length = 0;
  env.H.present(rectBuf, 80, 0.1, 0.1, 0.1);
  await flushMicrotasks(12);
  const rectDraws = drawsByPass.flat().filter((d) => d.vc === 6);
  assert.equal(rectDraws.length, 1, `80 homogeneous rects should issue 1 draw, got ${rectDraws.length}`);
  assert.equal(rectDraws[0].pipe, 'fastRect', `80 homogeneous rects must stay on fastRect, got ${rectDraws[0].pipe}`);
  assert.equal(rectDraws[0].ic, 80);

  // 3) Interleaved basic kinds (0 -> 11 -> 1 -> 16 -> 0 -> 1, repeated 4x = 24 instances)
  // must merge into 1 single draw call using ONE_KIND=-1 (while kind=2 shadows stay on specialized ONE_KIND=2).
  const kinds = [0, 11, 1, 16, 0, 1];
  const mixN = kinds.length * 4;
  const mixBuf = new Float32Array(mixN * 64);
  for (let i = 0; i < mixN; i++) {
    const b = i * 64;
    const k = kinds[i % kinds.length];
    mixBuf[b + 0] = 10 + (i % 6) * 20; mixBuf[b + 1] = 10 + ((i / 6) | 0) * 25;
    mixBuf[b + 2] = 18; mixBuf[b + 3] = 18;
    mixBuf[b + 5] = k;
    mixBuf[b + 8] = 0.3; mixBuf[b + 9] = 0.6; mixBuf[b + 10] = 0.9; mixBuf[b + 11] = 1.0;
    if (k === 16) mixBuf[b + 21] = 1;
    mixBuf[b + 16] = 0; mixBuf[b + 17] = 0; mixBuf[b + 18] = 300; mixBuf[b + 19] = 200;
  }
  // First present triggers non-blocking ONE_KIND=-1 background compile; second present draws with it.
  env.H.present(mixBuf, mixN, 0.1, 0.1, 0.1);
  await flushMicrotasks(24);
  drawsByPass.length = 0;
  env.H.present(mixBuf, mixN, 0.1, 0.1, 0.1);
  await flushMicrotasks(12);
  const mixDraws = drawsByPass.flat().filter((d) => d.vc === 6);
  assert.equal(mixDraws.length, 1, `24 interleaved basic instances must merge into 1 draw, got ${mixDraws.length}`);
  assert.ok(mixDraws[0].pipe.startsWith('ONE_KIND=-1:'), `interleaved draw must use ONE_KIND=-1, got ${mixDraws[0].pipe}`);
  assert.equal(mixDraws[0].fi, 0);
  assert.equal(mixDraws[0].ic, mixN);
  env.H.stop();
});

test('PR8 negative controls: adaptive kind=1 (slot 23 < 0) stays on full-core and ONE_KIND=-1 falls back to SC=0 without deferring when SC=1 is pending then upgrades', async () => {
  const drawsByPass = [];
  let holdShortMulti = true;
  let sc1Requested = false;
  let releaseShortMulti = null;
  const mock = makeMockGpu();
  const origReqAdapter = mock.gpu.requestAdapter.bind(mock.gpu);
  mock.gpu.requestAdapter = async (...a) => {
    const adapter = await origReqAdapter(...a);
    const origReqDev = adapter.requestDevice.bind(adapter);
    adapter.requestDevice = async (...da) => {
      const dev = await origReqDev(...da);
      const origShader = dev.createShaderModule.bind(dev);
      dev.createShaderModule = (sDesc) => {
        const mod = origShader(sDesc);
        if (mod && typeof mod === 'object') mod._label = (sDesc && sDesc.label) || '';
        return mod;
      };
      const tagPipe = (desc, pipe) => {
        const ep = desc && desc.fragment && desc.fragment.entryPoint;
        const c = desc && desc.fragment && desc.fragment.constants;
        const modLabel = (desc && desc.fragment && desc.fragment.module && desc.fragment.module._label) || '';
        const label = ep === 'fs_rect' ? 'fastRect'
          : ep === 'fs_glyph' ? 'fastGlyph'
          : (c && typeof c.ONE_KIND === 'number' ? `${modLabel}:ONE_KIND=${c.ONE_KIND}:SC=${c.SHORT_CLIP ? 1 : 0}` : (ep || 'other'));
        if (pipe && typeof pipe === 'object') pipe._tag = label;
        return pipe;
      };
      const origCreatePipe = dev.createRenderPipeline.bind(dev);
      dev.createRenderPipeline = (desc) => tagPipe(desc, origCreatePipe(desc));
      const origCreatePipeAsync = dev.createRenderPipelineAsync.bind(dev);
      dev.createRenderPipelineAsync = async (desc) => {
        const c = desc && desc.fragment && desc.fragment.constants;
        if (c && c.ONE_KIND === -1 && c.SHORT_CLIP === true) {
          sc1Requested = true;
          if (holdShortMulti) {
            await new Promise((resolve) => { releaseShortMulti = resolve; });
          }
        }
        return tagPipe(desc, await origCreatePipeAsync(desc));
      };
      const origCreateEnc = dev.createCommandEncoder.bind(dev);
      dev.createCommandEncoder = () => {
        const enc = origCreateEnc();
        const origBegin = enc.beginRenderPass.bind(enc);
        enc.beginRenderPass = (desc) => {
          const p = origBegin(desc);
          const rec = [];
          drawsByPass.push(rec);
          let curPipeTag = '';
          const origSetPipe = p.setPipeline.bind(p);
          p.setPipeline = (pipe) => {
            curPipeTag = (pipe && pipe._tag) || '';
            return origSetPipe(pipe);
          };
          const origDraw = p.draw.bind(p);
          p.draw = (vc, ic, fv, fi) => {
            rec.push({ vc, ic, fi, pipe: curPipeTag });
            return origDraw(vc, ic, fv, fi);
          };
          return p;
        };
        return enc;
      };
      return dev;
    };
    return adapter;
  };

  const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock });
  env.H.run('pr8-neg', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  await flushMicrotasks(24);
  assert.equal(env.H.backendKind(), 'webgpu');

  // Helper to build a plain-clipped instance
  const mkInst = (x, y, k, padW = 0) => {
    const a = new Float32Array(64);
    a[0] = x; a[1] = y; a[2] = 16; a[3] = 16; a[5] = k;
    a[8] = 0.8; a[9] = 0.8; a[10] = 0.9; a[11] = 1;
    a[16] = 0; a[17] = 0; a[18] = 300; a[19] = 200;
    a[23] = padW;
    return a;
  };

  // (b) Interleaved basic frame when ONE_KIND=-1 SC=0 is ready but SC=1 is still pending:
  // Frame 1 establishes firstFrameSubmitted (cold start never triggers ONE_KIND=-1);
  // Frame 2 kicks off non-blocking SC=0 compile; Frame 3 must present immediately in 1 draw
  // using ONE_KIND=-1:SC=0 with ZERO deferral even though SC=1 is held pending.
  const bPlain = new Float32Array(4 * 64);
  bPlain.set(mkInst(10, 10, 0), 0);
  bPlain.set(mkInst(30, 10, 11), 64);
  bPlain.set(mkInst(50, 10, 1), 128);
  bPlain.set(mkInst(70, 10, 16), 192);
  env.H.present(bPlain, 4, 0.1, 0.1, 0.1);
  await flushMicrotasks(24);
  env.H.present(bPlain, 4, 0.1, 0.1, 0.1);
  await flushMicrotasks(24);
  drawsByPass.length = 0;
  const pendingRes = env.H.present(bPlain, 4, 0.1, 0.1, 0.1);
  await flushMicrotasks(12);
  assert.equal(pendingRes, 'presented', 'SC=1 pending frame must return presented without deferring');
  assert.equal(sc1Requested, true, 'SC=1 async compile must have been kicked off in background');
  const sc0Draws = drawsByPass.flat().filter((d) => d.vc === 6);
  assert.equal(sc0Draws.length, 1, `interleaved frame with SC=1 pending must still present in 1 draw without deferring, got ${sc0Draws.length}`);
  assert.equal(sc0Draws[0].pipe, 'invar-basic:ONE_KIND=-1:SC=0', `must smoothly fall back to SC=0, got ${sc0Draws[0].pipe}`);

  // Release SC=1 and confirm the next frame upgrades cleanly to SC=1.
  holdShortMulti = false;
  if (releaseShortMulti) releaseShortMulti();
  await flushMicrotasks(16);
  drawsByPass.length = 0;
  const upgRes = env.H.present(bPlain, 4, 0.1, 0.1, 0.1);
  await flushMicrotasks(12);
  assert.equal(upgRes, 'presented');
  const sc1Draws = drawsByPass.flat().filter((d) => d.vc === 6);
  assert.equal(sc1Draws.length, 1);
  assert.equal(sc1Draws[0].pipe, 'invar-basic:ONE_KIND=-1:SC=1', `must upgrade to SC=1 after resolve, got ${sc1Draws[0].pipe}`);

  // (a) Interleaved kind=0 / 1 / 11 containing an adaptive kind=1 glyph (arr[b+23] = -1):
  // the adaptive glyph must NOT be merged into ONE_KIND=-1 and must route to invar-core-full.
  const bAd = new Float32Array(5 * 64);
  bAd.set(mkInst(10, 10, 0), 0);
  bAd.set(mkInst(30, 10, 11), 64);
  bAd.set(mkInst(50, 10, 1, -1.0), 128); // adaptive kind=1 glyph
  bAd.set(mkInst(70, 10, 0), 192);
  bAd.set(mkInst(90, 10, 11), 256);
  // First present triggers lazy invar-core-full + ONE_KIND=1 compile; second present draws all 3 runs.
  env.H.present(bAd, 5, 0.1, 0.1, 0.1);
  await flushMicrotasks(32);
  drawsByPass.length = 0;
  env.H.present(bAd, 5, 0.1, 0.1, 0.1);
  await flushMicrotasks(12);
  const adDraws = drawsByPass.flat().filter((d) => d.vc === 6);
  assert.equal(adDraws.length, 3, `adaptive kind=1 must split multi-kind run into 3 draws (prefix, adaptive, suffix), got ${JSON.stringify(adDraws)}`);
  assert.ok(adDraws[0].pipe.startsWith('invar-basic:ONE_KIND=-1:'), `prefix must use ONE_KIND=-1, got ${adDraws[0].pipe}`);
  assert.equal(adDraws[0].fi, 0);
  assert.equal(adDraws[0].ic, 2);
  assert.ok(adDraws[1].pipe.startsWith('invar-core-full:ONE_KIND=1:'), `adaptive kind=1 must route to invar-core-full ONE_KIND=1, got ${adDraws[1].pipe}`);
  assert.equal(adDraws[1].fi, 2);
  assert.equal(adDraws[1].ic, 1);
  assert.ok(adDraws[2].pipe.startsWith('invar-basic:ONE_KIND=-1:'), `suffix must use ONE_KIND=-1, got ${adDraws[2].pipe}`);
  assert.equal(adDraws[2].fi, 3);
  assert.equal(adDraws[2].ic, 2);
  env.H.stop();
});

test('PR8 R2 guards: layerRender syncCompile safety, redundantClearRect anti-black-flash, 63/64 fast-run split, and kind=2/4 exclusion', async () => {
  const syncCompiled = [];
  const drawsByPass = [];
  let submitCalls = 0;
  let holdKind3 = true;
  const mock = makeMockGpu();
  const origReqAdapter = mock.gpu.requestAdapter.bind(mock.gpu);
  mock.gpu.requestAdapter = async (...a) => {
    const adapter = await origReqAdapter(...a);
    const origReqDev = adapter.requestDevice.bind(adapter);
    adapter.requestDevice = async (...da) => {
      const dev = await origReqDev(...da);
      const origSubmit = dev.queue.submit.bind(dev.queue);
      dev.queue.submit = (...sa) => { submitCalls++; return origSubmit(...sa); };
      const tagPipe = (desc, pipe) => {
        const ep = desc && desc.fragment && desc.fragment.entryPoint;
        const c = desc && desc.fragment && desc.fragment.constants;
        const fmt = desc && desc.fragment && desc.fragment.targets && desc.fragment.targets[0] && desc.fragment.targets[0].format;
        const label = ep === 'fs_rect' ? `fastRect:${fmt}`
          : ep === 'fs_glyph' ? `fastGlyph:${fmt}`
          : (c && typeof c.ONE_KIND === 'number' ? `ONE_KIND=${c.ONE_KIND}:SC=${c.SHORT_CLIP ? 1 : 0}:${fmt}` : (ep || 'other'));
        if (pipe && typeof pipe === 'object') pipe._tag = label;
        return pipe;
      };
      const origCreatePipe = dev.createRenderPipeline.bind(dev);
      dev.createRenderPipeline = (desc) => {
        const ep = desc && desc.fragment && desc.fragment.entryPoint;
        const c = desc && desc.fragment && desc.fragment.constants;
        const fmt = desc && desc.fragment && desc.fragment.targets && desc.fragment.targets[0] && desc.fragment.targets[0].format;
        const label = ep === 'fs_rect' ? `fastRect:${fmt}`
          : ep === 'fs_glyph' ? `fastGlyph:${fmt}`
          : (c && typeof c.ONE_KIND === 'number' ? `ONE_KIND=${c.ONE_KIND}:SC=${c.SHORT_CLIP ? 1 : 0}:${fmt}` : (ep || 'other'));
        syncCompiled.push(label);
        // Throwing on sync -1/SC=1 proves layerRender never attempts sync compilation of -1/SC=1.
        if (c && c.ONE_KIND === -1 && c.SHORT_CLIP === true) {
          throw new Error('forbidden sync compile of ONE_KIND=-1 SC=1');
        }
        return tagPipe(desc, origCreatePipe(desc));
      };
      const origCreatePipeAsync = dev.createRenderPipelineAsync.bind(dev);
      dev.createRenderPipelineAsync = async (desc) => {
        const c = desc && desc.fragment && desc.fragment.constants;
        if (holdKind3 && c && c.ONE_KIND === 3) {
          await new Promise(() => {}); // keep kind=3 uncompiled
        }
        return tagPipe(desc, await origCreatePipeAsync(desc));
      };
      const origCreateEnc = dev.createCommandEncoder.bind(dev);
      dev.createCommandEncoder = () => {
        const enc = origCreateEnc();
        const origBegin = enc.beginRenderPass.bind(enc);
        enc.beginRenderPass = (desc) => {
          const p = origBegin(desc);
          const rec = [];
          drawsByPass.push(rec);
          let curPipeTag = '';
          const origSetPipe = p.setPipeline.bind(p);
          p.setPipeline = (pipe) => {
            curPipeTag = (pipe && pipe._tag) || '';
            return origSetPipe(pipe);
          };
          const origDraw = p.draw.bind(p);
          p.draw = (vc, ic, fv, fi) => {
            rec.push({ vc, ic, fi, pipe: curPipeTag });
            return origDraw(vc, ic, fv, fi);
          };
          return p;
        };
        return enc;
      };
      return dev;
    };
    return adapter;
  };

  const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock });
  env.H.run('pr8-r2', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  await flushMicrotasks(24);
  assert.equal(env.H.backendKind(), 'webgpu');

  const mk = (x, y, w, h, k, opts = {}) => {
    const a = new Float32Array(64);
    a[0] = x; a[1] = y; a[2] = w; a[3] = h; a[5] = k;
    a[8] = opts.r ?? 0.3; a[9] = opts.g ?? 0.5; a[10] = opts.b ?? 0.8; a[11] = opts.a ?? 1;
    a[16] = 0; a[17] = 0; a[18] = opts.cw ?? 300; a[19] = opts.ch ?? 200;
    if (opts.rot) a[32] = opts.rot;
    if (opts.tid) a[20] = opts.tid;
    if (k === 2) a[7] = 4;
    if (k === 16) a[21] = 1;
    return a;
  };

  // 1) Pure rect layerRender must NOT sync-compile fastGlyph, and 2-frame layerRender (rotated -> unrotated)
  // must never attempt sync ONE_KIND=-1 SC=1 compilation and must return 1 drawing both instances.
  syncCompiled.length = 0;
  const pureRectLayer = mk(4, 4, 24, 24, 0, { cw: 64, ch: 64 });
  assert.equal(env.H.layerRender(10, 64, 64, 1, pureRectLayer, 1), 1);
  assert.ok(!syncCompiled.some((s) => s.startsWith('fastGlyph:')),
    `pure rect layerRender must not sync-compile fastGlyph (saw: ${syncCompiled.join(', ')})`);

  const layerMix = new Float32Array(2 * 64);
  layerMix.set(mk(4, 4, 20, 20, 0, { cw: 64, ch: 64 }), 0);
  layerMix.set(mk(28, 8, 16, 16, 1, { cw: 64, ch: 64, rot: 0.5 }), 64);
  assert.equal(env.H.layerRender(11, 64, 64, 1, layerMix, 2), 1);
  // Second call clears rotation so run.allShort becomes true; must still return 1 with 0 sync -1/SC=1.
  layerMix[64 + 32] = 0;
  drawsByPass.length = 0;
  assert.equal(env.H.layerRender(11, 64, 64, 1, layerMix, 2), 1);
  assert.ok(!syncCompiled.some((s) => s.startsWith('ONE_KIND=-1:SC=1:')),
    `layerRender must never sync-compile ONE_KIND=-1 SC=1 (saw: ${syncCompiled.join(', ')})`);
  const layerDrawnCount = drawsByPass.flat().filter((d) => d.vc === 6).reduce((acc, d) => acc + d.ic, 0);
  assert.equal(layerDrawnCount, 2, 'layerRender frame 2 must draw both instances');

  // Warm ONE_KIND=-1 on main surface via two interleaved [0, 11] presents.
  const warmMix = new Float32Array(2 * 64);
  warmMix.set(mk(10, 10, 20, 20, 0), 0);
  warmMix.set(mk(40, 10, 16, 16, 11), 64);
  env.H.present(warmMix, 2, 0.1, 0.1, 0.1);
  await flushMicrotasks(24);
  env.H.present(warmMix, 2, 0.1, 0.1, 0.1);
  await flushMicrotasks(24);

  // 2) [redundantClearRect (matching clear color), kind=3 (uncompiled)] must NOT defer/black-flash:
  // both prescanFrame and encodeFramePasses must reuse ready ONE_KIND=-1 and submit cleanly.
  const redBuf = new Float32Array(2 * 64);
  redBuf.set(mk(0, 0, 300, 200, 0, { r: 0.1, g: 0.1, b: 0.1, a: 1 }), 0);
  redBuf.set(mk(20, 20, 16, 16, 3), 64);
  const submitsBefore = submitCalls;
  const redRes = env.H.present(redBuf, 2, 0.1, 0.1, 0.1);
  await flushMicrotasks(12);
  assert.equal(redRes, 'presented', '[redundantClearRect, kind=3] must return presented, never deferred');
  assert.ok(submitCalls > submitsBefore, '[redundantClearRect, kind=3] must submit command buffer');

  // 3) 63/64 fast-run threshold (both prefix and mid/suffix, rect and glyph) when ONE_KIND=-1 is hot:
  const makeSeq = (list) => {
    const out = new Float32Array(list.length * 64);
    for (let i = 0; i < list.length; i++) out.set(list[i], i * 64);
    return out;
  };
  // [11, 0x63] -> 1 single ONE_KIND=-1 draw
  const seq63 = makeSeq([mk(4, 4, 16, 16, 11), ...Array.from({ length: 63 }, (_, i) => mk(20 + (i % 8) * 12, 10 + ((i / 8) | 0) * 12, 10, 10, 0))]);
  drawsByPass.length = 0;
  env.H.present(seq63, 64, 0.1, 0.1, 0.1);
  await flushMicrotasks(12);
  const d63 = drawsByPass.flat().filter((d) => d.vc === 6);
  assert.equal(d63.length, 1, `[11, 0x63] must merge into 1 ONE_KIND=-1 draw, got ${JSON.stringify(d63)}`);
  assert.ok(d63[0].pipe.startsWith('ONE_KIND=-1:'), `got ${d63[0].pipe}`);

  // [11, 0x64] -> splits out 64-rect fastRect
  const seq64r = makeSeq([mk(4, 4, 16, 16, 11), ...Array.from({ length: 64 }, (_, i) => mk(20 + (i % 8) * 12, 10 + ((i / 8) | 0) * 12, 10, 10, 0))]);
  drawsByPass.length = 0;
  env.H.present(seq64r, 65, 0.1, 0.1, 0.1);
  await flushMicrotasks(12);
  const d64r = drawsByPass.flat().filter((d) => d.vc === 6);
  assert.equal(d64r.length, 2, `[11, 0x64] must split into 2 draws, got ${JSON.stringify(d64r)}`);
  assert.ok(d64r[1].pipe.startsWith('fastRect:'), `tail 0x64 must use fastRect, got ${d64r[1].pipe}`);
  assert.equal(d64r[1].ic, 64);

  // [11, 1x64] -> splits out 64-glyph fastGlyph
  const seq64g = makeSeq([mk(4, 4, 16, 16, 11), ...Array.from({ length: 64 }, (_, i) => mk(20 + (i % 8) * 12, 10 + ((i / 8) | 0) * 12, 10, 10, 1))]);
  drawsByPass.length = 0;
  env.H.present(seq64g, 65, 0.1, 0.1, 0.1);
  await flushMicrotasks(12);
  const d64g = drawsByPass.flat().filter((d) => d.vc === 6);
  assert.equal(d64g.length, 2, `[11, 1x64] must split into 2 draws, got ${JSON.stringify(d64g)}`);
  assert.ok(d64g[1].pipe.startsWith('fastGlyph:'), `tail 1x64 must use fastGlyph, got ${d64g[1].pipe}`);
  assert.equal(d64g[1].ic, 64);

  // [0x64, 11] -> prefix 0x64 stays on fastRect
  const seqPre = makeSeq([...Array.from({ length: 64 }, (_, i) => mk(20 + (i % 8) * 12, 10 + ((i / 8) | 0) * 12, 10, 10, 0)), mk(4, 4, 16, 16, 11)]);
  drawsByPass.length = 0;
  env.H.present(seqPre, 65, 0.1, 0.1, 0.1);
  await flushMicrotasks(12);
  const dPre = drawsByPass.flat().filter((d) => d.vc === 6);
  assert.equal(dPre.length, 2, `[0x64, 11] must split into 2 draws, got ${JSON.stringify(dPre)}`);
  assert.ok(dPre[0].pipe.startsWith('fastRect:'), `prefix 0x64 must use fastRect, got ${dPre[0].pipe}`);
  assert.equal(dPre[0].ic, 64);

  // 4) kind=2 (shadow) and kind=4 (image) stay on specialized ONE_KIND=2 / ONE_KIND=4 while
  // surrounding {0,11}, {1,16}, {0,1} batch into ONE_KIND=-1.
  const rawImg = new Uint8Array(16 + 4 * 4 * 4);
  rawImg.set([77, 66, 82, 65, 87, 80, 82, 69, 4, 0, 0, 0, 4, 0, 0, 0], 0);
  rawImg.fill(255, 16);
  const imgTid = env.H.imageLoadBytes(rawImg, 0);
  const k24Buf = makeSeq([
    mk(10, 10, 20, 20, 0),
    mk(35, 10, 16, 16, 11),
    mk(10, 40, 40, 20, 2),
    mk(60, 10, 14, 14, 1),
    mk(80, 10, 30, 16, 16),
    mk(120, 10, 16, 16, 4, { tid: imgTid }),
    mk(150, 10, 20, 20, 0),
    mk(175, 10, 14, 14, 1),
  ]);
  env.H.present(k24Buf, 8, 0.1, 0.1, 0.1);
  await flushMicrotasks(24);
  drawsByPass.length = 0;
  env.H.present(k24Buf, 8, 0.1, 0.1, 0.1);
  await flushMicrotasks(12);
  const d24 = drawsByPass.flat().filter((d) => d.vc === 6);
  assert.equal(d24.length, 5, `expected 5 draws ([-1], [kind=2], [-1], [kind=4], [-1]), got ${JSON.stringify(d24)}`);
  assert.ok(d24[0].pipe.startsWith('ONE_KIND=-1:') && d24[0].ic === 2);
  assert.ok(d24[1].pipe.startsWith('ONE_KIND=2:') && d24[1].ic === 1);
  assert.ok(d24[2].pipe.startsWith('ONE_KIND=-1:') && d24[2].ic === 2);
  assert.ok(d24[3].pipe.startsWith('ONE_KIND=4:') && d24[3].ic === 1);
  assert.ok(d24[4].pipe.startsWith('ONE_KIND=-1:') && d24[4].ic === 2);
  env.H.stop();
});

test('PR9 compute blur: zero cold-start compile, zero-blit compute hit path, rgba8unorm+STORAGE pyramid, and negative fallbacks', async () => {
  const mkRect = (x, y, w, h, r = 0.3, g = 0.5, b = 0.8) => {
    const a = new Float32Array(64);
    a[0] = x; a[1] = y; a[2] = w; a[3] = h; a[5] = 0;
    a[8] = r; a[9] = g; a[10] = b; a[11] = 1;
    a[16] = -1e9; a[17] = -1e9; a[18] = 1e9; a[19] = 1e9;
    return a;
  };
  const mkFrosted = (x, y, w, h, blur, tid = -1) => {
    const a = new Float32Array(64);
    a[0] = x; a[1] = y; a[2] = w; a[3] = h; a[5] = 5;
    a[4] = 16; a[6] = 1.2; a[7] = blur;
    a[8] = 1; a[9] = 1; a[10] = 1; a[11] = 0.32;
    a[15] = 1; a[20] = tid;
    a[16] = -1e9; a[17] = -1e9; a[18] = 1e9; a[19] = 1e9;
    a[36] = a[37] = a[38] = a[39] = 16;
    return a;
  };
  const mkLiquid = (x, y, w, h, blur, tid = -2) => {
    const a = new Float32Array(64);
    a[0] = x; a[1] = y; a[2] = w; a[3] = h; a[5] = 6;
    a[4] = 20; a[6] = 1; a[7] = blur;
    a[8] = 1; a[9] = 1; a[10] = 1; a[11] = 0.35;
    a[12] = 0.6; a[13] = 8; a[15] = 1; a[20] = tid; a[21] = 12; a[22] = 0.04;
    a[16] = -1e9; a[17] = -1e9; a[18] = 1e9; a[19] = 1e9;
    a[36] = a[37] = a[38] = a[39] = 20;
    return a;
  };
  const pack = (list) => {
    const out = new Float32Array(list.length * 64);
    for (let i = 0; i < list.length; i++) out.set(list[i], i * 64);
    return out;
  };

  function makeInstrumentedMock({ holdCompute = false, rejectCompute = false } = {}) {
    let releaseCompute = null;
    const shaderLabels = [];
    const computeAsyncEntries = [];
    const computeDispatches = [];
    const renderPipesUsed = [];
    const createdTextures = [];
    const copyFormats = [];
    const mock = makeMockGpu();
    const origReqAdapter = mock.gpu.requestAdapter.bind(mock.gpu);
    mock.gpu.requestAdapter = async (...a) => {
      const adapter = await origReqAdapter(...a);
      const origReqDev = adapter.requestDevice.bind(adapter);
      adapter.requestDevice = async (...da) => {
        const dev = await origReqDev(...da);
        const origMod = dev.createShaderModule.bind(dev);
        dev.createShaderModule = (desc) => {
          if (desc && desc.label) shaderLabels.push(desc.label);
          return origMod(desc);
        };
        const origRP = dev.createRenderPipeline.bind(dev);
        dev.createRenderPipeline = (desc) => {
          const p = origRP(desc);
          const ep = desc && desc.fragment && desc.fragment.entryPoint;
          const pm = desc && desc.fragment && desc.fragment.constants && desc.fragment.constants.POST_MODE;
          const fmt = desc && desc.fragment && desc.fragment.targets && desc.fragment.targets[0] && desc.fragment.targets[0].format;
          p._tag = ep === 'fs_blit' ? `blit:${fmt}` : (ep === 'fs_post' ? `post:${pm}:${fmt}` : (ep || 'other'));
          return p;
        };
        const origCPAsync = dev.createComputePipelineAsync.bind(dev);
        dev.createComputePipelineAsync = async (desc) => {
          const ep = desc && desc.compute && desc.compute.entryPoint;
          computeAsyncEntries.push(ep);
          if (rejectCompute) throw new Error('mock compute compile fail');
          if (holdCompute) {
            await new Promise((r) => {
              const prev = releaseCompute;
              releaseCompute = () => { if (prev) prev(); r(); };
            });
          }
          const p = await origCPAsync(desc);
          p._tag = ep;
          return p;
        };
        const origTex = dev.createTexture.bind(dev);
        dev.createTexture = (desc) => {
          const t = origTex(desc);
          t._fmt = desc && desc.format;
          t._usage = desc && desc.usage;
          createdTextures.push({ format: desc && desc.format, usage: desc && desc.usage, size: desc && desc.size });
          return t;
        };
        const origEnc = dev.createCommandEncoder.bind(dev);
        dev.createCommandEncoder = () => {
          const enc = origEnc();
          const origBeginRP = enc.beginRenderPass.bind(enc);
          enc.beginRenderPass = (desc) => {
            const p = origBeginRP(desc);
            let curTag = '';
            const origSP = p.setPipeline.bind(p);
            p.setPipeline = (pipe) => { curTag = (pipe && pipe._tag) || ''; return origSP(pipe); };
            const origDraw = p.draw.bind(p);
            p.draw = (...pa) => { renderPipesUsed.push(curTag); return origDraw(...pa); };
            return p;
          };
          const origBeginCP = enc.beginComputePass.bind(enc);
          enc.beginComputePass = (desc) => {
            const p = origBeginCP(desc);
            let curTag = '';
            const origSP = p.setPipeline.bind(p);
            p.setPipeline = (pipe) => { curTag = (pipe && pipe._tag) || ''; return origSP(pipe); };
            const origDisp = p.dispatchWorkgroups.bind(p);
            p.dispatchWorkgroups = (x, y, z) => { computeDispatches.push({ ep: curTag, x, y, z }); return origDisp(x, y, z); };
            return p;
          };
          const origCopy = enc.copyTextureToTexture.bind(enc);
          enc.copyTextureToTexture = (src, dst, size) => {
            copyFormats.push({ src: src && src.texture && src.texture._fmt, dst: dst && dst.texture && dst.texture._fmt });
            return origCopy(src, dst, size);
          };
          return enc;
        };
        return dev;
      };
      return adapter;
    };
    return {
      mock, shaderLabels, computeAsyncEntries, computeDispatches, renderPipesUsed, createdTextures, copyFormats,
      releaseCompute: () => { if (releaseCompute) releaseCompute(); },
    };
  }

  // 1) Cold start (solid UI) compiles 0 compute shaders & makes 0 compute dispatches;
  //    layerRender (syncCompile=true) on cold device also compiles 0 compute shaders;
  //    first glass frame while compute pipelines are pending smoothly falls back to RenderPass;
  //    once resolved, frosted + dual-scale liquid glass hit compute with 0 lv[0] blit and 0 post RenderPass!
  {
    const tr = makeInstrumentedMock({ holdCompute: true });
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: tr.mock });
    env.H.run('pr9-main', () => {}, () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(24);
    assert.equal(env.H.backendKind(), 'webgpu');

    // Solid UI frame: 0 invar-blur-cs compile, 0 compute dispatches.
    const solid = pack([mkRect(0, 0, 200, 200, 0.2, 0.3, 0.4)]);
    env.H.present(solid, 1, 0.1, 0.1, 0.1);
    await flushMicrotasks(12);
    assert.ok(!tr.shaderLabels.includes('invar-blur-cs'), 'solid cold start must not compile invar-blur-cs');
    assert.equal(tr.computeAsyncEntries.length, 0);
    assert.equal(tr.computeDispatches.length, 0);

    // layerRender (syncCompile=true) with frosted glass must NOT trigger compute shader compile.
    const layerGlass = pack([mkRect(0, 0, 128, 128, 0.3, 0.4, 0.5), mkFrosted(16, 16, 96, 96, 12, -1)]);
    assert.equal(env.H.layerRender(20, 128, 128, 1, layerGlass, 2), 1);
    assert.ok(!tr.shaderLabels.includes('invar-blur-cs'), 'layerRender syncCompile must not trigger compute blur compile');
    assert.equal(tr.computeDispatches.length, 0);

    // First main glass frame while compute pipelines are held pending: kicks off async compile and
    // seamlessly renders via RenderPass without deferring.
    const glassScene = pack([
      mkRect(0, 0, 300, 200, 0.25, 0.45, 0.75),
      mkFrosted(20, 20, 120, 120, 12, -1),
      mkLiquid(150, 20, 120, 120, 3, -2),
    ]);
    // Warm core glass pipelines first
    env.H.present(glassScene, 3, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);
    tr.renderPipesUsed.length = 0;
    tr.computeDispatches.length = 0;
    const pendingRes = env.H.present(glassScene, 3, 0.1, 0.1, 0.1);
    assert.equal(pendingRes, 'presented', 'glass frame while compute pipelines are pending must present via RenderPass');
    assert.ok(tr.shaderLabels.includes('invar-blur-cs'), 'glass frame must lazily compile invar-blur-cs');
    assert.equal(tr.computeAsyncEntries.length, 5, 'must compile all 5 compute entry points asynchronously');
    assert.equal(tr.computeDispatches.length, 0, 'must not dispatch compute while pipelines are pending');
    assert.ok(tr.renderPipesUsed.some((t) => t.startsWith('post:')), 'pending frame must use RenderPass fallback');

    // Release compute pipelines; next frame with changed background must hit compute with 0 rgba8unorm lv[0] blit and 0 post passes!
    tr.releaseCompute();
    await flushMicrotasks(24);
    const glassScene2 = pack([
      mkRect(0, 0, 300, 200, 0.65, 0.35, 0.25),
      mkFrosted(20, 20, 120, 120, 12, -1),
      mkLiquid(150, 20, 120, 120, 3, -2),
    ]);
    tr.renderPipesUsed.length = 0;
    tr.computeDispatches.length = 0;
    tr.copyFormats.length = 0;
    const csRes = env.H.present(glassScene2, 3, 0.1, 0.1, 0.1);
    assert.equal(csRes, 'presented');
    assert.ok(tr.computeDispatches.length >= 4, `expected compute dispatches for frosted + liquid glass, got ${JSON.stringify(tr.computeDispatches)}`);
    assert.ok(tr.computeDispatches.some((d) => d.ep === 'cs_blur_hv'), 'frosted glass must dispatch cs_blur_hv');
    assert.ok(tr.computeDispatches.some((d) => d.ep === 'cs_blur_hv_dual'), 'liquid glass must dispatch cs_blur_hv_dual');
    assert.ok(!tr.renderPipesUsed.includes('blit:rgba8unorm'), `compute hit path must have 0 full-res lv[0] blit:rgba8unorm, saw ${JSON.stringify(tr.renderPipesUsed)}`);
    assert.ok(!tr.renderPipesUsed.some((t) => t.startsWith('post:')), `compute hit path must have 0 post RenderPasses, saw ${JSON.stringify(tr.renderPipesUsed)}`);
    // Verify no rgb10a2unorm blur textures were created and all copyTextureToTexture have matching formats.
    assert.ok(!tr.createdTextures.some((t) => t.format === 'rgb10a2unorm'), 'blur pyramid must be unified to rgba8unorm (0 rgb10a2unorm)');
    for (const cf of tr.copyFormats) {
      assert.equal(cf.src, cf.dst, `copyTextureToTexture format mismatch: ${JSON.stringify(cf)}`);
    }

    // Negative control: oversized sigma (blur=100 -> sg > 10.33 at k=3 -> radius > 32) falls back to RenderPass cleanly.
    const hugeBlurScene = pack([
      mkRect(0, 0, 300, 200, 0.15, 0.55, 0.85),
      mkFrosted(20, 20, 200, 150, 100, -1),
    ]);
    tr.renderPipesUsed.length = 0;
    tr.computeDispatches.length = 0;
    const hugeRes = env.H.present(hugeBlurScene, 2, 0.1, 0.1, 0.1);
    assert.equal(hugeRes, 'presented');
    assert.ok(!tr.computeDispatches.some((d) => d.ep === 'cs_blur_hv'), 'oversized sigma must not dispatch cs_blur_hv');
    assert.ok(tr.renderPipesUsed.some((t) => t.startsWith('post:2:')), 'oversized sigma must fall back to RenderPass POST_MODE 2');

    env.H.stop();
  }

  // 2) Negative control: INVAR_WEB_COMPUTE_BLUR=0 disables compute blur completely.
  {
    const tr = makeInstrumentedMock();
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu&INVAR_WEB_COMPUTE_BLUR=0', mockGpu: tr.mock });
    env.H.run('pr9-off', () => {}, () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(24);
    const glassScene = pack([mkRect(0, 0, 300, 200, 0.3, 0.5, 0.7), mkFrosted(20, 20, 120, 120, 12, -1)]);
    env.H.present(glassScene, 2, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);
    env.H.present(glassScene, 2, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);
    tr.renderPipesUsed.length = 0;
    tr.computeDispatches.length = 0;
    assert.equal(env.H.present(glassScene, 2, 0.1, 0.1, 0.1), 'presented');
    assert.ok(!tr.shaderLabels.includes('invar-blur-cs'), 'INVAR_WEB_COMPUTE_BLUR=0 must not compile invar-blur-cs');
    assert.equal(tr.computeDispatches.length, 0);
    env.H.stop();
  }

  // 3) Negative control: compute pipeline compile rejection stays on WebGPU RenderPass (no WebGL2 fallback).
  {
    const tr = makeInstrumentedMock({ rejectCompute: true });
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: tr.mock });
    env.H.run('pr9-reject', () => {}, () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(24);
    const glassScene = pack([mkRect(0, 0, 300, 200, 0.3, 0.5, 0.7), mkFrosted(20, 20, 120, 120, 12, -1)]);
    env.H.present(glassScene, 2, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);
    env.H.present(glassScene, 2, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);
    assert.equal(env.H.backendKind(), 'webgpu', 'compute compile rejection must stay on webgpu RenderPass');
    assert.equal(env.H.present(glassScene, 2, 0.1, 0.1, 0.1), 'presented');
    assert.equal(tr.computeDispatches.length, 0);
    env.H.stop();
  }
});

test('PR9 R2 guards: m.through rgb10a2unorm invariant, 2-texel POP_BLUR_LAYER border, error-scope isolation, and zero empty ComputePass', async () => {
  const WGPU_TEX_STORAGE = 0x08;
  const mkRect = (x, y, w, h, r = 0.3, g = 0.5, b = 0.8) => {
    const a = new Float32Array(64);
    a[0] = x; a[1] = y; a[2] = w; a[3] = h; a[5] = 0;
    a[8] = r; a[9] = g; a[10] = b; a[11] = 1;
    a[16] = -1e9; a[17] = -1e9; a[18] = 1e9; a[19] = 1e9;
    return a;
  };
  const mkLiquid = (x, y, w, h, blur, opts = {}) => {
    const a = new Float32Array(64);
    a[0] = x; a[1] = y; a[2] = w; a[3] = h; a[5] = 6;
    a[4] = 16; a[6] = opts.sat ?? 1; a[7] = blur;
    a[8] = 1; a[9] = 1; a[10] = 1; a[11] = opts.a ?? 0.35;
    a[12] = 0.6; a[13] = 8; a[14] = opts.adapt ?? 0; a[15] = 1;
    a[20] = opts.tid ?? -1; a[21] = 12; a[22] = 0.04;
    a[16] = -1e9; a[17] = -1e9; a[18] = 1e9; a[19] = 1e9;
    a[36] = a[37] = a[38] = a[39] = 16;
    return a;
  };
  const mkInst = (x, y, w, h, k) => {
    const a = new Float32Array(64);
    a[0] = x; a[1] = y; a[2] = w; a[3] = h; a[5] = k; a[15] = 1;
    a[16] = -1e9; a[17] = -1e9; a[18] = 1e9; a[19] = 1e9;
    return a;
  };
  const pack = (list) => {
    const out = new Float32Array(list.length * 64);
    for (let i = 0; i < list.length; i++) out.set(list[i], i * 64);
    return out;
  };

  // 1) m.through -> rgb10a2unorm without STORAGE_BINDING + RenderPass; non-through -> rgba8unorm with STORAGE_BINDING;
  //    clear droplet (k=0, sg=0) -> 0 beginComputePass calls; POP_BLUR_LAYER -> 2-texel border dispatch (dw+2, dh+2).
  {
    const createdTextures = [];
    const computePasses = [];
    const renderPipesUsed = [];
    const mock = makeMockGpu();
    const origReqAdapter = mock.gpu.requestAdapter.bind(mock.gpu);
    mock.gpu.requestAdapter = async (...a) => {
      const adapter = await origReqAdapter(...a);
      const origReqDev = adapter.requestDevice.bind(adapter);
      adapter.requestDevice = async (...da) => {
        const dev = await origReqDev(...da);
        const origRP = dev.createRenderPipeline.bind(dev);
        dev.createRenderPipeline = (desc) => {
          const p = origRP(desc);
          const ep = desc && desc.fragment && desc.fragment.entryPoint;
          const pm = desc && desc.fragment && desc.fragment.constants && desc.fragment.constants.POST_MODE;
          const fmt = desc && desc.fragment && desc.fragment.targets && desc.fragment.targets[0] && desc.fragment.targets[0].format;
          p._tag = ep === 'fs_blit' ? `blit:${fmt}` : (ep === 'fs_post' ? `post:${pm}:${fmt}` : (ep || 'other'));
          return p;
        };
        const origCPAsync = dev.createComputePipelineAsync.bind(dev);
        dev.createComputePipelineAsync = async (desc) => {
          const p = await origCPAsync(desc);
          p._tag = desc && desc.compute && desc.compute.entryPoint;
          return p;
        };
        const origTex = dev.createTexture.bind(dev);
        dev.createTexture = (desc) => {
          const t = origTex(desc);
          createdTextures.push({ format: desc && desc.format, usage: (desc && desc.usage) || 0, size: desc && desc.size });
          return t;
        };
        const origEnc = dev.createCommandEncoder.bind(dev);
        dev.createCommandEncoder = () => {
          const enc = origEnc();
          const origBeginRP = enc.beginRenderPass.bind(enc);
          enc.beginRenderPass = (desc) => {
            const p = origBeginRP(desc);
            let curTag = '';
            const origSP = p.setPipeline.bind(p);
            p.setPipeline = (pipe) => { curTag = (pipe && pipe._tag) || ''; return origSP(pipe); };
            const origDraw = p.draw.bind(p);
            p.draw = (...pa) => { renderPipesUsed.push(curTag); return origDraw(...pa); };
            return p;
          };
          const origBeginCP = enc.beginComputePass.bind(enc);
          enc.beginComputePass = (desc) => {
            const rec = { dispatches: [] };
            computePasses.push(rec);
            const p = origBeginCP(desc);
            let curTag = '';
            const origSP = p.setPipeline.bind(p);
            p.setPipeline = (pipe) => { curTag = (pipe && pipe._tag) || ''; return origSP(pipe); };
            const origDisp = p.dispatchWorkgroups.bind(p);
            p.dispatchWorkgroups = (x, y, z) => { rec.dispatches.push({ ep: curTag, x, y, z }); return origDisp(x, y, z); };
            return p;
          };
          return enc;
        };
        return dev;
      };
      return adapter;
    };

    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock });
    env.H.run('pr9-r2', () => {}, () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(24);

    // Warm compute pipelines with a standard blurred liquid glass frame
    const warmGlass = pack([mkRect(0, 0, 300, 200, 0.2, 0.5, 0.8), mkLiquid(20, 20, 100, 100, 6, { tid: -1 })]);
    env.H.present(warmGlass, 2, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);
    env.H.present(warmGlass, 2, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);

    // (a) m.through (kind=9 hole + sat=-1) must bypass compute and use rgb10a2unorm RenderPass without STORAGE_BINDING
    const hole = mkInst(30, 30, 80, 80, 9);
    const throughScene = pack([mkRect(0, 0, 300, 200, 0.3, 0.6, 0.9), hole, mkLiquid(20, 20, 100, 100, 6, { sat: -1, tid: -2 })]);
    env.H.present(throughScene, 3, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);
    computePasses.length = 0;
    renderPipesUsed.length = 0;
    createdTextures.length = 0;
    assert.equal(env.H.present(throughScene, 3, 0.1, 0.1, 0.1), 'presented');
    assert.equal(computePasses.length, 0, 'm.through glass must not open any ComputePass');
    assert.ok(renderPipesUsed.some((t) => t.endsWith(':rgb10a2unorm')), `m.through must render into rgb10a2unorm, saw ${JSON.stringify(renderPipesUsed)}`);
    for (const tex of createdTextures) {
      if (tex.format === 'rgb10a2unorm' || tex.format === 'bgra8unorm') {
        assert.equal(tex.usage & WGPU_TEX_STORAGE, 0, `non-rgba8unorm texture (${tex.format}) must never request STORAGE_BINDING`);
      }
    }

    // Alternating back to standard non-through glass must rebuild rgba8unorm + STORAGE_BINDING cleanly
    const backStd = pack([mkRect(0, 0, 300, 200, 0.7, 0.3, 0.2), mkLiquid(20, 20, 100, 100, 6, { tid: -3 })]);
    computePasses.length = 0;
    assert.equal(env.H.present(backStd, 2, 0.1, 0.1, 0.1), 'presented');
    assert.ok(computePasses.length >= 1 && computePasses.every((cp) => cp.dispatches.length > 0), 'standard glass after m.through must use compute with non-empty passes');

    // (b) P2-2: Clear zoom droplet (blur=-64 -> k=0, sg=0) must make 0 beginComputePass calls (no empty compute pass)
    const droplet = pack([mkRect(0, 0, 300, 200, 0.4, 0.7, 0.5), mkLiquid(40, 40, 80, 80, -64, { a: 0.03, tid: -4 })]);
    env.H.present(droplet, 2, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);
    const droplet2 = pack([mkRect(0, 0, 300, 200, 0.5, 0.6, 0.4), mkLiquid(40, 40, 80, 80, -64, { a: 0.03, tid: -4 })]);
    computePasses.length = 0;
    assert.equal(env.H.present(droplet2, 2, 0.1, 0.1, 0.1), 'presented');
    assert.equal(computePasses.length, 0, `k=0, sg=0 clear droplet must open 0 ComputePasses, got ${JSON.stringify(computePasses)}`);

    // (c) P1-3: POP_BLUR_LAYER (kind=14/15) shrinking large -> small dispatches with 2-texel border (dw+2, dh+2)
    const pushBig = mkInst(10, 10, 180, 140, 14); pushBig[7] = 6.0;
    const popBig = mkInst(10, 10, 180, 140, 15); popBig[11] = 1.0;
    const bigBlurLayer = pack([mkRect(0, 0, 300, 200, 0.1, 0.1, 0.1), pushBig, mkRect(16, 16, 160, 120, 1, 0.9, 0.1), popBig]);
    env.H.present(bigBlurLayer, 4, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);
    env.H.present(bigBlurLayer, 4, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);

    // Choose a smaller blur layer whose downsampled dw=31, dh=63 at @2x (sigma=4 -> margin=14, k=2):
    // 1-ring would give effW=32 -> wgW=8, effH=64 -> wgH=1; 2-ring gives effW=33 -> wgW=9, effH=65 -> wgH=2.
    const pushExact = mkInst(15, 15, 34, 98, 14); pushExact[7] = 4.0;
    const popExact = mkInst(15, 15, 34, 98, 15); popExact[11] = 1.0;
    const exactBlurLayer = pack([mkRect(0, 0, 300, 200, 0.1, 0.1, 0.1), pushExact, mkRect(18, 18, 28, 92, 0.1, 0.3, 0.9), popExact]);
    computePasses.length = 0;
    assert.equal(env.H.present(exactBlurLayer, 4, 0.1, 0.1, 0.1), 'presented');
    const exactHv = computePasses.flatMap((cp) => cp.dispatches).find((d) => d.ep === 'cs_blur_hv');
    assert.ok(exactHv && exactHv.x === 9 && exactHv.y === 2, `dw=31,dh=63 with 2-ring clearBorder (effW=33,effH=65) must dispatch 9x2 workgroups (1-ring would be 8x1), got ${JSON.stringify(exactHv)}`);
    env.H.stop();
  }

  // 2) P2-1: ensureBlurCsResources() isolates validation scope error without triggering WebGL2 fallback
  {
    const mock = makeMockGpu();
    let csScopeInjected = false;
    const origReqAdapter = mock.gpu.requestAdapter.bind(mock.gpu);
    mock.gpu.requestAdapter = async (...a) => {
      const adapter = await origReqAdapter(...a);
      const origReqDev = adapter.requestDevice.bind(adapter);
      adapter.requestDevice = async (...da) => {
        const dev = await origReqDev(...da);
        const scopeStack = [];
        dev.pushErrorScope = (filter) => { scopeStack.push({ filter, err: null }); };
        dev.popErrorScope = async () => {
          const top = scopeStack.pop();
          return top ? top.err : null;
        };
        const origMod = dev.createShaderModule.bind(dev);
        dev.createShaderModule = (desc) => {
          if (desc && desc.label === 'invar-blur-cs') {
            csScopeInjected = true;
            // Deliver a validation error to the innermost validation scope (must be ensureBlurCsResources' own scope!)
            for (let i = scopeStack.length - 1; i >= 0; i--) {
              if (scopeStack[i].filter === 'validation') {
                scopeStack[i].err = { message: 'mock invar-blur-cs validation error' };
                break;
              }
            }
          }
          return origMod(desc);
        };
        return dev;
      };
      return adapter;
    };

    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock });
    env.H.run('pr9-r2-scope', () => {}, () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(24);
    const glassScene = pack([mkRect(0, 0, 300, 200, 0.2, 0.4, 0.6), mkLiquid(20, 20, 100, 100, 6, { tid: -1 })]);
    env.H.present(glassScene, 2, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);
    env.H.present(glassScene, 2, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);
    assert.equal(csScopeInjected, true, 'invar-blur-cs validation error must have been injected');
    assert.equal(env.H.backendKind(), 'webgpu', 'isolated invar-blur-cs validation scope error must NOT fall back to WebGL2');
    assert.equal(env.H.present(glassScene, 2, 0.1, 0.1, 0.1), 'presented');
    env.H.stop();
  }
});

test('PR9 R3: per-format ww.lvSets caches interleaved m.through + standard glass (0 steady-state createTexture & clean destroy) and lens lk=0,sg<=0.3 opens 0 ComputePass', async () => {
  const INST = 64;
  const mkInst = (x, y, w, h, kind) => {
    const a = new Float32Array(INST);
    a[0] = x; a[1] = y; a[2] = w; a[3] = h; a[5] = kind;
    a[16] = 0; a[17] = 0; a[18] = 320; a[19] = 200;
    return a;
  };
  const mkRect = (x, y, w, h, r, g, b, al = 1) => {
    const a = mkInst(x, y, w, h, 0);
    a[8] = r; a[9] = g; a[10] = b; a[11] = al;
    return a;
  };
  const mkLiquid = (x, y, w, h, blur, opts = {}) => {
    const a = mkInst(x, y, w, h, 6);
    a[4] = opts.rad ?? 10;
    a[6] = opts.sat ?? 1;
    a[7] = blur;
    a[8] = opts.r ?? 1; a[9] = opts.g ?? 1; a[10] = opts.b ?? 1; a[11] = opts.a ?? 0.35;
    a[12] = 0.6; a[13] = 8; a[14] = opts.adapt ?? 0; a[15] = 1;
    a[20] = opts.tid ?? -1; a[21] = 12; a[22] = 0.04;
    a[36] = a[37] = a[38] = a[39] = opts.rad ?? 10;
    return a;
  };
  const pack = (items) => {
    const out = new Float32Array(items.length * INST);
    for (let i = 0; i < items.length; i++) out.set(items[i], i * INST);
    return out;
  };

  const mock = makeMockGpu();
  const computePasses = [];
  const texRecords = [];
  let createTexCount = 0;
  const origReqAdapter = mock.gpu.requestAdapter.bind(mock.gpu);
  mock.gpu.requestAdapter = async (...a) => {
    const adapter = await origReqAdapter(...a);
    const origReqDev = adapter.requestDevice.bind(adapter);
    adapter.requestDevice = async (...da) => {
      const dev = await origReqDev(...da);
      const origTex = dev.createTexture.bind(dev);
      dev.createTexture = (desc) => {
        const t = origTex(desc);
        createTexCount++;
        const rec = { format: desc && desc.format, usage: (desc && desc.usage) || 0, size: desc && desc.size, destroyCalls: 0 };
        texRecords.push(rec);
        const origDestroy = t.destroy.bind(t);
        t.destroy = () => { rec.destroyCalls++; return origDestroy(); };
        return t;
      };
      const origEnc = dev.createCommandEncoder.bind(dev);
      dev.createCommandEncoder = () => {
        const enc = origEnc();
        const origBeginCP = enc.beginComputePass.bind(enc);
        enc.beginComputePass = (desc) => {
          const rec = { dispatches: [] };
          computePasses.push(rec);
          const p = origBeginCP(desc);
          const origDisp = p.dispatchWorkgroups.bind(p);
          p.dispatchWorkgroups = (x, y, z) => { rec.dispatches.push({ x, y, z }); return origDisp(x, y, z); };
          return p;
        };
        return enc;
      };
      return dev;
    };
    return adapter;
  };

  const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock });
  env.H.run('pr9-r3', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  await flushMicrotasks(24);

  // Build a frame with 5 m.through (kind=9 hole + sat=-1) interleaved with 5 standard glass items and dynamic background
  const buildInterleaved = (step) => {
    const items = [mkRect(0, 0, 320, 200, 0.1 + step * 0.08, 0.25 + step * 0.05, 0.6 - step * 0.04)];
    for (let i = 0; i < 5; i++) {
      const y = 8 + i * 36;
      items.push(mkInst(14, y + 4, 88, 22, 9));
      items.push(mkLiquid(10, y, 100, 30, 5, { sat: -1, tid: -(i * 2 + 1) }));
      items.push(mkLiquid(160, y, 120, 30, 5, { sat: 1.2, tid: -(i * 2 + 2) }));
    }
    return { buf: pack(items), n: items.length };
  };

  // Warm up compute pipelines + both format groups in ww.lvSets and all 32 glassSlots
  for (let w = 0; w < 6; w++) {
    const f = buildInterleaved(w);
    env.H.present(f.buf, f.n, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);
  }

  // Steady-state frames with changing background: 0 createTexture calls across all 4 frames!
  createTexCount = 0;
  for (let s = 6; s < 10; s++) {
    computePasses.length = 0;
    const f = buildInterleaved(s);
    assert.equal(env.H.present(f.buf, f.n, 0.1, 0.1, 0.1), 'presented');
    assert.ok(computePasses.length >= 5, `steady interleaved frame must run compute passes for 5 standard glass items, got ${computePasses.length}`);
    assert.ok(computePasses.every((cp) => cp.dispatches.length > 0), 'every steady-state compute pass must have >= 1 dispatch');
  }
  assert.equal(createTexCount, 0, `interleaved 5 m.through + 5 standard glass steady-state frames must allocate 0 textures, got ${createTexCount}`);

  // Confirm both format groups (rgb10a2unorm for m.through + rgba8unorm for standard) were allocated during warmup
  const rgb10Texes = texRecords.filter((t) => t.format === 'rgb10a2unorm');
  const rgba8LvTexes = texRecords.filter((t) => t.format === 'rgba8unorm' && (t.usage & 0x08) !== 0);
  assert.ok(rgb10Texes.length >= 7, `expected >= 7 rgb10a2unorm pyramid textures for m.through group, got ${rgb10Texes.length}`);
  assert.ok(rgba8LvTexes.length >= 8, `expected >= 8 rgba8unorm+STORAGE pyramid textures for standard group, got ${rgba8LvTexes.length}`);

  // P2-1: lens (kind=8) with blur=0.14 @2x -> sp=0.28 (0.25 < sp <= 0.3, lk=0, sg=0) must open 0 ComputePasses
  const buildLens = (r) => {
    const lens = mkInst(40, 40, 80, 80, 8);
    lens[7] = 0.14;
    lens[8] = 1; lens[9] = 1; lens[10] = 1; lens[11] = 1;
    lens[12] = 1;
    lens[14] = 4;
    lens[15] = 1;
    const child = mkRect(48, 48, 40, 40, r, 0.3, 0.7);
    return { buf: pack([mkRect(0, 0, 320, 200, 0.15, 0.2, 0.25), lens, child]), n: 3 };
  };
  const lf0 = buildLens(0.8);
  env.H.present(lf0.buf, lf0.n, 0.1, 0.1, 0.1);
  await flushMicrotasks(24);
  computePasses.length = 0;
  const lf1 = buildLens(0.4);
  assert.equal(env.H.present(lf1.buf, lf1.n, 0.1, 0.1, 0.1), 'presented');
  assert.equal(computePasses.length, 0, `lens blur=0.14 @2x (sp=0.28, lk=0, sg=0) must open 0 ComputePasses, got ${JSON.stringify(computePasses)}`);

  // destroyWgpuWin (via H.stop) must destroy every texture in both ww.lvSets format groups exactly once
  env.H.stop();
  for (const t of rgb10Texes) {
    assert.equal(t.destroyCalls, 1, `m.through rgb10a2unorm pyramid texture must be destroyed exactly once on stop, got ${t.destroyCalls}`);
  }
  for (const t of rgba8LvTexes) {
    assert.equal(t.destroyCalls, 1, `standard rgba8unorm pyramid texture must be destroyed exactly once on stop, got ${t.destroyCalls}`);
  }
});

test('PR9 R4: wgpuSlotSame refreshes lastFrame and frameGlassClock ticks once per encodeFramePasses (no false eviction of static top bar under 31 stale slots or multi-dirty)', async () => {
  const INST = 64;
  const mkInst = (x, y, w, h, kind) => {
    const a = new Float32Array(INST);
    a[0] = x; a[1] = y; a[2] = w; a[3] = h; a[5] = kind;
    a[16] = 0; a[17] = 0; a[18] = 320; a[19] = 200;
    return a;
  };
  const mkRect = (x, y, w, h, r, g, b, al = 1) => {
    const a = mkInst(x, y, w, h, 0);
    a[8] = r; a[9] = g; a[10] = b; a[11] = al;
    return a;
  };
  const mkFrosted = (x, y, w, h, blur, tid, sat = 1) => {
    const a = mkInst(x, y, w, h, 5);
    a[4] = 8; a[6] = sat; a[7] = blur;
    a[8] = 1; a[9] = 1; a[10] = 1; a[11] = 0.25;
    a[15] = 1; a[20] = tid;
    a[36] = a[37] = a[38] = a[39] = 8;
    return a;
  };
  const pack = (items) => {
    const out = new Float32Array(items.length * INST);
    for (let i = 0; i < items.length; i++) out.set(items[i], i * INST);
    return out;
  };

  const mock = makeMockGpu();
  const blurDispatches = [];
  let createTexCount = 0;
  const origReqAdapter = mock.gpu.requestAdapter.bind(mock.gpu);
  mock.gpu.requestAdapter = async (...a) => {
    const adapter = await origReqAdapter(...a);
    const origReqDev = adapter.requestDevice.bind(adapter);
    adapter.requestDevice = async (...da) => {
      const dev = await origReqDev(...da);
      const origCPAsync = dev.createComputePipelineAsync.bind(dev);
      dev.createComputePipelineAsync = async (desc) => {
        const p = await origCPAsync(desc);
        p._tag = desc && desc.compute && desc.compute.entryPoint;
        return p;
      };
      const origTex = dev.createTexture.bind(dev);
      dev.createTexture = (desc) => {
        createTexCount++;
        return origTex(desc);
      };
      const origEnc = dev.createCommandEncoder.bind(dev);
      dev.createCommandEncoder = () => {
        const enc = origEnc();
        const origBeginCP = enc.beginComputePass.bind(enc);
        enc.beginComputePass = (desc) => {
          const p = origBeginCP(desc);
          let curTag = '';
          const origSP = p.setPipeline.bind(p);
          p.setPipeline = (pipe) => { curTag = (pipe && pipe._tag) || ''; return origSP(pipe); };
          const origDisp = p.dispatchWorkgroups.bind(p);
          p.dispatchWorkgroups = (x, y, z) => {
            if (curTag === 'cs_blur_hv') blurDispatches.push({ x, y, z });
            return origDisp(x, y, z);
          };
          return p;
        };
        return enc;
      };
      return dev;
    };
    return adapter;
  };

  const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock });
  env.H.run('pr9-r4', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  await flushMicrotasks(24);

  // Step 1: pre-fill 31 stale slots with mismatched format (m.through rgb10a2unorm) so all 32 slots fill up
  const staleItems = [mkRect(0, 0, 320, 200, 0.15, 0.2, 0.25), mkInst(4, 4, 300, 190, 9)];
  for (let i = 0; i < 31; i++) {
    staleItems.push(mkFrosted(8 + (i % 8) * 32, 8 + Math.floor(i / 8) * 40, 24, 24, 5, -(100 + i), -1));
  }
  const staleBuf = pack(staleItems);
  for (let w = 0; w < 2; w++) {
    env.H.present(staleBuf, staleItems.length, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);
  }

  // Step 2: scene with 1 static k=2 top bar + 1 dynamic k=2 bottom bar (matching size & rgba8unorm format)
  const buildBars = (step) => {
    const items = [
      mkRect(0, 0, 320, 90, 0.2, 0.4, 0.6),
      mkFrosted(10, 10, 200, 32, 6, -1, 1),
      mkRect(0, 110, 320, 90, 0.1 + ((step % 10) * 0.08), 0.35, 0.55),
      mkFrosted(10, 150, 200, 32, 6, -2, 1),
    ];
    return { buf: pack(items), n: items.length };
  };

  // Warm up compute pipelines and populate both static top bar + dynamic bottom bar slots
  for (let w = 0; w < 3; w++) {
    const f = buildBars(w);
    env.H.present(f.buf, f.n, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);
  }

  // Step 3: 12 consecutive frames where only bottom bar backdrop changes -> static top bar must NEVER be evicted
  createTexCount = 0;
  for (let s = 3; s < 15; s++) {
    blurDispatches.length = 0;
    const f = buildBars(s);
    assert.equal(env.H.present(f.buf, f.n, 0.1, 0.1, 0.1), 'presented');
    assert.equal(blurDispatches.length, 1, `frame ${s}: only dynamic bottom bar should run cs_blur_hv (static top bar must stay cached), got ${blurDispatches.length}`);
  }
  assert.equal(createTexCount, 0, `12 steady-state frames must allocate 0 textures, got ${createTexCount}`);

  // Step 4: multi-dirty-region frame (3 disjoint dirty rects) must increment frameGlassClock only once
  // so static top bar is not aged out and evicted by the dynamic bottom bar on the next frame
  env.H.renderDirty(260, 0, 40, 40);
  env.H.renderDirty(260, 50, 40, 40);
  env.H.renderDirty(0, 110, 320, 90);
  blurDispatches.length = 0;
  const fMulti = buildBars(15);
  assert.equal(env.H.present(fMulti.buf, fMulti.n, 0.1, 0.1, 0.1), 'presented');
  assert.equal(blurDispatches.length, 1, `multi-dirty frame must run cs_blur_hv once, got ${blurDispatches.length}`);

  // Next whole frame with changed bottom bar must still hit static top bar cache (cs_blur_hv === 1)
  blurDispatches.length = 0;
  const fAfter = buildBars(16);
  assert.equal(env.H.present(fAfter.buf, fAfter.n, 0.1, 0.1, 0.1), 'presented');
  assert.equal(blurDispatches.length, 1, `frame after multi-dirty must still keep static top bar cached, got ${blurDispatches.length}`);
  assert.equal(createTexCount, 0, `multi-dirty + follow-up frame must allocate 0 textures, got ${createTexCount}`);

  env.H.stop();
});

test('PR10 Stage 3: zero cold-start cull compile, error-scope isolation, and INVAR_WEB_GPU_DRIVEN=0 switch', async () => {
  const mkRect = (x, y, w, h, r, g, b, a = 1) => {
    const o = inst(x, y, w, h, 0, 0);
    o[8] = r; o[9] = g; o[10] = b; o[11] = a;
    o[16] = -1e9; o[17] = -1e9; o[18] = 1e9; o[19] = 1e9;
    return o;
  };
  const pack = (items) => {
    const buf = new Float64Array(items.length * 64);
    for (let i = 0; i < items.length; i++) buf.set(items[i], i * 64);
    return buf;
  };

  // Part 1: Small UI (n < 1024) must trigger 0 Compute Cull shader/pipeline compilations
  {
    const mock = makeMockGpu();
    const shaderLabels = [];
    const computeEntries = [];
    const origReq = mock.gpu.requestAdapter.bind(mock.gpu);
    mock.gpu.requestAdapter = async (...a) => {
      const ad = await origReq(...a);
      const origDev = ad.requestDevice.bind(ad);
      ad.requestDevice = async (...da) => {
        const dev = await origDev(...da);
        const origMod = dev.createShaderModule.bind(dev);
        dev.createShaderModule = (desc) => {
          if (desc && desc.label) shaderLabels.push(desc.label);
          return origMod(desc);
        };
        const origCp = dev.createComputePipelineAsync.bind(dev);
        dev.createComputePipelineAsync = async (desc) => {
          if (desc && desc.compute && desc.compute.entryPoint) computeEntries.push(desc.compute.entryPoint);
          return origCp(desc);
        };
        return dev;
      };
      return ad;
    };
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock });
    env.H.run('pr10-cold', () => {}, () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(24);
    const items = [];
    for (let i = 0; i < 200; i++) items.push(mkRect(i * 2, 10, 20, 20, 0.2, 0.5, 0.8));
    const buf = pack(items);
    for (let f = 0; f < 3; f++) {
      env.H.present(buf, items.length, 0.1, 0.1, 0.1);
      await flushMicrotasks(24);
    }
    assert.equal(env.H.backendKind(), 'webgpu');
    assert.ok(!shaderLabels.includes('invar-cull-cs'), 'small UI (n < 1024) must not compile invar-cull-cs');
    assert.equal(computeEntries.filter((e) => e.startsWith('cs_cull_')).length, 0, 'small UI must compile 0 cs_cull_* pipelines');
    env.H.stop();
  }

  // Part 2: ensureCullResources error-scope isolation (cull compile error stays on WebGPU direct draw, never falls back to WebGL2)
  {
    const mock = makeMockGpu();
    let cullFailCount = 0;
    let directDraws = 0;
    const origReq = mock.gpu.requestAdapter.bind(mock.gpu);
    mock.gpu.requestAdapter = async (...a) => {
      const ad = await origReq(...a);
      const origDev = ad.requestDevice.bind(ad);
      ad.requestDevice = async (...da) => {
        const dev = await origDev(...da);
        const origCp = dev.createComputePipelineAsync.bind(dev);
        dev.createComputePipelineAsync = async (desc) => {
          if (desc && desc.compute && desc.compute.entryPoint && desc.compute.entryPoint.startsWith('cs_cull_')) {
            cullFailCount++;
            throw new Error('injected cull WGSL failure');
          }
          return origCp(desc);
        };
        const origRbe = dev.createRenderBundleEncoder.bind(dev);
        dev.createRenderBundleEncoder = (desc) => {
          const rbe = origRbe(desc);
          const origDraw = rbe.draw.bind(rbe);
          rbe.draw = (...pa) => { directDraws++; return origDraw(...pa); };
          return rbe;
        };
        const origEnc = dev.createCommandEncoder.bind(dev);
        dev.createCommandEncoder = (...ea) => {
          const enc = origEnc(...ea);
          const origRp = enc.beginRenderPass.bind(enc);
          enc.beginRenderPass = (d) => {
            const p = origRp(d);
            const origDraw = p.draw.bind(p);
            p.draw = (...pa) => { directDraws++; return origDraw(...pa); };
            return p;
          };
          return enc;
        };
        return dev;
      };
      return ad;
    };
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock });
    env.H.run('pr10-cull-err', () => {}, () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(24);
    const items = [];
    for (let i = 0; i < 1200; i++) items.push(mkRect((i % 40) * 10, Math.floor(i / 40) * 10, 8, 8, 0.3, 0.6, 0.9));
    const buf = pack(items);
    for (let f = 0; f < 4; f++) {
      env.H.present(buf, items.length, 0.1, 0.1, 0.1);
      await flushMicrotasks(24);
    }
    assert.equal(env.H.backendKind(), 'webgpu', 'cull compute failure must stay on WebGPU, never fall back to WebGL2');
    assert.ok(cullFailCount > 0, 'expected cull compute compilation to be attempted on n >= 1024');
    assert.ok(directDraws > 0, 'expected direct draw to keep rendering after cull compute failure');
    env.H.stop();
  }

  // Part 3: INVAR_WEB_GPU_DRIVEN=0 disables incremental skip, RenderBundle, and Compute Cull
  {
    const mock = makeMockGpu();
    let instWrites = 0;
    let bundleEncodes = 0;
    let cullCompiles = 0;
    const origReq = mock.gpu.requestAdapter.bind(mock.gpu);
    mock.gpu.requestAdapter = async (...a) => {
      const ad = await origReq(...a);
      const origDev = ad.requestDevice.bind(ad);
      ad.requestDevice = async (...da) => {
        const dev = await origDev(...da);
        const origWb = dev.queue.writeBuffer.bind(dev.queue);
        dev.queue.writeBuffer = (buf, off, data, dataOff, size) => {
          const bytes = size !== undefined ? size * (data.BYTES_PER_ELEMENT || 1) : (data.byteLength || 0);
          if (bytes >= 1200 * 256) instWrites++;
          return origWb(buf, off, data, dataOff, size);
        };
        const origRbe = dev.createRenderBundleEncoder.bind(dev);
        dev.createRenderBundleEncoder = (desc) => { bundleEncodes++; return origRbe(desc); };
        const origCp = dev.createComputePipelineAsync.bind(dev);
        dev.createComputePipelineAsync = async (desc) => {
          if (desc && desc.compute && desc.compute.entryPoint && desc.compute.entryPoint.startsWith('cs_cull_')) cullCompiles++;
          return origCp(desc);
        };
        return dev;
      };
      return ad;
    };
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu&INVAR_WEB_GPU_DRIVEN=0', mockGpu: mock });
    env.H.run('pr10-off', () => {}, () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(24);
    const items = [];
    for (let i = 0; i < 1200; i++) items.push(mkRect((i % 40) * 10, Math.floor(i / 40) * 10, 8, 8, 0.3, 0.6, 0.9));
    const buf = pack(items);
    for (let f = 0; f < 3; f++) {
      env.H.present(buf, items.length, 0.1, 0.1, 0.1);
      await flushMicrotasks(24);
    }
    assert.equal(instWrites, 3, 'INVAR_WEB_GPU_DRIVEN=0 must upload full instBuf every frame');
    assert.equal(bundleEncodes, 0, 'INVAR_WEB_GPU_DRIVEN=0 must not create GPURenderBundle');
    assert.equal(cullCompiles, 0, 'INVAR_WEB_GPU_DRIVEN=0 must not compile Compute Cull');
    env.H.stop();
  }
});

test('PR10 Stage 3: incremental instBuf upload, GPURenderBundle reuse/invalidation, and layerRender/resize safety', async () => {
  const mkRect = (x, y, w, h, r, g, b, a = 1) => {
    const o = inst(x, y, w, h, 0, 0);
    o[8] = r; o[9] = g; o[10] = b; o[11] = a;
    o[16] = -1e9; o[17] = -1e9; o[18] = 1e9; o[19] = 1e9;
    return o;
  };
  const pack = (items) => {
    const buf = new Float64Array(items.length * 64);
    for (let i = 0; i < items.length; i++) buf.set(items[i], i * 64);
    return buf;
  };

  const mock = makeMockGpu();
  let instBufRef = null;
  let uboBufRef = null;
  const instWrites = [];
  const uboWrites = [];
  let bundleCreateCount = 0;
  let executeBundlesCount = 0;
  const origReq = mock.gpu.requestAdapter.bind(mock.gpu);
  mock.gpu.requestAdapter = async (...a) => {
    const ad = await origReq(...a);
    const origDev = ad.requestDevice.bind(ad);
    ad.requestDevice = async (...da) => {
      const dev = await origDev(...da);
      const origCreateBuf = dev.createBuffer.bind(dev);
      dev.createBuffer = (desc) => {
        const b = origCreateBuf(desc);
        b._desc = desc;
        if ((desc.usage & 0x80) && desc.size >= 4096 * 256) instBufRef = b;
        if ((desc.usage & 0x40) && !uboBufRef && desc.size >= 624 * 16) uboBufRef = b;
        return b;
      };
      const origWb = dev.queue.writeBuffer.bind(dev.queue);
      dev.queue.writeBuffer = (buf, off, data, dataOff, size) => {
        const bytes = size !== undefined ? size * (data.BYTES_PER_ELEMENT || 1) : (data.byteLength || 0);
        if (buf === instBufRef) instWrites.push({ off, bytes });
        if (buf === uboBufRef) uboWrites.push({ off, bytes });
        return origWb(buf, off, data, dataOff, size);
      };
      const origRbe = dev.createRenderBundleEncoder.bind(dev);
      dev.createRenderBundleEncoder = (desc) => {
        bundleCreateCount++;
        return origRbe(desc);
      };
      const origEnc = dev.createCommandEncoder.bind(dev);
      dev.createCommandEncoder = (...ea) => {
        const enc = origEnc(...ea);
        const origRp = enc.beginRenderPass.bind(enc);
        enc.beginRenderPass = (d) => {
          const p = origRp(d);
          const origEx = p.executeBundles.bind(p);
          p.executeBundles = (bundles) => {
            executeBundlesCount += bundles.length;
            return origEx(bundles);
          };
          return p;
        };
        return enc;
      };
      return dev;
    };
    return ad;
  };

  const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock });
  env.H.run('pr10-inc', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  await flushMicrotasks(24);

  const items = [];
  for (let i = 0; i < 600; i++) items.push(mkRect((i % 30) * 10, Math.floor(i / 30) * 10, 8, 8, 0.2, 0.4, 0.7));
  const buf = pack(items);

  // Frame 1: firstValidated = false -> full upload, no bundle yet
  env.H.present(buf, items.length, 0.1, 0.1, 0.1);
  await flushMicrotasks(24);
  assert.equal(instWrites.length, 1);
  assert.equal(instWrites[0].bytes, (items.length + 1) * 256);

  // Frame 2: identical buffer, firstValidated = true -> 0-byte instBuf upload, records RenderBundle
  instWrites.length = 0;
  env.H.present(buf, items.length, 0.1, 0.1, 0.1);
  await flushMicrotasks(24);
  assert.equal(instWrites.length, 0, 'identical frame must upload 0 bytes to instBuf');
  // Warm up once more in case fastRect finished compiling after Frame 2
  env.H.present(buf, items.length, 0.1, 0.1, 0.1);
  await flushMicrotasks(24);
  const steadyBundleCount = bundleCreateCount;
  const steadyExecBefore = executeBundlesCount;
  assert.ok(steadyBundleCount >= 1, 'validated solid frame must record GPURenderBundle');

  // Frame 3: mutate 1 instance (index 100) -> <= 256 B upload, hits cached RenderBundle, 0-byte uboBuf upload!
  instWrites.length = 0;
  uboWrites.length = 0;
  buf[100 * 64 + 8] = 0.99;
  buf[100 * 64 + 9] = 0.11;
  env.H.present(buf, items.length, 0.1, 0.1, 0.1);
  await flushMicrotasks(12);
  assert.equal(instWrites.length, 1, '1-instance mutation must trigger 1 dirty-range writeBuffer');
  assert.ok(instWrites[0].bytes > 0 && instWrites[0].bytes <= 256, `expected <= 256 B upload for 1 instance, got ${instWrites[0].bytes}`);
  assert.equal(bundleCreateCount, steadyBundleCount, '1-instance data mutation must hit cached GPURenderBundle without re-recording');
  assert.equal(executeBundlesCount, steadyExecBefore + 1);
  assert.equal(uboWrites.length, 0, 'unchanged UBO on bundle hit must upload 0 bytes');

  // Frame 3b: negative control — +0.0 -> -0.0 bitwise change MUST trigger incremental upload (exact u32 equality)
  instWrites.length = 0;
  buf[100 * 64 + 21] = -0.0;
  env.H.present(buf, items.length, 0.1, 0.1, 0.1);
  await flushMicrotasks(12);
  assert.equal(instWrites.length, 1, '+0.0 -> -0.0 bitwise change must trigger incremental upload');
  assert.equal(instWrites[0].bytes, 4, 'single -0.0 float bit flip must upload exact 4 bytes');

  // Frame 4: renderPixelsAsync after directSwap triggers presentFromCache (fromCache=true) -> 0-byte instBuf upload, hits cached RenderBundle
  instWrites.length = 0;
  await env.H.renderPixelsAsync();
  await flushMicrotasks(12);
  assert.equal(instWrites.length, 0, 'fromCache must upload 0 bytes to instBuf');
  assert.equal(bundleCreateCount, steadyBundleCount);
  assert.equal(executeBundlesCount, steadyExecBefore + 3);

  // Frame 5: layerRender overwrites instBuf -> invalidates shadow -> next present must full-upload
  const layerBuf = pack([mkRect(0, 0, 32, 32, 0.9, 0.2, 0.2)]);
  assert.equal(env.H.layerRender(1, 32, 32, 1, layerBuf, 1), 1);
  instWrites.length = 0;
  env.H.present(buf, items.length, 0.1, 0.1, 0.1);
  await flushMicrotasks(12);
  assert.equal(instWrites.length, 1);
  assert.equal(instWrites[0].bytes, (items.length + 1) * 256, 'after layerRender, next frame must full-upload instBuf');

  // Frame 6: canvas resize invalidates GPURenderBundle -> must re-record after re-validation
  const mainCanvas = env.document.getElementById('c');
  mainCanvas.width = 800;
  mainCanvas.height = 500;
  env.H.present(buf, items.length, 0.1, 0.1, 0.1);
  await flushMicrotasks(24);
  const bundlesAfterResize = bundleCreateCount;
  assert.ok(bundlesAfterResize > steadyBundleCount, `canvas resize must invalidate and re-record GPURenderBundle (got ${bundlesAfterResize} vs ${steadyBundleCount})`);

  // Frame 7: instBuf capacity grow (> 4096 instances) invalidates shadow + bundle cleanly
  const bigItems = [];
  for (let i = 0; i < 4500; i++) bigItems.push(mkRect((i % 60) * 10, Math.floor(i / 60) * 10, 8, 8, 0.2, 0.5, 0.8));
  const bigBuf = pack(bigItems);
  instWrites.length = 0;
  env.H.present(bigBuf, bigItems.length, 0.1, 0.1, 0.1);
  await flushMicrotasks(24);
  assert.equal(instWrites.length, 1);
  assert.equal(instWrites[0].bytes, (bigItems.length + 1) * 256, 'after instBuf growth, must full-upload new buffer');
  assert.ok(bundleCreateCount > bundlesAfterResize, 'instBuf growth must invalidate and re-record GPURenderBundle');

  env.H.stop();
});

test('PR10 Stage 3: steady-state 2048-node compute cull + drawIndirect has 0 buffer/texture allocs, baseline firstInstance===0, and clean single destroy', async () => {
  const mkRect = (x, y, w, h, r, g, b, a = 1) => {
    const o = inst(x, y, w, h, 0, 0);
    o[8] = r; o[9] = g; o[10] = b; o[11] = a;
    o[16] = -1e9; o[17] = -1e9; o[18] = 1e9; o[19] = 1e9;
    return o;
  };
  const pack = (items) => {
    const buf = new Float64Array(items.length * 64);
    for (let i = 0; i < items.length; i++) buf.set(items[i], i * 64);
    return buf;
  };

  // Verify WGSL baseline invariant: indirect_buf[base + 3u] = 0u (firstInstance === 0, no indirect-first-instance feature required)
  assert.match(wgpuSource, /indirect_buf\[base \+ 0u\]\s*=\s*6u;/);
  assert.match(wgpuSource, /indirect_buf\[base \+ 3u\]\s*=\s*0u;/);

  const mock = makeMockGpu();
  const createdBuffers = [];
  let steadyCreateBuffer = 0;
  let steadyCreateTexture = 0;
  let trackingSteady = false;
  const cullDispatches = [];
  let drawIndirectCount = 0;
  let executeBundlesCount = 0;

  const origReq = mock.gpu.requestAdapter.bind(mock.gpu);
  mock.gpu.requestAdapter = async (...a) => {
    const ad = await origReq(...a);
    const origDev = ad.requestDevice.bind(ad);
    ad.requestDevice = async (...da) => {
      const dev = await origDev(...da);
      const origBuf = dev.createBuffer.bind(dev);
      dev.createBuffer = (desc) => {
        if (trackingSteady) steadyCreateBuffer++;
        const b = origBuf(desc);
        b._usage = desc.usage;
        b._size = desc.size;
        b._destroyCalls = 0;
        const origD = b.destroy.bind(b);
        b.destroy = () => { b._destroyCalls++; return origD(); };
        createdBuffers.push(b);
        return b;
      };
      const origTex = dev.createTexture.bind(dev);
      dev.createTexture = (desc) => {
        if (trackingSteady) steadyCreateTexture++;
        return origTex(desc);
      };
      const origCp = dev.createComputePipelineAsync.bind(dev);
      dev.createComputePipelineAsync = async (desc) => {
        const p = await origCp(desc);
        p._entry = desc && desc.compute && desc.compute.entryPoint;
        return p;
      };
      const origRbe = dev.createRenderBundleEncoder.bind(dev);
      dev.createRenderBundleEncoder = (desc) => {
        const rbe = origRbe(desc);
        const origDi = rbe.drawIndirect.bind(rbe);
        rbe.drawIndirect = (buf, off) => { drawIndirectCount++; return origDi(buf, off); };
        return rbe;
      };
      const origEnc = dev.createCommandEncoder.bind(dev);
      dev.createCommandEncoder = (...ea) => {
        const enc = origEnc(...ea);
        const origCompute = enc.beginComputePass.bind(enc);
        enc.beginComputePass = (d) => {
          const cp = origCompute(d);
          let curEntry = null;
          const origSetP = cp.setPipeline.bind(cp);
          cp.setPipeline = (p) => { curEntry = p && p._entry; return origSetP(p); };
          const origDisp = cp.dispatchWorkgroups.bind(cp);
          cp.dispatchWorkgroups = (x, y, z) => {
            if (curEntry && curEntry.startsWith('cs_cull_')) cullDispatches.push({ entry: curEntry, x });
            return origDisp(x, y, z);
          };
          return cp;
        };
        const origRp = enc.beginRenderPass.bind(enc);
        enc.beginRenderPass = (d) => {
          const rp = origRp(d);
          const origDi = rp.drawIndirect.bind(rp);
          rp.drawIndirect = (buf, off) => { drawIndirectCount++; return origDi(buf, off); };
          const origEx = rp.executeBundles.bind(rp);
          rp.executeBundles = (bundles) => { executeBundlesCount += bundles.length; return origEx(bundles); };
          return rp;
        };
        return enc;
      };
      return dev;
    };
    return ad;
  };

  const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock });
  env.H.run('pr10-steady', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  await flushMicrotasks(24);

  const items = [];
  for (let i = 0; i < 2048; i++) items.push(mkRect((i % 64) * 16, Math.floor(i / 64) * 16, 12, 12, 0.2, 0.5, 0.8));
  const buf = pack(items);

  // Warm up: Frame 1 validates + triggers lazy cull compute & cull render pipeline compile; Frame 2 engages cull + records bundle
  for (let w = 0; w < 3; w++) {
    env.H.present(buf, items.length, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);
  }
  assert.ok(drawIndirectCount >= 1, `expected drawIndirect to be recorded after warmup, got ${drawIndirectCount}`);

  // Steady-state: 5 frames with 1-node local mutation -> 0 createBuffer, 0 createTexture, 3 cull dispatches/frame, bundle hit!
  trackingSteady = true;
  const exBefore = executeBundlesCount;
  for (let f = 0; f < 5; f++) {
    cullDispatches.length = 0;
    buf[10 * 64 + 8] = 0.1 + f * 0.15;
    assert.equal(env.H.present(buf, items.length, 0.1, 0.1, 0.1), 'presented');
    assert.equal(cullDispatches.length, 3, `frame ${f}: expected 3 cull passes (count, scan, scatter), got ${cullDispatches.length}`);
    assert.deepEqual(cullDispatches.map((d) => d.entry), ['cs_cull_count', 'cs_cull_scan', 'cs_cull_scatter']);
    assert.equal(cullDispatches[0].x, 8, '2048 instances / 256 = 8 workgroups');
    assert.equal(cullDispatches[1].x, 1, 'cs_cull_scan runs 1 workgroup');
    assert.equal(cullDispatches[2].x, 8, 'cs_cull_scatter runs 8 workgroups');
  }
  trackingSteady = false;
  assert.equal(steadyCreateBuffer, 0, `steady-state 2048-node frames must allocate 0 buffers, got ${steadyCreateBuffer}`);
  assert.equal(steadyCreateTexture, 0, `steady-state 2048-node frames must allocate 0 textures, got ${steadyCreateTexture}`);
  assert.equal(executeBundlesCount - exBefore, 5, 'all 5 steady-state frames must execute cached GPURenderBundle');

  // Stop & destroy: every created buffer must be destroyed exactly once (zero leak, zero double-destroy)
  env.H.stop();
  for (const b of createdBuffers) {
    assert.equal(b._destroyCalls, 1, `buffer (usage=0x${b._usage.toString(16)}, size=${b._size}) must be destroyed exactly once, got ${b._destroyCalls}`);
  }
});

test('PR10 R2 guards: deferred->fromCache upload, cull local-clip/neg-size/neg-sigma, hasVeil/optBg, and sync compute throw isolation', async () => {
  const mkRect = (x, y, w, h, r, g, b, a = 1) => {
    const o = inst(x, y, w, h, 0, 0);
    o[8] = r; o[9] = g; o[10] = b; o[11] = a;
    o[16] = -1e9; o[17] = -1e9; o[18] = 1e9; o[19] = 1e9;
    return o;
  };
  const pack = (items) => {
    const buf = new Float64Array(items.length * 64);
    for (let i = 0; i < items.length; i++) buf.set(items[i], i * 64);
    return buf;
  };

  // 1) WGSL structural + math checks for P1-2 & P2-1:
  //    - abs(inst.p.w) * 3.0 + 4.0 for kind == 2
  //    - normalize rlo/rhi before expanding grow
  //    - rot.w <= 0.5 uses pre-rotation local AABB (p0, p1) for a_clip
  assert.match(wgpuSource, /grow = abs\(inst\.p\.w\) \* 3\.0 \+ 4\.0;/);
  assert.match(wgpuSource, /let rlo = min\(inst\.rect\.xy, inst\.rect\.xy \+ inst\.rect\.zw\);/);
  assert.match(wgpuSource, /let use_screen_clip = inst\.rot\.x != 0\.0 && inst\.rot\.w > 0\.5;/);
  assert.match(wgpuSource, /let clip_lo = select\(p0, qlo, use_screen_clip\);/);

  // 2) P1-1: 'deferred' frame followed by same-n fromCache (renderPixelsAsync) MUST upload updated B.f32
  {
    const mock = makeMockGpu();
    let instBufRef = null;
    const instWrites = [];
    let releaseKind17 = null;
    const origReq = mock.gpu.requestAdapter.bind(mock.gpu);
    mock.gpu.requestAdapter = async (...a) => {
      const ad = await origReq(...a);
      const origDev = ad.requestDevice.bind(ad);
      ad.requestDevice = async (...da) => {
        const dev = await origDev(...da);
        const origCreateBuf = dev.createBuffer.bind(dev);
        dev.createBuffer = (desc) => {
          const b = origCreateBuf(desc);
          if ((desc.usage & 0x80) && desc.size >= 4096 * 256) instBufRef = b;
          return b;
        };
        const origWb = dev.queue.writeBuffer.bind(dev.queue);
        dev.queue.writeBuffer = (buf, off, data, dataOff, size) => {
          const bytes = size !== undefined ? size * (data.BYTES_PER_ELEMENT || 1) : (data.byteLength || 0);
          if (buf === instBufRef) instWrites.push({ off, bytes });
          return origWb(buf, off, data, dataOff, size);
        };
        const origRpAsync = dev.createRenderPipelineAsync.bind(dev);
        dev.createRenderPipelineAsync = (desc) => {
          if (desc && desc.fragment && desc.fragment.constants && desc.fragment.constants.ONE_KIND === 17) {
            return new Promise((res) => { releaseKind17 = () => res(origRpAsync(desc)); });
          }
          return origRpAsync(desc);
        };
        return dev;
      };
      return ad;
    };
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock });
    env.H.run('pr10-r2-def', () => {}, () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(24);
    const f1 = pack([mkRect(10, 10, 40, 40, 0.2, 0.4, 0.8), mkRect(60, 10, 40, 40, 0.3, 0.5, 0.9)]);
    env.H.present(f1, 2, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);

    // Same n=2, but uses kind=17 whose pipeline is pending -> returns 'deferred' after mutating B.f32
    const p17 = inst(10, 10, 40, 40, 17, 0.9, 0.1, 0.1, 1);
    p17[16] = -1e9; p17[17] = -1e9; p17[18] = 1e9; p17[19] = 1e9;
    const f2 = pack([mkRect(10, 10, 40, 40, 0.95, 0.1, 0.1), p17]);
    instWrites.length = 0;
    assert.equal(env.H.present(f2, 2, 0.1, 0.1, 0.1), 'deferred');
    assert.equal(instWrites.length, 0, 'deferred frame must not upload');
    await flushMicrotasks(8);
    assert.ok(releaseKind17, 'expected kind=17 pipeline to be pending');
    releaseKind17();
    await flushMicrotasks(24);

    // Now renderPixelsAsync triggers fromCache=true with same n=2 -> MUST upload the mutated f2 bytes!
    instWrites.length = 0;
    await env.H.renderPixelsAsync();
    await flushMicrotasks(12);
    assert.ok(instWrites.length >= 1 && instWrites[0].bytes > 0, 'fromCache after deferred same-n frame must upload updated instBuf bytes');
    env.H.stop();
  }

  // 3) P1-3 & optBg guard: hasVeil frame skips solid fast path; glass->solid transition binds live optBg & invalidates solidBundle on optBg change
  {
    const mock = makeMockGpu();
    let bundleCreateCount = 0;
    const optBindGroupsUsed = [];
    const origReq = mock.gpu.requestAdapter.bind(mock.gpu);
    mock.gpu.requestAdapter = async (...a) => {
      const ad = await origReq(...a);
      const origDev = ad.requestDevice.bind(ad);
      ad.requestDevice = async (...da) => {
        const dev = await origDev(...da);
        const origRbe = dev.createRenderBundleEncoder.bind(dev);
        dev.createRenderBundleEncoder = (desc) => {
          bundleCreateCount++;
          const rbe = origRbe(desc);
          const origSetBg = rbe.setBindGroup.bind(rbe);
          rbe.setBindGroup = (idx, bg, offs) => {
            if (idx === 2) optBindGroupsUsed.push(bg);
            return origSetBg(idx, bg, offs);
          };
          return rbe;
        };
        return dev;
      };
      return ad;
    };
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock });
    env.H.run('pr10-r2-veil', () => {}, () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(24);

    // Frame 1: glass + bare adaptive text (kind=7, slot 23 < 0, slot 6 != 0)
    const fg = inst(10, 10, 120, 60, 5, 1, 1, 1, 0.35);
    fg[4] = 12; fg[7] = 8; fg[20] = -1; fg[16] = -1e9; fg[17] = -1e9; fg[18] = 1e9; fg[19] = 1e9;
    const bare = inst(20, 20, 40, 16, 7, 0.1, 0.1, 0.1, 1);
    bare[6] = 1; bare[23] = -1; bare[16] = -1e9; bare[17] = -1e9; bare[18] = 1e9; bare[19] = 1e9;
    const fGlass = pack([mkRect(0, 0, 320, 200, 0.95, 0.95, 0.95), fg, bare]);
    for (let w = 0; w < 2; w++) {
      env.H.present(fGlass, 3, 0.95, 0.95, 0.95);
      await flushMicrotasks(24);
    }

    // Frame 2: drop glass, keep bare adaptive text (hasVeil=true) -> must NOT record solid RenderBundle
    bundleCreateCount = 0;
    const fBare = pack([mkRect(0, 0, 320, 200, 0.95, 0.95, 0.95), bare]);
    env.H.present(fBare, 2, 0.95, 0.95, 0.95);
    await flushMicrotasks(24);
    assert.equal(bundleCreateCount, 0, 'hasVeil frame must bypass solid RenderBundle fast path');

    // Frame 3: pure solid frame right after glass (ww.adTex exists) -> records solid RenderBundle with getOptBg()
    optBindGroupsUsed.length = 0;
    const fSolid = pack([mkRect(0, 0, 320, 200, 0.95, 0.95, 0.95), mkRect(20, 20, 60, 40, 0.2, 0.4, 0.8)]);
    env.H.present(fSolid, 2, 0.95, 0.95, 0.95);
    await flushMicrotasks(24);
    assert.ok(bundleCreateCount >= 1 && optBindGroupsUsed.length >= 1, 'solid frame after glass must bind live optBg in RenderBundle');
    env.H.stop();
  }

  // 4) P2-2: synchronous throw in createComputePipelineAsync stays on WebGPU direct draw, never falls back to WebGL2
  {
    const mock = makeMockGpu();
    let syncThrowHits = 0;
    const origReq = mock.gpu.requestAdapter.bind(mock.gpu);
    mock.gpu.requestAdapter = async (...a) => {
      const ad = await origReq(...a);
      const origDev = ad.requestDevice.bind(ad);
      ad.requestDevice = async (...da) => {
        const dev = await origDev(...da);
        const origCp = dev.createComputePipelineAsync.bind(dev);
        dev.createComputePipelineAsync = (desc) => {
          if (desc && desc.compute && desc.compute.entryPoint && desc.compute.entryPoint.startsWith('cs_cull_')) {
            syncThrowHits++;
            throw new Error('sync createComputePipelineAsync throw');
          }
          return origCp(desc);
        };
        return dev;
      };
      return ad;
    };
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock });
    env.H.run('pr10-r2-sync-throw', () => {}, () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(24);
    const items = [];
    for (let i = 0; i < 1200; i++) items.push(mkRect((i % 40) * 10, Math.floor(i / 40) * 10, 8, 8, 0.3, 0.6, 0.9));
    const buf = pack(items);
    for (let f = 0; f < 3; f++) {
      const st = env.H.present(buf, items.length, 0.1, 0.1, 0.1);
      assert.ok(st === 'presented' || st === 'pending-scope', `frame ${f} must stay on WebGPU, got ${st}`);
      await flushMicrotasks(24);
    }
    assert.equal(env.H.backendKind(), 'webgpu', 'sync throw in createComputePipelineAsync must not fall back to WebGL2');
    assert.ok(syncThrowHits > 0, 'expected sync throw path to be exercised');
    env.H.stop();
  }
});

test('Stage 3b zero-rescan: retained fast path (2048-node Float32Array/offset & Float64Array, dirty-slice upload, 0 allocs, 0-byte UBO/cullUBO, renderPixelsAsync)', async () => {
  const mkRect = (x, y, w, h, r, g, b, a = 1) => {
    const o = inst(x, y, w, h, 0, 0);
    o[8] = r; o[9] = g; o[10] = b; o[11] = a;
    o[16] = -1e9; o[17] = -1e9; o[18] = 1e9; o[19] = 1e9;
    return o;
  };
  const packF32 = (items, byteOffset = 0) => {
    const ab = new ArrayBuffer(byteOffset + items.length * 64 * 4);
    const buf = new Float32Array(ab, byteOffset, items.length * 64);
    for (let i = 0; i < items.length; i++) buf.set(items[i], i * 64);
    return buf;
  };
  const packF64 = (items) => {
    const buf = new Float64Array(items.length * 64);
    for (let i = 0; i < items.length; i++) buf.set(items[i], i * 64);
    return buf;
  };

  const mock = makeMockGpu();
  let instBufRef = null;
  let uboBufRef = null;
  let cullUboBufRef = null;
  const instWrites = [];
  const uboWrites = [];
  const cullUboWrites = [];
  let steadyCreateBuffer = 0;
  let steadyCreateTexture = 0;
  let trackingSteady = false;
  let bundleCreateCount = 0;
  let executeBundlesCount = 0;
  let cullDispatches = 0;

  const origReq = mock.gpu.requestAdapter.bind(mock.gpu);
  mock.gpu.requestAdapter = async (...a) => {
    const ad = await origReq(...a);
    const origDev = ad.requestDevice.bind(ad);
    ad.requestDevice = async (...da) => {
      const dev = await origDev(...da);
      const origCreateBuf = dev.createBuffer.bind(dev);
      dev.createBuffer = (desc) => {
        if (trackingSteady) steadyCreateBuffer++;
        const b = origCreateBuf(desc);
        if ((desc.usage & 0x80) && desc.size >= 4096 * 256) instBufRef = b;
        if ((desc.usage & 0x40) && !uboBufRef && desc.size >= 624 * 16) uboBufRef = b;
        if ((desc.usage & 0x40) && uboBufRef && b !== uboBufRef && desc.size === 64 * 256) cullUboBufRef = b;
        return b;
      };
      const origCreateTex = dev.createTexture.bind(dev);
      dev.createTexture = (desc) => {
        if (trackingSteady) steadyCreateTexture++;
        return origCreateTex(desc);
      };
      const origWb = dev.queue.writeBuffer.bind(dev.queue);
      dev.queue.writeBuffer = (buf, off, data, dataOff, size) => {
        const bytes = size !== undefined ? size * (data.BYTES_PER_ELEMENT || 1) : (data.byteLength || 0);
        if (buf === instBufRef) instWrites.push({ off, bytes });
        if (buf === uboBufRef) uboWrites.push({ off, bytes });
        if (buf === cullUboBufRef) cullUboWrites.push({ off, bytes });
        return origWb(buf, off, data, dataOff, size);
      };
      const origRbe = dev.createRenderBundleEncoder.bind(dev);
      dev.createRenderBundleEncoder = (desc) => {
        bundleCreateCount++;
        return origRbe(desc);
      };
      const origEnc = dev.createCommandEncoder.bind(dev);
      dev.createCommandEncoder = (...ea) => {
        const enc = origEnc(...ea);
        const origCp = enc.beginComputePass.bind(enc);
        enc.beginComputePass = (d) => {
          const cp = origCp(d);
          const origDisp = cp.dispatchWorkgroups.bind(cp);
          cp.dispatchWorkgroups = (...pa) => { cullDispatches++; return origDisp(...pa); };
          return cp;
        };
        const origRp = enc.beginRenderPass.bind(enc);
        enc.beginRenderPass = (d) => {
          const rp = origRp(d);
          const origEx = rp.executeBundles.bind(rp);
          rp.executeBundles = (bundles) => { executeBundlesCount += bundles.length; return origEx(bundles); };
          return rp;
        };
        return enc;
      };
      return dev;
    };
    return ad;
  };

  const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock });
  env.H.run('stage3b-zero-rescan', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  await flushMicrotasks(24);

  const items = [];
  for (let i = 0; i < 2048; i++) {
    items.push(mkRect((i % 64) * 14, Math.floor(i / 64) * 14, 10, 10, 0.2, 0.4, 0.7));
  }
  // Use non-zero 4-byte-aligned byteOffset (like WASM linear memory views)
  const buf = packF32(items, 256);

  // Warm up so fastRect, cullCs, and cullRenderPipe are fully upgraded and solidBundle is recorded
  for (let w = 0; w < 4; w++) {
    env.H.present(buf, items.length, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);
  }
  const steadyBundles = bundleCreateCount;
  assert.ok(steadyBundles >= 1, 'expected steady solidBundle after warmup');

  // Steady-state: 5 frames mutating 2 adjacent nodes (color + position)
  // Spy on buf.subarray to PROVE zero-rescan fast path only copies the tiny dirty slice (never full [0, 2048*64))!
  const subarrayRanges = [];
  const origBufSubarray = buf.subarray.bind(buf);
  buf.subarray = (s, e) => {
    subarrayRanges.push([s, e]);
    return origBufSubarray(s, e);
  };
  trackingSteady = true;
  const exBefore = executeBundlesCount;
  for (let f = 0; f < 5; f++) {
    instWrites.length = 0;
    uboWrites.length = 0;
    cullUboWrites.length = 0;
    subarrayRanges.length = 0;
    cullDispatches = 0;
    buf[40 * 64 + 0] = 561 + f;
    buf[40 * 64 + 8] = 0.15 + f * 0.15;
    buf[41 * 64 + 9] = 0.25 + f * 0.12;
    assert.equal(env.H.present(buf, items.length, 0.1, 0.1, 0.1), 'presented');
    assert.equal(subarrayRanges.length, 1, `frame ${f}: zero-rescan must copy only 1 dirty slice into B.f32`);
    assert.ok(subarrayRanges[0][1] - subarrayRanges[0][0] <= 128, `frame ${f}: B.f32 copy must be <= 128 floats (not full ${items.length * 64}), got ${subarrayRanges[0][1] - subarrayRanges[0][0]}`);
    assert.equal(instWrites.length, 1, `frame ${f}: expected 1 dirty-slice instBuf upload`);
    assert.ok(instWrites[0].bytes > 0 && instWrites[0].bytes <= 512, `frame ${f}: expected <= 512 B upload for 2 nodes, got ${instWrites[0].bytes}`);
    assert.equal(instWrites[0].off, 40 * 256, `frame ${f}: dirty upload offset must start at node 40`);
    assert.equal(uboWrites.length, 0, `frame ${f}: steady-state uboBuf upload must be 0 bytes`);
    assert.equal(cullUboWrites.length, 0, `frame ${f}: steady-state cullUboBuf upload must be 0 bytes`);
    assert.equal(cullDispatches, 3, `frame ${f}: expected 3 compute cull dispatches`);
  }
  trackingSteady = false;
  assert.equal(steadyCreateBuffer, 0, '0 buffer allocs in steady-state zero-rescan');
  assert.equal(steadyCreateTexture, 0, '0 texture allocs in steady-state zero-rescan');
  assert.equal(bundleCreateCount, steadyBundles, '0 new RenderBundles created in steady-state zero-rescan');
  assert.equal(executeBundlesCount - exBefore, 5, 'all 5 steady frames must execute cached RenderBundle');

  // renderPixelsAsync() immediately after zero-rescan directSwap must read back cleanly with 0-byte instBuf upload
  instWrites.length = 0;
  const px = await env.H.renderPixelsAsync();
  await flushMicrotasks(12);
  assert.ok(px && px.w > 0 && px.h > 0 && px.px && px.px.length === px.w * px.h * 4, 'renderPixelsAsync must succeed after zero-rescan');
  assert.equal(instWrites.length, 0, 'renderPixelsAsync fromCache after zero-rescan must upload 0 bytes to instBuf');
  assert.equal(bundleCreateCount, steadyBundles, 'renderPixelsAsync must reuse cached RenderBundle');

  // Float64Array retained canvas also hits zero-rescan fast path cleanly
  const buf64 = packF64(items);
  buf64[40 * 64 + 0] = buf[40 * 64 + 0];
  buf64[40 * 64 + 8] = buf[40 * 64 + 8];
  buf64[41 * 64 + 9] = buf[41 * 64 + 9];
  instWrites.length = 0;
  uboWrites.length = 0;
  cullUboWrites.length = 0;
  buf64[50 * 64 + 8] = 0.88;
  assert.equal(env.H.present(buf64, items.length, 0.1, 0.1, 0.1), 'presented');
  assert.equal(bundleCreateCount, steadyBundles, 'Float64Array 1-node color change must hit cached RenderBundle');
  assert.equal(instWrites.length, 1);
  assert.equal(instWrites[0].bytes, 4, 'Float64Array 1-float mutation must upload exact 4 bytes');
  // Cross-realm Float32Array (e.g. iframe / parent window) must ALSO hit zero-rescan fast path
  const xRealmBuf = vm.runInNewContext('new Float32Array(len)', { len: items.length * 64 });
  xRealmBuf.set(buf);
  xRealmBuf[50 * 64 + 8] = 0.88;
  xRealmBuf[51 * 64 + 8] = 0.77;
  instWrites.length = 0;
  uboWrites.length = 0;
  cullUboWrites.length = 0;
  assert.equal(env.H.present(xRealmBuf, items.length, 0.1, 0.1, 0.1), 'presented');
  assert.equal(bundleCreateCount, steadyBundles, 'cross-realm Float32Array 1-node color change must hit cached RenderBundle');
  assert.equal(instWrites.length, 1);
  assert.equal(instWrites[0].bytes, 4, 'cross-realm Float32Array 1-float mutation must upload exact 4 bytes');
  assert.equal(uboWrites.length, 0);
  assert.equal(cullUboWrites.length, 0);

  env.H.stop();
});

test('Stage 3b zero-rescan: all 9 structural invalidation negative controls exit fast path with zero stale replay', async () => {
  const mkRect = (x, y, w, h, r, g, b, a = 1) => {
    const o = inst(x, y, w, h, 0, 0);
    o[8] = r; o[9] = g; o[10] = b; o[11] = a;
    o[16] = -1e9; o[17] = -1e9; o[18] = 1e9; o[19] = 1e9;
    return o;
  };
  const packF32 = (items) => {
    const buf = new Float32Array(items.length * 64);
    for (let i = 0; i < items.length; i++) buf.set(items[i], i * 64);
    return buf;
  };

  async function setupSteady({ search = '?INVAR_WEB_BACKEND=webgpu', includeBgClearRect = false } = {}) {
    const mock = makeMockGpu();
    let bundleCreateCount = 0;
    let executeBundlesCount = 0;
    let cullDispatches = 0;
    let instBufRef = null;
    const instWrites = [];
    const origReq = mock.gpu.requestAdapter.bind(mock.gpu);
    mock.gpu.requestAdapter = async (...a) => {
      const ad = await origReq(...a);
      const origDev = ad.requestDevice.bind(ad);
      ad.requestDevice = async (...da) => {
        const dev = await origDev(...da);
        const origCreateBuf = dev.createBuffer.bind(dev);
        dev.createBuffer = (desc) => {
          const b = origCreateBuf(desc);
          if ((desc.usage & 0x80) && desc.size >= 4096 * 256) instBufRef = b;
          return b;
        };
        const origWb = dev.queue.writeBuffer.bind(dev.queue);
        dev.queue.writeBuffer = (buf, off, data, dataOff, size) => {
          const bytes = size !== undefined ? size * (data.BYTES_PER_ELEMENT || 1) : (data.byteLength || 0);
          if (buf === instBufRef) instWrites.push({ off, bytes });
          return origWb(buf, off, data, dataOff, size);
        };
        const origRbe = dev.createRenderBundleEncoder.bind(dev);
        dev.createRenderBundleEncoder = (desc) => {
          bundleCreateCount++;
          return origRbe(desc);
        };
        const origEnc = dev.createCommandEncoder.bind(dev);
        dev.createCommandEncoder = (...ea) => {
          const enc = origEnc(...ea);
          const origCp = enc.beginComputePass.bind(enc);
          enc.beginComputePass = (d) => {
            const cp = origCp(d);
            const origDisp = cp.dispatchWorkgroups.bind(cp);
            cp.dispatchWorkgroups = (...pa) => { cullDispatches++; return origDisp(...pa); };
            return cp;
          };
          const origRp = enc.beginRenderPass.bind(enc);
          enc.beginRenderPass = (d) => {
            const rp = origRp(d);
            const origEx = rp.executeBundles.bind(rp);
            rp.executeBundles = (bundles) => { executeBundlesCount += bundles.length; return origEx(bundles); };
            return rp;
          };
          return enc;
        };
        return dev;
      };
      return ad;
    };
    const env = createEnv({ search, mockGpu: mock });
    env.H.run('stage3b-neg', () => {}, () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(24);
    const items = [];
    if (includeBgClearRect) {
      items.push(mkRect(0, 0, 800, 600, 0.1, 0.1, 0.1, 1));
    }
    while (items.length < 128) {
      const i = items.length;
      items.push(mkRect((i % 16) * 16 + 4, Math.floor(i / 16) * 16 + 4, 12, 12, 0.2, 0.4, 0.8, 1));
    }
    const buf = packF32(items);
    for (let w = 0; w < 4; w++) {
      env.H.present(buf, items.length, 0.1, 0.1, 0.1);
      await flushMicrotasks(24);
    }
    return {
      env, buf, n: items.length, instWrites,
      getBundles: () => bundleCreateCount,
      getExecs: () => executeBundlesCount,
      getCull: () => cullDispatches,
    };
  }

  // (1) kind change (0 -> 16)
  {
    const s = await setupSteady();
    const b0 = s.getBundles();
    s.buf[10 * 64 + 5] = 16;
    s.env.H.present(s.buf, s.n, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);
    assert.ok(s.getBundles() > b0, '(1) kind change must exit zero-rescan and re-record bundle');
    s.env.H.stop();
  }

  // (2) tid change (0 -> image tid)
  {
    const s = await setupSteady();
    const raw = new Uint8Array(16 + 4 * 4 * 4);
    raw.set([77, 66, 82, 65, 87, 80, 82, 69, 4, 0, 0, 0, 4, 0, 0, 0], 0);
    raw.fill(255, 16);
    const tid = s.env.H.imageLoadBytes(raw, 0);
    await flushMicrotasks(16);
    const b0 = s.getBundles();
    s.buf[10 * 64 + 20] = tid;
    s.env.H.present(s.buf, s.n, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);
    assert.ok(s.getBundles() > b0, '(2) tid change must exit zero-rescan and re-record bundle');
    s.env.H.stop();
  }

  // (3) arr[b+23] < 0 (adaptive / full-core trigger)
  {
    const s = await setupSteady();
    const b0 = s.getBundles();
    s.buf[10 * 64 + 23] = -1;
    s.env.H.present(s.buf, s.n, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);
    // Pipeline for full-core may defer once while compiling; present again after flush
    s.env.H.present(s.buf, s.n, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);
    assert.ok(s.getBundles() > b0, '(3) arr[b+23] < 0 must exit zero-rescan and re-record bundle');
    s.env.H.stop();
  }

  // (4) rclip (rounded clip radii) exits SHORT_CLIP / fastRect
  {
    const s = await setupSteady();
    const b0 = s.getBundles();
    s.buf[10 * 64 + 24] = 8; s.buf[10 * 64 + 25] = 8; s.buf[10 * 64 + 26] = 8; s.buf[10 * 64 + 27] = 8;
    s.buf[10 * 64 + 60] = 0; s.buf[10 * 64 + 61] = 0; s.buf[10 * 64 + 62] = 40; s.buf[10 * 64 + 63] = 40;
    s.env.H.present(s.buf, s.n, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);
    assert.ok(s.getBundles() > b0, '(4) rclip change must exit zero-rescan and re-record bundle');
    s.env.H.stop();
  }

  // (5) rotation rot (slot 32 != 0) exits SHORT_CLIP / fastRect
  {
    const s = await setupSteady();
    const b0 = s.getBundles();
    s.buf[10 * 64 + 32] = 0.5;
    s.env.H.present(s.buf, s.n, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);
    assert.ok(s.getBundles() > b0, '(5) rotation change must exit zero-rescan and re-record bundle');
    s.env.H.stop();
  }

  // (6) stroke + transparent fill (genuinely bandable hollow border under stripsOn) exits solidBundle
  {
    const s = await setupSteady();
    const b0 = s.getBundles();
    const ex0 = s.getExecs();
    s.buf[10 * 64 + 0] = 20; s.buf[10 * 64 + 1] = 20;
    s.buf[10 * 64 + 2] = 200; s.buf[10 * 64 + 3] = 120;
    s.buf[10 * 64 + 6] = 2;    // stroke > 0
    s.buf[10 * 64 + 11] = 0;   // fill alpha == 0 -> bandable!
    s.env.H.present(s.buf, s.n, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);
    assert.equal(s.getExecs(), ex0, '(6) bandable stroke flip must exit zero-rescan solidBundle (not execute stale bundle)');
    assert.equal(s.getBundles(), b0, '(6) bandable run disables solidBundle instead of replaying stale bundle');
    s.env.H.stop();
  }

  // (7) idx===0 isRedundantClearRect + background color change
  {
    const s = await setupSteady({ includeBgClearRect: true });
    const b0 = s.getBundles();
    // Change clear color while idx=0 stays (0.1, 0.1, 0.1) -> idx=0 is NO LONGER redundant clear rect!
    s.env.H.present(s.buf, s.n, 0.8, 0.2, 0.2);
    await flushMicrotasks(24);
    assert.ok(s.getBundles() > b0, '(7) bg clear color change with firstClearSkipped>0 must exit zero-rescan and re-record');
    s.env.H.stop();
  }

  // (8) imgView mipmap upgrade (wgpuView0 -> wgpuView) invalidates solidBundle via usedTids
  {
    const mock = makeMockGpu();
    let imgTex = null;
    let mipL1Throws = 1;
    let bundleCreateCount = 0;
    const bundleImgViews = [];
    const origReq = mock.gpu.requestAdapter.bind(mock.gpu);
    mock.gpu.requestAdapter = async (...a) => {
      const ad = await origReq(...a);
      const origDev = ad.requestDevice.bind(ad);
      ad.requestDevice = async (...da) => {
        const dev = await origDev(...da);
        const origTex = dev.createTexture.bind(dev);
        dev.createTexture = (desc) => {
          const t = origTex(desc);
          const tw = desc && desc.size ? (Array.isArray(desc.size) ? desc.size[0] : desc.size.width) : 0;
          if (desc && desc.mipLevelCount > 1 && tw === 64) {
            imgTex = t;
            const origView = t.createView.bind(t);
            t.createView = (vd) => {
              if (vd && vd.baseMipLevel === 1 && mipL1Throws > 0) {
                mipL1Throws--;
                throw new Error('simulated L1 fault');
              }
              const v = origView(vd);
              v._vd = vd || null;
              v._tex = t;
              return v;
            };
          }
          return t;
        };
        const origBg = dev.createBindGroup.bind(dev);
        dev.createBindGroup = (desc) => {
          const bg = origBg(desc);
          if (desc && Array.isArray(desc.entries)) {
            for (const e of desc.entries) {
              if (e && e.resource && e.resource._tex === imgTex) bg._imgVd = e.resource._vd;
            }
          }
          return bg;
        };
        const origRbe = dev.createRenderBundleEncoder.bind(dev);
        dev.createRenderBundleEncoder = (desc) => {
          bundleCreateCount++;
          const rbe = origRbe(desc);
          const origSetBg = rbe.setBindGroup.bind(rbe);
          rbe.setBindGroup = (slot, bg, ...rest) => {
            if (slot === 1 && bg && bg._imgVd !== undefined) bundleImgViews.push(bg._imgVd);
            return origSetBg(slot, bg, ...rest);
          };
          return rbe;
        };
        return dev;
      };
      return ad;
    };
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock });
    env.H.run('stage3b-mip-upgrade', () => {}, () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(24);
    const raw = new Uint8Array(16 + 64 * 64 * 4);
    raw.set([77, 66, 82, 65, 87, 80, 82, 69, 64, 0, 0, 0, 64, 0, 0, 0], 0);
    raw.fill(200, 16);
    const tid = env.H.imageLoadBytes(raw, 0);
    const imgInst = inst(10, 10, 64, 64, 4, 1, 1, 1, 1);
    imgInst[12] = 0; imgInst[13] = 0; imgInst[14] = 1; imgInst[15] = 1;
    imgInst[16] = -1e9; imgInst[17] = -1e9; imgInst[18] = 1e9; imgInst[19] = 1e9;
    imgInst[20] = tid;
    const buf = packF32([mkRect(0, 0, 100, 100, 0.2, 0.3, 0.4), imgInst]);
    // Frame 1 validates (triggers mip L1 fault -> base-only view0)
    let st1 = null;
    env.win.queueMicrotask(() => { st1 = env.H.present(buf, 2, 0.1, 0.1, 0.1); });
    await flushMicrotasks(24);
    assert.ok(st1 === 'presented' || st1 === 'pending-scope');
    // Frame 2 records bundle (either still view0 or already upgraded to full view once flush ran)
    env.H.present(buf, 2, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);
    // Simulate late mipmap ready upgrade after a view0 bundle exists: clear mipBaseOnlyTex by presenting after retry
    env.H.present(buf, 2, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);
    assert.ok(bundleCreateCount >= 1, '(8) image solid frame must record RenderBundle');
    assert.equal(bundleImgViews[bundleImgViews.length - 1], null, '(8) final RenderBundle must bind full mipmap wgpuView (not stale wgpuView0)');
    env.H.stop();
  }

  // (9) INVAR_WEB_GPU_DRIVEN=0 switch disables zero-rescan, RenderBundle, and incremental shadow
  {
    const s = await setupSteady({ search: '?INVAR_WEB_BACKEND=webgpu&INVAR_WEB_GPU_DRIVEN=0' });
    assert.equal(s.getBundles(), 0, '(9) INVAR_WEB_GPU_DRIVEN=0 must record 0 RenderBundles');
    assert.equal(s.getExecs(), 0, '(9) INVAR_WEB_GPU_DRIVEN=0 must execute 0 RenderBundles');
    s.instWrites.length = 0;
    s.buf[10 * 64 + 8] = 0.77;
    s.env.H.present(s.buf, s.n, 0.1, 0.1, 0.1);
    await flushMicrotasks(12);
    assert.equal(s.instWrites.length, 1);
    assert.equal(s.instWrites[0].bytes, (s.n + 1) * 256, '(9) INVAR_WEB_GPU_DRIVEN=0 must full-upload instBuf');
    s.env.H.stop();
  }
});

test('Stage 3b zero-rescan: layerRender, popup window switch, deferred->fromCache, plain JS Array fallback, and large-dirty scan.runs reuse', async () => {
  const mkRect = (x, y, w, h, r, g, b, a = 1) => {
    const o = inst(x, y, w, h, 0, 0);
    o[8] = r; o[9] = g; o[10] = b; o[11] = a;
    o[16] = -1e9; o[17] = -1e9; o[18] = 1e9; o[19] = 1e9;
    return o;
  };
  const packF32 = (items) => {
    const buf = new Float32Array(items.length * 64);
    for (let i = 0; i < items.length; i++) buf.set(items[i], i * 64);
    return buf;
  };

  const mock = makeMockGpu();
  let instBufRef = null;
  const instWrites = [];
  let bundleCreateCount = 0;
  let releaseKind17 = null;
  const origReq = mock.gpu.requestAdapter.bind(mock.gpu);
  mock.gpu.requestAdapter = async (...a) => {
    const ad = await origReq(...a);
    const origDev = ad.requestDevice.bind(ad);
    ad.requestDevice = async (...da) => {
      const dev = await origDev(...da);
      const origCreateBuf = dev.createBuffer.bind(dev);
      dev.createBuffer = (desc) => {
        const b = origCreateBuf(desc);
        if ((desc.usage & 0x80) && desc.size >= 4096 * 256) instBufRef = b;
        return b;
      };
      const origWb = dev.queue.writeBuffer.bind(dev.queue);
      dev.queue.writeBuffer = (buf, off, data, dataOff, size) => {
        const bytes = size !== undefined ? size * (data.BYTES_PER_ELEMENT || 1) : (data.byteLength || 0);
        if (buf === instBufRef) instWrites.push({ off, bytes });
        return origWb(buf, off, data, dataOff, size);
      };
      const origRbe = dev.createRenderBundleEncoder.bind(dev);
      dev.createRenderBundleEncoder = (desc) => {
        bundleCreateCount++;
        return origRbe(desc);
      };
      const origRpAsync = dev.createRenderPipelineAsync.bind(dev);
      dev.createRenderPipelineAsync = (desc) => {
        if (desc && desc.fragment && desc.fragment.constants && desc.fragment.constants.ONE_KIND === 17) {
          return new Promise((res) => { releaseKind17 = () => res(origRpAsync(desc)); });
        }
        return origRpAsync(desc);
      };
      return dev;
    };
    return ad;
  };

  const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock });
  env.H.run('stage3b-guards', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  await flushMicrotasks(24);

  const items = [];
  items.push(mkRect(0, 0, 800, 600, 0.1, 0.1, 0.1, 1)); // leading redundant clear rect
  for (let i = 1; i < 400; i++) items.push(mkRect((i % 20) * 16, Math.floor(i / 20) * 16, 12, 12, 0.2, 0.4, 0.8, 1));
  const buf = packF32(items);
  for (let w = 0; w < 4; w++) {
    env.H.present(buf, items.length, 0.1, 0.1, 0.1);
    await flushMicrotasks(24);
  }
  const steadyBundles = bundleCreateCount;

  // 1) Plain JS Array fallback (not Float32Array/Float64Array) must succeed cleanly without throwing
  const plainArr = Array.from(buf);
  plainArr[20 * 64 + 8] = 0.91;
  instWrites.length = 0;
  assert.equal(env.H.present(plainArr, items.length, 0.1, 0.1, 0.1), 'presented');
  assert.equal(instWrites.length, 1);
  assert.equal(instWrites[0].bytes, 4, 'plain JS array still gets incremental upload via normal path');

  // Re-sync buf with plainArr mutation and hit fast path
  buf[20 * 64 + 8] = 0.91;
  buf[20 * 64 + 9] = 0.33;
  instWrites.length = 0;
  assert.equal(env.H.present(buf, items.length, 0.1, 0.1, 0.1), 'presented');
  assert.equal(bundleCreateCount, steadyBundles);
  assert.equal(instWrites[0].bytes, 4);

  // 2) Large dirty mutation (> 256 instances) exits zero-rescan cleanly and uses single-pass scan.runs reuse
  for (let i = 1; i < 350; i++) buf[i * 64 + 1] += 2;
  instWrites.length = 0;
  assert.equal(env.H.present(buf, items.length, 0.1, 0.1, 0.1), 'presented');
  assert.equal(bundleCreateCount, steadyBundles, 'large pure-position scroll reuses RenderBundle via normal path');
  assert.equal(instWrites.length, 1);
  assert.equal(instWrites[0].bytes, (items.length + 1) * 256, '>60% dirty triggers full instBuf upload');

  // 3) layerRender invalidates shadow -> next present must full-upload (never skip via zero-rescan)
  const layerBuf = packF32([mkRect(0, 0, 32, 32, 0.9, 0.2, 0.2)]);
  assert.equal(env.H.layerRender(1, 32, 32, 1, layerBuf, 1), 1);
  instWrites.length = 0;
  assert.equal(env.H.present(buf, items.length, 0.1, 0.1, 0.1), 'presented');
  assert.equal(instWrites.length, 1);
  assert.equal(instWrites[0].bytes, (items.length + 1) * 256, 'after layerRender, next Float32Array present must full-upload');

  // 4) deferred frame (kind=17 pending) followed by renderPixelsAsync (fromCache) must upload mutated data
  const savedKind = buf[30 * 64 + 5];
  buf[30 * 64 + 5] = 17;
  instWrites.length = 0;
  assert.equal(env.H.present(buf, items.length, 0.1, 0.1, 0.1), 'deferred');
  assert.equal(instWrites.length, 0, 'deferred frame must not upload');
  await flushMicrotasks(8);
  assert.ok(releaseKind17, 'kind=17 pipeline must be pending');
  releaseKind17();
  await flushMicrotasks(24);
  instWrites.length = 0;
  const pxDef = await env.H.renderPixelsAsync();
  await flushMicrotasks(12);
  assert.ok(pxDef && pxDef.w > 0, 'renderPixelsAsync after deferred frame must succeed');
  assert.ok(instWrites.length >= 1 && instWrites[0].bytes > 0, 'fromCache after deferred must upload pending B.f32');
  buf[30 * 64 + 5] = savedKind;

  // 5) Popup window switch: drawing in popup overwrites instBuf/instShadowWin -> returning to main window must full-upload
  {
    const popupBuf = packF32([mkRect(4, 4, 80, 60, 0.9, 0.4, 0.1)]);
    let popupDrawn = false;
    let popWid2 = 0;
    const mock2 = makeMockGpu();
    let instBuf2 = null;
    const writes2 = [];
    const origReq2 = mock2.gpu.requestAdapter.bind(mock2.gpu);
    mock2.gpu.requestAdapter = async (...a) => {
      const ad = await origReq2(...a);
      const origDev2 = ad.requestDevice.bind(ad);
      ad.requestDevice = async (...da) => {
        const dev = await origDev2(...da);
        const origCb2 = dev.createBuffer.bind(dev);
        dev.createBuffer = (desc) => {
          const b = origCb2(desc);
          if ((desc.usage & 0x80) && desc.size >= 4096 * 256) instBuf2 = b;
          return b;
        };
        const origWb2 = dev.queue.writeBuffer.bind(dev.queue);
        dev.queue.writeBuffer = (b, off, data, dataOff, size) => {
          const bytes = size !== undefined ? size * (data.BYTES_PER_ELEMENT || 1) : (data.byteLength || 0);
          if (b === instBuf2) writes2.push({ off, bytes });
          return origWb2(b, off, data, dataOff, size);
        };
        return dev;
      };
      return ad;
    };
    const env2 = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock2 });
    env2.win.open = () => {
      const pBody = {
        tagName: 'BODY', children: [], style: { cssText: '' },
        appendChild(ch) { this.children.push(ch); ch.parentNode = this; return ch; },
        insertBefore(ch, ref) {
          const i = this.children.indexOf(ref);
          if (i < 0) this.children.push(ch); else this.children.splice(i, 0, ch);
          ch.parentNode = this; return ch;
        },
        removeChild(ch) { const i = this.children.indexOf(ch); if (i >= 0) this.children.splice(i, 1); ch.parentNode = null; },
        replaceChild(next, old) {
          const i = this.children.indexOf(old);
          if (i >= 0) { old.parentNode = null; next.parentNode = this; this.children[i] = next; }
          return old;
        },
      };
      const pDoc = {
        title: '', body: pBody, head: { appendChild() {}, style: {} },
        documentElement: { style: {} }, hidden: false,
        createElement: (tag) => env2.document.createElement(tag),
        getElementById: (id) => pBody.children.find((el) => el.id === id) || null,
        addEventListener() {},
      };
      return {
        document: pDoc, closed: false, devicePixelRatio: 2,
        innerWidth: 320, innerHeight: 200,
        addEventListener() {}, removeEventListener() {},
        requestAnimationFrame: (fn) => env2.win.requestAnimationFrame(fn),
        cancelAnimationFrame() {},
        focus() {},
        close() { this.closed = true; },
      };
    };
    const mainBuf2 = packF32([mkRect(10, 10, 40, 40, 0.2, 0.5, 0.8), mkRect(60, 10, 40, 40, 0.3, 0.6, 0.9)]);
    env2.H.run('stage3b-win-switch', () => {
      const wid = env2.H.windows(4, 0, '');
      if (wid === popWid2 && popWid2 > 0) {
        env2.H.present(popupBuf, 1, 0.2, 0.2, 0.2);
        popupDrawn = true;
      } else {
        env2.H.present(mainBuf2, 2, 0.1, 0.1, 0.1);
      }
    }, () => {}, () => {}, () => {}, () => {});
    await env2.H.ready;
    await flushMicrotasks(24);
    for (let k = 0; k < 3; k++) {
      env2.H.present(mainBuf2, 2, 0.1, 0.1, 0.1);
      await flushMicrotasks(24);
    }
    popWid2 = env2.H.windows(1, 0, JSON.stringify({ w: 320, h: 200 }));
    assert.ok(popWid2 > 0, 'popup window must open on WebGPU');
    while (env2.rafs.length > 0) {
      const cb = env2.rafs.shift();
      cb(performance.now());
      await flushMicrotasks(12);
    }
    assert.ok(popupDrawn, 'popup window frame must have drawn into shared instBuf');
    // Returning to main window with IDENTICAL mainBuf2 MUST full-upload (instShadowWin was popup!)
    writes2.length = 0;
    assert.equal(env2.H.present(mainBuf2, 2, 0.1, 0.1, 0.1), 'presented');
    assert.equal(writes2.length, 1, 'main window after popup draw must upload instBuf');
    assert.equal(writes2[0].bytes, 3 * 256, 'main window after popup draw must full-upload instBuf');
    env2.H.stop();
  }

  // 6) preDiff + veilAssign P1 guard: mutating only kind=7 arr[b+23] to -1 triggers hasVeil -> veilAssign mutates B.f32[b+6] (< b+23),
  //    so drawWgpuFrame must clear preDiff and upload range covering BOTH b+6 and b+23 (never drop b+6!)
  {
    const mockV = makeMockGpu();
    let instBufV = null;
    const writesV = [];
    const origReqV = mockV.gpu.requestAdapter.bind(mockV.gpu);
    mockV.gpu.requestAdapter = async (...a) => {
      const ad = await origReqV(...a);
      const origDevV = ad.requestDevice.bind(ad);
      ad.requestDevice = async (...da) => {
        const dev = await origDevV(...da);
        const origCbV = dev.createBuffer.bind(dev);
        dev.createBuffer = (desc) => {
          const b = origCbV(desc);
          if ((desc.usage & 0x80) && desc.size >= 4096 * 256) instBufV = b;
          return b;
        };
        const origWbV = dev.queue.writeBuffer.bind(dev.queue);
        dev.queue.writeBuffer = (b, off, data, dataOff, size) => {
          const bytes = size !== undefined ? size * (data.BYTES_PER_ELEMENT || 1) : (data.byteLength || 0);
          if (b === instBufV) writesV.push({ off, bytes });
          return origWbV(b, off, data, dataOff, size);
        };
        return dev;
      };
      return ad;
    };
    const envV = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mockV });
    envV.H.run('stage3b-veil-prediff', () => {}, () => {}, () => {}, () => {}, () => {});
    await envV.H.ready;
    await flushMicrotasks(24);
    const k7 = inst(20, 20, 40, 16, 7, 0);
    k7[6] = 77;   // non-zero veil identity key; not active while slot 23 >= 0
    k7[8] = 0.1; k7[9] = 0.1; k7[10] = 0.1; k7[11] = 1;
    k7[23] = 0;
    const vItems = [mkRect(0, 0, 100, 100, 0.2, 0.3, 0.4), k7];
    const vBuf = packF32(vItems);
    for (let w = 0; w < 4; w++) {
      envV.H.present(vBuf, vItems.length, 0.1, 0.1, 0.1);
      await flushMicrotasks(24);
    }
    // Mutate ONLY slot 23 of instance 1 (offset 64+23 = 87): triggers hasVeil & veilAssign writes slot 6 (offset 64+6 = 70 < 87)
    writesV.length = 0;
    vBuf[1 * 64 + 23] = -1;
    assert.equal(envV.H.present(vBuf, vItems.length, 0.1, 0.1, 0.1), 'presented');
    assert.equal(writesV.length, 1, 'veil transition must upload instBuf');
    const slot6ByteOff = (1 * 64 + 6) * 4;
    const slot23EndByte = (1 * 64 + 24) * 4;
    assert.ok(
      writesV[0].off <= slot6ByteOff && writesV[0].off + writesV[0].bytes >= slot23EndByte,
      `instBuf upload [${writesV[0].off}, ${writesV[0].off + writesV[0].bytes}) must cover veilAssign slot 6 (${slot6ByteOff}) through slot 23 (${slot23EndByte})`
    );
    envV.H.stop();
  }

  env.H.stop();
});

test('Stage 3b zero-rescan: solidBundle metadata refresh on cull boundary shift, glass->solid gadN transition, unready stream switch, and multi-channel sentinel preDiff', async () => {
  const mkRect = (x, y, w, h, r, g, b, a = 1) => {
    const o = inst(x, y, w, h, 0, 0);
    o[8] = r; o[9] = g; o[10] = b; o[11] = a;
    o[16] = -1e9; o[17] = -1e9; o[18] = 1e9; o[19] = 1e9;
    return o;
  };
  const mkLiquid = (x, y, w, h, blur, opts = {}) => {
    const o = inst(x, y, w, h, 6, 0);
    o[4] = opts.rad ?? 8;
    o[6] = opts.sat ?? 1;
    o[7] = blur;
    o[8] = opts.r ?? 1; o[9] = opts.g ?? 1; o[10] = opts.b ?? 1; o[11] = opts.a ?? 0.35;
    o[12] = 0.6; o[13] = 8; o[14] = opts.adapt ?? -1; o[15] = 1;
    o[20] = opts.tid ?? -1; o[21] = 10; o[22] = 0.04;
    o[36] = o[37] = o[38] = o[39] = opts.rad ?? 8;
    o[16] = -1e9; o[17] = -1e9; o[18] = 1e9; o[19] = 1e9;
    return o;
  };
  const packF32 = (items) => {
    const buf = new Float32Array(items.length * 64);
    for (let i = 0; i < items.length; i++) buf.set(items[i], i * 64);
    return buf;
  };
  const copyToMirror = (mirrorBytes, off, data, dataOff, size) => {
    const bpe = data.BYTES_PER_ELEMENT || 1;
    const srcOff = (data.byteOffset || 0) + (dataOff || 0) * bpe;
    const srcLen = size !== undefined ? size * bpe : (data.byteLength - (dataOff || 0) * bpe);
    if (off + srcLen <= mirrorBytes.byteLength) {
      mirrorBytes.set(new Uint8Array(data.buffer || data, srcOff, srcLen), off);
    }
  };

  // (1) Same-n dual compute-cull batch boundary shift (1537+1535 -> 1536+1536) followed by zero-rescan hit:
  //     GPU cullUboBuf, uboBuf (cullBase), and compute wgCounts must stay aligned to new 1536+1536 boundary.
  {
    const mock = makeMockGpu();
    let uboBufRef = null;
    let cullUboBufRef = null;
    let uboMirrorBytes = null;
    let cullUboMirrorBytes = null;
    const uboWrites = [];
    const cullUboWrites = [];
    let bundleCreates = 0;
    let lastDispatches = [];
    const origReq = mock.gpu.requestAdapter.bind(mock.gpu);
    mock.gpu.requestAdapter = async (...a) => {
      const ad = await origReq(...a);
      const origDev = ad.requestDevice.bind(ad);
      ad.requestDevice = async (...da) => {
        const dev = await origDev(...da);
        const origCb = dev.createBuffer.bind(dev);
        dev.createBuffer = (desc) => {
          const b = origCb(desc);
          if ((desc.usage & 0x40) && !uboBufRef && desc.size >= 624 * 16) {
            uboBufRef = b;
            uboMirrorBytes = new Uint8Array(desc.size);
          } else if ((desc.usage & 0x40) && uboBufRef && b !== uboBufRef && desc.size === 64 * 256) {
            cullUboBufRef = b;
            cullUboMirrorBytes = new Uint8Array(desc.size);
          }
          return b;
        };
        const origWb = dev.queue.writeBuffer.bind(dev.queue);
        dev.queue.writeBuffer = (buf, off, data, dataOff, size) => {
          const bytes = size !== undefined ? size * (data.BYTES_PER_ELEMENT || 1) : (data.byteLength || 0);
          if (buf === uboBufRef && uboMirrorBytes) {
            uboWrites.push({ off, bytes });
            copyToMirror(uboMirrorBytes, off, data, dataOff, size);
          }
          if (buf === cullUboBufRef && cullUboMirrorBytes) {
            cullUboWrites.push({ off, bytes });
            copyToMirror(cullUboMirrorBytes, off, data, dataOff, size);
          }
          return origWb(buf, off, data, dataOff, size);
        };
        const origRbe = dev.createRenderBundleEncoder.bind(dev);
        dev.createRenderBundleEncoder = (desc) => { bundleCreates++; return origRbe(desc); };
        const origEnc = dev.createCommandEncoder.bind(dev);
        dev.createCommandEncoder = (...ea) => {
          const enc = origEnc(...ea);
          const origCp = enc.beginComputePass.bind(enc);
          enc.beginComputePass = (d) => {
            lastDispatches = [];
            const cp = origCp(d);
            const origDisp = cp.dispatchWorkgroups.bind(cp);
            cp.dispatchWorkgroups = (x, y, z) => { lastDispatches.push(x); return origDisp(x, y, z); };
            return cp;
          };
          return enc;
        };
        return dev;
      };
      return ad;
    };
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock });
    env.H.run('stage3b-cull-boundary', () => {}, () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(24);

    const n = 3072;
    const items = [];
    for (let i = 0; i < n; i++) {
      const r = mkRect((i % 64) * 10, Math.floor(i / 64) * 10, 8, 8, 0.2, 0.4, 0.8, 1);
      if (i > 1536) { r[32] = 0.5; r[33] = r[0] + 4; r[34] = r[1] + 4; }
      items.push(r);
    }
    const buf = packF32(items);
    for (let w = 0; w < 4; w++) {
      env.H.present(buf, n, 0.1, 0.1, 0.1);
      await flushMicrotasks(24);
    }
    const cullU32 = new Uint32Array(cullUboMirrorBytes.buffer);
    const uboI32 = new Int32Array(uboMirrorBytes.buffer);
    // Initial split: batch 0 = 1537 (wg=7, cullBase=0), batch 1 = 1535 (wg=6, cullBase=1537)
    assert.equal(cullU32[0 * 64 + 1], 1537, 'initial batch 0 count must be 1537');
    assert.equal(cullU32[1 * 64 + 0], 1537, 'initial batch 1 start must be 1537');
    assert.equal(cullU32[1 * 64 + 3], 1537, 'initial batch 1 cullBase must be 1537');
    assert.equal(uboI32[1 * 192 + 27], 1537, 'initial ubo slot 1 cullBase must be 1537');

    // Move idx 1536 into rotated batch -> split becomes 1536 + 1536 (wg=6, 6; cullBase=0, 1536)
    const bBeforeShift = bundleCreates;
    buf[1536 * 64 + 32] = 0.5;
    buf[1536 * 64 + 33] = buf[1536 * 64 + 0] + 4;
    buf[1536 * 64 + 34] = buf[1536 * 64 + 1] + 4;
    assert.equal(env.H.present(buf, n, 0.1, 0.1, 0.1), 'presented');
    assert.ok(bundleCreates > bBeforeShift, 'cullBase shift must re-record RenderBundle');
    assert.equal(cullU32[0 * 64 + 1], 1536, 'shifted batch 0 count must be 1536');
    assert.equal(cullU32[1 * 64 + 0], 1536, 'shifted batch 1 start must be 1536');
    assert.equal(cullU32[1 * 64 + 3], 1536, 'shifted batch 1 cullBase must be 1536');
    assert.equal(uboI32[1 * 192 + 27], 1536, 'shifted ubo slot 1 cullBase must be 1536');
    assert.deepEqual(lastDispatches, [6, 6, 1, 1, 6, 6], 'shifted frame dispatches must use wgCounts [6, 6]');

    // Next frame: non-structural color change hits zero-rescan -> MUST NOT revert cullUboBuf/uboBuf/wgCounts!
    const subarrayRanges = [];
    const origSub = buf.subarray.bind(buf);
    buf.subarray = (s, e) => { subarrayRanges.push([s, e]); return origSub(s, e); };
    uboWrites.length = 0;
    cullUboWrites.length = 0;
    const bBeforeHit = bundleCreates;
    buf[10 * 64 + 8] = 0.91;
    assert.equal(env.H.present(buf, n, 0.1, 0.1, 0.1), 'presented');
    assert.equal(bundleCreates, bBeforeHit, 'follow-up color change must hit cached RenderBundle');
    assert.equal(subarrayRanges.length, 1, 'follow-up color change must hit zero-rescan fast path');
    assert.ok(subarrayRanges[0][1] - subarrayRanges[0][0] <= 64, 'zero-rescan must copy only dirty slice');
    assert.equal(uboWrites.length, 0, 'zero-rescan after boundary shift must not rewrite uboBuf with stale snapshot');
    assert.equal(cullUboWrites.length, 0, 'zero-rescan after boundary shift must not rewrite cullUboBuf with stale snapshot');
    assert.equal(cullU32[0 * 64 + 1], 1536, 'GPU cullUbo batch 0 count must remain 1536');
    assert.equal(cullU32[1 * 64 + 3], 1536, 'GPU cullUbo batch 1 cullBase must remain 1536');
    assert.equal(uboI32[1 * 192 + 27], 1536, 'GPU ubo slot 1 cullBase must remain 1536');
    assert.deepEqual(lastDispatches, [6, 6, 1, 1, 6, 6], 'zero-rescan dispatches must remain [6, 6]');
    env.H.stop();
  }

  // (2) Adaptive glass -> solid transition frame followed by zero-rescan frame:
  //     GPU uboBuf gadN (word 25) must stay 0 and never be overwritten back to 1 by a stale snapshot.
  {
    const mock = makeMockGpu();
    let uboBufRef = null;
    let uboMirrorBytes = null;
    const uboWrites = [];
    const origReq = mock.gpu.requestAdapter.bind(mock.gpu);
    mock.gpu.requestAdapter = async (...a) => {
      const ad = await origReq(...a);
      const origDev = ad.requestDevice.bind(ad);
      ad.requestDevice = async (...da) => {
        const dev = await origDev(...da);
        const origCb = dev.createBuffer.bind(dev);
        dev.createBuffer = (desc) => {
          const b = origCb(desc);
          if ((desc.usage & 0x40) && !uboBufRef && desc.size >= 624 * 16) {
            uboBufRef = b;
            uboMirrorBytes = new Uint8Array(desc.size);
          }
          return b;
        };
        const origWb = dev.queue.writeBuffer.bind(dev.queue);
        dev.queue.writeBuffer = (buf, off, data, dataOff, size) => {
          const bytes = size !== undefined ? size * (data.BYTES_PER_ELEMENT || 1) : (data.byteLength || 0);
          if (buf === uboBufRef && uboMirrorBytes) {
            uboWrites.push({ off, bytes });
            copyToMirror(uboMirrorBytes, off, data, dataOff, size);
          }
          return origWb(buf, off, data, dataOff, size);
        };
        return dev;
      };
      return ad;
    };
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock });
    env.H.run('stage3b-glass-to-solid', () => {}, () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(24);

    const glassBuf = packF32([mkRect(0, 0, 320, 200, 0.2, 0.3, 0.5, 1), mkLiquid(20, 20, 100, 60, 6, { adapt: -1, tid: -1 })]);
    for (let w = 0; w < 4; w++) {
      env.H.present(glassBuf, 2, 0.1, 0.1, 0.1);
      await flushMicrotasks(24);
    }
    const uboI32 = new Int32Array(uboMirrorBytes.buffer);
    assert.ok(uboI32[25] >= 1, `adaptive glass frame must activate gadN >= 1, got ${uboI32[25]}`);

    // Transition to pure solid scene: frame 1 renders while previous adaptive slot decays, frame 2 settles gadN=0
    const solidBuf = packF32([mkRect(0, 0, 120, 120, 0.2, 0.4, 0.7, 1), mkRect(130, 10, 80, 80, 0.7, 0.3, 0.2, 1)]);
    for (let f = 0; f < 3; f++) {
      env.H.present(solidBuf, 2, 0.1, 0.1, 0.1);
      await flushMicrotasks(24);
    }
    assert.equal(uboI32[25], 0, 'settled solid frame after adaptive glass must have gadN === 0');

    // Follow-up color mutation must hit zero-rescan and keep gadN === 0
    const subarrayRanges = [];
    const origSub = solidBuf.subarray.bind(solidBuf);
    solidBuf.subarray = (s, e) => { subarrayRanges.push([s, e]); return origSub(s, e); };
    uboWrites.length = 0;
    solidBuf[1 * 64 + 8] = 0.85;
    assert.equal(env.H.present(solidBuf, 2, 0.1, 0.1, 0.1), 'presented');
    assert.equal(subarrayRanges.length, 1, 'settled solid frame must hit zero-rescan');
    assert.equal(uboWrites.length, 0, 'zero-rescan must not overwrite uboBuf');
    assert.equal(uboI32[25], 0, 'GPU uboBuf gadN must stay 0 (never reverted to 1)');
    env.H.stop();
  }

  // (3) Switching between two unready STREAM_TEX (A -> B) followed by streamShow(B):
  //     solidBundle.usedTids must refresh from A to B so streamShow(B) immediately exits zero-rescan and binds B's texture.
  {
    const mock = makeMockGpu();
    let streamTexB = null;
    let bundleCreates = 0;
    const boundStreamTextures = [];
    const origReq = mock.gpu.requestAdapter.bind(mock.gpu);
    mock.gpu.requestAdapter = async (...a) => {
      const ad = await origReq(...a);
      const origDev = ad.requestDevice.bind(ad);
      ad.requestDevice = async (...da) => {
        const dev = await origDev(...da);
        const origTex = dev.createTexture.bind(dev);
        dev.createTexture = (desc) => {
          const t = origTex(desc);
          const tw = desc && desc.size ? (Array.isArray(desc.size) ? desc.size[0] : desc.size.width) : 0;
          const th = desc && desc.size ? (Array.isArray(desc.size) ? desc.size[1] : desc.size.height) : 0;
          if (tw === 16 && th === 16) {
            streamTexB = t;
            const origView = t.createView.bind(t);
            t.createView = (vd) => { const v = origView(vd); v._streamTex = t; return v; };
          }
          return t;
        };
        const origBg = dev.createBindGroup.bind(dev);
        dev.createBindGroup = (desc) => {
          const bg = origBg(desc);
          if (desc && Array.isArray(desc.entries)) {
            for (const e of desc.entries) {
              if (e && e.resource && e.resource._streamTex) bg._streamTex = e.resource._streamTex;
            }
          }
          return bg;
        };
        const origRbe = dev.createRenderBundleEncoder.bind(dev);
        dev.createRenderBundleEncoder = (desc) => {
          bundleCreates++;
          const rbe = origRbe(desc);
          const origSetBg = rbe.setBindGroup.bind(rbe);
          rbe.setBindGroup = (slot, bg, ...rest) => {
            if (slot === 1 && bg && bg._streamTex) boundStreamTextures.push(bg._streamTex);
            return origSetBg(slot, bg, ...rest);
          };
          return rbe;
        };
        return dev;
      };
      return ad;
    };
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock });
    env.win.createImageBitmap = async () => ({ width: 16, height: 16, close() {} });
    env.H.run('stage3b-stream-switch', () => {}, () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(24);

    const STREAM_TEX = 4194304;
    const idA = env.H.streamOpen();
    const idB = env.H.streamOpen();
    const imgItem = inst(16, 16, 64, 32, 4, 0);
    imgItem[8] = imgItem[9] = imgItem[10] = imgItem[11] = 1;
    imgItem[14] = imgItem[15] = 1;
    imgItem[16] = -1e9; imgItem[17] = -1e9; imgItem[18] = 1e9; imgItem[19] = 1e9;
    imgItem[20] = STREAM_TEX + idA;
    const buf = packF32([mkRect(0, 0, 120, 120, 0.2, 0.3, 0.4, 1), imgItem]);

    for (let w = 0; w < 4; w++) {
      env.H.present(buf, 2, 0.1, 0.1, 0.1);
      await flushMicrotasks(24);
    }
    // Switch tid from unready stream A to unready stream B (both resolve to null view, same ops -> hit=true must refresh usedTids!)
    buf[1 * 64 + 20] = STREAM_TEX + idB;
    assert.equal(env.H.present(buf, 2, 0.1, 0.1, 0.1), 'presented');

    // Now decode & show a frame on stream B
    env.H.streamJpeg(idB, new Uint8Array([0xff, 0xd8, 0xff, 0xd9]), 100);
    await flushMicrotasks(16);
    env.H.streamShow(idB, 100);
    assert.ok(streamTexB, 'streamShow(idB) must upload stream B texture');

    // Present identical buf: zero-rescan MUST detect stream B's view changed from null -> streamTexB and re-record bundle!
    const bBeforeShow = bundleCreates;
    boundStreamTextures.length = 0;
    assert.equal(env.H.present(buf, 2, 0.1, 0.1, 0.1), 'presented');
    assert.ok(bundleCreates > bBeforeShow, 'streamShow(B) after unready A->B switch must exit zero-rescan and re-record bundle');
    assert.equal(boundStreamTextures[boundStreamTextures.length - 1], streamTexB, 're-recorded bundle must bind stream B texture');
    env.H.streamClose(idA);
    env.H.streamClose(idB);
    env.H.stop();
  }

  // (4) 0 instance diffs + all r/g/b changed triggering firstClearSkipped bail-out:
  //     drawWgpuFrame preDiff sentinel merge must upload ALL 3 changed channels r, g, b (not just the last 4 bytes).
  {
    const mock = makeMockGpu();
    let instBufRef = null;
    const instWrites = [];
    const origReq = mock.gpu.requestAdapter.bind(mock.gpu);
    mock.gpu.requestAdapter = async (...a) => {
      const ad = await origReq(...a);
      const origDev = ad.requestDevice.bind(ad);
      ad.requestDevice = async (...da) => {
        const dev = await origDev(...da);
        const origCb = dev.createBuffer.bind(dev);
        dev.createBuffer = (desc) => {
          const b = origCb(desc);
          if ((desc.usage & 0x80) && desc.size >= 4096 * 256) instBufRef = b;
          return b;
        };
        const origWb = dev.queue.writeBuffer.bind(dev.queue);
        dev.queue.writeBuffer = (buf, off, data, dataOff, size) => {
          const bytes = size !== undefined ? size * (data.BYTES_PER_ELEMENT || 1) : (data.byteLength || 0);
          if (buf === instBufRef) instWrites.push({ off, bytes });
          return origWb(buf, off, data, dataOff, size);
        };
        return dev;
      };
      return ad;
    };
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock });
    env.H.run('stage3b-sentinel-prediff', () => {}, () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(24);

    const n = 64;
    const items = [mkRect(0, 0, 800, 600, 0.125, 0.25, 0.5, 1)]; // leading redundant clear rect
    for (let i = 1; i < n; i++) items.push(mkRect((i % 8) * 16, Math.floor(i / 8) * 16, 12, 12, 0.2, 0.4, 0.8, 1));
    const buf = packF32(items);
    for (let w = 0; w < 4; w++) {
      env.H.present(buf, n, 0.125, 0.25, 0.5);
      await flushMicrotasks(24);
    }

    // 0 instance diffs, all 3 clear channels (r, g, b) change -> firstClearSkipped bail-out with preDiff={first:len,last:-1}
    instWrites.length = 0;
    assert.equal(env.H.present(buf, n, 0.375, 0.625, 0.875), 'presented');
    assert.equal(instWrites.length, 1, 'sentinel-only clear color change must upload instBuf');
    const sentinelRByte = (n * 64 + 8) * 4;
    const sentinelBEndByte = (n * 64 + 11) * 4;
    assert.ok(
      instWrites[0].off <= sentinelRByte && instWrites[0].off + instWrites[0].bytes >= sentinelBEndByte,
      `sentinel preDiff upload [${instWrites[0].off}, ${instWrites[0].off + instWrites[0].bytes}) must cover all r/g/b floats [${sentinelRByte}, ${sentinelBEndByte})`
    );
    env.H.stop();
  }
});

test('WebGPU mirror 05d2ca47: partial renderDirty omits disjoint opacity layer (0 offscreen tex/pass) and retains intersecting/nested/transformed/blurred', async () => {
  const mkRect = (x, y, w, h, r = 0.3, g = 0.5, b = 0.8, a = 1) => {
    const o = inst(x, y, w, h, 0, 0);
    o[8] = r; o[9] = g; o[10] = b; o[11] = a;
    return o;
  };
  const mkLayer = (x, y, w, h, sigma = 0) => {
    const open = inst(x, y, w, h, 14, 0);
    open[6] = sigma > 0 ? 0 : 1;
    open[7] = sigma;
    const close = inst(x, y, w, h, 15, 0);
    close[11] = 0.6;
    return { open, close };
  };
  const packF32 = (items) => {
    const f = new Float32Array(items.length * 64);
    for (let i = 0; i < items.length; i++) f.set(items[i], i * 64);
    return f;
  };
  async function makeTrackedEnv() {
    const mock = makeMockGpu();
    const texCreates = [];
    const renderPasses = [];
    const draws = [];
    const origReq = mock.gpu.requestAdapter.bind(mock.gpu);
    mock.gpu.requestAdapter = async (...a) => {
      const ad = await origReq(...a);
      const origDev = ad.requestDevice.bind(ad);
      ad.requestDevice = async (...da) => {
        const dev = await origDev(...da);
        const origTex = dev.createTexture.bind(dev);
        dev.createTexture = (desc) => {
          texCreates.push(desc);
          return origTex(desc);
        };
        const origEnc = dev.createCommandEncoder.bind(dev);
        dev.createCommandEncoder = () => {
          const enc = origEnc();
          const origBrp = enc.beginRenderPass.bind(enc);
          enc.beginRenderPass = (desc) => {
            const att = desc && desc.colorAttachments && desc.colorAttachments[0];
            const rec = { loadOp: att && att.loadOp, clearValue: att && att.clearValue, isBlit: false };
            renderPasses.push(rec);
            const pass = origBrp(desc);
            const origDraw = pass.draw.bind(pass);
            pass.draw = (vc, ic, fv, fi) => {
              if (vc === 3) rec.isBlit = true;
              draws.push({ vc, ic, fv, fi });
              return origDraw(vc, ic, fv, fi);
            };
            return pass;
          };
          return enc;
        };
        return dev;
      };
      return ad;
    };
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock });
    await env.H.renderInitAsync(200, 150, 1);
    return { env, texCreates, renderPasses, draws };
  }

  const { open, close } = mkLayer(20, 20, 48, 28, 0);
  const child = mkRect(24, 24, 40, 20, 0.9, 0.2, 0.2, 1);
  const shadow = inst(24, 24, 40, 20, 2, 0);
  shadow[7] = 3; shadow[11] = 0.25;
  const layer = [open, child, shadow, child, close];

  // (a) Fresh env: populate cv with plain background first (0 blur layer tex created),
  //     then partial renderDirty completely outside [20..68, 20..48] must create 0 blur layer tex
  //     and emit 0 offscreen passes / 0 layer draws.
  {
    const { env, texCreates, renderPasses, draws } = await makeTrackedEnv();
    const base = packF32([mkRect(0, 0, 200, 150, 1, 1, 1, 1)]);
    env.H.renderDirty(0, 0, 200, 150);
    const st0 = env.H.present(base, 1, 1, 1, 1);
    assert.ok(st0 === 'presented' || st0 === 'pending-scope');
    await flushMicrotasks(16);

    const nonBlitClearPasses = () => renderPasses.filter((p) => p.loadOp === 'clear' && !p.isBlit).length;
    texCreates.length = 0; renderPasses.length = 0; draws.length = 0;
    const frame = packF32(layer);
    env.H.renderDirty(90, 20, 4, 4);
    assert.equal(env.H.present(frame, layer.length, 1, 1, 1), 'presented');
    assert.equal(texCreates.length, 0, 'disjoint opacity layer must allocate 0 offscreen layer textures');
    assert.equal(nonBlitClearPasses(), 0, 'disjoint opacity layer must open 0 offscreen clear passes');
    // Only the bg sentinel draw (fi === layer.length) + blit to swap (vc === 3) should occur, 0 draws for layer children/composite.
    assert.equal(draws.filter((d) => d.vc === 6 && d.fi < layer.length).length, 0, 'disjoint opacity layer must draw 0 layer instances');

    // Disjoint Y (py1=48, 48+2 <= 90) -> still skipped with 0 offscreen tex
    texCreates.length = 0; renderPasses.length = 0; draws.length = 0;
    env.H.renderDirty(20, 90, 4, 4);
    assert.equal(env.H.present(frame, layer.length, 1, 1, 1), 'presented');
    assert.equal(texCreates.length, 0, 'disjoint-Y opacity layer must allocate 0 offscreen layer textures');
    assert.equal(nonBlitClearPasses(), 0, 'disjoint-Y opacity layer must open 0 offscreen clear passes');
    assert.equal(draws.filter((d) => d.vc === 6 && d.fi < layer.length).length, 0, 'disjoint-Y opacity layer must draw 0 layer instances');

    // Intersecting X within 2px slack (px1=68, 68+2 > 69) -> MUST allocate blTex and render+composite
    texCreates.length = 0; renderPasses.length = 0; draws.length = 0;
    env.H.renderDirty(69, 20, 4, 4);
    assert.equal(env.H.present(frame, layer.length, 1, 1, 1), 'presented');
    assert.ok(texCreates.some((d) => d.format === 'rgba8unorm'), 'intersecting opacity layer must allocate blTex');
    assert.equal(nonBlitClearPasses(), 1, 'intersecting opacity layer must open 1 offscreen clear pass');
    assert.ok(draws.filter((d) => d.vc === 6 && d.fi < layer.length).length >= 3, 'intersecting opacity layer must draw its children');

    // Intersecting Y within 2px slack (py1=48, 48+2 > 49) -> MUST render
    renderPasses.length = 0; draws.length = 0;
    env.H.renderDirty(20, 49, 4, 4);
    assert.equal(env.H.present(frame, layer.length, 1, 1, 1), 'presented');
    assert.equal(nonBlitClearPasses(), 1, 'intersecting-Y opacity layer must open offscreen pass');

    // Negative controls at disjoint (90, 20, 4, 4): nested, perspective-transformed close, blurred open -> ALL must render
    const nested = [open, ...layer, close];
    renderPasses.length = 0;
    env.H.renderDirty(90, 20, 4, 4);
    assert.equal(env.H.present(packF32(nested), nested.length, 1, 1, 1), 'presented');
    assert.ok(nonBlitClearPasses() >= 2, 'nested opacity layer must not be skipped');

    const transformedClose = close.slice();
    transformedClose[44] = 1;
    renderPasses.length = 0;
    env.H.renderDirty(90, 20, 4, 4);
    assert.equal(env.H.present(packF32([open, child, transformedClose]), 3, 1, 1, 1), 'presented');
    assert.equal(nonBlitClearPasses(), 1, 'perspective-transformed close must not be skipped');

    const blurred = mkLayer(20, 20, 48, 28, 1.5);
    renderPasses.length = 0;
    env.H.renderDirty(90, 20, 4, 4);
    assert.equal(env.H.present(packF32([blurred.open, child, blurred.close]), 3, 1, 1, 1), 'presented');
    assert.equal(nonBlitClearPasses(), 0, 'disjoint plain blurred layer (sigma > 0) must be skipped (d615a697)');

    // Intersecting blurred margin (x1=68, margin=7 -> px1=75, dirty x=74 -> clipRect[0]=73 < 75+2) -> MUST render
    renderPasses.length = 0;
    env.H.renderDirty(74, 20, 4, 4);
    assert.equal(env.H.present(packF32([blurred.open, child, blurred.close]), 3, 1, 1, 1), 'presented');
    assert.ok(nonBlitClearPasses() >= 1, 'margin-intersecting blurred layer must not be skipped');

    env.H.stop();
  }
});

test('WebGPU mirror 2c483f6f: fastRect trims transparent leading/trailing edges and Stage 3b invalidates on alpha 0 <-> non-zero flip', async () => {
  const mkRect = (x, y, w, h, a = 1) => {
    const o = inst(x, y, w, h, 0, 0);
    o[8] = 0.2; o[9] = 0.4; o[10] = 0.8; o[11] = a;
    return o;
  };
  const packF32 = (items) => {
    const f = new Float32Array(items.length * 64);
    for (let i = 0; i < items.length; i++) f.set(items[i], i * 64);
    return f;
  };
  const mock = makeMockGpu();
  const draws = [];
  let bundleCreates = 0;
  let executeBundlesCalls = 0;
  const origReq = mock.gpu.requestAdapter.bind(mock.gpu);
  mock.gpu.requestAdapter = async (...a) => {
    const ad = await origReq(...a);
    const origDev = ad.requestDevice.bind(ad);
    ad.requestDevice = async (...da) => {
      const dev = await origDev(...da);
      const origRbe = dev.createRenderBundleEncoder.bind(dev);
      dev.createRenderBundleEncoder = (desc) => {
        bundleCreates++;
        const rbe = origRbe(desc);
        const origDraw = rbe.draw.bind(rbe);
        rbe.draw = (vc, ic, fv, fi) => { draws.push({ vc, ic, fv, fi, via: 'bundle' }); return origDraw(vc, ic, fv, fi); };
        return rbe;
      };
      const origEnc = dev.createCommandEncoder.bind(dev);
      dev.createCommandEncoder = () => {
        const enc = origEnc();
        const origBrp = enc.beginRenderPass.bind(enc);
        enc.beginRenderPass = (desc) => {
          const pass = origBrp(desc);
          const origEx = pass.executeBundles.bind(pass);
          pass.executeBundles = (bundles) => { executeBundlesCalls += bundles ? bundles.length : 0; return origEx(bundles); };
          const origDraw = pass.draw.bind(pass);
          pass.draw = (vc, ic, fv, fi) => { draws.push({ vc, ic, fv, fi, via: 'pass' }); return origDraw(vc, ic, fv, fi); };
          return pass;
        };
        return enc;
      };
      return dev;
    };
    return ad;
  };
  const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock, probeScan: true });
  env.H.run('mirror-2c483f6f', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  await flushMicrotasks(24);

  const clear = mkRect(0, 0, 320, 200, 0);
  const ink = mkRect(10, 10, 40, 40, 0.5);
  const warm = packF32([ink]);
  for (let w = 0; w < 3; w++) { env.H.present(warm, 1, 0.1, 0.1, 0.1); await flushMicrotasks(24); }

  // 1) All-transparent fastRect run -> 0 draws
  draws.length = 0;
  assert.equal(env.H.present(packF32([clear, clear]), 2, 0.1, 0.1, 0.1), 'presented');
  assert.equal(draws.length, 0, 'all-transparent fastRect batch must emit 0 draws');

  // 2) Interior transparent rect kept in single draw while leading/trailing transparent edges trimmed
  draws.length = 0;
  assert.equal(env.H.present(packF32([clear, ink, clear, ink, clear, clear]), 6, 0.1, 0.1, 0.1), 'presented');
  const trimmedDraws = draws.filter((d) => d.via === 'pass');
  assert.equal(trimmedDraws.length, 1, 'leading/trailing transparent edges trimmed without splitting interior gap');
  assert.equal(trimmedDraws[0].fi, 1);
  assert.equal(trimmedDraws[0].ic, 3);

  // 3) Stage 3b steady-state interaction: alpha=0 -> alpha=1 flip on leading item MUST invalidate solidBundle
  const buf = packF32([clear, ink, mkRect(60, 10, 40, 40, 1), clear]);
  for (let w = 0; w < 4; w++) { env.H.present(buf, 4, 0.1, 0.1, 0.1); await flushMicrotasks(24); }
  assert.ok(env.scanCounts.prescan > 0 && env.scanCounts.scanRun > 0, 'scan probe must be active');
  const bundlesBefore = bundleCreates;
  const exBefore = executeBundlesCalls;
  const psBefore = env.scanCounts.prescan;
  const srBefore = env.scanCounts.scanRun;
  // Color tweak on visible inst 1 -> MUST hit zero-rescan (0 prescan, 0 scanBatchRun, 1 executeBundles)
  buf[1 * 64 + 8] = 0.7;
  assert.equal(env.H.present(buf, 4, 0.1, 0.1, 0.1), 'presented');
  assert.equal(bundleCreates, bundlesBefore, 'color mutation on visible fastRect must hit zero-rescan');
  assert.equal(env.scanCounts.prescan, psBefore, 'zero-rescan hit must execute 0 prescanFrame');
  assert.equal(env.scanCounts.scanRun, srBefore, 'zero-rescan hit must execute 0 scanBatchRun');
  assert.equal(executeBundlesCalls, exBefore + 1, 'zero-rescan hit must execute cached bundle');

  // Flip inst 0 from alpha=0 -> alpha=1 -> MUST exit zero-rescan & re-record bundle covering [0..3)
  draws.length = 0;
  const psFlip1 = env.scanCounts.prescan;
  const srFlip1 = env.scanCounts.scanRun;
  buf[0 * 64 + 11] = 1;
  assert.equal(env.H.present(buf, 4, 0.1, 0.1, 0.1), 'presented');
  assert.equal(bundleCreates, bundlesBefore + 1, 'alpha 0 -> 1 flip on leading fastRect must invalidate solidBundle');
  assert.ok(env.scanCounts.prescan > psFlip1 && env.scanCounts.scanRun > srFlip1, 'alpha 0 -> 1 flip must exit zero-rescan');
  const reRecorded = draws.filter((d) => d.via === 'bundle');
  assert.equal(reRecorded.length, 1);
  assert.equal(reRecorded[0].fi, 0);
  assert.equal(reRecorded[0].ic, 3);

  // Flip inst 0 back from alpha=1 -> alpha=0 -> MUST exit zero-rescan & re-record bundle back to [1..3)
  draws.length = 0;
  const psFlip2 = env.scanCounts.prescan;
  const srFlip2 = env.scanCounts.scanRun;
  buf[0 * 64 + 11] = 0;
  assert.equal(env.H.present(buf, 4, 0.1, 0.1, 0.1), 'presented');
  assert.equal(bundleCreates, bundlesBefore + 2, 'alpha 1 -> 0 flip on leading fastRect must invalidate solidBundle');
  assert.ok(env.scanCounts.prescan > psFlip2 && env.scanCounts.scanRun > srFlip2, 'alpha 1 -> 0 flip must exit zero-rescan');
  const reRecorded2 = draws.filter((d) => d.via === 'bundle');
  assert.equal(reRecorded2.length, 1);
  assert.equal(reRecorded2[0].fi, 1);
  assert.equal(reRecorded2[0].ic, 2);

  env.H.stop();
});

test('WebGPU mirror 4f4e7521: opaque viewport endpoint fill replaces RenderPass clearValue, skips matching prefix, and enforces Stage 3b invariants', async () => {
  const mkRect = (x, y, w, h, r, g, b, a = 1) => {
    const o = inst(x, y, w, h, 0, 0);
    o[8] = r; o[9] = g; o[10] = b; o[11] = a;
    return o;
  };
  const packF32 = (items) => {
    const f = new Float32Array(items.length * 64);
    for (let i = 0; i < items.length; i++) f.set(items[i], i * 64);
    return f;
  };
  const mock = makeMockGpu();
  const clearValues = [];
  const draws = [];
  let bundleCreates = 0;
  let executeBundlesCalls = 0;
  const origReq = mock.gpu.requestAdapter.bind(mock.gpu);
  mock.gpu.requestAdapter = async (...a) => {
    const ad = await origReq(...a);
    const origDev = ad.requestDevice.bind(ad);
    ad.requestDevice = async (...da) => {
      const dev = await origDev(...da);
      const origRbe = dev.createRenderBundleEncoder.bind(dev);
      dev.createRenderBundleEncoder = (desc) => {
        bundleCreates++;
        const rbe = origRbe(desc);
        const origDraw = rbe.draw.bind(rbe);
        rbe.draw = (vc, ic, fv, fi) => { draws.push({ vc, ic, fv, fi, via: 'bundle' }); return origDraw(vc, ic, fv, fi); };
        return rbe;
      };
      const origEnc = dev.createCommandEncoder.bind(dev);
      dev.createCommandEncoder = () => {
        const enc = origEnc();
        const origBrp = enc.beginRenderPass.bind(enc);
        enc.beginRenderPass = (desc) => {
          const att = desc && desc.colorAttachments && desc.colorAttachments[0];
          if (att && att.loadOp === 'clear' && att.clearValue) {
            clearValues.push({ r: att.clearValue.r, g: att.clearValue.g, b: att.clearValue.b, a: att.clearValue.a });
          }
          const pass = origBrp(desc);
          const origEx = pass.executeBundles.bind(pass);
          pass.executeBundles = (bundles) => { executeBundlesCalls += bundles ? bundles.length : 0; return origEx(bundles); };
          const origDraw = pass.draw.bind(pass);
          pass.draw = (vc, ic, fv, fi) => { draws.push({ vc, ic, fv, fi, via: 'pass' }); return origDraw(vc, ic, fv, fi); };
          return pass;
        };
        return enc;
      };
      return dev;
    };
    return ad;
  };
  const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock, probeScan: true });
  env.H.run('mirror-4f4e7521', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  await flushMicrotasks(24);

  // createEnv default viewport: 320x200 CSS at dpr=2 (640x400 physical)
  const floor = mkRect(0, 0, 320, 200, 1, 1, 1, 1);
  const page = mkRect(-15.25, 20, 200, 130, 1, 1, 1, 1);
  const ink = mkRect(10, 10, 50, 40, 0, 0, 0, 1);

  // Warm pipelines
  for (let w = 0; w < 3; w++) { env.H.present(packF32([ink]), 1, 0, 0, 1); await flushMicrotasks(24); }

  // 1) Pure-white viewport fill + matching white simple rect -> 0 draws, clearValue = (1,1,1,1)
  draws.length = 0; clearValues.length = 0;
  assert.equal(env.H.present(packF32([floor, page]), 2, 0, 0, 1), 'presented');
  assert.equal(draws.length, 0, 'floor + matching simple white prefix must emit 0 draws');
  assert.deepEqual(clearValues.at(-1), { r: 1, g: 1, b: 1, a: 1 });

  // 2) Prefix stops at first non-matching rect, keeping trailing matching rect
  draws.length = 0; clearValues.length = 0;
  assert.equal(env.H.present(packF32([floor, page, ink, page]), 4, 0, 0, 1), 'presented');
  assert.deepEqual(clearValues.at(-1), { r: 1, g: 1, b: 1, a: 1 });
  const passDraws = draws.filter((d) => d.via === 'pass');
  assert.equal(passDraws.length, 1);
  assert.equal(passDraws[0].fi, 2);
  assert.equal(passDraws[0].ic, 2);

  // 3) Negative controls: fractional origin/width, alpha<1, clip, non-endpoint color, rot/radius/oclip
  for (const [slot, val] of [[0, 0.25], [2, 319.75], [11, 0.75], [16, 1], [8, 0.5], [32, -1], [36, -1], [44, -1]]) {
    const bad = floor.slice();
    bad[slot] = val;
    draws.length = 0; clearValues.length = 0;
    assert.equal(env.H.present(packF32([bad, page]), 2, 0, 0, 1), 'presented');
    assert.deepEqual(clearValues.at(-1), { r: 0, g: 0, b: 1, a: 1 }, `slot ${slot}=${val} must keep host clear`);
    assert.ok(draws.filter((d) => d.via === 'pass').length > 0, `slot ${slot}=${val} must draw`);
  }

  // 4) Stage 3b steady-state interaction:
  //    (a) zero-rescan preserves effective clearValue (1,1,1,1) with 0 prescan/scanRun even when host clear is (0,0,1)
  //    (b) changing inst 0 color white -> black exits zero-rescan & switches clearValue -> (0,0,0,1)
  //    (c) changing inst 0 black -> gray (0.5) exits zero-rescan & reverts clearValue -> host clear
  //    (d) changing inst 0 gray -> white re-triggers opaque fill clear & exits zero-rescan
  const buf = packF32([floor, page, ink]);
  for (let w = 0; w < 4; w++) { env.H.present(buf, 3, 0, 0, 1); await flushMicrotasks(24); }
  assert.ok(env.scanCounts.prescan > 0 && env.scanCounts.scanRun > 0, 'scan probe must be active');
  const b0 = bundleCreates;
  const ex0 = executeBundlesCalls;
  const ps0 = env.scanCounts.prescan;
  const sr0 = env.scanCounts.scanRun;

  // (a) Mutate inst 2 (ink) -> zero-rescan HIT (0 prescan, 0 scanRun, 1 executeBundles) with clearValue=(1,1,1,1)
  clearValues.length = 0;
  buf[2 * 64 + 9] = 0.5;
  assert.equal(env.H.present(buf, 3, 0, 0, 1), 'presented');
  assert.equal(bundleCreates, b0, 'mutating ink must hit zero-rescan');
  assert.equal(env.scanCounts.prescan, ps0, 'zero-rescan hit must run 0 prescanFrame');
  assert.equal(env.scanCounts.scanRun, sr0, 'zero-rescan hit must run 0 scanBatchRun');
  assert.equal(executeBundlesCalls, ex0 + 1, 'zero-rescan hit must execute cached bundle');
  assert.deepEqual(clearValues.at(-1), { r: 1, g: 1, b: 1, a: 1 }, 'zero-rescan must preserve opaque-fill clearValue');

  // (a2) Host clear changes to (0.2,0.3,0.4) while inst 0 stays white -> still zero-rescan with clearValue=(1,1,1,1)
  clearValues.length = 0;
  assert.equal(env.H.present(buf, 3, 0.2, 0.3, 0.4), 'presented');
  assert.equal(bundleCreates, b0, 'ignored host clear change under opaque fill must stay in zero-rescan');
  assert.equal(env.scanCounts.prescan, ps0, 'ignored host clear change must run 0 prescanFrame');
  assert.equal(env.scanCounts.scanRun, sr0, 'ignored host clear change must run 0 scanBatchRun');
  assert.equal(executeBundlesCalls, ex0 + 2);
  assert.deepEqual(clearValues.at(-1), { r: 1, g: 1, b: 1, a: 1 });

  // (b) Inst 0 white -> black -> MUST exit zero-rescan & invalidate solidBundle, clearValue=(0,0,0,1), inst 1 (white) now drawn!
  draws.length = 0; clearValues.length = 0;
  const psB = env.scanCounts.prescan, srB = env.scanCounts.scanRun;
  buf[0 * 64 + 8] = 0; buf[0 * 64 + 9] = 0; buf[0 * 64 + 10] = 0;
  assert.equal(env.H.present(buf, 3, 0.2, 0.3, 0.4), 'presented');
  assert.equal(bundleCreates, b0 + 1, 'changing opaque fill clear color must invalidate solidBundle');
  assert.ok(env.scanCounts.prescan > psB && env.scanCounts.scanRun > srB, 'clear color invalidation must exit zero-rescan');
  assert.deepEqual(clearValues.at(-1), { r: 0, g: 0, b: 0, a: 1 });
  const bDraws = draws.filter((d) => d.via === 'bundle');
  assert.equal(bDraws.length, 1);
  assert.equal(bDraws[0].fi, 1);
  assert.equal(bDraws[0].ic, 2);

  // (c) Inst 0 black -> mid-gray (0.5) -> MUST exit zero-rescan & invalidate solidBundle, clearValue=(0.2,0.3,0.4,1), draws [0..3)
  draws.length = 0; clearValues.length = 0;
  const psC = env.scanCounts.prescan, srC = env.scanCounts.scanRun;
  buf[0 * 64 + 8] = 0.5; buf[0 * 64 + 9] = 0.5; buf[0 * 64 + 10] = 0.5;
  assert.equal(env.H.present(buf, 3, 0.2, 0.3, 0.4), 'presented');
  assert.equal(bundleCreates, b0 + 2, 'disabling opaque fill clear must invalidate solidBundle');
  assert.ok(env.scanCounts.prescan > psC && env.scanCounts.scanRun > srC);
  assert.deepEqual(clearValues.at(-1), { r: 0.2, g: 0.3, b: 0.4, a: 1 });
  const cDraws = draws.filter((d) => d.via === 'bundle');
  assert.equal(cDraws.length, 1);
  assert.equal(cDraws[0].fi, 0);
  assert.equal(cDraws[0].ic, 3);

  // (d) Inst 0 mid-gray -> pure white -> MUST exit zero-rescan & invalidate solidBundle, clearValue=(1,1,1,1), skips [0..2)
  draws.length = 0; clearValues.length = 0;
  const psD = env.scanCounts.prescan, srD = env.scanCounts.scanRun;
  buf[0 * 64 + 8] = 1; buf[0 * 64 + 9] = 1; buf[0 * 64 + 10] = 1;
  assert.equal(env.H.present(buf, 3, 0.2, 0.3, 0.4), 'presented');
  assert.equal(bundleCreates, b0 + 3, 're-enabling opaque fill clear must invalidate solidBundle');
  assert.ok(env.scanCounts.prescan > psD && env.scanCounts.scanRun > srD);
  assert.deepEqual(clearValues.at(-1), { r: 1, g: 1, b: 1, a: 1 });
  const dDraws = draws.filter((d) => d.via === 'bundle');
  assert.equal(dDraws.length, 1);
  assert.equal(dDraws[0].fi, 2);
  assert.equal(dDraws[0].ic, 1);

  env.H.stop();
});

test('WebGPU mirror 498e81ba: large rounded solid fills enter drawBandedWgpu and switch interior pieces to fs_flat', async () => {
  const mkRounded = (x, y, w, h, rad = 40) => {
    const o = inst(x, y, w, h, 0, 0);
    o[4] = rad;
    o[8] = 0.2; o[9] = 0.5; o[10] = 0.9; o[11] = 1;
    o[36] = o[37] = o[38] = o[39] = rad;
    return o;
  };
  const packF32 = (items) => {
    const f = new Float32Array(items.length * 64);
    for (let i = 0; i < items.length; i++) f.set(items[i], i * 64);
    return f;
  };
  async function makePipeTrackedEnv(search, w, h, interactive = false) {
    const mock = makeMockGpu();
    const pipeEp = new WeakMap();
    const passDraws = [];
    let executeBundlesCalls = 0;
    const origReq = mock.gpu.requestAdapter.bind(mock.gpu);
    mock.gpu.requestAdapter = async (...a) => {
      const ad = await origReq(...a);
      const origDev = ad.requestDevice.bind(ad);
      ad.requestDevice = async (...da) => {
        const dev = await origDev(...da);
        const tag = (desc, p) => {
          pipeEp.set(p, desc && desc.fragment ? desc.fragment.entryPoint : 'unknown');
          return p;
        };
        const origCp = dev.createRenderPipeline.bind(dev);
        dev.createRenderPipeline = (desc) => tag(desc, origCp(desc));
        const origCpa = dev.createRenderPipelineAsync.bind(dev);
        dev.createRenderPipelineAsync = async (desc) => tag(desc, await origCpa(desc));
        const origEnc = dev.createCommandEncoder.bind(dev);
        dev.createCommandEncoder = () => {
          const enc = origEnc();
          const origBrp = enc.beginRenderPass.bind(enc);
          enc.beginRenderPass = (desc) => {
            const pass = origBrp(desc);
            let curEp = null;
            const origEx = pass.executeBundles.bind(pass);
            pass.executeBundles = (bundles) => { executeBundlesCalls += bundles ? bundles.length : 0; return origEx(bundles); };
            const origSp = pass.setPipeline.bind(pass);
            pass.setPipeline = (p) => { curEp = pipeEp.get(p) || 'unknown'; return origSp(p); };
            const origDraw = pass.draw.bind(pass);
            pass.draw = (vc, ic, fv, fi) => { passDraws.push({ ep: curEp, vc, ic, fi }); return origDraw(vc, ic, fv, fi); };
            return pass;
          };
          return enc;
        };
        return dev;
      };
      return ad;
    };
    const env = createEnv({ search, mockGpu: mock, probeScan: true });
    if (interactive) {
      env.win.devicePixelRatio = 1;
      env.initialCanvas.width = w;
      env.initialCanvas.height = h;
      env.initialCanvas.getBoundingClientRect = () => ({ width: w, height: h, left: 0, top: 0 });
      env.H.run('mirror-498e81ba', () => {}, () => {}, () => {}, () => {}, () => {});
      await env.H.ready;
      await flushMicrotasks(24);
    } else {
      await env.H.renderInitAsync(w, h, 1);
    }
    return { env, passDraws, getExecuteBundles: () => executeBundlesCalls };
  }

  // (a) Default hardware minFlat = 1024*1024 on 1600x1200 canvas
  {
    const { env, passDraws } = await makePipeTrackedEnv('?INVAR_WEB_BACKEND=webgpu', 1600, 1200);
    const big = mkRounded(20, 20, 1400, 1000, 40); // 1,400,000 px >= 1,048,576
    passDraws.length = 0;
    const st0 = env.H.present(packF32([big]), 1, 0.1, 0.1, 0.1);
    assert.ok(st0 === 'presented' || st0 === 'pending-scope');
    await flushMicrotasks(16);
    const shapeDraws = passDraws.filter((d) => d.vc === 6 && d.fi === 0);
    const flatDraws = shapeDraws.filter((d) => d.ep === 'fs_flat');
    const edgeDraws = shapeDraws.filter((d) => d.ep === 'fs_rect');
    assert.ok(shapeDraws.length > 1, 'large rounded fill must enter drawBandedWgpu with multiple scissored pieces');
    assert.ok(flatDraws.length >= 1, 'interior pieces must switch to fs_flat pipeline');
    assert.ok(edgeDraws.length >= 1, 'corner/edge pieces must use fs_rect pipeline');

    // Negative controls: small, sharp, rotated, faded, rounded-clipped, excluded-clipped -> 1 draw, 0 fs_flat
    const small = mkRounded(20, 20, 400, 400, 40);
    const sharp = mkRounded(20, 20, 1400, 1000, 0);
    const turned = big.slice(); turned[32] = Math.PI / 2;
    const faded = big.slice(); faded[53] = -1;
    const rclipped = big.slice(); rclipped.fill(24, 24, 28);
    const excluded = big.slice(); excluded.set([450, 200, 650, 400], 40); excluded.fill(-24, 44, 48);
    for (const [label, item] of [['small', small], ['sharp', sharp], ['turned', turned], ['faded', faded], ['rclipped', rclipped], ['excluded', excluded]]) {
      passDraws.length = 0;
      assert.equal(env.H.present(packF32([item]), 1, 0.1, 0.1, 0.1), 'presented');
      const sd = passDraws.filter((d) => d.vc === 6 && d.fi === 0);
      assert.equal(sd.length, 1, `${label} must stay a single unbanded draw`);
      assert.equal(sd.filter((d) => d.ep === 'fs_flat').length, 0, `${label} must not use fs_flat`);
    }
    env.H.stop();
  }

  // (a2) Interactive Stage 3b resize transition: small rounded rect hits zero-rescan (0 prescan/scanRun),
  //      then resizing past minFlat MUST exit zero-rescan (prescan>0, scanRun>0) and switch to banded fs_flat
  {
    const { env, passDraws, getExecuteBundles } = await makePipeTrackedEnv('?INVAR_WEB_BACKEND=webgpu', 1600, 1200, true);
    const small = mkRounded(20, 20, 400, 400, 40);
    const resBuf = packF32([small]);
    // Warm up and let scheduleWgpuPrewarm compile fs_flat
    for (let w = 0; w < 4; w++) { env.H.present(resBuf, 1, 0.1, 0.1, 0.1); await flushMicrotasks(24); }
    await new Promise((r) => setTimeout(r, 140));
    await flushMicrotasks(24);
    env.H.present(resBuf, 1, 0.1, 0.1, 0.1);
    await flushMicrotasks(16);

    const ps0 = env.scanCounts.prescan, sr0 = env.scanCounts.scanRun, ex0 = getExecuteBundles();
    resBuf[8] = 0.7;
    assert.equal(env.H.present(resBuf, 1, 0.1, 0.1, 0.1), 'presented');
    assert.equal(env.scanCounts.prescan, ps0, 'small rounded fill color change must hit zero-rescan');
    assert.equal(env.scanCounts.scanRun, sr0, 'small rounded fill color change must run 0 scanBatchRun');
    assert.equal(getExecuteBundles(), ex0 + 1);

    passDraws.length = 0;
    const ps1 = env.scanCounts.prescan, sr1 = env.scanCounts.scanRun;
    resBuf[2] = 1400; resBuf[3] = 1000;
    assert.equal(env.H.present(resBuf, 1, 0.1, 0.1, 0.1), 'presented');
    assert.ok(env.scanCounts.prescan > ps1 && env.scanCounts.scanRun > sr1, 'resizing past minFlat must exit zero-rescan');
    const resizedDraws = passDraws.filter((d) => d.vc === 6 && d.fi === 0);
    assert.ok(resizedDraws.length > 1, 'resizing rounded fill past minFlat must band');
    assert.ok(resizedDraws.some((d) => d.ep === 'fs_flat'), 'resized large rounded fill must use fs_flat');
    env.H.stop();
  }

  // (b) INVAR_STRIPS=pieces lowers minFlat to 0 so medium rounded rect (> 11*16384 flat px, < 1M px) enters drawBandedWgpu with fs_flat
  {
    const { env, passDraws } = await makePipeTrackedEnv('?INVAR_WEB_BACKEND=webgpu&INVAR_STRIPS=pieces', 640, 520);
    const med = mkRounded(20, 20, 560, 460, 24); // ~240,000 flat px (< 1M, >= 11*16384)
    passDraws.length = 0;
    const st0 = env.H.present(packF32([med]), 1, 0.1, 0.1, 0.1);
    assert.ok(st0 === 'presented' || st0 === 'pending-scope');
    await flushMicrotasks(16);
    const sd = passDraws.filter((d) => d.vc === 6 && d.fi === 0);
    assert.ok(sd.length > 1, 'INVAR_STRIPS=pieces must band medium rounded fill');
    assert.ok(sd.some((d) => d.ep === 'fs_flat'), 'INVAR_STRIPS=pieces interior pieces must use fs_flat');
    env.H.stop();
  }
});

test('WebGPU mirror 498e81ba: unbandable large rounded rects preserve solidBundle and zero-rescan (prescan=0, scanRun=0, executeBundles=5) and upgrade to fs_flat when clip widens', async () => {
  const mkRounded = (x, y, w, h, rad = 40) => {
    const o = inst(x, y, w, h, 0, 0);
    o[4] = rad;
    o[8] = 0.2; o[9] = 0.5; o[10] = 0.9; o[11] = 1;
    o[36] = o[37] = o[38] = o[39] = rad;
    return o;
  };
  const packF32 = (items) => {
    const f = new Float32Array(items.length * 64);
    for (let i = 0; i < items.length; i++) f.set(items[i], i * 64);
    return f;
  };

  const variants = [
    ['clipped-100x100', (r) => { r[16] = 20; r[17] = 20; r[18] = 120; r[19] = 120; }],
    ['rclip', (r) => { r[24] = r[25] = r[26] = r[27] = 24; r[60] = 20; r[61] = 20; r[62] = 1420; r[63] = 1020; }],
    ['oclip', (r) => { r[40] = 450; r[41] = 200; r[42] = 650; r[43] = 400; r[44] = r[45] = r[46] = r[47] = -24; }],
    ['fade', (r) => { r[53] = -1; }],
    ['capsule-radius', (r) => { r[4] = 480; r[36] = r[37] = r[38] = r[39] = 480; }],
  ];

  for (const [label, mutateFirst] of variants) {
    const mock = makeMockGpu();
    const pipeEp = new WeakMap();
    const passDraws = [];
    let executeBundlesCalls = 0;
    const origReq = mock.gpu.requestAdapter.bind(mock.gpu);
    mock.gpu.requestAdapter = async (...a) => {
      const ad = await origReq(...a);
      const origDev = ad.requestDevice.bind(ad);
      ad.requestDevice = async (...da) => {
        const dev = await origDev(...da);
        const tag = (desc, p) => {
          pipeEp.set(p, desc && desc.fragment ? desc.fragment.entryPoint : 'unknown');
          return p;
        };
        const origCp = dev.createRenderPipeline.bind(dev);
        dev.createRenderPipeline = (desc) => tag(desc, origCp(desc));
        const origCpa = dev.createRenderPipelineAsync.bind(dev);
        dev.createRenderPipelineAsync = async (desc) => tag(desc, await origCpa(desc));
        const origEnc = dev.createCommandEncoder.bind(dev);
        dev.createCommandEncoder = () => {
          const enc = origEnc();
          const origBrp = enc.beginRenderPass.bind(enc);
          enc.beginRenderPass = (desc) => {
            const pass = origBrp(desc);
            let curEp = null;
            const origEx = pass.executeBundles.bind(pass);
            pass.executeBundles = (bundles) => { executeBundlesCalls += bundles ? bundles.length : 0; return origEx(bundles); };
            const origSp = pass.setPipeline.bind(pass);
            pass.setPipeline = (p) => { curEp = pipeEp.get(p) || 'unknown'; return origSp(p); };
            const origDraw = pass.draw.bind(pass);
            pass.draw = (vc, ic, fv, fi) => { passDraws.push({ ep: curEp, vc, ic, fi }); return origDraw(vc, ic, fv, fi); };
            return pass;
          };
          return enc;
        };
        return dev;
      };
      return ad;
    };
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock, probeScan: true });
    env.win.devicePixelRatio = 1;
    env.initialCanvas.width = 1600;
    env.initialCanvas.height = 1200;
    env.initialCanvas.getBoundingClientRect = () => ({ width: 1600, height: 1200, left: 0, top: 0 });
    env.H.run('mirror-unbandable-' + label, () => {}, () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(24);

    const first = mkRounded(20, 20, 1400, 1000, 40);
    mutateFirst(first);
    const items = [first];
    for (let i = 1; i < 513; i++) {
      items.push(mkRounded((i % 32) * 40, Math.floor(i / 32) * 30, 32, 24, 6));
    }
    const buf = packF32(items);

    // Warm up and let scheduleWgpuPrewarm finish compiling all fast pipelines (incl. fs_flat)
    for (let w = 0; w < 4; w++) { env.H.present(buf, 513, 0.1, 0.1, 0.1); await flushMicrotasks(24); }
    await new Promise((r) => setTimeout(r, 140));
    await flushMicrotasks(24);
    for (let w = 0; w < 2; w++) { env.H.present(buf, 513, 0.1, 0.1, 0.1); await flushMicrotasks(16); }

    const ps0 = env.scanCounts.prescan;
    const sr0 = env.scanCounts.scanRun;
    const ex0 = executeBundlesCalls;
    for (let f = 0; f < 5; f++) {
      buf[4 * 64 + 8] = 0.2 + f * 0.15;
      assert.equal(env.H.present(buf, 513, 0.1, 0.1, 0.1), 'presented');
    }
    assert.equal(env.scanCounts.prescan - ps0, 0, `${label}: 5 mutated frames must run 0 prescanFrame`);
    assert.equal(env.scanCounts.scanRun - sr0, 0, `${label}: 5 mutated frames must run 0 scanBatchRun`);
    assert.equal(executeBundlesCalls - ex0, 5, `${label}: 5 mutated frames must execute cached bundle 5 times`);

    if (label === 'clipped-100x100') {
      // Widening inst 0 clip from 100x100 -> 1500x1100 MUST exit zero-rescan and switch interior to fs_flat
      passDraws.length = 0;
      const psW = env.scanCounts.prescan;
      const srW = env.scanCounts.scanRun;
      buf[0 * 64 + 16] = 0; buf[0 * 64 + 17] = 0; buf[0 * 64 + 18] = 1500; buf[0 * 64 + 19] = 1100;
      assert.equal(env.H.present(buf, 513, 0.1, 0.1, 0.1), 'presented');
      assert.ok(env.scanCounts.prescan > psW && env.scanCounts.scanRun > srW, 'widening clip past minFlat must exit zero-rescan');
      const firstDraws = passDraws.filter((d) => d.vc === 6 && d.fi === 0);
      assert.ok(firstDraws.some((d) => d.ep === 'fs_flat'), 'widened clip large rounded fill must switch interior to fs_flat');
      assert.ok(firstDraws.some((d) => d.ep === 'fs_rect'), 'widened clip large rounded fill must keep edge pieces on fs_rect');
    }
    env.H.stop();
  }
});

test('WebGPU mirror: INVAR_STRIPS=0 and INVAR_FAST_RECT=0 env flags disable WebGPU fast paths', async () => {
  const mkRect = (x, y, w, h, r, g, b, a = 1, rad = 0) => {
    const o = inst(x, y, w, h, 0, 0);
    o[4] = rad;
    o[8] = r; o[9] = g; o[10] = b; o[11] = a;
    o[36] = o[37] = o[38] = o[39] = rad;
    return o;
  };
  const packF32 = (items) => {
    const f = new Float32Array(items.length * 64);
    for (let i = 0; i < items.length; i++) f.set(items[i], i * 64);
    return f;
  };
  async function makeTracked(search, w, h) {
    const mock = makeMockGpu();
    const pipeEp = new WeakMap();
    const clearValues = [];
    const passDraws = [];
    const origReq = mock.gpu.requestAdapter.bind(mock.gpu);
    mock.gpu.requestAdapter = async (...a) => {
      const ad = await origReq(...a);
      const origDev = ad.requestDevice.bind(ad);
      ad.requestDevice = async (...da) => {
        const dev = await origDev(...da);
        const tag = (desc, p) => {
          pipeEp.set(p, desc && desc.fragment ? desc.fragment.entryPoint : 'unknown');
          return p;
        };
        const origCp = dev.createRenderPipeline.bind(dev);
        dev.createRenderPipeline = (desc) => tag(desc, origCp(desc));
        const origCpa = dev.createRenderPipelineAsync.bind(dev);
        dev.createRenderPipelineAsync = async (desc) => tag(desc, await origCpa(desc));
        const origEnc = dev.createCommandEncoder.bind(dev);
        dev.createCommandEncoder = () => {
          const enc = origEnc();
          const origBrp = enc.beginRenderPass.bind(enc);
          enc.beginRenderPass = (desc) => {
            const att = desc && desc.colorAttachments && desc.colorAttachments[0];
            if (att && att.loadOp === 'clear' && att.clearValue) {
              clearValues.push({ r: att.clearValue.r, g: att.clearValue.g, b: att.clearValue.b, a: att.clearValue.a });
            }
            const pass = origBrp(desc);
            let curEp = null;
            const origSp = pass.setPipeline.bind(pass);
            pass.setPipeline = (p) => { curEp = pipeEp.get(p) || 'unknown'; return origSp(p); };
            const origDraw = pass.draw.bind(pass);
            pass.draw = (vc, ic, fv, fi) => { passDraws.push({ ep: curEp, vc, ic, fi }); return origDraw(vc, ic, fv, fi); };
            return pass;
          };
          return enc;
        };
        return dev;
      };
      return ad;
    };
    const env = createEnv({ search, mockGpu: mock });
    await env.H.renderInitAsync(w, h, 1);
    return { env, clearValues, passDraws };
  }

  // 1) INVAR_STRIPS=0 disables banding & fs_flat even for 1400x1000 rounded solid fill
  {
    const { env, passDraws } = await makeTracked('?INVAR_WEB_BACKEND=webgpu&INVAR_STRIPS=0', 1600, 1200);
    const big = mkRect(20, 20, 1400, 1000, 0.2, 0.5, 0.9, 1, 40);
    passDraws.length = 0;
    const st0 = env.H.present(packF32([big]), 1, 0.1, 0.1, 0.1);
    assert.ok(st0 === 'presented' || st0 === 'pending-scope');
    await flushMicrotasks(16);
    const sd = passDraws.filter((d) => d.vc === 6 && d.fi === 0);
    assert.equal(sd.length, 1, 'INVAR_STRIPS=0 must draw large rounded fill in 1 unbanded draw');
    assert.equal(sd.filter((d) => d.ep === 'fs_flat').length, 0, 'INVAR_STRIPS=0 must never use fs_flat');
    env.H.stop();
  }

  // 2) INVAR_FAST_RECT=0 disables fs_rect pipeline AND disables opaque endpoint clear folding
  {
    const { env, clearValues, passDraws } = await makeTracked('?INVAR_WEB_BACKEND=webgpu&INVAR_FAST_RECT=0', 320, 200);
    const floor = mkRect(0, 0, 320, 200, 1, 1, 1, 1, 0);
    const page = mkRect(10, 10, 120, 80, 1, 1, 1, 1, 0);
    clearValues.length = 0; passDraws.length = 0;
    const st0 = env.H.present(packF32([floor, page]), 2, 0, 0, 1);
    assert.ok(st0 === 'presented' || st0 === 'pending-scope');
    await flushMicrotasks(16);
    assert.deepEqual(clearValues[0], { r: 0, g: 0, b: 1, a: 1 }, 'INVAR_FAST_RECT=0 must keep host clear (0,0,1,1)');
    const sd = passDraws.filter((d) => d.vc === 6);
    assert.ok(sd.length >= 1 && sd[0].fi === 0, 'INVAR_FAST_RECT=0 must draw from index 0');
    assert.equal(sd.filter((d) => d.ep === 'fs_rect').length, 0, 'INVAR_FAST_RECT=0 must never bind fs_rect');
    env.H.stop();
  }
});

test('WebGPU: idempotent glassLightAngle preserves cvOk, partial renderDirty, renderScrollShift, and solidBundle; angle change invalidates them', async () => {
  const mkRect = (x, y, w, h, r, g, b, a = 1, kind = 0) => {
    const o = inst(x, y, w, h, kind, 0);
    o[8] = r; o[9] = g; o[10] = b; o[11] = a;
    if (kind === 16) o[21] = 1;
    if (kind === 10) { o[4] = 2; o[12] = 0; o[13] = 0; o[14] = 1; o[15] = 1; }
    return o;
  };
  const packF32 = (items) => {
    const f = new Float32Array(items.length * 64);
    for (let i = 0; i < items.length; i++) f.set(items[i], i * 64);
    return f;
  };

  // Part 1: partial renderDirty + renderScrollShift under repeated identical glassLightAngle (0, -0, NaN, Infinity, non-zero const)
  {
    const mock = makeMockGpu();
    const passLog = [];
    const texDestroyCalls = [];
    const uboF32Writes = [];
    const origReq = mock.gpu.requestAdapter.bind(mock.gpu);
    mock.gpu.requestAdapter = async (...a) => {
      const ad = await origReq(...a);
      const origDev = ad.requestDevice.bind(ad);
      ad.requestDevice = async (...da) => {
        const dev = await origDev(...da);
        const origCreateTex = dev.createTexture.bind(dev);
        dev.createTexture = (desc) => {
          const tex = origCreateTex(desc);
          const origDestroy = tex.destroy.bind(tex);
          tex.destroy = () => {
            texDestroyCalls.push(desc && desc.size ? desc.size.slice() : null);
            return origDestroy();
          };
          return tex;
        };
        const origWriteBuf = dev.queue.writeBuffer.bind(dev.queue);
        dev.queue.writeBuffer = (buf, off, data, dataOff, sz) => {
          if (data && data.buffer) {
            const byteOff = (data.byteOffset || 0) + (dataOff ? dataOff * (data.BYTES_PER_ELEMENT || 1) : 0);
            const byteLen = sz != null ? sz * (data.BYTES_PER_ELEMENT || 1) : (data.byteLength - (dataOff ? dataOff * (data.BYTES_PER_ELEMENT || 1) : 0));
            if (byteLen >= 32 && byteLen % 4 === 0) {
              uboF32Writes.push(new Float32Array(data.buffer.slice(byteOff, byteOff + byteLen)));
            }
          }
          return origWriteBuf(buf, off, data, dataOff, sz);
        };
        const origEnc = dev.createCommandEncoder.bind(dev);
        dev.createCommandEncoder = () => {
          const enc = origEnc();
          const origBrp = enc.beginRenderPass.bind(enc);
          enc.beginRenderPass = (desc) => {
            const att = desc && desc.colorAttachments && desc.colorAttachments[0];
            const rec = { loadOp: att ? att.loadOp : null, scissors: [], draws: [] };
            passLog.push(rec);
            const pass = origBrp(desc);
            const origSc = pass.setScissorRect.bind(pass);
            pass.setScissorRect = (x, y, w, h) => { rec.scissors.push([x, y, w, h]); return origSc(x, y, w, h); };
            const origDraw = pass.draw.bind(pass);
            pass.draw = (vc, ic, fv, fi) => { rec.draws.push({ vc, ic, fv, fi }); return origDraw(vc, ic, fv, fi); };
            return pass;
          };
          return enc;
        };
        return dev;
      };
      return ad;
    };

    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock });
    await env.H.renderInitAsync(300, 200, 2);
    await flushMicrotasks(8);

    const frameBuf = packF32([
      mkRect(10, 10, 40, 40, 0.2, 0.4, 0.6, 1, 0),
      mkRect(240, 140, 40, 40, 0.4, 0.4, 0.6, 1, 16),
      mkRect(120, 80, 40, 40, 0.6, 0.4, 0.6, 1, 10),
    ]);

    // Frame 1: initial full present materializes cv (loadOp=clear)
    passLog.length = 0;
    texDestroyCalls.length = 0;
    env.H.present(frameBuf, 3, 0.1, 0.1, 0.1);
    await flushMicrotasks(8);
    assert.equal(passLog.length, 2, 'initial full present must open 1 scene pass + 1 blit pass');
    assert.equal(passLog[0].loadOp, 'clear', 'initial full present must clear cv');

    // Frame 2: repeated no-op glassLightAngle(0 / -0 / NaN / Infinity) must preserve cvOk and partial damage
    passLog.length = 0;
    texDestroyCalls.length = 0;
    env.H.glassLightAngle(0);
    env.H.glassLightAngle(-0);
    env.H.glassLightAngle(NaN);
    env.H.glassLightAngle(Infinity);
    env.H.renderDirty(10, 10, 40, 40);
    env.H.present(frameBuf, 3, 0.1, 0.1, 0.1);
    await flushMicrotasks(8);
    assert.equal(passLog.length, 2, 'no-op glassLightAngle(0/NaN) must keep partial scene pass + blit pass');
    assert.equal(passLog[0].loadOp, 'load', 'no-op glassLightAngle must preserve cvOk (loadOp=load, not clear)');
    assert.ok(
      passLog[0].scissors.some(([x, y, w, h]) => x <= 20 && y <= 20 && x + w >= 100 && y + h >= 100 && w < 600 && h < 400),
      'partial scissor covering [20,20,80,80] and strictly smaller than full 600x400 canvas must be used',
    );
    assert.equal(texDestroyCalls.length, 0, 'no-op glassLightAngle must not destroy cv');
    const drawnIdx2 = (idx) => passLog[0].draws.some((d) => idx >= d.fi && idx < d.fi + d.ic);
    assert.ok(drawnIdx2(0), 'dirty top-left inst 0 must be drawn');
    assert.ok(!drawnIdx2(2), 'non-intersecting middle inst 2 must stay culled');

    env.H.renderDirty(0, 0, 0, 0);
    // Offscreen readback needs a fresh drawing buffer even without damage.
    passLog.length = 0;
    assert.notEqual(env.H.present(frameBuf, 3, 0.1, 0.1, 0.1), 'quiet');
    await flushMicrotasks(8);
    assert.ok(passLog.length > 0);

    // Frame 3: no-op glassLightAngle(0) before renderScrollShift must preserve shift copy path
    passLog.length = 0;
    env.H.glassLightAngle(0);
    const shifted = await shiftGroup(env.H, frameBuf, 3, 300, 200, 20, 2);
    env.H.renderDirty(0, 0, 300, 12);
    env.H.present(shifted, 3, 0.1, 0.1, 0.1);
    await flushMicrotasks(8);
    assert.equal(passLog.length, 3, 'no-op glassLightAngle before renderScrollShift must run shift copy + partial scene + blit (3 passes)');
    assert.equal(passLog[1].loadOp, 'load', 'scroll-shift scene pass must use loadOp=load');

    // Frame 4: genuinely changing glassLightAngle(1.25) MUST invalidate cvOk and write new cos/sin to UBO
    passLog.length = 0;
    uboF32Writes.length = 0;
    env.H.glassLightAngle(1.25);
    env.H.renderDirty(10, 10, 40, 40);
    env.H.present(frameBuf, 3, 0.1, 0.1, 0.1);
    await flushMicrotasks(8);
    assert.equal(passLog[0].loadOp, 'clear', 'changed glassLightAngle must invalidate cvOk and force full clear redraw');
    const wantCos = Math.fround(Math.cos(1.25));
    const wantSin = Math.fround(Math.sin(1.25));
    const foundNewAngle = uboF32Writes.some((arr) => {
      for (let i = 0; i + 7 < arr.length; i += 64) {
        if (Math.abs(arr[i + 6] - wantCos) < 1e-5 && Math.abs(arr[i + 7] - wantSin) < 1e-5) return true;
      }
      return false;
    });
    assert.ok(foundNewAngle, 'changed glassLightAngle(1.25) must upload new (cos, sin) to WebGPU UBO');

    // Frame 5: repeating the same non-zero constant 1.25 must again preserve cvOk and partial damage
    passLog.length = 0;
    env.H.glassLightAngle(1.25);
    env.H.renderDirty(10, 10, 40, 40);
    env.H.present(frameBuf, 3, 0.1, 0.1, 0.1);
    await flushMicrotasks(8);
    assert.equal(passLog[0].loadOp, 'load', 'repeated non-zero glassLightAngle(1.25) must preserve partial damage');
    env.H.stop();
  }

  // Part 2: solidBundle zero-rescan preserved on no-op glassLightAngle and exited with updated UBO on genuine angle change
  {
    let executeBundlesCalls = 0;
    const uboF32Writes = [];
    const mock = makeMockGpu();
    const origReq = mock.gpu.requestAdapter.bind(mock.gpu);
    mock.gpu.requestAdapter = async (...a) => {
      const ad = await origReq(...a);
      const origDev = ad.requestDevice.bind(ad);
      ad.requestDevice = async (...da) => {
        const dev = await origDev(...da);
        const origWriteBuf = dev.queue.writeBuffer.bind(dev.queue);
        dev.queue.writeBuffer = (buf, off, data, dataOff, sz) => {
          if (data && data.buffer) {
            const byteOff = (data.byteOffset || 0) + (dataOff ? dataOff * (data.BYTES_PER_ELEMENT || 1) : 0);
            const byteLen = sz != null ? sz * (data.BYTES_PER_ELEMENT || 1) : (data.byteLength - (dataOff ? dataOff * (data.BYTES_PER_ELEMENT || 1) : 0));
            if (byteLen >= 32 && byteLen % 4 === 0) {
              uboF32Writes.push(new Float32Array(data.buffer.slice(byteOff, byteOff + byteLen)));
            }
          }
          return origWriteBuf(buf, off, data, dataOff, sz);
        };
        const origEnc = dev.createCommandEncoder.bind(dev);
        dev.createCommandEncoder = () => {
          const enc = origEnc();
          const origBrp = enc.beginRenderPass.bind(enc);
          enc.beginRenderPass = (desc) => {
            const pass = origBrp(desc);
            const origEx = pass.executeBundles.bind(pass);
            pass.executeBundles = (bs) => { executeBundlesCalls++; return origEx(bs); };
            return pass;
          };
          return enc;
        };
        return dev;
      };
      return ad;
    };
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock, probeScan: true });
    // Deterministic timer queue so scheduleWgpuPrewarm drains without wall-clock races.
    const timers = new Map();
    let nextTid = 1;
    env.win.setTimeout = (fn) => { const id = nextTid++; timers.set(id, fn); return id; };
    env.win.clearTimeout = (id) => { timers.delete(id); };
    const drainPrewarmTimers = async () => {
      for (let step = 0; step < 32 && timers.size > 0; step++) {
        const batch = [...timers.entries()];
        timers.clear();
        for (const [, fn] of batch) fn();
        await flushMicrotasks(24);
      }
      assert.equal(timers.size, 0, 'all prewarm timers must drain deterministically');
    };
    env.win.devicePixelRatio = 1;
    env.initialCanvas.width = 1600;
    env.initialCanvas.height = 1200;
    env.initialCanvas.getBoundingClientRect = () => ({ width: 1600, height: 1200, left: 0, top: 0 });
    env.H.run('glass-angle-solid-bundle', () => {}, () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(24);

    const items = [];
    for (let i = 0; i < 513; i++) {
      items.push(mkRect((i % 32) * 40, Math.floor(i / 32) * 30, 32, 24, 0.2, 0.5, 0.8, 1, 0));
    }
    const buf = packF32(items);
    env.H.glassLightAngle(0.75);
    for (let w = 0; w < 4; w++) { env.H.present(buf, 513, 0.1, 0.1, 0.1); await flushMicrotasks(16); }
    await drainPrewarmTimers();
    for (let w = 0; w < 2; w++) { env.H.present(buf, 513, 0.1, 0.1, 0.1); await flushMicrotasks(16); }

    const exBefore = executeBundlesCalls;
    const psBefore = env.scanCounts.prescan;
    env.H.glassLightAngle(0.75);
    buf[4 * 64 + 8] = 0.7;
    assert.equal(env.H.present(buf, 513, 0.1, 0.1, 0.1), 'presented');
    assert.equal(executeBundlesCalls, exBefore + 1, 'no-op glassLightAngle must preserve solidBundle reuse');
    assert.equal(env.scanCounts.prescan, psBefore, 'no-op glassLightAngle must stay on zero-rescan fast path');

    // Genuine angle change must exit zero-rescan fast path and upload updated cos/sin UBO
    const psBeforeChange = env.scanCounts.prescan;
    uboF32Writes.length = 0;
    env.H.glassLightAngle(2.0);
    buf[4 * 64 + 8] = 0.85;
    assert.equal(env.H.present(buf, 513, 0.1, 0.1, 0.1), 'presented');
    assert.ok(env.scanCounts.prescan > psBeforeChange, 'changed glassLightAngle must exit zero-rescan solidBundle fast path');
    const wantCos2 = Math.fround(Math.cos(2.0));
    const wantSin2 = Math.fround(Math.sin(2.0));
    const foundNewAngle2 = uboF32Writes.some((arr) => {
      for (let i = 0; i + 7 < arr.length; i += 64) {
        if (Math.abs(arr[i + 6] - wantCos2) < 1e-5 && Math.abs(arr[i + 7] - wantSin2) < 1e-5) return true;
      }
      return false;
    });
    assert.ok(foundNewAngle2, 'changed glassLightAngle(2.0) must upload new (cos, sin) to WebGPU UBO');
    env.H.stop();
  }

  // Part 3: Multi-window isolation — Win0 (0.75) and Win1 (0.0) preserve independent angles & cvOk without cross-window invalidation
  {
    const mock = makeMockGpu();
    const passLog = [];
    const uboF32Writes = [];
    const origReq = mock.gpu.requestAdapter.bind(mock.gpu);
    mock.gpu.requestAdapter = async (...a) => {
      const ad = await origReq(...a);
      const origDev = ad.requestDevice.bind(ad);
      ad.requestDevice = async (...da) => {
        const dev = await origDev(...da);
        const origWriteBuf = dev.queue.writeBuffer.bind(dev.queue);
        dev.queue.writeBuffer = (buf, off, data, dataOff, sz) => {
          if (data && data.buffer) {
            const byteOff = (data.byteOffset || 0) + (dataOff ? dataOff * (data.BYTES_PER_ELEMENT || 1) : 0);
            const byteLen = sz != null ? sz * (data.BYTES_PER_ELEMENT || 1) : (data.byteLength - (dataOff ? dataOff * (data.BYTES_PER_ELEMENT || 1) : 0));
            if (byteLen >= 32 && byteLen % 4 === 0) {
              uboF32Writes.push(new Float32Array(data.buffer.slice(byteOff, byteOff + byteLen)));
            }
          }
          return origWriteBuf(buf, off, data, dataOff, sz);
        };
        const origEnc = dev.createCommandEncoder.bind(dev);
        dev.createCommandEncoder = () => {
          const enc = origEnc();
          const origBrp = enc.beginRenderPass.bind(enc);
          enc.beginRenderPass = (desc) => {
            const att = desc && desc.colorAttachments && desc.colorAttachments[0];
            passLog.push({ loadOp: att ? att.loadOp : null });
            return origBrp(desc);
          };
          return enc;
        };
        return dev;
      };
      return ad;
    };

    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock });
    env.win.open = () => {
      const pBody = {
        children: [], style: {},
        appendChild(ch) { this.children.push(ch); ch.parentNode = this; return ch; },
        insertBefore(ch, ref) {
          const i = ref ? this.children.indexOf(ref) : -1;
          if (i >= 0) this.children.splice(i, 0, ch); else this.children.push(ch);
          ch.parentNode = this;
          return ch;
        },
        removeChild(ch) { const i = this.children.indexOf(ch); if (i >= 0) this.children.splice(i, 1); ch.parentNode = null; },
        replaceChild(next, old) {
          const i = this.children.indexOf(old);
          if (i >= 0) { old.parentNode = null; next.parentNode = this; this.children[i] = next; }
          return old;
        },
      };
      const pDoc = {
        title: '', body: pBody, head: { appendChild() {}, style: {} },
        documentElement: { style: {} }, hidden: false,
        createElement: (tag) => env.document.createElement(tag),
        getElementById: (id) => pBody.children.find((el) => el.id === id) || null,
        addEventListener() {},
      };
      return {
        document: pDoc, closed: false, devicePixelRatio: 2,
        innerWidth: 320, innerHeight: 200,
        addEventListener() {}, removeEventListener() {},
        requestAnimationFrame: (fn) => env.win.requestAnimationFrame(fn),
        cancelAnimationFrame() {},
        focus() {},
        close() { this.closed = true; },
      };
    };

    const win0Buf = packF32([mkRect(10, 10, 40, 40, 0.2, 0.5, 0.8, 1, 0), mkRect(120, 80, 40, 40, 0.4, 0.4, 0.6, 1, 16)]);
    const win1Buf = packF32([mkRect(10, 10, 40, 40, 0.9, 0.3, 0.2, 1, 0), mkRect(120, 80, 40, 40, 0.3, 0.7, 0.5, 1, 16)]);
    let popWid = 0;
    let phase = 'init';
    const win0Loads = [];
    const win1Loads = [];
    const hasUboAngle = (writes, rad) => {
      const wc = Math.fround(Math.cos(rad));
      const ws = Math.fround(Math.sin(rad));
      return writes.some((arr) => {
        for (let i = 0; i + 7 < arr.length; i += 64) {
          if (Math.abs(arr[i + 6] - wc) < 1e-5 && Math.abs(arr[i + 7] - ws) < 1e-5) return true;
        }
        return false;
      });
    };

    let win1LayerChecked = false;
    let win0PostLayerChecked = false;
    env.H.run('glass-angle-multiwin', () => {
      const wid = env.H.windows(4, 0, '');
      if (wid === popWid && popWid > 0) {
        passLog.length = 0;
        uboF32Writes.length = 0;
        env.H.glassLightAngle(0.0);
        if (phase === 'partial') env.H.renderDirty(10, 10, 40, 40);
        else env.H.renderDirty(0, 0, 320, 200);
        env.H.present(win1Buf, 2, 0.2, 0.2, 0.2);
        if (phase === 'partial') {
          win1Loads.push(passLog[0] ? passLog[0].loadOp : null);
          assert.ok(hasUboAngle(uboF32Writes, 0.0), 'Win1 partial frame must upload angle 0.0');
        } else if (phase === 'layer' && !win1LayerChecked) {
          // layerRender called from Win1 must use Win1 angle (0.0) without clobbering Win0 angle (0.75)
          uboF32Writes.length = 0;
          assert.equal(env.H.layerRender(42, 64, 64, 1, win1Buf, 1), 1);
          assert.ok(hasUboAngle(uboF32Writes, 0.0), 'Win1 layerRender must use caller angle 0.0');
          win1LayerChecked = true;
        }
      } else {
        passLog.length = 0;
        uboF32Writes.length = 0;
        env.H.glassLightAngle(0.75);
        if (phase === 'partial') env.H.renderDirty(10, 10, 40, 40);
        else env.H.renderDirty(0, 0, 320, 200);
        env.H.present(win0Buf, 2, 0.1, 0.1, 0.1);
        if (phase === 'partial') {
          win0Loads.push(passLog[0] ? passLog[0].loadOp : null);
          assert.ok(hasUboAngle(uboF32Writes, 0.75), 'Win0 partial frame must preserve angle 0.75 after Win1 frames');
        } else if (phase === 'layer' && win1LayerChecked && !win0PostLayerChecked) {
          assert.ok(hasUboAngle(uboF32Writes, 0.75), 'Win0 must keep angle 0.75 after Win1 layerRender');
          win0PostLayerChecked = true;
        }
      }
    }, () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(16);

    const pumpRafs = async () => {
      let guard = 0;
      while (env.rafs.length > 0 && guard++ < 16) {
        const cb = env.rafs.shift();
        cb(performance.now());
        await flushMicrotasks(12);
      }
    };

    // Materialize cv on Win0 (0.75), open Win1 (0.0), materialize cv on Win1
    env.H.requestFrame();
    await pumpRafs();
    popWid = env.H.windows(1, 0, JSON.stringify({ w: 320, h: 200 }));
    assert.ok(popWid > 0, 'popup window must open on WebGPU');
    await pumpRafs();

    // Now alternate partial frames across Win0 (0.75) and Win1 (0.0)
    phase = 'partial';
    for (let r = 0; r < 3; r++) {
      env.H.requestFrame();
      await pumpRafs();
    }
    assert.ok(win0Loads.length >= 2 && win0Loads.every((op) => op === 'load'), 'Win0 must keep loadOp=load across Win1 angle=0.0 frames');
    assert.ok(win1Loads.length >= 2 && win1Loads.every((op) => op === 'load'), 'Win1 must keep loadOp=load across Win0 angle=0.75 frames');

    // Verify layerRender called from Win1 uses Win1 angle without clobbering Win0 angle
    phase = 'layer';
    for (let r = 0; r < 2; r++) {
      env.H.requestFrame();
      await pumpRafs();
    }
    assert.ok(win1LayerChecked && win0PostLayerChecked, 'Win1 layerRender and Win0 post-layer angle check must both run');
    env.H.stop();
  }

  // Part 4: WebGL2 cvOk invalidation — changing glassLightAngle invalidates cvOk so empty dirty is not 'quiet' and disjoint dirty redraws full canvas with new u_glight
  {
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgl2' });
    const glightCalls = [];
    let glDraws = 0;
    const origGetCtx = env.initialCanvas.getContext.bind(env.initialCanvas);
    env.initialCanvas.getContext = (type, attrs) => {
      const gl = origGetCtx(type, attrs);
      if (gl && (type === 'webgl2' || type === 'webgl') && !gl.__glightWrapped) {
        gl.__glightWrapped = true;
        const origGetUniformLoc = gl.getUniformLocation.bind(gl);
        gl.getUniformLocation = (p, name) => {
          const loc = origGetUniformLoc(p, name);
          if (name === 'u_glight') return { __name: 'u_glight', loc };
          return loc;
        };
        const origUniform2f = gl.uniform2f.bind(gl);
        gl.uniform2f = (loc, x, y) => {
          if (loc && loc.__name === 'u_glight') glightCalls.push([x, y]);
          return origUniform2f(loc, x, y);
        };
        const origDrawInst = gl.drawArraysInstanced.bind(gl);
        gl.drawArraysInstanced = (...a) => { glDraws++; return origDrawInst(...a); };
        const origDrawArr = gl.drawArrays.bind(gl);
        gl.drawArrays = (...a) => { glDraws++; return origDrawArr(...a); };
      }
      return gl;
    };

    env.win.devicePixelRatio = 1;
    env.initialCanvas.width = 320;
    env.initialCanvas.height = 200;
    env.initialCanvas.getBoundingClientRect = () => ({ width: 320, height: 200, left: 0, top: 0 });
    env.H.run('glass-angle-webgl2-cvok', () => {}, () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(12);

    const glGlass = inst(100, 80, 120, 80, 6, 0);
    glGlass[4] = 16; glGlass[6] = 1.0; glGlass[7] = 2.0;
    glGlass[8] = 1; glGlass[9] = 1; glGlass[10] = 1; glGlass[11] = 0.14;
    glGlass[12] = 0.8; glGlass[13] = 8; glGlass[15] = 1; glGlass[20] = -1; glGlass[21] = 10;
    glGlass[36] = glGlass[37] = glGlass[38] = glGlass[39] = 16;
    const glBuf = packF32([
      mkRect(0, 0, 320, 200, 0.1, 0.1, 0.15, 1, 0),
      glGlass,
    ]);
    // Prime cvOk=true at angle 0.4
    env.H.glassLightAngle(0.4);
    env.H.renderDirty(0, 0, 320, 200);
    env.H.present(glBuf, 2, 0.1, 0.1, 0.15);

    // Same angle + empty dirty -> must hit quiet (0 draws)
    glDraws = 0;
    env.H.glassLightAngle(0.4);
    env.H.renderDirty(0, 0, 0, 0);
    env.H.present(glBuf, 2, 0.1, 0.1, 0.15);
    assert.equal(glDraws, 0, 'WebGL2 no-op glassLightAngle + empty dirty must stay quiet');

    // Change angle 0.4 -> 2.2 + empty dirty -> MUST NOT be quiet (cvOk invalidated) and must upload new u_glight
    glDraws = 0;
    glightCalls.length = 0;
    env.H.glassLightAngle(2.2);
    env.H.renderDirty(0, 0, 0, 0);
    env.H.present(glBuf, 2, 0.1, 0.1, 0.15);
    assert.ok(glDraws > 0, 'WebGL2 changed glassLightAngle + empty dirty must redraw (not quiet)');
    assert.ok(
      glightCalls.some(([cx, sy]) => Math.abs(cx - Math.cos(2.2)) < 1e-5 && Math.abs(sy - Math.sin(2.2)) < 1e-5),
      'WebGL2 changed glassLightAngle(2.2) must upload new u_glight',
    );

    // Re-prime cvOk=true at 2.2, then change to 1.1 + disjoint small dirty (0,0,8,8) -> must invalidate cvOk and redraw full canvas
    env.H.renderDirty(0, 0, 8, 8);
    env.H.present(glBuf, 2, 0.1, 0.1, 0.15);
    glDraws = 0;
    glightCalls.length = 0;
    env.H.glassLightAngle(1.1);
    env.H.renderDirty(0, 0, 8, 8);
    env.H.present(glBuf, 2, 0.1, 0.1, 0.15);
    assert.ok(glDraws > 0, 'WebGL2 changed glassLightAngle + disjoint dirty must redraw');
    assert.ok(
      glightCalls.some(([cx, sy]) => Math.abs(cx - Math.cos(1.1)) < 1e-5 && Math.abs(sy - Math.sin(1.1)) < 1e-5),
      'WebGL2 changed glassLightAngle(1.1) must upload new u_glight',
    );
    env.H.stop();
  }
});

test('WebGPU sync 680bf8c9: capture content-keyed settling, nested s.refs invalidation, duplicate negative tid guard, and slotsInvalidate clears s.refs', async () => {
  const packF64 = (items) => {
    const f = new Float64Array(items.length * 64);
    for (let i = 0; i < items.length; i++) f.set(items[i], i * 64);
    return f;
  };
  const mkLiquid = (x, y, w, h, tid) => {
    const a = inst(x, y, w, h, 6, tid);
    a[4] = Math.min(w, h) / 2; a[6] = 1.0; a[7] = 9;
    a[8] = 0.99; a[9] = 0.99; a[10] = 0.99; a[11] = 0.35;
    a[13] = 8; a[14] = -1; a[15] = 1; a[21] = 6;
    return a;
  };
  const mkScene = async ({ missing = false } = {}) => {
    const mock = makeMockGpu();
    const captures = [];
    const env = createEnv({
      search: '?INVAR_WEB_BACKEND=webgpu',
      mockGpu: mock,
      hostInstrument: (src) => src.replace('  globalThis.__mbhost = H;', `
        H._test = {
          changeTexture() { for (const s of adSlots) if (s.active) s.lastBd = {}; },
          left() { return adSlots.filter(s => s.active).map(s => s.settleLeft); },
          replay() { dirtyTold = true; dirtyWhole = false; dirty = []; return renderBackend.presentFromCache(); },
          slots() { return wgpuWin && wgpuWin.glassSlots ? wgpuWin.glassSlots : []; },
          invalidate() { slotsInvalidate(); },
        };
        globalThis.__mbhost = H;`),
      wgpuInstrument: (src) => src.replace('                rememberCapture(start, s);', `
                rememberCapture(start, s);
                if (typeof window !== 'undefined' && window.__wgpuCaps) {
                  window.__wgpuCaps.push({
                    start,
                    tid: arr[start * INST + 20] | 0,
                    reblurred,
                    valid: s.valid,
                    damageHit: curTargetView === origTargetView && damageHits.has(start),
                  });
                }
                if (${missing}) captureKeys.clear();`),
    });
    env.win.__wgpuCaps = captures;
    env.win.devicePixelRatio = 1;
    env.initialCanvas.width = 320;
    env.initialCanvas.height = 260;
    env.initialCanvas.getBoundingClientRect = () => ({ width: 320, height: 260, left: 0, top: 0 });
    env.H.run('wgpu-sync-680bf8c9', () => {}, () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(24);
    const presentScene = (shapes) => {
      captures.length = 0;
      const buf = packF64(shapes);
      for (let w = 0; w < 6; w++) {
        captures.length = 0;
        const st = env.H.present(buf, shapes.length, 1, 1, 1);
        if (st === 'presented' || st === 'pending-scope') return st;
      }
      return 'deferred';
    };
    const bg0 = inst(0, 0, 320, 260, 0);
    bg0[8] = bg0[9] = bg0[10] = 0.5;
    env.H.renderDirty(0, 0, -1, -1);
    presentScene([bg0, mkLiquid(20, 50, 75, 60, -1)]);
    await flushMicrotasks(24);
    // (the glass pipeline is there now; a frame of the ground alone lets go of the shape's adaptive slot)
    env.H.renderDirty(0, 0, -1, -1);
    presentScene([bg0]);
    env.H._test.invalidate();

    const frame = (color, ids) => {
      const bg = inst(0, 0, 320, 260, 0);
      bg[8] = bg[9] = bg[10] = color;
      const shapes = [bg, mkLiquid(20, 50, 75, 60, ids[0]), mkLiquid(104, 50, 75, 60, ids[1])];
      if (ids.length > 2) shapes.push(mkLiquid(188, 50, 75, 60, ids[2]));
      env.H.renderDirty(0, 0, -1, -1);
      const st = presentScene(shapes);
      assert.ok(st === 'presented' || st === 'pending-scope');
      return captures.map((c) => c.reblurred);
    };
    return { env, captures, frame, presentScene };
  };

  // 1. Renumbering nested captures preserves blur cache and settled adSlots, and slotsInvalidate clears s.refs
  {
    const { env, frame } = await mkScene();
    assert.deepEqual(frame(0.18, [-1, -2, -3]), [true, true, true]);
    const slotsWithRefs = env.H._test.slots().filter((s) => s.valid && Array.isArray(s.refs) && s.refs.length > 0);
    assert.ok(slotsWithRefs.length >= 1, 'nested WebGPU glass capture must populate s.refs');

    assert.deepEqual(frame(0.18, [-2, -3, -4]), [false, false, false], 'renumbering nested captures must hit WebGPU cache');
    assert.deepEqual([...env.H._test.left()], [0, 0, 0], 'renumbering nested captures must not restart settling');

    env.H._test.changeTexture();
    assert.deepEqual(frame(0.18, [-2, -3, -4]), [false, false, false]);
    assert.deepEqual([...env.H._test.left()], [0, 0, 0], 'contentKey match must suppress settling on texture swap');

    assert.deepEqual(frame(0.82, [-2, -3, -4]), [true, true, true]);
    assert.deepEqual([...env.H._test.left()], [0.42, 0.42, 0.42]);

    env.H._test.invalidate();
    for (const s of env.H._test.slots()) {
      assert.equal(s.valid, false);
      assert.equal(s.refs, null, 'slotsInvalidate must clear s.refs on WebGPU glassSlots');
    }
    env.H.stop();
  }

  // 2. Unresolved child misses cache (valid=false, known=false) and replay drains settling to 0
  {
    const { env, captures, frame } = await mkScene({ missing: true });
    let fakeNow = 100;
    env.win.performance = { now: () => fakeNow };
    frame(0.16, [-1, -2]);
    fakeNow += 16.67;
    frame(0.86, [-1, -2]);
    assert.deepEqual(captures.map((c) => c.valid), [true, false], 'unresolved child must not mark parent slot valid');
    assert.deepEqual([...env.H._test.left()], [0.42, 0.42]);
    for (let i = 0; i < 32; i++) { fakeNow += 16.67; env.H._test.replay(); }
    assert.deepEqual([...env.H._test.left()], [0, 0], 'replay must not extend settling forever when child is unresolved');
    env.H.stop();
  }

  // 3. Partial redraw rejects a parent when an independent capture reuses a child negative tid
  {
    const mock = makeMockGpu();
    const captures = [];
    const preProbeKeys = [];
    const env = createEnv({
      search: '?INVAR_WEB_BACKEND=webgpu',
      mockGpu: mock,
      hostInstrument: (src) => src.replace('          if (grab.probe) {', `          if (grab.probe) {
            if (typeof window !== 'undefined' && window.__preProbeKeys) {
              window.__preProbeKeys.push({ hasDup: captureKeys.has(-3), valDup: captureKeys.get(-3) });
            }`),
      wgpuInstrument: (src) => src.replace('                rememberCapture(start, s);', `
                rememberCapture(start, s);
                if (typeof window !== 'undefined' && window.__wgpuCaps) {
                  window.__wgpuCaps.push({
                    tid: arr[start * INST + 20] | 0,
                    reblurred,
                    damageHit: curTargetView === origTargetView && damageHits.has(start),
                  });
                }`),
    });
    env.win.__wgpuCaps = captures;
    env.win.__preProbeKeys = preProbeKeys;
    env.win.devicePixelRatio = 2;
    env.initialCanvas.width = 1600;
    env.initialCanvas.height = 1000;
    env.initialCanvas.getBoundingClientRect = () => ({ width: 800, height: 500, left: 0, top: 0 });
    env.H.run('wgpu-sync-680bf8c9-dup-tid', () => {}, () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(24);

    const draw = async (child, parent, split) => {
      const shapes = [inst(0, 0, 800, 500, 0), mkLiquid(20, 50, 75, 60, child)];
      env.H.renderDirty(60, 60, 90, 30);
      if (split) {
        shapes.push(mkLiquid(650, 350, 75, 60, -5));
        env.H.renderDirty(650, 350, 75, 60);
      }
      shapes.push(mkLiquid(55, 50, 75, 60, child), mkLiquid(104, 50, 75, 60, parent));
      const buf = packF64(shapes);
      let done = false;
      for (let w = 0; w < 6 && !done; w++) {
        captures.length = 0;
        preProbeKeys.length = 0;
        if (w > 0) env.H.renderDirty(0, 0, 0, 0); // (the same frame again)
        const st = env.H.present(buf, shapes.length, 1, 1, 1);
        const waiting = env.H.isShaderWaiting(); // (drawn without glass whose pipeline is on its way)
        await flushMicrotasks(12);
        done = !waiting && (st === 'presented' || st === 'pending-scope');
      }
      assert.ok(done, 'drawn with its glass');
      return captures.find((c) => c.tid === parent);
    };

    await draw(-1, -2, false);
    assert.deepEqual({ ...(await draw(-1, -2, false)) }, { tid: -2, reblurred: false, damageHit: true });
    assert.deepEqual({ ...(await draw(-3, -4, true)) }, { tid: -4, reblurred: true, damageHit: false });
    assert.ok(preProbeKeys.length > 0 && preProbeKeys[0].hasDup === true && preProbeKeys[0].valDup === null,
      'closeGlassParts must pre-mark duplicate negative tid as null in captureKeys before first probe');
    env.H.stop();
  }
});

test('WebGPU sync bb9374bc: adaptiveDamage localizes settling glass damage and preserves non-settling glass cache', async () => {
  const mock = makeMockGpu();
  const captures = [];
  const blurCalls = [];
  const env = createEnv({
    search: '?INVAR_WEB_BACKEND=webgpu',
    mockGpu: mock,
    hostInstrument: (src) => src.replace('  globalThis.__mbhost = H;', `
      H._glassState = () => ({ adSlots, veil, damageHits, setSettling(v) { adSettling = v; } });
      globalThis.__mbhost = H;`),
    wgpuInstrument: (src) => src
      .replace('                if (!s) {', '                if (!s) { if (typeof window !== "undefined" && window.__blurCalls) window.__blurCalls.push(arr[start * INST + 20] | 0);')
      .replace('                rememberCapture(start, s);', `
                rememberCapture(start, s);
                if (typeof window !== 'undefined' && window.__wgpuCaps) {
                  window.__wgpuCaps.push({
                    start,
                    tid: arr[start * INST + 20] | 0,
                    reblurred,
                    damageHit: curTargetView === origTargetView && damageHits.has(start),
                  });
                }`),
  });
  env.win.__wgpuCaps = captures;
  env.win.__blurCalls = blurCalls;
  env.win.devicePixelRatio = 1;
  env.initialCanvas.width = 128;
  env.initialCanvas.height = 128;
  env.initialCanvas.getBoundingClientRect = () => ({ width: 128, height: 128, left: 0, top: 0 });
  env.H.run('wgpu-sync-bb9374bc', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  await flushMicrotasks(24);

  const mkGlass = (y, tid) => {
    const a = inst(8, y, 48, 16, 5, tid);
    a[7] = -2;
    a[8] = a[9] = a[10] = 1; a[11] = 0.2;
    return a;
  };
  const bg = inst(0, 0, 32, 64, 0);
  bg[8] = 0.2; bg[9] = 0.4; bg[10] = 0.8; bg[11] = 1;
  const over = inst(45, 46, 7, 10, 0);
  over[8] = 1; over[9] = 0; over[10] = 0; over[11] = 1;
  const shapes = [bg, mkGlass(4, -1), mkGlass(44, -2), over];
  const pack = () => {
    const f = new Float64Array(shapes.length * 64);
    for (let i = 0; i < shapes.length; i++) f.set(shapes[i], i * 64);
    return f;
  };

  for (let w = 0; w < 6; w++) {
    env.H.renderDirty(0, 0, -1, -1);
    const st = env.H.present(pack(), shapes.length, 0, 0, 0);
    await flushMicrotasks(12);
    if (st === 'presented' || st === 'pending-scope') break;
  }
  env.H.renderDirty(0, 0, -1, -1);
  env.H.present(pack(), shapes.length, 0, 0, 0);
  await flushMicrotasks(12);

  const gs = env.H._glassState();
  for (const source of ['ad', 'veil']) {
    const slot = source === 'ad' ? gs.adSlots[0] : gs.veil.slots[0];
    const saved = { ...slot };
    Object.assign(slot, source === 'ad' ? { active: true } : { who: 1 }, { cx: 24, cy: 12, hx: 2, hy: 2, settleLeft: 0.09 });
    gs.setSettling(true);
    over[9] = source === 'ad' ? 1 : 0.5;

    captures.length = 0;
    blurCalls.length = 0;
    env.H.renderDirty(45, 46, 7, 10);
    assert.equal(env.H.present(pack(), shapes.length, 0, 0, 0), 'presented');

    const bottomCap = captures.find((c) => c.tid === -2);
    assert.ok(bottomCap, `${source}: bottom glass must be visited in its dirty region`);
    assert.equal(bottomCap.damageHit, true, `${source}: non-settling bottom glass must hit damageHits during adaptiveDamage`);
    assert.equal(bottomCap.reblurred, false, `${source}: non-settling bottom glass must not reblur during adaptiveDamage`);
    assert.equal(blurCalls.includes(-2), false, `${source}: wgpuBlurGlass must not run for non-settling bottom glass`);
    const topCap = captures.find((c) => c.tid === -1);
    assert.ok(topCap, `${source}: settling top glass must be visited via settleBoxes`);
    assert.equal(topCap.damageHit, false, `${source}: settling top glass must not be skipped by damageHits probe`);
    Object.assign(slot, saved);
    gs.setSettling(false);
  }

  bg[8] = 0.9;
  captures.length = 0;
  blurCalls.length = 0;
  env.H.renderDirty(45, 46, 7, 10);
  assert.equal(env.H.present(pack(), shapes.length, 0, 0, 0), 'presented');
  const bottomAfter = captures.find((c) => c.tid === -2);
  assert.equal(bottomAfter.reblurred, true, 'changed backdrop behind bottom glass must reblur');
  assert.ok(blurCalls.includes(-2));
  env.H.stop();
});

test('WebGPU sync d615a697: partial redraw skips distant blur layer, lens, and non-donor glass capture, and renders when intersecting', async () => {
  const mock = makeMockGpu();
  const stats = { blurGlass: [], lensPasses: 0, blurLayerPasses: 0, captures: [], glassSkips: 0, nonBoundsGrabs: [] };
  const env = createEnv({
    search: '?INVAR_WEB_BACKEND=webgpu',
    mockGpu: mock,
    hostInstrument: (src) => src
      .replace('  globalThis.__mbhost = H;', '  H._wgpuWin = () => wgpuWin; globalThis.__mbhost = H;')
      .replace(/function grabOf\([^)]*\) \{/, '$& if (!boundsOnly && typeof window !== "undefined" && window.__d6Stats) window.__d6Stats.nonBoundsGrabs.push(start);'),
    wgpuInstrument: (src) => src
      .replace('            // Pass 1: render children into lensLv[0]', '            if (typeof window !== "undefined" && window.__d6Stats) window.__d6Stats.lensPasses++;\n            // Pass 1: render children into lensLv[0]')
      .replace('                ensureWgpuBlurPy(ww, L.w, L.h, state);', '                if (typeof window !== "undefined" && window.__d6Stats) window.__d6Stats.blurLayerPasses++;\n                ensureWgpuBlurPy(ww, L.w, L.h, state);')
      .replace('            if (cached && cached.end === end && !donorEligTids.has(tid) && outsideCut(cached.m, 2)) {', '            if (cached && cached.end === end && !donorEligTids.has(tid) && outsideCut(cached.m, 2)) {\n              if (typeof window !== "undefined" && window.__d6Stats) window.__d6Stats.glassSkips++;')
      .replace('                  if (wgpuBlurGlass(', '                  if (typeof window !== "undefined" && window.__d6Stats) window.__d6Stats.blurGlass.push(tid);\n                  if (wgpuBlurGlass(')
      .replace('                rememberCapture(start, s);', '                rememberCapture(start, s);\n                if (typeof window !== "undefined" && window.__d6Stats) window.__d6Stats.captures.push(tid);'),
  });
  env.win.__d6Stats = stats;
  env.win.devicePixelRatio = 1;
  env.initialCanvas.width = 800;
  env.initialCanvas.height = 600;
  env.initialCanvas.getBoundingClientRect = () => ({ width: 800, height: 600, left: 0, top: 0 });
  env.H.run('wgpu-sync-d615a697', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  await flushMicrotasks(24);

  const lens = inst(400, 360, 320, 80, 8);
  lens[7] = 6; lens[12] = 1;
  const lensChild = inst(400, 360, 320, 80, 0);
  lensChild[8] = 0.3; lensChild[11] = 1;
  const blurOpen = inst(400, 200, 320, 80, 14);
  blurOpen[7] = 6;
  const blurChild = inst(400, 200, 320, 80, 0);
  blurChild[9] = 0.7; blurChild[11] = 1;
  const blurClose = inst(400, 200, 320, 80, 15);
  blurClose[11] = 1;
  const remoteGlass = inst(490, 500, 100, 36, 6, -1);
  remoteGlass[4] = 12; remoteGlass[6] = 1; remoteGlass[7] = 4; remoteGlass[11] = 0.2; remoteGlass[14] = 0; remoteGlass[15] = 1; remoteGlass[21] = 8;
  const donorEdge = inst(0, 0, 350, 50, 5, -2);
  donorEdge[6] = 1; donorEdge[7] = 4; donorEdge[11] = 0; donorEdge[15] = 1; donorEdge[22] = -1;
  const words = inst(20, 10, 16, 16, 7);
  words[6] = 7; words[14] = words[15] = 16; words[21] = 28; words[22] = 18; words[23] = -(8 * 4096 + 8);
  const nearRect = inst(20, 10, 60, 30, 0);
  nearRect[8] = 0.8; nearRect[11] = 1;
  const rows = [lens, lensChild, blurOpen, blurChild, blurClose, remoteGlass, donorEdge, words, nearRect];
  const buf = new Float64Array(rows.length * 64);
  for (let i = 0; i < rows.length; i++) buf.set(rows[i], i * 64);

  const reset = () => {
    stats.blurGlass.length = 0; stats.lensPasses = 0; stats.blurLayerPasses = 0;
    stats.captures.length = 0; stats.glassSkips = 0; stats.nonBoundsGrabs.length = 0;
  };
  // Cold partial redraw first: verify off-cut blur layer & lens grow blPyW/lensW before any full draw
  const emptyBuf = new Float64Array(0);
  for (let w = 0; w < 6; w++) {
    env.H.renderDirty(0, 0, -1, -1);
    const st = env.H.present(emptyBuf, 0, 1, 1, 1);
    await flushMicrotasks(12);
    if (st === 'presented' || st === 'pending-scope') break;
  }
  // Warm up needed pipelines via full frame, then reset ww.blPy/ww.lensLv to verify cold off-cut growth
  for (let w = 0; w < 8; w++) {
    reset();
    env.H.renderDirty(0, 0, -1, -1);
    const st = env.H.present(buf, rows.length, 1, 1, 1);
    await flushMicrotasks(12);
    if (st === 'presented' || st === 'pending-scope') break;
  }
  assert.equal(stats.lensPasses, 1, 'full frame must render lens');
  assert.equal(stats.blurLayerPasses, 1, 'full frame must render blur layer');
  assert.deepEqual(stats.captures, [-1, -2], 'full frame must capture remote glass and progressive donor');

  const ww = env.H._wgpuWin();
  ww.blPy = null; ww.blPyW = 0; ww.blPyH = 0; ww.blPyCache = null;
  ww.lensLv = null; ww.lensW = 0; ww.lensH = 0;

  // Mutate blurChild so blPyCache cannot mask a missing blur-layer cull; partial redraw far from all three
  reset();
  blurChild[9] = 0.25;
  buf.set(blurChild, 3 * 64);
  nearRect[8] = 0.2;
  buf.set(nearRect, 8 * 64);
  env.H.renderDirty(20, 10, 60, 30);
  assert.equal(env.H.present(buf, rows.length, 1, 1, 1), 'presented');
  assert.equal(stats.lensPasses, 0, 'distant top-level lens must be skipped in partial redraw');
  assert.equal(stats.blurLayerPasses, 0, 'distant top-level blur layer must be skipped even when content changed');
  assert.ok(ww.blPyW >= 320 && ww.lensW >= 320, 'off-cut blur layer and lens must still grow blPyW/lensW');
  assert.equal(stats.glassSkips, 1, 'distant non-donor glass must hit outsideCut skip branch');
  assert.equal(stats.nonBoundsGrabs.includes(5), false, 'skipped distant glass must make 0 non-boundsOnly grabOf calls');
  assert.deepEqual(stats.captures, [-2], 'progressive donor must not be skipped while non-donor remote glass is skipped');
  assert.equal(stats.blurGlass.includes(-1), false, 'distant non-donor glass must run 0 wgpuBlurGlass');

  reset();
  env.H.renderDirty(410, 370, 20, 20);
  assert.equal(env.H.present(buf, rows.length, 1, 1, 1), 'presented');
  assert.equal(stats.lensPasses, 1, 'intersecting lens must render');
  assert.equal(stats.blurLayerPasses, 0);
  assert.equal(stats.captures.includes(-1), false);
  assert.equal(stats.glassSkips, 1, 'only non-donor remote glass (not progressive donor) may hit outsideCut skip');
  assert.ok(stats.nonBoundsGrabs.includes(6), 'distant progressive donor must not be skipped by outsideCut');

  reset();
  blurChild[9] = 0.4;
  buf.set(blurChild, 3 * 64);
  env.H.renderDirty(410, 210, 20, 20);
  assert.equal(env.H.present(buf, rows.length, 1, 1, 1), 'presented');
  assert.equal(stats.blurLayerPasses, 1, 'intersecting blur layer must render');
  assert.equal(stats.lensPasses, 0);

  reset();
  env.H.renderDirty(500, 505, 20, 20);
  assert.equal(env.H.present(buf, rows.length, 1, 1, 1), 'presented');
  assert.ok(stats.captures.includes(-1), 'intersecting glass capture must execute');
  env.H.stop();
});

test('WebGPU sync 5c0d6eee: top-level plain blur layer reuses blPyCache and invalidates on content/size/other-blur/layerRender', async () => {
  const mock = makeMockGpu();
  let blurPasses = 0;
  let compositeDraws = 0;
  const env = createEnv({
    search: '?INVAR_WEB_BACKEND=webgpu',
    mockGpu: mock,
    hostInstrument: (src) => src.replace('  globalThis.__mbhost = H;', `
      H._wgpuWin = () => wgpuWin;
      globalThis.__mbhost = H;`),
    wgpuInstrument: (src) => src
      .replace('                ensureWgpuBlurPy(ww, L.w, L.h, state);', '                if (typeof window !== "undefined") window.__onBlurPass();\n                ensureWgpuBlurPy(ww, L.w, L.h, state);')
      .replace('            const srcView = passthrough ? ww.blTex[depth].view : ww.blPy[k].view;', '            if (typeof window !== "undefined") window.__onCompDraw();\n            const srcView = passthrough ? ww.blTex[depth].view : ww.blPy[k].view;'),
  });
  env.win.__onBlurPass = () => { blurPasses++; };
  env.win.__onCompDraw = () => { compositeDraws++; };
  env.win.devicePixelRatio = 1;
  env.initialCanvas.width = 800;
  env.initialCanvas.height = 600;
  env.initialCanvas.getBoundingClientRect = () => ({ width: 800, height: 600, left: 0, top: 0 });
  env.H.run('wgpu-sync-5c0d6eee', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  await flushMicrotasks(24);

  const open = inst(150, 150, 30, 30, 14);
  open[7] = 36;
  const shadow = inst(150, 150, 30, 30, 2);
  shadow[7] = 4; shadow[11] = 0.5;
  const fill = inst(150, 150, 30, 30, 0);
  fill[8] = 0.2; fill[9] = 0.6; fill[10] = 0.9; fill[11] = 1;
  const close = inst(0, 0, 0, 0, 15);
  close[11] = 1;
  const button = inst(160, 160, 24, 12, 0);
  button[8] = 0.5; button[11] = 0.6;

  const draw = async (rows, dirty = null) => {
    const f = new Float64Array(rows.length * 64);
    for (let i = 0; i < rows.length; i++) f.set(rows[i], i * 64);
    for (let w = 0; w < 6; w++) {
      blurPasses = 0;
      compositeDraws = 0;
      if (dirty) {
        for (const [x, y, rw, rh] of dirty) env.H.renderDirty(x, y, rw, rh);
      } else {
        env.H.renderDirty(0, 0, -1, -1);
      }
      const st = env.H.present(f, rows.length, 1, 1, 1);
      await flushMicrotasks(12);
      if (st === 'presented' || st === 'pending-scope') return { blurPasses, compositeDraws };
    }
    throw new Error('frame did not present');
  };

  const r1 = await draw([open, shadow, fill, close, button]);
  assert.equal(r1.blurPasses, 1, 'cold plain blur layer must run blur pass');
  assert.equal(r1.compositeDraws, 1);
  assert.ok(env.H._wgpuWin().blPyCache !== null, 'cold plain blur layer must populate blPyCache');

  button[8] = 0.9;
  const r2 = await draw([open, shadow, fill, close, button]);
  assert.equal(r2.blurPasses, 0, 'unchanged plain blur layer must hit blPyCache');
  assert.equal(r2.compositeDraws, 1, 'cached blur layer must still composite');

  close[11] = 0.5; close[16] = 155; close[42] = 200;
  const r3 = await draw([open, shadow, fill, close, button]);
  assert.equal(r3.blurPasses, 0, 'closing marker changes must still reuse blPyCache');
  assert.equal(r3.compositeDraws, 1);
  close[11] = 1; close[16] = 0; close[42] = 0;

  fill[8] = 0.7;
  const r4 = await draw([open, shadow, fill, close, button]);
  assert.equal(r4.blurPasses, 1, 'child content change must invalidate blPyCache');

  open[2] = 36;
  const r5 = await draw([open, shadow, fill, close, button]);
  assert.equal(r5.blurPasses, 1, 'layer size change must invalidate blPyCache');
  open[2] = 30;
  await draw([open, shadow, fill, close, button]);

  const open2 = inst(400, 150, 30, 30, 14);
  open2[7] = 12;
  const fill2 = inst(400, 150, 30, 30, 0);
  fill2[8] = 0.4; fill2[11] = 1;
  const r6 = await draw([open, shadow, fill, close, open2, fill2, close]);
  assert.equal(r6.blurPasses, 1, 'first layer hits cache, second layer overwrites blPy');
  const r7 = await draw([open, shadow, fill, close, button]);
  assert.equal(r7.blurPasses, 1, 'first layer must reblur after second layer overwrote blPy');

  const offBuf = new Float64Array(3 * 64);
  offBuf.set(open2, 0); offBuf.set(fill2, 64); offBuf.set(close, 128);
  assert.equal(env.H.layerRender(77, 800, 600, 1, offBuf, 3), 1);
  assert.equal(env.H._wgpuWin().blPyCache, null, 'layerRender writing blPy must clear main blPyCache without caching offscreen blur');
  const r8 = await draw([open, shadow, fill, close, button]);
  assert.equal(r8.blurPasses, 1, 'main window must reblur after layerRender wrote blPy');
  env.H.stop();
});

test('WebGPU ABI 4 bidirectional mismatch: ABI 4 host + ABI 3 module and ABI 3 host + ABI 4 module both fall back cleanly', async () => {
  // 1. ABI 4 host + ABI 3 module
  {
    const mock = makeMockGpu();
    const env = createEnv({
      search: '?INVAR_WEB_BACKEND=webgpu',
      mockGpu: mock,
      wgpuInstrument: (src) => src.replace('const WGPU_MODULE_ABI = 4;', 'const WGPU_MODULE_ABI = 3;'),
    });
    let frames = 0;
    env.H.run('abi-4-host-3-mod', () => { frames++; drawOneRect(env.H); }, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    await flushMicrotasks(12);
    assert.equal(ready.backend, 'webgl2');
    assert.equal(ready.fallbackReason, 'wgpu-module-abi-mismatch');
    assert.ok(env.rafs.length >= 1);
    env.rafs.shift()(16);
    assert.equal(frames, 1);
    env.H.stop();
  }
  // 2. ABI 3 host + ABI 4 module
  {
    const mock = makeMockGpu();
    const env = createEnv({
      search: '?INVAR_WEB_BACKEND=webgpu',
      mockGpu: mock,
      hostInstrument: (src) => src.replace('const WGPU_MODULE_ABI = 4;', 'const WGPU_MODULE_ABI = 3;'),
    });
    let frames = 0;
    env.H.run('abi-3-host-4-mod', () => { frames++; drawOneRect(env.H); }, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    await flushMicrotasks(12);
    assert.equal(ready.backend, 'webgl2');
    assert.equal(ready.fallbackReason, 'wgpu-module-abi-mismatch');
    assert.ok(env.rafs.length >= 1);
    env.rafs.shift()(16);
    assert.equal(frames, 1);
    env.H.stop();
  }
});

test('WebGPU unstableUnder: glass over ready image and offscreen layer caches with contentKey, pending mipmap does not cache', async () => {
  const mock = makeMockGpu();
  const captures = [];
  const env = createEnv({
    search: '?INVAR_WEB_BACKEND=webgpu',
    mockGpu: mock,
    hostInstrument: (src) => src.replace('  globalThis.__mbhost = H;', `
      H._tex = {
        putReadyImage(id) {
          const tex = { destroy() {}, createView() { return {}; } };
          images.set(id, { tex: null, wgpuTex: tex, wgpuView: {}, wgpuView0: {}, w: 64, h: 64, mips: 1 });
          return tex;
        },
        markPendingMip(tex) { wgpuState.pendingMipTex.add(tex); },
        clearPendingMip(tex) { wgpuState.pendingMipTex.delete(tex); },
        adKeys() { return adSlots.filter(s => s.active).map(s => s.lastKey); },
      };
      globalThis.__mbhost = H;`),
    wgpuInstrument: (src) => src.replace('                rememberCapture(start, s);', `
                rememberCapture(start, s);
                if (typeof window !== 'undefined' && window.__uCaps) {
                  window.__uCaps.push({ tid: arr[start * INST + 20] | 0, reblurred, valid: s.valid });
                }`),
  });
  env.win.__uCaps = captures;
  env.win.devicePixelRatio = 1;
  env.initialCanvas.width = 320;
  env.initialCanvas.height = 200;
  env.initialCanvas.getBoundingClientRect = () => ({ width: 320, height: 200, left: 0, top: 0 });
  env.H.run('wgpu-unstable-under', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  await flushMicrotasks(24);

  const imgTex = env.H._tex.putReadyImage(1);
  const layerRect = inst(0, 0, 64, 64, 0);
  layerRect[8] = 0.4; layerRect[11] = 1;
  assert.equal(env.H.layerRender(5, 64, 64, 1, new Float64Array(layerRect), 1), 1);

  const imgInst = inst(10, 20, 80, 60, 4, 1);
  imgInst[11] = 1;
  const layerInst = inst(120, 20, 80, 60, 4, 12582912 + 5); // LAYER_TEX + 5
  layerInst[11] = 1;
  const g1 = inst(10, 20, 80, 60, 6, -1);
  g1[4] = 12; g1[6] = 1; g1[7] = 6; g1[8] = g1[9] = g1[10] = 0.99; g1[11] = 0.35; g1[13] = 8; g1[14] = -1; g1[15] = 1; g1[21] = 6;
  const g2 = inst(120, 20, 80, 60, 6, -2);
  g2[4] = 12; g2[6] = 1; g2[7] = 6; g2[8] = g2[9] = g2[10] = 0.99; g2[11] = 0.35; g2[13] = 8; g2[14] = -1; g2[15] = 1; g2[21] = 6;
  const rows = [imgInst, layerInst, g1, g2];
  const buf = new Float64Array(rows.length * 64);
  for (let i = 0; i < rows.length; i++) buf.set(rows[i], i * 64);

  const draw = async () => {
    for (let w = 0; w < 6; w++) {
      captures.length = 0;
      env.H.renderDirty(0, 0, -1, -1);
      const st = env.H.present(buf, rows.length, 0.1, 0.1, 0.1);
      const waiting = env.H.isShaderWaiting(); // (drawn without glass whose pipeline is on its way)
      await flushMicrotasks(12);
      if (!waiting && (st === 'presented' || st === 'pending-scope')) return captures.map((c) => ({ ...c }));
    }
    throw new Error('did not present');
  };

  const f1 = await draw();
  assert.deepEqual(f1, [{ tid: -1, reblurred: true, valid: true }, { tid: -2, reblurred: true, valid: true }],
    'WebGPU glass over ready image and layer must cache (valid=true)');
  assert.ok(env.H._tex.adKeys().every((k) => Array.isArray(k)), 'both glass slots must carry non-null contentKey');

  const f2 = await draw();
  assert.deepEqual(f2, [{ tid: -1, reblurred: false, valid: true }, { tid: -2, reblurred: false, valid: true }],
    'second frame must hit WebGPU glass cache over both image and offscreen layer');

  // Pending mipmap on image must prevent caching glass over it
  env.H._tex.markPendingMip(imgTex);
  const f3 = await draw();
  assert.equal(f3[0].reblurred, true, 'pending mipmap image must miss cache');
  assert.equal(f3[0].valid, false, 'pending mipmap image must not pin glass slot valid');
  assert.equal(f3[1].reblurred, false, 'unrelated layer glass must stay cached');
  env.H._tex.clearPendingMip(imgTex);
  env.H.stop();
});

test('WebGPU state.grew retry: degrades partial redraw to whole frame, clears damageBounds, and rolls back ad state', async () => {
  const mock = makeMockGpu();
  const attempts = [];
  const env = createEnv({
    search: '?INVAR_WEB_BACKEND=webgpu',
    mockGpu: mock,
    hostInstrument: (src) => src.replace('  globalThis.__mbhost = H;', `
      H._grewState = () => ({
        adCur: wgpuWin ? wgpuWin.adCur : -1,
        adSlots: adSlots.filter(s => s.active).map(s => ({ settleLeft: s.settleLeft, updatedSerial: s.updatedSerial })),
        damageBoundsSize: damageBounds.size,
      });
      globalThis.__mbhost = H;`),
    wgpuInstrument: (src) => src
      .replace('          const encRes = encodeFramePasses(', `          if (typeof window !== 'undefined' && window.__grewLog) {
            window.__grewLog.push({ attempt, whole: effectiveParts === null, dbSize: damageBounds.size, adCurBefore: curWin.adCur || 0 });
          }
          const encRes = encodeFramePasses(`)
      .replace('          if (state.grew) {\n            slotsInvalidate();\n            curWin.blPyCache = null;', `          if (attempt === 0 && typeof window !== 'undefined' && window.__forceGrowOnce) {
            window.__forceGrowOnce = false;
            state.grew = true;
          }
          if (state.grew) {
            slotsInvalidate();
            curWin.blPyCache = null;`),
  });
  env.win.__grewLog = attempts;
  env.win.devicePixelRatio = 1;
  env.initialCanvas.width = 200;
  env.initialCanvas.height = 160;
  env.initialCanvas.getBoundingClientRect = () => ({ width: 200, height: 160, left: 0, top: 0 });
  env.H.run('wgpu-state-grew-rollback', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  await flushMicrotasks(24);

  const bg = inst(0, 0, 200, 160, 0);
  bg[8] = 0.2; bg[9] = 0.2; bg[10] = 0.2; bg[11] = 1;
  const g = inst(20, 20, 80, 50, 6, -1);
  g[4] = 12; g[6] = 1; g[7] = 6; g[8] = g[9] = g[10] = 0.99; g[11] = 0.35; g[13] = 8; g[14] = -1; g[15] = 1; g[21] = 6;
  const pack = () => {
    const f = new Float64Array(2 * 64);
    f.set(bg, 0); f.set(g, 64);
    return f;
  };
  let done = false;
  for (let w = 0; w < 6 && !done; w++) {
    env.H.renderDirty(0, 0, -1, -1);
    const st = env.H.present(pack(), 2, 0.2, 0.2, 0.2);
    const waiting = env.H.isShaderWaiting(); // (drawn without glass whose pipeline is on its way)
    await flushMicrotasks(12);
    done = !waiting && (st === 'presented' || st === 'pending-scope');
  }
  assert.ok(done, 'drawn with its glass');

  // Trigger a partial redraw with changed backdrop + forced state.grew on attempt 0
  bg[8] = 0.85;
  const before = env.H._grewState();
  attempts.length = 0;
  env.win.__forceGrowOnce = true;
  env.H.renderDirty(20, 20, 40, 40);
  assert.equal(env.H.present(pack(), 2, 0.2, 0.2, 0.2), 'presented');

  assert.equal(attempts.length, 2, 'must retry once after state.grew');
  assert.equal(attempts[0].whole, false, 'attempt 0 started as partial redraw');
  assert.equal(attempts[1].whole, true, 'attempt 1 must degrade to whole-frame redraw');
  assert.equal(attempts[1].dbSize, 0, 'damageBounds must be cleared before attempt 1');
  assert.equal(attempts[1].adCurBefore, before.adCur, 'adCur must be rolled back before attempt 1');
  const after = env.H._grewState();
  assert.equal(after.adCur, 1 - before.adCur, 'final adCur must advance exactly once, not twice');
  assert.equal(after.adSlots[0].settleLeft, 0.42, 'settling timer must reflect clean single retry');

  // Two settled adaptive glass slots: remove the second, dirty only the second, and force state.grew ->
  // whole-frame degradation must pass submittedWhole=true to adFinalizeFrame and retire the removed slot.
  const g2 = inst(110, 20, 70, 50, 6, -2);
  g2[4] = 12; g2[6] = 1; g2[7] = 6; g2[8] = g2[9] = g2[10] = 0.99; g2[11] = 0.35; g2[13] = 8; g2[14] = -1; g2[15] = 1; g2[21] = 6;
  const packTwo = () => {
    const f = new Float64Array(3 * 64);
    f.set(bg, 0); f.set(g, 64); f.set(g2, 128);
    return f;
  };
  env.H.renderDirty(0, 0, -1, -1);
  assert.equal(env.H.present(packTwo(), 3, 0.2, 0.2, 0.2), 'presented');
  assert.equal(env.H._grewState().adSlots.length, 2, 'both adaptive glass slots must be active');
  env.win.__forceGrowOnce = true;
  env.H.renderDirty(110, 20, 70, 50);
  assert.equal(env.H.present(pack(), 2, 0.2, 0.2, 0.2), 'presented');
  assert.equal(env.H._grewState().adSlots.length, 1, 'state.grew whole-frame retry must retire removed adSlot via submittedWhole');
  env.H.stop();
});

test('WebGPU off-cut lens drewMissing aligns with normal lens path (ignores kind=9, flags missing id > LAYER_TEX)', async () => {
  const mock = makeMockGpu();
  let lensSkips = 0;
  const env = createEnv({
    search: '?INVAR_WEB_BACKEND=webgpu',
    mockGpu: mock,
    hostInstrument: (src) => src.replace('  globalThis.__mbhost = H;', '  H._cvOk = () => !!(wgpuWin && wgpuWin.cvOk); globalThis.__mbhost = H;'),
    wgpuInstrument: (src) => src.replace('            if (cutPt && !bstack.length && !boxHits(cutBox || (cutBox = frameBoxes(frameIndex(n))), start, cutPt)) {', `            if (cutPt && !bstack.length && !boxHits(cutBox || (cutBox = frameBoxes(frameIndex(n))), start, cutPt)) {
              if (typeof window !== 'undefined') window.__onLensSkip();`),
  });
  env.win.__onLensSkip = () => { lensSkips++; };
  env.win.devicePixelRatio = 1;
  env.initialCanvas.width = 800;
  env.initialCanvas.height = 600;
  env.initialCanvas.getBoundingClientRect = () => ({ width: 800, height: 600, left: 0, top: 0 });
  env.H.run('wgpu-lens-drew-missing', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  await flushMicrotasks(24);

  const presentBuf = async (rows, dirty) => {
    const f = new Float64Array(rows.length * 64);
    for (let i = 0; i < rows.length; i++) f.set(rows[i], i * 64);
    for (let w = 0; w < 6; w++) {
      if (dirty) env.H.renderDirty(...dirty);
      else env.H.renderDirty(0, 0, -1, -1);
      const st = env.H.present(f, rows.length, 1, 1, 1);
      await flushMicrotasks(12);
      if (st === 'presented' || st === 'pending-scope') return;
    }
    throw new Error('did not present');
  };

  // Warm up kind=8 + kind=4 (with a real ready offscreen layer) so subsequent partial draws never defer to whole-frame
  assert.equal(env.H.layerRender(76, 64, 64, 1, new Float64Array(inst(0, 0, 64, 64, 0)), 1), 1);
  const warmLens = inst(400, 360, 120, 60, 8);
  warmLens[7] = 4; warmLens[12] = 1;
  const warmChild = inst(400, 360, 120, 60, 4, 12582912 + 76);
  warmChild[11] = 1;
  await presentBuf([warmLens, warmChild], null);
  assert.equal(env.H._cvOk(), true);

  // Off-cut lens containing kind=9 hole with tid=1 (not an image) must hit off-cut skip and NOT set drewMissing
  lensSkips = 0;
  const holeChild = inst(400, 360, 120, 60, 9, 1);
  holeChild[11] = 1;
  await presentBuf([warmLens, holeChild], [10, 10, 40, 40]);
  assert.equal(lensSkips, 1, 'off-cut lens with kind=9 hole child must take off-cut skip path');
  assert.equal(env.H._cvOk(), true, 'off-cut lens with kind=9 hole child must not set drewMissing');

  // Off-cut lens containing kind=4 with missing offscreen layer (tid = LAYER_TEX + 99) MUST hit off-cut skip and set drewMissing
  lensSkips = 0;
  const missingLayerChild = inst(400, 360, 120, 60, 4, 12582912 + 99);
  missingLayerChild[11] = 1;
  await presentBuf([warmLens, missingLayerChild], [10, 10, 40, 40]);
  assert.equal(lensSkips, 1, 'off-cut lens with missing layer must take off-cut skip path');
  assert.equal(env.H._cvOk(), false, 'off-cut lens with missing id > LAYER_TEX must set drewMissing');
  env.H.stop();
});

test('WebGPU offscreen layerRender and main window glass slots stay isolated at identical size and black clear', async () => {
  const mock = makeMockGpu();
  const captures = [];
  const env = createEnv({
    search: '?INVAR_WEB_BACKEND=webgpu',
    mockGpu: mock,
    wgpuInstrument: (src) => src.replace('                rememberCapture(start, s);', `
                rememberCapture(start, s);
                if (typeof window !== 'undefined' && window.__isoCaps) {
                  window.__isoCaps.push({ allowBlurPyCache, clearAlpha, reblurred });
                }`),
  });
  env.win.__isoCaps = captures;
  env.win.devicePixelRatio = 1;
  env.initialCanvas.width = 200;
  env.initialCanvas.height = 160;
  env.initialCanvas.getBoundingClientRect = () => ({ width: 200, height: 160, left: 0, top: 0 });
  env.H.run('wgpu-layer-glass-iso', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  await flushMicrotasks(24);

  const g = inst(20, 20, 80, 50, 6, -1);
  g[4] = 12; g[6] = 1; g[7] = 6; g[8] = g[9] = g[10] = 0.99; g[11] = 0.35; g[13] = 8; g[14] = -1; g[15] = 1; g[21] = 6;
  const buf = new Float64Array(g);

  // Warm up glass pipelines on main window with a different clear color first
  for (let w = 0; w < 6; w++) {
    env.H.renderDirty(0, 0, -1, -1);
    const st = env.H.present(buf, 1, 0.5, 0.5, 0.5);
    await flushMicrotasks(12);
    if (st === 'presented' || st === 'pending-scope') break;
  }

  // Render transparent offscreen layer at 200x160 @ 1x (r=0, g=0, b=0, clearAlpha=0)
  captures.length = 0;
  assert.equal(env.H.layerRender(88, 200, 160, 1, buf, 1), 1);
  assert.equal(captures.length, 1);
  assert.equal(captures[0].clearAlpha, 0);
  assert.equal(captures[0].reblurred, true);

  // Now render main window at exact same 200x160 @ 1x with black clear (r=0, g=0, b=0, clearAlpha=1)
  captures.length = 0;
  env.H.renderDirty(0, 0, -1, -1);
  assert.equal(env.H.present(buf, 1, 0, 0, 0), 'presented');
  assert.equal(captures.length, 1);
  assert.equal(captures[0].clearAlpha, 1);
  assert.equal(captures[0].reblurred, true, 'main window must not reuse transparent offscreen layerRender glass slot');
  env.H.stop();
});

test('WebGPU solidBundle fast-path submit throw falls back cleanly to WebGL2 without ReferenceError', async () => {
  const mock = makeMockGpu();
  let throwOnSubmit = false;
  let executeBundlesCalls = 0;
  const origReq = mock.gpu.requestAdapter.bind(mock.gpu);
  mock.gpu.requestAdapter = async (...a) => {
    const ad = await origReq(...a);
    const origDev = ad.requestDevice.bind(ad);
    ad.requestDevice = async (...da) => {
      const dev = await origDev(...da);
      const origEnc = dev.createCommandEncoder.bind(dev);
      dev.createCommandEncoder = () => {
        const enc = origEnc();
        const origBrp = enc.beginRenderPass.bind(enc);
        enc.beginRenderPass = (desc) => {
          const pass = origBrp(desc);
          const origEx = pass.executeBundles.bind(pass);
          pass.executeBundles = (bs) => { executeBundlesCalls++; return origEx(bs); };
          return pass;
        };
        return enc;
      };
      const origSubmit = dev.queue.submit.bind(dev.queue);
      dev.queue.submit = (cbs) => {
        if (throwOnSubmit) throw new Error('injected solidBundle submit error');
        return origSubmit(cbs);
      };
      return dev;
    };
    return ad;
  };
  const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: mock, probeScan: true });
  const timers = new Map();
  let nextTid = 1;
  env.win.setTimeout = (fn) => { const id = nextTid++; timers.set(id, fn); return id; };
  env.win.clearTimeout = (id) => { timers.delete(id); };
  env.win.devicePixelRatio = 1;
  env.initialCanvas.width = 400;
  env.initialCanvas.height = 300;
  env.initialCanvas.getBoundingClientRect = () => ({ width: 400, height: 300, left: 0, top: 0 });
  env.H.run('wgpu-solidbundle-submit-throw', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  await flushMicrotasks(24);

  const buf = new Float32Array(8 * 64);
  for (let i = 0; i < 8; i++) {
    const r = inst(i * 40, 20, 30, 30, 0, 0);
    r[8] = 0.2; r[9] = 0.5; r[10] = 0.8; r[11] = 1;
    buf.set(r, i * 64);
  }
  for (let w = 0; w < 4; w++) { env.H.present(buf, 8, 0.1, 0.1, 0.1); await flushMicrotasks(16); }
  for (let step = 0; step < 32 && timers.size > 0; step++) {
    const batch = [...timers.entries()];
    timers.clear();
    for (const [, fn] of batch) fn();
    await flushMicrotasks(24);
  }
  for (let w = 0; w < 2; w++) { env.H.present(buf, 8, 0.1, 0.1, 0.1); await flushMicrotasks(16); }

  const exBefore = executeBundlesCalls;
  const psBefore = env.scanCounts.prescan;
  throwOnSubmit = true;
  buf[8] = 0.9;
  const res = env.H.present(buf, 8, 0.1, 0.1, 0.1);
  assert.equal(executeBundlesCalls, exBefore + 1, 'must enter zero-rescan solidBundle fast path');
  assert.equal(env.scanCounts.prescan, psBefore, 'must not fall through to prescan before throw');
  assert.equal(res, 'fallback');
  assert.equal(env.H.backendKind(), 'webgl2');
  assert.equal(env.H.backendInfo().fallbackReason, 'wgpu-present-error');
  env.H.stop();
});

test('Desktop default WebGPU + mobile auto-fallback + software fallback adapter rejection', async () => {
  const unhandled = [];
  const onUnhandled = (reason) => unhandled.push(reason);
  process.on('unhandledRejection', onUnhandled);
  try {
    // 1. Desktop default (no param & ?INVAR_WEB_BACKEND=auto) with mock navigator.gpu -> eager preprobe + webgpu
    for (const search of ['', '?INVAR_WEB_BACKEND=auto']) {
      const gpu = makeMockGpu();
      const env = createEnv({ search, mockGpu: gpu });
      assert.equal(env.scriptRequests.length, 1, `desktop search="${search}" must eagerly request host_webgpu.js`);
      assert.ok(gpu.requestAdapterCalls >= 1, `desktop search="${search}" must eagerly probe requestAdapter`);
      let frames = 0;
      env.H.run('desktop-default', () => { frames++; drawOneRect(env.H); }, () => {}, () => {}, () => {}, () => {});
      const ready = await env.H.ready;
      await flushMicrotasks(12);
      assert.deepEqual({ ...ready }, { backend: 'webgpu', fallbackReason: null });
      assert.equal(env.H.backendKind(), 'webgpu');
      assert.equal(env.H.backendInfo().requested, 'webgpu');
      assert.equal(env.H.backendInfo().fallbackReason, null);
      while (env.rafs.length > 0) env.rafs.shift()(16);
      assert.ok(frames >= 1);
      env.H.stop();
    }

    // 2. Desktop default without navigator.gpu -> synchronous WebGL2 fast path, wgpu-unsupported, 0 host_webgpu.js requests
    {
      const env = createEnv({ search: '', mockGpu: null });
      assert.equal(env.scriptRequests.length, 0);
      let frames = 0;
      env.H.run('desktop-no-gpu', () => { frames++; drawOneRect(env.H); }, () => {}, () => {}, () => {}, () => {});
      assert.equal(env.H.backendKind(), 'webgl2', 'no-gpu desktop fallback must be synchronous');
      assert.equal(env.H.backendInfo().requested, 'webgpu');
      assert.equal(env.H.backendInfo().fallbackReason, 'wgpu-unsupported');
      assert.equal(env.scriptRequests.length, 0, 'no-gpu desktop must make 0 host_webgpu.js requests');
      const ready = await env.H.ready;
      assert.deepEqual({ ...ready }, { backend: 'webgl2', fallbackReason: 'wgpu-unsupported' });
      await flushMicrotasks(8);
      while (env.rafs.length > 0) env.rafs.shift()(16);
      assert.ok(frames >= 1);
      env.H.stop();
    }

    // 3. Desktop default failure modes -> lossless WebGL2 fallback, 0 unhandled rejections
    const failureCases = [
      { label: 'companion-404', opts: { companionMode: '404' }, gpuOpts: {}, expectedReason: 'wgpu-module-load-error' },
      { label: 'companion-no-register', opts: { companionMode: 'no-register' }, gpuOpts: {}, expectedReason: 'wgpu-module-load-error' },
      { label: 'null-adapter', opts: {}, gpuOpts: { adapterResult: 'null' }, expectedReason: 'wgpu-no-adapter' },
      { label: 'fallback-adapter-prop', opts: {}, gpuOpts: { isFallbackAdapter: true }, expectedReason: 'wgpu-fallback-adapter' },
      { label: 'fallback-adapter-info', opts: {}, gpuOpts: { infoIsFallbackAdapter: true }, expectedReason: 'wgpu-fallback-adapter' },
      { label: 'device-reject', opts: {}, gpuOpts: { deviceResult: 'reject' }, expectedReason: 'wgpu-device-error' },
    ];
    for (const fc of failureCases) {
      const gpu = makeMockGpu(fc.gpuOpts);
      const env = createEnv({ search: '', mockGpu: gpu, ...fc.opts });
      let frames = 0;
      env.H.run(`desktop-fail-${fc.label}`, () => { frames++; drawOneRect(env.H); }, () => {}, () => {}, () => {}, () => {});
      const ready = await env.H.ready;
      await flushMicrotasks(12);
      assert.equal(ready.backend, 'webgl2', `${fc.label} must fall back to webgl2`);
      assert.equal(ready.fallbackReason, fc.expectedReason, `${fc.label} fallbackReason`);
      assert.equal(env.H.backendKind(), 'webgl2');
      assert.equal(env.H.backendInfo().requested, 'webgpu');
      while (env.rafs.length > 0) env.rafs.shift()(16);
      assert.ok(frames >= 1, `${fc.label} must render on WebGL2`);
      env.H.stop();
    }

    // 3b. Desktop default runtime device.lost -> lossless WebGL2 fallback
    {
      const gpu = makeMockGpu();
      const env = createEnv({ search: '', mockGpu: gpu });
      let frames = 0;
      env.H.run('desktop-runtime-lost', () => { frames++; drawOneRect(env.H); }, () => {}, () => {}, () => {}, () => {});
      await env.H.ready;
      await flushMicrotasks(12);
      assert.equal(env.H.backendKind(), 'webgpu');
      while (env.rafs.length > 0) env.rafs.shift()(16);
      const framesBeforeLost = frames;
      assert.ok(framesBeforeLost >= 1, 'must render at least 1 frame on WebGPU before device.lost');
      gpu.triggerLost('unknown');
      await flushMicrotasks(12);
      assert.equal(env.H.backendKind(), 'webgl2');
      assert.equal(env.H.backendInfo().fallbackReason, 'wgpu-device-lost:unknown');
      while (env.rafs.length > 0) env.rafs.shift()(16);
      assert.ok(frames > framesBeforeLost, 'must render a new frame on WebGL2 after runtime device.lost');
      env.H.stop();
    }

    // 4. Mobile default (iPhone, Android, iPadOS desktop mode, userAgentData.mobile) ->
    //    synchronous WebGL2, wgpu-mobile-fallback, 0 navigator.gpu accesses, 0 host_webgpu.js requests,
    //    isShaderWaiting() === false, inputReady not blocked
    const mobileProfiles = [
      {
        label: 'iphone-ua',
        navigatorExtra: {
          platform: 'iPhone',
          userAgent: 'Mozilla/5.0 (iPhone; CPU iPhone OS 18_2 like Mac OS X) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/18.2 Mobile/15E148 Safari/604.1',
          maxTouchPoints: 5,
        },
      },
      {
        label: 'android-ua',
        navigatorExtra: {
          platform: 'Linux armv81',
          userAgent: 'Mozilla/5.0 (Linux; Android 15; Pixel 9) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/135.0.0.0 Mobile Safari/537.36',
          maxTouchPoints: 5,
        },
      },
      {
        label: 'ipados-desktop-mode',
        navigatorExtra: {
          platform: 'MacIntel',
          userAgent: 'Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/18.2 Safari/605.1.15',
          maxTouchPoints: 5,
        },
      },
      {
        label: 'ua-data-mobile',
        navigatorExtra: {
          platform: 'Win32',
          userAgent: 'Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36',
          userAgentData: { mobile: true, platform: 'Windows' },
          maxTouchPoints: 0,
        },
      },
      {
        label: 'nav-platform-not-shadowed',
        navigatorExtra: {
          platform: 'iPhone',
          userAgent: 'Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/605.1.15',
          userAgentData: { mobile: false, platform: 'macOS' },
          maxTouchPoints: 0,
        },
      },
      {
        label: 'android-desktop-arm-linux',
        navigatorExtra: {
          platform: 'Linux aarch64',
          userAgent: 'Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/135.0.0.0 Safari/537.36',
          maxTouchPoints: 5,
        },
      },
    ];
    for (const prof of mobileProfiles) {
      for (const search of ['', '?INVAR_WEB_BACKEND=auto']) {
        const gpu = makeMockGpu();
        const env = createEnv({ search, mockGpu: gpu, trackGpuAccess: true, navigatorExtra: prof.navigatorExtra });
        assert.equal(env.H.isShaderWaiting(), false, `${prof.label} (${search}): pre-run isShaderWaiting must be false`);
        assert.equal(env.getGpuAccessCount(), 0, `${prof.label} (${search}): 0 navigator.gpu accesses on script load`);
        assert.equal(env.scriptRequests.length, 0, `${prof.label} (${search}): 0 host_webgpu.js requests on script load`);
        let frames = 0;
        let pointerCalls = 0;
        let firstPresentedCount = 0;
        env.H.addOnFirstPresented(() => { firstPresentedCount++; });
        env.H.run(`mobile-${prof.label}`, () => { frames++; drawOneRect(env.H); }, () => { pointerCalls++; }, () => {}, () => {}, () => {});
        assert.equal(env.H.backendKind(), 'webgl2', `${prof.label} (${search}): synchronous webgl2`);
        assert.equal(env.H.backendInfo().requested, 'webgpu');
        assert.equal(env.H.backendInfo().fallbackReason, 'wgpu-mobile-fallback');
        assert.equal(env.H.isShaderWaiting(), false, `${prof.label} (${search}): post-run isShaderWaiting must be false`);
        assert.equal(env.getGpuAccessCount(), 0, `${prof.label} (${search}): 0 navigator.gpu accesses after H.run`);
        assert.equal(gpu.requestAdapterCalls, 0, `${prof.label} (${search}): 0 requestAdapter calls`);
        assert.equal(env.scriptRequests.length, 0, `${prof.label} (${search}): 0 host_webgpu.js requests`);
        const ready = await env.H.ready;
        assert.deepEqual({ ...ready }, { backend: 'webgl2', fallbackReason: 'wgpu-mobile-fallback' });
        await flushMicrotasks(8);
        while (env.rafs.length > 0) env.rafs.shift()(16);
        assert.ok(frames >= 1);
        assert.equal(firstPresentedCount, 1, `${prof.label} (${search}): firstPresented fired`);
        env.currentCanvas().dispatch('pointerdown', {
          pointerId: 1, pointerType: 'touch', clientX: 20, clientY: 20, button: 0, buttons: 1,
          preventDefault() {},
        });
        assert.ok(pointerCalls >= 1, `${prof.label} (${search}): pointer input must not be blocked on mobile fallback`);
        env.H.stop();
      }
      // Also verify H.renderInitAsync() on mobile respects auto-fallback
      const gpu2 = makeMockGpu();
      const env2 = createEnv({ search: '', mockGpu: gpu2, trackGpuAccess: true, navigatorExtra: prof.navigatorExtra });
      const res = await env2.H.renderInitAsync(160, 120, 1);
      assert.deepEqual({ ...res }, { backend: 'webgl2', fallbackReason: 'wgpu-mobile-fallback' });
      assert.equal(env2.getGpuAccessCount(), 0);
      assert.equal(gpu2.requestAdapterCalls, 0);
      assert.equal(env2.scriptRequests.length, 0);
      env2.H.stop();
    }

    // 5. Mobile explicit ?INVAR_WEB_BACKEND=webgpu -> overrides mobile auto-fallback and activates WebGPU
    {
      const gpu = makeMockGpu();
      const env = createEnv({
        search: '?INVAR_WEB_BACKEND=webgpu',
        mockGpu: gpu,
        navigatorExtra: {
          platform: 'iPhone',
          userAgent: 'Mozilla/5.0 (iPhone; CPU iPhone OS 18_2 like Mac OS X) AppleWebKit/605.1.15',
          maxTouchPoints: 5,
        },
      });
      assert.equal(env.scriptRequests.length, 1, 'explicit webgpu on mobile must load host_webgpu.js');
      assert.ok(gpu.requestAdapterCalls >= 1);
      env.H.run('mobile-explicit-wgpu', () => drawOneRect(env.H), () => {}, () => {}, () => {}, () => {});
      const ready = await env.H.ready;
      await flushMicrotasks(12);
      assert.deepEqual({ ...ready }, { backend: 'webgpu', fallbackReason: null });
      assert.equal(env.H.backendKind(), 'webgpu');
      assert.equal(env.H.backendInfo().requested, 'webgpu');
      env.H.stop();
    }

    // 6. Desktop explicit ?INVAR_WEB_BACKEND=webgl2 -> synchronous webgl2, fallbackReason === null, 0 gpu touches, 0 host_webgpu.js
    {
      const gpu = makeMockGpu();
      const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgl2', mockGpu: gpu, trackGpuAccess: true });
      assert.equal(env.getGpuAccessCount(), 0);
      assert.equal(env.scriptRequests.length, 0);
      env.H.run('desktop-explicit-gl', () => drawOneRect(env.H), () => {}, () => {}, () => {}, () => {});
      assert.equal(env.H.backendKind(), 'webgl2');
      assert.equal(env.H.backendInfo().requested, 'webgl2');
      assert.equal(env.H.backendInfo().fallbackReason, null);
      assert.equal(env.getGpuAccessCount(), 0);
      assert.equal(gpu.requestAdapterCalls, 0);
      assert.equal(env.scriptRequests.length, 0);
      const ready = await env.H.ready;
      assert.deepEqual({ ...ready }, { backend: 'webgl2', fallbackReason: null });
      env.H.stop();
    }

    // 7. Android desktop mode via window.orientation === 0 (non-Win/Mac with touch) + negative controls on Win32 / non-touch Linux
    {
      const gpu = makeMockGpu();
      const env = createEnv({
        search: '',
        mockGpu: gpu,
        trackGpuAccess: true,
        navigatorExtra: {
          platform: 'Linux x86_64',
          userAgent: 'Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36',
          maxTouchPoints: 5,
        },
        windowExtra: { orientation: 0 },
      });
      env.H.run('android-orientation', () => drawOneRect(env.H), () => {}, () => {}, () => {}, () => {});
      assert.equal(env.H.backendKind(), 'webgl2');
      assert.equal(env.H.backendInfo().fallbackReason, 'wgpu-mobile-fallback');
      assert.equal(env.getGpuAccessCount(), 0);
      assert.equal(env.scriptRequests.length, 0);
      env.H.stop();

      // Negative controls: window.orientation === 0 on Win32 touch or non-touch Linux desktop must stay WebGPU
      for (const neg of [
        { label: 'win32-touch-orientation', navigatorExtra: { platform: 'Win32', userAgent: 'Mozilla/5.0 (Windows NT 10.0; Win64; x64)', maxTouchPoints: 10 } },
        { label: 'linux-notouch-orientation', navigatorExtra: { platform: 'Linux x86_64', userAgent: 'Mozilla/5.0 (X11; Linux x86_64)', maxTouchPoints: 0 } },
      ]) {
        const gNeg = makeMockGpu();
        const eNeg = createEnv({ search: '', mockGpu: gNeg, navigatorExtra: neg.navigatorExtra, windowExtra: { orientation: 0 } });
        eNeg.H.run(neg.label, () => drawOneRect(eNeg.H), () => {}, () => {}, () => {}, () => {});
        const rNeg = await eNeg.H.ready;
        await flushMicrotasks(12);
        assert.deepEqual({ ...rNeg }, { backend: 'webgpu', fallbackReason: null }, `${neg.label} must remain desktop WebGPU`);
        eNeg.H.stop();
      }
    }

    // 8. Desktop touchscreen negative controls (Windows Tablet PC 2.0, Win32 touch, Linux x86_64 touch) -> stay desktop WebGPU
    const desktopTouchProfiles = [
      {
        label: 'windows-tablet-pc',
        navigatorExtra: {
          platform: 'Win32',
          userAgent: 'Mozilla/5.0 (Windows NT 10.0; Win64; x64; Tablet PC 2.0) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/159.0.0.0 Safari/537.36',
          maxTouchPoints: 10,
        },
      },
      {
        label: 'windows-touch-laptop',
        navigatorExtra: {
          platform: 'Win32',
          userAgent: 'Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/159.0.0.0 Safari/537.36',
          maxTouchPoints: 10,
        },
      },
      {
        label: 'linux-x86_64-touch',
        navigatorExtra: {
          platform: 'Linux x86_64',
          userAgent: 'Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/159.0.0.0 Safari/537.36',
          maxTouchPoints: 10,
        },
      },
    ];
    for (const dp of desktopTouchProfiles) {
      const gpu = makeMockGpu();
      const env = createEnv({ search: '', mockGpu: gpu, navigatorExtra: dp.navigatorExtra });
      env.H.run(`desktop-touch-${dp.label}`, () => drawOneRect(env.H), () => {}, () => {}, () => {}, () => {});
      const ready = await env.H.ready;
      await flushMicrotasks(12);
      assert.deepEqual({ ...ready }, { backend: 'webgpu', fallbackReason: null }, `${dp.label} must not be misclassified as mobile`);
      assert.equal(env.H.backendKind(), 'webgpu');
      env.H.stop();
    }

    // 9. Software adapter: rejected in default/auto mode (including SwiftShader description), allowed in explicit ?INVAR_WEB_BACKEND=webgpu
    {
      const swGpuDefault = makeMockGpu({ adapterInfoExtra: { description: 'ANGLE (Google, Vulkan SwiftShader)' } });
      const envDef = createEnv({ search: '', mockGpu: swGpuDefault });
      envDef.H.run('sw-default', () => drawOneRect(envDef.H), () => {}, () => {}, () => {}, () => {});
      const readyDef = await envDef.H.ready;
      assert.deepEqual({ ...readyDef }, { backend: 'webgl2', fallbackReason: 'wgpu-fallback-adapter' });
      envDef.H.stop();

      const swGpuExplicit = makeMockGpu({ isFallbackAdapter: true, adapterInfoExtra: { description: 'SwiftShader' } });
      const envExp = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: swGpuExplicit });
      envExp.H.run('sw-explicit', () => drawOneRect(envExp.H), () => {}, () => {}, () => {}, () => {});
      const readyExp = await envExp.H.ready;
      await flushMicrotasks(12);
      assert.deepEqual({ ...readyExp }, { backend: 'webgpu', fallbackReason: null }, 'explicit ?INVAR_WEB_BACKEND=webgpu must allow software adapter');
      assert.equal(envExp.H.backendKind(), 'webgpu');
      envExp.H.stop();
    }

    // 10. Throwing gpu.requestAdapter / adapter.isFallbackAdapter / adapter.info.vendor getters ->
    //     default mode falls back with wgpu-probe-error (not treated as hardware), explicit webgpu passes and renderInfo() returns 'WebGPU'
    {
      const badGpu = {};
      Object.defineProperty(badGpu, 'requestAdapter', { get() { throw new Error('blocked requestAdapter'); } });
      const env1 = createEnv({ search: '', customGpuObj: badGpu });
      env1.H.run('throwing-req-adapter-getter', () => drawOneRect(env1.H), () => {}, () => {}, () => {}, () => {});
      assert.equal(env1.H.backendKind(), 'webgl2');
      assert.equal(env1.H.backendInfo().fallbackReason, 'wgpu-unsupported');
      env1.H.stop();

      const validLimits = {
        maxTextureDimension2D: 8192,
        maxTextureArrayLayers: 256,
        maxStorageBufferBindingSize: 128 * 1024 * 1024,
        maxBufferSize: 256 * 1024 * 1024,
        maxUniformBufferBindingSize: 65536,
      };
      const makeThrowingAdapterGpu = (mode) => {
        const base = makeMockGpu();
        return {
          ...base,
          gpu: {
            getPreferredCanvasFormat: () => 'bgra8unorm',
            async requestAdapter() {
              const realAd = await base.gpu.requestAdapter();
              const ad = {
                limits: validLimits,
                requestDevice: () => realAd.requestDevice(),
              };
              if (mode === 'isFallbackAdapter') {
                Object.defineProperty(ad, 'isFallbackAdapter', { get() { throw new Error('isFallbackAdapter boom'); } });
                ad.info = { vendor: 'mock', architecture: 'mock', device: 'mock', description: 'Mock' };
              } else {
                ad.isFallbackAdapter = false;
                ad.info = {};
                Object.defineProperty(ad.info, 'vendor', { get() { throw new Error('info.vendor boom'); } });
              }
              return ad;
            },
          },
        };
      };
      for (const mode of ['isFallbackAdapter', 'info.vendor']) {
        const envDef = createEnv({ search: '', mockGpu: makeThrowingAdapterGpu(mode) });
        envDef.H.run(`throwing-${mode}-default`, () => drawOneRect(envDef.H), () => {}, () => {}, () => {}, () => {});
        const rDef = await envDef.H.ready;
        assert.equal(rDef.backend, 'webgl2', `default mode throwing ${mode} must fall back to webgl2`);
        assert.equal(rDef.fallbackReason, 'wgpu-probe-error', `default mode throwing ${mode} reason`);
        envDef.H.stop();
      }
      // Explicit ?INVAR_WEB_BACKEND=webgpu bypasses software-adapter probe and wgpuRenderInfo() degrades safely to 'WebGPU'
      const envExp = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: makeThrowingAdapterGpu('info.vendor') });
      envExp.H.run('throwing-info-explicit', () => drawOneRect(envExp.H), () => {}, () => {}, () => {}, () => {});
      const rExp = await envExp.H.ready;
      await flushMicrotasks(12);
      assert.equal(rExp.backend, 'webgpu');
      assert.equal(envExp.H.renderInfo(), 'WebGPU');
      assert.equal(envExp.H.backendInfo().renderer, 'WebGPU');
      envExp.H.stop();
    }

    // 11. renderInit / renderInitAsync WebGL2 failure settles H.ready as none, stops host, emits 1 invar:fatal, and still throws/rejects
    {
      const envSync = createEnv({ search: '', mockGpu: null, nullWebgl2: true });
      assert.throws(() => envSync.H.renderInit(128, 128, 1), /WebGL2/);
      assert.equal(envSync.H.stopped(), true);
      assert.deepEqual({ ...(await envSync.H.ready) }, { backend: 'none', fallbackReason: 'webgl2-failed' });
      assert.equal(envSync.events.filter((e) => e.type === 'invar:fatal').length, 1);

      const envAsyncMobile = createEnv({
        search: '',
        mockGpu: makeMockGpu(),
        nullWebgl2: true,
        navigatorExtra: { platform: 'iPhone', userAgent: 'Mozilla/5.0 (iPhone; CPU iPhone OS 18_0 like Mac OS X)' },
      });
      await assert.rejects(() => envAsyncMobile.H.renderInitAsync(128, 128, 1), /WebGL2/);
      assert.equal(envAsyncMobile.H.stopped(), true);
      assert.deepEqual({ ...(await envAsyncMobile.H.ready) }, { backend: 'none', fallbackReason: 'wgpu-mobile-fallback+webgl2-failed' });
      assert.equal(envAsyncMobile.events.filter((e) => e.type === 'invar:fatal').length, 1);

      const envAsyncGl = createEnv({ search: '?INVAR_WEB_BACKEND=webgl2', mockGpu: null, nullWebgl2: true });
      await assert.rejects(() => envAsyncGl.H.renderInitAsync(128, 128, 1), /WebGL2/);
      assert.equal(envAsyncGl.H.stopped(), true);
      assert.deepEqual({ ...(await envAsyncGl.H.ready) }, { backend: 'none', fallbackReason: 'webgl2-failed' });
      assert.equal(envAsyncGl.events.filter((e) => e.type === 'invar:fatal').length, 1);
    }

    // 12. Bounded popErrorScope timeout in initGraphicsBackendAsync and first-frame present
    {
      const hangInitGpu = makeMockGpu({ hangPopErrorScope: true });
      const envInit = createEnv({ search: '?INVAR_WEBGPU_TIMEOUT_MS=25', mockGpu: hangInitGpu });
      envInit.H.run('init-scope-timeout', () => drawOneRect(envInit.H), () => {}, () => {}, () => {}, () => {});
      const readyInit = await envInit.H.ready;
      assert.equal(readyInit.backend, 'webgl2');
      assert.equal(readyInit.fallbackReason, 'wgpu-init-scope-timeout');
      assert.notEqual(envInit.currentCanvas(), envInit.initialCanvas, 'init scope timeout must replace canvas');
      envInit.H.stop();

      const frameGpu = makeMockGpu();
      const envFrame = createEnv({ search: '?INVAR_WEBGPU_TIMEOUT_MS=25', mockGpu: frameGpu });
      let frameGlPresented = 0;
      let frameGlCount = 0;
      envFrame.H.addOnFirstPresented(() => { frameGlPresented++; });
      envFrame.H.run('frame-scope-timeout', () => { frameGlCount++; drawOneRect(envFrame.H); }, () => {}, () => {}, () => {}, () => {});
      await envFrame.H.ready;
      await flushMicrotasks(12);
      assert.equal(envFrame.H.backendKind(), 'webgpu');
      // Make first-frame popErrorScope hang forever; timer must trigger fallback to WebGL2
      frameGpu.createdDevices[0].popErrorScope = () => new Promise(() => {});
      while (envFrame.rafs.length > 0) envFrame.rafs.shift()(16);
      const framesBeforeTimeout = frameGlCount;
      await new Promise((r) => setTimeout(r, 60));
      assert.equal(envFrame.H.backendKind(), 'webgl2');
      assert.equal(envFrame.H.backendInfo().fallbackReason, 'wgpu-frame-scope-timeout');
      assert.notEqual(envFrame.currentCanvas(), envFrame.initialCanvas, 'frame scope timeout must replace canvas');
      while (envFrame.rafs.length > 0) envFrame.rafs.shift()(16);
      assert.ok(frameGlCount > framesBeforeTimeout, 'must render a WebGL2 frame after scope timeout fallback');
      assert.equal(frameGlPresented, 1, 'WebGL2 must fire firstPresented after scope timeout fallback');
      envFrame.H.stop();
    }

    // 13. H.stop() settles pending H.ready as stopped and clears H.isShaderWaiting()
    {
      const gpu = makeMockGpu({ hangAdapter: true });
      const envStop = createEnv({ search: '', mockGpu: gpu });
      assert.equal(envStop.H.isShaderWaiting(), true);
      envStop.H.stop();
      assert.equal(envStop.H.isShaderWaiting(), false);
      assert.deepEqual({ ...(await envStop.H.ready) }, { backend: 'none', fallbackReason: 'stopped' });
    }

    // 14. Closed popup first-frame pending-scope timeout/late callback must NOT disrupt main window,
    //     reused popup slot, or trigger invar:fatal when WebGL2 is unavailable
    const attachPopupOpener = (env) => {
      const opened = [];
      env.win.open = () => {
        const pBody = {
          tagName: 'BODY', children: [], style: { cssText: '' },
          appendChild(ch) { this.children.push(ch); ch.parentNode = this; return ch; },
          insertBefore(ch, ref) {
            const i = this.children.indexOf(ref);
            if (i < 0) this.children.push(ch); else this.children.splice(i, 0, ch);
            ch.parentNode = this; return ch;
          },
          removeChild(ch) { const i = this.children.indexOf(ch); if (i >= 0) this.children.splice(i, 1); ch.parentNode = null; },
          replaceChild(next, old) {
            const i = this.children.indexOf(old);
            if (i >= 0) { old.parentNode = null; next.parentNode = this; this.children[i] = next; }
            return old;
          },
        };
        const pDoc = {
          title: '', body: pBody, head: { appendChild() {}, style: {} },
          documentElement: { style: {} },
          createElement: (tag) => env.document.createElement(tag),
          getElementById: (id) => pBody.children.find((el) => el.id === id) || null,
          addEventListener() {},
        };
        const pw = {
          document: pDoc, closed: false, devicePixelRatio: 2,
          innerWidth: 320, innerHeight: 200,
          addEventListener() {}, removeEventListener() {},
          requestAnimationFrame: (fn) => env.win.requestAnimationFrame(fn),
          cancelAnimationFrame() {},
          focus() {},
          close() { this.closed = true; },
        };
        opened.push(pw);
        return pw;
      };
      return opened;
    };
    for (const nullWebgl2 of [false, true]) {
      const gpu = makeMockGpu();
      const activeScopeTimers = new Set();
      let popup1Tid = null;
      let popup1TidClears = 0;
      const origSetTimeout = setTimeout;
      const origClearTimeout = clearTimeout;
      const env = createEnv({
        search: '?INVAR_WEBGPU_TIMEOUT_MS=25',
        mockGpu: gpu,
        nullWebgl2,
        windowExtra: {
          setTimeout(fn, ms) {
            const id = origSetTimeout(() => { activeScopeTimers.delete(id); fn(); }, ms);
            if (ms === 25) activeScopeTimers.add(id);
            return id;
          },
          clearTimeout(id) {
            activeScopeTimers.delete(id);
            if (popup1Tid && id === popup1Tid) popup1TidClears++;
            return origClearTimeout(id);
          },
        },
      });
      attachPopupOpener(env);
      let mainFrames = 0;
      let popupFrames = 0;
      let firstPresented = 0;
      env.H.addOnFirstPresented(() => { firstPresented++; });
      env.H.run('popup-scope-close', () => {
        if (env.H.windows(4, 0, '') === 0) mainFrames++;
        else popupFrames++;
        drawOneRect(env.H);
      }, () => {}, () => {}, () => {}, () => {});
      await env.H.ready;
      await flushMicrotasks(12);
      while (env.rafs.length > 0) env.rafs.shift()(16);
      await flushMicrotasks(12);
      assert.equal(env.H.backendKind(), 'webgpu');
      assert.equal(firstPresented, 1);
      const dev = gpu.createdDevices[0];
      const origPop = dev.popErrorScope;

      // Open popup 1 and make all 3 first-frame popErrorScope() calls share one controlled Promise
      const wid1 = env.H.windows(1, 0, '{"w":320,"h":200}');
      assert.equal(wid1, 1);
      await flushMicrotasks(8);
      let resolveOldScope = null;
      const oldScopePromise = new Promise((r) => { resolveOldScope = r; });
      let oldPopCalls = 0;
      dev.popErrorScope = () => { oldPopCalls++; return oldScopePromise; };
      while (env.rafs.length > 0) env.rafs.shift()(16);
      assert.equal(oldPopCalls, 3, 'popup 1 first frame must call popErrorScope 3 times');
      assert.equal(activeScopeTimers.size, 1, 'popup 1 pending-scope must arm 1 timer');
      [popup1Tid] = [...activeScopeTimers];
      // Close popup 1 while its first-frame scope is still pending -> timer must be cleared from both curWin & st.frameScopeTimers
      env.H.windows(3, wid1, '');
      await flushMicrotasks(2);
      assert.equal(activeScopeTimers.size, 0, 'closing pending-scope popup must immediately cancel its timer');
      assert.equal(popup1TidClears, 1, 'popup 1 scope timer cleared exactly once on close');
      // Wait past the 25ms scope timeout: main window must stay on webgpu with 0 invar:fatal
      await new Promise((r) => origSetTimeout(r, 55));
      assert.equal(env.H.backendKind(), 'webgpu', `nullWebgl2=${nullWebgl2}: closed popup timeout must not disrupt main window`);
      assert.equal(env.H.stopped(), false);
      assert.equal(env.events.filter((e) => e.type === 'invar:fatal').length, 0);

      // Reopen slot wid=1 with healthy popErrorScope, then resolve old popup 1's Promise.all with an error
      dev.popErrorScope = origPop;
      const wid2 = env.H.windows(1, 0, '{"w":320,"h":200}');
      assert.equal(wid2, 1, 'slot 1 reused for new popup');
      await flushMicrotasks(8);
      const popupFramesBeforeWid2 = popupFrames;
      resolveOldScope({ message: 'late error from closed popup 1' });
      await flushMicrotasks(12);
      while (env.rafs.length > 0) env.rafs.shift()(16);
      await flushMicrotasks(12);
      assert.equal(env.H.backendKind(), 'webgpu', `nullWebgl2=${nullWebgl2}: late callback from closed popup 1 must not affect reused slot or main window`);
      assert.equal(env.H.stopped(), false);
      assert.equal(env.events.filter((e) => e.type === 'invar:fatal').length, 0);
      assert.ok(popupFrames > popupFramesBeforeWid2, `nullWebgl2=${nullWebgl2}: reused popup slot 1 must render new frames`);
      assert.ok(mainFrames >= 1);
      env.H.stop();
      assert.equal(popup1TidClears, 1, 'st.frameScopeTimers must not retain cancelled popup timer ID until H.stop()');
    }

    // 15. Safari/WebKit desktop default auto-fallback (wgpu-safari-fallback, including WKWebView UAs without Safari/) +
    //     explicit webgpu override + Chrome/Edge/Electron/Firefox desktop negative controls + iPhone Safari mobile precedence
    {
      const safariDesktopProfiles = [
        {
          label: 'safari-27-2-macos',
          nav: {
            platform: 'MacIntel',
            userAgent: 'Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/27.2 Safari/605.1.15',
            maxTouchPoints: 0,
          },
        },
        {
          label: 'wkwebview-base-macos',
          nav: {
            platform: 'MacIntel',
            userAgent: 'Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/605.1.15 (KHTML, like Gecko)',
            maxTouchPoints: 0,
          },
        },
        {
          label: 'wkwebview-embedded-app-macos',
          nav: {
            platform: 'MacIntel',
            userAgent: 'Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/605.1.15 (KHTML, like Gecko) ExampleApp/1.0',
            maxTouchPoints: 0,
          },
        },
      ];
      const safariDesktopNav = safariDesktopProfiles[0].nav;
      for (const prof of safariDesktopProfiles) {
        for (const search of ['', '?INVAR_WEB_BACKEND=auto']) {
          const gpu = makeMockGpu();
          const env = createEnv({ search, mockGpu: gpu, trackGpuAccess: true, navigatorExtra: prof.nav });
          assert.equal(env.H.isShaderWaiting(), false, `${prof.label} (${search}): pre-run isShaderWaiting must be false`);
          assert.equal(env.getGpuAccessCount(), 0, `${prof.label} (${search}): 0 navigator.gpu accesses`);
          assert.equal(env.scriptRequests.length, 0, `${prof.label} (${search}): 0 host_webgpu.js requests`);
          let frames = 0;
          env.H.run(prof.label, () => { frames++; drawOneRect(env.H); }, () => {}, () => {}, () => {}, () => {});
          assert.equal(env.H.backendKind(), 'webgl2', `${prof.label} (${search}): synchronous webgl2`);
          assert.equal(env.H.backendInfo().requested, 'webgpu');
          assert.equal(env.H.backendInfo().fallbackReason, 'wgpu-safari-fallback');
          assert.equal(env.getGpuAccessCount(), 0);
          assert.equal(gpu.requestAdapterCalls, 0);
          assert.equal(env.scriptRequests.length, 0);
          assert.deepEqual({ ...(await env.H.ready) }, { backend: 'webgl2', fallbackReason: 'wgpu-safari-fallback' });
          await flushMicrotasks(8);
          while (env.rafs.length > 0) env.rafs.shift()(16);
          assert.ok(frames >= 1);
          env.H.stop();

          // Also verify H.renderInitAsync entry on Safari/WebKit desktop
          const gpu2 = makeMockGpu();
          const env2 = createEnv({ search, mockGpu: gpu2, trackGpuAccess: true, navigatorExtra: prof.nav });
          const res2 = await env2.H.renderInitAsync(160, 120, 1);
          assert.deepEqual({ ...res2 }, { backend: 'webgl2', fallbackReason: 'wgpu-safari-fallback' });
          assert.equal(env2.H.backendKind(), 'webgl2');
          assert.equal(env2.H.backendInfo().fallbackReason, 'wgpu-safari-fallback');
          assert.equal(env2.getGpuAccessCount(), 0);
          assert.equal(gpu2.requestAdapterCalls, 0);
          assert.equal(env2.scriptRequests.length, 0);
          env2.H.stop();
        }
      }
      // Explicit ?INVAR_WEB_BACKEND=webgpu overrides Safari desktop auto-fallback
      {
        const gpu = makeMockGpu();
        const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu, navigatorExtra: safariDesktopNav });
        assert.equal(env.scriptRequests.length, 1);
        assert.ok(gpu.requestAdapterCalls >= 1);
        env.H.run('safari-desktop-explicit-wgpu', () => drawOneRect(env.H), () => {}, () => {}, () => {}, () => {});
        const ready = await env.H.ready;
        await flushMicrotasks(12);
        assert.deepEqual({ ...ready }, { backend: 'webgpu', fallbackReason: null });
        assert.equal(env.H.backendKind(), 'webgpu');
        env.H.stop();
      }
      // Safari desktop with nullWebgl2 settles invar:fatal with compound reason
      {
        const env = createEnv({ search: '', mockGpu: makeMockGpu(), nullWebgl2: true, navigatorExtra: safariDesktopNav });
        await assert.rejects(() => env.H.renderInitAsync(128, 128, 1), /WebGL2/);
        assert.deepEqual({ ...(await env.H.ready) }, { backend: 'none', fallbackReason: 'wgpu-safari-fallback+webgl2-failed' });
      }
      // Desktop Chrome 159 / Edge / Electron / Firefox must NOT be misclassified as Safari
      const desktopNonSafari = [
        {
          label: 'chrome-159-macos',
          ua: 'Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/159.0.8154.59 Safari/537.36',
        },
        {
          label: 'edge-macos',
          ua: 'Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/159.0.0.0 Safari/537.36 Edg/159.0.0.0',
        },
        {
          label: 'electron-macos',
          ua: 'Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 (KHTML, like Gecko) App/1.0 Chrome/159.0.0.0 Electron/35.0.0 Safari/537.36',
        },
        {
          label: 'firefox-macos',
          ua: 'Mozilla/5.0 (Macintosh; Intel Mac OS X 10.15; rv:140.0) Gecko/20100101 Firefox/140.0',
        },
      ];
      for (const b of desktopNonSafari) {
        const gpu = makeMockGpu();
        const env = createEnv({ search: '', mockGpu: gpu, navigatorExtra: { platform: 'MacIntel', userAgent: b.ua, maxTouchPoints: 0 } });
        env.H.run(b.label, () => drawOneRect(env.H), () => {}, () => {}, () => {}, () => {});
        const ready = await env.H.ready;
        await flushMicrotasks(12);
        assert.deepEqual({ ...ready }, { backend: 'webgpu', fallbackReason: null }, `${b.label} must default to WebGPU`);
        assert.equal(env.H.backendKind(), 'webgpu');
        env.H.stop();
      }
      // Mobile iPhone Safari UA must still report wgpu-mobile-fallback (not wgpu-safari-fallback)
      {
        const gpu = makeMockGpu();
        const env = createEnv({
          search: '',
          mockGpu: gpu,
          trackGpuAccess: true,
          navigatorExtra: {
            platform: 'iPhone',
            userAgent: 'Mozilla/5.0 (iPhone; CPU iPhone OS 18_2 like Mac OS X) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/18.2 Mobile/15E148 Safari/604.1',
            maxTouchPoints: 5,
          },
        });
        env.H.run('iphone-safari-precedence', () => drawOneRect(env.H), () => {}, () => {}, () => {}, () => {});
        assert.equal(env.H.backendKind(), 'webgl2');
        assert.equal(env.H.backendInfo().fallbackReason, 'wgpu-mobile-fallback');
        assert.equal(env.getGpuAccessCount(), 0);
        assert.equal(env.scriptRequests.length, 0);
        env.H.stop();
      }
    }

    await flushMicrotasks(12);
    await new Promise((r) => setImmediate(r));
    assert.deepEqual(unhandled, [], 'must produce 0 unhandled rejections across all default/fallback paths');
  } finally {
    process.off('unhandledRejection', onUnhandled);
  }
});

test('layerUploadRgba: past the device texture limit refused before the layer is touched', async () => {
  const made = [];
  const writes = [];
  let failWrite = false;
  const gpu = makeMockGpu({ deviceLimits: { maxTextureDimension2D: 8192 } });
  const origReq = gpu.gpu.requestAdapter.bind(gpu.gpu);
  gpu.gpu.requestAdapter = async () => {
    const a = await origReq();
    const origDev = a.requestDevice.bind(a);
    a.requestDevice = async () => {
      const d = await origDev();
      const origTex = d.createTexture.bind(d);
      d.createTexture = (desc) => {
        const t = origTex(desc);
        const rec = { size: desc.size, destroyed: false };
        made.push(rec);
        return { ...t, destroy() { rec.destroyed = true; } };
      };
      const origWrite = d.queue.writeTexture.bind(d.queue);
      d.queue.writeTexture = (dst, data, layout, size) => {
        if (failWrite) throw new Error('injected writeTexture failure');
        writes.push({ size, bytes: Array.from(data.subarray(0, 16)) });
        return origWrite(dst, data, layout, size);
      };
      return d;
    };
    return a;
  };
  const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
  await env.H.renderInitAsync(32, 32, 1);
  assert.equal(env.H.backendKind(), 'webgpu');
  const quad = new Uint8Array([255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 255]);
  assert.equal(env.H.layerUploadRgba(9, 2, 2, quad), 1);
  const layerTexs = made.filter((m) => m.size[0] === 2 && m.size[1] === 2);
  assert.equal(layerTexs.length, 1, 'one 2x2 layer texture made');
  const madeBefore = made.length, writesBefore = writes.length;
  assert.equal(env.H.layerUploadRgba(9, 8193, 1, new Uint8Array(8193 * 4)), 0, '8193 x 1 refused on an 8192 device');
  assert.equal(made.length, madeBefore, 'no texture made for the refused upload');
  assert.equal(writes.length, writesBefore, 'nothing written for the refused upload');
  assert.equal(layerTexs[0].destroyed, false, 'the 2x2 layer is kept');
  // the kept layer still takes a same-size upload into the same texture
  assert.equal(env.H.layerUploadRgba(9, 2, 2, quad), 1);
  assert.equal(made.length, madeBefore);
  assert.deepEqual(writes[writes.length - 1].bytes, Array.from(quad));
  // a resize whose write throws: the candidate texture destroyed, the 2x2 layer kept and still used
  failWrite = true;
  assert.equal(env.H.layerUploadRgba(9, 3, 1, new Uint8Array(12).fill(5)), 0, 'a throwing write refuses the upload');
  failWrite = false;
  const cand = made.filter((m) => m.size[0] === 3 && m.size[1] === 1);
  assert.equal(cand.length, 1, 'one 3x1 candidate texture made');
  assert.equal(cand[0].destroyed, true, 'the candidate texture is destroyed');
  assert.equal(layerTexs[0].destroyed, false, 'the 2x2 layer texture is not destroyed');
  const madeAfter = made.length;
  assert.equal(env.H.layerUploadRgba(9, 2, 2, quad), 1);
  assert.equal(made.length, madeAfter, 'the same-size upload reuses the 2x2 layer');
  env.H.stop();
});

function makeMockMatchMedia(initialP3 = false) {
  let p3 = !!initialP3;
  const listeners = new Map();
  const lists = new Map();
  const matchMedia = (q) => {
    if (!lists.has(q)) {
      const mql = {
        media: q,
        get matches() { return q === '(color-gamut: p3)' ? p3 : false; },
        addEventListener(type, fn) {
          if (type !== 'change') return;
          const arr = listeners.get(q) || [];
          arr.push(fn);
          listeners.set(q, arr);
        },
        removeEventListener(type, fn) {
          if (type !== 'change') return;
          const arr = listeners.get(q) || [];
          listeners.set(q, arr.filter((x) => x !== fn));
        },
      };
      lists.set(q, mql);
    }
    return lists.get(q);
  };
  const setP3 = (next) => {
    p3 = !!next;
    const arr = listeners.get('(color-gamut: p3)') || [];
    for (const fn of arr) fn({ matches: p3, media: '(color-gamut: p3)' });
  };
  return { matchMedia, setP3 };
}

test('Display P3 WebGPU: default OFF untouched, opt-in + matchMedia toggles P3/sRGB, pre-init request activates on init', async () => {
  const cfgs = [];
  const mm = makeMockMatchMedia(false);
  const env = createEnv({
    search: '?INVAR_WEB_BACKEND=webgpu',
    mockGpu: makeMockGpu(),
    wgpuConfigureLog: cfgs,
    windowExtra: { matchMedia: mm.matchMedia },
  });
  await env.H.renderInitAsync(64, 64, 1);
  assert.equal(env.H.backendKind(), 'webgpu');
  // Default OFF: surfaceGamut is 0 and no configure() passed colorSpace
  assert.equal(env.H.surfaceGamut(), 0);
  assert.equal(cfgs.some((c) => c && c.colorSpace === 'display-p3'), false);

  // Opt-in ON while on sRGB display: preference accepted, active gamut stays 0 (no false green)
  assert.equal(env.H.setColorGamut(1), true);
  assert.equal(env.H.surfaceGamut(), 0);
  assert.equal(cfgs.some((c) => c && c.colorSpace === 'display-p3'), false);

  // Dynamic matchMedia switch to P3 display: configures display-p3 and flips surfaceGamut -> 1
  mm.setP3(true);
  assert.equal(env.H.surfaceGamut(), 1);
  assert.equal(cfgs[cfgs.length - 1].colorSpace, 'display-p3');

  // Dynamic matchMedia switch back to sRGB display: reconfigures without display-p3, surfaceGamut -> 0
  mm.setP3(false);
  assert.equal(env.H.surfaceGamut(), 0);
  assert.equal(cfgs[cfgs.length - 1].colorSpace, undefined);

  // Switch back to P3 then opt-out via setColorGamut(0)
  mm.setP3(true);
  assert.equal(env.H.surfaceGamut(), 1);
  assert.equal(env.H.setColorGamut(0), true);
  assert.equal(env.H.surfaceGamut(), 0);
  assert.equal(cfgs[cfgs.length - 1].colorSpace, undefined);
  assert.equal(env.H.setColorGamut(99), false);
  env.H.stop();

  // Pre-init setColorGamut(1) before renderInitAsync activates Display P3 immediately on init
  const cfgs2 = [];
  const mm2 = makeMockMatchMedia(true);
  const env2 = createEnv({
    search: '?INVAR_WEB_BACKEND=webgpu',
    mockGpu: makeMockGpu(),
    wgpuConfigureLog: cfgs2,
    windowExtra: { matchMedia: mm2.matchMedia },
  });
  assert.equal(env2.H.setColorGamut(1), true);
  assert.equal(env2.H.surfaceGamut(), 0, 'before init no canvas exists yet');
  await env2.H.renderInitAsync(64, 64, 1);
  assert.equal(env2.H.backendKind(), 'webgpu');
  assert.equal(env2.H.surfaceGamut(), 1, 'pre-init request must activate immediately upon renderInitAsync');
  assert.equal(cfgs2[cfgs2.length - 1].colorSpace, 'display-p3');
  env2.H.stop();
});

test('Display P3 WebGPU: unsupported display-p3 configure smoothly falls back to sRGB without breaking WebGPU', async () => {
  const cfgs = [];
  const mm = makeMockMatchMedia(true);
  const env = createEnv({
    search: '?INVAR_WEB_BACKEND=webgpu',
    mockGpu: makeMockGpu(),
    wgpuConfigureLog: cfgs,
    wgpuConfigureRejectP3: true,
    windowExtra: { matchMedia: mm.matchMedia },
  });
  await env.H.renderInitAsync(64, 64, 1);
  assert.equal(env.H.backendKind(), 'webgpu');
  assert.equal(env.H.setColorGamut(1), true);
  assert.equal(env.H.surfaceGamut(), 0, 'rejected display-p3 configure must keep surfaceGamut 0');
  assert.equal(env.H.backendKind(), 'webgpu', 'rejected display-p3 configure must not kill WebGPU');
  assert.equal(cfgs[cfgs.length - 1].colorSpace, undefined, 'must recover with default sRGB configure');
  env.H.stop();
});

test('Display P3 WebGL2: default OFF untouched, opt-in + matchMedia toggles drawingBufferColorSpace & unpackColorSpace', async () => {
  const mm = makeMockMatchMedia(true);
  let glRef = null;
  const env = createEnv({
    search: '?INVAR_WEB_BACKEND=webgl2',
    glColorSpaceMode: 'supported',
    windowExtra: { matchMedia: mm.matchMedia },
  });
  const origGetCtx = env.initialCanvas.getContext.bind(env.initialCanvas);
  env.initialCanvas.getContext = (k, opts) => {
    const ctx = origGetCtx(k, opts);
    if (k === 'webgl2') glRef = ctx;
    return ctx;
  };
  env.H.renderInit(64, 64, 1);
  assert.equal(env.H.backendKind(), 'webgl2');
  assert.ok(glRef, 'webgl2 context captured');
  // Default OFF: neither drawingBufferColorSpace nor unpackColorSpace written
  assert.equal(env.H.surfaceGamut(), 0);
  assert.deepEqual(glRef._colorSpaceWrites, []);

  // Opt-in ON on P3 display: both drawingBufferColorSpace and unpackColorSpace flip to display-p3
  assert.equal(env.H.setColorGamut(1), true);
  assert.equal(env.H.surfaceGamut(), 1);
  assert.equal(glRef.drawingBufferColorSpace, 'display-p3');
  assert.equal(glRef.unpackColorSpace, 'display-p3');

  // Dynamic switch to sRGB display: both revert to srgb
  mm.setP3(false);
  assert.equal(env.H.surfaceGamut(), 0);
  assert.equal(glRef.drawingBufferColorSpace, 'srgb');
  assert.equal(glRef.unpackColorSpace, 'srgb');

  // Switch back to P3 then opt-out
  mm.setP3(true);
  assert.equal(env.H.surfaceGamut(), 1);
  assert.equal(env.H.setColorGamut(0), true);
  assert.equal(env.H.surfaceGamut(), 0);
  assert.equal(glRef.drawingBufferColorSpace, 'srgb');
  assert.equal(glRef.unpackColorSpace, 'srgb');
  env.H.stop();
});

test('Display P3 WebGL2: unsupported drawingBufferColorSpace silently stays sRGB without touching unpackColorSpace', async () => {
  const mm = makeMockMatchMedia(true);
  let glRef = null;
  const env = createEnv({
    search: '?INVAR_WEB_BACKEND=webgl2',
    glColorSpaceMode: 'readonly-srgb',
    windowExtra: { matchMedia: mm.matchMedia },
  });
  const origGetCtx = env.initialCanvas.getContext.bind(env.initialCanvas);
  env.initialCanvas.getContext = (k, opts) => {
    const ctx = origGetCtx(k, opts);
    if (k === 'webgl2') glRef = ctx;
    return ctx;
  };
  env.H.renderInit(64, 64, 1);
  assert.equal(env.H.setColorGamut(1), true);
  assert.equal(env.H.surfaceGamut(), 0);
  assert.equal(glRef.drawingBufferColorSpace, 'srgb');
  assert.equal(glRef.unpackColorSpace, 'srgb');
  assert.equal(glRef._colorSpaceWrites.some((w) => w.prop === 'unpackColorSpace'), false);
  env.H.stop();
});

test('Display P3 runtime fallbackToWebGL2: re-applies WebGL2 display-p3 and resets migrated cpuPixels image gamutP3 to 0', async () => {
  const mm = makeMockMatchMedia(true);
  const wgpuCfgs = [];
  let glRef = null;
  let uGamutValues = [];
  const env = createEnv({
    search: '?INVAR_WEB_BACKEND=webgpu',
    mockGpu: makeMockGpu(),
    wgpuConfigureLog: wgpuCfgs,
    glColorSpaceMode: 'supported',
    windowExtra: {
      matchMedia: mm.matchMedia,
      createImageBitmap: async () => ({ width: 4, height: 4, close() {} }),
    },
    hostInstrument: (src) => src.replace(
      'globalThis.__mbhost = H;',
      'H._debugImageGamutP3 = (id) => { const im = images.get(id); return im ? im.gamutP3 : -1; }; globalThis.__mbhost = H;'
    ),
  });
  const origCreateEl = env.document.createElement.bind(env.document);
  env.document.createElement = (tag) => {
    const el = origCreateEl(tag);
    if (tag === 'canvas') {
      const origGC = el.getContext.bind(el);
      el.getContext = (k, opts) => {
        const ctx = origGC(k, opts);
        if (k === 'webgl2' && ctx) {
          glRef = ctx;
          const origGetLoc = ctx.getUniformLocation.bind(ctx);
          ctx.getUniformLocation = (p, name) => {
            const loc = origGetLoc(p, name);
            if (name === 'u_gamut' && loc) return { __name: 'u_gamut', loc };
            return loc;
          };
          const origU1f = ctx.uniform1f.bind(ctx);
          ctx.uniform1f = (loc, val) => {
            if (loc && loc.__name === 'u_gamut') {
              uGamutValues.push(val);
              return origU1f(loc.loc, val);
            }
            return origU1f(loc, val);
          };
        }
        return ctx;
      };
    }
    return el;
  };

  await env.H.renderInitAsync(64, 64, 1);
  assert.equal(env.H.backendKind(), 'webgpu');
  assert.equal(env.H.setColorGamut(1), true);
  assert.equal(env.H.surfaceGamut(), 1);
  assert.equal(wgpuCfgs[wgpuCfgs.length - 1].colorSpace, 'display-p3');

  // Load a bitmap image while WebGPU P3 is active -> decoded with colorSpace:'display-p3' (gamutP3 = 1) + sRGB cpuPixels
  const imgId = env.H.imageLoadBytes(new Uint8Array([0x89, 0x50, 0x4e, 0x47, 1, 2, 3, 4]), 0);
  const info = new Int32Array(4);
  for (let i = 0; i < 40 && env.H.imageInfo(imgId, info) !== 1; i++) {
    await flushMicrotasks(4);
    await new Promise((r) => setImmediate(r));
  }
  assert.equal(env.H.imageInfo(imgId, info), 1, 'bitmap image ready on WebGPU');
  assert.equal(env.H._debugImageGamutP3(imgId), 1, 'WebGPU P3 decoded bitmap must be tagged gamutP3=1');

  // Trigger non-device-lost runtime fallbackToWebGL2 via unsupported kind 99
  const unk = new Float64Array(64);
  unk[0] = 0; unk[1] = 0; unk[2] = 32; unk[3] = 32; unk[5] = 99;
  unk[16] = -1e9; unk[17] = -1e9; unk[18] = 1e9; unk[19] = 1e9;
  env.H.present(unk, 1, 0, 0, 0);

  assert.equal(env.H.backendKind(), 'webgl2', 'must fall back to WebGL2');
  assert.ok(glRef, 'replacement WebGL2 context must be created');
  assert.equal(env.H.surfaceGamut(), 1, 'Display P3 must re-activate on fallback WebGL2 context');
  assert.equal(glRef.drawingBufferColorSpace, 'display-p3', 'fallback WebGL2 must set drawingBufferColorSpace');
  assert.equal(glRef.unpackColorSpace, 'display-p3', 'fallback WebGL2 must set unpackColorSpace');
  assert.equal(env.H._debugImageGamutP3(imgId), 0, 'migrated sRGB cpuPixels image must reset gamutP3 to 0');

  // Draw the migrated image on fallback WebGL2 P3 surface -> must send u_gamut = 5 (bit 0 | bit 2 srgb->p3)
  uGamutValues = [];
  const pic = new Float64Array(64);
  pic[0] = 0; pic[1] = 0; pic[2] = 32; pic[3] = 32; pic[5] = 4;
  pic[8] = 1; pic[9] = 1; pic[10] = 1; pic[11] = 1;
  pic[14] = 1; pic[15] = 1; pic[20] = imgId;
  pic[16] = -1e9; pic[17] = -1e9; pic[18] = 1e9; pic[19] = 1e9;
  env.H.present(pic, 1, 0, 0, 0);
  assert.ok(uGamutValues.includes(5), `migrated sRGB image on P3 WebGL2 must set u_gamut=5 (got ${JSON.stringify(uGamutValues)})`);
  env.H.stop();
});

test('Display P3 layer slot reuse by shaderRun / meshDrawBatch clears L.gamutP3 so gamutFlags & 6 === 0', async () => {
  const LAYER_TEX = 12582912;
  // 1) WebGL2: layerRender in P3 tags L.gamutP3=1; reusing same-size slot in shaderRun & meshDrawBatch clears it -> gamutFlags & 6 === 0
  {
    const mm = makeMockMatchMedia(true);
    const env = createEnv({
      search: '?INVAR_WEB_BACKEND=webgl2',
      glColorSpaceMode: 'supported',
      windowExtra: { matchMedia: mm.matchMedia },
      hostInstrument: (src) => src.replace(
        'globalThis.__mbhost = H;',
        'H._debugLayerGamut = (id) => { const L = layers.get(id); return L ? L.gamutP3 : null; }; ' +
        'H._debugGamutFlagsForLayer = (id) => gamutFlagsFor(LAYER_TEX + id, layers.get(id)); ' +
        'globalThis.__mbhost = H;'
      ),
    });
    env.H.renderInit(64, 64, 1);
    assert.equal(env.H.setColorGamut(1), true);
    assert.equal(env.H.surfaceGamut(), 1);

    const rect = new Float64Array(64);
    rect[0] = 0; rect[1] = 0; rect[2] = 16; rect[3] = 16; rect[5] = 0;
    rect[8] = 1; rect[11] = 1;
    rect[16] = -1e9; rect[17] = -1e9; rect[18] = 1e9; rect[19] = 1e9;
    assert.equal(env.H.layerRender(5, 16, 16, 1, rect, 1), 1);
    assert.equal(env.H._debugLayerGamut(5), 1, 'WebGL2 layerRender in P3 must tag L.gamutP3=1');

    // Switch display to sRGB -> tagged P3 layer triggers bit 1 (P3->sRGB) conversion
    mm.setP3(false);
    assert.equal(env.H.surfaceGamut(), 0);
    assert.equal(env.H._debugGamutFlagsForLayer(5) & 6, 2, 'P3 layer on sRGB surface must set bit 1');

    // Reuse same-size slot 5 with custom shaderRun -> clears L.gamutP3 so gamutFlags & 6 === 0
    mm.setP3(true);
    assert.equal(env.H.layerRender(5, 16, 16, 1, rect, 1), 1);
    assert.equal(env.H._debugLayerGamut(5), 1);
    assert.equal(env.H.shaderCreate(41, 'vec4 invar_frag(vec2 uv){return vec4(1.0);}'), 1);
    assert.equal(env.H.shaderRun(41, 5, 16, 16, new Float64Array(0), 0, new Int32Array(0), 0, 0), 1);
    assert.equal(env.H._debugLayerGamut(5), undefined, 'WebGL2 shaderRun reusing slot must clear L.gamutP3');
    mm.setP3(false);
    assert.equal(env.H._debugGamutFlagsForLayer(5) & 6, 0, 'shaderRun layer must passthrough (gamutFlags & 6 === 0)');

    // Reuse same-size slot 5 with meshDrawBatch after P3 layerRender -> clears L.gamutP3
    mm.setP3(true);
    assert.equal(env.H.layerRender(5, 16, 16, 1, rect, 1), 1);
    assert.equal(env.H._debugLayerGamut(5), 1);
    assert.equal(env.H.meshDrawBatch(5, 16, 16, 1, new Float32Array(0), 0, new Int32Array(0), 0, new Float32Array(0), 0), 1);
    assert.equal(env.H._debugLayerGamut(5), undefined, 'WebGL2 meshDrawBatch reusing slot must clear L.gamutP3');
    mm.setP3(false);
    assert.equal(env.H._debugGamutFlagsForLayer(5) & 6, 0, 'meshDrawBatch layer must passthrough (gamutFlags & 6 === 0)');
    env.H.stop();
  }

  // 2) WebGPU: verify real queue.writeBuffer UBO slot 22 (gamut_flags) when drawing LAYER_TEX + 6
  // after layerRender(6) in P3 vs slot reuse by meshDrawBatch(6) and WGSL shaderRun(42, 6)
  {
    const mm = makeMockMatchMedia(true);
    const uboSlot22Writes = [];
    const env = createEnv({
      search: '?INVAR_WEB_BACKEND=webgpu',
      mockGpu: makeMockGpu(),
      windowExtra: { matchMedia: mm.matchMedia },
      hostInstrument: (src) => src.replace(
        'globalThis.__mbhost = H;',
        'H._debugLayerGamut = (id) => { const L = layers.get(id); return L ? L.gamutP3 : null; }; ' +
        'H._debugWgpuDev = () => wgpuState && wgpuState.device; ' +
        'globalThis.__mbhost = H;'
      ),
      wgpuInstrument: (src) => src.replace(
        'function ensureUboCapacity(slotsNeeded) {',
        'H._debugWgpuUboMeta = () => ({ buf: st.uboBuf, floats: st.uboFloats }); ' +
        'function ensureUboCapacity(slotsNeeded) {'
      ),
    });
    await env.H.renderInitAsync(64, 64, 1);
    assert.equal(env.H.backendKind(), 'webgpu');

    const dev = env.H._debugWgpuDev();
    const origWriteBuf = dev.queue.writeBuffer.bind(dev.queue);
    dev.queue.writeBuffer = (buf, dstOff, data, dataOff = 0, size) => {
      const meta = env.H._debugWgpuUboMeta();
      if (buf === meta.buf && data && data.buffer) {
        const eb = data.BYTES_PER_ELEMENT || 1;
        const byteOff = data.byteOffset + dataOff * eb;
        const byteLen = size !== undefined ? size * eb : (data.byteLength - dataOff * eb);
        const f32 = new Float32Array(data.buffer, byteOff, Math.floor(byteLen / 4));
        const stride = meta.floats;
        for (let off = 0; off + 22 < f32.length; off += stride) {
          uboSlot22Writes.push(f32[off + 22]);
        }
      }
      return origWriteBuf(buf, dstOff, data, dataOff, size);
    };

    let drawSeq = 0;
    const drawLayerAndReadSlot22 = (layerId) => {
      uboSlot22Writes.length = 0;
      const pic = new Float64Array(64);
      pic[0] = (drawSeq++ & 1); pic[1] = 0; pic[2] = 16; pic[3] = 16; pic[5] = 4;
      pic[8] = 1; pic[9] = 1; pic[10] = 1; pic[11] = 1;
      pic[14] = 1; pic[15] = 1; pic[20] = LAYER_TEX + layerId;
      pic[16] = -1e9; pic[17] = -1e9; pic[18] = 1e9; pic[19] = 1e9;
      env.H.present(pic, 1, 0, 0, 0);
      assert.ok(uboSlot22Writes.length >= 1, 'WebGPU present must write UBO buffer');
      return uboSlot22Writes[uboSlot22Writes.length - 1];
    };

    assert.equal(env.H.setColorGamut(1), true);
    assert.equal(env.H.surfaceGamut(), 1);

    const rect = new Float64Array(64);
    rect[0] = 0; rect[1] = 0; rect[2] = 16; rect[3] = 16; rect[5] = 0;
    rect[8] = 1; rect[11] = 1;
    rect[16] = -1e9; rect[17] = -1e9; rect[18] = 1e9; rect[19] = 1e9;
    assert.equal(env.H.layerRender(6, 16, 16, 1, rect, 1), 1);
    assert.equal(env.H._debugLayerGamut(6), 1, 'WebGPU layerRender in P3 must tag L.gamutP3=1');
    assert.equal(drawLayerAndReadSlot22(6), 1, 'P3 layerRender on P3 surface must write UBO slot 22 === 1');
    mm.setP3(false);
    assert.equal(env.H.surfaceGamut(), 0);
    assert.equal(drawLayerAndReadSlot22(6), 2, 'P3 layerRender on sRGB surface must write UBO slot 22 === 2 (bit 1)');

    // Reuse same-size slot 6 with WebGPU meshDrawBatch -> clears L.gamutP3 -> passthrough on both P3 (1) and sRGB (0)
    mm.setP3(true);
    assert.equal(env.H.surfaceGamut(), 1);
    assert.equal(env.H.meshDrawBatch(6, 16, 16, 1, new Float32Array(0), 0, new Int32Array(0), 0, new Float32Array(0), 0), 1);
    assert.equal(env.H._debugLayerGamut(6), undefined, 'WebGPU meshDrawBatch reusing slot must clear L.gamutP3');
    assert.equal(drawLayerAndReadSlot22(6), 1, 'meshDrawBatch layer on P3 surface must write UBO slot 22 === 1 (& 6 === 0)');
    mm.setP3(false);
    assert.equal(env.H.surfaceGamut(), 0);
    assert.equal(drawLayerAndReadSlot22(6), 0, 'meshDrawBatch layer on sRGB surface must write UBO slot 22 === 0 (& 6 === 0)');

    // Reuse same-size slot 6 with WebGPU WGSL shaderRun -> clears L.gamutP3 -> passthrough on both P3 (1) and sRGB (0)
    mm.setP3(true);
    assert.equal(env.H.layerRender(6, 16, 16, 1, rect, 1), 1);
    assert.equal(env.H._debugLayerGamut(6), 1);
    assert.equal(env.H.shaderCreate(42, 'vec4 invar_frag(vec2 uv){return vec4(1.0);}', 'fn invar_frag(a_uv: vec2<f32>) -> vec4<f32> { return vec4<f32>(1.0); }'), 1);
    assert.equal(env.H.shaderRun(42, 6, 16, 16, new Float64Array(0), 0, new Int32Array(0), 0, 0), 1);
    assert.equal(env.H._debugLayerGamut(6), undefined, 'WebGPU shaderRun reusing slot must clear L.gamutP3');
    assert.equal(drawLayerAndReadSlot22(6), 1, 'WGSL shaderRun layer on P3 surface must write UBO slot 22 === 1 (& 6 === 0)');
    mm.setP3(false);
    assert.equal(env.H.surfaceGamut(), 0);
    assert.equal(drawLayerAndReadSlot22(6), 0, 'WGSL shaderRun layer on sRGB surface must write UBO slot 22 === 0 (& 6 === 0)');
    env.H.stop();
  }
});

test('Display P3 popup window through fallbackToWebGL2 resets wgpuGamutApplied and switches popup to WebGL2 P3', async () => {
  const mmMain = makeMockMatchMedia(true);
  const mmPopup = makeMockMatchMedia(true);
  const popupGlRefs = [];
  const env = createEnv({
    search: '?INVAR_WEB_BACKEND=webgpu',
    mockGpu: makeMockGpu(),
    glColorSpaceMode: 'supported',
    windowExtra: { matchMedia: mmMain.matchMedia },
    hostInstrument: (src) => src.replace(
      'globalThis.__mbhost = H;',
      'H._debugWinGamut = (wid) => inWin(wid, () => ({ surfaceGamutP3, glGamutApplied, wgpuGamutApplied })); ' +
      'globalThis.__mbhost = H;'
    ),
  });
  const makePopupWin = () => {
    const pBody = {
      tagName: 'BODY', children: [], style: { cssText: '' },
      appendChild(ch) { this.children.push(ch); ch.parentNode = this; return ch; },
      insertBefore(ch, ref) {
        const i = this.children.indexOf(ref);
        if (i < 0) this.children.push(ch); else this.children.splice(i, 0, ch);
        ch.parentNode = this; return ch;
      },
      removeChild(ch) { const i = this.children.indexOf(ch); if (i >= 0) this.children.splice(i, 1); ch.parentNode = null; },
      replaceChild(next, old) {
        const i = this.children.indexOf(old);
        if (i >= 0) { old.parentNode = null; next.parentNode = this; this.children[i] = next; }
        return old;
      },
    };
    const pDoc = {
      title: '', body: pBody, head: { appendChild() {}, style: {} },
      documentElement: { style: {} },
      createElement: (tag) => {
        const el = env.document.createElement(tag);
        if (tag === 'canvas') {
          const origGC = el.getContext.bind(el);
          el.getContext = (k, opts) => {
            const ctx = origGC(k, opts);
            if (k === 'webgl2' && ctx) popupGlRefs.push(ctx);
            return ctx;
          };
        }
        return el;
      },
      getElementById: (id) => pBody.children.find((el) => el.id === id) || null,
      addEventListener() {},
    };
    return {
      document: pDoc, closed: false, devicePixelRatio: 2,
      innerWidth: 320, innerHeight: 200,
      matchMedia: mmPopup.matchMedia,
      addEventListener() {}, removeEventListener() {},
      requestAnimationFrame: (fn) => env.win.requestAnimationFrame(fn),
      cancelAnimationFrame() {},
      focus() {},
      close() { this.closed = true; },
    };
  };
  env.win.open = () => makePopupWin();

  env.H.run('popup-p3-fallback', () => drawOneRect(env.H), () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  await flushMicrotasks(12);
  assert.equal(env.H.backendKind(), 'webgpu');
  assert.equal(env.H.setColorGamut(1), true);
  assert.equal(env.H.surfaceGamut(), 1);

  const popupWid = env.H.windows(1, 0, JSON.stringify({ w: 320, h: 200 }));
  assert.ok(popupWid > 0, 'popup opened on WebGPU');
  const before = env.H._debugWinGamut(popupWid);
  assert.equal(before.wgpuGamutApplied, true, 'popup on WebGPU P3 must have wgpuGamutApplied === true');
  assert.equal(before.surfaceGamutP3, 1, 'popup on WebGPU P3 must have surfaceGamutP3 === 1');

  // Trigger runtime fallbackToWebGL2 via GLSL-only shaderCreate
  assert.equal(env.H.shaderCreate(88, 'vec4 invar_frag(vec2 uv){return vec4(1.0);}'), 1);
  assert.equal(env.H.backendKind(), 'webgl2', 'must fall back to WebGL2');
  assert.ok(popupGlRefs.length >= 1, 'popup must be rebuilt on WebGL2');

  const after = env.H._debugWinGamut(popupWid);
  assert.equal(after.wgpuGamutApplied, false, 'popup after fallbackToWebGL2 must reset wgpuGamutApplied === false');
  assert.equal(after.glGamutApplied, true, 'popup after fallbackToWebGL2 must apply WebGL2 P3');
  assert.equal(after.surfaceGamutP3, 1, 'popup after fallbackToWebGL2 must report surfaceGamutP3 === 1');
  const pgl = popupGlRefs[popupGlRefs.length - 1];
  assert.equal(pgl.drawingBufferColorSpace, 'display-p3', 'popup WebGL2 context must configure display-p3');
  assert.equal(pgl.unpackColorSpace, 'display-p3', 'popup WebGL2 context must set unpackColorSpace display-p3');
  env.H.stop();
});

test('Display P3 gamut change invalidates glassSlots, blPyCache & solidBundle, fixes 1->0 fallback, avoids sRGB no-op redraw, and enforces gamutP3 slot/blur guards', async () => {
  // 1) WebGPU invalidation + 1->0 failure fallback + sRGB no-op guard + wgpuSlotSame/matchesWgpuBlur gamutP3 guard
  {
    const mm = makeMockMatchMedia(false);
    let rejectP3 = false;
    const origGpu = makeMockGpu();
    const env = createEnv({
      search: '?INVAR_WEB_BACKEND=webgpu',
      mockGpu: origGpu,
      windowExtra: { matchMedia: mm.matchMedia },
      hostInstrument: (src) => src.replace(
        'globalThis.__mbhost = H;',
        'H._debugWgpuCaches = () => ({ slot0Valid: !!(wgpuWin && wgpuWin.glassSlots && wgpuWin.glassSlots[0] && wgpuWin.glassSlots[0].valid), blPyCache: wgpuWin ? wgpuWin.blPyCache : null, solidBundle: wgpuWin ? wgpuWin.solidBundle : null, cvOk: !!(wgpuWin && wgpuWin.cvOk), swapOk: !!(wgpuWin && wgpuWin.swapOk), surfaceGamutP3 }); ' +
        'H._seedWgpuCaches = (gp3) => { ' +
          'if (!wgpuWin.glassSlots) wgpuWin.glassSlots = Array.from({ length: GLASS_SLOTS }, () => ({ valid: false, refs: null, gamutP3: 0, tex: null, underN: 0, picked: 0, key: null, under: null, grab: null })); ' +
          'const s0 = wgpuWin.glassSlots[0]; s0.valid = true; s0.gamutP3 = gp3; s0.tex = {}; s0.underN = 0; s0.picked = 0; s0.key = [64, 64, 1, 0, 0, 0]; s0.under = new Float32Array(0); s0.refs = null; ' +
          's0.grab = { n: 0, gb: new Float32Array(4), shape: new Float32Array(0), rad: new Float32Array(0), edge: null, px0: 0, pb0: 0, w: 16, h: 16, top: 64, k: 0, sg: 0, sp: 0, contained: false, progressive: false, dualScale: false, dualW: 0, dualWsp: 0, through: false, visX: 0, visY: 0, visW: 0, visH: 0 }; ' +
          'wgpuWin.blPy = [{ view: {} }]; wgpuWin.blPyW = 64; wgpuWin.blPyH = 64; ' +
          'wgpuWin.blPyCache = { px0: 0, py0: 0, pb0: 0, w: 16, h: 16, sigma: 0, tw: 64, th: 64, sc: 1, blPyW: 64, blPyH: 64, k: 0, gamutP3: gp3, bits: new Float32Array(0) }; ' +
          'wgpuWin.solidBundle = { tag: 1 }; wgpuWin.cvOk = true; wgpuWin.swapOk = true; ' +
        '}; ' +
        'H._forceReapplyWgpuGamut = () => { wgpuGamutApplied = false; applyCurrentWinColorGamut(); }; ' +
        'H._debugWgpuCtx = () => wgpuWin && wgpuWin.ctx; ' +
        'H._resetUnderCounts = () => { underNowN = 0; underPicked = 0; underRowsN = 0; }; ' +
        'globalThis.__mbhost = H;'
      ),
      wgpuInstrument: (src) => src.replace(
        'function wgpuSlotSame(ww, m, key, start) {',
        'H._probeWgpuGuards = () => { ' +
          'H._resetUnderCounts(); ' +
          'const m = { n: 0, gb: new Float32Array(4), shape: new Float32Array(0), rad: new Float32Array(0), edge: null, px0: 0, pb0: 0, w: 16, h: 16, top: 64, k: 0, sg: 0, sp: 0, contained: false, progressive: false, dualScale: false, dualW: 0, dualWsp: 0, through: false, visX: 0, visY: 0, visW: 0, visH: 0 }; ' +
          'const slotHit = wgpuSlotSame(B.wgpuWin, m, [64, 64, 1, 0, 0, 0], 0) !== null; ' +
          'const blurHit = matchesWgpuBlur(B.wgpuWin, { px0: 0, py0: 0, pb0: 0, w: 16, h: 16, sigma: 0, bits: new Float32Array(0) }, 64, 64, 1); ' +
          'return [slotHit, blurHit]; ' +
        '}; ' +
        'function wgpuSlotSame(ww, m, key, start) {'
      ),
    });
    await env.H.renderInitAsync(64, 64, 1);
    assert.equal(env.H.backendKind(), 'webgpu');

    let reqFrames = 0;
    const origReq = env.H.requestFrame;
    env.H.requestFrame = () => { reqFrames++; return origReq(); };

    // Wrap canvas WebGPU context configure so we can toggle display-p3 rejection mid-session
    const wgpuCtx = env.H._debugWgpuCtx();
    const origCfg = wgpuCtx.configure.bind(wgpuCtx);
    wgpuCtx.configure = (c) => {
      if (rejectP3 && c && c.colorSpace === 'display-p3') throw new TypeError('display-p3 unsupported');
      return origCfg(c);
    };

    // On sRGB display, setColorGamut(1) keeps surfaceGamutP3 === 0 -> no spurious invalidation or redraw
    env.H._seedWgpuCaches(0);
    reqFrames = 0;
    assert.equal(env.H.setColorGamut(1), true);
    assert.equal(env.H.surfaceGamut(), 0);
    let st = env.H._debugWgpuCaches();
    assert.equal(st.slot0Valid, true, 'sRGB no-op must not invalidate wgpu glassSlots');
    assert.notEqual(st.blPyCache, null, 'sRGB no-op must not invalidate wgpu blPyCache');
    assert.notEqual(st.solidBundle, null, 'sRGB no-op must not invalidate wgpu solidBundle');
    assert.equal(st.cvOk, true);
    assert.equal(st.swapOk, true);
    assert.equal(reqFrames, 0, 'sRGB no-op must not trigger spurious requestFrame');

    // Flip display to P3 (0 -> 1): must invalidate glassSlots, blPyCache, solidBundle, cvOk, swapOk & requestFrame
    mm.setP3(true);
    assert.equal(env.H.surfaceGamut(), 1);
    st = env.H._debugWgpuCaches();
    assert.equal(st.slot0Valid, false, '0->1 must invalidate wgpu glassSlots');
    assert.equal(st.blPyCache, null, '0->1 must clear wgpu blPyCache');
    assert.equal(st.solidBundle, null, '0->1 must clear wgpu solidBundle');
    assert.equal(st.cvOk, false);
    assert.equal(st.swapOk, false);
    assert.equal(reqFrames, 1, '0->1 must request redraw once');

    // Defense-in-depth: stale sRGB (0) caches must NOT hit wgpuSlotSame / matchesWgpuBlur on P3 surface, while P3 (1) MUST hit
    env.H._seedWgpuCaches(0);
    assert.deepEqual([...env.H._probeWgpuGuards()], [false, false], 'stale gamutP3=0 must NOT hit on WebGPU P3 surface');
    env.H._seedWgpuCaches(1);
    assert.deepEqual([...env.H._probeWgpuGuards()], [true, true], 'matching gamutP3=1 must hit on WebGPU P3 surface');

    // Flip display back to sRGB (1 -> 0): must invalidate all caches again
    env.H._seedWgpuCaches(1);
    reqFrames = 0;
    mm.setP3(false);
    assert.equal(env.H.surfaceGamut(), 0);
    st = env.H._debugWgpuCaches();
    assert.equal(st.slot0Valid, false, '1->0 must invalidate wgpu glassSlots');
    assert.equal(st.blPyCache, null, '1->0 must clear wgpu blPyCache');
    assert.equal(st.solidBundle, null, '1->0 must clear wgpu solidBundle');
    assert.equal(st.cvOk, false);
    assert.equal(st.swapOk, false);
    assert.equal(reqFrames, 1, '1->0 must request redraw once');

    // 1 -> 0 failure fallback (want === 1, configure('display-p3') throws while prevP3 === 1):
    // must STILL invalidate because surfaceGamutP3 !== prevP3
    mm.setP3(true);
    assert.equal(env.H.surfaceGamut(), 1);
    env.H._seedWgpuCaches(1);
    reqFrames = 0;
    rejectP3 = true;
    env.H._forceReapplyWgpuGamut();
    assert.equal(env.H.surfaceGamut(), 0);
    st = env.H._debugWgpuCaches();
    assert.equal(st.slot0Valid, false, '1->0 failure fallback must invalidate wgpu glassSlots');
    assert.equal(st.blPyCache, null, '1->0 failure fallback must clear wgpu blPyCache');
    assert.equal(st.solidBundle, null, '1->0 failure fallback must clear wgpu solidBundle');
    assert.equal(st.cvOk, false);
    assert.equal(st.swapOk, false);
    assert.equal(reqFrames, 1);

    // 0 -> 0 failure when want === 1 & rejectP3 === true: no spurious invalidation
    env.H._seedWgpuCaches(0);
    reqFrames = 0;
    env.H._forceReapplyWgpuGamut();
    assert.equal(env.H.surfaceGamut(), 0);
    st = env.H._debugWgpuCaches();
    assert.equal(st.slot0Valid, true, '0->0 rejected P3 configure must not spuriously invalidate wgpu glassSlots');
    assert.notEqual(st.blPyCache, null);
    assert.equal(reqFrames, 0);
    env.H.stop();
  }

  // 2) WebGL2 invalidation + gamutP3 defense-in-depth guards on slotSame & matchesBlur
  {
    const mm = makeMockMatchMedia(true);
    const env = createEnv({
      search: '?INVAR_WEB_BACKEND=webgl2',
      glColorSpaceMode: 'supported',
      windowExtra: { matchMedia: mm.matchMedia },
      hostInstrument: (src) => src.replace(
        'globalThis.__mbhost = H;',
        'H._debugGlCaches = () => ({ slot0Valid: !!glassSlots[0].valid, slot0Gamut: glassSlots[0].gamutP3, blPyCache, cvOk, progGen, surfaceGamutP3 }); ' +
        'H._seedGlCaches = (gp3) => { ' +
          'glassSlots[0].valid = true; glassSlots[0].gamutP3 = gp3; glassSlots[0].underN = 0; glassSlots[0].picked = 0; ' +
          'glassSlots[0].key = [64, 64, 1, 0, 0, 0]; glassSlots[0].under = new Float32Array(0); glassSlots[0].refs = null; ' +
          'glassSlots[0].grab = { n: 0, gb: new Float32Array(4), shape: new Float32Array(0), rad: new Float32Array(0), edge: null, px0: 0, pb0: 0, w: 16, h: 16, top: 64, k: 0, sg: 0, sp: 0, contained: false, progressive: false, dualScale: false, dualW: 0, dualWsp: 0, through: false, visX: 0, visY: 0, visW: 0, visH: 0 }; ' +
          'blPy = [{ t: {} }]; blPyW = 64; blPyH = 64; ' +
          'blPyCache = { px0: 0, py0: 0, pb0: 0, w: 16, h: 16, sigma: 0, tw: 64, th: 64, sc: 1, blPyW: 64, blPyH: 64, k: 0, gamutP3: gp3, bits: new Float32Array(0) }; ' +
          'cvOk = true; ' +
        '}; ' +
        'H._probeGlGuards = () => { ' +
          'underNowN = 0; underPicked = 0; underRowsN = 0; ' +
          'const m = { n: 0, gb: new Float32Array(4), shape: new Float32Array(0), rad: new Float32Array(0), edge: null, px0: 0, pb0: 0, w: 16, h: 16, top: 64, k: 0, sg: 0, sp: 0, contained: false, progressive: false, dualScale: false, dualW: 0, dualWsp: 0, through: false, visX: 0, visY: 0, visW: 0, visH: 0 }; ' +
          'const slotHit = slotSame(m, [64, 64, 1, 0, 0, 0], 0) !== null; ' +
          'const blurHit = matchesBlur({ px0: 0, py0: 0, pb0: 0, w: 16, h: 16, sigma: 0, bits: new Float32Array(0) }, 64, 64, 1); ' +
          'return { slotHit, blurHit }; ' +
        '}; ' +
        'globalThis.__mbhost = H;'
      ),
    });
    env.H.renderInit(64, 64, 1);
    let reqFrames = 0;
    const origReq = env.H.requestFrame;
    env.H.requestFrame = () => { reqFrames++; return origReq(); };

    // Seed caches tagged sRGB (0) and verify guards accept matching gamut (0)
    env.H._seedGlCaches(0);
    assert.deepEqual({ ...env.H._probeGlGuards() }, { slotHit: true, blurHit: true }, 'matching gamutP3=0 must hit slotSame & matchesBlur');

    // Switch sRGB -> P3 (0 -> 1): must invalidate glassSlots, blPyCache, cvOk, increment progGen, requestFrame
    const genBefore = env.H._debugGlCaches().progGen;
    reqFrames = 0;
    assert.equal(env.H.setColorGamut(1), true);
    assert.equal(env.H.surfaceGamut(), 1);
    let st = env.H._debugGlCaches();
    assert.equal(st.slot0Valid, false, 'WebGL2 0->1 must invalidate glassSlots');
    assert.equal(st.blPyCache, null, 'WebGL2 0->1 must clear blPyCache');
    assert.equal(st.cvOk, false);
    assert.equal(st.progGen, genBefore + 1);
    assert.equal(reqFrames, 1);

    // Defense-in-depth: artificially seed stale sRGB (0) caches while surfaceGamutP3 === 1 -> MUST MISS
    env.H._seedGlCaches(0);
    assert.deepEqual({ ...env.H._probeGlGuards() }, { slotHit: false, blurHit: false }, 'stale gamutP3=0 must NOT hit on P3 surface');

    // Seed matching P3 (1) caches -> MUST HIT, then switch P3 -> sRGB (1 -> 0) -> MUST INVALIDATE
    env.H._seedGlCaches(1);
    assert.deepEqual({ ...env.H._probeGlGuards() }, { slotHit: true, blurHit: true }, 'matching gamutP3=1 must hit on P3 surface');
    const genBefore2 = env.H._debugGlCaches().progGen;
    reqFrames = 0;
    mm.setP3(false);
    assert.equal(env.H.surfaceGamut(), 0);
    st = env.H._debugGlCaches();
    assert.equal(st.slot0Valid, false, 'WebGL2 1->0 must invalidate glassSlots');
    assert.equal(st.blPyCache, null, 'WebGL2 1->0 must clear blPyCache');
    assert.equal(st.cvOk, false);
    assert.equal(st.progGen, genBefore2 + 1);
    assert.equal(reqFrames, 1, 'WebGL2 1->0 must request redraw once');

    // Defense-in-depth: artificially seed stale P3 (1) caches while surfaceGamutP3 === 0 -> MUST MISS
    env.H._seedGlCaches(1);
    assert.deepEqual({ ...env.H._probeGlGuards() }, { slotHit: false, blurHit: false }, 'stale gamutP3=1 must NOT hit on sRGB surface');
    env.H.stop();
  }

  // 3) WebGL2 readonly-srgb no-op: setColorGamut(1) fails silently -> prevP3 === surfaceGamutP3 === 0 -> no spurious invalidation
  {
    const mm = makeMockMatchMedia(true);
    const env = createEnv({
      search: '?INVAR_WEB_BACKEND=webgl2',
      glColorSpaceMode: 'readonly-srgb',
      windowExtra: { matchMedia: mm.matchMedia },
      hostInstrument: (src) => src.replace(
        'globalThis.__mbhost = H;',
        'H._debugGlCaches = () => ({ slot0Valid: !!glassSlots[0].valid, blPyCache, cvOk, progGen }); ' +
        'H._seedGlCaches = () => { glassSlots[0].valid = true; blPyCache = { gamutP3: 0 }; cvOk = true; }; ' +
        'globalThis.__mbhost = H;'
      ),
    });
    env.H.renderInit(64, 64, 1);
    let reqFrames = 0;
    const origReq = env.H.requestFrame;
    env.H.requestFrame = () => { reqFrames++; return origReq(); };
    env.H._seedGlCaches();
    const gen0 = env.H._debugGlCaches().progGen;
    assert.equal(env.H.setColorGamut(1), true);
    assert.equal(env.H.surfaceGamut(), 0);
    const st = env.H._debugGlCaches();
    assert.equal(st.slot0Valid, true, 'readonly-srgb no-op must not invalidate glassSlots');
    assert.notEqual(st.blPyCache, null, 'readonly-srgb no-op must not clear blPyCache');
    assert.equal(st.cvOk, true);
    assert.equal(st.progGen, gen0);
    assert.equal(reqFrames, 0);
    env.H.stop();
  }
});

test('Display P3 default OFF: flipping (color-gamut: p3) attaches zero listeners, zero configures, and zero main/popup RAF scheduling', async () => {
  const makeSpyMatchMedia = (initialP3) => {
    let p3 = !!initialP3;
    const listeners = new Set();
    let p3Queries = 0;
    const mq = {
      media: '(color-gamut: p3)',
      get matches() { return p3; },
      addEventListener(type, fn) { if (type === 'change') listeners.add(fn); },
      removeEventListener(type, fn) { if (type === 'change') listeners.delete(fn); },
    };
    const matchMedia = (q) => {
      if (q === '(color-gamut: p3)') { p3Queries++; return mq; }
      return { media: q, matches: false, addEventListener() {}, removeEventListener() {} };
    };
    const setP3 = (v) => {
      p3 = !!v;
      for (const fn of [...listeners]) fn({ matches: p3, media: '(color-gamut: p3)' });
    };
    return {
      matchMedia,
      setP3,
      get p3Queries() { return p3Queries; },
      get activeListeners() { return listeners.size; },
    };
  };

  for (const backend of ['webgpu', 'webgl2']) {
    const mainMm = makeSpyMatchMedia(false);
    const popupMm = makeSpyMatchMedia(false);
    const cfgs = [];
    let mainRafCalls = 0;
    let popupRafCalls = 0;
    const env = createEnv({
      search: `?INVAR_WEB_BACKEND=${backend}`,
      mockGpu: backend === 'webgpu' ? makeMockGpu() : null,
      wgpuConfigureLog: cfgs,
      glColorSpaceMode: 'supported',
      windowExtra: { matchMedia: mainMm.matchMedia },
    });
    const origMainRaf = env.win.requestAnimationFrame.bind(env.win);
    env.win.requestAnimationFrame = (fn) => { mainRafCalls++; return origMainRaf(fn); };

    env.win.open = () => {
      const pBody = {
        tagName: 'BODY', children: [], style: { cssText: '' },
        appendChild(ch) { this.children.push(ch); ch.parentNode = this; return ch; },
        insertBefore(ch, ref) {
          const i = this.children.indexOf(ref);
          if (i < 0) this.children.push(ch); else this.children.splice(i, 0, ch);
          ch.parentNode = this; return ch;
        },
        removeChild(ch) { const i = this.children.indexOf(ch); if (i >= 0) this.children.splice(i, 1); ch.parentNode = null; },
        replaceChild(next, old) {
          const i = this.children.indexOf(old);
          if (i >= 0) { old.parentNode = null; next.parentNode = this; this.children[i] = next; }
          return old;
        },
      };
      const pDoc = {
        title: '', body: pBody, head: { appendChild() {}, style: {} },
        documentElement: { style: {} },
        createElement: (tag) => env.document.createElement(tag),
        getElementById: (id) => pBody.children.find((el) => el.id === id) || null,
        addEventListener() {},
      };
      return {
        document: pDoc, closed: false, devicePixelRatio: 1,
        innerWidth: 200, innerHeight: 160,
        matchMedia: popupMm.matchMedia,
        addEventListener() {}, removeEventListener() {},
        requestAnimationFrame: (fn) => { popupRafCalls++; return origMainRaf(fn); },
        cancelAnimationFrame() {},
        focus() {},
        close() { this.closed = true; },
      };
    };

    env.H.run(`default-off-p3-${backend}`, () => drawOneRect(env.H), () => {}, () => {}, () => {}, () => {});
    await env.H.ready;
    await flushMicrotasks(12);
    assert.equal(env.H.backendKind(), backend);
    const popupWid = env.H.windows(1, 0, JSON.stringify({ w: 200, h: 160 }));
    assert.ok(popupWid > 0, `${backend}: popup opened`);
    while (env.rafs.length > 0) env.rafs.shift()(16);
    await flushMicrotasks(6);

    // Default OFF: zero (color-gamut: p3) listeners on main and popup
    assert.equal(mainMm.activeListeners, 0, `${backend}: default OFF must attach 0 main P3 listeners`);
    assert.equal(popupMm.activeListeners, 0, `${backend}: default OFF must attach 0 popup P3 listeners`);

    const cfg0 = cfgs.length, mainRaf0 = mainRafCalls, popupRaf0 = popupRafCalls;
    mainMm.setP3(true);
    mainMm.setP3(false);
    popupMm.setP3(true);
    popupMm.setP3(false);
    assert.equal(cfgs.length, cfg0, `${backend}: default OFF flip must not reconfigure WebGPU`);
    assert.equal(mainRafCalls, mainRaf0, `${backend}: default OFF flip must schedule 0 main RAFs`);
    assert.equal(popupRafCalls, popupRaf0, `${backend}: default OFF flip must schedule 0 popup RAFs`);
    assert.equal(env.H.surfaceGamut(), 0);

    // Opt-in ON attaches listeners and reacts once; opt-out OFF unbinds all listeners cleanly
    assert.equal(env.H.setColorGamut(1), true);
    assert.equal(mainMm.activeListeners, 1, `${backend}: opt-in must attach main P3 listener`);
    assert.equal(popupMm.activeListeners, 1, `${backend}: opt-in must attach popup P3 listener`);
    mainMm.setP3(true);
    assert.equal(env.H.surfaceGamut(), 1);
    while (env.rafs.length > 0) env.rafs.shift()(32);

    assert.equal(env.H.setColorGamut(0), true);
    assert.equal(env.H.surfaceGamut(), 0);
    assert.equal(mainMm.activeListeners, 0, `${backend}: opt-out must unbind main P3 listener`);
    assert.equal(popupMm.activeListeners, 0, `${backend}: opt-out must unbind popup P3 listener`);
    while (env.rafs.length > 0) env.rafs.shift()(48);

    const cfg1 = cfgs.length, mainRaf1 = mainRafCalls, popupRaf1 = popupRafCalls;
    mainMm.setP3(false);
    mainMm.setP3(true);
    popupMm.setP3(true);
    popupMm.setP3(false);
    assert.equal(cfgs.length, cfg1, `${backend}: post opt-out flip must not reconfigure WebGPU`);
    assert.equal(mainRafCalls, mainRaf1, `${backend}: post opt-out flip must schedule 0 main RAFs`);
    assert.equal(popupRafCalls, popupRaf1, `${backend}: post opt-out flip must schedule 0 popup RAFs`);
    env.H.stop();
  }
});

test('Display P3 WebGL2 contextRestored: clears popup static-image copies, invalidates popup caches, and isolates popup e.gamutP3', async () => {
  const mmMain = makeMockMatchMedia(true);
  const mmPopup = makeMockMatchMedia(false);
  const popupUGamuts = new Map();
  let popupRafCalls = 0;
  const env = createEnv({
    search: '?INVAR_WEB_BACKEND=webgl2',
    glColorSpaceMode: 'supported',
    windowExtra: {
      matchMedia: mmMain.matchMedia,
      createImageBitmap: async () => ({ width: 4, height: 4, close() {} }),
    },
    hostInstrument: (src) => src.replace(
      'globalThis.__mbhost = H;',
      'H._debugImg = (id) => { const im = images.get(id); return im ? { state: im.state, gamutP3: im.gamutP3 } : null; }; ' +
      'H._setImgGamutForTest = (id, v) => { const im = images.get(id); if (im) im.gamutP3 = v; }; ' +
      'H._debugPopupCopy = (wid, tid) => { const s = wins[wid]; const e = s && s.texs ? s.texs.get(tid) : null; return e ? { hasTex: !!e.tex, gamutP3: e.gamutP3 } : null; }; ' +
      'H._debugPopupCaches = (wid) => { const s = wins[wid]; return s ? { cvOk: !!s.cvOk, blPyCache: s.blPyCache, slot0Valid: !!(s.glassSlots && s.glassSlots[0] && s.glassSlots[0].valid) } : null; }; ' +
      'H._seedPopupCachesForImg = (wid, tid) => { const s = wins[wid]; s.cvOk = true; s.blPyCache = { tag: 1 }; s.glassSlots[0].valid = true; s.glassSlots[0].picked = 1; s.glassSlots[0].under = new Float32Array(INST); s.glassSlots[0].under[20] = Math.fround(tid); }; ' +
      'H._presentInPopup = (wid, buf, n, dirtyRect = null) => inWin(wid, () => { if (dirtyRect) H.renderDirty(dirtyRect[0], dirtyRect[1], dirtyRect[2], dirtyRect[3]); H.present(buf, n, 0, 0, 0); }); ' +
      'globalThis.__mbhost = H;'
    ),
  });

  // Track main canvas webglcontextlost / webglcontextrestored listeners
  const canvasListeners = new Map();
  const origAddEL = env.initialCanvas.addEventListener.bind(env.initialCanvas);
  env.initialCanvas.addEventListener = (type, fn, opts) => {
    if (!canvasListeners.has(type)) canvasListeners.set(type, []);
    canvasListeners.get(type).push(fn);
    return origAddEL(type, fn, opts);
  };

  let nextPopupIdx = 0;
  env.win.open = () => {
    const idx = ++nextPopupIdx;
    popupUGamuts.set(idx, []);
    const pBody = {
      tagName: 'BODY', children: [], style: { cssText: '' },
      appendChild(ch) { this.children.push(ch); ch.parentNode = this; return ch; },
      insertBefore(ch, ref) {
        const i = this.children.indexOf(ref);
        if (i < 0) this.children.push(ch); else this.children.splice(i, 0, ch);
        ch.parentNode = this; return ch;
      },
      removeChild(ch) { const i = this.children.indexOf(ch); if (i >= 0) this.children.splice(i, 1); ch.parentNode = null; },
      replaceChild(next, old) {
        const i = this.children.indexOf(old);
        if (i >= 0) { old.parentNode = null; next.parentNode = this; this.children[i] = next; }
        return old;
      },
    };
    const pDoc = {
      title: '', body: pBody, head: { appendChild() {}, style: {} },
      documentElement: { style: {} },
      createElement: (tag) => {
        const el = env.document.createElement(tag);
        if (tag === 'canvas') {
          const origGC = el.getContext.bind(el);
          el.getContext = (k, opts) => {
            const ctx = origGC(k, opts);
            if (k === 'webgl2' && ctx) {
              const origGetLoc = ctx.getUniformLocation.bind(ctx);
              ctx.getUniformLocation = (p, name) => {
                const loc = origGetLoc(p, name);
                if (name === 'u_gamut' && loc) return { __name: 'u_gamut', loc };
                return loc;
              };
              const origU1f = ctx.uniform1f.bind(ctx);
              ctx.uniform1f = (loc, val) => {
                if (loc && loc.__name === 'u_gamut') {
                  popupUGamuts.get(idx).push(val);
                  return origU1f(loc.loc, val);
                }
                return origU1f(loc, val);
              };
            }
            return ctx;
          };
        }
        return el;
      },
      getElementById: (id) => pBody.children.find((el) => el.id === id) || null,
      addEventListener() {},
    };
    return {
      document: pDoc, closed: false, devicePixelRatio: 1,
      innerWidth: 200, innerHeight: 160,
      matchMedia: mmPopup.matchMedia,
      addEventListener() {}, removeEventListener() {},
      requestAnimationFrame: (fn) => { popupRafCalls++; return env.win.requestAnimationFrame(fn); },
      cancelAnimationFrame() {},
      focus() {},
      close() { this.closed = true; },
    };
  };

  env.H.run('popup-ctx-restore-p3', () => drawOneRect(env.H), () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  await flushMicrotasks(8);
  assert.equal(env.H.backendKind(), 'webgl2');
  assert.equal(env.H.setColorGamut(1), true);
  assert.equal(env.H.surfaceGamut(), 1, 'main window on P3 display');

  const popupWid = env.H.windows(1, 0, JSON.stringify({ w: 200, h: 160 }));
  assert.ok(popupWid > 0, 'sRGB popup opened');
  while (env.rafs.length > 0) env.rafs.shift()(16);

  // Upload bitmap image while main WebGL2 is P3 -> im.gamutP3 === 1
  const imgId = env.H.imageLoadBytes(new Uint8Array([0x89, 0x50, 0x4e, 0x47, 1, 2, 3, 4]), 0);
  const info = new Int32Array(4);
  for (let i = 0; i < 40 && env.H.imageInfo(imgId, info) !== 1; i++) {
    await flushMicrotasks(4);
    await new Promise((r) => setImmediate(r));
  }
  assert.equal(env.H.imageInfo(imgId, info), 1);
  assert.equal(env.H._debugImg(imgId).gamutP3, 1, 'main P3 WebGL2 image must have gamutP3 === 1');

  let drawX = 0;
  const drawImgInPopup = (wid, popupIdx) => {
    popupUGamuts.get(popupIdx).length = 0;
    const pic = new Float64Array(64);
    pic[0] = (drawX++ & 1); pic[1] = 0; pic[2] = 32; pic[3] = 32; pic[5] = 4;
    pic[8] = 1; pic[9] = 1; pic[10] = 1; pic[11] = 1;
    pic[14] = 1; pic[15] = 1; pic[20] = imgId;
    pic[16] = -1e9; pic[17] = -1e9; pic[18] = 1e9; pic[19] = 1e9;
    env.H._presentInPopup(wid, pic, 1);
    return popupUGamuts.get(popupIdx).slice();
  };

  // Draw static image in sRGB popup -> caches copy with e.gamutP3 === 1 and sends u_gamut === 2 (P3->sRGB)
  const g1 = drawImgInPopup(popupWid, 1);
  const copy1 = env.H._debugPopupCopy(popupWid, imgId);
  assert.equal(copy1 && copy1.hasTex, true, 'popup must cache static image copy');
  assert.equal(copy1.gamutP3, 1, 'popup static image copy must record gamutP3 === 1');
  assert.ok(g1.includes(2), `sRGB popup drawing P3 copy must send u_gamut=2 (got ${JSON.stringify(g1)})`);

  // Defense-in-depth isolation: popup copy e.gamutP3 takes precedence over mutated main im.gamutP3
  env.H._setImgGamutForTest(imgId, 0);
  const gIso = drawImgInPopup(popupWid, 1);
  assert.ok(gIso.includes(2), `popup cached e.gamutP3=1 must take precedence over main im.gamutP3=0 (got ${JSON.stringify(gIso)})`);
  env.H._setImgGamutForTest(imgId, 1);

  // Move main window to sRGB display, flush RAF so popup is idle, seed popup caches referencing imgId, then trigger webglcontextlost + restored
  mmMain.setP3(false);
  assert.equal(env.H.surfaceGamut(), 0, 'main moved to sRGB');
  while (env.rafs.length > 0) env.rafs.shift()(32);
  env.H._seedPopupCachesForImg(popupWid, imgId);
  const rafBeforeRestore = popupRafCalls;

  for (const fn of (canvasListeners.get('webglcontextlost') || [])) fn({ preventDefault() {} });
  for (const fn of (canvasListeners.get('webglcontextrestored') || [])) fn({});

  // Immediately after contextRestored: old popup copy removed, popup glass/blur/cvOk invalidated, popup scheduled
  assert.equal(env.H._debugPopupCopy(popupWid, imgId), null, 'contextRestored must drop stale popup static-image copy');
  const pCaches = env.H._debugPopupCaches(popupWid);
  assert.equal(pCaches.cvOk, false, 'contextRestored must invalidate popup cvOk');
  assert.equal(pCaches.blPyCache, null, 'contextRestored must invalidate popup blPyCache');
  assert.equal(pCaches.slot0Valid, false, 'contextRestored must invalidate popup glassSlots referencing restored imgId');
  assert.ok(popupRafCalls > rafBeforeRestore, 'contextRestored must schedule popup redraw');

  // Wait for async re-decode on sRGB main context -> im.gamutP3 becomes 0
  for (let i = 0; i < 40 && env.H.imageInfo(imgId, info) !== 1; i++) {
    await flushMicrotasks(4);
    await new Promise((r) => setImmediate(r));
  }
  assert.equal(env.H.imageInfo(imgId, info), 1);
  assert.equal(env.H._debugImg(imgId).gamutP3, 0, 're-decoded image on sRGB main must have gamutP3 === 0');

  // Popup redraws and rebuilds fresh copy with e.gamutP3 === 0 -> sends u_gamut === 0 (no stale P3->sRGB shift)
  const g2 = drawImgInPopup(popupWid, 1);
  const copy2 = env.H._debugPopupCopy(popupWid, imgId);
  assert.equal(copy2 && copy2.hasTex, true, 'popup must rebuild static image copy after restore');
  assert.equal(copy2.gamutP3, 0, 'rebuilt popup static image copy must record gamutP3 === 0');
  assert.ok(g2.includes(0) && !g2.includes(2), `rebuilt sRGB copy on sRGB popup must send u_gamut=0 (got ${JSON.stringify(g2)})`);

  // Newly opened popup also gets gamutP3 === 0 and u_gamut === 0
  const popupWid2 = env.H.windows(1, 0, JSON.stringify({ w: 200, h: 160 }));
  assert.ok(popupWid2 > 0);
  const g3 = drawImgInPopup(popupWid2, 2);
  const copy3 = env.H._debugPopupCopy(popupWid2, imgId);
  assert.equal(copy3 && copy3.gamutP3, 0, 'new popup static image copy must record gamutP3 === 0');
  assert.ok(g3.includes(0) && !g3.includes(2), `new sRGB popup must send u_gamut=0 (got ${JSON.stringify(g3)})`);
  env.H.stop();
});

test('invalidatePopupImage: main-only image decode preserves unrelated popup cvOk, blPyCache & partial scissor while invalidating referencing popups', async () => {
  const popupScissors = new Map();
  let nextPopupIdx = 0;
  const env = createEnv({
    search: '?INVAR_WEB_BACKEND=webgl2',
    glColorSpaceMode: 'supported',
    windowExtra: {
      createImageBitmap: async () => ({ width: 4, height: 4, close() {} }),
    },
    hostInstrument: (src) => src.replace(
      'globalThis.__mbhost = H;',
      'H._debugPopupState = (wid) => { const s = wins[wid]; return s ? { cvOk: !!s.cvOk, blPyCache: s.blPyCache, slot0Valid: !!(s.glassSlots && s.glassSlots[0] && s.glassSlots[0].valid), hasTex: (tid) => !!(s.texs && s.texs.has(tid)) } : null; }; ' +
      'H._setPopupBlPy = (wid, obj) => { wins[wid].blPyCache = obj; }; ' +
      'H._seedPopupGlassRef = (wid, tid) => { const s = wins[wid]; s.cvOk = true; s.glassSlots[0].valid = true; s.glassSlots[0].picked = 1; s.glassSlots[0].under = new Float32Array(INST); s.glassSlots[0].under[20] = Math.fround(tid); }; ' +
      'H._presentInPopup = (wid, buf, n, dirtyRect = null) => inWin(wid, () => { if (dirtyRect) H.renderDirty(dirtyRect[0], dirtyRect[1], dirtyRect[2], dirtyRect[3]); H.present(buf, n, 0, 0, 0); }); ' +
      'H._callInvalidatePopupImage = (tid) => invalidatePopupImage(tid); ' +
      'globalThis.__mbhost = H;'
    ),
  });

  env.win.open = () => {
    const idx = ++nextPopupIdx;
    popupScissors.set(idx, []);
    const pBody = {
      tagName: 'BODY', children: [], style: { cssText: '' },
      appendChild(ch) { this.children.push(ch); ch.parentNode = this; return ch; },
      insertBefore(ch, ref) {
        const i = this.children.indexOf(ref);
        if (i < 0) this.children.push(ch); else this.children.splice(i, 0, ch);
        ch.parentNode = this; return ch;
      },
      removeChild(ch) { const i = this.children.indexOf(ch); if (i >= 0) this.children.splice(i, 1); ch.parentNode = null; },
      replaceChild(next, old) {
        const i = this.children.indexOf(old);
        if (i >= 0) { old.parentNode = null; next.parentNode = this; this.children[i] = next; }
        return old;
      },
    };
    const pDoc = {
      title: '', body: pBody, head: { appendChild() {}, style: {} },
      documentElement: { style: {} },
      createElement: (tag) => {
        const el = env.document.createElement(tag);
        if (tag === 'canvas') {
          const origGC = el.getContext.bind(el);
          el.getContext = (k, opts) => {
            const ctx = origGC(k, opts);
            if (k === 'webgl2' && ctx) {
              const origScissor = ctx.scissor.bind(ctx);
              ctx.scissor = (x, y, w, h) => {
                popupScissors.get(idx).push([x, y, w, h]);
                return origScissor(x, y, w, h);
              };
            }
            return ctx;
          };
        }
        return el;
      },
      getElementById: (id) => pBody.children.find((el) => el.id === id) || null,
      addEventListener() {},
    };
    return {
      document: pDoc, closed: false, devicePixelRatio: 1,
      innerWidth: 200, innerHeight: 160,
      addEventListener() {}, removeEventListener() {},
      requestAnimationFrame: (fn) => env.win.requestAnimationFrame(fn),
      cancelAnimationFrame() {},
      focus() {},
      close() { this.closed = true; },
    };
  };

  env.H.run('popup-unrelated-img-decode', () => drawOneRect(env.H), () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  await flushMicrotasks(8);
  assert.equal(env.H.backendKind(), 'webgl2');
  assert.equal(env.H.surfaceGamut(), 0, 'default sRGB');

  const unrelatedWid = env.H.windows(1, 0, JSON.stringify({ w: 200, h: 160 }));
  const affectedWid = env.H.windows(1, 0, JSON.stringify({ w: 200, h: 160 }));
  assert.ok(unrelatedWid > 0 && affectedWid > 0);
  while (env.rafs.length > 0) env.rafs.shift()(16);

  // Warm unrelated popup (frame 1 cold whole -> frame 2 partial-dirty creates cv backing with cvOk === true)
  const makeTwoRects = (x1) => {
    const buf = new Float64Array(128);
    buf[0] = 10; buf[1] = 10; buf[2] = 16; buf[3] = 16; buf[5] = 0; buf[8] = 1; buf[11] = 1;
    buf[16] = -1e9; buf[17] = -1e9; buf[18] = 1e9; buf[19] = 1e9;
    buf[64] = x1; buf[65] = 80; buf[66] = 16; buf[67] = 16; buf[69] = 0; buf[72] = 0; buf[73] = 1; buf[75] = 1;
    buf[80] = -1e9; buf[81] = -1e9; buf[82] = 1e9; buf[83] = 1e9;
    return buf;
  };
  env.H._presentInPopup(unrelatedWid, makeTwoRects(20), 2);
  env.H._presentInPopup(unrelatedWid, makeTwoRects(22), 2, [20, 80, 20, 16]);
  const blSentinel = { sentinel: 'unrelated-blPyCache' };
  env.H._setPopupBlPy(unrelatedWid, blSentinel);
  assert.equal(env.H._debugPopupState(unrelatedWid).cvOk, true, 'unrelated popup warmed cvOk === true');

  // Main window loads & decodes BOTH a RAW image and an ImageBitmap image that the unrelated popup never uses
  const rawBytes = new Uint8Array(16 + 4 * 4 * 4);
  rawBytes.set([0x4d, 0x42, 0x52, 0x41, 0x57, 0x50, 0x52, 0x45], 0);
  const dv = new DataView(rawBytes.buffer);
  dv.setUint32(8, 4, true);
  dv.setUint32(12, 4, true);
  const rawId = env.H.imageLoadBytes(rawBytes, 0);
  const bmpId = env.H.imageLoadBytes(new Uint8Array([0x89, 0x50, 0x4e, 0x47, 1, 2, 3, 4]), 0);
  const info = new Int32Array(4);
  for (let i = 0; i < 40 && (env.H.imageInfo(rawId, info) !== 1 || env.H.imageInfo(bmpId, info) !== 1); i++) {
    await flushMicrotasks(4);
    await new Promise((r) => setImmediate(r));
  }
  assert.equal(env.H.imageInfo(rawId, info), 1);
  assert.equal(env.H.imageInfo(bmpId, info), 1);

  // Unrelated popup MUST keep cvOk === true and exact blPyCache reference
  const uState = env.H._debugPopupState(unrelatedWid);
  assert.equal(uState.cvOk, true, 'main-only RAW/bitmap decode must not clear unrelated popup cvOk');
  assert.equal(uState.blPyCache, blSentinel, 'main-only RAW/bitmap decode must not clear unrelated popup blPyCache');

  // Next small dirty present on unrelated popup MUST keep partial scissor (not full 200x160 redraw)
  popupScissors.get(1).length = 0;
  env.H._presentInPopup(unrelatedWid, makeTwoRects(24), 2, [22, 80, 20, 16]);
  const scCalls = popupScissors.get(1);
  assert.ok(scCalls.length > 0, 'unrelated popup partial dirty redraw must issue gl.scissor');
  assert.ok(scCalls.every(([, , w, h]) => w < 200 && h < 160),
    `unrelated popup must stay partial scissor (got ${JSON.stringify(scCalls)})`);

  // Affected popup holding cached tex copy of bmpId IS invalidated, while unrelated popup stays untouched
  const pic = new Float64Array(64);
  pic[0] = 0; pic[1] = 0; pic[2] = 16; pic[3] = 16; pic[5] = 4;
  pic[8] = 1; pic[9] = 1; pic[10] = 1; pic[11] = 1;
  pic[14] = 1; pic[15] = 1; pic[20] = bmpId;
  pic[16] = -1e9; pic[17] = -1e9; pic[18] = 1e9; pic[19] = 1e9;
  env.H._presentInPopup(affectedWid, pic, 1);
  env.H._presentInPopup(affectedWid, pic, 1, [0, 0, 16, 16]);
  env.H._setPopupBlPy(affectedWid, { sentinel: 'affected-blPyCache' });
  env.H._setPopupBlPy(unrelatedWid, blSentinel);
  assert.equal(env.H._debugPopupState(affectedWid).hasTex(bmpId), true);
  assert.equal(env.H._debugPopupState(affectedWid).cvOk, true);

  env.H._callInvalidatePopupImage(bmpId);
  assert.equal(env.H._debugPopupState(affectedWid).hasTex(bmpId), false, 'affected popup tex copy must be removed');
  assert.equal(env.H._debugPopupState(affectedWid).cvOk, false, 'affected popup cvOk must be invalidated');
  assert.equal(env.H._debugPopupState(affectedWid).blPyCache, null, 'affected popup blPyCache must be cleared');
  assert.equal(env.H._debugPopupState(unrelatedWid).cvOk, true, 'unrelated popup cvOk must remain true');
  assert.equal(env.H._debugPopupState(unrelatedWid).blPyCache, blSentinel, 'unrelated popup blPyCache must remain intact');

  // Affected popup referencing rawId only via glassSlots[0] IS also invalidated while unrelated popup stays untouched
  env.H._seedPopupGlassRef(affectedWid, rawId);
  env.H._setPopupBlPy(affectedWid, { sentinel: 'glass-ref-blPyCache' });
  env.H._callInvalidatePopupImage(rawId);
  assert.equal(env.H._debugPopupState(affectedWid).slot0Valid, false, 'affected popup glass slot must be invalidated');
  assert.equal(env.H._debugPopupState(affectedWid).cvOk, false, 'glass-referencing popup cvOk must be invalidated');
  assert.equal(env.H._debugPopupState(affectedWid).blPyCache, null, 'glass-referencing popup blPyCache must be cleared');
  assert.equal(env.H._debugPopupState(unrelatedWid).cvOk, true, 'unrelated popup cvOk still true');
  assert.equal(env.H._debugPopupState(unrelatedWid).blPyCache, blSentinel, 'unrelated popup blPyCache still intact');
  env.H.stop();
});

test('WebGPU atlas falls back on sync throw and async error-scope OOM, uses textureDimensions, and guards timeout/cancel/lost', async () => {
  const mkImageDataWindow = () => ({
    ImageData: class {
      constructor(a, b, c) {
        if (typeof a === 'number') {
          this.width = a; this.height = b; this.data = new Uint8ClampedArray(a * b * 4);
        } else {
          this.data = a; this.width = b; this.height = c;
        }
      }
    },
  });
  // 1. 2048x2048 2d-array sync throw -> shrinks to 1024 without recompiling invar-basic; all shaders use textureDimensions(u_atlas).
  {
    const texSizes = [];
    const destroyedSides = [];
    const shaderCodes = [];
    const writeOrigins = [];
    const copyExtents = [];
    const gpu = makeMockGpu({
      adapterLimits: { maxTextureDimension2D: 8192, maxTextureDimension3D: 2048 },
      deviceLimits: { maxTextureDimension2D: 8192, maxTextureDimension3D: 2048 },
      onCreateShaderModule: (desc) => { if (desc) shaderCodes.push({ label: desc.label, code: String(desc.code || '') }); },
      onCreateTexture: (desc) => {
        if (desc && Array.isArray(desc.size) && desc.size.length === 3 && desc.format === 'rgba8unorm' && desc.size[0] >= 256) {
          const side = desc.size[0];
          texSizes.push(Array.from(desc.size));
          if (side >= 2048) throw new Error('atlas size unsupported');
          return { createView: () => ({}), destroy() { destroyedSides.push(side); } };
        }
      },
    });
    const env = createEnv({
      search: '?INVAR_WEB_BACKEND=webgpu',
      mockGpu: gpu,
      rich2d: true,
      windowExtra: mkImageDataWindow(),
    });
    env.H.run('wgpu-atlas-fb', () => {}, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    assert.equal(ready.backend, 'webgpu');
    assert.deepEqual(texSizes, [[2048, 2048, 1], [1024, 1024, 1]]);
    assert.equal(env.H.atlasSize(false), 1024);
    assert.equal(env.H.atlasPagesMost(false), 32);
    const assertDynamicWgslAtlas = (mod, label) => {
      const code = mod.code;
      const samples = (code.match(/textureSampleLevel\(\s*u_atlas\s*,/g) || []).length;
      const dims = [...code.matchAll(/textureDimensions\(\s*u_atlas\s*\)/g)];
      assert.ok(samples > 0 && dims.length === samples, `${label}: every u_atlas sample pairs with textureDimensions`);
      assert.ok(!code.includes('MB_ATLAS_SIDE'), `${label}: MB_ATLAS_SIDE removed`);
      for (const m of dims) {
        const endRel = code.slice(m.index).search(/textureSampleLevel\(\s*u_atlas\s*,\s*s_atlas\s*,\s*uv\s*,\s*i32\(\s*layer\s*\)\s*,\s*0\.0\s*\)/);
        assert.ok(endRel > 0, `${label}: WGSL atlas sampling block present`);
        const compact = code.slice(m.index, m.index + endRel).replace(/\s+/g, '');
        assert.ok(compact.includes('floor(in.v_c2.y/atlas_sz.y)'), `${label}: layer divisor uses atlas_sz.y`);
        assert.ok(compact.includes('in.v_c2.y-layer*atlas_sz.y'), `${label}: layer wrap uses atlas_sz.y`);
        assert.ok(compact.includes(')/atlas_sz;'), `${label}: uv divisor uses atlas_sz`);
        assert.ok(!compact.includes('4096'), `${label}: atlas sampling block has no hardcoded 4096`);
      }
    };
    const basicMods = shaderCodes.filter((s) => s.label === 'invar-basic');
    assert.equal(basicMods.length, 1, 'invar-basic must NOT need recompile when atlas shrinks');
    assertDynamicWgslAtlas(basicMods[0], 'invar-basic');

    const dev = gpu.createdDevices[0];
    const origWriteTex = dev.queue.writeTexture;
    dev.queue.writeTexture = (dst, ...rest) => {
      if (dst && dst.origin) writeOrigins.push(Array.from(dst.origin));
      return origWriteTex.call(dev.queue, dst, ...rest);
    };
    const origEnc = dev.createCommandEncoder;
    dev.createCommandEncoder = () => {
      const enc = origEnc.call(dev);
      const origCopy = enc.copyTextureToTexture;
      enc.copyTextureToTexture = (src, dst, ext) => {
        if (Array.isArray(ext)) copyExtents.push(Array.from(ext));
        return origCopy.call(enc, src, dst, ext);
      };
      return enc;
    };

    // Grow to 2 pages -> creates [1024, 1024, 2] and copies [1024, 1024, 1]; old 1-page atlas destroyed only after scope confirms
    assert.equal(env.H.atlasPages(false, 2), true);
    assert.deepEqual(texSizes[2], [1024, 1024, 2]);
    assert.deepEqual(copyExtents, [[1024, 1024, 1]]);
    assert.deepEqual(destroyedSides, [], 'old 1-page atlas kept alive until async error scope resolves');
    await flushMicrotasks(8);
    assert.deepEqual(destroyedSides, [1024], 'old 1-page atlas destroyed after scope confirms grow');

    // Glyph & cover put on page 1 (y = 1024+) use origin [x, y - 1024, 1]
    const out = new Float64Array(8);
    const k = env.H.textKey('A', 16, 400, 0);
    env.H.glyph(k, out);
    assert.equal(env.H.glyphPut(k, 1024, 0), false);
    env.H.glyph(k, out);
    assert.equal(env.H.glyphPut(k, 10, 1028), true);
    assert.deepEqual(writeOrigins[0], [10, 4, 1]);
    assert.equal(env.H.atlasPut(1016, 0, 16, 4, new Uint8Array(64)), false);
    assert.equal(env.H.atlasPut(12, 1036, 4, 4, new Uint8Array(16)), true);
    assert.deepEqual(writeOrigins[1], [12, 12, 1]);

    // Present a backdrop rect (kind=0), complete glyph (kind=1) with page-1 UV, and liquid glass island (kind=6, tid=-1)
    const bgInst = inst(0, 0, 256, 256, 0);
    const glyphInst = inst(0, 0, 12, 12, 1);
    glyphInst[12] = 10; glyphInst[13] = 1028; glyphInst[14] = 12; glyphInst[15] = 12;
    const glassInst = liquid(20, 20, 48, 48, -1);
    const frame = new Float64Array(bgInst.length + glyphInst.length + glassInst.length);
    frame.set(bgInst, 0);
    frame.set(glyphInst, bgInst.length);
    frame.set(glassInst, bgInst.length + glyphInst.length);
    env.H.present(frame, 3, 256, 256, 1);
    await flushMicrotasks(12);
    const glyphMods = shaderCodes.filter((s) => s.label === 'invar-glyph');
    const coreMods = shaderCodes.filter((s) => s.label === 'invar-core-full');
    assert.ok(glyphMods.length > 0, 'invar-glyph shader compiled');
    assertDynamicWgslAtlas(glyphMods[0], 'invar-glyph');
    assert.ok(coreMods.length > 0, 'invar-core-full shader compiled');
    assertDynamicWgslAtlas(coreMods[0], 'invar-core-full');
    assert.ok(coreMods[0].code.includes('4096.0'), 'unrelated 4096.0 bit-packing literals preserved in core WGSL');
    env.H.stop();
  }
  // 2. Non-throwing async error-scope OOM at 2048 -> destroys invalid 2048 tex, retries and settles at 1024
  {
    const texSizes = [];
    const destroyedSides = [];
    let pendingAtlasSide = 0;
    const gpu = makeMockGpu({
      adapterLimits: { maxTextureDimension2D: 8192, maxTextureDimension3D: 8192 },
      deviceLimits: { maxTextureDimension2D: 8192, maxTextureDimension3D: 8192 },
      onCreateTexture: (desc) => {
        if (desc && Array.isArray(desc.size) && desc.size.length === 3 && desc.format === 'rgba8unorm' && desc.size[0] >= 256) {
          const side = desc.size[0];
          texSizes.push(Array.from(desc.size));
          pendingAtlasSide = side;
          return { createView: () => ({}), destroy() { destroyedSides.push(side); } };
        }
      },
      onPopErrorScope: (filter) => {
        if (filter === 'out-of-memory' && pendingAtlasSide >= 2048) {
          return { message: 'out of memory allocating 2048 atlas' };
        }
        return null;
      },
    });
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    env.H.run('wgpu-atlas-async-oom', () => {}, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    assert.equal(ready.backend, 'webgpu');
    assert.deepEqual(texSizes, [[2048, 2048, 1], [1024, 1024, 1]]);
    assert.deepEqual(destroyedSides, [2048], 'OOM-invalidated 2048 texture must be destroyed');
    assert.equal(env.H.atlasSize(false), 1024);
    env.H.stop();
  }
  // 3. Non-throwing async error-scope OOM on all 4 sides -> destroys all 4 and falls back to WebGL2
  {
    const texSizes = [];
    const destroyedSides = [];
    let pendingAtlasSide = 0;
    const gpu = makeMockGpu({
      adapterLimits: { maxTextureDimension2D: 8192, maxTextureDimension3D: 8192 },
      deviceLimits: { maxTextureDimension2D: 8192, maxTextureDimension3D: 8192 },
      onCreateTexture: (desc) => {
        if (desc && Array.isArray(desc.size) && desc.size.length === 3 && desc.format === 'rgba8unorm' && desc.size[0] >= 256) {
          const side = desc.size[0];
          texSizes.push(side);
          pendingAtlasSide = side;
          return { createView: () => ({}), destroy() { destroyedSides.push(side); } };
        }
      },
      onPopErrorScope: (filter) => (filter === 'out-of-memory' && pendingAtlasSide > 0 ? { message: 'oom' } : null),
    });
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    env.H.run('wgpu-atlas-async-oom-all', () => {}, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    assert.deepEqual(texSizes, [2048, 1024, 512, 256]);
    assert.deepEqual(destroyedSides, [2048, 1024, 512, 256]);
    assert.equal(ready.backend, 'webgl2');
    assert.equal(ready.fallbackReason, 'wgpu-setup-error');
    assert.equal(env.H.atlasSize(false), 2048);
    env.H.stop();
  }
  // 4. All atlas sides throw -> WebGPU setup fails cleanly and falls back to WebGL2
  {
    const texSizes = [];
    const gpu = makeMockGpu({
      adapterLimits: { maxTextureDimension2D: 8192, maxTextureDimension3D: 8192 },
      deviceLimits: { maxTextureDimension2D: 8192, maxTextureDimension3D: 8192 },
      onCreateTexture: (desc) => {
        if (desc && Array.isArray(desc.size) && desc.size.length === 3 && desc.format === 'rgba8unorm' && desc.size[0] >= 256) {
          texSizes.push(desc.size[0]);
          throw new Error('atlas allocation failed');
        }
      },
    });
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    env.H.run('wgpu-atlas-all-fail', () => {}, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    assert.deepEqual(texSizes, [2048, 1024, 512, 256]);
    assert.equal(ready.backend, 'webgl2');
    assert.equal(ready.fallbackReason, 'wgpu-setup-error');
    assert.equal(env.H.atlasSize(false), 2048);
    env.H.stop();
  }
  // 5. Timeout, H.stop(), and device.lost during pending async atlas scope destroy texture & unwind cleanly
  for (const mode of ['timeout', 'stop', 'lost']) {
    const texSizes = [];
    const destroyedSides = [];
    let atlasScopePending = false;
    let resolveScopeGate;
    const scopeGate = new Promise((r) => { resolveScopeGate = r; });
    const gpu = makeMockGpu({
      onCreateTexture: (desc) => {
        if (desc && Array.isArray(desc.size) && desc.size.length === 3 && desc.format === 'rgba8unorm' && desc.size[0] >= 256) {
          const side = desc.size[0];
          texSizes.push(side);
          atlasScopePending = true;
          return { createView: () => ({}), destroy() { destroyedSides.push(side); } };
        }
      },
      onPopErrorScope: () => (atlasScopePending ? scopeGate : null),
    });
    const env = createEnv({
      search: mode === 'timeout' ? '?INVAR_WEB_BACKEND=webgpu&INVAR_WEBGPU_TIMEOUT_MS=40' : '?INVAR_WEB_BACKEND=webgpu',
      mockGpu: gpu,
    });
    env.H.run('wgpu-atlas-unwind-' + mode, () => {}, () => {}, () => {}, () => {}, () => {});
    for (let i = 0; i < 40 && !atlasScopePending; i++) {
      await flushMicrotasks(4);
      await new Promise((r) => setImmediate(r));
    }
    assert.equal(atlasScopePending, true, `${mode}: reached atlas scope probe`);
    if (mode === 'stop') env.H.stop();
    if (mode === 'lost') gpu.triggerLost('unknown');
    const ready = await env.H.ready;
    assert.deepEqual(texSizes, [2048], `${mode}: must not retry past aborted side`);
    assert.deepEqual(destroyedSides, [2048], `${mode}: pending atlas texture must be destroyed`);
    if (mode === 'stop') {
      assert.equal(ready.backend, 'none');
      assert.equal(ready.fallbackReason, 'stopped');
    } else if (mode === 'lost') {
      assert.equal(ready.backend, 'webgl2');
      assert.equal(ready.fallbackReason, 'wgpu-lost-before-frame:unknown');
    } else {
      assert.equal(ready.backend, 'webgl2');
      assert.equal(ready.fallbackReason, 'wgpu-init-scope-timeout');
    }
    resolveScopeGate(null);
    if (mode !== 'stop') env.H.stop();
  }
  // 6. Post-first-frame same-size WebGPU atlas resize async OOM (1024: 1 -> 2 -> 4 pages)
  //    keeps old 2-page texture alive until scope settles, then cleanly falls back to WebGL2 with zero leaked textures.
  for (const mode of ['oom', 'timeout', 'stop']) {
    const texLog = [];
    const destroyed = [];
    let pendingTex = null;
    let resolveResizeGate = null;
    const resizeGate = new Promise((r) => { resolveResizeGate = r; });
    const gpu = makeMockGpu({
      adapterLimits: { maxTextureDimension2D: 8192, maxTextureDimension3D: 8192 },
      deviceLimits: { maxTextureDimension2D: 8192, maxTextureDimension3D: 8192 },
      onCreateTexture: (desc) => {
        if (desc && Array.isArray(desc.size) && desc.size.length === 3 && desc.format === 'rgba8unorm' && desc.size[0] >= 256) {
          const [w, , d] = desc.size;
          const tag = `${w}x${d}`;
          texLog.push(tag);
          pendingTex = tag;
          return { createView: () => ({}), destroy() { destroyed.push(tag); } };
        }
      },
      onPopErrorScope: (filter) => {
        if (pendingTex === '2048x1' && filter === 'out-of-memory') return { message: 'oom 2048x1' };
        if (pendingTex === '1024x4') {
          if (mode === 'oom') return filter === 'out-of-memory' ? { message: 'oom 1024x4' } : null;
          return resizeGate;
        }
        return null;
      },
    });
    const env = createEnv({
      search: mode === 'timeout' ? '?INVAR_WEB_BACKEND=webgpu&INVAR_WEBGPU_TIMEOUT_MS=40' : '?INVAR_WEB_BACKEND=webgpu',
      mockGpu: gpu,
    });
    const events = [];
    env.H.setOutside((ev) => events.push(ev));
    env.H.run('wgpu-atlas-resize-' + mode, () => {}, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    assert.equal(ready.backend, 'webgpu');
    assert.equal(env.H.atlasSize(false), 1024);
    // Validate first frame at 256x256
    env.H.present(inst(0, 0, 16, 16, 0), 1, 256, 256, 1);
    await flushMicrotasks(12);
    // Grow 1 -> 2 pages succeeds and retires 1024x1 only after scope settles
    assert.equal(env.H.atlasPages(false, 2), true);
    assert.deepEqual(destroyed, ['2048x1'], `${mode}: 1024x1 must not be destroyed before 1024x2 scope settles`);
    await flushMicrotasks(12);
    assert.deepEqual(destroyed, ['2048x1', '1024x1']);
    // Grow 2 -> 4 pages triggers async scope failure / timeout / stop
    assert.equal(env.H.atlasPages(false, 4), true);
    assert.deepEqual(destroyed, ['2048x1', '1024x1'], `${mode}: old 1024x2 must stay alive while 1024x4 scope is pending`);
    if (mode === 'stop') {
      env.H.stop();
      resolveResizeGate(null);
      await flushMicrotasks(12);
      assert.ok(destroyed.includes('1024x2') && destroyed.includes('1024x4'), 'stop destroys both old and pending atlas textures');
      assert.equal(env.H.stopped(), true);
      assert.equal(env.H.backendInfo().fallbackReason, null, 'stop must not trigger WebGL2 fallback');
      continue;
    }
    if (mode === 'timeout') {
      await new Promise((r) => setTimeout(r, 80));
    } else {
      await flushMicrotasks(16);
    }
    assert.deepEqual(texLog, ['2048x1', '1024x1', '1024x2', '1024x4']);
    assert.ok(destroyed.includes('1024x2') && destroyed.includes('1024x4'), `${mode}: both old 1024x2 and failed 1024x4 destroyed`);
    assert.equal(env.H.backendInfo().backend, 'webgl2', `${mode}: falls back to WebGL2`);
    assert.equal(env.H.backendInfo().fallbackReason, mode === 'timeout' ? 'wgpu-atlas-resize-timeout' : 'wgpu-atlas-resize-error');
    assert.equal(env.H.atlasPagesNow(false), 1, `${mode}: atlas pages reset to 1 on fallback`);
    assert.ok(events.includes(22), `${mode}: OUTSIDE_GPU_RESET fired to rebuild glyphs`);
    resolveResizeGate(null);
    env.H.stop();
  }
  // 7. Changing atlas page count while initial WebGPU atlas scope is pending is refused (no unvalidated 2-page alloc or leak)
  {
    const texSizes = [];
    const destroyedSides = [];
    let atlasScopePending = false;
    let resolveScopeGate;
    const scopeGate = new Promise((r) => { resolveScopeGate = r; });
    const gpu = makeMockGpu({
      onCreateTexture: (desc) => {
        if (desc && Array.isArray(desc.size) && desc.size.length === 3 && desc.format === 'rgba8unorm' && desc.size[0] >= 256) {
          texSizes.push(Array.from(desc.size));
          atlasScopePending = true;
          return { createView: () => ({}), destroy() { destroyedSides.push(desc.size[0]); } };
        }
      },
      onPopErrorScope: () => (atlasScopePending ? scopeGate : null),
    });
    const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgpu', mockGpu: gpu });
    env.H.run('wgpu-atlas-pending-pages', () => {}, () => {}, () => {}, () => {}, () => {});
    for (let i = 0; i < 40 && !atlasScopePending; i++) {
      await flushMicrotasks(4);
      await new Promise((r) => setImmediate(r));
    }
    assert.equal(atlasScopePending, true);
    assert.equal(env.H.atlasPages(false, 1), true, 'no-op same page count still succeeds while pending');
    assert.equal(env.H.atlasPages(false, 2), false, 'page count change refused while init scope is pending');
    assert.equal(env.H.atlasPagesNow(false), 1);
    resolveScopeGate(null);
    const ready = await env.H.ready;
    assert.equal(ready.backend, 'webgpu');
    assert.equal(env.H.atlasPagesNow(false), 1);
    assert.deepEqual(texSizes, [[2048, 2048, 1]], 'no unvalidated 2-page atlas allocated');
    assert.deepEqual(destroyedSides, [], 'validated initial atlas not leaked or replaced');
    env.H.stop();
  }
  // 8. Narrow mobile viewport WebGPU starts directly at 1024x1024 (4 MiB/page) and expands pages on demand
  {
    const texSizes = [];
    const gpu = makeMockGpu({
      onCreateTexture: (desc) => {
        if (desc && Array.isArray(desc.size) && desc.size.length === 3 && desc.format === 'rgba8unorm' && desc.size[0] >= 256) {
          texSizes.push(Array.from(desc.size));
          return { createView: () => ({}), destroy() {} };
        }
      },
    });
    const env = createEnv({
      search: '?INVAR_WEB_BACKEND=webgpu',
      mockGpu: gpu,
      windowExtra: { innerWidth: 412, innerHeight: 915 },
    });
    env.H.run('wgpu-atlas-narrow-mobile', () => {}, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    assert.equal(ready.backend, 'webgpu');
    assert.deepEqual(texSizes, [[1024, 1024, 1]]);
    assert.equal(env.H.atlasSize(false), 1024);
    assert.equal(env.H.atlasPagesMost(false), 32);
    assert.equal(env.H.atlasPages(false, 2), true);
    assert.deepEqual(texSizes, [[1024, 1024, 1], [1024, 1024, 2]]);
    env.H.stop();
  }
  // 9. WebGPU bitmap decode zeros temporary readback canvas and imageFree releases GPU + CPU pixel budget cleanly
  {
    const scratchCanvases = [];
    let destroyedImageTex = 0;
    const gpu = makeMockGpu({
      onCreateTexture: (desc) => {
        if (desc && Array.isArray(desc.size) && desc.size[0] === 2048 && desc.size[1] === 2048 && desc.size[2] === 1 && desc.mipLevelCount > 1) {
          return { createView: () => ({}), destroy() { destroyedImageTex++; } };
        }
      },
    });
    const FakeOffscreen = class {
      constructor(w, h) {
        this.width = w;
        this.height = h;
        this.ctxOpts = null;
        scratchCanvases.push(this);
      }
      getContext(kind, opts) {
        this.ctxOpts = opts || null;
        return {
          drawImage() {},
          getImageData: (x, y, w, h) => ({ data: new Uint8ClampedArray(w * h * 4) }),
        };
      }
    };
    const env = createEnv({
      search: '?INVAR_WEB_BACKEND=webgpu',
      mockGpu: gpu,
      windowExtra: {
        OffscreenCanvas: FakeOffscreen,
        createImageBitmap: async () => ({ width: 2048, height: 2048, close() {} }),
      },
    });
    env.H.run('wgpu-image-free-budget-cycle', () => {}, () => {}, () => {}, () => {}, () => {});
    const ready = await env.H.ready;
    assert.equal(ready.backend, 'webgpu');
    // 6 sequential 2048x2048 (16 MiB each = 96 MiB cumulative > 64 MiB CPU_IMAGE_PIXELS_BUDGET)
    // freed after each decode must stay on WebGPU, destroy every GPU texture, and zero every scratch canvas.
    for (let i = 0; i < 6; i++) {
      const id = env.H.imageLoadBytes(new Uint8Array([0x89, 0x50, 0x4e, 0x47, i]), 0);
      await flushMicrotasks(12);
      const info = new Float64Array(4);
      assert.equal(env.H.imageInfo(id, info), 1, `image ${i} decoded on WebGPU`);
      env.H.imageFree(id);
    }
    assert.equal(env.H.backendInfo().backend, 'webgpu', 'freeing images reclaims cpuImagePixelsBytes without WebGL2 fallback');
    assert.equal(destroyedImageTex, 6, 'all 6 decoded GPU textures destroyed');
    assert.equal(scratchCanvases.length, 6, 'extractPremulBitmapPixels ran 6 times');
    for (const c of scratchCanvases) {
      assert.equal(c.width, 0, 'scratch canvas width zeroed in finally');
      assert.equal(c.height, 0, 'scratch canvas height zeroed in finally');
      assert.equal(c.ctxOpts && c.ctxOpts.willReadFrequently, true, 'scratch 2d context uses willReadFrequently');
    }
    env.H.stop();
  }
});

test('WebGL2 multi-window contextRestored and atlasAgain keep popup atlas size matched to main', async () => {
  const events = [];
  let mainFail2048 = false;
  let mainFailAll = false;
  const env = createEnv({
    search: '?INVAR_WEB_BACKEND=webgl2',
    hostInstrument: (src) => src.replace(
      'globalThis.__mbhost = H;',
      'H._debugAtlasTex = (wid) => wid === 0 ? atlasTex : (wins[wid] ? wins[wid].atlasTex : null); ' +
      'H._debugWinAtlasSize = () => atlasSide; globalThis.__mbhost = H;'
    ),
  });
  let mainMax2d = 8192;
  const wrapCtx = (label, canvasEl) => {
    const origGC = canvasEl.getContext.bind(canvasEl);
    canvasEl.getContext = (k, opts) => {
      const ctx = origGC(k, opts);
      if (k === 'webgl2' && ctx && !ctx.__wrappedAtlas) {
        ctx.__wrappedAtlas = true;
        if (label === 'main') {
          const origGP = ctx.getParameter.bind(ctx);
          ctx.getParameter = (p) => (p === ctx.MAX_TEXTURE_SIZE ? mainMax2d : origGP(p));
        }
        const errs = [];
        const origErr = ctx.getError.bind(ctx);
        ctx.getError = () => errs.length ? errs.shift() : origErr();
        const origTex = ctx.texStorage3D.bind(ctx);
        ctx.texStorage3D = (target, levels, fmt, w, h, d) => {
          events.push([label, w, h, d]);
          if (label === 'main' && (mainFailAll || (mainFail2048 && w >= 2048))) {
            errs.push(ctx.OUT_OF_MEMORY || 0x0505);
          }
          return origTex(target, levels, fmt, w, h, d);
        };
      }
      return ctx;
    };
  };
  wrapCtx('main', env.initialCanvas);
  const canvasListeners = new Map();
  const origAddEL = env.initialCanvas.addEventListener.bind(env.initialCanvas);
  env.initialCanvas.addEventListener = (type, fn, opts) => {
    if (!canvasListeners.has(type)) canvasListeners.set(type, []);
    canvasListeners.get(type).push(fn);
    return origAddEL(type, fn, opts);
  };
  let timers = [];
  const origSetTimeout = env.win.setTimeout;
  env.win.setTimeout = (fn, ms) => {
    if (ms === 500) { timers.push(fn); return timers.length; }
    return origSetTimeout(fn, ms);
  };
  let now = 5000;
  env.win.performance.now = () => now;
  env.win.open = () => {
    const pBody = {
      tagName: 'BODY', children: [], style: { cssText: '' },
      appendChild(ch) { this.children.push(ch); ch.parentNode = this; return ch; },
      insertBefore(ch) { this.children.push(ch); ch.parentNode = this; return ch; },
      removeChild(ch) { const i = this.children.indexOf(ch); if (i >= 0) this.children.splice(i, 1); },
      replaceChild(next, old) { const i = this.children.indexOf(old); if (i >= 0) this.children[i] = next; return old; },
    };
    const pDoc = {
      title: '', body: pBody, head: { appendChild() {}, style: {} }, documentElement: { style: {} },
      createElement: (tag) => {
        const el = env.document.createElement(tag);
        if (tag === 'canvas') wrapCtx('popup', el);
        return el;
      },
      getElementById: (id) => pBody.children.find((el) => el.id === id) || null,
      addEventListener() {},
    };
    return {
      document: pDoc, closed: false, devicePixelRatio: 1, innerWidth: 200, innerHeight: 160,
      addEventListener() {}, removeEventListener() {},
      requestAnimationFrame: (fn) => env.win.requestAnimationFrame(fn),
      cancelAnimationFrame() {}, focus() {}, close() { this.closed = true; },
    };
  };

  env.H.run('multiwin-atlas-restore', () => drawOneRect(env.H), () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  await flushMicrotasks(8);
  const popupWid = env.H.windows(1, 0, JSON.stringify({ w: 200, h: 160 }));
  assert.ok(popupWid > 0);
  while (env.rafs.length > 0) env.rafs.shift()(16);

  // 1. On contextRestored, main fails 2048 -> settles at 1024 BEFORE popup rebuilds at 1024.
  events.length = 0;
  mainFail2048 = true;
  for (const fn of (canvasListeners.get('webglcontextlost') || [])) fn({ preventDefault() {} });
  for (const fn of (canvasListeners.get('webglcontextrestored') || [])) fn({});
  assert.deepEqual(events, [
    ['main', 2048, 2048, 1],
    ['main', 1024, 1024, 1],
    ['popup', 1024, 1024, 1],
  ]);
  assert.equal(env.H.atlasSize(false), 1024);

  // 2. If main fails ALL sides on contextRestored while popup stays at 1024, then atlasAgain recovers main at 512,
  //    popup must also be rebuilt at 512.
  events.length = 0;
  timers.length = 0;
  mainFailAll = true;
  for (const fn of (canvasListeners.get('webglcontextlost') || [])) fn({ preventDefault() {} });
  for (const fn of (canvasListeners.get('webglcontextrestored') || [])) fn({});
  assert.deepEqual(events.map((e) => e[0] + ':' + e[1]), [
    'main:1024', 'main:512', 'main:256', 'popup:1024',
  ]);
  assert.equal(env.H._debugAtlasTex(0), null);
  assert.ok(timers.length >= 1, 'atlasWatch armed');

  events.length = 0;
  mainFailAll = false;
  mainFail2048 = false;
  mainMax2d = 512;
  now += 1000;
  timers.shift()();
  assert.deepEqual(events, [
    ['main', 512, 512, 1],
    ['popup', 512, 512, 1],
  ]);
  assert.equal(env.H.atlasSize(false), 512);
  assert.ok(env.H._debugAtlasTex(0) !== null);
  assert.ok(env.H._debugAtlasTex(popupWid) !== null);
  env.H.stop();
});

test('WebGPU quiet fast-path is blocked while sizeDirty is pending after orientation change', async () => {
  let angle = 0;
  const oriListeners = new Map();
  const screenOri = {
    get angle() { return angle; },
    addEventListener(name, fn) { oriListeners.set(name, [...(oriListeners.get(name) || []), fn]); },
    dispatch(name) { for (const fn of oriListeners.get(name) || []) fn(); },
  };
  const env = createEnv({
    search: '?INVAR_WEB_BACKEND=webgpu',
    mockGpu: makeMockGpu(),
    windowExtra: { screen: { orientation: screenOri } },
  });
  env.H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
  await new Promise((r) => setTimeout(r, 20));
  assert.equal(env.H.backendKind(), 'webgpu');
  const buf = new Float64Array(64);
  buf[2] = 64; buf[3] = 64; buf[11] = 1;
  env.H.renderDirty(0, 0, -1, -1);
  env.H.present(buf, 1, 1, 1, 1);
  await flushMicrotasks(24);
  env.H.renderDirty(0, 0, -1, -1);
  assert.equal(env.H.present(buf, 1, 1, 1, 1), 'presented');
  env.H.renderDirty(0, 0, 0, 0);
  assert.equal(env.H.present(buf, 1, 1, 1, 1), 'quiet');
  angle = 90;
  screenOri.dispatch('change');
  env.H.renderDirty(0, 0, 0, 0);
  assert.notEqual(env.H.present(buf, 1, 1, 1, 1), 'quiet', 'pending resize blocks WebGPU quiet fast-path');
  env.H.stop();
});

test('WebGPU device.lost recreates 2D text canvases, recovers glyphs immediately, and drops dead streams without hot-path getError', async () => {
  const mkImageDataWindow = () => ({
    ImageData: class {
      constructor(a, b, c) {
        if (typeof a === 'number') {
          this.width = a; this.height = b; this.data = new Uint8ClampedArray(a * b * 4);
        } else {
          this.data = a; this.width = b; this.height = c;
        }
      }
    },
  });
  let gpuCrashed = false;
  const canvases2d = [];
  let glGetErrorCalls = 0;
  let glTexImage2DCalls = 0;
  let glDeletedTextures = 0;
  let glPendingErr = 0;
  const mockGpu = makeMockGpu();
  const env = createEnv({
    search: '?INVAR_WEB_BACKEND=webgpu',
    mockGpu,
    windowExtra: mkImageDataWindow(),
    hostInstrument: (src) => src.replace(
      'globalThis.__mbhost = H;',
      'H._debugStream = (id) => streams.get(id); H._debugStreamTexBase = () => STREAM_TEX; globalThis.__mbhost = H;'
    ),
    on2dContext: (canvasEl) => {
      const createdBeforeCrash = !gpuCrashed;
      const ctx = {
        font: '10px sans-serif',
        fillStyle: '#000',
        textBaseline: 'alphabetic',
        isContextLost: () => false,
        measureText: () => ({
          width: 10,
          actualBoundingBoxLeft: 1,
          actualBoundingBoxRight: 9,
          actualBoundingBoxAscent: 11,
          actualBoundingBoxDescent: 3,
        }),
        clearRect() {},
        fillText() {},
        drawImage() {},
        getImageData: (_x, _y, w, h) => {
          const data = new Uint8ClampedArray(w * h * 4);
          // Reproduces Chromium GPU-crash race: pre-crash 2D backing already returns all-zero
          // pixels before contextlost fires (while isContextLost() is still false).
          if (!(gpuCrashed && createdBeforeCrash)) {
            const cx = Math.min(2, w - 1), cy = Math.min(2, h - 1);
            data[(cy * w + cx) * 4 + 3] = 255;
          }
          return { data, width: w, height: h };
        },
      };
      canvases2d.push({ el: canvasEl, ctx, createdBeforeCrash });
      return ctx;
    },
    onWebgl2Context: (g) => {
      g.NO_ERROR = 0;
      g.INVALID_VALUE = 1281;
      const origErr = g.getError.bind(g);
      g.getError = () => {
        glGetErrorCalls++;
        if (glPendingErr) {
          const e = glPendingErr;
          glPendingErr = 0;
          return e;
        }
        return origErr();
      };
      const origTexImage2D = g.texImage2D.bind(g);
      g.texImage2D = (...args) => {
        glTexImage2DCalls++;
        const src = args[args.length - 1];
        if (src && src._deadAfterCrash && gpuCrashed) {
          glPendingErr = 1281;
          return;
        }
        return origTexImage2D(...args);
      };
      const origDel = g.deleteTexture.bind(g);
      g.deleteTexture = (t) => {
        if (t) glDeletedTextures++;
        return origDel(t);
      };
    },
  });

  env.H.run('wgpu-gpu-lost-text-stream', () => {}, () => {}, () => {}, () => {}, () => {});
  const ready = await env.H.ready;
  assert.equal(ready.backend, 'webgpu');
  assert.ok(canvases2d.length >= 2, 'initial measure and raster 2D canvases created');
  const initial2d = canvases2d.slice();

  // Shape + rasterize a glyph before GPU crash
  const shBuf = new Float64Array(64);
  const nBefore = env.H.shape('A', 16, 400, 0, shBuf);
  assert.equal(nBefore, 1);
  const gOut = new Float64Array(8);
  env.H.glyph(shBuf[3] | 0, gOut);
  assert.equal(gOut[0], 0);
  assert.ok(gOut[2] > 0 && gOut[3] > 0, 'glyph rasterizes before crash');

  // Open two streams: one whose GPU-backed ImageBitmap dies on crash, one that stays valid
  const deadId = env.H.streamOpen();
  const liveId = env.H.streamOpen();
  const deadPic = { width: 640, height: 360, _deadAfterCrash: true, closed: false, close() { this.closed = true; } };
  const livePic = { width: 200, height: 136, _deadAfterCrash: false, closed: false, close() { this.closed = true; } };
  assert.equal(env.H.streamPicture(deadId, 1, deadPic), true);
  assert.equal(env.H.streamPicture(liveId, 1, livePic), true);
  env.H.streamShow(deadId, 1);
  env.H.streamShow(liveId, 1);

  // Crash GPU process: WebGPU device.lost fires BEFORE 2D contextlost
  gpuCrashed = true;
  mockGpu.triggerLost('unknown');
  await flushMicrotasks(12);
  assert.equal(env.H.backendKind(), 'webgl2');

  // 1. Old 2D canvases disposed (width/height zeroed, listeners removed) and fresh canvases created
  assert.ok(canvases2d.length >= initial2d.length + 2, 'fresh measure and raster 2D canvases created on fallback');
  for (const old of initial2d) {
    assert.equal(old.el.width, 0, 'disposed 2D canvas width zeroed');
    assert.equal(old.el.height, 0, 'disposed 2D canvas height zeroed');
    assert.equal((old.el.listeners.get('contextlost') || []).length, 0, 'old contextlost listener removed');
    assert.equal((old.el.listeners.get('contextrestored') || []).length, 0, 'old contextrestored listener removed');
  }

  // 2. Immediate glyph rasterization after fallback succeeds (never returns empty/0)
  const nAfter = env.H.shape('A', 16, 400, 0, shBuf);
  assert.equal(nAfter, 1);
  env.H.glyph(shBuf[3] | 0, gOut);
  assert.equal(gOut[0], 0, 'glyph available immediately on fresh 2D canvas');
  assert.ok(gOut[2] > 0 && gOut[3] > 0, 'glyph has non-zero ink immediately after GPU crash');

  // 3. Dead stream dropped cleanly during recovery; live stream recovered; GL error drained
  const sDead = env.H._debugStream(deadId);
  const sLive = env.H._debugStream(liveId);
  assert.equal(glPendingErr, 0, 'GL error drained after dead stream upload failure');
  assert.equal(sDead.uploadedGen, 0, 'dead stream must not advance uploadedGen');
  assert.equal(sDead.tex, null, 'dead stream empty texture deleted');
  assert.equal(sDead.shown, null, 'dead stream shown ImageBitmap dropped to avoid per-frame retries');
  assert.equal(deadPic.closed, true, 'dead ImageBitmap closed');
  assert.ok(glDeletedTextures >= 1, 'failed stream texture deleted');
  assert.equal(sLive.uploadedGen, sLive.shownGen, 'live stream still uploads and recovers');
  assert.equal(livePic.closed, false, 'live stream picture kept');

  // 4. Subsequent draw referencing dead stream does NOT re-invoke texImage2D
  const texCallsBeforeDraw = glTexImage2DCalls;
  const drawBuf = new Float64Array(64);
  drawBuf[2] = 64; drawBuf[3] = 64; drawBuf[5] = 4; drawBuf[11] = 1;
  drawBuf[20] = env.H._debugStreamTexBase() + deadId;
  env.H.renderDirty(0, 0, -1, -1);
  env.H.present(drawBuf, 1, 1, 1, 1);
  assert.equal(glTexImage2DCalls, texCallsBeforeDraw, 'dead stream does not keep retrying texImage2D per frame');

  // 5. Normal hot-path streamShow makes ZERO synchronous gl.getError() calls
  const getErrBeforeHot = glGetErrorCalls;
  const freshPic = { width: 640, height: 360, _deadAfterCrash: false, closed: false, close() { this.closed = true; } };
  assert.equal(env.H.streamPicture(deadId, 2, freshPic), true);
  env.H.streamShow(deadId, 2);
  assert.equal(sDead.uploadedGen, sDead.shownGen, 'new frame after recovery uploads normally');
  assert.equal(glGetErrorCalls, getErrBeforeHot, 'hot-path uploadStream makes zero gl.getError() calls');

  env.H.stop();
});

test('WebGL2 contextRestored reverse-order race: 2D context stays lost past webglcontextrestored, returns unavailable without RAF spin, then redraws once on 2D contextrestored', async () => {
  const mkImageDataWindow = () => ({
    ImageData: class {
      constructor(a, b, c) {
        if (typeof a === 'number') {
          this.width = a; this.height = b; this.data = new Uint8ClampedArray(a * b * 4);
        } else {
          this.data = a; this.width = b; this.height = c;
        }
      }
    },
  });
  let r2dLost = false;
  let glLost = false;
  const canvases2d = [];
  const env = createEnv({
    search: '?INVAR_WEB_BACKEND=webgl2',
    windowExtra: mkImageDataWindow(),
    onWebgl2Context: (g) => {
      const origIsLost = g.isContextLost.bind(g);
      g.isContextLost = () => glLost || origIsLost();
    },
    on2dContext: (canvasEl) => {
      const ctx = {
        font: '10px sans-serif',
        fillStyle: '#000',
        textBaseline: 'alphabetic',
        isContextLost: () => r2dLost,
        measureText: () => ({
          width: 10,
          actualBoundingBoxLeft: 1,
          actualBoundingBoxRight: 9,
          actualBoundingBoxAscent: 11,
          actualBoundingBoxDescent: 3,
        }),
        clearRect() {},
        fillText() {},
        drawImage() {},
        getImageData: (_x, _y, w, h) => {
          const data = new Uint8ClampedArray(w * h * 4);
          if (!r2dLost) {
            const cx = Math.min(2, w - 1), cy = Math.min(2, h - 1);
            data[(cy * w + cx) * 4 + 3] = 255;
          }
          return { data, width: w, height: h };
        },
      };
      canvases2d.push({ el: canvasEl, ctx });
      return ctx;
    },
  });

  env.H.run('webgl2-reverse-order-2d', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  while (env.rafs.length > 0) env.rafs.shift()(16);

  // Baseline glyph works
  const shBuf = new Float64Array(64);
  const gOut = new Float64Array(8);
  assert.equal(env.H.shape('B', 16, 400, 0, shBuf), 1);
  env.H.glyph(shBuf[3] | 0, gOut);
  assert.equal(gOut[0], 0);
  assert.ok(gOut[2] > 0);

  // Normal-order check first: if 2D restores while WebGL2 context is still lost, it resets 2D state
  // without scheduling a doomed frame or triggering a putRefused/atlasGeneration storm.
  const genBeforeLost = env.H.atlasGeneration();
  const initialRc = canvases2d[canvases2d.length - 1];
  glLost = true;
  env.initialCanvas.dispatch('webglcontextlost', { preventDefault() {} });
  r2dLost = true;
  initialRc.el.dispatch('contextlost', {});
  r2dLost = false;
  initialRc.el.dispatch('contextrestored', {});
  assert.equal(env.H.atlasGeneration(), genBeforeLost, '2D restore while WebGL2 is lost must not bump atlasGeneration');
  assert.equal(env.rafs.length, 0, '2D restore while WebGL2 is lost must not schedule a doomed frame');

  // Reverse-order race: webglcontextrestored arrives while 2D is STILL lost
  glLost = false;
  r2dLost = true;
  env.initialCanvas.dispatch('webglcontextrestored', {});
  assert.equal(env.rafs.length, 1, 'webglcontextrestored schedules one recovery frame');
  // Drain the recovery frame
  env.rafs.shift()(32);
  assert.equal(env.rafs.length, 0);

  const genBefore2dRestore = env.H.atlasGeneration();
  assert.equal(env.H.shape('B', 16, 400, 0, shBuf), 1);
  env.H.glyph(shBuf[3] | 0, gOut);
  assert.equal(gOut[0], -1, 'H.glyph must report unavailable (-1) while 2D context is lost so text cache never caches empty');
  assert.equal(env.rafs.length, 0, 'H.glyph must NOT spin requestFrame while waiting for 2D restore');

  // Now 2D contextrestored arrives later on the current raster canvas (resetting its font/style like Chromium)
  const curRc = canvases2d[canvases2d.length - 1];
  r2dLost = false;
  curRc.ctx.font = '10px sans-serif';
  curRc.ctx.fillStyle = '#ffffff';
  curRc.ctx.textBaseline = 'top';
  curRc.el.dispatch('contextrestored', {});

  assert.ok(env.H.atlasGeneration() > genBefore2dRestore, '2D contextrestored bumps atlasGeneration');
  assert.equal(env.rafs.length, 1, '2D contextrestored schedules exactly one redraw');
  assert.equal(curRc.ctx.fillStyle, '#000', '2D contextrestored resets fillStyle to black');
  assert.equal(curRc.ctx.textBaseline, 'alphabetic', '2D contextrestored resets textBaseline');

  assert.equal(env.H.shape('B', 16, 400, 0, shBuf), 1);
  env.H.glyph(shBuf[3] | 0, gOut);
  assert.equal(gOut[0], 0, 'H.glyph succeeds after 2D contextrestored');
  assert.ok(gOut[2] > 0 && gOut[3] > 0, 'glyph ink recovered after reverse-order 2D restore');
  assert.notEqual(curRc.ctx.font, '10px sans-serif', 'rctxFont cache invalidated so font is re-applied');
  env.H.stop();
});

test('Standalone 2D contextlost/contextrestored returns unavailable without RAF spin and recovers font state', async () => {
  const mkImageDataWindow = () => ({
    ImageData: class {
      constructor(a, b, c) {
        if (typeof a === 'number') {
          this.width = a; this.height = b; this.data = new Uint8ClampedArray(a * b * 4);
        } else {
          this.data = a; this.width = b; this.height = c;
        }
      }
    },
  });
  let r2dLost = false;
  let glLost = false;
  const canvases2d = [];
  const env = createEnv({
    search: '?INVAR_WEB_BACKEND=webgl2',
    windowExtra: mkImageDataWindow(),
    onWebgl2Context: (g) => {
      const origIsLost = g.isContextLost.bind(g);
      g.isContextLost = () => glLost || origIsLost();
    },
    on2dContext: (canvasEl) => {
      const ctx = {
        font: '10px sans-serif',
        fillStyle: '#000',
        textBaseline: 'alphabetic',
        isContextLost: () => r2dLost,
        measureText: () => ({
          width: 10,
          actualBoundingBoxLeft: 1,
          actualBoundingBoxRight: 9,
          actualBoundingBoxAscent: 11,
          actualBoundingBoxDescent: 3,
        }),
        clearRect() {},
        fillText() {},
        drawImage() {},
        getImageData: (_x, _y, w, h) => {
          const data = new Uint8ClampedArray(w * h * 4);
          if (!r2dLost) {
            const cx = Math.min(2, w - 1), cy = Math.min(2, h - 1);
            data[(cy * w + cx) * 4 + 3] = 255;
          }
          return { data, width: w, height: h };
        },
      };
      canvases2d.push({ el: canvasEl, ctx });
      return ctx;
    },
  });

  env.H.run('standalone-2d-loss', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  while (env.rafs.length > 0) env.rafs.shift()(16);

  const shBuf = new Float64Array(64);
  const gOut = new Float64Array(8);
  assert.equal(env.H.shape('C', 16, 400, 0, shBuf), 1);
  env.H.glyph(shBuf[3] | 0, gOut);
  assert.equal(gOut[0], 0);
  assert.ok(gOut[2] > 0);

  const curRc = canvases2d[canvases2d.length - 1];
  let prevented = false;
  r2dLost = true;
  curRc.el.dispatch('contextlost', { preventDefault() { prevented = true; } });
  assert.equal(prevented, false, '2D contextlost must NOT call preventDefault (HTML 2D canvas auto-restores only when not canceled)');

  const genBefore = env.H.atlasGeneration();
  env.H.glyph(shBuf[3] | 0, gOut);
  assert.equal(gOut[0], -1, 'H.glyph returns -1 during standalone 2D context loss');
  assert.equal(env.rafs.length, 0, 'no RAF spin during standalone 2D context loss');

  // Mirror Chromium/HTML 2D Canvas spec: browser only fires contextrestored if contextlost was NOT prevented.
  if (!prevented) {
    r2dLost = false;
    curRc.ctx.font = '10px sans-serif';
    curRc.el.dispatch('contextrestored', {});
  }
  assert.ok(env.H.atlasGeneration() > genBefore, 'standalone 2D contextrestored bumps atlasGeneration');
  assert.equal(env.rafs.length, 1, 'standalone 2D contextrestored requests one frame');

  assert.equal(env.H.shape('C', 16, 400, 0, shBuf), 1);
  env.H.glyph(shBuf[3] | 0, gOut);
  assert.equal(gOut[0], 0);
  assert.ok(gOut[2] > 0 && gOut[3] > 0);
  assert.notEqual(curRc.ctx.font, '10px sans-serif', 'font re-applied after standalone 2D restore');
  env.H.stop();
});

test('Repeated GPU resets dispose old 2D canvases and remove listeners without leaking', async () => {
  const canvases2d = [];
  const env = createEnv({
    search: '?INVAR_WEB_BACKEND=webgl2',
    on2dContext: (canvasEl) => {
      const ctx = {
        font: '10px sans-serif',
        fillStyle: '#000',
        textBaseline: 'alphabetic',
        isContextLost: () => false,
        measureText: () => ({
          width: 10,
          actualBoundingBoxLeft: 1,
          actualBoundingBoxRight: 9,
          actualBoundingBoxAscent: 11,
          actualBoundingBoxDescent: 3,
        }),
        clearRect() {},
        fillText() {},
        drawImage() {},
        getImageData: (_x, _y, w, h) => ({ data: new Uint8ClampedArray(w * h * 4), width: w, height: h }),
      };
      canvases2d.push({ el: canvasEl, ctx });
      return ctx;
    },
  });

  env.H.run('repeat-gpu-reset-no-leak', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  while (env.rafs.length > 0) env.rafs.shift()(16);

  for (let i = 0; i < 3; i++) {
    env.initialCanvas.dispatch('webglcontextlost', { preventDefault() {} });
    env.initialCanvas.dispatch('webglcontextrestored', {});
    while (env.rafs.length > 0) env.rafs.shift()(16 * (i + 2));
  }

  // Last 2 canvases are the active mc/rc; all earlier ones must be zeroed and listener-free
  assert.equal(canvases2d.length, 8, 'initial 2 + 3 resets * 2 = 8 2D canvases total');
  const genStable = env.H.atlasGeneration();
  for (let i = 0; i < canvases2d.length - 2; i++) {
    const old = canvases2d[i];
    assert.equal(old.el.width, 0, `old canvas ${i} width zeroed`);
    assert.equal(old.el.height, 0, `old canvas ${i} height zeroed`);
    assert.equal((old.el.listeners.get('contextlost') || []).length, 0, `old canvas ${i} contextlost removed`);
    assert.equal((old.el.listeners.get('contextrestored') || []).length, 0, `old canvas ${i} contextrestored removed`);
    old.el.dispatch('contextrestored', {});
  }
  assert.equal(env.H.atlasGeneration(), genStable, 'stale disposed canvas events are no-ops');
  assert.equal(env.rafs.length, 0, 'stale disposed canvas events schedule no RAF');
  env.H.stop();
  for (const c of canvases2d) {
    assert.equal((c.el.listeners.get('contextlost') || []).length, 0, 'H.stop removes remaining contextlost listeners');
    assert.equal((c.el.listeners.get('contextrestored') || []).length, 0, 'H.stop removes remaining contextrestored listeners');
    assert.equal(c.el.width, 0);
    assert.equal(c.el.height, 0);
  }
});

test('Late webglcontextrestored after H.stop() does not recreate 2D canvases, add listeners, or invoke outside callback', async () => {
  const canvases2d = [];
  const outsideEvents = [];
  const env = createEnv({
    search: '?INVAR_WEB_BACKEND=webgl2',
    on2dContext: (canvasEl) => {
      const ctx = {
        font: '10px sans-serif',
        fillStyle: '#000',
        textBaseline: 'alphabetic',
        isContextLost: () => false,
        measureText: () => ({
          width: 10, actualBoundingBoxLeft: 1, actualBoundingBoxRight: 9,
          actualBoundingBoxAscent: 11, actualBoundingBoxDescent: 3,
        }),
        clearRect() {},
        fillText() {},
        drawImage() {},
        getImageData: (_x, _y, w, h) => ({ data: new Uint8ClampedArray(w * h * 4), width: w, height: h }),
      };
      canvases2d.push({ el: canvasEl, ctx });
      return ctx;
    },
  });

  env.H.setOutside((kind, a, b) => { outsideEvents.push([kind, a, b]); });
  env.H.run('stop-after-lost', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  while (env.rafs.length > 0) env.rafs.shift()(16);

  // Positive control: live context loss + restore invokes OUTSIDE_GPU_RESET (22) once
  env.initialCanvas.dispatch('webglcontextlost', { preventDefault() {} });
  env.initialCanvas.dispatch('webglcontextrestored', {});
  while (env.rafs.length > 0) env.rafs.shift()(32);
  const liveGpuResets = outsideEvents.filter(([k]) => k === 22);
  assert.equal(liveGpuResets.length, 1, 'live webglcontextrestored invokes OUTSIDE_GPU_RESET once');

  // Context lost, then host stops before restored arrives
  env.initialCanvas.dispatch('webglcontextlost', { preventDefault() {} });
  env.H.stop();
  const canvasesAfterStop = canvases2d.length;
  const outsideAfterStop = outsideEvents.length;
  const rafsAfterStop = env.rafs.length;

  // Late webglcontextrestored after stop (both via dispatch and any remaining raw listener)
  env.initialCanvas.dispatch('webglcontextrestored', {});
  for (const entry of (env.initialCanvas.listeners.get('webglcontextrestored') || [])) {
    entry.fn({});
  }

  assert.equal(canvases2d.length, canvasesAfterStop, 'no 2D canvases recreated after H.stop()');
  assert.equal(outsideEvents.length, outsideAfterStop, 'outside callback not invoked after H.stop()');
  assert.equal(env.rafs.length, rafsAfterStop, 'no RAF scheduled after H.stop()');
  for (const c of canvases2d) {
    assert.equal((c.el.listeners.get('contextlost') || []).length, 0);
    assert.equal((c.el.listeners.get('contextrestored') || []).length, 0);
  }
});

test('Visible-layer kind-4 stream defers recovery check until non-layer texture draw, and fresh frames stay zero-getError', async () => {
  let glErr = 0;
  let glGetErrorCalls = 0;
  const deletedTexs = [];
  const env = createEnv({
    search: '?INVAR_WEB_BACKEND=webgl2',
    hostInstrument: (src) => src.replace(
      'globalThis.__mbhost = H;',
      'H._debugStream = (id) => streams.get(id); H._debugTexSourceOf = (tid) => texSourceOf(tid); H._debugStreamTexBase = () => STREAM_TEX; globalThis.__mbhost = H;'
    ),
    onWebgl2Context: (gl) => {
      gl.NO_ERROR = 0;
      gl.OUT_OF_MEMORY = 0x0505;
      gl.getError = () => {
        glGetErrorCalls++;
        const e = glErr;
        glErr = 0;
        return e;
      };
      const origTexImage2D = gl.texImage2D.bind(gl);
      gl.texImage2D = (...args) => {
        const src = args[args.length - 1];
        if (src && src._deadAfterCrash) {
          glErr = 0x0501; // GL_INVALID_VALUE
          return;
        }
        return origTexImage2D(...args);
      };
      const origDel = gl.deleteTexture.bind(gl);
      gl.deleteTexture = (t) => { deletedTexs.push(t); return origDel(t); };
    },
  });

  env.H.run('layered-stream-deferred-recovery', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  while (env.rafs.length > 0) env.rafs.shift()(16);

  // Two streams with visible underlay layers at GPU reset time
  const staleId = env.H.streamOpen();
  const refreshedId = env.H.streamOpen();
  const sStale = env.H._debugStream(staleId);
  const sRefreshed = env.H._debugStream(refreshedId);
  sStale.layerView = { closed: false, clip: { style: { display: 'block' } }, canvas: null };
  sRefreshed.layerView = { closed: false, clip: { style: { display: 'block' } }, canvas: null };

  let staleClosed = 0;
  const deadFrame = { width: 640, height: 360, _deadAfterCrash: false, close() { staleClosed++; } };
  const oldFrame2 = { width: 640, height: 360, _deadAfterCrash: false, close() {} };
  assert.equal(env.H.streamPicture(staleId, 1, deadFrame), true);
  assert.equal(env.H.streamPicture(refreshedId, 1, oldFrame2), true);
  env.H.streamShow(staleId, 1);
  env.H.streamShow(refreshedId, 1);

  // GPU reset occurs while both streams have visible underlay layers
  env.initialCanvas.dispatch('webglcontextlost', { preventDefault() {} });
  deadFrame._deadAfterCrash = true;
  oldFrame2._deadAfterCrash = true;
  env.initialCanvas.dispatch('webglcontextrestored', {});
  while (env.rafs.length > 0) env.rafs.shift()(32);

  // Neither stream eagerly uploaded while underlay layer was visible, and both retain pre-reset shownEpoch
  assert.equal(sStale.tex, null);
  assert.equal(sStale.shownEpoch, 0);
  assert.equal(sRefreshed.shownEpoch, 0);

  // Path A: staleId switches back to non-layer texture draw with the dead pre-crash frame
  sStale.layerView.clip.style.display = 'none';
  const base = env.H._debugStreamTexBase();
  env.H._debugTexSourceOf(base + staleId);
  assert.equal(sStale.shown, null, 'deferred recovery check drops dead frame when layered stream switches back to texture');
  assert.equal(staleClosed, 1, 'dead frame closed once');
  assert.equal(sStale.tex, null, 'empty texture deleted after deferred recovery error');
  assert.equal(sStale.uploadedGen, 0, 'uploadedGen not advanced on deferred recovery error');
  assert.equal(glErr, 0, 'GL error queue drained clean');
  assert.ok(deletedTexs.length >= 1, 'empty texture deleted');

  // Path B: refreshedId receives a brand-new post-crash frame while layered, then switches back to texture draw
  const freshFrame = { width: 640, height: 360, _deadAfterCrash: false, close() {} };
  assert.equal(env.H.streamPicture(refreshedId, 2, freshFrame), true);
  env.H.streamShow(refreshedId, 2);
  assert.equal(sRefreshed.shownEpoch, 1, 'new post-crash frame carries current GPU epoch');
  sRefreshed.layerView.clip.style.display = 'none';
  const getErrBefore = glGetErrorCalls;
  env.H._debugTexSourceOf(base + refreshedId);
  assert.equal(sRefreshed.uploadedGen, sRefreshed.shownGen, 'fresh frame uploads cleanly on non-layer switch');
  assert.equal(glGetErrorCalls, getErrBefore, 'fresh post-crash frame takes zero-getError hot path');

  env.H.stop();
});

test('Recovery GL_OUT_OF_MEMORY preserves valid s.shown for bounded retry instead of closing it', async () => {
  let oomLeft = 1;
  let texUploads = 0;
  const env = createEnv({
    search: '?INVAR_WEB_BACKEND=webgl2',
    hostInstrument: (src) => src.replace(
      'globalThis.__mbhost = H;',
      'H._debugStream = (id) => streams.get(id); H._debugTexSourceOf = (tid) => texSourceOf(tid); H._debugStreamTexBase = () => STREAM_TEX; globalThis.__mbhost = H;'
    ),
    onWebgl2Context: (gl) => {
      gl.NO_ERROR = 0;
      gl.OUT_OF_MEMORY = 0x0505;
      let pendingErr = 0;
      gl.getError = () => {
        const e = pendingErr;
        pendingErr = 0;
        return e;
      };
      const origTexImage2D = gl.texImage2D.bind(gl);
      gl.texImage2D = (...args) => {
        const src = args[args.length - 1];
        if (src && src._oomAware) {
          texUploads++;
          if (oomLeft > 0) {
            oomLeft--;
            pendingErr = 0x0505; // GL_OUT_OF_MEMORY
            return;
          }
        }
        return origTexImage2D(...args);
      };
    },
  });

  env.H.run('recovery-oom-retry', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  while (env.rafs.length > 0) env.rafs.shift()(16);

  const base = env.H._debugStreamTexBase();
  const id = env.H.streamOpen();
  let closed = 0;
  const validFrame = { width: 640, height: 360, _oomAware: true, close() { closed++; } };
  assert.equal(env.H.streamPicture(id, 1, validFrame), true);
  oomLeft = 0;
  env.H.streamShow(id, 1);
  const s = env.H._debugStream(id);

  // Subcase A: transient OOM (1 failure then succeeds on next retry)
  oomLeft = 1;
  env.initialCanvas.dispatch('webglcontextlost', { preventDefault() {} });
  env.initialCanvas.dispatch('webglcontextrestored', {});
  while (env.rafs.length > 0) env.rafs.shift()(32);

  assert.equal(s.shown, validFrame, 'transient GL_OUT_OF_MEMORY must NOT discard valid s.shown');
  assert.equal(closed, 0, 'transient GL_OUT_OF_MEMORY must NOT close valid s.shown');
  assert.equal(s.tex, null, 'empty texture deleted on OOM');
  assert.equal(s.uploadedGen, 0, 'uploadedGen not advanced on OOM');
  assert.equal(s.shownEpoch, 0, 'stale shownEpoch preserved for retry');

  // Next draw retries once OOM clears -> succeeds and uploads the preserved valid frame
  env.H._debugTexSourceOf(base + id);
  assert.equal(s.uploadedGen, s.shownGen, 'retry after transient OOM succeeds');
  assert.ok(s.tex !== null, 'texture allocated on successful retry');
  assert.equal(s.shownEpoch, 1, 'successful upload advances shownEpoch to current GPU epoch');
  assert.equal(closed, 0);

  // Subcase B: persistent OOM bounds retries at STREAM_RECOVER_OOM_MAX (3) without closing s.shown
  oomLeft = 99;
  texUploads = 0;
  env.initialCanvas.dispatch('webglcontextlost', { preventDefault() {} });
  env.initialCanvas.dispatch('webglcontextrestored', {});
  while (env.rafs.length > 0) env.rafs.shift()(48);
  // Attempt 1 ran in contextRestored; trigger 5 more draws
  for (let i = 0; i < 5; i++) env.H._debugTexSourceOf(base + id);
  assert.equal(texUploads, 3, 'persistent OOM retries are bounded at 3 attempts');
  assert.equal(s.shown, validFrame, 's.shown remains preserved even after OOM retry budget exhausted');
  assert.equal(closed, 0, 's.shown never closed due to OOM');
  assert.equal(s.uploadedGen, 0);

  env.H.stop();
});

test('Pre-reset queued stream frame latched via streamShow after GPU reset is recovery-checked and dropped if invalid', async () => {
  let glErr = 0;
  let glGetErrorCalls = 0;
  const env = createEnv({
    search: '?INVAR_WEB_BACKEND=webgl2',
    hostInstrument: (src) => src.replace(
      'globalThis.__mbhost = H;',
      'H._debugStream = (id) => streams.get(id); globalThis.__mbhost = H;'
    ),
    onWebgl2Context: (gl) => {
      gl.NO_ERROR = 0;
      gl.OUT_OF_MEMORY = 0x0505;
      gl.getError = () => {
        const e = glErr;
        glErr = 0;
        return e;
      };
      const origTexImage2D = gl.texImage2D.bind(gl);
      gl.texImage2D = (...args) => {
        const src = args[args.length - 1];
        if (src && src._deadAfterCrash) {
          glErr = 0x0501; // GL_INVALID_VALUE
          return;
        }
        return origTexImage2D(...args);
      };
    },
  });

  env.H.run('queued-pre-reset-frame', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  while (env.rafs.length > 0) env.rafs.shift()(16);

  const id = env.H.streamOpen();
  const s = env.H._debugStream(id);
  let deadClosed = 0;
  const queuedDead = { width: 64, height: 64, _deadAfterCrash: false, close() { deadClosed++; } };
  // Enqueued BEFORE GPU reset, but NOT yet latched with streamShow
  assert.equal(env.H.streamPicture(id, 1, queuedDead), true);

  // GPU resets while frame sits in s.decoded
  env.initialCanvas.dispatch('webglcontextlost', { preventDefault() {} });
  queuedDead._deadAfterCrash = true;
  env.initialCanvas.dispatch('webglcontextrestored', {});
  while (env.rafs.length > 0) env.rafs.shift()(32);

  // App consumes streamNext and latches the pre-reset frame AFTER recovery
  assert.equal(env.H.streamNext(id), 'f 1 64 64');
  env.H.streamShow(id, 1);

  assert.equal(s.shown, null, 'invalid pre-reset queued frame is dropped on post-reset streamShow');
  assert.equal(deadClosed, 1, 'invalid pre-reset queued frame is closed once');
  assert.equal(s.tex, null, 'empty texture is deleted');
  assert.equal(s.uploadedGen, 0, 'uploadedGen stays 0');
  assert.equal(glErr, 0, 'GL_INVALID_VALUE error is drained');

  // Fresh post-reset frame takes zero-getError hot path
  const fresh = { width: 64, height: 64, _deadAfterCrash: false, close() {} };
  assert.equal(env.H.streamPicture(id, 2, fresh), true);
  const errCallsBefore = glGetErrorCalls;
  env.H.streamShow(id, 2);
  assert.equal(s.uploadedGen, s.shownGen, 'fresh post-reset frame uploads cleanly');
  assert.equal(glGetErrorCalls, errCallsBefore, 'fresh post-reset frame uses zero-getError hot path');

  env.H.stop();
});

test('Recovery gl.createTexture() returning null obeys OOM retry budget, drains 1285, and ignores context-lost', async () => {
  let glErr = 0;
  let createCalls = 0;
  let forceNullCreate = false;
  let glContextLost = false;
  const env = createEnv({
    search: '?INVAR_WEB_BACKEND=webgl2',
    hostInstrument: (src) => src.replace(
      'globalThis.__mbhost = H;',
      'H._debugStream = (id) => streams.get(id); H._debugTexSourceOf = (tid) => texSourceOf(tid); H._debugStreamTexBase = () => STREAM_TEX; globalThis.__mbhost = H;'
    ),
    onWebgl2Context: (gl) => {
      gl.NO_ERROR = 0;
      gl.OUT_OF_MEMORY = 0x0505;
      gl.isContextLost = () => glContextLost;
      gl.getError = () => {
        const e = glErr;
        glErr = 0;
        return e;
      };
      const origCreate = gl.createTexture.bind(gl);
      gl.createTexture = () => {
        createCalls++;
        if (forceNullCreate) {
          if (!glContextLost) glErr = 0x0505;
          return null;
        }
        return origCreate();
      };
    },
  });

  env.H.run('create-tex-null-oom', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  while (env.rafs.length > 0) env.rafs.shift()(16);

  const base = env.H._debugStreamTexBase();
  const id = env.H.streamOpen();
  let closed = 0;
  const frame = { width: 32, height: 32, close() { closed++; } };
  assert.equal(env.H.streamPicture(id, 1, frame), true);
  env.H.streamShow(id, 1);
  const s = env.H._debugStream(id);

  // Trigger GPU reset with gl.createTexture() failing with OOM (null + 0x0505)
  createCalls = 0;
  forceNullCreate = true;
  env.initialCanvas.dispatch('webglcontextlost', { preventDefault() {} });
  env.initialCanvas.dispatch('webglcontextrestored', {});
  while (env.rafs.length > 0) env.rafs.shift()(32);

  // Trigger 8 more draws: total createTexture attempts on this stream must cap at 3
  const callsAfterRestore = createCalls;
  for (let i = 0; i < 8; i++) env.H._debugTexSourceOf(base + id);
  assert.equal(createCalls - callsAfterRestore, 2, 'only 2 additional attempts after restore (3 total cap)');
  assert.equal(glErr, 0, 'GL_OUT_OF_MEMORY error drained clean');
  assert.equal(closed, 0, 'valid frame preserved on allocation OOM');
  assert.equal(s.shown, frame);
  assert.equal(s.recoverOomRetries, 3);
  assert.equal(s.recoverOomExhaustedGen, s.shownGen);

  // Next reset clears OOM budget; if context is lost during createTexture(), budget is not burned
  env.initialCanvas.dispatch('webglcontextlost', { preventDefault() {} });
  glContextLost = true;
  env.initialCanvas.dispatch('webglcontextrestored', {});
  assert.equal(s.recoverOomRetries, 0, 'context-lost does not consume OOM retry budget');
  assert.equal(closed, 0);

  glContextLost = false;
  forceNullCreate = false;
  env.H._debugTexSourceOf(base + id);
  assert.equal(s.uploadedGen, s.shownGen, 'recovery succeeds once allocation recovers');

  env.H.stop();
});

test('Re-entrant H.stop() during fallbackToWebGL2 callbacks aborts teardown cleanly with zero leaks or OUTSIDE_GPU_RESET', async () => {
  // Subcase A: H.stop() called synchronously inside active touch pointer-cancel callback (kind 13)
  const canvases2dA = [];
  const outsideEventsA = [];
  const mockGpuA = makeMockGpu();
  const envA = createEnv({
    search: '?INVAR_WEB_BACKEND=webgpu',
    mockGpu: mockGpuA,
    on2dContext: (canvasEl) => {
      const ctx = {
        font: '10px sans-serif', fillStyle: '#000', textBaseline: 'alphabetic',
        isContextLost: () => false,
        measureText: () => ({ width: 8, actualBoundingBoxLeft: 0, actualBoundingBoxRight: 8, actualBoundingBoxAscent: 10, actualBoundingBoxDescent: 2 }),
        clearRect() {}, fillText() {}, drawImage() {},
        getImageData: (_x, _y, w, h) => ({ data: new Uint8ClampedArray(w * h * 4), width: w, height: h }),
      };
      canvases2dA.push({ el: canvasEl, ctx });
      return ctx;
    },
  });

  envA.H.setOutside((kind, a, b) => { outsideEventsA.push([kind, a, b]); });
  envA.H.run('reentrant-stop-pointer', () => drawOneRect(envA.H), (kind) => {
    if (kind === 13) envA.H.stop();
  }, () => {}, () => {}, () => {});
  await envA.H.ready;
  await flushMicrotasks(12);
  while (envA.rafs.length > 0) envA.rafs.shift()(16);
  assert.equal(envA.H.backendKind(), 'webgpu');

  // Start an active touch pointer so fallbackToWebGL2 synchronously dispatches cancel (kind 13)
  envA.currentCanvas().dispatch('pointerdown', {
    pointerId: 7, pointerType: 'touch', isPrimary: true, button: 0, buttons: 1,
    clientX: 10, clientY: 10, preventDefault() {},
  });
  const canvasesBeforeA = canvases2dA.length;
  mockGpuA.triggerLost('unknown');
  await flushMicrotasks(12);

  assert.equal(envA.H.stopped(), true);
  assert.equal(canvases2dA.length, canvasesBeforeA, 'no 2D canvases created after re-entrant H.stop() in pointer cancel');
  assert.equal(outsideEventsA.filter(([k]) => k === 22).length, 0, 'no OUTSIDE_GPU_RESET after re-entrant H.stop()');
  for (const c of canvases2dA) {
    assert.equal((c.el.listeners.get('contextlost') || []).length, 0);
    assert.equal((c.el.listeners.get('contextrestored') || []).length, 0);
  }
  for (const obs of envA.resizeObservers) assert.equal(obs.disconnected, true, 'all ResizeObservers disconnected');

  // Subcase B: H.stop() called synchronously inside layerReadStart cancellation (outside kind 26)
  const canvases2dB = [];
  const outsideEventsB = [];
  const mockGpuB = makeMockGpu();
  const envB = createEnv({
    search: '?INVAR_WEB_BACKEND=webgpu',
    mockGpu: mockGpuB,
    on2dContext: (canvasEl) => {
      const ctx = {
        font: '10px sans-serif', fillStyle: '#000', textBaseline: 'alphabetic',
        isContextLost: () => false,
        measureText: () => ({ width: 8, actualBoundingBoxLeft: 0, actualBoundingBoxRight: 8, actualBoundingBoxAscent: 10, actualBoundingBoxDescent: 2 }),
        clearRect() {}, fillText() {}, drawImage() {},
        getImageData: (_x, _y, w, h) => ({ data: new Uint8ClampedArray(w * h * 4), width: w, height: h }),
      };
      canvases2dB.push({ el: canvasEl, ctx });
      return ctx;
    },
  });

  envB.H.setOutside((kind, a, b) => {
    outsideEventsB.push([kind, a, b]);
    if (kind === 26) envB.H.stop();
  });
  envB.H.run('reentrant-stop-layer-read', () => drawOneRect(envB.H), () => {}, () => {}, () => {}, () => {});
  await envB.H.ready;
  await flushMicrotasks(12);
  while (envB.rafs.length > 0) envB.rafs.shift()(16);
  const inst = new Float64Array(32);
  inst[0] = 0; inst[1] = 0; inst[2] = 4; inst[3] = 4; inst[8] = 1; inst[9] = 0; inst[10] = 0; inst[11] = 1;
  assert.equal(envB.H.layerRender(31, 4, 4, 1, inst, 1), 1);
  const req = envB.H.layerReadStart(31);
  assert.ok(req > 0);
  const canvasesBeforeB = canvases2dB.length;
  mockGpuB.triggerLost('unknown');
  await flushMicrotasks(12);

  assert.equal(envB.H.stopped(), true);
  assert.equal(outsideEventsB.filter(([k]) => k === 26).length, 1, 'layer read cancel delivered once');
  assert.equal(outsideEventsB.filter(([k]) => k === 22).length, 0, 'no OUTSIDE_GPU_RESET after re-entrant H.stop() in layer read cancel');
  assert.equal(canvases2dB.length, canvasesBeforeB, 'no 2D canvases created after re-entrant H.stop()');
  for (const c of canvases2dB) {
    assert.equal((c.el.listeners.get('contextlost') || []).length, 0);
    assert.equal((c.el.listeners.get('contextrestored') || []).length, 0);
  }
  for (const obs of envB.resizeObservers) assert.equal(obs.disconnected, true, 'all ResizeObservers disconnected');
});

test('H.stop() disconnects ResizeObservers across all open windows and suppresses late popup pagehide outside notifications', async () => {
  const outsideEvents = [];
  const env = createEnv({ search: '?INVAR_WEB_BACKEND=webgl2' });
  const popupListeners = new Map();
  env.win.open = () => {
    const pBody = {
      tagName: 'BODY', children: [], style: { cssText: '' },
      appendChild(ch) { this.children.push(ch); ch.parentNode = this; return ch; },
      insertBefore(ch) { this.children.push(ch); ch.parentNode = this; return ch; },
      removeChild(ch) { const i = this.children.indexOf(ch); if (i >= 0) this.children.splice(i, 1); },
      replaceChild(next, old) { const i = this.children.indexOf(old); if (i >= 0) this.children[i] = next; return old; },
    };
    const pDoc = {
      title: '', body: pBody, head: { appendChild() {}, style: {} }, documentElement: { style: {} },
      createElement: (tag) => env.document.createElement(tag),
      getElementById: (id) => pBody.children.find((el) => el.id === id) || null,
      addEventListener() {},
    };
    return {
      document: pDoc, closed: false, devicePixelRatio: 1, innerWidth: 320, innerHeight: 240,
      ResizeObserver: env.win.ResizeObserver,
      addEventListener(type, fn) {
        if (!popupListeners.has(type)) popupListeners.set(type, []);
        popupListeners.get(type).push(fn);
      },
      removeEventListener() {},
      requestAnimationFrame: (fn) => env.win.requestAnimationFrame(fn),
      cancelAnimationFrame() {}, focus() {}, close() { this.closed = true; },
    };
  };

  env.H.setOutside((kind, a, b) => { outsideEvents.push([kind, a, b]); });
  env.H.run('multi-win-stop', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  while (env.rafs.length > 0) env.rafs.shift()(16);

  const wid = env.H.windows(1, 0, JSON.stringify({ title: 'pop', w: 320, h: 240 }));
  assert.ok(wid > 0, 'popup window opened');
  assert.ok(env.resizeObservers.length >= 2, 'ResizeObservers created for both main and popup windows');

  env.H.stop();
  for (const obs of env.resizeObservers) {
    assert.equal(obs.disconnected, true, 'every window ResizeObserver disconnected by H.stop()');
  }

  // Late popup pagehide after H.stop() must NOT emit OUTSIDE_WINDOW (17)
  for (const fn of [...(popupListeners.get('pagehide') || [])]) fn({});
  await flushMicrotasks();
  assert.equal(outsideEvents.filter(([k]) => k === 17).length, 0, 'no OUTSIDE_WINDOW emitted after H.stop()');
});

test('VideoDecoder frame submitted before GPU reset and output after recovery is recovery-checked while post-reset frames stay zero-getError', async () => {
  let glErr = 0;
  let glGetErrorCalls = 0;
  const decoders = [];
  class MockVideoDecoder {
    static async isConfigSupported() { return { supported: true }; }
    constructor(init) {
      this.init = init;
      this.state = 'unconfigured';
      this.chunks = [];
      decoders.push(this);
    }
    configure() { this.state = 'configured'; }
    decode(chunk) { this.chunks.push(chunk); }
    close() { this.state = 'closed'; }
  }
  class MockEncodedVideoChunk {
    constructor(init) { Object.assign(this, init); }
  }

  const env = createEnv({
    search: '?INVAR_WEB_BACKEND=webgl2',
    windowExtra: { VideoDecoder: MockVideoDecoder, EncodedVideoChunk: MockEncodedVideoChunk },
    hostInstrument: (src) => src.replace(
      'globalThis.__mbhost = H;',
      'H._debugStream = (id) => streams.get(id); globalThis.__mbhost = H;'
    ),
    onWebgl2Context: (gl) => {
      gl.NO_ERROR = 0;
      gl.OUT_OF_MEMORY = 0x0505;
      gl.getError = () => {
        glGetErrorCalls++;
        const e = glErr;
        glErr = 0;
        return e;
      };
      const origTexImage2D = gl.texImage2D.bind(gl);
      gl.texImage2D = (...args) => {
        const src = args[args.length - 1];
        if (src && src._deadAfterCrash) {
          glErr = 0x0501; // GL_INVALID_VALUE
          return;
        }
        return origTexImage2D(...args);
      };
    },
  });

  env.H.run('videodecoder-inflight-cross-reset', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  await flushMicrotasks(8);
  while (env.rafs.length > 0) env.rafs.shift()(16);

  const id = env.H.streamOpen();
  const s = env.H._debugStream(id);
  env.H.streamH264(id, new Uint8Array([1, 0x42, 0x00, 0x1e]), 24, 24);
  assert.equal(decoders.length, 1);
  const dec = decoders[0];

  // 1. Submit keyframe BEFORE GPU reset; keep it in-flight inside VideoDecoder (not yet output)
  env.H.streamFrame(id, new Uint8Array([0, 0, 0, 1, 0x65]), true, 1000);
  assert.equal(s.decoded.length, 0);
  assert.equal(s.paced.length, 0);

  // 2. GPU resets while chunk ts=1000 is still in-flight
  env.initialCanvas.dispatch('webglcontextlost', { preventDefault() {} });
  env.initialCanvas.dispatch('webglcontextrestored', {});
  while (env.rafs.length > 0) env.rafs.shift()(32);

  // 3. VideoDecoder emits the pre-reset frame AFTER GPU recovery
  let deadClosed = 0;
  const deadFrame = {
    timestamp: 1000, displayWidth: 24, displayHeight: 24, _deadAfterCrash: true,
    close() { deadClosed++; },
  };
  dec.init.output(deadFrame);
  assert.equal(env.H.streamNext(id), 'f 1000 24 24');
  env.H.streamShow(id, 1000);

  assert.equal(s.shown, null, 'pre-reset in-flight VideoDecoder frame dropped on post-reset upload error');
  assert.equal(deadClosed, 1, 'invalid pre-reset in-flight frame closed once');
  assert.equal(s.tex, null, 'empty texture deleted');
  assert.equal(s.uploadedGen, 0, 'uploadedGen not advanced');
  assert.equal(glErr, 0, 'GL_INVALID_VALUE drained');

  // 4. Missing-metadata output on a pre-reset decoder also conservatively runs recovery check
  while (env.rafs.length > 0) env.rafs.shift()(48);
  let missClosed = 0;
  const missFrame = {
    timestamp: 1500, displayWidth: 24, displayHeight: 24, _deadAfterCrash: true,
    close() { missClosed++; },
  };
  dec.init.output(missFrame);
  while (env.rafs.length > 0) env.rafs.shift()(64);
  assert.equal(env.H.streamNext(id), 'f 1500 24 24');
  env.H.streamShow(id, 1500);
  assert.equal(s.shown, null, 'missing-meta output after cross-epoch reset conservatively checked and dropped');
  assert.equal(missClosed, 1);
  assert.equal(glErr, 0);

  // 5. Post-reset submitted frame uploads cleanly with ZERO synchronous gl.getError() calls
  while (env.rafs.length > 0) env.rafs.shift()(80);
  env.H.streamFrame(id, new Uint8Array([0, 0, 0, 1, 0x65]), true, 2000);
  const freshFrame = {
    timestamp: 2000, displayWidth: 24, displayHeight: 24, _deadAfterCrash: false,
    close() {},
  };
  dec.init.output(freshFrame);
  while (env.rafs.length > 0) env.rafs.shift()(96);
  assert.equal(env.H.streamNext(id), 'f 2000 24 24');
  const getErrBefore = glGetErrorCalls;
  env.H.streamShow(id, 2000);
  assert.equal(s.shown, freshFrame, 'post-reset VideoDecoder frame uploads normally');
  assert.equal(s.uploadedGen, s.shownGen);
  assert.equal(glGetErrorCalls, getErrBefore, 'post-reset VideoDecoder frame takes zero-getError hot path');

  env.H.stop();
});

test('Same-timestamp VideoDecoder re-submission across GPU reset keeps FIFO epochs and streamShow picks newest frame', async () => {
  let glErr = 0;
  let glGetErrorCalls = 0;
  const decoders = [];
  let failNextDecode = false;
  class MockVideoDecoder {
    static async isConfigSupported() { return { supported: true }; }
    constructor(init) {
      this.init = init;
      this.state = 'unconfigured';
      decoders.push(this);
    }
    configure() { this.state = 'configured'; }
    decode() {
      if (failNextDecode) {
        failNextDecode = false;
        throw new Error('decode-rejected');
      }
    }
    close() { this.state = 'closed'; }
  }
  class MockEncodedVideoChunk {
    constructor(init) { Object.assign(this, init); }
  }

  const env = createEnv({
    search: '?INVAR_WEB_BACKEND=webgl2',
    windowExtra: { VideoDecoder: MockVideoDecoder, EncodedVideoChunk: MockEncodedVideoChunk },
    hostInstrument: (src) => src.replace(
      'globalThis.__mbhost = H;',
      'H._debugStream = (id) => streams.get(id); globalThis.__mbhost = H;'
    ),
    onWebgl2Context: (gl) => {
      gl.NO_ERROR = 0;
      gl.OUT_OF_MEMORY = 0x0505;
      gl.getError = () => {
        glGetErrorCalls++;
        const e = glErr;
        glErr = 0;
        return e;
      };
      const origTexImage2D = gl.texImage2D.bind(gl);
      gl.texImage2D = (...args) => {
        const src = args[args.length - 1];
        if (src && src._deadAfterCrash) {
          glErr = 0x0501; // GL_INVALID_VALUE
          return;
        }
        return origTexImage2D(...args);
      };
    },
  });

  env.H.run('same-ts-cross-reset', () => {}, () => {}, () => {}, () => {}, () => {});
  await env.H.ready;
  await flushMicrotasks(8);
  while (env.rafs.length > 0) env.rafs.shift()(16);

  // Subcase A: old bad ts=1000 submitted before reset, new good ts=1000 submitted after reset,
  // old bad outputs first and is shown immediately, then new good outputs and is shown on hot path.
  const idA = env.H.streamOpen();
  const sA = env.H._debugStream(idA);
  env.H.streamH264(idA, new Uint8Array([1, 0x42, 0x00, 0x1e]), 24, 24);
  const decA = decoders[0];

  env.H.streamFrame(idA, new Uint8Array([0, 0, 0, 1, 0x65]), true, 1000);
  env.initialCanvas.dispatch('webglcontextlost', { preventDefault() {} });
  env.initialCanvas.dispatch('webglcontextrestored', {});
  while (env.rafs.length > 0) env.rafs.shift()(32);

  // Re-submit same ts=1000 after GPU recovery before old output arrives
  env.H.streamFrame(idA, new Uint8Array([0, 0, 0, 1, 0x65]), true, 1000);

  let oldClosedA = 0;
  const oldBadA = { timestamp: 1000, displayWidth: 24, displayHeight: 24, _deadAfterCrash: true, close() { oldClosedA++; } };
  decA.init.output(oldBadA);
  while (env.H.streamNext(idA).startsWith('d ')) {}
  env.H.streamShow(idA, 1000);

  assert.equal(sA.shown, null, 'old bad same-ts frame inherits pre-reset epoch and is dropped');
  assert.equal(oldClosedA, 1, 'old bad same-ts frame closed once');
  assert.equal(sA.tex, null, 'empty texture deleted');
  assert.equal(sA.uploadedGen, 0);
  assert.equal(glErr, 0, 'GL_INVALID_VALUE drained');

  while (env.rafs.length > 0) env.rafs.shift()(48);
  const newGoodA = { timestamp: 1000, displayWidth: 24, displayHeight: 24, _deadAfterCrash: false, close() {} };
  decA.init.output(newGoodA);
  while (env.rafs.length > 0) env.rafs.shift()(64);
  assert.equal(env.H.streamNext(idA), 'f 1000 24 24');
  const getErrBeforeA = glGetErrorCalls;
  env.H.streamShow(idA, 1000);
  assert.equal(sA.shown, newGoodA, 'new good same-ts frame uploads cleanly');
  assert.equal(sA.uploadedGen, sA.shownGen);
  assert.equal(glGetErrorCalls, getErrBeforeA, 'new good same-ts frame uses zero-getError hot path');

  // Subcase B: both old bad ts=1000 and new good ts=1000 arrive in s.decoded before streamShow(1000) ->
  // streamShow picks the newest frame (newGoodB) and closes oldBadB without uploading oldBadB.
  const idB = env.H.streamOpen();
  const sB = env.H._debugStream(idB);
  env.H.streamH264(idB, new Uint8Array([1, 0x42, 0x00, 0x1e]), 24, 24);
  const decB = decoders[1];

  env.H.streamFrame(idB, new Uint8Array([0, 0, 0, 1, 0x65]), true, 1000);
  env.initialCanvas.dispatch('webglcontextlost', { preventDefault() {} });
  env.initialCanvas.dispatch('webglcontextrestored', {});
  while (env.rafs.length > 0) env.rafs.shift()(80);

  env.H.streamFrame(idB, new Uint8Array([0, 0, 0, 1, 0x65]), true, 1000);

  let oldClosedB = 0;
  let newClosedB = 0;
  const oldBadB = { timestamp: 1000, displayWidth: 24, displayHeight: 24, _deadAfterCrash: true, close() { oldClosedB++; } };
  const newGoodB = { timestamp: 1000, displayWidth: 24, displayHeight: 24, _deadAfterCrash: false, close() { newClosedB++; } };
  decB.init.output(oldBadB);
  while (env.rafs.length > 0) env.rafs.shift()(96);
  decB.init.output(newGoodB);
  while (env.rafs.length > 0) env.rafs.shift()(112);

  const getErrBeforeB = glGetErrorCalls;
  env.H.streamShow(idB, 1000);
  assert.equal(sB.shown, newGoodB, 'streamShow picks newest matching same-ts frame');
  assert.equal(oldClosedB, 1, 'older same-ts frame is closed');
  assert.equal(newClosedB, 0, 'newest same-ts frame stays open');
  assert.equal(sB.uploadedGen, sB.shownGen);
  assert.equal(glErr, 0);
  assert.equal(glGetErrorCalls, getErrBeforeB, 'newest post-reset same-ts frame uses zero-getError hot path');

  env.H.stop();
});

test('clipboard bytesToPngBlob closes bitmap before async encode and zeroes canvas on sync throw or async reject', async () => {
  const events = [];
  const canvases = [];
  let failMode = 'none'; // 'none' | 'sync-draw' | 'sync-convert' | 'async-reject'

  class FakeOffscreenCanvas {
    constructor(w, h) {
      this.width = w;
      this.height = h;
      canvases.push(this);
    }
    getContext(kind) {
      if (kind !== '2d') return null;
      return {
        drawImage() {
          events.push('draw');
          if (failMode === 'sync-draw') throw new Error('sync draw failure');
        },
      };
    }
    convertToBlob() {
      events.push('convert-start');
      if (failMode === 'sync-convert') throw new Error('sync convert failure');
      if (failMode === 'async-reject') return Promise.reject(new Error('async convert failure'));
      return Promise.resolve(new Blob([new Uint8Array([0x89, 0x50, 0x4e, 0x47])], { type: 'image/png' }));
    }
  }

  let writtenBlobPromise = null;
  const env = createEnv({
    navigatorExtra: {
      clipboard: {
        async write(items) {
          await items[0].items['image/png'];
        },
      },
    },
    windowExtra: {
      OffscreenCanvas: FakeOffscreenCanvas,
      ClipboardItem: class FakeClipboardItem {
        constructor(items) {
          this.items = items;
          writtenBlobPromise = items['image/png'];
        }
      },
      createImageBitmap: async () => ({
        width: 64,
        height: 48,
        close() { events.push('bmp-close'); },
      }),
    },
  });

  // Non-PNG bytes trigger bytesToPngBlob bitmap + OffscreenCanvas path.
  const jpegBytes = new Uint8Array([0xff, 0xd8, 0xff, 0xe0, 1, 2, 3, 4]);

  // 1. Success path: bmp.close() runs BEFORE convertToBlob(), and canvas is zeroed afterward.
  failMode = 'none';
  events.length = 0;
  canvases.length = 0;
  const ok1 = await env.H.clipboardImageThen(jpegBytes);
  assert.equal(ok1, true, 'clipboardImageThen succeeds on valid OffscreenCanvas path');
  assert.deepEqual(events, ['draw', 'bmp-close', 'convert-start'], 'bitmap closed immediately after drawImage before async encode');
  assert.equal(canvases.length, 1);
  assert.equal(canvases[0].width, 0, 'OffscreenCanvas width zeroed after encode');
  assert.equal(canvases[0].height, 0, 'OffscreenCanvas height zeroed after encode');

  // 2. Synchronous throw inside drawImage still closes bitmap and zeroes canvas.
  failMode = 'sync-draw';
  events.length = 0;
  canvases.length = 0;
  const ok2 = await env.H.clipboardImageThen(jpegBytes);
  assert.equal(ok2, false, 'clipboardImageThen resolves false on sync draw throw');
  assert.deepEqual(events, ['draw', 'bmp-close']);
  assert.equal(canvases.length, 1);
  assert.equal(canvases[0].width, 0, 'canvas width zeroed on sync draw throw');
  assert.equal(canvases[0].height, 0, 'canvas height zeroed on sync draw throw');

  // 3. Synchronous throw inside convertToBlob still zeroes canvas (bitmap closed once).
  failMode = 'sync-convert';
  events.length = 0;
  canvases.length = 0;
  const ok3 = await env.H.clipboardImageThen(jpegBytes);
  assert.equal(ok3, false, 'clipboardImageThen resolves false on sync convertToBlob throw');
  assert.deepEqual(events, ['draw', 'bmp-close', 'convert-start']);
  assert.equal(canvases.length, 1);
  assert.equal(canvases[0].width, 0, 'canvas width zeroed on sync convertToBlob throw');
  assert.equal(canvases[0].height, 0, 'canvas height zeroed on sync convertToBlob throw');

  // 4. Async rejection from convertToBlob still zeroes canvas.
  failMode = 'async-reject';
  events.length = 0;
  canvases.length = 0;
  const ok4 = await env.H.clipboardImageThen(jpegBytes);
  assert.equal(ok4, false, 'clipboardImageThen resolves false on async convertToBlob rejection');
  assert.deepEqual(events, ['draw', 'bmp-close', 'convert-start']);
  assert.equal(canvases.length, 1);
  assert.equal(canvases[0].width, 0, 'canvas width zeroed on async convertToBlob rejection');
  assert.equal(canvases[0].height, 0, 'canvas height zeroed on async convertToBlob rejection');
  assert.ok(writtenBlobPromise !== null);

  env.H.stop();
});

test('clipboard paste asPng closes bitmap before toBlob and zeroes DOM canvas on both success and throw', async () => {
  const events = [];
  const tempCanvases = [];
  let failDraw = false;

  const fakeJpegBlob = {
    type: 'image/jpeg',
    size: 16,
    async arrayBuffer() { return new Uint8Array([0xff, 0xd8, 0xff, 0xe0]).buffer; },
  };
  const env = createEnv({
    navigatorExtra: {
      clipboard: {
        async read() {
          return [{ types: ['image/jpeg'], async getType() { return fakeJpegBlob; } }];
        },
      },
    },
    on2dContext(c) {
      tempCanvases.push(c);
      c.toBlob = (cb) => {
        events.push('toBlob');
        cb(new Blob([new Uint8Array([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a])], { type: 'image/png' }));
      };
      return {
        drawImage() {
          events.push('draw');
          if (failDraw) throw new Error('asPng draw failure');
        },
      };
    },
    windowExtra: {
      createImageBitmap: async () => ({
        width: 32,
        height: 24,
        close() { events.push('bmp-close'); },
      }),
    },
  });

  // 1. Success path: bmp closed before toBlob, canvas zeroed before clipRead finishes.
  failDraw = false;
  events.length = 0;
  tempCanvases.length = 0;
  const id1 = env.H.clipRead();
  await flushMicrotasks(20);
  assert.equal(env.H.clipState(id1), 1, 'clipRead finished');
  assert.equal(env.H.clipPicture(id1), 1, 'asPng succeeded');
  assert.deepEqual(events, ['draw', 'bmp-close', 'toBlob'], 'asPng closes bitmap before toBlob');
  assert.equal(tempCanvases.length, 1);
  assert.equal(tempCanvases[0].width, 0, 'asPng zeroes DOM canvas width on success');
  assert.equal(tempCanvases[0].height, 0, 'asPng zeroes DOM canvas height on success');
  env.H.clipEnd(id1);

  // 2. Sync draw failure still closes bitmap once and zeroes DOM canvas.
  failDraw = true;
  events.length = 0;
  tempCanvases.length = 0;
  const id2 = env.H.clipRead();
  await flushMicrotasks(20);
  assert.equal(env.H.clipState(id2), 1, 'clipRead finished on throw');
  assert.equal(env.H.clipPicture(id2), 3, 'asPng draw throw surfaces failure cleanly');
  assert.deepEqual(events, ['draw', 'bmp-close'], 'bitmap closed once on sync draw throw');
  assert.equal(tempCanvases.length, 1);
  assert.equal(tempCanvases[0].width, 0, 'asPng zeroes DOM canvas width on throw');
  assert.equal(tempCanvases[0].height, 0, 'asPng zeroes DOM canvas height on throw');
  env.H.clipEnd(id2);

  env.H.stop();
});
