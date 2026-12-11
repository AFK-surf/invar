// d3-scale's scaleLinear, as recharts 3.8.0 carries it (victory-vendor's d3-scale), mapping and inverting the values
// chart_axis_test.pion holds, clamped or not: `node scale.cjs <dir with node_modules/victory-vendor>`.
const { scaleLinear } = require(require('path').resolve(process.argv[2], 'node_modules/victory-vendor/d3-scale'));
const dv = new DataView(new ArrayBuffer(8));
// (d3's `unknown`, `undefined`, written as NaN's bits: LinearScale's NaN)
const bits = (x) => (x === undefined ? '7ff8000000000000' : (dv.setFloat64(0, x), dv.getBigUint64(0).toString(16).padStart(16, '0')));
// numbers JSON cannot hold written as their text
const num = (k, x) => (typeof x === 'number' && (!Number.isFinite(x) || Object.is(x, -0)) ? (Object.is(x, -0) ? '-0' : String(x)) : x);
const show = (d0, d1, r0, r1, maps, inverts, clamp = false) => {
  const s = scaleLinear().domain([d0, d1]).range([r0, r1]).clamp(clamp);
  const at = (f) => (v) => [v, f(v), bits(f(v))];
  console.log(JSON.stringify({ domain: [d0, d1], range: [r0, r1], clamp, map: maps.map(at(s)), invert: inverts.map(at((p) => s.invert(p))) }, num));
};
show(0, 320, 175, 5, [0, 209, 320, -17, 1000], [175, 5, 90, 17.25]);
show(-37, 83, 0.1, 0.7, [0.3], [0.39999999999999997, 17.25]);
show(0, 1, 1e308, -1e308, [0.5, 0.25], []);
show(1, 1, 1.7e308, 1.7e308, [5], []);
show(0, 1, 1.7e308, 1.7e308, [], [3]);
show(1e308, 1.7e308, 3, 3, [], [3]);
show(-1e308, -1.7e308, 2, 2, [], [9]);
// a descending domain is turned ascending, its range's ends swapped with it
show(3, 0, 0, 10, [1], []);
show(0, 10, 3, 0, [], [1]);
show(1e16, 0, 1e16, 0, [1], []);
// widths: endless (divided as IEEE divides), NaN, past the largest Double, zero
show(0, Infinity, 0, 100, [1, Infinity], []);
show(NaN, 1, 0, 100, [0], []);
show(-1e308, 1e308, 0, 100, [0], []);
show(0, 100, -1e308, 1e308, [], [0]);
show(Infinity, Infinity, 0, 100, [1], []);
show(3, 3, 0, 100, [0], []);
// clamped: the value held to the domain before it maps, the inverted value after
show(0, 100, 300, 20, [-50, 250, 50, -0], [500, 160, -10], true);
show(100, 0, 0, 400, [-5, 105, 30], [450, -1, 200], true);
show(-0, 0, 0, 10, [-0, 0], [5], true);
show(0, -0, 0, 10, [], [20], true);
// a value that is no number: d3's `unknown` (undefined), a zero-width domain's middle not taken
show(3, 3, 0, 100, [NaN], [NaN]);
show(3, 3, 0, 100, [NaN], [], true);
