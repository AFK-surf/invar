// Draw recharts' BarChart in jsdom and print each bar's rectangle path and the axis ticks.
const path = require('path');
const root = process.argv[2];
const req = (m) => require(path.join(root, 'node_modules', m));
const { JSDOM } = req('jsdom');
const dom = new JSDOM('<!doctype html><html><body><div id="r"></div></body></html>', { pretendToBeVisual: true });
global.window = dom.window; global.document = dom.window.document; global.navigator = dom.window.navigator;
global.HTMLElement = dom.window.HTMLElement; global.SVGElement = dom.window.SVGElement; global.getComputedStyle = dom.window.getComputedStyle;
global.requestAnimationFrame = (f) => setTimeout(() => f(Date.now()), 0); global.cancelAnimationFrame = clearTimeout;
global.ResizeObserver = class { observe() {} unobserve() {} disconnect() {} };
global.IS_REACT_ACT_ENVIRONMENT = true;
const React = req('react'); const { createRoot } = req('react-dom/client'); const { act } = React;
const R = req('recharts');
const data = [
  { month: 'January', desktop: 186, mobile: 80 }, { month: 'February', desktop: 305, mobile: 200 },
  { month: 'March', desktop: 237, mobile: 120 }, { month: 'April', desktop: 73, mobile: 190 },
  { month: 'May', desktop: 209, mobile: 130 }, { month: 'June', desktop: 214, mobile: 140 },
];
const h = React.createElement;
async function draw(name, width, height, axis) {
  const el = document.getElementById('r');
  const root = createRoot(el);
  await act(async () => {
    root.render(h(R.BarChart, { width, height, data, accessibilityLayer: true },
      axis ? h(R.XAxis, { dataKey: 'month', tickLine: false, tickMargin: 10, axisLine: false, tickFormatter: (v) => v.slice(0, 3) }) : null,
      h(R.Bar, { dataKey: 'desktop', fill: '#2563eb', radius: 4, isAnimationActive: false }),
      h(R.Bar, { dataKey: 'mobile', fill: '#60a5fa', radius: 4, isAnimationActive: false })));
  });
  await act(async () => { await new Promise((r) => setTimeout(r, 50)); });
  const rects = [...el.querySelectorAll('.recharts-bar-rectangle path')].map((p) => ({ d: p.getAttribute('d'), x: p.getAttribute('x'), y: p.getAttribute('y'), w: p.getAttribute('width'), h: p.getAttribute('height') }));
  const ticks = [...el.querySelectorAll('.recharts-cartesian-axis-tick text')].map((t) => ({ x: t.getAttribute('x'), y: t.getAttribute('y'), text: t.textContent }));
  console.log(JSON.stringify({ name, width, height, rects, ticks }));
  await act(async () => root.unmount());
}
(async () => { await draw('bars', 500, 200, false); await draw('bars-axis', 500, 200, true); await draw('bars-narrow', 323, 180, false); })();
