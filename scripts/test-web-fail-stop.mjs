#!/usr/bin/env node
// An instance that threw runs nothing again (web/pion_host_bridge.mjs's fail-stop), driven as host.js drives it: a
// Pion app built for wasm32 (scripts/web_fail_stop_probe, with $PIONC or pionc2 on PATH) whose press callback panics
// or halts, or whose frame traps, under the real bridge and runtime, host.js stood in for by what it is handed.
// After the first throw: the host's frames stop, a second click, a frame, a wake and an answer from outside never
// enter the instance, `invar:fatal` is dispatched once with the error, and the bridge itself logs `console.error` once
// with its stack (without suppressing normal `eprintln` stderr).
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import vm from "node:vm";
import { attachHostBridge } from "../web/pion_host_bridge.mjs";
import { createPionRuntime } from "../web/pion_wasm_rt_web.mjs";

const root = path.resolve(import.meta.dirname, "..");
const pionc = process.env.PIONC || "pionc2";
const out = fs.mkdtempSync(path.join(os.tmpdir(), "invar-fail-stop-"));
const wasmPath = path.join(out, "probe.wasm");
execFileSync(pionc, ["build", "--target", "wasm32", "scripts/web_fail_stop_probe", "-o", wasmPath], { cwd: root, stdio: "inherit" });
const mod = await WebAssembly.compile(fs.readFileSync(wasmPath));

// what host.js is to the bridge: the callbacks H.run is handed, the outside answers' callback, frames asked for
function standIn() {
  const H = { frames: 0, stops: 0, cb: null, outside: null };
  H.run = (title, frame, pointer, wheel, key, text) => { H.cb = { frame, pointer, wheel, key, text }; };
  H.requestFrame = () => { H.frames++; };
  H.setOutside = (f) => { H.outside = f; };
  H.stop = () => { H.stops++; };
  return H;
}

async function mount(mode) {
  const H = standIn();
  globalThis.__mbhost = H;
  const win = new EventTarget();
  globalThis.window = win;
  const fatal = [];
  win.addEventListener("invar:fatal", (e) => fatal.push(e));
  const said = [];
  const errorWas = console.error;
  console.error = (...a) => said.push(a);
  const firstFrames = [];
  const rt = createPionRuntime({ print() {}, println() {}, eprintln() {} });
  // (what the bridge writes into the instance's memory for a call: none once it is dead)
  let written = 0;
  const mkCStr = rt.mkCStr;
  rt.mkCStr = (...a) => { written++; return mkCStr(...a); };
  const hb = attachHostBridge(rt, { onFirstFrame: (d) => firstFrames.push(d) });
  const instance = await WebAssembly.instantiate(mod, rt.imports);
  const raw = instance.exports;
  rt.bindExports(raw);
  hb.enter(raw.main, 0, 0n);
  raw.probe_set_mode(mode);
  hb.bridge.mb_web_run(0, 0);
  hb.bridge.mb_web_set_outside();
  assert.ok(H.cb && H.outside, "the bridge handed the host its callbacks");
  return {
    H, hb, fatal, said, firstFrames, written: () => written,
    entries: () => raw.probe_entries(),
    click: () => H.cb.pointer(1, 10, 10, 0),
    frame: () => H.cb.frame(390, 600, 3, 16),
    done: () => { console.error = errorWas; delete globalThis.window; delete globalThis.__mbhost; },
  };
}

// once it threw: nothing enters it again, however it is called, and nothing is told again
function assertStopped(m, entries, what) {
  const was = m.written();
  m.click();
  m.frame();
  m.H.outside(3, 7, 1);
  m.H.cb.key(7, 0);
  m.H.cb.wheel(10, 10, 0, 40, 0);
  m.H.cb.text(1, "x", 0, 1);
  assert.equal(m.entries(), entries, `${what}: nothing entered the instance after it threw`);
  assert.equal(m.written(), was, `${what}: nothing written into its memory for a call after it threw`);
  assert.equal(m.fatal.length, 1, `${what}: invar:fatal dispatched once`);
  assert.equal(m.said.length, 1, `${what}: console.error said once`);
  assert.equal(m.H.stops, 1, `${what}: the host's frames stopped once`);
  assert.ok(m.hb.dead(), `${what}: the bridge says the instance is dead`);
  assert.equal(m.H.outside(3, 7, 1), undefined);
}

// a healthy instance: every call enters, nothing is told
{
  const m = await mount(0);
  try {
    m.click();
    m.frame();
    m.H.outside(3, 7, 1);
    m.click();
    assert.equal(m.entries(), 4, "each call entered");
    assert.equal(m.fatal.length + m.said.length + m.H.stops, 0, "nothing told");
    assert.equal(m.hb.dead(), null);
    assert.equal(m.firstFrames.length, 1, "its first frame reported");
  } finally { m.done(); }
}

// the reviewer's second click: a press whose callback panics, then a second click
for (const [mode, words, what] of [[1, "probe panic in a press", "a panic"], [2, "probe halt in a press", "a halt"]]) {
  const m = await mount(mode);
  try {
    assert.doesNotThrow(() => m.click(), `${what}: the click that threw is not thrown on into the page`);
    assert.equal(m.entries(), 1);
    const e = m.fatal[0];
    assert.ok(e && e.cancelable, `${what}: invar:fatal dispatched, cancelable`);
    assert.ok(String(e.detail.error.message).includes(words), `${what}: its detail.error the error: ${e.detail.error}`);
    assert.equal(m.said[0][1], e.detail.error, `${what}: console.error given the error itself (its stack with it)`);
    assert.ok(typeof m.said[0][1].stack === "string" && m.said[0][1].stack.length > 0);
    assertStopped(m, 1, what);
  } finally { m.done(); }
}

// a trap in a frame: WebAssembly.RuntimeError; the frame not reported as drawn
{
  const m = await mount(3);
  try {
    assert.doesNotThrow(() => m.frame());
    assert.equal(m.entries(), 1);
    assert.ok(m.fatal[0].detail.error instanceof WebAssembly.RuntimeError, `a trap: ${m.fatal[0].detail.error}`);
    assert.equal(m.firstFrames.length, 0, "the frame that trapped is not reported drawn");
    assertStopped(m, 1, "a trap in a frame");
  } finally { m.done(); }
}

// one thrown in a call made while another is under way (an import calling back in) goes on out through the outer
// call's frames: nothing after the inner call runs in the outer one, which returns undefined; told once
{
  const H = standIn();
  globalThis.__mbhost = H;
  globalThis.window = new EventTarget();
  let fatal = 0;
  globalThis.window.addEventListener("invar:fatal", () => fatal++);
  const errorWas = console.error;
  console.error = () => {};
  try {
    let after = false;
    const inner = () => { throw new Error("inner"); };
    let hb;
    const outer = () => { hb.enter(inner); after = true; return 5; };
    const rt = { getExports: () => ({}), imports: { pion_rt: {} } };
    hb = attachHostBridge(rt);
    assert.equal(hb.enter(outer), undefined);
    assert.equal(after, false, "the outer call ran nothing after the inner one threw");
    assert.equal(fatal, 1);
    assert.equal(hb.enter(() => 1), undefined, "nothing enters after");
  } finally {
    console.error = errorWas;
    delete globalThis.window;
    delete globalThis.__mbhost;
  }
}

// host.js's H.stop: no frame after it, none asked for later, a frame already asked for called off, a wait still due
// drawing nothing
{
  const element = () => ({
    style: {}, attributes: [],
    addEventListener() {}, removeEventListener() {}, setAttribute() {}, removeAttribute() {}, appendChild() {}, remove() {},
    getBoundingClientRect: () => ({ width: 256, height: 256, left: 0, top: 0 }),
  });
  const gl = new Proxy({}, { get(_, name) {
    if (name === "getShaderParameter" || name === "getProgramParameter") return () => true;
    if (name === "checkFramebufferStatus") return () => 1;
    if (typeof name === "string" && /^[A-Z0-9_]+$/.test(name)) return 1;
    return () => ({});
  } });
  const ctx2d = { measureText: () => ({ width: 10 }), clearRect() {}, fillText() {}, getImageData: () => ({ data: new Uint8ClampedArray(4) }) };
  const canvas = { ...element(), width: 0, height: 0, getContext: () => gl };
  const document = {
    ...element(), fonts: new Set(), body: element(), head: element(), documentElement: element(), title: "",
    createElement: () => ({ ...element(), width: 0, height: 0, getContext: () => ctx2d }),
    getElementById: (id) => (id === "c" ? canvas : element()),
  };
  let now = 0;
  const rafs = new Map();
  let rafId = 0;
  const cancelled = [];
  const win = {
    ...element(), document, navigator: { platform: "MacIntel" }, location: { search: "" }, URLSearchParams,
    Intl, queueMicrotask, setTimeout, devicePixelRatio: 1, performance: { now: () => now },
    requestAnimationFrame(f) { rafs.set(++rafId, f); return rafId; },
    cancelAnimationFrame(i) { cancelled.push(i); rafs.delete(i); },
    getComputedStyle: () => ({ backgroundColor: "#fff" }),
  };
  win.window = win;
  vm.runInNewContext(fs.readFileSync(path.join(root, "web", "host.js"), "utf8"), win, { filename: "host.js" });
  const H = win.__mbhost;
  let frames = 0;
  H.run("test", () => { frames++; }, () => {}, () => {}, () => {}, () => {});
  await new Promise((r) => setTimeout(r, 0));
  const runRafs = () => { const fs_ = [...rafs.values()]; rafs.clear(); for (const f of fs_) f(16); };
  runRafs();
  assert.equal(frames, 1, "the first frame drawn");
  H.wakeAfter(1);
  H.requestFrame();
  const asked = [...rafs.keys()];
  assert.ok(asked.length > 0, "a frame asked for");
  H.stop();
  assert.ok(asked.every((i) => cancelled.includes(i)), "the frame asked for called off");
  H.requestFrame();
  assert.equal(rafs.size, 0, "no frame asked for after H.stop");
  // (the wait asked for before it comes due after it: it draws nothing)
  now = 100;
  await new Promise((r) => setTimeout(r, 20));
  runRafs();
  await new Promise((r) => setTimeout(r, 20));
  runRafs();
  assert.equal(frames, 1, "no frame after H.stop");
  assert.equal(H.stopped(), true);
}

// helper to build a fresh host.js vm context with optional query string
function makeHostEnv(query = "") {
  const element = () => ({
    style: {}, attributes: [],
    addEventListener() {}, removeEventListener() {}, setAttribute() {}, removeAttribute() {}, appendChild() {}, remove() {},
    getBoundingClientRect: () => ({ width: 256, height: 256, left: 0, top: 0 }),
  });
  const gl = new Proxy({}, { get(_, name) {
    if (name === "getShaderParameter" || name === "getProgramParameter") return () => true;
    if (name === "checkFramebufferStatus") return () => 1;
    if (typeof name === "string" && /^[A-Z0-9_]+$/.test(name)) return 1;
    return () => ({});
  } });
  const ctx2d = { measureText: () => ({ width: 10 }), clearRect() {}, fillText() {}, getImageData: () => ({ data: new Uint8ClampedArray(4) }) };
  const canvas = { ...element(), width: 0, height: 0, getContext: () => gl };
  const document = {
    ...element(), fonts: new Set(), body: element(), head: element(), documentElement: element(), title: "",
    createElement: () => ({ ...element(), width: 0, height: 0, getContext: () => ctx2d }),
    getElementById: (id) => (id === "c" ? canvas : element()),
  };
  let now = 0;
  const rafs = new Map();
  let rafId = 0;
  const win = {
    ...element(), document, navigator: { platform: "MacIntel" }, location: { search: query }, URLSearchParams,
    Intl, queueMicrotask, setTimeout, devicePixelRatio: 1, performance: { now: () => now },
    requestAnimationFrame(f) { rafs.set(++rafId, f); return rafId; },
    cancelAnimationFrame(i) { rafs.delete(i); },
    getComputedStyle: () => ({ backgroundColor: "#fff" }),
  };
  win.window = win;
  vm.runInNewContext(fs.readFileSync(path.join(root, "web", "host.js"), "utf8"), win, { filename: "host.js" });
  return { H: win.__mbhost, rafs, win };
}

// late shader-first-presented callback after fatal must not report onFirstFrame / clear the error card
{
  const errorWas = console.error;
  console.error = () => {};
  try {
    let present = null;
    let firstFrames = 0;
    const H = standIn();
    H.isShaderWaiting = () => true;
    H.setOnFirstPresented = (f) => { present = f; };
    globalThis.__mbhost = H;
    const win = new EventTarget();
    globalThis.window = win;
    const raw = {
      web_frame() {},
      web_pointer() { throw new Error("pointer failed before present"); },
    };
    const hb = attachHostBridge({ imports: { pion_rt: {} }, getExports: () => raw, readUtf8: () => "" }, {
      onFirstFrame: () => { firstFrames++; },
    });
    hb.bridge.mb_web_run(0, 0);
    H.cb.frame(100, 100, 1, 1);
    assert.equal(typeof present, "function", "deferred onFirstPresented registered");
    H.cb.pointer(1, 5, 5, 0);
    assert.ok(hb.dead(), "instance died on pointer throw");
    present();
    assert.equal(firstFrames, 0, "late onFirstPresented must not fire onFirstFrame after fatal");
  } finally {
    console.error = errorWas;
    delete globalThis.window;
    delete globalThis.__mbhost;
  }
}

// web_text: mkCStr throw triggers fail-stop; web_text throw does not call rawFree or write dead Wasm heap; healthy frees
{
  const errorWas = console.error;
  console.error = () => {};
  try {
    // 1. web_text throws -> rawFree skipped and allocator header tag stays untouched
    const rt = createPionRuntime({ print() {}, println() {}, eprintln() {} });
    const memory = new WebAssembly.Memory({ initial: 6 });
    rt.bindExports({ memory });
    let headerAt = 0;
    let tagAtFatal = 0;
    let freeCalls = 0;
    const rawFreeOrig = rt.rawFree;
    const H1 = standIn();
    globalThis.__mbhost = H1;
    const win1 = new EventTarget();
    globalThis.window = win1;
    win1.addEventListener("invar:fatal", () => {
      tagAtFatal = new DataView(memory.buffer).getUint32(headerAt, true);
    });
    const hb1 = attachHostBridge({
      imports: { pion_rt: {} },
      getExports: () => ({
        web_text(_wid, _k, p) {
          headerAt = Number(p) - 4;
          rt.imports.pion_rt.pion_panic_oob(0n, 0n);
        },
      }),
      readUtf8: () => "",
      mkCStr: rt.mkCStr,
      rawFree(p) { freeCalls++; return rawFreeOrig(p); },
    });
    hb1.bridge.mb_web_run(0, 0);
    H1.cb.text(1, "hello", 0, 0);
    assert.ok(hb1.dead(), "web_text panic died");
    assert.equal(freeCalls, 0, "rawFree must not run after fatal");
    const tagAfter = new DataView(memory.buffer).getUint32(headerAt, true);
    assert.equal(tagAfter, tagAtFatal, "allocator header tag untouched after fatal");

    // 2. mkCStr throws -> caught by fail-stop, no escape, subsequent pointer blocked
    let pointerRan = 0;
    let fatalCount = 0;
    const H2 = standIn();
    globalThis.__mbhost = H2;
    const win2 = new EventTarget();
    globalThis.window = win2;
    win2.addEventListener("invar:fatal", () => fatalCount++);
    const hb2 = attachHostBridge({
      imports: { pion_rt: {} },
      getExports: () => ({ web_text() {}, web_pointer() { pointerRan++; } }),
      readUtf8: () => "",
      mkCStr() { throw new RangeError("mkCStr failed"); },
      rawFree() { freeCalls++; },
    });
    hb2.bridge.mb_web_run(0, 0);
    assert.doesNotThrow(() => H2.cb.text(1, "x", 0, 0), "mkCStr throw must not escape");
    H2.cb.pointer(1, 0, 0, 0);
    assert.equal(fatalCount, 1, "mkCStr throw triggers invar:fatal once");
    assert.equal(H2.stops, 1, "mkCStr throw stops host");
    assert.equal(pointerRan, 0, "subsequent pointer blocked after mkCStr fail-stop");

    // 3. healthy web_text still calls rawFree
    let healthyFrees = 0;
    const H3 = standIn();
    globalThis.__mbhost = H3;
    globalThis.window = new EventTarget();
    const hb3 = attachHostBridge({
      imports: { pion_rt: {} },
      getExports: () => ({ web_text() {} }),
      readUtf8: () => "",
      mkCStr: () => 8n,
      rawFree() { healthyFrees++; },
    });
    hb3.bridge.mb_web_run(0, 0);
    H3.cb.text(1, "ok", 0, 0);
    assert.equal(healthyFrees, 1, "healthy web_text frees C string");
  } finally {
    console.error = errorWas;
    delete globalThis.window;
    delete globalThis.__mbhost;
  }
}

// ?shot_at=0: trapped frame must report shot failure (window.__shot.fail), never a successful shot
{
  const errorWas = console.error;
  console.error = () => {};
  try {
    const shot = makeHostEnv("?shot_at=0");
    globalThis.__mbhost = shot.H;
    globalThis.window = new EventTarget();
    const hb = attachHostBridge({
      imports: { pion_rt: {} },
      getExports: () => ({ web_frame() { throw new Error("frame trapped"); } }),
      readUtf8: () => "",
    });
    hb.bridge.mb_web_run(0, 0);
    await new Promise((r) => setTimeout(r, 0));
    for (const f of [...shot.rafs.values()]) f(16);
    assert.ok(hb.dead(), "shot frame trap died");
    assert.ok(shot.win.__shot && typeof shot.win.__shot.fail === "string" && shot.win.__shot.fail.length > 0,
      "shot gate must record window.__shot.fail on fatal frame");
  } finally {
    console.error = errorWas;
    delete globalThis.window;
    delete globalThis.__mbhost;
  }
}

// late file drop and pending wakeAfter timer after H.stop: drop discarded, no RAF requested
{
  const errorWas = console.error;
  console.error = () => {};
  try {
    const env = makeHostEnv("");
    globalThis.__mbhost = env.H;
    const win = new EventTarget();
    globalThis.window = win;
    const hb = attachHostBridge({
      imports: { pion_rt: {} },
      getExports: () => ({ web_frame() {} }),
      readUtf8: () => "",
    });
    hb.bridge.mb_web_run(0, 0);
    const told = [];
    env.H.setOutside((kind, id, state) => told.push([kind, id, state]));
    let resolveBytes;
    const pick = env.H.dropFiles({ files: [{ name: "late.bin", size: 2, arrayBuffer: () => new Promise((r) => { resolveBytes = r; }) }] });
    assert.ok(pick > 0, "drop made its pick");
    assert.equal(env.H.pickState(pick), 0, "the app asked: reading");
    assert.equal(typeof resolveBytes, "function", "drop pick started reading file");
    env.H.wakeAfter(1);
    hb.enter(() => { throw new Error("stop while async drop & timer pending"); });
    resolveBytes(new ArrayBuffer(2));
    await Promise.resolve();
    await Promise.resolve();
    await new Promise((r) => setTimeout(r, 0));
    assert.equal(env.H.pickState(pick), -1, "late file drop let go on stopped host");
    assert.deepEqual(told.filter((t) => t[0] === 3), [], "late file drop never told on stopped host");
    assert.equal(env.H.dropFiles({ files: [{ name: "after.bin", size: 1, arrayBuffer: async () => new ArrayBuffer(1) }] }), 0,
      "no drop taken on stopped host");
    assert.equal(env.H.postTake(), 0, "nothing posted on stopped host");
    await new Promise((r) => setTimeout(r, 15));
    assert.equal(env.rafs.size, 0, "pending wakeAfter timer must not request RAF after stop");
  } finally {
    console.error = errorWas;
    delete globalThis.window;
    delete globalThis.__mbhost;
  }
}

// pending mic getUserMedia resolving after H.stop: release track, stay IDLE (0), no RAF
{
  const env = makeHostEnv("");
  let allow;
  let trackStopped = false;
  env.win.navigator.mediaDevices = { getUserMedia: () => new Promise((r) => { allow = r; }) };
  env.win.AudioContext = class {
    state = "running";
    createMediaStreamSource() { return { connect() {} }; }
    createAnalyser() { return {}; }
  };
  const track = { stop() { trackStopped = true; }, addEventListener() {} };
  env.H.micStart(8);
  env.H.stop();
  allow({ getTracks: () => [track], getAudioTracks: () => [track] });
  await Promise.resolve();
  await Promise.resolve();
  const levels = new Float32Array(12);
  env.H.micPoll(levels, 12);
  assert.equal(levels[0], 0, "mic must stay IDLE (0) after stop");
  assert.equal(trackStopped, true, "late mic stream track must be stopped immediately");
  assert.equal(env.rafs.size, 0, "late mic stream must not schedule RAF after stop");
}

// mic OverconstrainedError fallback: retries while healthy, but must not re-request getUserMedia after H.stop()
for (const shouldStop of [false, true]) {
  const env = makeHostEnv("");
  let rejectFirst;
  let requests = 0;
  env.win.navigator.mediaDevices = {
    getUserMedia() {
      requests++;
      return new Promise((_r, j) => { rejectFirst = j; });
    },
  };
  env.H.micStart(8);
  if (shouldStop) env.H.stop();
  rejectFirst(Object.assign(new Error("constraints"), { name: "OverconstrainedError" }));
  await Promise.resolve();
  await Promise.resolve();
  assert.equal(requests, shouldStop ? 1 : 2,
    shouldStop ? "stopped host must not retry getUserMedia on OverconstrainedError" : "healthy host retries getUserMedia");
}

// ?shot_at=100: fatal occurring between frames must still write window.__shot.fail and cancel pending RAFs
{
  const errorWas = console.error;
  console.error = () => {};
  try {
    const between = makeHostEnv("?shot_at=100");
    globalThis.__mbhost = between.H;
    globalThis.window = new EventTarget();
    const hb = attachHostBridge({
      imports: { pion_rt: {} },
      getExports: () => ({
        web_frame() {},
        web_pointer() { throw new Error("click between frames"); },
      }),
      readUtf8: () => "",
    });
    hb.bridge.mb_web_run(0, 0);
    await new Promise((r) => setTimeout(r, 0));
    const pending = [...between.rafs.values()];
    between.rafs.clear();
    for (const f of pending) f(16);
    assert.ok(between.rafs.size > 0, "next shot frame scheduled before deadline");
    between.win.__mb.pointer(1, 0, 0, 0);
    assert.ok(hb.dead(), "between-frames pointer throw died");
    assert.ok(between.win.__shot && typeof between.win.__shot.fail === "string" && between.win.__shot.fail.length > 0,
      "between-frames fatal must record window.__shot.fail");
    assert.equal(between.rafs.size, 0, "between-frames fatal must cancel pending shot RAF");
  } finally {
    console.error = errorWas;
    delete globalThis.window;
    delete globalThis.__mbhost;
  }
}

// native video requestVideoFrameCallback loop must stop rescheduling after H.stop()
{
  const media = makeHostEnv("");
  media.H.run("media", () => {}, () => {}, () => {}, () => {}, () => {});
  await new Promise((r) => setTimeout(r, 0));
  media.rafs.clear();
  const doc = media.win.document;
  doc.body.insertBefore = () => {};
  const origCreate = doc.createElement.bind(doc);
  const listeners = {};
  let videoFrame = null;
  let videoCallbackCount = 0;
  doc.createElement = (tag) => {
    if (tag !== "video") return origCreate(tag);
    return {
      style: {}, videoWidth: 10, currentTime: 0, buffered: { length: 0 }, paused: false, ended: false,
      addEventListener(k, f) { (listeners[k] ??= []).push(f); },
      requestVideoFrameCallback(f) { videoFrame = f; return ++videoCallbackCount; },
    };
  };
  media.H.viewOpen(1, "video/mp4");
  for (const fn of listeners.playing) fn();
  assert.equal(videoCallbackCount, 1, "initial video frame callback registered");
  media.H.stop();
  for (let n = 0; n < 3 && videoFrame; n++) {
    const f = videoFrame;
    videoFrame = null;
    f(n);
  }
  assert.equal(videoCallbackCount, 1, "video frame loop must not reschedule after H.stop()");
}

fs.rmSync(out, { recursive: true, force: true });
console.log("test-web-fail-stop: PASS");
