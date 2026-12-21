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

// Streams work without a renderer. Both ends require transient user activation.
const begin = (name, mime = "text/plain") => bridge.mb_web_sh_begin(...putStr(name), ...putStr(mime));
const activation = { isActive: false };
setNav({ userActivation: activation, share: () => assert.fail("inactive") });
assert.equal(begin("inactive"), 0);
activation.isActive = true;
const expired = begin("expired");
assert.ok(expired);
activation.isActive = false;
assert.equal(bridge.mb_web_sh_finish(expired), 0);
activation.isActive = true;
assert.equal(bridge.mb_web_sh_finish(expired), 0);
setNav({ canShare: ({ files }) => files[0].size === 0, share: () => assert.fail("final rejection") });
const rejected = begin("final");
assert.equal(bridge.mb_web_sh_append(rejected, ...putBytes(new Uint8Array([1]))), 1);
assert.equal(bridge.mb_web_sh_finish(rejected), 0);
setNav({ share: ({ files }) => calls.push(files[0]) });
assert.equal(bridge.mb_web_sh_finish(begin("unknown", "")), 1);
assert.equal(calls.at(-1).type, "application/octet-stream");
setNav({ canShare: () => false, share: () => assert.fail("rejected probe") });
assert.equal(begin("blocked"), 0);
setNav({ share: ({ files }) => calls.push(files[0]) });
assert.equal(begin(""), 0);
const stream = begin(".profile");
const empty = begin(".profile");
assert.ok(stream && empty && stream !== empty);
const chunk = putBytes(new Uint8Array([65, 66]));
assert.equal(bridge.mb_web_sh_append(stream, ...chunk), 1);
new Uint8Array(mem.buffer, Number(chunk[0]), 2).fill(67);
assert.equal(bridge.mb_web_sh_append(stream, ...chunk), 1);
assert.equal(bridge.mb_web_sh_finish(stream), 1);
assert.equal(bridge.mb_web_sh_finish(stream), 0);
assert.equal(await calls.at(-1).text(), "ABCC");
assert.equal(calls.at(-1).name, ".profile");
assert.equal(bridge.mb_web_sh_finish(empty), 1);
assert.equal(calls.at(-1).size, 0);
const abandoned = begin("abort");
bridge.mb_web_sh_end(abandoned);
assert.equal(bridge.mb_web_sh_append(abandoned, ...chunk), 0);
assert.equal(bridge.mb_web_sh_finish(abandoned), 0);
for (const name of ["AbortError", "NotAllowedError"]) {
  setNav({ share: () => Promise.reject({ name }) });
  assert.equal(bridge.mb_web_sh_finish(begin("late")), 1);
  await settle();
}
assert.deepEqual(posted, [["system", { share_failed: { name: "late", reason: "NotAllowedError" } }]]);
console.log("PASS: test-share-bridge.mjs (whole files and streams)");
