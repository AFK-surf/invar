// Shared harness of the website's browser E2E checks: serve a dist directory, start a headless Chromium, and talk to
// its page over the DevTools protocol (no npm dependencies). Every way out (pass, `fail`, the time limit, an uncaught
// error) kills the browser, closes the server and removes the profile.
import fs from 'node:fs';
import http from 'node:http';
import os from 'node:os';
import path from 'node:path';
import { spawn, spawnSync } from 'node:child_process';

export const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

function executable(p) {
  try { fs.accessSync(p, fs.constants.X_OK); return fs.statSync(p).isFile(); } catch { return false; }
}

export function findChrome() {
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
  '.css': 'text/css', '.woff2': 'font/woff2', '.json': 'application/json', '.png': 'image/png', '.svg': 'image/svg+xml',
  '.webp': 'image/webp', '.avif': 'image/avif' };

// Serves `dist` on 127.0.0.1 and opens a browser page; resolves to the session.
//   name: the check's name (profile directory prefix), chromeArgs: its GPU flags, timeoutMs: the whole run's limit.
export async function openBrowser({ dist, name, chromeArgs = [], timeoutMs = 60000 }) {
  const root = path.resolve(dist);
  const server = http.createServer((req, res) => {
    const rel = decodeURIComponent((req.url || '/').split('?')[0]);
    const file = path.join(root, rel === '/' ? 'index.html' : rel);
    if (!file.startsWith(root) || !fs.existsSync(file) || fs.statSync(file).isDirectory()) { res.writeHead(404); res.end(); return; }
    res.writeHead(200, { 'Content-Type': types[path.extname(file)] || 'application/octet-stream' });
    fs.createReadStream(file).pipe(res);
  });
  await new Promise((r) => server.listen(0, '127.0.0.1', r));
  const origin = `http://127.0.0.1:${server.address().port}`;

  const chrome = findChrome();
  const userDir = fs.mkdtempSync(path.join(os.tmpdir(), `invar-${name}-`));
  const ownGroup = process.platform !== 'win32';
  const child = spawn(chrome, [
    ...(path.basename(chrome).includes('headless') ? [] : ['--headless=new']),
    // Avoid speculative Vulkan pipeline builds at link time. SwiftShader still
    // compiles and links each program and builds the pipelines used for drawing.
    ...(process.platform === 'linux' && chromeArgs.includes('--use-angle=swiftshader')
      ? ['--disable-angle-features=warmUpPipelineCacheAtLink'] : []),
    ...chromeArgs, '--no-first-run', '--no-default-browser-check',
    '--remote-debugging-port=0', `--user-data-dir=${userDir}`, 'about:blank',
  ], { detached: ownGroup, stdio: ['ignore', 'ignore', 'pipe'] });
  let stderr = '';
  child.stderr.on('data', (d) => { stderr += d; });
  let ws = null, timer = null, closed = false;
  const cleanup = () => {
    if (closed) return;
    closed = true;
    clearTimeout(timer);
    try { if (ws) ws.close(); } catch {}
    // Include renderers and GPU workers, even when the browser exited first.
    try {
      if (ownGroup && Number.isInteger(child.pid) && child.pid > 1) process.kill(-child.pid, 'SIGKILL');
      else child.kill('SIGKILL');
    } catch { try { child.kill('SIGKILL'); } catch {} }
    server.close();
    try { fs.rmSync(userDir, { recursive: true, force: true }); } catch {}
  };
  const progress = { phase: 'launch', backendInfo: null, navToFirstFrameMs: null };
  const fail = (msg) => { console.error(`FAIL: ${msg} [${name}] ${JSON.stringify(progress)}`); cleanup(); process.exit(1); };
  child.on('exit', (code, signal) => { if (!closed) fail(`browser exited early (code=${code}, signal=${signal})\n${stderr.slice(-800)}`); });
  child.on('error', (err) => { if (!closed) fail(`browser spawn error: ${err.message}`); });
  timer = setTimeout(() => fail(`timed out\n${stderr.slice(-800)}`), timeoutMs);
  process.on('uncaughtException', (e) => fail(e && e.stack ? e.stack : String(e)));
  process.on('unhandledRejection', (e) => fail(e && e.stack ? e.stack : String(e)));
  // (stopped from outside, as `run_e2e.sh` stops a check still running when another failed: its browser goes too)
  for (const sig of ['SIGTERM', 'SIGINT']) process.on(sig, () => fail(`stopped (${sig})`));

  // (the browser's DevTools port, waited for as long as the whole run may take (the timer above: a browser slow to
  // start on a busy machine is no failure), then its page's socket)
  let port = 0;
  while (!port) {
    const f = path.join(userDir, 'DevToolsActivePort');
    if (fs.existsSync(f)) port = Number(fs.readFileSync(f, 'utf8').split('\n')[0]) || 0;
    if (!port) await sleep(50);
  }
  // (the port is written before the first page is made: on a busy machine, several browsers starting at once, the list
  // can still be empty; asked again till it has one, as long as the run may take)
  let page = null;
  while (!page) {
    const targets = await (await fetch(`http://127.0.0.1:${port}/json/list`)).json();
    page = targets.find((t) => t.type === 'page');
    if (!page) await sleep(50);
  }
  ws = new WebSocket(page.webSocketDebuggerUrl);
  await new Promise((r, j) => { ws.onopen = r; ws.onerror = j; });
  ws.onclose = () => { if (!closed) fail(`DevTools socket closed unexpectedly\n${stderr.slice(-800)}`); };
  let seq = 0;
  const pending = new Map();
  const waiters = new Map();
  const listeners = new Map();
  ws.onmessage = (m) => {
    const msg = JSON.parse(m.data);
    if (msg.id && pending.has(msg.id)) {
      const { r, j } = pending.get(msg.id);
      pending.delete(msg.id);
      if (msg.error) j(new Error(JSON.stringify(msg.error))); else r(msg.result);
    } else if (msg.method) {
      for (const f of listeners.get(msg.method) || []) f(msg.params);
      if (waiters.has(msg.method)) {
        const list = waiters.get(msg.method);
        waiters.delete(msg.method);
        list.forEach((r) => r(msg.params));
      }
    }
  };
  const send = (method, params = {}) => new Promise((r, j) => { const id = ++seq; pending.set(id, { r, j }); ws.send(JSON.stringify({ id, method, params })); });
  // Resolves on the next event of that name (subscribe before the command that causes it).
  const next = (method) => new Promise((r) => { if (!waiters.has(method)) waiters.set(method, []); waiters.get(method).push(r); });
  // Calls `f` on every event of that name from now on.
  const on = (method, f) => { if (!listeners.has(method)) listeners.set(method, []); listeners.get(method).push(f); };
  const evaluate = async (expression) => {
    const r = await send('Runtime.evaluate', { expression, returnByValue: true, awaitPromise: true });
    if (r.exceptionDetails) throw new Error(`${expression}: ${JSON.stringify(r.exceptionDetails)}`);
    return r.result.value;
  };
  // Subscribe before navigating. A previous document may still have a ready canvas.
  async function waitAppSettled(url, timeout) {
    Object.assign(progress, { url, ready: false, phase: 'navigate', backendInfo: null, navToFirstFrameMs: null });
    const committed = next('Page.frameNavigated');
    const { frameId, errorText } = await send('Page.navigate', { url });
    if (errorText) fail(errorText);
    const { frame } = await committed;
    if (frame.parentId || frame.id !== frameId || frame.url !== url) fail('unexpected navigation to ' + frame.url);
    progress.phase = 'first frame';
    const deadline = Date.now() + timeout;
    do {
      const state = await evaluate(`({
        error: window.__bootError,
        backendInfo: window.__mbhost?.backendInfo() ?? null,
        navToFirstFrameMs: window.__perf?.navToFirstFrameMs ?? null,
        ready: window.__invarReady === true && !!window.__mbhost &&
          !window.__mbhost.isShaderWaiting() && document.getElementById('c')?.width > 0
      })`);
      Object.assign(progress, state);
      if (state.error) fail('app boot failed: ' + state.error);
      if (state.ready) {
        progress.phase = 'present';
        await evaluate('new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve)))');
        progress.phase = 'settled';
        console.log(`[${name}] ${JSON.stringify(progress)}`);
        return state;
      }
      await sleep(100);
    } while (Date.now() < deadline);
    fail('app did not reach first frame (window.__invarReady / shader wait)');
  }
  const pass = (msg) => { console.log(`PASS: ${msg}`); cleanup(); process.exit(0); };
  return { origin, send, next, on, evaluate, fail, pass, cleanup, waitAppSettled, progress };
}
