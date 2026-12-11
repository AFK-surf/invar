const path = require('path');
const root = process.argv[2];
const { scaleBand } = require(path.join(root, 'node_modules/victory-vendor/d3-scale'));
const keep = (k, v) => (typeof v === 'number' && (Object.is(v, -0) || !Number.isFinite(v)) ? (Object.is(v, -0) ? '-0' : String(v)) : v);
const out = [];
const take = (a, b, n, pi, po, al, round) => {
  const s = scaleBand().domain(Array.from({ length: n }, (_, i) => 'c' + i)).range([a, b]).paddingInner(pi).paddingOuter(po).align(al).round(round);
  out.push({ a, b, n, pi, po, al, round, starts: s.domain().map((d) => s(d)), bw: s.bandwidth() });
};
for (const [a, b] of [[5, 495], [0, 300], [495, 5], [12.5, 333.3], [0, 7]]) for (const n of [1, 2, 6, 30]) for (const pi of [0, 0.1, 0.5]) for (const po of [0, 0.25, 1]) for (const al of [0, 0.5, 1]) for (const round of [false, true]) take(a, b, n, pi, po, al, round);
// paddings d3 lets through (below 0, an inner one past 1 held to 1) and an align it holds to 0 … 1
for (const [a, b] of [[0, 100], [5, 495], [100, 0]]) for (const n of [1, 2, 6]) for (const [pi, po] of [[-0.5, 0], [0, -0.25], [-0.2, -0.1], [1.5, 0], [1, 0.5], [0.3, 2]]) for (const al of [-1, 0.5, 2]) for (const round of [false, true]) take(a, b, n, pi, po, al, round);
console.log(JSON.stringify(out, keep));
