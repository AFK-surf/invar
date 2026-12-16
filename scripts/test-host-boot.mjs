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
const hostPath = path.resolve(import.meta.dirname, "..", "web", "host.js");
const html = fs.readFileSync(htmlPath, "utf8");
const hostSrc = fs.readFileSync(hostPath, "utf8");
const headPreMatch = html.match(/<script>(\{[\s\S]*?\})<\/script><script defer src="\.\/host\.js"><\/script>/);
assert.ok(headPreMatch, "web/index.html must contain t=0 inline wasm pre-starter before deferred host.js");
const headPreBody = headPreMatch[1];
const m = html.match(/<script type="module">([\s\S]*?)<\/script>/);
assert.ok(m, "web/index.html must contain <script type=\"module\">");
const bootBody = m[1]
  .replace(/^\s*import\{[^}]+\}from"[^"]+";import\{[^}]+\}from"[^"]+";\s*/m, "")
  .replace("/*__INVAR_BOOT_CONFIG__*/{},", "");

function makeHostBootApi() {
  const noopEl = {
    style: {},
    addEventListener() {},
    removeEventListener() {},
    getContext: () => null,
    getBoundingClientRect: () => ({ width: 100, height: 100, left: 0, top: 0 }),
  };
  const w = {
    document: {
      title: "",
      body: noopEl,
      head: noopEl,
      documentElement: noopEl,
      getElementById: () => noopEl,
      createElement: () => noopEl,
      addEventListener() {},
    },
    navigator: { platform: "MacIntel", webdriver: false },
    location: { search: "" },
    URLSearchParams,
    Intl,
    Blob,
    devicePixelRatio: 1,
    performance: { now: () => 0 },
    addEventListener() {},
    removeEventListener() {},
    getComputedStyle: () => ({ backgroundColor: "" }),
  };
  w.window = w;
  vm.runInNewContext(hostSrc, w, { filename: "web/host.js" });
  return w.__mbhost;
}

function runBootHarness({ bootOpacity = "0", reducedMotion = false, useRealHost = false, deferFont = false, fontMode = "ok", deferInstantiate = false, bootConfig = null, search = "", contentType = "application/wasm", httpStatus = 200, hasCompileStreaming = true } = {}) {
  const listeners = new Map();
  const bootClasses = new Set();
  const bootAttrs = new Map();
  const barAttrs = new Map();
  let bootRemoved = false;
  let bootErrorText = "";
  let firstFrameHook = null;
  let resolveWasmFetch = null;
  let resolveFontAdd = null;
  let rejectFontAdd = null;
  let resolveInstantiate = null;
  const faceAddCalls = [];
  const fetchUrls = [];
  const timers = [];
  let cloneCalls = 0;
  let compileStreamingCalls = 0;
  let compileCalls = 0;
  let instantiateCalls = 0;

  const statusWrites = [];
  const mkEl = (id, attrMap = bootAttrs) => {
    let text = id === "boot-s" ? "Loading runtime…" : "";
    return {
      id,
      className: id === "boot-p" ? "ind" : "",
      style: {},
      get textContent() {
        return text;
      },
      set textContent(v) {
        text = String(v);
        if (id === "boot-s") statusWrites.push(text);
      },
      classList: {
        add: (c) => bootClasses.add(c),
        remove: (c) => bootClasses.delete(c),
        contains: (c) => bootClasses.has(c),
      },
      setAttribute: (k, v) => attrMap.set(k, v),
      removeAttribute: (k) => attrMap.delete(k),
      addEventListener: () => {},
      querySelector: (sel) => (sel === ".bt-in" ? { __btIn: true } : sel === ".bt-tr" ? barEl : null),
      append: (...nodes) => {
        bootErrorText = nodes.map((n) => (typeof n === "string" ? n : n.textContent || "")).join(" | ");
      },
      remove: () => {
        bootRemoved = true;
      },
    };
  };

  const barEl = mkEl("bt-tr", barAttrs);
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
  const realHost = useRealHost ? makeHostBootApi() : null;
  let bootStageListener = null;
  const faceAddAsync = (...args) => {
    faceAddCalls.push(args);
    if (fontMode === "throw") throw new Error("sync font boom");
    if (fontMode === "reject") return Promise.reject(new Error("async font fail"));
    if (deferFont) {
      return new Promise((resolve, reject) => {
        resolveFontAdd = resolve;
        rejectFontAdd = reject;
      });
    }
    return Promise.resolve(true);
  };
  const mbhost = realHost
    ? {
        faceAddAsync,
        bootTracker: (opts) => realHost.bootTracker(opts),
        setBootStage: (fn) => {
          bootStageListener = fn;
          realHost.setBootStage(fn);
        },
        emitHostStage: (stage, ready, total) => {
          if (bootStageListener) bootStageListener(stage, ready, total);
        },
      }
    : { faceAddAsync };
  if (realHost) {
    const origSet = realHost.setBootStage;
    realHost.setBootStage = (fn) => {
      bootStageListener = fn;
      origSet(fn);
    };
  }
  const win = {
    __invarBoot: (d) => events.push(d),
    ...(bootConfig ? { __invarBootConfig: bootConfig } : {}),
    __mbhost: mbhost,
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
      href: "https://app.example/demo/" + search,
      search,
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
    setTimeout: (fn, ms = 0) => {
      const id = timers.length + 1;
      timers.push({ id, fn, ms, cleared: false, ran: false });
      return id;
    },
    clearTimeout: (id) => {
      if (id > 0 && timers[id - 1]) timers[id - 1].cleared = true;
    },
    queueMicrotask,
    WebAssembly: {
      RuntimeError: WebAssembly.RuntimeError,
      CompileError: WebAssembly.CompileError,
      LinkError: WebAssembly.LinkError,
      ...(hasCompileStreaming
        ? {
            compileStreaming: () => {
              compileStreamingCalls++;
              return deferInstantiate
                ? new Promise((resolve) => {
                    resolveInstantiate = () => resolve({ __wasmMod: true });
                  })
                : Promise.resolve({ __wasmMod: true });
            },
          }
        : {}),
      compile: () => {
        compileCalls++;
        return deferInstantiate
          ? new Promise((resolve) => {
              resolveInstantiate = () => resolve({ __wasmMod: true });
            })
          : Promise.resolve({ __wasmMod: true });
      },
      instantiate: async (mod) => {
        instantiateCalls++;
        // Real WebAssembly.instantiate(Module, imports) returns Instance directly (exports on top level).
        if (mod && mod.__wasmMod) return { exports: { main: () => {} } };
        return { instance: { exports: { main: () => {} } } };
      },
    },
    fetch: (url) => {
      fetchUrls.push(String(url));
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

  vm.runInNewContext(headPreBody, ctx, { filename: "web/index.html#head" });
  vm.runInNewContext(bootBody, ctx, { filename: "web/index.html" });
  return {
    win,
    ctx,
    els,
    events,
    entered,
    statusWrites,
    faceAddCalls,
    fetchUrls,
    timers,
    listeners,
    bootClasses,
    bootAttrs,
    barAttrs,
    get cloneCalls() {
      return cloneCalls;
    },
    get compileStreamingCalls() {
      return compileStreamingCalls;
    },
    get compileCalls() {
      return compileCalls;
    },
    get instantiateCalls() {
      return instantiateCalls;
    },
    runTimers: () => {
      for (const t of timers) {
        if (!t.cleared && !t.ran) {
          t.ran = true;
          t.fn();
        }
      }
    },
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
        ok: httpStatus >= 200 && httpStatus < 300,
        status: httpStatus,
        headers: {
          get: (k) => {
            const lk = String(k).toLowerCase();
            if (lk === "content-type") return contentType;
            if (lk === "content-length") return "1024";
            return null;
          },
        },
        clone: () => {
          cloneCalls++;
          return {};
        },
        body: { cancel: () => Promise.resolve() },
        arrayBuffer: async () => new ArrayBuffer(2048),
      }),
    finishInstantiate: () => resolveInstantiate(),
    finishFontFetch: () => resolveFontAdd(true),
    failFontFetch: (e = new Error("font load failed")) => rejectFontAdd(e),
    emitHostStage: (stage, ready, total) => mbhost.emitHostStage?.(stage, ready, total),
    triggerFirstFrame: (ms = 12) => firstFrameHook(ms),
    fireError: (ev) => win.dispatchEvent({ type: "error", ...ev }),
    fireRejection: (reason) => win.dispatchEvent({ type: "unhandledrejection", reason }),
  };
}

async function flushMicrotasks() {
  for (let i = 0; i < 20; i++) await Promise.resolve();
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

console.log("test-host-boot: base 5/5 PASS");

// 6. Real subdivided boot stages via host.js bootTracker: monotonic progress, aria-valuetext parity,
//    shader N/M progression (65->94%), anti-regression, and stop-on-ready.
{
  assert.ok(html.includes('<div id="boot-s">Loading runtime…</div>'), "initial HTML shows Loading runtime…");
  assert.ok(html.includes('aria-valuetext="Loading runtime…"'), "initial HTML aria-valuetext matches status");
  const h = runBootHarness({ bootOpacity: "1", useRealHost: true, deferFont: true, deferInstantiate: true });
  const check = (label, expectedText, minPct, maxPct, expectedRun = true) => {
    assert.equal(h.els["boot-s"].textContent, expectedText, `${label}: #boot-s text`);
    assert.equal(h.barAttrs.get("aria-valuetext"), expectedText, `${label}: aria-valuetext matches #boot-s`);
    const now = Number(h.barAttrs.get("aria-valuenow"));
    assert.ok(now >= minPct && now <= maxPct, `${label}: aria-valuenow ${now} in [${minPct}..${maxPct}]`);
    assert.equal(h.els["boot-p"].style.width, `${now}%`, `${label}: width matches aria-valuenow`);
    assert.equal(h.els["boot-p"].className, expectedRun ? "run" : "", `${label}: shimmer class`);
    return now;
  };
  let prev = check("fetch", "Loading app…", 10, 15);
  h.finishWasmFetch();
  await flushMicrotasks();
  let cur = check("compile", "Loading & compiling app…", prev + 1, 35);
  prev = cur;

  h.finishInstantiate();
  await flushMicrotasks();
  cur = check("font (slow inter)", "Loading font…", prev + 1, 45);
  assert.deepEqual(
    h.events.map((e) => e.phase),
    ["fetch", "start"],
    "external start event fires right after Wasm instantiation even while font is still pending"
  );
  assert.equal(h.entered.length, 0, "main() waits for pending font before entering");
  prev = cur;

  h.finishFontFetch();
  await flushMicrotasks();
  cur = check("start", "Starting app…", prev + 1, 52);
  assert.deepEqual(
    h.events.map((e) => e.phase),
    ["fetch", "start"],
    "finishing font does not emit a duplicate start event"
  );
  assert.equal(h.entered.length, 1, "main() enters once font completes");
  prev = cur;

  h.emitHostStage("graphics");
  cur = check("graphics", "Preparing graphics…", prev + 1, 60);
  prev = cur;

  h.emitHostStage("firstFrame");
  cur = check("firstFrame", "Preparing first frame…", prev + 1, 64);
  prev = cur;

  h.emitHostStage("shaders", 0, 6);
  cur = check("shaders 0/6", "Compiling shaders · 0/6", 65, 65);
  prev = cur;

  h.emitHostStage("shaders", 3, 6);
  cur = check("shaders 3/6", "Compiling shaders · 3/6", prev + 1, 85);
  prev = cur;

  // Regression guard: lower shader ready count (same denominator) or earlier stage must be ignored.
  h.emitHostStage("shaders", 1, 6);
  h.emitHostStage("fetch");
  assert.equal(h.els["boot-s"].textContent, "Compiling shaders · 3/6", "regressive stage/count ignored");
  assert.equal(Number(h.barAttrs.get("aria-valuenow")), prev, "progress never regresses");

  h.emitHostStage("shaders", 5, 6);
  cur = check("shaders 5/6", "Compiling shaders · 5/6", prev + 1, 90);
  prev = cur;

  // Denominator change (e.g. next frame pending set shrinks 5/6 -> 2/4): reset ready bound, show real 2/4..4/4,
  // keep bar monotonic (never regresses below 5/6), and still guard same-denominator regression (1/4 ignored).
  h.emitHostStage("shaders", 2, 4);
  cur = check("shaders 2/4 after 5/6", "Compiling shaders · 2/4", prev, prev);
  h.emitHostStage("shaders", 1, 4);
  assert.equal(h.els["boot-s"].textContent, "Compiling shaders · 2/4", "same-denominator regression 1/4 ignored");
  assert.equal(Number(h.barAttrs.get("aria-valuenow")), prev);
  h.emitHostStage("shaders", 3, 4);
  cur = check("shaders 3/4", "Compiling shaders · 3/4", prev, 90);
  prev = cur;
  h.emitHostStage("shaders", 4, 4);
  cur = check("shaders 4/4", "Compiling shaders · 4/4", 94, 94);
  prev = cur;

  h.emitHostStage("draw");
  cur = check("draw", "Drawing first frame…", 95, 99);
  assert.ok(cur < 100, "only ready reaches 100%");

  h.triggerFirstFrame(14);
  assert.equal(h.barAttrs.get("aria-valuenow"), "100", "ready reaches 100%");
  assert.equal(h.els["boot-p"].style.width, "100%");
  assert.equal(h.els["boot-p"].className, "", "shimmer stops on ready");

  // Post-ready host reports must be ignored.
  h.emitHostStage("shaders", 1, 2);
  assert.equal(h.barAttrs.get("aria-valuenow"), "100", "post-ready reports ignored");
  assert.equal(h.els["boot-s"].textContent, "Drawing first frame…", "post-ready text unchanged");
}

// 7. Fast Inter font naturally skips "Loading font…"; fenceSync shows "Compiling shaders…" without fake counts;
//    fatal boot error stops further stage updates.
{
  const h = runBootHarness({ bootOpacity: "1", useRealHost: true, deferFont: false, deferInstantiate: false });
  await flushMicrotasks();
  h.finishWasmFetch();
  await flushMicrotasks();
  assert.ok(h.statusWrites.length >= 2, "recorded intermediate status writes");
  assert.ok(!h.statusWrites.includes("Loading font…"), "fast font never writes Loading font…");
  assert.equal(h.els["boot-s"].textContent, "Starting app…");

  h.emitHostStage("shaders", -1, 4);
  assert.equal(h.els["boot-s"].textContent, "Compiling shaders…", "fenceSync path omits fake N/M count");
  assert.equal(h.barAttrs.get("aria-valuetext"), "Compiling shaders…");

  h.fireError({ filename: "https://app.example/demo/host.js", error: new Error("shader failed") });
  h.emitHostStage("draw");
  assert.equal(h.els["boot-s"].textContent, "Compiling shaders…", "error stops further stage updates");
}

// 8. Custom localized loadingText / startingText via __invarBootConfig is never overwritten by English sub-stages.
{
  const h = runBootHarness({
    bootOpacity: "1",
    useRealHost: true,
    deferFont: true,
    deferInstantiate: true,
    bootConfig: { loading: "正在加载…", starting: "正在启动…" },
  });
  assert.equal(h.els["boot-s"].textContent, "正在加载…");
  assert.equal(h.barAttrs.get("aria-valuetext"), "正在加载…");
  h.finishWasmFetch();
  await flushMicrotasks();
  assert.equal(h.els["boot-s"].textContent, "正在加载…", "compile sub-stage preserves localized loadingText");
  h.finishInstantiate();
  await flushMicrotasks();
  assert.equal(h.els["boot-s"].textContent, "正在加载…", "font sub-stage preserves localized loadingText");
  h.finishFontFetch();
  await flushMicrotasks();
  assert.equal(h.els["boot-s"].textContent, "正在启动…", "start uses localized startingText");
  h.emitHostStage("graphics");
  assert.equal(h.els["boot-s"].textContent, "正在启动…", "graphics preserves localized startingText");
  h.emitHostStage("shaders", 2, 5);
  assert.equal(h.els["boot-s"].textContent, "正在启动…", "shaders preserves localized startingText");
  assert.ok(Number(h.barAttrs.get("aria-valuenow")) >= 75, "progress bar still advances monotonically");
}

// 9. Bounded 180ms Inter font pre-registration via faceAddAsync(1, "./inter.woff2", 0):
//    - preload uses as="font" type="font/woff2" crossorigin and no duplicate fetch("./inter.woff2")
//    - fast font skips 180ms timer; slow font within 180ms clears timer; >180ms timeout proceeds and late arrival does not re-enter main
//    - rejected or synchronously throwing faceAddAsync never blocks boot
{
  assert.ok(
    html.includes('<link rel="preload" href="./inter.woff2" as="font" type="font/woff2" crossorigin>'),
    'preload uses as="font" type="font/woff2" crossorigin',
  );

  // 9a. Fast font: pre-registered via URL, no duplicate fetch, no 180ms timer scheduled
  const hFast = runBootHarness({ bootOpacity: "1", useRealHost: true, deferFont: false });
  await flushMicrotasks();
  hFast.finishWasmFetch();
  await flushMicrotasks();
  assert.deepEqual(hFast.faceAddCalls, [[1, "./inter.woff2", 0]], "pre-registers Inter directly via URL");
  assert.ok(!hFast.fetchUrls.some((u) => u.includes("inter.woff2")), "no separate JS fetch for inter.woff2");
  assert.equal(hFast.timers.filter((t) => t.ms === 180).length, 0, "fast font schedules no 180ms font wait timer");
  assert.equal(hFast.entered.length, 1, "main entered once");

  // 9b. Slow font finishing within 180ms clears the 180ms timer
  const hWithin = runBootHarness({ bootOpacity: "1", useRealHost: true, deferFont: true });
  hWithin.finishWasmFetch();
  await flushMicrotasks();
  const fontTimer = hWithin.timers.find((t) => t.ms === 180);
  assert.ok(fontTimer && !fontTimer.cleared, "180ms font wait timer armed while font pending");
  assert.equal(hWithin.entered.length, 0);
  hWithin.finishFontFetch();
  await flushMicrotasks();
  assert.equal(fontTimer.cleared, true, "180ms timer cleared when font completes early");
  assert.equal(hWithin.entered.length, 1, "main entered once");

  // 9c. Slow font exceeding 180ms: timeout proceeds into main once; late font arrival does not re-enter or duplicate start
  const hSlow = runBootHarness({ bootOpacity: "1", useRealHost: true, deferFont: true });
  hSlow.finishWasmFetch();
  await flushMicrotasks();
  assert.equal(hSlow.els["boot-s"].textContent, "Loading font…");
  assert.deepEqual(hSlow.events.map((e) => e.phase), ["fetch", "start"]);
  assert.equal(hSlow.entered.length, 0, "waiting up to 180ms before timeout");
  hSlow.runTimers();
  await flushMicrotasks();
  assert.equal(hSlow.els["boot-s"].textContent, "Starting app…", "proceeds to Starting app… after 180ms timeout");
  assert.equal(hSlow.entered.length, 1, "main entered once on timeout");
  hSlow.finishFontFetch();
  await flushMicrotasks();
  assert.equal(hSlow.entered.length, 1, "late font resolution never re-enters main");
  assert.deepEqual(hSlow.events.map((e) => e.phase), ["fetch", "start"], "late font resolution emits no duplicate start");

  // 9d. Rejected and synchronously throwing faceAddAsync never block boot or trip error UI
  for (const mode of ["reject", "throw"]) {
    const hErr = runBootHarness({ bootOpacity: "1", useRealHost: true, fontMode: mode });
    await flushMicrotasks();
    hErr.finishWasmFetch();
    await flushMicrotasks();
    assert.equal(hErr.bootClasses.has("err"), false, `faceAddAsync ${mode} must not trip #boot.err`);
    assert.equal(hErr.win.__bootError, undefined, `faceAddAsync ${mode} must not set __bootError`);
    assert.equal(hErr.entered.length, 1, `faceAddAsync ${mode} still enters main once`);
  }
}

// 10. t=0 parallel zero-clone streaming compile:
//     - no crossorigin wasm <link rel="preload">, deferred host.js in <head>
//     - application/wasm uses WebAssembly.compileStreaming with zero r.clone()
//     - non-wasm MIME falls back cleanly to arrayBuffer() + WebAssembly.compile with zero r.clone() and single fetch
//     - ?wasm=./custom.wasm and ?dark=1 are resolved at t=0; HTTP error surfaces cleanly on #boot.err
{
  assert.ok(!html.includes('rel="preload" href="./lg_web.wasm"'), "no redundant crossorigin wasm preload");
  assert.ok(html.includes('<script defer src="./host.js"></script>'), "host.js loaded with defer in head");
  assert.ok(!html.includes(".clone()"), "boot script never calls Response.clone()");

  const hStream = runBootHarness({ bootOpacity: "0", search: "?wasm=./custom_app.wasm&dark=1" });
  assert.equal(hStream.ctx.document.documentElement.className, "d", "?dark=1 applied at t=0");
  assert.deepEqual(hStream.fetchUrls, ["./custom_app.wasm"], "?wasm= fetched at t=0");
  hStream.finishWasmFetch();
  await flushMicrotasks();
  assert.equal(hStream.cloneCalls, 0, "streaming compile never calls r.clone()");
  assert.equal(hStream.compileStreamingCalls, 1, "application/wasm uses compileStreaming");
  assert.equal(hStream.compileCalls, 0, "application/wasm skips arrayBuffer compile");
  assert.equal(hStream.instantiateCalls, 1, "instantiates compiled module once");
  assert.equal(hStream.win.__perf.wasmUrl, "./custom_app.wasm");
  assert.equal(hStream.win.__perf.wasmBytes, 1024);
  assert.equal(hStream.win._wp, undefined, "internal _wp slot cleaned up");
  assert.equal(hStream.entered.length, 1);

  const hFallback = runBootHarness({ bootOpacity: "0", contentType: "application/octet-stream" });
  hFallback.finishWasmFetch();
  await flushMicrotasks();
  assert.equal(hFallback.fetchUrls.length, 1, "non-wasm MIME fallback never re-fetches");
  assert.equal(hFallback.cloneCalls, 0, "non-wasm MIME fallback never calls r.clone()");
  assert.equal(hFallback.compileStreamingCalls, 0, "non-wasm MIME skips compileStreaming");
  assert.equal(hFallback.compileCalls, 1, "non-wasm MIME compiles arrayBuffer");
  assert.equal(hFallback.win.__perf.wasmBytes, 2048, "fallback records actual arrayBuffer byteLength");
  assert.equal(hFallback.entered.length, 1);

  const h404 = runBootHarness({ bootOpacity: "1", httpStatus: 404 });
  h404.finishWasmFetch();
  await flushMicrotasks();
  assert.equal(h404.bootClasses.has("err"), true, "HTTP 404 from t=0 pre-starter surfaces #boot.err");
  assert.ok(h404.bootErrorText.includes("HTTP 404"), "boot error shows HTTP 404");
  assert.equal(h404.events.at(-1)?.phase, "error");

  // Real Node Response + real WebAssembly.compileStreaming/compile verification for MIME edge cases:
  // WebAssembly Web API rejects parameterized MIME (e.g. "application/wasm; charset=utf-8") in compileStreaming,
  // so only exact parameterless "application/wasm" (with optional OWS) may take compileStreaming.
  const minWasm = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00]);
  for (const [ct, expectStreaming] of [
    ["application/wasm", true],
    ["  application/wasm  ", true],
    ["APPLICATION/WASM", false],
    ["application/wasm; charset=utf-8", false],
    ["application/wasmfoo", false],
    ["application/octet-stream", false],
  ]) {
    let csCalls = 0, cCalls = 0;
    const realWin = {
      document: { documentElement: { className: "" } },
      location: { search: "" },
      URLSearchParams,
      performance: { now: () => 10 },
      fetch: async () => new Response(minWasm, { status: 200, headers: { "content-type": ct, "content-length": String(minWasm.byteLength) } }),
      WebAssembly: {
        compileStreaming: (r) => { csCalls++; return WebAssembly.compileStreaming(r); },
        compile: (a) => { cCalls++; return WebAssembly.compile(a); },
      },
    };
    realWin.window = realWin;
    vm.runInNewContext(headPreBody, realWin, { filename: "web/index.html#head-real" });
    const mod = await realWin._wp.p;
    assert.ok(mod instanceof WebAssembly.Module, `compiled valid WebAssembly.Module for Content-Type=${ct}`);
    assert.equal(csCalls, expectStreaming ? 1 : 0, `compileStreaming call count for Content-Type=${ct}`);
    assert.equal(cCalls, expectStreaming ? 0 : 1, `compile fallback call count for Content-Type=${ct}`);
  }

  // Missing window._wp (e.g. inline head blocked): module must not throw synchronously; async boot surfaces #boot.err.
  {
    const errClasses = new Set();
    let errEvents = [];
    const noPreCtx = {
      window: null,
      document: {
        documentElement: { className: "" },
        getElementById: (id) => id === "boot" ? {
          classList: { add: (c) => errClasses.add(c), remove: (c) => errClasses.delete(c), contains: (c) => errClasses.has(c) },
          setAttribute() {}, querySelector: () => null,
        } : null,
        createElement: () => ({}),
        createTextNode: () => ({}),
        body: { append() {} },
      },
      location: { origin: "https://app.example", href: "https://app.example/", search: "", reload() {} },
      URL, URLSearchParams, CustomEvent: class { constructor(t, i) { this.type = t; this.detail = i?.detail; } },
      performance: { now: () => 0 }, console: { log() {}, error() {} },
      matchMedia: () => ({ matches: false }), getComputedStyle: () => ({ opacity: "1" }),
      setTimeout: () => 1, clearTimeout() {}, queueMicrotask,
      WebAssembly,
      R: () => ({ imports: {}, getMemory: () => null, bindExports() {} }),
      B: () => ({ frameTimes: [], enter() {} }),
    };
    noPreCtx.window = {
      __invarBoot: (d) => errEvents.push(d),
      addEventListener() {}, removeEventListener() {}, dispatchEvent() {},
    };
    // Must not throw synchronously at module evaluation
    vm.runInNewContext(bootBody, noPreCtx, { filename: "web/index.html#no-pre" });
    await flushMicrotasks();
    assert.equal(errClasses.has("err"), true, "missing _wp surfaces #boot.err cleanly via async catch");
    assert.equal(errEvents.at(-1)?.phase, "error", "missing _wp emits error boot event");
  }
}

console.log("test-host-boot: 10/10 PASS");
