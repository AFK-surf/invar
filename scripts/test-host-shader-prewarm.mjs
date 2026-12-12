#!/usr/bin/env node
// Tests for the Web host's WebGL2 programs: the first ones compiled and linked in one batch with no status read as the
// context is made, a frame waiting only for the programs it draws with (those it needs and nobody started, started side
// by side before any is waited for), the rest prewarmed in the background (KHR_parallel_shader_compile) once a frame
// is presented and adopted without linking again, the prewarm cancelled by a lost context and let go of by a closed
// window, link failures told with their logs, and the merged liquid's program built without the droplet's GLSL.
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import test from 'node:test';
import vm from 'node:vm';

const source = readFileSync(new URL('../web/host.js', import.meta.url), 'utf8');

const VERTEX_SHADER = 0x8b31;
const FRAGMENT_SHADER = 0x8b30;

function makeMockGl({ parallel, fenceSync = false, failLink = null, f16 = null, completionStatus = null, syncStatus = null }) {
  let nextId = 1;
  let lost = false;
  let queuedErr = 0;
  const ops = [];
  const shaderSrc = new Map();
  const progShaders = new Map();
  const createdProgs = new Set();
  const createdShaders = new Set();
  const createdVs = new Set();
  const deletedProgs = new Set();
  const deletedShaders = new Set();
  const createdSyncs = new Set();
  const deletedSyncs = new Set();
  const COMPLETION_STATUS_KHR = 0x91b1;
  const SYNC_GPU_COMMANDS_COMPLETE = 0x9117;
  const SYNC_STATUS = 0x9114;
  const UNSIGNALED = 0x9118;
  const SIGNALED = 0x9119;
  const baseTarget = {
    VERTEX_SHADER,
    FRAGMENT_SHADER,
    COMPILE_STATUS: 0x8b81,
    LINK_STATUS: 0x8b82,
    NO_ERROR: 0,
    OUT_OF_MEMORY: 0x0505,
    INVALID_ENUM: 0x0500,
    RGBA8: 0x8058,
    RGBA16F: 0x881a,
    RGBA: 0x1908,
    UNSIGNED_BYTE: 0x1401,
    FLOAT: 0x1406,
    READ_FRAMEBUFFER: 0x8ca8,
    READ_FRAMEBUFFER_BINDING: 0x8caa,
    PACK_ALIGNMENT: 0x0d05,
    MAX_TEXTURE_SIZE: 0x0d33,
    MAX_ARRAY_TEXTURE_LAYERS: 0x88ff,
    FRAMEBUFFER_COMPLETE: 0x8cd5,
    FRAMEBUFFER_UNSUPPORTED: 0x8cdd,
    FRAMEBUFFER_BINDING: 0x8ca6,
  };
  if (fenceSync) {
    baseTarget.SYNC_GPU_COMMANDS_COMPLETE = SYNC_GPU_COMMANDS_COMPLETE;
    baseTarget.SYNC_STATUS = SYNC_STATUS;
    baseTarget.UNSIGNALED = UNSIGNALED;
    baseTarget.SIGNALED = SIGNALED;
  }
  const gl = new Proxy(
    baseTarget,
    {
      get(target, name) {
        if (name in target) return target[name];
        if (name === 'fenceSync') {
          if (!fenceSync) return undefined;
          return (cond, flags) => {
            if (lost) return null;
            const sy = { id: nextId++, cond, flags };
            createdSyncs.add(sy.id);
            ops.push(['fenceSync', sy.id, cond, flags]);
            return sy;
          };
        }
        if (name === 'getSyncParameter') {
          if (!fenceSync) return undefined;
          return (sy, pname) => {
            ops.push(['getSyncParameter', sy?.id, pname]);
            if (lost || !sy) return null;
            if (pname === SYNC_STATUS) return (syncStatus ? syncStatus(sy) : true) ? SIGNALED : UNSIGNALED;
            return null;
          };
        }
        if (name === 'deleteSync') {
          if (!fenceSync) return undefined;
          return (sy) => {
            if (sy) deletedSyncs.add(sy.id);
            ops.push(['deleteSync', sy?.id]);
          };
        }
        if (name === 'flush') return () => { ops.push(['flush']); };
        if (name === 'getExtension') {
          return (ext) => {
            if (ext === 'KHR_parallel_shader_compile') return parallel ? { COMPLETION_STATUS_KHR } : null;
            if (ext === 'WEBGL_lose_context') return { loseContext() {}, restoreContext() {} };
            if (ext === 'EXT_color_buffer_float') return f16 ? {} : null;
            return null;
          };
        }
        if (name === 'isContextLost') return () => lost;
        if (name === 'getError') return () => { const e = queuedErr; queuedErr = 0; return e; };
        if (name === 'texStorage2D') {
          return (_t, _l, fmt) => {
            if (!f16) return;
            if (fmt === target.RGBA16F) {
              f16.f16Calls++;
              if (f16.err) queuedErr = f16.err;
            } else if (fmt === target.RGBA8) {
              f16.rgba8Calls++;
            }
          };
        }
        if (name === 'getParameter') {
          return (p) => {
            ops.push(['getParameter', p]);
            if (p === 0x0d33) return 4096;
            if (p === 0x88ff) return 256;
            if (p === 0x0d05) return f16?.packAlign ?? 4;
            if (p === 0x8caa) return f16?.readFb ?? null;
            return null;
          };
        }
        if (name === 'pixelStorei') {
          return (p, v) => {
            if (f16 && p === 0x0d05) f16.packAlign = v;
          };
        }
        if (name === 'bindFramebuffer') {
          return (t, fb) => {
            if (f16 && t === 0x8ca8) f16.readFb = fb;
          };
        }
        if (name === 'readPixels') {
          return (x, y, w, h, fmt, type, buf) => {
            if (f16?.onReadPixels) f16.onReadPixels(x, y, w, h, fmt, type, buf);
          };
        }
        if (name === 'checkFramebufferStatus') return () => 0x8cd5;
        if (name === 'createShader') {
          return (type) => {
            const s = { id: nextId++, type };
            createdShaders.add(s.id);
            if (type === VERTEX_SHADER) createdVs.add(s.id);
            ops.push(['createShader', s.id, type]);
            return s;
          };
        }
        if (name === 'shaderSource') return (s, src) => { shaderSrc.set(s.id, src); ops.push(['shaderSource', s.id, src]); };
        if (name === 'compileShader') return (s) => { ops.push(['compileShader', s.id]); };
        if (name === 'getShaderParameter') {
          return (s, pname) => {
            ops.push(['getShaderParameter', s.id, pname]);
            return !(failLink && failLink(shaderSrc.get(s.id) || ''));
          };
        }
        if (name === 'getShaderInfoLog') return (s) => `shader-log-${s.id}`;
        if (name === 'deleteShader') return (s) => { if (s) deletedShaders.add(s.id); ops.push(['deleteShader', s?.id]); };
        if (name === 'createProgram') {
          return () => {
            const p = { id: nextId++ };
            createdProgs.add(p.id);
            progShaders.set(p.id, []);
            ops.push(['createProgram', p.id]);
            return p;
          };
        }
        if (name === 'attachShader') return (p, s) => { progShaders.get(p.id).push(s); ops.push(['attachShader', p.id, s.id]); };
        if (name === 'linkProgram') return (p) => { ops.push(['linkProgram', p.id]); };
        if (name === 'getProgramParameter') {
          return (p, pname) => {
            ops.push(['getProgramParameter', p.id, pname]);
            if (lost) return false;
            if (pname === COMPLETION_STATUS_KHR) {
              return completionStatus ? !!completionStatus(p) : true;
            }
            if (failLink && (progShaders.get(p.id) || []).some((s) => failLink(shaderSrc.get(s.id) || ''))) return false;
            return true;
          };
        }
        if (name === 'getProgramInfoLog') return (p) => `prog-log-${p.id}`;
        if (name === 'deleteProgram') return (p) => { if (p) deletedProgs.add(p.id); ops.push(['deleteProgram', p?.id]); };
        if (name === 'getUniformLocation') return (p, u) => ({ p: p.id, u });
        if (name === 'useProgram') return (p) => { ops.push(['useProgram', p ? p.id : null]); };
        if (name === 'drawArrays') return (...a) => { ops.push(['drawArrays', ...a]); };
        if (name === 'drawArraysInstanced') return (...a) => { ops.push(['drawArraysInstanced', ...a]); };
        if (name === 'blitFramebuffer') return (...a) => { ops.push(['blitFramebuffer', ...a]); };
        return () => ({});
      },
    },
  );
  const count = (k) => ops.filter((op) => op[0] === k).length;
  // the ONE_KIND of each kind program's fragment shader, in the order they were given their sources
  const oneKinds = () => ops
    .filter((op) => op[0] === 'shaderSource' && /^#version 300 es\n#define ONE_KIND -?\d+\n/.test(op[2]))
    .map((op) => Number(op[2].match(/#define ONE_KIND (-?\d+)/)[1]));
  const postModes = () => ops
    .filter((op) => op[0] === 'shaderSource' && /^#version 300 es\n#define POST_MODE \d+\n/.test(op[2]))
    .map((op) => Number(op[2].match(/#define POST_MODE (\d+)/)[1]));
  return {
    gl, ops, shaderSrc, progShaders, createdProgs, createdShaders, createdVs, deletedProgs, deletedShaders, createdSyncs, deletedSyncs, count, oneKinds, postModes,
    setLost(v) { lost = v; },
  };
}

function makeBrowser({ parallel = true, fenceSync = false, webdriver = false, search = '', failLink = null, onFrame = null, onBootStage = null, f16 = null, completionStatus = null, syncStatus = null, useIdle = true, nowRef = null } = {}) {
  const element = () => ({
    style: {},
    attributes: [],
    listeners: new Map(),
    setAttribute() {},
    appendChild() {},
    remove() {},
    addEventListener(name, f) { this.listeners.set(name, [...(this.listeners.get(name) || []), f]); },
    removeEventListener(name, f) { this.listeners.set(name, (this.listeners.get(name) || []).filter((x) => x !== f)); },
    dispatch(name, e = {}) { for (const f of [...(this.listeners.get(name) || [])]) f(e); },
  });
  const main = makeMockGl({ parallel, fenceSync, failLink, f16, completionStatus, syncStatus });
  const canvas = {
    ...element(),
    width: 0,
    height: 0,
    getContext: () => main.gl,
    getBoundingClientRect: () => ({ width: 200, height: 150, left: 0, top: 0 }),
  };
  const ime = element();
  const document = {
    title: 'main',
    body: element(),
    head: element(),
    documentElement: element(),
    createElement: () => ({ ...element(), getContext: () => ({ measureText: () => ({ width: 8 }) }) }),
    getElementById: (id) => (id === 'c' ? canvas : ime),
    addEventListener() {},
  };
  let nextTimerId = 1;
  const scheduled = [];
  const sched = (kind, fn, delay) => {
    const id = nextTimerId++;
    scheduled.push({ id, kind, fn, delay, cancelled: false, ran: false });
    return id;
  };
  const cancelSched = (id) => {
    const t = scheduled.find((x) => x.id === id);
    if (t) t.cancelled = true;
  };
  const pendingTasks = () => scheduled.filter((t) => !t.cancelled && !t.ran);
  const runNextTask = () => {
    const t = scheduled.find((x) => !x.cancelled && !x.ran);
    if (!t) return null;
    t.ran = true;
    t.fn();
    return t;
  };
  const drainTasks = (limit = 200) => {
    let n = 0;
    while (n < limit && runNextTask()) n++;
    return n;
  };
  const mainRafs = [];
  let nextRafId = 1;
  const cancelMainRaf = (id) => {
    const r = mainRafs.find((x) => x.id === id);
    if (r) r.cancelled = true;
  };
  const runNextRaf = () => {
    const r = mainRafs.find((x) => !x.cancelled && !x.ran);
    if (!r) return false;
    r.ran = true;
    r.fn(nowRef ? nowRef.now : 16);
    return true;
  };
  const popups = [];
  const win = {
    ...element(),
    document,
    navigator: { platform: 'MacIntel', webdriver },
    location: { search },
    URLSearchParams,
    Intl,
    Blob,
    devicePixelRatio: 2,
    performance: { now: () => (nowRef ? nowRef.now : 0) },
    queueMicrotask,
    setTimeout: (fn, ms = 0) => sched('timeout', fn, ms),
    clearTimeout: cancelSched,
    ...(useIdle ? {
      requestIdleCallback: (fn, opts = {}) => sched('idle', fn, opts.timeout ?? 0),
      cancelIdleCallback: cancelSched,
    } : {}),
    requestAnimationFrame(fn) {
      const id = nextRafId++;
      mainRafs.push({ id, fn, cancelled: false, ran: false });
      return id;
    },
    cancelAnimationFrame: cancelMainRaf,
    getComputedStyle: () => ({ backgroundColor: '' }),
    open() {
      const pgl = makeMockGl({ parallel, failLink, completionStatus });
      const pcanvas = {
        ...element(),
        width: 0,
        height: 0,
        getContext: () => pgl.gl,
        getBoundingClientRect: () => ({ width: 200, height: 200, left: 0, top: 0 }),
      };
      const pdoc = {
        title: '',
        body: element(),
        head: element(),
        documentElement: element(),
        createElement: (tag) => (tag === 'canvas' ? pcanvas : element()),
        addEventListener() {},
      };
      const rafs = [];
      const pwin = {
        ...element(),
        closed: false,
        innerWidth: 200,
        innerHeight: 200,
        screenX: 0,
        screenY: 0,
        devicePixelRatio: 1,
        document: pdoc,
        focus() {},
        close() { this.closed = true; },
        requestAnimationFrame(fn) { rafs.push(fn); return rafs.length; },
        cancelAnimationFrame() {},
      };
      popups.push({ win: pwin, canvas: pcanvas, gl: pgl, rafs });
      return pwin;
    },
  };
  win.window = win;
  vm.runInNewContext(source, win, { filename: 'host.js' });
  const H = win.__mbhost;
  if (onBootStage) H.setBootStage(onBootStage);
  H.run('test', () => { if (onFrame) onFrame(H); }, () => {}, () => {}, () => {}, () => {});
  return { H, win, canvas, gl: main, popups, scheduled, pendingTasks, runNextTask, drainTasks, mainRafs, runNextRaf };
}

const INST = 60;
function makeInst(kind, padW = 0, tex = 0) {
  const buf = new Float32Array(INST);
  buf[0] = 10; buf[1] = 10; buf[2] = 60; buf[3] = 40;
  buf[4] = 8;
  buf[5] = kind;
  buf[8] = 0.5; buf[9] = 0.5; buf[10] = 0.5; buf[11] = 0.8;
  buf[16] = -1e9; buf[17] = -1e9; buf[18] = 1e9; buf[19] = 1e9;
  buf[20] = tex;
  buf[23] = padW;
  return buf;
}
function frameOf(...insts) {
  const buf = new Float32Array(insts.length * INST);
  insts.forEach((it, i) => buf.set(it, i * INST));
  return buf;
}

const flushMicrotasks = () => new Promise((r) => setImmediate(r));

// Background idle prewarm plan: lightweight UI kinds first, then post modes 1-2, then glass/lens kinds.
// Never prewarms the fallback uber-shader (-1) or rare modes (hole 9, bubble-tail 13, post 3..6, adaptive).
const PREWARM_KINDS = [0, 1, 2, 7, 11, 4, 10, 3, 5, 20, 21, 6, 8];
const PREWARM_POST_MODES = [1, 2];
const PREWARM_TOTAL = PREWARM_KINDS.length + PREWARM_POST_MODES.length;

// The shader as the GLSL preprocessor leaves it for given macro definitions.
function preprocess(src, defsInit) {
  const defs = new Map(typeof defsInit === 'number' ? [['ONE_KIND', String(defsInit)]] : Object.entries(defsInit).map(([k, v]) => [k, String(v)]));
  const evalExpr = (e) => {
    const js = e
      .replace(/defined\s*\(\s*(\w+)\s*\)/g, (_, n) => (defs.has(n) ? '1' : '0'))
      .replace(/\b[A-Za-z_]\w*\b/g, (n) => (defs.has(n) ? `(${defs.get(n)})` : '0'));
    if (!/^[\s\d()<>=!&|+-]*$/.test(js)) throw new Error(`unexpected #if expression: ${e}`);
    return !!Function(`return (${js});`)();
  };
  const out = [];
  const stack = []; // { live, taken }
  const live = () => stack.every((f) => f.live);
  for (const line of src.split('\n')) {
    const t = line.trim();
    let m;
    if ((m = t.match(/^#if\s+(.*)$/))) {
      const outer = live();
      const v = outer && evalExpr(m[1]);
      stack.push({ live: v, taken: v, outer });
    } else if ((m = t.match(/^#ifdef\s+(\w+)/))) {
      const v = live() && defs.has(m[1]);
      stack.push({ live: v, taken: v, outer: live() });
    } else if ((m = t.match(/^#ifndef\s+(\w+)/))) {
      const outer = live();
      const v = outer && !defs.has(m[1]);
      stack.push({ live: v, taken: v, outer });
    } else if ((m = t.match(/^#elif\s+(.*)$/))) {
      const f = stack.at(-1);
      const v = f.outer && !f.taken && evalExpr(m[1]);
      f.live = v;
      f.taken = f.taken || v;
    } else if (/^#else\b/.test(t)) {
      const f = stack.at(-1);
      f.live = f.outer && !f.taken;
      f.taken = true;
    } else if (/^#endif\b/.test(t)) {
      stack.pop();
    } else if ((m = t.match(/^#define\s+(\w+)(?:\s+(.*))?$/))) {
      if (live()) {
        if (!/\(/.test(m[1])) defs.set(m[1], (m[2] || '1').trim());
        out.push(line);
      }
    } else if (live()) {
      out.push(line);
    }
  }
  assert.equal(stack.length, 0, 'balanced #if / #endif');
  return out.join('\n');
}

test('setupGL queries MAX_ARRAY_TEXTURE_LAYERS first and starts only rect + flat, never heavy shaders', () => {
  const b = makeBrowser({ parallel: true });
  const { ops, count } = b.gl;
  assert.equal(count('getShaderParameter'), 0, 'setupGL never stalls on COMPILE_STATUS');
  assert.equal(count('getProgramParameter'), 0, 'setupGL never stalls on LINK_STATUS');
  assert.equal(count('linkProgram'), 2, 'only tiny rect and flat programs started at context creation');
  assert.deepEqual(b.gl.oneKinds(), [], 'no heavy ONE_KIND fragment shaders compiled during setupGL');
  assert.deepEqual(b.gl.postModes(), [], 'no post blur shaders compiled during setupGL');
  assert.equal(b.gl.createdVs.size, 1, 'only base VS compiled at boot; VS_AD and PVS stay lazy');
  const maxLayersIdx = ops.findIndex((op) => op[0] === 'getParameter' && op[1] === 0x88ff);
  const firstCompileIdx = ops.findIndex((op) => op[0] === 'compileShader');
  assert.ok(maxLayersIdx >= 0 && maxLayersIdx < firstCompileIdx, 'MAX_ARRAY_TEXTURE_LAYERS queried before any compileShader');

  // Frame 1: sharp box, notched rounded box (full ONE_KIND=0 on VS_AD), word -> starts ONE_KIND=0 and ONE_KIND=1 in one batch
  const sharp = makeInst(0);
  const round = makeInst(0);
  round[22] = 4; // notch radius -> full ONE_KIND=0 on VS_AD
  round.set([6, 6, 6, 6], 36);
  const from = ops.length;
  b.H.present(frameOf(sharp, round, makeInst(1)), 3, 1, 1, 1);
  const after = ops.slice(from);
  const links = after.map((op, i) => (op[0] === 'linkProgram' ? i : -1)).filter((i) => i >= 0);
  const linkChecks = after.map((op, i) => (op[0] === 'getProgramParameter' && op[2] === 0x8b82 ? i : -1)).filter((i) => i >= 0);
  assert.deepEqual(b.gl.oneKinds(), [0, 1], 'Frame 1 starts only the ONE_KIND programs it draws');
  assert.equal(links.length, 2, 'Frame 1 links kind 0 and kind 1 (rect already started at boot)');
  assert.equal(linkChecks.length, 4, 'Frame 1 adopts rect, flat, kind 0, and kind 1 before drawing');
  assert.ok(linkChecks[0] > links[links.length - 1], 'all Frame 1 links are submitted before the first LINK_STATUS is read');
  const [instVs, instVsAd] = [...b.gl.createdVs];
  assert.ok(!b.gl.deletedShaders.has(instVs), 'the instances\' vertex shader is kept for programs linked later');
  assert.ok(!b.gl.deletedShaders.has(instVsAd), 'the adaptive instances\' vertex shader is kept for programs linked later');
});

test('non-blocking async shader compile defers Frame 1 via COMPLETION_STATUS_KHR until ready without blocking LINK_STATUS', () => {
  let complete = false;
  const nowRef = { now: 100 };
  const b = makeBrowser({ parallel: true, completionStatus: () => complete, nowRef });
  const gLiq = makeInst(6, 0, -1); gLiq[7] = 10;
  const round = makeInst(0); round.set([6, 6, 6, 6], 36);
  b.H.present(frameOf(round, makeInst(1), gLiq), 3, 1, 1, 1);

  assert.equal(b.H.isShaderWaiting(), true, 'Frame 1 deferred while shaders compile off-thread');
  assert.deepEqual(b.gl.oneKinds(), [20, 16, 1], 'all Frame 1 kinds started in parallel (plain kind 0 -> 16, regular liquid -> 20)');
  assert.deepEqual(b.gl.postModes(), [1, 2], 'needed post modes started in parallel');
  assert.equal(b.gl.ops.filter((op) => op[0] === 'getProgramParameter' && op[2] === 0x8b82).length, 0, 'ZERO blocking LINK_STATUS calls while compiling');
  assert.equal(b.pendingTasks().length, 0, 'prewarm does not arm before Frame 1 actually paints');

  let firstPresentedFired = 0;
  b.H.setOnFirstPresented(() => { firstPresentedFired++; });
  assert.equal(firstPresentedFired, 0, 'onFirstPresented waits until Frame 1 draws');

  // Next rAF while still compiling: polls COMPLETION_STATUS_KHR, still 0 LINK_STATUS calls
  nowRef.now = 116;
  assert.equal(b.runNextRaf(), true);
  assert.equal(b.H.isShaderWaiting(), true, 'still waiting on rAF while compiling');
  assert.equal(b.gl.ops.filter((op) => op[0] === 'getProgramParameter' && op[2] === 0x8b82).length, 0);
  assert.equal(firstPresentedFired, 0);

  // Shaders finish compiling off-thread -> next rAF adopts ALL programs before any draw/blit and arms prewarm
  complete = true;
  nowRef.now = 180;
  const opsBeforeDraw = b.gl.ops.length;
  assert.equal(b.runNextRaf(), true);
  assert.equal(b.H.isShaderWaiting(), false, 'shader wait cleared once drawn');
  assert.equal(firstPresentedFired, 1, 'onFirstPresented fires once Frame 1 paints');
  const drawSlice = b.gl.ops.slice(opsBeforeDraw);
  const linkCheckIndices = drawSlice.map((op, i) => (op[0] === 'getProgramParameter' && op[2] === 0x8b82 ? i : -1)).filter((i) => i >= 0);
  const firstDrawIdx = drawSlice.findIndex((op) => op[0] === 'drawArrays' || op[0] === 'drawArraysInstanced' || op[0] === 'blitFramebuffer');
  assert.ok(linkCheckIndices.length >= 5, 'all Frame 1 programs adopted via LINK_STATUS after completion');
  assert.ok(firstDrawIdx > linkCheckIndices[linkCheckIndices.length - 1], 'all LINK_STATUS checks complete BEFORE the first draw/blit call (no mid-frame pipeline stall)');
  assert.equal(b.pendingTasks().length, 1, 'deferred prewarm arms once Frame 1 paints');

  // Progress resets deadline on slow GPUs, and 20s stuck deadline still forces draw cleanly
  let readyLimit = 0;
  const bSlow = makeBrowser({ parallel: true, completionStatus: (p) => p.id <= readyLimit, nowRef });
  nowRef.now = 1000;
  const frosted = makeInst(5, 0, -2);
  const clrLiq = makeInst(6, 0, -3); clrLiq[11] = 0.0;
  bSlow.H.present(frameOf(frosted, clrLiq), 2, 1, 1, 1);
  assert.equal(bSlow.H.isShaderWaiting(), true);
  // 15s later: one of the Frame 1 shaders completes -> resets 20s stall deadline
  nowRef.now = 16000;
  readyLimit = Math.max(...bSlow.gl.createdProgs) - 1;
  assert.equal(bSlow.runNextRaf(), true);
  assert.equal(bSlow.H.isShaderWaiting(), true, 'progress resets stall timer so slow FXC compiles are not interrupted');
  // 15s after progress (31s total, only 15s since last completion): still waiting cleanly
  nowRef.now = 31000;
  assert.equal(bSlow.runNextRaf(), true);
  assert.equal(bSlow.H.isShaderWaiting(), true, 'still within 20s window after last progress');
  // 21s after last progress with zero further completions -> safety fallback draws
  nowRef.now = 37000;
  assert.equal(bSlow.runNextRaf(), true);
  assert.equal(bSlow.H.isShaderWaiting(), false, '20s stall safety deadline forces draw instead of hanging forever');
});

test('WebGL2 fenceSync fallback defers Frame 1 without blocking LINK_STATUS and keeps idle prewarm off without KHR_parallel_shader_compile', async () => {
  let signaled = false;
  const nowRef = { now: 100 };
  const b = makeBrowser({ parallel: false, fenceSync: true, syncStatus: () => signaled, nowRef });
  const regLiq = makeInst(6, 0, -1); regLiq[7] = 10; regLiq[11] = 0.5;
  b.H.present(frameOf(makeInst(0), regLiq), 2, 1, 1, 1);

  assert.equal(b.H.isShaderWaiting(), true, 'Frame 1 defers via WebGL2 fenceSync when KHR_parallel_shader_compile is absent');
  assert.equal(b.gl.count('fenceSync'), 1, 'attaches one shared fenceSync for the whole Frame 1 batch');
  assert.equal(b.gl.count('flush'), 1, 'flushes command buffer right after fenceSync');
  assert.equal(b.gl.ops.filter((op) => op[0] === 'getProgramParameter' && op[2] === 0x8b82).length, 0, 'ZERO blocking LINK_STATUS while UNSIGNALED');
  assert.equal(b.gl.deletedSyncs.size, 0, 'sync stays alive while UNSIGNALED');

  let firstPresented = 0;
  b.H.setOnFirstPresented(() => { firstPresented++; });

  // Poll on next rAF while still UNSIGNALED: no extra fenceSync, no LINK_STATUS
  nowRef.now = 116;
  assert.equal(b.runNextRaf(), true);
  assert.equal(b.H.isShaderWaiting(), true);
  assert.equal(b.gl.count('fenceSync'), 1, 'does not allocate duplicate fences while polling');
  assert.equal(b.gl.ops.filter((op) => op[0] === 'getProgramParameter' && op[2] === 0x8b82).length, 0);

  // Fence signals -> deletes sync, draws Frame 1, fires onFirstPresented, does NOT arm speculative prewarm
  signaled = true;
  nowRef.now = 180;
  assert.equal(b.runNextRaf(), true);
  assert.equal(b.H.isShaderWaiting(), false, 'draws immediately once fence signals');
  assert.equal(firstPresented, 1, 'onFirstPresented fires after fence-deferred paint');
  assert.equal(b.gl.deletedSyncs.size, b.gl.createdSyncs.size, 'sync deleted cleanly on signal');
  assert.equal(b.pendingTasks().length, 0, 'speculative idle prewarm stays off without KHR_parallel_shader_compile');

  // Stuck fence uses shorter 5s deadline (not 20s) and context loss cleans up live syncs
  signaled = false;
  nowRef.now = 1000;
  b.H.present(frameOf(makeInst(5, 0, -2)), 1, 1, 1, 1);
  assert.equal(b.H.isShaderWaiting(), true);
  nowRef.now = 4500;
  assert.equal(b.runNextRaf(), true);
  assert.equal(b.H.isShaderWaiting(), true, 'still waiting before 5s fence deadline');
  nowRef.now = 6500;
  assert.equal(b.runNextRaf(), true);
  assert.equal(b.H.isShaderWaiting(), false, '5s fence deadline forces draw instead of stalling 20s');

  // Context loss cleans up any live in-flight fences with zero leaks
  signaled = false;
  nowRef.now = 7000;
  b.H.present(frameOf(makeInst(8, 0, 0)), 1, 1, 1, 1);
  assert.equal(b.H.isShaderWaiting(), true);
  b.gl.setLost(true);
  b.canvas.dispatch('webglcontextlost', { preventDefault() {} });
  assert.equal(b.gl.deletedSyncs.size, b.gl.createdSyncs.size, 'context loss deletes every live sync handle');
});

test('adSettling rAF cannot clobber a deferred frame into a partial redraw', () => {
  let complete = true;
  const nowRef = { now: 100 };
  const b = makeBrowser({ parallel: true, completionStatus: () => complete, nowRef });
  // Frame 1: adaptive liquid glass -> sets up cv baseline and starts adSettling + adRaf
  const adLiq = makeInst(6, 0, -1);
  adLiq[7] = 10; adLiq[8] = 0.9; adLiq[9] = 0.9; adLiq[10] = 0.9; adLiq[11] = 0.5; adLiq[14] = -1.0;
  b.H.present(frameOf(makeInst(0), adLiq), 2, 1, 1, 1);
  // Second frame with a dirty rect so cv is allocated and adSettling arms adRaf (due to backdrop change)
  nowRef.now = 116;
  b.H.renderDirty(0, 0, 100, 100);
  const bgMoved = makeInst(0); bgMoved[8] = 0.1; bgMoved[9] = 0.2; bgMoved[10] = 0.3;
  b.H.present(frameOf(bgMoved, adLiq), 2, 1, 1, 1);
  const rafsBefore = b.mainRafs.filter((r) => !r.cancelled && !r.ran).length;
  assert.ok(rafsBefore >= 1, 'adRaf is armed while adaptive glass is settling');

  // Frame B introduces a brand-new shader (frosted glass kind 5) while compiling -> deferred!
  complete = false;
  nowRef.now = 132;
  b.H.renderDirty(10, 10, 40, 40);
  const frosted = makeInst(5, 0, -2); frosted[7] = 10;
  b.H.present(frameOf(bgMoved, adLiq, frosted), 3, 1, 1, 1);
  assert.equal(b.H.isShaderWaiting(), true, 'Frame B deferred waiting on frosted glass shader');

  // Shader finishes before next tick; adRaf fires FIRST, followed by shaderWaitRaf
  complete = true;
  nowRef.now = 148;
  const opsBefore = b.gl.ops.length;
  // Drain both queued rAFs (adRaf first, then shaderWaitRaf; do not spin indefinitely on next adRaf)
  assert.equal(b.runNextRaf(), true, 'first queued rAF (adRaf) ran and was guarded');
  assert.equal(b.H.isShaderWaiting(), true, 'adRaf did not clear or clobber pending shaderWaitRaf');
  assert.equal(b.runNextRaf(), true, 'second queued rAF (shaderWaitRaf) ran and drew Frame B');
  assert.equal(b.H.isShaderWaiting(), false, 'Frame B finished drawing');
  // Whole-frame redraw does NOT blit cv to default framebuffer (it draws straight into target = null)
  const drawsAfter = b.gl.ops.slice(opsBefore);
  const linkChecks = drawsAfter.filter((op) => op[0] === 'getProgramParameter' && op[2] === 0x8b82);
  assert.ok(linkChecks.length >= 1, 'deferred frosted shader was adopted and drawn');
  // Verify the frame drew whole-screen (not dropped by adRaf setting dirtyWhole=false)
  // On whole-screen draw, cvOk is cleared and subsequent empty dirty rect does NOT trigger presentQuiet
  b.H.renderDirty(0, 0, 0, 0);
  const opsQuietCheck = b.gl.ops.length;
  b.H.present(frameOf(bgMoved, adLiq, frosted), 3, 1, 1, 1);
  assert.ok(b.gl.ops.length > opsQuietCheck, 'deferred frame drew whole-screen (cvOk=false), not partial cv blit');
});

test('startNeeded matches drawFrame blur plans (kind 14/15, lens, dual-scale, contained, progressive): zero unpolled LINK_STATUS after deferral', () => {
  let complete = false;
  const b = makeBrowser({ parallel: true, completionStatus: () => complete });
  const blurBegin = makeInst(14); blurBegin[7] = 1.5; // sp = 3.0 @2x: thresh24=false -> k=0, sg>0.3 -> post 2 only (NOT post 1)
  const blurEnd = makeInst(15);
  const contained = makeInst(5, 0, -1); contained[7] = -6; contained[4] = 12;
  const progGlass = makeInst(5, 0, -2); progGlass[7] = 8; progGlass[22] = -1;
  const dualLiq = makeInst(6, 0, -3); dualLiq[7] = 1.5; dualLiq[8] = 0.95; dualLiq[9] = 0.95; dualLiq[10] = 0.95; dualLiq[11] = 0.35; dualLiq[14] = -1.0;
  const lens = makeInst(8); lens[7] = 4; lens[12] = 0;

  // Test blur layer (kind 14/15) alone first to verify it does NOT spuriously compile POST_MODE=1 for sp=3.0
  const bBlur = makeBrowser({ parallel: true, webdriver: true });
  bBlur.H.present(frameOf(blurBegin, makeInst(0), blurEnd), 3, 1, 1, 1);
  assert.deepEqual(bBlur.gl.postModes(), [2], 'kind 14/15 with sp=3.0 compiles POST_MODE=2 only, matching drawFrame');

  // Now test full glass/lens/blur-layer mix under async deferral
  const from = b.gl.ops.length;
  b.H.present(frameOf(blurBegin, makeInst(0), blurEnd, contained, progGlass, dualLiq, lens), 7, 1, 1, 1);
  assert.equal(b.H.isShaderWaiting(), true);
  // Every program started in this frame must be polled by COMPLETION_STATUS_KHR before drawFrame calls LINK_STATUS
  complete = true;
  assert.equal(b.runNextRaf(), true);
  assert.equal(b.H.isShaderWaiting(), false);
  const slice = b.gl.ops.slice(from);
  const polledIds = new Set(slice.filter((op) => op[0] === 'getProgramParameter' && op[2] === 0x91b1).map((op) => op[1]));
  const linkedIds = slice.filter((op) => op[0] === 'getProgramParameter' && op[2] === 0x8b82).map((op) => op[1]);
  assert.ok(linkedIds.length >= 6, 'drew all glass, lens, post and adaptive programs');
  for (const id of linkedIds) {
    assert.ok(polledIds.has(id), `program ${id} was polled by COMPLETION_STATUS_KHR before finishLink`);
  }
});

test('prewarm is deferred past first paint, paced strictly one program at a time via COMPLETION_STATUS_KHR, and never compiles uber-shader -1', async () => {
  let completeNow = true;
  const b = makeBrowser({ parallel: true, completionStatus: () => completeNow });
  const { count } = b.gl;
  b.H.present(frameOf(makeInst(0)), 1, 1, 1, 1);
  const linksAfterFrame1 = count('linkProgram');
  assert.equal(linksAfterFrame1, 2, 'simple sharp rect frame links nothing extra');

  // Microtasks after Frame 1 must NEVER fire a shader compile storm
  await flushMicrotasks();
  assert.equal(count('linkProgram'), linksAfterFrame1, 'zero prewarm compiles in queueMicrotask');
  assert.equal(b.pendingTasks().length, 1, 'initial deferred prewarm timer is scheduled');
  assert.equal(b.pendingTasks()[0].kind, 'timeout');
  assert.ok(b.pendingTasks()[0].delay >= 200, 'initial prewarm waits past first paint');

  // First timer starts at most ONE program
  completeNow = false;
  b.runNextTask();
  assert.equal(count('linkProgram'), linksAfterFrame1 + 1, 'first tick starts strictly 1 program');
  assert.deepEqual(b.gl.oneKinds(), [0], 'starts lightweight UI kind 0 first');

  // While COMPLETION_STATUS_KHR is false, subsequent ticks must NOT submit another compile
  const pollOpsBefore = b.gl.ops.filter((op) => op[0] === 'getProgramParameter' && op[2] === 0x91b1).length;
  const linkStatusBefore = b.gl.ops.filter((op) => op[0] === 'getProgramParameter' && op[2] === 0x8b82).length;
  b.runNextTask();
  assert.equal(count('linkProgram'), linksAfterFrame1 + 1, 'no second program submitted while first is still compiling');
  const pollOpsAfter = b.gl.ops.filter((op) => op[0] === 'getProgramParameter' && op[2] === 0x91b1).length;
  assert.equal(pollOpsAfter, pollOpsBefore + 1, 'polled non-blocking COMPLETION_STATUS_KHR');
  assert.equal(b.gl.ops.filter((op) => op[0] === 'getProgramParameter' && op[2] === 0x8b82).length, linkStatusBefore, 'never called blocking LINK_STATUS during prewarm');

  // Once first completes, waits cooldown gap + requestIdleCallback before starting the 2nd program
  completeNow = true;
  b.runNextTask(); // detects completion -> schedules 180ms cooldown gap
  assert.equal(count('linkProgram'), linksAfterFrame1 + 1, 'waits cooldown gap after completion before next shader');
  assert.equal(b.pendingTasks()[0].kind, 'timeout');
  assert.ok(b.pendingTasks()[0].delay >= 150, 'real cooldown gap between completed shader and next');
  b.runNextTask(); // cooldown expires -> schedules requestIdleCallback
  assert.equal(b.pendingTasks()[0].kind, 'idle', 'schedules next compile via requestIdleCallback');
  b.runNextTask(); // idle slice starts the 2nd program only
  assert.equal(count('linkProgram'), linksAfterFrame1 + 2, 'starts 1 next program in idle slice after cooldown');
  assert.deepEqual(b.gl.oneKinds(), [0, 1]);

  // Drain remaining idle ticks
  b.drainTasks(400);
  assert.ok(![...b.gl.shaderSrc.values()].some((src) => src.includes('#define MB_PLAIN_CLIP')), 'plain clip variants compile only on demand');
  assert.ok(![...b.gl.shaderSrc.values()].some((src) => src.includes('#define MB_ROUND_CLIP')), 'round clips compile only on demand');
  assert.deepEqual(b.gl.oneKinds(), PREWARM_KINDS, 'prewarms common UI + glass kinds in order, never -1 or 9');
  assert.deepEqual(b.gl.postModes(), PREWARM_POST_MODES, 'prewarms basic blur post modes 1 and 2 only');
  assert.equal(count('linkProgram'), linksAfterFrame1 + PREWARM_TOTAL);
  const warmed = instanceVertices(b.gl);
  assert.equal(warmed.get(6), warmed.get(20), 'idle prewarm shares the liquid vertex');
  assert.equal([...b.gl.createdVs].filter((id) => b.gl.shaderSrc.get(id).includes('mb_adaptive_ink_at')).length, 5);
  assert.ok(!b.gl.oneKinds().includes(-1), 'never prewarms the monolithic uber-shader (-1)');
  assert.equal(b.pendingTasks().length, 0, 'stops scheduling once prewarm plan finishes');

  // A subsequent glass frame adopts prewarmed kinds 5, 6 and post modes 1, 2 without relinking
  const linked = count('linkProgram');
  const g6 = makeInst(6, 12, -1); g6[7] = 10;
  const g5 = makeInst(5, 0, -2); g5[7] = 10;
  b.H.present(frameOf(makeInst(0), g6, g5), 3, 1, 1, 1);
  assert.equal(count('linkProgram'), linked, 'glass frame adopts prewarmed kinds and post modes without linking again');
  assert.equal(b.gl.ops.filter((op) => op[0] === 'useProgram' && op[1] === null).length, 0, 'never useProgram(null)');

  b.H.present(frameOf(makeInst(1)), 1, 1, 1, 1);
  assert.equal(count('linkProgram'), linked, 'a rectangular glyph adopts the completed full prewarm');
  assert.deepEqual(kindDraws(b.gl).at(-1), ['1', 1]);

  // Further frames do not re-arm prewarm in the same context
  b.H.present(frameOf(makeInst(0)), 1, 1, 1, 1);
  assert.equal(b.pendingTasks().length, 0, 'prewarm runs once per context');
});

test('prewarm yields while frames are actively presenting and stops cleanly if COMPLETION_STATUS_KHR stays false', () => {
  const nowRef = { now: 100 };
  const b = makeBrowser({ parallel: true, completionStatus: () => true, nowRef });
  b.H.present(frameOf(makeInst(0)), 1, 1, 1, 1);
  const links0 = b.gl.count('linkProgram');
  // Simulate active animation (only 50ms since last present) -> prewarm yields without compiling
  nowRef.now = 150;
  b.runNextTask();
  assert.equal(b.gl.count('linkProgram'), links0, 'prewarm yields while app is actively presenting');
  assert.equal(b.pendingTasks().length, 1, 'rescheduled after quiet gap');
  // Once quiet (>250ms), prewarm compiles 1 program
  nowRef.now = 450;
  b.runNextTask();
  assert.equal(b.gl.count('linkProgram'), links0 + 1, 'prewarm resumes once app is quiet');

  // Stuck COMPLETION_STATUS_KHR=false backs off to 200ms, skips timed-out item, and continues to next item
  let watchPrewarm = false;
  let stuckProgId = null;
  const b2 = makeBrowser({
    parallel: true,
    completionStatus: (p) => {
      if (!watchPrewarm) return true;
      if (stuckProgId === null) stuckProgId = p.id;
      return p.id !== stuckProgId;
    },
  });
  b2.H.present(frameOf(makeInst(0)), 1, 1, 1, 1);
  watchPrewarm = true;
  const links2 = b2.gl.count('linkProgram');
  // Drain enough ticks for item 0 to hit 100 polls (skip) and item 1 to start & finish
  b2.drainTasks(115);
  assert.ok(b2.scheduled.some((t) => t.kind === 'timeout' && t.delay === 200), 'backs off poll interval to 200ms for slow GPUs');
  assert.ok(b2.gl.count('linkProgram') >= links2 + 2, 'skips timed-out shader after poll cap and continues prewarm plan');
});

// Get the actual vertex object attached to each instance program (including pending links).
function instanceVertices(g) {
  const vertices = new Map();
  for (const shaders of g.progShaders.values()) {
    const fs = shaders.find((s) => s.type === FRAGMENT_SHADER);
    const kind = fs && g.shaderSrc.get(fs.id).match(/^#define ONE_KIND (-?\d+)$/m);
    if (kind) vertices.set(Number(kind[1]), shaders.find((s) => s.type === VERTEX_SHADER));
  }
  return vertices;
}

test('adaptive vertices specialize only requested physical kinds and share liquid links', () => {
  let ready = false;
  const b = makeBrowser({ completionStatus: () => ready });
  const clear = makeInst(6, 0, -4);
  clear[11] = 0;
  const items = [makeInst(0, -8), makeInst(7, 8), makeInst(10, 8), makeInst(11, 8),
    makeInst(6, 0, -1), makeInst(6, -1, -2), makeInst(6, 12, -3), clear,
    makeInst(18), makeInst(17), makeInst(1), makeInst(16)];
  b.H.present(frameOf(...items), items.length, 1, 1, 1);
  assert.equal(b.H.isShaderWaiting(), true);
  const vertices = instanceVertices(b.gl);
  for (const kind of [0, 6, 7, 10, 11]) {
    const src = b.gl.shaderSrc.get(vertices.get(kind).id);
    assert.equal(src.split('\n')[1], '#define MB_VERTEX_KIND ' + kind);
    assert.match(preprocess(src, {}), /const int kind = MB_VERTEX_KIND;/);
  }
  for (const k of [13, 20]) assert.equal(vertices.get(k), vertices.get(6));
  for (const k of [1, 16, 21]) assert.equal(vertices.get(k).id, [...b.gl.createdVs][0]);
  assert.ok(!vertices.has(18));
  const fallback = b.gl.shaderSrc.get(vertices.get(-1).id);
  assert.match(preprocess(fallback, {}), /int kind = int\(a_p.y \+ 0.5\);/);
  assert.match(fallback, /kind == 18/);
  const adaptive = () => [...b.gl.createdVs].filter((id) => b.gl.shaderSrc.get(id).includes('mb_adaptive_ink_at'));
  assert.equal(adaptive().length, 6, 'five fixed vertices and one dynamic fallback');
  assert.equal(b.gl.count('getShaderParameter'), 0);
  ready = true;
  assert.equal(b.runNextRaf(), true);
  b.H.present(frameOf(...items), items.length, 1, 1, 1);
  assert.equal(adaptive().length, 6, 'adoption and reuse compile nothing');
});

test('adaptive vertex caches belong to one window and one context generation', async () => {
  const single = frameOf(makeInst(6, 0, -1));
  const merged = frameOf(makeInst(6, 12, -1));
  const b = makeBrowser({
    parallel: false,
    onFrame(H) {
      if (H.windows(4, 0, '') === 1) H.present(single, 1, 1, 1, 1);
    },
  });
  await flushMicrotasks();
  b.H.present(single, 1, 1, 1, 1);
  const main = instanceVertices(b.gl).get(20);
  assert.ok(main);
  const wid = b.H.windows(1, 0, JSON.stringify({ title: 'aux', w: 200, h: 200 }));
  const popup = b.popups[0];
  b.H.requestFrame();
  while (popup.rafs.length) popup.rafs.shift()(16);
  const child = instanceVertices(popup.gl).get(20);
  assert.ok(child);
  assert.notEqual(child, main);
  b.H.windows(3, wid, '');
  await flushMicrotasks();
  assert.equal(popup.gl.ops.filter(([op, id]) => op === 'deleteShader' && id === child.id).length, 1);
  b.H.present(merged, 1, 1, 1, 1);
  assert.equal(instanceVertices(b.gl).get(6), main);
  assert.ok(!b.gl.deletedShaders.has(main.id));
  b.gl.setLost(true);
  b.canvas.dispatch('webglcontextlost', { preventDefault() {} });
  b.gl.setLost(false);
  b.canvas.dispatch('webglcontextrestored', {});
  b.H.present(single, 1, 1, 1, 1);
  const restored = instanceVertices(b.gl).get(20);
  assert.notEqual(restored, main);
  b.H.present(merged, 1, 1, 1, 1);
  assert.equal(instanceVertices(b.gl).get(6), restored);
});

test('a failed adaptive vertex is evicted, a failed fragment keeps its shared vertex', () => {
  for (const vertex of [true, false]) {
    const marker = vertex ? '#define MB_VERTEX_KIND 6\n' : '#define ONE_KIND 20\n';
    let failing = true;
    const b = makeBrowser({ parallel: false, failLink: (src) => failing && src.includes(marker) });
    assert.throws(() => b.H.present(frameOf(makeInst(6, 0, -1)), 1, 1, 1, 1),
      vertex ? /VS: shader-log-\d+\nprog-log-/ : /FS: shader-log-\d+\nprog-log-/);
    const shader = instanceVertices(b.gl).get(20);
    assert.equal(b.gl.deletedShaders.has(shader.id), vertex);
    failing = false;
    b.H.present(frameOf(makeInst(6, 12, -2), makeInst(6, 0, -1)), 2, 1, 1, 1);
    const vertices = instanceVertices(b.gl);
    assert.equal(vertices.get(6), vertices.get(20));
    assert.equal(vertices.get(6) === shader, !vertex);
  }
});

test('shader specialization strips dead droplet, bubble-tail, and post-mode GLSL and gives kind 9 its own program', () => {
  const extracted = new Function(`${source.match(/const\s+ATLAS\s*=\s*\d+\s*;/)[0]}\n` +
    `${source.slice(source.indexOf('const VS = `#version 300 es'), source.indexOf('function compileRaw('))}\nreturn { FS, PFS };`)();
  const body = extracted.FS.slice('#version 300 es\n'.length);
  const pfsBody = extracted.PFS.slice('#version 300 es\n'.length);
  const merged = preprocess(body, 6);
  const single = preprocess(body, 13);
  const any = preprocess(body, -1);
  const hole = preprocess(body, 9);
  for (const [name, re, inSingle] of [
    ['the droplet Snell profile', /float mb_snell_intersect|vec2 mb_droplet_snell/, true],
    ['the droplet roles', /bool isModernDrop|bool isRoleTab|float dropHairline|bool is_drop\b/, true],
    ['the droplet look', /if \(isModernDrop\) \{\s+float backdropLuma/, true],
    ['the choice of the single shape', /if \(k <= 0\.0\) \{\s+vec2 hs = v_rect\.zw \* 0\.5;/, false],
    ['the single shape\'s corners', /vec4 s_rr = /, true],
  ]) {
    assert.doesNotMatch(merged, re, `merged liquid (ONE_KIND 6) has no ${name}`);
    if (inSingle) assert.match(single, re, `single liquid (ONE_KIND 13) keeps ${name}`);
    assert.match(any, re, `the program of any kind (ONE_KIND -1) keeps ${name}`);
  }
  assert.match(merged, /sd_group\(p \+ vec2\(e, 0\.0\), k\)/, 'merged liquid keeps the group\'s shape');
  assert.ok(merged.split('\n').length < any.split('\n').length - 300, 'merged liquid sheds over 300 lines of GLSL');
  for (const k of [0, 1, 2, 3, 4, 5, 7, 8, 9, 10, 11, 16, 18]) {
    assert.doesNotMatch(preprocess(body, k), /mb_droplet_snell/, `ONE_KIND ${k} has no droplet`);
  }
  // Bubble-tail cubic Bezier SDF only in kinds 0, 5, 13, and -1 (NOT regular 20 or clear 21)
  for (const k of [1, 2, 3, 4, 6, 7, 8, 9, 10, 11, 16, 18, 20, 21]) {
    assert.doesNotMatch(preprocess(body, k), /mb_cbez_dw|sd_bubble_shape/, `ONE_KIND ${k} has no bubble-tail SDF`);
  }
  for (const k of [-1, 0, 5, 13]) {
    assert.match(preprocess(body, k), /sd_bubble_shape/, `ONE_KIND ${k} keeps bubble-tail SDF`);
  }
  // Dead helpers removed from all FS variants
  assert.doesNotMatch(any, /mb_backdrop_luma_rect|mb_para_int/, 'dead FS helpers pruned');
  // Regular single liquid (20) strips droplet & clear branches; clear single liquid (21) strips regular adaptive/overlay branches
  const regLiq = preprocess(body, 20);
  const clrLiq = preprocess(body, 21);
  assert.doesNotMatch(regLiq, /mb_droplet_snell|mb_snell_intersect|if \(is_clear\)/, 'ONE_KIND 20 strips droplet & clear glass');
  assert.doesNotMatch(clrLiq, /if \(overlayKnee|if \(darkAdGlareW|regDarkContour|extRimEnv = mix/, 'ONE_KIND 21 strips regular glass optics');
  assert.ok(regLiq.length < single.length * 0.70, 'ONE_KIND 20 is >30% smaller than monolithic ONE_KIND 13');
  assert.ok(clrLiq.length < single.length * 0.65, 'ONE_KIND 21 is >35% smaller than monolithic ONE_KIND 13');

  // Dispatch routing: regular->20, clear->21 (plain VS), bubble-tail (slot 23 = -1/-2)->13, boundary 0.105->13, merged->6
  const bd = makeBrowser({ parallel: false });
  const rGlass = makeInst(6, 0, -1); rGlass[11] = 0.5;
  const cGlass = makeInst(6, 0, -1); cGlass[11] = 0.0;
  const bRight = makeInst(6, -1, -1); bRight[11] = 0.5;
  const bLeft = makeInst(6, -2, -1); bLeft[11] = 0.102;
  const mGlass = makeInst(6, 12, -2); mGlass[11] = 0.5;
  bd.H.present(frameOf(rGlass, cGlass, bRight, bLeft, mGlass), 5, 1, 1, 1);
  assert.deepEqual(bd.gl.oneKinds(), [20, 21, 13, 6], 'routes regular->20, clear->21, slot-23 bubble-tail (-1/-2)->13, merged->6');
  // Boundary sliver alpha=0.105 also routes safely to 13
  const bEdge = makeBrowser({ parallel: false });
  const edgeLiq = makeInst(6, 0, -1); edgeLiq[11] = 0.105;
  bEdge.H.present(frameOf(edgeLiq), 1, 1, 1, 1);
  assert.deepEqual(bEdge.gl.oneKinds(), [13], 'alpha in [0.104..0.106] safety band routes to full single liquid 13');
  // Bubble-tail alone (both regular alpha and clear-style 0.102 alpha) MUST route to 13, never 20 or 21
  const bTailOnly = makeBrowser({ parallel: false });
  const btReg = makeInst(6, -1, -1); btReg[11] = 0.5;
  const btClr = makeInst(6, -2, -2); btClr[11] = 0.102;
  bTailOnly.H.present(frameOf(btReg, btClr), 2, 1, 1, 1);
  assert.deepEqual(bTailOnly.gl.oneKinds(), [13], 'slot-23 tail bubbles (regular and clear-style) compile only ONE_KIND=13');
  // Clear-only frame (blur=0) compiles only VS (never VS_AD or PVS)
  const bClrOnly = makeBrowser({ parallel: false });
  const cOnly = makeInst(6, 0, -1); cOnly[11] = 0.0;
  bClrOnly.H.present(frameOf(cOnly), 1, 1, 1, 1);
  assert.deepEqual(bClrOnly.gl.oneKinds(), [21], 'clear-only liquid glass compiles ONE_KIND=21');
  assert.equal(bClrOnly.gl.createdVs.size, 1, 'clear-only liquid glass compiles only base VS (never VS_AD)');

  // Hole (kind 9) has its own minimal program and never triggers ONE_KIND=-1
  assert.match(hole, /if \(kind == 9\)/, 'ONE_KIND 9 contains hole branch');
  const bh = makeBrowser({ parallel: false });
  bh.H.present(frameOf(makeInst(9, 0, 200)), 1, 1, 1, 1);
  assert.deepEqual(bh.gl.oneKinds(), [9], 'drawing a hole compiles ONE_KIND=9, never -1');

  // Linear gradient (kind 16) has its own minimal program on base VS and shares fill/border/hollow for plain kind 0
  const grad = preprocess(body, 16);
  assert.match(grad, /if \(kind == 16 && int\(v_p\.y \+ 0\.5\) == 16\)/, 'ONE_KIND 16 gates gradient branch on real v_p.y');
  assert.match(grad, /float mb_dither\(/, 'ONE_KIND 16 keeps mb_dither');
  assert.match(grad, /float a = clamp\(0\.5 - d \* u_scale, 0\.0, 1\.0\);/, 'ONE_KIND 16 keeps coverage a');
  assert.match(grad, /vec4 fill = vec4\(col\.rgb, 1\.0\) \* col\.a;/, 'ONE_KIND 16 keeps fill/border/hollow path for plain kind 0');
  assert.doesNotMatch(grad, /if \(kind == 5\)|if \(kind == 4\)|if \(kind == 2\)/, 'ONE_KIND 16 strips unrelated kind branches');
  assert.match(preprocess(body, 1), /if \(kind == 1 && int\(v_p\.y \+ 0\.5\) == 1 && v_p\.w > 0\.5\)/, 'ONE_KIND 1 gates text gradient on real v_p.y so kind 11 icons with v_p.w > 0.5 stay solid');

  // Plain boxes, glyphs and icons share two base-VS programs. Real gradients share the same rectangular clip path.
  const b16First = makeBrowser({ parallel: false });
  const sharp0 = makeInst(0);
  const round0 = makeInst(0);
  round0.set([6, 6, 6, 6], 36);
  const inst1 = makeInst(1);
  const inst11 = makeInst(11);
  inst11[7] = 2.0; // v_p.w > 0.5 icon offset
  const grad16 = makeInst(16);
  grad16.set([0.1, 0.2, 0.8, 1.0], 12);
  grad16[21] = 0; grad16[22] = 1;
  grad16.set([4, 4, 4, 4], 36);
  const opsBefore16 = b16First.gl.ops.length;
  b16First.H.present(frameOf(sharp0, round0, inst1, inst11), 4, 1, 1, 1);
  assert.deepEqual(b16First.gl.oneKinds(), [16, 1], 'plain mixed first frame compiles only ONE_KIND 16 and 1 (never 0, 11, or -1)');
  assert.equal(b16First.gl.createdVs.size, 1, 'plain mixed first frame uses base VS only (never compiles VS_AD)');
  assert.equal(b16First.gl.createdProgs.size, 4, 'plain mixed first frame creates only 4 programs (rect, flat, 16, 1)');
  b16First.H.present(frameOf(sharp0, round0, inst1, inst11, grad16), 5, 1, 1, 1);
  assert.deepEqual(b16First.gl.oneKinds(), [16, 1], 'a real gradient reuses the plain kind 16 program');
  const progIdForKind = (browser, k) => {
    const fsEntry = [...browser.gl.shaderSrc].find(([, src]) => src.startsWith(`#version 300 es\n#define ONE_KIND ${k}\n`));
    assert.ok(fsEntry, `ONE_KIND=${k} fragment shader source submitted`);
    const pEntry = [...browser.gl.progShaders].find(([, ss]) => ss.some((s) => s.id === fsEntry[0]));
    assert.ok(pEntry, `ONE_KIND=${k} program created and attached`);
    return pEntry[0];
  };
  const prog16Id = progIdForKind(b16First, 16);
  const prog1Id = progIdForKind(b16First, 1);
  const ops16 = b16First.gl.ops.slice(opsBefore16);
  const link16Idx = ops16.findIndex((op) => op[0] === 'linkProgram' && op[1] === prog16Id);
  const use16Idx = ops16.findIndex((op) => op[0] === 'useProgram' && op[1] === prog16Id);
  const drawAfterUse16 = ops16.findIndex((op, i) => i > use16Idx && op[0] === 'drawArraysInstanced');
  assert.ok(link16Idx >= 0, 'ONE_KIND=16 program linked');
  assert.ok(use16Idx > link16Idx, 'ONE_KIND=16 program bound after link');
  assert.ok(drawAfterUse16 > use16Idx, 'ONE_KIND=16 program drawn via drawArraysInstanced');
  assert.ok(ops16.some((op) => op[0] === 'useProgram' && op[1] === prog1Id), 'ONE_KIND=1 program bound for kind 1 & plain kind 11');

  // Adjacent batch breaking & special paths: plain kind 0 vs notched/tail/adaptive kind 0, plain kind 11 vs adaptive kind 11,
  // plus lens children (kind 8) and unknown kind (-1 fallback) remain untouched.
  const bMix = makeBrowser({ parallel: false });
  const k0Plain = makeInst(0); k0Plain.set([6, 6, 6, 6], 36);
  const k0Notch = makeInst(0); k0Notch.set([6, 6, 6, 6], 36); k0Notch[22] = 4;
  const k0Tail = makeInst(0, -1, 0); k0Tail.set([6, 6, 6, 6], 36);
  const k0Adaptive = makeInst(0, -16, 0); k0Adaptive.set([6, 6, 6, 6], 36); k0Adaptive[21] = 10;
  const k11Plain = makeInst(11, 0, 0);
  const k11Adaptive = makeInst(11, 12, 0);
  const opsBeforeMix = bMix.gl.ops.length;
  bMix.H.present(frameOf(k0Plain, k0Notch, k0Tail, k0Adaptive, k11Plain, k11Adaptive), 6, 1, 1, 1);
  assert.deepEqual(bMix.gl.oneKinds(), [0, 11, 16, 1], 'mixed plain + special kind 0/11 compiles 0, 11, 16, 1');
  const pMix16 = progIdForKind(bMix, 16);
  const pMix0 = progIdForKind(bMix, 0);
  const pMix1 = progIdForKind(bMix, 1);
  const pMix11 = progIdForKind(bMix, 11);
  const mixDraws = [];
  let curProg = null;
  for (const op of bMix.gl.ops.slice(opsBeforeMix)) {
    if (op[0] === 'useProgram') curProg = op[1];
    else if (op[0] === 'drawArraysInstanced') mixDraws.push([curProg, op[4]]);
  }
  assert.deepEqual(
    mixDraws,
    [[pMix16, 1], [pMix0, 3], [pMix1, 1], [pMix11, 1]],
    'adjacent plain/special kind 0 and kind 11 break batches cleanly between 16/0 and 1/11',
  );

  // Special paths unchanged: lens child kind 0/11 stays on 0/11 (not basicKind), unknown kind still falls back to -1.
  const bLens = makeBrowser({ parallel: false });
  const lensInst = makeInst(8); lensInst[12] = 2; // 2 children inside lens
  bLens.H.present(frameOf(lensInst, k0Plain, k11Plain), 3, 1, 1, 1);
  assert.deepEqual(bLens.gl.oneKinds(), [8, 0, 11], 'lens children keep their own kind 0/11 routing');

  const bFallback = makeBrowser({ parallel: false });
  bFallback.H.present(frameOf(makeInst(19), makeInst(23), makeInst(24), makeInst(23, 0, 7)), 4, 1, 1, 1);
  assert.deepEqual(bFallback.gl.oneKinds(), [-1], 'unknown kind still falls back to ONE_KIND=-1');

  const b16Only = makeBrowser({ parallel: false });
  b16Only.H.present(frameOf(grad16), 1, 1, 1, 1);
  assert.deepEqual(b16Only.gl.oneKinds(), [16], 'gradient-only frame compiles ONE_KIND=16');
  assert.deepEqual(kindDraws(b16Only.gl), [['16:plain', 1]]);
  assert.equal(b16Only.gl.createdVs.size, 1, 'gradient-only frame uses base VS without VS_AD');

  // Split PFS modes: only mode 0 and mode 3 include CORNERS / mb_contained_point; mode 1 has no Gaussian loop
  for (const m of [1, 2, 4, 5, 6]) {
    assert.doesNotMatch(preprocess(pfsBody, { POST_MODE: m }), /mb_contained_point|mb_sd_box/, `POST_MODE ${m} excludes CORNERS/CONTAINED_GLSL`);
  }
  for (const m of [0, 3]) {
    assert.match(preprocess(pfsBody, { POST_MODE: m }), /mb_contained_point/, `POST_MODE ${m} keeps CONTAINED_GLSL`);
  }
  assert.doesNotMatch(preprocess(pfsBody, { POST_MODE: 1 }), /for \(int i = 1; i <= 64/, 'POST_MODE 1 (downsample) has no Gaussian loop');

  assert.match(source, /const gk = liquidKindFor\(rs \* INST\);/);
  assert.match(source, /const own = tid >= 0 && kind !== 6 && hasOwnProg\(kind\);/);
});

test('plain clip variants preserve mixed runs and wait for every program before drawing', () => {
  let complete = false;
  const b = makeBrowser({ completionStatus: () => complete });
  const frame = [], expected = [];
  for (const kind of [1, 0, 11]) {
    const plain = makeInst(kind);
    if (kind === 0) plain.set([5, 3, 4, 6], 36); // rounded shape, rectangular clip
    const key = kind === 0 ? '16' : '1';
    const run = (instances, program) => {
      frame.push(...instances, makeInst(kind, 0, 7)); // texture boundary uses the original program
      expected.push([program, instances.length], [String(kind), 1]);
    };
    const clips = [24, 25, 26, 27, 44, 45, 46, 47].map((slot) => {
      const clipped = plain.slice();
      clipped[slot] = slot >= 46 ? -3 : 3; // including rounded exclusions
      return clipped;
    });
    run(Array.from({ length: 128 }, (_, i) => i % 2 ? clips[(i >> 1) % clips.length] : plain), key);
    run([plain, plain], key);
    run(clips, key);
    for (const clipped of clips) {
      run([plain, plain, clipped], key);
      run([clipped, plain, plain], key);
    }
  }
  b.H.present(frameOf(...frame), frame.length, 1, 1, 1);
  assert.equal(b.H.isShaderWaiting(), true);
  assert.deepEqual(b.gl.oneKinds(), [1, 16, 0, 11]);
  const { ops } = b.gl;
  assert.equal(ops.some(([op, , param]) => op === 'getProgramParameter' && param === 0x8b82), false);
  const polled = new Set(ops.filter(([op, , param]) => op === 'getProgramParameter' && param === 0x91b1).map((op) => op[1]));
  complete = true;
  assert.equal(b.runNextRaf(), true);
  const firstDraw = ops.findIndex(([op]) => op === 'drawArraysInstanced');
  ops.forEach(([op, id, param], i) => {
    if (op === 'getProgramParameter' && param === 0x8b82) {
      assert.ok(polled.has(id));
      assert.ok(i < firstDraw);
    }
  });
  assert.deepEqual(kindDraws(b.gl), expected);
});

function kindDraws(gl) {
  const draws = [];
  let bound;
  for (const [op, id, , , count] of gl.ops) {
    if (op === 'useProgram') bound = id;
    if (op !== 'drawArraysInstanced') continue;
    const src = gl.progShaders.get(bound).map((s) => gl.shaderSrc.get(s.id)).find((s) => s.includes('#define ONE_KIND '));
    if (!src) continue; // sharp rectangles
    const key = src.match(/#define ONE_KIND (\d+)/)[1];
    draws.push([src.includes('#define MB_PLAIN_CLIP') ? key + ':plain' : src.includes('#define MB_ROUND_CLIP') ? key + ':round' : key, count]);
  }
  return draws;
}

const clipKinds = [0, 2, 7, 11, 20];
function clipInstances() {
  return clipKinds.map((k) => {
    const inst = k === 20 ? makeInst(6, 0, -1) : makeInst(k, k === 0 ? -8 : k === 2 ? 0 : 8);
    if (k === 2 || k === 20) inst.fill(1, 28, 32); // smoothness is unused without radii
    else inst.set([3, 7, 4, 5], 24);
    return inst;
  });
}
const shortDraws = ['0:round', '2:plain', '7:round', '11:round', '20:plain'];
test('five clip variants start once per kind, then draw with the same programs', () => {
  let ready = false;
  const b = makeBrowser({ completionStatus: () => ready });
  const frame = frameOf(...clipInstances().flatMap((it) => [it, it]));
  b.H.present(frame, 10, 1, 1, 1);
  assert.deepEqual(b.gl.oneKinds(), clipKinds);
  assert.equal(b.H.isShaderWaiting(), true);
  assert.deepEqual(kindDraws(b.gl), []);
  ready = true;
  assert.equal(b.runNextRaf(), true);
  assert.deepEqual(kindDraws(b.gl), shortDraws.map((key) => [key, 2]));
  b.H.present(frame, 10, 1, 1, 1);
  assert.deepEqual(b.gl.oneKinds(), clipKinds);
  for (const src of b.gl.shaderSrc.values()) {
    if (!src.includes('#define MB_ROUND_CLIP')) continue;
    const code = preprocess(src, {});
    assert.match(code, /clip_cover\(cp, v_clip, v_rc, vec4\(0\.0\), u_scale\)/);
    assert.doesNotMatch(code, /clip_cover\(cp, v_oclip/);
  }
});

test('any nonzero clip component forces the entire kind to full across mixed and separate runs', () => {
  for (const outer of [false, true]) for (let corner = 0; corner < 4; corner++) {
    for (const value of [-1, 0.5, 1]) {
      const b = makeBrowser({ parallel: false });
      const safe = clipInstances();
      const mixed = safe.flatMap((it, i) => {
        const other = it.slice();
        const rect = clipKinds[i] === 2 || clipKinds[i] === 20;
        other[(outer ? 44 : rect ? 24 : 28) + corner] = value;
        return value < 0 ? [other, it] : [it, other];
      });
      mixed.at(-1)[20] = mixed.at(-2)[20] = -2;
      b.H.present(frameOf(...clipInstances(), ...mixed), 15, 1, 1, 1);
      const draws = (n) => clipKinds.map((k) => [String(k), n]);
      assert.deepEqual(kindDraws(b.gl), [...draws(1), ...draws(2)], JSON.stringify({ outer, corner, value }));
      const links = b.gl.count('linkProgram');
      b.H.present(frameOf(...clipInstances()), 5, 1, 1, 1);
      assert.deepEqual(kindDraws(b.gl).slice(-5), draws(1));
      assert.deepEqual(b.gl.oneKinds(), clipKinds);
      assert.equal(b.gl.count('linkProgram'), links);
    }
  }
});

test('texture runs and lens children force full clips for earlier regular draws too', () => {
  for (const lens of [false, true]) {
    const b = makeBrowser({ parallel: false });
    const regular = clipInstances().slice(0, 4);
    const children = regular.map((it) => it.slice());
    const items = [...regular];
    if (lens) {
      const head = makeInst(8);
      head[12] = children.length;
      items.push(head);
    } else {
      for (const child of children) child[20] = 7;
    }
    items.push(...children);
    b.H.present(frameOf(...items), items.length, 1, 1, 1);
    const kinds = clipKinds.slice(0, 4);
    assert.deepEqual(b.gl.oneKinds(), lens ? [...kinds, 8] : kinds);
    const full = kinds.map((k) => [String(k), 1]);
    assert.deepEqual(kindDraws(b.gl).filter(([key]) => key !== '8'), [...full, ...full]);
  }
});

test('full prewarm is adopted unless the needed short clip is already ready', () => {
  for (const cached of [false, true]) {
    let ready = true;
    const b = makeBrowser({ completionStatus: () => ready });
    const frame = frameOf(...clipInstances());
    if (cached) b.H.present(frame, 5, 1, 1, 1);
    else b.H.present(frameOf(makeInst(0)), 1, 1, 1, 1);
    b.drainTasks(400);
    assert.deepEqual(b.gl.oneKinds(), cached ? [...clipKinds, ...PREWARM_KINDS] : PREWARM_KINDS);
    const linked = b.gl.count('linkProgram');
    ready = false;
    b.H.present(frame, 5, 1, 1, 1);
    assert.equal(b.H.isShaderWaiting(), !cached);
    if (!cached) {
      ready = true;
      assert.equal(b.runNextRaf(), true);
    }
    const full = clipKinds.map((k) => [String(k), 1]);
    assert.deepEqual(kindDraws(b.gl).slice(-5), cached ? shortDraws.map((k) => [k, 1]) : full);
    if (cached) {
      const excluded = clipInstances();
      for (const it of excluded) it[47] = -3;
      b.H.present(frameOf(...excluded), 5, 1, 1, 1);
      assert.equal(b.H.isShaderWaiting(), true);
      ready = true;
      assert.equal(b.runNextRaf(), true);
      assert.deepEqual(kindDraws(b.gl).slice(-5), full);
    }
    assert.equal(b.gl.count('linkProgram'), linked);
  }
});

test('synchronous layers select one clip per kind even with short programs cached', () => {
  const b = makeBrowser({ parallel: false });
  const safe = clipInstances();
  assert.equal(b.H.layerRender(1, 192, 192, 2, frameOf(...safe), 5), 1);
  assert.deepEqual(kindDraws(b.gl), shortDraws.map((k) => [k, 1]));
  const other = clipInstances();
  for (const it of other) it[44] = 1;
  other.at(-1)[20] = -2;
  assert.equal(b.H.layerRender(2, 192, 192, 2, frameOf(...safe, ...other), 10), 1);
  const full = clipKinds.map((k) => [String(k), 1]);
  assert.deepEqual(kindDraws(b.gl).slice(-10), [...full, ...full]);
  assert.deepEqual(b.gl.oneKinds(), [...clipKinds, ...clipKinds]);
});

test('rectangular clips alone use only the two stripped programs', () => {
  const b = makeBrowser();
  const box = makeInst(0); box[36] = 4;
  b.H.present(frameOf(box, makeInst(1), makeInst(11), makeInst(16)), 4, 1, 1, 1);
  assert.deepEqual(b.gl.oneKinds(), [16, 1]);
  assert.deepEqual(kindDraws(b.gl), [['16:plain', 1], ['1:plain', 1], ['1:plain', 1], ['16:plain', 1]]);
  for (const src of b.gl.shaderSrc.values()) {
    if (!src.includes('#define MB_PLAIN_CLIP')) continue;
    const code = preprocess(src, {});
    assert.doesNotMatch(code, /clip_cover\(/);
    assert.match(code, /cp\.x < v_clip\.x/);
  }
});

function clippedBasic(kind, inset = 5) {
  const item = makeInst(kind);
  item.set([inset, inset, 64 - 2 * inset, 64 - 2 * inset]);
  item.set([0, 0, 64, 64], 16);
  item.fill(8, 24, 28);
  item.fill(1, 28, 32);
  if (kind === 16) item[22] = 1;
  return item;
}

test('smooth clip interiors use the plain links on the first frame and reuse them at a straight edge', () => {
  let ready = false;
  const b = makeBrowser({ completionStatus: () => ready });
  const box = clippedBasic(0, 6), glyph = clippedBasic(1);
  const items = [box, box, glyph, glyph, clippedBasic(11), clippedBasic(16, 6)];
  b.H.present(frameOf(...items), items.length, 1, 1, 1);
  assert.equal(b.H.isShaderWaiting(), true);
  assert.deepEqual(kindDraws(b.gl), []);
  ready = true;
  assert.equal(b.runNextRaf(), true);
  assert.deepEqual(kindDraws(b.gl), [['16:plain', 2], ['1:plain', 2], ['1:plain', 1], ['16:plain', 1]]);
  ready = false;
  glyph.set([20, 52, 24, 14]);
  box.set([20, 52, 24, 14]);
  b.H.present(frameOf(glyph, box), 2, 1, 1, 1);
  assert.equal(b.H.isShaderWaiting(), false);
  assert.deepEqual(kindDraws(b.gl).slice(-2), [['1:plain', 1], ['16:plain', 1]]);
  assert.deepEqual(b.gl.oneKinds(), [16, 1]);
});

test('plain clip proof bounds the expanded quad at each corner and rejects uncertain inputs', () => {
  const fn = source.match(/  function plainClip\([\s\S]*?\n  }/)[0];
  const plain = new Function('f32', 'sc', fn + '\nreturn plainClip(0, sc);');
  for (const kind of [0, 1, 11, 16]) {
    const grow = kind === 0 || kind === 16 ? 1 : 0;
    for (let i = 0; i < 4; i++) {
      const item = clippedBasic(kind);
      item.fill(0, 24, 28);
      item[24 + i] = 8; // R = 10, band = 2 at 2x
      const at = (a, b) => {
        item.set([i === 0 || i === 3 ? a : 60 - a, i < 2 ? b : 60 - b, 4, 4]);
        return plain(item, 2);
      };
      assert.equal(at(5 + grow, 5 + grow), true);
      assert.equal(at(4.5 + grow, 4.5 + grow), false, 'near the inner circle');
      assert.equal(at(10 + grow, 0), false, 'just at the extent');
      assert.equal(at(10.5 + grow, 0), true);
      assert.equal(at(0, 10.5 + grow), true);
      item[24 + i] = 1;
      assert.equal(at(1 + grow, 1 + grow), false, 'R < band');
    }
    const item = clippedBasic(kind, 5 + grow);
    for (const [slot, value] of [
      [0, NaN], [1, Infinity], [2, -1], [3, 0], [5, 2], [5, 17], [5, 1.25],
      [16, -1e9], [17, 65], [18, 0], [19, Infinity], [20, 1], [23, -1], [23, 1],
      [24, -8], [25, NaN], [26, 1e9], [27, Infinity], [28, -1], [29, 0.5], [30, 1.1],
      [31, NaN], [32, 0.01], [35, 1], [44, 1], [47, -1],
    ]) {
      const bad = item.slice();
      bad[slot] = value;
      assert.equal(plain(bad, 2), false, 'kind ' + kind + ' slot ' + slot + ' = ' + value);
    }
    for (const scale of [0, -1, 0.01, 100, NaN, Infinity]) assert.equal(plain(item, scale), false);
  }
});

test('one unsafe corner promotes the entire run and separate runs to full, even after plain draws', () => {
  for (const kind of [0, 1, 11, 16]) {
    const b = makeBrowser({ parallel: false });
    const box = kind === 0 || kind === 16;
    const key = box ? '16' : '1';
    const safe = clippedBasic(kind, box ? 6 : 5);
    const other = clippedBasic(box ? 1 : 0, 6);
    const corner = safe.slice();
    corner.set([0, 0, 8, 8]);
    b.H.present(frameOf(safe, other), 2, 1, 1, 1);
    assert.deepEqual(kindDraws(b.gl)[0], [key + ':plain', 1]);
    const mixed = frameOf(safe, corner, safe, other, safe, safe);
    b.H.present(mixed, 6, 1, 1, 1);
    assert.deepEqual(kindDraws(b.gl).slice(-3), [[key, 3], [box ? '1:plain' : '16:plain', 1], [key, 2]]);
    b.H.present(frameOf(safe), 1, 1, 1, 1);
    assert.deepEqual(kindDraws(b.gl).at(-1), [key, 1]);
    assert.deepEqual(b.gl.oneKinds(), [16, 1, Number(key)]);
  }
});

test('layerRender classifies smooth clips at the layer scale independently of the screen', () => {
  const b = makeBrowser({ parallel: false });
  const frame = frameOf(clippedBasic(1), clippedBasic(0, 6));
  assert.equal(b.H.layerRender(1, 192, 192, 3, frame, 2), 1);
  assert.deepEqual(kindDraws(b.gl), [['1:plain', 1], ['16:plain', 1]]);
  assert.equal(b.H.layerRender(2, 64, 64, 1, frame, 2), 1);
  assert.deepEqual(kindDraws(b.gl).slice(-2), [['1', 1], ['16', 1]]);
  assert.deepEqual(b.gl.oneKinds(), [16, 1, 1, 16]);
});

test('mixed batches and separate runs use only full programs, then reuse them without waiting', () => {
  for (const separate of [false, true]) {
    let ready = true;
    const b = makeBrowser({ completionStatus: () => ready });
    const box = makeInst(0); box[36] = 4;
    const glyph = makeInst(1);
    const curved = box.slice(); curved[24] = 3;
    const excluded = glyph.slice(); excluded[44] = -4;
    b.H.present(separate ? frameOf(box, glyph, curved, excluded) : frameOf(box, curved, glyph, excluded), 4, 1, 1, 1);
    assert.deepEqual(b.gl.oneKinds(), [16, 1]);
    assert.deepEqual(kindDraws(b.gl), separate ? [['16', 1], ['1', 1], ['16', 1], ['1', 1]] : [['16', 2], ['1', 2]]);
    const checks = b.gl.count('getProgramParameter');
    ready = false;
    b.H.present(frameOf(box, glyph), 2, 1, 1, 1);
    assert.equal(b.H.isShaderWaiting(), false);
    assert.equal(b.gl.count('getProgramParameter'), checks);
    assert.deepEqual(b.gl.oneKinds(), [16, 1]);
    assert.deepEqual(kindDraws(b.gl).slice(-2), [['16', 1], ['1', 1]]);
  }
});

test('a ready plain glyph skips a pending full prewarm, otherwise the frame adopts that prewarm', () => {
  for (const plainReady of [false, true]) {
    let ready = true;
    const b = makeBrowser({ completionStatus: () => ready });
    b.H.present(frameOf(makeInst(plainReady ? 1 : 0)), 1, 1, 1, 1);
    for (let i = 0; i < 4; i++) b.runNextTask(); // kind 0, completion, cooldown, kind 1
    assert.deepEqual(b.gl.oneKinds(), plainReady ? [1, 0, 1] : [0, 1]);
    ready = false;
    const checks = b.gl.count('getProgramParameter');
    b.H.present(frameOf(makeInst(11)), 1, 1, 1, 1);
    assert.equal(b.H.isShaderWaiting(), !plainReady);
    if (plainReady) assert.equal(b.gl.count('getProgramParameter'), checks);
    else {
      ready = true;
      assert.equal(b.runNextRaf(), true);
    }
    assert.deepEqual(kindDraws(b.gl).at(-1), [plainReady ? '1:plain' : '1', 1]);
    assert.deepEqual(b.gl.oneKinds(), plainReady ? [1, 0, 1] : [0, 1]);
  }
});

test('layerRender uses full programs across runs even when the plain variants are already cached', () => {
  for (const cached of [false, true]) {
    const b = makeBrowser({ parallel: false });
    const box = makeInst(0); box[36] = 4;
    const glyph = makeInst(1);
    const gradient = makeInst(16); gradient[22] = 1; gradient[47] = -3;
    if (cached) b.H.present(frameOf(box, glyph), 2, 1, 1, 1);
    const frame = frameOf(box, glyph, gradient, makeInst(1, 0, 7));
    assert.equal(b.H.layerRender(1, 128, 128, 1, frame, 4), 1);
    assert.deepEqual(b.gl.oneKinds(), cached ? [16, 1, 16, 1] : [16, 1]);
    assert.deepEqual(kindDraws(b.gl).slice(-4), [['16', 1], ['1', 1], ['16', 1], ['1', 1]]);
  }
});

test('a frame starts every kind, post-mode, adaptive and veil program it needs in one parallel batch, even after >120 frames', () => {
  const b = makeBrowser({ parallel: true, webdriver: true });
  const { ops, count } = b.gl;
  // Run 130 simple frames to ensure startNeeded does NOT prematurely disable itself
  const simpleFrame = frameOf(makeInst(0));
  for (let i = 0; i < 130; i++) b.H.present(simpleFrame, 1, 1, 1, 1);
  const links0 = count('linkProgram');

  const frosted = makeInst(5, 0, -1); frosted[7] = 10;
  const darkLiq = makeInst(6, 0, -2);
  darkLiq[7] = 10; darkLiq[8] = 0.1; darkLiq[9] = 0.1; darkLiq[10] = 0.1; darkLiq[11] = 0.5; darkLiq[14] = -1.0;
  const bareText = makeInst(7, -((40 * 4096) + 12), 0); bareText[6] = 42;
  const lens = makeInst(8); lens[12] = 0;
  const from = ops.length;
  b.H.present(frameOf(frosted, darkLiq, bareText, lens, makeInst(10), makeInst(4, 0, 7)), 6, 1, 1, 1);
  const after = ops.slice(from);
  const linkAt = after.map((op, i) => (op[0] === 'linkProgram' ? i : -1)).filter((i) => i >= 0);
  const firstCheck = after.findIndex((op) => op[0] === 'getProgramParameter');
  assert.deepEqual(b.gl.oneKinds(), [5, 20, 7, 8, 10, 4], 'all frame kinds started');
  assert.deepEqual(b.gl.postModes(), [1, 2], 'needed post modes 1 and 2 started in batch');
  // 6 kinds + 2 post modes + AD_FS + AD_PEAK_FS + VEIL_FS = 11 programs
  assert.equal(count('linkProgram'), links0 + 11, 'every needed kind, post, adaptive, peak and veil program started once');
  assert.ok(firstCheck > linkAt[linkAt.length - 1], 'all 11 programs started before the first LINK_STATUS check');

  // Repeating the same frame links nothing again
  b.H.present(frameOf(frosted, darkLiq, bareText, lens, makeInst(10), makeInst(4, 0, 7)), 6, 1, 1, 1);
  assert.equal(count('linkProgram'), links0 + 11, 'the next frame links none again');
});

test('no prewarm or async deferral without KHR_parallel_shader_compile, on a page a test drives, or in a run to a declared moment', async () => {
  for (const opts of [
    { parallel: false },
    { parallel: true, webdriver: true, completionStatus: () => false },
    { parallel: true, search: '?shot_at=100', completionStatus: () => false },
  ]) {
    const b = makeBrowser(opts);
    b.H.present(frameOf(makeInst(0)), 1, 1, 1, 1);
    assert.equal(b.H.isShaderWaiting(), false, `synchronous draw for ${JSON.stringify(opts)}`);
    const links = b.gl.count('linkProgram');
    await flushMicrotasks();
    b.drainTasks();
    assert.equal(b.gl.count('linkProgram'), links, `no background prewarm for ${JSON.stringify(opts)}`);
    assert.deepEqual(b.gl.oneKinds(), [], `no speculative ONE_KIND compiles for ${JSON.stringify(opts)}`);
  }
});

test('a lost context cancels scheduled prewarm and shader wait, and the context given back prewarms afresh, once', async () => {
  const b = makeBrowser({ parallel: true });
  const { count } = b.gl;
  const box = makeInst(0); box[36] = 4;
  const frame = frameOf(box, makeInst(1));
  b.H.present(frame, 2, 1, 1, 1);
  const links0 = count('linkProgram');
  assert.equal(b.pendingTasks().length, 1, 'prewarm scheduled');
  b.gl.setLost(true);
  b.canvas.dispatch('webglcontextlost', { preventDefault() {} });
  assert.equal(b.pendingTasks().length, 0, 'prewarm timer cancelled on context loss');
  b.drainTasks();
  assert.equal(count('linkProgram'), links0, 'nothing linked into a lost context');
  // a frame while lost: every link fails, said by nothing, drawn by nothing
  assert.doesNotThrow(() => b.H.present(frameOf(makeInst(0), makeInst(6, 12, -1)), 2, 1, 1, 1));

  b.gl.setLost(false);
  b.canvas.dispatch('webglcontextrestored', {});
  b.H.present(frame, 2, 1, 1, 1);
  // scheduled for this context, which is lost and given back before it runs
  b.canvas.dispatch('webglcontextlost', { preventDefault() {} });
  b.canvas.dispatch('webglcontextrestored', {});
  const linksAfterFastRestore = count('linkProgram');
  b.drainTasks();
  assert.equal(count('linkProgram'), linksAfterFastRestore, 'a prewarm scheduled for an older context never links');

  b.H.present(frame, 2, 1, 1, 1);
  assert.deepEqual(b.gl.oneKinds().slice(-2), [16, 1], 'both plain programs rebuilt');
  b.drainTasks(400);
  assert.equal(count('linkProgram'), linksAfterFastRestore + 2 + PREWARM_TOTAL, 'the restored context prewarms all planned programs');
});

test('a failed link says its program\'s and shader\'s logs and lets go of both; a closed window cancels prewarm and lets go of all it made', async () => {
  const fail = makeBrowser({ parallel: false, failLink: (src) => src.startsWith('#version 300 es\n#define ONE_KIND 5\n') });
  fail.H.present(frameOf(makeInst(0)), 1, 1, 1, 1);
  assert.throws(
    () => fail.H.present(frameOf(makeInst(0), makeInst(5, 0, -1)), 2, 1, 1, 1),
    /FS: shader-log-\d+\nprog-log-\d+/,
    'the frosted program\'s failure carries its fragment shader\'s and program\'s logs',
  );
  const failedFs = [...fail.gl.shaderSrc].find(([, src]) => src.startsWith('#version 300 es\n#define ONE_KIND 5\n'))[0];
  assert.ok(fail.gl.deletedShaders.has(failedFs), 'the failed fragment shader is deleted');
  const failedProg = [...fail.gl.progShaders].find(([, ss]) => ss.some((s) => s.id === failedFs))[0];
  assert.ok(fail.gl.deletedProgs.has(failedProg), 'the failed program is deleted');
  const [instVs] = [...fail.gl.createdVs];
  assert.ok(!fail.gl.deletedShaders.has(instVs), 'a failed link keeps the shared vertex shader');

  // a window beside the page: its first frame prewarms in its own context, its closing cancels prewarm and deletes
  // every program and shader it made, prewarmed ones not yet adopted among them
  const b = makeBrowser({
    parallel: true,
    onFrame(H) { if (H.windows(4, 0, '') === 1) H.present(frameOf(makeInst(0), makeInst(1)), 2, 1, 1, 1); },
  });
  await flushMicrotasks();
  const wid = b.H.windows(1, 0, JSON.stringify({ title: 'aux', w: 200, h: 200 }));
  assert.equal(wid, 1);
  const popup = b.popups[0];
  assert.equal(popup.gl.createdProgs.size, 2, 'the window\'s context starts with rect and flat only');
  b.H.requestFrame();
  assert.ok(popup.rafs.length > 0, 'the window\'s frame asked for');
  while (popup.rafs.length) popup.rafs.shift()(16);
  b.drainTasks(400);
  assert.equal(popup.gl.createdProgs.size, 3 + PREWARM_TOTAL, 'the window prewarmed its own plan alongside a plain glyph');
  assert.equal(b.gl.oneKinds().length, 0, 'the page\'s context prewarmed nothing for the window');
  b.H.windows(3, wid, '');
  await flushMicrotasks();
  b.drainTasks();
  for (const id of popup.gl.createdProgs) assert.ok(popup.gl.deletedProgs.has(id), `program ${id} deleted on close`);
  for (const id of popup.gl.createdShaders) assert.ok(popup.gl.deletedShaders.has(id), `shader ${id} deleted on close`);

  // one closed before its first frame took its first programs: those deleted cleanly
  const wid2 = b.H.windows(1, 0, JSON.stringify({ title: 'brief', w: 200, h: 200 }));
  assert.ok(wid2 > 0);
  const brief = b.popups[1];
  assert.equal(brief.gl.count('getProgramParameter'), 0, 'its first programs not yet taken');
  b.H.windows(3, wid2, '');
  await flushMicrotasks();
  b.drainTasks();
  for (const id of brief.gl.createdProgs) assert.ok(brief.gl.deletedProgs.has(id), `program ${id} deleted on early close`);
  for (const id of brief.gl.createdShaders) assert.ok(brief.gl.deletedShaders.has(id), `shader ${id} deleted on early close`);
});

test('H.shaderRun transient OUT_OF_MEMORY sticks per-layer until resize without poisoning other layers', () => {
  const f16 = { err: 0, f16Calls: 0, rgba8Calls: 0 };
  const b = makeBrowser({ parallel: false, f16 });
  assert.equal(b.H.shaderCreate(1, 'vec4 invar_frag(vec2 uv) { return vec4(uv, 0.0, 1.0); }'), 1);

  // 1. Transient OUT_OF_MEMORY on layer 10 -> falls back to RGBA8 once.
  f16.err = 0x0505;
  f16.f16Calls = 0; f16.rgba8Calls = 0;
  assert.equal(b.H.shaderRun(1, 10, 64, 64, new Float32Array(0), 0, new Int32Array(0), 0, 1), 1);
  assert.equal(f16.f16Calls, 1);
  assert.equal(f16.rgba8Calls, 1);

  // 2. Repeated run at same size does NOT thrash / reallocate.
  f16.err = 0;
  f16.f16Calls = 0; f16.rgba8Calls = 0;
  assert.equal(b.H.shaderRun(1, 10, 64, 64, new Float32Array(0), 0, new Int32Array(0), 0, 1), 1);
  assert.equal(f16.f16Calls, 0);
  assert.equal(f16.rgba8Calls, 0);

  // 3. Another layer 11 still uses RGBA16F (global shaderF16Ok not poisoned).
  f16.f16Calls = 0; f16.rgba8Calls = 0;
  assert.equal(b.H.shaderRun(1, 11, 64, 64, new Float32Array(0), 0, new Int32Array(0), 0, 1), 1);
  assert.equal(f16.f16Calls, 1);
  assert.equal(f16.rgba8Calls, 0);

  // 4. Resizing layer 10 retries RGBA16F and succeeds.
  f16.f16Calls = 0; f16.rgba8Calls = 0;
  assert.equal(b.H.shaderRun(1, 10, 128, 64, new Float32Array(0), 0, new Int32Array(0), 0, 1), 1);
  assert.equal(f16.f16Calls, 1);
  assert.equal(f16.rgba8Calls, 0);

  // 5. Permanent INVALID_ENUM disables shaderF16Ok globally.
  f16.err = 0x0500;
  f16.f16Calls = 0; f16.rgba8Calls = 0;
  assert.equal(b.H.shaderRun(1, 12, 64, 64, new Float32Array(0), 0, new Int32Array(0), 0, 1), 1);
  assert.equal(f16.f16Calls, 1);
  assert.equal(f16.rgba8Calls, 1);
  f16.err = 0;
  f16.f16Calls = 0; f16.rgba8Calls = 0;
  assert.equal(b.H.shaderRun(1, 12, 96, 64, new Float32Array(0), 0, new Int32Array(0), 0, 1), 1);
  assert.equal(f16.f16Calls, 0);
  assert.equal(f16.rgba8Calls, 1);
});

test('H.layerReadRgba Y-flips RGBA8 and clamps RGBA16F while restoring GL read state', () => {
  const prevFb = { id: 'sentinel-fb' };
  const f16 = {
    err: 0, f16Calls: 0, rgba8Calls: 0,
    packAlign: 8, readFb: prevFb,
    onReadPixels(_x, _y, _w, _h, _fmt, type, buf) {
      if (type === 0x1406) {
        // 1x2 bottom-up float32: GL row 0 (bottom) = [0.25, NaN, 0.75, 1.0], GL row 1 (top) = [-0.5, 0.5, 2.0, 1.0]
        buf.set([0.25, Number.NaN, 0.75, 1.0, -0.5, 0.5, 2.0, 1.0]);
      } else {
        // 1x2 bottom-up u8: GL row 0 (bottom) = [10, 20, 30, 255], GL row 1 (top) = [200, 100, 50, 255]
        buf.set([10, 20, 30, 255, 200, 100, 50, 255]);
      }
    },
  };
  const b = makeBrowser({ parallel: false, f16 });
  assert.equal(b.H.shaderCreate(1, 'vec4 invar_frag(vec2 uv) { return vec4(uv, 0.0, 1.0); }'), 1);
  assert.equal(b.H.shaderRun(1, 20, 1, 2, new Float32Array(0), 0, new Int32Array(0), 0, 0), 1);
  assert.equal(b.H.shaderRun(1, 21, 1, 2, new Float32Array(0), 0, new Int32Array(0), 0, 1), 1);

  // Rejects unknown layer and undersized buffer
  assert.equal(b.H.layerReadRgba(999, new Uint8Array(8)), 0);
  assert.equal(b.H.layerReadRgba(20, new Uint8Array(7)), 0);

  // RGBA8 top-down Y-flip
  const outU8 = new Uint8Array(8);
  assert.equal(b.H.layerReadRgba(20, outU8), 8);
  assert.deepEqual([...outU8], [200, 100, 50, 255, 10, 20, 30, 255]);
  assert.equal(f16.packAlign, 8, 'PACK_ALIGNMENT restored');
  assert.equal(f16.readFb, prevFb, 'READ_FRAMEBUFFER restored');

  // RGBA16F top-down Y-flip + [-0.5, 0.5, 2.0, 1.0] & NaN clamping
  const outF16 = new Uint8Array(8);
  assert.equal(b.H.layerReadRgba(21, outF16), 8);
  assert.deepEqual([...outF16], [0, 128, 255, 255, 64, 0, 191, 255]);
  assert.equal(f16.packAlign, 8, 'PACK_ALIGNMENT restored after f16');
  assert.equal(f16.readFb, prevFb, 'READ_FRAMEBUFFER restored after f16');
});

test('H.tiltStart / H.tiltStop / H.tiltPoll handle DeviceOrientationEvent, iOS requestPermission, and null desktop probe', async () => {
  // 1. Missing DeviceOrientationEvent -> Unavailable (4)
  const b0 = makeBrowser({ parallel: false });
  const out = new Float64Array(5);
  assert.equal(b0.H.tiltStart(), 0);
  assert.equal(b0.H.tiltPoll(out, 5), 5);
  assert.equal(out[0], 4, 'missing DeviceOrientationEvent reports Unavailable');
  assert.equal(b0.H.tiltPoll(out, 4), 0, 'rejects maxLen < 5');

  // 2. Standard browser DeviceOrientationEvent (radians + yaw wrap + null-sensor desktop probe)
  const b1 = makeBrowser({ parallel: false });
  let nowMs = 100;
  b1.win.performance = { now: () => nowMs };
  b1.win.DeviceOrientationEvent = function DeviceOrientationEvent() {};
  const events = [];
  b1.H.setOutside((k, id, st) => events.push([k, id, st]));
  assert.equal(b1.H.tiltStart(), 1);
  assert.equal(b1.H.tiltPoll(out, 5), 5);
  assert.equal(out[0], 1, 'starts in Starting until first sensor reading');

  b1.win.dispatch('deviceorientation', { beta: 45, gamma: -30, alpha: 270 });
  assert.equal(b1.H.tiltPoll(out, 5), 5);
  assert.equal(out[0], 2, 'transitions to Active on valid reading');
  assert.ok(Math.abs(out[2] - Math.PI / 4) < 1e-9, 'beta 45 deg -> +pi/4 rad pitch');
  assert.ok(Math.abs(out[3] + Math.PI / 6) < 1e-9, 'gamma -30 deg -> -pi/6 rad roll');
  assert.ok(Math.abs(out[4] + Math.PI / 2) < 1e-9, 'alpha 270 deg wraps to -pi/2 rad yaw');
  assert.equal(events[events.length - 1][0], 21, 'emits OUTSIDE_TILT (21)');

  // Throttled within 15 ms window
  const seqBefore = out[1];
  nowMs = 105;
  b1.win.dispatch('deviceorientation', { beta: 10, gamma: 10, alpha: 10 });
  b1.H.tiltPoll(out, 5);
  assert.equal(out[1], seqBefore, 'throttled within 15 ms');

  // Null desktop probe -> Unavailable and detaches listener
  nowMs = 130;
  b1.win.dispatch('deviceorientation', { beta: null, gamma: null, alpha: null });
  b1.H.tiltPoll(out, 5);
  assert.equal(out[0], 4, 'all-null deviceorientation reports Unavailable');
  assert.equal((b1.win.listeners.get('deviceorientation') || []).length, 0, 'detaches listener on Unavailable');

  // 3. iOS Safari requestPermission() granted & denied + stop-cancels-inflight
  const b2 = makeBrowser({ parallel: false });
  b2.win.performance = { now: () => 200 };
  let permResult = 'denied';
  b2.win.DeviceOrientationEvent = { requestPermission: () => Promise.resolve(permResult) };
  const ev2 = [];
  b2.H.setOutside((k, id, st) => ev2.push([k, id, st]));
  assert.equal(b2.H.tiltStart(), 1);
  await flushMicrotasks();
  b2.H.tiltPoll(out, 5);
  assert.equal(out[0], 3, 'denied permission reports Denied (3)');
  assert.equal(ev2[ev2.length - 1][1], 3);

  permResult = 'granted';
  assert.equal(b2.H.tiltStart(), 1);
  await flushMicrotasks();
  assert.equal((b2.win.listeners.get('deviceorientation') || []).length, 1, 'attaches listener after grant');
  b2.win.dispatch('deviceorientation', { beta: 15, gamma: 20, alpha: 0 });
  b2.H.tiltPoll(out, 5);
  assert.equal(out[0], 2);
  b2.H.tiltStop();
  b2.H.tiltPoll(out, 5);
  assert.equal(out[0], 0, 'tiltStop resets to Idle');
  assert.equal(out[2], 0);
  assert.equal((b2.win.listeners.get('deviceorientation') || []).length, 0, 'tiltStop detaches listener');

  // 4. Insecure context -> Unavailable immediately; silent desktop probe timeout -> Unavailable after 1000 ms
  const b3 = makeBrowser({ parallel: false });
  b3.win.DeviceOrientationEvent = function DeviceOrientationEvent() {};
  b3.win.isSecureContext = false;
  assert.equal(b3.H.tiltStart(), 0);
  b3.H.tiltPoll(out, 5);
  assert.equal(out[0], 4, 'non-secure context reports Unavailable immediately');

  const b4 = makeBrowser({ parallel: false });
  const timers = [];
  b4.win.setTimeout = (fn, ms) => { timers.push({ fn, ms, cleared: false }); return timers.length; };
  b4.win.clearTimeout = (id) => { if (timers[id - 1]) timers[id - 1].cleared = true; };
  b4.win.DeviceOrientationEvent = function DeviceOrientationEvent() {};
  const ev4 = [];
  b4.H.setOutside((k, id, st) => ev4.push([k, id, st]));
  assert.equal(b4.H.tiltStart(), 1);
  assert.equal(timers.length, 1);
  assert.equal(timers[0].ms, 1000);
  timers[0].fn();
  b4.H.tiltPoll(out, 5);
  assert.equal(out[0], 4, 'silent desktop browser times out to Unavailable');
  assert.equal((b4.win.listeners.get('deviceorientation') || []).length, 0, 'detaches listener on probe timeout');
  assert.equal(ev4[ev4.length - 1][1], 4);
});

test('H.setBootStage reports real main-window startup stages (KHR shader N/M, fence shaders, draw) and ignores popups & later frames', async () => {
  // 1. KHR_parallel_shader_compile path: graphics -> firstFrame -> shaders 0/N..N/N -> draw, then silent forever
  let readyLimit = 0;
  const nowRef = { now: 100 };
  const stages = [];
  const b = makeBrowser({
    parallel: true,
    completionStatus: (p) => p.id <= readyLimit,
    nowRef,
    onBootStage: (stage, ready, total) => stages.push([stage, ready, total]),
    onFrame(H) { if (H.windows(4, 0, '') === 1) H.present(frameOf(makeInst(0)), 1, 1, 1, 1); },
  });
  assert.deepEqual(stages, [['graphics', -1, 0], ['firstFrame', -1, 0]], 'H.run reports graphics then firstFrame');

  const round0 = makeInst(0);
  round0.set([6, 6, 6, 6], 36);
  const grad16 = makeInst(16);
  grad16[21] = 0; grad16[22] = 1;
  b.H.present(frameOf(round0, makeInst(1), grad16), 3, 1, 1, 1);
  assert.equal(b.H.isShaderWaiting(), true);
  assert.equal(stages.length, 3);
  assert.equal(stages[2][0], 'shaders');
  assert.equal(stages[2][1], 0, 'KHR reports 0 ready initially');
  const total = stages[2][2];
  assert.ok(total >= 3, `KHR reports real pending count (${total})`);

  // One shader completes
  const sortedProgs = [...b.gl.createdProgs].sort((a, z) => a - z);
  readyLimit = sortedProgs[sortedProgs.length - 2];
  nowRef.now = 116;
  assert.equal(b.runNextRaf(), true);
  assert.equal(b.H.isShaderWaiting(), true);
  assert.equal(stages.at(-1)[0], 'shaders');
  assert.ok(stages.at(-1)[1] > 0 && stages.at(-1)[1] < total, 'KHR reports intermediate readyCount/total');

  // All shaders complete -> reports full N/N then draw, and stops after first present
  readyLimit = Infinity;
  nowRef.now = 132;
  assert.equal(b.runNextRaf(), true);
  assert.equal(b.H.isShaderWaiting(), false);
  assert.deepEqual(stages.slice(-2), [['shaders', total, total], ['draw', -1, 0]]);

  // Subsequent frames & popup windows must NEVER emit boot stages
  const countAfterReady = stages.length;
  b.H.present(frameOf(makeInst(5, 0, -1)), 1, 1, 1, 1);
  await flushMicrotasks();
  const wid = b.H.windows(1, 0, JSON.stringify({ title: 'aux', w: 200, h: 200 }));
  assert.equal(wid, 1);
  b.H.requestFrame();
  while (b.popups[0].rafs.length) b.popups[0].rafs.shift()(16);
  assert.equal(stages.length, countAfterReady, 'no boot stages after first present or from popup windows');
  b.H.windows(3, wid, '');

  // 2. fenceSync fallback (no KHR_parallel_shader_compile): reports shaders with ready=-1 (no fake N/M)
  let signaled = false;
  const fenceStages = [];
  const bf = makeBrowser({ parallel: false, fenceSync: true, syncStatus: () => signaled, nowRef });
  bf.H.setBootStage((stage, ready, total) => fenceStages.push([stage, ready, total]));
  bf.H.present(frameOf(round0, grad16), 2, 1, 1, 1);
  assert.equal(bf.H.isShaderWaiting(), true);
  assert.equal(fenceStages.length, 1);
  assert.equal(fenceStages[0][0], 'shaders');
  assert.equal(fenceStages[0][1], -1, 'fenceSync reports -1 (indeterminate count, no fake N/M)');
  assert.ok(fenceStages[0][2] >= 2);
  signaled = true;
  nowRef.now = 200;
  assert.equal(bf.runNextRaf(), true);
  assert.deepEqual(fenceStages.at(-1), ['draw', -1, 0]);
});
