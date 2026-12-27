#!/usr/bin/env node
// Browser E2E of what an input method composes staying with the field it was typed in: where the app moves the focus, or
// empties the field, or a press moves the caret, the browser's composition ends with it (web/host.js H.imeLetGo), and
// what is typed next starts anew. A field that is left keeps what was half typed as its words, once. And of what is typed
// over a picked letter. It composes in scripts/web_menu_probe through the DevTools protocol of a headless Chromium
// (Input.imeSetComposition: the page's own events and textarea, no input method of the system's).
//   node website/e2e/ime_host.mjs <dist dir of `invar web build --pkg scripts/web_menu_probe`>
import fs from 'node:fs';
import path from 'node:path';
import { openBrowser, sleep } from './cdp.mjs';

const dist = process.argv[2] ? path.resolve(process.argv[2]) : '';
if (!dist || !fs.existsSync(path.join(dist, 'index.html'))) {
  console.error('usage: node website/e2e/ime_host.mjs <web_menu_probe web dist>');
  process.exit(2);
}
const { origin, send, on, evaluate, waitAppSettled, progress, fail, pass } = await openBrowser({
  dist, name: 'ime-host', timeoutMs: Number(process.env.IME_HOST_TIMEOUT_MS || 60000),
  chromeArgs: ['--use-gl=angle', ...(process.platform === 'darwin' ? ['--use-angle=metal'] : ['--use-angle=swiftshader', '--enable-unsafe-swiftshader']),
    '--enable-webgl', '--ignore-gpu-blocklist'],
});
const logs = [];
on('Runtime.consoleAPICalled', (m) => logs.push(m.args.map((a) => a.value ?? a.description ?? '').join(' ')));
await send('Emulation.setDeviceMetricsOverride', { width: 800, height: 600, deviceScaleFactor: 1, mobile: false });
await send('Emulation.setFocusEmulationEnabled', { enabled: true });
await send('Page.enable');
await send('Runtime.enable');

const settle = async () => { await sleep(100); await evaluate('new Promise((r) => requestAnimationFrame(() => requestAnimationFrame(r)))'); };
const click = async ([x, y]) => {
  for (const type of ['mousePressed', 'mouseReleased']) {
    await send('Input.dispatchMouseEvent', { type, x, y, button: 'left', buttons: type === 'mousePressed' ? 1 : 0, clickCount: 1, pointerType: 'mouse' });
  }
  await settle();
};
const compose = async (text) => { await send('Input.imeSetComposition', { text, selectionStart: text.length, selectionEnd: text.length }); await settle(); };
const choose = async (text) => { await send('Input.insertText', { text }); await settle(); };
const fields = () => logs.filter((l) => l.startsWith('fields ')).at(-1);
const expect = (what, want, got = fields()) => {
  if (got !== want) fail(`${what}: expected ${JSON.stringify(want)}, got ${JSON.stringify(got)}`);
};

// (each a point of the probe's, scripts/web_menu_probe/src/main.pion)
const name = [100, 220], nameStart = [1, 220], note = [100, 260], count = [100, 300], keys = [100, 340], clear = [100, 380];
const ended = () => evaluate('__ends.splice(0).length');
// one textarea in the page and it has the focus: the one what was composed in is gone, a new one in its place
const anew = async (what) => expect(what, 'TEXTAREA 1 new', await evaluate(`(() => {
  const el = document.activeElement;
  return el.tagName + ' ' + document.querySelectorAll('textarea').length + (el === window.__field ? ' old' : ' new');
})()`));
// "nihao" half typed in Name of a page just opened, after the words `had`.
const halfTyped = async (phase, had = '') => {
  progress.phase = phase;
  logs.length = 0;
  await waitAppSettled(`${origin}/index.html?${phase}`, 30000);
  await evaluate(`window.__ends = []; window.addEventListener('compositionend', (e) => __ends.push(e.data), true); 0`);
  await click(name);
  if (had) await choose(had);
  await evaluate('window.__field = document.activeElement; 0');
  await compose('nihao');
  expect(`${phase}: composing`, `fields ${had}nihao||`);
  expect(`${phase}: composing still`, 0, await ended());
};

await halfTyped('another-field');
await click(note);
expect('the focus in another field, the half typed word kept in the first', 'fields nihao||');
expect('the composition ended as the focus moved', 1, await ended());
await anew('the composition ended as the focus moved: in a new field');
await compose('ma');
expect('the next key in another field', 'fields nihao|ma|');
await choose('吗');
expect('a candidate chosen there', 'fields nihao|吗|');
await click(name);
await choose('吗');
expect('back in the first, typed on behind it', 'fields nihao吗|吗|');

await halfTyped('another-kind');
await click(count);
expect('the half typed word not put in a field of another kind', 'fields nihao||');
await anew('the half typed word not put in a field of another kind: in a new field');

await halfTyped('key-catcher');
await click(keys);
expect('the composition ended as a key catcher took the focus', 1, await ended());
await anew('the composition ended as a key catcher took the focus: in a new field');
await compose('ma');
await choose('吗');
expect('what the key catcher was given', 'keys 吗', logs.filter((l) => l.startsWith('keys ')).join());
expect('the half typed word kept as a key catcher took the focus', 'fields nihao||');

await halfTyped('emptied');
await click(clear);
expect('the field emptied by the app', 'fields ||');
await anew('the field emptied by the app: in a new field');
await compose('ma');
expect('the next key in the emptied field', 'fields ma||');

await halfTyped('caret-moved', 'abc ');
await click(nameStart);
expect('the half typed words kept where they are', 'fields abc nihao||');
expect('the composition ended as the caret moved', 1, await ended());
await anew('the composition ended as the caret moved: in a new field');
await choose('吗');
expect('what is typed next at the caret', 'fields 吗abc nihao||');

// (typed by the keys, which the browser puts in the field itself: nothing is composed)
const press = async (key, code, windowsVirtualKeyCode, more = {}) => {
  for (const type of ['keyDown', 'keyUp']) await send('Input.dispatchKeyEvent', { type, key, code, windowsVirtualKeyCode, ...more, ...(type === 'keyUp' ? { text: undefined } : {}) });
  await settle();
};
progress.phase = 'picked';
logs.length = 0;
await waitAppSettled(`${origin}/index.html?picked`, 30000);
await click(name);
await choose('a apple');
await click(nameStart);
await press('ArrowRight', 'ArrowRight', 39, { modifiers: 8 });
await press('a', 'KeyA', 65, { text: 'a' });
expect('the picked letter typed over with itself', 'fields a apple||');
await press('n', 'KeyN', 78, { text: 'n' });
expect('the next letter after it', 'fields an apple||');

pass('what is typed and composed goes in the field, and in the place, it was typed in');
