#!/usr/bin/env node
// Demand-driven WebGL2 linking, frame deferral, context isolation and synchronous readback.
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
        if (name === 'getUniformLocation') return (p, u) => {
          ops.push(['getUniformLocation', p.id, u]);
          return { p: p.id, u };
        };
        if (name === 'useProgram') return (p) => { ops.push(['useProgram', p ? p.id : null]); };
        if (name === 'bufferData') return (_, data) => { ops.push(['bufferData', data]); };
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
  return {
    gl, ops, shaderSrc, progShaders, createdProgs, createdShaders, createdVs, deletedProgs, deletedShaders, createdSyncs, deletedSyncs, count, oneKinds,
    setLost(v) { lost = v; },
  };
}

function makeBrowser({ parallel = true, fenceSync = false, completionStatus, syncStatus, webdriver = false, search = '', failLink = null, onFrame = null, f16 = null } = {}) {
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
  const main = makeMockGl({ parallel, fenceSync, completionStatus, syncStatus, failLink, f16 });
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
    ...element(),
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
    r.fn(win.performance.now());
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
    performance: { now: () => 0 },
    queueMicrotask,
    requestAnimationFrame(fn) {
      const id = nextRafId++;
      mainRafs.push({ id, fn, cancelled: false, ran: false });
      return id;
    },
    cancelAnimationFrame: cancelMainRaf,
    getComputedStyle: () => ({ backgroundColor: '' }),
    open() {
      const pgl = makeMockGl({ parallel, fenceSync, completionStatus, syncStatus, failLink });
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
        ...element(),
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
  H.run('test', () => { if (onFrame) onFrame(H); }, () => {}, () => {}, () => {}, () => {});
  return { H, win, canvas, gl: main, popups, mainRafs, runNextRaf };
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

// The fragment shader as the GLSL preprocessor leaves it for one ONE_KIND: #if / #ifdef / #ifndef / #elif / #else /
// #endif and #define of plain values taken, the expressions of ONE_KIND, MB_HAS_DROPLET and defined(...) worked out.
function preprocess(src, oneKind) {
  const defs = new Map([['ONE_KIND', String(oneKind)]]);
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

const linkChecks = (b) => b.gl.ops.filter(([op, , param]) => op === 'getProgramParameter' && param === 0x8b82);
function assertDeferred(b) {
  assert.equal(linkChecks(b).length, 0, 'no synchronous LINK_STATUS while compiling');
  assert.equal(b.gl.count('getUniformLocation'), 0);
  assert.equal(b.gl.count('drawArraysInstanced'), 0);
}

for (const parallel of [true, false]) {
  test(`defer the entire first frame until ${parallel ? 'KHR completion' : 'fence signal'}`, async () => {
    let ready = false;
    const b = makeBrowser({ parallel, fenceSync: true, completionStatus: () => ready, syncStatus: () => ready });
    const round = makeInst(0);
    round.set([6, 6, 6, 6], 36);
    b.H.present(frameOf(makeInst(0), round, makeInst(1)), 3, 1, 1, 1);
    assertDeferred(b);
    assert.equal(b.gl.count('linkProgram'), 3);
    assert.deepEqual(b.gl.oneKinds(), [0, 1]);
    assert.equal(b.gl.count('fenceSync'), parallel ? 0 : 1);
    let first = 0;
    b.H.setOnFirstPresented(() => { first++; });
    assert.ok(b.runNextRaf());
    assertDeferred(b);
    assert.equal(first, 0);
    ready = true;
    assert.ok(b.runNextRaf());
    assert.equal(first, 1);
    assert.equal(linkChecks(b).length, 3);
    assert.ok(b.gl.ops.indexOf(linkChecks(b).at(-1)) < b.gl.ops.findIndex(([op]) => op === 'drawArraysInstanced'));
    assert.deepEqual(b.gl.deletedSyncs, b.gl.createdSyncs);
    b.H.present(frameOf(makeInst(0)), 1, 1, 1, 1);
    assert.equal(first, 1);
    b.H.setOnFirstPresented(() => { first++; });
    assert.equal(first, 2, 'registration after paint fires immediately');
    await flushMicrotasks();
    assert.equal(b.gl.count('linkProgram'), 3, 'no speculative prewarm after paint');
  });
}

test('the merged liquid program carries no droplet GLSL; the single liquid and any-kind programs keep all of it', () => {
  const fs = new Function(`${source.match(/const\s+ATLAS\s*=\s*\d+\s*;/)[0]}\n` +
    `${source.slice(source.indexOf('const VS = `#version 300 es'), source.indexOf('function compileRaw('))}\nreturn FS;`)();
  const body = fs.slice('#version 300 es\n'.length);
  const merged = preprocess(body, 6);
  const single = preprocess(body, 13);
  const any = preprocess(body, -1);
  // [what, its pattern, whether the single liquid's program has it (it has the one shape, never the choice)]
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
  for (const k of [0, 1, 2, 3, 4, 5, 7, 8, 10, 11]) {
    assert.doesNotMatch(preprocess(body, k), /mb_droplet_snell/, `ONE_KIND ${k} has no droplet`);
  }
  // an unmerged liquid (merge radius <= 0) is drawn with the single liquid's program, a liquid outside any capture
  // with the program of any kind: never with the merged one
  assert.match(source, /const gkind = kind === 6 \? \(mergedLiquid \? 6 : MB_KIND_LIQUID_SINGLE\)/);
  assert.match(source, /const own = tid >= 0 && !h && kind !== 6 && hasOwnProg\(kind\);/);
});

test('startup, clear-only frames and late first use submit nothing speculative', async () => {
  const b = makeBrowser();
  assert.equal(b.gl.count('compileShader'), 0);
  const ground = makeInst(0);
  ground.set([0, 0, 200, 150, 0]);
  ground.set([1, 1, 1, 1], 8);
  b.H.present(ground, 1, 1, 1, 1);
  assert.equal(b.gl.count('linkProgram'), 0);
  for (let i = 0; i < 125; i++) b.H.present(makeInst(1), 1, 1, 1, 1);
  await flushMicrotasks();
  assert.deepEqual(b.gl.oneKinds(), [1]);
  const from = b.gl.ops.length;
  const lens = makeInst(8);
  lens[12] = 1;
  const frame = frameOf(makeInst(5, 0, -1), lens, makeInst(10), makeInst(4, 0, 7));
  b.H.present(frame, 4, 1, 1, 1);
  const ops = b.gl.ops.slice(from);
  assert.deepEqual(b.gl.oneKinds(), [1, 5, 8, 10, 4]);
  assert.equal(b.gl.count('linkProgram'), 6, 'one additional post program');
  assert.ok(ops.findLastIndex(([op]) => op === 'linkProgram') < ops.findIndex(([op]) => op === 'getProgramParameter'));
  b.H.present(frame, 4, 1, 1, 1);
  assert.equal(b.gl.count('linkProgram'), 6);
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
  assertDeferred(b);
  const vertices = instanceVertices(b.gl);
  for (const kind of [0, 6, 7, 10, 11, 18]) {
    const src = b.gl.shaderSrc.get(vertices.get(kind).id);
    assert.equal(src.split('\n')[1], '#define MB_VERTEX_KIND ' + kind);
    assert.match(preprocess(src, kind), /const int kind = MB_VERTEX_KIND;/);
  }
  assert.equal(vertices.get(13), vertices.get(6));
  assert.doesNotMatch(b.gl.shaderSrc.get(vertices.get(1).id), /mb_adaptive_ink_at/);
  assert.ok(!vertices.has(16));
  const fallback = b.gl.shaderSrc.get(vertices.get(-1).id);
  assert.match(preprocess(fallback, -1), /int kind = int\(a_p.y \+ 0.5\);/);
  assert.match(fallback, /kind == 18/);
  const adaptive = () => [...b.gl.createdVs].filter((id) => b.gl.shaderSrc.get(id).includes('mb_adaptive_ink_at'));
  assert.equal(adaptive().length, 7, 'six fixed vertices and one dynamic fallback');
  assert.equal(b.gl.count('getShaderParameter'), 0);
  ready = true;
  assert.equal(b.runNextRaf(), true);
  b.H.present(frameOf(...items), items.length, 1, 1, 1);
  assert.equal(adaptive().length, 7, 'adoption and reuse compile nothing');
});

test('regular single liquid uses the short clip only until a mixed run needs full', () => {
  const b = makeBrowser({ parallel: false });
  const regular = makeInst(6, 0, -1);
  b.H.present(regular, 1, 1, 1, 1);
  assert.deepEqual(instanceDraws(b), [['13:plain', 1]]);
  const merged = makeInst(6, 4, -1);
  b.H.present(frameOf(regular, merged), 2, 1, 1, 1);
  assert.deepEqual(instanceDraws(b).at(-1), ['13', 2]);
  assert.deepEqual(b.gl.oneKinds(), [13, 13, 6]);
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
  const main = instanceVertices(b.gl).get(13);
  assert.ok(main);
  const wid = b.H.windows(1, 0, JSON.stringify({ title: 'aux', w: 200, h: 200 }));
  const popup = b.popups[0];
  popup.rafs.shift()(16);
  const child = instanceVertices(popup.gl).get(13);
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
  const restored = instanceVertices(b.gl).get(13);
  assert.notEqual(restored, main);
  b.H.present(merged, 1, 1, 1, 1);
  assert.equal(instanceVertices(b.gl).get(6), restored);
});

test('a failed adaptive vertex is evicted, a failed fragment keeps its shared vertex', () => {
  for (const vertex of [true, false]) {
    const marker = vertex ? '#define MB_VERTEX_KIND 6\n' : '#define ONE_KIND 13\n';
    let failing = true;
    const b = makeBrowser({ parallel: false, failLink: (src) => failing && src.includes(marker) });
    b.H.present(makeInst(10), 1, 1, 1, 1);
    const line = instanceVertices(b.gl).get(10);
    assert.throws(() => b.H.present(frameOf(makeInst(6, 0, -1)), 1, 1, 1, 1),
      vertex ? /VS: shader-log-\d+\nprog-log-/ : /FS: shader-log-\d+\nprog-log-/);
    const shader = instanceVertices(b.gl).get(13);
    assert.equal(b.gl.deletedShaders.has(shader.id), vertex);
    failing = false;
    b.H.present(frameOf(makeInst(6, 12, -2), makeInst(6, 0, -1)), 2, 1, 1, 1);
    const vertices = instanceVertices(b.gl);
    assert.equal(vertices.get(6), vertices.get(13));
    assert.equal(vertices.get(6) === shader, !vertex);
    b.H.present(makeInst(10), 1, 1, 1, 1);
    assert.equal(instanceVertices(b.gl).get(10), line);
    assert.ok(!b.gl.deletedShaders.has(line.id));
  }
});

test('mixed plain and adaptive runs keep distinct programs and split in either direction', () => {
  const b = makeBrowser();
  const box = makeInst(0);
  box[36] = 6;
  const notch = box.slice();
  notch[22] = 2;
  const icon = makeInst(11);
  b.H.present(frameOf(box, icon, makeInst(1)), 3, 1, 1, 1);
  assert.deepEqual(b.gl.oneKinds(), [0, 1]);
  assert.equal(b.gl.createdVs.size, 1);
  const from = b.gl.ops.length;
  const mixed = [box, notch, makeInst(0, -1), box, icon, makeInst(11, 1), makeInst(11, -1), icon,
    makeInst(0, 0, 3), makeInst(11, 0, 3)];
  b.H.present(frameOf(...mixed), mixed.length, 1, 1, 1);
  assert.deepEqual(b.gl.oneKinds(), [0, 1, 0, 11]);
  const [plainBox, glyph, fullBox, fullIcon] = b.gl.createdProgs;
  const [base, boxVs, iconVs] = b.gl.createdVs;
  assert.equal(b.gl.createdVs.size, 3);
  assert.equal(b.gl.progShaders.get(plainBox)[0].id, base);
  assert.equal(b.gl.progShaders.get(glyph)[0].id, base);
  for (const [id, vs, kind] of [[fullBox, boxVs, 0], [fullIcon, iconVs, 11]]) {
    assert.equal(b.gl.progShaders.get(id)[0].id, vs);
    assert.equal(b.gl.shaderSrc.get(vs).split('\n')[1], '#define MB_VERTEX_KIND ' + kind);
  }
  const draws = [];
  let current;
  for (const [op, ...args] of b.gl.ops.slice(from)) {
    if (op === 'useProgram') current = args[0];
    if (op === 'drawArraysInstanced') draws.push([current, args.at(-1)]);
  }
  assert.deepEqual(draws, [[plainBox, 1], [fullBox, 2], [plainBox, 1], [glyph, 1],
    [fullIcon, 2], [glyph, 1], [fullBox, 1], [fullIcon, 1]]);
});

test('plain clip variants preserve mixed runs and wait for every program before drawing', () => {
  let complete = false;
  const b = makeBrowser({ completionStatus: () => complete });
  const frame = [], expected = [];
  for (const kind of [1, 0, 11]) {
    const plain = makeInst(kind);
    if (kind === 0) plain.set([5, 3, 4, 6], 36); // rounded shape, rectangular clip
    const key = kind === 0 ? '0' : '1';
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
  const lens = makeInst(8);
  lens[12] = 8;
  const box = makeInst(0), icon = makeInst(11);
  const rounded = box.slice(), excluded = icon.slice();
  rounded[24] = 3;
  excluded[47] = -2;
  frame.push(lens, box, rounded, box, icon, excluded, icon, box, icon);
  expected.push(['0', 3], ['1', 3], ['0', 1], ['1', 1], ['8', 1]);
  b.H.present(frameOf(...frame), frame.length, 1, 1, 1);
  assertDeferred(b);
  assert.deepEqual(b.gl.oneKinds(), [1, 0, 0, 11, 8]);
  const { ops } = b.gl;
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
  assert.deepEqual(kindDraws(b), expected);
  assert.equal(linkChecks(b).length, 5);
  assert.equal(b.gl.count('linkProgram'), 5);
  assert.equal(plainSources(b).length, 0);
});

function kindDraws(b) {
  return instanceDraws(b, true);
}

function instanceDraws(b, checkBasic = false) {
  const draws = [];
  let bound;
  for (const [op, id, , , count] of b.gl.ops) {
    if (op === 'useProgram') bound = id;
    if (op !== 'drawArraysInstanced') continue;
    const src = b.gl.progShaders.get(bound).map((s) => b.gl.shaderSrc.get(s.id)).find((s) => s.includes('#define ONE_KIND '));
    const key = src.match(/#define ONE_KIND (-?\d+)/)[1];
    const plain = src.includes('#define MB_PLAIN_CLIP');
    const vs = b.gl.shaderSrc.get(b.gl.progShaders.get(bound)[0].id);
    if (checkBasic && (plain || count > 1)) assert.doesNotMatch(vs, /mb_adaptive_ink_at/);
    const round = src.includes('#define MB_ROUND_CLIP');
    draws.push([plain ? key + ':plain' : round ? key + ':round' : key, count]);
  }
  return draws;
}

function plainSources(b) {
  return [...b.gl.shaderSrc.values()].filter(src => src.includes('#define MB_PLAIN_CLIP'));
}

const clipKinds = [0, 2, 7, 11, 13];
function clipInstances() {
  return clipKinds.map((k) => {
    const inst = k === 13 ? makeInst(6, 0, -1) : makeInst(k, k === 0 ? -8 : k === 2 ? 0 : 8);
    if (k === 2 || k === 13) inst.fill(1, 28, 32); // smoothness is unused without radii
    else inst.set([3, 7, 4, 5], 24);
    return inst;
  });
}
const shortDraws = ['0:round', '2:plain', '7:round', '11:round', '13:plain'];
test('five clip variants start once per kind, then draw with the same programs', () => {
  let ready = false;
  const b = makeBrowser({ completionStatus: () => ready });
  const frame = frameOf(...clipInstances().flatMap((it) => [it, it]));
  b.H.present(frame, 10, 1, 1, 1);
  assert.deepEqual(b.gl.oneKinds(), clipKinds);
  assertDeferred(b);
  assert.deepEqual(instanceDraws(b), []);
  ready = true;
  assert.equal(b.runNextRaf(), true);
  assert.deepEqual(instanceDraws(b), shortDraws.map((key) => [key, 2]));
  b.H.present(frame, 10, 1, 1, 1);
  assert.deepEqual(b.gl.oneKinds(), clipKinds);
  for (const src of b.gl.shaderSrc.values()) {
    if (!src.includes('#define MB_ROUND_CLIP')) continue;
    const code = preprocess(src, Number(src.match(/#define ONE_KIND (\d+)/)[1]));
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
        const rect = clipKinds[i] === 2 || clipKinds[i] === 13;
        other[(outer ? 44 : rect ? 24 : 28) + corner] = value;
        return value < 0 ? [other, it] : [it, other];
      });
      mixed.at(-1)[20] = mixed.at(-2)[20] = -2;
      b.H.present(frameOf(...clipInstances(), ...mixed), 15, 1, 1, 1);
      const draws = (n) => clipKinds.map((k) => [String(k), n]);
      assert.deepEqual(instanceDraws(b), [...draws(1), ...draws(2)], JSON.stringify({ outer, corner, value }));
      const links = b.gl.count('linkProgram');
      b.H.present(frameOf(...clipInstances()), 5, 1, 1, 1);
      assert.deepEqual(instanceDraws(b).slice(-5), draws(1));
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
    assert.deepEqual(instanceDraws(b).filter(([key]) => key !== '8'), [...full, ...full]);
  }
});

test('synchronous layers select one clip per kind even with short programs cached', () => {
  const b = makeBrowser({ parallel: false });
  const safe = clipInstances();
  assert.equal(b.H.layerRender(1, 192, 192, 2, frameOf(...safe), 5), 1);
  assert.deepEqual(instanceDraws(b), shortDraws.map((k) => [k, 1]));
  const other = clipInstances();
  for (const it of other) it[44] = 1;
  other.at(-1)[20] = -2;
  assert.equal(b.H.layerRender(2, 192, 192, 2, frameOf(...safe, ...other), 10), 1);
  const full = clipKinds.map((k) => [String(k), 1]);
  assert.deepEqual(instanceDraws(b).slice(-10), [...full, ...full]);
  assert.deepEqual(b.gl.oneKinds(), [...clipKinds, ...clipKinds]);
});

test('only regular single liquid with zero pad and valid opacity may skip droplet and tail', () => {
  for (const alpha of [0.106001, 0.4, 1]) {
    const b = makeBrowser({ parallel: false });
    const single = makeInst(6, 0, -1);
    single[11] = alpha;
    single.set([0.16, 40, 30, 1], 32);
    b.H.present(single, 1, 1, 1, 1);
    assert.deepEqual(instanceDraws(b), [['13:plain', 1]]);
    const code = preprocess(plainSources(b)[0], 13);
    assert.match(code, /#define MB_REGULAR_SINGLE 1/);
    assert.doesNotMatch(code, /mb_droplet_snell|mb_cbez_dw|tail_side|clip_cover\(/);
    assert.match(code, /float regMix = smoothstep\(0.105, 0.305, col.a\)/);
  }
  for (const [slot, values] of [
    [11, [-1, 0, 0.104, 0.105, 0.106, 1.001, NaN, Infinity]],
    [23, [-2, -1, -0.5, -0.01, NaN]],
    [24, [1, -1, NaN]], [47, [-3, 2, NaN]],
  ]) {
    for (const value of values) {
      const b = makeBrowser({ parallel: false });
      const single = makeInst(6, 0, -1);
      const other = single.slice();
      other[slot] = value;
      b.H.present(frameOf(single, other, single, makeInst(6, 0, -2)), 4, 1, 1, 1);
      assert.deepEqual(instanceDraws(b), [['13', 3], ['13', 1]], 'slot ' + slot + ' = ' + value);
      assert.deepEqual(b.gl.oneKinds(), [13]);
    }
  }
});

test('merged liquid alone never starts 13 and separate captures keep their own routing', () => {
  const b = makeBrowser({ parallel: false });
  const merged = makeInst(6, 4, -1);
  b.H.present(frameOf(merged, merged), 2, 1, 1, 1);
  assert.deepEqual(b.gl.oneKinds(), [6]);
  assert.deepEqual(instanceDraws(b), [['6', 1]]);
  b.H.present(frameOf(makeInst(6, 0, -2), merged), 2, 1, 1, 1);
  assert.deepEqual(instanceDraws(b).slice(-2), [['13:plain', 1], ['6', 1]]);
  assert.deepEqual(b.gl.oneKinds(), [6, 13]);
  const vertices = instanceVertices(b.gl);
  assert.equal(vertices.get(6), vertices.get(13));
  b.H.present(frameOf(makeInst(6), makeInst(6, 0, 7)), 2, 1, 1, 1);
  assert.deepEqual(instanceDraws(b).slice(-2), [['-1', 1], ['-1', 1]]);
});

test('replacement frames reuse pending full links unless short programs are ready', () => {
  for (const cached of [false, true]) {
    let ready = cached;
    const b = makeBrowser({ completionStatus: () => ready });
    const frame = frameOf(...clipInstances());
    if (cached) b.H.present(frame, 5, 1, 1, 1);
    const excluded = clipInstances();
    for (const it of excluded) it[47] = -3;
    ready = false;
    b.H.present(frameOf(...excluded), 5, 1, 1, 1);
    const links = b.gl.count('linkProgram');
    const checks = b.gl.count('getProgramParameter');
    b.H.present(frame, 5, 1, 1, 1);
    if (cached) {
      assert.equal(b.gl.count('getProgramParameter'), checks);
      assert.deepEqual(instanceDraws(b).slice(-5), shortDraws.map((k) => [k, 1]));
      b.H.present(frameOf(...excluded), 5, 1, 1, 1);
    } else assertDeferred(b);
    ready = true;
    assert.ok(b.runNextRaf());
    assert.deepEqual(instanceDraws(b).slice(-5), clipKinds.map((k) => [String(k), 1]));
    assert.equal(b.gl.count('linkProgram'), links);
  }
});

function clipPairs() {
  const box = makeInst(0), icon = makeInst(11);
  box[36] = 4; // bypass the sharp rectangle program
  const rounded = box.slice(), excluded = makeInst(1);
  rounded[24] = 3;
  excluded[47] = -2;
  return { box, icon, rounded, excluded };
}

test('only the two basic box programs omit tail and notch evaluation, without splitting shape runs', () => {
  const b = makeBrowser();
  const { box, rounded } = clipPairs();
  const left = makeInst(0, -2), right = makeInst(0, -1), notch = makeInst(0);
  notch[22] = 8;
  for (const basic of [box, rounded]) {
    const lens = makeInst(8);
    const run = [box, basic, left, right, notch, basic, box];
    lens[12] = run.length;
    const frame = [...run, lens, ...run];
    const from = b.gl.ops.length;
    b.H.present(frameOf(...frame), frame.length, 1, 1, 1);
    const expected = basic === box ? 'plain' : 'base';
    const group = [[expected, 2], ['full', 3], [expected, 2]];
    const draws = [];
    let bound;
    for (const [op, id, , , count] of b.gl.ops.slice(from)) {
      if (op === 'useProgram') bound = id;
      if (op !== 'drawArraysInstanced') continue;
      const [vs, fs] = b.gl.progShaders.get(bound).map(s => b.gl.shaderSrc.get(s.id));
      const key = fs.includes('#define ONE_KIND 8') ? 'lens' : !fs.includes('#define MB_BASIC_BOX') ? 'full'
        : fs.includes('#define MB_PLAIN_CLIP') ? 'plain' : 'base';
      if (key !== 'lens') {
        assert.match(fs, /#define ONE_KIND 0\n/);
        assert.equal(vs.includes('mb_adaptive_ink_at'), key === 'full');
      }
      draws.push([key, count]);
    }
    assert.deepEqual(draws, [...group, ...group, ['lens', 1]]);
  }

  b.H.present(frameOf(makeInst(5, 0, -1), makeInst(16), makeInst(1), makeInst(11, 1)), 4, 1, 1, 1);
  const basic = [], full = [];
  for (const src of b.gl.shaderSrc.values()) {
    const match = src.match(/#define ONE_KIND (-?\d+)/);
    if (!match) {
      assert.doesNotMatch(src, /#define MB_BASIC_BOX/);
      continue;
    }
    const kind = Number(match[1]);
    const code = preprocess(src, kind);
    if (src.includes('#define MB_BASIC_BOX')) {
      assert.equal(kind, 0);
      basic.push(src.includes('#define MB_PLAIN_CLIP'));
      assert.doesNotMatch(code, /tail_05|d = notch_cut\(|d = sd_bubble_shape\(/);
      assert.match(code, /float d = mb_sd_box\(p - c, hs, rad, band\)/);
    } else if (kind === 0 || kind === 5 || kind === -1) {
      full.push(kind);
      assert.match(code, /if \(tail_05\)/);
      assert.match(code, /d = sd_bubble_shape\(p, v_rect, s_rr0, v_pad.w\)/);
      assert.match(code, /d = notch_cut\(d, p, v_rect, v_pad\)/);
    }
  }
  assert.deepEqual(basic, [true, false]);
  assert.deepEqual(full, [0, 5, -1]);
});

test('plain clips use the base vertex shader and leave kind 16 on the any-kind program', () => {
  const b = makeBrowser();
  const { box, icon } = clipPairs();
  const gradient = makeInst(16);
  gradient[47] = -3;
  b.H.present(frameOf(box, icon, makeInst(1), gradient), 4, 1, 1, 1);
  assert.deepEqual(kindDraws(b), [['0:plain', 1], ['1:plain', 1], ['1:plain', 1], ['-1', 1]]);
  assert.equal(plainSources(b).length, 2);
  for (const src of plainSources(b)) {
    const code = preprocess(src, Number(src.match(/#define ONE_KIND (\d+)/)[1]));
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
  return item;
}

test('smooth clip interiors use the plain links on the first frame and reuse them at a straight edge', () => {
  let ready = false;
  const b = makeBrowser({ completionStatus: () => ready });
  const box = clippedBasic(0, 6), glyph = clippedBasic(1);
  const items = [box, box, glyph, glyph, clippedBasic(11)];
  b.H.present(frameOf(...items), items.length, 1, 1, 1);
  assertDeferred(b);
  assert.deepEqual(kindDraws(b), []);
  ready = true;
  assert.equal(b.runNextRaf(), true);
  assert.deepEqual(kindDraws(b), [['0:plain', 2], ['1:plain', 2], ['1:plain', 1]]);
  ready = false;
  glyph.set([20, 52, 24, 14]);
  box.set([20, 52, 24, 14]);
  b.H.present(frameOf(glyph, box), 2, 1, 1, 1);
  assert.equal(linkChecks(b).length, 2);
  assert.deepEqual(kindDraws(b).slice(-2), [['1:plain', 1], ['0:plain', 1]]);
  assert.deepEqual(b.gl.oneKinds(), [0, 1]);
  ready = true;
  b.H.present(clippedBasic(16, 6), 1, 1, 1, 1);
  assert.deepEqual(kindDraws(b).at(-1), ['-1', 1], 'kind 16 still uses the any-kind program');
});

test('plain clip proof bounds the expanded quad at each corner and rejects uncertain inputs', () => {
  const fn = source.match(/  function plainClip\([\s\S]*?\n  }/)[0];
  const plain = new Function('f32', 'sc', fn + '\nreturn plainClip(0, sc);');
  for (const kind of [0, 1, 11]) {
    const grow = kind === 0 ? 1 : 0;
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
  for (const kind of [0, 1, 11]) {
    const b = makeBrowser({ parallel: false });
    const box = kind === 0;
    const key = box ? '0' : '1';
    const safe = clippedBasic(kind, box ? 6 : 5);
    const other = clippedBasic(box ? 1 : 0, 6);
    const corner = safe.slice();
    corner.set([0, 0, 8, 8]);
    b.H.present(frameOf(safe, other), 2, 1, 1, 1);
    assert.deepEqual(kindDraws(b)[0], [key + ':plain', 1]);
    const mixed = frameOf(safe, corner, safe, other, safe, safe);
    b.H.present(mixed, 6, 1, 1, 1);
    assert.deepEqual(kindDraws(b).slice(-3), [[key, 3], [box ? '1:plain' : '0:plain', 1], [key, 2]]);
    b.H.present(frameOf(safe), 1, 1, 1, 1);
    assert.deepEqual(kindDraws(b).at(-1), [key, 1]);
    assert.deepEqual(b.gl.oneKinds(), [0, 1, Number(key)]);
  }
});

test('layerRender classifies smooth clips at the layer scale independently of the screen', () => {
  const b = makeBrowser({ parallel: false });
  const frame = frameOf(clippedBasic(1), clippedBasic(0, 6));
  assert.equal(b.H.layerRender(1, 192, 192, 3, frame, 2), 1);
  assert.deepEqual(kindDraws(b), [['1:plain', 1], ['0:plain', 1]]);
  assert.equal(b.H.layerRender(2, 64, 64, 1, frame, 2), 1);
  assert.deepEqual(kindDraws(b).slice(-2), [['1', 1], ['0', 1]]);
  assert.deepEqual(b.gl.oneKinds(), [0, 1, 1, 0]);
});

test('lens children classify the whole run at the layer scale and retain outer exclusions', () => {
  const b = makeBrowser({ parallel: false });
  const lens = makeInst(8);
  lens[12] = 4;
  const box = clippedBasic(0, 6), icon = clippedBasic(11);
  const frame = frameOf(lens, box, box, icon, icon);
  assert.equal(b.H.layerRender(1, 192, 192, 3, frame, 5), 1);
  assert.deepEqual(kindDraws(b), [['0:plain', 2], ['1:plain', 2], ['8', 1]]);
  const excluded = icon.slice();
  excluded[47] = -3;
  assert.equal(b.H.layerRender(2, 192, 192, 3, frameOf(lens, box, box, icon, excluded), 5), 1);
  assert.deepEqual(kindDraws(b).slice(-3), [['0:plain', 2], ['1', 2], ['8', 1]]);
  assert.equal(b.H.layerRender(3, 64, 64, 1, frame, 5), 1);
  assert.deepEqual(kindDraws(b).slice(-3), [['0', 2], ['1', 2], ['8', 1]]);
  assert.deepEqual(b.gl.oneKinds(), [8, 0, 1, 1, 0]);
});

for (const mixed of [true, false]) {
  test(`cold ${mixed ? 'mixed' : 'separate'} runs link only full clips and reuse them on the next frame`, () => {
    let ready = false;
    const b = makeBrowser({ completionStatus: () => ready });
    const { box, icon, rounded, excluded } = clipPairs();
    const glyph = makeInst(1);
    const rows = mixed ? [box, rounded, glyph, excluded] : [box, icon, rounded, excluded];
    b.H.present(frameOf(...rows), rows.length, 1, 1, 1);
    assertDeferred(b);
    assert.deepEqual(b.gl.oneKinds(), [0, 1]);
    assert.equal(plainSources(b).length, 0);
    ready = true;
    assert.ok(b.runNextRaf());
    assert.deepEqual(b.gl.ops.filter(op => op[0] === 'drawArraysInstanced').map(op => op.at(-1)),
      mixed ? [2, 2] : [1, 1, 1, 1]);
    const queries = b.gl.count('getProgramParameter');
    ready = false;
    b.H.present(frameOf(box, icon, glyph), 3, 1, 1, 1);
    assert.equal(b.gl.count('getProgramParameter'), queries);
    assert.equal(b.gl.count('linkProgram'), 2);
    assert.equal(b.gl.count('drawArraysInstanced'), mixed ? 5 : 7);
  });
}

test('synchronous layers share full clips across the main pass and lens children in either order', () => {
  const { box, icon, rounded, excluded } = clipPairs();
  for (const warm of [false, true]) {
    for (const plainFirst of [true, false]) {
      const b = makeBrowser({ parallel: false });
      if (warm) b.H.present(frameOf(box, icon), 2, 1, 1, 1);
      const lens = makeInst(8);
      lens[12] = 2;
      const rows = plainFirst ? [box, icon, lens, rounded, excluded] : [lens, box, icon, rounded, excluded];
      assert.equal(b.H.layerRender(1, 80, 80, 1, frameOf(...rows), rows.length), 1);
      assert.deepEqual(b.gl.oneKinds(), warm ? [0, 1, 8, 0, 1] : [8, 0, 1]);
      assert.equal(plainSources(b).length, warm ? 2 : 0);
      const pair = [['0', 1], ['1', 1]];
      assert.deepEqual(kindDraws(b).slice(-5), plainFirst ? [...pair, ...pair, ['8', 1]] : [...pair, ['8', 1], ...pair]);
      assert.equal(linkChecks(b).length, warm ? 5 : 3);
    }
  }
});

test('a replacement frame reuses pending full clips unless the plain programs are already ready', () => {
  const { box, icon, rounded, excluded } = clipPairs();
  for (const warm of [false, true]) {
    let ready = warm;
    const b = makeBrowser({ completionStatus: () => ready });
    const plain = frameOf(box, icon);
    if (warm) b.H.present(plain, 2, 1, 1, 1);
    ready = false;
    b.H.present(frameOf(rounded, excluded), 2, 1, 1, 1);
    const queries = b.gl.count('getProgramParameter');
    b.H.present(plain, 2, 1, 1, 1);
    assert.equal(b.gl.count('linkProgram'), warm ? 4 : 2);
    if (warm) {
      assert.equal(b.gl.count('getProgramParameter'), queries);
      assert.equal(b.gl.count('drawArraysInstanced'), 4);
    } else {
      assertDeferred(b);
      ready = true;
      assert.ok(b.runNextRaf());
      assert.equal(b.gl.count('drawArraysInstanced'), 2);
      assert.equal(plainSources(b).length, 0);
    }
    assert.equal(linkChecks(b).length, 2);
  }
});

test('a superseded plain compile does not hold up a mixed frame', () => {
  const { box, icon, rounded, excluded } = clipPairs();
  const b = makeBrowser({ completionStatus: p => !b.gl.progShaders.get(p.id)
    .some(s => b.gl.shaderSrc.get(s.id).includes('#define MB_PLAIN_CLIP')) });
  b.H.present(frameOf(box, icon), 2, 1, 1, 1);
  assertDeferred(b);
  const from = b.gl.ops.length;
  b.H.present(frameOf(box, icon, rounded, excluded), 4, 1, 1, 1);
  assert.equal(b.gl.count('drawArraysInstanced'), 4);
  assert.equal(linkChecks(b).length, 2);
  assert.equal(b.gl.ops.slice(from).filter(([, , param]) => param === 0x91b1).length, 2);
});

test('blur, lens, veil and dark adaptive passes join the same batch before any adoption', () => {
  let ready = false;
  const b = makeBrowser({ completionStatus: () => ready });
  const begin = makeInst(14);
  begin[7] = 1.5;
  const liquid = makeInst(6, 0, -1);
  liquid[7] = 4;
  liquid.set([0.1, 0.1, 0.1, 0.5], 8);
  liquid[14] = -1;
  const word = makeInst(7, -4097);
  word[6] = 1;
  const lens = makeInst(8);
  lens[7] = 3;
  lens[12] = 2;
  const frame = frameOf(begin, makeInst(0), makeInst(15), liquid, word, lens, makeInst(11), makeInst(11, -1));
  b.H.present(frame, 8, 1, 1, 1);
  assertDeferred(b);
  const submitted = new Set(b.gl.createdProgs);
  assert.deepEqual(b.gl.oneKinds(), [4, 13, 7, 8, 11, 1]);
  assert.equal(submitted.size, 11, 'six kinds plus rect, post, adaptive, peak and veil');
  ready = true;
  b.runNextRaf();
  assert.deepEqual(new Set(linkChecks(b).map(op => op[1])), submitted);
  assert.ok(b.gl.ops.indexOf(linkChecks(b).at(-1)) < b.gl.ops.findIndex(([op]) => op === 'drawArraysInstanced'));
});

test('a settling adaptive frame cannot downgrade a deferred frame into a partial redraw', () => {
  let ready = true;
  const b = makeBrowser({ completionStatus: () => ready });
  const glass = makeInst(6, 0, -1);
  glass[7] = 10;
  glass[14] = -1;
  const bg = makeInst(0);
  b.H.present(frameOf(bg, glass), 2, 1, 1, 1);
  b.H.renderDirty(0, 0, 100, 100);
  bg[8] = 0.1;
  b.H.present(frameOf(bg, glass), 2, 1, 1, 1);
  const checks = linkChecks(b).length;
  assert.ok(b.mainRafs.some(r => !r.cancelled && !r.ran));
  ready = false;
  b.H.renderDirty(10, 10, 40, 40);
  const frame = frameOf(bg, glass, makeInst(5, 0, -2));
  b.H.present(frame, 3, 1, 1, 1);
  ready = true;
  assert.ok(b.runNextRaf());
  assert.equal(linkChecks(b).length, checks);
  assert.ok(b.runNextRaf());
  assert.equal(linkChecks(b).length, checks + 1);
  b.H.renderDirty(0, 0, 0, 0);
  const draws = b.gl.count('drawArraysInstanced');
  b.H.present(frame, 3, 1, 1, 1);
  assert.ok(b.gl.count('drawArraysInstanced') > draws, 'deferred whole frame invalidated the partial canvas');
});

test('a layer draw and a resize during a wait preserve the retained UVs and do not relink', () => {
  let ready = false;
  const b = makeBrowser({ completionStatus: () => ready });
  const image = makeInst(4, 0, 12582913);
  image[13] = 0.25;
  image[15] = 0.5;
  b.H.present(image, 1, 1, 1, 1);
  assertDeferred(b);
  b.H.layerRender(1, 80, 80, 1, makeInst(0), 1);
  b.canvas.width += 1;
  assert.ok(b.runNextRaf());
  ready = true;
  assert.ok(b.runNextRaf());
  const uploaded = b.gl.ops.findLast(([op]) => op === 'bufferData')[1];
  assert.equal(uploaded[13], 0.75);
  assert.equal(uploaded[15], -0.5);
  assert.deepEqual(b.gl.oneKinds(), [4]);
});

test('stall limits measure time since progress, including clocks starting at zero', () => {
  for (const parallel of [true, false]) {
    let now = 0, firstReady = false;
    const b = makeBrowser({ parallel, fenceSync: true, syncStatus: () => false,
      completionStatus: p => firstReady && p.id === Math.min(...b.gl.createdProgs) });
    b.win.performance.now = () => now;
    b.H.present(frameOf(makeInst(0), makeInst(1)), 2, 1, 1, 1);
    const limit = parallel ? 20000 : 5000;
    if (parallel) {
      now += 15000;
      firstReady = true;
      b.runNextRaf();
    }
    now += limit - 1;
    b.runNextRaf();
    assertDeferred(b);
    now++;
    b.runNextRaf();
    assert.equal(linkChecks(b).length, 2);
    assert.deepEqual(b.gl.createdSyncs, b.gl.deletedSyncs);
    assert.equal(b.runNextRaf(), false);
  }
});

test('webdriver, shot, renderer and offscreen layer readbacks stay synchronous', () => {
  for (const opts of [{ webdriver: true }, { search: '?shot_at=100' }, { renderer: true }, { parallel: false }]) {
    const b = makeBrowser({ ...opts, completionStatus: () => false });
    if (opts.renderer) b.win.__mbrender = true;
    b.H.present(makeInst(0), 1, 1, 1, 1);
    assert.equal(linkChecks(b).length, 1);
    assert.equal(b.gl.count('drawArraysInstanced'), 1);
  }
  const b = makeBrowser({ completionStatus: () => false });
  let first = 0;
  b.H.setOnFirstPresented(() => { first++; });
  assert.equal(b.H.layerRender(1, 80, 80, 1, makeInst(0), 1), 1);
  assert.equal(b.gl.count('drawArraysInstanced'), 1);
  assert.equal(first, 0);
});

test('hidden pages retain the latest frame, suspend polls and resume without counting sleep as a stall', () => {
  let ready = false, now = 0;
  const b = makeBrowser({ completionStatus: () => ready });
  b.win.performance.now = () => now;
  const d = b.win.document;
  b.H.present(makeInst(1), 1, 1, 1, 1);
  d.hidden = true;
  d.dispatch('visibilitychange');
  const count = b.gl.ops.length;
  assert.equal(b.runNextRaf(), false);
  assert.equal(b.gl.ops.length, count);
  now += 60000;
  d.hidden = false;
  d.dispatch('visibilitychange');
  assert.ok(b.runNextRaf());
  assertDeferred(b);
  b.win.dispatch('pagehide');
  b.H.present(makeInst(11, 2), 1, 1, 1, 1);
  assert.deepEqual(b.gl.oneKinds(), [1]);
  assert.equal(b.runNextRaf(), false);
  ready = true;
  b.win.dispatch('pageshow');
  assert.ok(b.runNextRaf());
  assert.deepEqual(b.gl.oneKinds(), [1, 11]);
  assert.equal(linkChecks(b).length, 1, 'only the replacement frame is adopted');
  assert.equal(b.gl.count('drawArraysInstanced'), 1);
});

test('context loss drops fences and rejects stale callbacks, restore starts on demand', () => {
  const b = makeBrowser({ parallel: false, fenceSync: true });
  let first = 0;
  b.H.setOnFirstPresented(() => { first++; });
  b.H.present(makeInst(1), 1, 1, 1, 1);
  const stale = b.mainRafs.at(-1).fn;
  b.gl.setLost(true);
  b.canvas.dispatch('webglcontextlost', { preventDefault() {} });
  b.H.present(makeInst(0), 1, 1, 1, 1);
  assert.deepEqual(b.gl.createdSyncs, b.gl.deletedSyncs);
  b.gl.setLost(false);
  b.canvas.dispatch('webglcontextrestored');
  assert.equal(b.gl.count('linkProgram'), 1);
  b.H.present(makeInst(1), 1, 1, 1, 1);
  stale();
  assert.equal(first, 0);
  assertDeferred(b);
  b.mainRafs.at(-1).fn();
  assert.equal(first, 1);
  assert.deepEqual(b.gl.oneKinds(), [1, 1]);
});

test('a visible child completes with its parent hidden, and closing cancels outstanding work', async () => {
  let ready = false, first = 0;
  const b = makeBrowser({
    parallel: false, fenceSync: true, syncStatus: () => ready,
    onFrame(H) { if (H.windows(4, 0, '') > 0) H.present(makeInst(1), 1, 1, 1, 1); },
  });
  b.H.setOnFirstPresented(() => { first++; });
  await flushMicrotasks();
  const open = () => b.H.windows(1, 0, JSON.stringify({ title: 'aux', w: 200, h: 200 }));
  const wid = open();
  assert.equal(wid, 1);
  const popup = b.popups[0];
  popup.rafs.shift()(16);
  assertDeferred(popup);
  b.win.document.hidden = true;
  b.win.document.dispatch('visibilitychange');
  ready = true;
  popup.rafs.shift()(32);
  assert.equal(popup.gl.count('drawArraysInstanced'), 1);
  assert.equal(first, 0);
  b.H.windows(3, wid, '');
  await flushMicrotasks(); // op 3 defers slotGone until the current event has returned
  assert.deepEqual(popup.gl.createdProgs, popup.gl.deletedProgs);
  assert.deepEqual(popup.gl.createdShaders, popup.gl.deletedShaders);
  ready = false;
  const wid2 = open();
  const other = b.popups[1];
  other.rafs.shift()(48);
  assert.equal(other.gl.count('fenceSync'), 1, 'visible child can start while parent hidden');
  const stale = other.rafs.shift();
  b.H.windows(3, wid2, '');
  await flushMicrotasks();
  stale(64);
  assertDeferred(other);
  assert.deepEqual(other.gl.createdSyncs, other.gl.deletedSyncs);
  assert.deepEqual(other.gl.createdProgs, other.gl.deletedProgs);
  assert.deepEqual(other.gl.createdShaders, other.gl.deletedShaders);
  assert.equal(b.gl.count('linkProgram'), 0);
});

test('a failed link says its program\'s and shader\'s logs and lets go of both', () => {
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
