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

// One bracket level inside a dimension (`float[N[0]](x)`); float2/float4 are the hosts' `#define`d vec aliases.
const ARRAY_CTOR = /\b(?:float|int|uint|bool|float[234]|[biu]?vec[234]|mat[234](?:x[234])?)\s*\[(?:[^[\]]|\[[^[\]]*\])*\]\s*\(/g;

// src is GLSL as compiled (escapes already decoded): comments are blanked to the same length, newlines kept, so
// offsets and lines hold.
function arrayConstructors(src) {
  const code = src.replace(/\/\/[^\n]*|\/\*[\s\S]*?\*\//g, s => s.replace(/[^\n]/g, ' '));
  return code.matchAll(ARRAY_CTOR);
}

const ESCAPES = { n: '\n', r: '\r', t: '\t', v: '\v', f: '\f', 0: '\0' };

// The string literals of a C (kind 'c') or Java ('java') host, adjacent ones (whitespace, `+`, comments and, in C,
// macro `\` continuations between them) joined into one fragment as the compiler sees it, escapes decoded. Only C
// splices `\<newline>`: inside a literal it is dropped and a line comment runs on past it; a Java line comment ends
// at its newline. map[i] is the host offset fragment.text[i] came from.
function cStringFragments(host, kind) {
  const fragments = [];
  const n = host.length;
  const splices = kind === 'c';
  const newlineAt = i => (host[i] === '\n' ? 1 : host[i] === '\r' && host[i + 1] === '\n' ? 2 : 0);
  const splice = i => (splices && host[i] === '\\' && newlineAt(i + 1) ? 1 + newlineAt(i + 1) : 0);
  const skipLineComment = i => {
    while (i < n && host[i] !== '\n') i += splice(i) || 1;
    return i;
  };
  // Skip whitespace, `+`, continuations and comments after a literal; return the next index.
  const gap = i => {
    for (;;) {
      if (/[\s+]/.test(host[i] ?? '')) i++;
      else if (splice(i)) i += splice(i);
      else if (host.startsWith('//', i)) i = skipLineComment(i);
      else if (host.startsWith('/*', i)) { const end = host.indexOf('*/', i + 2); i = end < 0 ? n : end + 2; }
      else return i;
    }
  };
  let i = 0;
  let text = '';
  let map = [];
  while (i < n) {
    const c = host[i];
    if (c === '/' && host[i + 1] === '/') {
      i = skipLineComment(i);
    } else if (c === '/' && host[i + 1] === '*') {
      const end = host.indexOf('*/', i + 2);
      i = end < 0 ? n : end + 2;
    } else if (c === "'") {
      for (i++; i < n && host[i] !== "'" && host[i] !== '\n'; i++) if (host[i] === '\\') i++;
      i++;
    } else if (c === '"') {
      for (i++; i < n && host[i] !== '"' && host[i] !== '\n'; i++) {
        if (host[i] !== '\\') { text += host[i]; map.push(i); continue; }
        if (splice(i)) { i += splice(i) - 1; continue; }
        if (newlineAt(i + 1)) break;
        const e = host[++i];
        text += ESCAPES[e] ?? e;
        map.push(i - 1);
      }
      i++;
      const next = gap(i);
      if (host[next] === '"') { i = next; continue; }
      if (text) fragments.push({ text, map });
      text = '';
      map = [];
    } else {
      i++;
    }
  }
  if (text) fragments.push({ text, map });
  return fragments;
}

const lineAt = (host, offset) => host.slice(0, offset).split('\n').length;

// Every GLSL array constructor in host's shader text, as `line: match` with line the host's own physical line.
// A Web host's GLSL is its raw template literals, helpers and interpolations included (a written `\n` escape becomes
// a newline in place); a C or Java host's, its decoded strings.
function scanHostSource(host, kind) {
  const hits = [];
  if (kind === 'web') {
    for (const fragment of host.matchAll(/`[^`]*`/g)) {
      for (const hit of arrayConstructors(fragment[0].replace(/\\n/g, ' \n'))) hits.push(`${lineAt(host, fragment.index + hit.index)}: ${hit[0]}`);
    }
  } else {
    for (const { text, map } of cStringFragments(host, kind)) {
      for (const hit of arrayConstructors(text)) hits.push(`${lineAt(host, map[hit.index])}: ${hit[0]}`);
    }
  }
  return hits;
}

test('GLSL ES array constructor scanner distinguishes comments, declarations and expressions', () => {
  const count = src => [...arrayConstructors(src)].length;
  assert.equal(count('// note\nfloat a[1] = float[1](1.0);'), 1);
  // Decoded GLSL: a backslash and `n` are not a newline, so the comment runs on.
  assert.equal(count('// note \\nfloat a[1] = float[1](1.0);'), 0);
  assert.deepEqual(scanHostSource('`// note\\nfloat a[1] = float[1](1.0);`', 'web'), ['1: float[1](']);
  assert.equal(count('mat2x3[1](m); bvec2[1](v); uint[N + 1](x); vec3[](v);'), 4);
  assert.equal(count('float[N[0]](1.0); float2[2](a, b); float4[1](v); int[M[i] + 1](k);'), 4);
  assert.equal(count('/* float[1](1.0) */ float a[1]; // int[](1)\nmyvec2[1](v); myfloat2[1](v); a[N[0]](x);'), 0);
  const lines = src => [...arrayConstructors(src)].map(hit => src.slice(0, hit.index).split('\n').length);
  assert.deepEqual(lines('/* one\ntwo\nthree */\nfloat[1](1.0);'), [4]);
});

test('C and Java host sources: string literals are joined and scanned on their physical lines', () => {
  const scan = host => scanHostSource(host, 'c');
  // A physical continuation inside a literal, LF and CRLF.
  assert.deepEqual(scan('x;\n#define ROW "float a[1] = \\\nfloat[1](1.0);\\n"\n'), ['3: float[1](']);
  assert.deepEqual(scan('x;\r\n#define ROW "float a[1] = flo\\\r\nat[1](1.0);\\n"\r\n'), ['2: float[1](']);
  // Adjacent literals split mid-token, around block and line comments, macro continuations and Java `+`.
  assert.deepEqual(scan('"float a[1] = float" /* split */ "[1](1.0);\\n"'), ['1: float[1](']);
  assert.deepEqual(scan('const char *s =\n  "float a[1] = fl" // note\n  "oat[1](1.0);\\n";'), ['2: float[1](']);
  assert.deepEqual(scan('#define S \\\n  "vec4 c = " \\\n  "vec4[2](a, b)[0];\\n"'), ['3: vec4[2](']);
  assert.deepEqual(scanHostSource('String s = "x;\\n"\n  + "float4[1](v);\\n"\n  + "float2[2](a, b);\\n";', 'java'), ['2: float4[1](', '3: float2[2](']);
  assert.deepEqual(scan('"float[N[0]](1.0);"'), ['1: float[N[0]](']);
  // Comments and code outside literals, GLSL comments inside them, and literals broken by code are not shader text.
  assert.deepEqual(scan('"/* float[1](1.0) */ float a[1]; // int[](1)\\nmyvec2[1](v);"'), []);
  assert.deepEqual(scan('f(float[1](x)); /* "float[1](1.0)" */ // "int[](1)"\nchar q = \'"\'; g(int[2](a));'), []);
  assert.deepEqual(scan('"float a[1] = float" + n + "[1](1.0);"'), []);
  assert.deepEqual(scan('"// note \\\nfloat[1](1.0);\\n"'), []);
  assert.deepEqual(scan('"// docs \\\\nfloat[1](x)"'), []);
  // A C line comment runs on past `\<newline>`; a Java one ends at its newline.
  assert.deepEqual(scan('const char *s = "fl" // note \\\nignored\n"oat[1](x)";'), ['1: float[1](']);
  assert.deepEqual(scanHostSource('// note \\\nString s = "float[1](x);";', 'java'), ['2: float[1](']);
  assert.deepEqual(scanHostSource('String s = "fl" // note \\\n+ "oat[1](x);";', 'java'), ['1: float[1](']);
});

test('GLSL ES shaders avoid array constructors rejected by Mali (S0032)', () => {
  const failures = [];
  for (const file of ['web/host.js', 'packages/host/native/gles_render.h', 'packages/host/native/linux_render.c',
    'packages/host/native/corner_sl.h', 'android/app/src/main/java/dev/invar/Streams.java']) {
    const kind = file.endsWith('.js') ? 'web' : file.endsWith('.java') ? 'java' : 'c';
    const host = kind === 'web' ? source : readFileSync(new URL('../' + file, import.meta.url), 'utf8');
    for (const hit of scanHostSource(host, kind)) failures.push(`${file}:${hit}`);
  }
  assert.equal(failures.length, 0, failures.join('\n'));
});

test('expanded WebGL2 shaderSource inputs avoid Mali S0032', () => {
  // Drive every program slot through the host's own generators in a disposable mock context.
  const instrumented = source.replace('function compileRaw(', `
    H.compileAll = () => inWin(0, () => {
      for (coldDraws of [null, {}]) {
        for (let i = 0; i < PROGRAM_COUNT; i++) startProg(i);
      }
      for (let mode = 0; mode <= POST_MODES; mode++) startPostMode(mode);
      for (const fs of [FS_FLAT, FS_RECT, AD_FS, AD_PEAK_FS, VEIL_FS]) compileRaw(gl.FRAGMENT_SHADER, fs);
      return ensureMeshProg();
    });
    function compileRaw(`);
  const b = makeBrowser({ parallel: false }, instrumented);
  assert.ok(b.H.compileAll());
  assert.ok(b.gl.postModes().includes(4));
  assert.equal(b.H.shaderCreate(1, 'vec4 invar_frag(vec2 uv) { return vec4(uv, 0., 1.); }'), 1);
  for (const src of new Set(b.gl.shaderSrc.values())) {
    for (const hit of arrayConstructors(src)) {
      assert.fail(`shaderSource line ${src.slice(0, hit.index).split('\n').length}: ${hit[0]}`);
    }
  }
});

const VERTEX_SHADER = 0x8b31;
const FRAGMENT_SHADER = 0x8b30;

function makeMockGl({ parallel, fenceSync = false, failLink = null, f16 = null, completionStatus = null, syncStatus = null, fenceReturnsNull = null, gpu = null, room = null }) {
  let nextId = 1;
  let boundTex = null, boundFb = null;
  const refused = new Set(), shownIn = new Map();
  let lost = false;
  let queuedErr = 0;
  const ops = [];
  const drawnIn = [];  // the framebuffer bound at each instanced draw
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
    TEXTURE_2D: 0x0de1,
    TEXTURE_2D_ARRAY: 0x8c1a,
    TEXTURE0: 0x84c0, TEXTURE1: 0x84c1, TEXTURE2: 0x84c2,
    TEXTURE3: 0x84c3, TEXTURE4: 0x84c4, TEXTURE5: 0x84c5, TEXTURE6: 0x84c6, RGBA32F: 0x8814,
    RGB10_A2: 0x8059,
    RASTERIZER_DISCARD: 0x8c89,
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
    RENDERER: 0x1f01,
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
            if (lost || (fenceReturnsNull && fenceReturnsNull())) return null;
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
        if (name === 'clearColor') return (...a) => { ops.push(['clearColor', ...a]); };
        if (name === 'flush') return () => { ops.push(['flush']); };
        if (name === 'getExtension') {
          return (ext) => {
            if (ext === 'KHR_parallel_shader_compile') return parallel ? { COMPLETION_STATUS_KHR } : null;
            if (ext === 'WEBGL_lose_context') return { loseContext() {}, restoreContext() {} };
            if (ext === 'EXT_color_buffer_float') return f16 ? {} : null;
            if (ext === 'WEBGL_debug_renderer_info') return gpu?.told ? { UNMASKED_RENDERER_WEBGL: 0x9246 } : null;
            return null;
          };
        }
        if (name === 'isContextLost') return () => lost;
        if (name === 'getError') return () => { const e = queuedErr; queuedErr = 0; return e; };
        if (name === 'texStorage2D') {
          return (_t, _l, fmt, w, h) => {
            ops.push(['layerStorage', fmt, w, h]);
            if (room && fmt === target.RGBA8 && !room(w, h)) {
              refused.add(boundTex);
            }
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
            if (gpu && (p === 0x9246 || p === 0x1f01)) return lost ? null : gpu.name(p === 0x9246);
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
            boundFb = fb;
          };
        }
        if (name === 'bindTexture') return (t, tex) => { if (t === 0x0de1) boundTex = tex; };
        if (name === 'framebufferTexture2D') return (_t, _a, _k, tex) => { shownIn.set(boundFb, tex); };
        if (name === 'readPixels') {
          return (x, y, w, h, fmt, type, buf) => {
            if (f16?.onReadPixels) f16.onReadPixels(x, y, w, h, fmt, type, buf);
          };
        }
        if (name === 'checkFramebufferStatus') return () => (refused.has(shownIn.get(boundFb)) ? 0x8cd6 : 0x8cd5);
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
        if (name === 'drawArraysInstanced') return (...a) => { ops.push(['drawArraysInstanced', ...a]); drawnIn.push(boundFb); };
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
    gl, ops, shaderSrc, progShaders, createdProgs, createdShaders, createdVs, deletedProgs, deletedShaders, createdSyncs, deletedSyncs, drawnIn, count, oneKinds, postModes,
    setLost(v) { lost = v; },
    // (an error of whatever GL was told to do, the framebuffers as they are)
    setError(e) { queuedErr = e; },
  };
}

function makeBrowser({ parallel = true, gpu = null, fenceSync = false, webdriver = false, search = '', failLink = null, onFrame = null, onBootStage = null, f16 = null, completionStatus = null, syncStatus = null, useIdle = true, nowRef = null, idleDeadline = null, fenceReturnsNull = null, ctx2d = null, besideParallel = parallel, separateIdlePrewarm = true, room = null } = {}, hostSource = source) {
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
  const main = makeMockGl({ parallel, fenceSync, failLink, f16, completionStatus, syncStatus, fenceReturnsNull, gpu, room });
  const canvas = {
    ...element(),
    width: 0,
    height: 0,
    getContext: () => main.gl,
    getBoundingClientRect: () => ({ width: 200, height: 150, left: 0, top: 0 }),
  };
  const ime = element();
  const document = {
    ...element(),
    title: 'main',
    body: element(),
    head: element(),
    documentElement: element(),
    createElement: () => ({ ...element(), getContext: () => ctx2d || ({ measureText: () => ({ width: 8 }) }) }),
    getElementById: (id) => (id === 'c' ? canvas : ime),
  };
  let nextTimerId = 1;
  let inPresentOrRaf = 0;
  const idlePrewarmFns = new Set();
  const scheduled = [];
  const sched = (kind, fn, delay) => {
    const id = nextTimerId++;
    scheduled.push({ id, kind, fn, delay, due: (nowRef?.now ?? 0) + delay, cancelled: false, ran: false });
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
    t.fn(t.kind === 'idle' && idleDeadline ? idleDeadline() : undefined);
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
    inPresentOrRaf++;
    try {
      r.fn(nowRef ? nowRef.now : 16);
    } finally {
      inPresentOrRaf--;
    }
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
    // (a finger's hold has a beat of its own while it is down, test-host-touch-hold.mjs: no task of the prewarm's)
    setTimeout: (fn, ms = 0) => (String(fn).includes('holdBeat') ? 0 : sched('timeout', fn, ms)),
    clearTimeout: cancelSched,
    ...(useIdle ? {
      // Keep post-first-present idlePrewarm (opts === undefined during present/rAF) separate from shader prewarm's task queue.
      requestIdleCallback: (fn, opts) => {
        if (separateIdlePrewarm && ((opts === undefined && inPresentOrRaf > 0) || idlePrewarmFns.has(fn))) {
          idlePrewarmFns.add(fn);
          return nextTimerId++;
        }
        return sched('idle', fn, opts?.timeout ?? 0);
      },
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
      const pgl = makeMockGl({ parallel: besideParallel, fenceSync, failLink, completionStatus });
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
  vm.runInNewContext(hostSource, win, { filename: 'host.js' });
  const H = win.__mbhost;
  const origPresent = H.present;
  H.present = (...args) => {
    inPresentOrRaf++;
    try {
      return origPresent(...args);
    } finally {
      inPresentOrRaf--;
    }
  };
  if (onBootStage) H.setBootStage(onBootStage);
  H.run('test', () => { if (onFrame) onFrame(H); }, () => {}, () => {}, () => {}, () => {});
  return { H, win, canvas, gl: main, popups, scheduled, pendingTasks, runNextTask, drainTasks, mainRafs, runNextRaf };
}

const INST = 64;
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

// Background idle prewarm plan: lightweight UI kinds + image/cached-group blit (kind 4) first,
// then adaptive text (kinds 7/11), then blur passes (basic + dual-scale), then glass/lens kinds
// and adaptive ink samplers. Never prewarms the fallback uber-shader (-1) or rare modes (hole 9,
// bubble-tail 13, contained post 3, progressive post 4/7).
const PREWARM_KINDS = [0, 1, 2, 4, 7, 11, 10, 3, 5, 20, 21, 6, 8];
const PREWARM_POST_MODES = [1, 2, 8, 5, 6];
const PREWARM_AD_COUNT = 2;
const PREWARM_TOTAL = PREWARM_KINDS.length + PREWARM_POST_MODES.length + PREWARM_AD_COUNT;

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

// Where, among all it asked of the driver, the page asked what draws it.
const nameAsks = (b) => b.gl.ops.map((op, i) => (op[0] === 'getParameter' && (op[1] === 0x9246 || op[1] === 0x1f01) ? i : -1)).filter((i) => i >= 0);

test('the GPU is asked its name as the context is made, before any compile, and not again', async () => {
  const b = makeBrowser({ gpu: { told: true, name: (own) => (own ? 'ANGLE (Mock GPU)' : 'WebKit WebGL') } });
  assert.equal(nameAsks(b).length, 1, 'asked once as the page starts');
  assert.ok(nameAsks(b)[0] < b.gl.ops.findIndex((op) => op[0] === 'compileShader'), 'before anything is compiled');
  b.H.present(frameOf(makeInst(0)), 1, 1, 1, 1);
  await flushMicrotasks();
  b.drainTasks(400);
  assert.deepEqual(b.gl.oneKinds(), PREWARM_KINDS, 'the prewarm that wants the name has run');
  assert.equal(b.H.renderInfo(), 'ANGLE (Mock GPU)');
  assert.equal(b.H.backendInfo().renderer, 'ANGLE (Mock GPU)');
  assert.equal(nameAsks(b).length, 1, 'nothing after the first draw waits for it');
});

test('a context given back is asked its name anew', async () => {
  let name = 'ANGLE (Mock GPU)';
  const b = makeBrowser({ gpu: { told: true, name: () => name } });
  b.H.present(frameOf(makeInst(0)), 1, 1, 1, 1);
  b.gl.setLost(true);
  b.canvas.dispatch('webglcontextlost', { preventDefault() {} });
  assert.equal(b.H.backendInfo().renderer, '', 'a lost context has no name, not the one before');
  name = 'ANGLE (Google, Vulkan (SwiftShader Device), SwiftShader driver)';
  b.gl.setLost(false);
  b.canvas.dispatch('webglcontextrestored');
  assert.equal(b.H.renderInfo(), name, 'the name of what draws it now');
  const linked = b.gl.count('linkProgram'), asked = nameAsks(b).length;
  b.H.present(frameOf(makeInst(0)), 1, 1, 1, 1);
  await flushMicrotasks();
  b.drainTasks(400);
  assert.equal(b.gl.count('linkProgram'), linked, 'the software renderer it is now gets no idle prewarm');
  assert.equal(nameAsks(b).length, asked, 'and is not asked again');
});

test('a GPU that does not tell its name is taken as before: an unknown one prewarms, a software one does not', async () => {
  for (const [what, gpu, name, kinds] of [
    ['no extension, a general name', { told: false, name: () => 'WebKit WebGL' }, 'WebKit WebGL', PREWARM_KINDS],
    ['no extension, a software name', { told: false, name: () => 'Mesa llvmpipe' }, 'Mesa llvmpipe', []],
    ['the extension, a general name', { told: true, name: () => 'Generic Renderer' }, 'Generic Renderer', PREWARM_KINDS],
    ['an empty name', { told: true, name: () => '' }, '', PREWARM_KINDS],
    ['no name at all', { told: true, name: () => null }, '', PREWARM_KINDS],
    ['asking throws', { told: true, name() { throw new Error('no name'); } }, '', []],
  ]) {
    const b = makeBrowser({ gpu });
    b.H.present(frameOf(makeInst(0)), 1, 1, 1, 1);
    await flushMicrotasks();
    b.drainTasks(400);
    assert.equal(b.H.backendKind(), 'webgl2', `${what}: the page starts`);
    assert.equal(b.H.backendInfo().renderer, name, what);
    assert.deepEqual(b.gl.oneKinds(), kinds, what);
  }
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
  assert.deepEqual(b.gl.postModes(), [8, 1, 2], 'needed post modes started in parallel');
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

test('gpuWaits counts and times the calls that wait for the GPU process, not the polls that do not, and what is compiling', () => {
  let complete = false;
  const nowRef = { now: 100 };
  // (each link's status taken 30 ms late: what the GPU process was behind)
  const b = makeBrowser({ parallel: true, completionStatus: () => complete, failLink: () => { nowRef.now += 15; return false; }, nowRef });
  const said = () => Array.from(b.H.gpuWaits());
  const made = said();
  assert.equal(made[0], 1, 'WebGL2');
  assert.equal(made[3], 2, 'rect and flat compiling');
  assert.equal(made[4], 2, 'rect and flat started');
  b.H.present(frameOf(makeInst(1)), 1, 1, 1, 1);
  const asked = said();
  assert.deepEqual(b.gl.oneKinds(), [1]);
  assert.equal(asked[4], 3, 'the frame started one');
  assert.equal(asked[3], 3, 'none of them compiled yet');
  const links = () => b.gl.ops.filter((op) => op[0] === 'getProgramParameter' && op[2] === 0x8b82).length;
  const polls = () => b.gl.ops.filter((op) => op[0] === 'getProgramParameter' && op[2] === 0x91b1).length;
  const polled = polls();
  nowRef.now = 116;
  b.runNextRaf();
  assert.ok(polls() > polled, 'polled');
  assert.deepEqual(said().slice(1, 3), asked.slice(1, 3), 'a poll is no wait');
  complete = true;
  b.runNextRaf();
  const drawn = said();
  assert.ok(links() >= 1);
  assert.ok(drawn[1] - asked[1] >= links(), `each link status counted, got ${drawn[1] - asked[1]} for ${links()}`);
  assert.equal(drawn[2] - asked[2], links() * 30, 'and its time');
  assert.equal(drawn[3], 0, 'none compiling: those not drawn with are compiled too');
  // what it counts is counted wherever it is called, and what it answers is unchanged
  const before = said();
  assert.equal(b.gl.gl.getError(), 0);
  assert.equal(b.gl.gl.checkFramebufferStatus(1), 0x8cd5);
  b.gl.gl.readPixels(0, 0, 1, 1, 0, 0, new Uint8Array(4));
  b.gl.gl.readPixels(0, 0, 1, 1, 0, 0, 0);
  assert.equal(said()[1] - before[1], 3, 'a read into a pixel buffer is no wait');
});

function softwareBrowser(options = {}) {
  const b = makeBrowser({ parallel: false, fenceSync: true, ...options });
  b.H.renderInfo = () => 'ANGLE (Google, Vulkan SwiftShader Device (Subzero))';
  return b;
}

function compactKinds(g) {
  return [...g.shaderSrc.values()].filter(src => src.includes('#define MB_COMPACT 1\n'))
    .map(src => Number(src.match(/#define ONE_KIND (-?\d+)/)[1]));
}

test('compact fragments follow main-context detection and reuse the original program slots', () => {
  const b = softwareBrowser();
  let queries = 0;
  b.H.renderInfo = () => { queries++; return 'SwiftShader'; };
  const layer = inst => b.H.layerRender(1, 192, 192, 2, inst, 1);
  assert.equal(layer(makeInst(10)), 1);
  assert.deepEqual(compactKinds(b.gl), []);
  assert.equal(queries, 0);
  b.H.present(makeInst(7, 8), 1, 1, 1, 1);
  assert.deepEqual(compactKinds(b.gl), [7]);
  assert.ok(b.runNextRaf());
  assert.equal(layer(makeInst(7, 8)), 1);
  b.H.present(makeInst(10), 1, 1, 1, 1);
  assert.deepEqual(b.gl.oneKinds(), [10, 7]);
  assert.equal(queries, 1);

  b.gl.setLost(true);
  b.canvas.dispatch('webglcontextlost', { preventDefault() {} });
  b.gl.setLost(false);
  b.canvas.dispatch('webglcontextrestored');
  b.H.renderInfo = () => { queries++; return 'ANGLE (Metal)'; };
  b.H.present(makeInst(7, 8), 1, 1, 1, 1);
  assert.equal(queries, 2);
  assert.deepEqual(b.gl.oneKinds(), [10, 7, 7]);
  assert.deepEqual(compactKinds(b.gl), [7]);
});

test('SwiftShader finishes each link and first draw before starting the next program', () => {
  let ready = false, first = 0;
  const b = softwareBrowser({ syncStatus: () => ready });
  const frame = frameOf(makeInst(10), makeInst(7, 8));
  const links = () => b.gl.ops.filter(([op, , p]) => op === 'getProgramParameter' && p === 0x8b82).length;
  b.H.setOnFirstPresented(() => first++);
  b.H.present(frame, 2, 1, 1, 1);
  assert.deepEqual(b.gl.oneKinds(), [10]);
  assert.equal(links(), 0);
  assert.equal(b.gl.count('drawArraysInstanced'), 0);
  ready = true;
  for (let i = 1; i <= 2; i++) {
    assert.ok(b.runNextRaf());
    assert.equal(links(), i, 'only one link adopted for a private draw');
    assert.equal(b.gl.count('drawArraysInstanced'), i);
    assert.equal(b.gl.count('blitFramebuffer'), 0);
    assert.deepEqual(b.gl.oneKinds(), [10, 7].slice(0, i));
    assert.equal(b.gl.count('fenceSync'), i * 2);
    assert.equal(b.gl.count('flush'), i * 2);
    assert.equal(first, 0);
    ready = false;
    assert.ok(b.runNextRaf());
    assert.equal(links(), i);
    assert.equal(b.gl.count('drawArraysInstanced'), i);
    assert.deepEqual(b.gl.oneKinds(), [10, 7].slice(0, i));
    ready = true;
  }
  assert.ok(b.runNextRaf());
  assert.equal(first, 1);
  assert.equal(b.gl.count('drawArraysInstanced'), 4);
  assert.equal(b.gl.count('blitFramebuffer'), 1);
  assert.deepEqual(b.gl.createdSyncs, b.gl.deletedSyncs);
  assert.equal(b.H.isShaderWaiting(), false);
  assert.equal(b.pendingTasks().length, 0);
  b.H.present(frame, 2, 1, 1, 1);
  assert.equal(b.gl.count('drawArraysInstanced'), 6);
  assert.equal(b.gl.count('blitFramebuffer'), 2, 'whole frames reuse the matching target');
  assert.equal(first, 1);
});

// Observe the bindings at each draw without changing the host's WebGL calls.
function traceFirstUse(b) {
  const g = b.gl.gl;
  const draws = [], uploads = [], instances = [], textures = new Map(), attachments = new Map();
  const state = { fb: null, discard: false };
  const watch = (name, record) => {
    const call = g[name];
    g[name] = (...args) => {
      record(...args);
      return call(...args);
    };
  };
  watch('useProgram', p => { state.program = p?.id; });
  watch('enable', cap => { if (cap === g.RASTERIZER_DISCARD) state.discard = true; });
  watch('disable', cap => { if (cap === g.RASTERIZER_DISCARD) state.discard = false; });
  watch('bindFramebuffer', (_, fb) => { state.fb = fb; });
  watch('bindVertexArray', vao => { state.vao = vao; });
  watch('bindBuffer', (_, buf) => { state.buf = buf; });
  watch('activeTexture', unit => { state.unit = unit; });
  watch('bindTexture', (target, tex) => { if (target === g.TEXTURE_2D) textures.set(state.unit, tex); });
  watch('framebufferTexture2D', (_, a, t, tex) => attachments.set(state.fb, tex));
  watch('viewport', (x, y, w, h) => { state.viewport = [w, h]; });
  watch('uniform2f', (loc, w, h) => { if (loc.u === 'u_vp') state.vp = [w, h]; });
  // (the instances' texture unit, 6: one instance drawn alone written whole, 64 numbers; a frame's from its first
  // texel, its whole rows of 64 instances then the rest, one upload)
  watch('texSubImage2D', (target, level, x, y, w, h, format, type, data, srcOff = 0) => {
    if (state.unit !== g.TEXTURE6 || type !== g.FLOAT) return;
    const tex = textures.get(state.unit), got = Float32Array.from(data.subarray(srcOff, srcOff + w * h * 4));
    if (data.length === INST) instances.push([tex, got]);
    else if (x === 0 && y === 0) uploads.push([tex, got]);
    else {
      const last = uploads.at(-1), joined = new Float32Array(last[1].length + got.length);
      joined.set(last[1]);
      joined.set(got, last[1].length);
      last[1] = joined;
    }
  });
  for (const op of ['drawArrays', 'drawArraysInstanced']) {
    watch(op, () => draws.push({ ...state, op, inst: textures.get(g.TEXTURE6),
      feedback: [...textures.values()].includes(attachments.get(state.fb)) }));
  }
  for (const op of ['scissor', 'texStorage2D', 'deleteFramebuffer', 'deleteTexture', 'readPixels', 'finish', 'clientWaitSync']) {
    watch(op, (...args) => b.gl.ops.push([op, ...args]));
  }
  return { state, draws, uploads, instances };
}

// Hold each request until the test grants it. Aborted requests can still
// deliver a stale callback, like a grant already posted to the page.
function lockPage(options) {
  const b = softwareBrowser(options);
  const requests = [];
  b.win.AbortController = AbortController;
  b.win.navigator.locks = {
    request(name, options, callback) {
      return new Promise((resolve, reject) => {
        requests.push({ name, options, reject, grant() {
          const held = callback({ name });
          resolve(held);
          return held;
        } });
      });
    },
  };
  return { ...b, requests };
}

test('Web Locks wait for link readiness and cover just one private draw fence', async () => {
  let ready = false;
  const b = lockPage({ syncStatus: () => ready });
  const { draws } = traceFirstUse(b);
  const frame = frameOf(makeInst(10), makeInst(3));
  b.H.present(frame, 2, 1, 1, 1);
  assert.equal(b.requests.length, 0);
  ready = true;
  assert.ok(b.runNextRaf());
  assert.equal(b.requests.length, 1);
  b.H.present(frame, 2, 1, 1, 1);
  assert.ok(b.runNextRaf());
  assert.equal(b.requests.length, 1);
  assert.equal(draws.length, 0);
  let released = false;
  b.requests[0].grant().then(() => { released = true; });
  ready = false;
  assert.ok(b.runNextRaf());
  assert.deepEqual(draws.map(d => d.viewport), [[1, 1]]);
  assert.ok(b.runNextRaf());
  await Promise.resolve();
  assert.equal(released, false);
  ready = true;
  assert.ok(b.runNextRaf());
  await Promise.resolve();
  assert.equal(released, true);
  assert.equal(b.requests.length, 2);
  assert.equal(draws.length, 1);
  b.win.dispatch('pagehide', { persisted: false });
  assert.equal(b.requests[1].options.signal.aborted, true);
});

test('selected SwiftShader kinds fence the vertex draw before rasterizing', () => {
  for (const kind of [0, 1, 16]) {
    const b = softwareBrowser();
    const { draws, uploads } = traceFirstUse(b);
    b.H.present(makeInst(kind, kind === 0 ? -8 : 0), 1, 1, 1, 1);
    assert.deepEqual(draws.map(d => d.discard), [true]);
    assert.equal(b.gl.createdSyncs.size, 2);
    assert.ok(b.runNextRaf());
    assert.deepEqual(draws.map(d => d.discard), [true, false]);
    assert.equal(b.gl.createdSyncs.size, 3);
    assert.equal(uploads.length, 0);
    assert.ok(b.runNextRaf());
    assert.equal(uploads.length, 1);
    assert.deepEqual(draws.map(d => d.discard), [true, false, false]);
    assert.deepEqual(draws[2].vp, [200, 150]);
    assert.equal(new Set(draws.map(d => d.program)).size, 1);
    assert.deepEqual(b.gl.oneKinds(), [kind]);
    assert.deepEqual(b.gl.createdSyncs, b.gl.deletedSyncs);
  }
});

test('private contained post draws use a unit edge transform', () => {
  const b = softwareBrowser();
  const edge = [];
  b.gl.gl.uniform4fv = (loc, data) => { if (loc.u === 'u_c') edge.push(Array.from(data)); };
  const glass = makeInst(5, 0, -1);
  glass[7] = -6;
  b.H.present(glass, 1, 1, 1, 1);
  assert.deepEqual(b.gl.postModes(), [3]);
  assert.deepEqual(edge, [[0, 1, 1, -1, 0, 0, 1, 1, ...Array(28).fill(0)]]);
});

test('two pages alternate vertex and raster turns without holding the lock for presentation', async () => {
  const pages = [softwareBrowser(), softwareBrowser()];
  const trace = pages.map(traceFirstUse);
  const queue = [], grants = [], names = new Set();
  let held = false;
  function grantNext() {
    if (held || !queue.length) return;
    const { page, name, grant, resolve } = queue.shift();
    grants.push(page);
    held = true;
    Promise.resolve(grant({ name })).then(() => {
      held = false;
      resolve();
      grantNext();
    });
  }
  await flushMicrotasks();
  for (const [page, b] of pages.entries()) {
    b.runNextRaf(); // initial application frame
    b.win.navigator.locks = {
      request(name, options, grant) {
        names.add(name);
        return new Promise(resolve => {
          queue.push({ page, name, grant, resolve });
          queueMicrotask(grantNext);
        });
      },
    };
    b.H.present(makeInst(1), 1, 1, 1, 1);
  }
  for (const page of [0, 1, 0, 1]) {
    await flushMicrotasks();
    assert.equal(grants.at(-1), page);
    const other = trace[1 - page].instances.length;
    if (pages[1 - page].H.isShaderWaiting()) assert.ok(pages[1 - page].runNextRaf());
    assert.equal(trace[1 - page].instances.length, other);
    assert.ok(pages[page].runNextRaf());
    assert.equal(trace[page].draws.at(-1).discard, trace[page].instances.length === 1);
    assert.ok(pages[page].runNextRaf());
  }
  await flushMicrotasks();
  assert.equal(names.size, 1);
  assert.deepEqual(grants, [0, 1, 0, 1]);
  assert.equal(held, false);
  assert.equal(queue.length, 0);
  for (const [page, b] of pages.entries()) {
    assert.deepEqual(trace[page].draws.map(d => d.discard), [true, false, false]);
    assert.equal(trace[page].uploads.length, 1);
    assert.equal(b.pendingTasks().length, 0);
    assert.equal(b.H.isShaderWaiting(), false);
  }
});

test('three pages keep separate queue and hold deadlines across successive turns', async () => {
  const nowRef = { now: 0 };
  const pages = Array.from({ length: 3 }, () => lockPage({ nowRef }));
  const traces = pages.map(traceFirstUse);
  await flushMicrotasks();
  for (const b of pages) {
    b.runNextRaf(); // initial application frame
    b.H.present(makeInst(1), 1, 1, 1, 1);
  }
  // The third page waits 3.5 s, then spends 1.6 s on its vertex draw.
  // Every page must queue again for rasterization.
  for (const [i, duration] of [1750, 1750, 1600, 100, 100, 100].entries()) {
    const page = i % 3, b = pages[page], phase = Math.floor(i / 3);
    assert.equal(b.requests.length, phase + 1);
    let released = false;
    b.requests[phase].grant().then(() => { released = true; });
    assert.ok(b.runNextRaf());
    assert.equal(traces[page].draws.at(-1).discard, phase === 0);
    nowRef.now += duration;
    for (const p of pages) {
      if (p.pendingTasks()[0]?.due <= nowRef.now) p.runNextTask();
    }
    await Promise.resolve();
    assert.equal(released, false, 'queue time must not shorten the draw deadline');
    assert.ok(b.runNextRaf());
    await Promise.resolve();
    assert.ok(released);
    assert.equal(b.requests.length, 2);
  }
  for (const [i, b] of pages.entries()) {
    assert.equal(b.pendingTasks().length, 0);
    assert.equal(b.H.isShaderWaiting(), false);
    assert.equal(traces[i].uploads.length, 1);
  }
});

test('Web Locks deadlines expire five seconds into each phase even without another frame', async () => {
  for (const granted of [false, true]) {
    const nowRef = { now: 0 };
    const b = lockPage({ nowRef });
    const present = () => b.H.present(makeInst(10), 1, 1, 1, 1);
    present();
    const req = b.requests[0], queued = b.pendingTasks()[0];
    assert.equal(queued.due, 5000);
    let released = false;
    if (granted) {
      nowRef.now = 3500;
      req.grant().then(() => { released = true; });
      assert.ok(queued.cancelled);
      queued.fn(); // an obsolete queue callback must not consume the grant
    }
    assert.equal(b.pendingTasks().length, 1);
    nowRef.now += 5000;
    assert.equal(b.runNextTask().due, nowRef.now);
    await Promise.resolve();
    if (granted) assert.ok(released);
    else {
      assert.ok(req.options.signal.aborted);
      assert.equal(req.grant(), undefined);
    }
    present();
    present();
    b.H.present(makeInst(3), 1, 1, 1, 1);
    assert.equal(b.requests.length, 1);
    assert.equal(b.pendingTasks().length, 0);
  }
});

test('Web Locks timer failures during a grant do not block this or later draws', () => {
  for (const method of ['setTimeout', 'clearTimeout']) {
    const b = lockPage();
    const present = () => b.H.present(makeInst(10), 1, 1, 1, 1);
    present();
    const timer = b.win[method];
    b.win[method] = () => { throw new Error('timer unavailable'); };
    const held = b.requests[0].grant();
    b.win[method] = timer;
    assert.equal(held, undefined);
    present();
    present();
    b.H.present(makeInst(3), 1, 1, 1, 1);
    assert.equal(b.requests.length, 1);
    assert.deepEqual(kindDraws(b.gl), [['10', 1], ['10', 1], ['3', 1]]);
  }
});

test('a replacement rebinds a prepared program or hands it to a synchronous layer or capture', () => {
  for (const path of ['replace', 'layer', 'capture']) {
    const b = lockPage();
    const { draws } = traceFirstUse(b);
    const glyph = makeInst(1);
    b.H.present(glyph, 1, 1, 1, 1);
    b.requests[0].grant();
    assert.ok(b.runNextRaf());
    assert.equal(draws[0].discard, true);
    const id = draws[0].program;
    assert.ok(b.runNextRaf());
    const raster = b.requests[1];
    assert.equal(raster.options.signal.aborted, false);
    if (path === 'replace') {
      b.H.present(makeInst(10), 1, 1, 1, 1);
      b.requests[2].grant();
      assert.ok(b.runNextRaf());
      assert.notEqual(draws[1].program, id);
      b.H.present(glyph, 1, 1, 1, 1);
      b.requests[3].grant();
      assert.ok(b.runNextRaf());
      assert.equal(draws[2].program, id);
      assert.deepEqual(draws[2].vp, [1, 1]);
      assert.ok(b.runNextRaf());
    } else if (path === 'layer') {
      assert.equal(b.H.layerRender(1, 192, 192, 2, glyph, 1), 1);
      assert.equal(draws[1].program, id);
      assert.deepEqual(draws[1].vp, [96, 96]);
      assert.ok(b.runNextRaf());
    } else {
      b.win.navigator.webdriver = true;
      b.H.present(glyph, 1, 1, 1, 1);
    }
    assert.ok(raster.options.signal.aborted, path);
    assert.equal(raster.grant(), undefined);
    assert.equal(b.H.isShaderWaiting(), false);
    assert.equal(draws.at(-1).program, id);
    assert.deepEqual(draws.at(-1).vp, [200, 150]);
    assert.equal(draws.filter(d => d.discard).length, 1);
    assert.deepEqual(b.gl.oneKinds(), path === 'replace' ? [1, 10] : [1]);
    assert.equal(b.gl.ops.filter(([op, p, key]) => op === 'getProgramParameter' && p === id && key === 0x8b82).length, 1);
    assert.equal(b.gl.count('deleteShader'), b.gl.deletedShaders.size);
    assert.deepEqual(b.gl.createdSyncs, b.gl.deletedSyncs);
  }
});

test('queued and granted turns end on suspension, context loss and frames without private work', async () => {
  for (const phase of ['queued', 'granted']) {
    for (const exit of ['hide', 'freeze', 'cache', 'close', 'lost', 'lost at present', 'lost at poll', 'fallback', 'empty']) {
      const b = lockPage();
      const doc = b.win.document;
      b.H.present(makeInst(10), 1, 1, 1, 1);
      const req = b.requests[0];
      let released = false;
      if (phase === 'granted') req.grant().then(() => { released = true; });
      if (exit === 'hide') {
        doc.hidden = true;
        doc.dispatch('visibilitychange');
      } else if (exit === 'freeze') doc.dispatch('freeze');
      else if (exit === 'cache' || exit === 'close') b.win.dispatch('pagehide', { persisted: exit === 'cache' });
      else if (exit === 'fallback') b.H.present(makeInst(17), 1, 1, 1, 1);
      else if (exit === 'empty') b.H.present(new Float32Array(), 0, 1, 1, 1);
      else {
        b.gl.setLost(true);
        if (exit === 'lost') b.canvas.dispatch('webglcontextlost', { preventDefault() {} });
        if (exit === 'lost at present') b.H.present(makeInst(10), 1, 1, 1, 1);
        if (exit === 'lost at poll') assert.ok(b.runNextRaf());
      }
      assert.equal(b.pendingTasks().filter(t => t.delay === 5000).length, 0, exit);
      if (phase === 'queued') {
        assert.equal(req.options.signal.aborted, true, exit);
        assert.equal(req.grant(), undefined, exit);
      } else {
        await Promise.resolve();
        assert.ok(released, exit);
      }
      assert.equal(b.gl.count('drawArraysInstanced'), exit === 'fallback' ? 1 : 0, exit);
    }
  }
});

test('a late rejection after freeze cannot disable the replacement turn', async () => {
  const b = lockPage();
  b.H.present(makeInst(10), 1, 1, 1, 1);
  const old = b.requests[0];
  b.win.document.dispatch('freeze');
  b.H.present(makeInst(3), 1, 1, 1, 1);
  assert.equal(b.runNextRaf(), false);
  b.win.document.dispatch('resume');
  assert.ok(b.runNextRaf());
  old.reject(new Error('cancelled'));
  await flushMicrotasks();
  b.H.present(makeInst(3), 1, 1, 1, 1);
  assert.equal(b.gl.count('drawArraysInstanced'), 0);
  assert.equal(b.requests.length, 2);
  assert.equal(b.requests[1].options.signal.aborted, false);
  b.requests[1].grant();
  b.H.present(makeInst(3), 1, 1, 1, 1);
  b.H.present(makeInst(3), 1, 1, 1, 1);
  assert.deepEqual(kindDraws(b.gl), [['3', 1], ['3', 1]]);
  assert.equal(b.H.isShaderWaiting(), false);
});

test('Web Locks failures and missing frames fall back once per context', async () => {
  for (const fault of ['throw', 'reject', 'queued', 'granted', 'fenced', 'uncancellable']) {
    const b = lockPage();
    const { instances, uploads } = traceFirstUse(b);
    const frame = frameOf(makeInst(10), makeInst(3));
    const present = () => b.H.present(frame, 2, 1, 1, 1);
    let thrown = 0, released = false;
    if (fault === 'throw') b.win.navigator.locks.request = () => { thrown++; throw new Error('denied'); };
    if (fault === 'uncancellable') b.win.AbortController = undefined;
    present();
    const req = b.requests[0];
    if (fault === 'reject') {
      req.reject(new Error('denied'));
      await flushMicrotasks();
    } else if (fault === 'uncancellable') {
      b.win.document.dispatch('freeze');
      b.win.document.dispatch('resume');
      assert.equal(req.grant(), undefined);
    } else if (fault !== 'throw') {
      if (fault !== 'queued') req.grant().then(() => { released = true; });
      if (fault === 'fenced') assert.ok(b.runNextRaf());
      // No more rAFs: both the queue and the held lock have a deadline.
      assert.equal(b.runNextTask().delay, 5000);
      await Promise.resolve();
      if (fault === 'queued') {
        assert.equal(req.options.signal.aborted, true);
        assert.equal(req.grant(), undefined);
      } else assert.ok(released, fault);
    }
    for (let i = 0; i < 3 && b.H.isShaderWaiting(); i++) present();
    assert.equal(b.H.isShaderWaiting(), false, fault);
    assert.equal(b.pendingTasks().length, 0);
    assert.equal(b.requests.length + thrown, 1);
    assert.deepEqual(instances.map(([, inst]) => inst[5]), [10, 3]);
    assert.equal(uploads.length, 1);
    assert.deepEqual(b.gl.createdSyncs, b.gl.deletedSyncs);
  }
});

test('a failed vertex draw restores rasterization and a failed link still throws, both releasing the turn', async () => {
  for (const fault of ['draw', 'link', 'fence']) {
    const b = lockPage({ failLink: src => fault === 'link' && src.includes('#define ONE_KIND 1\n') });
    const { draws, state, uploads } = traceFirstUse(b);
    const g = b.gl.gl;
    b.H.present(makeInst(1), 1, 1, 1, 1);
    let released = false, attempted = false;
    b.requests[0].grant().then(() => { released = true; });
    if (fault === 'link') {
      assert.throws(() => b.runNextRaf(), /FS: shader-log-\d+\nprog-log-/);
      assert.equal(draws.length, 0);
    } else {
      if (fault === 'draw') {
        const draw = g.drawArraysInstanced;
        g.drawArraysInstanced = () => {
          attempted = state.discard;
          g.drawArraysInstanced = draw;
          throw new Error('draw failed');
        };
      } else g.fenceSync = () => null;
      assert.ok(b.runNextRaf());
      if (fault === 'draw') assert.ok(attempted);
      assert.equal(state.discard, false);
      assert.equal(draws.at(-1).discard, false);
      assert.deepEqual(draws.at(-1).vp, [200, 150]);
      assert.equal(uploads.length, 1);
      assert.equal(b.H.isShaderWaiting(), false);
    }
    await Promise.resolve();
    assert.ok(released, fault);
    assert.deepEqual(b.gl.oneKinds(), [1]);
    assert.equal(b.gl.count('deleteShader'), b.gl.deletedShaders.size);
    assert.deepEqual(b.gl.createdSyncs, b.gl.deletedSyncs);
    assert.equal(b.pendingTasks().length, 0);
  }
});

test('first use isolates the draw target, instance buffer, samplers and frame uniforms', () => {
  const b = softwareBrowser();
  const { draws, uploads, instances, state } = traceFirstUse(b);
  const frame = makeInst(7, 8);
  b.H.present(frame, 1, 1, 1, 1);
  assert.deepEqual(kindDraws(b.gl), [['7:round', 1]]);
  assert.equal(uploads.length, 0);
  assert.equal(instances[0][1][5], 7);
  assert.ok(draws[0].fb);
  assert.equal(draws[0].feedback, false);
  assert.deepEqual(draws[0].viewport, [1, 1]);
  assert.deepEqual(draws[0].vp, [1, 1]);
  assert.equal(state.fb, null);
  assert.equal(draws[0].inst, instances[0][0], 'drawn from the one instance written for it');
  assert.equal(b.gl.count('deleteFramebuffer'), 1);
  assert.equal(b.gl.count('deleteTexture'), 1);
  assert.ok(b.runNextRaf());
  assert.equal(uploads.length, 1);
  assert.notEqual(uploads[0][0], instances[0][0], 'the frame in a texture of its own');
  assert.deepEqual(Array.from(uploads[0][1].subarray(0, INST)), Array.from(frame));
  assert.equal(draws[1].inst, uploads[0][0]);
  assert.equal(draws[1].vao, draws[0].vao);
  assert.ok(draws[1].fb && draws[1].fb !== draws[0].fb);
  assert.deepEqual(draws[1].viewport, [b.canvas.width, b.canvas.height]);
  assert.deepEqual(draws[1].vp, [200, 150]);
  for (const op of ['readPixels', 'finish', 'clientWaitSync']) assert.equal(b.gl.count(op), 0);
  b.H.renderDirty(0, 0, 0, 0);
  b.H.present(frame, 1, 1, 1, 1);
  assert.equal(uploads.length, 1, 'the new baseline admits an unchanged frame');
});

test('a cold draw keeps whole and partial draws on RGBA8 across resize and trim', () => {
  for (const reset of ['resize', 'trim']) {
    const b = softwareBrowser();
    const { draws } = traceFirstUse(b);
    const present = () => b.H.present(makeInst(10), 1, 1, 1, 1);
    present();
    assert.ok(b.runNextRaf());
    const target = draws[1].fb;
    assert.ok(target && target !== draws[0].fb);
    const allocations = b.gl.count('texStorage2D');
    present();
    assert.equal(draws[2].fb, target, 'no second first use on the default target');
    assert.equal(b.gl.count('blitFramebuffer'), 2);
    assert.equal(b.gl.count('scissor'), 0);
    b.H.renderDirty(10, 10, 5, 4);
    present();
    assert.equal(draws[3].fb, target);
    assert.equal(b.gl.count('blitFramebuffer'), 3);
    assert.deepEqual(b.gl.ops.find(([op]) => op === 'scissor').slice(1), [19, b.canvas.height - 29, 12, 10]);
    const scissors = b.gl.count('scissor');
    if (reset === 'resize') b.canvas.width++;
    else {
      const doc = b.win.document;
      doc.hidden = true;
      doc.dispatch('visibilitychange');
      assert.ok(b.gl.ops.some(([op, fb]) => op === 'deleteFramebuffer' && fb === target));
      doc.hidden = false;
      doc.dispatch('visibilitychange');
    }
    present();
    const rebuilt = draws[4].fb;
    assert.ok(rebuilt && rebuilt !== target, reset);
    assert.equal(b.gl.ops.filter(([op, fb]) => op === 'deleteFramebuffer' && fb === target).length, 1);
    const { width, height } = b.canvas;
    assert.deepEqual(b.gl.ops.filter(([op]) => op === 'texStorage2D').at(-1).slice(3), [b.gl.gl.RGBA8, width, height]);
    assert.deepEqual(draws[4].viewport, [width, height]);
    present(); // No dirty report also means a whole frame, even with a valid baseline.
    assert.equal(draws[5].fb, rebuilt);
    assert.equal(b.gl.count('scissor'), scissors);
    b.H.renderDirty(10, 10, 5, 4);
    present();
    assert.equal(draws[6].fb, rebuilt);
    assert.equal(b.gl.count('scissor'), 2 * scissors);
    assert.deepEqual(b.gl.ops.filter(([op]) => op === 'scissor').at(-1).slice(1), [19, height - 29, 12, 10]);
    assert.equal(b.gl.count('blitFramebuffer'), 6);
    assert.equal(b.gl.count('texStorage2D'), allocations + 1);
    assert.equal(b.gl.count('fenceSync'), 2);
  }
});

test('a trimmed canvas is rebuilt only by a visible frame, after the page returns', () => {
  const b = softwareBrowser();
  const { draws } = traceFirstUse(b);
  const present = () => b.H.present(makeInst(10), 1, 1, 1, 1);
  present();
  assert.ok(b.runNextRaf());
  const allocations = b.gl.count('texStorage2D');
  const doc = b.win.document;
  doc.hidden = true;
  doc.dispatch('visibilitychange');
  b.win.dispatch('pagehide', { persisted: true });
  present();
  doc.hidden = false;
  doc.dispatch('visibilitychange');
  assert.equal(b.runNextRaf(), false);
  assert.equal(draws.length, 2);
  b.win.dispatch('pageshow');
  assert.equal(b.gl.count('texStorage2D'), allocations);
  assert.ok(b.runNextRaf());
  assert.ok(draws[2].fb && draws[2].fb !== draws[1].fb);
  assert.equal(b.gl.count('texStorage2D'), allocations + 1);
  b.canvas.height = 0;
  present();
  assert.equal(draws.at(-1).fb, null);
  assert.equal(b.gl.count('texStorage2D'), allocations + 1);
  b.canvas.height = 360;
  present();
  assert.ok(draws.at(-1).fb);
  assert.equal(b.gl.count('texStorage2D'), allocations + 2);
});

test('a failed canvas rebuild falls back once per size and retries at the next size', () => {
  for (const fault of ['texture', 'framebuffer', 'storage', 'incomplete']) {
    const b = softwareBrowser();
    const { draws } = traceFirstUse(b);
    const present = () => b.H.present(makeInst(10), 1, 1, 1, 1);
    present();
    assert.ok(b.runNextRaf());
    const g = b.gl.gl;
    const create = g.createTexture;
    let attempts = 0;
    g.createTexture = () => {
      attempts++;
      return attempts === 1 && fault === 'texture' ? null : create();
    };
    const framebuffer = g.createFramebuffer, storage = g.texStorage2D;
    if (fault === 'framebuffer') g.createFramebuffer = () => attempts === 1 ? null : framebuffer();
    if (fault === 'storage') g.texStorage2D = (...args) => {
      if (attempts === 1) throw new Error('out of memory');
      storage(...args);
    };
    if (fault === 'incomplete') g.checkFramebufferStatus = () =>
      attempts === 1 ? g.FRAMEBUFFER_UNSUPPORTED : g.FRAMEBUFFER_COMPLETE;
    b.canvas.width++;
    present();
    present();
    b.H.renderDirty(10, 10, 5, 4);
    present();
    assert.equal(attempts, 1, fault);
    assert.deepEqual(draws.slice(2).map(d => d.fb), [null, null, null]);
    assert.equal(b.gl.count('blitFramebuffer'), 1);
    assert.equal(b.gl.count('deleteTexture'), fault === 'texture' ? 2 : 3);
    assert.equal(b.gl.count('deleteFramebuffer'), fault === 'incomplete' ? 3 : 2);
    b.canvas.height++;
    present();
    assert.equal(attempts, 2);
    assert.ok(draws.at(-1).fb);
    assert.equal(b.gl.count('blitFramebuffer'), 2);
  }
});

test('SwiftShader reuses the scan while polling both fences of each program', () => {
  let readyThrough = 0, scans = 0, first = 0;
  const b = softwareBrowser({ syncStatus: sy => sy.id <= readyThrough });
  const { uploads, draws } = traceFirstUse(b);
  // A distinct value rounding to kind 10 identifies visits to this instance.
  b.win.Math = Object.create(Math);
  b.win.Math.round = x => { if (x === 10.125) scans++; return Math.round(x); };
  const full = makeInst(2);
  full[44] = -1;
  const frame = frameOf(makeInst(10.125), makeInst(7, 8), makeInst(2), makeInst(3), makeInst(4), full);
  b.H.setOnFirstPresented(() => first++);
  b.H.present(frame, 6, 1, 1, 1);
  const kinds = [10, 7, 2, 3, 4];
  assert.equal(scans, 2, 'one UV pass and one program scan');
  for (let i = 0; i < kinds.length; i++) {
    assert.deepEqual(b.gl.oneKinds(), kinds.slice(0, i + 1));
    assert.equal(draws.length, i);
    assert.equal(b.gl.count('fenceSync'), i * 2 + 1);
    const links = b.gl.count('linkProgram');
    for (let i = 0; i < 3; i++) assert.ok(b.runNextRaf());
    assert.equal(b.gl.count('linkProgram'), links);
    readyThrough = Math.max(...b.gl.createdSyncs);
    assert.ok(b.runNextRaf());
    assert.ok(b.runNextRaf());
    assert.equal(draws.length, i + 1);
    assert.equal(b.gl.count('linkProgram'), links);
    assert.equal(scans, 2, 'polls and first draws reuse the scan');
    assert.equal(first, 0);
    assert.equal(uploads.length, 0);
    readyThrough = Math.max(...b.gl.createdSyncs);
    if (i + 1 < kinds.length) assert.ok(b.runNextRaf());
  }
  assert.deepEqual(kindDraws(b.gl).map(([k]) => k), ['10', '7:round', '2', '3', '4']);
  assert.ok(b.runNextRaf());
  assert.equal(first, 1);
  assert.equal(uploads.length, 1);
  assert.equal(b.gl.count('fenceSync'), 10);
  assert.deepEqual(b.gl.createdSyncs, b.gl.deletedSyncs);
  assert.equal(b.H.isShaderWaiting(), false);
  assert.equal(b.runNextRaf(), false);
});

test('SwiftShader replacement frames cannot build up links behind an outstanding program', () => {
  let ready = false;
  const b = softwareBrowser({ syncStatus: () => ready });
  const { uploads, instances } = traceFirstUse(b);
  b.H.present(frameOf(makeInst(10), makeInst(7, 8), makeInst(4)), 3, 1, 1, 1);
  for (let i = 0; i < 8; i++) b.H.present(frameOf(makeInst(5), makeInst(1)), 2, 1, 1, 1);
  const latest = frameOf(makeInst(10), makeInst(3), makeInst(2));
  b.H.present(latest, 3, 1, 1, 1);
  assert.deepEqual(b.gl.oneKinds(), [10]);
  assert.equal(b.gl.count('fenceSync'), 1);
  assert.equal(b.mainRafs.length, 1);
  assert.ok(b.runNextRaf());
  assert.deepEqual(b.gl.oneKinds(), [10]);
  ready = true;
  assert.ok(b.runNextRaf());
  assert.deepEqual(b.gl.oneKinds(), [10], 'the signaled link still needs its first draw');
  assert.deepEqual(instances.map(([, data]) => data[5]), [10]);
  assert.equal(uploads.length, 0);
  for (let i = 0; i < 3; i++) assert.ok(b.runNextRaf());
  assert.deepEqual(b.gl.oneKinds(), [10, 3, 2]);
  assert.deepEqual(instances.map(([, data]) => data[5]), [10, 3, 2]);
  assert.equal(uploads.length, 1);
  assert.deepEqual(Array.from(uploads[0][1].subarray(0, latest.length)), Array.from(latest));
  assert.equal(b.H.isShaderWaiting(), false);
});

test('a signaled link skipped by an intervening frame still gets a turn of its own', () => {
  let ready = false, first = 0;
  const b = softwareBrowser({ syncStatus: () => ready });
  const { uploads, instances } = traceFirstUse(b);
  b.H.setOnFirstPresented(() => first++);
  b.H.present(makeInst(10), 1, 1, 1, 1);
  b.H.present(makeInst(3), 1, 1, 1, 1);
  ready = true;
  assert.ok(b.runNextRaf());
  assert.deepEqual(b.gl.oneKinds(), [10, 3]);
  const frame = frameOf(makeInst(10), makeInst(2));
  b.H.present(frame, 2, 1, 1, 1);
  assert.deepEqual(b.gl.oneKinds(), [10, 3], 'no new link alongside the unadopted program');
  assert.deepEqual(instances.map(([, data]) => data[5]), [3, 10]);
  assert.equal(first, 0);
  assert.ok(b.runNextRaf());
  assert.deepEqual(b.gl.oneKinds(), [10, 3, 2]);
  assert.equal(uploads.length, 0);
  assert.ok(b.runNextRaf());
  assert.equal(first, 1);
  assert.equal(uploads.length, 1);
  assert.equal(b.runNextRaf(), false);
  assert.deepEqual(b.gl.createdSyncs, b.gl.deletedSyncs);
});

test('only kind and post links consume the software budget, even with adaptive ink and veil', () => {
  for (const software of [true, false]) {
    const b = softwareBrowser({ syncStatus: () => false });
    if (!software) b.H.renderInfo = () => 'ANGLE (Metal)';
    const before = b.gl.count('linkProgram');
    const glass = makeInst(5, 0, -1);
    glass[7] = 10;
    const dark = makeInst(6, 0, -2);
    dark[7] = 10;
    dark.fill(0.1, 8, 11);
    dark[11] = 0.5;
    dark[14] = -1;
    const word = makeInst(7, -(40 * 4096 + 12));
    word[6] = 42;
    b.H.present(frameOf(glass, dark, word, makeInst(10)), 4, 1, 1, 1);
    assert.deepEqual(b.gl.postModes(), software ? [1] : [8, 1, 2]);
    assert.deepEqual(b.gl.oneKinds(), software ? [] : [5, 20, 7, 10]);
    assert.equal(b.gl.count('linkProgram') - before, software ? 4 : 10);
    assert.equal(b.gl.count('fenceSync'), 1);
    assert.equal(b.gl.count('drawArraysInstanced'), 0);
  }
});

test('a link fence alone never creates a first-draw baseline for a replacement', () => {
  let ready = false;
  const b = softwareBrowser({ syncStatus: () => ready });
  const { draws } = traceFirstUse(b);
  b.H.present(frameOf(makeInst(10), makeInst(7, 8), makeInst(3)), 3, 1, 1, 1);
  b.H.present(makeInst(17), 1, 1, 1, 1);
  ready = true;
  assert.ok(b.runNextRaf());
  assert.deepEqual(b.gl.oneKinds(), [10, -1]);
  assert.equal(draws.length, 1);
  assert.equal(draws[0].fb, null);
  assert.equal(b.gl.count('blitFramebuffer'), 0);
  assert.deepEqual(b.gl.createdSyncs, b.gl.deletedSyncs);
});

test('the all-kinds program yields to later links without a private draw', () => {
  const b = softwareBrowser();
  const { instances, uploads } = traceFirstUse(b);
  b.H.present(frameOf(makeInst(17), makeInst(10)), 2, 1, 1, 1);
  assert.deepEqual(b.gl.oneKinds(), [-1]);
  assert.equal(instances.length, 0);
  assert.ok(b.runNextRaf());
  assert.deepEqual(b.gl.oneKinds(), [-1, 10]);
  assert.deepEqual(instances.map(([, data]) => data[5]), [10]);
  assert.equal(uploads.length, 0);
  assert.ok(b.runNextRaf());
  assert.equal(uploads.length, 1);
  assert.equal(b.H.isShaderWaiting(), false);
  assert.deepEqual(b.gl.createdSyncs, b.gl.deletedSyncs);
});

test('a failed fence or switching to synchronous drawing drains all remaining links', () => {
  const frame = frameOf(makeInst(10), makeInst(7, 8), makeInst(3), makeInst(2), makeInst(11, 8));
  for (const fault of ['status', 'null', 'no rAF', 'driver']) {
    const b = softwareBrowser({ syncStatus: () => false });
    const { uploads, instances } = traceFirstUse(b);
    if (fault === 'null') b.gl.gl.fenceSync = () => null;
    b.H.present(frame, 5, 1, 1, 1);
    if (fault !== 'null') {
      assert.deepEqual(b.gl.oneKinds(), [10]);
      if (fault === 'status') b.gl.gl.getSyncParameter = () => { throw new Error('invalid sync'); };
      // H.run's decoder probe requests the initial app frame in a microtask.
      const raf = b.win.requestAnimationFrame;
      if (fault === 'no rAF') b.win.requestAnimationFrame = undefined;
      if (fault === 'driver') b.win.navigator.webdriver = true;
      try {
        assert.ok(b.runNextRaf());
      } finally {
        b.win.requestAnimationFrame = raf;
      }
    }
    assert.deepEqual(b.gl.oneKinds(), [10, 7, 3, 2, 11], fault);
    assert.equal(instances.length, 0);
    assert.equal(uploads.length, 1);
    assert.equal(b.H.isShaderWaiting(), false);
    assert.equal(b.runNextRaf(), false);
    assert.equal(b.gl.createdSyncs.size, fault === 'null' ? 0 : 1);
    if (fault === 'driver' || fault === 'no rAF') b.win.dispatch('pagehide', { persisted: false });
    assert.deepEqual(b.gl.createdSyncs, b.gl.deletedSyncs);
  }
  const b = softwareBrowser({ failLink: src => src.includes('#define ONE_KIND 3\n') });
  b.H.present(frame, 5, 1, 1, 1);
  assert.ok(b.runNextRaf());
  assert.throws(() => b.runNextRaf(), /FS: shader-log-\d+\nprog-log-/);
  assert.deepEqual(b.gl.oneKinds(), [10, 7, 3]);
  assert.equal(b.gl.count('blitFramebuffer'), 0);
});

test('a first-draw failure drains later links immediately unless the context was lost', () => {
  for (const fault of ['framebuffer', 'draw', 'lost']) {
    const b = softwareBrowser();
    const { uploads } = traceFirstUse(b);
    const g = b.gl.gl;
    const draw = g.drawArraysInstanced;
    if (fault === 'framebuffer') g.createFramebuffer = () => null;
    else g.drawArraysInstanced = () => {
      g.drawArraysInstanced = draw;
      if (fault === 'lost') b.gl.setLost(true);
      else throw new Error('draw failed');
    };
    let first = 0;
    b.H.setOnFirstPresented(() => first++);
    b.H.present(frameOf(makeInst(10), makeInst(7, 8), makeInst(3)), 3, 1, 1, 1);
    const lost = fault === 'lost';
    assert.deepEqual(b.gl.oneKinds(), lost ? [10] : [10, 7, 3]);
    assert.equal(first, lost ? 0 : 1);
    assert.equal(uploads.length, first);
    assert.equal(b.runNextRaf(), false);
    assert.deepEqual(b.gl.createdSyncs, b.gl.deletedSyncs);
  }
});

test('a synchronous layer can adopt queued kinds without changing the main link limit', () => {
  let ready = false;
  const b = softwareBrowser({ syncStatus: () => ready });
  const frame = frameOf(makeInst(10), makeInst(7, 8), makeInst(3), makeInst(2), makeInst(11, 8));
  b.H.present(frame, 5, 1, 1, 1);
  assert.deepEqual(b.gl.oneKinds(), [10]);
  assert.equal(b.H.layerRender(1, 192, 192, 1, frame.subarray(2 * INST), 3), 1);
  assert.deepEqual(b.gl.oneKinds(), [10, 3, 2, 11]);
  assert.equal(b.gl.count('fenceSync'), 1);
  ready = true;
  for (let i = 0; i < 3; i++) assert.ok(b.runNextRaf());
  assert.equal(b.H.isShaderWaiting(), false);
  assert.deepEqual(b.gl.oneKinds(), [10, 3, 2, 11, 7]);
  assert.equal(b.gl.count('fenceSync'), 4);
  assert.deepEqual(b.gl.createdSyncs, b.gl.deletedSyncs);
});

test('hidden pages pause links and a restored context discards the old requests', () => {
  let ready = false;
  const b = softwareBrowser({ syncStatus: () => ready });
  const frame = frameOf(makeInst(10), makeInst(7, 8), makeInst(3), makeInst(2), makeInst(11, 8));
  b.H.present(frame, 5, 1, 1, 1);
  const doc = b.win.document;
  doc.hidden = true;
  doc.dispatch('visibilitychange');
  ready = true;
  assert.equal(b.runNextRaf(), false);
  assert.deepEqual(b.gl.oneKinds(), [10]);
  doc.hidden = false;
  doc.dispatch('visibilitychange');
  assert.ok(b.runNextRaf());
  assert.deepEqual(b.gl.oneKinds(), [10]);
  assert.ok(b.runNextRaf());
  assert.deepEqual(b.gl.oneKinds(), [10, 7]);
  const stale = b.mainRafs.at(-1);
  b.gl.setLost(true);
  b.canvas.dispatch('webglcontextlost', { preventDefault() {} });
  b.gl.setLost(false);
  b.canvas.dispatch('webglcontextrestored');
  b.H.present(makeInst(10), 1, 1, 1, 1);
  stale.fn();
  assert.equal(b.H.isShaderWaiting(), true);
  assert.ok(b.runNextRaf());
  assert.deepEqual(b.gl.oneKinds(), [10, 7, 10]);
  assert.equal(b.H.isShaderWaiting(), false);
  assert.deepEqual(b.gl.createdSyncs, b.gl.deletedSyncs);
});

test('SwiftShader first draws the requested post modes, then each liquid slot as physical kind 6', () => {
  const b = softwareBrowser();
  const { draws, instances, uploads } = traceFirstUse(b);
  const regular = makeInst(6, 0, -1);
  regular[7] = 10;
  const clear = makeInst(6, 0, -2);
  clear[11] = 0;
  const tail = makeInst(6, -1, -3);
  b.H.present(frameOf(regular, clear, tail), 3, 1, 1, 1);
  for (let i = 1; i <= 8; i++) {
    assert.deepEqual(b.gl.postModes(), [1, 2].slice(0, i));
    assert.deepEqual(b.gl.oneKinds(), [20, 21, 13].slice(0, Math.max(0, Math.ceil((i - 2) / 2))));
    assert.equal(draws.length, i);
    assert.equal(uploads.length, 0);
    assert.equal(draws.at(-1).op, i <= 2 ? 'drawArrays' : 'drawArraysInstanced');
    assert.ok(draws.at(-1).fb && !draws.at(-1).feedback);
    assert.equal(b.gl.count('deleteFramebuffer'), i);
    assert.equal(b.gl.count('deleteTexture'), i);
    assert.equal(draws.at(-1).discard, i > 2 && i % 2 === 1);
    if (i < 8) assert.ok(b.runNextRaf());
  }
  assert.deepEqual(instances.map(([, inst]) => inst[5]), [6, 6, 6, 6, 6, 6]);
  assert.deepEqual(kindDraws(b.gl), [
    ['20:plain', 1], ['20:plain', 1], ['21', 1], ['21', 1], ['13', 1], ['13', 1],
  ]);
  assert.deepEqual(compactKinds(b.gl), [20, 21, 13]);
  const { RGBA8, RGB10_A2 } = b.gl.gl;
  const formats = b.gl.ops.filter(([op]) => op === 'texStorage2D').map(op => op.slice(3));
  assert.deepEqual(formats, [RGB10_A2, RGB10_A2, RGBA8, RGBA8, RGBA8, RGBA8, RGBA8, RGBA8].map(f => [f, 1, 1]));
  assert.ok(b.runNextRaf());
  assert.equal(uploads.length, 1);
  assert.equal(b.H.isShaderWaiting(), false);
  assert.deepEqual(b.gl.createdSyncs, b.gl.deletedSyncs);
});

test('replacement frames wait behind one draw, then only the latest frame starts new work', () => {
  let ready = true;
  const b = softwareBrowser({ syncStatus: () => ready });
  const { uploads, instances } = traceFirstUse(b);
  b.H.present(frameOf(makeInst(10), makeInst(7, 8)), 2, 1, 1, 1);
  ready = false;
  b.H.present(makeInst(2), 1, 1, 1, 1);
  b.H.present(makeInst(1), 1, 1, 1, 1);
  assert.deepEqual(b.gl.oneKinds(), [10]);
  assert.equal(b.mainRafs.length, 1);
  ready = true;
  assert.ok(b.runNextRaf());
  assert.deepEqual(b.gl.oneKinds(), [10, 1]);
  assert.deepEqual(instances.map(([, a]) => a[5]), [10, 1]);
  assert.ok(b.runNextRaf());
  assert.equal(uploads.length, 0);
  assert.deepEqual(instances.map(([, a]) => a[5]), [10, 1, 1]);
  assert.ok(b.runNextRaf());
  assert.equal(uploads.length, 1);
  assert.equal(uploads[0][1][5], 1);
  assert.deepEqual(kindDraws(b.gl), [['10', 1], ['1:plain', 1], ['1:plain', 1], ['1:plain', 1]]);
  assert.equal(b.H.isShaderWaiting(), false);
});

test('trim frees the full-size surface during a wait but keeps the assigned bare-ink rows', () => {
  const b = softwareBrowser();
  const { uploads, draws } = traceFirstUse(b);
  b.H.present(makeInst(10), 1, 1, 1, 1);
  assert.ok(b.runNextRaf());
  const target = draws.at(-1).fb;
  const word = makeInst(7, -(40 * 4096 + 12));
  word[6] = 42;
  b.H.present(word, 1, 1, 1, 1);
  assert.equal(b.H.isShaderWaiting(), true);
  const deleted = b.gl.count('deleteTexture');
  const doc = b.win.document;
  doc.hidden = true;
  doc.dispatch('visibilitychange');
  assert.ok(b.gl.ops.some(([op, fb]) => op === 'deleteFramebuffer' && fb === target));
  assert.equal(b.gl.count('deleteTexture'), deleted + 1);
  doc.hidden = false;
  doc.dispatch('visibilitychange');
  assert.ok(b.runNextRaf());
  assert.equal(uploads.at(-1)[1][6], -1);
  assert.equal(b.gl.ops.filter(([op, , , , w, h]) => op === 'texStorage2D' && w === 32 && h === 1).length, 2);
  assert.equal(b.H.isShaderWaiting(), false);
});

test('hidden pages suspend the current wait and preserve a large pending frame across trimming', () => {
  const b = softwareBrowser();
  const { uploads } = traceFirstUse(b);
  const doc = b.win.document;
  const n = 8200;
  const frame = new Float32Array(n * INST);
  const line = makeInst(10);
  for (let i = 0; i < n; i++) frame.set(line, i * INST);
  frame[(n - 1) * INST] = 71;
  b.H.present(frame, n, 1, 1, 1);
  const stale = b.mainRafs.at(-1);
  doc.hidden = true;
  doc.dispatch('visibilitychange');
  stale.fn();
  assert.equal(b.runNextRaf(), false);
  assert.equal(uploads.length, 0);
  doc.hidden = false;
  doc.dispatch('visibilitychange');
  assert.ok(b.runNextRaf());
  assert.equal(uploads.length, 1);
  assert.equal(uploads[0][1].length, (n + 1) * INST);
  assert.equal(uploads[0][1][(n - 1) * INST], 71);
  b.win.dispatch('pagehide', { persisted: true });
  b.H.present(makeInst(2), 1, 1, 1, 1);
  b.H.present(makeInst(1), 1, 1, 1, 1);
  assert.deepEqual(b.gl.oneKinds(), [10]);
  assert.equal(b.runNextRaf(), false);
  b.win.dispatch('pageshow');
  assert.ok(b.runNextRaf());
  assert.deepEqual(b.gl.oneKinds(), [10, 1]);
  const closing = b.mainRafs.at(-1);
  b.win.dispatch('pagehide', { persisted: false });
  closing.fn();
  assert.equal(b.runNextRaf(), false);
  assert.deepEqual(b.gl.createdSyncs, b.gl.deletedSyncs);
  assert.equal(uploads.length, 1);
});

test('renderer detection is per main context and a stale wait cannot consume its replacement', () => {
  const b = softwareBrowser();
  let queries = 0, first = 0;
  b.H.renderInfo = () => { queries++; return 'SwiftShader'; };
  b.H.setOnFirstPresented(() => first++);
  b.H.present(makeInst(10), 1, 1, 1, 1);
  const stale = b.mainRafs.at(-1);
  b.gl.setLost(true);
  b.canvas.dispatch('webglcontextlost', { preventDefault() {} });
  assert.deepEqual(b.gl.createdSyncs, b.gl.deletedSyncs);
  b.gl.setLost(false);
  b.canvas.dispatch('webglcontextrestored');
  b.H.present(makeInst(10), 1, 1, 1, 1);
  stale.fn();
  assert.equal(b.H.isShaderWaiting(), true);
  assert.equal(first, 0);
  assert.ok(b.runNextRaf());
  assert.equal(first, 1);
  b.H.present(makeInst(7, 8), 1, 1, 1, 1);
  assert.ok(b.runNextRaf());
  assert.equal(queries, 2);
  assert.deepEqual(b.gl.createdSyncs, b.gl.deletedSyncs);
});

test('missing, throwing or invalid fences fall back without retrying first draws', () => {
  for (const phase of ['link', 'draw']) {
    for (const fault of ['null', 'throw', 'flush', 'invalid status', 'status throws']) {
      const b = softwareBrowser();
      const g = b.gl.gl;
      const fence = g.fenceSync, flush = g.flush, status = g.getSyncParameter;
      let count = 0, first = 0;
      const fail = () => count === (phase === 'link' ? 1 : 2);
      g.fenceSync = (...args) => {
        count++;
        if (fail() && fault === 'null') return null;
        if (fail() && fault === 'throw') throw new Error('sync unavailable');
        return fence(...args);
      };
      g.flush = () => {
        if (fail() && fault === 'flush') throw new Error('flush failed');
        flush();
      };
      g.getSyncParameter = (...args) => {
        if (fail() && fault === 'invalid status') return null;
        if (fail() && fault === 'status throws') throw new Error('sync lost');
        return status(...args);
      };
      b.H.setOnFirstPresented(() => first++);
      b.H.present(frameOf(makeInst(10), makeInst(7, 8)), 2, 1, 1, 1);
      if (b.H.isShaderWaiting()) assert.ok(b.runNextRaf());
      assert.equal(first, 1, phase + ' ' + fault);
      assert.equal(b.gl.count('drawArraysInstanced'), phase === 'link' ? 2 : 3);
      b.H.present(makeInst(1), 1, 1, 1, 1);
      assert.equal(b.H.isShaderWaiting(), false);
      assert.deepEqual(b.gl.createdSyncs, b.gl.deletedSyncs);
    }
  }
});

for (const phase of ['link', 'first draw']) {
  test('an overdue ' + phase + ' advances one fence per frame while signals stay absent', () => {
    const nowRef = { now: 0 };
    const b = softwareBrowser({ nowRef, syncStatus: () => phase === 'first draw' && b.gl.createdSyncs.size === 1 });
    const { uploads, instances } = traceFirstUse(b);
    const kinds = [10, 7, 3, 2, 11];
    const frame = frameOf(...kinds.map(k => makeInst(k, k === 7 || k === 11 ? 8 : 0)));
    let first = 0;
    b.H.setOnFirstPresented(() => first++);
    b.H.present(frame, kinds.length, 1, 1, 1);
    nowRef.now = 4999;
    assert.ok(b.runNextRaf());
    assert.deepEqual(b.gl.oneKinds(), [10]);
    assert.equal(instances.length, phase === 'link' ? 0 : 1);
    assert.equal(first, 0);
    nowRef.now = 5000;
    // No further clock advance. Every outstanding fence gets one rAF poll.
    for (let i = phase === 'link' ? 1 : 2; i < 2 * kinds.length; i++) {
      assert.ok(b.runNextRaf());
      assert.deepEqual(b.gl.oneKinds(), kinds.slice(0, 1 + Math.floor(i / 2)));
      assert.deepEqual(instances.map(([, data]) => data[5]), kinds.slice(0, Math.ceil(i / 2)));
      assert.equal(b.gl.deletedSyncs.size, i);
      assert.equal(b.gl.createdSyncs.size, i + 1);
      assert.equal(uploads.length, 0);
      assert.equal(first, 0);
    }
    assert.ok(b.runNextRaf());
    assert.equal(first, 1);
    assert.equal(uploads.length, 1);
    assert.equal(b.H.isShaderWaiting(), false);
    assert.equal(b.gl.count('drawArraysInstanced'), kinds.length * 2);
    assert.deepEqual(b.gl.createdSyncs, b.gl.deletedSyncs);
    assert.equal(b.gl.count('deleteSync'), kinds.length * 2);
    assert.equal(b.runNextRaf(), false);
  });
}

test('only a real fence signal restores normal polling after a timeout', () => {
  for (const recovery of ['draw', 'immediate link', 'delayed link']) {
    let ready = false;
    const nowRef = { now: 0 };
    const b = softwareBrowser({ nowRef, syncStatus: () => ready ||
      (recovery === 'immediate link' && b.gl.createdSyncs.size === 3) });
    const { instances, uploads } = traceFirstUse(b);
    b.H.present(frameOf(makeInst(10), makeInst(3), makeInst(2)), 3, 1, 1, 1);
    nowRef.now = 5001;
    assert.ok(b.runNextRaf());
    assert.equal(instances.length, 1);
    assert.deepEqual(b.gl.oneKinds(), [10]);
    ready = recovery === 'draw';
    assert.ok(b.runNextRaf());
    assert.deepEqual(b.gl.oneKinds(), [10, 3]);
    if (recovery === 'delayed link') {
      ready = true;
      assert.ok(b.runNextRaf());
    }
    ready = false;
    assert.equal(instances.length, 2);
    nowRef.now += 4999;
    assert.ok(b.runNextRaf());
    assert.ok(b.runNextRaf());
    assert.deepEqual(b.gl.oneKinds(), [10, 3], recovery);
    assert.equal(uploads.length, 0);
    ready = true;
    assert.ok(b.runNextRaf());
    assert.deepEqual(b.gl.oneKinds(), [10, 3, 2]);
    assert.equal(uploads.length, 0);
    assert.ok(b.runNextRaf());
    assert.equal(uploads.length, 1);
    ready = false;
    b.H.present(frameOf(makeInst(7, 8), makeInst(11, 8)), 2, 1, 1, 1);
    nowRef.now += 4999;
    assert.ok(b.runNextRaf());
    assert.deepEqual(b.gl.oneKinds(), [10, 3, 2, 7]);
    assert.equal(instances.length, 3);
    ready = true;
    assert.ok(b.runNextRaf());
    assert.deepEqual(b.gl.oneKinds(), [10, 3, 2, 7]);
    assert.equal(instances.length, 4);
    assert.ok(b.runNextRaf());
    assert.deepEqual(b.gl.oneKinds(), [10, 3, 2, 7, 11]);
    assert.equal(uploads.length, 1);
    assert.ok(b.runNextRaf());
    assert.equal(uploads.length, 2);
    assert.deepEqual(b.gl.createdSyncs, b.gl.deletedSyncs);
  }
});

test('an invalid sync after a valid timeout still falls back immediately', () => {
  const nowRef = { now: 0 };
  const b = softwareBrowser({ nowRef, syncStatus: () => false });
  const { instances, uploads } = traceFirstUse(b);
  b.H.present(frameOf(makeInst(10), makeInst(3), makeInst(2)), 3, 1, 1, 1);
  nowRef.now = 5000;
  assert.ok(b.runNextRaf());
  assert.deepEqual(b.gl.oneKinds(), [10]);
  b.gl.gl.getSyncParameter = () => null;
  assert.ok(b.runNextRaf());
  assert.deepEqual(b.gl.oneKinds(), [10, 3, 2]);
  assert.equal(instances.length, 1);
  assert.equal(uploads.length, 1);
  assert.deepEqual(b.gl.createdSyncs, b.gl.deletedSyncs);
  assert.equal(b.runNextRaf(), false);
});

test('replacement frames cannot spend overdue turns before rAF or present stale work', () => {
  const nowRef = { now: 1 };
  const b = softwareBrowser({ nowRef, syncStatus: () => false });
  const { instances, uploads } = traceFirstUse(b);
  let first = 0;
  b.H.setOnFirstPresented(() => first++);
  b.H.present(frameOf(makeInst(10), makeInst(3)), 2, 1, 1, 1);
  nowRef.now += 5000;
  assert.ok(b.runNextRaf());
  for (let i = 0; i < 8; i++) b.H.present(makeInst(7, 8), 1, 1, 1, 1);
  b.H.present(makeInst(2), 1, 1, 1, 1);
  assert.deepEqual(b.gl.oneKinds(), [10]);
  assert.equal(b.gl.createdSyncs.size, 2);
  assert.equal(first, 0);
  assert.ok(b.runNextRaf());
  assert.deepEqual(b.gl.oneKinds(), [10, 2]);
  assert.ok(b.runNextRaf());
  assert.deepEqual(instances.map(([, data]) => data[5]), [10, 2]);
  assert.equal(uploads.length, 0);
  assert.ok(b.runNextRaf());
  assert.equal(first, 1);
  assert.equal(uploads.length, 1);
  assert.equal(uploads[0][1][5], 2);
  assert.deepEqual(b.gl.createdSyncs, b.gl.deletedSyncs);
  assert.equal(b.runNextRaf(), false);
});

test('failed temporary targets and draws clean up and draw the whole frame, but link errors propagate', () => {
  for (const fault of ['texture', 'framebuffer', 'storage', 'incomplete', 'draw', 'canvas']) {
    const b = softwareBrowser();
    const g = b.gl.gl;
    const { draws, uploads } = traceFirstUse(b);
    let first = 0;
    b.H.setOnFirstPresented(() => first++);
    if (fault === 'texture') g.createTexture = () => null;
    if (fault === 'framebuffer') g.createFramebuffer = () => null;
    if (fault === 'storage') {
      // (a temporary target's storage: the frame's instances' texture is the frame's own, made as it is uploaded)
      const store = g.texStorage2D;
      g.texStorage2D = (t, l, format, ...rest) => {
        if (format === g.RGBA32F) return store(t, l, format, ...rest);
        throw new Error('out of memory');
      };
    }
    if (fault === 'incomplete') g.checkFramebufferStatus = () => g.FRAMEBUFFER_UNSUPPORTED;
    if (fault === 'draw') {
      const draw = g.drawArraysInstanced;
      g.drawArraysInstanced = () => { g.drawArraysInstanced = draw; throw new Error('draw failed'); };
    }
    b.H.present(makeInst(10), 1, 1, 1, 1);
    if (fault === 'canvas') {
      g.checkFramebufferStatus = () => g.FRAMEBUFFER_UNSUPPORTED;
      assert.ok(b.runNextRaf());
    }
    assert.equal(first, 1, fault);
    assert.equal(b.H.isShaderWaiting(), false);
    assert.equal(uploads.length, 1);
    assert.equal(draws.at(-1).fb, null);
    assert.equal(b.gl.count('blitFramebuffer'), 0);
    assert.equal(b.gl.count('deleteTexture'), fault === 'texture' ? 0 : fault === 'canvas' ? 2 : 1);
    assert.equal(b.gl.count('deleteFramebuffer'), fault === 'canvas' ? 2 : ['draw', 'incomplete'].includes(fault) ? 1 : 0);
  }
  const b = softwareBrowser({ failLink: src => src.includes('#define ONE_KIND 10\n') });
  assert.throws(() => b.H.present(makeInst(10), 1, 1, 1, 1), /FS: shader-log-\d+\nprog-log-/);
  assert.equal(b.gl.count('drawArraysInstanced'), 0);
});

test('unknown renderers, hardware, parallel links and synchronous paths skip first-use draws', () => {
  for (const path of ['hardware', 'unknown', 'throw', 'KHR', 'no fence', 'no rAF', 'shot', 'driver', 'render', 'reference']) {
    const b = softwareBrowser({ parallel: path === 'KHR', fenceSync: path !== 'no fence',
      webdriver: path === 'driver', search: path === 'shot' ? '?shot_at=100' : '' });
    let queries = 0, lockReads = 0;
    Object.defineProperty(b.win.navigator, 'locks', { get() { lockReads++; } });
    b.H.renderInfo = () => {
      queries++;
      if (path === 'throw') throw new Error('unavailable');
      if (path === 'hardware') return 'ANGLE (Metal)';
      if (path === 'unknown') return null;
      return 'SwiftShader';
    };
    const raf = b.win.requestAnimationFrame;
    if (path === 'no rAF') b.win.requestAnimationFrame = undefined;
    if (path === 'render') b.H.renderInit(200, 150, 2);
    let reads = 0;
    if (path === 'reference') {
      b.gl.gl.readPixels = (x, y, w, h, format, type, pixels) => {
        assert.equal(pixels.length, w * h * 4);
        pixels.fill(++reads);
      };
      b.win.document.createElement = () => {
        let image;
        return {
          getContext: () => ({
            createImageData: (w, h) => ({ data: new Uint8ClampedArray(w * h * 4) }),
            putImageData(img) { image = img; },
          }),
          toDataURL(type) { return 'data:' + type + ',' + image.data.at(-1); },
        };
      };
    }
    for (const k of [10, 1]) {
      if (path === 'reference') b.H.refFrame('ref' + k);
      b.H.present(makeInst(k), 1, 1, 1, 1);
    }
    b.win.requestAnimationFrame = raf;
    assert.equal(queries, ['hardware', 'unknown', 'throw'].includes(path) ? 1 : 0, path);
    assert.equal(b.H.isShaderWaiting(), false, path);
    assert.equal(b.gl.count('drawArraysInstanced'), 2, path);
    assert.equal(b.gl.count('blitFramebuffer'), 0, path);
    assert.deepEqual(compactKinds(b.gl), [], path);
    assert.equal(lockReads, 0, path);
    if (path === 'reference') {
      assert.equal(reads, 2);
      assert.equal(b.win.__mbref.ref10, 'data:image/png,1');
      assert.equal(b.win.__mbref.ref1, 'data:image/png,2');
      b.H.present(makeInst(7, 8), 1, 1, 1, 1);
      assert.equal(queries, 1);
      assert.equal(b.H.isShaderWaiting(), true);
      assert.ok(b.runNextRaf());
      assert.equal(b.H.isShaderWaiting(), false);
      assert.equal(b.gl.count('blitFramebuffer'), 1);
      assert.equal(reads, 2);
      // A one-shot read can also replace a frame waiting on its private draw.
      b.H.present(makeInst(2), 1, 1, 1, 1);
      assert.equal(b.H.isShaderWaiting(), true);
      b.H.refFrame('capture');
      b.H.present(makeInst(10), 1, 1, 1, 1);
      assert.equal(b.win.__mbref.capture, 'data:image/png,3');
      assert.equal(b.H.isShaderWaiting(), false);
      assert.equal(b.gl.count('blitFramebuffer'), 1);
      assert.deepEqual(b.gl.createdSyncs, b.gl.deletedSyncs);
      b.H.present(makeInst(11, 8), 1, 1, 1, 1);
      assert.equal(b.H.isShaderWaiting(), true, 'a capture does not disable future first draws');
      assert.ok(b.runNextRaf());
      assert.equal(queries, 1);
      assert.equal(reads, 3);
      assert.deepEqual(compactKinds(b.gl), [7, 2, 11]);
    }
  }
  const b = softwareBrowser();
  b.H.present(makeInst(17), 1, 1, 1, 1);
  assert.deepEqual(b.gl.oneKinds(), [-1]);
  assert.deepEqual(compactKinds(b.gl), [-1]);
  assert.equal(b.H.isShaderWaiting(), false);
  assert.equal(b.gl.count('drawArraysInstanced'), 1);
});

test('synchronous layers and child windows leave the main first-use wait alone', async () => {
  const b = softwareBrowser({
    onFrame(H) { if (H.windows(4, 0, '') === 1) H.present(makeInst(10), 1, 1, 1, 1); },
  });
  await flushMicrotasks();
  b.H.present(makeInst(10), 1, 1, 1, 1);
  const pending = b.mainRafs.at(-1);
  const fences = b.gl.createdSyncs.size;
  assert.equal(b.H.layerRender(1, 192, 192, 2, makeInst(1), 1), 1);
  assert.equal(b.gl.createdSyncs.size, fences);
  assert.equal(b.gl.count('drawArraysInstanced'), 2);
  const wid = b.H.windows(1, 0, JSON.stringify({ title: 'aux', w: 200, h: 200 }));
  const popup = b.popups[0];
  b.H.requestFrame();
  popup.rafs.shift()(16);
  assert.equal(popup.gl.count('drawArraysInstanced'), 1);
  assert.equal(popup.gl.createdSyncs.size, 1);
  assert.deepEqual(compactKinds(popup.gl), []);
  assert.deepEqual(compactKinds(b.gl), [10, 1]);
  assert.deepEqual(popup.gl.createdSyncs, popup.gl.deletedSyncs);
  b.H.windows(3, wid, '');
  await flushMicrotasks();
  assert.equal(b.H.isShaderWaiting(), true);
  pending.fn();
  assert.equal(b.H.isShaderWaiting(), false);
  assert.deepEqual(b.gl.createdSyncs, b.gl.deletedSyncs);
});

test('software renderers are recognised by name and hardware strings are not', () => {
  const software = ['ANGLE (Google, Vulkan SwiftShader Device (Subzero))', 'llvmpipe, or similar', 'softpipe', 'swrast',
    'Microsoft Basic Render Driver', 'Apple Software Renderer', 'Software Rasterizer', 'WARP'];
  const hardware = ['ANGLE (Apple, ANGLE Metal Renderer: Apple M1), or similar', 'Apple GPU', 'ANGLE (NVIDIA GeForce RTX 4090)',
    'Mesa Intel(R) Iris(R) Xe Graphics'];
  for (const name of [...software, ...hardware]) {
    const b = softwareBrowser();
    b.H.renderInfo = () => name;
    b.H.present(makeInst(10), 1, 1, 1, 1);
    assert.deepEqual(compactKinds(b.gl), software.includes(name) ? [10] : [], name);
  }
  const b = lockPage();
  b.H.renderInfo = () => 'llvmpipe (LLVM 17.0.6, 256 bits)';
  b.H.present(makeInst(10), 1, 1, 1, 1);
  assert.ok(b.runNextRaf());
  assert.deepEqual(b.requests.map(r => r.name), ['invar-cold-first-draw']);
});

// A renderer whose name says nothing (a privacy-reduced string or none), timed by a fake clock. The first frame links
// kind 10 behind one fence that signals after `ms`.
function unnamedPage(renderer = 'Mozilla') {
  const nowRef = { now: 100 }, link = { ready: false };
  const b = makeBrowser({ parallel: false, fenceSync: true, syncStatus: () => link.ready, nowRef });
  b.H.renderInfo = () => renderer;
  const requests = [];
  let lockReads = 0;
  const locks = { request(name, options) { requests.push({ name, options }); return new Promise(() => {}); } };
  b.win.AbortController = AbortController;
  Object.defineProperty(b.win.navigator, 'locks', { get() { lockReads++; return locks; } });
  const doc = b.win.document;
  return {
    ...b, nowRef, link, requests, doc,
    lockReads: () => lockReads,
    first() {
      b.H.present(makeInst(10), 1, 1, 1, 1);
      assert.equal(b.H.isShaderWaiting(), true);
    },
    signalAfter(ms) {
      nowRef.now += ms;
      link.ready = true;
      assert.ok(b.runNextRaf());
      assert.equal(b.H.isShaderWaiting(), false);
    },
    // A later frame with two new kinds: cold draws link one compact program and take the origin-wide lock first.
    next(cold) {
      b.H.present(frameOf(makeInst(7, 8), makeInst(3)), 2, 1, 1, 1);
      if (cold) {
        assert.deepEqual(b.gl.oneKinds(), [10, 7]);
        assert.deepEqual(compactKinds(b.gl), [7]);
        assert.equal(b.H.isShaderWaiting(), true);
        assert.deepEqual(requests.map(r => r.name), ['invar-cold-first-draw']);
      } else {
        assert.deepEqual(b.gl.oneKinds(), [10, 7, 3]);
        assert.deepEqual(compactKinds(b.gl), []);
        assert.equal(b.H.isShaderWaiting(), false);
        assert.equal(lockReads, 0);
      }
    },
  };
}

test('an unnamed renderer that links slowly while visible is promoted to cold draws, a fast one is not', () => {
  for (const renderer of ['Mozilla', null]) {
    for (const [ms, cold] of [[0, false], [399, false], [400, true], [2500, true]]) {
      const p = unnamedPage(renderer);
      p.first();
      p.signalAfter(ms);
      assert.deepEqual(compactKinds(p.gl), [], 'the frame that proved the wait draws as linked');
      assert.equal(p.gl.count('drawArraysInstanced'), 1);
      p.next(cold);
    }
  }
});

test('a slow wait that spans a hidden, away or frozen page never promotes cold draws', () => {
  const away = {
    hidden(p) {
      p.doc.hidden = true;
      p.doc.dispatch('visibilitychange');
      p.doc.hidden = false;
      p.doc.dispatch('visibilitychange');
    },
    pagehide(p) { p.win.dispatch('pagehide', { persisted: true }); p.win.dispatch('pageshow', { persisted: true }); },
    freeze(p) { p.doc.dispatch('freeze'); p.doc.dispatch('resume'); },
  };
  for (const [name, leave] of Object.entries(away)) {
    for (const again of [false, true]) {
      const p = unnamedPage();
      p.first();
      leave(p);
      if (again) {
        // The app sends its frame again as the page returns, before the waiting callback runs.
        p.nowRef.now += 1000;
        p.link.ready = true;
        p.H.present(makeInst(10), 1, 1, 1, 1);
        assert.equal(p.H.isShaderWaiting(), false, name);
        assert.equal(p.gl.count('drawArraysInstanced'), 1, name);
      } else p.signalAfter(1000);
      p.next(false);
    }
  }
  // A wait that began on a hidden page.
  const p = unnamedPage();
  p.doc.hidden = true;
  p.first();
  p.doc.hidden = false;
  p.doc.dispatch('visibilitychange');
  p.signalAfter(1000);
  p.next(false);
  // A later visible wait still counts once the hidden one has ended.
  const q = unnamedPage();
  q.first();
  away.freeze(q);
  q.signalAfter(1000);
  assert.equal(q.gl.count('drawArraysInstanced'), 1);
  q.link.ready = false;
  q.H.present(makeInst(2), 1, 1, 1, 1);
  assert.equal(q.H.isShaderWaiting(), true);
  q.signalAfter(500);
  assert.deepEqual(compactKinds(q.gl), []);
  q.H.present(frameOf(makeInst(7, 8), makeInst(3)), 2, 1, 1, 1);
  assert.deepEqual(compactKinds(q.gl), [7]);
  assert.deepEqual(q.requests.map(r => r.name), ['invar-cold-first-draw']);
});

test('a failed link fence never promotes, and a lost context forgets both promotion and a hidden wait', () => {
  const p = unnamedPage();
  p.first();
  p.nowRef.now += 1000;
  p.gl.gl.getSyncParameter = () => { throw new Error('invalid sync'); };
  assert.ok(p.runNextRaf());
  assert.equal(p.H.isShaderWaiting(), false);
  delete p.gl.gl.getSyncParameter;
  p.link.ready = true;
  p.next(false);

  const q = unnamedPage();
  q.first();
  q.signalAfter(1000);
  q.next(true);
  q.gl.setLost(true);
  q.canvas.dispatch('webglcontextlost', { preventDefault() {} });
  q.gl.setLost(false);
  q.canvas.dispatch('webglcontextrestored');
  // Detection runs again for the new context, and only a new slow wait promotes again.
  q.link.ready = false;
  q.H.present(makeInst(10), 1, 1, 1, 1);
  assert.deepEqual(compactKinds(q.gl), [7], 'no compact program before a new slow wait');
  q.doc.hidden = true;
  q.doc.dispatch('visibilitychange');
  q.doc.hidden = false;
  q.doc.dispatch('visibilitychange');
  q.gl.setLost(true);
  q.canvas.dispatch('webglcontextlost', { preventDefault() {} });
  q.gl.setLost(false);
  q.canvas.dispatch('webglcontextrestored');
  q.H.present(makeInst(10), 1, 1, 1, 1);
  assert.equal(q.H.isShaderWaiting(), true);
  q.signalAfter(400);
  q.H.present(makeInst(3), 1, 1, 1, 1);
  assert.deepEqual(compactKinds(q.gl), [7, 3], 'the hidden wait before the loss does not block a visible one after it');
  assert.equal(q.H.isShaderWaiting(), true);
});

test('WebGL2 fenceSync fallback defers Frame 1 without blocking LINK_STATUS and keeps idle prewarm off for an unknown renderer', async () => {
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
  assert.equal(b.pendingTasks().length, 0, 'speculative idle prewarm stays off for an unknown renderer');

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
  assert.ok(b.pendingTasks()[0].delay >= 50 && b.pendingTasks()[0].delay <= 100, 'initial prewarm waits past first paint');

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
  b.runNextTask(); // detects completion -> schedules short cooldown gap
  assert.equal(count('linkProgram'), linksAfterFrame1 + 1, 'waits cooldown gap after completion before next shader');
  assert.equal(b.pendingTasks()[0].kind, 'timeout');
  assert.ok(b.pendingTasks()[0].delay >= 8 && b.pendingTasks()[0].delay <= 20, 'real cooldown gap between completed shader and next');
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
  assert.deepEqual(b.gl.postModes(), PREWARM_POST_MODES, 'prewarms basic and dual-scale blur post modes 1, 2, 8, 5, 6');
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
  // Simulate active animation (only 3ms since last present) -> prewarm yields without compiling
  nowRef.now = 103;
  b.runNextTask();
  assert.equal(b.gl.count('linkProgram'), links0, 'prewarm yields while app is actively presenting');
  assert.equal(b.pendingTasks().length, 1, 'rescheduled after quiet gap');
  // Once quiet, prewarm compiles 1 program
  nowRef.now = 450;
  b.runNextTask();
  assert.equal(b.gl.count('linkProgram'), links0 + 1, 'prewarm resumes once app is quiet');

  // Stuck COMPLETION_STATUS_KHR=false backs off to 200ms, then stops speculative links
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
  // Drain enough ticks for item 0 to hit 100 polls
  b2.drainTasks(115);
  assert.ok(b2.scheduled.some((t) => t.kind === 'timeout' && t.delay === 200), 'backs off poll interval to 200ms for slow GPUs');
  assert.equal(b2.gl.count('linkProgram'), links2 + 1, 'a timed-out link is still in flight');
  assert.equal(b2.pendingTasks().length, 0);
});

function glyphInkCanvas(onFill) {
  return {
    font: '', fillStyle: '', textBaseline: '',
    measureText: () => ({ width: 8, actualBoundingBoxLeft: 1, actualBoundingBoxRight: 7, actualBoundingBoxAscent: 10, actualBoundingBoxDescent: 3 }),
    clearRect() {},
    fillText() { onFill(); },
    getImageData(x, y, w, h) {
      // (ink a pixel in from every edge: already trimmed, glyphTrim keeps it as read)
      const data = new Uint8ClampedArray(w * h * 4);
      for (let yy = 1; yy < h - 1; yy++) for (let xx = 1; xx < w - 1; xx++) data[(yy * w + xx) * 4 + 3] = 255;
      return { data, width: w, height: h };
    },
  };
}

test('glyphs are drawn ahead while a prewarm link runs off the main thread (KHR)', () => {
  const nowRef = { now: 100 };
  let fills = 0, completeNow = true;
  const b = makeBrowser({ parallel: true, completionStatus: () => completeNow, nowRef, ctx2d: glyphInkCanvas(() => fills++) });
  b.H.present(frameOf(makeInst(0)), 1, 1, 1, 1);
  const links = b.gl.count('linkProgram');
  completeNow = false;
  nowRef.now = 1000;
  b.runNextTask();
  assert.equal(b.gl.count('linkProgram'), links + 1, 'a prewarm link in flight');
  b.H.glyphsAhead(Int32Array.of(b.H.textKey('a', 16, 400, 0)), 1);
  assert.equal(b.H.glyphAheadStats().queued, 1);
  b.drainTasks(12);
  assert.equal(b.gl.count('linkProgram'), links + 1, 'the link is still in flight');
  assert.equal(fills, 1, 'drawn while the link is in flight');
  assert.equal(b.H.glyphAheadStats().entries, 1);
  assert.equal(b.mainRafs.length, 0, 'never asked for a frame');
});

test('glyphs drawn ahead wait while a prewarm link is in flight without KHR and are drawn once it is done', () => {
  const nowRef = { now: 100 };
  let fills = 0, ready = true;
  const b = makeBrowser({
    parallel: false, fenceSync: true, nowRef, syncStatus: () => ready, ctx2d: glyphInkCanvas(() => fills++),
    idleDeadline: () => ({ didTimeout: false, timeRemaining: () => 20 }),
  });
  b.H.renderInfo = () => 'Apple M5 Max';
  const { glass } = makeNonKhrGlassFrame();
  assert.equal(b.H.present(frameOf(makeInst(0), glass), 2, 1, 1, 1), 'presented');
  const links = b.gl.count('linkProgram');
  ready = false;
  nowRef.now = b.pendingTasks()[0].due;
  for (let i = 0; i < 20 && b.gl.count('linkProgram') === links; i++) b.runNextTask();
  assert.equal(b.gl.count('linkProgram'), links + 1, 'a prewarm link in flight');
  fills = 0;
  // (long after the frame shown: only the link holds them back)
  nowRef.now += 500;
  b.H.glyphsAhead(Int32Array.of(b.H.textKey('a', 16, 400, 0)), 1);
  b.drainTasks(12);
  assert.equal(fills, 0, 'nothing drawn ahead while the link is in flight');
  assert.equal(b.H.glyphAheadStats().queued, 1, 'still waiting');
  ready = true;
  b.drainTasks(600);
  assert.equal(fills, 1, 'drawn once the prewarm is done');
  assert.equal(b.mainRafs.length, 0, 'never asked for a frame');
});

test('glyphs drawn ahead wait while a window beside the page has just presented', async () => {
  const nowRef = { now: 100 };
  let fills = 0, popupWid = 0;
  const ctx2d = {
    font: '', fillStyle: '', textBaseline: '',
    measureText: () => ({ width: 8, actualBoundingBoxLeft: 1, actualBoundingBoxRight: 7, actualBoundingBoxAscent: 10, actualBoundingBoxDescent: 3 }),
    clearRect() {},
    fillText() { fills++; },
    getImageData(x, y, w, h) {
      const data = new Uint8ClampedArray(w * h * 4);
      for (let yy = 1; yy < h - 1; yy++) for (let xx = 1; xx < w - 1; xx++) data[(yy * w + xx) * 4 + 3] = 255;
      return { data, width: w, height: h };
    },
  };
  const b = makeBrowser({
    parallel: true, completionStatus: () => true, nowRef, ctx2d, useIdle: true,
    onFrame(H) { if (popupWid && H.windows(4, 0, '') === popupWid) H.present(frameOf(makeInst(0)), 1, 1, 1, 1); },
  });
  await flushMicrotasks();
  b.H.present(frameOf(makeInst(0)), 1, 1, 1, 1);
  b.drainTasks(600);
  popupWid = b.H.windows(1, 0, JSON.stringify({ title: 'aux', w: 200, h: 200 }));
  assert.ok(popupWid > 0, 'a window opened beside the page');
  b.drainTasks(600);
  // the page quiet for long; the window beside it presents now
  nowRef.now = 5000;
  b.H.requestFrame();
  const popup = b.popups[0];
  while (popup.rafs.length) popup.rafs.shift()(nowRef.now);
  nowRef.now += 60;
  const k = b.H.textKey('a', 16, 400, 0);
  b.H.glyphsAhead(Int32Array.of(k), 1);
  const idle = b.pendingTasks().filter((t) => t.kind === 'idle');
  assert.equal(idle.length, 1, 'idle time asked');
  idle[0].ran = true;
  idle[0].fn();
  assert.equal(fills, 0, 'nothing drawn while the window beside the page has just presented');
  assert.equal(b.H.glyphAheadStats().queued, 1);
  nowRef.now += 200;
  b.drainTasks(600);
  assert.equal(fills, 1, 'drawn once every window is quiet');
});

test("a link in flight holds glyphs drawn ahead back by its own window's extension, not the page's", async () => {
  const nowRef = { now: 100 };
  let fills = 0, popupWid = 0, done = true;
  const b = makeBrowser({
    parallel: false, besideParallel: true, fenceSync: true, nowRef, ctx2d: glyphInkCanvas(() => fills++),
    completionStatus: () => done, syncStatus: () => done,
    idleDeadline: () => ({ didTimeout: false, timeRemaining: () => 20 }),
    onFrame(H) { if (popupWid && H.windows(4, 0, '') === popupWid) H.present(frameOf(makeInst(0)), 1, 1, 1, 1); },
  });
  b.H.renderInfo = () => 'Apple M5 Max';
  await flushMicrotasks();
  b.H.present(frameOf(makeInst(0)), 1, 1, 1, 1);
  nowRef.now += 1000;
  b.drainTasks(600);
  popupWid = b.H.windows(1, 0, JSON.stringify({ title: 'aux', w: 200, h: 200 }));
  assert.ok(popupWid > 0, 'a window opened beside the page');
  const popup = b.popups[0];
  const links = () => popup.gl.count('linkProgram');
  b.H.requestFrame();
  while (popup.rafs.length) popup.rafs.shift()(nowRef.now);
  const before = links();
  done = false;
  nowRef.now += 1000;
  for (let i = 0; i < 40 && links() === before; i++) b.runNextTask();
  assert.equal(links(), before + 1, 'a link of the window beside in flight');
  fills = 0;
  nowRef.now += 500;
  b.H.glyphsAhead(Int32Array.of(b.H.textKey('a', 16, 400, 0)), 1);
  b.drainTasks(12);
  assert.equal(links(), before + 1, 'the link is still in flight');
  assert.equal(fills, 1, 'drawn while it is: the page itself has no extension, the window beside has');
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

function instanceShaders() {
  const constants = source.match(/const (?:ATLAS|MB_KIND_LIQUID_\w+) = \d+;/g);
  const shaders = source.slice(source.indexOf('const VS = `#version 300 es'), source.indexOf('function compileRaw('));
  return new Function(constants.join('\n') + '\n' + shaders +
    '\nreturn { FS, PFS, vertexKind, vertexSource, fragmentSource };')();
}

test('instance varyings leave one of 15 vectors for gl_FragCoord', () => {
  const { vertexKind, vertexSource, fragmentSource } = instanceShaders();
  const check = (src, direction, label) => {
    const qualifier = new RegExp('^(?:flat )?' + direction + ' ');
    const declarations = src.split(/[;\n]/).map(line => line.trim()).filter(line => qualifier.test(line));
    // (a flat uvec4 is as wide as a vec4: both rounded rects' smoothness, two to a component)
    for (const line of declarations) assert.match(line, /^(?:flat )?(?:in|out) u?vec4 \w+$/, label);
    assert.ok(declarations.length <= 14, label + ' uses ' + declarations.length + ' vectors');
    assert.ok(declarations.includes(direction + ' vec4 v_ramp'), label);
    return declarations.map(line => line.replace(direction + ' ', '')).sort();
  };
  for (const kind of [-1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 16, 17, 18, 20, 21]) {
    const outputs = check(vertexSource(vertexKind(kind)), 'out', 'VS ' + kind);
    for (const short of [false, true]) {
      for (const compact of [false, true]) {
        const label = 'FS ' + kind + ' short=' + short + ' compact=' + compact;
        const fs = fragmentSource(kind, short, compact);
        assert.match(fs, /\bgl_FragCoord\b/, label);
        assert.deepEqual(check(fs, 'in', label), outputs, label);
      }
    }
  }
});

test('shader specialization strips dead droplet, bubble-tail, and post-mode GLSL and gives kind 9 its own program', () => {
  const extracted = instanceShaders();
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
  const glyph1 = preprocess(body, 1);
  assert.match(glyph1, /if \(kind == 1 && int\(v_p\.y \+ 0\.5\) == 1 && v_p\.w > 0\.5\)/, 'ONE_KIND 1 gates text gradient on real v_p.y so kind 11 icons with v_p.w > 0.5 stay solid');
  assert.match(glyph1, /float mb_dither\(/, 'ONE_KIND 1 keeps mb_dither for shared kind 11 gradient shapes');
  assert.match(glyph1, /if \(\(kind == 11 \|\| int\(v_p\.y \+ 0\.5\) == 11\) && v_pad\.w == 0\.0 && \(v_pad\.y != 0\.0 \|\| v_pad\.z != 0\.0\)\)/, 'ONE_KIND 1 keeps kind 11 linear gradient branch gated on real v_p.y');
  const shape11 = preprocess(body, 11);
  assert.match(shape11, /float mb_dither\(/, 'ONE_KIND 11 keeps mb_dither');
  assert.match(shape11, /if \(\(kind == 11 \|\| int\(v_p\.y \+ 0\.5\) == 11\) && v_pad\.w == 0\.0 && \(v_pad\.y != 0\.0 \|\| v_pad\.z != 0\.0\)\)/, 'ONE_KIND 11 keeps linear gradient branch');
  assert.doesNotMatch(preprocess(body, 3), /mb_dither\(/, 'ONE_KIND 3 strips kind 11 linear gradient and mb_dither');
  assert.doesNotMatch(preprocess(body, 7), /mb_dither\(/, 'ONE_KIND 7 strips kind 11 linear gradient and mb_dither');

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
      frame.push(...instances, makeInst(4, 0, 7)); // split each run with a textured quad
      expected.push([program, instances.length], ['4', 1]);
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
  assert.deepEqual(b.gl.oneKinds(), [1, 4, 16]);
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
    assert.match(code, /vec4 lc = mb_clip_at\(v_rclip, cp, fpx, px_clip, lp\);/);
    assert.match(code, /clip_cover\(lp, lc, v_rc, vec4\(0\.0\), u_scale\)/);
    assert.doesNotMatch(code, /clip_cover\(cp, v_oclip|mb_clip_at\(v_oclip/);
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

test('outer clips and lens children force full clips for earlier regular draws too', () => {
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
      for (const child of children) child[47] = -3;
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
    assert.deepEqual(b.gl.oneKinds(), cached ? [...clipKinds, 11, 8, 6, 21, 20, 5, 0, 1, 2, 4, 7, 10, 3] : PREWARM_KINDS);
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
  // (its rounded rect the clip's whole: 60..63)
  item.set([0, 0, 64, 64], 60);
  item.fill(8, 24, 28);
  item.fill(1, 28, 32);
  if (kind === 16) item[22] = 1;
  return item;
}

test('idle links cover the first rounded box, then image/group blit (4) and outer clips on kinds 7, 11 and 0', () => {
  let ready = true;
  const b = makeBrowser({ completionStatus: () => ready });
  const box = makeInst(0); box[36] = 4;
  const plain = frameOf(box);
  b.H.present(plain, 1, 1, 1, 1);
  assert.deepEqual(kindDraws(b.gl), [['16:plain', 1]]);
  const links = b.gl.count('linkProgram');

  ready = false;
  b.runNextTask();
  assert.deepEqual(b.gl.oneKinds(), [16, 16]);
  b.H.present(plain, 1, 1, 1, 1);
  assert.equal(b.H.isShaderWaiting(), false);
  assert.deepEqual(kindDraws(b.gl), [['16:plain', 1], ['16:plain', 1]]);

  ready = true;
  b.runNextTask(); // completion of full 16
  const clips = clipInstances();
  for (const [i, kind] of [16, 1, 2, 4, 7, 11, 0].entries()) {
    if (i > 0) b.drainTasks(3); // cooldown, idle link, completion
    assert.equal(b.gl.oneKinds().at(-1), kind);
    assert.equal(b.gl.count('linkProgram'), links + i + 1);
    if (kind === 1 || kind === 2) continue;
    const item = kind === 16 ? clippedBasic(0, 0) : kind === 4 ? makeInst(4) : clips[clipKinds.indexOf(kind)];
    if (kind !== 16 && kind !== 4) item[44] = 1;
    assert.equal(b.H.present(frameOf(item), 1, 1, 1, 1), 'presented');
    assert.equal(b.H.isShaderWaiting(), false);
    assert.deepEqual(kindDraws(b.gl).at(-1), [String(kind), 1]);
    assert.equal(b.gl.count('linkProgram'), links + i + 1, 'first use reuses the completed link');
  }
});

test('a full box ready or linking keeps the original idle order', () => {
  for (const kind of [0, 16]) for (const pending of [false, true]) {
    let hold = false, blocked;
    const b = makeBrowser({ completionStatus: (p) => {
      if (hold) blocked = p.id;
      return p.id !== blocked;
    } });
    const box = makeInst(0); box[36] = 4;
    const plain = frameOf(box);
    b.H.present(plain, 1, 1, 1, 1);
    assert.deepEqual(kindDraws(b.gl), [['16:plain', 1]]);
    const full = makeInst(0, kind === 0 ? -8 : 0);
    full[44] = 1;
    hold = pending;
    assert.equal(b.H.present(frameOf(full), 1, 1, 1, 1), pending ? 'deferred' : 'presented');
    hold = false;
    // Replace the deferred frame without completing its link.
    if (pending) assert.equal(b.H.present(plain, 1, 1, 1, 1), 'presented');
    assert.equal(b.H.isShaderWaiting(), false);
    const links = b.gl.count('linkProgram');
    b.drainTasks(400);
    const expected = PREWARM_KINDS.filter((k) => k !== kind);
    assert.deepEqual(b.gl.oneKinds(), [16, kind, ...expected]);
    assert.equal(b.gl.count('linkProgram'), links + expected.length + PREWARM_POST_MODES.length + PREWARM_AD_COUNT);
  }
});

test('a plain box without parallel compilation never arms idle links', () => {
  const b = makeBrowser({ parallel: false });
  const box = makeInst(0); box[36] = 4;
  assert.equal(b.H.present(frameOf(box), 1, 1, 1, 1), 'presented');
  assert.equal(b.drainTasks(), 0);
  assert.deepEqual(b.gl.oneKinds(), [16]);
  assert.deepEqual(kindDraws(b.gl), [['16:plain', 1]]);
});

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
      [60, -1e9], [61, 65], [62, 0], [63, Infinity], [20, 1], [23, -1], [23, 1],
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
    const clipped = makeInst(1); clipped[47] = -3;
    const frame = frameOf(box, glyph, gradient, clipped);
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
  assert.deepEqual(b.gl.postModes(), [8, 1, 2], 'needed post modes 8, 1 and 2 started in batch');
  // 6 kinds + 3 post modes + AD_FS + AD_PEAK_FS + VEIL_FS = 12 programs
  assert.equal(count('linkProgram'), links0 + 12, 'every needed kind, post, adaptive, peak and veil program started once');
  assert.ok(firstCheck > linkAt[linkAt.length - 1], 'all 12 programs started before the first LINK_STATUS check');

  // Repeating the same frame links nothing again
  b.H.present(frameOf(frosted, darkLiq, bareText, lens, makeInst(10), makeInst(4, 0, 7)), 6, 1, 1, 1);
  assert.equal(count('linkProgram'), links0 + 12, 'the next frame links none again');
});

test('no prewarm or async deferral without KHR and fences, on a page a test drives, or in a run to a declared moment', async () => {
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
  const kindsBeforeRestoreFrame = b.gl.oneKinds().length;
  b.drainTasks();
  assert.equal(count('linkProgram'), linksAfterFastRestore, 'a prewarm scheduled for an older context never links');

  b.H.present(frame, 2, 1, 1, 1);
  assert.deepEqual(b.gl.oneKinds().slice(-2), [16, 1], 'both plain programs rebuilt');
  b.drainTasks(400);
  const restoredPlan = [16, 1, 2, 4, 7, 11, 0, ...PREWARM_KINDS.slice(6)];
  assert.deepEqual(b.gl.oneKinds().slice(kindsBeforeRestoreFrame), [16, 1, ...restoredPlan]);
  assert.equal(count('linkProgram'), linksAfterFastRestore + 2 + 1 + PREWARM_TOTAL, 'the restored context prewarms all planned programs');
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

test('partial draws omit a disjoint opacity layer but retain intersecting and nested layers', () => {
  const b = makeBrowser({ webdriver: true });
  const open = makeInst(14); open[6] = 1;
  const close = makeInst(15);
  const child = makeInst(0);
  const shadow = makeInst(2); shadow[7] = 3;
  const layer = [open, child, shadow, child, close];
  function draw(items, x, y = 20) {
    const frame = frameOf(...items);
    b.H.renderDirty(0, 0, 200, 150);
    b.H.present(frame, items.length, 1, 1, 1);
    const before = b.gl.count('drawArraysInstanced');
    b.H.renderDirty(x, y, 4, 4);
    b.H.present(frame, items.length, 1, 1, 1);
    return b.gl.count('drawArraysInstanced') - before;
  }
  assert.equal(draw(layer, 90), 0);
  assert.equal(draw(layer, 69), 4);
  assert.equal(draw(layer, 20, 90), 0);
  assert.equal(draw(layer, 20, 49), 4);
  assert.equal(draw([open, ...layer, close], 90), 5);
  const transformed = close.slice(); transformed[44] = 1;
  assert.equal(draw([open, child, transformed], 90), 2);
  const blurred = open.slice(); blurred[7] = 1.5;
  assert.equal(draw([blurred, child, close], 90), 0);
  assert.equal(draw([blurred, child, close], 74), 1); // blur margin still needs the composite
  assert.equal(draw([blurred, child, transformed], 90), 1); // current clip applied on reuse
  assert.equal(draw([blurred, ...layer, close], 90), 5);
});

test('simple rect runs skip transparent ends without splitting visible siblings', () => {
  const b = makeBrowser({ webdriver: true });
  const clear = makeInst(0); clear[4] = 0; clear[11] = 0;
  const ink = clear.slice(); ink[11] = 0.001;
  const hole = makeInst(9); hole[11] = 0;
  function draws(...items) {
    const before = b.gl.ops.length;
    b.H.present(frameOf(...items), items.length, 1, 1, 1);
    return b.gl.ops.slice(before).filter(op => op[0] === 'drawArraysInstanced').map(op => op[4]);
  }
  assert.deepEqual(draws(clear, clear), []);
  assert.deepEqual(draws(clear, ink, clear, ink, clear, clear, hole), [3, 1]);
  assert.deepEqual(draws(ink, clear), [1]);
  assert.deepEqual(draws(clear, ink), [1]);
  const gradient = clear.slice(); gradient[6] = 1; gradient[15] = 1;
  assert.deepEqual(draws(gradient), [1]);
});

test('large rounded fills shade their interior flat only for substantial visible area', () => {
  const b = makeBrowser({ webdriver: true });
  b.canvas.width = 3200; b.canvas.height = 2400;
  const item = makeInst(0);
  item[2] = 1200; item[3] = 600;
  item.fill(40, 36, 40); item[4] = 40;
  function draws(rect) {
    const before = b.gl.ops.length;
    b.H.present(frameOf(rect), 1, 1, 1, 1);
    return b.gl.ops.slice(before).filter(op => op[0] === 'drawArraysInstanced').length;
  }
  assert.ok(draws(item) > 1);
  const turned = item.slice(); turned[32] = Math.PI / 2;
  assert.equal(draws(turned), 1);
  const pivot = item.slice(); pivot[33] = 600;
  assert.ok(draws(pivot) > 1);
  const top = item.slice(); top[4] = 0; top.set([-40, -40, 0, 0], 36);
  assert.ok(draws(top) > 1);
  const faded = item.slice(); faded[53] = -1;
  assert.equal(draws(faded), 1);
  const small = item.slice(); small[2] = 250;
  assert.equal(draws(small), 1);
  const cut = item.slice(); cut[18] = 240;
  assert.equal(draws(cut), 1);
  const clipped = item.slice(); clipped.fill(24, 24, 28);
  assert.equal(draws(clipped), 1);
  // A flat strip over (550, 300) would paint the background inside this hole.
  const excluded = item.slice(); excluded[11] = 0.5;
  excluded.set([450, 200, 650, 400], 40); excluded.fill(-24, 44, 48);
  assert.equal(draws(excluded), 1);
  const sharp = item.slice(); sharp[4] = 0; sharp.fill(0, 36, 40);
  assert.equal(draws(sharp), 1);
});

test('an opaque viewport fill replaces the clear and only its matching prefix disappears', () => {
  const b = makeBrowser({ webdriver: true });
  b.canvas.width = 400; b.canvas.height = 300;
  const floor = makeInst(0);
  floor.set([0, 0, 200, 150, 0]);
  floor.fill(1, 8, 12);
  const page = floor.slice(); page.set([-15.25, 20, 200, 130]);
  const ink = page.slice(); ink[8] = 0;
  function draws(...items) {
    const before = b.gl.ops.length;
    b.H.present(frameOf(...items), items.length, 0, 0, 1);
    return b.gl.ops.slice(before).filter(op => op[0] === 'drawArraysInstanced').map(op => op[4]);
  }
  assert.deepEqual(draws(floor, page), []);
  const clear = () => b.gl.ops.filter(op => op[0] === 'clearColor').at(-1).slice(1);
  assert.deepEqual(clear(), [1, 1, 1, 1]);
  assert.deepEqual(draws(floor, page, ink, page), [2]);
  for (const [slot, value] of [[0, 0.25], [2, 199.75], [11, 0.75], [16, 1], [8, 0.5]]) {
    const changed = floor.slice(); changed[slot] = value;
    assert.deepEqual(draws(changed, page), [2]);
    assert.deepEqual(clear(), [0, 0, 1, 1]);
  }
  for (const slot of [32, 36, 44]) {
    const changed = floor.slice(); changed[slot] = -1;
    assert.ok(draws(changed).length > 0);
  }
});

test('software WebGL with parallel compile still skips speculative links', () => {
  const b = makeBrowser({ parallel: true });
  b.H.renderInfo = () => 'SwiftShader';
  b.H.present(frameOf(makeInst(0)), 1, 1, 1, 1);
  const links = b.gl.count('linkProgram');
  b.drainTasks();
  assert.equal(b.gl.count('linkProgram'), links);
  assert.equal(b.pendingTasks().length, 0);
});

test('glass promotes menu links during animation and yields to interactive shader waits', t => {
  let ready = true;
  const nowRef = { now: 100 };
  const b = makeBrowser({ nowRef, completionStatus: () => ready });
  b.H.present(frameOf(makeInst(0)), 1, 1, 1, 1);
  const glass = makeInst(6, 0, -1);
  glass[7] = 10;
  const frame = frameOf(glass);
  b.H.present(frame, 1, 1, 1, 1);
  const links = b.gl.count('linkProgram');
  const order = [];
  const start = nowRef.now;
  let nextFrame = start + 1000 / 60, elapsed = 0;
  for (let i = 0; i < 40 && order.length < 7; i++) {
    const task = b.pendingTasks()[0];
    assert.ok(task, JSON.stringify({ order, elapsed }));
    // Continuous 60Hz animation, with idle callbacks delayed to their timeout.
    while (nextFrame <= task.due) {
      nowRef.now = nextFrame;
      b.H.present(frame, 1, 1, 1, 1);
      nextFrame += 1000 / 60;
    }
    nowRef.now = task.due;
    elapsed = nowRef.now - start;
    const before = b.gl.ops.length;
    b.runNextTask();
    for (const [op, id] of b.gl.ops.slice(before)) {
      if (op !== 'linkProgram') continue;
      const src = b.gl.shaderSrc.get(b.gl.progShaders.get(id)[1].id);
      const mode = src.match(/#define (ONE_KIND|POST_MODE) ([-0-9]+)/);
      if (mode) order.push(mode[1] + ' ' + mode[2]);
      else if (src.includes('mb_ink_luma')) order.push(src.includes('u_peak') ? 'ad' : 'adPeak');
    }
  }
  assert.deepEqual(order, ['ONE_KIND 11', 'ONE_KIND 8', 'ONE_KIND 6', 'ONE_KIND 21', 'ONE_KIND 20', 'POST_MODE 5', 'POST_MODE 6'],
    JSON.stringify({ order, elapsed, kinds: b.gl.oneKinds(), modes: b.gl.postModes() }));
  assert.equal(b.gl.count('linkProgram'), links + 7);
  t.diagnostic(JSON.stringify({ order, elapsed }));
  assert.ok(elapsed < 600, JSON.stringify({ elapsed }));
  ready = false;
  b.H.present(frameOf(makeInst(3)), 1, 1, 1, 1);
  assert.ok(b.H.isShaderWaiting());
  const waiting = b.gl.count('linkProgram');
  ready = true; // the prewarm link can finish, but the interactive rAF has yet to run
  b.drainTasks(6);
  assert.equal(b.gl.count('linkProgram'), waiting);
  b.H.stop();
  b.drainTasks();
  assert.equal(b.gl.count('linkProgram'), waiting);
});

test('idle prewarm covers glass menu morph (dual-scale post 5/6, lens, dark adaptive ink) and clear fade-out with zero deferral', () => {
  const b = makeBrowser({ parallel: true, completionStatus: () => true });
  b.H.present(frameOf(makeInst(0)), 1, 1, 1, 1);
  b.drainTasks(400);
  const linksAfterPrewarm = b.gl.count('linkProgram');

  // 1. First open: dual-scale liquid menu morph (a=0.404, blur=2.0 -> post 5 & 6) + dark adaptive ink (adProg & adPeakProg) + content_lens (kind 8)
  const openMenu = makeInst(6, 0, -1);
  openMenu[2] = 180; openMenu[3] = 120;
  openMenu[7] = 2.0;
  openMenu[8] = 0.12; openMenu[9] = 0.12; openMenu[10] = 0.14; openMenu[11] = 0.404;
  openMenu[14] = -1.0; // adaptive ink
  const lens = makeInst(8, 0, 0);
  lens[2] = 180; lens[3] = 120; lens[7] = 4.0;
  assert.equal(b.H.present(frameOf(makeInst(0), openMenu, lens), 3, 1, 1, 1), 'presented', 'first open presents immediately without deferral');
  assert.equal(b.H.isShaderWaiting(), false, 'first open triggers zero shader wait');
  assert.equal(b.gl.count('linkProgram'), linksAfterPrewarm, 'first open links zero new shaders');

  // 2. First close: clear-liquid fade-out (a=0.06 <= 0.104 -> MB_KIND_LIQUID_CLEAR) + lens
  const closeMenu = makeInst(6, 0, -2);
  closeMenu[2] = 180; closeMenu[3] = 120;
  closeMenu[7] = 1.2;
  closeMenu[8] = 0.12; closeMenu[9] = 0.12; closeMenu[10] = 0.14; closeMenu[11] = 0.06;
  assert.equal(b.H.present(frameOf(makeInst(0), closeMenu, lens), 3, 1, 1, 1), 'presented', 'first close presents immediately without deferral');
  assert.equal(b.H.isShaderWaiting(), false, 'first close triggers zero shader wait');
  assert.equal(b.gl.count('linkProgram'), linksAfterPrewarm, 'first close links zero new shaders');
});

test('H.stop() cancels idle prewarm timers and drops unadopted pending links across main and child windows', async () => {
  let completeNow = true;
  const b = makeBrowser({
    parallel: true,
    completionStatus: () => completeNow,
    onFrame(H) { if (H.windows(4, 0, '') === 1) H.present(frameOf(makeInst(0)), 1, 1, 1, 1); },
  });
  await flushMicrotasks();
  b.H.present(frameOf(makeInst(0)), 1, 1, 1, 1);
  // Start 1 in-flight prewarm link on main window
  completeNow = false;
  b.runNextTask();
  const mainLinksAtStop = b.gl.count('linkProgram');
  assert.ok(mainLinksAtStop > 2, 'main window started an in-flight prewarm program');

  // Open a popup window and present 1 frame so its prewarm timer is also armed
  completeNow = true;
  const wid = b.H.windows(1, 0, JSON.stringify({ title: 'aux', w: 200, h: 200 }));
  assert.equal(wid, 1);
  const popup = b.popups[0];
  b.H.requestFrame();
  while (popup.rafs.length) popup.rafs.shift()(16);
  const popupLinksAtStop = popup.gl.count('linkProgram');

  b.H.stop();
  assert.equal(b.pendingTasks().length, 0, 'H.stop() cancels all scheduled prewarm timers');
  b.drainTasks(400);
  assert.equal(b.gl.count('linkProgram'), mainLinksAtStop, 'H.stop() prevents any further main linkProgram calls');
  assert.equal(popup.gl.count('linkProgram'), popupLinksAtStop, 'H.stop() prevents any further popup linkProgram calls');
  // Unadopted in-flight prewarm program on main window was deleted on stop
  assert.ok(b.gl.deletedProgs.size >= 1, 'H.stop() deletes unadopted pending prewarm program');
});

test('non-glass idle prewarm warms image/cached-group blit (kind 4) ahead of adaptive text (kinds 7 and 11)', () => {
  const b = makeBrowser({ parallel: true });
  // Frame 1 paints a clipped non-glass home screen: full rounded box (16), full glyph (1), full shadow (2), path (10).
  const box = clippedBasic(0, 0);
  const glyph = clippedBasic(1, 0);
  const shadow = makeInst(2);
  shadow[44] = 1;
  b.H.present(frameOf(box, glyph, shadow, makeInst(10)), 4, 1, 1, 1);
  // Drain only the first 2 idle prewarm links (full kind 0 + next highest priority slot).
  let started = 0;
  let before = b.gl.oneKinds().length;
  for (let i = 0; i < 60 && started < 2; i++) {
    b.runNextTask();
    const now = b.gl.oneKinds().length;
    if (now > before) {
      started += now - before;
      before = now;
    }
  }
  const warmed = b.gl.oneKinds();
  const idx4 = warmed.indexOf(4);
  const idx7 = warmed.indexOf(7);
  const idx11 = warmed.indexOf(11);
  assert.ok(idx4 >= 0, `kind 4 must be warmed within first 2 idle slots; warmed=${JSON.stringify(warmed)}`);
  assert.ok(idx7 < 0 || idx4 < idx7, `kind 4 must precede adaptive text kind 7; warmed=${JSON.stringify(warmed)}`);
  assert.ok(idx11 < 0 || idx4 < idx11, `kind 4 must precede adaptive glyph kind 11; warmed=${JSON.stringify(warmed)}`);
  // Complete the in-flight kind 4 poll so it is ready for immediate adoption.
  b.runNextTask();
  const linksBeforeOpen = b.gl.count('linkProgram');
  const img = makeInst(4);
  img[2] = 240; img[3] = 160;
  assert.equal(b.H.present(frameOf(box, img), 2, 1, 1, 1), 'presented', 'early image/cached-group present never defers');
  assert.equal(b.H.isShaderWaiting(), false, 'early image/cached-group present triggers zero shader wait');
  assert.equal(b.gl.count('linkProgram'), linksBeforeOpen, 'early image/cached-group present links zero new shaders');
});

function fullOneKindsSince(gl, from = 0) {
  return gl.ops.slice(from)
    .filter((op) => op[0] === 'shaderSource' &&
      /^#version 300 es\n#define ONE_KIND -?\d+\n/.test(op[2]) &&
      !op[2].includes('#define MB_ROUND_CLIP') &&
      !op[2].includes('#define MB_PLAIN_CLIP'))
    .map((op) => Number(op[2].match(/#define ONE_KIND (-?\d+)/)[1]));
}

function makeNonKhrGlassFrame() {
  const glass = makeInst(6, 0, -1); glass[7] = 10; glass[11] = 0.5;
  const full6 = makeInst(6, 1, -1); full6[7] = 10; full6[11] = 0.5;
  const lens = makeInst(8); lens[7] = 4;
  const text = makeInst(11, 8); text[28] = 0.5;
  return { glass, full6, lens, text };
}

test('non-KHR hardware idle prewarm warms full glass kinds 11/8/6 one at a time and avoids foreground deferral', () => {
  let ready = true;
  let renderReads = 0;
  const nowRef = { now: 100 };
  const b = makeBrowser({
    parallel: false,
    fenceSync: true,
    nowRef,
    syncStatus: () => ready,
    idleDeadline: () => ({ didTimeout: false, timeRemaining: () => 20 }),
  });
  b.H.renderInfo = () => { renderReads++; return 'Adreno (TM) 740'; };
  const { glass, full6, lens, text } = makeNonKhrGlassFrame();
  assert.equal(b.H.present(frameOf(makeInst(0), glass), 2, 1, 1, 1), 'presented');
  assert.equal(renderReads, 1, 'detectColdDraws reads renderer once');

  // Pace strictly one program in flight at a time under idle budget.
  const preIdleOp = b.gl.ops.length;
  ready = false;
  nowRef.now = b.pendingTasks()[0].due;
  b.runNextTask(); // initial delay timer -> requests idle callback
  b.runNextTask(); // idle callback -> starts full kind 11 only
  assert.deepEqual(fullOneKindsSince(b.gl, preIdleOp), [11], 'first idle slice starts only full kind 11 (no MB_ROUND_CLIP)');
  b.runNextTask(); // fence still unsignaled -> must not start kind 8 yet
  assert.deepEqual(fullOneKindsSince(b.gl, preIdleOp), [11], 'must not start second program while first fence is unsignaled');

  ready = true;
  b.drainTasks(200);
  assert.deepEqual(fullOneKindsSince(b.gl, preIdleOp), [11, 8, 6, 20],
    'non-KHR glass prewarm finishes exact full kinds 11/8/6, then full 20 behind the short regular liquid it draws');
  assert.equal(b.pendingTasks().length, 0, 'stops cleanly after the 3-item cap and its one follow-up');
  assert.equal(renderReads, 1, 'prewarm adds zero extra H.renderInfo() reads');

  // Foreground frame using real full K6/K8/K11 needs zero new links and zero deferral.
  const linksBefore = b.gl.count('linkProgram');
  ready = false;
  assert.equal(b.H.present(frameOf(makeInst(0), glass, full6, lens, text), 5, 1, 1, 1), 'presented');
  assert.equal(b.H.isShaderWaiting(), false);
  assert.equal(b.gl.count('linkProgram'), linksBefore, 'foreground full K6/K8/K11 links zero new shaders');
  b.H.stop();
});

test('non-KHR idle prewarm follows the glass cap with the full variant of each short-clip kind already drawn', () => {
  let ready = true;
  const nowRef = { now: 100 };
  const b = makeBrowser({
    parallel: false,
    fenceSync: true,
    nowRef,
    syncStatus: () => ready,
    idleDeadline: () => ({ didTimeout: false, timeRemaining: () => 20 }),
  });
  b.H.renderInfo = () => 'Apple M5 Max';
  const { glass } = makeNonKhrGlassFrame();
  // A rounded, bordered box (kind 0 kept by basicKind) under plain clips draws with the short kind 0 program.
  const card = makeInst(0, 1);
  assert.equal(b.H.present(frameOf(card, glass), 2, 1, 1, 1), 'presented');
  const op = b.gl.ops.length;
  nowRef.now = b.pendingTasks()[0].due;
  b.drainTasks(300);
  assert.deepEqual(fullOneKindsSince(b.gl, op), [11, 8, 6, 0, 20],
    'after full 11/8/6, warms full 0 and full 20 behind the short programs on screen, in SHORT_KINDS order');
  assert.equal(b.pendingTasks().length, 0, 'stops once no drawn short-clip kind lacks its full program');

  // A menu opening over the page: the same box under an outer clip needs full kind 0.
  const menu = makeInst(0, 1);
  menu[44] = 4;
  const linksBefore = b.gl.count('linkProgram');
  ready = false;
  assert.equal(b.H.present(frameOf(card, glass, menu), 3, 1, 1, 1), 'presented', 'outer-clipped box never defers');
  assert.equal(b.H.isShaderWaiting(), false);
  assert.equal(b.gl.count('linkProgram'), linksBefore, 'outer-clipped box links zero new shaders');

  // A later present schedules nothing more: every follow-up is done.
  ready = true;
  assert.equal(b.H.present(frameOf(card, glass, menu), 4, 1, 1, 1), 'presented');
  assert.equal(b.pendingTasks().length, 0, 'nothing left to warm: a present schedules no task');
  b.drainTasks(50);
  assert.equal(b.gl.count('linkProgram'), linksBefore, 'no further speculative links');
  b.H.stop();
});

test('non-KHR follow-up prewarm picks up a short-clip kind first drawn after the plan finished', () => {
  const nowRef = { now: 100 };
  const b = makeBrowser({
    parallel: false, fenceSync: true, nowRef, syncStatus: () => true,
    idleDeadline: () => ({ didTimeout: false, timeRemaining: () => 20 }),
  });
  b.H.renderInfo = () => 'Apple M5 Max';
  const { glass } = makeNonKhrGlassFrame();
  assert.equal(b.H.present(frameOf(makeInst(0), glass), 2, 1, 1, 1), 'presented');
  const op = b.gl.ops.length;
  nowRef.now = b.pendingTasks()[0].due;
  b.drainTasks(300);
  assert.deepEqual(fullOneKindsSince(b.gl, op), [11, 8, 6, 20]);
  assert.equal(b.pendingTasks().length, 0);

  // A bordered box arrives later: its short kind 0 links in the foreground, then the next present warms full 0.
  nowRef.now += 1000;
  assert.equal(b.H.present(frameOf(makeInst(0, 1), glass), 3, 1, 1, 1), 'presented');
  assert.ok(b.pendingTasks().length >= 1, 'a present after the finished plan schedules the late follow-up');
  const late = b.gl.ops.length;
  nowRef.now = b.pendingTasks()[0].due;
  b.drainTasks(300);
  assert.deepEqual(fullOneKindsSince(b.gl, late), [0], 'only the late kind 0 gets its full variant');
  assert.equal(b.pendingTasks().length, 0);
  b.H.stop();
});

test('non-KHR prewarm frees its 1x1 target when the foreground takes the last follow-up', () => {
  for (const when of ['k20-link-before-poll', 'after-k6-draw-before-next']) {
    const nowRef = { now: 100 };
    const b = makeBrowser({
      parallel: false, fenceSync: true, nowRef, syncStatus: () => true,
      idleDeadline: () => ({ didTimeout: false, timeRemaining: () => 20 }),
    });
    b.H.renderInfo = () => 'Adreno (TM) 740';
    const { glass } = makeNonKhrGlassFrame();
    assert.equal(b.H.present(frameOf(makeInst(0), glass), 2, 1, 1, 1), 'presented');
    // 1x1 targets made by prewarm tasks (not by foreground glass passes).
    let inTask = false;
    const live = new Set();
    const oC = b.gl.gl.createFramebuffer, oD = b.gl.gl.deleteFramebuffer;
    b.gl.gl.createFramebuffer = (...args) => { const fb = oC(...args); if (inTask) live.add(fb); return fb; };
    b.gl.gl.deleteFramebuffer = (fb, ...args) => { live.delete(fb); return oD(fb, ...args); };
    const step = () => { inTask = true; try { return b.runNextTask(); } finally { inTask = false; } };
    const taskDraws = () => b.gl.ops.filter((x) => x[0] === 'drawArraysInstanced').length;
    const op = b.gl.ops.length;
    nowRef.now = b.pendingTasks()[0].due;
    if (when === 'k20-link-before-poll') {
      for (let i = 0; i < 200 && !fullOneKindsSince(b.gl, op).includes(20); i++) { nowRef.now += 100; step(); }
      assert.deepEqual(fullOneKindsSince(b.gl, op), [11, 8, 6, 20], 'K20 follow-up link started, not yet polled');
    } else {
      const before = taskDraws();
      for (let i = 0; i < 200 && taskDraws() - before < 3; i++) { nowRef.now += 100; step(); }
      nowRef.now += 100;
      step(); // K6 draw fence ready: arms the gap before the next item
      assert.deepEqual(fullOneKindsSince(b.gl, op), [11, 8, 6], 'K6 drawn, K20 not started');
    }
    assert.ok(live.size >= 1, `${when}: a 1x1 prewarm target is live`);
    // The foreground draws an outer-clipped regular liquid glass: full K20.
    const clipped = makeNonKhrGlassFrame().glass;
    clipped[44] = 4;
    nowRef.now += 100;
    b.H.present(frameOf(makeInst(0), glass, clipped), 3, 1, 1, 1);
    while (b.runNextRaf()) { /* finish any foreground wait */ }
    for (let i = 0; i < 200 && b.pendingTasks().length; i++) { nowRef.now += 100; step(); }
    assert.equal(b.pendingTasks().length, 0, `${when}: no task left`);
    assert.equal(live.size, 0, `${when}: the 1x1 prewarm target is deleted`);
    assert.equal(fullOneKindsSince(b.gl, op).filter((k) => k === 20).length, 1, `${when}: K20 linked once`);
    b.H.stop();
  }
});

test('non-KHR idle prewarm bounds hidden, no-budget, held touch retries and yields cleanly during foreground wait', () => {
  const { glass, lens } = makeNonKhrGlassFrame();
  for (const mode of ['hidden', 'no-budget', 'did-timeout', 'held-touch']) {
    const b = makeBrowser({
      parallel: false,
      fenceSync: true,
      nowRef: { now: 100 },
      syncStatus: () => true,
      idleDeadline: () => ({
        didTimeout: mode === 'did-timeout',
        timeRemaining: () => (mode === 'no-budget' ? 0 : 20),
      }),
    });
    b.H.renderInfo = () => 'Adreno (TM) 740';
    if (mode === 'hidden') b.win.document.hidden = true;
    assert.equal(b.H.present(frameOf(makeInst(0), glass), 2, 1, 1, 1), 'presented');
    if (mode === 'held-touch') {
      b.canvas.dispatch('pointerdown', { pointerId: 1, clientX: 50, clientY: 50, button: 0, buttons: 1, pointerType: 'touch', preventDefault() {} });
    }
    const opIdx = b.gl.ops.length;
    const ran = b.drainTasks(200);
    assert.equal(b.pendingTasks().length, 0, `${mode}: terminates with 0 pending tasks`);
    assert.ok(ran <= 20, `${mode}: bounded retry count (ran=${ran})`);
    assert.deepEqual(fullOneKindsSince(b.gl, opIdx), [], `${mode}: starts 0 speculative links`);
    b.H.stop();
  }

  // Foreground shaderDeferred wait yields without polling, then resumes via presentCached(true) -> schedulePrewarm.
  let ready = true;
  const nowRef = { now: 100 };
  const b = makeBrowser({
    parallel: false,
    fenceSync: true,
    nowRef,
    syncStatus: () => ready,
    idleDeadline: () => ({ didTimeout: false, timeRemaining: () => 20 }),
  });
  b.H.renderInfo = () => 'Adreno (TM) 740';
  assert.equal(b.H.present(frameOf(makeInst(0), glass), 2, 1, 1, 1), 'presented');
  ready = false;
  assert.equal(b.H.present(frameOf(makeInst(0), glass, lens), 3, 1, 1, 1), 'deferred');
  const waitOp = b.gl.ops.length;
  assert.equal(b.drainTasks(50), 1, 'yields on first tick with zero 8ms polling');
  assert.equal(b.pendingTasks().length, 0);
  assert.deepEqual(fullOneKindsSince(b.gl, waitOp), []);
  ready = true;
  nowRef.now += 20;
  const resumeOp = b.gl.ops.length;
  b.runNextRaf();
  assert.ok(b.pendingTasks().length >= 1, 'schedulePrewarm re-arms after foreground presentCached(true)');
  nowRef.now = b.pendingTasks()[0].due;
  b.drainTasks(200);
  assert.deepEqual(fullOneKindsSince(b.gl, resumeOp), [11, 6, 20], 'resumes remaining full kinds 11 and 6 and follow-up 20 without relinking 8');
  b.H.stop();
});

test('non-KHR idle prewarm handles fence failure with adoption, rejects software/unknown GPUs, and cleans up on context lost', () => {
  const { glass, text } = makeNonKhrGlassFrame();

  // 1. Fence failure stops speculative continuation cleanly; foreground still adopts and presents.
  let failFence = false;
  const clock = { now: 100 };
  const b1 = makeBrowser({
    parallel: false,
    fenceSync: true,
    nowRef: clock,
    syncStatus: () => true,
    fenceReturnsNull: () => failFence,
    idleDeadline: () => ({ didTimeout: false, timeRemaining: () => 20 }),
  });
  b1.H.renderInfo = () => 'Adreno (TM) 740';
  assert.equal(b1.H.present(frameOf(makeInst(0), glass), 2, 1, 1, 1), 'presented');
  failFence = true;
  const op1 = b1.gl.ops.length;
  clock.now = b1.pendingTasks()[0].due;
  b1.drainTasks(50);
  assert.equal(b1.pendingTasks().length, 0, 'fence failure stops speculative prewarm immediately');
  assert.deepEqual(fullOneKindsSince(b1.gl, op1), [11], 'stops after failed first item');
  failFence = false;
  const linksBeforeAdopt = b1.gl.count('linkProgram');
  assert.equal(b1.H.present(frameOf(makeInst(0), glass, text), 3, 1, 1, 1), 'presented');
  assert.equal(b1.gl.count('linkProgram'), linksBeforeAdopt, 'foreground adopts pending full kind 11 with zero relink');
  b1.H.stop();

  // 2. Software and unknown renderers never arm non-KHR prewarm.
  for (const gpu of ['Google SwiftShader', 'llvmpipe', null, '', 'WebGL WebGL']) {
    const b2 = makeBrowser({
      parallel: false,
      fenceSync: true,
      syncStatus: () => true,
      idleDeadline: () => ({ didTimeout: false, timeRemaining: () => 20 }),
    });
    b2.H.renderInfo = () => gpu;
    b2.H.present(frameOf(makeInst(0), glass), 2, 1, 1, 1);
    assert.equal(b2.pendingTasks().length, 0, `renderer=${JSON.stringify(gpu)} must arm 0 prewarm tasks`);
    b2.H.stop();
  }

  // 3. Context lost mid-flight cancels tasks and deletes all created fence syncs.
  let ready3 = true;
  const b3 = makeBrowser({
    parallel: false,
    fenceSync: true,
    syncStatus: () => ready3,
    nowRef: clock,
    idleDeadline: () => ({ didTimeout: false, timeRemaining: () => 20 }),
  });
  b3.H.renderInfo = () => 'Adreno (TM) 740';
  assert.equal(b3.H.present(frameOf(makeInst(0), glass), 2, 1, 1, 1), 'presented');
  ready3 = false;
  clock.now = b3.pendingTasks()[0].due;
  const syncsBefore = b3.gl.createdSyncs.size;
  b3.runNextTask();
  b3.runNextTask();
  assert.ok(b3.gl.createdSyncs.size > syncsBefore, 'in-flight prewarm created a fence sync');
  b3.gl.setLost(true);
  b3.canvas.dispatch('webglcontextlost', { preventDefault() {} });
  b3.drainTasks(20);
  assert.equal(b3.pendingTasks().length, 0, 'context lost cancels prewarm tasks');
  assert.equal(b3.gl.deletedSyncs.size, b3.gl.createdSyncs.size, 'context lost deletes all created fence syncs');
  b3.H.stop();
});

test('non-KHR idle retries park during sustained input or draws and resume on a later present', () => {
  for (const mode of ['held-touch', 'busy-presents']) {
    const nowRef = { now: 100 };
    const b = makeBrowser({
      parallel: false, fenceSync: true, nowRef, syncStatus: () => true,
      idleDeadline: () => ({ didTimeout: false, timeRemaining: () => 20 }),
    });
    b.H.renderInfo = () => 'Adreno (TM) 740';
    const { glass } = makeNonKhrGlassFrame();
    const frame = frameOf(makeInst(0), glass);
    const present = () => assert.equal(b.H.present(frame, 2, 1, 1, 1), 'presented');
    present();
    const op = b.gl.ops.length;
    const touch = { pointerId: 1, clientX: 50, clientY: 50, button: 0, pointerType: 'touch', preventDefault() {} };
    let ran = 0;
    if (mode === 'held-touch') {
      b.canvas.dispatch('pointerdown', { ...touch, buttons: 1 });
      ran = b.drainTasks(200);
      b.canvas.dispatch('pointerup', { ...touch, buttons: 0 });
    } else {
      // Draw every 4 ms. Fire due timers and offer idle 1 ms after each draw.
      for (let i = 0; i < 200 && b.pendingTasks().length; i++) {
        nowRef.now = 104 + 4 * i;
        present();
        nowRef.now++;
        if (b.pendingTasks()[0]?.due <= nowRef.now) { b.runNextTask(); ran++; }
        if (b.pendingTasks()[0]?.kind === 'idle') { b.runNextTask(); ran++; }
      }
    }
    assert.equal(ran, 16, mode);
    assert.equal(b.pendingTasks().length, 0, mode);
    assert.deepEqual(fullOneKindsSince(b.gl, op), [], mode);
    nowRef.now += 5000;
    assert.equal(b.drainTasks(), 0, 'elapsed time alone cannot resume prewarm');
    present();
    assert.equal(b.pendingTasks().length, 1, mode);
    nowRef.now = b.pendingTasks()[0].due;
    b.drainTasks();
    assert.deepEqual(fullOneKindsSince(b.gl, op), [11, 8, 6, 20], mode);
    assert.equal(b.pendingTasks().length, 0, mode);
    b.H.stop();
  }
});

test('non-KHR glass links wait for 80 ms of quiet across a three-second animation', () => {
  for (const budget of [6, 3]) {
    let remaining = budget;
    const nowRef = { now: 100 };
    const b = makeBrowser({
      parallel: false, fenceSync: true, nowRef, syncStatus: () => true,
      idleDeadline: () => ({ didTimeout: false, timeRemaining: () => remaining }),
    });
    b.H.renderInfo = () => 'Adreno (TM) 740';
    const frame = frameOf(makeInst(0), makeNonKhrGlassFrame().glass);
    const present = () => assert.equal(b.H.present(frame, 2, 1, 1, 1), 'presented');
    const offerIdle = () => {
      if (b.pendingTasks()[0]?.due <= nowRef.now) b.runNextTask();
      if (b.pendingTasks()[0]?.kind === 'idle') b.runNextTask();
    };
    present();
    const op = b.gl.ops.length;
    for (let i = 1; i <= 180; i++) {
      nowRef.now = 100 + i * 1000 / 60;
      present();
      nowRef.now += 10;
      offerIdle();
    }
    assert.deepEqual(fullOneKindsSince(b.gl, op), [], `no links at 60 Hz with ${budget} ms idle`);
    remaining = 6;
    nowRef.now = 3100 + 79;
    offerIdle();
    assert.deepEqual(fullOneKindsSince(b.gl, op), [], 'still too early');
    nowRef.now = Math.max(3100 + 80, b.pendingTasks()[0]?.due ?? 0);
    offerIdle();
    assert.deepEqual(fullOneKindsSince(b.gl, op), [11]);
    b.drainTasks();
    assert.deepEqual(fullOneKindsSince(b.gl, op), [11, 8, 6, 20]);
    b.H.stop();
  }
});

test('non-KHR idle links reject negative and zero quiet time and start at 80 ms', () => {
  for (const gap of [-1, 0, 79, 80]) {
    const nowRef = { now: 100 };
    const b = makeBrowser({
      parallel: false, fenceSync: true, nowRef, syncStatus: () => true,
      idleDeadline: () => ({ didTimeout: false, timeRemaining: () => 6 }),
    });
    b.H.renderInfo = () => 'Adreno (TM) 740';
    const frame = frameOf(makeInst(0), makeNonKhrGlassFrame().glass);
    assert.equal(b.H.present(frame, 2, 1, 1, 1), 'presented');
    const op = b.gl.ops.length;
    nowRef.now = b.pendingTasks()[0].due;
    b.runNextTask();
    assert.equal(b.H.present(frame, 2, 1, 1, 1), 'presented');
    nowRef.now += gap;
    b.runNextTask();
    assert.deepEqual(fullOneKindsSince(b.gl, op), gap === 80 ? [11] : [], `gap=${gap}`);
    b.H.stop();
  }
});

test('KHR idle prewarm flushes each kind, post and adaptive link immediately before its first poll', () => {
  let completeNow = true;
  const b = makeBrowser({ parallel: true, completionStatus: () => completeNow });
  b.H.present(frameOf(makeInst(0)), 1, 1, 1, 1);
  assert.equal(b.gl.count('flush'), 0, 'first paint on KHR path emits no prewarm flush');

  completeNow = false;
  const opBeforeFirst = b.gl.ops.length;
  b.runNextTask(); // starts first prewarm program (kind 0)
  const opsFirst = b.gl.ops.slice(opBeforeFirst);
  const linkIdx = opsFirst.findIndex((op) => op[0] === 'linkProgram');
  const flushIdx = opsFirst.findIndex((op) => op[0] === 'flush');
  const pollIdx = opsFirst.findIndex((op) => op[0] === 'getProgramParameter' && op[2] === 0x91b1);
  assert.ok(linkIdx >= 0, 'started first prewarm link');
  assert.ok(flushIdx > linkIdx, 'flushed command buffer right after KHR prewarm linkProgram');
  assert.equal(pollIdx, -1, 'flushed before any COMPLETION_STATUS_KHR poll');
  assert.equal(b.gl.count('flush'), 1, 'exactly one flush for the first prewarm link');

  // Polling while still compiling must not emit extra flushes.
  b.runNextTask();
  assert.equal(b.gl.count('flush'), 1, 'polling COMPLETION_STATUS_KHR does not emit extra flushes');

  // Drain the full prewarm plan (kind + post + adaptive) and verify exact 1:1 link->flush pairing.
  completeNow = true;
  b.drainTasks(400);
  assert.equal(b.gl.count('flush'), PREWARM_TOTAL, 'every KHR prewarm link (kind, post, adaptive) flushes once');
  let sawLink = 0;
  let sawFlushAfterLink = 0;
  for (let i = opBeforeFirst; i < b.gl.ops.length; i++) {
    const op = b.gl.ops[i];
    if (op[0] === 'linkProgram') {
      sawLink++;
      const nextFlush = b.gl.ops.slice(i + 1).findIndex((x) => x[0] === 'flush');
      const nextPoll = b.gl.ops.slice(i + 1).findIndex((x) => x[0] === 'getProgramParameter' && x[2] === 0x91b1);
      assert.ok(nextFlush >= 0 && (nextPoll < 0 || nextFlush < nextPoll), `link #${sawLink} flushed before first poll`);
      sawFlushAfterLink++;
    }
  }
  assert.equal(sawFlushAfterLink, PREWARM_TOTAL);
  b.H.stop();
});

test('non-KHR fence-backed idle prewarm flushes strictly once per link and once per 1x1 draw via issueFence (no double flush)', () => {
  const nowRef = { now: 100 };
  const b = makeBrowser({
    parallel: false, fenceSync: true, nowRef, syncStatus: () => true,
    idleDeadline: () => ({ didTimeout: false, timeRemaining: () => 6 }),
  });
  b.H.renderInfo = () => 'Adreno (TM) 740';
  const frame = frameOf(makeInst(0), makeNonKhrGlassFrame().glass);
  assert.equal(b.H.present(frame, 2, 1, 1, 1), 'presented');
  const flushesBefore = b.gl.count('flush');
  const drawsBefore = b.gl.count('drawArraysInstanced');
  const op = b.gl.ops.length;
  nowRef.now = b.pendingTasks()[0].due;
  b.runNextTask();
  nowRef.now += 80;
  b.drainTasks(100);
  assert.deepEqual(fullOneKindsSince(b.gl, op), [11, 8, 6, 20]);
  assert.equal(b.gl.count('drawArraysInstanced') - drawsBefore, 4, 'non-KHR prewarm issues one 1x1 first-use draw for each of K11/K8/K6/K20');
  assert.equal(b.gl.count('flush') - flushesBefore, 8, 'non-KHR prewarm flushes once per fenced link and once per fenced 1x1 draw without duplicating');
  b.H.stop();
});

test('non-KHR hardware idle prewarm runs 1x1 drawFirstUse for K11/K8/K6 with reused FBO, waits for idle budget, yields during animation, preserves cv, and fails open', () => {
  let ready = true;
  let idleBudget = 20;
  let idleTimedOut = false;
  const nowRef = { now: 100 };
  const b = makeBrowser({
    parallel: false, fenceSync: true, nowRef,
    syncStatus: () => ready,
    idleDeadline: () => ({ didTimeout: idleTimedOut, timeRemaining: () => idleBudget }),
  });
  b.H.renderInfo = () => 'Adreno (TM) 740';
  const { glass } = makeNonKhrGlassFrame();
  assert.equal(b.H.present(frameOf(makeInst(0), glass), 2, 1, 1, 1), 'presented');

  let createdFbs = 0, deletedFbs = 0;
  const origCreateFb = b.gl.gl.createFramebuffer;
  const origDeleteFb = b.gl.gl.deleteFramebuffer;
  b.gl.gl.createFramebuffer = (...args) => { createdFbs++; return origCreateFb(...args); };
  b.gl.gl.deleteFramebuffer = (...args) => { deletedFbs++; return origDeleteFb(...args); };
  const op = b.gl.ops.length;

  // Start link #1 (K11), let its link fence signal, then verify phase='draw' waits for requestIdleCallback budget
  // and yields while animating (<80ms quiet).
  ready = false;
  nowRef.now = b.pendingTasks()[0].due;
  b.runNextTask(); // initial delay -> requestIdleCallback
  b.runNextTask(); // starts K11 link
  ready = true;
  nowRef.now += 16;
  b.runNextTask(); // polls link fence -> ready, sets prewarmNeedIdle and schedules idle slice

  // 1) Insufficient idle budget during phase='draw' must NOT execute 1x1 drawFirstUse.
  const drawsBeforeDrawPhase = b.gl.count('drawArraysInstanced');
  idleBudget = 1;
  nowRef.now += 100;
  b.runNextTask(); // consumes prewarmNeedIdle -> arms requestIdleCallback
  b.runNextTask(); // idle slice with budget=1 < 4 -> yields without drawing
  assert.equal(b.gl.count('drawArraysInstanced'), drawsBeforeDrawPhase, 'phase=draw must wait for sufficient requestIdleCallback budget');

  // 2) Active animation (<80ms quiet) must NOT execute 1x1 drawFirstUse even with ample budget.
  idleBudget = 20;
  assert.equal(b.H.present(frameOf(makeInst(0), glass), 2, 1, 1, 1), 'presented');
  const drawsAfterAnim = b.gl.count('drawArraysInstanced');
  nowRef.now += 16; // only 16ms since last present (< 80ms quiet window)
  b.runNextTask(); // retry timer -> requests idle callback
  b.runNextTask(); // idle slice sees sincePresent=16 < 80 -> yields
  assert.equal(b.gl.count('drawArraysInstanced'), drawsAfterAnim, '1x1 prewarm draw must not run during active animation');

  // 3) After 80ms quiet with idle budget, K11/K8/K6 and follow-up K20 complete link + 1x1 draw reusing a single 1x1 FBO.
  nowRef.now += 100;
  b.drainTasks(200);
  assert.deepEqual(fullOneKindsSince(b.gl, op), [11, 8, 6, 20]);
  assert.equal(b.gl.count('drawArraysInstanced') - drawsAfterAnim, 4, 'exact 4 offscreen 1x1 draws for K11/K8/K6/K20');
  assert.equal(createdFbs, 1, 'reuses a single 1x1 offscreen FBO across all 4 draws');
  assert.equal(deletedFbs, 1, 'frees the reused 1x1 FBO once the plan and its follow-up complete');

  // Verify cv/main state was not corrupted: a follow-up partial dirty present succeeds cleanly.
  b.H.renderDirty(0, 0, 10, 10);
  assert.equal(b.H.present(frameOf(makeInst(0), glass), 2, 1, 1, 1), 'presented');
  b.H.stop();

  // Fail-open check: throwing during 1x1 draw stops speculative prewarm without throwing or breaking foreground present,
  // and frees any allocated 1x1 prewarmTarget on stop/cleanup.
  const now2 = { now: 100 };
  const b2 = makeBrowser({
    parallel: false, fenceSync: true, nowRef: now2,
    syncStatus: () => true,
    idleDeadline: () => ({ didTimeout: false, timeRemaining: () => 20 }),
  });
  b2.H.renderInfo = () => 'Adreno (TM) 740';
  assert.equal(b2.H.present(frameOf(makeInst(0), glass), 2, 1, 1, 1), 'presented');
  let c2 = 0, d2 = 0;
  const oC2 = b2.gl.gl.createFramebuffer, oD2 = b2.gl.gl.deleteFramebuffer;
  b2.gl.gl.createFramebuffer = (...args) => { c2++; return oC2(...args); };
  b2.gl.gl.deleteFramebuffer = (...args) => { d2++; return oD2(...args); };
  const origDraw = b2.gl.gl.drawArraysInstanced;
  let throwOnce = true;
  b2.gl.gl.drawArraysInstanced = (...args) => {
    if (throwOnce) { throwOnce = false; throw new Error('driver draw error'); }
    return origDraw(...args);
  };
  now2.now = b2.pendingTasks()[0].due;
  assert.doesNotThrow(() => b2.drainTasks(100));
  assert.equal(c2, 1, 'created 1x1 prewarm FBO before throw');
  assert.equal(d2, 1, 'freed 1x1 prewarm FBO on fail-open stopNonKhrPrewarm');
  assert.equal(b2.H.present(frameOf(makeInst(0), glass), 2, 1, 1, 1), 'presented');
  b2.H.stop();
});

test('KHR idle prewarm tolerates a throwing gl.flush without dropping the poll or link', () => {
  const b = makeBrowser({ parallel: true, completionStatus: () => true });
  let flushCalls = 0;
  b.gl.gl.flush = () => { flushCalls++; throw new Error('flush failed'); };
  b.H.present(frameOf(makeInst(0)), 1, 1, 1, 1);
  assert.doesNotThrow(() => b.drainTasks(400));
  assert.equal(flushCalls, PREWARM_TOTAL, 'attempted flush once per KHR prewarm link');
  assert.deepEqual(b.gl.oneKinds(), PREWARM_KINDS);
  assert.deepEqual(b.gl.postModes(), PREWARM_POST_MODES);
  b.H.stop();
});

test('partial draws omit a disjoint opacity layer that holds words, not one that holds a picture or a capture', () => {
  const b = makeBrowser({ webdriver: true });
  const open = makeInst(14); open[6] = 1;
  const close = makeInst(15);
  const box = makeInst(0), glyph = makeInst(1), ramp = makeInst(16);
  const words = Array.from({ length: 24 }, () => glyph);
  const layer = [open, box, ramp, ...words, close];
  function draws(items, x) {
    const frame = frameOf(...items);
    b.H.renderDirty(0, 0, 200, 150);
    b.H.present(frame, items.length, 1, 1, 1);
    const before = b.gl.count('drawArraysInstanced');
    b.H.renderDirty(x, 20, 4, 4);
    b.H.present(frame, items.length, 1, 1, 1);
    return b.gl.count('drawArraysInstanced') - before;
  }
  assert.equal(draws(layer, 90), 0);
  assert.ok(draws(layer, 20) > 0);
  const cutClose = close.slice(); cutClose.set([10, 10, 80, 80], 60);
  assert.equal(draws([open, box, makeInst(11), cutClose], 90), 0);
  // A group left empty draws nothing, on a part it meets and on a whole frame.
  assert.equal(draws([open, close], 20), 0);
  const picture = makeInst(4); picture[20] = 7;
  assert.ok(draws([open, box, picture, close], 90) > 0);
  const glass = makeInst(8);
  assert.ok(draws([open, box, glass, close], 90) > 0);
  // Past the lookahead the layer is drawn as before.
  assert.ok(draws([open, ...Array.from({ length: 70 }, () => glyph), close], 90) > 0);
});

test('shader prewarm and scroll idle prewarm coexist in an unfiltered requestIdleCallback queue', () => {
  const b = makeBrowser({
    parallel: true,
    completionStatus: () => true,
    separateIdlePrewarm: false,
    idleDeadline: () => ({ didTimeout: false, timeRemaining: () => 20 }),
  });
  const steps = [];
  b.H.setIdlePrewarm((step) => {
    steps.push(step);
    return step < 4 ? 1 : 0;
  });
  assert.equal(b.H.present(frameOf(makeInst(0)), 1, 1, 1, 1), 'presented');
  assert.doesNotThrow(() => b.drainTasks(400));
  assert.deepEqual(steps, [0, 1, 2, 3, 4], 'scroll idle prewarm completed all steps alongside shader prewarm');
  assert.deepEqual(b.gl.oneKinds(), PREWARM_KINDS, 'shader prewarm linked all kinds alongside scroll idle prewarm');
  assert.deepEqual(b.gl.postModes(), PREWARM_POST_MODES, 'shader prewarm linked all post modes alongside scroll idle prewarm');
  b.H.stop();
});

const LAYER_TEX = 12582912;
// A page that shows layers, its GPU's answers in the test's hands: `linked`, whether the programs asked for since the
// first frame are compiled; `reached`, whether the GPU process has come to the fences; `room(w, h)`, whether a texture
// gets its memory (its framebuffer incomplete where not; GL's one error for all is `b.gl.setError`'s).
function layerPage({ webdriver = false, parallel = true } = {}) {
  const on = { linked: true, reached: true, room: () => true };
  const nowRef = { now: 1000 };
  const b = makeBrowser({
    parallel, fenceSync: true, webdriver, nowRef, useIdle: false,
    completionStatus: () => on.linked, syncStatus: (sy) => (typeof on.reached === 'function' ? on.reached(sy) : on.reached), room: (w, h) => on.room(w, h),
  });
  const lost = [], ready = [];
  b.H.setOutside((kind, id) => { if (kind === 27) lost.push(id); if (kind === 31) ready.push(id); });
  const box = makeInst(0); box.set([6, 6, 6, 6], 36);
  const shows = (...ids) => frameOf(...ids.map((id) => makeInst(4, 0, LAYER_TEX + id)));
  const present = (buf) => b.H.present(buf, buf.length / INST, 1, 1, 1);
  assert.equal(present(frameOf(box, makeInst(4, 0, LAYER_TEX + 99))), 'presented');
  const waits = () => b.H.gpuWaits()[1];
  // (what a page's timers do: the layers' own among them)
  const timers = () => {
    const due = b.pendingTasks().filter((t) => t.kind === 'timeout' && t.delay <= 10);
    for (const t of due) { t.ran = true; t.fn(); }
    return due.length;
  };
  const layerDraws = () => b.gl.drawnIn.filter((fb) => fb).length;
  const render = (id, w, h, ...insts) => b.H.layerRender(id, w, h, 2, frameOf(...insts), insts.length);
  return { b, on, nowRef, lost, ready, box, shows, present, waits, timers, layerDraws, render };
}

test('a layer whose programs are not compiled is not waited for: the frame that shows it is held, then both are drawn', () => {
  const p = layerPage();
  p.render(5, 64, 64, p.box);
  p.timers();
  assert.equal(p.present(p.shows(5)), 'presented');
  const drawn = p.layerDraws(), waits = p.waits(), all = p.b.gl.drawnIn.length;
  p.on.linked = false;
  assert.equal(p.render(5, 64, 64, p.box, makeInst(1)), 1, 'taken');
  assert.ok(p.b.gl.oneKinds().includes(1), 'its program is being compiled');
  assert.equal(p.present(p.shows(5)), 'deferred');
  p.nowRef.now += 16;
  p.b.runNextRaf();
  assert.equal(p.waits() - waits, 0, 'nothing in these frames waited for the GPU process');
  assert.equal(p.b.gl.drawnIn.length, all, 'nothing drawn: the picture before stays up');
  p.on.linked = true;
  p.nowRef.now += 16;
  p.b.runNextRaf();
  assert.equal(p.layerDraws() - drawn, 2, 'the layer, its box and its word');
  assert.equal(p.b.gl.drawnIn.at(-1) ?? null, null, 'then the page');
  assert.equal(p.b.H.isShaderWaiting(), false);
  assert.deepEqual(p.lost, []);
});

test('the instances of a layer that waits are its own: the caller writes over them at once', () => {
  const p = layerPage();
  p.on.linked = false;
  const buf = frameOf(p.box, makeInst(1), p.box);
  const sent = [];
  const upload = p.b.gl.gl.texSubImage2D;
  p.b.gl.gl.texSubImage2D = (...a) => { if (a[8]?.length) sent.push(a[8][a[9] || 0]); return upload(...a); };
  p.b.H.layerRender(5, 64, 64, 2, buf, 3);
  buf.fill(-77);
  assert.equal(p.present(p.shows(5)), 'deferred');
  p.timers();
  p.on.linked = true;
  p.b.runNextRaf();
  assert.equal(p.b.H.isShaderWaiting(), false);
  assert.ok(sent.length > 0);
  assert.ok(!sent.includes(-77), 'as they were when asked for');
});

test('the memory of a layer is asked about between frames, once; a normal frame waits for nothing', () => {
  const p = layerPage();
  const start = p.waits(), draws = p.layerDraws();
  p.on.reached = false;
  assert.equal(p.render(5, 64, 64, p.box), 1);
  assert.equal(p.present(p.shows(5)), 'deferred', 'not known yet');
  p.timers();
  p.b.runNextRaf();
  assert.equal(p.waits(), start, 'not asked before the GPU process has come to it');
  assert.equal(p.layerDraws(), draws);
  p.on.reached = true;
  p.timers();
  const asked = p.waits();
  assert.equal(asked - start, 2, 'the error and the framebuffer');
  p.b.runNextRaf();
  assert.equal(p.layerDraws(), draws + 1);
  assert.equal(p.b.H.isShaderWaiting(), false);
  // (another as large: not known either, and its frame held no longer than that takes)
  const before = p.waits();
  assert.equal(p.render(6, 64, 64, p.box), 1);
  assert.equal(p.present(p.shows(6)), 'deferred');
  assert.equal(p.waits(), before);
  p.timers();
  const known = p.waits();
  p.b.runNextRaf();
  assert.equal(p.b.H.isShaderWaiting(), false);
  // (drawn again in the one it has: shown at once)
  for (let k = 0; k < 3; k++) {
    const drawn = p.layerDraws();
    assert.equal(p.render(6, 64, 64, p.box), 1);
    assert.equal(p.present(p.shows(6)), 'presented');
    assert.equal(p.layerDraws(), drawn + 1);
    p.timers();
  }
  assert.equal(p.waits(), known, 'a normal frame waits for nothing');
});

test('no room for a layer: its frame is never drawn, the app is told, and its next frame is', async () => {
  const p = layerPage();
  p.on.room = () => false;
  assert.equal(p.render(5, 64, 64, p.box), 1);
  assert.equal(p.present(p.shows(5)), 'deferred');
  const all = p.b.gl.drawnIn.length;
  p.timers();
  await flushMicrotasks();
  assert.deepEqual(p.lost, [5]);
  p.b.runNextRaf();
  assert.equal(p.b.gl.drawnIn.length, all, 'the frame made with it is not drawn without it');
  // (the app asks again: told at once, nothing made)
  const made = p.b.gl.count('layerStorage');
  assert.equal(p.render(5, 64, 64, p.box), 0);
  assert.equal(p.b.gl.count('layerStorage'), made);
  assert.equal(p.present(frameOf(p.box)), 'presented');
  assert.ok(p.b.gl.drawnIn.length > all);
  assert.deepEqual(p.lost, [5], 'told once');
  // (one that fits is made; as large a one again later)
  assert.equal(p.render(6, 32, 32, p.box), 1);
  p.b.H.layerDestroy(6);
  p.on.room = () => true;
  p.nowRef.now += 10001;
  assert.equal(p.render(5, 64, 64, p.box), 1);
});

test('out of memory said of something, the layers whole: none is kept, but as large ones are refused only when it is said again at once', async () => {
  const OOM = 0x0505;
  // (what GL says as each layer asked for is asked about, how long after the one before; what the app gets for the next)
  for (const [said, next] of [
    [[[OOM, 0]], 1],
    [[[OOM, 0], [OOM, 999]], 0],
    [[[OOM, 0], [OOM, 1000]], 1],
    [[[OOM, 0], [0, 100], [OOM, 1000]], 1],
    [[[0x0502, 0], [0x0502, 100]], 1],
  ]) {
    const p = layerPage(), lost = [];
    let id = 4;
    for (const [err, ms] of said) {
      p.nowRef.now += ms;
      assert.equal(p.render(++id, 64, 64, p.box), 1);
      const waits = p.waits();
      p.b.gl.setError(err);
      assert.equal(p.present(p.shows(id)), 'deferred');
      assert.equal(p.waits(), waits, 'not asked as it draws');
      const all = p.b.gl.drawnIn.length;
      p.timers();
      if (err === OOM) lost.push(id);
      await flushMicrotasks();
      assert.deepEqual(p.lost, lost);
      for (let n = p.b.mainRafs.filter((r) => !r.cancelled && !r.ran).length; n > 0; n--) p.b.runNextRaf();
      assert.equal(p.b.gl.drawnIn.length > all, err !== OOM, 'never drawn with nothing where the layer was');
      assert.equal(p.present(frameOf(p.box)), 'presented');
      if (err !== OOM) p.b.H.layerDestroy(id);
    }
    assert.equal(p.render(++id, 64, 64, p.box), next, JSON.stringify(said));
  }
  // (one asked for and drawn at once: told by the answer)
  const p = layerPage({ webdriver: true });
  p.b.gl.setError(OOM);
  assert.equal(p.render(5, 64, 64, p.box), 0);
  assert.equal(p.render(5, 64, 64, p.box), 1);
});

test('one layer there is no room for, others whole: all of them are let go, only as large a one is refused', async () => {
  const p = layerPage();
  p.on.room = (w) => w < 640;
  p.render(5, 640, 640, p.box);
  p.render(6, 64, 64, p.box);
  p.b.gl.setError(0x0505);
  p.timers();
  await flushMicrotasks();
  assert.deepEqual(p.lost, [5, 6]);
  assert.deepEqual([p.render(5, 640, 640, p.box), p.render(6, 64, 64, p.box)], [0, 1]);
  p.timers();
  assert.equal(p.present(p.shows(6)), 'presented');
});

test('an app that makes no other frame gets the one it made, a second after its layer was refused', async () => {
  const p = layerPage();
  p.on.room = () => false;
  p.render(5, 64, 64, p.box);
  p.present(p.shows(5));
  p.timers();
  await flushMicrotasks();
  const rafs = () => { for (let n = p.b.mainRafs.filter((r) => !r.cancelled && !r.ran).length; n > 0; n--) p.b.runNextRaf(); };
  p.nowRef.now += 900;
  rafs();
  assert.equal(p.b.H.isShaderWaiting(), true);
  p.nowRef.now += 101;
  rafs();
  assert.equal(p.b.H.isShaderWaiting(), false);
});

test('where frames are not held a layer is drawn, or refused, as it is asked for', async () => {
  const p = layerPage({ webdriver: true });
  const draws = p.layerDraws();
  assert.equal(p.render(5, 64, 64, p.box), 1);
  assert.equal(p.layerDraws(), draws + 1);
  p.on.room = () => false;
  assert.equal(p.render(6, 64, 64, p.box), 0);
  assert.equal(p.layerDraws(), draws + 1);
  await flushMicrotasks();
  assert.deepEqual(p.lost, [], 'told by the answer');
  assert.equal(p.present(frameOf(p.box)), 'presented');
});

test('a layer of another size every frame holds the picture for the first of them alone', () => {
  const p = layerPage();
  p.on.reached = false;
  const said = [];
  for (let k = 0; k < 4; k++) {
    assert.equal(p.render(5, 64 + k, 64, p.box), 1);
    said.push(p.present(p.shows(5)));
    p.nowRef.now += 16;
  }
  assert.deepEqual(said, ['deferred', 'presented', 'presented', 'presented']);
  // (one that stood: held once again)
  p.nowRef.now += 100;
  p.render(5, 80, 64, p.box);
  assert.equal(p.present(p.shows(5)), 'deferred');
});

test('a frame that shows no layer that waits is not held, and the app is told once each may be shown', async () => {
  const p = layerPage();
  const { H } = p.b;
  p.render(4, 64, 64, p.box);
  p.present(p.shows(4));
  p.timers();
  p.b.runNextRaf();
  p.on.linked = false;
  p.on.reached = false;
  assert.equal(p.render(5, 64, 64, p.box, makeInst(1)), 1);
  assert.equal(p.render(6, 64, 64, p.box), 1);
  assert.equal(p.render(7, 64, 64, p.box), 1);
  assert.deepEqual([4, 5, 6, 99].map(H.layerReady), [1, 0, 0, 0], 'one there is, two that wait, none');
  const live = p.shows(4), start = p.waits();
  for (let k = 0; k < 3; k++) {
    assert.equal(p.present(live), 'presented', 'drawn live meanwhile');
    p.timers();
    p.nowRef.now += 16;
  }
  assert.equal(p.waits(), start);
  p.on.reached = true;
  p.timers();
  p.timers();
  p.present(live);
  await flushMicrotasks();
  assert.deepEqual(p.ready, [6], 'one with nothing left to wait for, not behind one that has');
  p.on.linked = true;
  p.present(live);
  await flushMicrotasks();
  assert.deepEqual(p.ready, [6, 5], 'those asked about');
  assert.deepEqual([5, 6, 7].map(H.layerReady), [1, 1, 1]);
  p.present(p.shows(5, 6, 7));
  assert.equal(H.isShaderWaiting(), false);
  await flushMicrotasks();
  assert.deepEqual(p.ready, [6, 5], 'told once');
  p.on.linked = false;
  p.render(5, 64, 64, makeInst(2));
  p.on.linked = true;
  p.present(live);
  await flushMicrotasks();
  assert.equal(H.layerReady(5), 1);
  assert.deepEqual(p.ready, [6, 5], 'not asked about since');
});

test('two layers drawn from each other do not wait for each other', () => {
  const p = layerPage();
  p.render(5, 64, 64, p.box);
  p.render(6, 64, 64, p.box);
  p.present(p.shows(5, 6));
  p.timers();
  p.timers();
  p.b.runNextRaf();
  const draws = p.layerDraws();
  p.on.linked = false;
  p.render(5, 64, 64, makeInst(1), makeInst(4, 0, LAYER_TEX + 6));
  p.render(6, 64, 64, makeInst(4, 0, LAYER_TEX + 5));
  p.render(5, 64, 64, makeInst(1), makeInst(4, 0, LAYER_TEX + 6));
  assert.equal(p.layerDraws(), draws);
  p.on.linked = true;
  assert.equal(p.present(p.shows(5, 6)), 'presented');
  assert.ok(p.layerDraws() - draws >= 2);
});

test('no room for a layer the app does without meanwhile: no frame is held for it', async () => {
  const p = layerPage();
  p.on.room = () => false;
  p.render(5, 64, 64, p.box);
  assert.equal(p.b.H.layerReady(5), 0);
  assert.equal(p.present(frameOf(p.box)), 'presented');
  // (held for its own programs as the layer is refused: drawn once they are there. So too one made after the app was
  // told, whatever it shows)
  const drawn = () => {
    p.on.linked = true;
    p.nowRef.now += 16;
    p.b.runNextRaf();
    p.b.runNextRaf();
    return !p.b.H.isShaderWaiting();
  };
  p.on.linked = false;
  assert.equal(p.present(frameOf(p.box, makeInst(1))), 'deferred');
  p.timers();
  await flushMicrotasks();
  assert.deepEqual([p.lost, p.ready], [[5], []]);
  assert.equal(p.b.H.layerReady(5), 0);
  assert.ok(drawn());
  p.on.linked = false;
  assert.equal(p.present(frameOf(makeInst(2), makeInst(4, 0, LAYER_TEX + 5))), 'deferred');
  assert.ok(drawn());
});

test('a layer wanted by something else than a frame is drawn there and then, those before it too', () => {
  const p = layerPage();
  p.on.linked = false;
  p.on.reached = false;
  assert.equal(p.render(5, 64, 64, p.box, makeInst(1)), 1);
  assert.equal(p.render(6, 64, 64, makeInst(4, 0, LAYER_TEX + 5)), 1);
  assert.equal(p.render(7, 64, 64, p.box), 1);
  const draws = p.layerDraws();
  assert.equal(p.b.H.layerReadRgba(6, new Uint8Array(64 * 64 * 4)), 64 * 64 * 4);
  assert.equal(p.layerDraws() - draws, 3, 'the one it shows and itself, not the last');
  p.b.H.layerDestroy(7);
  p.on.linked = true;
  assert.equal(p.present(p.shows(6)), 'presented');
  assert.equal(p.layerDraws() - draws, 3, 'none drawn twice, none let go drawn');
  // (one there turns out to be no room for is not read)
  p.on.reached = false;
  p.on.room = () => false;
  assert.equal(p.render(8, 640, 640, p.box), 1);
  assert.equal(p.b.H.layerReadRgba(8, new Uint8Array(640 * 640 * 4)), 0);
});

// A page whose layer `id` waits, and how many times a layer was drawn since.
function waitingPage(id, ...insts) {
  const p = layerPage();
  p.on.linked = false;
  assert.equal(p.render(id, 64, 64, ...insts, makeInst(1)), 1);
  const draws = p.layerDraws();
  assert.equal(draws, 0, 'it waits');
  return { ...p, drawn: () => p.layerDraws() - draws };
}
const glyphAt = (kind, x, y, w, h) => { const g = makeInst(kind); g.set([x, y, w, h], 12); return g; };

test('a glyph is put over in the atlas only once the layers that wait and show it are drawn', () => {
  for (const kind of [1, 3, 7, 11]) {
    const p = waitingPage(5, glyphAt(kind, 100, 40, 20, 30));
    const { H, gl } = p.b, put = gl.gl.texSubImage3D, at = [];
    gl.gl.texSubImage3D = (...a) => { at.push(p.drawn() > 0); return put?.(...a); };
    // (beside it, each side, and on another page: nothing is waited for)
    const waits = p.waits();
    for (const [x, y] of [[80, 40], [120, 40], [100, 20], [100, 70]]) assert.equal(H.atlasPut(x, y, 20, y < 40 ? 20 : 30, new Uint8Array(600)), true);
    assert.deepEqual([p.drawn() > 0, p.waits() - waits], [false, 0]);
    assert.equal(H.atlasPut(119, 69, 4, 4, new Uint8Array(16)), true);
    assert.deepEqual(at, [false, false, false, false, true], 'drawn before the last is put');
    const once = p.drawn();
    H.atlasPut(100, 40, 20, 30, new Uint8Array(600));
    assert.equal(p.drawn(), once, 'once');
  }
});

test('a page of the atlas is given back only once the layers that wait and show a glyph on it are drawn', () => {
  for (const y of [4095, 4096]) {
    const p = layerPage();
    assert.equal(p.b.H.atlasPages(false, 2), true);
    p.on.linked = false;
    p.render(5, 64, 64, glyphAt(1, 0, y, 20, 1));
    assert.equal(p.b.H.atlasPages(false, 1), true);
    assert.equal(p.layerDraws() > 0, y === 4096);
  }
});

test('a picture or a stream is let go only once the layers that wait and show it are drawn', () => {
  for (const [open, close, base] of [
    [(H) => H.imageLoadBytes(new Uint8Array(4), 0), (H, id) => H.imageFree(id), 0],
    [(H) => H.streamOpen(), (H, id) => H.streamClose(id), 4194304],
  ]) {
    const p = layerPage(), { H } = p.b, id = open(H), other = open(H);
    p.on.linked = false;
    p.render(5, 64, 64, makeInst(4, 0, base + id), makeInst(1));
    close(H, other);
    assert.equal(p.layerDraws(), 0);
    close(H, id);
    assert.ok(p.layerDraws() > 0);
  }
});

test('a layer is let go, made of another size, or for a snapshot drawn again only once those that show it are drawn', () => {
  const SNAP = 1048576, VIEW_SNAP = 2097151;
  for (const [id, over, first] of [
    [6, (p) => p.b.H.layerDestroy(5), true],
    [6, (p) => p.render(5, 32, 64, p.box), true],
    [6, (p) => p.render(5, 64, 64, p.box), false],
    [6, (p) => p.b.H.layerUploadRgba(5, 64, 64, new Uint8Array(64 * 64 * 4)), false],
    [SNAP, (p) => p.render(5, 64, 64, p.box), true],
    [VIEW_SNAP, (p) => p.render(5, 64, 64, p.box), true],
    [VIEW_SNAP + 1, (p) => p.render(5, 64, 64, p.box), false],
    [SNAP, (p) => p.b.H.layerUploadRgba(5, 64, 64, new Uint8Array(64 * 64 * 4)), true],
  ]) {
    const p = layerPage(), { H } = p.b;
    p.render(5, 64, 64, p.box);
    p.present(p.shows(5));
    p.timers();
    p.b.runNextRaf();
    p.on.linked = false;
    p.render(id, 64, 64, makeInst(4, 0, LAYER_TEX + 5), makeInst(1));
    p.timers();
    assert.deepEqual([H.layerReady(5), H.layerReady(id)], [1, 0]);
    over(p);
    assert.equal(H.layerReady(id), first ? 1 : 0, String(over) + ' ' + id);
  }
});

test('a layer that waits shows one asked for again since with something in it', () => {
  const p = waitingPage(5);
  p.render(6, 64, 64, makeInst(4, 0, LAYER_TEX + 5));
  p.render(5, 64, 64, p.box, p.box, makeInst(1));
  p.timers();
  p.timers();
  p.on.linked = true;
  assert.equal(p.present(p.shows(6)), 'presented');
  assert.ok(p.b.H.layerReady(5) && p.b.H.layerReady(6));
  // (the page's own frame last, the one that shows before it, the one shown before both)
  const fbs = p.b.gl.drawnIn.filter((fb) => fb);
  assert.notEqual(fbs[0], fbs.at(-1));
  assert.equal(fbs.lastIndexOf(fbs[0]) + 1, fbs.indexOf(fbs.at(-1)), 'one whole, then the other');
  assert.equal(fbs.filter((fb) => fb === fbs.at(-1)).length, 1, 'the last is the one that shows it');
});

test('no room for a layer: one that waits and shows it is let go with it, the app told of both', async () => {
  const p = layerPage();
  p.on.room = (w) => w < 640;
  p.on.linked = false;
  p.render(5, 640, 640, p.box);
  p.render(6, 64, 64, makeInst(4, 0, LAYER_TEX + 5), makeInst(1));
  p.render(7, 64, 64, makeInst(1));
  p.timers();
  p.timers();
  await flushMicrotasks();
  assert.deepEqual([...p.lost].sort(), [5, 6]);
  p.on.linked = true;
  assert.equal(p.present(p.shows(7)), 'presented');
  assert.deepEqual([5, 6, 7].map(p.b.H.layerReady), [0, 0, 1]);
});

// Which functions of the host hold a line that matches, for each of `what` ([name, pattern]); and each function's text.
function hostPlaces(what) {
  const found = {}, bodies = {};
  let fn = '';
  for (const line of readFileSync(new URL('../web/host.js', import.meta.url), 'utf8').split('\n')) {
    const at = /^  (?:async )?function (\w+)|^  (?:const|let) (\w+) = (?:async )?(?:\([^)]*\)|\w+) =>|^  H\.(\w+) = /.exec(line);
    if (at) fn = at[1] || at[2] || at[3];
    if (/^\s*\/\//.test(line)) continue;
    bodies[fn] = (bodies[fn] || '') + line + '\n';
    for (const [name, re] of what) if (re.test(line)) (found[name] ||= new Set()).add(fn);
  }
  for (const k in found) found[k] = [...found[k]].sort();
  return { found, bodies };
}

// Whatever puts something in the atlas, lets a picture go or draws in a layer does it through the one function that draws
// what waits first (atlasWrite, texTake, layerOver). A place found here that was not known: take it through that one, or, where no
// layer that waits can show what it changes, name it with why.
test('nothing is put over or let go in the host but through what draws the layers that wait first', () => {
  const { found, bodies } = hostPlaces([
    ['atlas', /texSubImage3D\(|\batlasTex = (?!null)/],
    ['gone', /\b(?:images|streams|views|layers)\.(?:delete|clear)\(/],
    ['drawn', /\blayers\.set\(|slotsForget\(LAYER_TEX/],
  ]);
  assert.deepEqual(found, {
    // (atlasAgain: where there was none; contextRestored, setupGL: a context's first; slotAtlas: a window's beside the page)
    atlas: ['atlasAgain', 'atlasPages', 'atlasWrite', 'contextRestored', 'setupGL', 'slotAtlas'],
    // (layersForget: their context is gone; layerGone: those that show it go too)
    gone: ['glLayerRender', 'layerGone', 'layersForget'],
    drawn: ['glGpu3dPassRun', 'glLayerRender', 'layerJobDraw', 'layerUploadRgba', 'meshDrawBatch', 'shaderRun'],
  });
  assert.match(bodies.atlasPages, /atlasLeaves\(/);
  for (const f of found.drawn) if (f !== 'layerJobDraw') assert.match(bodies[f], /layerOver\(/, f);  // (layerJobDraw: what waited, drawn)
});

// A picture's id stands for one picture from its load to its end, so nothing draws the layers that wait as one is filled: its pixels
// go in a texture made for them, once. Something found here that gives an id other pixels: draw the layers that wait first (layerOver).
// (Read off the text: it knows these places as they are written now, not the same done under another name, such as a bound
// gl.texImage2D, another name for `images`, or images.get(id).tex = ….)
test('a picture in the host never gets other pixels under the same id', () => {
  const { found, bodies } = hostPlaces([
    ['uploads', /\btex(?:Sub)?Image2D\(/],
    ['sets', /\bimages\.set\(/],
    ['fills', /\bObject\.assign\(im\b|\bim\.tex = (?!null)/],
    ['loads', /(?<!function )\b(?:decodeImage|enqueuePdfPage)\(/],
  ]);
  assert.deepEqual(found, {
    // (decodeImage, pumpPdfQueue, uploadPremulRgbaToGl: a picture's. uploadStream, uploadVideo: a moving one's next, which a layer may show as well as the
    // last. layerUploadRgba: through layerOver. slotTex: a window's copy. glDrawStreamLayer: kind-4 underlay canvas's own WebGL2 context. The others: what no id stands for)
    uploads: ['compInst', 'decodeImage', 'frameUpload', 'glDrawStreamLayer', 'glGpu3dTextureCreate', 'layerUploadRgba', 'pumpPdfQueue', 'slotTex',
      'uploadPremulRgbaToGl', 'uploadStream', 'uploadVideo'],
    sets: ['imageLoad', 'imageLoadBytes', 'pdfPageLoad'],
    // (contextRestored, fallbackToWebGL2: the same picture again, the layers gone with their context)
    fills: ['contextRestored', 'decodeImage', 'fallbackToWebGL2', 'pumpPdfQueue'],
    loads: ['contextRestored', 'fallbackToWebGL2', 'imageLoad', 'imageLoadBytes', 'pdfPageLoad'],
  });
  const count = (f, re) => (bodies[f].match(re) || []).length;
  for (const f of found.sets) assert.equal(count(f, /= \+\+nextImage;/g), count(f, /images\.set\(/g), f + ': an id of its own');
  for (const f of ['decodeImage', 'pumpPdfQueue', 'uploadPremulRgbaToGl']) {
    assert.equal(count(f, /const tex = \w+\.createTexture\(\);/g), count(f, /\btex(?:Sub)?Image2D\(/g), f + ': a texture of its own');
  }
});

test('a layer that shows one that waits, waits', () => {
  const p = layerPage();
  p.render(5, 64, 64, p.box);
  p.render(6, 64, 64, p.box);
  p.present(p.shows(5, 6));
  p.timers();
  p.timers();
  p.b.runNextRaf();
  const draws = p.layerDraws();
  p.on.linked = false;
  p.render(5, 64, 64, makeInst(1));
  p.render(6, 64, 64, makeInst(4, 0, LAYER_TEX + 5));
  assert.equal(p.layerDraws(), draws);
  p.on.linked = true;
  assert.equal(p.present(p.shows(5, 6)), 'presented');
  assert.equal(p.layerDraws() - draws, 2);
});

test('programs that never compile are waited for in the end, 20 s after the layer was first asked for', () => {
  const p = layerPage();
  p.render(5, 64, 64, p.box);
  p.timers();
  const draws = p.layerDraws();
  p.on.linked = false;
  const said = [];
  for (let k = 0; k < 6; k++) {
    p.render(5, 64 + (k & 1), 64, makeInst(1));
    said.push(p.present(p.shows(5)));
    p.timers();
    p.nowRef.now += 5000;
  }
  assert.equal(said.indexOf('presented'), 4);
  assert.ok(p.layerDraws() > draws);
});

test('a layer that waits is lit as when it was asked for', () => {
  const p = layerPage();
  p.on.linked = false;
  p.b.H.glassLightAngle(1);
  const glass = makeInst(6, 0, -1); glass[7] = 10;
  p.render(5, 64, 64, glass);
  p.b.H.glassLightAngle(2);
  assert.equal(p.present(frameOf(p.box, glass)), 'deferred');
  p.timers();
  const lit = [];
  p.b.gl.gl.uniform2f = (loc, x) => { if (loc?.u === 'u_glight') lit.push(+x.toFixed(4)); };
  p.on.linked = true;
  p.b.runNextRaf();
  assert.equal(p.b.H.isShaderWaiting(), false);
  assert.deepEqual([...new Set(lit)], [Math.cos(1), Math.cos(2)].map((x) => +x.toFixed(4)));
});

test('a program new to a frame is not asked about while the GPU process is still at the frame before', () => {
  const p = layerPage();
  const waits = p.waits(), all = p.b.gl.drawnIn.length, words = frameOf(p.box, makeInst(1));
  p.on.reached = false;
  assert.equal(p.present(words), 'deferred', 'compiled, but its first question would wait for the first frame');
  p.nowRef.now += 16;
  p.b.runNextRaf();
  assert.equal(p.waits() - waits, 0);
  assert.equal(p.b.gl.drawnIn.length, all);
  p.on.reached = true;
  p.nowRef.now += 16;
  p.b.runNextRaf();
  assert.equal(p.b.H.isShaderWaiting(), false);
  assert.ok(p.b.gl.drawnIn.length > all);
  p.on.reached = false;
  const gl = p.b.gl.gl, fence = gl.fenceSync;
  let fences = 0;
  gl.fenceSync = (...a) => { fences++; return fence(...a); };
  assert.equal(p.present(words), 'presented', 'nothing new to it: nothing to ask');
  assert.equal(fences, 0, 'nor to fence');
});

test('a program new to a frame is not asked about while the GPU process is still at a layer drawn just before', () => {
  const p = layerPage(), gl = p.b.gl.gl, fence = gl.fenceSync, ask = gl.getProgramParameter;
  p.on.linked = false;
  p.render(5, 64, 64, p.box, makeInst(1));
  const page = frameOf(makeInst(2), makeInst(4, 0, LAYER_TEX + 5));
  assert.equal(p.present(page), 'deferred');
  p.timers();
  const all = p.b.gl.drawnIn.length, after = new Set();
  gl.fenceSync = (...a) => { const sy = fence(...a); if (p.b.gl.drawnIn.length > all) after.add(sy); return sy; };
  let late = 0;
  gl.getProgramParameter = (prog, what) => { if (what === gl.LINK_STATUS && p.b.gl.drawnIn.length > all) late++; return ask(prog, what); };
  p.on.linked = true;
  p.on.reached = (sy) => !after.has(sy);
  const frame = () => { p.nowRef.now += 16; p.b.runNextRaf(); };
  frame();
  const layer = p.b.gl.drawnIn.length;
  assert.ok(layer > all && after.size === 1, 'the layer is drawn, and fenced');
  frame();
  assert.deepEqual([late, p.b.gl.drawnIn.length, p.b.H.isShaderWaiting()], [0, layer, true]);
  p.on.reached = true;
  frame();
  assert.deepEqual([late, p.b.H.isShaderWaiting()], [1, false]);
  // (one drawn again with nothing new to it: nothing to fence)
  after.clear();
  p.render(5, 64, 64, p.box, makeInst(1));
  assert.deepEqual([p.present(page), after.size], ['presented', 0]);
});

test('a layer whose programs the page has taken meanwhile does not wait for that frame', () => {
  const p = layerPage(), gl = p.b.gl.gl, fence = gl.fenceSync;
  p.on.reached = false;
  p.render(5, 64, 64, p.box, makeInst(1));
  let page = null;
  let at = -1;
  gl.fenceSync = (...a) => { at = p.b.gl.drawnIn.length; return (page = fence(...a)); };
  p.on.reached = () => page === null;
  assert.equal(p.present(frameOf(p.box, makeInst(1))), 'presented');
  assert.ok(page && at === p.b.gl.drawnIn.length, 'the page drew with a program new to it: fenced after it');
  p.on.reached = (sy) => sy !== page;
  p.timers();
  const drawn = p.layerDraws();
  assert.equal(p.present(p.shows(5)), 'presented');
  assert.ok(p.layerDraws() > drawn);
});

test('the programs of layers drawn together are all taken before any of them is drawn', () => {
  const p = layerPage();
  p.on.linked = false;
  p.render(5, 64, 64, p.box, makeInst(1));
  p.render(6, 64, 64, p.box, makeInst(2));
  p.timers();
  p.timers();
  const all = p.b.gl.drawnIn.length, gl = p.b.gl.gl, ask = gl.getProgramParameter;
  let asked = 0, late = 0;
  gl.getProgramParameter = (prog, what) => {
    if (what === gl.LINK_STATUS) { asked++; if (p.b.gl.drawnIn.length > all) late++; }
    return ask(prog, what);
  };
  p.on.linked = true;
  assert.equal(p.present(p.shows(5, 6)), 'presented');
  assert.equal(asked, 2);
  assert.equal(late, 0);
});

test('a lost context forgets the layers that wait', () => {
  const p = layerPage();
  p.on.linked = false;
  p.render(5, 64, 64, p.box, makeInst(1));
  p.b.gl.setLost(true);
  p.b.canvas.dispatch('webglcontextlost', { preventDefault() {} });
  p.b.gl.setLost(false);
  p.b.canvas.dispatch('webglcontextrestored');
  p.on.linked = true;
  assert.doesNotThrow(() => { p.timers(); p.timers(); });
  assert.equal(p.present(frameOf(p.box)), 'presented');
});
