const path = require('path');
const root = process.argv[2];
const { combineAllBarPositions } = require(path.join(root, 'node_modules/recharts/lib/state/selectors/combiners/combineAllBarPositions.js'));
const keep = (k, v) => (typeof v === 'number' && (Object.is(v, -0) || !Number.isFinite(v)) ? (Object.is(v, -0) ? '-0' : String(v)) : v);
const out = [];
const take = (band, n, barGap, cat, maxBar, sizes, edge) => {
  const sizeList = Array.from({ length: n }, (_, i) => ({ stackId: undefined, dataKeys: ['k' + i], barSize: sizes ? sizes[i] : undefined }));
  const r = combineAllBarPositions(sizeList, maxBar, barGap, cat, band, band, undefined);
  out.push({ band, n, barGap, cat, maxBar: maxBar === undefined ? null : maxBar, sizes: sizes || null, edge, pos: r ? r.map((p) => [p.position.offset, p.position.size]) : null });
};
const bands = [81.66666666666667, 81.6, 51.8, 10, 3, 1.5, 0.8, 200, 33.333333333333336];
const gaps = [4, '10%', 0, '0%', '25%', 12];
const cats = ['10%', '20%', 0, 5, '0%', '45%', 30];
for (const band of bands) for (const n of [1, 2, 3, 5]) for (const barGap of gaps) for (const cat of cats) for (const maxBar of [undefined, 8, 1000]) for (const sized of [false, true]) {
  take(band, n, barGap, cat, maxBar, sized ? Array.from({ length: n }, (_, i) => 6 + i * 3) : null, false);
}
// lengths JavaScript overflows or that are no number, and sizes that are not all numbers
for (const band of [80, 81.66666666666667, 3]) for (const n of [1, 2, 3]) {
  for (const [barGap, cat] of [[4, '1e308%'], ['1e308%', '10%'], [4, '-10%'], [-4, '10%'], [Infinity, '10%'], [-Infinity, '10%'], [NaN, '10%'], [4, NaN], [4, 'NaN%'], [4, Infinity], [4, 1e308]]) take(band, n, barGap, cat, undefined, null, true);
  for (const maxBar of [-0, 0, NaN, Infinity, -5]) take(band, n, 4, '10%', maxBar, null, true);
  for (const sizes of [[6, NaN, 9], [6, Infinity, 9], [6, -3, 9], [1e308, 1e308, 1e308], [6]]) take(band, n, 4, '10%', undefined, sizes.slice(0, Math.max(1, Math.min(n, sizes.length))), true);
}
// bands of no width either way (Math.min's −0 below +0), and past 2^31 (`>> 0` wraps)
for (const band of [0, -0, 5e9, 1e10]) for (const n of [1, 2]) for (const maxBar of [undefined, -0, 0]) take(band, n, 4, '10%', maxBar, null, true);
for (const n of [1, 2]) for (const maxBar of [undefined, -0, 0]) take(-0, n, 4, '-10%', maxBar, null, true);
console.log(JSON.stringify(out, keep));
