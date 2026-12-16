#!/usr/bin/env node
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { mkdtemp, readFile, rm, writeFile } from "node:fs/promises";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { brotliCompressSync, deflateRawSync } from "node:zlib";
import { applyDeltaSync, makeDelta, parseDeltaHeader, createLocalStore,
  generateWebDeltas, updateBaseList, CHUNK_MAX } from "./wasm-delta.mjs";
import { applyWasmDelta, fetchWasmWithDelta } from "../web/wasm-delta.mjs";

let seed = 17;
function random(n) {
  const bytes = Buffer.alloc(n);
  for (let i = 0; i < n; i++) {
    seed ^= seed << 13;
    seed ^= seed >>> 17;
    seed ^= seed << 5;
    bytes[i] = seed;
  }
  return bytes;
}

async function roundTrip(old, next, delta = makeDelta(old, next)) {
  assert.deepEqual(applyDeltaSync(old, delta), next);
  assert.deepEqual(Buffer.from(await applyWasmDelta(old, delta)), next);
}
for (const n of [1, 15, 16, 255, 256, 257, 16384, CHUNK_MAX - 24, CHUNK_MAX]) {
  const bytes = random(n);
  await roundTrip(bytes, bytes);
}
const sparse = random(65536);
const moved = Buffer.concat([sparse.subarray(0, 36000), sparse.subarray(36037), random(37)]);
for (let i = 36000; i < moved.length; i += 100) moved[i] ^= 1;
const compact = makeDelta(sparse, moved);
assert(compact.length < 4096);
await roundTrip(sparse, moved, compact);
await roundTrip(sparse, sparse.subarray(50));
await roundTrip(random(0), random(100));
await roundTrip(random(65536), random(65536));
await roundTrip(Buffer.alloc(CHUNK_MAX * 2), Buffer.alloc(CHUNK_MAX * 2 + 1));
const shifted = random(CHUNK_MAX + 50000);
await roundTrip(shifted, Buffer.concat([random(73), shifted]));
const old = random(2 * CHUNK_MAX);
const next = Buffer.concat([random(4096), old.subarray(0, -4096)]);
const changes = random(Math.floor(next.length / 100) * 2);
for (let i = 0; i < changes.length / 2; i++) {
  next[i * 100 + changes[2 * i] % 100] ^= changes[2 * i + 1] || 1;
}
const start = performance.now();
const delta = makeDelta(old, next);
const elapsed = performance.now() - start;
const full = brotliCompressSync(next).length;
console.log(`2 MiB: delta ${delta.length} B, Brotli ${full} B, ${(100 * delta.length / full).toFixed(2)}%, ${elapsed.toFixed(0)} ms`);
assert(delta.length < full * 0.25);
assert(elapsed < 10000);
await roundTrip(old, next, delta);
console.log("Round trips passed");

const base = Buffer.from([2]);
const target = Buffer.from([3]);
const patch = makeDelta(base, target);
function frame(raw) {
  const packed = deflateRawSync(raw);
  const lengths = Buffer.alloc(8);
  lengths.writeUInt32LE(raw.length);
  lengths.writeUInt32LE(packed.length, 4);
  return Buffer.concat([lengths, packed]);
}
function record(x, y, z, byte = 1) {
  const raw = Buffer.alloc(25);
  for (const [i, field] of [x, y, z].entries()) raw.writeBigInt64LE(BigInt(field), i * 8);
  raw[24] = byte;
  return raw;
}
const framed = (...blocks) => Buffer.concat([patch.subarray(0, 88), ...blocks.map(frame), Buffer.alloc(8)]);
const valid = record(1, 0, 0);
await roundTrip(base, target, framed(valid.subarray(0, 7), valid.subarray(7)));
function edit(offset, value) {
  const bytes = Buffer.from(patch);
  bytes.writeUInt32LE(value, offset);
  return bytes;
}
for (const bad of [
  edit(12, 0x200001), edit(52, 0x200001), framed(record(1, 0, -2)),
  framed(Buffer.alloc(24), valid), framed(record(0, 0, 1).subarray(0, 24), Buffer.alloc(24), valid),
  edit(0, 0), patch.subarray(0, 87), edit(8, 2), edit(16, 0), edit(48, 0),
  edit(48, 67108865), edit(56, 0), edit(88, CHUNK_MAX + 1), edit(88, 24),
  edit(88, 26), edit(92, 0), patch.subarray(0, -1), Buffer.concat([patch, base]),
  framed(record(-1, 1, 0)), framed(record(1, -1, 0)), framed(record(2, 0, 0)),
  framed(record(1, 0, 1)), framed(record(1, 0, 0, 2)), framed(valid.subarray(0, 24)),
  framed(Buffer.alloc(2048)).map((b, i) => i === 89 ? 0 : i === 88 ? 1 : b),
]) {
  assert.throws(() => applyDeltaSync(base, bad));
  await assert.rejects(applyWasmDelta(base, bad));
}
const oversized = framed(valid.subarray(0, 1), Buffer.alloc(24 * 1024 + 2));
assert.throws(() => applyDeltaSync(base, oversized), /inflation budget/);
await assert.rejects(applyWasmDelta(base, oversized), /inflation budget/);
await assert.rejects(applyWasmDelta(base, patch, { maxOutputBytes: 0 }));
console.log("Malformed inputs rejected");

const expectedSha256 = parseDeltaHeader(patch).newSha256;
const options = { url: "full", deltaUrl: "delta", baseBytes: base, expectedSha256 };
const progress = [];
async function fetchCase(source, reply, overrides = {}) {
  const requests = [];
  const result = await fetchWasmWithDelta({
    ...options, onProgress: p => progress.push(p),
    fetchImpl(url, { signal }) {
      requests.push(url);
      return url === "delta" ? reply(signal) : new Response(target);
    },
    ...overrides,
  });
  assert.equal(result.source, source);
  assert.deepEqual(Buffer.from(result.bytes), target);
  assert.equal(result.response.headers.get("content-type"), "application/wasm");
  assert.deepEqual(Buffer.from(await result.response.arrayBuffer()), target);
  return requests;
}
const entries = new Map([["base", new Response(base)]]);
const cache = { match: key => entries.get(key)?.clone(), put: (key, value) => entries.set(key, value) };
assert.deepEqual(await fetchCase("delta", () => new Response(patch),
  { cache, baseUrl: "base", baseBytes: undefined }), ["delta"]);
assert.deepEqual(progress, [{ loaded: patch.length, total: 0, stage: "delta" }]);
assert.deepEqual(await fetchCase("cache", null, { cache }), []);
assert.deepEqual(await fetchCase("full", null, { baseBytes: undefined }), ["full"]);
for (const reply of [() => new Response(null, { status: 404 }), () => new Response(edit(56, 0)),
  () => { throw new Error("Offline"); }]) {
  assert.deepEqual(await fetchCase("full", reply), ["delta", "full"]);
}
let aborted, cancelled = false;
await fetchCase("full", signal => {
  aborted = signal;
  return new Response(new ReadableStream({
    start(controller) { controller.enqueue(base); },
    cancel() { cancelled = true; },
  }));
}, { stallTimeoutMs: 20 });
assert(aborted.aborted && cancelled);
let resolveLate, lateCancelled = false;
await fetchCase("full", () => new Promise(resolve => { resolveLate = resolve; }), { stallTimeoutMs: 10 });
resolveLate(new Response(new ReadableStream({ cancel() { lateCancelled = true; } })));
await new Promise(resolve => setImmediate(resolve));
assert(lateCancelled);
assert.deepEqual(await fetchCase("full", null, { expectedSha256: undefined }), ["full"]);
await fetchCase("delta", () => new Response(patch, {
  headers: { "content-encoding": "br", "content-length": "55" },
}), { expectedSha256: expectedSha256.toUpperCase() });
assert.equal(progress.at(-1).total, 0);
let requests = 0;
const neverFetch = () => { requests++; throw new Error("Unexpected request"); };
await assert.rejects(fetchWasmWithDelta({ ...options, expectedSha256: "x", fetchImpl: neverFetch }), /hex/);
const descriptor = Object.getOwnPropertyDescriptor(globalThis, "crypto");
try {
  Object.defineProperty(globalThis, "crypto", { value: undefined, configurable: true });
  await assert.rejects(fetchWasmWithDelta({ ...options, fetchImpl: neverFetch }), /Web Crypto/);
  assert.deepEqual(await fetchCase("full", null, { expectedSha256: undefined }), ["full"]);
} finally { Object.defineProperty(globalThis, "crypto", descriptor); }
assert.equal(requests, 0);
const native = globalThis.DecompressionStream;
try {
  let inflations = 0;
  globalThis.DecompressionStream = class { constructor() { inflations++; } };
  await fetchCase("full", () => new Response(makeDelta(base, base)));
  assert.equal(inflations, 0);
  globalThis.DecompressionStream = undefined;
  assert.deepEqual(await fetchCase("full", null), ["full"]);
} finally { globalThis.DecompressionStream = native; }
await fetchCase("delta", () => new Response(patch), {
  cache: { match: () => new Response(base), put: async () => { throw new Error("Quota"); } },
});
await assert.rejects(fetchWasmWithDelta({ ...options, fetchImpl: () => new Response(base) }), /SHA-256/);
await assert.rejects(fetchWasmWithDelta({ ...options, signal: AbortSignal.abort() }), /abort/i);
const caller = new AbortController();
const calls = [];
await assert.rejects(fetchWasmWithDelta({
  ...options, signal: caller.signal,
  fetchImpl(url) {
    calls.push(url);
    caller.abort();
    return new Promise(() => {});
  },
}), /abort/i);
assert.deepEqual(calls, ["delta"]);
console.log("Fetch, cache, progress and fallback passed");

const dir = await mkdtemp(join(tmpdir(), "wasm-delta-"));
try {
  const store = createLocalStore(join(dir, "store"));
  const targets = ["a", "b"].map(name => ({ name, file: name + ".wasm" }));
  const batch = extra => generateWebDeltas({ dir, targets, store, maxBases: 2,
    log() {}, warn(key, error) { throw error ?? new Error(key); }, ...extra });
  const bytes = random(16384);
  async function release(value) {
    bytes[0] = value;
    for (const { file } of targets) await writeFile(join(dir, file), bytes);
  }
  await release(0);
  await batch({ deadlineMs: 0 });
  await batch({ dryRun: true });
  assert.equal(await store.get("a/bases.json"), null);
  await batch();
  await release(1);
  const keys = await batch();
  assert.equal(keys.length, 2);
  assert.deepEqual(await batch(), []);
  await release(2);
  assert.deepEqual(await batch({ keepBelow: 0 }), []);
  for (const { name } of targets) {
    const ids = JSON.parse(await store.get(name + "/bases.json"));
    assert.equal(ids.length, 2);
    assert.deepEqual(await store.get(name + "/" + ids[0] + ".wasm"), bytes);
  }
  await assert.rejects(store.get("../escape"), /Invalid store key/);
  assert.deepEqual(await createLocalStore("/").get(join(dir, "a.wasm")), bytes);
  await release(3);
  const writes = [];
  await batch({ store: { get: store.get, async put(key, data) {
    writes.push(key);
    await store.put(key, data);
  } } });
  assert.match(writes[0], /\.wasm$/);
  assert.equal(writes[1], "a/bases.json");
  assert.match(writes[2], /\.delta$/);
  for (const broken of ["{}", "[", '["bad"]', "[1]"]) {
    await store.put("a/bases.json", broken);
    const warnings = [];
    await batch({ targets: targets.slice(0, 1), warn: key => warnings.push(key) });
    assert.deepEqual(warnings, ["a.wasm"]);
    assert.equal((await store.get("a/bases.json")).toString(), broken);
  }
  assert.deepEqual(updateBaseList(["b", "a"], "c", 2, "a"), ["c", "a"]);
  const cli = (...args) => execFileSync(process.execPath, ["scripts/wasm-delta.mjs", ...args], { stdio: "pipe" });
  for (const option of ["--bases=0", "--bases=1.5", "--keep-below=1.1", "--keep-below=NaN"]) {
    assert.throws(() => cli("batch", "--dir", dir, "--targets", "a.wasm",
      "--store", join(dir, "store"), option), /Invalid --/);
  }
  const a = join(dir, "a.wasm"), b = join(dir, "b.wasm"), d = join(dir, "patch");
  await writeFile(a, base);
  await writeFile(b, target);
  cli("make", "--old", a, "--new", b, "--out", d);
  assert.equal(JSON.parse(cli("info", d)).newSha256, expectedSha256);
  cli("apply", "--old", a, "--delta", d, "--out", d + ".out");
  assert.deepEqual(await readFile(d + ".out"), target);
  cli("batch", "--dir", dir, "--targets", "a.wasm,b.wasm", "--store", join(dir, "store"));
  assert.equal(JSON.parse(await store.get("b.wasm/bases.json")).length, 1);
} finally { await rm(dir, { recursive: true, force: true }); }
console.log("Batch and CLI passed");
