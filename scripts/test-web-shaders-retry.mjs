#!/usr/bin/env node
// Regression test for scripts/check-web-shaders.mjs's browser retry, against a fake browser (CHROME_BIN):
// 1. A browser whose network service crashes before it asks for the page is stopped at once (not after the whole
//    budget) and launched again; the second launch's passing report passes the gate, before the startup watchdog.
// 2. A browser killed by a signal before it answers is launched again at once.
// 3. A browser that never asks for the page is stopped at the startup watchdog and launched again.
// 4. A failing report (`ok: false`, a real shader/draw/host fault) is never retried: one launch, exit 1.
// 5. A browser that loaded the page but never answered is not retried either: one launch, exit 1.
// 6. Both launches draw on one budget: a silent launch then a hung one fail within it, not within twice it.
// 7. The browser is launched with the container-safe startup flags.
// 8. Once a signal starts closing, late /compact-check, /liquid-check and /host-check requests get 503 or a closed server,
//    never a new browser, and the gate still exits at once.
import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import fs from 'node:fs';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import { test } from 'node:test';
import { createContextLossTracker, probeGpuReadbackAlive } from './check-web-shaders.mjs';

const CHECK = path.resolve(import.meta.dirname, 'check-web-shaders.mjs');

// The fake browser: the page's URL is its last argument; each launch appends a line to FAKE_LAUNCHES and plays the
// FAKE_PLAN entry for its launch number (`crash`, `abort`, `silent`, `pass`, `fail`, `hang`).
const FAKE = `#!/usr/bin/env node
const fs = require('node:fs');
const url = process.argv[process.argv.length - 1];
fs.appendFileSync(process.env.FAKE_LAUNCHES, Date.now() + '\\n');
if (process.env.FAKE_ARGS) fs.writeFileSync(process.env.FAKE_ARGS, JSON.stringify(process.argv.slice(2)));
const n = fs.readFileSync(process.env.FAKE_LAUNCHES, 'utf8').trim().split('\\n').length;
const plan = process.env.FAKE_PLAN.split(',');
const step = plan[Math.min(n, plan.length) - 1];
const idle = () => setInterval(() => {}, 1000);
const post = (report) => fetch(new URL('/result', url), { method: 'POST', body: JSON.stringify(report) });
if (step === 'tree') {
  // Keep a connection open until the descendant dies, even if its parent exits.
  const descendant = require('node:child_process').spawn(process.execPath, ['-e', \`
    const socket = require('node:net').connect(Number(process.env.FAKE_PORT), '127.0.0.1');
    socket.once('data', () => process.send('ready'));
    socket.once('end', () => process.exit(0));
    setTimeout(() => process.exit(1), 15000);
  \`], { stdio: ['ignore', 'ignore', 'ignore', 'ipc'] });
  descendant.once('message', () => post({ ok: true }));
  idle();
} else if (step === 'probe') {
  // Load the page, then hold a connection to the test so it sees this browser die.
  fetch(url).then((r) => r.text()).then(() => require('node:net').connect(Number(process.env.FAKE_PORT), '127.0.0.1'));
  idle();
} else if (step === 'crash') {
  process.stderr.write('[0101/000000.000:ERROR:network_service_instance_impl.cc] Network service crashed or was terminated, restarting service.\\n');
  idle();
} else if (step === 'abort') {
  process.kill(process.pid, 'SIGABRT');
} else if (step === 'silent') {
  idle();
} else {
  fetch(url).then((r) => r.text()).then(() => {
    if (step === 'delegate') {
      return fetch(new URL('/host-check', url)).then(r => r.json()).then(post);
    }
    // Finish the main check while the delegated request is still pending.
    if (step === 'finish-main') return post({ ok: false, error: 'main stopped' });
    if (step === 'host') {
      const result = new URL('/result', url);
      result.search = new URL(url).search;
      return fetch(result, { method: 'POST', body: JSON.stringify({ ok: true, part: result.searchParams.get('part') }) });
    }
    if (step === 'pass') return post({ ok: true, passed: 1, total: 1, results: [] });
    if (step === 'fail') return post({ ok: false, passed: 0, total: 1, results: [{ name: 'FS(fake)', ok: false, error: 'boom' }] });
    if (step === 'fail-explicit') return post({ ok: false, contextLost: false, passed: 0, total: 1, results: [{ name: 'FS(fake)', ok: false, error: 'bad pixel' }] });
    if (step === 'context-lost') {
      process.stderr.write('[0101/000000.000:ERROR:gpu_process_host.cc] GPU process exited unexpectedly: exit_code=15\\n');
      return post({ ok: false, contextLost: true, contextLostAt: 'draw:first vertex flat 7 @2x', error: 'WebGL2 context lost at draw:first vertex flat 7 @2x', passed: 0, total: 1, results: [] });
    }
    if (step === 'silent-gpu-dead') {
      return post({ ok: false, contextLost: true, contextLostAt: 'silent-gpu-dead:main:rgba=0,0,0,0:err=0', error: 'WebGL2 context lost at silent-gpu-dead:main:rgba=0,0,0,0:err=0', passed: 0, total: 1, results: [] });
    }
    if (step === 'host-context-lost') {
      const result = new URL('/result', url);
      result.search = new URL(url).search;
      process.stderr.write('[0101/000000.000:ERROR:gpu_process_host.cc] GPU process exited unexpectedly\\n');
      return fetch(result, { method: 'POST', body: JSON.stringify({ ok: false, contextLost: true, contextLostAt: 'host:layerRender_and_readRgba', error: 'WebGL2 context lost at host:layerRender_and_readRgba' }) });
    }
  }).then(idle);
}
`;

function runGate(plan, env = {}, probeServer, onProbe) {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'invar-shader-retry-'));
  const bin = path.join(dir, 'fake-chrome');
  const launches = path.join(dir, 'launches');
  const argsFile = path.join(dir, 'args.json');
  fs.writeFileSync(bin, FAKE, { mode: 0o755 });
  fs.writeFileSync(launches, '');
  const started = Date.now();
  return new Promise((resolve) => {
    const child = spawn(process.execPath, [CHECK, '--json'], {
      env: { ...process.env, WEB_SHADER_MAX_ATTEMPTS: '2', WEB_SHADER_RETRY_DELAY_MS: '0', CHROME_BIN: bin, FAKE_PLAN: plan, FAKE_LAUNCHES: launches, FAKE_ARGS: argsFile, ...env },
      stdio: ['ignore', 'pipe', 'pipe'],
    });
    probeServer?.once('connection', socket => {
      if (onProbe) onProbe(socket, child, () => JSON.parse(fs.readFileSync(argsFile, 'utf8')).at(-1));
      else if (env.FAKE_SIGNAL) child.kill(env.FAKE_SIGNAL);
      else socket.write('ready');
    });
    let out = '';
    let err = '';
    child.stdout.on('data', (d) => { out += d; });
    child.stderr.on('data', (d) => { err += d; });
    child.on('close', (code) => {
      const ended = Date.now();
      const times = fs.readFileSync(launches, 'utf8').split('\n').filter(Boolean).map(Number);
      const args = fs.existsSync(argsFile) ? JSON.parse(fs.readFileSync(argsFile, 'utf8')) : [];
      fs.rmSync(dir, { recursive: true, force: true });
      resolve({ code, report: out ? JSON.parse(out) : null, stderr: err, launches: times.length,
        args, ms: ended - started, browserMs: ended - times[0], ended });
    });
  });
}

test('network service crash before the page: stopped at once and launched again', async () => {
  const r = await runGate('crash,pass', { WEB_SHADER_TIMEOUT_MS: '60000', WEB_SHADER_STARTUP_TIMEOUT_MS: '15000' });
  assert.equal(r.code, 0, r.stderr);
  assert.equal(r.report.ok, true);
  assert.equal(r.report.browserAttempts, 2);
  assert.equal(r.launches, 2);
  assert.ok(r.ms < 10000, `took ${r.ms}ms`);
  assert.match(r.stderr, /browser attempt 1 failed before answering, retrying/);
});

test('killed by a signal before answering: launched again at once', async () => {
  const r = await runGate('abort,pass', { WEB_SHADER_TIMEOUT_MS: '60000', WEB_SHADER_STARTUP_TIMEOUT_MS: '15000' });
  assert.equal(r.code, 0, r.stderr);
  assert.equal(r.report.browserAttempts, 2);
  assert.equal(r.launches, 2);
  assert.ok(r.ms < 10000, `took ${r.ms}ms`);
  assert.match(r.stderr, /signal=SIGABRT/);
});

test('no request for the page within the startup watchdog: launched again', async () => {
  const r = await runGate('silent,pass', { WEB_SHADER_TIMEOUT_MS: '60000', WEB_SHADER_STARTUP_TIMEOUT_MS: '1000' });
  assert.equal(r.code, 0, r.stderr);
  assert.equal(r.report.browserAttempts, 2);
  assert.equal(r.launches, 2);
  assert.ok(r.ms < 10000, `took ${r.ms}ms`);
});

test('two crashed launches: the gate fails after two, never a third', async () => {
  const r = await runGate('crash,crash,pass', { WEB_SHADER_TIMEOUT_MS: '60000' });
  assert.equal(r.code, 1);
  assert.equal(r.report.ok, false);
  assert.match(r.report.error, /network service crashed/);
  assert.equal(r.launches, 2);
});

test('a failing report is never retried', async () => {
  const r = await runGate('fail,pass', { WEB_SHADER_TIMEOUT_MS: '60000' });
  assert.equal(r.code, 1);
  assert.equal(r.report.ok, false);
  assert.equal(r.report.browserAttempts, 1);
  assert.equal(r.launches, 1);
});

test('a failing report with contextLost: false is never retried', async () => {
  const r = await runGate('fail-explicit,pass', { WEB_SHADER_TIMEOUT_MS: '60000' });
  assert.equal(r.code, 1);
  assert.equal(r.report.ok, false);
  assert.equal(r.report.browserAttempts, 1);
  assert.equal(r.launches, 1);
});

test('WebGL2 context loss on main triggers one retry and recovers', async () => {
  const r = await runGate('context-lost,pass', { WEB_SHADER_TIMEOUT_MS: '60000' });
  assert.equal(r.code, 0, r.stderr);
  assert.equal(r.report.ok, true);
  assert.equal(r.report.browserAttempts, 2);
  assert.equal(r.launches, 2);
  assert.match(r.stderr, /WebGL2 context lost at draw:first vertex flat 7 @2x/);
  assert.match(r.stderr, /browser attempt 1 failed before answering, retrying/);
});

test('WebGL2 context loss on two consecutive attempts fails after two with stderr tail', async () => {
  const r = await runGate('context-lost,context-lost,pass', { WEB_SHADER_TIMEOUT_MS: '60000' });
  assert.equal(r.code, 1);
  assert.equal(r.report.ok, false);
  assert.equal(r.launches, 2);
  assert.match(r.report.error, /WebGL2 context lost at draw:first vertex flat 7 @2x/);
  assert.match(r.report.error, /GPU process exited unexpectedly/);
});

test('WebGL2 context loss on delegated host retries just the host', async () => {
  const r = await runGate('delegate,host-context-lost,host', { WEB_SHADER_TIMEOUT_MS: '60000' });
  assert.equal(r.code, 0, r.stderr);
  assert.equal(r.report.ok, true);
  assert.equal(r.report.part, 'host');
  assert.equal(r.report.browserAttempts, 2);
  assert.equal(r.launches, 3);
  assert.match(r.stderr, /host.*browser attempt 1 failed before answering, retrying/);
  assert.match(r.stderr, /WebGL2 context lost at host:layerRender_and_readRgba/);
});

test('silent-gpu-dead report triggers one retry and recovers', async () => {
  const r = await runGate('silent-gpu-dead,pass', { WEB_SHADER_TIMEOUT_MS: '60000' });
  assert.equal(r.code, 0, r.stderr);
  assert.equal(r.report.ok, true);
  assert.equal(r.report.browserAttempts, 2);
  assert.equal(r.launches, 2);
  assert.match(r.stderr, /silent-gpu-dead:main:rgba=0,0,0,0:err=0/);
  assert.match(r.stderr, /browser attempt 1 failed before answering, retrying/);
});

test('two consecutive silent-gpu-dead reports recover on attempt 3 when WEB_SHADER_MAX_ATTEMPTS=3', async () => {
  const r = await runGate('silent-gpu-dead,silent-gpu-dead,pass', {
    WEB_SHADER_TIMEOUT_MS: '60000',
    WEB_SHADER_MAX_ATTEMPTS: '3',
    WEB_SHADER_RETRY_DELAY_MS: '10',
  });
  assert.equal(r.code, 0, r.stderr);
  assert.equal(r.report.ok, true);
  assert.equal(r.report.browserAttempts, 3);
  assert.equal(r.launches, 3);
  assert.match(r.stderr, /browser attempt 1 failed before answering, retrying in 10ms/);
  assert.match(r.stderr, /browser attempt 2 failed before answering, retrying in 10ms/);
});

test('two consecutive silent-gpu-dead reports fail when WEB_SHADER_MAX_ATTEMPTS=2', async () => {
  const r = await runGate('silent-gpu-dead,silent-gpu-dead,pass', {
    WEB_SHADER_TIMEOUT_MS: '60000',
    WEB_SHADER_MAX_ATTEMPTS: '2',
    WEB_SHADER_RETRY_DELAY_MS: '0',
  });
  assert.equal(r.code, 1);
  assert.equal(r.report.ok, false);
  assert.equal(r.launches, 2);
  assert.match(r.report.error, /silent-gpu-dead:main:rgba=0,0,0,0:err=0/);
});

test('a failing report is never retried even when WEB_SHADER_MAX_ATTEMPTS=3', async () => {
  const r = await runGate('fail,pass', {
    WEB_SHADER_TIMEOUT_MS: '60000',
    WEB_SHADER_MAX_ATTEMPTS: '3',
    WEB_SHADER_RETRY_DELAY_MS: '10',
  });
  assert.equal(r.code, 1);
  assert.equal(r.report.ok, false);
  assert.equal(r.report.browserAttempts, 1);
  assert.equal(r.launches, 1);
});

test('probeGpuReadbackAlive distinguishes alive clear readback from silent all-zero dead GPU', () => {
  const makeGl = ({ lost = false, lostAfter = false, glError = 0, readThrows = null } = {}) => {
    const calls = [];
    let checks = 0;
    const gl = {
      FRAMEBUFFER: 0x8d40,
      SCISSOR_TEST: 0x0c11,
      RGBA: 0x1908,
      UNSIGNED_BYTE: 0x1401,
      COLOR_BUFFER_BIT: 0x4000,
      CONTEXT_LOST_WEBGL: 0x9242,
      isContextLost: () => (checks++ === 0 ? lost : (lost || lostAfter)),
      bindFramebuffer: (...a) => calls.push(['bindFramebuffer', ...a]),
      disable: (...a) => calls.push(['disable', ...a]),
      colorMask: (...a) => calls.push(['colorMask', ...a]),
      viewport: (...a) => calls.push(['viewport', ...a]),
      clearColor: (...a) => calls.push(['clearColor', ...a]),
      clear: (...a) => calls.push(['clear', ...a]),
      getError: () => glError,
      readPixels: () => { throw new Error('wrapped readPixels must not be called'); },
    };
    const readWith = (rgba) => (x, y, w, h, fmt, type, buf) => {
      calls.push(['readPixelsFn', x, y, w, h, fmt, type]);
      if (readThrows) throw readThrows;
      buf.set(rgba);
    };
    return { gl, calls, readWith };
  };

  const aliveCase = makeGl();
  const aliveRes = probeGpuReadbackAlive(aliveCase.gl, aliveCase.readWith([255, 0, 0, 255]));
  assert.deepEqual(aliveRes, { alive: true, rgba: [255, 0, 0, 255], glError: 0 });
  assert.deepEqual(aliveCase.calls, [
    ['bindFramebuffer', 0x8d40, null],
    ['disable', 0x0c11],
    ['colorMask', true, true, true, true],
    ['viewport', 0, 0, 4, 4],
    ['clearColor', 1, 0, 0, 1],
    ['clear', 0x4000],
    ['readPixelsFn', 0, 0, 1, 1, 0x1908, 0x1401],
  ]);

  const deadCase = makeGl();
  const deadRes = probeGpuReadbackAlive(deadCase.gl, deadCase.readWith([0, 0, 0, 0]));
  assert.deepEqual(deadRes, { alive: false, rgba: [0, 0, 0, 0], glError: 0 });

  const lostAfterCase = makeGl({ lostAfter: true });
  assert.deepEqual(probeGpuReadbackAlive(lostAfterCase.gl, lostAfterCase.readWith([255, 0, 0, 255])),
    { alive: false, rgba: [255, 0, 0, 255], glError: 0 });

  const lostErrCase = makeGl({ glError: 0x9242 });
  assert.deepEqual(probeGpuReadbackAlive(lostErrCase.gl, lostErrCase.readWith([255, 0, 0, 255])),
    { alive: false, rgba: [255, 0, 0, 255], glError: 0x9242 });

  const throwCase = makeGl({ readThrows: new Error('readback failed') });
  assert.deepEqual(probeGpuReadbackAlive(throwCase.gl, throwCase.readWith([255, 0, 0, 255])),
    { alive: false, rgba: [0, 0, 0, 0], glError: 'readback failed' });
});

test('createContextLossTracker records first context loss stage and short-circuits readbacks', () => {
  const listeners = new Map();
  const canvas = {
    addEventListener(name, fn) { listeners.set(name, fn); },
    removeEventListener(name) { listeners.delete(name); },
  };
  let lost = false;
  const gl = { isContextLost: () => lost };
  const tracker = createContextLossTracker(canvas, gl, 'compile/link');

  assert.equal(tracker.isLost(), false);
  tracker.setStage('draw:first vertex flat 7 @2x');
  let prevented = false;
  listeners.get('webglcontextlost')({ preventDefault() { prevented = true; } });
  assert.equal(prevented, true);
  assert.equal(tracker.isLost(), true);
  assert.equal(tracker.lostAt, 'draw:first vertex flat 7 @2x');

  // Later stage changes must not overwrite the original loss location.
  tracker.setStage('vectors');
  assert.throws(
    () => tracker.assertAlive('vectors'),
    (err) => err.isContextLost === true && err.contextLostAt === 'draw:first vertex flat 7 @2x',
  );
  const rep = tracker.report({ passed: 0 });
  assert.equal(rep.ok, false);
  assert.equal(rep.contextLost, true);
  assert.equal(rep.contextLostAt, 'draw:first vertex flat 7 @2x');
  assert.match(rep.error, /draw:first vertex flat 7 @2x/);
  tracker.dispose();
  assert.equal(listeners.size, 0);

  // Also detects gl.isContextLost() === true when no event was dispatched.
  const tracker2 = createContextLossTracker(canvas, gl, 'host');
  assert.equal(tracker2.isLost(), false);
  lost = true;
  assert.throws(
    () => tracker2.assertAlive(),
    (err) => err.isContextLost === true && err.contextLostAt === 'host',
  );
  tracker2.dispose();
});

test('running check-web-shaders through a symlink still executes the CLI gate', async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'invar-shader-symlink-'));
  const link = path.join(dir, 'check-web-shaders-link.mjs');
  fs.symlinkSync(CHECK, link);
  try {
    const r = await new Promise((resolve) => {
      const child = spawn(process.execPath, [link, '--json'], {
        env: { ...process.env, CHROME_BIN: path.join(dir, 'missing-chrome') },
        stdio: ['ignore', 'pipe', 'pipe'],
      });
      let out = '';
      let err = '';
      child.stdout.on('data', (d) => { out += d; });
      child.stderr.on('data', (d) => { err += d; });
      child.on('close', (code) => resolve({ code, out, err }));
    });
    assert.notEqual(r.code, 0, 'symlink invocation exited 0 without running the gate');
    assert.match(r.out + r.err, /CHROME_BIN is not executable/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('a page loaded but never answered is not retried', async () => {
  const r = await runGate('hang,pass', { WEB_SHADER_TIMEOUT_MS: '1500', WEB_SHADER_STARTUP_TIMEOUT_MS: '1000' });
  assert.equal(r.code, 1);
  assert.match(r.report.error, /Timed out waiting for WebGL2 shader check result/);
  assert.equal(r.launches, 1);
});

test('the two launches share one budget', async () => {
  const r = await runGate('silent,hang', { WEB_SHADER_TIMEOUT_MS: '4000', WEB_SHADER_STARTUP_TIMEOUT_MS: '2500' });
  assert.equal(r.code, 1);
  assert.match(r.report.error, /Timed out waiting for WebGL2 shader check result/);
  assert.equal(r.launches, 2);
  // Exclude gate startup. A fresh budget would take 2.5 + 4.0 = 6.5 s.
  assert.ok(r.browserMs < 4900, `took ${r.browserMs}ms from first launch, budget 4000ms`);
});

test('the browser gets the container-safe startup flags', async () => {
  const r = await runGate('pass', { WEB_SHADER_TIMEOUT_MS: '60000' });
  assert.equal(r.code, 0, r.stderr);
  assert.ok(r.args.includes('--disable-background-networking'), r.args.join(' '));
  assert.equal(r.args.includes('--disable-dev-shm-usage'), process.platform === 'linux', r.args.join(' '));
});

test('a host browser crash retries just the host under the same server', async () => {
  const r = await runGate('delegate,crash,host', { WEB_SHADER_TIMEOUT_MS: '60000' });
  assert.equal(r.code, 0, r.stderr);
  assert.equal(r.report.ok, true);
  assert.equal(r.report.part, 'host');
  assert.equal(r.report.browserAttempts, 2);
  assert.equal(r.launches, 3);
  assert.match(r.stderr, /host.*browser attempt 1 failed before answering, retrying/);
});

test('ending the main check cancels an active host without retrying', async () => {
  const r = await runGate('delegate,finish-main', { WEB_SHADER_TIMEOUT_MS: '10000' });
  assert.equal(r.code, 1, r.stderr);
  assert.equal(r.report.error, 'main stopped');
  assert.equal(r.report.browserAttempts, 1);
  assert.equal(r.launches, 2);
  assert.doesNotMatch(r.stderr, /retrying/);
});

for (const signal of ['', 'SIGINT', 'SIGTERM']) {
  test('browser process group cleanup on ' + (signal || 'success'), { skip: process.platform === 'win32' }, async () => {
    const server = net.createServer();
    await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
    let descendant;
    server.once('connection', socket => { descendant = socket; });
    try {
      const r = await runGate('tree', {
        FAKE_PORT: String(server.address().port), FAKE_SIGNAL: signal, WEB_SHADER_TIMEOUT_MS: '10000',
      }, server);
      assert.equal(r.code, signal === 'SIGINT' ? 130 : signal === 'SIGTERM' ? 143 : 0, r.stderr);
      assert.equal(r.launches, 1);
      assert.ok(descendant);
      if (!descendant.destroyed) {
        await new Promise((resolve, reject) => {
          const timer = setTimeout(() => reject(new Error('browser descendant survived cleanup')), 1000);
          descendant.once('close', () => { clearTimeout(timer); resolve(); });
        });
      }
    } finally {
      descendant?.destroy();
      server.close();
    }
  });
}

test('closing: late delegated checks launch no browser and the gate still exits at once',
  { skip: process.platform === 'win32' }, async () => {
  const server = net.createServer();
  await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
  let late;
  let signalledAt;
  try {
    const r = await runGate('probe,pass', { FAKE_PORT: String(server.address().port), WEB_SHADER_TIMEOUT_MS: '10000' },
      server, (socket, child, pageUrl) => {
        const url = pageUrl();
        signalledAt = Date.now();
        child.kill('SIGTERM');
        // The browser's socket closes only after the gate set `closing` and killed its process group.
        const ask = p => fetch(new URL(p, url), { signal: AbortSignal.timeout(1000) })
          .then(res => res.status, err => err.cause?.code || err.name);
        late = new Promise(resolve => socket.once('close', resolve))
          .then(() => Promise.all([ask('/compact-check'), ask('/liquid-check'), ask('/host-check')]));
      });
    assert.equal(r.code, 143, r.stderr);
    assert.equal(r.launches, 1, 'a late delegated check launched another browser');
    const outcomes = await late;
    for (const outcome of outcomes) {
      assert.ok([503, 'ECONNREFUSED', 'ECONNRESET', 'UND_ERR_SOCKET'].includes(outcome), `late request got ${outcome}`);
    }
    // (from the signal to the gate's own exit, not counting the late requests' round trips)
    const ms = r.ended - signalledAt;
    assert.ok(ms < 1000, `the gate exited ${ms}ms after the signal`);
  } finally {
    server.close();
  }
});
