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

// A picture put on the clipboard (mb_web_clipboard_image_then): each write's id answered once through
// `web_clipboard_set_done` as it settles, never before the import returns; false with no bytes, no Clipboard API or
// ClipboardItem, a write refused or thrown, or (without the host's own clipboardImageThen) bytes that are not a PNG.
delete globalThis.__mbhost.clipboardImageThen;
assert.equal(typeof rt.imports.pion_rt.mb_web_clipboard_image_then, "function", "image import attached");
const putBytes = (arr) => {
  const u8 = Uint8Array.from(arr);
  const p = top;
  new Uint8Array(mem.buffer, p, u8.length).set(u8);
  top += u8.length + 8;
  return [BigInt(p), BigInt(u8.length)];
};
const PNG = [0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 1, 2, 3, 4];
const JPEG = [0xff, 0xd8, 0xff, 0xe0, 5, 6, 7, 8];
const setImage = (arr, id) => bridge.mb_web_clipboard_image_then(...putBytes(arr), id);
class FakeItem {
  constructor(items) { this.items = items; }
}
const imgWrites = [];
let imgWrite = () => Promise.resolve();
const setImageClipboard = (opts) => {
  Object.defineProperty(globalThis, "navigator", {
    value: opts.noClipboard ? {} : { clipboard: opts.noWrite ? { writeText: () => Promise.resolve() } : { write: (items) => { imgWrites.push(items); return imgWrite(items); } } },
    configurable: true,
  });
  if (opts.noItem) delete globalThis.ClipboardItem;
  else globalThis.ClipboardItem = FakeItem;
};
const doneBefore = done.length;
// PNG taken: written at once as image/png, answered true only after the import returned.
setImageClipboard({});
setImage(PNG, 40);
assert.equal(imgWrites.length, 1, "write begun synchronously, within the gesture");
assert.ok(imgWrites[0][0] instanceof FakeItem && imgWrites[0][0].items["image/png"] instanceof Blob, "image/png item");
assert.equal(imgWrites[0][0].items["image/png"].size, PNG.length, "the PNG's bytes as they are");
assert.equal(done.length, doneBefore, "never answered before the import returns");
await settle();
assert.deepEqual(done.at(-1), [40, 1], "PNG taken told true");
// Refused (not focused, no leave): false.
imgWrite = () => Promise.reject(new Error("NotAllowedError"));
setImage(PNG, 41);
await settle();
assert.deepEqual(done.at(-1), [41, 0], "refused write told false");
// Throwing at once: false, nothing thrown out of the import.
imgWrite = () => { throw new Error("boom"); };
setImage(PNG, 42);
await settle();
assert.deepEqual(done.at(-1), [42, 0], "throwing write told false");
imgWrite = () => Promise.resolve();
// Not a PNG, no host converter: false without writing.
const writesBefore = imgWrites.length;
setImage(JPEG, 43);
await settle();
assert.deepEqual(done.at(-1), [43, 0], "non-PNG without converter told false");
assert.equal(imgWrites.length, writesBefore, "non-PNG never written raw");
// Empty bytes: false without writing.
setImage([], 44);
await settle();
assert.deepEqual(done.at(-1), [44, 0], "empty told false");
assert.equal(imgWrites.length, writesBefore, "empty never written");
// No ClipboardItem, no write(), no Clipboard API: false.
setImageClipboard({ noItem: true });
setImage(PNG, 45);
setImageClipboard({ noWrite: true });
setImage(PNG, 46);
setImageClipboard({ noClipboard: true });
setImage(PNG, 47);
await settle();
assert.deepEqual(done.slice(-3), [[45, 0], [46, 0], [47, 0]], "no ClipboardItem / write / API told false");
// id 0 (a write nobody waits on): nothing told.
setImageClipboard({});
const n0 = done.length;
setImage(PNG, 0);
await settle();
assert.equal(done.length, n0, "id 0 answered to nobody");
// A copied secret's timed clear is dropped once a picture replaced it.
Object.defineProperty(globalThis, "navigator", {
  value: { clipboard: { writeText: (s) => { simClip = s; return Promise.resolve(); }, readText: () => Promise.resolve(simClip), write: () => { simClip = "<picture>"; return Promise.resolve(); } } },
  configurable: true,
});
setSecret("secret-K", 60000, 48);
await settle();
setImage(PNG, 49);
await settle();
assert.deepEqual(done.at(-1), [49, 1]);
bridge.mb_web_clipboard_secret_off();
await settle();
assert.equal(simClip, "<picture>", "secret_off after a picture replaced the secret leaves the picture");
// The page's host's own clipboardImageThen used where it has one, given a copy of the bytes, begun synchronously.
const hostImg = [];
globalThis.__mbhost.clipboardImageThen = (bytes) => {
  hostImg.push(Array.from(bytes));
  return Promise.resolve(bytes[0] === 0x89);
};
setImage(PNG, 50);
setImage(JPEG, 51);
assert.deepEqual(hostImg, [PNG, JPEG], "host's image write begun synchronously with the bytes");
await settle();
assert.deepEqual(done.slice(-2), [[50, 1], [51, 0]], "host's answers passed on");
globalThis.__mbhost.clipboardImageThen = () => Promise.reject(new Error("x"));
setImage(PNG, 52);
globalThis.__mbhost.clipboardImageThen = () => "yes";
setImage(PNG, 53);
await settle();
assert.deepEqual(done.slice(-2), [[52, 0], [53, 0]], "host rejecting or answering not-true told false");
delete globalThis.__mbhost.clipboardImageThen;

// web/host.js's own clipboardImageThen (H.clipboardImageThen), lifted out of the page's host and run against a fake
// browser: a PNG written as it is; another picture decoded and drawn into a PNG (handed to the write as a promise,
// begun at once); false with no bytes, no API, an undecodable picture or a refused write.
{
  const { readFileSync } = await import("node:fs");
  const src = readFileSync(new URL("../web/host.js", import.meta.url), "utf8");
  const start = src.indexOf("  H.clipboardImageThen = (bytes) => {");
  assert.ok(start >= 0, "host.js defines H.clipboardImageThen");
  const end = src.indexOf("\n  };\n", start);
  assert.ok(end > start, "H.clipboardImageThen ends");
  const body = src.slice(start, end + "\n  };\n".length);
  const make = new Function("H", "navigator", "ClipboardItem", "createImageBitmap", "OffscreenCanvas", "document", body + "\nreturn H.clipboardImageThen;");
  const writes = [];
  let refuse = false;
  const nav = { clipboard: { write: (items) => { writes.push(items); return refuse ? Promise.reject(new Error("no")) : Promise.all(Object.values(items[0].items).map((v) => Promise.resolve(v))).then(() => undefined); } } };
  const drawn = [];
  class FakeCanvas {
    constructor(w, h) { this.w = w; this.h = h; }
    getContext() { return { drawImage: (bmp) => drawn.push([bmp.width, bmp.height, this.w, this.h]) }; }
    convertToBlob(o) { return Promise.resolve(new Blob([new Uint8Array(PNG)], { type: o.type })); }
  }
  const decode = (blob) => blob.arrayBuffer().then((b) => {
    const u8 = new Uint8Array(b);
    if (u8[0] !== 0xff) throw new Error("undecodable");
    return { width: 3, height: 2, close() {} };
  });
  const H = {};
  const imageThen = make(H, nav, FakeItem, decode, FakeCanvas, undefined);
  assert.equal(await imageThen(Uint8Array.from(PNG)), true, "host.js: PNG taken");
  assert.equal(writes.at(-1)[0].items["image/png"].type, "image/png");
  assert.equal(writes.at(-1)[0].items["image/png"].size, PNG.length, "host.js: PNG written as it is");
  const p = imageThen(Uint8Array.from(JPEG));
  assert.equal(writes.length, 2, "host.js: non-PNG write begun at once (within the gesture)");
  assert.ok(writes[1][0].items["image/png"] instanceof Promise, "host.js: the converted PNG handed as a promise");
  assert.equal(await p, true, "host.js: JPEG converted and taken");
  assert.deepEqual(drawn.at(-1), [3, 2, 3, 2], "host.js: drawn once at its own size");
  assert.equal(await imageThen(Uint8Array.from([1, 2, 3])), false, "host.js: undecodable told false");
  assert.equal(await imageThen(new Uint8Array(0)), false, "host.js: empty told false");
  refuse = true;
  assert.equal(await imageThen(Uint8Array.from(PNG)), false, "host.js: refused told false");
  refuse = false;
  assert.equal(await make({}, {}, FakeItem, decode, FakeCanvas, undefined)(Uint8Array.from(PNG)), false, "host.js: no Clipboard API told false");
  assert.equal(await make({}, nav, undefined, decode, FakeCanvas, undefined)(Uint8Array.from(PNG)), false, "host.js: no ClipboardItem told false");
  assert.equal(await make({}, nav, FakeItem, undefined, FakeCanvas, undefined)(Uint8Array.from(JPEG)), false, "host.js: non-PNG with no decoder told false");
}

console.log("clipboard bridge: ok");
