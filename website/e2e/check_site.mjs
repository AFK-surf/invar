#!/usr/bin/env node
// Browser E2E of the built site (`website/src/main.pion`'s dist):
//   1. the Invar app starts (`__invarReady`, no boot error) and draws a first frame neither blank nor an error, asking
//      for none of the bento's pictures or clips on its first screen (1440 x 900, then 375 x 812);
//   2. the bar's language switch answers a click: scrolled to the bento, the Chinese pictures are asked for, pictures and
//      a clip come as it nears, the clip plays in its card, and one that fails mid-play gives its place back to its poster;
//   3. a clip's player is let go with its card: while the clips' bytes are held back, the window resized across both
//      breakpoints (the bento made again each time) keeps no more <video> than the cards showing;
//   4. with reduced motion the bento shows its posters and asks for no clip at all;
//   5. a runtime module that does not load fails into the page (its error shown, a Reload), not a stuck bar;
//   6. a browser without WebAssembly says so (its error shown, a Reload), not a stuck bar.
// The steps can be split into independent processes that share nothing but the dist:
//   - 2-way: `a` (desktop/language + phone) and `b` (shader wait + players/failures + reduced motion);
//   - 3-way: desktop (language + reduced motion), lifecycle (shader wait + players/failures), phone;
//   - balanced 3-way: hero_open (shader wait + desktop/language on one load), players (players/failures), phone_rm (phone + reduced motion);
//     (`hero` and `opening` remain available for targeted runs);
//   - 4-way: `p1` (desktop/language), `p2` (shader wait + phone), `p3` (players + load failures), and `p4` (reduced motion);
//   - `all` (default): one browser runs every step in sequence.
//   node website/e2e/check_site.mjs <dist dir> [a|b|desktop|lifecycle|phone|hero|opening|players|hero_open|phone_rm|p1|p2|p3|p4|all]
import fs from 'node:fs';
import path from 'node:path';
import zlib from 'node:zlib';
import { openBrowser, sleep } from './cdp.mjs';

const VALID_PARTS = ['a', 'b', 'desktop', 'lifecycle', 'phone', 'hero', 'opening', 'players', 'hero_open', 'phone_rm', 'p1', 'p2', 'p3', 'p4', 'all'];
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
const defaultTimeoutMs = ['a', 'b', 'desktop', 'lifecycle', 'hero', 'opening', 'players', 'hero_open', 'phone_rm', 'all'].includes(part) ? 110000 : 75000;
const { origin, send, next, on, evaluate, fail, pass, waitAppSettled, progress } = await openBrowser({
  dist, name: part === 'all' ? 'site' : `site-${part}`, timeoutMs: Number(process.env.CHECK_SITE_TIMEOUT_MS || defaultTimeoutMs),
  chromeArgs: ['--use-gl=angle', ...(process.platform === 'darwin' ? ['--use-angle=metal'] : ['--use-angle=swiftshader', '--enable-unsafe-swiftshader']),
    '--enable-webgl', '--ignore-gpu-blocklist', '--autoplay-policy=no-user-gesture-required'],
});

// The bento's media (each but the hero's frames): never asked for by a page that has not scrolled.
const BENTO = ['invar-arc-light', 'invar-shadcn-light', 'pinshot-markup', 'screenreplay-', 'kitebar-', 'mujica-daw', 'kozo-editor', 'prismvr-', 'droppass-agents', 'glance-popup'];
// Every request the page sends, as it sends it (not only those that finished), since the last load.
let asked = [];
on('Network.requestWillBeSent', (p) => {
  const file = p.request.url.split('/').pop();
  asked.push(file);
  if (BENTO.some(b => file.startsWith(b)) || file.endsWith('.mp4')) progress.media?.push(file);
});
const askedFor = (pre) => asked.some((r) => r.startsWith(pre));
// Requests held back by `Fetch` (step 3) or refused (step 5).
let hold = null, refuse = null;
const held = [];
on('Fetch.requestPaused', (p) => {
  const name = p.request.url.split('/').pop();
  if (refuse && refuse.test(name)) send('Fetch.failRequest', { requestId: p.requestId, errorReason: 'ConnectionRefused' });
  else if (hold && hold.test(name)) held.push(p.requestId);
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

// The share of a screenshot's hero round the glass drop (its middle band, where the field's cool glow and the drop are)
// that is lit, not the bare ground: the field's shader and the drop drawn, not a black canvas.
function stageLit(png) {
  const b = Buffer.from(png, 'base64');
  let o = 8, w = 0, h = 0, bpp = 4, idat = [];
  while (o < b.length) {
    const len = b.readUInt32BE(o), type = b.toString('ascii', o + 4, o + 8);
    if (type === 'IHDR') { w = b.readUInt32BE(o + 8); h = b.readUInt32BE(o + 12); bpp = b[o + 17] === 2 ? 3 : 4; }
    if (type === 'IDAT') idat.push(b.subarray(o + 8, o + 8 + len));
    o += 12 + len;
  }
  const raw = zlib.inflateSync(Buffer.concat(idat));
  const stride = w * bpp + 1;
  // (rows unfiltered as PNG stores them: the sub and up filters undone along the way)
  const rows = [];
  let prev = Buffer.alloc(w * bpp);
  for (let y = 0; y < h; y++) {
    const f = raw[y * stride], row = Buffer.from(raw.subarray(y * stride + 1, (y + 1) * stride));
    for (let i = 0; i < row.length; i++) {
      const a = i >= bpp ? row[i - bpp] : 0, up = prev[i], c = i >= bpp ? prev[i - bpp] : 0;
      if (f === 1) row[i] = (row[i] + a) & 255;
      else if (f === 2) row[i] = (row[i] + up) & 255;
      else if (f === 3) row[i] = (row[i] + ((a + up) >> 1)) & 255;
      else if (f === 4) { const p = a + up - c, pa = Math.abs(p - a), pb = Math.abs(p - up), pc = Math.abs(p - c); row[i] = (row[i] + (pa <= pb && pa <= pc ? a : pb <= pc ? up : c)) & 255; }
    }
    rows.push(row);
    prev = row;
  }
  let lit = 0, all = 0;
  for (let y = Math.floor(h * 0.2); y < h * 0.55; y += 7) for (let x = Math.floor(w * 0.42); x < w * 0.62; x += 5) {
    const i = x * bpp, r = rows[y];
    all++;
    if (Math.max(r[i], r[i + 1], r[i + 2]) >= 24) lit++;
  }
  return all ? lit / all : 0;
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
  delete progress.openingTrace;
  return waitAppSettled(`${origin}/index.html${query}`, 40000);
}
function checkEarlyMedia(w, h) {
  const early = asked.filter((r) => BENTO.some((b) => r.startsWith(b)) || r.endsWith('.mp4'));
  if (early.length) fail(`${w}x${h}: the first screen asked for the bento's media: ${early.join(', ')}`);
}
async function firstScreen(w, h, mobile, settled = null, settledAt = null) {
  if (!settled) await size(w, h, mobile);
  const { backendInfo, navToFirstFrameMs } = settled ?? await start();
  // A desktop URL without an override requests WebGPU. Software adapters may fall back.
  if (!mobile && (backendInfo.requested !== 'webgpu' ||
      !(backendInfo.backend === 'webgpu' ? backendInfo.fallbackReason === null :
        backendInfo.backend === 'webgl2' && backendInfo.fallbackReason?.startsWith('wgpu-')) ||
      !Number.isFinite(navToFirstFrameMs) || navToFirstFrameMs <= 0 || navToFirstFrameMs > 40000)) {
    fail('invalid default desktop backend or first frame time');
  }
  // (waitAppSettled already waited two rAFs past shader readiness; poll immediately every 150 ms up to 6 s
  // until the scene fades in and meets the exact colour and lit-band thresholds, the bars themselves never lowered)
  const t0 = settledAt ?? Date.now();
  let shot, n, share;
  for (;;) {
    shot = (await send('Page.captureScreenshot', { format: 'png' })).data;
    n = colours(shot);
    // (the field's glow and the drop drawn: a good part of the band round it lit, not the bare ground)
    share = mobile ? 1 : stageLit(shot);
    if ((n >= 40 && share >= 0.25) || Date.now() - t0 >= 6000) break;
    await sleep(150);
  }
  if (n < 40) fail(`${w}x${h}: the first frame is blank or flat (${n} colours)`);
  if (share < 0.25) fail(`${w}x${h}: the hero's field and drop are not drawn (${(share * 100).toFixed(0)}% of the band round them lit)`);
  checkEarlyMedia(w, h);
  return { shot, colours: n, perf: await evaluate('window.__perf') };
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
// (each load from the server: what the steps hold back or refuse is never served from a cache)
await send('Network.setCacheDisabled', { cacheDisabled: true });
await send('Fetch.enable', { patterns: [{ urlPattern: '*.mp4' }, { urlPattern: '*.mjs' }] });

// 1-2. desktop: first screen, the language, the bento near
async function desktopAndLanguage(settled = null, preDesk = null) {
  const desk = preDesk ?? await firstScreen(1440, 900, false, settled);
  if (preDesk) checkEarlyMedia(1440, 900);
  else mark('1. the desktop\'s first screen');
  await click(1190, 30); // "中文": its button's middle at 1440 wide, in the language island 8 points left of GitHub (site_test pins it)
  let zhChanged = false;
  for (let t = 0; t < 3000; t += 150) {
    await sleep(150);
    const zh = (await send('Page.captureScreenshot', { format: 'png' })).data;
    if (zh !== desk.shot) { zhChanged = true; break; }
  }
  if (!zhChanged) fail('a click on the language switch changed nothing');
  // (the wall is under the hero and the two dark parts: scrolled down till its pictures are asked for)
  await wheel(7);
  // (the playing player kept as it is seen playing: a soft decoder can pause it at a buffer or loop edge a round trip
  // later, so it is not looked for again)
  let played = await until(() => evaluate('(() => { const v = [...document.querySelectorAll("video")].find((v) => !v.paused && v.currentTime > 0); if (v) { window.__broken = v; return true; } return false })()'), 30000);
  if (!askedFor('invar-arc-light')) fail('the bento\'s pictures were not asked for as it came near');
  if (!asked.some((r) => r.endsWith('.mp4'))) fail('no clip was fetched as the bento came near');
  if (!played) fail('no clip played in its card');
  mark('2. a clip played near');
  // a player that fails mid-play (a decode error): its hole taken down, the poster under it showing again
  if (played) {
    await evaluate('(() => { window.__broken.dispatchEvent(new Event("error")); return true })()');
    if (!await until(() => evaluate('(() => { const c = window.__broken.parentElement; return getComputedStyle(c).display === "none" })()'), 10000)) fail('a clip that failed mid-play left its hole on the page');
  }
  await wheel(3);
  if (!await until(async () => askedFor('pinshot-markup-zh'), 30000)) fail('in Chinese the bento did not ask for its Chinese picture (pinshot-markup-zh)');
  if (askedFor('pinshot-markup-en')) fail('in Chinese the bento asked for its English picture');
  if (await evaluate('window.__fatal')) fail('invar:fatal on the desktop page');
  mark('1-2. desktop, the language, the bento near');
  return `first frame ${desk.perf.navToFirstFrameMs} ms (1440x900, ${desk.colours} colours), 0 bento media before scrolling, Chinese pictures in Chinese, a playing clip once near, the hero's field and drop lit`;
}

// 3. players let go with their cards
async function playersCheck() {
  // (the desktop's size, as part a leaves it when one browser runs both; solid glass avoids expensive software-GPU
  // backdrop blur across the 6 breakpoint remakes without changing <video> lifecycle or layout breakpoints)
  await send('Emulation.setEmulatedMedia', { features: [{ name: 'prefers-reduced-transparency', value: 'reduce' }] });
  await size(1440, 900, false);

  // 3. players let go with their cards: the clips' bytes held back, the bento made again at three widths, twice
  hold = /\.mp4$/;
  await start('?at=apps');
  progress.phase = 'held clips';
  if (!await until(async () => held.length > 0, 30000)) fail('no clip request was held back: the players were never made');
  const before = await evaluate('document.querySelectorAll("video").length');
  if (before < 1) fail('no player was made for the clips held back');
  for (let round = 0; round < 2; round++) {
    for (const [w, mobile] of [[800, false], [400, true], [1440, false]]) {
      await size(w, 900, mobile);
      await evaluate('new Promise(r => requestAnimationFrame(() => requestAnimationFrame(r)))');
    }
  }
  // (the last remake's frames may come slowly on a software GPU: its count waited for, not read at once)
  const count = () => evaluate('document.querySelectorAll("video").length');
  await until(async () => { const n = await count(); return n >= 1 && n <= 2; }, 15000);
  const videos = await count();
  if (videos < 1 || videos > 2) fail(`players outlived their cards (or none was left): ${videos} <video> after the bento was made again 6 times (2 cards show clips; ${before} before)`);
  hold = null;
  for (const id of held.splice(0)) await send('Fetch.continueRequest', { requestId: id }).catch(() => {});
  await send('Emulation.setEmulatedMedia', { features: [] });

  mark('3. players let go with their cards');
  return videos;
}

// 4. reduced motion: posters, no clip
async function reducedMotionCheck() {
  await send('Emulation.setEmulatedMedia', { features: [
    { name: 'prefers-reduced-motion', value: 'reduce' }, { name: 'prefers-reduced-transparency', value: 'reduce' }] });
  await size(1440, 900, false);
  await start('?at=apps&reduced=1');
  progress.phase = 'first poster';
  // (a slow software GPU makes the page's parts a frame at a time: the bento's first row waited for, then its second
  // scrolled in and waited for, however long that takes)
  if (!await until(async () => askedFor('screenreplay-clips-en'), 30000)) fail('with reduced motion the ScreenReplay poster was not shown');
  mark('first poster requested');
  progress.phase = 'second poster';
  await wheel(2, 300);
  if (!await until(async () => askedFor('kitebar-poster'), 30000)) fail('with reduced motion the Kitebar poster was not shown');
  await sleep(800);
  if (asked.some((r) => r.endsWith('.mp4'))) fail(`with reduced motion a clip was fetched: ${asked.filter((r) => r.endsWith('.mp4')).join(', ')}`);
  mark('4. reduced motion ' + JSON.stringify({ wheelY: progress.wheelY, media: progress.media }));
  // Restoring motion on the wall would start video requests if a later step runs in the same browser (`all`/`b`).
  await leave();
  await send('Emulation.setEmulatedMedia', { features: [] });
  return 'posters and no clip under reduced motion';
}

// 5-6. the two ways the start fails
async function loadFailuresCheck() {
  // 5. a runtime module that does not load: its error and a Reload, not a stuck bar
  refuse = /^pion_host_bridge\.[0-9a-f]{8}\.mjs$/;
  await leave();
  asked = [];
  progress.phase = 'broken';
  await send('Page.navigate', { url: `${origin}/index.html?broken=1` });
  const shown = await until(() => evaluate(`(() => { const b = document.getElementById("boot"), e = document.getElementById("boot-e"), r = b && b.querySelector("button");
  return !!(b && b.classList.contains("err") && e && e.textContent.trim().length > 10 && r && getComputedStyle(r).display !== "none"); })()`), 10000);
  if (!shown) fail('a runtime module that did not load left no error and no Reload on the page');
  refuse = null;

  mark('5. a module that does not load');

  // 6. no WebAssembly in the browser: said, with a Reload, not a stuck bar
  const noWasm = await send('Page.addScriptToEvaluateOnNewDocument', { source: 'try { Object.defineProperty(window, "WebAssembly", { value: undefined, configurable: true }) } catch (e) {}' });
  await leave();
  asked = [];
  progress.phase = 'nowasm';
  await send('Page.navigate', { url: `${origin}/index.html?nowasm=1` });
  const shownNoWasm = await until(() => evaluate(`(() => { const b = document.getElementById("boot"), e = document.getElementById("boot-e"), r = b && b.querySelector("button");
  return !!(b && b.classList.contains("err") && e && /WebAssembly/.test(e.textContent) && r && getComputedStyle(r).display !== "none"); })()`), 10000);
  await send('Page.removeScriptToEvaluateOnNewDocument', { identifier: noWasm.identifier });
  if (!shownNoWasm) fail('a browser without WebAssembly left no error and no Reload on the page');
  mark('6. no WebAssembly');
}

// 3, 5-6. the players and the two ways the start fails
async function playersAndLoadFailures() {
  const videos = await playersCheck();
  await loadFailuresCheck();
  return `${videos} <video> after 6 remakes, a failed module and a browser without WebAssembly shown with a Reload`;
}

// the phone's first screen (a clean load)
async function phoneScreen() {
  const phone = await firstScreen(375, 812, true);
  if (await evaluate('window.__fatal')) fail('invar:fatal on the phone page');
  mark('7. the phone\'s first screen');
  return `first frame ${phone.perf.navToFirstFrameMs} ms (375x812)`;
}

// Hold the first nonzero drop while the host compiles another shader. Like the
// host, retain only the latest submission and replay it without a Wasm frame.
// The drop must not go on meanwhile: each held frame draws the same box. Only its middle may come to rest, once: first
// drawn on its way, it stands between two pixels, and held, a circle as big as before is set in the middle of the pixels
// nearest its sides (packages/ui/src/edge_set.pion).
async function openingAfterShaderWait(query = '?lang=en', onSettled = null) {
  await size(1440, 900, false);
  function install() {
    Object.defineProperty(window, '__mbhost', { configurable: true, set(H) {
      Object.defineProperty(window, '__mbhost', { configurable: true, writable: true, value: H });
      const present = H.present, waiting = H.isShaderWaiting, post = H.post;
      const trace = window.openingTrace = { frames: 0, visibility: [], deferred: 0, drift: 0 };
      let cached, held;
      H.isShaderWaiting = () => !!cached || waiting();
      H.post = (channel, value, bytes) => {
        if (channel === 'site:visible') {
          trace.visibility.push({ visible: JSON.parse(value), during: !!cached, after: !!trace.elapsed });
        }
        return post(channel, value, bytes);
      };
      H.present = (buf, n, ...ground) => {
        let width = 0, edges = [];
        for (let i = 0; i < n * 64; i += 64) {
          if (buf[i + 5] === 6 && Math.abs(buf[i] + buf[i + 2] / 2 - 720) < 2 &&
              Math.abs(buf[i + 1] + buf[i + 3] / 2 - 300) < 5) {
            width = buf[i + 2];
            edges = [buf[i], buf[i + 1], buf[i] + buf[i + 2], buf[i + 1] + buf[i + 3]];
          }
        }
        trace.frames++;
        if (width > 0) trace.firstSeenWidth ??= width;
        if (!trace.start && width > 0 && width < 168) {
          trace.start = performance.now();
          trace.first = width;
          held = edges;
          setTimeout(() => {
            trace.elapsed = performance.now() - trace.start;
            trace.replay = trace.latest;
            present(...cached);
            cached = null;
          }, 1300);
        }
        if (trace.start && !trace.elapsed) {
          if (edges.length !== held.length || edges.some((v, i) => v !== held[i])) {
            if (trace.rest) trace.drift++;
            else trace.rest = edges;
            held = edges;
          }
          trace.latest = width;
          trace.deferred++;
          cached = [buf.slice(), n, ...ground];
          return 'deferred';
        }
        const result = present(buf, n, ...ground);
        if (trace.elapsed && result === 'presented') {
          if (width > trace.replay && width < 168) trace.middle ??= width;
          trace.last = width;
          if (width === 168) trace.whole = edges;
        }
        return result;
      };
    } });
  }
  const hook = await send('Page.addScriptToEvaluateOnNewDocument', { source: '(' + install + ')()' });
  const settled = await start(query);
  const settledAt = Date.now();
  await send('Page.removeScriptToEvaluateOnNewDocument', { identifier: hook.identifier });
  // Cold shader compilation, the simulated wait and the spring each get a fresh deadline.
  const checkTrace = async () => {
    const readTrace = async () => {
      progress.openingTrace = await evaluate('window.openingTrace');
      return progress.openingTrace;
    };
    let t = await readTrace();
    const waitFor = async (match, message) => {
      // Keep a matching snapshot: the next CDP read can see the drop bounce away from 168.
      if (t && match(t)) return;
      if (!await until(async () => {
        t = await readTrace();
        return t && match(t);
      }, 20000)) fail(message + ': ' + JSON.stringify(t));
    };
    await waitFor(v => v.start !== undefined, 'first drop never entered shader defer');
    await waitFor(v => v.elapsed !== undefined, 'deferred drop was not replayed after the simulated shader wait');
    await waitFor(v => v.middle !== undefined, 'no intermediate drop after shader replay');
    await waitFor(v => v.last === 168, 'drop did not reach its final width');
    // (first drawn on its way it is as big as it is laid out, at one device pixel a point: size(). Across, its middle is
    // the page's, so where it rests is known. Down, its middle is where the words leave it, between pixels: held and
    // whole it is as big as laid out, each middle set by half a pixel at most)
    const half = t.first / 2, near = (v) => Math.floor(v + 0.5), same = (a, b) => Math.abs(a - b) < 1e-3;
    const rests = ([left, top, right, bottom]) => {
      const middle = (near(720 - half) + near(720 + half)) / 2, down = (top + bottom) / 2;
      const near2 = (v) => same(v * 2, Math.round(v * 2));
      return same(left, middle - half) && same(right, middle + half) && same(bottom - top, 2 * half) &&
        near2(down) && Math.abs(down - (t.whole[1] + t.whole[3]) / 2) < 1;
    };
    const rested = !t.rest || (t.rest.length === 4 && rests(t.rest));
    const paused = t.visibility.filter(v => v.during);
    const resumed = t.visibility.find(v => v.after);
    const duplicate = t.visibility.some((v, i) => i && v.visible === t.visibility[i - 1].visible);
    if (!(t.deferred && !t.drift && rested && t.replay === t.latest && t.middle > t.replay && t.middle < 168 && t.last === 168 &&
          paused.length === 1 && !paused[0].visible && resumed?.visible && !duplicate)) {
      fail('drop skipped its shader wait: ' + JSON.stringify(t));
    }
    mark('drop resumed after shader wait ' + JSON.stringify(t));
  };
  if (onSettled) {
    const [, side] = await Promise.all([checkTrace(), onSettled(settled, settledAt)]);
    return side;
  }
  await checkTrace();
  return settled;
}

const said = [];
if (part === 'all' || part === 'lifecycle' || part === 'opening' || part === 'b' || part === 'p2') await openingAfterShaderWait();
if (part === 'hero_open') {
  // Start the 6s first-screen check immediately when start('') settles, in parallel with the trace waits.
  const desk = await openingAfterShaderWait('', async (settled, settledAt) => {
    const d = await firstScreen(1440, 900, false, settled, settledAt);
    mark('1. the desktop\'s first screen');
    return d;
  });
  said.push(await desktopAndLanguage(null, desk));
} else if (part === 'all' || part === 'desktop' || part === 'hero' || part === 'a' || part === 'p1') {
  said.push(await desktopAndLanguage());
}
if (part === 'all' || part === 'phone' || part === 'opening' || part === 'phone_rm' || part === 'a' || part === 'p2') said.push(await phoneScreen());
if (part === 'all' || part === 'lifecycle' || part === 'players' || part === 'b' || part === 'p3') said.push(await playersAndLoadFailures());
if (part === 'all' || part === 'desktop' || part === 'opening' || part === 'phone_rm' || part === 'b' || part === 'p4') said.push(await reducedMotionCheck());
pass(`site in a browser${part === 'all' ? '' : ` (part ${part})`}: ${said.join('; ')}`);
