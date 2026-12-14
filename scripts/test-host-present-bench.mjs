#!/usr/bin/env node
// What web/host.js's H.present costs the main thread on a whiteboard-like scene (6k-17k instances under 10 liquid
// glass islands), against a recording WebGL2 stand-in: per frame, the time H.present takes (p50 / p95) and the bytes
// it hands bufferData and texSubImage2D, for a pan (every card moved, all drawn again), a hover (nothing changed:
// nothing told drawn again), one card's colour changed away from the glass, and one shape's pieces changed.
//
//   node scripts/test-host-present-bench.mjs [--host path/to/host.js] [--frames 120] [--json]
//
// Run it with `--host` pointed at another copy of host.js (a `git show <rev>:web/host.js` saved aside) to compare.
import { makeHost, whiteboard, presentQuiet, presentDamaged } from './test-host-present-lib.mjs';
import { performance } from 'node:perf_hooks';

const args = process.argv.slice(2);
const opt = (name, dflt) => {
  const i = args.indexOf(name);
  return i >= 0 ? args[i + 1] : dflt;
};
const hostPath = opt('--host', null);
const frames = Number(opt('--frames', '120'));
const json = args.includes('--json');

const sizes = [
  { name: '6k', glyphs: 14 },
  { name: '11k', glyphs: 28 },
  { name: '17k', glyphs: 44 },
  // (shapes of 600 pieces: 12k rows of them, 2.9 MB)
  { name: '29k', glyphs: 44, segsPer: 600 },
];
// (the card recoloured and the shape edited: on screen, away from the glass; their boxes, whiteboard's grid)
const TINT = 47, EDIT = 48;
const cardBox = (e) => [20 + (e % 22) * 130, 30 + Math.floor(e / 22) * 110, 116, 92];

function pct(xs, p) {
  const s = [...xs].sort((a, b) => a - b);
  return s[Math.min(s.length - 1, Math.floor(p * s.length))];
}

function run(size, scenario) {
  const host = makeHost(hostPath ? { hostPath, shared: true } : { shared: true });
  const { H, gl } = host;
  const wb = (o = {}) => whiteboard({ glyphs: size.glyphs, segsPer: size.segsPer, ...o });
  const base = wb();
  // (the first frames drawn whole, the slots and the partial canvas made)
  presentDamaged(H, base);
  presentDamaged(H, base, [[0, 0, 1, 1]]);
  presentDamaged(H, base, [[0, 0, 1, 1]]);
  const pans = scenario === 'pan' ? Array.from({ length: frames + 10 }, (_, i) => wb({ pan: (i + 1) * 3 })) : null;
  const tints = scenario === 'local' ? [wb({ tint: TINT }), base] : null;
  const edits = scenario === 'edit' ? [wb({ edit: EDIT }), base] : null;
  const times = [];
  let bd = 0, ts = 0, blits = 0, draws = 0;
  for (let f = 0; f < frames + 10; f++) {
    gl.reset();
    const t0 = performance.now();
    if (scenario === 'pan') presentDamaged(H, pans[f]);
    else if (scenario === 'hover') presentQuiet(H, base);
    else if (scenario === 'local') presentDamaged(H, tints[f & 1], [cardBox(TINT)]);
    else if (scenario === 'edit') presentDamaged(H, edits[f & 1], [cardBox(EDIT)]);
    const dt = performance.now() - t0;
    if (f < 10) continue;
    times.push(dt);
    bd += gl.stats.bufferData + gl.stats.bufferSubData + gl.stats.inst + gl.stats.instOne;
    ts += gl.stats.texSub;
    blits += gl.stats.blits;
    draws += gl.stats.draws;
  }
  // (every scenario but the one told unchanged draws something each frame)
  if (scenario !== 'hover' && draws < frames) throw new Error(`${size.name} ${scenario}: ${draws} draws in ${frames} frames`);
  return {
    size: size.name, n: base.n, scenario,
    p50: pct(times, 0.5), p95: pct(times, 0.95),
    bufferMB: bd / frames / 1048576, segsMB: ts / frames / 1048576, blits: blits / frames, draws: draws / frames,
  };
}

const rows = [];
for (const size of sizes) {
  for (const scenario of ['pan', 'hover', 'local', 'edit']) rows.push(run(size, scenario));
}
if (json) {
  console.log(JSON.stringify({ host: hostPath || 'web/host.js', frames, rows }, null, 2));
} else {
  console.log(`host: ${hostPath || 'web/host.js'}  frames: ${frames}`);
  console.log('size  inst    scenario  p50 ms   p95 ms   buffer MB/f  segs MB/f  blits/f  draws/f');
  for (const r of rows) {
    console.log(`${r.size.padEnd(5)} ${String(r.n).padEnd(7)} ${r.scenario.padEnd(9)} ${r.p50.toFixed(3).padStart(7)}  ${r.p95.toFixed(3).padStart(7)}  ${r.bufferMB.toFixed(3).padStart(11)}  ${r.segsMB.toFixed(3).padStart(9)}  ${r.blits.toFixed(1).padStart(7)}  ${r.draws.toFixed(0).padStart(7)}`);
  }
}
