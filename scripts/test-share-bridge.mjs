#!/usr/bin/env node
// Regression tests for web/pion_host_bridge.mjs mb_web_share:
// 1. 0-byte file sharing builds a real File attachment when name is non-empty.
// 2. canShare returning false fails closed (returns 0).
// 3. Expired transient user activation (navigator.userActivation.isActive === false) returns 0 synchronously.
// 4. Async NotAllowedError / error rejection posts {"share_failed": {name, reason}} on system channel.
// 5. Async AbortError (user dismissed share sheet) stays silent.
import assert from "node:assert/strict";
import { attachHostBridge } from "../web/pion_host_bridge.mjs";

const mem = { buffer: new ArrayBuffer(1 << 16) };
let top = 8;
const putStr = (s) => {
  const u8 = new TextEncoder().encode(s);
  const p = top;
  new Uint8Array(mem.buffer, p, u8.length).set(u8);
  top += u8.length + 8;
  return [BigInt(p), BigInt(u8.length)];
};
const putBytes = (u8) => {
  const p = top;
  new Uint8Array(mem.buffer, p, u8.length).set(u8);
  top += u8.length + 8;
  return [BigInt(p), BigInt(u8.length)];
};

const posted = [];
globalThis.__mbhost = {
  post(ch, json) {
    posted.push([ch, JSON.parse(json)]);
  },
};
const rt = {
  getMemory: () => mem,
  readUtf8: (p, n) => new TextDecoder().decode(new Uint8Array(mem.buffer, Number(p), Number(n))),
  getExports: () => ({}),
  imports: { pion_rt: {} },
};
const { bridge } = attachHostBridge(rt);
const share = (text, name, mime, bytes) =>
  bridge.mb_web_share(...putStr(text), ...putStr(name), ...putStr(mime), ...putBytes(bytes));
const settle = async () => {
  for (let i = 0; i < 8; i++) await new Promise((r) => setImmediate(r));
};
const setNav = (nav) => Object.defineProperty(globalThis, "navigator", { value: nav, configurable: true });

// 1. 0-byte file sharing succeeds with a real File instance of size 0.
const calls = [];
setNav({
  userActivation: { isActive: true },
  canShare: ({ files }) => Array.isArray(files) && files.length === 1,
  share: (payload) => {
    calls.push(payload);
    return Promise.resolve();
  },
});
assert.equal(share("", "empty.txt", "text/plain", new Uint8Array(0)), 1, "0-byte file share returns 1");
assert.equal(calls.length, 1);
assert.equal(calls[0].files.length, 1);
assert.equal(calls[0].files[0].name, "empty.txt");
assert.equal(calls[0].files[0].size, 0);
await settle();
assert.equal(posted.length, 0);

// 2. canShare returning false fails closed.
setNav({
  userActivation: { isActive: true },
  canShare: () => false,
  share: () => Promise.resolve(),
});
assert.equal(share("", "blocked.exe", "application/octet-stream", new Uint8Array([1, 2])), 0, "canShare false returns 0");

// 3. Expired user activation fails synchronously with 0 without calling navigator.share.
let calledWhenInactive = false;
setNav({
  userActivation: { isActive: false },
  canShare: () => true,
  share: () => {
    calledWhenInactive = true;
    return Promise.resolve();
  },
});
assert.equal(share("", "doc.pdf", "application/pdf", new Uint8Array([37, 80])), 0, "inactive userActivation returns 0");
assert.equal(calledWhenInactive, false, "navigator.share must not be called when userActivation is inactive");

// 4. Async NotAllowedError rejection posts share_failed on system channel.
setNav({
  canShare: () => true,
  share: () => {
    const err = new Error("user activation required");
    err.name = "NotAllowedError";
    return Promise.reject(err);
  },
});
assert.equal(share("", "late.txt", "text/plain", new Uint8Array([65])), 1);
await settle();
assert.equal(posted.length, 1);
assert.deepEqual(posted[0], ["system", { share_failed: { name: "late.txt", reason: "NotAllowedError" } }]);

// 5. Async AbortError (user cancelled share sheet) does NOT post share_failed.
posted.length = 0;
setNav({
  canShare: () => true,
  share: () => {
    const err = new Error("cancelled");
    err.name = "AbortError";
    return Promise.reject(err);
  },
});
assert.equal(share("", "cancel.txt", "text/plain", new Uint8Array([66])), 1);
await settle();
assert.equal(posted.length, 0, "AbortError must not emit share_failed");

console.log("PASS: test-share-bridge.mjs (all 5 checks passed)");
