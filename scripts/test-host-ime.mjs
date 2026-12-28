#!/usr/bin/env node
// Web host input method fields (web/host.js H.imeAction / H.setIme) against a minimal fake DOM and a
// no-op WebGL2 context: a secret's field types into a hidden <input type="password">, never into the
// textarea, and neither keeps a secret once its field lets go or another kind of field takes over.
import assert from "node:assert/strict";
// (the pointer events' clock across windows, run with the input method's: web/host.js evClock)
import "./test-host-event-clock.mjs";
import "./test-host-touch-hold.mjs";
// (Shift + vertical wheel horizontal normalization: web/host.js wheel listener)
import "./test-host-wheel.mjs";
import { readFileSync } from "node:fs";
import { fileURLToPath } from "node:url";
import { dirname, join } from "node:path";
import vm from "node:vm";
import { attachHostBridge } from "../web/pion_host_bridge.mjs";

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
  stopPropagation() { this.stopped = true; }
  composedPath() { return this.path ?? []; }
}

class FakeTarget {
  constructor() { this.listeners = new Map(); this.listenerOpts = new Map(); }
  addEventListener(type, fn, opts) {
    if (!this.listeners.has(type)) this.listeners.set(type, []);
    if (!this.listenerOpts.has(type)) this.listenerOpts.set(type, []);
    this.listeners.get(type).push(fn);
    this.listenerOpts.get(type).push(opts);
    opts?.signal?.addEventListener("abort", () => this.removeEventListener(type, fn));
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
    this.words = "";
    this.selectionStart = 0;
    this.selectionEnd = 0;
    this.tabIndex = 0;
    this.textContent = "";
    this.width = 300;
    this.height = 150;
    this.clientWidth = 400;
    this.clientHeight = 300;
  }
  // (as a browser's: an input of one line takes line breaks out of its value, a textarea makes "\n" of "\r\n" and "\r")
  get value() { return this.words; }
  set value(v) { this.words = this.tagName === "INPUT" ? String(v).replace(/[\r\n]/g, "") : this.tagName === "TEXTAREA" ? String(v).replace(/\r\n?/g, "\n") : v; }
  get isConnected() { return this.parentNode ? this.parentNode === this.ownerDocument?.body || this.parentNode.isConnected : false; }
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
    if (this.ownerDocument?.activeElement === c) this.ownerDocument.activeElement = this.ownerDocument.body;
    return c;
  }
  get nextSibling() {
    if (!this.parentNode) return null;
    const s = this.parentNode.children;
    return s[s.indexOf(this) + 1] || null;
  }
  cloneNode() {
    const c = new FakeElement(this.tagName.toLowerCase(), this.ownerDocument);
    for (const [k, v] of this.attrs) c.attrs.set(k, v);
    Object.assign(c.style, this.style);
    return Object.assign(c, { id: this.id, type: this.type, tabIndex: this.tabIndex, value: this.value });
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
  releasePointerCapture() {}
  getBoundingClientRect() { return { left: 0, top: 0, width: 400, height: 300, right: 400, bottom: 300 }; }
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
  AbortController, URL, URLSearchParams, TextEncoder, TextDecoder, Promise, Map, Set, WeakMap, Math, Date, JSON, Array, Uint8Array,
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
assert.ok(H && typeof H.run === "function" && typeof H.setIme === "function" && typeof H.imeAction === "function",
  "host.js exposes __mbhost with run, setIme, imeAction");

const told = [];
const keys = [];
const pointers = [];
H.run("ime test", noop, (kind, x, y, button) => { pointers.push([kind, button]); H.onAsk?.(kind, button); }, noop, (code, mods) => { keys.push([code, mods]); H.onAskKey?.(code, mods); }, (kind, text, a, b) => { told.push([kind, text, a, b]); H.onTold?.(kind, text); });

const pw = doc.body.children.find((el) => el.tagName === "INPUT");
assert.ok(pw, "a password input set up beside the textarea");
assert.equal(pw.type, "password", "the hidden input is a password input");
assert.equal(pw.value, "", "the password input starts empty");
assert.equal(doc.body.children.indexOf(pw), doc.body.children.indexOf(ta) + 1, "placed right after the textarea");
assert.equal(pw.getAttribute("aria-hidden"), null, "no aria-hidden on a focusable input (as the textarea)");
assert.equal(pw.getAttribute("autocomplete"), "off", "no autofill");
assert.equal(pw.tabIndex, -1, "out of the Tab order");

// 1. a secret's field: its words in the password input, focused; the textarea holds nothing
H.imeAction(4);
H.setIme(true, 10, 20, 100, 24, "s3cr3t", 6, 6);
assert.equal(doc.activeElement.tagName, "INPUT", "the password input has the focus");
assert.equal(doc.activeElement.type, "password", "focused input is a password input");
assert.equal(doc.activeElement, pw, "focused input is the window's password input");
assert.equal(pw.value, "s3cr3t", "the secret's words in the password input");
assert.equal(ta.value, "", "the textarea holds no secret");
assert.equal(pw.style.left, "10px", "placed at the caret");
assert.equal(pw.style.top, "20px", "placed at the caret");

// 2. typing into the password input tells the app what changed
told.length = 0;
pw.value = "s3cr3t!";
pw.selectionStart = 7;
pw.selectionEnd = 7;
pw.dispatch("input", {});
assert.deepEqual(told, [[0, "!", 0, 0]], `typed '!' told as an insert: ${JSON.stringify(told)}`);

// 3. back to a plain field: the password input emptied, the textarea focused with the words
H.imeAction(0);
H.setIme(true, 10, 50, 100, 24, "hello", 5, 5);
assert.equal(pw.value, "", "the password input emptied");
assert.equal(doc.activeElement, ta, "the textarea has the focus");
assert.equal(ta.value, "hello", "the plain field's words in the textarea");
told.length = 0;
ta.value = "hello!";
ta.selectionStart = 6;
ta.dispatch("input", {});
assert.deepEqual(told, [[0, "!", 0, 0]], `typed into the textarea told: ${JSON.stringify(told)}`);

// 3b. The app's field comes to what the browser's field has, its words and its caret, whatever is typed, put in and taken
//     away over what is picked in either: an "an" over a picked "a" was told as its "n" alone, which the app then put in
//     place of the "a". Where the browser's caret stays elsewhere than behind what came, the app's is there all the same,
//     and what comes next is told from where the app has it.
{
  const app = { words: "", from: 0, to: 0 };
  const says = () => H.setIme(true, 10, 50, 100, 24, app.words, app.from, app.to);
  // an edit as the browser makes it: `put` in place of what is from `from` to `to` in its field, picked there after it
  // what `left` says, else its caret behind what it put in
  const types = (put, from = ta.selectionStart, to = ta.selectionEnd, left = [from + put.length, from + put.length]) => {
    ta.value = ta.value.slice(0, from) + put + ta.value.slice(to);
    [ta.selectionStart, ta.selectionEnd] = left;
    told.length = 0;
    ta.dispatch("input", {});
    for (const [kind, words, a, b] of told) {
      if (kind === 3) { app.from = a; app.to = b; continue; }
      assert.equal(kind, 0, `told as an edit: ${JSON.stringify(told)}`);
      app.words = app.words.slice(0, app.from) + words + app.words.slice(app.to);
      app.from = app.to = app.from + words.length;
    }
    return told.map(([kind, words, a, b]) => (kind === 3 ? [a, b] : words));
  };
  const holds = (what) => assert.deepEqual([app.words, app.from, app.to], [ta.value, ta.selectionStart, ta.selectionEnd], what);
  const picks = (words, from, to = from) => { Object.assign(app, { words, from, to }); says(); };

  // letter by letter, the app having said its field again between them, or not yet
  for (const again of [true, false]) {
    for (const [words, put, now] of [["a apple", "an", "an apple"], ["I going", "I'm", "I'm going"], ["\u4f60\u597d", "\u4f60\u4eec", "\u4f60\u4eec\u597d"]]) {
      picks(words, 0, 1);
      for (const c of put) {
        assert.deepEqual(types(c), [c], `${c} of ${put} over what is picked of ${words}`);
        if (again) says();
      }
      assert.equal(app.words, now, `${put} over ${words}`);
      holds(`${put} over ${words}`);
    }
  }
  // at once, over what is picked, and over what a keyboard picks for itself (its guess, a word it corrects); and where the
  // browser moved its own caret (the space bar held on a phone's keyboard)
  const all = [
    ["a apple", 0, 1, "an", 0, 1, ["an"]],
    ["one two", 4, 7, "two!", 4, 7, ["two!"]],
    ["\ud83d\ude00", 0, 2, "\ud83d\ude00\ud83d\ude01", 0, 2, ["\ud83d\ude00\ud83d\ude01"]],
    ["abc", 1, 2, "", 1, 2, [""]],
    ["I can sea", 9, 9, "see", 6, 9, [[8, 9], "e"]],
    ["hello world", 11, 11, ",", 5, 5, [[5, 5], ","]],
    ["a apple", 0, 1, "", 7, 7, [[7, 7]]],
    ["aa", 1, 1, "a", 1, 1, ["a"]],
  ];
  for (const [words, from, to, put, a, b, tells] of all) {
    picks(words, from, to);
    assert.deepEqual(types(put, a, b), tells, `"${put}" at ${a} to ${b} of "${words}"`);
    holds(`"${put}" at ${a} to ${b} of "${words}"`);
  }
  // what is behind the caret changed, the caret left where it is, or what came left picked: that changed and nothing else;
  // and typed on at once where the browser has its caret, the app having said its field again by then, or not yet
  const behind = [
    ["ab cd", 2, "xy", 3, 5, [2, 2], [[3, 5], "xy"], "z", 2, "abz xy"],
    ["a\ud83d\ude00b", 1, "\ud83d\ude01", 1, 3, [1, 1], [[1, 3], "\ud83d\ude01"], "x", 1, "ax\ud83d\ude01b"],
    ["a\ud83d\ude00b", 1, "\ud83e\ude00", 1, 3, [1, 1], [[1, 3], "\ud83e\ude00"], "x", 1, "ax\ud83e\ude00b"],
    ["abc", 3, "xyz", 0, 3, [0, 3], [[0, 3], "xyz"], "k", 0, "kxyz"],
  ];
  for (const again of [true, false]) {
    for (const [words, at, put, a, b, left, tells, then, there, now] of behind) {
      picks(words, at);
      assert.deepEqual(types(put, a, b, left), tells, `"${put}" at ${a} to ${b} of "${words}", ${left} left picked`);
      if (again) says();
      types(then, there, there);
      assert.equal(app.words, now, `"${then}" typed on at ${there}`);
      holds(`"${then}" typed on at ${there}`);
    }
  }

  // and whatever else, one after the other
  picks("", 0);
  let seed = 7;
  const any = (n) => { seed = (seed * 48271) % 2147483647; return seed % n; };
  const letters = (most) => Array.from({ length: any(most + 1) }, () => "ab "[any(3)]).join("");
  for (let i = 0; i < 4000; i++) {
    const n = app.words.length, a = any(n + 1), b = a + any(Math.min(4, n - a + 1));
    if (n > 24) picks(letters(6), 0);
    else if (any(3) === 0) picks(app.words, a, b);
    else if (any(3) === 0) says();
    const was = JSON.stringify(app), own = app.words.length >= b && any(4) === 0;
    const put = letters(3), [from, to] = own ? [a, b] : [ta.selectionStart, ta.selectionEnd];
    const now = ta.value.length - (to - from) + put.length, c = any(now + 1), left = any(4) === 0 ? [c, c + any(now - c + 1)] : undefined;
    types(put, from, to, left);
    const what = `${i}: "${put}" at ${from} to ${to} in ${was}${left ? `, ${left} left picked` : ""}: ${JSON.stringify(told)}`;
    if (left) assert.equal(app.words, ta.value, what); else holds(what);
  }
}

// 3c. a composition that ends with its caret in what it put in, or with some of that picked (Chrome on Android leaves both
//     as the input method has them): the app's caret is behind it all the same, and what is typed on at once, the app not
//     having said its field again, is told from there
for (const [left, put, now] of [[[3, 3], "x", "a\u4f60\u597dxb"], [[2, 2], "x", "a\u4f60x\u597db"], [[1, 3], "x", "axb"], [[2, 3], "x", "a\u4f60xb"], [[1, 3], "", "ab"]]) {
  H.setIme(true, 10, 50, 100, 24, "ab", 1, 1);
  told.length = 0;
  ta.dispatch("compositionstart", { data: "" });
  ta.dispatch("compositionupdate", { data: "\u4f60\u597d" });
  ta.value = "a\u4f60\u597db";
  [ta.selectionStart, ta.selectionEnd] = left;
  ta.dispatch("compositionend", { data: "\u4f60\u597d" });
  ta.value = now;
  ta.selectionStart = ta.selectionEnd = left[0] + put.length;
  ta.dispatch("input", {});
  let words = "ab", from = 1, to = 1;
  for (const [kind, text, a, b] of told) {
    if (kind === 1) continue;
    if (kind === 3) { from = a; to = b; continue; }
    words = words.slice(0, from) + text + words.slice(to);
    from = to = from + text.length;
  }
  assert.deepEqual([words, from, to], [now, left[0] + put.length, left[0] + put.length], `composed, ${left} left picked, ${JSON.stringify(put)} put in there: ${JSON.stringify(told)}`);
}
// repeated words, a committed character matching what was selected, and cancelled compositions (the app's text and caret
// follow taPicked and e.data/hadData rather than taEdit against the browser's left selection)
for (const [label, init, sel, upd, endData, compVal, left, now, caret, want] of [
  ["repeat", "你好你好", [2, 2], "你好", "你好", "你好你好你好", [2, 4], "你好x你好你好", 3, ["你好x你好你好", 3, 3]],
  ["single repeat [1,1]", "aa", [1, 1], "a", "a", "aaa", [1, 1], "axaa", 2, ["axaa", 2, 2]],
  ["single repeat [1,2]", "aa", [1, 1], "a", "a", "aaa", [1, 2], "axaa", 2, ["axaa", 2, 2]],
  ["same char over selection", "ab", [1, 2], "b", "b", "ab", [1, 2], "axb", 2, ["axb", 2, 2]],
  ["cancel hadData=true", "ab", [1, 2], "z", "", "a", [1, 1], "ax", 2, ["ax", 2, 2]],
  ["cancel hadData=false", "ab", [1, 2], "", "", "ab", [1, 1], "axb", 2, ["axb", 2, 2]],
]) {
  H.setIme(true, 10, 50, 100, 24, init, sel[0], sel[1]);
  told.length = 0;
  let words = init, [from, to] = sel;
  const apply = () => {
    for (const [kind, text, a, b] of told) {
      if (kind === 1) { if (text) { words = words.slice(0, from) + words.slice(to); to = from; } continue; }
      if (kind === 3) { from = a; to = b; continue; }
      words = words.slice(0, from) + text + words.slice(to);
      from = to = from + text.length;
    }
    told.length = 0;
  };
  ta.dispatch("compositionstart", { data: "" });
  if (upd) { ta.dispatch("compositionupdate", { data: upd }); apply(); }
  ta.value = compVal;
  [ta.selectionStart, ta.selectionEnd] = left;
  ta.dispatch("compositionend", { data: endData });
  apply();
  if (!endData) assert.deepEqual([words, from, to], upd ? ["a", 1, 1] : ["ab", 1, 2], `${label} after cancel`);
  ta.value = now;
  ta.selectionStart = ta.selectionEnd = caret;
  ta.dispatch("input", {});
  apply();
  assert.deepEqual([words, from, to], want, label);
}

// 4. a secret's field letting go: nothing kept, focus gone
H.imeAction(4);
H.setIme(true, 10, 20, 100, 24, "pw123", 5, 5);
assert.equal(doc.activeElement, pw, "password input focused again");
assert.equal(pw.value, "pw123", "the secret in the password input");
assert.equal(ta.value, "", "the textarea emptied on the way to a secret");
H.setIme(false, 0, 0, 0, 0, "", 0, 0);
assert.equal(pw.value, "", "the secret not kept once its field lets go");
assert.notEqual(doc.activeElement, pw, "the password input lets go of the focus");
assert.notEqual(doc.activeElement, ta, "nor the textarea holds it");

// A person's `beforeinput` in `el`, heard as a browser has it heard: in `el` by those that asked for it on its way in, then
// by the others, then on its way out by the page's and the window's, by whom each has as it comes there; what the page does
// as it hears of it (`page`) at `place`, asked for after the host; and whether it is left to the browser.
function saidBefore(el, init, page, place = el) {
  const path = [el, doc.body, doc, win];
  const e = new FakeEvent("beforeinput", { target: el, isTrusted: true, cancelable: true, path, ...init });
  if (page) place.addEventListener("beforeinput", page);
  sendTo(e, path);
  if (page) place.removeEventListener("beforeinput", page);
  return !e.defaultPrevented;
}
function sendTo(e, path) {
  e.stopped = false;
  for (const [i, at] of [path[0], ...path].entries()) {
    const hears = (_, n) => i > 1 || !!at.listenerOpts.get("beforeinput")[n]?.capture === (i === 0);
    for (const f of (at.listeners.get("beforeinput") || []).filter(hears)) f(e);
    if (e.stopped) return;
  }
}

// The same with the browser's turn after it, as Chrome takes it: the text put in over what is picked in `el`, where the
// focus is there and it takes edits, a textarea's line breaks made "\n" and a password input's spaces (none at the end),
// the caret as far on from where it was at first as the text said is long, wherever the page has moved it; then an `input`
// for what the page has put in (`page` gives it), and its own.
function typedIn(el, init, page, place) {
  const inputs = [], began = el.selectionStart;
  if (saidBefore(el, init, (e) => inputs.push(...(page?.(e) ?? [])), place) && doc.activeElement === el && !el.readOnly && !el.disabled) {
    const said = init.data ?? init.dataTransfer.getData();
    const put = el === pw ? said.replace(/[\r\n]+$/, "").replace(/\r\n?|\n/g, " ") : said.replace(/\r\n?/g, "\n");
    const at = el.selectionStart;
    if (put) el.value = el.value.slice(0, at) + put + el.value.slice(el.selectionEnd);
    el.selectionStart = el.selectionEnd = Math.min(began + said.length, el.value.length);
    if (put) inputs.push(init.data && !/[\r\n]/.test(said) ? said : null);
  }
  for (const data of inputs) el.dispatch("input", { isTrusted: true, inputType: init.inputType, data });
}

// 4b. words of several lines, a secret's (a private key) and a message's: typed at their end, in their middle and taken
// from, each edit told at the place it was made at in the field's own text, its line breaks left as they are; told again
// the same, the input left alone
for (const [el, action, kind] of [[pw, 4, "a secret's"], [ta, 0, "a message's"]]) {
  for (const br of ["\n", "\r\n", "\r"]) {
    const key = `a${br}bc${br}`;
    const said = `${kind} ${JSON.stringify(key)}`;
    // (`how` the browser says it: by what the input holds after it alone; as a text put in; that said before it too)
    const edit = (from, to, put, of = key, how = "bare") => {
      H.setIme(true, 10, 20, 100, 24, of, from, to);
      assert.equal(el.value.length, of.length, `${said}: as long in the input as in the field`);
      assert.deepEqual([el.selectionStart, el.selectionEnd], [from, to], `${said}: what is picked`);
      told.length = 0;
      const typed = how === "bare" ? {} : { inputType: "insertText", data: put };
      if (how !== "before" || saidBefore(el, typed)) {
        el.value = el.value.slice(0, from) + put + el.value.slice(to);
        el.selectionStart = el.selectionEnd = from + put.length;
        el.dispatch("input", typed);
      }
      let now = of, a = from, z = to;
      for (const [what, words, x, y] of told) {
        if (what === 3) [a, z] = [x, y];
        else { now = now.slice(0, a) + words + now.slice(z); a = z = a + words.length; }
      }
      const caret = a;
      assert.equal(now, of.slice(0, from) + put + of.slice(to), `${said}, ${from} to ${to} made ${JSON.stringify(put)} (${how}): ${JSON.stringify(told)}`);
      assert.equal(caret, from + put.length, `${said}, ${from} to ${to} made ${JSON.stringify(put)} (${how}): the caret after it`);
      return now;
    };
    const b = 1 + br.length;
    H.imeAction(action);
    edit(key.length, key.length, "x");
    edit(b, b, "x");
    edit(b + 1, b + 1, "x");
    edit(0, 0, "x");
    edit(b, b + 1, "x");
    edit(1, b, "");
    edit(key.length - br.length, key.length, "");
    // (a space over a break is a space: not the break left as it was)
    for (const [from, to, put] of [[1, b, " "], [1, b + 1, " "], [key.length - br.length, key.length, " "], [0, key.length, "a z"], [b, b, " "]]) {
      const now = edit(from, to, put);
      edit(from + put.length, from + put.length, "x", now);
    }
    // (a text put in is told whole, what stands for a break typed over one and the same typed over itself too)
    const over = [[1, b, "\u2028"], [1, b + 1, "\u2028Y"], [1, b + 1, "\u2028b"], [0, b + 1, "a\u2028Z"], [0, b + 2, "a\u2028bc"],
      [0, key.length, "a\u2028bc"], [b, b + 1, "b"], [b, b + 2, "bc"], [b, b + 1, "bb"], [b, b, "b"], [b, b, "\u2028"], [1, b, " "],
      [key.length, key.length, "x"], [0, 0, "a"]];
    for (const how of ["put", "before"]) for (const [from, to, put] of over) {
      const now = edit(from, to, put, key, how);
      assert.deepEqual(told, [[0, put, 0, 0]], `${said}, ${from} to ${to} made ${JSON.stringify(put)} (${how}): told whole`);
      edit(from + put.length, from + put.length, "x", now, how);
    }
    H.setIme(true, 10, 20, 100, 24, key, 0, 0);
    let sets = 0;
    const put = el.setSelectionRange;
    el.setSelectionRange = (a, z) => { sets++; put.call(el, a, z); };
    H.setIme(true, 10, 20, 100, 24, key, 0, 0);
    delete el.setSelectionRange;
    assert.equal(sets, 0, `${said}: told again the same, nothing set again`);
    H.setIme(false, 0, 0, 0, 0, "", 0, 0);
  }
}

// 4c. a text put in that is not all that changed, or not said right, is told by what differs: a correction that reaches
// past the caret, words picked said and others changed, one said to come that never did; a line's end typed is the key
{
  const type = (of, from, to, now, caret, data, before = data) => {
    H.setIme(true, 10, 50, 100, 24, of, from, to);
    told.length = 0;
    keys.length = 0;
    if (before !== null && !saidBefore(ta, { inputType: "insertText", data: before })) return [...told];
    ta.value = now;
    ta.selectionStart = ta.selectionEnd = caret;
    ta.dispatch("input", { isTrusted: true, inputType: "insertText", data });
    return [...told];
  };
  H.imeAction(0);
  assert.deepEqual(type("teh", 3, 3, "the ", 4, " "), [[3, "", 1, 3], [0, "he ", 0, 0]], "a correction with the space typed after it");
  assert.deepEqual(type("teh cat", 3, 3, "the cat", 3, "the"), [[3, "", 1, 3], [0, "he", 0, 0]], "a word replaced with nothing of it picked");
  assert.deepEqual(type("axbc", 1, 2, "axbc", 2, null), [[0, "x", 0, 0]], "a text put in and not said");
  assert.deepEqual(type("axbc", 1, 2, "axbc", 2, "x", null), [[0, "x", 0, 0]], "one not said before it");
  H.setIme(true, 10, 50, 100, 24, "abc", 0, 3);
  assert.ok(saidBefore(ta, { inputType: "insertText", data: "q" }));
  assert.deepEqual(type("abc", 1, 1, "aabc", 1 + 1, "a", null), [[0, "a", 0, 0]], "one said to come that never did");
  assert.deepEqual(type("ab", 1, 1, "a\nb", 2, "\n"), [], "a line's end typed: no text");
  assert.deepEqual(keys, [[7, 0]], `a line's end typed: the key: ${JSON.stringify(keys)}`);
  assert.deepEqual(type("a\nb", 1, 2, "a\nb", 2, "\n"), [[0, "\n", 0, 0]], "a line's end typed over one picked");
  // a text of several lines, as Chrome tells it: said once before, an `input` for each line and break, all there by the first
  // (or not said, by a page's own command)
  const lines = (...what) => {
    const told = linesBy(true, ...what);
    const [, , from, , data, stands, caret] = what;
    if (data === stands && caret === from + stands.length) assert.deepEqual(linesBy(false, ...what), told, "the same told with nothing said before");
    return told;
  };
  const linesBy = (before, el, of, from, to, data, stands, caret, inputs) => {
    H.setIme(true, 10, 50, 100, 24, of, from, to);
    told.length = 0;
    keys.length = 0;
    if (!before || saidBefore(el, { inputType: "insertText", data })) {
      el.value = of.slice(0, from) + stands + of.slice(to);
      el.selectionStart = el.selectionEnd = caret;
      for (const part of inputs) el.dispatch("input", { isTrusted: true, inputType: "insertText", data: part });
    }
    assert.deepEqual(keys, [], `${JSON.stringify(data)} put in: no key`);
    return [...told];
  };
  for (const [from, to] of [[1, 2], [1, 1], [1, 3], [0, 4], [4, 4]]) {
    const gone = [];
    const at = `over ${from} to ${to}`;
    assert.deepEqual(lines(ta, "axbc", from, to, "\na", "\na", from + 2, [null, "a"]), [...gone, [0, "\na", 0, 0]], `a break, then a letter, ${at}`);
    assert.deepEqual(lines(ta, "axbc", from, to, "a\nb", "a\nb", from + 3, ["a", null, "b"]), [...gone, [0, "a\nb", 0, 0]], `two lines ${at}`);
    assert.deepEqual(lines(ta, "axbc", from, to, "a\n", "a\n", from + 2, ["a", null]), [...gone, [0, "a\n", 0, 0]], `a letter, then a break, ${at}`);
    // (a "\r\n" is one character there, and the caret as far on as if it were two; told as said)
    assert.deepEqual(lines(ta, "axbc", from, to, "\r\na", "\na", Math.min(from + 3, from + 2 + 4 - to), [null, "a"]), [...gone, [0, "\r\na", 0, 0]], `a "\\r\\n", then a letter, ${at}`);
  }
  H.imeAction(4);
  assert.deepEqual(lines(pw, "axbc", 1, 2, "a\n", "a", 3, ["a"]), [[0, "a\n", 0, 0]], "a secret's: the break at the end taken out there, told");
  assert.deepEqual(lines(pw, "axbc", 1, 2, "a\nb", "a b", 4, ["a b"]), [[0, "a\nb", 0, 0]], "a secret's: the break made a space there, told");
  assert.deepEqual(lines(pw, "", 0, 0, "甲\r\n乙", "甲乙", 2, ["甲乙"]), [[0, "甲\r\n乙", 0, 0]], "a secret's: the break taken out there, told");
  assert.deepEqual(lines(pw, "abcd", 1, 1, "😀", "😀", 4, ["😀"]), [[0, "😀", 0, 0]], "a secret's: an emoji, the caret told past it");
  assert.deepEqual(lines(pw, "axbc", 1, 2, "a b", "a b", 4, ["a b"]), [[0, "a b", 0, 0]], "a secret's: a space is a space");
  // what the browser itself pastes, drops or corrects there, its text beside the event where it is so for a textarea
  for (const [el, of] of [[pw, "a\nbZ"], [ta, "a\rbZ"]]) for (const inputType of ["insertFromPaste", "insertFromDrop", "insertReplacementText"]) {
    H.imeAction(el === pw ? 4 : 0);
    for (const [put, stands] of [["a\u2028b", "a\u2028b"], ["a\u2028X", "a\u2028X"], ["k\r\nm", el === pw ? "k m" : "k\nm"]]) {
      H.setIme(true, 10, 50, 100, 24, of, 0, 3);
      told.length = 0;
      const said = el === pw ? { inputType, data: put } : { inputType, data: null, dataTransfer: { getData: () => put } };
      if (saidBefore(el, said)) {
        el.value = stands + "Z";
        el.selectionStart = el.selectionEnd = stands.length;
        el.dispatch("input", { isTrusted: true, inputType, data: null });
      }
      assert.deepEqual(told, [[0, put, 0, 0]], `${inputType} of ${JSON.stringify(put)}: told whole, as said`);
    }
  }
  // a text said to come and never put in, or called off by the page, is nobody's: what the page's command puts in next, with
  // nothing said before it, is that alone, and no key (a space is not the line break that was said)
  for (const [el, action] of [[ta, 0], [pw, 4]]) {
    H.imeAction(action);
    const command = (put, left) => {
      const at = el.selectionStart, to = el.selectionEnd;
      if (left) assert.equal(el.value.slice(at, to), left);
      el.value = el.value.slice(0, at) + put + el.value.slice(to);
      el.selectionStart = el.selectionEnd = at + put.length;
      el.dispatch("input", { isTrusted: true, inputType: "insertText", data: put });
    };
    const off = (then) => (e) => { e.preventDefault(); then?.(); };
    for (const [said, put, from, to] of [["\n", " ", 1, 1], ["\r\n", " ", 1, 1], ["\n\n", " ", 1, 1], ["a\nb", "ab", 1, 4], ["a\r\nb", "a b", 1, 4], ["a \nb", "ab", 1, 1]]) {
      const want = [[0, put, 0, 0]];
      for (const when of ["in it", "after it"]) {
        H.setIme(true, 10, 50, 100, 24, "eoldZ", from, to);
        told.length = keys.length = 0;
        saidBefore(el, { inputType: "insertText", data: said }, off(when === "in it" ? () => command(put) : null));
        if (when === "after it") { assert.deepEqual(told, [], "called off: nothing told"); command(put); }
        assert.deepEqual([told, keys], [want, []], `${JSON.stringify(said)} called off, ${JSON.stringify(put)} put in ${when}`);
      }
    }
    H.setIme(true, 10, 50, 100, 24, "eZ", 1, 1);
    told.length = keys.length = 0;
    assert.equal(saidBefore(el, { inputType: "insertText", data: "\n" }), el === ta, "a line's end typed: a textarea's own");
    H.setIme(true, 10, 50, 100, 24, "eZ", 1, 1);
    command(" ");
    assert.deepEqual([told, keys], [[[0, " ", 0, 0]], []], "a line's end that never came, then a space");
    // (a line break that is pasted, dropped or corrected is text, not the key; two of them typed are too)
    for (const inputType of ["insertFromPaste", "insertFromDrop", "insertReplacementText"]) {
      H.setIme(true, 10, 50, 100, 24, "eZ", 1, 1);
      told.length = keys.length = 0;
      typedIn(el, { inputType, data: "\n" });
      assert.deepEqual([told, keys], [el === pw ? [] : [[0, "\n", 0, 0]], []], `a line break by ${inputType}`);
    }
    // (typed on, before the app has said its words again)
    H.setIme(true, 10, 50, 100, 24, "eoldZ", 1, 4);
    told.length = 0;
    typedIn(el, { inputType: "insertText", data: "k\nm" });
    command("x");
    assert.deepEqual(told, [[0, "k\nm", 0, 0], [0, "x", 0, 0]], "two lines, then a letter at once");
  }
  // what the page does as it hears of a text with breaks in it: the text is told as it was said where the browser has put
  // it, with what the page has put in there, each at its place in the app's words, which keep their own line breaks
  const shown = (of, [from, to]) => {
    let now = of, a = from, z = to;
    for (const [what, words, x, y] of told) {
      if (what === 3) [a, z] = [x, y];
      else { now = now.slice(0, a) + words + now.slice(z); a = z = a + words.length; }
    }
    return [now, a, z];
  };
  for (const [el, action] of [[ta, 0], [pw, 4]]) {
    const typed = (of, picked, page, data = "a\nb", place = el) => {
      H.imeAction(action);
      H.setIme(true, 10, 50, 100, 24, of, ...picked);
      told.length = keys.length = 0;
      typedIn(el, { inputType: "insertText", data }, page, place);
      const now = shown(of, picked);
      assert.deepEqual(keys, [], `${JSON.stringify([el.tagName, of, picked])}: no key`);
      return now;
    };
    const put = (words, from = el.selectionStart, to = el.selectionEnd) => {
      el.value = el.value.slice(0, from) + words + el.value.slice(to);
      el.selectionStart = el.selectionEnd = from + words.length;
      return [words];
    };
    const breaks = el === pw ? "x\r\ny" : "x\ry";
    const other = doc.body.appendChild(doc.createElement("textarea"));
    for (const [from, to] of [[1, 4], [1, 1]]) {
      const at = `${el.tagName}, ${from} to ${to}`, over = [from, to], end = "eoldZ".slice(to);
      for (const words of ["*", "old"]) {
        assert.deepEqual(typed("eoldZ", over, () => put(words)), [`e${words}a\nb${end}`, 4 + words.length, 4 + words.length], `${at}: ${words} put in by the page, then the text`);
        assert.equal(el.selectionStart, 4 + words.length, `${at}: the caret after both`);
      }
      for (const [what, page, now, caret] of [
        ["a word put in at the start", () => put("*", 0, 0), "*a\nbeoldZ", 4],
        ["a word put in at the end", () => put("*", 5, 5), "eoldZ*a\nb", 9],
        ["the caret moved to the start", () => { el.setSelectionRange(0, 0); }, "a\nbeoldZ", 3],
        ["the caret moved to the end of what is picked", () => { el.setSelectionRange(4, 4); }, "eolda\nbZ", 7],
        ["others picked", () => { el.setSelectionRange(0, 2); }, "a\nbldZ", 3],
        ["a letter before it changed", () => { put("P", 0, 1); el.setSelectionRange(1, 4); }, "Pa\nbZ", 4],
        ["both ends changed", () => { el.value = "PoldQ"; el.setSelectionRange(1, 4); }, "Pa\nbQ", 4],
        ["other words, the caret in them", () => { el.value = "new"; el.setSelectionRange(1, 1); }, "na\nbew", 4],
        ["kept from the window", (e) => { e.stopPropagation(); }, `ea\nb${end}`, 4],
      ]) assert.deepEqual(typed("eoldZ", over, page), [now, caret, caret], `${at}: ${what}`);
      for (const [what, page, back] of [
        ["called off", (e) => { e.preventDefault(); }],
        ["the focus elsewhere", () => { other.focus(); }],
        ["read only", () => { el.readOnly = true; }, () => { el.readOnly = false; }],
        ["disabled", () => { el.disabled = true; }, () => { el.disabled = false; }],
      ]) {
        typed("eoldZ", over, page);
        assert.deepEqual([told, el.value], [[], "eoldZ"], `${at}, ${what}: nothing put in, nothing told`);
        back?.();
      }
    }
    // (line breaks that only stand there for the app's are never told for its own)
    const all = [0, breaks.length], n = breaks.length;
    assert.deepEqual(typed(breaks, all, () => { el.setSelectionRange(n, n); }), [breaks + "a\nb", n + 3, n + 3], `${el.tagName}: the caret after the breaks`);
    assert.deepEqual(typed(breaks, all, () => { el.setSelectionRange(0, 0); }), ["a\nb" + breaks, 3, 3], `${el.tagName}: the caret before the breaks`);
    assert.deepEqual(typed(breaks, all, () => { put("P", 0, 1); el.setSelectionRange(n, n); }), ["P" + breaks.slice(1) + "a\nb", n + 3, n + 3], `${el.tagName}: a letter before the breaks changed`);
    assert.deepEqual(typed(breaks, all, () => { el.value += "Q"; el.setSelectionRange(0, 0); }), ["a\nb" + breaks + "Q", 3, 3], `${el.tagName}: one after them put in`);
    assert.equal(told.at(-1)[0], 3, `${el.tagName}: the caret told where it is not after all`);
    // (wherever the page hears of it, after the host has asked for it there, and whether it goes on from there or not)
    for (const [where, place] of [["the field", el], ["the document", doc], ["the window", win]]) for (const stop of [false, true]) {
      const at = `${el.tagName}, the caret moved at ${where}${stop ? ", the event stopped there" : ""}`;
      const moved = (e) => { if (stop) e.stopPropagation(); el.setSelectionRange(0, 0); };
      const same = el === pw ? "a b" : "a\nb";
      for (const data of ["a\nb", "a\r\nb"]) assert.deepEqual(typed(same, [3, 3], moved, data, place), [data + same, data.length, data.length], at);
      assert.deepEqual(typed("a\n", [2, 2], moved, "a\n", place), ["a\na\n", 2, 2], `${at}: the same again before it`);
      assert.deepEqual(typed("a", [1, 1], moved, "a\n", place), ["a\na", 2, 2], `${at}: the same and a break before it`);
      assert.deepEqual(typed("aa", [2, 2], moved, "a", place), ["aaa", 1, 1], `${at}: a letter before the same`);
    }
    assert.deepEqual(typed("eoldZ", [1, 4], () => { el.blur(); el.focus(); }), ["ea\nbZ", 4, 4], `${el.tagName}: the focus gone and back`);
    // (all picked, and the page's command puts a text in after it, not over it: the breaks before that stay the app's own)
    for (const br of ["\n", "\r", "\r\n"]) for (const text of [`x${br}y`, `${br}`, `x${br}`, `${br}y${br}`]) for (const said of [true, false]) {
      const at = `${el.tagName}, all of ${JSON.stringify(text)} picked, ${said ? "a text called off and " : ""}another put in`;
      const n = text.length;
      for (const [where, a, z, now, caret] of [["after it", n, n, text + "*", n + 1], ["before it", 0, 0, "*" + text, 1],
        ["over its end", n - 1, n, (text.slice(0, -1) + "*"), n]]) {
        const command = () => {
          el.setSelectionRange(a, z);
          put("*");
          el.dispatch("input", { isTrusted: true, inputType: "insertText", data: "*" });
        };
        H.imeAction(action);
        H.setIme(true, 10, 50, 100, 24, text, 0, n);
        told.length = keys.length = 0;
        if (said) saidBefore(el, { inputType: "insertText", data: "a\nb" }, (e) => { e.preventDefault(); command(); }, doc);
        else command();
        assert.deepEqual([shown(text, [0, n])[0], keys], [now, []], `${at} ${where}`);
        assert.equal(el.selectionStart, caret, `${at} ${where}: the caret`);
        assert.ok(told.every(([, words]) => !words.includes("\u2028")), `${at} ${where}: nothing that only stands there told: ${JSON.stringify(told)}`);
      }
    }
    // (heard no more once the browser's turn is over, however many came)
    const wait = win.setTimeout, after = [], heard = () => [el, doc.body, doc, win].map((at) => (at.listeners.get("beforeinput") || []).length);
    win.setTimeout = (f) => after.push(f);
    const few = heard();
    for (let i = 0; i < 3; i++) typed("eoldZ", [1, 4]);
    for (const f of after) f();
    win.setTimeout = wait;
    assert.deepEqual(heard(), few, `${el.tagName}: no listener left`);
    // (the event once more, by the page, in another field: nobody's)
    for (const left of [() => { other.focus(); }, (e) => { e.stopPropagation(); el.readOnly = true; }]) {
      let kept;
      typed("", [0, 0], (e) => { kept = e; left(e); });
      el.readOnly = false;
      assert.deepEqual(told, [], `${el.tagName}: left`);
      H.setIme(true, 10, 50, 100, 24, "", 0, 0);
      kept.isTrusted = false;
      sendTo(kept, kept.path);
      assert.deepEqual([told, el.value], [[], ""], `${el.tagName}: the event again puts nothing in`);
    }
    doc.body.removeChild(other);
  }
  // a line break alone, typed in a secret's: not put in, and the caret is not moved on by it
  H.imeAction(4);
  for (const br of ["\n", "\r", "\r\n"]) {
    H.setIme(true, 10, 50, 100, 24, "eoldZ", 4, 4);
    told.length = keys.length = 0;
    typedIn(pw, { inputType: "insertText", data: br });
    assert.deepEqual([told, keys, pw.selectionStart], [[], [], 4], `${JSON.stringify(br)} typed in a secret's`);
    typedIn(pw, { inputType: "insertText", data: "a\r\nb" });
    assert.deepEqual([shown("eoldZ", [4, 4])[0], pw.value, pw.selectionStart], ["eolda\r\nbZ", "eolda\u2028\u2028bZ", 8], `${JSON.stringify(br)}, then two lines`);
  }
  // a "\r\n" typed alone: one character there, the caret gone on by two: the key, and the caret after the break
  H.imeAction(0);
  for (const [of, at] of [["eZ", 1], ["eZ", 0], ["eZ", 2], ["a\nb", 1], ["a\nb", 2]]) {
    const now = of.slice(0, at) + "\n" + of.slice(at);
    assert.deepEqual(type(of, at, at, now, Math.min(at + 2, now.length), null, "\r\n"), [], `a "\\r\\n" at ${at} of ${JSON.stringify(of)}: no text`);
    assert.deepEqual([keys, ta.selectionStart, ta.selectionEnd], [[[7, 0]], at + 1, at + 1], `a "\\r\\n" at ${at} of ${JSON.stringify(of)}: the key`);
  }
  assert.deepEqual(type("a😀b", 1, 3, "a😁b", 3, "😁"), [[0, "😁", 0, 0]], "one emoji over another");
  H.setIme(false, 0, 0, 0, 0, "", 0, 0);
}

// 5. a secret's field as the UI says it each frame (ime_action before every set_ime): focus kept, no blur or
// refocus, the textarea empty; then a plain field: the password input emptied, the textarea focused again
H.imeAction(4);
H.setIme(true, 10, 20, 100, 24, "s3cr3t", 6, 6);
assert.equal(doc.activeElement, pw, "password input focused for the secret");
let pwBlurs = 0, pwFocuses = 0;
pw.addEventListener("blur", () => pwBlurs++);
pw.addEventListener("focus", () => pwFocuses++);
for (let frame = 0; frame < 3; frame++) {
  H.imeAction(4);
  H.setIme(true, 10, 20, 100, 24, "s3cr3t", 6, 6);
  assert.equal(doc.activeElement, pw, `frame ${frame}: the password input keeps the focus`);
  assert.equal(pw.value, "s3cr3t", `frame ${frame}: the secret in the password input`);
  assert.equal(ta.value, "", `frame ${frame}: the textarea holds no secret`);
}
assert.equal(pwBlurs, 0, `no blur over repeated frames: ${pwBlurs}`);
assert.equal(pwFocuses, 0, `no refocus over repeated frames: ${pwFocuses}`);
H.imeAction(0);
H.setIme(true, 10, 50, 100, 24, "alice", 5, 5);
assert.equal(pw.value, "", "the password input emptied for the plain field");
assert.equal(doc.activeElement, ta, "the textarea has the focus again");
assert.equal(ta.value, "alice", "the plain field's words in the textarea");

// 6. browserKey: Cmd/Ctrl+Shift+L reaches app (e.g. Lock shortcut) in both window and IME field,
//    while plain Cmd/Ctrl+L (address bar) and Cmd/Ctrl+Shift+R (hard reload) stay with the browser
keys.length = 0;
let ev = ta.dispatch("keydown", { key: "L", metaKey: true, shiftKey: true, ctrlKey: false, altKey: false });
assert.deepEqual(keys, [[1000 + "l".charCodeAt(0), 9]], `IME Cmd+Shift+L forwarded to app: ${JSON.stringify(keys)}`);
assert.equal(ev.defaultPrevented, true, "IME Cmd+Shift+L prevents browser default");
keys.length = 0;
ev = ta.dispatch("keydown", { key: "l", metaKey: true, shiftKey: false, ctrlKey: false, altKey: false });
assert.deepEqual(keys, [], "IME Cmd+L left to browser address bar");
assert.equal(ev.defaultPrevented, false, "IME Cmd+L does not preventDefault");
ev = ta.dispatch("keydown", { key: "R", metaKey: true, shiftKey: true, ctrlKey: false, altKey: false });
assert.deepEqual(keys, [], "IME Cmd+Shift+R left to browser hard reload");
assert.equal(ev.defaultPrevented, false, "IME Cmd+Shift+R does not preventDefault");

H.setIme(false, 0, 0, 0, 0, "", 0, 0);
keys.length = 0;
ev = win.dispatch("keydown", { key: "L", metaKey: true, shiftKey: true, ctrlKey: false, altKey: false });
assert.deepEqual(keys, [[1000 + "l".charCodeAt(0), 9]], `window Cmd+Shift+L forwarded to app: ${JSON.stringify(keys)}`);
assert.equal(ev.defaultPrevented, true, "window Cmd+Shift+L prevents browser default");
keys.length = 0;
ev = win.dispatch("keydown", { key: "l", metaKey: true, shiftKey: false, ctrlKey: false, altKey: false });
assert.deepEqual(keys, [], "window Cmd+L left to browser address bar");
assert.equal(ev.defaultPrevented, false, "window Cmd+L does not preventDefault");
ev = win.dispatch("keydown", { key: "R", metaKey: true, shiftKey: true, ctrlKey: false, altKey: false });
assert.deepEqual(keys, [], "window Cmd+Shift+R left to browser hard reload");
assert.equal(ev.defaultPrevented, false, "window Cmd+Shift+R does not preventDefault");

// 6b. a key catcher's focus (a remote screen, a terminal): Insert and F1-F12 are its own keys; a shortcut on a layout
//     whose key gives no Latin letter goes by the key's place; AltGr is left to type its character. Without a catcher
//     F5 stays the browser's.
{
  const plain = { metaKey: false, ctrlKey: false, altKey: false, shiftKey: false };
  H.setIme(true, 10, 50, 100, 24, "", 0, 0);
  H.keyCatch(true);
  keys.length = 0;
  ev = ta.dispatch("keydown", { ...plain, key: "F5", code: "F5" });
  assert.deepEqual(keys, [[46, 0]], `F5 to the catcher: ${JSON.stringify(keys)}`);
  assert.equal(ev.defaultPrevented, true, "the catcher's F5 is not the browser's reload");
  keys.length = 0;
  ta.dispatch("keydown", { ...plain, key: "Insert", code: "Insert" });
  assert.deepEqual(keys, [[41, 0]], "Insert to the catcher");
  keys.length = 0;
  ev = ta.dispatch("keydown", { ...plain, ctrlKey: true, key: "\u0441", code: "KeyC" });
  assert.deepEqual(keys, [[1000 + "c".charCodeAt(0), 2]], `Ctrl+C on a Cyrillic layout by the key's place: ${JSON.stringify(keys)}`);
  assert.equal(ev.defaultPrevented, true);
  keys.length = 0;
  ev = ta.dispatch("keydown", { ...plain, ctrlKey: true, altKey: true, key: "@", code: "KeyQ", getModifierState: (m) => m === "AltGraph" });
  assert.deepEqual(keys, [], "AltGr types its character through input");
  assert.equal(ev.defaultPrevented, false, "AltGr's key left to the input");
  H.keyCatch(false);
  keys.length = 0;
  ev = ta.dispatch("keydown", { ...plain, key: "F5", code: "F5" });
  assert.ok(!keys.some(([k]) => k === 46), "no catcher: F5 is not the app's");
  assert.equal(ev.defaultPrevented, false, "no catcher: F5 left to the browser");
  H.setIme(false, 0, 0, 0, 0, "", 0, 0);
}

// Physical Space & paired key-up take the host-to-Wasm path even if focus changes before keyup.
{
  // Clear any keys left held by earlier keydown-only test sections before observing outside events.
  win.dispatch("blur");
  const edges = [];
  const spaceEdges = () => edges.filter(([kind]) => kind === 18);
  const keyUpEdges = () => edges.filter(([kind]) => kind === 19);
  const { bridge } = attachHostBridge({
    imports: { pion_rt: {} },
    getExports: () => ({ web_outside: (...event) => edges.push(event) }),
  });
  globalThis.__mbhost = H;
  try {
    assert.equal(bridge.mb_web_set_outside(), 1);
  } finally {
    delete globalThis.__mbhost;
  }

  const space = { key: " ", code: "Space" };
  keys.length = 0;
  win.dispatch("keydown", space);
  assert.deepEqual(keys, [[1032, 0]], "Space keeps its normal keydown event");
  win.dispatch("keydown", { ...space, repeat: true });
  assert.deepEqual(spaceEdges(), [[18, 0, 1]], "repeat keeps a single press edge");

  H.setIme(true, 10, 50, 100, 24, "hello", 5, 5);
  win.dispatch("keyup", { ...space, target: ta });
  win.dispatch("keydown", { ...space, target: ta });
  assert.deepEqual(spaceEdges(), [[18, 0, 1], [18, 0, 0]], "IME receives no Space press edge");
  assert.deepEqual(keyUpEdges(), [[19, 1032, 0]], "Space pressed on canvas releases paired OUTSIDE_KEY_UP even after IME focus");

  // Space pressed inside IME (not dispatched via cb.key) and composing keys must NOT emit OUTSIDE_KEY_UP.
  win.dispatch("keyup", { ...space, target: ta });
  win.dispatch("keydown", { key: "a", code: "KeyA", isComposing: true, target: ta });
  win.dispatch("keyup", { key: "a", code: "KeyA", isComposing: true, target: ta });
  win.dispatch("keydown", { key: "Process", code: "KeyB", keyCode: 229, target: ta });
  win.dispatch("keyup", { key: "b", code: "KeyB", keyCode: 229, target: ta });
  assert.deepEqual(keyUpEdges(), [[19, 1032, 0]], "IME typing and composition emit no stray OUTSIDE_KEY_UP");
  H.setIme(false, 0, 0, 0, 0, "", 0, 0);

  // DOM input targets and browser shortcuts emit no OUTSIDE_KEY_UP.
  const domInput = doc.createElement("input");
  win.dispatch("keydown", { key: "x", code: "KeyX", target: domInput });
  win.dispatch("keyup", { key: "x", code: "KeyX", target: domInput });
  win.dispatch("keydown", { key: "r", code: "KeyR", metaKey: true, ctrlKey: false, altKey: false, shiftKey: false });
  win.dispatch("keyup", { key: "r", code: "KeyR", metaKey: true, ctrlKey: false, altKey: false, shiftKey: false });
  assert.deepEqual(keyUpEdges(), [[19, 1032, 0]], "DOM input and browser shortcuts emit no OUTSIDE_KEY_UP");

  // Shift+1 ('!' down, then Shift released before keyup) preserves exact keydown code on keyup.
  keys.length = 0;
  win.dispatch("keydown", { key: "!", code: "Digit1", shiftKey: true, ctrlKey: false, altKey: false, metaKey: false });
  assert.deepEqual(keys, [[1000 + "!".charCodeAt(0), 1]], "Shift+1 dispatches '!' on keydown");
  win.dispatch("keyup", { key: "1", code: "Digit1", shiftKey: false, ctrlKey: false, altKey: false, metaKey: false });
  assert.deepEqual(keyUpEdges().slice(-1), [[19, 1000 + "!".charCodeAt(0), 0]],
    "keyup emits exact paired code from keydown even if Shift released first");

  const spaceBefore = spaceEdges().length;
  const keyUpBefore = keyUpEdges().length;
  win.dispatch("keydown", space);
  win.dispatch("blur");
  win.dispatch("keydown", space);
  doc.hidden = true;
  doc.dispatch("visibilitychange");
  doc.hidden = false;
  assert.deepEqual(spaceEdges().slice(spaceBefore), [[18, 0, 1], [18, 0, 0], [18, 0, 1], [18, 0, 0]],
    "window blur and hiding the document each release Space");
  assert.deepEqual(keyUpEdges().slice(keyUpBefore), [[19, 1032, 0], [19, 1032, 0]],
    "window blur and hiding the document each release held keys cleanly");
  // Blur with no keys held emits no extra OUTSIDE_KEY_UP.
  win.dispatch("blur");
  assert.equal(keyUpEdges().length, keyUpBefore + 2, "blur with no keys held emits no extra key-up");

  // macOS browsers suppress non-modifier keyup while Meta is held; releasing Meta flushes those keys.
  const metaBefore = keyUpEdges().length;
  win.dispatch("keydown", { key: "k", code: "KeyK", metaKey: true, ctrlKey: false, altKey: false, shiftKey: false });
  win.dispatch("keyup", { key: "Meta", code: "MetaLeft", metaKey: false, ctrlKey: false, altKey: false, shiftKey: false });
  assert.deepEqual(keyUpEdges().slice(metaBefore), [[19, 1000 + "k".charCodeAt(0), 0]],
    "releasing Meta flushes Meta-held keys whose keyup was suppressed");
  // If keyup arrived normally before Meta release, releasing Meta must NOT double-emit.
  const metaBefore2 = keyUpEdges().length;
  win.dispatch("keydown", { key: "j", code: "KeyJ", metaKey: true, ctrlKey: false, altKey: false, shiftKey: false });
  win.dispatch("keyup", { key: "j", code: "KeyJ", metaKey: true, ctrlKey: false, altKey: false, shiftKey: false });
  win.dispatch("keyup", { key: "Meta", code: "MetaLeft", metaKey: false, ctrlKey: false, altKey: false, shiftKey: false });
  assert.deepEqual(keyUpEdges().slice(metaBefore2), [[19, 1000 + "j".charCodeAt(0), 8]],
    "normal keyup before Meta release does not double-emit on Meta keyup");

  // Non-macOS browsers (Win32 / Linux, keysCmd() !== 8) deliver keyup normally under Meta/OS,
  // so releasing Meta/OS must NOT prematurely flush held keys before their actual keyup arrives.
  const prevPlatform = win.navigator.platform;
  try {
    for (const plat of ["Win32", "Linux x86_64"]) {
      win.navigator.platform = plat;
      const nonMacBefore = keyUpEdges().length;
      win.dispatch("keydown", { key: "k", code: "KeyK", metaKey: true, ctrlKey: false, altKey: false, shiftKey: false });
      win.dispatch("keyup", { key: "Meta", code: "MetaLeft", metaKey: false, ctrlKey: false, altKey: false, shiftKey: false });
      assert.deepEqual(keyUpEdges().slice(nonMacBefore), [],
        `${plat}: releasing Meta must not prematurely flush Meta-held keys`);
      win.dispatch("keyup", { key: "k", code: "KeyK", metaKey: false, ctrlKey: false, altKey: false, shiftKey: false });
      assert.deepEqual(keyUpEdges().slice(nonMacBefore), [[19, 1000 + "k".charCodeAt(0), 0]],
        `${plat}: actual keyup releases the held key once`);
    }
  } finally {
    win.navigator.platform = prevPlatform;
  }
}

// 7. iOS WebKit: touchend listener is non-passive and prevents default while an editor is active
//    so the synthetic click after pointerup's frameInGesture() cannot blur #ime and drop the soft keyboard.
{
  const iosDoc = new FakeTarget();
  Object.assign(iosDoc, {
    title: "",
    visibilityState: "visible",
    readyState: "complete",
    currentScript: null,
    createElement: (tag) => new FakeElement(tag, iosDoc),
    createElementNS: (_ns, tag) => new FakeElement(tag, iosDoc),
    getElementById(id) {
      const walk = (n) => {
        if (n.id === id) return n;
        for (const c of n.children) { const f = walk(c); if (f) return f; }
        return null;
      };
      return walk(iosDoc.documentElement);
    },
    querySelector() { return null; },
    querySelectorAll() { return []; },
  });
  iosDoc.documentElement = new FakeElement("html", iosDoc);
  iosDoc.head = new FakeElement("head", iosDoc);
  iosDoc.body = new FakeElement("body", iosDoc);
  iosDoc.documentElement.appendChild(iosDoc.head);
  iosDoc.documentElement.appendChild(iosDoc.body);
  iosDoc.activeElement = iosDoc.body;
  const iosCanvas = iosDoc.createElement("canvas");
  iosCanvas.id = "c";
  const iosTa = iosDoc.createElement("textarea");
  iosTa.id = "ime";
  iosDoc.body.appendChild(iosCanvas);
  iosDoc.body.appendChild(iosTa);

  let rafCb = null;
  const iosWin = new FakeTarget();
  Object.assign(iosWin, {
    document: iosDoc,
    location: { href: "http://localhost/", search: "", hash: "", origin: "http://localhost", pathname: "/" },
    navigator: { userAgent: "Mozilla/5.0 (iPhone; CPU iPhone OS 18_0 like Mac OS X)", platform: "iPhone", maxTouchPoints: 5, language: "en", languages: ["en"] },
    devicePixelRatio: 2,
    innerWidth: 400,
    innerHeight: 300,
    performance: { now: () => 0, timeOrigin: 0 },
    requestAnimationFrame: (fn) => { rafCb = fn; return 1; },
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
  iosWin.window = iosWin;
  iosWin.self = iosWin;
  iosWin.globalThis = iosWin;
  iosWin.visualViewport = null;
  vm.runInContext(hostSrc, vm.createContext(iosWin), { filename: "web/host.js" });
  const iosH = iosWin.__mbhost;

  let focused = false;
  iosH.run(
    "ios touchend test",
    () => {
      if (focused) iosH.setIme(true, 0, 100, 100, 20, "", 0, 0);
      else iosH.setIme(false, 0, 0, 0, 0, "", 0, 0);
    },
    (kind, _x, y) => {
      if (kind === 12) {
        focused = y >= 100;
        iosH.requestFrame();
      }
    },
    noop,
    noop,
    noop,
  );
  // Wait for H.run's h264Asked microtask (known = true) and drain initial frame before the first tap.
  await Promise.resolve();
  if (rafCb) { const fn = rafCb; rafCb = null; fn(0); }

  const touchendOpts = iosCanvas.listenerOpts.get("touchend") || [];
  assert.ok(touchendOpts.some((o) => o && o.passive === false), "touchend listener must be non-passive");

  const tapAt = (y, cancelable = true) => {
    for (const name of ["pointerdown", "pointerup"]) {
      iosCanvas.dispatch(name, { pointerType: "touch", pointerId: 1, button: 0, clientX: 10, clientY: y, timeStamp: 0 });
    }
    const te = iosCanvas.dispatch("touchend", { cancelable });
    return te.defaultPrevented;
  };

  assert.equal(tapAt(120, true), true, "tapping a field prevents touchend default so synthetic click cannot blur #ime");
  assert.equal(iosDoc.activeElement, iosTa, "textarea stays focused after tapping a field");
  assert.equal(tapAt(120, false), false, "non-cancelable touchend does not call preventDefault");
  assert.equal(tapAt(120, true), true, "tapping an already-focused field still prevents touchend default");
  assert.equal(tapAt(10, true), false, "tapping outside blurs the field and leaves touchend un-prevented");
  assert.equal(iosDoc.activeElement, iosDoc.body, "textarea is blurred after tapping outside");
}

// 9. IME anchor stays fixed while composing (no chasing the moving preedit end, no 2px wrapping, no scrollLeft drift).
{
  assert.equal(ta.style.whiteSpace, "pre", "hidden #ime textarea sets white-space: pre to avoid 2px wrapping without collapsing spaces");
  assert.equal(ta.style.overflowWrap, "normal", "hidden #ime textarea sets overflow-wrap: normal");
  assert.equal(ta.style.pointerEvents, "none", "hidden #ime textarea sets pointer-events: none so widened composition box never intercepts clicks");
  assert.equal(ta.style.tabSize, "8", "hidden #ime textarea sets tab-size: 8 to match prefix tab expansion");
  ta.scrollTop = 0;
  ta.scrollLeft = 0;
  ta.scrollHeight = 66;
  ta.scrollWidth = 310;
  H.imeAction(0);
  H.setIme(true, 400, 120, 2, 22, "你好世界", 4, 4);
  assert.equal(ta.style.left, "400px");
  assert.equal(ta.style.top, "120px");
  assert.equal(ta.style.height, "22px");
  assert.equal(ta.scrollTop, 66, "caret at end pre-scrolls scrollTop to scrollHeight");
  assert.equal(ta.scrollLeft, 310, "caret at end pre-scrolls scrollLeft to scrollWidth");

  // Begin composition: textarea widens and shifts left by prefix offset with scrollLeft=0 so growing preedit
  // never triggers horizontal scrolling, and subsequent setIme updates must not drag #ime.
  ta.dispatch("compositionstart");
  assert.equal(ta.style.left, "90px", "compositionstart shifts left by prefix offset (400 - 310)");
  assert.equal(ta.style.width, "1334px", "compositionstart widens textarea (310 + 1024) so preedit cannot scroll");
  assert.equal(ta.scrollLeft, 0, "compositionstart resets scrollLeft to 0");
  ta.dispatch("compositionupdate", { data: "b" });
  H.setIme(true, 409, 120, 2, 22, "你好世界", 4, 4);
  ta.dispatch("compositionupdate", { data: "bi'ru" });
  H.setIme(true, 435, 142, 2, 22, "你好世界", 4, 4);
  assert.equal(ta.style.left, "90px", "left stays locked at compositionstart offset");
  assert.equal(ta.style.top, "120px", "top stays anchored at composition start");
  assert.equal(ta.style.width, "1334px", "width stays expanded during composition");

  // Cancel composition (Esc -> empty data): restore pre-composition anchor and 2px width instead of jumping to preedit end.
  ta.dispatch("compositionend", { data: "" });
  assert.equal(ta.style.width, "", "cancel restores CSS 2px width");
  assert.equal(ta.style.left, "400px", "cancel restores left to composition start");
  assert.equal(ta.style.top, "120px", "cancel keeps top at composition start");

  // Commit composition: width restores and deferred position flushes immediately before next rAF.
  ta.scrollLeft = 310;
  ta.dispatch("compositionstart");
  assert.equal(ta.style.left, "90px");
  ta.dispatch("compositionupdate", { data: "bi'ru" });
  H.setIme(true, 435, 120, 2, 22, "你好世界", 4, 4);
  assert.equal(ta.style.left, "90px", "left remains locked during second composition");
  ta.value = "你好世界比如";
  ta.setSelectionRange(6, 6);
  ta.dispatch("compositionend", { data: "比如" });
  assert.equal(ta.style.width, "", "commit restores CSS 2px width");
  assert.equal(ta.style.left, "435px", "commit flushes deferred position before next rAF");
  H.setIme(true, 432, 120, 2, 22, "你好世界比如", 6, 6);
  assert.equal(ta.style.left, "432px", "post-commit setIme refines to exact caret x");

  // Deactivating the field while composing resets composing and width so the next field positions normally.
  ta.dispatch("compositionstart");
  ta.dispatch("compositionupdate", { data: "a" });
  H.setIme(false, 0, 0, 0, 0, "", 0, 0);
  assert.equal(ta.style.width, "", "deactivating mid-composition restores width");
  H.setIme(true, 100, 50, 2, 20, "", 0, 0);
  assert.equal(ta.style.left, "100px", "new field after blur-during-composing positions normally");
  assert.equal(ta.style.top, "50px");
  assert.equal(ta.scrollTop, 0, "caret at start resets scrollTop");
  assert.equal(ta.scrollLeft, 0, "caret at start resets scrollLeft");
}

// 10. measureImePrefix expands tabs to 8-column stops when canvas 2D measureText is available.
{
  const measured = [];
  const prevCreate = doc.createElement;
  doc.createElement = (tag) => {
    if (tag === "canvas") {
      return {
        getContext() {
          return {
            font: "",
            measureText(str) {
              measured.push(str);
              return { width: str.length * 10 };
            },
          };
        },
      };
    }
    return prevCreate(tag);
  };
  try {
    H.setIme(true, 400, 120, 2, 22, "\tab\t", 4, 4);
    ta.dispatch("compositionstart");
    // "\t" -> 8 spaces, "ab" -> col 10, "\t" -> 6 spaces (to col 16) => total 16 chars * 10px = 160px.
    assert.equal(measured.at(-1), "        ab      ", "tabs expand to 8-column stops before canvas measureText");
    assert.equal(ta.style.left, "240px", "compositionstart shifts left by measured tab-expanded prefix (400 - 160)");
    ta.dispatch("compositionend", { data: "" });
    assert.equal(ta.style.left, "400px");
    assert.equal(ta.style.width, "");
  } finally {
    doc.createElement = prevCreate;
  }
}

// An event at `el` as the page's listeners get it: the window's capturing ones, the element's, the window's own.
function bubble(type, el, init = {}) {
  const ev = new FakeEvent(type, { target: el, ...init });
  const at = (t, capture) => [...(t.listeners.get(type) || [])]
    .filter((_, i) => { const o = t.listenerOpts.get(type)[i]; return !!(o === true || o?.capture) === capture; })
    .forEach((f) => f(ev));
  at(win, true);
  if (el !== win) { at(el, true); at(el, false); }
  at(win, false);
  return ev;
}

// 11. ContextMenu (54) and Shift+F10 (51, mods=1) dispatch in both window and IME field,
//     while plain F10 stays with the browser outside key-catcher mode and IME contextmenu is prevented.
{
  H.keyCatch(false);
  H.setIme(false, 0, 0, 0, 0, "", 0, 0);
  keys.length = 0;

  // Window (no IME): ContextMenu (keydown + keyup) and Shift+F10 reach app; plain F10 stays with browser;
  // native contextmenu on body is suppressed while external DOM inputs keep theirs.
  let eCtx = win.dispatch("keydown", { key: "ContextMenu", code: "ContextMenu" });
  assert.equal(eCtx.defaultPrevented, true, "window ContextMenu keydown defaultPrevented");
  let eCtxUp = win.dispatch("keyup", { key: "ContextMenu", code: "ContextMenu" });
  assert.equal(eCtxUp.defaultPrevented, true, "window ContextMenu keyup defaultPrevented (Win Chromium)");
  let eBodyCtx = bubble("contextmenu", doc.body);
  assert.equal(eBodyCtx.defaultPrevented, true, "window contextmenu on body suppressed");
  let eExtInputCtx = win.dispatch("contextmenu", { target: { tagName: "INPUT" } });
  assert.equal(eExtInputCtx.defaultPrevented, false, "external DOM INPUT keeps native contextmenu");
  let eSf10 = win.dispatch("keydown", { key: "F10", code: "F10", shiftKey: true });
  assert.equal(eSf10.defaultPrevented, true, "window Shift+F10 defaultPrevented");
  let eF10 = win.dispatch("keydown", { key: "F10", code: "F10" });
  assert.equal(eF10.defaultPrevented, false, "plain F10 stays with browser when not catching");
  assert.deepEqual(keys, [[54, 0], [51, 1]], `window context-menu keys: ${JSON.stringify(keys)}`);

  // IME field active: ContextMenu, Shift+F10, and contextmenu event prevention.
  H.setIme(true, 10, 20, 100, 24, "hello", 5, 5);
  keys.length = 0;
  let eImeCtx = ta.dispatch("keydown", { key: "ContextMenu", code: "ContextMenu" });
  assert.equal(eImeCtx.defaultPrevented, true, "IME ContextMenu defaultPrevented");
  let eImeSf10 = ta.dispatch("keydown", { key: "F10", code: "F10", shiftKey: true });
  assert.equal(eImeSf10.defaultPrevented, true, "IME Shift+F10 defaultPrevented");
  let eImeF10 = ta.dispatch("keydown", { key: "F10", code: "F10" });
  assert.equal(eImeF10.defaultPrevented, false, "IME plain F10 stays with browser when not catching");
  assert.deepEqual(keys, [[54, 0], [51, 1]], `IME context-menu keys: ${JSON.stringify(keys)}`);
  let eNativeCtx = bubble("contextmenu", ta);
  assert.equal(eNativeCtx.defaultPrevented, true, "IME textarea suppresses native browser contextmenu");

  // Key catcher mode: both ContextMenu and plain F10 reach catcher.
  H.keyCatch(true);
  keys.length = 0;
  let eCatchCtx = ta.dispatch("keydown", { key: "ContextMenu", code: "ContextMenu" });
  let eCatchF10 = ta.dispatch("keydown", { key: "F10", code: "F10" });
  assert.equal(eCatchCtx.defaultPrevented, true, "catcher ContextMenu defaultPrevented");
  assert.equal(eCatchF10.defaultPrevented, true, "catcher plain F10 defaultPrevented");
  assert.deepEqual(keys, [[54, 0], [51, 0]], `catcher keys: ${JSON.stringify(keys)}`);
  H.keyCatch(false);
  H.setIme(false, 0, 0, 0, 0, "", 0, 0);
}

// 11b. The browser's own menu is let through where the app took nothing of the press or key asking for it
//      (H.menuKept, the answer it gives while it is handed them), and what is held is let go of with it.
{
  let kept = false;
  const answer = () => { H.menuKept = kept; };
  H.onAsk = (kind, button) => { if (kind === 0 && button === 2) answer(); };
  H.onAskKey = (code) => { if (code === 54 || code === 51) answer(); };
  const mouse = (type, button, more = {}) => bubble(type, canvas, { pointerId: 1, pointerType: "mouse", button, clientX: 5, clientY: 5, ...more });
  const menu = (el = canvas, more = {}) => bubble("contextmenu", el, { clientX: 5, clientY: 5, ...more }).defaultPrevented;
  const released = [];
  canvas.releasePointerCapture = (id) => released.push(id);
  const start = (k) => { kept = k; pointers.length = 0; keys.length = 0; released.length = 0; };

  for (const k of [false, true]) {
    // macOS and Linux: the menu at once, the button still down; its going up may never come, or come late
    start(k);
    mouse("pointerdown", 2);
    assert.equal(menu(), k, `menu on the press, kept ${k}`);
    if (k) {
      mouse("pointerup", 2);
      assert.deepEqual(pointers, [[0, 2], [2, 2]], "the app's menu: the press goes on");
    } else {
      assert.deepEqual(pointers, [[0, 2], [3, 0]], "the browser's menu: the press called off");
      assert.deepEqual(released, [1], "and its capture let go of");
      mouse("pointerup", 2);
      assert.equal(pointers.length, 2, "its going up later is told no more");
    }
    // Windows: the menu once the button is up
    start(k);
    mouse("pointerdown", 2);
    mouse("pointerup", 2);
    assert.equal(menu(), k, `menu on the let-go, kept ${k}`);
    assert.deepEqual(pointers, [[0, 2], [2, 2]], "nothing left held, nothing called off");
    // macOS's Control-click: the secondary button's, down and up, Control let go of first or not
    start(k);
    mouse("pointerdown", 0, { ctrlKey: true });
    mouse("pointerup", 0);
    assert.deepEqual(pointers, [[0, 2], [2, 2]], "Control-click is the secondary button");
    assert.equal(menu(), k, `Control-click's menu, kept ${k}`);
    // the keyboard's: the key, then the menu on what has the browser's focus
    for (const key of [{ key: "ContextMenu", code: "ContextMenu" }, { key: "F10", code: "F10", shiftKey: true }]) {
      start(k);
      assert.equal(bubble("keydown", doc.body, key).defaultPrevented, k, `${key.key} kept ${k}`);
      if (key.key === "ContextMenu") assert.equal(bubble("keyup", doc.body, key).defaultPrevented, k, `its keyup kept ${k}`);
      assert.equal(menu(doc.body), k, `${key.key}'s menu, kept ${k}`);
    }
  }

  // elsewhere than macOS, Control with the primary button is a primary press
  const platform = win.navigator.platform;
  win.navigator.platform = "Win32";
  start(false);
  mouse("pointerdown", 0, { ctrlKey: true });
  mouse("pointerup", 0, { ctrlKey: true });
  assert.deepEqual(pointers, [[0, 0], [2, 0]], "Control-click on Windows is a primary press");
  win.navigator.platform = platform;

  // a finger held, on the press or on the let-go (Windows): never the browser's
  start(false);
  bubble("pointerdown", canvas, { pointerId: 7, pointerType: "touch", button: 0, clientX: 5, clientY: 5 });
  assert.equal(menu(canvas, { pointerType: "touch" }), true, "a finger held: kept away");
  bubble("pointerup", canvas, { pointerId: 7, pointerType: "touch", button: 0, clientX: 5, clientY: 5 });

  // the secondary button with the primary held comes as no press of its own: the drag goes on, no menu over it
  start(false);
  mouse("pointerdown", 0);
  for (const again of ["once", "twice"]) assert.equal(menu(), true, `with the primary button held: kept away ${again}`);
  mouse("pointerup", 0);
  assert.deepEqual(pointers, [[0, 0], [2, 0]], "the primary press goes on");

  // the menu key pressed in a drag, the app taking nothing of it: kept away, the drag goes on
  for (const key of [{ key: "ContextMenu", code: "ContextMenu" }, { key: "F10", code: "F10", shiftKey: true }]) {
    start(false);
    mouse("pointerdown", 0);
    bubble("keydown", doc.body, key);
    assert.equal(menu(doc.body), true, `${key.key} with the primary button held: kept away`);
    bubble("keyup", doc.body, key);
    assert.equal(menu(doc.body), true, `${key.key} with the primary button held, its keyup's: kept away`);
    mouse("pointerup", 0);
    assert.deepEqual(pointers, [[0, 0], [2, 0]], `${key.key} in a drag: the drag goes on to its let-go`);
    assert.deepEqual(released, [], "its capture kept");
  }

  // a right click of the mouse with a finger held, at the press or at the let-go: kept away, the finger goes on
  for (const late of [false, true]) {
    const finger = (type) => bubble(type, canvas, { pointerId: 7, pointerType: "touch", button: 0, clientX: 5, clientY: 5 });
    start(false);
    finger("pointerdown");
    mouse("pointerdown", 2);
    if (late) mouse("pointerup", 2);
    assert.equal(menu(), true, "a right click with a finger held: kept away");
    if (!late) mouse("pointerup", 2);
    finger("pointerup");
    assert.deepEqual(pointers.map((p) => p[0]), [10, 0, 2, 12], "both go on to their let-go");
    assert.deepEqual(released, [], "neither capture let go of");
  }

  // a finger called off before its menu comes: kept away still
  start(false);
  bubble("pointerdown", canvas, { pointerId: 7, pointerType: "touch", button: 0, clientX: 5, clientY: 5 });
  bubble("pointercancel", canvas, { pointerId: 7, pointerType: "touch", button: 0, clientX: 5, clientY: 5 });
  assert.equal(menu(), true, "a finger called off, then its menu: kept away");

  // an answer no menu came of is not kept past the window's losing the focus
  start(true);
  mouse("pointerdown", 2);
  mouse("pointerup", 2);
  win.dispatch("blur", {});
  assert.equal(menu(doc.createElement("div")), false, "after the window lost the focus: the browser's");

  // a press on the page's own elements, after one the app took: the browser's
  start(true);
  mouse("pointerdown", 2);
  mouse("pointerup", 2);
  menu();
  const aside = doc.createElement("div");
  bubble("pointerdown", aside, { pointerId: 1, pointerType: "mouse", button: 2 });
  assert.equal(menu(aside), false, "elsewhere in the page: the browser's");

  // macOS' Shift+F10 is followed by no `contextmenu`: its answer is not kept for a later one's
  const timers = [], was = win.setTimeout;
  win.setTimeout = (f) => timers.push(f);
  for (const k of [false, true]) {
    start(k);
    bubble("keydown", doc.body, { key: "F10", code: "F10", shiftKey: true });
    bubble("keyup", doc.body, { key: "F10", code: "F10", shiftKey: true });
    for (const f of timers.splice(0)) f();
    assert.equal(menu(aside), false, "elsewhere in the page, after the key: the browser's");
    assert.equal(menu({ closest: (q) => q === "#a11y", tagName: "BUTTON", listeners: new Map(), listenerOpts: new Map() }), true,
      "asked by a screen reader of the widgets read out: kept away");
  }
  win.setTimeout = was;

  // an app that does not say (built before it could): kept away, as ever
  H.onAsk = H.onAskKey = undefined;
  start(false);
  mouse("pointerdown", 2);
  assert.equal(menu(), true, "an app that gives no answer keeps it");
  mouse("pointerup", 2);
  delete canvas.releasePointerCapture;
}

// 12. Key-catcher real keyup pairing vs synthetic non-hardware key taps (soft keyboard '\n', file paste):
//     - Hardware keydown emits cb.key ONLY and defers OUTSIDE_KEY_UP (19) until keyup.
//     - Soft keyboard textarea input '\n' and clipboard file paste emit cb.key + immediate OUTSIDE_KEY_UP (19).
{
  const outsides = [];
  H.setOutside((kind, id, state) => outsides.push([kind, id, state]));
  H.keyCatch(true);
  H.setIme(true, 10, 20, 100, 24, "", 0, 0);
  keys.length = 0;
  outsides.length = 0;

  // Hardware ArrowRight: keydown -> cb.key only; keyup -> OUTSIDE_KEY_UP(4, 0)
  ta.dispatch("keydown", { key: "ArrowRight", code: "ArrowRight" });
  assert.deepEqual(keys, [[4, 0]], "hardware keydown emits cb.key(4, 0)");
  assert.deepEqual(outsides.filter((o) => o[0] === 19), [], "hardware keydown must not emit premature OUTSIDE_KEY_UP");
  win.dispatch("keyup", { key: "ArrowRight", code: "ArrowRight" });
  assert.deepEqual(outsides.filter((o) => o[0] === 19), [[19, 4, 0]], "hardware keyup emits paired OUTSIDE_KEY_UP");

  // Mobile soft keyboard Enter via textarea input '\n' -> tapKey(7, 0) emits key + immediate OUTSIDE_KEY_UP
  keys.length = 0;
  outsides.length = 0;
  ta.value = "\n";
  ta.selectionStart = 1;
  ta.dispatch("input", { isComposing: false });
  assert.deepEqual(keys, [[7, 0]], "soft keyboard input newline emits cb.key(7, 0)");
  assert.deepEqual(outsides.filter((o) => o[0] === 19), [[19, 7, 0]], "soft keyboard input newline emits paired OUTSIDE_KEY_UP");

  // File paste -> tapKey(1000 + 'v', keysCmd()) emits key + immediate OUTSIDE_KEY_UP
  keys.length = 0;
  outsides.length = 0;
  ta.dispatch("paste", {
    target: ta,
    clipboardData: { files: [{ name: "a.png", size: 4 }], getData: () => "" },
  });
  assert.deepEqual(keys, [[1000 + "v".charCodeAt(0), 8]], "file paste emits Cmd+V keydown");
  assert.deepEqual(outsides.filter((o) => o[0] === 19), [[19, 1000 + "v".charCodeAt(0), 8]], "file paste emits paired OUTSIDE_KEY_UP");

  H.setOutside(null);
  H.keyCatch(false);
  H.setIme(false, 0, 0, 0, 0, "", 0, 0);
}

// 13. The keyboard for each kind of field (@hostapi.ime_action): a plain field's, a number's, a number with a
// fraction's (inputmode=decimal, its Enter key's word done) and back, the textarea's attributes as each says, its
// words kept in the textarea, its Enter the field's Enter key (7).
{
  const want = {
    0: { inputmode: null, enterkeyhint: null, autocorrect: null },
    3: { inputmode: "numeric", enterkeyhint: "done", autocorrect: "off" },
    7: { inputmode: "decimal", enterkeyhint: "done", autocorrect: "off" },
  };
  for (const [kind, text] of [[0, "note"], [3, "12"], [7, "1.5"], [0, "again"], [7, "2,25"], [3, "7"]]) {
    H.imeAction(kind);
    H.setIme(true, 10, 50, 100, 24, text, text.length, text.length);
    for (const name of ["inputmode", "enterkeyhint", "autocorrect"]) {
      assert.equal(ta.getAttribute(name), want[kind][name], `kind ${kind}: ${name}`);
    }
    assert.equal(doc.activeElement, ta, `kind ${kind}: the textarea has the focus`);
    assert.equal(ta.value, text, `kind ${kind}: the field's words in the textarea`);
    assert.equal(pw.value, "", `kind ${kind}: nothing in the password input`);
  }
  H.imeAction(7);
  H.setIme(true, 10, 50, 100, 24, "3.5", 3, 3);
  keys.length = 0;
  ta.dispatch("keydown", { key: "Enter", code: "Enter", metaKey: false, shiftKey: false, ctrlKey: false, altKey: false });
  assert.deepEqual(keys.slice(0, 1), [[7, 0]], `a decimal field's Enter (done) is the Enter key: ${JSON.stringify(keys)}`);
  H.imeAction(0);
  H.setIme(false, 0, 0, 0, 0, "", 0, 0);
}

// 14-16. h264Asked first-frame probe fails open on sync throw, clears timer on settle, and unblocks on timeout.
{
  const flushMicrotasks = async () => {
    for (let i = 0; i < 6; i++) await Promise.resolve();
  };
  const bootHost = (videoDecoder) => {
    const d = new FakeTarget();
    Object.assign(d, {
      title: "",
      visibilityState: "visible",
      readyState: "complete",
      currentScript: null,
      createElement: (tag) => new FakeElement(tag, d),
      createElementNS: (_ns, tag) => new FakeElement(tag, d),
      getElementById(id) {
        const walk = (n) => {
          if (n.id === id) return n;
          for (const c of n.children) { const f = walk(c); if (f) return f; }
          return null;
        };
        return walk(d.documentElement);
      },
      querySelector() { return null; },
      querySelectorAll() { return []; },
    });
    d.documentElement = new FakeElement("html", d);
    d.head = new FakeElement("head", d);
    d.body = new FakeElement("body", d);
    d.documentElement.appendChild(d.head);
    d.documentElement.appendChild(d.body);
    d.activeElement = d.body;
    const c = d.createElement("canvas");
    c.id = "c";
    const t = d.createElement("textarea");
    t.id = "ime";
    d.body.appendChild(c);
    d.body.appendChild(t);

    let rafCb = null;
    let nextTimerId = 1;
    const activeTimers = new Map();
    const w = new FakeTarget();
    Object.assign(w, {
      document: d,
      location: { href: "http://localhost/", search: "", hash: "", origin: "http://localhost", pathname: "/" },
      navigator: { userAgent: "node", platform: "MacIntel", maxTouchPoints: 0, language: "en", languages: ["en"] },
      devicePixelRatio: 1,
      innerWidth: 400,
      innerHeight: 300,
      performance: { now: () => 0, timeOrigin: 0 },
      requestAnimationFrame: (fn) => { rafCb = fn; return 1; },
      cancelAnimationFrame: noop,
      setTimeout: (fn, ms) => {
        const id = nextTimerId++;
        activeTimers.set(id, { fn, ms });
        return id;
      },
      clearTimeout: (id) => { activeTimers.delete(id); },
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
    if (videoDecoder !== undefined) w.VideoDecoder = videoDecoder;
    w.window = w;
    w.self = w;
    w.globalThis = w;
    w.visualViewport = null;
    vm.runInContext(hostSrc, vm.createContext(w), { filename: "web/host.js" });
    const probeTimerIds = new Set(activeTimers.keys());
    const h = w.__mbhost;
    let frames = 0;
    h.run("h264 probe test", () => { frames++; }, noop, noop, noop, noop);
    const drainRaf = () => {
      if (rafCb) {
        const fn = rafCb;
        rafCb = null;
        fn(0);
      }
    };
    const activeProbeTimers = () => [...activeTimers.entries()].filter(([id]) => probeTimerIds.has(id));
    return { h, getFrames: () => frames, drainRaf, probeTimerIds, activeProbeTimers, activeTimers };
  };

  // 14. VideoDecoder.isConfigSupported throws synchronously (or is missing): first frame runs and h264Here()/h265Here() === 0.
  {
    const thrown = bootHost({
      isConfigSupported() { throw new Error("restricted context"); },
    });
    await flushMicrotasks();
    thrown.drainRaf();
    assert.equal(thrown.getFrames(), 1, "sync throw in isConfigSupported still triggers first frame");
    assert.equal(thrown.h.h264Here(), 0, "sync throw in isConfigSupported leaves h264Here() === 0");
    assert.equal(thrown.h.h265Here(), 0, "sync throw in isConfigSupported leaves h265Here() === 0");
    assert.equal(thrown.probeTimerIds.size, 0, "sync throw in isConfigSupported arms no probe timer");

    const missingFn = bootHost({});
    await flushMicrotasks();
    missingFn.drainRaf();
    assert.equal(missingFn.getFrames(), 1, "missing isConfigSupported still triggers first frame");
    assert.equal(missingFn.h.h264Here(), 0, "missing isConfigSupported leaves h264Here() === 0");
    assert.equal(missingFn.h.h265Here(), 0, "missing isConfigSupported leaves h265Here() === 0");
    assert.equal(missingFn.probeTimerIds.size, 0, "missing isConfigSupported arms no probe timer");
  }

  // 15. VideoDecoder.isConfigSupported resolves { supported: true } (and nullish / per-codec): sets h264Here/h265Here and clears timer.
  {
    const probedConfigs = [];
    const supported = bootHost({
      isConfigSupported: (cfg) => {
        probedConfigs.push(cfg);
        return Promise.resolve({ supported: true });
      },
    });
    assert.equal(supported.probeTimerIds.size, 1, "async VideoDecoder probe arms one bounded timer");
    await flushMicrotasks();
    supported.drainRaf();
    assert.equal(supported.getFrames(), 1, "supported VideoDecoder triggers first frame");
    assert.equal(supported.h.h264Here(), 1, "supported VideoDecoder sets h264Here() === 1");
    assert.equal(supported.h.h265Here(), 1, "supported VideoDecoder sets h265Here() === 1");
    assert.equal(supported.activeProbeTimers().length, 0, "settled VideoDecoder probe clears its timeout timer");
    const hevcProbe = probedConfigs.find((c) => typeof c.codec === "string" && c.codec.startsWith("hvc1."));
    assert.ok(hevcProbe, "startup probe checks an hvc1 codec config");
    assert.equal(hevcProbe.hardwareAcceleration, "prefer-hardware", "HEVC probe prefers hardware decoding");
    assert.equal(hevcProbe.optimizeForLatency, true, "HEVC probe requests low latency");

    const h264Only = bootHost({
      isConfigSupported: (cfg) => Promise.resolve({ supported: String(cfg.codec).startsWith("avc1.") }),
    });
    await flushMicrotasks();
    h264Only.drainRaf();
    assert.equal(h264Only.h.h264Here(), 1, "H.264-only browser sets h264Here() === 1");
    assert.equal(h264Only.h.h265Here(), 0, "H.264-only browser keeps h265Here() === 0");

    const nullish = bootHost({
      isConfigSupported: () => Promise.resolve(null),
    });
    assert.equal(nullish.probeTimerIds.size, 1, "nullish async VideoDecoder probe arms one bounded timer");
    await flushMicrotasks();
    nullish.drainRaf();
    assert.equal(nullish.getFrames(), 1, "nullish isConfigSupported result triggers first frame");
    assert.equal(nullish.h.h264Here(), 0, "nullish isConfigSupported result keeps h264Here() === 0");
    assert.equal(nullish.h.h265Here(), 0, "nullish isConfigSupported result keeps h265Here() === 0");
    assert.equal(nullish.activeProbeTimers().length, 0, "nullish isConfigSupported result clears its timeout timer");
  }

  // 16. VideoDecoder.isConfigSupported never settles: timeout unblocks first frame with h264Here()/h265Here() === 0,
  //     and a late resolve still updates h264Here()/h265Here() cleanly.
  {
    const resolveLate = [];
    const stalled = bootHost({
      isConfigSupported: () => new Promise((r) => { resolveLate.push(r); }),
    });
    await flushMicrotasks();
    stalled.drainRaf();
    assert.equal(stalled.getFrames(), 0, "stalled probe holds first frame before timeout");
    const timers = stalled.activeProbeTimers();
    assert.equal(timers.length, 1, "stalled probe arms exactly one timeout timer");
    assert.equal(timers[0][1].ms, 1500, "stalled probe timeout is bounded to 1500ms");

    // Fire the captured timeout immediately (no real 1.5s sleep).
    const [timerId, { fn: onTimeout }] = timers[0];
    stalled.activeTimers.delete(timerId);
    onTimeout();
    await flushMicrotasks();
    stalled.drainRaf();
    assert.equal(stalled.getFrames(), 1, "probe timeout unblocks first frame");
    assert.equal(stalled.h.h264Here(), 0, "probe timeout keeps h264Here() === 0");
    assert.equal(stalled.h.h265Here(), 0, "probe timeout keeps h265Here() === 0");
    assert.equal(stalled.activeProbeTimers().length, 0, "probe timeout leaves no active probe timer");

    // Late resolution after timeout updates h264Here() and h265Here() harmlessly.
    for (const r of resolveLate) r({ supported: true });
    await flushMicrotasks();
    assert.equal(stalled.h.h264Here(), 1, "late probe resolution updates h264Here() === 1");
    assert.equal(stalled.h.h265Here(), 1, "late probe resolution updates h265Here() === 1");

    // Stalled HEVC probe alone must NOT hold the first frame when H.264 resolves immediately.
    let resolveHevcLate = null;
    const hevcStalled = bootHost({
      isConfigSupported: (cfg) => {
        if (String(cfg.codec).startsWith("avc1.")) return Promise.resolve({ supported: true });
        return new Promise((r) => { resolveHevcLate = r; });
      },
    });
    await flushMicrotasks();
    hevcStalled.drainRaf();
    assert.equal(hevcStalled.getFrames(), 1, "stalled HEVC probe does not hold first frame");
    assert.equal(hevcStalled.activeProbeTimers().length, 0, "stalled HEVC probe leaves no active timeout timer");
    assert.equal(hevcStalled.h.h264Here(), 1, "H.264 is ready while HEVC probe is still pending");
    assert.equal(hevcStalled.h.h265Here(), 0, "h265Here() stays 0 while HEVC probe is pending");
    assert.equal(typeof resolveHevcLate, "function", "HEVC background probe was launched");
    resolveHevcLate({ supported: true });
    await flushMicrotasks();
    assert.equal(hevcStalled.h.h265Here(), 1, "late HEVC probe resolution updates h265Here() === 1");
  }
}

// ---- the clipboard's HTML in a paste (H.imeAction's 8, a document that takes it: @hostapi.ime_action_rich) ----
{
  const V = [1000 + 118, 8];
  const data = (o, files = []) => ({ files, getData: (t) => o[t] || "" });
  const both = { "text/plain": "w", "text/html": "<meta charset='utf-8'><b onclick=\"x()\">w</b>" };
  // what the app reads as the key comes, as a document does (none: an app that does not read)
  let reads = true, id = 0;
  H.onAskKey = (code) => { if (code === V[0] && reads) id = H.clipRead(); };
  const paste = (clip, files) => {
    told.length = keys.length = id = 0;
    const e = ta.dispatch("paste", { clipboardData: data(clip, files) });
    assert.ok(e.defaultPrevented, "a paste is the app's");
    assert.equal(told.filter((t) => t[0] === 0).length, 0, "a paste must never emit kind 0");
    return { told: told.filter((t) => t[0] === 8).map((t) => t[1]), keys: keys.filter((k) => k[0] === V[0]) };
  };
  const got = async () => {
    for (let i = 0; i < 20 && H.clipState(id) !== 1; i++) await new Promise((r) => setImmediate(r));
    const r = [H.clipText(id), H.clipHtml(id), H.clipFiles(id)];
    H.clipEnd(id);
    return r;
  };
  H.imeAction(0);
  H.setIme(true, 10, 10, 2, 20, "", 0, 0);
  ta.focus();
  // ordinary typing and IME commit still emit kind 0
  told.length = 0;
  ta.value = "k";
  ta.selectionStart = 1;
  ta.dispatch("input", { isComposing: false });
  assert.deepEqual(told.filter((t) => t[0] === 0).map((t) => t[1]), ["k"], "typing emits kind 0");
  told.length = 0;
  ta.dispatch("compositionstart", {});
  ta.dispatch("compositionend", { data: "z" });
  assert.deepEqual(told.filter((t) => t[0] === 0).map((t) => t[1]), ["z"], "IME commit emits kind 0");
  // an ordinary field: its words at once as text_paste (kind 8); nothing for HTML alone
  assert.deepEqual(paste(both), { told: ["w"], keys: [] }, "an ordinary field's words at once (kind 8)");
  assert.deepEqual(paste({ "text/html": "<b>w</b>" }), { told: [], keys: [] }, "nothing of HTML alone in an ordinary field");

  // a document: the same keyboard (nothing let go or focused again, no attribute of the field's changed)
  const attrs = () => JSON.stringify(ta.attributes);
  const was = attrs();
  let blurred = 0;
  ta.addEventListener("blur", () => blurred++);
  H.imeAction(8);
  assert.equal(attrs(), was, "a document's keyboard is a plain field's");
  assert.equal(blurred, 0, "the field kept its focus");
  assert.equal(doc.activeElement, ta);
  assert.deepEqual(paste(both), { told: [], keys: [V] }, "a document's paste with HTML is the app's key");
  assert.deepEqual(await got(), ["w", both["text/html"], 0], "read with its words, untouched");
  assert.deepEqual(paste({ "text/html": "<b>only</b>" }), { told: [], keys: [V] }, "HTML alone too");
  assert.deepEqual(await got(), ["", "<b>only</b>", 0]);
  // as plain text the browser gives the words alone: at once, as ever
  assert.deepEqual(paste({ "text/plain": "w" }), { told: ["w"], keys: [] }, "a paste as plain text is words");
  // past what is read of the clipboard: its words
  assert.deepEqual(paste({ "text/plain": "w", "text/html": "a".repeat((32 << 20) + 1) }), { told: ["w"], keys: [] }, "HTML too large is none");
  // files beside it
  const file = { name: "a.txt", type: "text/plain", size: 1, arrayBuffer: async () => new ArrayBuffer(1) };
  assert.deepEqual(paste(both, [file]), { told: [], keys: [V] });
  assert.deepEqual(await got(), ["w", both["text/html"], 1], "files with the HTML beside them");
  // a document that does not read (read only) leaves nothing for the next paste to find
  reads = false;
  paste(both);
  id = H.clipRead();
  assert.deepEqual(await got(), ["", "", 0], "a paste not read is not kept");
  reads = true;

  // the app's own menu: the browser's clipboard read, its HTML with it
  const blob = (s) => ({ size: s.length, text: async () => s });
  const clipItem = (o) => ({ types: Object.keys(o), getType: async (t) => { if (o[t] === null) throw new Error("no"); return blob(o[t]); } });
  win.navigator.clipboard = { read: async () => [clipItem({ "text/plain": "m", "text/html": "<i>m</i>" })] };
  id = H.clipRead();
  assert.deepEqual(await got(), ["m", "<i>m</i>", 0], "a menu's paste has the HTML");
  win.navigator.clipboard = { read: async () => [clipItem({ "text/plain": "m", "text/html": null })] };
  id = H.clipRead();
  assert.deepEqual(await got(), ["m", "", 0], "HTML refused leaves the words");
  delete win.navigator.clipboard;

  // back to an ordinary field, still no blur; to a kind with a keyboard of its own as ever
  H.imeAction(0);
  assert.equal(blurred, 0);
  assert.deepEqual(paste(both), { told: ["w"], keys: [] }, "an ordinary field again");
  H.imeAction(8);
  H.imeAction(1);
  assert.equal(ta.getAttribute("inputmode"), "search");
  assert.equal(blurred, 1, "another keyboard is asked for");
  H.onAskKey = undefined;
  H.imeAction(0);
  H.setIme(false, 0, 0, 0, 0, "", 0, 0);
}

// 17. What is composed let go by the app (@hostapi.ime_let_go, ime_field_session, a field of another kind): a new input
//     method field takes the old one's place, and nothing the browser still says of the old one is told.
{
  // (the page's timers, and what the browser does of its own, run in turn as the test says time goes by)
  const timers = [], wasTimeout = win.setTimeout, proto = FakeElement.prototype, was = { focus: proto.focus, blur: proto.blur };
  let now = 0;
  const later = (f, ms = 0) => timers.push({ f, at: now + ms });
  win.setTimeout = later;
  const pass = (ms = 1000) => {
    for (const to = now + ms; ;) {
      const next = timers.reduce((a, b) => (b.at <= to && (!a || b.at < a.at) ? b : a), null);
      if (!next) { now = to; return; }
      timers.splice(timers.indexOf(next), 1);
      now = Math.max(now, next.at);
      next.f();
    }
  };
  const field = (id = "ime", d = doc) => {
    const all = d.body.children.filter((el) => el.id === id);
    assert.equal(all.length, 1, `one #${id} in the page: ${all.length}`);
    return all[0];
  };
  // The composition the browser is in the middle of, and how each ends it, as seen in them: Chromium in the blur; iOS
  // Safari some 25 ms after it, focusing the old field once more for it, a field focused before that being given no key.
  // And one never seen, that does not say the end. Blurred as it says what is composed, before that is put in the field,
  // Chromium ends nothing and goes on composing in it.
  let browser = "chromium", at = null, deaf = 0;
  const end = () => {
    const { el, data } = at;
    at = null;
    el.dispatch("input", { isComposing: true, inputType: "deleteCompositionText", data: null });
    el.dispatch("input", { isComposing: true, inputType: "insertFromComposition", data });
    el.dispatch("compositionend", { data });
    el.dispatch("input", { isComposing: false, inputType: "insertText", data });
  };
  proto.blur = function () {
    const had = this.ownerDocument.activeElement === this;
    was.blur.call(this);
    if (!had || at?.el !== this || at.blurred || at.saying) return;
    if (browser === "chromium") return end();
    if (browser === "silent") { at = null; return; }
    at.blurred = true;
    const mine = at;
    later(() => {
      if (at !== mine) return;
      assert.ok(this.parentNode, "the old field still in the page for the browser to end what it composed");
      was.focus.call(this);
      end();
    }, 25);
  };
  proto.focus = function () {
    if (at && at.el !== this && !at.blurred) at.el.blur();
    if (at?.blurred) deaf++;
    was.focus.call(this);
  };
  const compose = (el, data) => {
    assert.equal(el.ownerDocument.activeElement, el, "the field in use has the focus");
    if (!at) el.dispatch("compositionstart", { data: "" });
    const mine = at = { el, data, saying: true };
    el.dispatch("compositionupdate", { data });
    mine.saying = false;
    el.value += data;
    el.selectionStart = el.selectionEnd = el.value.length;
    el.dispatch("input", { isComposing: true, inputType: "insertCompositionText", data });
  };
  const choose = (data) => { const { el, data: prev } = at; at = null; el.value = el.value.slice(0, el.value.length - prev.length) + data; el.selectionStart = el.selectionEnd = el.value.length; el.dispatch("compositionend", { data }); };
  const chosen = (data, to) => [[1, "ma", 2, 0], [1, "", 0, 0], [0, data, 0, 0]].slice(0, to);
  const begin = (kind = 0) => {
    H.imeAction(kind);
    H.setIme(true, 10, 20, 100, 24, "", 0, 0);
    pass();
    const el = field(kind === 4 ? "ime-pw" : "ime");
    compose(el, "nihao");
    told.length = 0;
    return el;
  };
  const listening = (el) => [...el.listeners.values()].reduce((n, l) => n + l.length, 0);
  // the words told next, where the field is in use
  const goesOn = (what, el) => {
    told.length = 0;
    compose(el, "ma");
    choose("吗");
    assert.deepEqual(told, chosen("吗"), `${what}: composed next: ${JSON.stringify(told)}`);
    told.length = 0;
    el.value += "x";
    el.selectionStart = el.selectionEnd = el.value.length;
    el.dispatch("input", { isComposing: false, inputType: "insertText", data: "x" });
    assert.deepEqual(told, [[0, "x", 0, 0]], `${what}: a plain letter after: ${JSON.stringify(told)}`);
  };

  // a window beside the page (H.windows' 1), its document as bare as the page's
  const opened = () => {
    const d = new FakeTarget(), w = new FakeTarget();
    Object.assign(d, { title: "", visibilityState: "visible", createElement: (tag) => new FakeElement(tag, d), hasFocus: () => true });
    d.documentElement = new FakeElement("html", d);
    d.head = new FakeElement("head", d);
    d.body = d.activeElement = new FakeElement("body", d);
    Object.assign(w, { document: d, closed: false, devicePixelRatio: 1, innerWidth: 400, innerHeight: 300, screenX: 0, screenY: 0,
      requestAnimationFrame: () => 0, cancelAnimationFrame: noop, getComputedStyle: win.getComputedStyle, matchMedia: win.matchMedia,
      close() { this.closed = true; } });
    win.open = () => w;
    assert.ok(H.windows(1, "{}") > 0, "a window opened beside the page");
    return { win: w, doc: d, canvas: d.body.children.find((el) => el.tagName === "CANVAS") };
  };

  for (browser of ["chromium", "safari"]) {
    const waits = browser === "safari";
    // (both fields made anew, with none of this test's own listeners on them)
    for (const kind of [0, 4]) { begin(kind); H.imeLetGo(); }
    // another field, of the same kind or another; the password input among them
    for (const [from, to] of [[0, 0], [0, 3], [3, 0], [0, 4], [4, 0], [0, 8]]) {
      const what = `${browser}, kind ${from} to ${to}`;
      const old = begin(from), at0 = listening(old);
      old.setAttribute("aria-label", "Query");
      H.imeAction(to);
      H.imeLetGo();
      const anew = doc.getElementById(from === 4 ? "ime-pw" : "ime");
      assert.deepEqual([anew.value, anew.style.width], ["", ""], `${what}: nothing of what was composed in the new one`);
      H.setIme(true, 30, 60, 100, 24, "12", 2, 2);
      const el = doc.getElementById(to === 4 ? "ime-pw" : "ime");
      assert.notEqual(el, old, `${what}: not the old field`);
      assert.equal(doc.activeElement === el, !waits, `${what}: focused at once only where the end was said`);
      pass(10);
      assert.equal(doc.activeElement === el, !waits, `${what}: nor before it is said`);
      pass(20);
      assert.equal(doc.activeElement, el, `${what}: focused as it is said`);
      pass();
      assert.equal(at, null, `${what}: the browser's composition ended`);
      assert.equal(doc.activeElement, el, `${what}: focused`);
      assert.equal(old.parentNode, null, `${what}: the old field gone from the page`);
      assert.equal(old.value, "", `${what}: its words not kept`);
      assert.deepEqual(told, to === from || to === 8 ? [] : [[1, "", 0, 0]], `${what}: only called off: ${JSON.stringify(told)}`);
      assert.deepEqual([el.value, el.style.left, el.style.top, el.style.width], ["12", "30px", "60px", ""], `${what}: the next field's words and place`);
      assert.equal(el.getAttribute("inputmode"), to === 3 ? "numeric" : null, `${what}: its keyboard`);
      const next = field(from === 4 ? "ime-pw" : "ime");
      assert.equal(next.getAttribute("aria-label"), "Query", `${what}: its name goes on with the new one`);
      assert.equal(listening(next), at0, `${what}: the new one listens as the old one did`);
      // (the test's own listener for the end apart: an old one's events are nobody's)
      for (const type of ["compositionstart", "compositionupdate", "compositionend", "input", "keydown", "paste", "blur"]) {
        old.dispatch(type, { data: "nihao", isComposing: false, key: "Enter", inputType: "insertText", clipboardData: { files: [], getData: () => "p" } });
      }
      assert.deepEqual(told, to === from || to === 8 ? [] : [[1, "", 0, 0]], `${what}: nothing the old one says is told`);
      H.setIme(true, 30, 60, 100, 24, "12", 2, 2);
      goesOn(what, el);
    }

    // nothing composed: the same field, never let go, the focus and a phone's keyboard left alone
    H.imeAction(0);
    H.setIme(true, 10, 20, 100, 24, "", 0, 0);
    const same = field();
    let blurs = 0;
    same.addEventListener("blur", () => blurs++);
    H.imeLetGo();
    H.setIme(true, 10, 60, 100, 24, "b", 1, 1);
    assert.equal(field(), same, `${browser}: nothing composed, no new field`);
    assert.equal(blurs, 0, `${browser}: nor let go`);

    // let go and nothing more said (the field as empty as it was told to be): the new one has the focus
    begin();
    H.imeLetGo();
    pass();
    assert.equal(doc.activeElement, field(), `${browser}: let go alone: focused`);
    goesOn(`${browser}, let go alone`, field());

    // let go of as the app is told what is composed (a field that sets its words as they change): ended once the browser
    // has put that in, the new field holding what was set
    begin();
    H.onTold = () => { H.onTold = null; H.imeLetGo(); H.setIme(true, 10, 60, 100, 24, "set", 1, 1); };
    compose(field(), "#");
    pass();
    assert.equal(at, null, `${browser}, let go of as it is told: the browser's composition ended`);
    assert.deepEqual([field().value, field().selectionStart], ["set", 1], `${browser}, let go of as it is told: the words set`);
    assert.equal(doc.activeElement, field(), `${browser}, let go of as it is told: focused`);
    assert.deepEqual(told, [[1, "#", 1, 0]], `${browser}, let go of as it is told: ${JSON.stringify(told)}`);
    H.setIme(true, 10, 60, 100, 24, "", 0, 0);
    goesOn(`${browser}, let go of as it is told`, field());

    // over and over: no more fields in the page than before
    const count = doc.body.children.length;
    for (let i = 0; i < 20; i++) { begin(i % 2 ? 4 : 0); H.imeLetGo(); H.setIme(true, 10, 20, 100, 24, "", 0, 0); }
    pass();
    assert.equal(doc.body.children.length, count, `${browser}: no field left behind`);

    // what the app says while the end is waited for: the last of it stands
    begin();
    H.imeLetGo();
    H.setIme(true, 10, 60, 100, 24, "b", 1, 1);
    H.setIme(false, 0, 0, 0, 0, "", 0, 0);
    pass();
    assert.equal(doc.activeElement, doc.body, `${browser}: typing given up meanwhile: nothing focused`);
    assert.equal(doc.body.children.length, count, `${browser}: nor left behind`);
    assert.deepEqual(told, [], `${browser}: nor told: ${JSON.stringify(told)}`);

    at = null;
    begin();
    H.imeLetGo();
    H.setIme(true, 10, 60, 100, 24, "b", 1, 1);
    H.imeLetGo();
    H.setIme(true, 10, 90, 100, 24, "c", 1, 1);
    pass();
    assert.equal(doc.activeElement, field(), `${browser}: a third field meanwhile`);
    assert.equal(field().value, "c", `${browser}: its words`);
    goesOn(`${browser}, a third field`, field());

    begin();
    H.imeLetGo();
    H.setIme(true, 10, 60, 100, 24, "b", 1, 1);
    H.imeAction(4);
    H.setIme(true, 10, 90, 100, 24, "s", 1, 1);
    pass();
    assert.equal(doc.activeElement, field("ime-pw"), `${browser}: a secret's field meanwhile`);
    assert.equal(field().value, "", `${browser}: the textarea holds nothing of it`);
    goesOn(`${browser}, a secret's field`, field("ime-pw"));

    // a press that begins while the end is waited for: its own beginning focuses nothing early, and typing goes on
    const at5 = { pointerId: 1, pointerType: "mouse", button: 0, clientX: 5, clientY: 5 };
    begin();
    H.imeLetGo();
    H.setIme(true, 10, 60, 100, 24, "b", 1, 1);
    canvas.dispatch("pointerdown", { ...at5, buttons: 1 });
    pass();
    canvas.dispatch("pointerup", { ...at5, buttons: 0 });
    assert.equal(doc.activeElement, field(), `${browser}: focused after a press`);
    assert.equal(doc.body.children.length, count, `${browser}: no field left behind by a press`);
    goesOn(`${browser}, a press meanwhile`, field());

    // a window opened beside the page has fields of its own: each goes on with its own, whichever is handled as the end comes
    const beside = opened();
    const asBeside = (f) => { H.onAsk = f; beside.canvas.dispatch("pointerdown", { pointerId: 1, pointerType: "mouse", button: 0, buttons: 1, clientX: 5, clientY: 5 }); H.onAsk = undefined; };
    asBeside(() => { H.imeAction(0); H.setIme(true, 10, 20, 100, 24, "", 0, 0); });
    const theirs = () => beside.doc.body.children.filter((el) => el.tagName === "TEXTAREA");
    const page = field(), old = theirs()[0], fields = beside.doc.body.children.length;
    compose(old, "nihao");
    told.length = 0;
    asBeside(() => { H.imeLetGo(); H.setIme(true, 10, 60, 100, 24, "b", 1, 1); });
    pass();
    assert.equal(theirs().length, 1, `${browser}, a window beside: one textarea`);
    assert.notEqual(theirs()[0], old, `${browser}, a window beside: a new one`);
    assert.equal(theirs()[0].ownerDocument, beside.doc, `${browser}, a window beside: of its own document`);
    assert.equal(beside.doc.activeElement, theirs()[0], `${browser}, a window beside: focused`);
    assert.equal(beside.doc.body.children.length, fields, `${browser}, a window beside: no field left behind`);
    assert.equal(field(), page, `${browser}: the page's own field as it was`);
    goesOn(`${browser}, a window beside`, theirs()[0]);
    // an edit said there that never came is nobody's once the browser's turn is over, the page's window in place by then
    const turns = [], own = theirs()[0];
    beside.win.setTimeout = (f) => turns.push(f);
    asBeside(() => H.setIme(true, 10, 60, 100, 24, "a\nb", 3, 3));
    saidBefore(own, { inputType: "insertText", data: "\n" });
    for (const f of turns) f();
    told.length = 0;
    own.value = "a\nbx";
    own.selectionStart = own.selectionEnd = 4;
    own.dispatch("input", { isTrusted: true, inputType: "insertText", data: "x" });
    assert.deepEqual([told, own.selectionStart], [[[0, "x", 0, 0]], 4], `${browser}, a window beside: a line's end that never came, then a letter`);
    // closed while the end is waited for: nothing of it focused, nothing thrown, the page typing as before
    compose(theirs()[0], "nihao");
    asBeside(() => { H.imeLetGo(); H.setIme(true, 10, 60, 100, 24, "b", 1, 1); });
    at = null;
    H.setIme(false, 0, 0, 0, 0, "", 0, 0);
    H.setIme(true, 10, 20, 100, 24, "", 0, 0);
    assert.equal(doc.activeElement, field(), `${browser}: the page does not wait for a window beside`);
    const last = beside.doc.activeElement;
    beside.win.dispatch("pagehide");
    pass();
    assert.equal(beside.doc.activeElement, last, `${browser}, a window closed meanwhile: nothing focused after`);
    goesOn(`${browser}, the page after a window closed`, field());

    // the app is not told that the focus was lost, a phone's keyboard being up
    const up = { height: 100, width: 400, offsetTop: 0, offsetLeft: 0, scale: 1, addEventListener: noop };
    win.visualViewport = up;
    begin();
    H.imeLetGo();
    H.setIme(true, 10, 60, 100, 24, "b", 1, 1);
    pass();
    assert.deepEqual(told, [], `${browser}: not told the keyboard was put away: ${JSON.stringify(told)}`);
    field().blur();
    assert.deepEqual(told, [[7, "", 0, 0]], `${browser}: told as the person puts it away: ${JSON.stringify(told)}`);
    win.visualViewport = null;
  }
  // a whole press, begun and ended, within the tens of milliseconds iOS takes: the wait is given up at its end, as it
  // cannot be told from a browser that never says the end, and iOS gives the field focused then no key. No finger is that
  // quick after the press or key that let go; held here so that it is known.
  begin();
  H.imeLetGo();
  H.setIme(true, 10, 60, 100, 24, "b", 1, 1);
  canvas.dispatch("pointerdown", { pointerId: 1, pointerType: "mouse", button: 0, buttons: 1, clientX: 5, clientY: 5 });
  assert.equal(deaf, 0, "a press beginning within the wait does not end it");
  canvas.dispatch("pointerup", { pointerId: 1, pointerType: "mouse", button: 0, buttons: 0, clientX: 5, clientY: 5 });
  assert.equal(deaf, 1, "a whole press within the wait ends it early");
  assert.equal(doc.activeElement, field(), "and focuses the new field");
  at = null;
  deaf = 0;
  pass();

  // a browser that never says the end: typing is a press away, told of after the wait is given up
  browser = "silent";
  const press = (then) => {
    H.onAsk = then;
    canvas.dispatch("pointerdown", { pointerId: 1, pointerType: "mouse", button: 0, buttons: 1, clientX: 5, clientY: 5 });
    H.onAsk = undefined;
    canvas.dispatch("pointerup", { pointerId: 1, pointerType: "mouse", button: 0, buttons: 0, clientX: 5, clientY: 5 });
  };
  const old = begin(), fields = doc.body.children.length;
  press(() => { H.imeLetGo(); H.setIme(true, 10, 60, 100, 24, "b", 1, 1); });
  pass();
  assert.equal(doc.activeElement, doc.body, "silent: the press that let go does not end the wait for it");
  assert.equal(old.parentNode, doc.body, "silent: the old field still in the page");
  press();
  assert.equal(doc.activeElement, field(), "silent: the next press focuses the new field");
  assert.equal(doc.body.children.length, fields, "silent: no field left behind");
  assert.equal(old.value, "", "silent: its words not kept");
  goesOn("silent, after a press", field());
  // typing given up meanwhile: a press brings no keyboard up
  begin();
  H.imeLetGo();
  H.setIme(false, 0, 0, 0, 0, "", 0, 0);
  press();
  assert.equal(doc.activeElement, doc.body, "silent: typing given up: nothing focused by a press");
  assert.equal(doc.body.children.length, fields, "silent: nor left behind");

  assert.equal(deaf, 0, `no field focused while the browser still composes: ${deaf}`);

  H.setIme(false, 0, 0, 0, 0, "", 0, 0);
  Object.assign(proto, was);
  win.setTimeout = wasTimeout;
}

// 18. A key catcher that asks for the keys as the keyboard has them (H.setKeyPhysical, key_catch_mode's 4): each key down
//     and up before what the app is told anyway, which stays the same; a Mac's ⌘ lets go of what it held; Windows' AltGr
//     without its Ctrl; nothing for a page's own field, nor where the catcher does not ask.
{
  const said = [], timers = [];
  const { setTimeout, clearTimeout } = win, platform = win.navigator.platform, onAskKey = H.onAskKey;
  win.setTimeout = (f) => timers.push(f);
  win.clearTimeout = (id) => { timers[id - 1] = null; };
  const run = () => { for (const f of timers.splice(0)) f?.(); };
  H.setKeyPhysical((flags, location, keyCode, mods, code, key) => said.push(flags & 8 ? "all-up" :
    `${flags & 1 ? "+" : "-"}${code}@${location}:${key}/${mods}#${keyCode}${flags & 2 ? " again" : ""}${flags & 4 ? " composing" : ""}${flags & 16 ? " made-up" : ""}`));
  H.setOutside((kind, id, state) => { if (kind === 19) said.push(`up ${id}/${state}`); });
  H.onAskKey = (code, mods) => { if (code) said.push(`key ${code}/${mods}`); };
  const lit = new Set();
  const key = (down, code, key, keyCode, more = {}) => {
    const init = { code, key, keyCode, location: 0, metaKey: false, ctrlKey: false, altKey: false, shiftKey: false,
      target: ta, getModifierState: (m) => lit.has(m), ...more };
    win.dispatch(down ? "keydown" : "keyup", init);
    if (down && init.target === ta) ta.dispatch("keydown", init);
  };
  const want = (list, why) => { assert.deepEqual(said.splice(0), list, why); };
  const shift = { shiftKey: true }, meta = { metaKey: true }, ctrl = { ctrlKey: true };
  H.imeAction(0);
  H.setIme(true, 10, 20, 100, 24, "", 0, 0);
  const ta = doc.getElementById("ime");  // (the input method field now: a new one takes its place as it lets go)
  const some = () => {
    key(true, "ArrowRight", "ArrowRight", 39);
    key(true, "ArrowRight", "ArrowRight", 39, { repeat: true });
    key(false, "ArrowRight", "ArrowRight", 39);
    key(true, "KeyC", "c", 67, ctrl);
    key(false, "KeyC", "c", 67, ctrl);
  };
  win.dispatch("blur", {});  // (what the cases above left held)
  said.length = 0;
  H.keyCatch(1);
  some();
  const before = said.splice(0);
  assert.deepEqual(before, ["key 4/0", "key 4/262144", "up 4/0", "key 1099/2", "up 1099/2"]);
  H.keyCatch(5);
  some();
  assert.deepEqual(said.filter((s) => /^(key|up)/.test(s)), before, "the app's own keys the same");
  want(["+ArrowRight@0:ArrowRight/0#39", "key 4/0", "+ArrowRight@0:ArrowRight/0#39 again", "key 4/262144", "-ArrowRight@0:ArrowRight/0#39",
    "up 4/0", "+KeyC@0:c/2#67", "key 1099/2", "-KeyC@0:c/2#67", "up 1099/2"], "each before the app's own");
  key(true, "ShiftLeft", "Shift", 16, { location: 1, ...shift });
  key(true, "ShiftRight", "Shift", 16, { location: 2, ...shift });
  key(false, "ShiftLeft", "Shift", 16, { location: 1, ...shift });
  key(false, "ShiftRight", "Shift", 16, { location: 2 });
  want(["+ShiftLeft@1:Shift/1#16", "+ShiftRight@2:Shift/1#16", "-ShiftLeft@1:Shift/1#16", "-ShiftRight@2:Shift/0#16"], "each Shift its own");
  lit.add("NumLock").add("CapsLock");
  key(true, "Numpad1", "1", 97, { location: 3 });
  key(false, "Numpad1", "1", 97, { location: 3 });
  lit.clear();
  want(["+Numpad1@3:1/48#97", "-Numpad1@3:1/48#97"], "the pad's, the locks lit");
  key(true, "KeyN", "Process", 229, { isComposing: true });
  key(false, "KeyN", "n", 78, { isComposing: true });
  want(["+KeyN@0:Process/0#229 composing", "-KeyN@0:n/0#78 composing"], "an input method's");
  // ⌘ on a Mac: the keys held with it let go of as it is, the last first, a Shift still held not
  key(true, "ShiftLeft", "Shift", 16, { location: 1, ...shift });
  key(true, "MetaLeft", "Meta", 91, { location: 1, ...meta, ...shift });
  key(true, "KeyK", "k", 75, { ...meta, ...shift });
  key(true, "KeyJ", "j", 74, { ...meta, ...shift });
  said.length = 0;
  key(false, "MetaLeft", "Meta", 91, { location: 1, ...shift });
  want(["-KeyJ@0:j/1#74 made-up", "-KeyK@0:k/1#75 made-up", "-MetaLeft@1:Meta/1#91", "up 1107/1", "up 1106/1"], "⌘ let go of");
  // the window left
  win.dispatch("blur", {});
  key(false, "ShiftLeft", "Shift", 16, { location: 1 });
  want(["all-up"], "the window left");
  // PrintScreen, whose release alone a browser on Windows tells of: its press said with it; both told, once each
  key(false, "PrintScreen", "PrintScreen", 44);
  key(true, "PrintScreen", "PrintScreen", 44);
  key(false, "PrintScreen", "PrintScreen", 44);
  const print = ["+PrintScreen@0:PrintScreen/0#44", "-PrintScreen@0:PrintScreen/0#44"];
  want([...print, ...print], "PrintScreen");
  // Windows' AltGr: its own left Ctrl dropped; a person's told, a moment later or with the next key
  win.navigator.platform = "Win32";
  key(true, "ControlLeft", "Control", 17, { location: 1, ...ctrl });
  lit.add("AltGraph");
  key(true, "AltRight", "AltGraph", 18, { location: 2 });
  key(true, "KeyQ", "@", 81);
  key(false, "KeyQ", "@", 81);
  key(false, "ControlLeft", "Control", 17, { location: 1 });
  lit.clear();
  key(false, "AltRight", "AltGraph", 18, { location: 2 });
  run();
  want(["+AltRight@2:AltGraph/0#18", "+KeyQ@0:@/0#81", "-KeyQ@0:@/0#81", "-AltRight@2:AltGraph/0#18"], "AltGr");
  key(true, "ControlLeft", "Control", 17, { location: 1, ...ctrl });
  want([], "kept back");
  run();
  want(["+ControlLeft@1:Control/2#17"], "a Ctrl alone");
  key(false, "ControlLeft", "Control", 17, { location: 1 });
  key(true, "ControlLeft", "Control", 17, { location: 1, ...ctrl });
  key(false, "ControlLeft", "Control", 17, { location: 1 });
  run();
  want(["-ControlLeft@1:Control/0#17", "+ControlLeft@1:Control/2#17", "-ControlLeft@1:Control/0#17"], "a quick one");
  win.navigator.platform = platform;
  // a page's own field, a field of the app's, a catcher that does not ask
  const own = doc.createElement("input");
  key(true, "KeyA", "a", 65, { target: own });
  key(false, "KeyA", "a", 65, { target: own });
  H.keyCatch(1);
  key(true, "KeyA", "a", 65);
  key(false, "KeyA", "a", 65);
  H.keyCatch(0);
  key(true, "KeyA", "a", 65);
  key(false, "KeyA", "a", 65);
  want([], "nobody asks");
  H.setKeyPhysical(null);
  H.setOutside(null);
  H.onAskKey = onAskKey;
  H.setIme(false, 0, 0, 0, 0, "", 0, 0);
  Object.assign(win, { setTimeout, clearTimeout });
}

// ---- keyboardOver / H.imeInset() during rotation and normal soft-keyboard resize ----
{
  const rotRafs = [];
  let curRect = { left: 0, top: 0, width: 412, height: 783, right: 412, bottom: 783 };
  const rotDoc = new FakeTarget();
  Object.assign(rotDoc, {
    title: "", visibilityState: "visible", readyState: "complete", currentScript: null,
    createElement: (tag) => new FakeElement(tag, rotDoc),
    createElementNS: (_ns, tag) => new FakeElement(tag, rotDoc),
    getElementById(id) {
      const walk = (n) => {
        if (n.id === id) return n;
        for (const c of n.children) { const f = walk(c); if (f) return f; }
        return null;
      };
      return walk(rotDoc.documentElement);
    },
    querySelector: () => null,
    querySelectorAll: () => [],
  });
  rotDoc.documentElement = new FakeElement("html", rotDoc);
  rotDoc.head = new FakeElement("head", rotDoc);
  rotDoc.body = new FakeElement("body", rotDoc);
  rotDoc.documentElement.appendChild(rotDoc.head);
  rotDoc.documentElement.appendChild(rotDoc.body);
  rotDoc.activeElement = rotDoc.body;
  const rotCanvas = rotDoc.createElement("canvas");
  rotCanvas.id = "c";
  rotCanvas.getBoundingClientRect = () => ({ ...curRect });
  const rotTa = rotDoc.createElement("textarea");
  rotTa.id = "ime";
  rotDoc.body.appendChild(rotCanvas);
  rotDoc.body.appendChild(rotTa);
  rotDoc.documentElement.clientWidth = 412;
  const rotWin = new FakeTarget();
  Object.assign(rotWin, {
    document: rotDoc,
    location: { href: "http://localhost/", search: "", hash: "", origin: "http://localhost", pathname: "/" },
    navigator: { userAgent: "Android Chrome", platform: "Linux armv81", maxTouchPoints: 5, language: "en", languages: ["en"] },
    devicePixelRatio: 2,
    innerWidth: 412,
    innerHeight: 783,
    performance: { now: () => 0, timeOrigin: 0 },
    requestAnimationFrame(f) { rotRafs.push(f); return rotRafs.length; },
    cancelAnimationFrame: noop,
    setTimeout: () => 0, clearTimeout: noop, setInterval: () => 0, clearInterval: noop, queueMicrotask,
    matchMedia: () => ({ matches: false, addEventListener: noop, removeEventListener: noop, addListener: noop }),
    getComputedStyle: () => ({ backgroundColor: "", getPropertyValue: () => "" }),
    AbortController, URL, URLSearchParams, TextEncoder, TextDecoder, Promise, Map, Set, WeakMap, Math, Date, JSON, Array, Uint8Array,
    Float32Array, Float64Array, Int32Array, Uint32Array, Uint16Array, Int16Array, Uint8ClampedArray, ArrayBuffer,
    DataView, Error, TypeError, Object, String, Number, Boolean, Symbol, Proxy, Reflect, console,
    ResizeObserver: class { observe() {} unobserve() {} disconnect() {} },
    MutationObserver: class { observe() {} disconnect() {} },
    history: { replaceState: noop, pushState: noop, state: null },
    localStorage: { getItem: () => null, setItem: noop, removeItem: noop },
    sessionStorage: { getItem: () => null, setItem: noop, removeItem: noop },
    fetch: () => new Promise(noop),
    addEventListener: FakeTarget.prototype.addEventListener,
    visualViewport: { width: 412, height: 470, offsetTop: 0, offsetLeft: 0, scale: 1, addEventListener: noop },
  });
  rotWin.window = rotWin;
  rotWin.self = rotWin;
  rotWin.globalThis = rotWin;
  const rotCtx = vm.createContext(rotWin);
  vm.runInContext(hostSrc, rotCtx, { filename: "web/host.js" });
  const RH = rotWin.__mbhost;
  RH.run("ime inset test", noop, noop, noop, noop, noop);
  await Promise.resolve();
  await Promise.resolve();
  const tickNow = () => { let n = 0; while (rotRafs.length && n++ < 10) rotRafs.shift()(0); };
  tickNow();
  assert.equal(RH.imeInset(), 313, "normal portrait soft keyboard reports exact inset");

  // Portrait -> Landscape: cached cssH is 783.24, visualViewport already rotated to 863.24x304 while docW is still 412.
  curRect = { left: 0, top: 0, width: 412.19, height: 783.24, right: 412.19, bottom: 783.24 };
  rotWin.dispatch("resize");
  tickNow();
  rotWin.visualViewport = { width: 863.24, height: 304, offsetTop: 0, offsetLeft: 0, scale: 1, addEventListener: noop };
  assert.equal(RH.imeInset(), 0, "portrait->landscape mismatched visualViewport width must not report bogus 479.24 inset");

  // Landscape-with-keyboard -> Portrait: cached cssH is 783.24, visualViewport still landscape 863.24x67.05 while docW is 412.
  rotWin.visualViewport = { width: 863.24, height: 67.05, offsetTop: 0, offsetLeft: 0, scale: 1, addEventListener: noop };
  assert.equal(RH.imeInset(), 0, "landscape-KB->portrait mismatched visualViewport width must not report bogus 716.19 inset");

  // Portrait -> Landscape where rectValid was cleared by resize/orientation and live canvas rect is already 863.24x304.
  rotWin.visualViewport = { width: 863.24, height: 304, offsetTop: 0, offsetLeft: 0, scale: 1, addEventListener: noop };
  rotDoc.documentElement.clientWidth = 863;
  curRect = { left: 0, top: 0, width: 863.24, height: 304, right: 863.24, bottom: 304 };
  rotWin.dispatch("resize"); // clears rectValid before tick runs
  assert.equal(RH.imeInset(), 0, "stale cssH with updated live canvas rect must report 0 instead of 479.24");
  tickNow();

  // Desktop vertical scrollbar: cssW 1280, clientWidth & visualViewport.width both 1265.
  curRect = { left: 0, top: 0, width: 1280, height: 800, right: 1280, bottom: 800 };
  rotDoc.documentElement.clientWidth = 1265;
  rotWin.visualViewport = { width: 1265, height: 500, offsetTop: 0, offsetLeft: 0, scale: 1, addEventListener: noop };
  rotWin.dispatch("resize");
  tickNow();
  assert.equal(RH.imeInset(), 300, "desktop scrollbar width difference does not falsely zero imeInset");

  // Embedded narrow canvas: cssW 400 inside 1280 page, visualViewport.width 1280.
  curRect = { left: 0, top: 0, width: 400, height: 700, right: 400, bottom: 700 };
  rotDoc.documentElement.clientWidth = 1280;
  rotWin.visualViewport = { width: 1280, height: 450, offsetTop: 0, offsetLeft: 0, scale: 1, addEventListener: noop };
  rotWin.dispatch("resize");
  tickNow();
  assert.equal(RH.imeInset(), 250, "embedded narrow canvas still reports exact imeInset");
  RH.stop();
}

console.log("test-host-ime: OK (22 cases)");
