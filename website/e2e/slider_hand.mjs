#!/usr/bin/env node
// Browser E2E for `lg::Slider` on the web host: on a touch screen beside a mouse the host says which each pointer's
// event came from (@hostapi.event_finger: kinds 0-3 a mouse's, a finger's coming as touches). A finger's tap on a
// slider's track leaves it (iOS 27); a mouse's click there afterwards jumps it and a press drags on (macOS 27). It drives
// the Liquid Glass Studio (`packages/lg_web`, Controls: the "Bezel Depth" slider, its "22 pt" readout) with real touch
// and mouse input through the DevTools protocol of a headless Chromium (no npm dependencies).
//   node website/e2e/slider_hand.mjs <dist dir of `invar web build --pkg packages/lg_web`>
import fs from 'node:fs';
import http from 'node:http';
import os from 'node:os';
import path from 'node:path';
import { spawn, spawnSync } from 'node:child_process';

const dist = process.argv[2] ? path.resolve(process.argv[2]) : '';
if (!dist || !fs.existsSync(path.join(dist, 'index.html'))) {
  console.error('usage: node website/e2e/slider_hand.mjs <lg_web web dist>');
  process.exit(2);
}

function executable(p) {
  try { fs.accessSync(p, fs.constants.X_OK); return fs.statSync(p).isFile(); } catch { return false; }
}
function findChrome() {
  if (process.env.CHROME_BIN) {
    if (executable(process.env.CHROME_BIN)) return process.env.CHROME_BIN;
    throw new Error(`CHROME_BIN is not executable: ${process.env.CHROME_BIN}`);
  }
  for (const cache of [path.join(os.homedir(), '.cache', 'ms-playwright'), path.join(os.homedir(), 'Library', 'Caches', 'ms-playwright')]) {
    if (!fs.existsSync(cache)) continue;
    const dirs = fs.readdirSync(cache).filter((d) => d.startsWith('chromium_headless_shell-') || /^chromium-\d+/.test(d))
      .sort((a, b) => b.localeCompare(a, undefined, { numeric: true }));
    for (const d of dirs) {
      for (const rel of ['chrome-headless-shell-linux64/chrome-headless-shell', 'chrome-headless-shell-mac-arm64/chrome-headless-shell',
        'chrome-linux/chrome', 'chrome-linux64/chrome']) {
        const p = path.join(cache, d, rel);
        if (executable(p)) return p;
      }
    }
  }
  for (const name of ['google-chrome', 'chromium', 'chromium-browser', 'chrome-headless-shell']) {
    const r = spawnSync('which', [name], { encoding: 'utf8' });
    if (r.status === 0 && executable(r.stdout.trim())) return r.stdout.trim();
  }
  for (const p of ['/Applications/Google Chrome.app/Contents/MacOS/Google Chrome']) if (executable(p)) return p;
  throw new Error('No Chromium/Chrome binary found. Set CHROME_BIN.');
}

const types = { '.html': 'text/html', '.js': 'text/javascript', '.mjs': 'text/javascript', '.wasm': 'application/wasm',
  '.css': 'text/css', '.woff2': 'font/woff2', '.json': 'application/json', '.png': 'image/png' };
const server = http.createServer((req, res) => {
  const rel = decodeURIComponent((req.url || '/').split('?')[0]);
  const file = path.join(dist, rel === '/' ? 'index.html' : rel);
  if (!file.startsWith(path.resolve(dist)) || !fs.existsSync(file) || fs.statSync(file).isDirectory()) { res.writeHead(404); res.end(); return; }
  res.writeHead(200, { 'Content-Type': types[path.extname(file)] || 'application/octet-stream' });
  fs.createReadStream(file).pipe(res);
});
await new Promise((r) => server.listen(0, '127.0.0.1', r));
const url = `http://127.0.0.1:${server.address().port}/index.html?cat=controls`;

const chrome = findChrome();
const userDir = fs.mkdtempSync(path.join(os.tmpdir(), 'invar-slider-hand-'));
const child = spawn(chrome, [
  ...(path.basename(chrome).includes('headless') ? [] : ['--headless=new']),
  '--use-gl=angle', ...(process.platform === 'darwin' ? ['--use-angle=metal'] : ['--use-angle=swiftshader', '--enable-unsafe-swiftshader']),
  '--enable-webgl', '--ignore-gpu-blocklist', '--no-first-run', '--no-default-browser-check',
  '--remote-debugging-port=0', `--user-data-dir=${userDir}`, 'about:blank',
], { stdio: ['ignore', 'ignore', 'pipe'] });
let stderr = '';
child.stderr.on('data', (d) => { stderr += d; });
const cleanup = () => { try { child.kill('SIGKILL'); } catch {} server.close(); try { fs.rmSync(userDir, { recursive: true, force: true }); } catch {} };
const fail = (msg) => { console.error(`FAIL: ${msg}`); cleanup(); process.exit(1); };
const timer = setTimeout(() => fail(`timed out\n${stderr.slice(-800)}`), Number(process.env.SLIDER_HAND_TIMEOUT_MS || 60000));
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

// (the browser's DevTools port, waited for as long as the whole run may take (the timer above: a browser slow to
// start on a busy machine is no failure), then its page's socket)
let port = 0;
while (!port) {
  const f = path.join(userDir, 'DevToolsActivePort');
  if (fs.existsSync(f)) port = Number(fs.readFileSync(f, 'utf8').split('\n')[0]) || 0;
  if (!port) await sleep(50);
}
const targets = await (await fetch(`http://127.0.0.1:${port}/json/list`)).json();
const page = targets.find((t) => t.type === 'page');
const ws = new WebSocket(page.webSocketDebuggerUrl);
await new Promise((r, j) => { ws.onopen = r; ws.onerror = j; });
let seq = 0;
const pending = new Map();
ws.onmessage = (m) => {
  const msg = JSON.parse(m.data);
  if (msg.id && pending.has(msg.id)) { const { r, j } = pending.get(msg.id); pending.delete(msg.id); msg.error ? j(new Error(JSON.stringify(msg.error))) : r(msg.result); }
};
const send = (method, params = {}) => new Promise((r, j) => { const id = ++seq; pending.set(id, { r, j }); ws.send(JSON.stringify({ id, method, params })); });

// A 1280 x 1000 page at 1x (what is read is the value shown, not its pixels' finish) with a touch screen, and a mouse
// beside it.
await send('Emulation.setDeviceMetricsOverride', { width: 1280, height: 1000, deviceScaleFactor: 1, mobile: false });
await send('Emulation.setTouchEmulationEnabled', { enabled: true, maxTouchPoints: 5 });
// (solid glass and no motion, as the system's settings ask: the same presses and values, each frame a fraction of the
// work for a software GPU on a busy runner)
await send('Emulation.setEmulatedMedia', { features: [
  { name: 'prefers-reduced-transparency', value: 'reduce' }, { name: 'prefers-reduced-motion', value: 'reduce' }] });
await send('Page.enable');
await send('Page.navigate', { url });
// (the app up and drawn: its canvas has frames)
for (let i = 0; i < 300; i++) {
  const r = await send('Runtime.evaluate', { expression: '!!(globalThis.__mbhost && document.getElementById("c") && document.getElementById("c").width > 0)', returnByValue: true });
  if (r.result.value) break;
  await sleep(100);
}
await sleep(1500);

// The Studio's Controls page on a 1280 x 1000 window: the "Bezel Depth" slider (4-40, at 22) and its readout, where
// the app lays them out (as a ui::Tester of lg_pages::gallery at that size finds them).
const track = { x: 670, y: 381.6, w: 360, h: 36 };
const cy = track.y + track.h / 2;
const label = { x: 984, y: 362, width: 60, height: 26, scale: 1 };
const shot = async () => (await send('Page.captureScreenshot', { format: 'png', clip: label })).data;
const settle = () => sleep(900);

const touchTap = async (x, y) => {
  await send('Input.dispatchTouchEvent', { type: 'touchStart', touchPoints: [{ x, y }] });
  await sleep(60);
  await send('Input.dispatchTouchEvent', { type: 'touchEnd', touchPoints: [] });
};
const mouse = (type, x, y) => send('Input.dispatchMouseEvent', { type, x, y, button: 'left', buttons: type === 'mouseReleased' ? 0 : 1, clickCount: 1, pointerType: 'mouse' });

if (process.env.SLIDER_HAND_DUMP) fs.writeFileSync(process.env.SLIDER_HAND_DUMP, Buffer.from((await send('Page.captureScreenshot', { format: 'png' })).data, 'base64'));
const start = await shot();
// (the page still: nothing but the presses below may change what is read)
await settle();
if ((await shot()) !== start) fail('the readout changed with nothing pressed: the page is not still, so it cannot tell a press');
// 1. A finger's tap on the track's left end (the thumb is at 74%): nothing moves.
await touchTap(track.x + track.w * 0.05, cy);
await settle();
const afterTouch = await shot();
if (afterTouch !== start) fail("a finger's tap on the Bezel Depth track moved it (the value shown changed)");
// 2. Then the mouse: a click on the track's left end jumps the value there.
await mouse('mousePressed', track.x + track.w * 0.08, cy);
await sleep(60);
await mouse('mouseReleased', track.x + track.w * 0.08, cy);
await settle();
const afterClick = await shot();
if (afterClick === afterTouch) fail("after a finger, a mouse's click on the Bezel Depth track did not move it (the host still took the mouse for a finger)");
// 3. A mouse press on the track's right end, dragged on to the middle: it jumps, then follows.
await mouse('mousePressed', track.x + track.w * 0.9, cy);
await sleep(200);
const jumped = await shot();
for (let i = 1; i <= 8; i++) {
  await send('Input.dispatchMouseEvent', { type: 'mouseMoved', x: track.x + track.w * (0.9 - 0.05 * i), y: cy, button: 'left', buttons: 1, pointerType: 'mouse' });
  await sleep(30);
}
await mouse('mouseReleased', track.x + track.w * 0.5, cy);
await settle();
const dragged = await shot();
if (jumped === afterClick) fail("a mouse's press on the track's right end did not jump the value there");
if (dragged === jumped) fail('a mouse press on the track did not drag on');
clearTimeout(timer);
console.log('PASS: lg::Slider in a browser (lg_web): a finger on the track leaves it; a mouse after it jumps and drags on');
cleanup();
process.exit(0);
