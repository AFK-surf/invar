#!/usr/bin/env node
// web/pion_host_bridge.mjs mb_web_store_read / mb_web_store_write (hostapi::store_read / store_write) over a
// `localStorage` played here: every byte comes back, an empty file is a file, names are kept apart from the page's own,
// a store that is full or refused answers and never throws.
import assert from "node:assert/strict";
import { attachHostBridge } from "../web/pion_host_bridge.mjs";

const mem = { buffer: new ArrayBuffer(1 << 20) };
let top = 8;
const alloc = (n) => {
  const p = top;
  top += Number(n) + 8;
  return BigInt(p);
};
const put = (data) => {
  const u8 = typeof data === "string" ? new TextEncoder().encode(data) : data;
  const p = alloc(u8.length);
  new Uint8Array(mem.buffer, Number(p), u8.length).set(u8);
  return [p, BigInt(u8.length)];
};
const { bridge } = attachHostBridge({
  getMemory: () => mem,
  readUtf8: (p, n) => new TextDecoder().decode(new Uint8Array(mem.buffer, Number(p), Number(n))),
  getExports: () => ({}),
  imports: { pion_rt: { pion_ptr_alloc: alloc } },
});
const write = (name, data) => bridge.mb_web_store_write(...put(name), ...(data === null ? [0n, -1n] : put(data)));
const read = (name) => {
  const p = bridge.mb_web_store_read(...put(name));
  const n = bridge.mb_web_last_bytes_len();
  return n < 0 ? null : new Uint8Array(mem.buffer, Number(p), n).slice();
};

// A Storage as the standard says it: its names its own keys, a write that does not fit throws and changes nothing.
const storage = (room) => {
  const s = Object.create({
    getItem(k) { return Object.hasOwn(s, k) ? s[k] : null; },
    setItem(k, v) {
      if (k.length + v.length > room) throw new DOMException("full", "QuotaExceededError");
      s[k] = v;
    },
    removeItem(k) { delete s[k]; },
  });
  return s;
};
const setStorage = (get) => Object.defineProperty(globalThis, "localStorage", { get, configurable: true });

const store = storage(30000);
setStorage(() => store);
store["notes/theme"] = "the page's own";
assert.equal(read("notes/theme"), null, "nothing yet, whatever the page has under that name");
const all = Uint8Array.from({ length: 20000 }, (_, i) => i & 255);
assert.equal(write("notes/all", all), 1);
assert.deepEqual(read("notes/all"), all, "every byte, past one part");
assert.equal(write("notes/theme", "暗"), 1);
assert.equal(new TextDecoder().decode(read("notes/theme")), "暗");
assert.equal(write("notes/draft", ""), 1);
assert.deepEqual(read("notes/draft"), new Uint8Array(0), "an empty file is a file");

assert.equal(write("notes/theme", new Uint8Array(40000)), 0, "a full store says so");
assert.equal(new TextDecoder().decode(read("notes/theme")), "暗", "and what was there stays");

assert.equal(write("notes2/a", "b"), 1);
assert.equal(write("notes/draft", null), 1);
assert.equal(read("notes/draft"), null, "forgotten");
assert.equal(write("notes/", null), 1);
assert.deepEqual(Object.keys(store).sort(), ["invar:notes2/a", "notes/theme"], "and all of a name, no other's");

// Storage the person allows the site none of: the getter itself throws. A web view without one: null.
setStorage(() => { throw new DOMException("denied", "SecurityError"); });
assert.equal(write("notes/theme", "x"), 0);
assert.equal(write("notes/", null), 0);
assert.equal(read("notes/theme"), null);
setStorage(() => null);
assert.equal(write("notes/theme", "x"), 0);
assert.equal(read("notes/theme"), null);

console.log("test-store-bridge: ok");
