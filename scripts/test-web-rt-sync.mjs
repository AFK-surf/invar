#!/usr/bin/env node
// The browser runtime (web/pion_wasm_rt_web.mjs, served as web/pion_wasm_rt_web.min.mjs) keeps up with the runtime
// imports pionc emits for wasm32: a module importing `pion_rt_trim_thread`, `pion_rt_allocator_stats`, `pion_rt_allocator_slab_classes`,
// `pion_str_slice_to_double` or `pion_strbuf_push_double` links (no `WebAssembly.LinkError`) under both files, the two
// files offer the same `pion_rt` keys, and these imports behave as upstream's runtime does (shortest round-trip Double
// text, strict decimal parse of a substring with `okOut`, a no-op trim, zeroed allocator counters, no slab classes). No pionc needed:
// the module is assembled here, the strings and builders live in a real `WebAssembly.Memory`.
import assert from "node:assert/strict";
import fs from "node:fs";
import path from "node:path";
import * as full from "../web/pion_wasm_rt_web.mjs";
import * as min from "../web/pion_wasm_rt_web.min.mjs";
import { attachHostBridge } from "../web/pion_host_bridge.mjs";

const root = path.resolve(import.meta.dirname, "..");
const SYMS = ["pion_rt_trim_thread", "pion_rt_allocator_stats", "pion_str_slice_to_double", "pion_strbuf_push_double", "pion_rt_allocator_slab_classes", "__pion_rt_abi_v6"];

// --- the two files: same pion_rt keys, all tested imports present ---
const keysOf = (m) => Object.keys(m.createPionRuntime({}).imports.pion_rt).sort();
const fullKeys = keysOf(full), minKeys = keysOf(min);
assert.deepEqual(minKeys, fullKeys, "pion_wasm_rt_web.min.mjs and pion_wasm_rt_web.mjs offer different pion_rt imports");
for (const s of SYMS) assert.ok(fullKeys.includes(s), `pion_rt.${s} missing from the browser runtime`);
assert.equal(full.PION_WASM_RT_ABI, 6);
assert.ok(!fullKeys.includes("__pion_rt_abi_v5"));
assert.equal(min.PION_WASM_RT_ABI, full.PION_WASM_RT_ABI, "runtime ABI differs between the two files");
// (the dist page imports the .min file: it must not lag the readable one)
assert.equal(fs.readFileSync(path.join(root, "web/pion_wasm_rt_web.min.mjs"), "utf8").includes("pion_strbuf_push_double"), true);

// --- a wasm32 module importing SYMS with pionc's signatures (pointers and slice bounds i64, the
// allocator counts i32, Double f64) ---
const I32 = 0x7f, I64 = 0x7e, F64 = 0x7c;
const leb = (n) => { const o = []; do { let b = n & 0x7f; n >>>= 7; if (n) b |= 0x80; o.push(b); } while (n); return o; };
const vec = (items) => [...leb(items.length), ...items.flat()];
const str = (s) => [...leb(s.length), ...Buffer.from(s)];
const section = (id, body) => [id, ...leb(body.length), ...body];
const types = [[], [I64, I32], [I64, I64, I64, I64], [I64, F64], [I64, I32], []];
const results = [[], [], [F64], [], [I32], []];
const typeSec = section(1, vec(types.map((p, i) => [0x60, ...vec(p.map((t) => [t])), ...vec(results[i].map((t) => [t]))])));
const importSec = section(2, vec(SYMS.map((s, i) => [...str("pion_rt"), ...str(s), 0x00, i])));
const funcSec = section(3, vec(SYMS.map((_, i) => [i])));
const names = ["trim", "stats", "slice", "push", "slabs", "abi"];
const exportSec = section(7, vec(names.map((n, i) => [...str(n), 0x00, SYMS.length + i])));
const body = (i) => { const b = [0x00, ...types[i].flatMap((_, k) => [0x20, k]), 0x10, i, 0x0b]; return [b.length, ...b]; };
const codeSec = section(10, vec(SYMS.map((_, i) => body(i))));
const wasm = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, ...typeSec, ...importSec, ...funcSec, ...exportSec, ...codeSec]);
const mod = await WebAssembly.compile(wasm);
assert.deepEqual(WebAssembly.Module.imports(mod).map((i) => i.name), SYMS);

async function check(label, m) {
  const rt = m.createPionRuntime({});
  let inst;
  try { inst = await WebAssembly.instantiate(mod, rt.imports); }
  catch (e) { assert.fail(`${label}: instantiating a module importing SYMS failed: ${e}`); }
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

  const imp = rt.imports.pion_rt;
  x.abi();
  // ABI v6 encodes the owned slots as ~mask. Keep an extra reference to
  // each child so we can inspect the local count after dropping the parent.
  const parent = imp.pion_alloc(31 * 8, 0, ~0b101n);
  const children = [0, 1, 2].map((slot) => {
    const child = imp.pion_alloc(8, 0, 0n);
    imp.pion_rc_inc(child);
    dv().setBigInt64(Number(parent) + slot * 8, child, true);
    return child;
  });
  imp.pion_rc_dec(parent);
  const localCount = (ptr) => dv().getUint32(Number(ptr) - 24 + 4, true);
  assert.deepEqual(children.map(localCount), [1, 2, 1], label + ": tagged slot drop mask");
  imp.pion_rc_dec(children[1]);
  children.forEach((child) => imp.pion_rc_dec(child));

  // pion_strbuf_push_double(sb, v): shortest round-trip text, appended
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
  assert.equal(x.slabs(BigInt(scratch), 5), 0, `${label}: no browser slab classes`);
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

// --- Link the legacy host API, direct browser methods and new dispatchers through a real
// wasm32 boundary with pionc's exact ABI (`Ptr`/`Int64`/`UInt64` as i64/BigInt, `Int`/`Bool` as i32, `Double` as f64).
// Catches JS bridge stubs returning a Number (`0`) for an i64 (`Ptr`) result (`TypeError: Cannot convert 0 to a BigInt`)
// or passing a BigInt pointer directly to a TypedArray constructor (`TypeError: Cannot convert a BigInt value to a number`).
const F32 = 0x7d;
const pionToWasm = (ty, sym) => {
  if (ty === "Ptr" || ty === "Int64" || ty === "UInt64") return I64;
  if (ty === "Int" || ty === "Bool" || ty === "UInt") return I32;
  if (ty === "Double") return F64;
  if (ty === "Float") return F32;
  assert.fail(`unmapped Pion extern type ${ty} in ${sym}`);
};
const read = (file) => fs.readFileSync(path.join(root, "packages", file), "utf8");
const fields = (s) => s.split(",").map(p => p.trim()).filter(Boolean);
function importsOf(source) {
  const declarations = /extern\s+"C"\s+fn\s+\w+\s*\(([^)]*)\)\s*->\s*(\w+)\s*=\s*"((?:invar_hostapi_|mb_web_)\w+)"/g;
  return Array.from(source.matchAll(declarations), ([, args, result, sym]) => {
    const params = fields(args).map(p => pionToWasm(p.split(/\s*:\s*/)[1], sym));
    const ret = result === "Unit" ? [] : [pionToWasm(result, sym)];
    return { sym, params, ret };
  });
}
// Keep the stubs for older clients linkable even after moving prewarm into Wasm.
const hostapiDecls = importsOf(read("hostapi/src/invar_ext.pion") + read("hostapi/src/bridge_native.pion"));
const controlSrc = read("host_web/src/control.pion") + read("hostapi/src/bridge_wasm.pion");
const webDecls = importsOf(read("host_web/src/host_web.pion") + controlSrc);
// 34 direct browser calls and 13 dispatchers leave room for an app, its
// runtime and GPU imports before the first eight defined functions hit 128.
assert.ok(webDecls.length <= 47, `too many browser host imports: ${webDecls.length}`);
for (const hot of [
  "now", "native_pointing", "env", "event_time", "mods_held", "menu_kept", "shape", "glyph",
  "present", "layer_render", "layer_read_rgba", "layer_upload_rgba", "gpu3d_pass_run",
  "atlas_put", "shader_run", "mesh_draw_batch",
]) {
  assert.ok(webDecls.some(d => d.sym === "mb_web_" + hot), `${hot} must stay direct`);
}
const allDecls = [...hostapiDecls, ...webDecls];
assert.ok(hostapiDecls.length >= 30, `expected >= 30 invar_hostapi_* externs, found ${hostapiDecls.length}`);

const hTypeSec = section(
  1,
  vec(allDecls.map((d) => [0x60, ...vec(d.params.map((t) => [t])), ...vec(d.ret.map((t) => [t]))])),
);
const hImportSec = section(2, vec(allDecls.map((d, i) => [...str("pion_rt"), ...str(d.sym), 0x00, ...leb(i)])));
const hFuncSec = section(3, vec(allDecls.map((_, i) => [...leb(i)])));
const hExportSec = section(
  7,
  vec(allDecls.map((d, i) => [...str(d.sym), 0x00, ...leb(allDecls.length + i)])),
);
const hCodeSec = section(
  10,
  vec(
    allDecls.map((d, i) => {
      const b = [0x00, ...d.params.flatMap((_, k) => [0x20, ...leb(k)]), 0x10, ...leb(i), 0x0b];
      return [...leb(b.length), ...b];
    }),
  ),
);
const hWasm = new Uint8Array([
  0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
  ...hTypeSec, ...hImportSec, ...hFuncSec, ...hExportSec, ...hCodeSec,
]);
const hMod = await WebAssembly.compile(hWasm);

async function checkHostapiBridge(label, m) {
  const prevHost = globalThis.__mbhost;
  const logged = [];
  const released = [];
  let woke = 0;
  globalThis.__mbhost = {
    requestFrame() { woke++; },
    log(s) { logged.push(s); },
    pickRelease(id) { released.push(id); },
    keepWhere(id) {
      if (id === 7) return "report-报告.txt";
      if (id === 8) return "x".repeat(4096);
      return "";
    },
  };
  try {
    const rt = m.createPionRuntime({});
    attachHostBridge(rt);
    const inst = await WebAssembly.instantiate(hMod, rt.imports);
    const memory = new WebAssembly.Memory({ initial: 4 });
    rt.bindExports({ memory });
    const x = inst.exports;
    const dv = () => new DataView(memory.buffer);
    const scratch = 0x100;

    for (const d of hostapiDecls) {
      const args = d.params.map((t) => (t === I64 ? 0n : 0));
      if (d.sym === "invar_hostapi_call_native_pk_read") {
        dv().setInt32(scratch, 7, true);
        dv().setInt32(scratch + 4, 9, true);
        args[3] = BigInt(scratch);
      } else if (d.sym === "invar_hostapi_call_native_log") {
        const msg = Buffer.from("hi-wasm");
        new Uint8Array(memory.buffer, scratch + 32, msg.length).set(msg);
        args[0] = BigInt(scratch + 32);
        args[1] = BigInt(msg.length);
      } else if (d.sym === "invar_hostapi_call_native_pk_release") {
        args[0] = 42;
      }
      const res = x[d.sym](...args);
      if (d.ret.length === 1 && d.ret[0] === I64) {
        assert.equal(typeof res, "bigint", `${label}: ${d.sym} must return bigint across wasm i64 boundary`);
      }
    }

    assert.equal(x.invar_hostapi_get_native_wake(), 0n, `${label}: get_native_wake`);
    assert.equal(x.invar_hostapi_get_native_log(), 0n, `${label}: get_native_log`);
    assert.equal(x.invar_hostapi_get_native_pk_read(), 0n, `${label}: get_native_pk_read`);
    assert.equal(x.invar_hostapi_get_native_pk_release(), 0n, `${label}: get_native_pk_release`);
    assert.equal(x.invar_hostapi_get_native_idle(), 0n, `${label}: get_native_idle`);
    assert.equal(x.invar_hostapi_get_native_capture_prewarm(), 0n, `${label}: get_native_capture_prewarm`);
    assert.equal(x.invar_hostapi_get_native_shape(), 0n, `${label}: get_native_shape`);
    assert.equal(x.invar_hostapi_test_shape_cb_ptr(), 0n, `${label}: test_shape_cb_ptr`);
    assert.equal(x.invar_hostapi_env_get(0n, 0n, 0n, 0n), -1n, `${label}: env_get`);
    assert.equal(x.invar_hostapi_call_native_idle(), -1, `${label}: call_native_idle`);
    x.invar_hostapi_call_native_capture_prewarm();
    assert.equal(x.invar_hostapi_call_native_shape(0n, 0n, 14.0, 400, 0, 0n, 0, 0), -1, `${label}: call_native_shape`);
    assert.equal(dv().getInt32(scratch, true), -1, `${label}: call_native_pk_read writes meta[0] = -1`);
    assert.equal(dv().getInt32(scratch + 4, true), 0, `${label}: call_native_pk_read writes meta[1] = 0`);
    assert.equal(x.invar_hostapi_call_native_pk_read(1, 0n, 16n, 0n), 0n, `${label}: call_native_pk_read null meta`);
    assert.deepEqual(logged, ["hi-wasm"], `${label}: call_native_log forwarded UTF-8`);
    assert.equal(woke, 1, `${label}: call_native_wake requested frame`);
    assert.deepEqual(released, [42], `${label}: call_native_pk_release forwarded id`);

    // A missing keep handler must still write "handled" and return the
    // original error code. Exercise the dispatcher with real Wasm memory.
    const file = x.invar_hostapi_dispatch_file;
    const flag = BigInt(scratch);
    dv().setInt32(scratch, 0, true);
    assert.equal(file(4, 77, flag, 0n, 0n, 0n, 0n), 3);
    assert.equal(dv().getInt32(scratch, true), 1);
    const name = Buffer.from("报告.txt");
    new Uint8Array(memory.buffer, scratch + 32, name.length).set(name);
    globalThis.__mbhost.keepBegin = (title, mime, way) => {
      assert.deepEqual([title, mime, way], ["报告.txt", "", 2]);
      return -7;
    };
    dv().setInt32(scratch, 0, true);
    assert.equal(file(1, 2, flag, flag + 32n, BigInt(name.length), 0n, 0n), -7);
    assert.equal(dv().getInt32(scratch, true), 1);

    // kp_where allocates via pion_ptr_alloc (utf-8 byte length) and free_buf releases via freePtr
    const expected = Buffer.from("report-报告.txt", "utf8");
    const kpPtr = x.invar_hostapi_call_native_kp_where(7, BigInt(scratch));
    assert.equal(typeof kpPtr, "bigint", `${label}: kp_where returns bigint ptr`);
    assert.ok(kpPtr !== 0n, `${label}: kp_where returns non-null ptr for non-empty path`);
    assert.equal(dv().getInt32(scratch, true), 0, `${label}: kp_where writes meta[0] = 0`);
    assert.equal(dv().getInt32(scratch + 4, true), expected.length, `${label}: kp_where writes utf-8 byte len`);
    const decoded = Buffer.from(new Uint8Array(memory.buffer, Number(kpPtr), expected.length)).toString("utf8");
    assert.equal(decoded, "report-报告.txt", `${label}: kp_where decoded utf-8 matches`);
    x.invar_hostapi_free_buf(kpPtr);

    dv().setInt32(scratch, 55, true);
    dv().setInt32(scratch + 4, 66, true);
    assert.equal(x.invar_hostapi_call_native_kp_where(99, BigInt(scratch)), 0n, `${label}: kp_where empty returns 0n`);
    assert.equal(dv().getInt32(scratch, true), 0, `${label}: kp_where empty meta[0] = 0`);
    assert.equal(dv().getInt32(scratch + 4, true), 0, `${label}: kp_where empty meta[1] = 0`);
    x.invar_hostapi_free_buf(0n);

    // Repeated 4 KiB alloc+free must not grow wasm memory
    const warmPtr = x.invar_hostapi_call_native_kp_where(8, BigInt(scratch));
    assert.ok(warmPtr !== 0n, `${label}: kp_where warm 4 KiB alloc`);
    x.invar_hostapi_free_buf(warmPtr);
    const bytesBefore = memory.buffer.byteLength;
    for (let i = 0; i < 128; i++) {
      const p = x.invar_hostapi_call_native_kp_where(8, BigInt(scratch));
      assert.ok(p !== 0n, `${label}: kp_where loop alloc ${i}`);
      assert.equal(dv().getInt32(scratch + 4, true), 4096, `${label}: kp_where loop len ${i}`);
      x.invar_hostapi_free_buf(p);
    }
    assert.equal(memory.buffer.byteLength, bytesBefore, `${label}: free_buf must reclaim kp_where buffers without growing wasm memory`);
  } finally {
    if (prevHost === undefined) delete globalThis.__mbhost;
    else globalThis.__mbhost = prevHost;
  }
}

await checkHostapiBridge("pion_wasm_rt_web.mjs", full);
await checkHostapiBridge("pion_wasm_rt_web.min.mjs", min);

// Exercise every opcode across Wasm using the arguments in the Pion wrappers.
// Give each argument a different value (including i64s outside the JS safe
// integer range). The old named method must see exactly its own arguments.
{
  const rt = full.createPionRuntime({});
  const { bridge } = attachHostBridge(rt);
  const { exports } = await WebAssembly.instantiate(hMod, rt.imports);
  const controls = new Map(webDecls.filter(d => d.sym.includes("_dispatch_")).map(d => [d.sym, d]));
  const sample = (ty, i) => ty === I64 ? -(1n << 55n) + BigInt(i) : ty === F64 ? -i - 0.25 : -100 - i;
  const constants = new Map([["0", 0], ["0L", 0n], ["0.0", 0], ["ptr_null()", 0n]]);
  const seen = new Set();
  const wrappers = /unsafe\s+fn\s+((?:(?:mb_)?web_|c_call_native_)\w+)\s*\(([^)]*)\)\s*->\s*(\w+)\s*\{\s*(dispatch_\w+)\((\d+),\s*([^{}]*)\)\s*\}/g;
  for (const [, fn, params, ret, dispatch, op, slots] of controlSrc.matchAll(wrappers)) {
    const file = fn.startsWith("c_call_native_");
    const name = file ? "invar_hostapi_" + fn.slice(2) : fn.startsWith("mb_") ? fn : "mb_" + fn;
    const entry = controls.get((file ? "invar_hostapi_" : "mb_web_") + dispatch);
    assert.ok(entry, dispatch);
    const key = dispatch + "/" + op;
    assert.ok(!seen.has(key), `duplicate opcode ${key}`);
    seen.add(key);
    const args = new Map();
    for (const param of fields(params)) {
      const [k, t] = param.split(/\s*:\s*/);
      args.set(k, sample(pionToWasm(t, name), args.size));
    }
    const inputs = [Number(op), ...fields(slots).map(k => {
      if (args.has(k)) return args.get(k);
      assert.ok(constants.has(k), `${name}: unknown argument ${k}`);
      return constants.get(k);
    })];
    assert.equal(inputs.length, entry.params.length, name);
    assert.deepEqual(entry.ret, ret === "Unit" ? [] : [pionToWasm(ret, name)], name);
    const result = ret === "Unit" ? undefined : sample(entry.ret[0], 19);
    const original = bridge[name];
    assert.equal(typeof original, "function", name);
    let calls = 0;
    bridge[name] = (...received) => {
      assert.deepEqual(received, [...args.values()], name);
      calls++;
      return result;
    };
    assert.equal(exports[entry.sym](...inputs), result, name);
    assert.equal(calls, 1, name);
    const error = new Error(name);
    bridge[name] = () => { throw error; };
    assert.throws(() => exports[entry.sym](...inputs), e => e === error, name);
    bridge[name] = original;
  }
  assert.equal(seen.size, [...controlSrc.matchAll(/unsafe\s+fn\s+(?:(?:mb_)?web_|c_call_native_)/g)].length, "unexamined control wrapper");
  for (const {sym, params} of controls.values()) {
    assert.throws(() => exports[sym](-1, ...params.slice(1).map(sample)), RangeError, sym);
  }
  console.log(`web host: ${seen.size} operations on ${controls.size} imports, ${webDecls.length - controls.size} direct`);
}

// --- mb_web_keys_platform distinguishes macOS (0), iOS/iPadOS (1), Android (2), Windows (3), Linux (5) ---
{
  const rt = full.createPionRuntime({});
  attachHostBridge(rt);
  const fn = rt.imports.pion_rt.mb_web_keys_platform;
  const origDesc = Object.getOwnPropertyDescriptor(globalThis, "navigator");
  const setNav = (val) => {
    Object.defineProperty(globalThis, "navigator", { value: val, configurable: true, writable: true });
  };
  try {
    setNav(undefined);
    assert.equal(fn(), -1, "undefined navigator -> -1");
    setNav({ platform: "MacIntel", userAgent: "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7)", maxTouchPoints: 0 });
    assert.equal(fn(), 0, "macOS desktop -> 0");
    setNav({ platform: "iPhone", userAgent: "Mozilla/5.0 (iPhone; CPU iPhone OS 18_0 like Mac OS X)", maxTouchPoints: 5 });
    assert.equal(fn(), 1, "iPhone -> 1");
    setNav({ platform: "MacIntel", userAgent: "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7)", maxTouchPoints: 5 });
    assert.equal(fn(), 1, "iPadOS desktop-mode MacIntel + maxTouchPoints>1 -> 1");
    setNav({ userAgentData: { platform: "iOS" }, platform: "", userAgent: "", maxTouchPoints: 5 });
    assert.equal(fn(), 1, "userAgentData iOS -> 1");
    setNav({ platform: "Linux aarch64", userAgent: "Mozilla/5.0 (Linux; Android 15; Pixel 9)", maxTouchPoints: 5 });
    assert.equal(fn(), 2, "Android with Linux aarch64 platform + Android UA -> 2");
    setNav({ userAgentData: { platform: "Android" }, platform: "Linux armv8l", userAgent: "", maxTouchPoints: 5 });
    assert.equal(fn(), 2, "Android via userAgentData -> 2");
    setNav({ platform: "Win32", userAgent: "Mozilla/5.0 (Windows NT 10.0; Win64; x64)", maxTouchPoints: 0 });
    assert.equal(fn(), 3, "Windows -> 3");
    setNav({ platform: "Win32", userAgent: "Mozilla/5.0 (Windows NT 10.0; Win64; x64)", maxTouchPoints: 10 });
    assert.equal(fn(), 3, "Windows multi-touch laptop -> 3");
    setNav({ platform: "Linux x86_64", userAgent: "Mozilla/5.0 (X11; Linux x86_64)", maxTouchPoints: 0 });
    assert.equal(fn(), 5, "Linux desktop -> 5");
  } finally {
    if (origDesc) Object.defineProperty(globalThis, "navigator", origDesc);
    else delete globalThis.navigator;
  }
}

console.log(
  `web runtime sync: ${fullKeys.length} pion_rt imports in both files; ${SYMS.join(", ")} and ${hostapiDecls.length} invar_hostapi_* externs link and behave`,
);
