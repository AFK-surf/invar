#!/usr/bin/env node
// Browser E2E of whose the right click's menu is: the app's where a node asks for one (View::on_menu), the browser's own
// everywhere else. It drives scripts/web_menu_probe with real mouse, touch and key input through the DevTools protocol
// of a headless Chromium (no npm dependencies), and reads whether the page kept each `contextmenu` from the browser.
//   node website/e2e/menu_host.mjs <dist dir of `invar web build --pkg scripts/web_menu_probe`>
import fs from 'node:fs';
import path from 'node:path';
import { openBrowser, sleep } from './cdp.mjs';

const dist = process.argv[2] ? path.resolve(process.argv[2]) : '';
if (!dist || !fs.existsSync(path.join(dist, 'index.html'))) {
  console.error('usage: node website/e2e/menu_host.mjs <web_menu_probe web dist>');
  process.exit(2);
}
const { origin, send, on, evaluate, waitAppSettled, progress, fail, pass } = await openBrowser({
  dist, name: 'menu-host', timeoutMs: Number(process.env.MENU_HOST_TIMEOUT_MS || 60000),
  chromeArgs: ['--use-gl=angle', ...(process.platform === 'darwin' ? ['--use-angle=metal'] : ['--use-angle=swiftshader', '--enable-unsafe-swiftshader']),
    '--enable-webgl', '--ignore-gpu-blocklist'],
});
const logs = [];
on('Runtime.consoleAPICalled', (m) => logs.push(m.args.map((a) => a.value ?? a.description ?? '').join(' ')));
await send('Emulation.setDeviceMetricsOverride', { width: 800, height: 600, deviceScaleFactor: 1, mobile: false });
await send('Emulation.setTouchEmulationEnabled', { enabled: true, maxTouchPoints: 5 });
await send('Emulation.setEmulatedMedia', { features: [
  { name: 'prefers-reduced-transparency', value: 'reduce' }, { name: 'prefers-reduced-motion', value: 'reduce' }] });
await send('Page.enable');
await send('Runtime.enable');
await waitAppSettled(`${origin}/index.html`, 30000);
// (read once every listener of the page has had it: the window's own last. No menu of the browser's is then opened: one
// up would take the input that follows)
await evaluate(`window.__menus = []; window.addEventListener('contextmenu', (e) => {
  __menus.push(e.defaultPrevented); e.preventDefault(); }); 0`);

const settle = async () => { await sleep(150); await evaluate('new Promise((r) => requestAnimationFrame(() => requestAnimationFrame(r)))'); };
const mouse = (type, x, y, button, modifiers = 0) => send('Input.dispatchMouseEvent', {
  type, x, y, button, buttons: type === 'mouseReleased' ? 0 : button === 'right' ? 2 : 1, clickCount: 1, modifiers, pointerType: 'mouse' });
const click = async (x, y, button, modifiers = 0) => {
  await mouse('mousePressed', x, y, button, modifiers);
  await sleep(30);
  await mouse('mouseReleased', x, y, button, modifiers);
  await settle();
};
const key = async (type, name, code, vk, modifiers = 0) => send('Input.dispatchKeyEvent', { type, key: name, code, windowsVirtualKeyCode: vk, modifiers });
// What came of `act`: whether each `contextmenu` was kept from the browser, and what the app said it did.
const during = async (phase, act) => {
  progress.phase = phase;
  const from = logs.length;
  await evaluate('__menus.length = 0');
  await act();
  await settle();
  return { menus: await evaluate('__menus.slice()'), said: logs.slice(from).filter((l) => /^(menu|press) /.test(l)) };
};
const expect = (what, got, menus, said) => {
  if (JSON.stringify(got) !== JSON.stringify({ menus, said })) {
    fail(`${what}: expected ${JSON.stringify({ menus, said })}, got ${JSON.stringify(got)}`);
  }
};

// (each a point of the probe's, scripts/web_menu_probe/src/main.pion)
const row = [100, 50], plain = [100, 150], nothing = [600, 500], item = [340, 20];
expect('a right click on nothing', await during('nothing', () => click(...nothing, 'right')), [false], []);
expect('a right click on a button with no menu', await during('plain', () => click(...plain, 'right')), [false], []);
// The pointer let go of for the browser's menu: the next press is a press.
expect('a press after the browser\'s menu', await during('press', () => click(...plain, 'left')), [], ['press Plain']);
expect('a right click on a node with a menu', await during('row', () => click(...row, 'right')), [true], ['menu Row', 'menu shown']);
expect('a right click on the open menu', await during('item', () => click(...item, 'right')), [true], []);
expect('a right click beside the open menu', await during('beside', () => click(...nothing, 'right')), [true], ['menu gone']);
expect('a right click on nothing again', await during('again', () => click(...nothing, 'right')), [false], []);
if (process.platform === 'darwin') {
  // Control with the primary button is macOS's secondary click.
  expect('Control-click on a node with a menu', await during('ctrl', () => click(...row, 'left', 2)), [true], ['menu Row', 'menu shown']);
  expect('Control-click beside it', await during('ctrl beside', () => click(...nothing, 'left', 2)), [true], ['menu gone']);
  expect('Control-click on a button with none', await during('ctrl plain', () => click(...plain, 'left', 2)), [false], []);
}
// A finger held on what has no menu brings up none, the app's or the browser's.
const held = await during('touch', async () => {
  await send('Input.dispatchTouchEvent', { type: 'touchStart', touchPoints: [{ x: nothing[0], y: nothing[1] }] });
  await sleep(900);
  await send('Input.dispatchTouchEvent', { type: 'touchEnd', touchPoints: [] });
});
if (held.menus.includes(false)) fail(`a finger held brought up the browser's menu: ${JSON.stringify(held)}`);
// Shift+F10: whether the key is left to the browser, by what has the focus.
await evaluate(`window.__keys = []; window.addEventListener('keydown', (e) => { if (e.key === 'F10') __keys.push(e.defaultPrevented); }); 0`);
const f10 = async (phase) => {
  await evaluate('__keys.length = 0');
  const got = await during(phase, async () => { await key('rawKeyDown', 'F10', 'F10', 121, 8); await key('keyUp', 'F10', 'F10', 121, 8); });
  return { kept: (await evaluate('__keys.slice()'))[0], said: got.said };
};
const tabBack = async () => { await key('rawKeyDown', 'Tab', 'Tab', 9, 8); await key('keyUp', 'Tab', 'Tab', 9, 8); await settle(); };
await click(...plain, 'left');
await evaluate('window.focus()');
const onPlain = await f10('Shift+F10 on Plain');
if (onPlain.kept !== false || onPlain.said.length) fail(`Shift+F10 with the focus on a button with no menu: ${JSON.stringify(onPlain)}`);
// (from the button pressed, as in any page: Shift+Tab to the one before it)
await tabBack();
const onRow = await f10('Shift+F10 on Row');
if (onRow.kept !== true || onRow.said.join() !== 'menu Row,menu shown') fail(`Shift+F10 with the focus on the node with a menu: ${JSON.stringify(onRow)}`);
pass('the right click\'s menu in a browser: the app\'s where a node asks for one or a menu is up, the browser\'s elsewhere');
