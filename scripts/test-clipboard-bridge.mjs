#!/usr/bin/env node
// Words put on the clipboard with the browser's answer in the web bridge (web/pion_host_bridge.mjs
// mb_web_clipboard_set_then): each write's id answered once through the `web_clipboard_set_done` export as the write
// settles, never before the import returns; true where the write resolves, false where it rejects, throws, or there is
// no Clipboard API; the page's host's own `clipboardSetThen` used where it has one.
import assert from "node:assert/strict";
import { attachHostBridge } from "../web/pion_host_bridge.mjs";

const unhandledRejections = [];
process.on("unhandledRejection", (err) => {
  unhandledRejections.push(err);
});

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

// web/host.js's own clipboardImageThen & deferred clipboardImageBegin/Finish/Cancel, lifted out of the page's host
// and run against a fake browser: a PNG written as it is; another picture decoded and drawn into a PNG (handed to the
// write as a promise, begun at once); deferred begin/finish/cancel/stop lifecycle; false with no bytes, no API, an
// undecodable picture or a refused write.
{
  const { readFileSync } = await import("node:fs");
  const src = readFileSync(new URL("../web/host.js", import.meta.url), "utf8");
  const start = src.indexOf("  function safeNavigatorClipboard() {");
  assert.ok(start >= 0, "host.js defines safeNavigatorClipboard");
  const cancelStart = src.indexOf("  H.clipboardImageCancel = (reqId) => {", start);
  assert.ok(cancelStart > start, "host.js defines H.clipboardImageCancel");
  const end = src.indexOf("\n  };\n", cancelStart);
  assert.ok(end > cancelStart, "H.clipboardImageCancel ends");
  const body = src.slice(start, end + "\n  };\n".length);
  const makeHostClip = (H, navigator, ClipboardItem, createImageBitmap, OffscreenCanvas, document) => {
    const fn = new Function(
      "H", "navigator", "ClipboardItem", "createImageBitmap", "OffscreenCanvas", "document",
      "let stopped = false;\n" + body + "\nreturn { setStopped(v) { stopped = v; }, clearPendingClipImages };",
    );
    return fn(H, navigator, ClipboardItem, createImageBitmap, OffscreenCanvas, document);
  };
  const writes = [];
  let refuse = false;
  let syncThrow = false;
  let writeControl = null;
  const nav = {
    clipboard: {
      write: (items) => {
        writes.push(items);
        if (syncThrow) throw new Error("sync boom");
        if (writeControl) return writeControl(items);
        return refuse
          ? Promise.reject(new Error("no"))
          : Promise.all(Object.values(items[0].items).map((v) => Promise.resolve(v))).then(() => undefined);
      },
    },
  };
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
  const ctrl = makeHostClip(H, nav, FakeItem, decode, FakeCanvas, undefined);
  const imageThen = H.clipboardImageThen;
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
  const HnoApi = {};
  makeHostClip(HnoApi, {}, FakeItem, decode, FakeCanvas, undefined);
  assert.equal(await HnoApi.clipboardImageThen(Uint8Array.from(PNG)), false, "host.js: no Clipboard API told false");
  const HnoItem = {};
  makeHostClip(HnoItem, nav, undefined, decode, FakeCanvas, undefined);
  assert.equal(await HnoItem.clipboardImageThen(Uint8Array.from(PNG)), false, "host.js: no ClipboardItem told false");
  const HnoDec = {};
  makeHostClip(HnoDec, nav, FakeItem, undefined, FakeCanvas, undefined);
  assert.equal(await HnoDec.clipboardImageThen(Uint8Array.from(JPEG)), false, "host.js: non-PNG with no decoder told false");

  // Deferred clipboardImageBegin / Finish / Cancel / stop:
  // 1. cl.write called synchronously inside begin, BEFORE finish; delayed PNG resolves onDone(true) once.
  const bDone = [];
  const wBefore = writes.length;
  const r1 = H.clipboardImageBegin((ok) => bDone.push(["r1", ok]));
  assert.ok(r1 > 0, "host.js begin returns positive reqId");
  assert.equal(writes.length, wBefore + 1, "cl.write called synchronously in begin, before finish");
  assert.ok(writes.at(-1)[0].items["image/png"] instanceof Promise, "begin passes placeholder Promise to ClipboardItem");
  await settle();
  assert.deepEqual(bDone, [], "not settled before finish");
  H.clipboardImageFinish(r1, Uint8Array.from(PNG));
  H.clipboardImageFinish(r1, Uint8Array.from(PNG));
  await settle();
  assert.deepEqual(bDone, [["r1", true]], "delayed PNG delivers onDone(true) once");

  // 2. Delayed non-PNG (JPEG) converts via createImageBitmap + canvas and delivers onDone(true).
  const r2 = H.clipboardImageBegin((ok) => bDone.push(["r2", ok]));
  H.clipboardImageFinish(r2, Uint8Array.from(JPEG));
  await settle();
  assert.deepEqual(bDone.at(-1), ["r2", true], "delayed JPEG converted and delivered true");

  // 3. Empty bytes and undecodable bytes reject placeholder Promise and deliver onDone(false).
  const r3 = H.clipboardImageBegin((ok) => bDone.push(["r3", ok]));
  H.clipboardImageFinish(r3, new Uint8Array(0));
  const r4 = H.clipboardImageBegin((ok) => bDone.push(["r4", ok]));
  H.clipboardImageFinish(r4, Uint8Array.from([1, 2, 3]));
  await settle();
  assert.deepEqual(bDone.slice(-2), [["r3", false], ["r4", false]], "empty/undecodable reject and report false");

  // 4. Cancel is silent, rejects placeholder Promise so old image never lands, and suppresses subsequent finish.
  const landed = [];
  writeControl = (items) =>
    Promise.resolve(items[0].items["image/png"]).then((blob) => { landed.push(blob.size); });
  const r5 = H.clipboardImageBegin((ok) => bDone.push(["r5", ok]));
  H.clipboardImageCancel(r5);
  H.clipboardImageCancel(r5);
  H.clipboardImageFinish(r5, Uint8Array.from(PNG));
  await settle();
  assert.equal(landed.length, 0, "cancelled write never lands on clipboard");
  assert.equal(bDone.filter(([k]) => k === "r5").length, 0, "cancelled write never invokes onDone");

  // 5. Rapid double-click race: begin #1, cancel #1, begin #2, finish #2, late finish #1 -> only #2 lands.
  const r6 = H.clipboardImageBegin((ok) => bDone.push(["r6", ok]));
  H.clipboardImageCancel(r6);
  const r7 = H.clipboardImageBegin((ok) => bDone.push(["r7", ok]));
  H.clipboardImageFinish(r7, Uint8Array.from(PNG));
  H.clipboardImageFinish(r6, Uint8Array.from(PNG));
  await settle();
  assert.deepEqual(landed, [PNG.length], "only the active second write lands");
  assert.equal(bDone.filter(([k]) => k === "r6").length, 0, "first cancelled write stays silent");
  assert.deepEqual(bDone.at(-1), ["r7", true], "second write delivers true");
  writeControl = null;

  // 6. cl.write early reject before finish -> onDone(false) once, placeholder Promise rejected (P2-1).
  let earlyBlobState = "pending";
  writeControl = (items) => {
    items[0].items["image/png"].then(() => { earlyBlobState = "resolved"; }, () => { earlyBlobState = "rejected"; });
    return Promise.reject(new Error("refused"));
  };
  const r8 = H.clipboardImageBegin((ok) => bDone.push(["r8", ok]));
  assert.ok(r8 > 0, "early async reject still returns reqId");
  await settle();
  assert.deepEqual(bDone.at(-1), ["r8", false], "early reject delivers onDone(false) once");
  assert.equal(earlyBlobState, "rejected", "P2-1: early cl.write reject settles placeholder Promise as rejected");
  H.clipboardImageFinish(r8, Uint8Array.from(PNG));
  H.clipboardImageCancel(r8);
  await settle();
  assert.equal(bDone.filter(([k]) => k === "r8").length, 1, "early reject never fires onDone twice");
  writeControl = null;

  // 6b. P1-1: cancel during pending async transcode rejects old blobPromise so old image never overwrites new image.
  {
    let releaseDecode = null;
    const slowDecode = () => new Promise((r) => { releaseDecode = r; });
    const raceLanded = [];
    const raceStates = [];
    const raceNav = {
      clipboard: {
        write: (items) => {
          const idx = raceStates.length;
          raceStates.push("pending");
          const p = items[0].items["image/png"];
          p.then(() => { raceStates[idx] = "resolved"; }, () => { raceStates[idx] = "rejected"; });
          return p.then((blob) => { raceLanded.push(blob.size === PNG.length ? "new" : "old"); });
        },
      },
    };
    class OldCanvas {
      getContext() { return { drawImage() {} }; }
      convertToBlob() { return Promise.resolve(new Blob([new Uint8Array([1, 2, 3])], { type: "image/png" })); }
    }
    const Hrace = {};
    const raceCtrl = makeHostClip(Hrace, raceNav, FakeItem, slowDecode, OldCanvas, undefined);
    const raceDone = [];
    const a1 = Hrace.clipboardImageBegin((ok) => raceDone.push(["a1", ok]));
    Hrace.clipboardImageFinish(a1, Uint8Array.from(JPEG));
    assert.ok(releaseDecode, "async transcode started");
    Hrace.clipboardImageCancel(a1);
    const a2 = Hrace.clipboardImageBegin((ok) => raceDone.push(["a2", ok]));
    Hrace.clipboardImageFinish(a2, Uint8Array.from(PNG));
    releaseDecode({ width: 1, height: 1, close() {} });
    await settle();
    assert.deepEqual(raceStates, ["rejected", "resolved"], "P1-1: cancelled async transcode rejects old blobPromise");
    assert.deepEqual(raceLanded, ["new"], "P1-1: only new image lands; old transcode never overwrites");
    assert.deepEqual(raceDone, [["a2", true]], "P1-1: cancelled transcode never fires onDone");

    // P1-1 with H.stop() during pending async transcode:
    releaseDecode = null;
    const a3 = Hrace.clipboardImageBegin((ok) => raceDone.push(["a3", ok]));
    Hrace.clipboardImageFinish(a3, Uint8Array.from(JPEG));
    assert.ok(releaseDecode, "async transcode started before stop");
    raceCtrl.setStopped(true);
    raceCtrl.clearPendingClipImages();
    releaseDecode({ width: 1, height: 1, close() {} });
    await settle();
    assert.equal(raceStates[2], "rejected", "P1-1: H.stop() rejects in-flight async transcode blobPromise");
    assert.deepEqual(raceLanded, ["new"], "P1-1: H.stop() prevents late transcode from landing");
    assert.deepEqual(raceDone, [["a2", true]], "P1-1: H.stop() never fires onDone");
  }

  // 6c. P2-2: throwing navigator.clipboard getter returns false / 0 cleanly without throwing.
  {
    const throwNav = {};
    Object.defineProperty(throwNav, "clipboard", {
      get() { throw new Error("blocked"); },
      configurable: true,
    });
    const Hthrow = {};
    makeHostClip(Hthrow, throwNav, FakeItem, decode, FakeCanvas, undefined);
    assert.equal(await Hthrow.clipboardImageThen(Uint8Array.from(PNG)), false, "P2-2: clipboardImageThen catches throwing getter");
    assert.equal(Hthrow.clipboardImageBegin(() => {}), 0, "P2-2: clipboardImageBegin catches throwing getter");
  }

  // 7. cl.write synchronous throw -> returns 0, never fires onDone, zero unhandledRejection.
  syncThrow = true;
  const r9 = H.clipboardImageBegin((ok) => bDone.push(["r9", ok]));
  assert.equal(r9, 0, "sync throw returns 0");
  await settle();
  assert.equal(bDone.filter(([k]) => k === "r9").length, 0, "sync throw never fires onDone");
  syncThrow = false;

  // 8. Missing Clipboard API / ClipboardItem -> returns 0.
  assert.equal(HnoApi.clipboardImageBegin(() => bDone.push(["noapi", true])), 0, "no Clipboard API returns 0");
  assert.equal(HnoItem.clipboardImageBegin(() => bDone.push(["noitem", true])), 0, "no ClipboardItem returns 0");

  // 9. H.stop() cleanup rejects pending writes without invoking onDone (zero WASM re-entry), and blocks new begins.
  const stopLanded = [];
  writeControl = (items) =>
    Promise.resolve(items[0].items["image/png"]).then((blob) => { stopLanded.push(blob.size); });
  const r10 = H.clipboardImageBegin((ok) => bDone.push(["r10", ok]));
  assert.ok(r10 > 0);
  ctrl.setStopped(true);
  ctrl.clearPendingClipImages();
  H.clipboardImageFinish(r10, Uint8Array.from(PNG));
  assert.equal(H.clipboardImageBegin(() => bDone.push(["r11", true])), 0, "begin after stop returns 0");
  await settle();
  assert.equal(stopLanded.length, 0, "stopped write never lands");
  assert.equal(bDone.filter(([k]) => k === "r10" || k === "r11").length, 0, "H.stop never re-enters onDone");
  writeControl = null;

  // 10. Bridge wiring (pion_host_bridge.mjs): both delegated to H and direct fallback without H.
  assert.equal(typeof rt.imports.pion_rt.mb_web_clipboard_image_begin, "function", "begin import attached");
  assert.equal(typeof rt.imports.pion_rt.mb_web_clipboard_image_finish, "function", "finish import attached");
  assert.equal(typeof rt.imports.pion_rt.mb_web_clipboard_image_cancel, "function", "cancel import attached");

  const putBytes = (arr) => {
    const u8 = Uint8Array.from(arr);
    const p = top;
    new Uint8Array(mem.buffer, p, u8.length).set(u8);
    top += u8.length + 8;
    return [BigInt(p), BigInt(u8.length)];
  };

  // Delegated through globalThis.__mbhost (using fresh non-stopped host clip)
  const Hlive = {};
  makeHostClip(Hlive, nav, FakeItem, decode, FakeCanvas, undefined);
  globalThis.__mbhost.clipboardImageBegin = Hlive.clipboardImageBegin;
  globalThis.__mbhost.clipboardImageFinish = Hlive.clipboardImageFinish;
  globalThis.__mbhost.clipboardImageCancel = Hlive.clipboardImageCancel;
  const br1 = bridge.mb_web_clipboard_image_begin(60);
  assert.ok(br1 > 0, "bridge begin delegates to H and returns reqId");
  bridge.mb_web_clipboard_image_finish(br1, ...putBytes(PNG));
  await settle();
  assert.deepEqual(done.at(-1), [60, 1], "bridge delegated deferred PNG resolves web_clipboard_set_done(60, 1)");

  const br2 = bridge.mb_web_clipboard_image_begin(61);
  bridge.mb_web_clipboard_image_cancel(br2);
  bridge.mb_web_clipboard_image_finish(br2, ...putBytes(PNG));
  await settle();
  assert.equal(done.filter(([id]) => id === 61).length, 0, "bridge delegated cancel never calls web_clipboard_set_done");

  syncThrow = true;
  const br3 = bridge.mb_web_clipboard_image_begin(62);
  assert.equal(br3, 0, "bridge delegated sync throw returns 0");
  syncThrow = false;
  await settle();
  assert.equal(done.filter(([id]) => id === 62).length, 0, "bridge delegated 0 return never calls web_clipboard_set_done");

  delete globalThis.__mbhost.clipboardImageBegin;
  delete globalThis.__mbhost.clipboardImageFinish;
  delete globalThis.__mbhost.clipboardImageCancel;

  // Direct bridge fallback without H.clipboardImageBegin
  setImageClipboard({});
  imgWrite = (items) =>
    Promise.all(Object.values(items[0].items).map((v) => Promise.resolve(v))).then(() => undefined);
  const br4 = bridge.mb_web_clipboard_image_begin(63);
  assert.ok(br4 > 0, "bridge direct fallback begin returns reqId");
  bridge.mb_web_clipboard_image_finish(br4, ...putBytes(PNG));
  await settle();
  assert.deepEqual(done.at(-1), [63, 1], "bridge direct fallback PNG resolves true");

  const br5 = bridge.mb_web_clipboard_image_begin(64);
  bridge.mb_web_clipboard_image_finish(br5, ...putBytes([]));
  await settle();
  assert.deepEqual(done.at(-1), [64, 0], "bridge direct fallback empty bytes resolves false");

  const br6 = bridge.mb_web_clipboard_image_begin(65);
  bridge.mb_web_clipboard_image_cancel(br6);
  await settle();
  assert.equal(done.filter(([id]) => id === 65).length, 0, "bridge direct fallback cancel stays silent");

  // P2-1 direct bridge fallback: early reject settles placeholder Promise.
  let directEarlyState = "pending";
  imgWrite = (items) => {
    items[0].items["image/png"].then(() => { directEarlyState = "resolved"; }, () => { directEarlyState = "rejected"; });
    return Promise.reject(new Error("refused"));
  };
  const br7 = bridge.mb_web_clipboard_image_begin(66);
  assert.ok(br7 > 0);
  await settle();
  assert.equal(directEarlyState, "rejected", "P2-1: direct fallback early reject settles placeholder Promise");
  assert.deepEqual(done.at(-1), [66, 0]);

  // P2-2 direct bridge fallback: throwing navigator.clipboard getter returns 0 without throwing.
  Object.defineProperty(globalThis, "navigator", {
    value: { get clipboard() { throw new Error("blocked"); } },
    configurable: true,
  });
  assert.equal(bridge.mb_web_clipboard_image_begin(67), 0, "P2-2: bridge direct fallback catches throwing clipboard getter");
}

await settle();
assert.deepEqual(unhandledRejections, [], "zero unhandledRejection events across all clipboard tests");
console.log("clipboard bridge: ok");
