#!/usr/bin/env node
// Regression tests for web/host.js H.pickStart (PickKind::Folder = 4, webkitdirectory,
// webkitRelativePath preservation, hybrid >16 MiB holding, cancel, and invalid kind fail-closed).
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";
import vm from "node:vm";

const root = join(dirname(fileURLToPath(import.meta.url)), "..");
const hostSrc = readFileSync(join(root, "web/host.js"), "utf8");

class FakeTarget {
  constructor() { this.listeners = new Map(); }
  addEventListener(type, fn) {
    if (!this.listeners.has(type)) this.listeners.set(type, []);
    this.listeners.get(type).push(fn);
  }
  removeEventListener(type, fn) {
    const l = this.listeners.get(type);
    if (!l) return;
    const i = l.indexOf(fn);
    if (i >= 0) l.splice(i, 1);
  }
  dispatch(type, ev = {}) {
    for (const fn of [...(this.listeners.get(type) || [])]) fn({ target: this, ...ev });
  }
}

const createdInputs = [];
const canvas = Object.assign(new FakeTarget(), {
  style: {},
  width: 300,
  height: 200,
  getBoundingClientRect: () => ({ left: 0, top: 0, width: 300, height: 200 }),
  getContext: () => null,
});
const ime = Object.assign(new FakeTarget(), {
  style: {},
  value: "",
  selectionStart: 0,
  selectionEnd: 0,
  setAttribute() {},
  focus() {},
  blur() {},
});
const doc = Object.assign(new FakeTarget(), {
  getElementById: (id) => (id === "c" ? canvas : id === "ime" ? ime : null),
  createElement: (tag) => {
    const el = Object.assign(new FakeTarget(), {
      tagName: tag.toUpperCase(),
      style: {},
      clicked: 0,
      files: [],
      setAttribute(k, v) { this[k] = v; },
      getContext: () => ({ measureText: () => ({ width: 8 }), fillRect() {}, clearRect() {}, font: "" }),
      click() { this.clicked++; },
      focus() {},
      blur() {},
      remove() {},
    });
    if (tag === "input") createdInputs.push(el);
    return el;
  },
  body: { appendChild() {}, removeChild() {} },
  documentElement: { style: {} },
  visibilityState: "visible",
});

const win = Object.assign(new FakeTarget(), {
  document: doc,
  navigator: { userAgent: "Mozilla/5.0", language: "en-US", languages: ["en-US"], maxTouchPoints: 0 },
  location: { href: "https://example.test/", origin: "https://example.test", protocol: "https:", search: "" },
  URL,
  URLSearchParams,
  console,
  devicePixelRatio: 1,
  innerWidth: 800,
  innerHeight: 600,
  matchMedia: () => Object.assign(new FakeTarget(), { matches: false }),
  requestAnimationFrame: () => 1,
  cancelAnimationFrame: () => {},
  performance: { now: () => 0 },
  setTimeout,
  clearTimeout,
  queueMicrotask,
  TextEncoder,
  TextDecoder,
  Uint8Array,
  ArrayBuffer,
  Promise,
  Map,
  Set,
});
win.window = win;
win.globalThis = win;

vm.runInNewContext(hostSrc, win, { filename: "web/host.js" });
const H = win.__mbhost;
assert.ok(H && typeof H.pickStart === "function", "web/host.js must expose __mbhost.pickStart");

const outside = [];
H.setOutside((kind, id, val) => outside.push([kind, id, val]));

const settle = async () => {
  for (let i = 0; i < 8; i++) await new Promise((r) => setImmediate(r));
};

// 1. Unknown kind (0 or 5) fails closed with 0 and creates no input element.
assert.equal(H.pickStart(0), 0);
assert.equal(H.pickStart(5), 0);
assert.equal(createdInputs.length, 0);

// 2. PickKind::Folder (4 + 16 + 32 = 52): sets webkitdirectory, preserves webkitRelativePath,
//    reads small files into bytes and holds >16 MiB files in heldFiles.
const id = H.pickStart(4 + 16 + 32);
assert.ok(id > 0);
assert.equal(createdInputs.length, 1);
const inp = createdInputs[0];
assert.equal(inp.type, "file");
assert.equal(inp.webkitdirectory, true);
assert.equal(inp.directory, true);
assert.equal(inp.multiple, true);
assert.equal(inp.clicked, 1);

const smallBytes = new TextEncoder().encode("hello-folder");
const bigSize = 20 * 1024 * 1024;
const bigFile = {
  name: "video.mp4",
  webkitRelativePath: "ProjectA/media/video.mp4",
  size: bigSize,
  arrayBuffer: async () => { throw new Error("must not read >16MiB held file into RAM"); },
};
inp.files = [
  {
    name: "readme.md",
    webkitRelativePath: "ProjectA/docs/readme.md",
    size: smallBytes.length,
    arrayBuffer: async () => smallBytes.buffer.slice(0),
  },
  {
    name: "fallback.txt",
    webkitRelativePath: "",
    size: 2,
    arrayBuffer: async () => new Uint8Array([65, 66]).buffer,
  },
  bigFile,
];
inp.dispatch("change");
await settle();

assert.equal(H.pickState(id), 1);
assert.equal(H.pickCount(id), 3);
assert.equal(H.pickName(id, 0), "ProjectA/docs/readme.md");
assert.equal(new TextDecoder().decode(H.pickBytes(id, 0)), "hello-folder");
assert.equal(H.pickInfo(id, 0), `0\t${smallBytes.length}\t`);

assert.equal(H.pickName(id, 1), "fallback.txt");
assert.deepEqual(Array.from(H.pickBytes(id, 1)), [65, 66]);

assert.equal(H.pickName(id, 2), "ProjectA/media/video.mp4");
assert.equal(H.pickBytes(id, 2).length, 0);
const info2 = H.pickInfo(id, 2);
const [hidStr, szStr, srcStr] = info2.split("\t");
const hid = Number(hidStr);
assert.ok(hid > 0);
assert.equal(Number(szStr), bigSize);
assert.equal(srcStr, "");
assert.equal(H.heldFile(hid), bigFile);
assert.equal(H.heldFile(hid), null);
assert.deepEqual(outside[outside.length - 1], [3, id, 1]);
H.pickEnd(id);
assert.equal(H.pickState(id), -1);

// 3. PickKind::Folder cancel yields 0 files cleanly.
const id2 = H.pickStart(4);
assert.ok(id2 > 0);
const inp2 = createdInputs[1];
assert.equal(inp2.webkitdirectory, true);
inp2.dispatch("cancel");
await settle();
assert.equal(H.pickState(id2), 1);
assert.equal(H.pickCount(id2), 0);
H.pickEnd(id2);

console.log("PASS: test-pick-web.mjs (all 3 checks passed)");
