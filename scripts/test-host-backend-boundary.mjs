import test from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import vm from 'node:vm';
import { INST, inst, liquid, makeGl } from './test-host-present-lib.mjs';
import { attachHostBridge } from '../web/pion_host_bridge.mjs';

const hostPath = new URL('../web/host.js', import.meta.url);
const hostSource = readFileSync(hostPath, 'utf8');

function createTrackedGl({
  renderer = 'Mock WebGL2 Renderer',
  unmaskedRenderer = 'ANGLE (Mock GPU)',
  hasDebugInfo = true,
  hasLoseContext = true,
  hasParallelCompile = false,
  parallelComplete = () => true,
  readPixelsFill = null,
} = {}) {
  const base = makeGl(hostSource, false);
  const g = base.gl;
  const created = { tex: new Set(), fb: new Set(), buf: new Set(), sync: new Set() };
  const deleted = { tex: new Set(), fb: new Set(), buf: new Set(), sync: new Set() };
  const texSizes = new Map();
  let boundTex2d = null;
  let nextHandle = 1;
  let lost = false;
  let loseContextCalls = 0;
  let restoreContextCalls = 0;
  let readPixelsCalls = 0;
  let blitCalls = 0;

  const UNMASKED_RENDERER_WEBGL = 0x9246;
  const COMPLETION_STATUS_KHR = 0x91b1;
  g.RENDERER = 0x1f01;
  g.SYNC_GPU_COMMANDS_COMPLETE = 0x9117;
  g.SYNC_STATUS = 0x9114;
  g.UNSIGNALED = 0x9118;
  g.SIGNALED = 0x9119;
  g.PIXEL_PACK_BUFFER = 0x88eb;
  g.STREAM_READ = 0x88e1;

  g.isContextLost = () => lost;
  g.getParameter = (p) => {
    if (p === g.MAX_TEXTURE_SIZE) return 8192;
    if (p === g.MAX_ARRAY_TEXTURE_LAYERS) return 256;
    if (p === g.RENDERER) return renderer;
    if (p === UNMASKED_RENDERER_WEBGL) return unmaskedRenderer;
    return null;
  };
  g.getExtension = (name) => {
    if (name === 'WEBGL_debug_renderer_info' && hasDebugInfo) return { UNMASKED_RENDERER_WEBGL };
    if (name === 'WEBGL_lose_context' && hasLoseContext) {
      return {
        loseContext() { loseContextCalls++; lost = true; },
        restoreContext() { restoreContextCalls++; lost = false; },
      };
    }
    if (name === 'KHR_parallel_shader_compile' && hasParallelCompile) {
      return { COMPLETION_STATUS_KHR };
    }
    return null;
  };
  g.getProgramParameter = (p, pname) => {
    if (pname === COMPLETION_STATUS_KHR) return parallelComplete(p);
    return true;
  };
  g.createTexture = () => { const t = { kind: 'tex', id: nextHandle++ }; created.tex.add(t); return t; };
  g.deleteTexture = (t) => { if (t) deleted.tex.add(t); };
  g.bindTexture = (target, t) => { if (target === g.TEXTURE_2D) boundTex2d = t || null; };
  g.texStorage2D = (target, _lvl, _fmt, w, h) => {
    if (target === g.TEXTURE_2D && boundTex2d) texSizes.set(boundTex2d, { w, h });
  };
  g.blitFramebuffer = () => { blitCalls++; };
  g.createFramebuffer = () => { const fb = { kind: 'fb', id: nextHandle++ }; created.fb.add(fb); return fb; };
  g.deleteFramebuffer = (fb) => { if (fb) deleted.fb.add(fb); };
  g.createBuffer = () => { const b = { kind: 'buf', id: nextHandle++ }; created.buf.add(b); return b; };
  g.deleteBuffer = (b) => { if (b) deleted.buf.add(b); };
  g.fenceSync = () => { const s = { kind: 'sync', id: nextHandle++ }; created.sync.add(s); return s; };
  g.deleteSync = (s) => { if (s) deleted.sync.add(s); };
  g.getSyncParameter = () => g.UNSIGNALED;
  // (never called: a PBO read back is a synchronous GPU round trip on WebGL2, CommandBufferHelper::Finish)
  g.getBufferSubData = () => { throw new Error('getBufferSubData called'); };
  g.readPixels = (x, y, w, h, fmt, type, dst) => {
    readPixelsCalls++;
    if (readPixelsFill) readPixelsFill(x, y, w, h, fmt, type, dst);
  };

  return {
    gl: g,
    base,
    created,
    deleted,
    texSizes,
    canvasTextures(w, h) {
      return [...created.tex].filter((t) => {
        const s = texSizes.get(t);
        return s && s.w === w && s.h === h;
      });
    },
    setLost(v) { lost = v; },
    get loseContextCalls() { return loseContextCalls; },
    get restoreContextCalls() { return restoreContextCalls; },
    get readPixelsCalls() { return readPixelsCalls; },
    get blitCalls() { return blitCalls; },
  };
}

function createHostEnv({
  search = '',
  w = 640,
  h = 400,
  dpr = 2,
  glFactory = () => createTrackedGl(),
  nullMainGl = false,
  navigatorExtra = {},
} = {}) {
  const rafs = [];
  const popups = [];
  const events = [];
  const mainGl = nullMainGl ? null : glFactory('main');
  let now = 100;
  let lastRefImage = null;

  const makeEl = (tag = 'div') => ({
    tag,
    style: {},
    attributes: [],
    listeners: new Map(),
    setAttribute(k, v) { this.attributes.push({ name: k, value: String(v) }); },
    appendChild() {},
    remove() {},
    addEventListener(name, fn) { this.listeners.set(name, [...(this.listeners.get(name) || []), fn]); },
    removeEventListener() {},
    dispatch(name, ev = {}) {
      for (const fn of this.listeners.get(name) || []) fn(ev);
    },
  });

  const makeCanvas = (glHandle, cw, ch) => ({
    ...makeEl('canvas'),
    width: cw * dpr,
    height: ch * dpr,
    getContext(kind) {
      if (kind === 'webgl2') return glHandle ? glHandle.gl : null;
      if (kind === '2d') {
        return {
          measureText: () => ({ width: 8 }),
          createImageData: (iw, ih) => ({ width: iw, height: ih, data: new Uint8ClampedArray(iw * ih * 4) }),
          putImageData: (img) => { lastRefImage = img; },
        };
      }
      return null;
    },
    toDataURL: () => 'data:image/png;base64,MOCK_REF',
    getBoundingClientRect: () => ({ width: cw, height: ch, left: 0, top: 0 }),
  });

  const mainCanvas = makeCanvas(mainGl, w, h);
  const ime = makeEl('textarea');
  const document = {
    title: 'main',
    visibilityState: 'visible',
    hasFocus: () => true,
    body: makeEl('body'),
    head: makeEl('head'),
    documentElement: makeEl('html'),
    createElement: (tag) => (tag === 'canvas' ? makeCanvas(null, 16, 16) : makeEl(tag)),
    getElementById: (id) => (id === 'c' ? mainCanvas : ime),
    addEventListener() {},
  };

  const win = {
    ...makeEl('window'),
    document,
    navigator: { platform: 'MacIntel', webdriver: false, ...navigatorExtra },
    location: { search, href: `https://example.test/${search}` },
    URLSearchParams,
    Intl,
    Blob,
    devicePixelRatio: dpr,
    performance: { now: () => now },
    queueMicrotask,
    setTimeout,
    clearTimeout,
    requestAnimationFrame(fn) { rafs.push(fn); return rafs.length; },
    cancelAnimationFrame() {},
    dispatchEvent(ev) {
      events.push(ev);
      for (const fn of this.listeners.get(ev.type) || []) fn(ev);
      return !ev.defaultPrevented;
    },
    getComputedStyle: () => ({ backgroundColor: '#ffffff' }),
    open(_url, _target, _features) {
      const popupGl = glFactory(`popup-${popups.length + 1}`);
      const popupRafs = [];
      let popupCanvas = null;
      const popupDoc = {
        title: '',
        body: makeEl('body'),
        head: makeEl('head'),
        documentElement: makeEl('html'),
        createElement(tag) {
          if (tag === 'canvas') {
            popupCanvas = makeCanvas(popupGl, 400, 300);
            return popupCanvas;
          }
          return makeEl(tag);
        },
        addEventListener() {},
      };
      const popupWin = {
        ...makeEl('window'),
        document: popupDoc,
        closed: false,
        innerWidth: 400,
        innerHeight: 300,
        screenX: 100,
        screenY: 100,
        devicePixelRatio: dpr,
        performance: { now: () => now },
        requestAnimationFrame(fn) { popupRafs.push(fn); return popupRafs.length; },
        cancelAnimationFrame() {},
        focus() {},
        close() { this.closed = true; },
      };
      popups.push({ win: popupWin, gl: popupGl, rafs: popupRafs, get canvas() { return popupCanvas; } });
      return popupWin;
    },
  };
  win.window = win;

  vm.runInNewContext(hostSource.replace('const groups = new Map();', 'const groups = H.testGroups = new Map();'), win, { filename: 'web/host.js' });
  return {
    H: win.__mbhost,
    win,
    mainCanvas,
    mainGl,
    rafs,
    popups,
    events,
    setNow(t) { now = t; },
    get lastRefImage() { return lastRefImage; },
  };
}

function singleRectFrame() {
  const b = inst(10, 10, 80, 40, 0);
  b[8] = 0.2; b[9] = 0.4; b[10] = 0.8; b[11] = 1;
  return { buf: b, n: 1 };
}

function lensAndAdaptiveFrame(bgR = 1) {
  const bg = inst(0, 0, 300, 200, 0);
  bg[8] = bgR; bg[9] = 0.5; bg[10] = 0.5; bg[11] = 1;
  const lens = inst(20, 20, 100, 60, 8);
  lens[7] = 4; lens[11] = 1; lens[12] = 1; lens[14] = 4;
  const lensChild = inst(30, 30, 40, 20, 0);
  lensChild[8] = 0.1; lensChild[9] = 0.9; lensChild[10] = 0.2; lensChild[11] = 1;
  const pill = liquid(140, 20, 120, 36, -1);
  const buf = new Float64Array(4 * INST);
  buf.set(bg, 0);
  buf.set(lens, INST);
  buf.set(lensChild, 2 * INST);
  buf.set(pill, 3 * INST);
  return { buf, n: 4 };
}

test('H.backendKind, H.backendInfo, and H.ready track lifecycle across script load, H.run, and H.renderInit', async () => {
  // 1. H.run lifecycle
  const env1 = createHostEnv();
  const { H: H1 } = env1;
  const readyPromise1 = H1.ready;
  assert.equal(typeof readyPromise1?.then, 'function', 'H.ready is a Promise created at script evaluation');
  assert.equal(H1.backendKind(), 'pending', 'backendKind is pending before H.run');
  assert.throws(() => H1.renderInfo(), { name: 'TypeError' }, 'H.renderInfo preserves original pre-init behavior');
  assert.deepEqual({ ...H1.backendInfo() }, {
    backend: 'pending',
    requested: 'webgpu',
    fallbackReason: null,
    renderer: '',
  });
  let settledEarly = false;
  readyPromise1.then(() => { settledEarly = true; });
  await Promise.resolve();
  assert.equal(settledEarly, false, 'H.ready must not settle before initialization');

  H1.run('app', () => {}, () => {}, () => {}, () => {}, () => {});
  assert.equal(H1.ready, readyPromise1, 'H.ready keeps the same Promise instance');
  assert.equal(H1.backendKind(), 'webgl2');
  assert.deepEqual({ ...H1.backendInfo() }, {
    backend: 'webgl2',
    requested: 'webgpu',
    fallbackReason: 'wgpu-unsupported',
    renderer: 'ANGLE (Mock GPU)',
  });
  assert.deepEqual({ ...(await H1.ready) }, { backend: 'webgl2', fallbackReason: 'wgpu-unsupported' });

  // 2. H.renderInit lifecycle (without WEBGL_debug_renderer_info)
  const env2 = createHostEnv({
    glFactory: () => createTrackedGl({ hasDebugInfo: false, renderer: 'Fallback GL Renderer' }),
  });
  const { H: H2 } = env2;
  assert.equal(H2.backendKind(), 'pending');
  H2.renderInit(320, 200, 1);
  assert.equal(H2.backendKind(), 'webgl2');
  assert.deepEqual({ ...H2.backendInfo() }, {
    backend: 'webgl2',
    requested: 'webgpu',
    fallbackReason: null,
    renderer: 'Fallback GL Renderer',
  });
  assert.deepEqual({ ...(await H2.ready) }, { backend: 'webgl2', fallbackReason: null });

  // 3. Failed WebGL2 init settles H.ready as none, emits invar:fatal, stops the host, and skips setupInput/setupPage
  const env3 = createHostEnv({ nullMainGl: true });
  const winListenersBefore = env3.win.listeners.size;
  const pagehideBefore = (env3.win.listeners.get('pagehide') || []).length;
  assert.doesNotThrow(() => env3.H.run('fail', () => {}, () => {}, () => {}, () => {}, () => {}));
  assert.equal(env3.H.backendKind(), 'none');
  assert.equal(env3.H.stopped(), true);
  assert.deepEqual({ ...(await env3.H.ready) }, { backend: 'none', fallbackReason: 'wgpu-unsupported+webgl2-failed' });
  const fatal = env3.events.filter((e) => e.type === 'invar:fatal');
  assert.equal(fatal.length, 1);
  assert.equal(fatal[0].detail.backend, 'none');
  assert.equal(fatal[0].detail.reason, 'wgpu-unsupported+webgl2-failed');
  assert.match(String(fatal[0].detail.error?.message), /WebGL2 is required/);
  assert.equal(env3.mainCanvas.listeners.size, 0, 'setupInput skipped');
  assert.equal(env3.win.listeners.size, winListenersBefore, 'setupPage skipped');
  assert.equal(env3.win.listeners.has('keydown'), false, 'setupPage keydown listener skipped');
  assert.equal((env3.win.listeners.get('pagehide') || []).length, pagehideBefore, 'run pagehide listener skipped');
});

test('H.addOnFirstPresented supports multi-subscribers, unsubscribe, late calls, legacy setOnFirstPresented coexistence, and ignores popups & deferred frames', async () => {
  let shaderReady = false;
  const env = createHostEnv({
    glFactory: () => createTrackedGl({
      hasParallelCompile: true,
      parallelComplete: () => shaderReady,
    }),
  });
  const { H, popups } = env;
  const order = [];

  const unsub1 = H.addOnFirstPresented(() => order.push('sub1'));
  const unsub2 = H.addOnFirstPresented(() => order.push('sub2'));
  const unsub3 = H.addOnFirstPresented(() => order.push('sub3'));
  H.setOnFirstPresented(() => order.push('legacy-old'));
  H.setOnFirstPresented(() => order.push('legacy'));
  unsub2();

  let popupPresented = false;
  H.run('app', () => {
    if (H.windows(4) === 1 && !popupPresented) {
      popupPresented = true;
      const f = singleRectFrame();
      H.present(f.buf, f.n, 1, 1, 1);
    }
  }, () => {}, () => {}, () => {}, () => {});

  // Deferred main frame (shader compile incomplete) must NOT fire first-present callbacks
  const f = singleRectFrame();
  H.present(f.buf, f.n, 1, 1, 1);
  assert.equal(H.isShaderWaiting(), true, 'main frame deferred waiting for shaders');
  assert.deepEqual(order, [], 'deferred frame must not trigger first-present subscribers');

  // Popup window presenting before main window finishes must NOT trigger main first-present
  shaderReady = true;
  await Promise.resolve();
  const wid = H.windows(1, 0, JSON.stringify({ title: 'pop', w: 400, h: 300 }));
  assert.equal(wid, 1);
  H.requestFrame();
  assert.ok(popups[0].rafs.length > 0, 'popup scheduled its frame');
  popups[0].rafs.shift()();
  assert.equal(popupPresented, true, 'popup actually presented');
  assert.deepEqual(order, [], 'popup present must not trigger main first-present subscribers');

  // Now main window presents for real -> fires legacy + active multi-subscribers once
  H.present(f.buf, f.n, 1, 1, 1);
  assert.deepEqual(order, ['legacy', 'sub1', 'sub3']);

  // Second present does not re-fire
  H.present(f.buf, f.n, 1, 1, 1);
  assert.deepEqual(order, ['legacy', 'sub1', 'sub3']);

  // Late subscribers fire immediately and return callable unsub
  const lateUnsub = H.addOnFirstPresented(() => order.push('late-add'));
  assert.equal(typeof lateUnsub, 'function');
  lateUnsub();
  H.setOnFirstPresented(() => order.push('late-set'));
  assert.deepEqual(order, ['legacy', 'sub1', 'sub3', 'late-add', 'late-set']);
  unsub1();
  unsub3();
});

test('first-present subscriber exceptions are isolated and do not stop the host or drop later subscribers', () => {
  const env = createHostEnv();
  const { H, win } = env;
  win.navigator.webdriver = true;
  const seen = [];
  const errors = [];
  win.console = { ...console, error: (e) => errors.push(e) };

  H.setOnFirstPresented(() => {
    seen.push('legacy-throws');
    throw new Error('legacy boom');
  });
  H.addOnFirstPresented(() => {
    seen.push('sub1-throws');
    throw new Error('sub1 boom');
  });
  H.addOnFirstPresented(() => {
    seen.push('sub2-ok');
  });

  H.run('iso', () => {}, () => {}, () => {}, () => {}, () => {});
  const f = singleRectFrame();
  assert.doesNotThrow(() => H.present(f.buf, f.n, 1, 1, 1));
  assert.deepEqual(seen, ['legacy-throws', 'sub1-throws', 'sub2-ok']);
  assert.equal(errors.length, 2);

  // Late throwing subscribers are also isolated and host continues presenting cleanly
  assert.doesNotThrow(() => H.addOnFirstPresented(() => {
    seen.push('late-add-throws');
    throw new Error('late add boom');
  }));
  assert.doesNotThrow(() => H.setOnFirstPresented(() => {
    seen.push('late-set-throws');
    throw new Error('late set boom');
  }));
  assert.deepEqual(seen, ['legacy-throws', 'sub1-throws', 'sub2-ok', 'late-add-throws', 'late-set-throws']);
  assert.equal(errors.length, 4);
  assert.doesNotThrow(() => H.present(f.buf, f.n, 1, 1, 1));
});

test('context loss before first present does not consume first-present callbacks until restored frame succeeds', () => {
  const env = createHostEnv();
  const { H, mainGl, mainCanvas, win } = env;
  win.navigator.webdriver = true;
  const fired = [];
  const stages = [];
  H.setBootStage((st) => stages.push(st));
  H.setOnFirstPresented(() => fired.push('legacy'));
  H.addOnFirstPresented(() => fired.push('sub'));

  H.run('lost-before-first', () => {}, () => {}, () => {}, () => {}, () => {});
  assert.equal(H.drive(10), true);
  mainCanvas.dispatch('webglcontextlost', { preventDefault() {} });
  assert.equal(mainGl.gl.isContextLost(), true);

  // Empty frame and single-rect frame while context is lost must NOT trigger first-present
  H.present(new Float64Array(0), 0, 1, 1, 1);
  const f = singleRectFrame();
  H.present(f.buf, f.n, 1, 1, 1);
  assert.deepEqual(fired, [], 'lost context must not fire early first-present subscribers');
  H.addOnFirstPresented(() => fired.push('late-while-lost'));
  assert.deepEqual(fired, [], 'lost context must not mark mainPresentedOnce for late subscribers');

  // Restore context -> first valid frame fires all subscribers once
  mainGl.setLost(false);
  mainCanvas.dispatch('webglcontextrestored', {});
  H.present(f.buf, f.n, 1, 1, 1);
  assert.deepEqual(fired, ['legacy', 'sub', 'late-while-lost']);

  // Next frame does not re-fire
  H.present(f.buf, f.n, 1, 1, 1);
  assert.deepEqual(fired, ['legacy', 'sub', 'late-while-lost']);
});

test('multi-window winSave/winLoad/windowOpen/slotGone isolate and release lensLv, cv, cv2, and shiftHas', async () => {
  const env = createHostEnv();
  const { H, mainGl, popups, setNow } = env;
  env.win.navigator.webdriver = true;

  let popupFrameCount = 0;
  H.run('main', () => {
    if (H.windows(4) === 1) {
      popupFrameCount++;
      if (popupFrameCount === 1) {
        H.groupSet(92, inst(1, 2, 3, 4, 0), [0], 1);
        // Popup Frame 1: partial dirty rect builds cv baseline + lensLv + initial adaptive slot (no scrollShift)
        const f1 = lensAndAdaptiveFrame(1.0);
        H.renderDirty(0, 0, 200, 100);
        H.present(f1.buf, f1.n, 1, 1, 1);
      } else {
        // Popup Frame 2: a scrolled frame, shown straight from cv, then one that scrolls nothing, which brings cv level
        // through popup cv2 + eases its adaptive slot
        setNow(320);
        const f2 = lensAndAdaptiveFrame(0.7);
        H.renderScrollShift(0, 0, 400, 300, 0, -16);
        H.renderDirty(0, 0, 300, 100);
        H.present(f2.buf, f2.n, 1, 1, 1);
        H.renderDirty(0, 0, 10, 10);
        H.present(f2.buf, f2.n, 1, 1, 1);
      }
    }
  }, () => {}, () => {}, () => {}, () => {});

  H.groupSet(91, inst(1, 2, 3, 4, 0), [0], 1);
  // Window 0 Frame 1: partial dirty rect builds main cv baseline (1280x800) + lensLv + initial adaptive slot
  setNow(100);
  const mf1 = lensAndAdaptiveFrame(1.0);
  H.renderDirty(0, 0, 200, 100);
  H.present(mf1.buf, mf1.n, 1, 1, 1);
  assert.equal(mainGl.canvasTextures(1280, 800).length, 1, 'main window allocated cv baseline only');

  // Queue a pending scrollShift on Window 0 BEFORE switching to popup (must stay isolated to Window 0)
  H.renderScrollShift(0, 0, 640, 400, 0, -24);
  H.renderDirty(0, 0, 300, 100);

  // Open popup window 1 (JSON spec in 3rd argument) and run Popup Frame 1 (no scrollShift on popup)
  await Promise.resolve();
  const wid = H.windows(1, 0, JSON.stringify({ title: 'sub', w: 400, h: 300 }));
  assert.equal(wid, 1);
  const pop = popups[0];
  H.requestFrame();
  pop.rafs.shift()();
  assert.equal(popupFrameCount, 1);
  assert.equal(pop.gl.canvasTextures(800, 600).length, 1, 'popup Frame 1 allocated cv only (did not inherit main shiftHas)');

  // Now present Window 0 Frame 2: pending shiftHas survived popup switch -> scrolled frame shown straight
  // from cv, and the next, which scrolls nothing, allocates main cv2 + eases its adaptive slot
  setNow(210);
  const mf2 = lensAndAdaptiveFrame(0.8);
  H.present(mf2.buf, mf2.n, 1, 1, 1);
  assert.equal(mainGl.canvasTextures(1280, 800).length, 1, 'a frame scrolled needs no second canvas');
  H.renderDirty(0, 0, 10, 10);
  H.present(mf2.buf, mf2.n, 1, 1, 1);
  assert.equal(mainGl.canvasTextures(1280, 800).length, 2, 'main window preserved shiftHas and allocated cv2');

  const mainDeletedBeforePopupClose = {
    tex: mainGl.deleted.tex.size,
    fb: mainGl.deleted.fb.size,
    buf: mainGl.deleted.buf.size,
    sync: mainGl.deleted.sync.size,
  };

  // Run Popup Frame 2 -> allocates popup cv2 + eases the popup's adaptive slot
  H.requestFrame();
  pop.rafs.shift()();
  assert.equal(popupFrameCount, 2);
  assert.equal(pop.gl.canvasTextures(800, 600).length, 2, 'popup Frame 2 allocated both cv and cv2');
  assert.ok(pop.gl.created.fb.size >= 10, 'popup allocated lensLv (4) + cv/cv2 (2) + lv/ad FBOs');
  assert.ok(pop.gl.created.buf.size >= 1, 'popup allocated quadBuf');
  assert.deepEqual(
    { tex: mainGl.deleted.tex.size, fb: mainGl.deleted.fb.size, buf: mainGl.deleted.buf.size, sync: mainGl.deleted.sync.size },
    mainDeletedBeforePopupClose,
    'popup frames must not delete or clobber main window GL resources',
  );

  // Close popup -> slotGone (queued in microtask) must delete popup's lensLv, cv, cv2 textures/FBOs & buffers/fences
  assert.equal(H.testGroups.get(91).owner, 0);
  assert.equal(H.testGroups.get(92).owner, wid);
  const popupCvPair = pop.gl.canvasTextures(800, 600);
  H.windows(3, wid);
  await Promise.resolve();
  assert.deepEqual([...H.testGroups.keys()], [91]);
  for (const tex of popupCvPair) {
    assert.ok(pop.gl.deleted.tex.has(tex), `popup cv/cv2 texture ${tex.id} must be deleted in slotGone`);
  }
  for (const tex of pop.gl.created.tex) {
    assert.ok(pop.gl.deleted.tex.has(tex), `popup texture ${tex.id} must be deleted in slotGone`);
  }
  for (const fb of pop.gl.created.fb) {
    assert.ok(pop.gl.deleted.fb.has(fb), `popup framebuffer ${fb.id} must be deleted in slotGone`);
  }
  for (const buf of pop.gl.created.buf) {
    assert.ok(pop.gl.deleted.buf.has(buf), `popup buffer ${buf.id} (quadBuf) must be deleted in slotGone`);
  }
  for (const sync of pop.gl.created.sync) {
    assert.ok(pop.gl.deleted.sync.has(sync), `popup sync ${sync.id} must be deleted in slotGone`);
  }
  assert.deepEqual(
    { tex: mainGl.deleted.tex.size, fb: mainGl.deleted.fb.size, buf: mainGl.deleted.buf.size, sync: mainGl.deleted.sync.size },
    mainDeletedBeforePopupClose,
    'closing popup must not delete any main window GL resources',
  );

  // Main window continues presenting cleanly after popup closes
  setNow(450);
  const mf3 = lensAndAdaptiveFrame(0.6);
  H.renderDirty(0, 0, 100, 100);
  H.present(mf3.buf, mf3.n, 1, 1, 1);
  assert.equal(H.backendKind(), 'webgl2');
});

test('unified H.present routes H.refFrame readback, H.renderInfo, and H.drive(10/11) through renderBackend', () => {
  // Static guard: single H.present definition in web/host.js
  const presentDefs = hostSource.match(/\bH\.present\s*=/g) || [];
  assert.equal(presentDefs.length, 1, 'web/host.js must have a single unified H.present definition');

  const env = createHostEnv({
    w: 2,
    h: 2,
    dpr: 1,
    glFactory: () => createTrackedGl({
      readPixelsFill(_x, _y, w, h, _fmt, _type, dst) {
        // Bottom row (y=0 in GL) = red, top row (y=1 in GL) = blue
        for (let x = 0; x < w; x++) {
          const b = x * 4;
          dst[b] = 255; dst[b + 1] = 0; dst[b + 2] = 0; dst[b + 3] = 255;
          const t = (w + x) * 4;
          dst[t] = 0; dst[t + 1] = 0; dst[t + 2] = 255; dst[t + 3] = 255;
        }
      },
    }),
  });
  const { H, mainGl, mainCanvas, win } = env;
  win.navigator.webdriver = true;
  H.run('ref', () => {}, () => {}, () => {}, () => {}, () => {});

  assert.equal(H.renderInfo(), 'ANGLE (Mock GPU)');
  assert.equal(H.refFrame('snap1'), true);
  const f = singleRectFrame();
  H.present(f.buf, f.n, 1, 1, 1);
  assert.equal(mainGl.readPixelsCalls, 1, 'H.refFrame triggers readback on next H.present');
  assert.equal(win.__mbref.snap1, 'data:image/png;base64,MOCK_REF');
  // Top row in flipped 2D ImageData must be blue (0,0,255,255), bottom row red (255,0,0,255)
  assert.deepEqual(Array.from(env.lastRefImage.data.slice(0, 4)), [0, 0, 255, 255]);
  assert.deepEqual(Array.from(env.lastRefImage.data.slice(8, 12)), [255, 0, 0, 255]);

  // Subsequent present must not call readPixels again
  H.present(f.buf, f.n, 1, 1, 1);
  assert.equal(mainGl.readPixelsCalls, 1);

  // H.drive(10/11) context loss & restore
  assert.equal(H.drive(99), false);
  assert.equal(H.drive(11), false);
  assert.equal(H.drive(10), true);
  assert.equal(mainGl.loseContextCalls, 1);
  assert.equal(H.drive(11), false);
  mainCanvas.dispatch('webglcontextlost', { preventDefault() {} });
  mainGl.setLost(false);
  mainCanvas.dispatch('webglcontextrestored', {});
  assert.equal(H.drive(11), true);
});

test('?INVAR_WEB_BACKEND=webgl2 keeps synchronous setupGL and makes 0 navigator.gpu.requestAdapter calls', () => {
  let gpuProbeCalls = 0;
  const env = createHostEnv({
    search: '?INVAR_WEB_BACKEND=webgl2',
    navigatorExtra: {
      gpu: {
        requestAdapter() {
          gpuProbeCalls++;
          throw new Error('navigator.gpu.requestAdapter must not be called in PR 1 / webgl2 mode');
        },
      },
    },
  });
  const { H } = env;
  assert.equal(H.env('INVAR_WEB_BACKEND'), 'webgl2');
  assert.equal(H.backendInfo().requested, 'webgl2');
  assert.equal(gpuProbeCalls, 0);

  H.run('sync-gl', () => {}, () => {}, () => {}, () => {}, () => {});
  // Synchronous: backendKind is immediately 'webgl2' right after H.run returns (no microtask wait)
  assert.equal(H.backendKind(), 'webgl2');
  assert.equal(H.backendInfo().backend, 'webgl2');
  assert.equal(H.backendInfo().requested, 'webgl2');
  assert.equal(H.backendInfo().fallbackReason, null);
  assert.equal(gpuProbeCalls, 0);
});

test('pion_host_bridge startup failure: 0 WASM re-entry, 0 desktop listeners, 1 cancelable invar:fatal with H.stopped() === true', async () => {
  const env = createHostEnv({ nullMainGl: true });
  const { H, win } = env;
  const fatalSnapshots = [];
  win.addEventListener('invar:fatal', (ev) => {
    fatalSnapshots.push({
      cancelable: ev.cancelable,
      backend: ev.detail?.backend,
      reason: ev.detail?.reason,
      stopped: H.stopped(),
      backendKind: H.backendKind(),
    });
  });

  const saved = {
    window: globalThis.window,
    document: globalThis.document,
    __mbhost: globalThis.__mbhost,
  };
  let wasmCalls = 0;
  try {
    globalThis.window = win;
    globalThis.document = win.document;
    globalThis.__mbhost = H;

    const rt = {
      imports: { pion_rt: {} },
      readUtf8: () => 'fail',
      getMemory: () => null,
      getExports: () => ({
        web_frame: () => { wasmCalls++; },
        web_app_state: () => { wasmCalls++; },
        web_outside: () => { wasmCalls++; },
        web_key: () => { wasmCalls++; },
        web_key_up: () => { wasmCalls++; },
      }),
    };
    attachHostBridge(rt);
    const b = rt.imports.pion_rt;

    // Register appState + outside before mb_web_run, mirroring ui::run()
    b.mb_web_set_app_state();
    b.mb_web_set_outside();
    const keydownBefore = (win.listeners.get('keydown') || []).length;
    const keyupBefore = (win.listeners.get('keyup') || []).length;

    assert.doesNotThrow(() => b.mb_web_run(0, 4));
    assert.equal(H.stopped(), true);
    assert.equal(H.backendKind(), 'none');
    assert.equal(fatalSnapshots.length, 1, 'invar:fatal dispatched exactly once');
    assert.equal(fatalSnapshots[0].cancelable, true, 'invar:fatal must be cancelable');
    assert.equal(fatalSnapshots[0].stopped, true, 'H.stopped() must already be true inside invar:fatal');
    assert.equal(fatalSnapshots[0].backend, 'none');
    assert.equal(fatalSnapshots[0].reason, 'wgpu-unsupported+webgl2-failed');

    // Desktop listeners must not be attached after failed startup
    assert.equal((win.listeners.get('keydown') || []).length, keydownBefore, 'no desktop keydown listener attached');
    assert.equal((win.listeners.get('keyup') || []).length, keyupBefore, 'no desktop keyup listener attached');

    // Trigger focus/blur/keyup/tellState + drain microtasks: 0 WASM re-entry
    win.dispatch('focus', {});
    win.dispatch('blur', {});
    win.dispatch('keyup', { key: 'a', code: 'KeyA' });
    if (typeof H.tellState === 'function') H.tellState();
    await new Promise((r) => setImmediate(r));
    assert.equal(wasmCalls, 0, 'no WASM export may be re-entered after startup failure');
    assert.equal(fatalSnapshots.length, 1, 'no duplicate invar:fatal after subsequent events');
  } finally {
    globalThis.window = saved.window;
    globalThis.document = saved.document;
    globalThis.__mbhost = saved.__mbhost;
  }
});

test('partial WebGL2 setupGL throw clears gl and keeps H.backendInfo().renderer === "" without throwing', async () => {
  const env = createHostEnv({
    glFactory: () => {
      const tracked = createTrackedGl();
      let failed = false;
      const origGetParam = tracked.gl.getParameter;
      tracked.gl.createBuffer = () => { failed = true; throw new Error('WebGL2 createBuffer OOM'); };
      tracked.gl.getParameter = (p) => {
        if (failed) throw new Error('broken gl getParameter after OOM');
        return origGetParam(p);
      };
      return tracked;
    },
  });
  const { H, win } = env;
  let stoppedInFatal = null;
  let infoInFatal = null;
  win.addEventListener('invar:fatal', () => {
    stoppedInFatal = H.stopped();
    infoInFatal = H.backendInfo();
  });

  assert.doesNotThrow(() => H.run('partial-gl', () => {}, () => {}, () => {}, () => {}, () => {}));
  assert.equal(H.backendKind(), 'none');
  assert.equal(H.stopped(), true);
  assert.equal(stoppedInFatal, true, 'H.stopped() is true inside invar:fatal');
  assert.deepEqual({ ...(await H.ready) }, { backend: 'none', fallbackReason: 'wgpu-unsupported+webgl2-failed' });
  assert.deepEqual({ ...infoInFatal }, {
    backend: 'none',
    requested: 'webgpu',
    fallbackReason: 'wgpu-unsupported+webgl2-failed',
    renderer: '',
  });
  assert.deepEqual({ ...H.backendInfo() }, {
    backend: 'none',
    requested: 'webgpu',
    fallbackReason: 'wgpu-unsupported+webgl2-failed',
    renderer: '',
  });
  const fatal = env.events.filter((e) => e.type === 'invar:fatal');
  assert.equal(fatal.length, 1);
  assert.equal(fatal[0].cancelable, true);
  assert.match(String(fatal[0].detail.error?.message), /createBuffer OOM/);
});

test('hb.enter() blocks WASM re-entry inside invar:fatal listener and after async fallbackToWebGL2 failure', async () => {
  const saved = {
    window: globalThis.window,
    document: globalThis.document,
    __mbhost: globalThis.__mbhost,
  };
  try {
    // 1. Inside synchronous invar:fatal listener (before H.run returns to mb_web_run)
    const env1 = createHostEnv({ nullMainGl: true });
    let calls1 = 0;
    let fatalCount1 = 0;
    const raw1 = {
      web_key_up: () => { calls1++; throw new Error('must not enter wasm'); },
    };
    globalThis.window = env1.win;
    globalThis.document = env1.win.document;
    globalThis.__mbhost = env1.H;
    const rt1 = { imports: { pion_rt: {} }, readUtf8: () => 'fail', getMemory: () => null, getExports: () => raw1 };
    const hb1 = attachHostBridge(rt1);
    env1.win.addEventListener('invar:fatal', () => {
      fatalCount1++;
      hb1.enter(raw1.web_key_up, 0, 0);
    });
    assert.doesNotThrow(() => rt1.imports.pion_rt.mb_web_run(0, 4));
    assert.equal(calls1, 0, 'hb.enter() inside invar:fatal must not enter WASM');
    assert.equal(fatalCount1, 1, 'hb.enter() inside invar:fatal must not emit duplicate invar:fatal');
    assert.ok(hb1.dead(), 'hb.dead() must be set');

    // 2. After async WebGPU -> WebGL2 fallback failure (requestAdapter returns null, WebGL2 null)
    const env2 = createHostEnv({
      search: '?INVAR_WEB_BACKEND=webgpu',
      nullMainGl: true,
      navigatorExtra: { gpu: { requestAdapter: () => Promise.resolve(null) } },
    });
    let calls2 = 0;
    let fatalCount2 = 0;
    const raw2 = {
      web_key_up: () => { calls2++; throw new Error('must not enter wasm after async fatal'); },
    };
    globalThis.window = env2.win;
    globalThis.document = env2.win.document;
    globalThis.__mbhost = env2.H;
    const rt2 = { imports: { pion_rt: {} }, readUtf8: () => 'async-fail', getMemory: () => null, getExports: () => raw2 };
    const hb2 = attachHostBridge(rt2);
    env2.win.addEventListener('invar:fatal', () => { fatalCount2++; });
    assert.doesNotThrow(() => rt2.imports.pion_rt.mb_web_run(0, 10));
    const ready2 = await env2.H.ready;
    assert.equal(ready2.backend, 'none');
    assert.equal(env2.H.stopped(), true);
    assert.equal(fatalCount2, 1);
    hb2.enter(raw2.web_key_up, 0, 0);
    assert.equal(calls2, 0, 'hb.enter() after async fallbackToWebGL2 failure must not enter WASM');
    assert.equal(fatalCount2, 1, 'no duplicate invar:fatal after async failure');
    assert.ok(hb2.dead(), 'hb.dead() must be set after hb.enter() sees H.stopped()');
  } finally {
    globalThis.window = saved.window;
    globalThis.document = saved.document;
    globalThis.__mbhost = saved.__mbhost;
  }
});

test('AGENTS.md 1.5 and MERGING.md renderer gates name all 5 renderers, WebGPU and WebGL2', () => {
  const read = (rel) => readFileSync(new URL(`../${rel}`, import.meta.url), 'utf8');
  const agents = read('AGENTS.md');
  const start = agents.indexOf('### 1.5 ');
  assert.ok(start >= 0, 'AGENTS.md must keep its renderer lockstep rule (### 1.5)');
  const next = agents.indexOf('\n### ', start + 1);
  const lockstep = agents.slice(start, next < 0 ? undefined : next);
  const evidence = read('MERGING.md').split('\n').find((line) => line.trimStart().startsWith('- A renderer ('));
  assert.ok(evidence, 'MERGING.md must keep its renderer evidence rule (- A renderer (...))');
  const renderers = ['apple_render.m', 'gles_render.h', 'win_render.cpp', 'web/host_webgpu.js', 'web/host.js'];
  for (const [name, text] of [['AGENTS.md 1.5', lockstep], ['MERGING.md renderer evidence', evidence]]) {
    for (const r of renderers) assert.ok(text.includes(`\`${r}\``) || text.includes(`/${r}\``), `${name} must name ${r}`);
    for (const b of ['WebGPU', 'WebGL2']) assert.ok(text.includes(b), `${name} must name ${b}`);
  }
  assert.match(lockstep, /all 5 /, 'AGENTS.md 1.5 must keep all 5 renderers in lockstep');
});
