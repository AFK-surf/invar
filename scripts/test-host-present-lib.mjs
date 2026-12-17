// Shared by scripts/test-host-present.mjs and scripts/test-host-present-bench.mjs: web/host.js loaded into a VM with a
// recording WebGL2 stand-in (what each frame uploads and draws counted), and a whiteboard-like scene to present to it.
import { readFileSync } from 'node:fs';
import vm from 'node:vm';

export const INST = 64;

// A WebGL2 context that draws nothing and counts what a frame hands it: bytes given to bufferData / bufferSubData and
// texSubImage2D (by target: the instances' texture, unit 6, apart as `inst`, and one instance drawn alone as `instOne`),
// the draws, the copies (blitFramebuffer) and every call, in order, as [name, ...args].
// `shadow`: what it would hold kept too, as it is given: the last frame's instances written (`inst`, from its first
// texel on) and the float texture of the shapes' pieces (`segs`, its rows as uploaded).
export function makeGl(source, shadow = false) {
  const held = { inst: null, segs: new Float32Array(0) };
  let nextId = 1;
  const stats = { bufferData: 0, bufferSubData: 0, inst: 0, instOne: 0, texSub: 0, texSubCalls: 0, segsRows: 0, draws: 0, blits: 0, calls: 0 };
  let unit = 0;
  const ops = [];
  const colorAttachments = new WeakMap();
  let drawFb = null, readFb = null;
  let record = false;
  const consts = {
    VERTEX_SHADER: 0x8b31, FRAGMENT_SHADER: 0x8b30, COMPILE_STATUS: 0x8b81, LINK_STATUS: 0x8b82, NO_ERROR: 0,
    MAX_TEXTURE_SIZE: 0x0d33, FRAMEBUFFER_COMPLETE: 0x8cd5, TRIANGLES: 4, ARRAY_BUFFER: 0x8892, TEXTURE_2D: 0x0de1,
    FLOAT: 0x1406, RGBA: 0x1908,
  };
  const bytesOf = (d) => (d && typeof d.byteLength === 'number' ? d.byteLength : 0);
  const fns = {
    getExtension: () => null,
    isContextLost: () => false,
    getError: () => 0,
    getParameter: (p) => (p === 0x0d33 ? 8192 : null),
    checkFramebufferStatus: () => 0x8cd5,
    getShaderParameter: () => true,
    getProgramParameter: () => true,
    getShaderInfoLog: () => '',
    getProgramInfoLog: () => '',
    getUniformLocation: (p, u) => ({ u }),
    getAttribLocation: () => 0,
    getUniformBlockIndex: () => 0,
    getSupportedExtensions: () => [],
    getContextAttributes: () => ({ alpha: true }),
    bufferData: (t, d) => {
      stats.bufferData += bytesOf(d);
      if (record) ops.push(['bufferData', bytesOf(d)]);
    },
    bindFramebuffer: (target, fb) => {
      if (target !== gl.READ_FRAMEBUFFER) drawFb = fb;
      if (target !== gl.DRAW_FRAMEBUFFER) readFb = fb;
      if (record) ops.push(['bindFramebuffer', target, fb]);
    },
    framebufferTexture2D: (target, attachment, textureTarget, texture, level) => {
      const fb = target === gl.READ_FRAMEBUFFER ? readFb : drawFb;
      if (fb && attachment === gl.COLOR_ATTACHMENT0) colorAttachments.set(fb, texture);
      if (record) ops.push(['framebufferTexture2D', target, attachment, textureTarget, texture, level]);
    },
    activeTexture: (u) => { unit = u; if (record) ops.push(['activeTexture', u]); },
    bufferSubData: (t, off, d) => { stats.bufferSubData += bytesOf(d); if (record) ops.push(['bufferSubData', off, bytesOf(d)]); },
    texSubImage2D: (t, lvl, x, y, w, h, fmt, type, data, srcOff = 0) => {
      if (type === consts.FLOAT && unit === gl.TEXTURE6) {
        // (the instances: one drawn alone, its 64 numbers; a frame's from its first texel, whole rows then the rest)
        if (data.length === INST) stats.instOne += w * h * 16;
        else {
          stats.inst += w * h * 16;
          if (shadow) {
            const got = Float32Array.from(data.subarray(srcOff, srcOff + w * h * 4));
            if (x === 0 && y === 0) held.inst = got;
            else {
              const joined = new Float32Array(held.inst.length + got.length);
              joined.set(held.inst);
              joined.set(got, held.inst.length);
              held.inst = joined;
            }
          }
        }
        if (record) ops.push(['texSubImage2D', x, y, w, h, type, data, srcOff]);
        return;
      }
      // (a float texture's rows: the shapes' pieces, u_segs)
      const bytes = type === consts.FLOAT ? w * h * 16 : 0;
      stats.texSub += bytes;
      stats.texSubCalls++;
      if (type === consts.FLOAT) stats.segsRows += h;
      if (shadow && type === consts.FLOAT) {
        const at = y * w * 4, len = w * h * 4;
        if (held.segs.length < at + len) {
          const grown = new Float32Array(at + len);
          grown.set(held.segs);
          held.segs = grown;
        }
        held.segs.set(data.subarray(srcOff, srcOff + len), at);
      }
      if (record) ops.push(['texSubImage2D', x, y, w, h, type, data, srcOff]);
    },
    drawArrays: (...a) => { stats.draws++; if (record) ops.push(['drawArrays', ...a]); },
    drawArraysInstanced: (...a) => { stats.draws++; if (record) ops.push(['drawArraysInstanced', ...a]); },
    blitFramebuffer: (...a) => { stats.blits++; if (record) ops.push(['blitFramebuffer', ...a]); },
  };
  // (a plain object, every name host.js reads of a context on it: a Proxy's trap on each read would cost more than
  // the host's own work being timed)
  const gl = { ...consts };
  const names = new Set(source.match(/\b(?:gl|g|sg)\.[A-Za-z_][A-Za-z0-9_]*/g).map((m) => m.slice(m.indexOf('.') + 1)));
  for (const name of names) {
    if (name in gl) continue;
    if (/^[A-Z0-9_]+$/.test(name)) gl[name] = 0x10000 + nextId++;
    else if (fns[name]) gl[name] = (...a) => { stats.calls++; return fns[name](...a); };
    else if (name.startsWith('create')) gl[name] = () => { stats.calls++; return { id: nextId++ }; };
    else gl[name] = (...a) => { stats.calls++; if (record) ops.push([name, ...a]); };
  }
  gl.drawingBufferWidth = 0;
  gl.drawingBufferHeight = 0;
  return {
    gl, stats, ops, held, colorAttachments,
    reset() { for (const k of Object.keys(stats)) stats[k] = 0; ops.length = 0; },
    recording(on) { record = on; ops.length = 0; },
  };
}

// web/host.js (or the file at `hostPath`, else at INVAR_HOST_JS: another revision's, to compare) run in a page of
// `w` × `h` points at `dpr`, its app started; its frame presented with H.present, told what changed with
// H.renderDirty. `shared`: run in this script's own global (its page's names put there) rather than a context of its
// own, as a context's globals (Math, among them) are each looked up through the context's object, many times slower
// than a page's: for timing, one host at a time. `allocs`: an array the length of every Float32Array the host makes
// by size is pushed to.
export function makeHost({ hostPath = process.env.INVAR_HOST_JS || new URL('../web/host.js', import.meta.url), w = 1280, h = 800, dpr = 2, shared = false, shadow = false, allocs = null, instrument = null } = {}) {
  let source = readFileSync(hostPath, 'utf8');
  if (instrument) source = instrument(source);
  const main = makeGl(source, shadow);
  const element = () => ({
    style: {}, attributes: [], listeners: new Map(), setAttribute() {}, appendChild() {}, remove() {},
    addEventListener(name, f) { this.listeners.set(name, [...(this.listeners.get(name) || []), f]); },
  });
  const canvas = { ...element(), width: 0, height: 0, getContext: () => main.gl,
    getBoundingClientRect: () => ({ width: w, height: h, left: 0, top: 0 }) };
  const ime = element();
  const document = { title: 'main', body: element(), head: element(), documentElement: element(),
    createElement: () => ({ ...element(), getContext: () => ({ measureText: () => ({ width: 8 }) }) }),
    getElementById: (id) => (id === 'c' ? canvas : ime), addEventListener() {} };
  const rafs = [];
  const win = { ...element(), document, navigator: { platform: 'MacIntel', webdriver: false }, location: { search: '' },
    URLSearchParams, Intl, Blob, devicePixelRatio: dpr, performance: { now: () => 0 }, queueMicrotask,
    requestAnimationFrame(f) { rafs.push(f); return rafs.length; }, cancelAnimationFrame() {},
    getComputedStyle: () => ({ backgroundColor: '' }) };
  win.window = win;
  if (allocs) {
    win.Float32Array = class extends Float32Array {
      constructor(...a) {
        super(...a);
        if (typeof a[0] === 'number') allocs.push(a[0]);
      }
    };
  }
  let H;
  if (shared) {
    for (const [k, v] of Object.entries(win)) {
      if (k === 'window') continue;
      Object.defineProperty(globalThis, k, { value: v, configurable: true, writable: true });
    }
    Object.defineProperty(globalThis, 'window', { value: globalThis, configurable: true, writable: true });
    vm.runInThisContext(source, { filename: 'host.js' });
    H = globalThis.__mbhost;
  } else {
    vm.runInNewContext(source, win, { filename: 'host.js' });
    H = win.__mbhost;
  }
  H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
  return { H, gl: main, canvas, rafs, win };
}

// One instance: a rect of `kind` at x y w h, its colour dark and opaque, unclipped, showing image `tid`.
export function inst(x, y, w, h, kind, tid = 0) {
  const b = new Float64Array(INST);
  b[0] = x; b[1] = y; b[2] = w; b[3] = h; b[5] = kind;
  b[8] = 0.1; b[9] = 0.1; b[10] = 0.12; b[11] = 1;
  b[16] = -1e9; b[17] = -1e9; b[18] = 1e9; b[19] = 1e9;
  b[20] = tid;
  return b;
}

// A liquid glass island (kind 6, its capture `tid` < 0) at x y w h.
export function liquid(x, y, w, h, tid) {
  const b = inst(x, y, w, h, 6, tid);
  b[4] = Math.min(w, h) / 2; b[6] = 1; b[7] = 6; b[8] = b[9] = b[10] = 0.99; b[11] = 0.35;
  b[13] = 8; b[14] = -1; b[15] = 1; b[21] = 6;
  return b;
}

// A whiteboard: a page, `elements` cards each with a title of `glyphs` words' boxes and every third a shape of
// `segsPer` pieces (kind 11, its pieces in the kind-12 rows after every instance drawn), all moved by `pan`; then
// `islands` liquid glass islands floating over it (toolbars: along the top, the foot and the left), each with
// three icons. `edit` changes the pieces of one shape; `tint` the colour of one card.
export function whiteboard({ elements = 363, glyphs = 28, segsPer = 36, islands = 10, pan = 0, edit = -1, tint = -1,
  w = 1280, h = 800 } = {}) {
  const out = [];
  const segs = [];
  const page = inst(-16, -16, w + 32, h + 32, 0);
  page[8] = page[9] = page[10] = 0.97;
  out.push(page);
  const cols = 22;
  for (let e = 0; e < elements; e++) {
    const cx = 20 + (e % cols) * 130 - pan * 0.7, cy = 30 + Math.floor(e / cols) * 110 - pan * 0.4;
    const card = inst(cx, cy, 116, 92, 0);
    card[4] = 10; card[8] = card[9] = card[10] = 1;
    if (e === tint) { card[8] = 0.8; card[9] = 0.9; }
    out.push(card);
    for (let g = 0; g < glyphs; g++) {
      const glyph = inst(cx + 6 + (g % 14) * 7.5, cy + 8 + Math.floor(g / 14) * 14, 7, 12, 1);
      glyph[12] = (g * 7) % 256; glyph[13] = 0; glyph[14] = 7; glyph[15] = 12;
      out.push(glyph);
    }
    if (e % 3 === 0) {
      const shape = inst(cx + 8, cy + 40, 100, 44, 11);
      shape[12] = segs.length; shape[13] = segsPer;
      out.push(shape);
      for (let s = 0; s < segsPer; s++) {
        const k = (s + 1) / (segsPer + 1);
        const wob = e === edit ? 0.05 : 0;
        segs.push([k, 0.2 + wob, Math.min(1, k + 0.03), 0.8 - wob]);
      }
    }
  }
  const spots = [];
  for (let i = 0; i < islands; i++) {
    if (i < 5) spots.push([200 + i * 180, 14, 150, 44]);
    else if (i < 8) spots.push([360 + (i - 5) * 200, h - 62, 170, 48]);
    else spots.push([14, 200 + (i - 8) * 220, 48, 180]);
  }
  for (let i = 0; i < islands; i++) {
    const [x, y, iw, ih] = spots[i];
    out.push(liquid(x, y, iw, ih, -(i + 1)));
    for (let k = 0; k < 3; k++) {
      const icon = inst(x + 12 + k * 30, y + 10, 22, 22, 3);
      icon[12] = k * 32; icon[14] = 32; icon[15] = 32;
      out.push(icon);
    }
  }
  // (the pieces, six to an instance of kind 12: shape.mbt seg_slots 0, 2, 3, 4, 6, 7 of its fours)
  const slots = [0, 2, 3, 4, 6, 7];
  for (let r = 0; r < segs.length; r += 6) {
    const row = new Float64Array(INST);
    row[5] = 12;
    for (let j = 0; j < 6 && r + j < segs.length; j++) {
      const at = slots[j] * 4;
      // (slot 1 is the kind's own four: 4..7, kind at 5: skipped)
      for (let q = 0; q < 4; q++) row[at + q] = segs[r + j][q];
    }
    row[5] = 12;
    out.push(row);
  }
  const n = out.length;
  const buf = new Float64Array(n * INST);
  out.forEach((b, i) => buf.set(b, i * INST));
  return { buf, n };
}

// A frame whose picture is the same as the one before: what was told changed is nothing (h_present's
// render_dirty(0, 0, 0, 0)).
export function presentQuiet(H, frame) {
  H.renderDirty(0, 0, 0, 0);
  H.present(frame.buf, frame.n, 0.97, 0.97, 0.97);
}

// A frame drawn again where `rects` say ([x, y, w, h] each; none: all of it).
export function presentDamaged(H, frame, rects = null) {
  if (rects === null) H.renderDirty(0, 0, -1, -1);
  else for (const [x, y, w, h] of rects) H.renderDirty(x, y, w, h);
  H.present(frame.buf, frame.n, 0.97, 0.97, 0.97);
}

// Exercise the same bridge imports used by a retained scrolling list.
export async function shiftGroup(H, buf, n, w, h, dy, scale = 1) {
  const { attachHostBridge } = await import('../web/pion_host_bridge.mjs');
  const prev = globalThis.__mbhost;
  globalThis.__mbhost = H;
  try {
    const mem = new WebAssembly.Memory({ initial: 1 });
    const { bridge } = attachHostBridge({ imports: { pion_rt: {} }, getMemory: () => mem });
    if (!bridge.mb_web_groups_here()) throw new Error('host lacks retained groups');
    const frame = new Float32Array(mem.buffer, 8, n * INST);
    frame.set(buf);
    bridge.mb_web_group_set(41, 8, 8 + frame.byteLength, n);
    frame.fill(0);
    frame[1] = dy / scale;
    frame[5] = 13;
    frame[12] = 41;
    frame[14] = n;
    bridge.mb_web_scroll_shift(0, 0, w, h, 0, dy);
    return frame;
  } finally { globalThis.__mbhost = prev; }
}
