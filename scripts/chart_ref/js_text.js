// JavaScript's own text for numbers (`String(x)`), and recharts 3.8.0's ticks over domains a few bits wide, as JSON:
// `node js_text.js <dir with package/lib> > js_text.json`. Every number goes as its 64 bits, in hex.
const path = require('path');
const m = require(path.join(process.argv[2], 'package/lib/util/scale/getNiceTickValues.js'));
const dv = new DataView(new ArrayBuffer(8));
const num = (b) => { dv.setBigUint64(0, b); return dv.getFloat64(0); };
const hex = (x) => { dv.setFloat64(0, x); return dv.getBigUint64(0).toString(16).padStart(16, '0'); };
// (the subnormals from the smallest up, five bit patterns round every 13th power of two, five round every 1000th
// power of ten: where the shortest text and the nearest of two as short part from a Double's longer text)
const seen = new Set();
const add = (b) => { if (b > 0n && b < 0x7ff0000000000000n) seen.add(b); };
for (let i = 1n; i <= 1024n; i++) add(i);
for (let k = 1n; k < 2047n; k += 13n) for (let d = -2n; d <= 2n; d++) add((k << 52n) + d);
for (let k = -300; k <= 300; k += 3) { dv.setFloat64(0, 10 ** k); const b = dv.getBigUint64(0); for (let d = -2n; d <= 2n; d++) add(b + d); }
const text = [...seen].map((b) => [b.toString(16).padStart(16, '0'), String(num(b))]);
// (domains between a Double and one a few bits from it, where a Double's text and JavaScript's part: 2^-24 and
// five found so far)
const ticks = [];
const near = (lo, hi, n) => ticks.push({ lo: hex(lo), hi: hex(hi), count: n,
  nice: m.getNiceTickValues([lo, hi], n, true).map(hex), fixed: m.getTickValuesFixedDomain([lo, hi], n, true).map(hex) });
for (const x of [2 ** -24, 8.209073602596753e-289, 6.142758149716505e-238, 6.256509672447191e-148, 5.316911983139664e36, 6.150157786156811e259]) {
  dv.setFloat64(0, x); const base = dv.getBigUint64(0);
  for (const shift of [-7n, -3n, -1n, 1n, 2n, 3n, 4n, 9n, 11n, 35n]) {
    const other = num(base + shift);
    for (const n of [3, 5, 7]) near(Math.min(x, other), Math.max(x, other), n);
  }
}
console.log(JSON.stringify({ text, ticks }));
