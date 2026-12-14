#!/usr/bin/env node
// The browser runtime (web/pion_wasm_rt_web.mjs, served as web/pion_wasm_rt_web.min.mjs) keeps up with the runtime
// imports pionc emits for wasm32: a module importing `pion_rt_trim_thread`, `pion_rt_allocator_stats`,
// `pion_str_slice_to_double` or `pion_strbuf_push_double` links (no `WebAssembly.LinkError`) under both files, the two
// files offer the same `pion_rt` keys, and those four behave as upstream's runtime does (shortest round-trip Double
// text, strict decimal parse of a substring with `okOut`, a no-op trim, zeroed allocator counters). No pionc needed:
// the module is assembled here, the strings and builders live in a real `WebAssembly.Memory`.
import assert from "node:assert/strict";
import fs from "node:fs";
import path from "node:path";
import * as full from "../web/pion_wasm_rt_web.mjs";
import * as min from "../web/pion_wasm_rt_web.min.mjs";

const root = path.resolve(import.meta.dirname, "..");
const SYMS = ["pion_rt_trim_thread", "pion_rt_allocator_stats", "pion_str_slice_to_double", "pion_strbuf_push_double"];

// --- the two files: same pion_rt keys, the four present ---
const keysOf = (m) => Object.keys(m.createPionRuntime({}).imports.pion_rt).sort();
const fullKeys = keysOf(full), minKeys = keysOf(min);
assert.deepEqual(minKeys, fullKeys, "pion_wasm_rt_web.min.mjs and pion_wasm_rt_web.mjs offer different pion_rt imports");
for (const s of SYMS) assert.ok(fullKeys.includes(s), `pion_rt.${s} missing from the browser runtime`);
assert.equal(min.PION_WASM_RT_ABI, full.PION_WASM_RT_ABI, "runtime ABI differs between the two files");
// (the dist page imports the .min file: it must not lag the readable one)
assert.equal(fs.readFileSync(path.join(root, "web/pion_wasm_rt_web.min.mjs"), "utf8").includes("pion_strbuf_push_double"), true);

// --- a wasm32 module importing the four with pionc's signatures (pointers and slice bounds i64, the
// allocator_stats count i32, Double f64) ---
const I32 = 0x7f, I64 = 0x7e, F64 = 0x7c;
const leb = (n) => { const o = []; do { let b = n & 0x7f; n >>>= 7; if (n) b |= 0x80; o.push(b); } while (n); return o; };
const vec = (items) => [...leb(items.length), ...items.flat()];
const str = (s) => [...leb(s.length), ...Buffer.from(s)];
const section = (id, body) => [id, ...leb(body.length), ...body];
const types = [[], [I64, I32], [I64, I64, I64, I64], [I64, F64]];
const results = [[], [], [F64], []];
const typeSec = section(1, vec(types.map((p, i) => [0x60, ...vec(p.map((t) => [t])), ...vec(results[i].map((t) => [t]))])));
const importSec = section(2, vec(SYMS.map((s, i) => [...str("pion_rt"), ...str(s), 0x00, i])));
const funcSec = section(3, vec([0, 1, 2, 3].map((i) => [i])));
const names = ["trim", "stats", "slice", "push"];
const exportSec = section(7, vec(names.map((n, i) => [...str(n), 0x00, 4 + i])));
const body = (i) => { const b = [0x00, ...types[i].flatMap((_, k) => [0x20, k]), 0x10, i, 0x0b]; return [b.length, ...b]; };
const codeSec = section(10, vec([0, 1, 2, 3].map(body)));
const wasm = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, ...typeSec, ...importSec, ...funcSec, ...exportSec, ...codeSec]);
const mod = await WebAssembly.compile(wasm);
assert.deepEqual(WebAssembly.Module.imports(mod).map((i) => i.name), SYMS);

async function check(label, m) {
  const rt = m.createPionRuntime({});
  let inst;
  try { inst = await WebAssembly.instantiate(mod, rt.imports); }
  catch (e) { assert.fail(`${label}: instantiating a module importing the four failed: ${e}`); }
  const memory = new WebAssembly.Memory({ initial: 4 }); // __heap_base defaults to 0x30000
  rt.bindExports({ memory });
  const x = inst.exports;
  const dv = () => new DataView(memory.buffer);
  const scratch = 0x100; // below the heap: okOut / stats slots

  // pion_str_slice_to_double(str, start, end, okOut)
  const parse = (s, a, b) => {
    const p = rt.mkStr(s);
    dv().setInt32(scratch, 7, true);
    const v = x.slice(BigInt(p), BigInt(a), BigInt(b), BigInt(scratch));
    return [v, dv().getInt32(scratch, true)];
  };
  const ok = (s, a, b, want) => { const [v, k] = parse(s, a, b); assert.equal(k, 1, `${label}: ${JSON.stringify(s)}[${a}:${b}] ok`); assert.ok(Object.is(v, want), `${label}: ${JSON.stringify(s)}[${a}:${b}] = ${v}, want ${want}`); };
  const bad = (s, a, b) => { const [v, k] = parse(s, a, b); assert.equal(k, 0, `${label}: ${JSON.stringify(s)}[${a}:${b}] must fail`); assert.equal(v, 0); };
  ok("3.25", 0, 4, 3.25);
  ok("-17.5", 0, 5, -17.5);
  ok("+.5", 0, 3, 0.5);
  ok("6.02e23", 0, 7, 6.02e23);
  ok("1E-7", 0, 4, 1e-7);
  ok("-0", 0, 2, -0);
  ok("x=12.5;y", 2, 6, 12.5);       // interior substring
  ok("12.5e3", 0, 4, 12.5);         // prefix only: the exponent is outside [0, 4)
  ok("0.1+0.2", 4, 7, 0.2);         // suffix
  bad("abc", 0, 3);
  bad("", 0, 0);
  bad(" 1.5", 0, 4);                // no trimming
  bad("1.5x", 0, 4);
  bad("1e", 0, 2);
  bad("Infinity", 0, 8);
  bad("NaN", 0, 3);
  bad("0x10", 0, 4);
  bad("1.5", 2, 1);                 // end < start
  bad("1.5", 0, 4);                 // end past the string
  bad("1.5", -1, 2);                // negative start
  { dv().setInt32(scratch, 7, true); assert.equal(x.slice(0n, 0n, 0n, BigInt(scratch)), 0); assert.equal(dv().getInt32(scratch, true), 0, `${label}: null string fails`); }
  assert.equal(x.slice(BigInt(rt.mkStr("2.5")), 0n, 3n, 0n), 2.5, `${label}: null okOut is allowed`);

  // pion_strbuf_push_double(sb, v): shortest round-trip text, appended
  const imp = rt.imports.pion_rt;
  const pushed = (vals) => {
    const sb = imp.pion_strbuf_new(0n);
    for (const v of vals) x.push(BigInt(sb), v);
    return rt.readStr(imp.pion_strbuf_to_str(sb));
  };
  const cases = [
    [1.5, "1.5"], [-0.25, "-0.25"], [100, "100"], [0, "0"], [-0, "-0"], [42, "42"],
    [0.1 + 0.2, "0.30000000000000004"], [1e21, "1e+21"], [1e16, "1e+16"], [123456789012345680000, "1.2345678901234568e+20"],
    [1e-7, "1e-7"], [1.5e-10, "1.5e-10"], [0.00001, "0.00001"], [9007199254740993, "9007199254740992"],
    [NaN, "nan"], [Infinity, "inf"], [-Infinity, "-inf"],
  ];
  for (const [v, want] of cases) assert.equal(pushed([v]), want, `${label}: push_double(${v})`);
  for (const [v] of cases) if (Number.isFinite(v)) assert.ok(Object.is(Number(pushed([v])), v), `${label}: ${v} round-trips`);
  assert.equal(pushed([1, -2.5, 3e30]), "1-2.53e+30", `${label}: appends`);
  { // growth past the initial 64-byte buffer keeps earlier text
    const vals = Array.from({ length: 40 }, (_, i) => i + 0.5);
    assert.equal(pushed(vals), vals.map(String).join(""), `${label}: grows`);
  }
  // pion_double_to_str shares the format
  assert.equal(rt.readStr(imp.pion_double_to_str(0.1 + 0.2)), "0.30000000000000004");

  // pion_rt_trim_thread: nothing to trim off-thread in the browser, returns
  assert.equal(x.trim(), undefined);
  // pion_rt_allocator_stats(out, count): every requested counter zeroed, nothing past count touched
  for (let i = 0; i < 6; i++) dv().setBigInt64(scratch + i * 8, -1n, true);
  x.stats(BigInt(scratch), 5);
  for (let i = 0; i < 5; i++) assert.equal(dv().getBigInt64(scratch + i * 8, true), 0n, `${label}: stats[${i}]`);
  assert.equal(dv().getBigInt64(scratch + 40, true), -1n, `${label}: stats wrote past count`);
  x.stats(0n, 5); // null: no-op
  for (const n of [0, -1, -2147483648]) { // empty or negative count: nothing written
    x.stats(BigInt(scratch), n);
    assert.equal(dv().getBigInt64(scratch + 40, true), -1n, `${label}: stats(count=${n}) wrote`);
  }
  dv().setBigInt64(scratch, -1n, true); x.stats(BigInt(scratch), 0);
  assert.equal(dv().getBigInt64(scratch, true), -1n, `${label}: stats(count=0) wrote slot 0`);
}

await check("pion_wasm_rt_web.mjs", full);
await check("pion_wasm_rt_web.min.mjs", min);
console.log(`web runtime sync: ${fullKeys.length} pion_rt imports in both files; ${SYMS.join(", ")} link and behave`);
