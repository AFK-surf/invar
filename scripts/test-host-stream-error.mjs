// Regression tests for WebCodecs VideoDecoder error handling, lazy keyframe restart,
// broken-event coalescing, and O(1) event queue draining in web/host.js.
import assert from 'node:assert/strict';
import { resolveObjectURL } from 'node:buffer';
import { readFileSync } from 'node:fs';
import test from 'node:test';
import vm from 'node:vm';
import { attachHostBridge } from '../web/pion_host_bridge.mjs';
import { createPionRuntime } from '../web/pion_wasm_rt_web.mjs';

function replaceGlobal(t, key, value) {
  const old = Object.getOwnPropertyDescriptor(globalThis, key);
  Object.defineProperty(globalThis, key, { value, configurable: true, writable: true });
  t.after(() => old ? Object.defineProperty(globalThis, key, old) : delete globalThis[key]);
}

for (const end of ['stop', 'exit']) test(`host ${end} closes queued and loading audio without another Wasm entry`, async t => {
  const { host, win } = errorBrowser();
  replaceGlobal(t, '__mbhost', host);
  const events = new EventTarget();
  const listeners = [];
  replaceGlobal(t, 'addEventListener', (name, fn, capture) => {
    listeners.push({ name, fn, capture });
    events.addEventListener(name, fn, { capture });
  });
  replaceGlobal(t, 'removeEventListener', (name, fn, capture) => {
    const i = listeners.findIndex(l => l.name === name && l.fn === fn && l.capture === capture);
    if (i >= 0) listeners.splice(i, 1);
    events.removeEventListener(name, fn, { capture });
  });
  const contexts = [], loads = [];
  let nodes = 0, ports = 0, disconnected = 0, resumes = 0;
  replaceGlobal(t, 'AudioContext', class {
    constructor() { contexts.push(this); }
    sampleRate = 48000;
    closes = 0;
    get audioWorklet() { return { addModule: () => new Promise(resolve => loads.push(resolve)) }; }
    async resume() { resumes++; }
    async close() { this.closes++; }
  });
  replaceGlobal(t, 'AudioWorkletNode', class {
    port = { postMessage() {}, close() { ports++; } };
    connect() { nodes++; }
    disconnect() { disconnected++; }
  });
  const { bridge } = attachHostBridge(createPionRuntime({ memory: new WebAssembly.Memory({ initial: 16 }) }));
  const call = (action, id) => bridge.mb_web_dispatch_buffer(20, action, id, 2, 3, 0, 32, 6);
  const active = call(0, 48000), loading = call(0, 48000);
  loads[0]();
  await tick();
  assert.equal(call(1, active), 3);
  assert.equal(call(2, active), 3);
  assert.equal(call(3, loading), 0);
  assert.deepEqual(listeners.map(l => l.name).sort(), ['keydown', 'keydown', 'pointerup', 'pointerup']);
  assert.equal(bridge.mb_web_dispatch_query(50, 1, 0), 2);
  if (end === 'exit') {
    bridge.mb_web_dispatch_command(24, 0, 0);
    assert.equal(win.__done, 0);
    assert.equal(win.document.title, 'DONE 0');
    assert.equal(host.stopped(), false);
  } else host.stop();
  assert.deepEqual(contexts.map(c => c.closes), [1, 1]);
  assert.equal(call(2, active), 0);
  assert.equal(listeners.length, 0);
  loads[1]();
  await tick();
  for (const name of ['pointerup', 'keydown']) events.dispatchEvent(new Event(name));
  assert.deepEqual([nodes, disconnected, ports, resumes], [1, 1, 1, 0]);
  assert.equal(bridge.mb_web_dispatch_query(50, 1, 0), 0);
  assert.equal(call(0, 48000), 0);
  host.stop();
  assert.deepEqual(contexts.map(c => c.closes), [1, 1]);
});

test('stereo output: bounded writes, silence, wrap, failure and close during load', async t => {
  const memory = new WebAssembly.Memory({ initial: 16 });
  const { bridge } = attachHostBridge(createPionRuntime({ memory }));
  const samples = new Float32Array(memory.buffer, 32, 8);
  const call = (action, id, length = 8, capacity = 3) =>
    bridge.mb_web_dispatch_buffer(20, action, id, 2, capacity, 0, 32, length);
  let processor, closed = 0, mode = 'ok', nodes = 0;
  replaceGlobal(t, 'AudioContext', class {
    state = 'suspended';
    sampleRate = 48000;
    async resume() { this.state = 'running'; }
    async close() { closed++; }
    get audioWorklet() {
      return { async addModule(url) {
        if (mode === 'reject') throw new Error('blocked');
        const source = await resolveObjectURL(url).text();
        vm.runInNewContext(source, {
          AudioWorkletProcessor: class { port = {}; },
          registerProcessor(_, Processor) { processor = Processor; },
        });
      } };
    }
  });
  assert.equal(bridge.mb_web_dispatch_query(50, 0, 0), 1);
  assert.equal(bridge.mb_web_dispatch_query(50, 1, 0), 0);
  let render, currentNode;
  const acks = [];
  replaceGlobal(t, 'AudioWorkletNode', class {
    constructor(_, optionsName, options) {
      currentNode = this;
      nodes++;
      const p = new processor(options);
      const port = this.port = { close() {} };
      port.postMessage = (data, transfer) => p.port.onmessage({ data: structuredClone(data, { transfer }) });
      p.port.postMessage = (data, transfer) => {
        const message = { data: structuredClone(data, { transfer }) };
        if (mode === 'delay') acks.push(() => port.onmessage(message));
        else port.onmessage(message);
      };
      render = n => {
        const out = [new Float32Array(n).fill(9), new Float32Array(n).fill(9)];
        p.process([], [out]);
        return out.map(channel => [...channel]);
      };
    }
    connect() {}
    disconnect() {}
  });
  assert.equal(bridge.mb_web_dispatch_query(50, 1, 0), 2);
  const tick = () => new Promise(resolve => setImmediate(resolve));
  replaceGlobal(t, 'crossOriginIsolated', true);
  for (const isolated of [true, false]) {
    globalThis.crossOriginIsolated = isolated;
    const id = call(0, 48000);
    assert.equal(call(3, id), 0);
    assert.equal(call(1, id), 0);
    await tick();
    assert.equal(call(3, id), 1);
    call(4, id);
    assert.equal(call(3, id), 2);
    samples.set([1, -1, 2, -2, 3, -3, 4, -4]);
    assert.equal(call(1, id), 3);
    samples.fill(0);
    assert.equal(call(1, id), 0);
    assert.equal(call(2, id), 3);
    assert.deepEqual(render(2), [[1, 2], [-1, -2]]);
    assert.equal(call(2, id), isolated ? 1 : 3);
    assert.deepEqual(render(2), [[3, 0], [-3, 0]]);
    assert.equal(call(2, id), 0);
    samples.set([5, -5, 6, -6]);
    assert.equal(call(1, id, 4), 2);
    assert.deepEqual(render(3), [[5, 6, 0], [-5, -6, 0]]);
    call(5, id);
    call(5, id);
  }
  call(5, call(0, 48000));
  await tick();
  assert.equal(nodes, 2);
  mode = 'reject';
  const failed = call(0, 48000);
  await tick();
  assert.equal(call(3, failed), 3);
  assert.equal(call(1, failed), 0);
  call(5, failed);
  assert.equal(closed, 4);
  assert.equal(call(0, 44100), 0);
  assert.equal(closed, 5);
  mode = 'delay';
  const pooled = call(0, 48000, 0, 16);
  await tick();
  for (let i = 0; i < 8; i++) assert.equal(call(1, pooled, 2), 1);
  assert.equal(call(1, pooled, 2), 0);
  render(8);
  assert.equal(call(2, pooled), 8);
  assert.equal(call(1, pooled, 2), 0);
  acks.shift()();
  assert.equal(call(2, pooled), 7);
  assert.equal(call(1, pooled, 2), 1);
  currentNode.onprocessorerror();
  assert.equal(call(3, pooled), 3);
  assert.equal(call(2, pooled), 0);
  assert.equal(call(1, pooled), 0);
  call(5, pooled);
  assert.equal(closed, 6);
});

const source = readFileSync(new URL('../web/host.js', import.meta.url), 'utf8');
const AVCC = [1, 0x64, 0x00, 0x2a];
// Deterministic 64x64 zero-latency HEVC hvcC + IDR access unit (matching packages/host/tests/linux_stream_test.c).
const HVCC = Uint8Array.from([
  0x01, 0x01, 0x60, 0x00, 0x00, 0x00, 0x90, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1e, 0xf0, 0x00, 0xfc,
  0xfd, 0xf8, 0xf8, 0x00, 0x00, 0x0f, 0x03, 0xa0, 0x00, 0x01, 0x00, 0x18, 0x40, 0x01, 0x0c, 0x01,
  0xff, 0xff, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00,
  0x1e, 0xba, 0x02, 0x40, 0xa1, 0x00, 0x01, 0x00, 0x28, 0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00,
  0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x1e, 0xa0, 0x20, 0x81, 0x05, 0x96,
  0xea, 0x49, 0x32, 0xbc, 0x05, 0xa0, 0x20, 0x00, 0x00, 0x03, 0x00, 0x20, 0x00, 0x00, 0x03, 0x03,
  0x21, 0xa2, 0x00, 0x01, 0x00, 0x07, 0x44, 0x01, 0xc1, 0x72, 0xb4, 0x22, 0x40,
]);
const HEVC_AU = Uint8Array.from([
  0x00, 0x00, 0x00, 0x14, 0x28, 0x01, 0xaf, 0x78, 0xeb, 0x02, 0x01, 0xff,
  0xf6, 0x01, 0x1a, 0x0f, 0x49, 0x96, 0x3f, 0x7a, 0xcd, 0x45, 0x47, 0x9c,
]);
const tick = () => new Promise(resolve => setImmediate(resolve));
const mkFrame = (w = 16, h = 16) => ({
  width: w, height: h, displayWidth: w, displayHeight: h, closed: 0,
  close() { this.closed++; },
});

function errorBrowser({ onConfigure, onDecode, isConfigSupported } = {}) {
  const element = () => ({
    style: {}, listeners: new Map(),
    setAttribute() {},
    appendChild() {},
    insertBefore() {},
    addEventListener(name, f) { this.listeners.set(name, [...(this.listeners.get(name) || []), f]); },
    dispatch(name, e = {}) { for (const f of this.listeners.get(name) || []) f(e); },
  });
  const decoders = [];
  let frameRequests = 0;
  const gl = new Proxy({}, { get: (_, name) => {
    if (name === 'getShaderParameter' || name === 'getProgramParameter') return () => true;
    if (name === 'getExtension') return () => ({ loseContext() {}, restoreContext() {} });
    if (name === 'isContextLost') return () => false;
    return () => ({});
  } });
  const canvas = { ...element(), width: 0, height: 0, getContext: () => gl,
    getBoundingClientRect: () => ({ width: 200, height: 200, left: 0, top: 0 }) };
  const ime = element();
  const document = { body: element(), createElement: () => ({ ...element(), getContext: () => ({}) }),
    getElementById: id => id === 'c' ? canvas : ime, addEventListener() {} };
  class VideoDecoder {
    static isConfigSupported(cfg) {
      if (isConfigSupported) return isConfigSupported(cfg);
      return Promise.resolve({ supported: true });
    }
    constructor({ output, error }) {
      this.output = output;
      this.error = error;
      this.state = 'unconfigured';
      this.configured = 0;
      this.closed = 0;
      decoders.push(this);
    }
    configure(config) {
      this.configured++;
      this.state = 'configured';
      if (onConfigure) onConfigure(this, config);
    }
    decode(chunk) {
      if (onDecode) onDecode(this, chunk);
    }
    close() {
      this.closed++;
      this.state = 'closed';
    }
  }
  class EncodedVideoChunk { constructor(fields) { Object.assign(this, fields); } }
  const win = {
    ...element(), document, navigator: { platform: 'MacIntel' }, location: { search: '' }, URLSearchParams,
    Intl, Blob, VideoDecoder, EncodedVideoChunk, createImageBitmap: async () => null,
    devicePixelRatio: 1, performance: { now: () => 0 },
    requestAnimationFrame() { frameRequests++; return frameRequests; },
    cancelAnimationFrame() {},
    console: { warn() {}, log() {}, error() {} },
  };
  win.window = win;
  vm.runInNewContext(source, win, { filename: 'host.js' });
  const host = win.__mbhost;
  host.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
  const drainEvents = (id) => {
    const out = [];
    for (let e = host.streamNext(id); e; e = host.streamNext(id)) out.push(e);
    return out;
  };
  return { host, win, document, decoders, drainEvents, getFrameRequests: () => frameRequests };
}

test('video view info writes ten doubles in Wasm memory and clears buffered and ended on replay', () => {
  const { host, document } = errorBrowser({});
  const create = document.createElement;
  const video = create('video');
  document.createElement = tag => tag === 'video' ? video : create(tag);
  Object.assign(video, {
    duration: 12, currentTime: 12, videoWidth: 640, videoHeight: 360, ended: true, readyState: 4,
    buffered: { length: 1, start: () => 0, end: () => 12 },
  });
  const id = host.viewOpen(1, 'video/mp4');
  video.dispatch('loadedmetadata');
  video.dispatch('loadeddata');

  const memory = new WebAssembly.Memory({ initial: 1 });
  const { bridge } = attachHostBridge(createPionRuntime({ memory }));
  const cells = new Float64Array(memory.buffer, 56, 12);
  cells.fill(-77);
  const previous = globalThis.__mbhost;
  globalThis.__mbhost = host;
  try {
    assert.equal(bridge.mb_web_view_info(id, 64n), 1);
    assert.deepEqual([...cells], [-77, 12000, 12000, 0, 640, 360, 0, 1, 0, 12000, 1, -77]);
    Object.assign(video, { currentTime: 0, ended: false, readyState: 2, buffered: { length: 0 } });
    assert.equal(bridge.mb_web_view_info(id, 64n), 1);
    assert.deepEqual([...cells], [-77, 12000, 0, 1, 640, 360, 0, 1, 1, 0, 0, -77]);
    cells.fill(-77);
    assert.equal(bridge.mb_web_view_info(-1, 64n), -1);
    assert.ok(cells.every(x => x === -77));
  } finally {
    if (previous === undefined) delete globalThis.__mbhost;
    else globalThis.__mbhost = previous;
  }
});

test('a camera frame of brightness crosses into Wasm memory once, its size beside it; none writes 0 by 0', () => {
  const memory = new WebAssembly.Memory({ initial: 1 });
  const rt = createPionRuntime({ memory });
  const { bridge } = attachHostBridge(rt);
  const at = Number(rt.imports.pion_rt.pion_ptr_alloc(16n));
  const previous = globalThis.__mbhost;
  // (more bytes than the memory has: it grows as they are allocated)
  const data = Uint8Array.from({ length: 300 * 400 }, (_, i) => i % 251);
  const ready = [{ data, w: 300, h: 400 }];
  globalThis.__mbhost = { viewLuma: () => ready.shift() || null };
  const dims = () => [...new Int32Array(memory.buffer, at, 4)];
  try {
    new Int32Array(memory.buffer, at, 4).fill(-77);
    const ptr = bridge.mb_web_view_luma(1, BigInt(at + 4));
    assert.ok(memory.buffer.byteLength > 65536, 'grown');
    assert.equal(bridge.mb_web_last_bytes_len(), data.length);
    assert.ok(Buffer.from(memory.buffer, Number(ptr), data.length).equals(data), 'its bytes');
    assert.deepEqual(dims(), [-77, 300, 400, -77]);
    assert.equal(bridge.mb_web_view_luma(1, BigInt(at + 4)), 0n);
    assert.equal(bridge.mb_web_last_bytes_len(), 0);
    assert.deepEqual(dims(), [-77, 0, 0, -77]);
  } finally {
    if (previous === undefined) delete globalThis.__mbhost;
    else globalThis.__mbhost = previous;
  }
});

test('async configure() error does not loop and stops retrying after 3 consecutive 0-output failures until new config', async () => {
  let failConfigure = true;
  const b = errorBrowser({
    onConfigure(dec) {
      if (failConfigure) {
        setImmediate(() => {
          if (dec.state !== 'closed') {
            dec.state = 'closed';
            dec.error(new Error('EncodingError: configure failed'));
          }
        });
      }
    },
    onDecode(dec, chunk) {
      if (failConfigure) return;
      const f = mkFrame();
      f.timestamp = chunk.timestamp;
      dec.output(f);
    },
  });
  await tick();
  const id = b.host.streamOpen();
  b.host.streamH264(id, AVCC, 16, 16);
  // Wait several event-loop turns: previously this spun infinitely creating decoders and pushing 'b'.
  for (let i = 0; i < 6; i++) await tick();
  assert.equal(b.decoders.length, 1, 'error() must not eagerly recreate a failing decoder');
  assert.deepEqual(b.drainEvents(id), ['b'], 'exactly one broken signal emitted');

  // Keyframe 1 -> 2nd consecutive 0-output failure -> emits 'b'.
  b.host.streamFrame(id, [1], true, 100);
  await tick();
  assert.equal(b.decoders.length, 2);
  assert.deepEqual(b.drainEvents(id), ['d 100', 'b']);

  // Keyframe 2 -> 3rd consecutive 0-output failure -> marks configBad, stops requesting keyframes.
  b.host.streamFrame(id, [1], true, 200);
  await tick();
  assert.equal(b.decoders.length, 3);
  assert.deepEqual(b.drainEvents(id), ['d 200']);

  // Further keyframes on the same bad config must drop cleanly without creating any new decoder.
  b.host.streamFrame(id, [1], true, 300);
  b.host.streamFrame(id, [1], true, 400);
  await tick();
  assert.equal(b.decoders.length, 3, 'configBad must suppress further decoder creations');
  assert.deepEqual(b.drainEvents(id), ['d 300', 'd 400']);

  // A fresh H.264 config clears configBad and resumes normal decoding.
  failConfigure = false;
  b.host.streamH264(id, AVCC, 32, 32);
  assert.equal(b.decoders.length, 4);
  b.host.streamFrame(id, [1], true, 500);
  assert.deepEqual(b.drainEvents(id), ['f 500 16 16']);
  b.host.streamClose(id);
});

test('idle decoder reclamation stays quiet while paused and recovers lazily on the next keyframe', async () => {
  const b = errorBrowser({
    onDecode(dec, chunk) {
      const f = mkFrame();
      f.timestamp = chunk.timestamp;
      dec.output(f);
    },
  });
  await tick();
  const id = b.host.streamOpen();
  b.host.streamH264(id, AVCC, 16, 16);
  b.host.streamFrame(id, [1], true, 1000);
  assert.deepEqual(b.drainEvents(id), ['f 1000 16 16']);

  // Simulate Chrome reclaiming the idle VideoDecoder while the screen is paused/covered.
  const first = b.decoders[0];
  first.state = 'closed';
  first.error(new Error('QuotaExceededError: decoder reclaimed'));
  for (let i = 0; i < 4; i++) await tick();
  assert.equal(b.decoders.length, 1, 'idle reclamation must not allocate a replacement decoder');
  assert.deepEqual(b.drainEvents(id), ['b']);

  // Delta frame before recovery keyframe is dropped cleanly without creating a decoder.
  b.host.streamFrame(id, [1], false, 2000);
  assert.equal(b.decoders.length, 1);
  assert.deepEqual(b.drainEvents(id), ['d 2000']);

  // Next keyframe lazily recreates the decoder and decodes immediately.
  b.host.streamFrame(id, [1], true, 3000);
  assert.equal(b.decoders.length, 2);
  assert.deepEqual(b.drainEvents(id), ['f 3000 16 16']);
  b.host.streamClose(id);
});

test('synchronous decode() failure recovers on keyframe and resets failStreak after successful output', async () => {
  let throwNext = false;
  const b = errorBrowser({
    onDecode(dec, chunk) {
      if (throwNext) {
        throwNext = false;
        throw new Error('corrupt chunk');
      }
      const f = mkFrame();
      f.timestamp = chunk.timestamp;
      dec.output(f);
    },
  });
  await tick();
  const id = b.host.streamOpen();
  b.host.streamH264(id, AVCC, 16, 16);

  // Repeated isolated transient errors (more than MAX_DECODER_FAIL_STREAK = 3) must always recover
  // because each successful output resets failStreak to 0.
  for (let round = 0; round < 5; round++) {
    const base = (round + 1) * 10_000;
    b.host.streamFrame(id, [1], true, base);
    assert.deepEqual(b.drainEvents(id), [`f ${base} 16 16`]);
    throwNext = true;
    b.host.streamFrame(id, [1], false, base + 1000);
    assert.deepEqual(b.drainEvents(id), [`d ${base + 1000}`, 'b']);
  }
  assert.equal(b.decoders.length, 5);
  b.host.streamClose(id);
});

test('event queue drains large backlogs in FIFO order and coalesces duplicate pending broken events', async () => {
  const b = errorBrowser();
  await tick();
  const id = b.host.streamOpen();
  // Enqueue 4096 dropped-frame events before any decoder config.
  const N = 4096;
  for (let i = 0; i < N; i++) {
    b.host.streamFrame(id, [1], false, i);
  }
  const drained = b.drainEvents(id);
  assert.equal(drained.length, N);
  assert.equal(drained[0], 'd 0');
  assert.equal(drained[N - 1], `d ${N - 1}`);
  assert.equal(b.host.streamNext(id), '');

  // Coalesce repeated 'b' events while one is already pending, then allow a new 'b' once drained.
  // Decode a frame first so failStreak stays at 0 and the 3-strike breaker does not interfere.
  const b2 = errorBrowser({
    onDecode(dec, chunk) {
      const f = mkFrame();
      f.timestamp = chunk.timestamp;
      dec.output(f);
    },
  });
  await tick();
  const id2 = b2.host.streamOpen();
  b2.host.streamH264(id2, AVCC, 16, 16);
  b2.host.streamFrame(id2, [1], true, 1);
  b2.decoders[0].error(new Error('first'));
  // Trigger a second error on a freshly recreated decoder before draining 'b'.
  b2.host.streamFrame(id2, [1], true, 2);
  b2.decoders[1].error(new Error('second'));
  const events = b2.drainEvents(id2);
  assert.equal(events.filter(e => e === 'b').length, 1, 'duplicate pending b must be coalesced');

  // After draining 'b', a subsequent failure emits 'b' again without needing a new config.
  b2.host.streamFrame(id2, [1], true, 3);
  b2.decoders[2].error(new Error('third'));
  assert.equal(b2.drainEvents(id2).filter(e => e === 'b').length, 1, 'draining b must clear brokenPending');
  b2.host.streamClose(id2);
  b.host.streamClose(id);
});

test('resending identical H.264 config on keyframe still trips 3-strike breaker, while a changed config resets it', async () => {
  let failConfigure = true;
  const b = errorBrowser({
    onConfigure(dec) {
      if (failConfigure) {
        setImmediate(() => {
          if (dec.state !== 'closed') {
            dec.state = 'closed';
            dec.error(new Error('EncodingError: unsupported config'));
          }
        });
      }
    },
    onDecode(dec, chunk) {
      if (failConfigure) return;
      const f = mkFrame();
      f.timestamp = chunk.timestamp;
      dec.output(f);
    },
  });
  await tick();
  const id = b.host.streamOpen();
  // Simulate X11/Android senders that resend the exact same AVCC + dimensions after every 'b'.
  b.host.streamH264(id, AVCC, 1920, 1080);
  await tick();
  let totalBroken = 0;
  for (let round = 1; round <= 20; round++) {
    const evs = b.drainEvents(id);
    const gotBroken = evs.filter(e => e === 'b').length;
    totalBroken += gotBroken;
    if (gotBroken > 0) {
      b.host.streamH264(id, AVCC, 1920, 1080);
      b.host.streamFrame(id, [1], true, round * 1000);
      await tick();
    }
  }
  assert.equal(totalBroken, 2, 'identical config resends must trip 3-strike breaker (2 broken signals, 3 decoders)');
  assert.equal(b.decoders.length, 3, 'identical config resends must stop allocating decoders after 3 failures');

  // Another identical config resend while tripped must remain suppressed.
  b.host.streamH264(id, AVCC, 1920, 1080);
  b.host.streamFrame(id, [1], true, 99_000);
  await tick();
  assert.equal(b.decoders.length, 3);
  assert.deepEqual(b.drainEvents(id), ['d 99000']);

  // A genuinely changed config (new dimensions or avcC) resets the breaker and decodes cleanly.
  failConfigure = false;
  b.host.streamH264(id, AVCC, 1280, 720);
  assert.equal(b.decoders.length, 4);
  b.host.streamFrame(id, [1], true, 100_000);
  assert.deepEqual(b.drainEvents(id), ['f 100000 16 16']);
  b.host.streamClose(id);
});

test('synchronous configure() throw closes the constructed VideoDecoder and unifies retry/breaker signaling', async () => {
  const b = errorBrowser({
    onConfigure() {
      throw new Error('NotSupportedError: sync configure failure');
    },
  });
  await tick();
  const id = b.host.streamOpen();
  b.host.streamH264(id, AVCC, 16, 16);
  assert.equal(b.decoders.length, 1);
  assert.equal(b.decoders[0].closed, 1, 'decoder must be closed when configure() throws synchronously');
  assert.deepEqual(b.drainEvents(id), ['b'], 'sync configure failure emits broken so sender sends a recovery keyframe');

  // 2nd sync throw on keyframe emits 'b'; 3rd trips breaker cleanly without further decoder creation.
  b.host.streamFrame(id, [1], true, 100);
  assert.equal(b.decoders.length, 2);
  assert.equal(b.decoders[1].closed, 1);
  assert.deepEqual(b.drainEvents(id), ['b', 'd 100']);

  b.host.streamFrame(id, [1], true, 200);
  assert.equal(b.decoders.length, 3);
  assert.equal(b.decoders[2].closed, 1);
  assert.deepEqual(b.drainEvents(id), ['d 200']);

  b.host.streamFrame(id, [1], true, 300);
  assert.equal(b.decoders.length, 3, 'tripped breaker suppresses further sync configure attempts');
  assert.deepEqual(b.drainEvents(id), ['d 300']);
  b.host.streamClose(id);
});

test('streamFlush(id, 0) resets the 3-strike breaker so reopen with the same config or keyframe recovers', async () => {
  let failConfigure = true;
  const b = errorBrowser({
    onConfigure(dec) {
      if (failConfigure) {
        setImmediate(() => {
          if (dec.state !== 'closed') {
            dec.state = 'closed';
            dec.error(new Error('EncodingError: transient GPU loss'));
          }
        });
      }
    },
    onDecode(dec, chunk) {
      if (failConfigure) return;
      const f = mkFrame();
      f.timestamp = chunk.timestamp;
      dec.output(f);
    },
  });
  await tick();
  const id = b.host.streamOpen();
  // Trip the 3-strike breaker on AVCC 1920x1080.
  b.host.streamH264(id, AVCC, 1920, 1080);
  await tick();
  b.host.streamFrame(id, [1], true, 100);
  await tick();
  b.host.streamFrame(id, [1], true, 200);
  await tick();
  assert.equal(b.decoders.length, 3);
  b.drainEvents(id);

  // Confirm tripped: identical config resend does not start a decoder.
  b.host.streamH264(id, AVCC, 1920, 1080);
  b.host.streamFrame(id, [1], true, 300);
  await tick();
  assert.equal(b.decoders.length, 3);
  assert.deepEqual(b.drainEvents(id), ['d 300']);

  // Explicit reopen flush resets the breaker; resending the EXACT SAME config now succeeds.
  failConfigure = false;
  b.host.streamFlush(id, 0);
  b.host.streamH264(id, AVCC, 1920, 1080);
  assert.equal(b.decoders.length, 4);
  b.host.streamFrame(id, [1], true, 400);
  assert.deepEqual(b.drainEvents(id), ['f 400 16 16']);

  // Also verify recovery via keyframe alone (without resending streamH264) after tripping + flush.
  failConfigure = true;
  b.host.streamH264(id, AVCC, 1280, 720);
  await tick();
  b.host.streamFrame(id, [1], true, 500);
  await tick();
  b.host.streamFrame(id, [1], true, 600);
  await tick();
  assert.equal(b.decoders.length, 7);
  b.drainEvents(id);

  failConfigure = false;
  b.host.streamFlush(id, 0);
  b.host.streamFrame(id, [1], true, 700);
  assert.equal(b.decoders.length, 8);
  assert.deepEqual(b.drainEvents(id), ['f 700 16 16']);
  b.host.streamClose(id);
});

test('HEVC streamHevc parses hvcC to RFC 6381 hvc1 codec string and decodes length-prefixed HVCC frames', async () => {
  const configs = [];
  const chunks = [];
  const b = errorBrowser({
    onConfigure(_dec, cfg) { configs.push(cfg); },
    onDecode(dec, chunk) {
      chunks.push(chunk);
      const f = mkFrame(64, 64);
      f.timestamp = chunk.timestamp;
      dec.output(f);
    },
  });
  await tick();
  assert.equal(b.host.h265Here(), 1);
  const id = b.host.streamOpen();
  b.host.streamHevc(id, HVCC, 64, 64);
  assert.equal(b.decoders.length, 1);
  assert.equal(configs.length, 1);
  assert.equal(configs[0].codec, 'hvc1.1.6.L30.90');
  assert.equal(configs[0].codedWidth, 64);
  assert.equal(configs[0].codedHeight, 64);
  assert.equal(configs[0].hardwareAcceleration, 'prefer-hardware');
  assert.equal(configs[0].optimizeForLatency, true);
  assert.deepEqual([...configs[0].description], [...HVCC]);

  b.host.streamFrame(id, HEVC_AU, true, 1000);
  assert.equal(chunks.length, 1);
  assert.equal(chunks[0].type, 'key');
  assert.deepEqual([...chunks[0].data], [...HEVC_AU]);
  assert.deepEqual(b.drainEvents(id), ['f 1000 64 64']);

  // Profile space A, High tier, profile 2, compat bit 2 & bit 31, multi-byte constraints with trailing zeros stripped, Level 5.1.
  const variant = HVCC.slice();
  variant[1] = (1 << 6) | (1 << 5) | 2; // profile_space=1 ('A'), tier=1 ('H'), profile_idc=2
  variant[2] = 0x20; variant[3] = 0x00; variant[4] = 0x00; variant[5] = 0x01; // bit-reversed -> 0x80000004
  variant[6] = 0xb0; variant[7] = 0x00; variant[8] = 0x01; variant[9] = 0x00; variant[10] = 0x00; variant[11] = 0x00;
  variant[12] = 153;
  b.host.streamHevc(id, variant, 1920, 1080);
  assert.equal(configs[1].codec, 'hvc1.A2.80000004.H153.B0.00.01');

  // All-zero compat flags and all-zero constraint bytes omit trailing constraint dots.
  const zeroConstraints = HVCC.slice();
  zeroConstraints.fill(0, 2, 12);
  zeroConstraints[12] = 120;
  b.host.streamHevc(id, zeroConstraints, 1280, 720);
  assert.equal(configs[2].codec, 'hvc1.1.0.L120');

  b.host.streamClose(id);
});

test('HEVC streamHevc rejects malformed hvcC records without starting a decoder', async () => {
  const b = errorBrowser();
  await tick();
  const id = b.host.streamOpen();
  const cases = [
    HVCC.slice(0, 22), // too short
    (() => { const x = HVCC.slice(); x[0] = 2; return x; })(), // bad configurationVersion
    (() => { const x = HVCC.slice(); x[21] = (x[21] & ~3) | 2; return x; })(), // lengthSizeMinusOne == 2 (3-byte length)
    (() => { const x = HVCC.slice(); x[23] |= 0x40; return x; })(), // reserved bit 6 set
    HVCC.slice(0, HVCC.length - 1), // truncated NAL
    Uint8Array.from([...HVCC, 0x00]), // trailing byte
    (() => { const x = HVCC.slice(); x[28] |= 0x80; return x; })(), // forbidden_zero_bit set in VPS
    (() => { const x = HVCC.slice(); x[29] &= ~0x07; return x; })(), // nuh_temporal_id_plus1 == 0
    (() => { const x = HVCC.slice(); x[28] = (33 << 1); return x; })(), // NALU type mismatch vs array type
    (() => { const x = HVCC.slice(0, 97); x[22] = 2; return x; })(), // missing PPS (only VPS + SPS)
  ];
  for (const bad of cases) {
    b.host.streamHevc(id, bad, 64, 64);
  }
  b.host.streamHevc(id, HVCC, 0, 64);
  b.host.streamHevc(id, HVCC, 64, 0);
  assert.equal(b.decoders.length, 0, 'malformed hvcC or non-positive dimensions must not construct a VideoDecoder');
  b.host.streamFrame(id, HEVC_AU, true, 100);
  assert.deepEqual(b.drainEvents(id), ['b', 'd 100'], 'invalid hvcC emits coalesced broken signal so caller can downgrade');
  b.host.streamClose(id);
});

test('HEVC failure breaker emits terminal broken signal on 3rd failure, switches cleanly to H.264, and isolates h265Here', async () => {
  let failHevc = true;
  const b = errorBrowser({
    onConfigure(dec, cfg) {
      dec.isHevc = cfg.codec.startsWith('hvc1.');
      if (failHevc && dec.isHevc) {
        setImmediate(() => {
          if (dec.state !== 'closed') {
            dec.state = 'closed';
            dec.error(new Error('EncodingError: HEVC unsupported at runtime'));
          }
        });
      }
    },
    onDecode(dec, chunk) {
      if (failHevc && dec.isHevc) return;
      const f = mkFrame(64, 64);
      f.timestamp = chunk.timestamp;
      dec.output(f);
    },
  });
  await tick();
  const id = b.host.streamOpen();
  b.host.streamHevc(id, HVCC, 64, 64);
  await tick();
  assert.deepEqual(b.drainEvents(id), ['b'], '1st HEVC failure emits broken');
  b.host.streamFrame(id, HEVC_AU, true, 100);
  await tick();
  assert.deepEqual(b.drainEvents(id), ['d 100', 'b'], '2nd HEVC failure emits broken');
  b.host.streamFrame(id, HEVC_AU, true, 200);
  await tick();
  assert.equal(b.decoders.length, 3);
  assert.deepEqual(b.drainEvents(id), ['d 200', 'b'], '3rd HEVC failure emits one final terminal broken signal');

  // Further identical HEVC configs or keyframes while tripped stay quiet (no loop, no extra broken).
  b.host.streamHevc(id, HVCC, 64, 64);
  b.host.streamFrame(id, HEVC_AU, true, 250);
  await tick();
  assert.equal(b.decoders.length, 3);
  assert.deepEqual(b.drainEvents(id), ['d 250']);
  assert.equal(b.host.h265Here(), 1, 'per-stream HEVC failure must not clear global h265Here()');

  // Tripped on HEVC: switching the same stream to H.264 resets the breaker and decodes immediately.
  b.host.streamH264(id, AVCC, 64, 64);
  assert.equal(b.decoders.length, 4);
  b.host.streamFrame(id, [1], true, 300);
  assert.deepEqual(b.drainEvents(id), ['f 300 64 64']);
  b.host.streamClose(id);

  // Synchronous HEVC configure() throws also reach 3 broken signals and trip cleanly.
  const syncFail = errorBrowser({
    onConfigure(_dec, cfg) {
      if (cfg.codec.startsWith('hvc1.')) throw new Error('NotSupportedError: sync HEVC failure');
    },
  });
  await tick();
  const idSync = syncFail.host.streamOpen();
  syncFail.host.streamHevc(idSync, HVCC, 64, 64);
  assert.deepEqual(syncFail.drainEvents(idSync), ['b']);
  syncFail.host.streamFrame(idSync, HEVC_AU, true, 10);
  assert.deepEqual(syncFail.drainEvents(idSync), ['b', 'd 10']);
  syncFail.host.streamFrame(idSync, HEVC_AU, true, 20);
  assert.deepEqual(syncFail.drainEvents(idSync), ['b', 'd 20']);
  syncFail.host.streamFrame(idSync, HEVC_AU, true, 30);
  assert.equal(syncFail.decoders.length, 3);
  assert.deepEqual(syncFail.drainEvents(idSync), ['d 30']);
  syncFail.host.streamClose(idSync);

  // Browser supporting H.264 but not HEVC: h265Here() === 0, streamHevc does not create a decoder, streamH264 works.
  const h264Only = errorBrowser({
    isConfigSupported: (cfg) => Promise.resolve({ supported: String(cfg.codec).startsWith('avc1.') }),
    onDecode(dec, chunk) {
      const f = mkFrame(16, 16);
      f.timestamp = chunk.timestamp;
      dec.output(f);
    },
  });
  await tick();
  assert.equal(h264Only.host.h264Here(), 1);
  assert.equal(h264Only.host.h265Here(), 0);
  const id2 = h264Only.host.streamOpen();
  h264Only.host.streamHevc(id2, HVCC, 64, 64);
  assert.equal(h264Only.decoders.length, 0);
  h264Only.host.streamH264(id2, AVCC, 16, 16);
  assert.equal(h264Only.decoders.length, 1);
  h264Only.host.streamFrame(id2, [1], true, 400);
  assert.deepEqual(h264Only.drainEvents(id2), ['f 400 16 16']);
  h264Only.host.streamClose(id2);
});

test('pion_host_bridge forwards mb_web_st_h265_here and mb_web_st_hevc to host.js', async () => {
  const configs = [];
  const b = errorBrowser({
    onConfigure(_dec, cfg) { configs.push(cfg); },
  });
  await tick();
  const memory = new WebAssembly.Memory({ initial: 1 });
  const rt = createPionRuntime({ memory });
  const { bridge } = attachHostBridge(rt);
  const previous = globalThis.__mbhost;
  globalThis.__mbhost = b.host;
  try {
    assert.equal(bridge.mb_web_st_h265_here(), 1);
    const id = bridge.mb_web_st_open();
    const ptr = Number(rt.imports.pion_rt.pion_ptr_alloc(BigInt(HVCC.length)));
    new Uint8Array(memory.buffer, ptr, HVCC.length).set(HVCC);
    bridge.mb_web_st_hevc(id, BigInt(ptr), BigInt(HVCC.length), 64, 64);
    assert.equal(configs.length, 1);
    assert.equal(configs[0].codec, 'hvc1.1.6.L30.90');
    bridge.mb_web_st_close(id);
  } finally {
    if (previous === undefined) delete globalThis.__mbhost;
    else globalThis.__mbhost = previous;
  }
});
