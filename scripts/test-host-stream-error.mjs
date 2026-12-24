// Regression tests for WebCodecs VideoDecoder error handling, lazy keyframe restart,
// broken-event coalescing, and O(1) event queue draining in web/host.js.
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import test from 'node:test';
import vm from 'node:vm';
import { attachHostBridge } from '../web/pion_host_bridge.mjs';
import { createPionRuntime } from '../web/pion_wasm_rt_web.mjs';

const source = readFileSync(new URL('../web/host.js', import.meta.url), 'utf8');
const AVCC = [1, 0x64, 0x00, 0x2a];
const tick = () => new Promise(resolve => setImmediate(resolve));
const mkFrame = (w = 16, h = 16) => ({
  width: w, height: h, displayWidth: w, displayHeight: h, closed: 0,
  close() { this.closed++; },
});

function errorBrowser({ onConfigure, onDecode } = {}) {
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
    static isConfigSupported() { return Promise.resolve({ supported: true }); }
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
  return { host, document, decoders, drainEvents, getFrameRequests: () => frameRequests };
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

test('synchronous configure() throw closes the constructed VideoDecoder before returning', async () => {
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

test('a picture the page hands over is told and shown as a decoded frame, and closed by the host', () => {
  const { host, drainEvents } = errorBrowser();
  const id = host.streamOpen();
  const [passed, shown, last] = [mkFrame(8, 8), { ...mkFrame(16, 16), displayWidth: 12, displayHeight: 10 }, mkFrame(20, 20)];
  assert.equal(host.streamPicture(id, 1, passed), true);
  assert.equal(host.streamPicture(id, 2, shown), true);
  assert.deepEqual(drainEvents(id), ['f 1 8 8', 'f 2 12 10']);
  host.streamShow(id, 2);
  assert.deepEqual([passed.closed, shown.closed], [1, 0], 'passed over, and kept while shown');
  host.streamPicture(id, 3, last);
  host.streamShow(id, 3);
  assert.deepEqual([shown.closed, last.closed], [1, 0]);
  host.streamClose(id);
  assert.equal(last.closed, 1);
  const late = mkFrame();
  assert.equal(host.streamPicture(id, 4, late), false, 'the stream is gone');
  assert.equal(late.closed, 1);
  assert.deepEqual(drainEvents(id), []);
});
