#!/usr/bin/env node
// Exercise the host through the same control, notification and read sequence as NativeView.
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import test from 'node:test';
import vm from 'node:vm';

const source = readFileSync(new URL('../web/host.js', import.meta.url), 'utf8');
const png = Uint8Array.from([137, 80, 78, 71, 13, 10, 26, 10, 0, 255]);
const jpeg = Uint8Array.from([255, 216, 255, 224]);

function openVideo({ listenBeforeOpen = false } = {}) {
  const element = () => ({
    style: {}, setAttribute() {}, appendChild() {}, insertBefore() {}, remove() {}, addEventListener() {},
  });
  const gl = new Proxy({}, { get: (_, name) => {
    if (name === 'getShaderParameter' || name === 'getProgramParameter') return () => true;
    if (name === 'isContextLost') return () => false;
    return () => ({});
  } });
  const canvas = { ...element(), getContext: () => gl,
    getBoundingClientRect: () => ({ width: 200, height: 200, left: 0, top: 0 }) };
  const document = { body: element(), addEventListener() {},
    baseURI: 'https://example.test/media/index.html', defaultView: { origin: 'https://example.test' },
    createElement: () => ({ ...element(), getContext: () => ({}) }),
    getElementById: id => id === 'c' ? canvas : element() };
  const win = {
    ...element(), document, navigator: { platform: 'MacIntel' }, location: { search: '' },
    URL, URLSearchParams, Intl, Blob, console, devicePixelRatio: 1, performance: { now: () => 0 },
    requestAnimationFrame() {}, cancelAnimationFrame() {}, atob, queueMicrotask, Uint8Array,
  };
  win.window = win;
  vm.runInNewContext(source, win, { filename: 'host.js' });
  const H = win.__mbhost;
  H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
  const listeners = new Map();
  const video = { ...element(), ownerDocument: document, tagName: 'VIDEO', readyState: 2, videoWidth: 640, videoHeight: 360,
    currentTime: 0, paused: true, ended: false, buffered: { length: 0 }, loads: 0, src: '',
    pause() { this.paused = true; },
    removeAttribute(name) { if (name === 'src') this.src = ''; },
    load() { this.loads++; },
    addEventListener(name, f) {
      if (!listeners.has(name)) listeners.set(name, []);
      listeners.get(name).push(f);
    },
  };
  const fire = name => { for (const f of listeners.get(name) ?? []) f(); };
  // (what is being encoded, each ended by the test: `encodes[i].end(blob)`)
  const draws = [], events = [], encodes = [];
  const create = document.createElement;
  document.createElement = tag => {
    if (tag === 'video') return video;
    if (tag !== 'canvas') return create(tag);
    return {
      getContext: type => type === '2d' && { drawImage: (...args) => draws.push(args) },
      toDataURL(type) {
        if (video.tainted) throw new DOMException('Tainted canvas', 'SecurityError');
        if (type !== 'image/png' || this.width !== 640 || this.height !== 360) return 'data:,';
        return 'data:image/png;base64,' + Buffer.from(png).toString('base64');
      },
      toBlob(end, type, quality) {
        if (video.tainted) throw new DOMException('Tainted canvas', 'SecurityError');
        encodes.push({ end, type, quality, w: this.width, h: this.height });
      },
    };
  };
  const listen = () => H.setOutside((...event) => events.push(event));
  if (listenBeforeOpen) listen();
  const id = H.viewOpen(1, 'video/mp4');
  if (!listenBeforeOpen) listen();
  async function control(op, state, value = 0) {
    H.viewControl(id, op, value);
    await Promise.resolve();
    assert.deepEqual(events.splice(0), state === undefined ? [] : [[6, id, state]]);
  }
  // the `i`th frame encoded, as `bytes` (none: it could not be), and what the app is told of it
  async function encoded(i, state, bytes = jpeg) {
    encodes[i].end(bytes && new Blob([bytes]));
    await new Promise((resolve) => setTimeout(resolve, 5));
    assert.deepEqual(events.splice(0), state === undefined ? [] : [[6, id, state]]);
  }
  const takeViewEvents = () => events.splice(0).filter(([kind]) => kind === 2);
  return { H, id, video, draws, events, control, encodes, encoded, takeViewEvents, fire };
}

test('direct video only reports readiness after replacing the queued read', async () => {
  for (const injectAfterRead of [false, true]) {
    const { H, id, video, takeViewEvents, fire } = openVideo({ listenBeforeOpen: true });
    const out = new Float64Array(2);
    let req = 0;
    if (injectAfterRead) {
      await Promise.resolve();
      assert.deepEqual(takeViewEvents(), [[2, id, 0]]);
      req = H.viewReadNext(id, out);
      assert.ok(req > 0);
    }
    H.viewTell(id, 6, './clip.mp4');
    await Promise.resolve();
    assert.deepEqual(takeViewEvents(), []);
    assert.equal(H.viewReadNext(id, out), 0);
    if (req) H.viewReadAnswer(id, req, new Uint8Array(), -2, false);
    assert.equal(video.src, 'https://example.test/media/clip.mp4');
    fire('loadeddata');
    fire('loadeddata');
    fire('error');
    await Promise.resolve();
    assert.deepEqual(takeViewEvents(), [[2, id, 1]]);
    H.viewClose(id);
  }
});

test('video read notifications follow outstanding replies after the app takes the read', async () => {
  for (const reply of ['pending', 'partial', 'complete', 'failed', 'closed']) {
    const { H, id, takeViewEvents } = openVideo({ listenBeforeOpen: true });
    const req = H.viewReadNext(id, new Float64Array(2));
    assert.ok(req > 0);
    if (reply === 'partial') H.viewReadAnswer(id, req, Uint8Array.of(1), 2, true);
    if (reply === 'complete') H.viewReadAnswer(id, req, Uint8Array.of(1), 1, false);
    if (reply === 'failed') H.viewReadAnswer(id, req, new Uint8Array(), -2, false);
    if (reply === 'closed') H.viewClose(id);
    await Promise.resolve();
    const expected = {
      pending: [[2, id, 0]], partial: [[2, id, 0]], complete: [], failed: [[2, id, -1]], closed: [],
    };
    assert.deepEqual(takeViewEvents(), expected[reply], reply);
    if (reply !== 'closed') H.viewClose(id);
  }
});

test('direct video drops queued and outstanding reads and releases the element on exit', () => {
  for (const readStarted of [false, true]) {
    const { H, id, video } = openVideo();
    const request = new Float64Array(2);
    const read = readStarted ? H.viewReadNext(id, request) : 0;
    if (readStarted) {
      assert.ok(read > 0);
      H.viewReadAnswer(id, read, Uint8Array.of(1), 2, true);
    }
    H.viewTell(id, 6, './clip.mp4');
    assert.equal(video.src, 'https://example.test/media/clip.mp4');
    assert.equal(H.viewReadNext(id, request), 0);
    if (readStarted) {
      H.viewReadAnswer(id, read, Uint8Array.of(2), 2, false);
      H.viewReadAnswer(id, read, new Uint8Array(), -2, false);
    }
    assert.equal(video.src, 'https://example.test/media/clip.mp4');
    assert.equal(H.viewReadNext(id, request), 0);
    video.paused = false;
    if (readStarted) H.stop();
    else H.viewClose(id);
    assert.equal(video.src, '');
    assert.equal(video.paused, true);
    assert.equal(video.loads, 1);
  }
});

test('direct video declines unsupported addresses and keeps the ordinary Blob reader', async () => {
  const { H, id, video, takeViewEvents, fire } = openVideo({ listenBeforeOpen: true });
  for (const url of ['', ' ', 'http://', '/bad\nname.mp4', 'http://example.test/clip.mp4',
    '//other.test/clip.mp4', 'https://user@example.test/clip.mp4', 'blob:https://example.test/clip',
    'data:video/mp4,bytes', 'file:///clip.mp4', 'javascript:void(0)',
    JSON.stringify({ call: 'x', params: {}, size: 1024 }), '{}']) {
    H.viewTell(id, 6, url);
    assert.equal(video.src, '', url);
  }
  video.ownerDocument.baseURI = 'https://other.test/';
  H.viewTell(id, 6, 'clip.mp4');
  assert.equal(video.src, '', 'a cross-origin base cannot choose a media origin');
  const request = new Float64Array(2);
  await Promise.resolve();
  assert.deepEqual(takeViewEvents(), [[2, id, 0]]);
  const first = H.viewReadNext(id, request);
  assert.ok(first > 0);
  assert.deepEqual([...request], [0, 4 << 20]);
  H.viewReadAnswer(id, first, Uint8Array.of(1), 2, false);
  await Promise.resolve();
  assert.deepEqual(takeViewEvents(), [[2, id, 0]]);
  const second = H.viewReadNext(id, request);
  assert.ok(second > first);
  assert.equal(request[0], 1);
  H.viewReadAnswer(id, second, Uint8Array.of(2), 2, false);
  const blob = video.src;
  assert.match(blob, /^blob:/);
  assert.deepEqual(new Uint8Array(await (await fetch(blob)).arrayBuffer()), Uint8Array.of(1, 2));
  fire('loadeddata');
  fire('loadeddata');
  await Promise.resolve();
  assert.deepEqual(takeViewEvents(), [[2, id, 1]]);
  H.viewClose(id);
  assert.equal(video.loads, 0);
  await assert.rejects(fetch(blob));
});

test('direct video ignores JSON descriptor, preserves chunked state 0->2->1 and grab, and accepts explicit same-origin URLs', async () => {
  // Non-URL JSON descriptor must be ignored so chunked reads, state transitions, and op 21 grab proceed normally.
  {
    const { H, id, video, events, control, takeViewEvents, fire } = openVideo({ listenBeforeOpen: true });
    const reqBuf = new Float64Array(2);
    const info = new Float64Array(8);
    await Promise.resolve();
    assert.deepEqual(takeViewEvents(), [[2, id, 0]]);
    H.viewTell(id, 6, JSON.stringify({ call: 'x', params: {}, size: 1024 }));
    assert.equal(video.src, '');
    const req = H.viewReadNext(id, reqBuf);
    assert.ok(req > 0);
    assert.deepEqual([...reqBuf], [0, 4 << 20]);
    video.readyState = 1;
    H.viewReadAnswer(id, req, Uint8Array.of(1, 2, 3), 3, false);
    assert.match(video.src, /^blob:/);
    assert.equal(H.viewInfo(id, info), 2);
    await Promise.resolve();
    events.length = 0;
    await control(21, undefined, 0);
    video.readyState = 2;
    fire('loadeddata');
    await Promise.resolve();
    assert.equal(H.viewInfo(id, info), 1);
    assert.deepEqual(events.filter(e => e[0] === 2), [[2, id, 1]]);
    assert.deepEqual(events.filter(e => e[0] === 6), [[6, id, 1]]);
    assert.equal(H.viewText(id, 2), '2');
    assert.deepEqual(H.viewStill(id), png);
    H.viewClose(id);
  }
  // Same-origin URL forms (including bare and nested relative paths and same-origin //) remain accepted.
  for (const [input, expected] of [
    ['https://example.test/media/clip.mp4', 'https://example.test/media/clip.mp4'],
    ['//example.test/clip.mp4', 'https://example.test/clip.mp4'],
    ['/media/clip.mp4', 'https://example.test/media/clip.mp4'],
    ['clip.mp4', 'https://example.test/media/clip.mp4'],
    ['media/clip.mp4', 'https://example.test/media/media/clip.mp4'],
    ['./clip.mp4', 'https://example.test/media/clip.mp4'],
    ['../video/clip.mp4', 'https://example.test/video/clip.mp4'],
  ]) {
    const { H, id, video } = openVideo();
    H.viewTell(id, 6, input);
    assert.equal(video.src, expected, input);
    H.viewClose(id);
  }
});

test('a grab freezes one frame, then direct reads capture live video again', async () => {
  const { H, id, video, draws, control } = openVideo();
  await control(21, 1);
  video.readyState = 1;
  assert.equal(H.viewText(id, 2), '2');
  assert.equal(H.viewText(id, 2), '');
  assert.deepEqual(H.viewStill(id), png);
  assert.deepEqual(H.viewStill(id), new Uint8Array(0));
  assert.deepEqual(draws, [[video, 0, 0, 640, 360]]);
  video.readyState = 4;
  assert.deepEqual(H.viewStill(id), png);
  assert.equal(draws.length, 2);
});

test('undecoded, empty and tainted frames fail and discard any prior grab', async () => {
  const { H, id, video, draws, control } = openVideo();
  for (const failure of [{ videoWidth: 0 }, { videoHeight: 0 }, { tainted: true }]) {
    Object.assign(video, { readyState: 2, videoWidth: 640, videoHeight: 360, tainted: false });
    await control(21, 1);
    const before = draws.length;
    Object.assign(video, failure);
    await control(21, -1);
    assert.equal(draws.length, before + (failure.tainted ? 1 : 0));
    assert.equal(H.viewText(id, 2), '-1');
    assert.equal(H.viewText(id, 2), '');
    assert.deepEqual(H.viewStill(id), new Uint8Array(0));
  }
});

test('cancel is silent, a grab that fails or is dropped leaves none, and closing drops an unread one', async () => {
  const { H, id, video, control } = openVideo();
  await control(21, 1);
  await control(23);
  video.readyState = 1;
  assert.equal(H.viewText(id, 2), '');
  assert.deepEqual(H.viewStill(id), new Uint8Array(0));
  video.readyState = 2;
  await control(21, 1);
  video.readyState = 1;
  await control(22, -1);
  assert.equal(H.viewText(id, 2), '-1');
  assert.deepEqual(H.viewStill(id), new Uint8Array(0));
  video.readyState = 2;
  await control(21, 1);
  H.viewClose(id);
  assert.equal(H.viewText(id, 2), '');
  assert.deepEqual(H.viewStill(id), new Uint8Array(0));
});

test('grab_shown: the frame as it was asked for, no bigger than asked, told once it is encoded', async () => {
  const { H, id, video, draws, control, encodes, encoded } = openVideo();
  // (640 × 360: no bigger than 320, then all of it where more is asked or nothing is said)
  for (const [i, [side, w, h]] of [[320, 320, 180], [1600, 640, 360], [0, 640, 360]].entries()) {
    await control(22, undefined, side);
    assert.deepEqual(draws[i], [video, 0, 0, w, h], 'drawn as it is asked for');
    const { type, quality, w: cw, h: ch } = encodes[i];
    assert.deepEqual([type, quality, cw, ch], ['image/jpeg', 0.9, w, h]);
    assert.equal(H.viewText(id, 2), '', 'not there before it is encoded');
    await encoded(i, 1);
    assert.equal(H.viewText(id, 2), '2');
    assert.deepEqual(new Uint8Array(H.viewStill(id)), jpeg);
  }
});

test('grab_shown: undecoded, tainted or not encoded, it fails', async () => {
  const { H, id, video, control, encoded } = openVideo();
  for (const failure of [{ readyState: 1 }, { videoWidth: 0 }, { tainted: true }]) {
    Object.assign(video, { readyState: 2, videoWidth: 640, tainted: false }, failure);
    await control(22, -1, 320);
    assert.equal(H.viewText(id, 2), '-1');
  }
  Object.assign(video, { readyState: 2, videoWidth: 640, tainted: false });
  await control(22, undefined, 320);
  await encoded(0, -1, null);
  assert.equal(H.viewText(id, 2), '-1');
});

test('a grab there, waiting, or failed at once, then given up, asked again or closed in the same turn: only the last is told', async () => {
  // (21 with readyState 2 is there at once, with readyState 1 waits for loadeddata; 22 fails at once where nothing is decoded)
  for (const [op, readyState] of [[21, 2], [21, 1], [22, 1]]) {
    const { H, id, video, control, encoded } = openVideo();
    const first = () => { video.readyState = readyState; H.viewControl(id, op, 320); video.readyState = 2; };
    first();
    await control(23);
    first();
    await control(22, undefined, 320);
    await encoded(0, 1);
    first();
    await control(21, 1);
    first();
    H.viewClose(id);
    await control(23);
  }
});

test('grab_shown: given up, asked again or its view closed as it is encoded, the old one is told to no one', async () => {
  const { H, id, control, encoded } = openVideo();
  await control(22, undefined, 320);
  await control(23);
  await encoded(0);
  assert.equal(H.viewText(id, 2), '');
  // (two going, the first there last)
  await control(22, undefined, 320);
  await control(22, undefined, 320);
  await encoded(2, 1, Uint8Array.from([2]));
  await encoded(1);
  assert.equal(H.viewText(id, 2), '2');
  assert.deepEqual([...H.viewStill(id)], [2]);
  // (a frame of the other kind asked meanwhile)
  await control(22, undefined, 320);
  await control(21, 1);
  await encoded(3);
  assert.deepEqual(H.viewStill(id), png);
  await control(22, undefined, 320);
  H.viewClose(id);
  await encoded(4);
  assert.equal(H.viewText(id, 2), '');
});

// ---- a camera's live preview (kind 6, ui's NativeView::camera) ----

const flush = () => new Promise((resolve) => setImmediate(resolve));
const domError = (name) => Object.assign(new Error(name), { name });

// (`facing`: what its video track's settings say it faces; none said where undefined)
function fakeStream(label, facing) {
  const tracks = [0, 1].map((i) => {
    const heard = {};
    return {
      label: `${label}:${i}`, stops: 0, heard,
      stop() { this.stops++; },
      addEventListener(name, f) { (heard[name] ||= []).push(f); },
      getSettings: () => (facing === undefined ? {} : { facingMode: facing }),
    };
  });
  return { label, tracks, getTracks: () => tracks.slice(), getVideoTracks: () => tracks.slice(0, 1) };
}

function openCamera({ secure = true, media = true, arg = 'front', frameCallbacks = true } = {}) {
  const element = () => ({
    style: {}, setAttribute() {}, appendChild() {}, insertBefore() {}, remove() {}, addEventListener() {},
  });
  const gl = new Proxy({}, { get: (_, name) => {
    if (name === 'getShaderParameter' || name === 'getProgramParameter') return () => true;
    if (name === 'isContextLost') return () => false;
    return () => ({});
  } });
  const canvas = { ...element(), getContext: () => gl,
    getBoundingClientRect: () => ({ width: 200, height: 200, left: 0, top: 0 }) };
  const asks = [];
  const mediaDevices = {
    getUserMedia(constraints) {
      let resolve, reject;
      const promise = new Promise((res, rej) => { resolve = res; reject = rej; });
      asks.push({ constraints, resolve, reject });
      return promise;
    },
  };
  const heard = {};
  const video = {
    ...element(), tagName: 'VIDEO', readyState: 0, videoWidth: 0, videoHeight: 0, srcObject: null, plays: 0,
    pauses: 0, frameAsks: 0, cancelled: [], attrs: {},
    setAttribute(k, val) { this.attrs[k] = val; },
    addEventListener(name, f) { (heard[name] ||= []).push(f); },
    fire(name) { for (const f of heard[name] || []) f(); },
    play() { this.plays++; return this.playWith ? this.playWith() : Promise.resolve(); },
    pause() { this.pauses++; },
    requestVideoFrameCallback(f) { this.frameAsks++; this.nextFrame = f; return 40 + this.frameAsks; },
    cancelVideoFrameCallback(n) { this.cancelled.push(n); },
  };
  // (a browser with no requestVideoFrameCallback: its frames followed at the page's)
  if (!frameCallbacks) {
    delete video.requestVideoFrameCallback;
    delete video.cancelVideoFrameCallback;
  }
  const rafs = { asked: [], cancelled: [] };
  const ops = [];
  const document = { body: element(), addEventListener() {},
    getElementById: id => id === 'c' ? canvas : element(),
    createElement: tag => {
      if (tag === 'video') return video;
      if (tag !== 'canvas') return { ...element(), getContext: () => ({}) };
      return {
        getContext: type => type === '2d' && {
          translate: (...a) => ops.push(['translate', ...a]),
          scale: (...a) => ops.push(['scale', ...a]),
          drawImage: (...a) => ops.push(['drawImage', ...a]),
          getImageData: (x, y, w, h) => {
            if (video.tainted) throw new DOMException('Tainted canvas', 'SecurityError');
            const data = new Uint8ClampedArray(w * h * 4);
            for (let i = 0; i < w * h; i++) data.set(video.pixel(i, w, h), i * 4);
            return { data, width: w, height: h };
          },
        },
        toDataURL: () => 'data:image/png;base64,' + Buffer.from(png).toString('base64'),
      };
    } };
  const win = {
    ...element(), document, navigator: media ? { platform: 'MacIntel', mediaDevices } : { platform: 'MacIntel' },
    location: { search: '' }, isSecureContext: secure,
    URLSearchParams, Intl, Blob, console, devicePixelRatio: 1, performance: { now: () => 0 },
    requestAnimationFrame(f) { rafs.asked.push(f); return 900 + rafs.asked.length; },
    cancelAnimationFrame(n) { rafs.cancelled.push(n); }, atob, queueMicrotask, Uint8Array,
  };
  win.window = win;
  vm.runInNewContext(source, win, { filename: 'host.js' });
  const H = win.__mbhost;
  H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
  const events = [];
  H.setOutside((...event) => events.push(event));
  const id = H.viewOpen(6, arg);
  const out = new Float64Array(10);
  const info = () => [H.viewInfo(id, out), out[3], out[4], out[6]];
  // the stream shown as a browser shows one: its size known, then its first frame
  const show = (w = 1280, h = 720) => {
    Object.assign(video, { videoWidth: w, videoHeight: h, readyState: 2 });
    video.fire('loadedmetadata');
    video.fire('loadeddata');
  };
  const mirror = () => { H.viewInfo(id, out); return out[7]; };
  // the next frame of its stream shown (requestVideoFrameCallback's)
  let shownFrames = 0;
  const frame = () => { const f = video.nextFrame; video.nextFrame = null; f(0, { presentedFrames: ++shownFrames }); };
  return { H, id, video, asks, ops, events, info, show, rafs, mirror, frame };
}

test('camera: anything but front or back is refused, none opened', () => {
  for (const arg of ['', 'Front', 'user', 'environment', 'front\n']) assert.equal(openCamera({ arg }).id, 0, arg);
});

test('camera: granted, it shows the front camera mirrored, covering its rect, its size told', async () => {
  const { id, video, asks, events, info, show } = openCamera();
  assert.ok(id > 0);
  assert.deepEqual(info(), [0, 0, 0, 0], 'asking');
  assert.equal(asks.length, 1);
  assert.equal(JSON.stringify(asks[0].constraints), JSON.stringify({ video: { facingMode: 'user' }, audio: false }));
  assert.ok(video.muted && video.playsInline && video.autoplay, 'muted, inline, autoplay');
  assert.equal(video.style.transform, 'scaleX(-1)', 'front mirrored');
  assert.match(video.style.cssText, /object-fit:cover/, 'never stretched');
  const stream = fakeStream('front');
  asks[0].resolve(stream);
  await flush();
  assert.equal(video.srcObject, stream);
  assert.equal(video.plays, 1);
  assert.deepEqual(info(), [0, 0, 0, 0], 'still asking until a frame comes');
  show();
  assert.deepEqual(info(), [1, 1280, 720, 1], 'ready, its size, a frame shown');
  await flush();
  assert.ok(events.some(([k, v, s]) => k === 2 && v === id && s === 1), 'told ready');
  assert.ok(stream.tracks.every((t) => t.stops === 0), 'held while shown');
});

test('camera: refused by the person is denied; no camera, busy or none facing that way is unavailable', async () => {
  for (const [errs, code, calls] of [
    [['NotAllowedError'], -5, 1],
    [['PermissionDeniedError'], -5, 1],
    [['SecurityError'], -5, 1],
    [['NotFoundError'], -6, 1],
    [['DevicesNotFoundError'], -6, 1],
    [['NotReadableError'], -6, 1],
    [['OverconstrainedError', 'NotFoundError'], -6, 2],
    [['OverconstrainedError', 'NotAllowedError'], -5, 2],
  ]) {
    const { id, video, asks, events, info } = openCamera();
    for (const name of errs) {
      asks[asks.length - 1].reject(domError(name));
      await flush();
    }
    assert.equal(asks.length, calls, errs.join());
    if (calls === 2) assert.equal(JSON.stringify(asks[1].constraints), JSON.stringify({ video: true, audio: false }));
    assert.deepEqual(info(), [code, 0, 0, 0], errs.join());
    assert.equal(video.srcObject, null);
    assert.ok(events.some(([k, v, s]) => k === 2 && v === id && s === -1), 'its wait ended');
  }
});

test('camera: none facing as asked falls back to any camera there is', async () => {
  const { video, asks, info, show } = openCamera({ arg: 'back' });
  assert.equal(JSON.stringify(asks[0].constraints), JSON.stringify({ video: { facingMode: 'environment' }, audio: false }));
  assert.equal(video.style.transform, '', 'back not mirrored');
  asks[0].reject(domError('OverconstrainedError'));
  await flush();
  const stream = fakeStream('any');
  asks[1].resolve(stream);
  await flush();
  assert.equal(video.srcObject, stream);
  show(640, 480);
  assert.deepEqual(info(), [1, 640, 480, 1]);
});

test('camera: a page that may not ask (not secure, no getUserMedia) is unavailable at once, nothing asked', () => {
  for (const opts of [{ secure: false }, { media: false }]) {
    const { asks, info } = openCamera(opts);
    assert.equal(asks.length, 0);
    assert.deepEqual(info(), [-6, 0, 0, 0], JSON.stringify(opts));
  }
});

test('camera: turned to the other camera, the one shown let go at once and the other asked for', async () => {
  const { H, id, video, asks, info, show } = openCamera();
  const front = fakeStream('front');
  asks[0].resolve(front);
  await flush();
  show();
  video.fire('playing');
  assert.equal(video.frameAsks, 1, 'its frames followed');
  H.viewControl(id, 30, 0);
  assert.ok(front.tracks.every((t) => t.stops === 1), 'front tracks stopped');
  assert.equal(video.srcObject, null);
  assert.deepEqual(video.cancelled, [41], 'its frame callback called off');
  assert.equal(video.style.transform, '', 'back not mirrored');
  assert.equal(info()[0], 0, 'asking again');
  assert.equal(JSON.stringify(asks[1].constraints), JSON.stringify({ video: { facingMode: 'environment' }, audio: false }));
  H.viewControl(id, 30, 0);
  assert.equal(asks.length, 2, 'the same camera again: nothing');
  const back = fakeStream('back');
  asks[1].resolve(back);
  await flush();
  assert.equal(video.srcObject, back);
  show(1920, 1080);
  assert.deepEqual(info(), [1, 1920, 1080, 1]);
  // the back camera playing: its frames followed anew
  video.fire('playing');
  assert.equal(video.frameAsks, 2, 'its frames followed again after the turn');
  H.viewControl(id, 30, 1);
  assert.equal(video.style.transform, 'scaleX(-1)', 'front again: mirrored');
  assert.deepEqual(video.cancelled, [41, 42], 'called off again');
  assert.ok(back.tracks.every((t) => t.stops === 1));
  assert.equal(asks.length, 3);
  asks[2].resolve(fakeStream('front'));
  await flush();
  show();
  video.fire('playing');
  assert.equal(video.frameAsks, 3, 'and again after turning back');
});

test('camera: with no video frame callbacks its frames follow the page\'s, called off as it turns and closes', async () => {
  const { H, id, video, asks, show, rafs } = openCamera({ frameCallbacks: false });
  asks[0].resolve(fakeStream('front'));
  await flush();
  show();
  const before = rafs.asked.length;
  video.fire('playing');
  assert.equal(rafs.asked.length, before + 1, 'asked at the next page frame');
  const first = 900 + rafs.asked.length;
  H.viewControl(id, 30, 0);
  assert.ok(rafs.cancelled.includes(first), `the page frame asked called off: ${rafs.cancelled}`);
  asks[1].resolve(fakeStream('back'));
  await flush();
  show();
  video.fire('playing');
  assert.equal(rafs.asked.length, before + 2, 'followed again after the turn');
  const second = 900 + rafs.asked.length;
  H.viewClose(id);
  assert.ok(rafs.cancelled.includes(second), `called off as it closes: ${rafs.cancelled}`);
});

test('camera: a stream answered after close or after another turn is stopped at once, never shown', async () => {
  {
    const { H, id, video, asks } = openCamera();
    H.viewClose(id);
    const late = fakeStream('late');
    asks[0].resolve(late);
    await flush();
    assert.ok(late.tracks.every((t) => t.stops === 1), 'closed: late tracks stopped');
    assert.equal(video.srcObject, null);
  }
  {
    const { H, id, video, asks, info, show } = openCamera();
    H.viewControl(id, 30, 0);
    H.viewControl(id, 30, 1);
    assert.equal(asks.length, 3);
    const [a, b, c] = [fakeStream('a'), fakeStream('b'), fakeStream('c')];
    asks[2].resolve(c);
    asks[0].resolve(a);
    asks[1].resolve(b);
    await flush();
    assert.ok([a, b].every((s) => s.tracks.every((t) => t.stops === 1)), 'superseded asks stopped');
    assert.ok(c.tracks.every((t) => t.stops === 0));
    assert.equal(video.srcObject, c, 'the last asked shown');
    show();
    assert.equal(info()[0], 1);
    H.viewClose(id);
    assert.ok(c.tracks.every((t) => t.stops === 1), 'closed: its camera let go');
  }
  {
    // a refusal of a superseded ask says nothing
    const { H, id, asks, info } = openCamera();
    H.viewControl(id, 30, 0);
    asks[0].reject(domError('NotAllowedError'));
    await flush();
    assert.equal(info()[0], 0, 'still asking for the back camera');
  }
  {
    // the overconstrained fallback answered after close
    const { H, id, asks } = openCamera();
    asks[0].reject(domError('OverconstrainedError'));
    await flush();
    assert.equal(asks.length, 2);
    H.viewClose(id);
    const late = fakeStream('late');
    asks[1].resolve(late);
    await flush();
    assert.ok(late.tracks.every((t) => t.stops === 1));
  }
  {
    // the app ended with an ask out
    const { H, asks } = openCamera();
    H.stop();
    const late = fakeStream('late');
    asks[0].resolve(late);
    await flush();
    assert.ok(late.tracks.every((t) => t.stops === 1), 'stopped: late tracks stopped');
  }
});

test('camera: closed, its tracks stopped, its element emptied, its frames no longer followed', async () => {
  const { H, id, video, asks, show } = openCamera();
  const s = fakeStream('s');
  asks[0].resolve(s);
  await flush();
  show();
  video.fire('playing');
  H.viewClose(id);
  assert.ok(s.tracks.every((t) => t.stops === 1));
  assert.equal(video.srcObject, null);
  assert.deepEqual(video.cancelled, [41]);
  assert.equal(H.viewInfo(id, new Float64Array(10)), -1, 'gone');
});

test('camera: a track ended under it (unplugged, taken) is unavailable', async () => {
  const { video, asks, info, show } = openCamera();
  const s = fakeStream('s');
  asks[0].resolve(s);
  await flush();
  show();
  for (const f of s.tracks[0].heard.ended) f();
  assert.deepEqual(info(), [-6, 0, 0, 0]);
  assert.ok(s.tracks.every((t) => t.stops === 1));
  assert.equal(video.srcObject, null);
});

test('camera: a grab (op 21) is the frame as shown: the front one mirrored, the back one not', async () => {
  const { H, id, video, asks, ops, show, events } = openCamera();
  asks[0].resolve(fakeStream('front'));
  await flush();
  show(640, 360);
  H.viewControl(id, 21, 0);
  await flush();
  assert.ok(events.some(([k, v, s]) => k === 6 && v === id && s === 1), 'grab told');
  assert.equal(H.viewText(id, 2), '2');
  assert.deepEqual(H.viewStill(id), png);
  assert.deepEqual(ops, [['translate', 640, 0], ['scale', -1, 1], ['drawImage', video, 0, 0, 640, 360]]);
  ops.length = 0;
  H.viewControl(id, 30, 0);
  asks[1].resolve(fakeStream('back'));
  await flush();
  show(640, 360);
  H.viewControl(id, 21, 0);
  await flush();
  assert.equal(H.viewText(id, 2), '2');
  assert.deepEqual(ops, [['drawImage', video, 0, 0, 640, 360]], 'back: as it is');
  // asking, no frame: the grab fails
  ops.length = 0;
  H.viewControl(id, 30, 1);
  Object.assign(video, { readyState: 0, videoWidth: 0, videoHeight: 0 });
  H.viewControl(id, 21, 0);
  assert.equal(H.viewText(id, 2), '-1');
  assert.deepEqual(ops, []);
});

// a camera showing a stream of w × h, its frames followed
async function showing(w, h, options) {
  const c = openCamera(options);
  c.asks[0].resolve(fakeStream('first'));
  await flush();
  c.show(w, h);
  c.video.fire('playing');
  c.video.pixel = (i) => [[255, 255, 255, 255], [255, 0, 0, 255], [0, 255, 0, 255], [0, 0, 255, 255], [0, 0, 0, 255]][i % 5];
  c.ops.length = 0;
  return c;
}

test('camera: a frame of brightness (op 31) copied only when asked for, packed, never mirrored, taken once', async () => {
  const { H, id, video, ops, frame } = await showing(5, 2);
  let wakes = 0;
  H.requestFrame = () => { wakes++; };
  frame();
  assert.deepEqual(ops, [], 'none asked: no frame copied');
  assert.equal(H.viewLuma(id), null);
  H.viewControl(id, 31, 0);
  assert.deepEqual(ops, [], 'the next frame is waited for');
  assert.equal(H.viewLuma(id), null, 'not ready yet');
  wakes = 0;
  frame();
  assert.equal(wakes, 1, 'the app woken to take it');
  assert.deepEqual(ops, [['drawImage', video, 0, 0, 5, 2]], 'its own size, not mirrored though the front camera');
  const got = H.viewLuma(id);
  assert.deepEqual([got.w, got.h], [5, 2]);
  assert.deepEqual([...got.data], [255, 76, 149, 28, 0, 255, 76, 149, 28, 0]);
  assert.equal(H.viewLuma(id), null, 'taken once');
  frame();
  assert.equal(ops.length, 1, 'one ask, one frame');
});

test('camera: a frame of brightness kept to the longer side asked, never made larger', async () => {
  for (const [w, h, max, dw, dh] of [
    [1280, 720, 640, 640, 360], [720, 1280, 640, 360, 640], [640, 480, 1000, 640, 480], [4000, 2, 100, 100, 1],
    [640, 480, -1, 640, 480], [640, 480, Infinity, 640, 480], [640, 480, 1e18, 640, 480], [640, 480, NaN, 640, 480],
  ]) {
    const { H, id, frame } = await showing(w, h);
    H.viewControl(id, 31, max);
    frame();
    const got = H.viewLuma(id);
    assert.deepEqual([got.w, got.h, got.data.length], [dw, dh, dw * dh], `${w}x${h} at most ${max}`);
  }
});

test('camera: a frame of brightness that cannot be read leaves the ask to the next; asked again, the ready one goes', async () => {
  const { H, id, video, ops, frame } = await showing(4, 4);
  H.viewControl(id, 31, 0);
  video.tainted = true;
  frame();
  assert.equal(H.viewLuma(id), null);
  video.tainted = false;
  frame();
  H.viewControl(id, 31, 2);
  assert.equal(H.viewLuma(id), null, 'the ready one let go of');
  frame();
  assert.equal(H.viewLuma(id).w, 2);
  assert.equal(ops.length, 3);
});

test('camera: a frame of brightness, asked for or ready, dropped as the camera turns, fails and closes', async () => {
  for (const ready of [false, true]) {
    const c = await showing(4, 4);
    c.H.viewControl(c.id, 31, 0);
    if (ready) c.frame();
    const late = c.video.nextFrame;
    c.H.viewControl(c.id, 30, 0);
    assert.equal(c.H.viewLuma(c.id), null, 'turned: dropped');
    c.ops.length = 0;
    // (the old stream's frame said late, then the new one's: neither answers the old ask)
    late?.(0, { presentedFrames: 900 });
    c.asks[1].resolve(fakeStream('back'));
    await flush();
    c.show(4, 4);
    c.video.fire('playing');
    c.frame();
    assert.deepEqual(c.ops, [], 'the old ask copies nothing of the other camera');
    c.H.viewControl(c.id, 31, 0);
    c.frame();
    assert.equal(c.H.viewLuma(c.id).w, 4, 'asked again of the one shown');
  }
  for (const ready of [false, true]) {
    const c = await showing(4, 4);
    c.H.viewControl(c.id, 31, 0);
    if (ready) c.frame();
    c.video.fire('error');
    assert.equal(c.H.viewLuma(c.id), null, 'failed: dropped');
    c.H.viewControl(c.id, 31, 0);
    assert.equal(c.H.viewLuma(c.id), null, 'none asked of a camera that failed');
  }
  for (const ready of [false, true]) {
    const c = await showing(4, 4);
    c.H.viewControl(c.id, 31, 0);
    if (ready) c.frame();
    const late = c.video.nextFrame;
    c.H.viewClose(c.id);
    c.ops.length = 0;
    late?.(0, { presentedFrames: 900 });
    assert.equal(c.H.viewLuma(c.id), null, 'closed: none');
    assert.deepEqual(c.ops, [], 'nothing copied once closed');
  }
});

test('camera: a frame of the stream before, said after the turn, answers nothing of the one shown now', async () => {
  for (const frameCallbacks of [true, false]) {
    const c = await showing(4, 4, { frameCallbacks });
    const { H, id, video, rafs, asks, ops } = c;
    const late = frameCallbacks ? video.nextFrame : rafs.asked.at(-1);
    H.viewControl(id, 30, 0);
    asks[1].resolve(fakeStream('back'));
    await flush();
    c.show(4, 4);
    video.fire('playing');
    H.viewControl(id, 31, 0);
    const asked = () => (frameCallbacks ? video.frameAsks : rafs.asked.length);
    const before = asked(), next = frameCallbacks ? video.nextFrame : rafs.asked.at(-1);
    assert.notEqual(next, late, 'the new stream is followed by a callback of its own');
    ops.length = 0;
    late(0, { presentedFrames: 900 });
    assert.deepEqual(ops, [], 'nothing copied by the old one');
    assert.equal(H.viewLuma(id), null, 'nor answered');
    assert.equal(asked(), before, 'nor another frame asked for beside the new stream\'s');
    next(0, { presentedFrames: 1 });
    assert.equal(H.viewLuma(id).w, 4, 'the new stream\'s frame answers it');
    assert.equal(asked(), before + 1, 'its frames followed on, once');
    // (the one asked last is still known: called off as the view closes)
    H.viewClose(id);
    assert.equal((frameCallbacks ? video.cancelled : rafs.cancelled).at(-1), (frameCallbacks ? 40 : 900) + asked());
  }
});

test('camera: a stream\'s first frame counts though the stream before ended on the same count', async () => {
  const c = await showing(4, 4);
  c.video.nextFrame(0, { presentedFrames: 1 });
  c.H.viewControl(c.id, 30, 0);
  c.asks[1].resolve(fakeStream('back'));
  await flush();
  c.show(4, 4);
  c.video.fire('playing');
  c.H.viewControl(c.id, 31, 0);
  c.video.nextFrame(0, { presentedFrames: 1 });
  assert.equal(c.H.viewLuma(c.id)?.w, 4, 'its first frame answers the ask');
});

test('camera: asked for before it shows, a frame of brightness is its first', async () => {
  const c = openCamera();
  c.H.viewControl(c.id, 31, 0);
  c.asks[0].resolve(fakeStream('first'));
  await flush();
  c.show(4, 4);
  c.video.pixel = () => [255, 255, 255, 255];
  c.video.fire('playing');
  c.frame();
  assert.equal(c.H.viewLuma(c.id).data[0], 255);
});

test('camera: a mirrored element keeps each round corner where the hole has it', async () => {
  const { H, id, video } = openCamera();
  H.viewPlace(id, 0, 0, 200, 200, 0, 0, 200, 200, true, -24, 0, 0, 0);
  const [tl, tr, br, bl] = video.style.borderRadius.split(' ');
  assert.equal(tl, '0px', 'its own top left turned to the top right');
  assert.ok(parseFloat(tr) > 10, `the hole's top left corner, seen at its top left: ${video.style.borderRadius}`);
  assert.equal(br, '0px');
  assert.equal(bl, '0px');
  // turned where it stands still (placed no more): its corners turned back by the turn alone
  H.viewControl(id, 30, 0);
  const back = video.style.borderRadius.split(' ');
  assert.ok(parseFloat(back[0]) > 10, `back: as it is: ${video.style.borderRadius}`);
  assert.deepEqual(back.slice(1), ['0px', '0px', '0px']);
  H.viewControl(id, 30, 1);
  assert.equal(video.style.borderRadius.split(' ')[0], '0px', 'front again: turned again');
  assert.ok(parseFloat(video.style.borderRadius.split(' ')[1]) > 10);
});

test('camera: a stream that will not play is let go at once, the camera unavailable', async () => {
  const { video, asks, info } = openCamera();
  video.playWith = () => Promise.reject(domError('NotAllowedError'));
  const stream = fakeStream('front');
  asks[0].resolve(stream);
  await flush();
  assert.ok(stream.tracks.every((t) => t.stops === 1), 'every track stopped');
  assert.equal(video.srcObject, null);
  assert.deepEqual(info(), [-6, 0, 0, 0]);
  // (a frame coming after shows nothing)
  Object.assign(video, { videoWidth: 1280, videoHeight: 720, readyState: 2 });
  video.fire('loadeddata');
  assert.equal(info()[0], -6, 'never ready after');
  // (play throwing at once: the same)
  const b = openCamera();
  b.video.playWith = () => { throw new Error('no'); };
  const s2 = fakeStream('front');
  b.asks[0].resolve(s2);
  await flush();
  assert.ok(s2.tracks.every((t) => t.stops === 1));
  assert.equal(b.info()[0], -6);
});

test('camera: its picture failing (the video element\'s error) lets the camera go', async () => {
  const { video, asks, info, show } = openCamera();
  const stream = fakeStream('front');
  asks[0].resolve(stream);
  await flush();
  show();
  assert.equal(info()[0], 1);
  video.error = { code: 3 };
  video.fire('error');
  assert.ok(stream.tracks.every((t) => t.stops === 1), 'every track stopped');
  assert.deepEqual(info(), [-6, 0, 0, 0]);
  video.fire('error');
  assert.ok(stream.tracks.every((t) => t.stops === 1), 'once');
});

test('camera: a late refusal to play an old stream leaves the one shown now', async () => {
  const { H, id, video, asks, info, show } = openCamera();
  let refuse;
  video.playWith = () => new Promise((_, rej) => { refuse = rej; });
  const front = fakeStream('front');
  asks[0].resolve(front);
  await flush();
  const refuseOld = refuse;
  H.viewControl(id, 30, 0);
  video.playWith = null;
  const back = fakeStream('back');
  asks[1].resolve(back);
  await flush();
  show();
  refuseOld(domError('AbortError'));
  await flush();
  assert.equal(video.srcObject, back, 'the back camera still shown');
  assert.ok(back.tracks.every((t) => t.stops === 0), 'its tracks held');
  assert.deepEqual(info(), [1, 1280, 720, 1]);
});

test('camera: shown as it plays, though no loadeddata is said', async () => {
  const { asks, video, info, events, id } = openCamera();
  asks[0].resolve(fakeStream('front'));
  await flush();
  Object.assign(video, { videoWidth: 0, videoHeight: 0, readyState: 2 });
  video.fire('playing');
  assert.equal(info()[0], 0, 'no size yet: still asking');
  Object.assign(video, { videoWidth: 640, videoHeight: 480, readyState: 3 });
  video.fire('playing');
  assert.deepEqual(info(), [1, 640, 480, 1]);
  const told = events.filter(([k, v, st]) => k === 2 && v === id && st === 1).length;
  video.fire('loadeddata');
  assert.equal(events.filter(([k, v, st]) => k === 2 && v === id && st === 1).length, told, 'ready told once');
});

test('camera: mirrored as the camera it got faces, not as asked', async () => {
  const { H, id, video, asks, ops, show, mirror } = openCamera({ arg: 'back' });
  H.viewPlace(id, 0, 0, 200, 200, 0, 0, 200, 200, true, -24, 0, 0, 0);
  assert.equal(video.style.transform, '', 'back asked: not mirrored');
  assert.equal(mirror(), 0, 'not known yet');
  asks[0].resolve(fakeStream('got', 'user'));
  await flush();
  assert.equal(video.style.transform, 'scaleX(-1)', 'a front camera got: mirrored');
  assert.equal(mirror(), 1, 'said mirrored');
  const corners = video.style.borderRadius.split(' ');
  assert.equal(corners[0], '0px', `corners turned: ${video.style.borderRadius}`);
  assert.ok(parseFloat(corners[1]) > 10);
  show(640, 360);
  H.viewControl(id, 21, 0);
  await flush();
  assert.deepEqual(ops, [['translate', 640, 0], ['scale', -1, 1], ['drawImage', video, 0, 0, 640, 360]], 'grabbed mirrored');
  // the front asked, a back one got: not mirrored
  ops.length = 0;
  H.viewControl(id, 30, 1);
  asks[1].resolve(fakeStream('got', 'environment'));
  await flush();
  assert.equal(video.style.transform, '');
  assert.equal(mirror(), -1);
  assert.ok(parseFloat(video.style.borderRadius.split(' ')[0]) > 10, 'corners as they are');
  show(640, 360);
  H.viewControl(id, 21, 0);
  await flush();
  assert.deepEqual(ops, [['drawImage', video, 0, 0, 640, 360]], 'grabbed as it is');
  // nothing said of its facing: as asked
  H.viewControl(id, 30, 0);
  asks[2].resolve(fakeStream('got'));
  await flush();
  assert.equal(video.style.transform, '');
  assert.equal(mirror(), -1);
});

// A view opened before H.run: the layer made then, the canvas maybe not yet in the page.
function coldHost({ mounted = true } = {}) {
  const element = () => ({
    style: {}, setAttribute() {}, appendChild() {}, insertBefore() {}, remove() {}, addEventListener() {},
  });
  const gl = new Proxy({}, { get: (_, name) => {
    if (name === 'getShaderParameter' || name === 'getProgramParameter') return () => true;
    if (name === 'isContextLost') return () => false;
    return () => ({});
  } });
  const canvas = { ...element(), getContext: () => gl,
    getBoundingClientRect: () => ({ width: 200, height: 200, left: 0, top: 0 }) };
  const page = { c: mounted ? canvas : null };
  const mediaDevices = { getUserMedia: () => new Promise(() => {}) };
  const made = [];
  const listened = () => {
    const heard = [];
    made.push(heard);
    return { ...element(), heard, addEventListener(name) { heard.push(name); }, getContext: () => ({}), pause() {} };
  };
  const document = { body: element(), addEventListener() {},
    getElementById: id => id === 'c' ? page.c : element(),
    createElement: listened };
  const win = {
    ...element(), document, navigator: { platform: 'MacIntel', mediaDevices }, location: { search: '', href: 'https://app.test/' },
    isSecureContext: true, crypto, URL, URLSearchParams, TextEncoder, Intl, Blob, console, devicePixelRatio: 1, performance: { now: () => 0 },
    requestAnimationFrame() {}, cancelAnimationFrame() {}, atob, queueMicrotask, Uint8Array,
  };
  win.window = win;
  vm.runInNewContext(source, win, { filename: 'host.js' });
  const H = win.__mbhost;
  const run = () => H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
  H.siteFrame = 'https://site.test/frame.html';
  return { H, canvas, run, made, mount: () => { page.c = canvas; } };
}

test('cold start: a view opened before H.run raises the canvas already in the page, then H.run starts', () => {
  for (const [kind, arg] of [[6, 'front'], [1, 'video/mp4']]) {
    const { H, canvas, run } = coldHost();
    let id;
    assert.doesNotThrow(() => { id = H.viewOpen(kind, arg); }, `kind ${kind}`);
    assert.ok(id > 0, `kind ${kind} opened`);
    assert.equal(canvas.style.zIndex, '1', `kind ${kind}: canvas over the layer`);
    assert.doesNotThrow(run, `kind ${kind}: H.run after`);
    assert.equal(canvas.style.zIndex, '1', `kind ${kind}: still over the layer`);
  }
});

test('cold start: a view opened before the canvas is in the page; H.run raises it once mounted', () => {
  const { H, canvas, run, mount } = coldHost({ mounted: false });
  let id;
  assert.doesNotThrow(() => { id = H.viewOpen(6, 'front'); });
  assert.ok(id > 0);
  assert.equal(canvas.style.zIndex, undefined, 'not in the page yet');
  mount();
  assert.doesNotThrow(run);
  assert.equal(canvas.style.zIndex, '1');
});

test('cold start: a view opened and closed before H.run, the canvas in the page or not', () => {
  for (const mounted of [true, false]) {
    for (const [kind, arg] of [[6, 'front'], [1, 'video/mp4'], [3, '<p>hi</p>']]) {
      const { H, canvas, run, mount } = coldHost({ mounted });
      const id = H.viewOpen(kind, arg);
      assert.ok(id > 0, `kind ${kind}`);
      assert.doesNotThrow(() => H.viewClose(id), `kind ${kind} closed, mounted ${mounted}`);
      assert.equal(H.viewInfo(id, new Float64Array(10)), -1, 'gone');
      mount();
      assert.doesNotThrow(run);
      assert.notEqual(canvas.style.pointerEvents, 'none', 'no site: the canvas takes presses');
    }
  }
});

test('cold start: a site placed and covered before H.run takes its presses once H.run sets up input', () => {
  const { H, canvas, run, made } = coldHost();
  const id = H.viewOpen(3, '<p>hi</p>');
  assert.doesNotThrow(() => H.viewPlace(id, 0, 0, 100, 100, 0, 0, 100, 100, true));
  assert.doesNotThrow(() => H.viewTell(id, 4, '10 10 20 20'));
  assert.equal(made.filter((heard) => heard.includes('pointerdown')).length, 0, 'no input before H.run');
  run();
  assert.equal(canvas.style.pointerEvents, 'none', 'presses go to the site');
  const takers = made.filter((heard) => heard.includes('pointerdown'));
  assert.equal(takers.length, 2, 'the box under the site and the one cover over it take presses');
  for (const heard of takers) assert.equal(heard.filter((n) => n === 'pointerdown').length, 1, 'each listened to once');
  // placed again after the start: nothing more bound
  H.viewPlace(id, 0, 0, 100, 100, 0, 0, 100, 100, true);
  assert.equal(made.filter((heard) => heard.includes('pointerdown')).length, takers.length);
});

test('cold start: a view opened before the canvas is in the page; an offscreen start raises it once mounted', async () => {
  for (const start of ['renderInit', 'renderInitAsync']) {
    const { H, canvas, mount } = coldHost({ mounted: false });
    assert.ok(H.viewOpen(6, 'front') > 0);
    mount();
    try { await H[start](100, 100, 1); } catch (_) { /* a fake GPU: only the canvas is asked of here */ }
    assert.equal(canvas.style.zIndex, '1', start);
  }
});

test('video grab (op 21) waits for loadeddata when readyState < 2 without changing currentTime', async () => {
  const { H, id, video, draws, events, control, fire } = openVideo();
  video.readyState = 1;
  video.currentTime = 1.25;
  await control(21, undefined, 3200);
  assert.equal(video.currentTime, 1.25, 'op 21 does not seek the main player');
  assert.equal(draws.length, 0, 'nothing drawn before loadeddata');
  assert.equal(H.viewText(id, 2), '', 'grab still pending');

  video.readyState = 2;
  fire('loadeddata');
  await Promise.resolve();
  assert.deepEqual(events.filter(e => e[0] === 6), [[6, id, 1]], 'OUTSIDE_GRAB reports success after loadeddata');
  assert.equal(H.viewText(id, 2), '2');
  assert.deepEqual(H.viewStill(id), png);
  assert.equal(video.currentTime, 1.25, 'currentTime unchanged after capture');
  assert.deepEqual(draws, [[video, 0, 0, 640, 360]]);

  // Subsequent loadeddata must not re-fire a stale grab.
  events.length = 0;
  fire('loadeddata');
  await Promise.resolve();
  assert.deepEqual(events.filter(e => e[0] === 6), []);
});

test('video grab (op 21) waiting for loadeddata fails with -1 on element error or read failure', async () => {
  // Element error path discards prior grab and reports -1 once.
  {
    const { H, id, video, events, control, fire } = openVideo();
    await control(21, 1);
    video.readyState = 1;
    await control(21, undefined, 0);
    video.error = { code: 3 };
    fire('error');
    await Promise.resolve();
    assert.deepEqual(events.filter(e => e[0] === 6), [[6, id, -1]]);
    assert.equal(H.viewText(id, 2), '-1');
    assert.deepEqual(H.viewStill(id), new Uint8Array(0));
  }
  // Read failure (total === -2) path reports -1 once even if element error fires later.
  {
    const { H, id, video, events, control, fire } = openVideo();
    const out = new Float64Array(2);
    const req = H.viewReadNext(id, out);
    assert.ok(req > 0);
    video.readyState = 1;
    await control(21, undefined, 0);
    H.viewReadAnswer(id, req, new Uint8Array(0), -2, false);
    video.error = { code: 4 };
    fire('error');
    await Promise.resolve();
    assert.deepEqual(events.filter(e => e[0] === 6), [[6, id, -1]]);
    assert.equal(H.viewText(id, 2), '-1');
  }
});

test('video grab (op 21) waiting for loadeddata is cancelled silently by op 23 and viewClose', async () => {
  {
    const { H, id, video, events, control, fire } = openVideo();
    video.readyState = 1;
    await control(21, undefined, 0);
    await control(23);
    video.readyState = 2;
    fire('loadeddata');
    fire('error');
    await Promise.resolve();
    assert.deepEqual(events.filter(e => e[0] === 6), []);
    assert.equal(H.viewText(id, 2), '');
  }
  {
    const { H, id, video, events, control, fire } = openVideo();
    video.readyState = 1;
    await control(21, undefined, 0);
    H.viewClose(id);
    video.readyState = 2;
    fire('loadeddata');
    fire('error');
    await Promise.resolve();
    assert.deepEqual(events.filter(e => e[0] === 6), []);
    assert.equal(H.viewText(id, 2), '');
  }
});

test('video grab (op 21) with direct source waits for loadeddata, keeps state 0, and fails cleanly on error', async () => {
  const info = new Float64Array(10);
  {
    const { H, id, video, events, control, fire } = openVideo({ listenBeforeOpen: true });
    video.readyState = 0;
    H.viewTell(id, 6, 'https://example.test/direct.mp4');
    assert.equal(video.src, 'https://example.test/direct.mp4');
    assert.equal(H.viewInfo(id, info), 0, 'direct source stays state 0 until loadedmetadata');
    await control(21, undefined, 0);
    video.readyState = 2;
    fire('loadeddata');
    await Promise.resolve();
    assert.deepEqual(events.filter(e => e[0] === 6), [[6, id, 1]]);
    assert.equal(H.viewText(id, 2), '2');
    assert.deepEqual(H.viewStill(id), png);
  }
  {
    const { H, id, video, events, control, fire } = openVideo({ listenBeforeOpen: true });
    video.readyState = 0;
    H.viewTell(id, 6, 'https://example.test/missing.mp4');
    await control(21, undefined, 0);
    video.error = { code: 4 };
    fire('error');
    await Promise.resolve();
    assert.equal(H.viewInfo(id, info), -4);
    assert.deepEqual(events.filter(e => e[0] === 6), [[6, id, -1]]);
    assert.equal(H.viewText(id, 2), '-1');
  }
});

test('video viewReadAnswer sets state = 2 once all chunks arrive and notifies stood', async () => {
  const { H, id, video, events, fire } = openVideo();
  const out = new Float64Array(2);
  const info = new Float64Array(10);
  const req1 = H.viewReadNext(id, out);
  assert.ok(req1 > 0);

  // Partial chunk (more = true): stays state 0 and does not assign src yet.
  H.viewReadAnswer(id, req1, Uint8Array.from([1, 2]), 4, true);
  await Promise.resolve();
  assert.equal(H.viewInfo(id, info), 0);
  assert.equal(video.src, '');

  // End of first read with bytes still remaining: asks next chunk, stays state 0.
  H.viewReadAnswer(id, req1, Uint8Array.from([3]), 4, false);
  await Promise.resolve();
  assert.equal(H.viewInfo(id, info), 0);
  assert.equal(video.src, '');
  const req2 = H.viewReadNext(id, out);
  assert.ok(req2 > req1);
  assert.equal(out[0], 3);

  // Final chunk completes the file: sets src, transitions state 0 -> 2, notifies stood (13) for bytes and state 2.
  events.length = 0;
  H.viewReadAnswer(id, req2, Uint8Array.from([4]), 4, false);
  await Promise.resolve();
  assert.match(video.src, /^blob:/);
  assert.equal(H.viewInfo(id, info), 2);
  assert.equal(events.filter(e => e[0] === 13 && e[1] === id).length, 2, 'stood notified for bytes and state 0 -> 2');

  // Chunked video stays state 2 on loadedmetadata while readyState < 2 (updating duration/size),
  // and transitions state 2 -> 1 only once loadeddata arrives.
  video.duration = 10;
  video.videoWidth = 1280;
  video.videoHeight = 720;
  video.readyState = 1;
  fire('loadedmetadata');
  await Promise.resolve();
  assert.equal(H.viewInfo(id, info), 2, 'chunked video stays state 2 before first decoded frame');
  assert.equal(info[0], 10000);
  assert.equal(info[3], 1280);
  assert.equal(info[4], 720);
  video.readyState = 2;
  fire('loadeddata');
  await Promise.resolve();
  assert.equal(H.viewInfo(id, info), 1, 'loadeddata transitions chunked video from state 2 to 1');
  H.viewClose(id);

  // If src assignment synchronously fires loadedmetadata with readyState >= 2, state becomes 1 and is not overwritten back to 2.
  const c2 = openVideo();
  const r = c2.H.viewReadNext(c2.id, out);
  Object.defineProperty(c2.video, 'src', {
    set() { c2.video.duration = 5; c2.video.readyState = 2; c2.fire('loadedmetadata'); },
    get() { return 'blob:sync'; },
  });
  c2.H.viewReadAnswer(c2.id, r, Uint8Array.from([1]), 1, false);
  assert.equal(c2.H.viewInfo(c2.id, info), 1);

  // If src assignment synchronously fires loadeddata, state becomes 1 and is not overwritten back to 2.
  const c3 = openVideo();
  const r3 = c3.H.viewReadNext(c3.id, out);
  Object.defineProperty(c3.video, 'src', {
    set() { c3.video.readyState = 2; c3.fire('loadeddata'); },
    get() { return 'blob:sync2'; },
  });
  c3.H.viewReadAnswer(c3.id, r3, Uint8Array.from([1]), 1, false);
  assert.equal(c3.H.viewInfo(c3.id, info), 1);
});

test('video grab (op 21) after seek waits until readyState >= 2 on seeked or canplay and settles once', async () => {
  // Seek lands with readyState=1 (does not finish early), then canplay with readyState=2 finishes once.
  {
    const { H, id, video, draws, events, control, fire } = openVideo();
    video.readyState = 2;
    fire('loadeddata');
    await Promise.resolve();
    events.length = 0;
    video.readyState = 1;
    await control(21, undefined, 0);
    fire('seeked');
    await Promise.resolve();
    assert.equal(draws.length, 0, 'seeked with readyState=1 must not finish grab early');
    assert.deepEqual(events.filter(e => e[0] === 6), []);
    video.readyState = 2;
    fire('canplay');
    await Promise.resolve();
    assert.deepEqual(events.filter(e => e[0] === 6), [[6, id, 1]]);
    assert.equal(draws.length, 1);
    assert.equal(H.viewText(id, 2), '2');
    assert.deepEqual(H.viewStill(id), png);
    // Subsequent canplay/seeked do not re-fire.
    events.length = 0;
    fire('canplay');
    fire('seeked');
    await Promise.resolve();
    assert.deepEqual(events.filter(e => e[0] === 6), []);
    assert.equal(draws.length, 1);
  }
  // Seeked with readyState=2 finishes once immediately.
  {
    const { H, id, video, draws, events, control, fire } = openVideo();
    video.readyState = 1;
    await control(21, undefined, 0);
    video.readyState = 2;
    fire('seeked');
    await Promise.resolve();
    assert.deepEqual(events.filter(e => e[0] === 6), [[6, id, 1]]);
    assert.equal(draws.length, 1);
    assert.equal(H.viewText(id, 2), '2');
    assert.deepEqual(H.viewStill(id), png);
    events.length = 0;
    fire('canplay');
    await Promise.resolve();
    assert.deepEqual(events.filter(e => e[0] === 6), []);
    assert.equal(draws.length, 1);
  }
});

test('H.stop cancels pending video grab so late media events do not draw, store, or emit', async () => {
  const { H, id, video, draws, events, control, fire } = openVideo();
  video.readyState = 1;
  await control(21, undefined, 0);
  H.stop();
  video.readyState = 2;
  fire('loadeddata');
  fire('canplay');
  fire('seeked');
  await Promise.resolve();
  assert.equal(draws.length, 0, 'no draw after H.stop');
  assert.deepEqual(events.filter(e => e[0] === 6), [], 'no OUTSIDE_GRAB after H.stop');
  assert.equal(H.viewText(id, 2), '', 'no grab status stored after H.stop');
  video.readyState = 1;
  assert.deepEqual(H.viewStill(id), new Uint8Array(0), 'no still kept after H.stop');
});
