#!/usr/bin/env node
// Browser E2E for `lg::Slider` on the web host: on a touch screen beside a mouse the host says which each pointer's
// event came from (@hostapi.event_finger: kinds 0-3 a mouse's, a finger's coming as touches). A finger's tap on a
// slider's track leaves it (iOS 27); a mouse's click there afterwards jumps it and a press drags on (macOS 27). It drives
// the Liquid Glass Studio (`packages/lg_web`, Controls: the "Bezel Depth" slider, its "22 pt" readout) with real touch
// and mouse input through the DevTools protocol of a headless Chromium (no npm dependencies).
//   node website/e2e/slider_hand.mjs <dist dir of `invar web build --pkg packages/lg_web`>
import fs from 'node:fs';
import path from 'node:path';
import { openBrowser, sleep } from './cdp.mjs';

const dist = process.argv[2] ? path.resolve(process.argv[2]) : '';
if (!dist || !fs.existsSync(path.join(dist, 'index.html'))) {
  console.error('usage: node website/e2e/slider_hand.mjs <lg_web web dist>');
  process.exit(2);
}
const { origin, send, evaluate, waitAppSettled, progress, fail, pass } = await openBrowser({
  dist, name: 'slider-hand', timeoutMs: Number(process.env.SLIDER_HAND_TIMEOUT_MS || 60000),
  chromeArgs: ['--use-gl=angle', ...(process.platform === 'darwin' ? ['--use-angle=metal'] : ['--use-angle=swiftshader', '--enable-unsafe-swiftshader']),
    '--enable-webgl', '--ignore-gpu-blocklist'],
});
const url = `${origin}/index.html?cat=controls`;

// A 1280 x 1000 page at 1x (what is read is the value shown, not its pixels' finish) with a touch screen, and a mouse
// beside it.
await send('Emulation.setDeviceMetricsOverride', { width: 1280, height: 1000, deviceScaleFactor: 1, mobile: false });
await send('Emulation.setTouchEmulationEnabled', { enabled: true, maxTouchPoints: 5 });
// (solid glass and no motion, as the system's settings ask: the same presses and values, each frame a fraction of the
// work for a software GPU on a busy runner)
await send('Emulation.setEmulatedMedia', { features: [
  { name: 'prefers-reduced-transparency', value: 'reduce' }, { name: 'prefers-reduced-motion', value: 'reduce' }] });
await send('Page.enable');
await waitAppSettled(url, 30000);

// The Studio's Controls page on a 1280 x 1000 window: the "Bezel Depth" slider (4-40, at 22) and its readout, where
// the app lays them out (as a ui::Tester of lg_pages::gallery at that size finds them).
const track = { x: 670, y: 381.6, w: 360, h: 36 };
const cy = track.y + track.h / 2;
const label = { x: 984, y: 362, width: 60, height: 26, scale: 1 };
const shot = async () => (await send('Page.captureScreenshot', { format: 'png', clip: label })).data;
const settle = () => sleep(900);
const twoFrames = () => evaluate('new Promise(r => requestAnimationFrame(() => requestAnimationFrame(r)))');
const waitShotChange = async (prev, maxMs = 2000) => {
  await twoFrames();
  const deadline = Date.now() + maxMs;
  let cur = await shot();
  while (cur === prev && Date.now() < deadline) {
    await sleep(100);
    cur = await shot();
  }
  return cur;
};

const touchTap = async (x, y) => {
  await send('Input.dispatchTouchEvent', { type: 'touchStart', touchPoints: [{ x, y }] });
  await sleep(60);
  await send('Input.dispatchTouchEvent', { type: 'touchEnd', touchPoints: [] });
};
const mouse = (type, x, y) => send('Input.dispatchMouseEvent', { type, x, y, button: 'left', buttons: type === 'mouseReleased' ? 0 : 1, clickCount: 1, pointerType: 'mouse' });

if (process.env.SLIDER_HAND_DUMP) fs.writeFileSync(process.env.SLIDER_HAND_DUMP, Buffer.from((await send('Page.captureScreenshot', { format: 'png' })).data, 'base64'));
progress.phase = 'still';
const start = await shot();
// (the page still: nothing but the presses below may change what is read)
await settle();
if ((await shot()) !== start) fail('the readout changed with nothing pressed: the page is not still, so it cannot tell a press');
// 1. A finger's tap on the track's left end (the thumb is at 74%): nothing moves.
progress.phase = 'touch';
await touchTap(track.x + track.w * 0.05, cy);
await settle();
const afterTouch = await shot();
if (afterTouch !== start) fail("a finger's tap on the Bezel Depth track moved it (the value shown changed)");
// 2. Then the mouse: a click on the track's left end jumps the value there.
progress.phase = 'click';
await mouse('mousePressed', track.x + track.w * 0.08, cy);
await sleep(60);
await mouse('mouseReleased', track.x + track.w * 0.08, cy);
const afterClick = await waitShotChange(afterTouch);
if (afterClick === afterTouch) fail("after a finger, a mouse's click on the Bezel Depth track did not move it (the host still took the mouse for a finger)");
// 3. A mouse press on the track's right end, dragged on to the middle: it jumps, then follows.
progress.phase = 'drag';
await mouse('mousePressed', track.x + track.w * 0.9, cy);
const jumped = await waitShotChange(afterClick);
for (let i = 1; i <= 8; i++) {
  await send('Input.dispatchMouseEvent', { type: 'mouseMoved', x: track.x + track.w * (0.9 - 0.05 * i), y: cy, button: 'left', buttons: 1, pointerType: 'mouse' });
  await sleep(30);
}
await mouse('mouseReleased', track.x + track.w * 0.5, cy);
const dragged = await waitShotChange(jumped);
if (jumped === afterClick) fail("a mouse's press on the track's right end did not jump the value there");
if (dragged === jumped) fail('a mouse press on the track did not drag on');
pass('lg::Slider in a browser (lg_web): a finger on the track leaves it; a mouse after it jumps and drags on');
