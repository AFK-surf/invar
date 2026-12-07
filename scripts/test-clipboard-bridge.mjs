#!/usr/bin/env node
// Words put on the clipboard with the browser's answer in the web bridge (web/pion_host_bridge.mjs
// mb_web_clipboard_set_then): each write's id answered once through the `web_clipboard_set_done` export as the write
// settles, never before the import returns; true where the write resolves, false where it rejects, throws, or there is
// no Clipboard API; the page's host's own `clipboardSetThen` used where it has one.
import assert from "node:assert/strict";
import { attachHostBridge } from "../web/pion_host_bridge.mjs";

const mem = { buffer: new ArrayBuffer(1 << 16) };
let top = 8;
const put = (s) => {
  const u8 = new TextEncoder().encode(s);
  const p = top;
  new Uint8Array(mem.buffer, p, u8.length).set(u8);
  top += u8.length + 8;
  return [BigInt(p), BigInt(u8.length)];
};
const done = [];
const rt = {
  getMemory: () => mem,
  readUtf8: (p, n) => new TextDecoder().decode(new Uint8Array(mem.buffer, Number(p), Number(n))),
  getExports: () => ({ web_clipboard_set_done: (id, ok) => done.push([id, ok]) }),
  imports: { pion_rt: {} },
};
globalThis.__mbhost = {};
const { bridge } = attachHostBridge(rt);
assert.equal(typeof rt.imports.pion_rt.mb_web_clipboard_set_then, "function", "import attached");
const settle = async () => {
  for (let i = 0; i < 10; i++) await new Promise((r) => setImmediate(r));
};
const set = (s, id) => bridge.mb_web_clipboard_set_then(...put(s), id);

const written = [];
const setClipboard = (writeText) =>
  Object.defineProperty(globalThis, "navigator", { value: writeText ? { clipboard: { writeText } } : {}, configurable: true });

// The browser takes the words: true, after the import returned.
setClipboard((s) => {
  written.push(s);
  return Promise.resolve();
});
set("hello 世界", 1);
assert.deepEqual(done, [], "never answered before the import returns");
await settle();
assert.deepEqual(written, ["hello 世界"]);
assert.deepEqual(done, [[1, 1]]);

// Refused (not focused, no leave): false.
setClipboard(() => Promise.reject(new Error("NotAllowedError")));
set("refused", 2);
await settle();
assert.deepEqual(done.at(-1), [2, 0]);

// writeText throwing at once: false, not thrown out of the import.
setClipboard(() => {
  throw new Error("boom");
});
set("throws", 3);
await settle();
assert.deepEqual(done.at(-1), [3, 0]);

// No Clipboard API (not a secure context): false.
setClipboard(null);
set("no api", 4);
await settle();
assert.deepEqual(done.at(-1), [4, 0]);

// Writes settling out of order: each its own id, each once.
let release;
setClipboard((s) => (s === "slow" ? new Promise((r) => { release = r; }) : Promise.resolve()));
set("slow", 5);
set("fast", 6);
await settle();
assert.deepEqual(done.slice(-1), [[6, 1]], "the fast one answered first");
release();
await settle();
assert.deepEqual(done.slice(-2), [[6, 1], [5, 1]]);
assert.equal(done.length, 6, "each write answered once");

// The page's host's own clipboardSetThen used where it has one (host.js's).
globalThis.__mbhost.clipboardSetThen = (s) => Promise.resolve(s === "host ok");
set("host ok", 7);
set("host no", 8);
await settle();
assert.deepEqual(done.slice(-2), [[7, 1], [8, 0]]);
globalThis.__mbhost.clipboardSetThen = () => Promise.reject(new Error("x"));
set("host rejects", 9);
await settle();
assert.deepEqual(done.at(-1), [9, 0]);

// No export to answer (a program without it): nothing thrown.
rt.getExports = () => ({});
set("no export", 10);
await settle();
assert.equal(done.length, 9);

console.log("clipboard bridge: ok");
