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
import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { test } from 'node:test';

const CHECK = path.resolve(import.meta.dirname, 'check-web-shaders.mjs');

// The fake browser: the page's URL is its last argument; each launch appends a line to FAKE_LAUNCHES and plays the
// FAKE_PLAN entry for its launch number (`crash`, `abort`, `silent`, `pass`, `fail`, `hang`).
const FAKE = `#!/usr/bin/env node
const fs = require('node:fs');
const url = process.argv[process.argv.length - 1];
fs.appendFileSync(process.env.FAKE_LAUNCHES, 'launch\\n');
if (process.env.FAKE_ARGS) fs.writeFileSync(process.env.FAKE_ARGS, JSON.stringify(process.argv.slice(2)));
const n = fs.readFileSync(process.env.FAKE_LAUNCHES, 'utf8').trim().split('\\n').length;
const plan = process.env.FAKE_PLAN.split(',');
const step = plan[Math.min(n, plan.length) - 1];
const idle = () => setInterval(() => {}, 1000);
const post = (report) => fetch(new URL('/result', url), { method: 'POST', body: JSON.stringify(report) });
if (step === 'crash') {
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
    if (step === 'host') {
      const result = new URL('/result', url);
      result.search = new URL(url).search;
      return fetch(result, { method: 'POST', body: JSON.stringify({ ok: true, part: result.searchParams.get('part') }) });
    }
    if (step === 'pass') return post({ ok: true, passed: 1, total: 1, results: [] });
    if (step === 'fail') return post({ ok: false, passed: 0, total: 1, results: [{ name: 'FS(fake)', ok: false, error: 'boom' }] });
  }).then(idle);
}
`;

function runGate(plan, env = {}) {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'invar-shader-retry-'));
  const bin = path.join(dir, 'fake-chrome');
  const launches = path.join(dir, 'launches');
  const argsFile = path.join(dir, 'args.json');
  fs.writeFileSync(bin, FAKE, { mode: 0o755 });
  fs.writeFileSync(launches, '');
  const started = Date.now();
  return new Promise((resolve) => {
    const child = spawn(process.execPath, [CHECK, '--json'], {
      env: { ...process.env, CHROME_BIN: bin, FAKE_PLAN: plan, FAKE_LAUNCHES: launches, FAKE_ARGS: argsFile, ...env },
      stdio: ['ignore', 'pipe', 'pipe'],
    });
    let out = '';
    let err = '';
    child.stdout.on('data', (d) => { out += d; });
    child.stderr.on('data', (d) => { err += d; });
    child.on('exit', (code) => {
      const n = fs.readFileSync(launches, 'utf8').split('\n').filter(Boolean).length;
      const args = fs.existsSync(argsFile) ? JSON.parse(fs.readFileSync(argsFile, 'utf8')) : [];
      fs.rmSync(dir, { recursive: true, force: true });
      resolve({ code, report: JSON.parse(out), stderr: err, launches: n, args, ms: Date.now() - started });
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

test('a page loaded but never answered is not retried', async () => {
  const r = await runGate('hang,pass', { WEB_SHADER_TIMEOUT_MS: '1500', WEB_SHADER_STARTUP_TIMEOUT_MS: '1000' });
  assert.equal(r.code, 1);
  assert.match(r.report.error, /Timed out waiting for WebGL2 shader check result/);
  assert.equal(r.launches, 1);
});

test('the two launches share one budget', async () => {
  const r = await runGate('silent,hang', { WEB_SHADER_TIMEOUT_MS: '3000', WEB_SHADER_STARTUP_TIMEOUT_MS: '1500' });
  assert.equal(r.code, 1);
  assert.match(r.report.error, /Timed out waiting for WebGL2 shader check result/);
  assert.equal(r.launches, 2);
  // (one budget ends near 3.0 s; a fresh one per launch would run to 1.5 + 3.0 = 4.5 s)
  assert.ok(r.ms < 3900, `took ${r.ms}ms, budget 3000ms`);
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
