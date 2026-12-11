const path = require('path');
const root = process.argv[2];
const modPath = path.join(root, 'package/lib/util/scale/getNiceTickValues.js');
let m = require(modPath);
// (a call that overflows the stack leaves decimal.js-light's module state broken: load it all afresh after one)
const fresh = () => { for (const k of Object.keys(require.cache)) delete require.cache[k]; m = require(modPath); };
// (numbers JSON cannot carry, and −0, as text)
const keep = (k, v) => (typeof v === 'number' && (Object.is(v, -0) || !Number.isFinite(v)) ? (Object.is(v, -0) ? '-0' : String(v)) : v);
const cases = [];
const ranges = [[0,305],[0,446],[0,454],[0,410],[0,1],[0,0.97],[0.03,0.97],[-37,83],[-305,0],[0,0],[5,5],[0.5,0.5],[0.03,0.03],[1e-7,3e-7],[12,13],[0,9],[0,10],[0,99],[0,100],[0,1000],[0,1234567],[100,200],[-1,1],[-0.5,0.25],[1.5,1.5],[0,186],[0,305.5],[73,305],[-2.5,7.25],[1000000,1000005],[-10,1000],[-1000,10],[-3,997],[-250,4000],[-0.2,9.7],
  // past a 32-bit whole number, and digits decimal.js-light keeps where a Double does not
  [0,1e10],[0,3e9],[4e9,5e9],[1e-18,1],[1e-35,1],[0.9999999999999999,1.0000000000000002],[-1e-20,1],[0.49999999999999994,2],[-0.25,2],
  [0.1,0.30000000000000004],[1e-20,1],[1e-19,1],[0.12345678901234566,1],[123456789.12345679,123456790],[1e20,100000000000000070000],[-1e15,1000000000000001],[1e-300,1e300],
  // just short of a power of ten (the logarithm's 20 digits read as the power), and far ends
  [0,999.9999999999999],[0,99.99999999999999],[0.09999999999999999,0.1],[0,9.999999999999999e-8],[0,1.7e308],[-1.7e308,1.7e308],
  [0,5e-324],[5e-324,1e-323],[-3e-7,-1e-7],[0,Infinity],[-Infinity,3],[NaN,5],
  // one value, and the signs of zero
  [-0,0],[0,-0],[-0,-0],[-0.5,-0.5],[-0.3,-0.3],[0.3,0.3],[1e21,1e21],[-7,-7]];
for (const r of ranges) for (const tc of [0,1,2,3,5,6,7,11]) for (const ad of [true,false]) for (const mode of ['auto','snap125']) {
  const run = (f) => { try { return f(); } catch (e) { fresh(); return 'ERROR ' + e.constructor.name; } };
  cases.push({ min: r[0], max: r[1], tickCount: tc, allowDecimals: ad, mode, nice: run(() => m.getNiceTickValues(r, tc, ad, mode)), fixed: run(() => m.getTickValuesFixedDomain(r, tc, ad, mode)) });
}
console.log(JSON.stringify(cases, keep));
