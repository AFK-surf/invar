#!/usr/bin/env node
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import test from 'node:test';
import vm from 'node:vm';

const HOST_SRC = readFileSync(new URL('../web/host.js', import.meta.url), 'utf8');

function makeQueryHost({ search = '', withListeners = true, fontSize = '16px', withObserver = true } = {}) {
  const mqls = new Map();
  let matchMediaCalls = 0;
  let matchesGetterCalls = 0;
  let searchParamReads = 0;
  let rafRequests = 0;
  let computedStyleCalls = 0;
  let currentFontSize = fontSize;
  const observers = [];
  const vvListeners = new Map();

  class CountingURLSearchParams extends URLSearchParams {
    get(k) {
      searchParamReads++;
      return super.get(k);
    }
  }

  const element = () => {
    const el = {
      style: {}, attributes: [], listeners: new Map(), setAttribute() {}, appendChild() {}, remove() {},
      addEventListener(name, f) { el.listeners.set(name, [...(el.listeners.get(name) || []), f]); },
      removeEventListener(name, f) { el.listeners.set(name, (el.listeners.get(name) || []).filter((x) => x !== f)); },
    };
    return el;
  };
  const canvas = { ...element(), width: 0, height: 0, getContext: () => null,
    getBoundingClientRect: () => ({ width: 360, height: 640, left: 0, top: 0 }) };
  const ime = element();
  const document = {
    title: 'query-cache', body: element(), head: element(), documentElement: element(),
    createElement: () => ({ ...element(), getContext: () => ({ measureText: () => ({ width: 8 }) }) }),
    getElementById: (id) => (id === 'c' ? canvas : ime),
    addEventListener() {},
  };

  const makeMql = (q) => {
    let val = false;
    const listeners = new Set();
    const obj = {
      media: q,
      get matches() { matchesGetterCalls++; return val; },
      _set(next, fire = true) {
        val = !!next;
        if (fire) for (const fn of [...listeners]) fn({ matches: val, media: q });
      },
      _listenerCount() { return listeners.size; },
    };
    if (withListeners) {
      obj.addEventListener = (ev, fn) => { if (ev === 'change') listeners.add(fn); };
      obj.removeEventListener = (ev, fn) => { if (ev === 'change') listeners.delete(fn); };
    }
    return obj;
  };

  const loc = { search };
  const visualViewport = withListeners ? {
    addEventListener(name, f) { vvListeners.set(name, [...(vvListeners.get(name) || []), f]); },
    removeEventListener(name, f) { vvListeners.set(name, (vvListeners.get(name) || []).filter((x) => x !== f)); },
  } : null;
  class FakeMutationObserver {
    constructor(cb) { this.cb = cb; this.connected = false; this.opts = null; observers.push(this); }
    observe(_target, opts) { this.connected = true; this.opts = opts || null; }
    disconnect() { this.connected = false; }
    _trigger() { if (this.connected) this.cb([]); }
  }
  const win = {
    ...element(),
    document,
    location: loc,
    navigator: { platform: 'MacIntel', webdriver: false },
    URLSearchParams: CountingURLSearchParams,
    Intl,
    Blob,
    devicePixelRatio: 2,
    visualViewport,
    ...(withObserver ? { MutationObserver: FakeMutationObserver } : {}),
    performance: { now: () => 0 },
    queueMicrotask,
    requestAnimationFrame() { rafRequests++; return rafRequests; },
    cancelAnimationFrame() {},
    getComputedStyle: () => {
      computedStyleCalls++;
      return { backgroundColor: '', fontSize: currentFontSize };
    },
    matchMedia(q) {
      matchMediaCalls++;
      let mq = mqls.get(q);
      if (!mq) {
        mq = makeMql(q);
        mqls.set(q, mq);
      }
      return mq;
    },
  };
  win.window = win;
  vm.runInNewContext(HOST_SRC, win, { filename: 'host.js' });
  const H = win.__mbhost;
  return {
    H,
    win,
    loc,
    mqls,
    observers,
    vvListeners,
    setFontSize: (s) => { currentFontSize = s; },
    fireWin: (ev) => { for (const f of [...(win.listeners.get(ev) || [])]) f(); },
    fireVv: (ev) => { for (const f of [...(vvListeners.get(ev) || [])]) f(); },
    counts: () => ({ matchMediaCalls, matchesGetterCalls, searchParamReads, rafRequests, computedStyleCalls }),
    resetCounts: () => { matchMediaCalls = 0; matchesGetterCalls = 0; searchParamReads = 0; rafRequests = 0; computedStyleCalls = 0; },
  };
}

test('H.mediaMatches, H.reduceTransparency and H.increaseContrast serve cached booleans and invalidate on change', () => {
  const { H, mqls, counts, resetCounts } = makeQueryHost();
  resetCounts();

  for (let i = 0; i < 60; i++) {
    assert.equal(H.mediaMatches('(prefers-color-scheme: dark)'), false);
    assert.equal(H.reduceTransparency(), false);
    assert.equal(H.increaseContrast(), false);
  }
  assert.equal(counts().matchMediaCalls, 0, 'pre-registered queries must not call matchMedia again');
  assert.equal(counts().matchesGetterCalls, 0, 'cached reads must not touch MediaQueryList.matches getter');

  // Dynamic query not in startup list: 1 matchMedia + 1 initial matches read, then 0 getter reads.
  assert.equal(H.mediaMatches('(forced-colors: active)'), false);
  assert.equal(counts().matchMediaCalls, 1);
  assert.equal(counts().matchesGetterCalls, 1);
  resetCounts();
  for (let i = 0; i < 20; i++) assert.equal(H.mediaMatches('(forced-colors: active)'), false);
  assert.equal(counts().matchesGetterCalls, 0);

  // Change event updates cached boolean immediately.
  mqls.get('(prefers-reduced-transparency: reduce)')._set(true, true);
  assert.equal(H.reduceTransparency(), true);
  assert.equal(counts().matchesGetterCalls, 0);

  mqls.get('(forced-colors: active)')._set(true, true);
  assert.equal(H.mediaMatches('(forced-colors: active)'), true);

  // H.stop removes all change listeners (zero leaks).
  const activeBeforeStop = [...mqls.values()].reduce((acc, m) => acc + m._listenerCount(), 0);
  assert.ok(activeBeforeStop >= 12, `expected >= 12 listeners before stop, got ${activeBeforeStop}`);
  H.stop();
  const activeAfterStop = [...mqls.values()].reduce((acc, m) => acc + m._listenerCount(), 0);
  assert.equal(activeAfterStop, 0, 'H.stop must unsubscribe all MediaQueryList change listeners');
});

test('H.mediaMatches falls back to live matches read when MediaQueryList has no listener API', () => {
  const { H, mqls } = makeQueryHost({ withListeners: false });
  const mq = mqls.get('(prefers-reduced-motion: reduce)');
  assert.equal(H.mediaMatches('(prefers-reduced-motion: reduce)'), false);
  mq._set(true, false);
  assert.equal(H.mediaMatches('(prefers-reduced-motion: reduce)'), true);
});

test('H.env caches lookups per location.search and falls back to startup parameters after a search change', () => {
  const { H, loc, counts, resetCounts } = makeQueryHost({ search: '?INVAR_BAR=yes&INVAR_FOO=1' });
  resetCounts();

  assert.equal(H.env('INVAR_FOO'), '1');
  assert.equal(H.env('INVAR_BAR'), 'yes');
  assert.equal(H.env('INVAR_MISSING'), '');
  const afterMisses = counts().searchParamReads;
  assert.ok(afterMisses > 0);
  resetCounts();

  for (let i = 0; i < 50; i++) {
    assert.equal(H.env('INVAR_FOO'), '1');
    assert.equal(H.env('INVAR_BAR'), 'yes');
    assert.equal(H.env('INVAR_MISSING'), '');
  }
  assert.equal(counts().searchParamReads, 0, 'repeated H.env reads with unchanged search must hit cache');

  // Changing location.search invalidates envCache immediately.
  loc.search = '?INVAR_FOO=2';
  assert.equal(H.env('INVAR_FOO'), '2');
  assert.equal(H.env('INVAR_BAR'), 'yes', 'initial startup params remain fallback');
});

test('H.fontScale caches getComputedStyle, invalidates on resize/visualViewport/DPR/MutationObserver/matchMedia, and cleans up on H.stop', () => {
  const { H, win, mqls, observers, vvListeners, setFontSize, fireWin, fireVv, counts, resetCounts } = makeQueryHost({ fontSize: '16px' });
  resetCounts();

  assert.equal(H.fontScale(), 1.0);
  assert.equal(counts().computedStyleCalls, 1);
  resetCounts();

  for (let i = 0; i < 60; i++) assert.equal(H.fontScale(), 1.0);
  assert.equal(counts().computedStyleCalls, 0, 'repeated H.fontScale reads must hit cache');

  // Window resize invalidates cache.
  setFontSize('20px');
  fireWin('resize');
  assert.equal(H.fontScale(), 1.25);
  assert.equal(counts().computedStyleCalls, 1);
  resetCounts();

  // visualViewport resize invalidates cache.
  setFontSize('24px');
  fireVv('resize');
  assert.equal(H.fontScale(), 1.5);
  assert.equal(counts().computedStyleCalls, 1);
  resetCounts();

  // devicePixelRatio change (browser zoom) invalidates cache immediately without waiting for resize.
  setFontSize('18px');
  win.devicePixelRatio = 2.5;
  assert.equal(H.fontScale(), 1.125);
  assert.equal(counts().computedStyleCalls, 1);
  resetCounts();

  // Root element attribute mutation (including data-* attributes, not only style/class) invalidates cache via MutationObserver.
  setFontSize('14px');
  assert.ok(observers.length >= 1 && observers.some((o) => o.connected));
  assert.ok(observers.every((o) => o.opts && o.opts.attributes === true && !('attributeFilter' in o.opts)),
    'MutationObserver must observe all root attributes (including data-*) without attributeFilter');
  for (const o of observers) o._trigger();
  assert.equal(H.fontScale(), 0.875);
  assert.equal(counts().computedStyleCalls, 1);
  resetCounts();

  // matchMedia change invalidates cache.
  setFontSize('16px');
  mqls.get('(prefers-contrast: more)')._set(true, true);
  assert.equal(H.fontScale(), 1.0);
  assert.equal(counts().computedStyleCalls, 1);

  // H.stop removes resize/visualViewport listeners and disconnects MutationObserver.
  H.stop();
  assert.equal((win.listeners.get('resize') || []).length, 0, 'window resize listener removed on H.stop');
  assert.equal((vvListeners.get('resize') || []).length, 0, 'visualViewport resize listener removed on H.stop');
  assert.ok(observers.every((o) => !o.connected), 'MutationObserver disconnected on H.stop');
});

test('H.fontScale falls back to live getComputedStyle when neither listeners nor MutationObserver exist', () => {
  const { H, win, setFontSize, counts, resetCounts } = makeQueryHost({ withListeners: false, withObserver: false, fontSize: '16px' });
  win.addEventListener = undefined;
  resetCounts();
  assert.equal(H.fontScale(), 1.0);
  setFontSize('20px');
  assert.equal(H.fontScale(), 1.25);
  assert.equal(counts().computedStyleCalls, 2);
});
