#!/usr/bin/env node
// Files dragged in from outside and let go on the page (web/host.js setupInput's drag events and H.dropFiles), against
// a minimal fake DOM: said on `invar.drop` as the desktop hosts say them (packages/ui/src/drop.pion): `over` where on
// the canvas they are, `left` only once the last of nested dragenter/dragleave goes (or the window blurs), and a
// `drop` naming a pick made in the drop's own event; that pick read only as the app asks (H.pickState), folders left
// out, a file empty of bytes kept, at most 50 files, one over 16 MiB (or the app's own limit: H.setDropInlineLimit)
// held, never read once let go (H.pickEnd).
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { fileURLToPath } from "node:url";
import { dirname, join } from "node:path";
import vm from "node:vm";
import v8 from "node:v8";

// (a collection asked for by the test: what the page no longer holds is gone after it)
v8.setFlagsFromString("--expose-gc");
const gc = vm.runInNewContext("gc");

const root = join(dirname(fileURLToPath(import.meta.url)), "..");
const hostSrc = readFileSync(join(root, "web/host.js"), "utf8");

class FakeEvent {
  constructor(type, init = {}) {
    this.type = type;
    this.timeStamp = 1;
    Object.assign(this, init);
    this.defaultPrevented = false;
  }
  preventDefault() { this.defaultPrevented = true; }
  stopPropagation() {}
}

class FakeTarget {
  constructor() { this.listeners = new Map(); this.listenerOpts = new Map(); }
  addEventListener(type, fn, opts) {
    if (!this.listeners.has(type)) this.listeners.set(type, []);
    if (!this.listenerOpts.has(type)) this.listenerOpts.set(type, []);
    this.listeners.get(type).push(fn);
    this.listenerOpts.get(type).push(opts);
  }
  removeEventListener(type, fn) {
    const l = this.listeners.get(type) || [];
    const o = this.listenerOpts.get(type) || [];
    const i = l.indexOf(fn);
    if (i >= 0) {
      l.splice(i, 1);
      o.splice(i, 1);
    }
  }
  dispatch(type, init) {
    const ev = new FakeEvent(type, { target: this, ...init });
    for (const fn of [...(this.listeners.get(type) || [])]) fn(ev);
    return ev;
  }
}

// A WebGL2 context that does nothing: constants are numbers, queries answer "fine", objects are tokens.
function fakeGL(canvas) {
  const consts = new Map();
  const answers = {
    getError: () => 0,
    getExtension: () => null,
    getShaderParameter: () => true,
    getProgramParameter: () => true,
    getShaderInfoLog: () => "",
    getProgramInfoLog: () => "",
    getParameter: () => 4096,
    getUniformLocation: () => ({}),
    getAttribLocation: () => 0,
    getUniformBlockIndex: () => 0,
    isContextLost: () => false,
    checkFramebufferStatus: (t) => gl.FRAMEBUFFER_COMPLETE,
    getSupportedExtensions: () => [],
    getContextAttributes: () => ({ alpha: true }),
  };
  const gl = new Proxy({ canvas, drawingBufferWidth: 1, drawingBufferHeight: 1 }, {
    get(t, k) {
      if (k in t) return t[k];
      if (typeof k !== "string") return undefined;
      if (/^[A-Z0-9_]+$/.test(k)) {
        if (!consts.has(k)) consts.set(k, consts.size + 1);
        return consts.get(k);
      }
      if (answers[k]) return answers[k];
      return () => ({});
    },
  });
  return gl;
}

class FakeElement extends FakeTarget {
  constructor(tag, d) {
    super();
    this.ownerDocument = d;
    this.tagName = tag.toUpperCase();
    this.children = [];
    this.parentNode = null;
    this.attrs = new Map();
    this.style = { cssText: "" };
    this.dataset = {};
    this.id = "";
    this.type = tag === "textarea" ? "textarea" : "text";
    this.value = "";
    this.selectionStart = 0;
    this.selectionEnd = 0;
    this.tabIndex = 0;
    this.textContent = "";
    this.width = 300;
    this.height = 150;
    this.clientWidth = 400;
    this.clientHeight = 300;
  }
  get attributes() { return [...this.attrs].map(([name, value]) => ({ name, value })); }
  setAttribute(k, v) { this.attrs.set(k, String(v)); }
  getAttribute(k) { return this.attrs.has(k) ? this.attrs.get(k) : null; }
  removeAttribute(k) { this.attrs.delete(k); }
  hasAttribute(k) { return this.attrs.has(k); }
  appendChild(c) { return this.insertBefore(c, null); }
  insertBefore(c, ref) {
    if (c.parentNode) c.parentNode.removeChild(c);
    const i = ref ? this.children.indexOf(ref) : -1;
    if (i >= 0) this.children.splice(i, 0, c);
    else this.children.push(c);
    c.parentNode = this;
    return c;
  }
  removeChild(c) {
    const i = this.children.indexOf(c);
    if (i >= 0) this.children.splice(i, 1);
    c.parentNode = null;
    return c;
  }
  get nextSibling() {
    if (!this.parentNode) return null;
    const s = this.parentNode.children;
    return s[s.indexOf(this) + 1] || null;
  }
  remove() { if (this.parentNode) this.parentNode.removeChild(this); }
  contains(o) { for (let n = o; n; n = n.parentNode) if (n === this) return true; return false; }
  focus() {
    const d = this.ownerDocument;
    if (d.activeElement === this) return;
    const was = d.activeElement;
    d.activeElement = this;
    if (was && was !== d.body) was.dispatch("blur");
    this.dispatch("focus");
  }
  blur() {
    const d = this.ownerDocument;
    if (d.activeElement !== this) return;
    d.activeElement = d.body;
    this.dispatch("blur");
  }
  setSelectionRange(s, e) { this.selectionStart = s; this.selectionEnd = e; }
  setPointerCapture() {}
  click() {}
  releasePointerCapture() {}
  getBoundingClientRect() { return this.rect || { left: 0, top: 0, width: 400, height: 300, right: 400, bottom: 300 }; }
  getContext(kind) { return kind === "webgl2" ? fakeGL(this) : null; }
  querySelector() { return null; }
  querySelectorAll() { return []; }
}

const doc = new FakeTarget();
Object.assign(doc, {
  title: "",
  visibilityState: "visible",
  readyState: "complete",
  currentScript: null,
  createElement: (tag) => new FakeElement(tag, doc),
  createElementNS: (_ns, tag) => new FakeElement(tag, doc),
  getElementById(id) {
    const walk = (n) => {
      if (n.id === id) return n;
      for (const c of n.children) { const f = walk(c); if (f) return f; }
      return null;
    };
    return walk(doc.documentElement);
  },
  querySelector() { return null; },
  querySelectorAll() { return []; },
});
doc.documentElement = new FakeElement("html", doc);
doc.head = new FakeElement("head", doc);
doc.body = new FakeElement("body", doc);
doc.documentElement.appendChild(doc.head);
doc.documentElement.appendChild(doc.body);
doc.activeElement = doc.body;
const canvas = doc.createElement("canvas");
canvas.id = "c";
// the canvas set in from the page's corner: what is said of a drag is where it is on the canvas, as a pointer's is
canvas.rect = { left: 30, top: 40, width: 400, height: 300, right: 430, bottom: 340 };
const ta = doc.createElement("textarea");
ta.id = "ime";
doc.body.appendChild(canvas);
doc.body.appendChild(ta);

const win = new FakeTarget();
const noop = () => {};
Object.assign(win, {
  document: doc,
  location: { href: "http://localhost/", search: "", hash: "", origin: "http://localhost", pathname: "/" },
  navigator: { userAgent: "node", platform: "MacIntel", maxTouchPoints: 0, language: "en", languages: ["en"] },
  devicePixelRatio: 1,
  innerWidth: 400,
  innerHeight: 300,
  performance: { now: () => 0, timeOrigin: 0 },
  requestAnimationFrame: () => 0,
  cancelAnimationFrame: noop,
  setTimeout: () => 0,
  clearTimeout: noop,
  setInterval: () => 0,
  clearInterval: noop,
  queueMicrotask,
  matchMedia: () => ({ matches: false, addEventListener: noop, removeEventListener: noop, addListener: noop }),
  getComputedStyle: () => ({ backgroundColor: "", getPropertyValue: () => "" }),
  URL, URLSearchParams, TextEncoder, TextDecoder, Promise, Map, Set, WeakMap, Math, Date, JSON, Array, Uint8Array,
  Float32Array, Float64Array, Int32Array, Uint32Array, Uint16Array, Int16Array, Uint8ClampedArray, ArrayBuffer,
  DataView, Error, TypeError, Object, String, Number, Boolean, Symbol, Proxy, Reflect, console,
  ResizeObserver: class { observe() {} unobserve() {} disconnect() {} },
  MutationObserver: class { observe() {} disconnect() {} },
  history: { replaceState: noop, pushState: noop, state: null },
  localStorage: { getItem: () => null, setItem: noop, removeItem: noop },
  sessionStorage: { getItem: () => null, setItem: noop, removeItem: noop },
  fetch: () => new Promise(noop),
  addEventListener: FakeTarget.prototype.addEventListener,
});
win.window = win;
win.self = win;
win.globalThis = win;
win.visualViewport = null;
const ctx = vm.createContext(win);
vm.runInContext(hostSrc, ctx, { filename: "web/host.js" });
const H = win.__mbhost;
assert.ok(H && typeof H.run === "function" && typeof H.dropFiles === "function", "host.js exposes run and dropFiles");
const noopFn = () => {};
H.run("drop test", noopFn, noopFn, noopFn, noopFn, noopFn);
const outside = [];
H.setOutside((kind, id, state) => outside.push([kind, id, state]));

const settle = async () => {
  for (let i = 0; i < 8; i++) await new Promise((r) => setImmediate(r));
};
// what the page posted on `invar.drop` since last asked, in order (as ui takes it: postTake, postNext, postJson)
const drops = () => {
  const out = [];
  const n = H.postTake();
  for (let i = 0; i < n; i++) {
    const ch = H.postNext();
    if (ch === "invar.drop") out.push(JSON.parse(H.postJson()));
  }
  return out;
};
drops();

const filesDt = (extra = {}) => ({ types: ["Files"], dropEffect: "none", ...extra });
let reads = 0;
const file = (name, bytes) => ({
  name,
  size: bytes.length,
  arrayBuffer: async () => { reads++; return Uint8Array.from(bytes).buffer; },
});
const fileItem = (f) => ({ kind: "file", webkitGetAsEntry: () => ({ isFile: true, isDirectory: false, name: f.name }), getAsFile: () => f });
const dirItem = (name) => ({
  kind: "file",
  webkitGetAsEntry: () => ({ isFile: false, isDirectory: true, name }),
  getAsFile: () => ({ name, size: 0, arrayBuffer: async () => { throw new Error("a folder is never read"); } }),
});
const child = doc.createElement("div");

// 1. dragenter / dragover with files: taken (default prevented), `over` where on the canvas (its offset taken off)
let ev = win.dispatch("dragenter", { dataTransfer: filesDt(), clientX: 130, clientY: 140 });
assert.equal(ev.defaultPrevented, true, "dragenter with files prevented");
assert.deepEqual(drops(), [{ type: "over", x: 100, y: 100, wid: 0 }], "dragenter says over in canvas points");
const dt = filesDt();
ev = win.dispatch("dragover", { dataTransfer: dt, clientX: 131, clientY: 141 });
assert.equal(ev.defaultPrevented, true, "dragover with files prevented");
assert.equal(dt.dropEffect, "copy", "dragover shows a copy");
// moves said before the app takes them: only the latest kept; one at the same place, none
win.dispatch("dragover", { dataTransfer: filesDt(), clientX: 135, clientY: 145 });
win.dispatch("dragover", { dataTransfer: filesDt(), clientX: 135, clientY: 145 });
assert.deepEqual(drops(), [{ type: "over", x: 105, y: 105, wid: 0 }], "moves coalesced to the latest, the same place said once");

// 2. nested elements: entering a child and leaving it is no `left`; leaving the last one is
win.dispatch("dragenter", { target: child, dataTransfer: filesDt(), clientX: 135, clientY: 145 });
win.dispatch("dragleave", { dataTransfer: filesDt(), clientX: 135, clientY: 145 });
assert.deepEqual(drops(), [], "crossing into a child says nothing (no left, no move)");
win.dispatch("dragleave", { target: child, dataTransfer: filesDt() });
assert.deepEqual(drops(), [{ type: "left", wid: 0 }], "the last leave says left");
win.dispatch("dragleave", { dataTransfer: filesDt() });
assert.deepEqual(drops(), [], "a stray leave after says nothing");

// 3. a drag without files (words): left to the browser
ev = win.dispatch("dragover", { dataTransfer: { types: ["text/plain"] }, clientX: 10, clientY: 10 });
assert.equal(ev.defaultPrevented, false, "a drag of words keeps its default");
ev = win.dispatch("dragenter", { dataTransfer: { types: ["text/plain"] }, clientX: 10, clientY: 10 });
assert.equal(ev.defaultPrevented, false);
assert.deepEqual(drops(), [], "nothing said of words dragged");

// 4. the window losing focus mid-drag ends it
win.dispatch("dragenter", { dataTransfer: filesDt(), clientX: 50, clientY: 60 });
win.dispatch("blur", {});
assert.deepEqual(drops(), [{ type: "over", x: 20, y: 20, wid: 0 }, { type: "left", wid: 0 }], "blur says left");
win.dispatch("dragleave", { dataTransfer: filesDt() });
assert.deepEqual(drops(), [], "nothing more after blur");

// 5. several files let go: one pick made in the drop's event, said at once; folders out, an empty file kept
const a = file("a.txt", [104, 105]);
const empty = file("empty.txt", []);
const b = file("b.bin", [1, 2, 3]);
win.dispatch("dragenter", { dataTransfer: filesDt(), clientX: 80, clientY: 90 });
reads = 0;
ev = win.dispatch("drop", {
  dataTransfer: filesDt({ items: [fileItem(a), dirItem("photos"), fileItem(empty), { kind: "string" }, fileItem(b)] }),
  clientX: 70, clientY: 75,
});
assert.equal(ev.defaultPrevented, true, "drop with files prevented (the browser opens none)");
let said = drops();
assert.equal(said.length, 2, `over then drop: ${JSON.stringify(said)}`);
const d = said[1];
assert.equal(d.type, "drop");
assert.deepEqual([d.x, d.y, d.wid, d.paths], [40, 35, 0, []], "drop where on the canvas, no paths");
assert.ok(d.pick > 0, "drop names its pick");
assert.equal(reads, 0, "nothing read as it is let go");
assert.equal(H.pickState(d.pick), 0, "asked: reading");
await settle();
assert.equal(H.pickState(d.pick), 1, "read");
assert.equal(H.pickCount(d.pick), 3, "the folder left out");
assert.deepEqual([0, 1, 2].map((i) => H.pickName(d.pick, i)), ["a.txt", "empty.txt", "b.bin"]);
assert.deepEqual(Array.from(H.pickBytes(d.pick, 0)), [104, 105]);
assert.equal(H.pickBytes(d.pick, 1).length, 0, "an empty file kept, empty");
assert.equal(H.pickInfo(d.pick, 1), "0\t0\t");
assert.deepEqual(Array.from(H.pickBytes(d.pick, 2)), [1, 2, 3]);
assert.deepEqual(outside.filter((o) => o[0] === 3), [[3, d.pick, 1]], "told once read");
H.pickEnd(d.pick);
assert.equal(H.pickState(d.pick), -1);

// 6. folders only: no pick, `left` said instead of a drop
const before = H.dropFiles({ items: [fileItem(file("probe", [1]))] });
H.pickEnd(before);
win.dispatch("dragenter", { dataTransfer: filesDt(), clientX: 80, clientY: 90 });
win.dispatch("drop", { dataTransfer: filesDt({ items: [dirItem("x"), dirItem("y")] }), clientX: 80, clientY: 90 });
said = drops();
assert.deepEqual(said.map((m) => m.type), ["over", "left"], `folders only: left, no drop: ${JSON.stringify(said)}`);
assert.equal(H.pickState(before + 1), -1, "no pick made for folders only");

// 7. at most 50 files; one over 16 MiB held, never read
const many = [];
for (let i = 0; i < 60; i++) many.push(fileItem(file(`f${i}`, [i])));
const big = { name: "movie.mp4", size: 20 * 1024 * 1024, arrayBuffer: async () => { throw new Error("a held file is never read whole"); } };
many.splice(3, 0, fileItem(big));
let id = H.dropFiles({ items: many });
assert.equal(H.pickState(id), 0);
await settle();
assert.equal(H.pickCount(id), 50, "capped at 50 files");
assert.equal(H.pickName(id, 3), "movie.mp4");
const [hid, size, src] = H.pickInfo(id, 3).split("\t");
assert.ok(Number(hid) > 0, "big file held");
assert.equal(Number(size), 20 * 1024 * 1024);
assert.equal(src, "");
assert.equal(H.pickBytes(id, 3).length, 0);
assert.equal(H.heldFile(Number(hid)), big, "held file handed over as is");
H.pickEnd(id);

// 8. let go unread (nothing took it): never read; let go mid-read: never told, what it held let go
reads = 0;
id = H.dropFiles({ items: [fileItem(file("u", [1]))] });
H.pickEnd(id);
await settle();
assert.equal(reads, 0, "a drop nothing took is never read");
// (the held id the next held file gets: a probe's own, plus one)
const heldNext = async () => {
  const probe = H.dropFiles({ items: [fileItem({ name: "p", size: 17 * 1024 * 1024, arrayBuffer: async () => new ArrayBuffer(0) })] });
  H.pickState(probe);
  const h = Number(H.pickInfo(probe, 0).split("\t")[0]);
  H.pickEnd(probe);
  H.heldFile(h);
  return h + 1;
};
let release;
const slow = { name: "slow", size: 1, arrayBuffer: () => new Promise((r) => { release = r; }) };
const big2 = { name: "big2", size: 17 * 1024 * 1024, arrayBuffer: async () => { throw new Error("never"); } };
outside.length = 0;
const big2Held = await heldNext();
id = H.dropFiles({ items: [fileItem(big2), fileItem(slow), fileItem(file("after", [5]))] });
assert.equal(H.pickState(id), 0);
await settle();
assert.equal(typeof release, "function", "reading began, waiting on the second file");
H.pickEnd(id);
assert.equal(H.heldFile(big2Held), null, "what the drop held let go at once, before its read under way ends");
release(new Uint8Array([9]).buffer);
await settle();
assert.equal(H.pickState(id), -1);
assert.deepEqual(outside, [], "a drop let go mid-read is never told");

// 8a. let go while its first file is read: the files waiting behind it are let go at once (not kept by the read under
// way till that file is read)
let releaseFirst;
const firstSlow = { name: "first", size: 1, arrayBuffer: () => new Promise((r) => { releaseFirst = r; }) };
const behind = (() => {
  const refs = [];
  const items = [fileItem(firstSlow)];
  for (let i = 0; i < 3; i++) {
    const f = file(`behind${i}`, [i]);
    refs.push(new WeakRef(f));
    items.push(fileItem(f));
  }
  return { refs, id: H.dropFiles({ items }) };
})();
assert.equal(H.pickState(behind.id), 0);
await settle();
assert.equal(typeof releaseFirst, "function", "reading the first file");
H.pickEnd(behind.id);
await new Promise((r) => setImmediate(r));
gc();
assert.deepEqual(behind.refs.map((r) => r.deref() === undefined), [true, true, true],
  "the files behind the one being read are let go before it is read");
releaseFirst(new Uint8Array([1]).buffer);
await settle();
assert.equal(H.pickState(behind.id), -1);

// 8b. a drop all of whose files are held is read at once (no wait): asked, answered in the same call; taken and let
// go then, the event that would say it is never told
outside.length = 0;
id = H.dropFiles({ items: [fileItem({ ...big2, name: "h1" }), fileItem({ ...big2, name: "h2" })] });
assert.equal(H.pickState(id), 1, "all held: answered at once");
assert.equal(H.pickCount(id), 2);
for (const i of [0, 1]) H.heldFile(Number(H.pickInfo(id, i).split("\t")[0]));
H.pickEnd(id);
await settle();
assert.deepEqual(outside, [], "no stale pick event after it was let go");

// 9. no entries to tell folders by: the browser's file list, what cannot be read left out
id = H.dropFiles({
  items: [{ kind: "file", getAsFile: () => null }],
  files: [file("plain.txt", [7]), { name: "folder", size: 0, arrayBuffer: async () => { throw new Error("NotFoundError"); } }],
});
H.pickState(id);
await settle();
assert.equal(H.pickCount(id), 1, "the unreadable folder left out");
assert.equal(H.pickName(id, 0), "plain.txt");
H.pickEnd(id);
assert.equal(H.dropFiles({ files: [] }), 0, "no files: no pick");
assert.equal(H.dropFiles(null), 0);

// 10. at most 32 drops wait unread: the oldest let go as another comes
const waiting = [];
for (let i = 0; i < 33; i++) waiting.push(H.dropFiles({ items: [fileItem(file(`w${i}`, [i]))] }));
assert.equal(H.pickState(waiting[0]), -1, "the oldest unread drop let go");
assert.equal(H.pickState(waiting[1]), 0, "the next still waits");
for (const w of waiting) H.pickEnd(w);

// 10a. the app's own limit for a dropped file read whole (H.setDropInlineLimit: hostapi::set_drop_inline_limit); a
// pick's hold (H.pickStart with 16) keeps 16 MiB whatever it is
const MiB = 1024 * 1024;
const sized = (name, size) => ({ name, size, arrayBuffer: async () => { reads++; return new ArrayBuffer(size); } });
const neverRead = (name, size) => ({ name, size, arrayBuffer: async () => { throw new Error(`${name} is held, never read whole`); } });
// what a drop of these files gives once read: per file, [held?, bytes read]
const dropped = async (...files) => {
  const did = H.dropFiles({ items: files.map(fileItem) });
  H.pickState(did);
  await settle();
  assert.equal(H.pickState(did), 1, "the drop read");
  const got = files.map((_, i) => {
    const h = Number(H.pickInfo(did, i).split("\t")[0]);
    if (h > 0) H.heldFile(h);
    return [h > 0, H.pickBytes(did, i).length];
  });
  H.pickEnd(did);
  return got;
};
assert.equal(H.dropInlineLimit(), 16 * MiB, "16 MiB till told");
assert.deepEqual(await dropped(neverRead("17m", 17 * MiB), sized("16m", 16 * MiB)), [[true, 0], [false, 16 * MiB]],
  "by default: one over 16 MiB held, one of 16 MiB read");
H.setDropInlineLimit(25 * MiB);
assert.equal(H.dropInlineLimit(), 25 * MiB);
assert.deepEqual(await dropped(sized("20m", 20 * MiB), neverRead("26m", 26 * MiB)), [[false, 20 * MiB], [true, 0]],
  "at 25 MiB: 20 MiB read whole, 26 MiB still held");
{
  const inputs = [];
  const make = doc.createElement;
  doc.createElement = (tag) => { const el = make(tag); if (tag === "input") inputs.push(el); return el; };
  const pid = H.pickStart(2 + 16);
  doc.createElement = make;
  assert.ok(pid > 0 && inputs.length === 1, "a pick of files with hold opened");
  const picked = neverRead("picked17m", 17 * MiB);
  inputs[0].files = [picked];
  inputs[0].dispatch("change");
  await settle();
  assert.equal(H.pickState(pid), 1);
  const ph = Number(H.pickInfo(pid, 0).split("\t")[0]);
  assert.ok(ph > 0, "a picked file over 16 MiB is held whatever the drops' limit");
  assert.equal(H.heldFile(ph), picked);
  H.pickEnd(pid);
}
H.setDropInlineLimit(0);
assert.equal(H.dropInlineLimit(), 0);
{
  reads = 0;
  const one = file("one", [1]), none = file("none", []);
  const zid = H.dropFiles({ items: [fileItem(none), fileItem(one)] });
  assert.equal(H.pickState(zid), 1, "all held: answered at once");
  const zh = [0, 1].map((i) => Number(H.pickInfo(zid, i).split("\t")[0]));
  assert.ok(zh[0] > 0 && zh[1] > 0, "at 0: every file held, the empty one and one of one byte");
  assert.equal(H.heldFile(zh[0]), none, "the empty file handed over as is");
  assert.equal(H.heldFile(zh[1]), one, "the one-byte file handed over as is");
  H.pickEnd(zid);
  await settle();
  assert.equal(reads, 0, "at 0: nothing read whole");
}
H.setDropInlineLimit(-1);
assert.equal(H.dropInlineLimit(), 16 * MiB, "below 0: 16 MiB again");
assert.deepEqual(await dropped(neverRead("17m", 17 * MiB)), [[true, 0]]);
H.setDropInlineLimit(Number.NaN);
assert.equal(H.dropInlineLimit(), 16 * MiB, "not a number: 16 MiB");
H.setDropInlineLimit(3.9);
assert.equal(H.dropInlineLimit(), 3, "whole bytes");
H.setDropInlineLimit(512 * MiB);
assert.equal(H.dropInlineLimit(), 256 * MiB, "capped at what one drop reads whole");
assert.deepEqual(
  await dropped(neverRead("300m", 300 * MiB), sized("150m", 150 * MiB), neverRead("120m", 120 * MiB), sized("50m", 50 * MiB)),
  [[true, 0], [false, 150 * MiB], [true, 0], [false, 50 * MiB]],
  "over 256 MiB held; past 256 MiB read in the drop, the rest held");
// (left set past the default, below the 17 MiB files held below, for the stop to put back)
H.setDropInlineLimit(16 * MiB + 1);

// 11. the app stopped (H.stop): every drop let go, what it read and held with it; none taken after
id = H.dropFiles({ items: [fileItem(file("kept", [1, 2]))] });
H.pickState(id);
await settle();
assert.equal(H.pickState(id), 1, "read, not taken yet");
const heldStop = await heldNext();
const heldDrop = H.dropFiles({ items: [fileItem({ ...big2, name: "h3" })] });
assert.equal(H.pickState(heldDrop), 1);
const unread = H.dropFiles({ items: [fileItem(file("unread", [3]))] });
outside.length = 0;
H.stop();
assert.equal(H.pickState(id), -1, "a read drop let go on stop");
assert.equal(H.pickBytes(id, 0).length, 0, "its bytes no longer readable");
assert.equal(H.pickState(heldDrop), -1);
assert.equal(H.heldFile(heldStop), null, "what it held let go on stop");
assert.equal(H.pickState(unread), -1, "an unread drop let go on stop");
assert.equal(H.dropFiles({ items: [fileItem(file("late", [1]))] }), 0, "no drop taken after stop");
assert.equal(H.dropInlineLimit(), 16 * MiB, "the drops' limit back to 16 MiB on stop");
await settle();
assert.deepEqual(outside, [], "nothing told after stop");

console.log("PASS: test-host-drop.mjs (14 checks)");
