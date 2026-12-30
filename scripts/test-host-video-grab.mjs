#!/usr/bin/env node
// Exercise the host through the same control, notification and read sequence as NativeView.
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import test from 'node:test';
import vm from 'node:vm';

const source = readFileSync(new URL('../web/host.js', import.meta.url), 'utf8');
const png = Uint8Array.from([137, 80, 78, 71, 13, 10, 26, 10, 0, 255]);
const jpeg = Uint8Array.from([255, 216, 255, 224]);

function openVideo() {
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
    createElement: () => ({ ...element(), getContext: () => ({}) }),
    getElementById: id => id === 'c' ? canvas : element() };
  const win = {
    ...element(), document, navigator: { platform: 'MacIntel' }, location: { search: '' },
    URLSearchParams, Intl, Blob, console, devicePixelRatio: 1, performance: { now: () => 0 },
    requestAnimationFrame() {}, cancelAnimationFrame() {}, atob, queueMicrotask, Uint8Array,
  };
  win.window = win;
  vm.runInNewContext(source, win, { filename: 'host.js' });
  const H = win.__mbhost;
  H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
  const video = { ...element(), tagName: 'VIDEO', readyState: 2, videoWidth: 640, videoHeight: 360, pause() {} };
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
  const id = H.viewOpen(1, 'video/mp4');
  H.setOutside((...event) => events.push(event));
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
  return { H, id, video, draws, control, encodes, encoded };
}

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
  for (const failure of [{ readyState: 1 }, { videoWidth: 0 }, { videoHeight: 0 }, { tainted: true }]) {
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

test('a grab there or failed at once, then given up, asked again or closed in the same turn: only the last is told', async () => {
  // (21 is there at once, 22 fails at once where nothing is decoded)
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

// ---- grab_frame(ms) timestamped offscreen decode (op 21) ----

function openSeekableVideo({ duration = 10, currentTime = 1.5, paused = false, withUrl = true, srcObject = null, mockVideoFrame = null, rvfc = true } = {}) {
  const element = () => ({
    style: {}, setAttribute() {}, removeAttribute() {}, appendChild() {}, insertBefore() {}, remove() {},
    addEventListener() {}, removeEventListener() {},
  });
  const gl = new Proxy({}, { get: (_, name) => {
    if (name === 'getShaderParameter' || name === 'getProgramParameter') return () => true;
    if (name === 'isContextLost') return () => false;
    return () => ({});
  } });
  const canvas = { ...element(), getContext: () => gl,
    getBoundingClientRect: () => ({ width: 200, height: 200, left: 0, top: 0 }) };
  const videos = [];
  let fakeNow = 1000;
  const makeVideo = (isMain) => {
    const listeners = new Map();
    const sources = [];
    let srcVal = '';
    let hasSrcAttr = false;
    let nextRvfc = 1;
    const rvfcMap = new Map();
    const v = {
      ...element(),
      tagName: 'VIDEO',
      readyState: isMain ? 4 : 0,
      networkState: isMain ? 1 : 0,
      videoWidth: 640,
      videoHeight: 360,
      duration,
      currentTime: isMain ? currentTime : 0,
      paused: isMain ? paused : true,
      ended: false,
      seeking: false,
      buffered: { length: 0, start: () => 0, end: () => 0 },
      currentSrc: '',
      srcObject: isMain ? srcObject : null,
      pauseCalls: 0,
      loadCalls: 0,
      srcHistory: [],
      removedAttrs: [],
      sources,
      listeners,
      rvfcMap,
      hasAttribute(attr) { return attr === 'src' ? hasSrcAttr : false; },
      getAttribute(attr) { return attr === 'src' && hasSrcAttr ? srcVal : null; },
      removeAttribute(attr) {
        this.removedAttrs.push(attr);
        if (attr === 'src') { hasSrcAttr = false; srcVal = ''; }
      },
      querySelectorAll(sel) { return sel === 'source' ? sources.slice() : []; },
      addEventListener(name, fn) {
        if (!listeners.has(name)) listeners.set(name, new Set());
        listeners.get(name).add(fn);
      },
      removeEventListener(name, fn) {
        listeners.get(name)?.delete(fn);
      },
      listenerCount() {
        let n = 0;
        for (const s of listeners.values()) n += s.size;
        return n;
      },
      fire(name) {
        for (const fn of [...(listeners.get(name) || [])]) fn();
      },
      presentFrame(mediaTime = this.currentTime, presentedFrames = 1) {
        const cbs = [...rvfcMap.entries()];
        rvfcMap.clear();
        for (const [, fn] of cbs) fn(fakeNow, { mediaTime, presentedFrames });
      },
      pause() { this.pauseCalls++; this.paused = true; },
      load() { this.loadCalls++; },
    };
    if (rvfc) {
      v.requestVideoFrameCallback = (fn) => { const id = nextRvfc++; rvfcMap.set(id, fn); return id; };
      v.cancelVideoFrameCallback = (id) => { rvfcMap.delete(id); };
    }
    Object.defineProperty(v, 'src', {
      get: () => srcVal,
      set: (val) => { srcVal = val; hasSrcAttr = true; v.currentSrc = val || v.currentSrc; v.srcHistory.push(val); },
      enumerable: true,
    });
    videos.push(v);
    return v;
  };

  const framePng = (ms) => Uint8Array.from([137, 80, 78, 71, (ms >> 8) & 255, ms & 255]);
  const draws = [];
  const events = [];
  const timers = new Map();
  let nextTimer = 1;
  const revokedUrls = [];
  let blobCount = 0;
  const URLMock = {
    createObjectURL: () => `blob:test-video-${++blobCount}`,
    revokeObjectURL: (u) => revokedUrls.push({ url: u, activeOffscreenListeners: videos.slice(1).map((v) => v.listenerCount()) }),
  };

  const document = {
    body: element(),
    addEventListener() {},
    getElementById: id => id === 'c' ? canvas : element(),
    createElement: tag => {
      if (tag === 'video') return makeVideo(videos.length === 0);
      if (tag !== 'canvas') return { ...element(), getContext: () => ({}) };
      let drawn = null;
      return {
        getContext: type => type === '2d' && {
          drawImage: (src, ...rest) => { drawn = src; draws.push([src, ...rest]); },
        },
        toDataURL(type) {
          if (drawn && drawn.tainted) throw new DOMException('Tainted canvas', 'SecurityError');
          if (type !== 'image/png' || !drawn) return 'data:,';
          const ms = typeof drawn.timestamp === 'number'
            ? Math.round(drawn.timestamp / 1000)
            : Math.round((drawn.currentTime || 0) * 1000);
          return 'data:image/png;base64,' + Buffer.from(framePng(ms)).toString('base64');
        },
      };
    },
  };
  const win = {
    ...element(), document, navigator: { platform: 'MacIntel' }, location: { search: '' },
    URL: URLMock, URLSearchParams, Intl, Blob, console, devicePixelRatio: 1,
    performance: { now: () => fakeNow },
    requestAnimationFrame() {}, cancelAnimationFrame() {}, atob, queueMicrotask, Uint8Array,
    setTimeout(fn, ms) { const id = nextTimer++; timers.set(id, { fn, ms }); return id; },
    clearTimeout(id) { timers.delete(id); },
  };
  if (mockVideoFrame) win.VideoFrame = mockVideoFrame;
  win.window = win;
  vm.runInNewContext(source, win, { filename: 'host.js' });
  const H = win.__mbhost;
  H.run('test', () => {}, () => {}, () => {}, () => {}, () => {});
  const id = H.viewOpen(1, 'video/mp4');
  if (withUrl) {
    const reqOut = new Float64Array(2);
    const reqId = H.viewReadNext(id, reqOut);
    H.viewReadAnswer(id, reqId, new Uint8Array([1, 2, 3, 4]), 4, false);
  }
  H.setOutside((...event) => events.push(event));
  const flushMicro = async () => { await Promise.resolve(); await Promise.resolve(); };
  const advance = (ms) => { fakeNow += ms; };
  return { H, id, main: videos[0], videos, draws, events, timers, revokedUrls, framePng, flushMicro, advance };
}

test('grab_frame(ms): grabs distinct frames at t1 and t2 via independent offscreen <video> without disturbing main player', async () => {
  const { H, id, main, videos, events, timers, framePng, flushMicro } = openSeekableVideo({
    duration: 10, currentTime: 1.5, paused: false,
  });

  // First grab at 250 ms
  H.viewControl(id, 21, 250);
  await flushMicro();
  assert.equal(events.length, 0, 'not ready until offscreen seek + frame presentation completes');
  assert.equal(videos.length, 2, 'one offscreen <video> created');
  const off1 = videos[1];
  assert.equal(off1.src, 'blob:test-video-1');
  assert.equal(off1.preload, 'metadata', 'non-zero seek uses preload=metadata');
  assert.equal(off1.muted, true);
  assert.equal(off1.playsInline, true);
  assert.equal(main.currentTime, 1.5, 'main player currentTime untouched');
  assert.equal(main.paused, false, 'main player remains playing');
  assert.equal(main.pauseCalls, 0, 'main player never paused');

  off1.readyState = 1;
  off1.fire('loadedmetadata');
  assert.equal(off1.currentTime, 0.25, 'offscreen <video> seeked to 250 ms');
  off1.readyState = 2;
  off1.fire('seeked');
  assert.equal(events.length, 0, 'waits for rvfc frame presentation after seeked');
  off1.presentFrame(0.25);
  await flushMicro();

  assert.deepEqual(events.splice(0), [[6, id, 1]]);
  assert.equal(H.viewText(id, 2), '2');
  const bytes1 = H.viewStill(id);
  assert.deepEqual(bytes1, framePng(250));
  assert.equal(off1.listenerCount(), 0, 'offscreen listeners removed after capture');
  assert.equal(off1.src, '', 'offscreen src removed via removeAttribute');
  assert.ok(off1.removedAttrs.includes('src'), 'cleanup uses removeAttribute("src")');
  assert.ok(!off1.srcHistory.includes(''), 'cleanup never assigns src = "" (avoids MEDIA_ERR_SRC_NOT_SUPPORTED)');
  assert.equal(timers.size, 0, 'offscreen timer cleared after capture');

  // Second grab at 4200 ms
  H.viewControl(id, 21, 4200);
  await flushMicro();
  assert.equal(videos.length, 3, 'second offscreen <video> created');
  const off2 = videos[2];
  off2.readyState = 1;
  off2.fire('loadedmetadata');
  assert.equal(off2.currentTime, 4.2, 'offscreen <video> seeked to 4200 ms');
  off2.readyState = 2;
  off2.fire('seeked');
  off2.presentFrame(4.2);
  await flushMicro();

  assert.deepEqual(events.splice(0), [[6, id, 1]]);
  assert.equal(H.viewText(id, 2), '2');
  const bytes2 = H.viewStill(id);
  assert.deepEqual(bytes2, framePng(4200));
  assert.notDeepEqual(bytes1, bytes2, 'different timestamps return different frame bytes');
  assert.equal(main.currentTime, 1.5, 'main player currentTime still untouched');
  assert.equal(main.paused, false, 'main player still playing');
  assert.equal(off2.listenerCount(), 0);
  assert.equal(off2.src, '');
  assert.ok(!off2.srcHistory.includes(''));
  assert.equal(timers.size, 0);
});

test('grab_frame(ms): always decodes offscreen even on sub-millisecond boundary deltas (999.6 <-> 1000 ms)', async () => {
  const { H, id, main, videos, events, framePng, flushMicro } = openSeekableVideo({
    duration: 2, currentTime: 0.9996, paused: true,
  });

  for (const [mainMs, grabMs] of [[999.6, 1000], [1000, 999.6], [1000, 1000]]) {
    main.currentTime = mainMs / 1000;
    const beforeCount = videos.length;
    H.viewControl(id, 21, grabMs);
    await flushMicro();
    assert.equal(videos.length, beforeCount + 1, `${mainMs}ms -> ${grabMs}ms must decode offscreen`);
    const off = videos[videos.length - 1];
    off.readyState = 1;
    off.fire('loadedmetadata');
    assert.equal(off.currentTime, grabMs / 1000);
    off.readyState = 2;
    off.fire('seeked');
    off.presentFrame(grabMs / 1000);
    await flushMicro();
    assert.deepEqual(events.splice(0), [[6, id, 1]]);
    assert.deepEqual(H.viewStill(id), framePng(Math.round(grabMs)));
  }
});

test('grab_frame(ms): clamps negative, NaN and past-duration timestamps without shifting target, and completes at t=0 via rvfc', async () => {
  const { H, id, videos, events, framePng, flushMicro } = openSeekableVideo({
    duration: 5, currentTime: 3.0, paused: false,
  });

  // Negative ms -> clamped to 0, preload='auto', completes via rvfc without seeked
  H.viewControl(id, 21, -500);
  const off0 = videos[1];
  assert.equal(off0.preload, 'auto');
  off0.readyState = 1;
  off0.fire('loadedmetadata');
  assert.equal(off0.currentTime, 0);
  assert.equal(events.length, 0);
  off0.readyState = 2;
  off0.fire('loadeddata');
  off0.presentFrame(0);
  await flushMicro();
  assert.deepEqual(events.splice(0), [[6, id, 1]]);
  assert.deepEqual(H.viewStill(id), framePng(0));
  assert.equal(off0.listenerCount(), 0);

  // Past duration -> clamped to exact duration (5.0 s, never shifted backward)
  H.viewControl(id, 21, 99999);
  const offEnd = videos[2];
  offEnd.readyState = 1;
  offEnd.fire('loadedmetadata');
  assert.equal(offEnd.currentTime, 5);
  offEnd.readyState = 2;
  offEnd.fire('seeked');
  offEnd.presentFrame(4.96);
  await flushMicro();
  assert.deepEqual(events.splice(0), [[6, id, 1]]);
  assert.deepEqual(H.viewStill(id), framePng(5000));

  // NaN -> clamped to 0
  H.viewControl(id, 21, Number.NaN);
  const offNan = videos[3];
  offNan.readyState = 2;
  offNan.fire('loadeddata');
  offNan.presentFrame(0);
  await flushMicro();
  assert.deepEqual(events.splice(0), [[6, id, 1]]);
  assert.deepEqual(H.viewStill(id), framePng(0));
});

test('grab_frame(ms): rejects 0-duration stale first frame, non-finite/future timestamps, and fails cleanly when neither rvfc nor VideoFrame exists', async () => {
  let framesToReturn = [];
  let closedCount = 0;
  class MockVideoFrame {
    constructor(el) {
      const next = framesToReturn.shift();
      if (!next) throw new DOMException('No frame', 'InvalidStateError');
      if (next.error) throw next.error;
      this.timestamp = next.timestamp;
      this.duration = next.duration;
      this.displayWidth = el.videoWidth || 64;
      this.displayHeight = el.videoHeight || 64;
      this.closed = false;
    }
    close() { if (!this.closed) { this.closed = true; closedCount++; } }
  }

  const { H, id, videos, events, timers, framePng, flushMicro } = openSeekableVideo({
    duration: 2, currentTime: 0.2, paused: true, mockVideoFrame: MockVideoFrame,
  });

  // 1) Request 179ms: stale (ts=0, dur=0) and non-finite timestamp rejected, valid frame (ts=179000, dur=1000) accepted
  framesToReturn = [
    { timestamp: 0, duration: 0 },
    { timestamp: Number.NaN, duration: 1000 },
    { timestamp: 179000, duration: 1000 },
  ];
  H.viewControl(id, 21, 179);
  const off1 = videos[1];
  off1.readyState = 1;
  off1.fire('loadedmetadata');
  off1.readyState = 4;
  // Pre-seek rvfc discarded before seeked
  off1.presentFrame(0);
  assert.equal(events.length, 0);
  off1.fire('seeked');
  off1.presentFrame(0.179);
  assert.equal(events.length, 0, 'stale (ts=0, dur=0) frame rejected');
  assert.equal(timers.size, 1);
  // Retry 1 -> NaN timestamp rejected
  off1.presentFrame(0.179);
  assert.equal(events.length, 0, 'non-finite timestamp rejected');
  // Retry 2 -> valid 179ms frame accepted
  off1.presentFrame(0.179);
  await flushMicro();
  assert.deepEqual(events.splice(0), [[6, id, 1]]);
  assert.deepEqual(H.viewStill(id), framePng(179));
  assert.equal(timers.size, 0);
  assert.equal(closedCount, 3, 'every constructed VideoFrame closed');

  // 2) Request 1500ms: non-zero ts=200ms with fd=0 (unknown/zero duration) rejected, ts=1500ms accepted
  framesToReturn = [
    { timestamp: 200000, duration: 0 },
    { timestamp: 1500000, duration: 0 },
  ];
  H.viewControl(id, 21, 1500);
  const offZeroDur = videos[2];
  offZeroDur.readyState = 1;
  offZeroDur.fire('loadedmetadata');
  offZeroDur.readyState = 4;
  offZeroDur.fire('seeked');
  offZeroDur.presentFrame(1.5);
  assert.equal(events.length, 0, 'non-zero ts=200ms with fd=0 rejected for target=1500ms');
  offZeroDur.presentFrame(1.5);
  await flushMicro();
  assert.deepEqual(events.splice(0), [[6, id, 1]]);
  assert.deepEqual(H.viewStill(id), framePng(1500));

  // 3) Request 0ms: future timestamp (ts=40000) rejected, ts=0 accepted
  framesToReturn = [
    { timestamp: 40000, duration: 40000 },
    { timestamp: 0, duration: 40000 },
  ];
  H.viewControl(id, 21, 0);
  const off0 = videos[3];
  off0.readyState = 2;
  off0.fire('loadeddata');
  off0.presentFrame(0);
  assert.equal(events.length, 0, 'future timestamp for 0ms rejected');
  off0.presentFrame(0);
  await flushMicro();
  assert.deepEqual(events.splice(0), [[6, id, 1]]);
  assert.deepEqual(H.viewStill(id), framePng(0));

  // 4) Overshoot back-seek: request 999ms, Chrome overshoots to 1000ms -> back-seeks and accepts 960ms;
  //    rVFC arriving BEFORE seeked is latched cleanly (no 15s hang); mediaTime vs vf.timestamp mismatch rejected
  framesToReturn = [
    { timestamp: 1000000, duration: 40000 }, // overshoot > 999000 -> backSeek
    { timestamp: 200000, duration: 40000 },  // mismatch with mediaTime 0.96 -> retry
    { timestamp: 960000, duration: 40000 },  // matches mediaTime 0.96 and <= 999000 -> accept
  ];
  H.viewControl(id, 21, 999);
  const offBack = videos[4];
  offBack.readyState = 1;
  offBack.fire('loadedmetadata');
  offBack.readyState = 4;
  // rVFC fires BEFORE seeked -> latched!
  offBack.presentFrame(1.0);
  assert.equal(events.length, 0);
  offBack.fire('seeked');
  assert.ok(offBack.currentTime < 0.999, 'overshoot triggers bounded back-seek');
  // Back-seek completes with rVFC before seeked, mismatched vf.timestamp -> retry, then matching 960ms -> accept
  offBack.presentFrame(0.96);
  offBack.fire('seeked');
  assert.equal(events.length, 0, 'mediaTime vs vf.timestamp mismatch rejected');
  offBack.presentFrame(0.96);
  await flushMicro();
  assert.deepEqual(events.splice(0), [[6, id, 1]]);
  assert.deepEqual(H.viewStill(id), framePng(960));

  // 5) Neither rvfc nor VideoFrame -> fails cleanly with -1 immediately
  const noCap = openSeekableVideo({ duration: 2, currentTime: 0, paused: true, rvfc: false, mockVideoFrame: null });
  noCap.H.viewControl(noCap.id, 21, 500);
  await noCap.flushMicro();
  assert.deepEqual(noCap.events.splice(0), [[6, noCap.id, -1]]);
  assert.equal(noCap.H.viewText(noCap.id, 2), '-1');
});

test('grab_frame(ms): <source> replacement, mid-flight swap to C (-1), unsupported type recovery, and past-deadline delivery guard', async () => {
  const { H, id, main, videos, events, framePng, flushMicro, advance } = openSeekableVideo({
    duration: 2, currentTime: 0, paused: true,
  });

  // Case 1: removeAttribute('src') + <source src="blob:source-B"> while currentSrc still stale A -> waits until B loads
  main.removeAttribute('src');
  main.readyState = 0;
  main.currentSrc = 'blob:test-video-1';
  const sB = { src: 'blob:source-B', type: 'video/mp4', getAttribute(k) { return k === 'src' ? this.src : k === 'type' ? this.type : null; } };
  main.sources.push(sB);
  const beforeCount = videos.length;
  H.viewControl(id, 21, 500);
  await flushMicro();
  assert.equal(videos.length, beforeCount, 'waits while <source> is selecting instead of grabbing stale currentSrc');
  assert.equal(events.length, 0);

  // Main element finishes selecting B
  main.readyState = 1;
  main.currentSrc = 'blob:source-B';
  main.fire('loadedmetadata');
  assert.equal(videos.length, beforeCount + 1, 'starts offscreen decode once B is selected');
  const offB = videos[videos.length - 1];
  assert.equal(offB.src, 'blob:source-B');
  offB.readyState = 1;
  offB.fire('loadedmetadata');
  offB.readyState = 2;
  offB.fire('seeked');
  offB.presentFrame(0.5);
  await flushMicro();
  assert.deepEqual(events.filter((e) => e[0] === 6), [[6, id, 1]]);
  events.length = 0;
  assert.deepEqual(H.viewStill(id), framePng(500));

  // Case 2: mid-flight <source> swap from B to C during selecting -> fails immediately with -1 (never follows to C)
  main.readyState = 0;
  main.currentSrc = '';
  H.viewControl(id, 21, 500);
  sB.src = 'blob:source-C';
  main.fire('emptied');
  await flushMicro();
  assert.deepEqual(events.filter((e) => e[0] === 6), [[6, id, -1]], 'swapping <source> URL mid-selection fails with -1');
  events.length = 0;

  // Case 3: unsupported <source type> triggers networkState = 3 -> mutating type to video/mp4 recovers immediately
  sB.type = 'video/x-unsupported';
  main.readyState = 0;
  main.networkState = 3;
  main.fire('error');
  events.length = 0;
  H.viewControl(id, 21, 500);
  await flushMicro();
  assert.deepEqual(events.filter((e) => e[0] === 6), [[6, id, -1]]);
  events.length = 0;
  assert.equal(H.viewText(id, 2), '-1');

  // Now fix type to video/mp4 (even while networkState is still 3 before loadstart) -> snapshot changed, recovers!
  sB.type = 'video/mp4';
  H.viewControl(id, 21, 500);
  main.networkState = 1;
  main.readyState = 1;
  main.currentSrc = 'blob:source-C';
  main.fire('loadedmetadata');
  const offC = videos[videos.length - 1];
  offC.readyState = 1;
  offC.fire('loadedmetadata');
  offC.readyState = 2;
  offC.fire('seeked');
  offC.presentFrame(0.5);
  await flushMicro();
  assert.deepEqual(events.filter((e) => e[0] === 6), [[6, id, 1]], 'fixing <source type> recovers without stale failedSnap');
  events.length = 0;

  // Case 4: delivery past absolute 15s deadline is rejected with -1
  H.viewControl(id, 21, 500);
  const offLate = videos[videos.length - 1];
  offLate.readyState = 1;
  offLate.fire('loadedmetadata');
  offLate.readyState = 2;
  offLate.fire('seeked');
  advance(15001);
  offLate.presentFrame(0.5);
  await flushMicro();
  assert.deepEqual(events.filter((e) => e[0] === 6), [[6, id, -1]], 'past-deadline delivery rejected with -1');
  events.length = 0;

  // Case 5: <source> removed -> fails with -1 immediately
  main.sources.length = 0;
  main.networkState = 0;
  H.viewControl(id, 21, 500);
  await flushMicro();
  assert.deepEqual(events.filter((e) => e[0] === 6), [[6, id, -1]]);
  events.length = 0;
});

test('grab_frame(ms): absolute 15s deadline re-arms after readyState degradation with single timer and zero leaked listeners', async () => {
  const { H, id, videos, events, timers, flushMicro, advance } = openSeekableVideo({
    duration: 2, currentTime: 0, paused: true,
    mockVideoFrame: class { constructor() { throw new DOMException('Not ready', 'InvalidStateError'); } },
  });

  H.viewControl(id, 21, 500);
  const off = videos[1];
  off.readyState = 1;
  off.fire('loadedmetadata');
  off.readyState = 2;
  off.fire('seeked');
  off.presentFrame(0.5);
  // First retry timer armed (20ms)
  assert.equal(timers.size, 1);
  // Simulate readyState dropping back to 1 when retry timer fires -> must re-arm remaining deadline (not lose timeout!)
  off.readyState = 1;
  advance(20);
  const [[tid1, entry1]] = [...timers.entries()];
  timers.delete(tid1);
  entry1.fn();
  assert.equal(events.length, 0);
  assert.equal(timers.size, 1, 'deadline timer re-armed when tryCapture returned early on readyState < 2');
  const [[tid2, entry2]] = [...timers.entries()];
  assert.equal(entry2.ms, 14980, 'remaining deadline matches 15000 - 20 ms');

  // Advance to deadline -> settles cleanly with -1, 0 timers, 0 listeners
  advance(14980);
  timers.delete(tid2);
  entry2.fn();
  await flushMicro();
  assert.deepEqual(events.splice(0), [[6, id, -1]]);
  assert.equal(H.viewText(id, 2), '-1');
  assert.equal(timers.size, 0);
  assert.equal(off.listenerCount(), 0);
});

test('grab_frame(ms): first viewReadAnswer preserves queued -1 grab and viewText(id, 2)', async () => {
  for (const [op, val] of [[21, 0], [22, 320]]) {
    const { H, id, main, events, flushMicro } = openSeekableVideo({
      duration: 2, currentTime: 0, paused: true, withUrl: false,
    });
    main.readyState = 0;
    const reqOut = new Float64Array(2);
    const reqId = H.viewReadNext(id, reqOut);
    H.viewControl(id, op, val);
    H.viewReadAnswer(id, reqId, new Uint8Array([1, 2, 3, 4]), 4, false);
    await flushMicro();
    assert.deepEqual(events.filter((e) => e[0] === 6), [[6, id, -1]], `op ${op}: first supply must not erase queued -1`);
    events.length = 0;
    assert.equal(H.viewText(id, 2), '-1', `op ${op}: viewText(id, 2) must remain "-1"`);
  }
});

test('grab_frame(ms): implicit clear/replace emits -1 to release outside_grab ticket; stale currentSrc after removeAttribute("src") rejected', async () => {
  const { H, id, main, videos, events, flushMicro } = openSeekableVideo({
    duration: 10, currentTime: 0, paused: true,
  });
  // Source replaced on el -> offscreen uses new el.src, NOT stale v.url
  main.src = 'blob:replaced-video';
  H.viewControl(id, 21, 1000);
  const offNew = videos[1];
  assert.equal(offNew.src, 'blob:replaced-video', 'uses replaced el.src instead of stale v.url');

  // Stale emptied while el still points to the same grabSrc must NOT cancel the new grab
  main.fire('emptied');
  assert.ok(offNew.listenerCount() > 0, 'emptied matching active grabSrc does not kill new grab');

  // Removing src on el (leaving stale currentSrc as Chromium does) + emptied fails in-flight grab with -1 immediately
  main.removeAttribute('src');
  main.readyState = 0;
  main.networkState = 0;
  assert.equal(main.currentSrc, 'blob:replaced-video', 'stale currentSrc still present on element');
  main.fire('emptied');
  assert.equal(offNew.listenerCount(), 0, 'emptied after removeAttribute("src") cancels in-flight grab');
  await flushMicro();
  assert.deepEqual(events.splice(0), [[6, id, -1]], 'implicit source clear emits OUTSIDE_GRAB(-1) to close ticket');
  assert.equal(H.viewText(id, 2), '-1');

  // Subsequent grab after removeAttribute('src') + load() must NOT read stale currentSrc or stale v.url
  const countBefore = videos.length;
  H.viewControl(id, 21, 1500);
  await flushMicro();
  assert.equal(videos.length, countBefore, 'cleared src never falls back to stale currentSrc/v.url');
  assert.deepEqual(events.splice(0), [[6, id, -1]]);
  assert.equal(H.viewText(id, 2), '-1');

  // Setting srcObject on el -> never falls back to stale currentSrc/v.url
  main.srcObject = { kind: 'MediaSource' };
  main.readyState = 4;
  H.viewControl(id, 21, 5000);
  await flushMicro();
  assert.equal(videos.length, countBefore, 'el.srcObject never falls back to stale v.url');
  assert.deepEqual(events.splice(0), [[6, id, -1]]);
});

test('grab_frame(ms): concurrent grab, op 23 cancel, viewClose and H.stop cancel stale offscreen grabs cleanly', async () => {
  const { H, id, videos, events, timers, revokedUrls, framePng, flushMicro } = openSeekableVideo({
    duration: 10, currentTime: 0, paused: false,
  });

  // Start first grab at 1000 ms, then supersede with second grab at 3000 ms
  H.viewControl(id, 21, 1000);
  const off1 = videos[1];
  H.viewControl(id, 21, 3000);
  const off2 = videos[2];
  assert.equal(off1.listenerCount(), 0, 'superseded offscreen <video> cleaned up immediately');
  assert.equal(off1.src, '');
  assert.equal(timers.size, 1, 'only the active grab has a timer');

  // Stale events on off1 must be completely ignored
  off1.readyState = 2;
  off1.currentTime = 1.0;
  off1.fire('loadedmetadata');
  off1.fire('seeked');
  off1.fire('error');
  await flushMicro();
  assert.equal(events.length, 0, 'stale offscreen events never emit OUTSIDE_GRAB');

  // Second grab finishes normally
  off2.readyState = 1;
  off2.fire('loadedmetadata');
  off2.readyState = 2;
  off2.fire('seeked');
  off2.presentFrame(3.0);
  await flushMicro();
  assert.deepEqual(events.splice(0), [[6, id, 1]]);
  assert.deepEqual(H.viewStill(id), framePng(3000));

  // Cancel via op 23 while in flight
  H.viewControl(id, 21, 2000);
  const off3 = videos[3];
  H.viewControl(id, 23, 0);
  assert.equal(off3.listenerCount(), 0);
  assert.equal(off3.src, '');
  assert.equal(timers.size, 0);
  off3.readyState = 2;
  off3.fire('seeked');
  await flushMicro();
  assert.equal(events.length, 0);

  // Close view while in flight: offscreen <video> cleaned up BEFORE URL.revokeObjectURL
  H.viewControl(id, 21, 4000);
  const off4 = videos[4];
  H.viewClose(id);
  assert.equal(off4.listenerCount(), 0);
  assert.equal(off4.src, '');
  assert.equal(timers.size, 0);
  assert.equal(revokedUrls.length, 1);
  assert.deepEqual(revokedUrls[0].activeOffscreenListeners, [0, 0, 0, 0]);
  off4.readyState = 2;
  off4.fire('seeked');
  await flushMicro();
  assert.equal(events.length, 0);

  // H.stop() while in flight cleans up active offscreen grab
  const s2 = openSeekableVideo({ duration: 10, currentTime: 0, paused: false });
  s2.H.viewControl(s2.id, 21, 2500);
  const off5 = s2.videos[1];
  s2.H.stop();
  assert.equal(off5.listenerCount(), 0);
  assert.equal(off5.src, '');
  assert.equal(s2.timers.size, 0);
});

test('grab_frame(ms): offscreen error, timeout, tainted canvas and srcObject-only video fail cleanly with -1', async () => {
  const { H, id, videos, events, timers, flushMicro } = openSeekableVideo({
    duration: 10, currentTime: 0, paused: false,
  });

  // Decode error on offscreen <video>
  H.viewControl(id, 21, 1500);
  const offErr = videos[1];
  offErr.fire('error');
  await flushMicro();
  assert.deepEqual(events.splice(0), [[6, id, -1]]);
  assert.equal(H.viewText(id, 2), '-1');
  assert.equal(offErr.listenerCount(), 0);
  assert.equal(offErr.src, '');
  assert.equal(timers.size, 0);

  // Timeout on offscreen <video>
  H.viewControl(id, 21, 2500);
  const offTimeout = videos[2];
  assert.equal(timers.size, 1);
  const [[tid, entry]] = [...timers.entries()];
  timers.delete(tid);
  entry.fn();
  await flushMicro();
  assert.deepEqual(events.splice(0), [[6, id, -1]]);
  assert.equal(H.viewText(id, 2), '-1');
  assert.equal(offTimeout.listenerCount(), 0);
  assert.equal(offTimeout.src, '');
  assert.equal(timers.size, 0);

  // Tainted canvas on offscreen <video>
  H.viewControl(id, 21, 3500);
  const offTainted = videos[3];
  offTainted.tainted = true;
  offTainted.readyState = 1;
  offTainted.fire('loadedmetadata');
  offTainted.readyState = 2;
  offTainted.fire('seeked');
  offTainted.presentFrame(3.5);
  await flushMicro();
  assert.deepEqual(events.splice(0), [[6, id, -1]]);
  assert.equal(H.viewText(id, 2), '-1');
  assert.equal(offTainted.listenerCount(), 0);

  // MediaSource / srcObject without reusable URL: never detach srcObject, fail cleanly when outside fast path
  const mediaSource = { kind: 'MediaSource' };
  const sObj = openSeekableVideo({ duration: 10, currentTime: 0, paused: false, withUrl: false, srcObject: mediaSource });
  sObj.H.viewControl(sObj.id, 21, 5000);
  await sObj.flushMicro();
  assert.equal(sObj.videos.length, 1, 'no offscreen <video> created for srcObject-only video');
  assert.equal(sObj.main.srcObject, mediaSource, 'main srcObject never detached');
  assert.deepEqual(sObj.events.splice(0), [[6, sObj.id, -1]]);
  assert.equal(sObj.H.viewText(sObj.id, 2), '-1');
});
