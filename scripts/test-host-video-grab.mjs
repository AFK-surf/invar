#!/usr/bin/env node
// Exercise the host through the same control, notification and read sequence as NativeView.
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import test from 'node:test';
import vm from 'node:vm';

const source = readFileSync(new URL('../web/host.js', import.meta.url), 'utf8');
const png = Uint8Array.from([137, 80, 78, 71, 13, 10, 26, 10, 0, 255]);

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
  const draws = [], events = [];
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
    };
  };
  const id = H.viewOpen(1, 'video/mp4');
  H.setOutside((...event) => events.push(event));
  async function control(op, state) {
    H.viewControl(id, op, 0);
    await Promise.resolve();
    assert.deepEqual(events.splice(0), state === undefined ? [] : [[6, id, state]]);
  }
  return { H, id, video, draws, control };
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

test('cancel is silent, grab_shown fails, and closing drops an unread grab', async () => {
  const { H, id, video, control } = openVideo();
  await control(21, 1);
  await control(23);
  video.readyState = 1;
  assert.equal(H.viewText(id, 2), '');
  assert.deepEqual(H.viewStill(id), new Uint8Array(0));
  video.readyState = 2;
  await control(21, 1);
  await control(22, -1);
  video.readyState = 1;
  assert.equal(H.viewText(id, 2), '-1');
  assert.deepEqual(H.viewStill(id), new Uint8Array(0));
  video.readyState = 2;
  await control(21, 1);
  H.viewClose(id);
  assert.equal(H.viewText(id, 2), '');
  assert.deepEqual(H.viewStill(id), new Uint8Array(0));
});
