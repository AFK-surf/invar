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
const { bridge, state } = attachHostBridge(rt);
assert.equal(typeof rt.imports.pion_rt.mb_web_clipboard_set_then, "function", "import attached");
const settle = async () => {
  for (let i = 0; i < 10; i++) await new Promise((r) => setImmediate(r));
};
const set = (s, id) => bridge.mb_web_clipboard_set_then(...put(s), id);

const written = [];
const setClipboard = (writeText) =>
  Object.defineProperty(globalThis, "navigator", { value: writeText ? { clipboard: { writeText } } : {}, configurable: true });

// The browser takes the words: the write begun within the import (the user's gesture still on), its answer true
// only after the import returned.
setClipboard((s) => {
  written.push(s);
  return Promise.resolve();
});
set("hello 世界", 1);
assert.deepEqual(written, ["hello 世界"], "writeText called synchronously, within the gesture");
assert.deepEqual(done, [], "never answered before the import returns");
await settle();
assert.deepEqual(done, [[1, 1]]);
assert.equal(state.lastClipboardText, "hello 世界", "a write taken is the last copied");

// Refused (not focused, no leave): false, what was last copied kept.
setClipboard(() => Promise.reject(new Error("NotAllowedError")));
set("refused", 2);
await settle();
assert.deepEqual(done.at(-1), [2, 0]);
assert.equal(state.lastClipboardText, "hello 世界", "a refused write leaves lastClipboardText");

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
const hostCalls = [];
globalThis.__mbhost.clipboardSetThen = (s) => {
  hostCalls.push(s);
  return Promise.resolve(s === "host ok");
};
set("host ok", 7);
set("host no", 8);
assert.deepEqual(hostCalls, ["host ok", "host no"], "the host's write begun synchronously");
await settle();
assert.deepEqual(done.slice(-2), [[7, 1], [8, 0]]);
globalThis.__mbhost.clipboardSetThen = () => Promise.reject(new Error("x"));
set("host rejects", 9);
await settle();
assert.deepEqual(done.at(-1), [9, 0]);
assert.equal(state.lastClipboardText, "host ok");

// No export to answer (a program without it): nothing thrown.
rt.getExports = () => ({});
set("no export", 10);
await settle();
assert.equal(done.length, 9);

// Atomic HTML + plain write (mb_web_clipboard_set_html_then).
rt.getExports = () => ({ web_clipboard_set_done: (id, ok) => done.push([id, ok]) });
delete globalThis.__mbhost.clipboardSetHtmlThen;
const setHtml = (text, html, id) => bridge.mb_web_clipboard_set_html_then(...put(text), ...put(html), id);
assert.equal(typeof rt.imports.pion_rt.mb_web_clipboard_set_html_then, "function", "html import attached");

// Empty plain + empty HTML: immediately false without touching clipboard.
const htmlCalls = [];
setClipboard((s) => { htmlCalls.push(["writeText", s]); return Promise.resolve(); });
setHtml("", "", 11);
await settle();
assert.deepEqual(done.at(-1), [11, 0], "empty html write returns false");
assert.deepEqual(htmlCalls, [], "empty html write does not call clipboard");

// HTML-only without ClipboardItem: false without writing empty text.
setHtml("", "<p>only</p>", 12);
await settle();
assert.deepEqual(done.at(-1), [12, 0], "html-only without ClipboardItem returns false");
assert.deepEqual(htmlCalls, [], "html-only without ClipboardItem does not write empty string");

// Plain + HTML without ClipboardItem falls back to writeText(plain).
setHtml("Alpha", "<p>Alpha</p>", 13);
await settle();
assert.deepEqual(done.at(-1), [13, 1], "plain+html falls back to writeText");
assert.deepEqual(htmlCalls, [["writeText", "Alpha"]]);
assert.equal(state.lastClipboardText, "Alpha");

// Host's own clipboardSetHtmlThen is invoked synchronously and controls result.
const hostHtmlCalls = [];
globalThis.__mbhost.clipboardSetHtmlThen = (t, h) => {
  hostHtmlCalls.push([t, h]);
  return Promise.resolve(h.includes("ok"));
};
setHtml("Beta", "<p>ok</p>", 14);
setHtml("Gamma", "<p>no</p>", 15);
assert.deepEqual(hostHtmlCalls, [["Beta", "<p>ok</p>"], ["Gamma", "<p>no</p>"]], "host html write begun synchronously");
await settle();
assert.deepEqual(done.slice(-2), [[14, 1], [15, 0]]);
assert.equal(state.lastClipboardText, "Beta", "refused html write preserves lastClipboardText");

// Rejected ClipboardItem write must NOT issue a delayed fallback writeText that could overwrite a newer Copy B.
delete globalThis.__mbhost.clipboardSetThen;
delete globalThis.__mbhost.clipboardSetHtmlThen;
const order = [];
let rejectRichA;
const prevClipboardItem = globalThis.ClipboardItem;
globalThis.ClipboardItem = class {
  constructor(items) { this.items = items; }
};
Object.defineProperty(globalThis, "navigator", {
  value: {
    clipboard: {
      write: () => {
        order.push("rich(A)");
        return new Promise((_, rej) => { rejectRichA = rej; });
      },
      writeText: (s) => {
        order.push(`plain(${s})`);
        return Promise.resolve();
      },
    },
  },
  configurable: true,
});
setHtml("A", "<p>A</p>", 16);
set("B", 17);
await settle();
assert.deepEqual(done.at(-1), [17, 1], "Copy B settles ok");
assert.equal(state.lastClipboardText, "B");
rejectRichA(new Error("NotAllowedError"));
await settle();
assert.deepEqual(done.at(-1), [16, 0], "Rejected rich write reports false");
assert.deepEqual(order, ["rich(A)", "plain(B)"], "No delayed plain(A) fallback after rich(A) rejection");
assert.equal(state.lastClipboardText, "B", "Copy B remains intact on clipboard");
if (prevClipboardItem === undefined) delete globalThis.ClipboardItem;
else globalThis.ClipboardItem = prevClipboardItem;

// Secret clipboard write & conditional clear (mb_web_clipboard_secret_then / mb_web_clipboard_secret_off).
delete globalThis.__mbhost.clipboardSetThen;
delete globalThis.__mbhost.clipboardSecretOff;
const setSecret = (s, ms, id) => bridge.mb_web_clipboard_secret_then(...put(s), ms, id);
assert.equal(typeof rt.imports.pion_rt.mb_web_clipboard_secret_then, "function", "secret_then import attached");
assert.equal(typeof rt.imports.pion_rt.mb_web_clipboard_secret_off, "function", "secret_off import attached");
let simClip = "prior";
Object.defineProperty(globalThis, "navigator", {
  value: {
    clipboard: {
      writeText: (s) => { simClip = s; return Promise.resolve(); },
      readText: () => Promise.resolve(simClip),
    },
  },
  configurable: true,
});
state.lastClipboardText = "prior";
setSecret("secret-phrase", 60000, 18);
await settle();
assert.deepEqual(done.at(-1), [18, 1], "secret write reports 1");
assert.equal(simClip, "secret-phrase", "secret written to browser clipboard");
assert.notEqual(state.lastClipboardText, "secret-phrase", "secret must not leak into state.lastClipboardText");
bridge.mb_web_clipboard_secret_off();
await settle();
assert.equal(simClip, "", "secret_off clears matching secret from clipboard");
// If user copied something else before secret_off fires, secret_off must NOT overwrite newer clipboard text.
setSecret("secret-two", 60000, 19);
await settle();
simClip = "user-copied-later";
bridge.mb_web_clipboard_secret_off();
await settle();
assert.equal(simClip, "user-copied-later", "secret_off preserves non-matching newer clipboard content");

// Delayed readText() from A's expiry must NOT wipe newer B written while readText() was pending.
let deliverReadA;
Object.defineProperty(globalThis, "navigator", {
  value: {
    clipboard: {
      writeText: (s) => { simClip = s; return Promise.resolve(); },
      readText: () => new Promise((resolve) => { deliverReadA = resolve; }),
    },
  },
  configurable: true,
});
setSecret("secret-A", 60000, 20);
await settle();
bridge.mb_web_clipboard_secret_off();
set("plain-B", 21);
await settle();
assert.equal(simClip, "plain-B");
deliverReadA("secret-A");
await settle();
assert.equal(simClip, "plain-B", "delayed readText from expired A must not wipe newer B");

// Earlier plain write settling AFTER newer secret A must NOT drop secretCopied; refused legacy clipboardSet must NOT drop it either.
let resolveOldPlain;
Object.defineProperty(globalThis, "navigator", {
  value: {
    clipboard: {
      writeText: (s) => {
        if (s === "old-plain") return new Promise((r) => { resolveOldPlain = () => { simClip = s; r(); }; });
        simClip = s;
        return Promise.resolve();
      },
      readText: () => Promise.resolve(simClip),
    },
  },
  configurable: true,
});
set("old-plain", 22);
setSecret("secret-C", 60000, 23);
await settle();
resolveOldPlain();
await settle();
simClip = "secret-C";
globalThis.__mbhost.clipboardSet = () => false;
bridge.mb_web_clipboard_set(...put("refused-legacy"));
delete globalThis.__mbhost.clipboardSet;
bridge.mb_web_clipboard_secret_off();
await settle();
assert.equal(simClip, "", "stale plain write and refused legacy set must not drop secret-C expiry");

// Transient readText rejection at expiry retains secretCopied so a subsequent retry clears it.
let allowRead = false;
Object.defineProperty(globalThis, "navigator", {
  value: {
    clipboard: {
      writeText: (s) => { simClip = s; return Promise.resolve(); },
      readText: () => (allowRead ? Promise.resolve(simClip) : Promise.reject(new Error("NotAllowedError"))),
    },
  },
  configurable: true,
});
setSecret("secret-D", 60000, 24);
await settle();
bridge.mb_web_clipboard_secret_off();
await settle();
assert.equal(simClip, "secret-D", "denied readText leaves secret untouched without blindly clearing");
allowRead = true;
bridge.mb_web_clipboard_secret_off();
await settle();
assert.equal(simClip, "", "subsequent secret_off clears secret-D once readText succeeds");

// mb_web_cl_set (ui::clipboard_set) during pending readText() from A's expiry must NOT wipe newer B.
let deliverReadCl;
let readCalls = 0;
Object.defineProperty(globalThis, "navigator", {
  value: {
    clipboard: {
      writeText: (s) => { simClip = s; return Promise.resolve(); },
      readText: () => {
        readCalls++;
        if (readCalls === 1) return new Promise((resolve) => { deliverReadCl = resolve; });
        return Promise.resolve(simClip);
      },
    },
  },
  configurable: true,
});
setSecret("secret-E", 60000, 25);
await settle();
bridge.mb_web_clipboard_secret_off();
globalThis.__mbhost.clipSet = (text) => { simClip = text; };
bridge.mb_web_cl_set(...put("cl-B"), 0n, 0n, ...put(""));
delete globalThis.__mbhost.clipSet;
deliverReadCl("secret-E");
await settle();
assert.equal(simClip, "cl-B", "mb_web_cl_set during pending readText must not be wiped by expired secret-E");

// A expires while plain B is in-flight, then B is refused -> bridge must retry clearing A automatically.
let rejectPlainB;
Object.defineProperty(globalThis, "navigator", {
  value: {
    clipboard: {
      writeText: (s) => {
        if (s === "plain-fail") return new Promise((_, rej) => { rejectPlainB = rej; });
        simClip = s;
        return Promise.resolve();
      },
      readText: () => Promise.resolve(simClip),
    },
  },
  configurable: true,
});
setSecret("secret-F", 60000, 26);
await settle();
set("plain-fail", 27);
bridge.mb_web_clipboard_secret_off();
await settle();
assert.equal(simClip, "secret-F", "deferred while plain-fail is in-flight");
rejectPlainB(new Error("NotAllowedError"));
await settle();
assert.equal(simClip, "", "once plain-fail is refused, deferred clear retries and wipes secret-F");

// Void H.clipboardSet returning undefined (swallowing rejection) must not drop secretCopied.
globalThis.__mbhost.clipboardSet = () => undefined;
setSecret("secret-G", 60000, 28);
await settle();
bridge.mb_web_clipboard_set(...put("ignored-void"));
delete globalThis.__mbhost.clipboardSet;
bridge.mb_web_clipboard_secret_off();
await settle();
assert.equal(simClip, "", "void H.clipboardSet returning undefined must not drop secret-G clear");

// A's clear writeText("") fails WHILE plain B is in-flight, then B also fails -> A must be retained & cleared on retry.
let rejectClearH, rejectPlainH;
let clearAttempts = 0;
Object.defineProperty(globalThis, "navigator", {
  value: {
    clipboard: {
      writeText: (s) => {
        if (s === "") {
          clearAttempts++;
          if (clearAttempts === 1) return new Promise((_, rej) => { rejectClearH = rej; });
          simClip = "";
          return Promise.resolve();
        }
        if (s === "plain-H") return new Promise((_, rej) => { rejectPlainH = rej; });
        simClip = s;
        return Promise.resolve();
      },
      readText: () => Promise.resolve(simClip),
    },
  },
  configurable: true,
});
setSecret("secret-H", 60000, 29);
await settle();
bridge.mb_web_clipboard_secret_off();
await settle();
set("plain-H", 30);
rejectClearH(new Error("clear denied"));
await settle();
rejectPlainH(new Error("plain denied"));
await settle();
assert.equal(simClip, "", "when both clear and overlapping in-flight plain write fail, secret-H is restored and retried");

// Missing H.clipSet / H.clipboardSet hooks must NOT claim a successful write or drop secretCopied.
delete globalThis.__mbhost.clipSet;
delete globalThis.__mbhost.clipboardSet;
Object.defineProperty(globalThis, "navigator", {
  value: {
    clipboard: {
      writeText: (s) => { simClip = s; return Promise.resolve(); },
      readText: () => Promise.resolve(simClip),
    },
  },
  configurable: true,
});
setSecret("secret-I", 60000, 31);
await settle();
bridge.mb_web_cl_set(...put("no-hook-cl"), 0n, 0n, ...put(""));
bridge.mb_web_clipboard_set(...put("no-hook-set"));
bridge.mb_web_clipboard_secret_off();
await settle();
assert.equal(simClip, "", "missing H.clipSet/H.clipboardSet hooks must not drop secret-I clear");

// A's expiry readText() rejects WHILE plain B is in-flight, then B also rejects -> restoring permissions & focus clears A.
let rejectReadJ, rejectPlainJ;
let allowReadJ = false;
const prevWin = globalThis.window;
const focusWin = new EventTarget();
globalThis.window = focusWin;
Object.defineProperty(globalThis, "navigator", {
  value: {
    clipboard: {
      writeText: (s) => {
        if (s === "plain-J") return new Promise((_, rej) => { rejectPlainJ = rej; });
        simClip = s;
        return Promise.resolve();
      },
      readText: () => {
        if (!allowReadJ && !rejectReadJ) return new Promise((_, rej) => { rejectReadJ = rej; });
        return allowReadJ ? Promise.resolve(simClip) : Promise.reject(new Error("read denied"));
      },
    },
  },
  configurable: true,
});
setSecret("secret-J", 60000, 32);
await settle();
bridge.mb_web_clipboard_secret_off();
set("plain-J", 33);
rejectReadJ(new Error("read denied"));
await settle();
rejectPlainJ(new Error("write denied"));
await settle();
assert.equal(simClip, "secret-J", "still present while read remains denied");
allowReadJ = true;
focusWin.dispatchEvent(new Event("focus"));
await settle();
assert.equal(simClip, "", "focus retry clears secret-J after overlapping readText and plain write both rejected");
if (prevWin === undefined) delete globalThis.window;
else globalThis.window = prevWin;

console.log("clipboard bridge: ok");
