#!/usr/bin/env node
// Regression test for web/index.html pre-ready boot error scoping & lifecycle invariants:
// 1. Third-party or inline page unhandled rejections / errors before `ready` MUST NOT
//    trip `#boot.err`, set `window.__bootError`, or emit a contradictory `error` event.
// 2. Cross-origin errors masquerading as `host.js` MUST be ignored.
// 3. Same-origin `host.js` / bridge / runtime errors and `WebAssembly.RuntimeError` rejections
//    before `ready` MUST trip `#boot.err`, set `window.__bootError`, and emit `phase: "error"`.
// 4. `onFirstFrame` MUST clear any stale `window.__bootError` / `#boot.err`, detach listeners,
//    and remove `#boot` immediately when opacity <= 0.01 (fast load < 180ms zero-flash).
// 5. An instance that threw after ready (`invar:fatal`) brings the same `#boot` back in its error state, headed
//    `stoppedTitle`, unless the page called `preventDefault()` on it.
import assert from "node:assert/strict";
import fs from "node:fs";
import path from "node:path";
import vm from "node:vm";

const htmlPath = path.resolve(import.meta.dirname, "..", "web", "index.html");
const html = fs.readFileSync(htmlPath, "utf8");
const m = html.match(/<script type="module">([\s\S]*?)<\/script>/);
assert.ok(m, "web/index.html must contain <script type=\"module\">");
const bootBody = m[1]
  .replace(/^\s*import\{[^}]+\}from"[^"]+";import\{[^}]+\}from"[^"]+";\s*/m, "")
  .replace("/*__INVAR_BOOT_CONFIG__*/{},", "");

function runBootHarness({ bootOpacity = "0", reducedMotion = false } = {}) {
  const listeners = new Map();
  const bootClasses = new Set();
  const bootAttrs = new Map();
  let bootRemoved = false;
  let bootErrorText = "";
  let firstFrameHook = null;
  let resolveWasmFetch = null;

  const mkEl = (id) => ({
    id,
    className: "",
    style: {},
    textContent: "",
    classList: {
      add: (c) => bootClasses.add(c),
      remove: (c) => bootClasses.delete(c),
      contains: (c) => bootClasses.has(c),
    },
    setAttribute: (k, v) => bootAttrs.set(k, v),
    removeAttribute: (k) => bootAttrs.delete(k),
    addEventListener: () => {},
    querySelector: (sel) => (sel === ".bt-in" ? { __btIn: true } : sel === ".bt-tr" ? mkEl("bt-tr") : null),
    append: (...nodes) => {
      bootErrorText = nodes.map((n) => (typeof n === "string" ? n : n.textContent || "")).join(" | ");
    },
    remove: () => {
      bootRemoved = true;
    },
  });

  const bootEl = mkEl("boot");
  Object.defineProperty(bootEl, "isConnected", { get: () => !bootRemoved });
  let bootAppended = 0;
  const errEl = mkEl("boot-e");
  const els = {
    boot: bootEl,
    "boot-p": mkEl("boot-p"),
    "boot-s": mkEl("boot-s"),
    "boot-e": errEl,
    "boot-r": mkEl("boot-r"),
  };

  const events = [];
  const entered = [];
  const win = {
    __invarBoot: (d) => events.push(d),
    __mbhost: { faceAddAsync: async () => true },
    addEventListener(type, fn) {
      if (!listeners.has(type)) listeners.set(type, new Set());
      listeners.get(type).add(fn);
    },
    removeEventListener(type, fn) {
      listeners.get(type)?.delete(fn);
    },
    dispatchEvent(ev) {
      for (const fn of [...(listeners.get(ev.type) || [])]) fn(ev);
    },
  };

  const ctx = {
    window: win,
    document: {
      documentElement: { className: "" },
      getElementById: (id) => els[id] || null,
      createElement: (tag) => ({ tag, id: "", textContent: "" }),
      createTextNode: (t) => ({ textContent: String(t) }),
      body: {
        append: (n) => {
          assert.equal(n, bootEl, "only #boot is put back");
          bootRemoved = false;
          bootAppended++;
        },
      },
    },
    location: {
      origin: "https://app.example",
      href: "https://app.example/demo/",
      search: "",
      reload: () => {},
    },
    URL,
    URLSearchParams,
    CustomEvent: class CustomEvent {
      constructor(type, init) {
        this.type = type;
        this.detail = init?.detail;
      }
    },
    performance: { now: () => 42 },
    console: { log: () => {}, error: () => {} },
    matchMedia: () => ({ matches: reducedMotion }),
    getComputedStyle: () => ({ opacity: bootOpacity }),
    setTimeout: (fn) => {
      ctx.__pendingTimers.push(fn);
      return ctx.__pendingTimers.length;
    },
    clearTimeout: (id) => {
      if (id > 0) ctx.__pendingTimers[id - 1] = () => {};
    },
    queueMicrotask,
    __pendingTimers: [],
    WebAssembly: {
      RuntimeError: WebAssembly.RuntimeError,
      CompileError: WebAssembly.CompileError,
      LinkError: WebAssembly.LinkError,
      instantiateStreaming: async () => ({
        instance: { exports: { main: () => {} } },
      }),
      instantiate: async () => ({
        instance: { exports: { main: () => {} } },
      }),
    },
    fetch: (url) => {
      if (String(url).endsWith(".woff2")) {
        return Promise.resolve({ ok: true, arrayBuffer: async () => new ArrayBuffer(4) });
      }
      return new Promise((resolve) => {
        resolveWasmFetch = resolve;
      });
    },
    R: () => ({
      imports: {},
      getMemory: () => ({ buffer: new ArrayBuffer(1 << 20) }),
      bindExports: () => {},
    }),
    B: (_rt, hooks) => {
      firstFrameHook = hooks.onFirstFrame;
      // the bridge's fail-stop: the page's own call into the instance (its main) goes through it too
      return { frameTimes: [], enter: (f, ...a) => { entered.push(a); return f(...a); } };
    },
  };

  vm.runInNewContext(bootBody, ctx, { filename: "web/index.html" });
  return {
    win,
    events,
    entered,
    listeners,
    bootClasses,
    bootAttrs,
    runTimers: () => ctx.__pendingTimers.splice(0).forEach((f) => f()),
    get bootAppended() {
      return bootAppended;
    },
    get bootRemoved() {
      return bootRemoved;
    },
    get bootErrorText() {
      return bootErrorText;
    },
    finishWasmFetch: () =>
      resolveWasmFetch({
        ok: true,
        status: 200,
        headers: { get: () => "1024" },
        clone: () => ({}),
        body: { cancel: () => Promise.resolve() },
        arrayBuffer: async () => new ArrayBuffer(8),
      }),
    triggerFirstFrame: (ms = 12) => firstFrameHook(ms),
    fireError: (ev) => win.dispatchEvent({ type: "error", ...ev }),
    fireRejection: (reason) => win.dispatchEvent({ type: "unhandledrejection", reason }),
  };
}

async function flushMicrotasks() {
  for (let i = 0; i < 10; i++) await Promise.resolve();
}

// 1. Third-party & cross-origin errors/rejections before ready must be ignored.
{
  const h = runBootHarness({ bootOpacity: "0" });
  h.fireRejection(new Error("analytics blocked"));
  h.fireError({ filename: "https://cdn.example/analytics.js", error: new Error("widget fail") });
  h.fireError({ filename: "https://evil.example/host.js", error: new Error("spoofed host") });
  h.fireError({ filename: "https://app.example/demo/index.html", error: new Error("tier2 inline") });

  assert.equal(h.win.__bootError, undefined, "third-party rejection/error must not set __bootError");
  assert.equal(h.bootClasses.has("err"), false, "third-party rejection/error must not add .err");
  assert.deepEqual(
    h.events.map((e) => e.phase),
    ["fetch"],
    "only fetch event emitted before wasm completes"
  );

  h.finishWasmFetch();
  await flushMicrotasks();
  h.triggerFirstFrame(11);

  assert.deepEqual(
    h.events.map((e) => e.phase),
    ["fetch", "start", "ready"],
    "event sequence stays strictly fetch -> start -> ready"
  );
  assert.equal(h.win.__invarReady, true);
  assert.equal(h.win.__bootError, undefined);
  assert.equal(h.bootRemoved, true, "fast load (opacity 0) removes #boot synchronously on first frame");
  assert.equal(h.listeners.get("error")?.size || 0, 0, "error listener detached on ready");
  assert.equal(h.listeners.get("unhandledrejection")?.size || 0, 0, "unhandledrejection listener detached on ready");
}

// 2. Same-origin host.js ErrorEvent before ready must surface fatal boot error card.
{
  const h = runBootHarness({ bootOpacity: "1" });
  h.fireError({
    filename: "https://app.example/demo/host.js",
    error: new Error("WebGL2 context lost"),
  });
  assert.equal(h.bootClasses.has("err"), true, "same-origin host.js error adds .err");
  assert.ok(String(h.win.__bootError).includes("WebGL2 context lost"));
  assert.equal(h.events.at(-1)?.phase, "error");
  assert.ok(h.bootErrorText.includes("WebGL2 context lost"));

  // Defense-in-depth: if first frame still arrives afterwards, stale __bootError & .err are cleared.
  h.triggerFirstFrame(20);
  assert.equal(h.win.__bootError, undefined, "onFirstFrame clears stale __bootError");
  assert.equal(h.bootClasses.has("err"), false, "onFirstFrame clears stale .err class");
  assert.equal(h.bootClasses.has("out"), true, "slow load (opacity 1) fades out #boot");
}

// 3. WebAssembly.RuntimeError unhandledrejection before ready must surface fatal boot error card.
{
  const h = runBootHarness({ bootOpacity: "0" });
  h.fireRejection(new WebAssembly.RuntimeError("unreachable"));
  assert.equal(h.bootClasses.has("err"), true, "WebAssembly.RuntimeError triggers .err");
  assert.ok(String(h.win.__bootError).includes("unreachable"));
  assert.equal(h.events.at(-1)?.phase, "error");
}

// 4. The bridge's fail-stop (`invar:fatal`): main is called through it; an instance that threw before ready shows the
//    boot error card with its words; one that threw after ready leaves the page's boot lifecycle as it was.
{
  const h = runBootHarness({ bootOpacity: "1" });
  h.finishWasmFetch();
  await flushMicrotasks();
  assert.deepEqual(h.entered, [[0, 0n]], "main(0, 0n) is called through the bridge's enter");
  h.win.dispatchEvent({ type: "invar:fatal", detail: { error: new Error("pion panic at app/src/main.pion:3: boom") } });
  assert.equal(h.bootClasses.has("err"), true, "a fatal before ready adds .err");
  assert.ok(String(h.win.__bootError).includes("boom"));
  assert.equal(h.events.at(-1)?.phase, "error");
  assert.ok(h.bootErrorText.includes("boom"));
}

// 5. After ready: the same boot screen back in its error state, headed stoppedTitle, once; none where the page took
//    it on itself; one thrown while the boot screen still fades out keeps it (its removal called off).
const fatal = (h, error, takeOver = false) => {
  const e = { type: "invar:fatal", detail: { error }, defaultPrevented: false, preventDefault() { this.defaultPrevented = true; } };
  if (takeOver) h.win.addEventListener("invar:fatal", (ev) => ev.preventDefault());
  h.win.dispatchEvent(e);
};
for (const [opacity, takeOver] of [["0", false], ["0", true], ["1", false]]) {
  const h = runBootHarness({ bootOpacity: opacity });
  h.finishWasmFetch();
  await flushMicrotasks();
  h.triggerFirstFrame(9);
  assert.equal(h.bootClasses.has("out"), opacity === "1", "slow load fades out, fast removes at once");
  fatal(h, new Error("late"), takeOver);
  await flushMicrotasks();
  fatal(h, new Error("later"));
  await flushMicrotasks();
  h.runTimers();
  const label = `opacity ${opacity}, taken over ${takeOver}`;
  assert.equal(h.win.__bootError, undefined, `a fatal after ready is not a boot error (${label})`);
  assert.deepEqual(h.events.map((e) => e.phase), ["fetch", "start", "ready"], label);
  if (takeOver) {
    assert.equal(h.bootClasses.has("err"), false, `the page took it on itself: nothing shown (${label})`);
    assert.equal(h.bootRemoved, true, label);
    continue;
  }
  assert.equal(h.bootRemoved, false, `#boot shown again, not removed by the fade's timer (${label})`);
  assert.equal(h.bootAppended, 1, `put back once (${label})`);
  assert.equal(h.bootClasses.has("err"), true, label);
  assert.equal(h.bootClasses.has("out"), false, label);
  assert.equal(h.bootAttrs.get("role"), "alert", label);
  assert.equal(h.bootErrorText, "This page stopped after an error. | late", label);
}

console.log("test-host-boot: 5/5 PASS");
