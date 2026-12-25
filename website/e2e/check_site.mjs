#!/usr/bin/env node
// Browser E2E of the built site (`website/src/main.pion`'s dist):
//   1. the Invar app starts (`__invarReady`, no boot error) and draws a first frame neither blank nor an error, asking
//      for none of the products' pictures on its first screen (1440 x 900, then 375 x 812);
//   2. the bar's language switch answers a click, and a click on a look turns the wall; scrolled to the products, the
//      Chinese pictures are asked for;
//   3. with reduced motion the page is whole at once, and stands still;
//   4. a runtime module that does not load fails into the page (its error shown, a Reload), not a stuck bar;
//   5. a browser without WebAssembly says so (its error shown, a Reload), not a stuck bar.
// The steps can be split into processes that share nothing but the dist: `desktop` (1-2), `phone` (the phone's first
// screen, 3) and `failures` (4-5); `all` (default): one browser runs every step in sequence.
//   node website/e2e/check_site.mjs <dist dir> [desktop|phone|failures|all]
import fs from 'node:fs';
import path from 'node:path';
import zlib from 'node:zlib';
import { openBrowser, sleep } from './cdp.mjs';

const VALID_PARTS = ['desktop', 'phone', 'failures', 'all'];
const dist = process.argv[2] ? path.resolve(process.argv[2]) : '';
if (!dist || !fs.existsSync(path.join(dist, 'index.html'))) {
  console.error(`usage: node website/e2e/check_site.mjs <site dist> [${VALID_PARTS.join('|')}]`);
  process.exit(2);
}
const part = process.argv[3] || 'all';
if (!VALID_PARTS.includes(part)) {
  console.error(`usage: node website/e2e/check_site.mjs <site dist> [${VALID_PARTS.join('|')}] (not ${part})`);
  process.exit(2);
}
// (each step's time since the start, in the log: what a slow run spent where)
const T0 = Date.now();
const mark = (what) => console.log(`[site${part === 'all' ? '' : `-${part}`} +${((Date.now() - T0) / 1000).toFixed(1)}s] ${what}`);
const { origin, send, next, on, evaluate, fail, pass, waitAppSettled, progress } = await openBrowser({
  dist, name: part === 'all' ? 'site' : `site-${part}`, timeoutMs: Number(process.env.CHECK_SITE_TIMEOUT_MS || 110000),
  chromeArgs: ['--use-gl=angle', ...(process.platform === 'darwin' ? ['--use-angle=metal'] : ['--use-angle=swiftshader', '--enable-unsafe-swiftshader']),
    '--enable-webgl', '--ignore-gpu-blocklist'],
});

// The products' pictures: never asked for by a page that has not scrolled.
const PRODUCTS = ['pinshot-markup', 'screenreplay-', 'kitebar-', 'mujica-daw', 'kozo-editor', 'prismvr-', 'droppass-agents', 'glance-popup'];
// Every request the page sends, as it sends it (not only those that finished), since the last load.
let asked = [];
on('Network.requestWillBeSent', (p) => {
  const file = p.request.url.split('/').pop();
  asked.push(file);
  if (PRODUCTS.some(b => file.startsWith(b))) progress.media?.push(file);
});
const askedFor = (pre) => asked.some((r) => r.startsWith(pre));
// Requests refused (step 4).
let refuse = null;
on('Fetch.requestPaused', (p) => {
  const name = p.request.url.split('/').pop();
  if (refuse && refuse.test(name)) send('Fetch.failRequest', { requestId: p.requestId, errorReason: 'ConnectionRefused' });
  else send('Fetch.continueRequest', { requestId: p.requestId });
});

// How many distinct byte triples a screenshot's sampled rows hold (PNG filters left in: a blank or one-colour frame
// still has a handful; a drawn page, hundreds).
function colours(png) {
  const b = Buffer.from(png, 'base64');
  let o = 8, w = 0, h = 0, bpp = 4, idat = [];
  while (o < b.length) {
    const len = b.readUInt32BE(o), type = b.toString('ascii', o + 4, o + 8);
    if (type === 'IHDR') { w = b.readUInt32BE(o + 8); h = b.readUInt32BE(o + 12); bpp = b[o + 17] === 2 ? 3 : 4; }
    if (type === 'IDAT') idat.push(b.subarray(o + 8, o + 8 + len));
    o += 12 + len;
  }
  const raw = zlib.inflateSync(Buffer.concat(idat));
  const seen = new Set();
  const stride = w * bpp + 1;
  for (let y = 0; y < h; y += 7) for (let x = 0; x < w; x += 5) {
    const i = y * stride + 1 + x * bpp;
    seen.add((raw[i] << 16) | (raw[i + 1] << 8) | raw[i + 2]);
  }
  return seen.size;
}

const size = (w, h, mobile) => send('Emulation.setDeviceMetricsOverride', { width: w, height: h, deviceScaleFactor: 1, mobile });
// (the page before let go first: about:blank, so that its `__invarReady` is never read for the new one's, its WebGL2
// context and players gone before the next starts, and the new one's navigation committed before it is read)
async function leave() {
  const committed = next('Page.frameNavigated');
  const { frameId } = await send('Page.navigate', { url: 'about:blank' });
  const { frame } = await committed;
  if (frame.parentId || frame.id !== frameId || frame.url !== 'about:blank') fail('expected the main frame to commit about:blank');
}
async function start(query = '') {
  await leave();
  asked = [];
  progress.media = [];
  progress.wheelY = 0;
  return waitAppSettled(`${origin}/index.html${query}`, 40000);
}
async function firstScreen(w, h, mobile) {
  await size(w, h, mobile);
  const { backendInfo, navToFirstFrameMs } = await start();
  // A desktop URL without an override requests WebGPU. Software adapters may fall back.
  if (!mobile && (backendInfo.requested !== 'webgpu' ||
      !(backendInfo.backend === 'webgpu' ? backendInfo.fallbackReason === null :
        backendInfo.backend === 'webgl2' && backendInfo.fallbackReason?.startsWith('wgpu-')) ||
      !Number.isFinite(navToFirstFrameMs) || navToFirstFrameMs <= 0 || navToFirstFrameMs > 40000)) {
    fail('invalid default desktop backend or first frame time');
  }
  // (the title and the wall come in: looked at again until they have, for at most 6 s)
  let n = 0;
  await until(async () => (n = colours(await shoot())) >= 40, 6000);
  if (n < 40) fail(`${w}x${h}: the first frame is blank or flat (${n} colours)`);
  const early = asked.filter((r) => PRODUCTS.some((b) => r.startsWith(b)));
  if (early.length) fail(`${w}x${h}: the first screen asked for the products' pictures: ${early.join(', ')}`);
  return { colours: n, perf: await evaluate('window.__perf') };
}
const shoot = async () => (await send('Page.captureScreenshot', { format: 'png' })).data;
// The page as it is once two pictures of it in a row are the same.
async function atRest(what) {
  let last = await shoot();
  if (!await until(async () => { const now = await shoot(), same = now === last; last = now; return same; }, 15000)) fail(`${what}: the page never comes to rest`);
  return last;
}
const click = async (x, y) => {
  await send('Input.dispatchMouseEvent', { type: 'mouseMoved', x, y });
  await send('Input.dispatchMouseEvent', { type: 'mousePressed', x, y, button: 'left', clickCount: 1 });
  await sleep(60);
  await send('Input.dispatchMouseEvent', { type: 'mouseReleased', x, y, button: 'left', clickCount: 1 });
};
const wheel = async (n, dy = 400) => {
  // Keep the input cadence independent of software rendering. Wait for all
  // acknowledgements before inspecting the page or starting the next gesture.
  await Promise.all(Array.from({ length: n }, async (_, i) => {
    if (i) await sleep(i * 80);
    await send('Input.dispatchMouseEvent', { type: 'mouseWheel', x: 720, y: 600, deltaX: 0, deltaY: dy });
    progress.wheelY += dy;
  }));
  await sleep(80);
};
const until = async (cond, ms = 12000) => { for (let t = 0; t < ms; t += 150) { if (await cond()) return true; await sleep(150); } return false; };

await send('Page.enable');
await send('Runtime.enable');
await send('Page.addScriptToEvaluateOnNewDocument', {
  source: 'window.__fatal = 0; addEventListener("invar:fatal", () => { window.__fatal = 1 });',
});
await send('Network.enable');
// (each load from the server: what a step refuses is never served from a cache)
await send('Network.setCacheDisabled', { cacheDisabled: true });
await send('Fetch.enable', { patterns: [{ urlPattern: '*.mjs' }] });

// 1-2. desktop: first screen, the language, a look, the products near
async function desktopPart() {
  const desk = await firstScreen(1440, 900, false);
  mark('1. the desktop\'s first screen');
  const english = await atRest('the first screen');
  await click(1375, 40); // "中文", the last of the bar's links at 1440 wide (site_test pins it)
  if (await atRest('the language') === english) fail('a click on the language switch changed nothing');
  const before = await atRest('the language');
  await click(120, 700); // "Midnight", the fourth look at 1440 x 900 (site_test pins it)
  if (await atRest('a look') === before) fail('a click on a look changed nothing');
  mark('2. the language and a look');
  await wheel(4);
  if (!await until(async () => askedFor('pinshot-markup-zh'), 30000)) fail('in Chinese the products did not ask for the Chinese picture (pinshot-markup-zh)');
  if (askedFor('pinshot-markup-en')) fail('in Chinese the products asked for the English picture');
  if (await evaluate('window.__fatal')) fail('invar:fatal on the desktop page');
  mark('1-2. desktop');
  return `first frame ${desk.perf.navToFirstFrameMs} ms (1440x900, ${desk.colours} colours), no picture before scrolling, the Chinese one in Chinese`;
}

// 3. reduced motion: whole at once, and still
async function reducedMotionCheck() {
  await send('Emulation.setEmulatedMedia', { features: [{ name: 'prefers-reduced-motion', value: 'reduce' }] });
  await size(1440, 900, false);
  await start('?reduced=1');
  progress.phase = 'reduced motion';
  const first = await shoot();
  if (colours(first) < 40) fail('with reduced motion the first screen is not whole at once');
  await sleep(600);
  if (await shoot() !== first) fail('with reduced motion the first screen still moves');
  mark('3. reduced motion');
  await leave();
  await send('Emulation.setEmulatedMedia', { features: [] });
  return 'whole and still under reduced motion';
}

// 4-5. the two ways the start fails
async function loadFailuresCheck() {
  // 4. a runtime module that does not load: its error and a Reload, not a stuck bar
  refuse = /^pion_host_bridge\.[0-9a-f]{8}\.mjs$/;
  await leave();
  asked = [];
  progress.phase = 'broken';
  await send('Page.navigate', { url: `${origin}/index.html?broken=1` });
  const shown = await until(() => evaluate(`(() => { const b = document.getElementById("boot"), e = document.getElementById("boot-e"), r = b && b.querySelector("button");
  return !!(b && b.classList.contains("err") && e && e.textContent.trim().length > 10 && r && getComputedStyle(r).display !== "none"); })()`), 10000);
  if (!shown) fail('a runtime module that did not load left no error and no Reload on the page');
  refuse = null;

  mark('4. a module that does not load');

  // 5. no WebAssembly in the browser: said, with a Reload, not a stuck bar
  const noWasm = await send('Page.addScriptToEvaluateOnNewDocument', { source: 'try { Object.defineProperty(window, "WebAssembly", { value: undefined, configurable: true }) } catch (e) {}' });
  await leave();
  asked = [];
  progress.phase = 'nowasm';
  await send('Page.navigate', { url: `${origin}/index.html?nowasm=1` });
  const shownNoWasm = await until(() => evaluate(`(() => { const b = document.getElementById("boot"), e = document.getElementById("boot-e"), r = b && b.querySelector("button");
  return !!(b && b.classList.contains("err") && e && /WebAssembly/.test(e.textContent) && r && getComputedStyle(r).display !== "none"); })()`), 10000);
  await send('Page.removeScriptToEvaluateOnNewDocument', { identifier: noWasm.identifier });
  if (!shownNoWasm) fail('a browser without WebAssembly left no error and no Reload on the page');
  mark('5. no WebAssembly');
  return 'a failed module and a browser without WebAssembly shown with a Reload';
}

// the phone's first screen (a clean load)
async function phoneScreen() {
  const phone = await firstScreen(375, 812, true);
  if (await evaluate('window.__fatal')) fail('invar:fatal on the phone page');
  mark('1. the phone\'s first screen');
  return `first frame ${phone.perf.navToFirstFrameMs} ms (375x812)`;
}

const said = [];
if (part === 'all' || part === 'desktop') said.push(await desktopPart());
if (part === 'all' || part === 'phone') said.push(await phoneScreen(), await reducedMotionCheck());
if (part === 'all' || part === 'failures') said.push(await loadFailuresCheck());
pass(`site in a browser${part === 'all' ? '' : ` (part ${part})`}: ${said.join('; ')}`);
