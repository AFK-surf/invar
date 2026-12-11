#!/usr/bin/env node
// Browser E2E for the site's 02 Signals figure: two number tables (whole-set diff, direct update) drawn from one state.
// Real mouse, touch and keyboard input through the DevTools protocol of a headless Chromium (cdp.mjs, no npm
// dependencies): the first-view demo waits until the figure is really in view below the top bar and a click cancels it; fast clicks on
// both sides each add exactly one and the two tables always agree; a finger's tap, Enter and Space add one; arrows move
// focus; nothing keeps animating off screen; four digits fit a 320 px cell; reduced motion and snap mode are still.
//   node website/e2e/signals_sync.mjs <dist dir of invar_site (--shell-only is enough)>
import fs from 'node:fs';
import path from 'node:path';
import { openBrowser, sleep } from './cdp.mjs';

const dist = process.argv[2] ? path.resolve(process.argv[2]) : '';
if (!dist || !fs.existsSync(path.join(dist, 'index.html'))) {
  console.error('usage: node website/e2e/signals_sync.mjs <site dist>');
  process.exit(2);
}
// (no GPU: the shell-only site has no WebGL backdrop to draw, and the figure is plain DOM)
const { origin, send, next, evaluate: js, fail, pass } = await openBrowser({
  dist, name: 'signals-sync', chromeArgs: ['--disable-gpu'], timeoutMs: Number(process.env.SIGNALS_SYNC_TIMEOUT_MS || 60000),
});
const base = `${origin}/index.html`;
const open = async (query, reduced) => {
  await send('Emulation.setEmulatedMedia', { features: [{ name: 'prefers-reduced-motion', value: reduced ? 'reduce' : 'no-preference' }] });
  const loaded = next('Page.loadEventFired');
  await send('Page.navigate', { url: `${base}?${query}` });
  await loaded;
  await js('document.fonts.ready.then(() => true)');
};

// What both tables show: the numbers read from each side's cells (the last span of a cell is the number it settles on),
// the marked cells and how many number spans each cell holds (two only while it rolls).
const READ = `(() => {
  const side = (k) => Array.from(document.querySelectorAll('[data-sx="' + k + '"] .sx-cell'));
  const nums = (k) => side(k).map((c) => Number(c.querySelector('.sx-num').lastElementChild.textContent));
  const marked = (k) => side(k).flatMap((c, i) => (c.classList.contains('is-last') ? [i] : []));
  const checked = (k) => side(k).filter((c) => c.classList.contains('is-seen')).length;
  const fig = document.getElementById('signals-vs-vdom');
  return {
    scan: nums('scan'), direct: nums('direct'), scanMarked: marked('scan'), directMarked: marked('direct'),
    scanChecked: checked('scan'), directChecked: checked('direct'),
    spans: Math.max(...side('scan').concat(side('direct')).map((c) => c.querySelectorAll('.sx-v').length)),
    running: document.getAnimations().filter((a) => fig.contains(a.effect && a.effect.target) && a.playState === 'running').length,
    focus: document.activeElement && document.activeElement.classList.contains('sx-cell')
      ? document.activeElement.closest('[data-sx]').dataset.sx + ':' + document.activeElement.dataset.i : '',
  };
})()`;
const read = () => js(READ);
const same = (a, b) => JSON.stringify(a) === JSON.stringify(b);
const expectState = (s, values, markedAt, what) => {
  if (!same(s.scan, values) || !same(s.direct, values)) fail(`${what}: tables show ${s.scan} | ${s.direct}, want ${values} on both`);
  const m = markedAt < 0 ? [] : [markedAt];
  if (!same(s.scanMarked, m) || !same(s.directMarked, m)) fail(`${what}: marked ${s.scanMarked} | ${s.directMarked}, want ${m} on both`);
  // The end state keeps the difference: after a +1 the diff has checked all 8 rules, the direct write none besides its own.
  const c = markedAt < 0 ? 0 : 8;
  if (s.scanChecked !== c || s.directChecked !== 0) fail(`${what}: checked rules ${s.scanChecked} | ${s.directChecked}, want ${c} | 0`);
};
const center = (sideKind, i) => js(`(() => { const r = document.querySelector('[data-sx="${sideKind}"] .sx-cell[data-i="${i}"]').getBoundingClientRect(); return { x: r.left + r.width / 2, y: r.top + r.height / 2 }; })()`);
const click = async (sideKind, i) => {
  const { x, y } = await center(sideKind, i);
  await send('Input.dispatchMouseEvent', { type: 'mousePressed', x, y, button: 'left', buttons: 1, clickCount: 1 });
  await send('Input.dispatchMouseEvent', { type: 'mouseReleased', x, y, button: 'left', buttons: 0, clickCount: 1 });
};
const key = async (k, code, keyCode, text) => {
  await send('Input.dispatchKeyEvent', { type: 'keyDown', key: k, code, windowsVirtualKeyCode: keyCode, ...(text ? { text } : {}) });
  await send('Input.dispatchKeyEvent', { type: 'keyUp', key: k, code, windowsVirtualKeyCode: keyCode });
};
const START = [12, 48, 7, 96, 31, 5, 64, 20];
const settle = async (what) => {
  for (let i = 0; i < 40; i++) { const s = await read(); if (!s.running && s.spans === 1) return s; await sleep(50); }
  fail(`${what}: the figure is still animating 2 s later`);
};
const intoView = () => js(`(() => { const el = document.getElementById('signals-vs-vdom'); scrollTo(0, el.getBoundingClientRect().top + scrollY - 200); return true; })()`);

await send('Page.enable');
await send('Emulation.setTouchEmulationEnabled', { enabled: true, maxTouchPoints: 5 });

// 0. On a 390 x 844 phone, a slow scroll that stops with only the figure's top 85 px on screen for 2 s adds nothing:
// the demo waits until cell 5 of both tables is fully in view, then plays once.
await send('Emulation.setDeviceMetricsOverride', { width: 390, height: 844, deviceScaleFactor: 1, mobile: true });
await open('lang=zh&theme=dark', false);
await js(`(() => { const el = document.getElementById('signals-vs-vdom'); scrollTo(0, el.getBoundingClientRect().top + scrollY - innerHeight + 85); return true; })()`);
await sleep(2000);
expectState(await read(), START, -1, 'figure peeking 85 px for 2 s');
// (the upper table whole, the lower one's cell 5 still below the fold)
// (layout positions, not the reveal's moving transform: offsetTop up the offset parents)
const scrollCell5 = (gap) => js(`(() => { const c = document.querySelector('[data-sx="direct"] .sx-cell[data-i="5"]'); let y = c.offsetHeight; for (let e = c; e; e = e.offsetParent) y += e.offsetTop; scrollTo(0, y - innerHeight + (${gap})); return true; })()`);
await scrollCell5(-30); // (its bottom 30 px below the fold)
await sleep(1500);
expectState(await read(), START, -1, "only the upper table's cell 5 in view");
await scrollCell5(40); // (its bottom 40 px above the fold)
await sleep(1200);
expectState(await settle('the phone demo'), [12, 48, 7, 96, 31, 6, 64, 20], 5, 'both cells 5 in view');
// Coming back up from below: the upper table's cell 5 just under the fixed top bar (its top at y = 2, hidden by the
// bar) adds nothing for 1.25 s; moved down to clear the bar, the demo plays.
const scrollScan5To = (y) => js(`(() => { const c = document.querySelector('[data-sx="scan"] .sx-cell[data-i="5"]'); let top = 0; for (let e = c; e; e = e.offsetParent) top += e.offsetTop; scrollTo(0, top - (${y})); return true; })()`);
const barH = () => js(`Math.ceil(document.querySelector('.topbar').getBoundingClientRect().height)`);
await open('lang=zh&theme=dark', false);
await js(`(() => { const el = document.getElementById('signals-vs-vdom'); scrollTo(0, el.getBoundingClientRect().bottom + scrollY + 400); return true; })()`);
await sleep(600);
await scrollScan5To(2);
await sleep(1250);
expectState(await read(), START, -1, "the upper table's cell 5 under the top bar for 1.25 s");
await scrollScan5To((await barH()) + 8);
await sleep(1200);
expectState(await settle('the demo once clear of the top bar'), [12, 48, 7, 96, 31, 6, 64, 20], 5, 'cell 5 clear of the top bar');
// A click before the demo cancels it: only the visitor's +1 lands.
await open('lang=zh&theme=dark', false);
await js(`(() => { const el = document.getElementById('signals-vs-vdom'); scrollTo(0, el.getBoundingClientRect().top + scrollY - innerHeight + 85); return true; })()`);
await sleep(300);
await js(`document.querySelector('[data-sx="scan"] .sx-cell[data-i="0"]').click(), true`);
await js(`(() => { const el = document.getElementById('signals-vs-vdom'); scrollTo(0, el.getBoundingClientRect().top + scrollY - 100); return true; })()`);
await sleep(1500);
expectState(await settle('a click before the demo'), [13, ...START.slice(1)], 0, 'a click before the demo cancels it');
await send('Emulation.setDeviceMetricsOverride', { width: 1280, height: 900, deviceScaleFactor: 1, mobile: false });

// 1. Off screen at load: the tables rest at the start values. Brought into view, the one demo +1 plays on cell 5.
await open('lang=en&theme=dark', false);
expectState(await read(), START, -1, 'before the figure is seen');
await intoView();
let want = START.slice();
want[5] += 1;
let seen = null;
for (let i = 0; i < 40 && !seen; i++) { const s = await read(); if (same(s.scan, want)) seen = s; else await sleep(50); }
if (!seen) fail('the demo +1 did not play once the figure came into view');
expectState(await settle('the demo'), want, 5, 'after the demo');
await sleep(800);
expectState(await read(), want, 5, 'the demo plays once only');

// 2. Fast clicks on both sides, mixed, each inside the previous one's roll and sweep (the old page lost the left
// side's writes this way): each adds exactly one, both tables agree at every step, focus stays on the last one.
const seq1 = [['scan', 0], ['scan', 1], ['direct', 0], ['scan', 0], ['direct', 1], ['direct', 0], ['scan', 1]];
for (const [k, i] of seq1) {
  await click(k, i);
  want[i] += 1;
  const s = await read();
  expectState(s, want, i, `right after a click on ${k} ${i}`);
  if (s.focus !== `${k}:${i}`) fail(`focus after a click on ${k} ${i} is "${s.focus}"`);
}
expectState(await settle('fast clicks'), want, 1, 'after fast clicks settle');
if (want[0] !== 16 || want[1] !== 51) fail(`fast clicks: expected 16 and 51, the test's own count is ${want[0]} and ${want[1]}`);

// 3. A finger's tap adds one, not two (no extra add from the touch events beside the click).
{
  const { x, y } = await center('direct', 2);
  await send('Input.dispatchTouchEvent', { type: 'touchStart', touchPoints: [{ x, y }] });
  await sleep(40);
  await send('Input.dispatchTouchEvent', { type: 'touchEnd', touchPoints: [] });
  want[2] += 1;
  await sleep(120);
  expectState(await read(), want, 2, "after a finger's tap on direct 2");
}

// 4. Keyboard: Enter and Space each add one on the focused number; arrows move within its table and add nothing.
await js(`document.querySelector('[data-sx="scan"] .sx-cell[data-i="3"]').focus(), true`);
await key('Enter', 'Enter', 13, '\r');
want[3] += 1;
expectState(await read(), want, 3, 'after Enter on scan 3');
await key(' ', 'Space', 32, ' ');
want[3] += 1;
expectState(await read(), want, 3, 'after Space on scan 3');
await key('ArrowDown', 'ArrowDown', 40);
let s = await read();
if (s.focus !== 'scan:7') fail(`ArrowDown from scan 3 focused "${s.focus}", want scan:7`);
await key('ArrowLeft', 'ArrowLeft', 37);
s = await read();
if (s.focus !== 'scan:6') fail(`ArrowLeft from scan 7 focused "${s.focus}", want scan:6`);
expectState(s, want, 3, 'arrows add nothing');

// 5. The language switches in the middle of a roll: the numbers stay, the labels follow.
await click('direct', 4);
want[4] += 1;
await js(`document.querySelector('[data-lang-btn="zh"]').click(), true`);
s = await settle('a language switch');
expectState(s, want, 4, 'after a language switch');
const aria = await js(`document.querySelector('[data-sx="scan"] .sx-cell[data-i="4"]').getAttribute('aria-label')`);
if (aria !== `${want[4]}，加 1`) fail(`aria-label after the switch is "${aria}"`);
const groupAria = await js(`document.querySelector('[data-sx="direct"] .sx-grid').getAttribute('aria-label')`);
if (groupAria !== 'Invar，只更新 1 格') fail(`group aria-label after the switch is "${groupAria}"`);

// 6. Scrolled away in the middle of a sweep: everything jumps to its end state, nothing is left running.
await click('scan', 7);
want[7] += 1;
await js('scrollTo(0, 0), true');
await sleep(300);
s = await read();
if (s.running) fail(`${s.running} animations still running with the figure off screen`);
expectState(s, want, 7, 'off screen');

// 7. Reduced motion: the demo's +1 is already applied at load, a click adds one at once, nothing animates.
await open('lang=en&theme=daylight', true);
const DEMO_END = [12, 48, 7, 96, 31, 6, 64, 20];
expectState(await read(), DEMO_END, 5, 'reduced motion at load');
await intoView();
await sleep(1200);
expectState(await read(), DEMO_END, 5, 'reduced motion in view (no second demo)');
await click('scan', 0);
s = await read();
if (s.running || s.spans !== 1) fail('reduced motion: a click animated');
expectState(s, [13, ...DEMO_END.slice(1)], 0, 'reduced motion after a click');

// 7b. Four digits on a 320 px phone: 96 clicked up to 1000 (still, under reduced motion) shows 1000 whole on both sides,
// shrunk to fit its cell, with the cell's height unchanged; numbers of up to three digits keep their size.
await send('Emulation.setDeviceMetricsOverride', { width: 320, height: 700, deviceScaleFactor: 1, mobile: true });
await open('lang=zh&theme=dark', true);
const fit = await js(`(() => {
  const cell = (k, i) => document.querySelector('[data-sx="' + k + '"] .sx-cell[data-i="' + i + '"]');
  const h0 = cell('scan', 3).querySelector('.sx-num').getBoundingClientRect().height;
  for (let n = 0; n < 904; n++) cell(n % 2 ? 'direct' : 'scan', 3).click();
  const look = (k) => {
    const num = cell(k, 3).querySelector('.sx-num'), v = num.lastElementChild;
    return { text: v.textContent, spans: num.children.length, fits: v.scrollWidth <= num.clientWidth + 0.5,
      height: num.getBoundingClientRect().height, size: parseFloat(getComputedStyle(v).fontSize),
      base: parseFloat(getComputedStyle(num).fontSize), small: parseFloat(getComputedStyle(cell(k, 2).querySelector('.sx-v')).fontSize) };
  };
  return { h0, scan: look('scan'), direct: look('direct') };
})()`);
for (const k of ['scan', 'direct']) {
  const c = fit[k];
  if (c.text !== '1000' || c.spans !== 1) fail(`320 px, ${k}: cell 3 shows "${c.text}" in ${c.spans} spans, want 1000 in 1`);
  if (!c.fits) fail(`320 px, ${k}: 1000 is cut off by its cell`);
  if (Math.abs(c.height - fit.h0) > 0.5) fail(`320 px, ${k}: the cell's number box changed height ${fit.h0} -> ${c.height}`);
  if (!(c.size < c.base) || Math.abs(c.small - c.base) > 0.01) fail(`320 px, ${k}: sizes ${c.size} (1000) / ${c.small} (7), base ${c.base}`);
}
await send('Emulation.setDeviceMetricsOverride', { width: 1280, height: 900, deviceScaleFactor: 1, mobile: false });

// 8. Snap mode shows the demo's end state, still.
await open('lang=en&theme=dark&snap=1', false);
s = await read();
expectState(s, DEMO_END, 5, 'snap');
if (s.running || s.spans !== 1) fail('snap mode is animating');

pass('site 02 Signals figure: the demo waits for the whole figure; fast clicks on both sides add one each and stay in sync; touch, keys, off screen, reduced motion and snap');
