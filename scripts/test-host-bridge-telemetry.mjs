#!/usr/bin/env node
// Regression test for web/pion_host_bridge.mjs frame telemetry:
// - On-demand UI idle gaps (34..1000 ms between drawn frames) must NOT fabricate `frames_dropped > 0`
//   (which previously triggered false `HANG trigger=late_frame ... on gpu_dropped=...` logs on every frame).
// - `mb_web_cpu_ms()` must return `-1` (browsers do not expose process/thread CPU time; returning a
//   post-frame wall accumulator previously emitted fake `cpu 0ms` deltas).
// - `frameTimes` and `perfHooks` (`onFirstFrame`, `onFrame`) keep recording real per-frame durations.
import assert from "node:assert/strict";
import { a11yRoleSpec, attachHostBridge } from "../web/pion_host_bridge.mjs";

const mem = { buffer: new ArrayBuffer(1 << 16) };
let top = 8;
const put = (s) => {
  const u8 = new TextEncoder().encode(s);
  const p = top;
  new Uint8Array(mem.buffer, p, u8.length).set(u8);
  top += u8.length + 8;
  return [BigInt(p), BigInt(u8.length)];
};

let onFrameCb = null;
let gpuMsAnswer = null;
let requestFrameCalls = 0;
const glyphCalls = [];
const aheadCalls = [];
let aheadAble = false;
const shaderRunCalls = [];
const droppedChannels = [];
let peekBytesAnswer = -1;
globalThis.__mbhost = {
  run(_title, onFrame) {
    onFrameCb = onFrame;
  },
  requestFrame() {
    requestFrameCalls++;
  },
  gpuMs: () => (gpuMsAnswer === null ? -1 : gpuMsAnswer),
  glyph(key, _out) {
    glyphCalls.push(key);
  },
  glyphsAheadAble: () => aheadAble,
  glyphsAhead(keys, n) {
    // (copied at once, as host.js does: the view is the Wasm memory's)
    aheadCalls.push({ keys: Array.from(keys), n, isView: keys instanceof Int32Array });
  },
  postPeekBytes: () => peekBytesAnswer,
  postDrop(ch) {
    droppedChannels.push(ch);
  },
  shaderRun(shaderId, targetId, pw, ph, uniforms, nu, tids, nt, flags) {
    shaderRunCalls.push({ shaderId, targetId, pw, ph, uniforms: Array.from(uniforms), nu, tids: Array.from(tids), nt, flags });
    return true;
  },
};

let fakeNow = 1000;
const origPerfNow = performance.now.bind(performance);
performance.now = () => fakeNow;

const observedInFrame = [];
const exportsObj = {
  web_frame() {
    observedInFrame.push({
      dropped: bridge.mb_web_frames_dropped(),
      cpu: bridge.mb_web_cpu_ms(),
    });
    fakeNow += 6;
  },
};

const rt = {
  getMemory: () => mem,
  getExports: () => exportsObj,
  readUtf8: (p, n) => new TextDecoder().decode(new Uint8Array(mem.buffer, Number(p), Number(n))),
  imports: { pion_rt: {} },
};

const firstFrames = [];
const allFrames = [];
const { bridge, frameTimes } = attachHostBridge(rt, {
  onFirstFrame: (dt) => firstFrames.push(dt),
  onFrame: (dt) => allFrames.push(dt),
});

try {
  assert.equal(bridge.mb_web_frames_dropped(), 0, "initial frames_dropped must be 0");
  assert.equal(bridge.mb_web_cpu_ms(), -1, "initial cpu_ms must be -1");
  assert.equal(bridge.mb_web_gpu_ms(), -1, "gpu_ms defaults to -1");
  gpuMsAnswer = 2.5;
  assert.equal(bridge.mb_web_gpu_ms(), 2.5, "gpu_ms forwards H.gpuMs()");

  // gpu_waits: unsaid by a host that has none or draws nothing yet (`out` left as it was), else its five slots
  const [waitsPtr] = put("x".repeat(48));
  const slots = () => Array.from(new Float64Array(mem.buffer, Number(waitsPtr), 5));
  const asPut = slots();
  assert.equal(bridge.mb_web_gpu_waits(waitsPtr), 0, "no H.gpuWaits: unsaid");
  globalThis.__mbhost.gpuWaits = () => null;
  assert.equal(bridge.mb_web_gpu_waits(waitsPtr), 0, "nothing draws yet: unsaid");
  assert.deepEqual(slots(), asPut);
  globalThis.__mbhost.gpuWaits = () => Float64Array.of(1, 12, 340.5, 3, 20);
  assert.equal(bridge.mb_web_gpu_waits(waitsPtr), 1);
  assert.deepEqual(slots(), [1, 12, 340.5, 3, 20]);

  bridge.mb_web_run(...put("Telemetry Test"));
  assert.equal(typeof onFrameCb, "function", "H.run received frame callback");

  // Simulate normal on-demand UI idle gaps (50ms, 200ms, 500ms, 50ms) between 6ms frames.
  const starts = [1000, 1050, 1250, 1750, 1800];
  for (const t of starts) {
    fakeNow = t;
    onFrameCb(1280, 800, 2, t);
    assert.equal(bridge.mb_web_frames_dropped(), 0, `frames_dropped must stay 0 after idle gap at t=${t}`);
    assert.equal(bridge.mb_web_cpu_ms(), -1, `cpu_ms must stay -1 after frame at t=${t}`);
  }

  assert.equal(observedInFrame.length, starts.length);
  for (const obs of observedInFrame) {
    assert.equal(obs.dropped, 0, "in-frame frames_dropped must be 0");
    assert.equal(obs.cpu, -1, "in-frame cpu_ms must be -1");
  }
  assert.deepEqual(firstFrames, [6], "onFirstFrame recorded 6ms");
  assert.deepEqual(allFrames, [6, 6, 6, 6, 6], "onFrame recorded all 5 frames");
  assert.deepEqual(frameTimes, [6, 6, 6, 6, 6], "frameTimes kept all 5 durations");

  // `mb_web_glyphs_ahead` hands the keys to H.glyphsAhead as they are (drawn later in idle time, never here: no
  // H.glyph), and `mb_web_glyphs_ahead_able` says what H.glyphsAheadAble does (no requestIdleCallback: 0).
  {
    assert.equal(bridge.mb_web_glyphs_ahead_able(), 0, "no idle time: glyphs ahead not able");
    aheadAble = true;
    assert.equal(bridge.mb_web_glyphs_ahead_able(), 1);
    aheadAble = false;
    const keys = [0, 17, 42, (1 << 30) | 99, -1, 777];
    const ptr = mem.buffer.byteLength - keys.length * 4;
    const dv = new DataView(mem.buffer);
    for (let i = 0; i < keys.length; i++) dv.setInt32(ptr + i * 4, keys[i], true);
    bridge.mb_web_glyphs_ahead(BigInt(ptr), keys.length);
    bridge.mb_web_glyphs_ahead(BigInt(ptr), 0);
    bridge.mb_web_glyphs_ahead(0n, 4);
    // (a negative pointer, as a wrapped Int64 is: dropped, never thrown at the Wasm caller)
    assert.doesNotThrow(() => bridge.mb_web_glyphs_ahead(-4n, 1));
    bridge.mb_web_glyphs_ahead(BigInt(ptr + 2), 1);
    bridge.mb_web_glyphs_ahead(BigInt(ptr), keys.length + 1);
    assert.equal(glyphCalls.length, 0, "mb_web_glyphs_ahead never calls H.glyph");
    assert.equal(aheadCalls.length, 1, "empty, null, unaligned and out-of-memory key lists are dropped");
    assert.deepEqual(aheadCalls[0], { keys, n: keys.length, isView: true });
  }
  {
    const tids = [11, 22, 33, 44];
    const ptr = mem.buffer.byteLength - tids.length * 4;
    const dv = new DataView(mem.buffer);
    for (let i = 0; i < tids.length; i++) dv.setInt32(ptr + i * 4, tids[i], true);
    assert.equal(bridge.mb_web_shader_run(7, 9, 32, 32, 0n, 0, BigInt(ptr), 4, 0), 1);
    assert.equal(bridge.mb_web_shader_run(7, 9, 32, 32, 0n, 0, BigInt(ptr), 8, 0), 1);
    assert.equal(shaderRunCalls.length, 2);
    assert.deepEqual(shaderRunCalls[0].tids, [11, 22, 33, 44]);
    assert.deepEqual(shaderRunCalls[1].tids, [11, 22, 33, 44], "n_tex > 4 must clamp without over-read");
  }
  // `mb_web_gpu3d_take_failures` has H.gpu3dTakeFailures write its (kind, id) pairs into the Wasm memory, never past it.
  {
    const ptr = mem.buffer.byteLength - 16;
    assert.equal(bridge.mb_web_gpu3d_take_failures(BigInt(ptr), 2), 0, "a host without it has none");
    globalThis.__mbhost.gpu3dTakeFailures = (out, max) => { out.set([3, 7], 0); return max; };
    assert.equal(bridge.mb_web_gpu3d_take_failures(BigInt(ptr), 2), 2);
    assert.deepEqual(Array.from(new Int32Array(mem.buffer, ptr, 2)), [3, 7]);
    for (const [p, n] of [[0n, 2], [-16n, 2], [BigInt(ptr + 2), 1], [BigInt(ptr), 3], [BigInt(ptr), 0]])
      assert.equal(bridge.mb_web_gpu3d_take_failures(p, n), 0, `${p}, ${n} pairs: not written to`);
    delete globalThis.__mbhost.gpu3dTakeFailures;
  }
  {
    assert.deepEqual(a11yRoleSpec("List"), { tag: "div", role: "list" });
    assert.deepEqual(a11yRoleSpec("ListItem"), { tag: "div", role: "listitem" });
    assert.deepEqual(a11yRoleSpec("Alert"), { tag: "div", role: "alert" });
    assert.deepEqual(a11yRoleSpec("Timer"), { tag: "div", role: "timer" });
  }
  {
    const before = requestFrameCalls;
    bridge.invar_hostapi_call_native_wake();
    assert.equal(requestFrameCalls, before + 1, "invar_hostapi_call_native_wake forwards to H.requestFrame()");

    const logged = [];
    const released = [];
    const savedLog = globalThis.__mbhost.log;
    const savedRelease = globalThis.__mbhost.pickRelease;
    globalThis.__mbhost.log = (s) => logged.push(s);
    globalThis.__mbhost.pickRelease = (id) => released.push(id);
    try {
      const [msgPtr, msgLen] = put("worker-log-line");
      assert.equal(bridge.invar_hostapi_call_native_log(msgPtr, msgLen), 1, "invar_hostapi_call_native_log returns 1");
      assert.deepEqual(logged, ["worker-log-line"], "invar_hostapi_call_native_log forwards UTF-8 string to H.log()");

      // HANG log rate-limiting: first HANG emits immediately; rapid repeats within 1000 ms are suppressed
      // without decoding UTF-8; next HANG after >= 1000 ms reports suppressed count; non-HANG never throttled.
      logged.length = 0;
      const [h1Ptr, h1Len] = put("HANG frame=1 stall=20ms");
      const [h2Ptr, h2Len] = put("HANG frame=2 stall=21ms");
      const [errPtr, errLen] = put("ERROR real failure");
      let decodeCalls = 0;
      const origReadUtf8 = rt.readUtf8;
      rt.readUtf8 = (p, n) => { decodeCalls++; return origReadUtf8(p, n); };
      try {
        fakeNow = 5000;
        bridge.invar_hostapi_call_native_log(h1Ptr, h1Len);
        assert.deepEqual(logged, ["HANG frame=1 stall=20ms"], "first HANG emits immediately");
        assert.equal(decodeCalls, 1);

        decodeCalls = 0;
        for (let i = 0; i < 10; i++) {
          fakeNow += 33;
          bridge.invar_hostapi_call_native_log(h2Ptr, h2Len);
        }
        assert.equal(logged.length, 1, "rapid HANG lines within 1s window are suppressed");
        assert.equal(decodeCalls, 0, "suppressed HANG lines skip UTF-8 decoding");

        // Non-HANG logs must never be throttled inside the HANG window.
        bridge.invar_hostapi_call_native_log(errPtr, errLen);
        assert.deepEqual(logged, ["HANG frame=1 stall=20ms", "ERROR real failure"]);

        // Once >= 1000 ms has elapsed, next HANG emits with suppressed count.
        fakeNow = 6050;
        bridge.invar_hostapi_call_native_log(h2Ptr, h2Len);
        assert.equal(logged[2], "HANG frame=2 stall=21ms (+10 suppressed)");

        // INVAR_LOG_ALL_HANGS=1 disables HANG rate-limiting so every HANG emits immediately.
        const savedEnv = globalThis.__mbhost.env;
        globalThis.__mbhost.env = (k) => (k === "INVAR_LOG_ALL_HANGS" ? "1" : "");
        try {
          logged.length = 0;
          fakeNow = 6100;
          bridge.invar_hostapi_call_native_log(h1Ptr, h1Len);
          fakeNow = 6116;
          bridge.invar_hostapi_call_native_log(h2Ptr, h2Len);
          assert.deepEqual(logged, ["HANG frame=1 stall=20ms", "HANG frame=2 stall=21ms"],
            "INVAR_LOG_ALL_HANGS=1 must emit every HANG line without suppression");
        } finally {
          if (savedEnv === undefined) delete globalThis.__mbhost.env;
          else globalThis.__mbhost.env = savedEnv;
        }
      } finally {
        rt.readUtf8 = origReadUtf8;
      }

      // mb_web_keys_platform caches per navigator instance (0 userAgentData getter reads after first call),
      // and recomputes immediately when the navigator object itself is replaced.
      const origNavDesc = Object.getOwnPropertyDescriptor(globalThis, "navigator");
      let uadReads = 0;
      const fakeNav = {
        get userAgentData() { uadReads++; return { platform: "macOS" }; },
        platform: "MacIntel",
        userAgent: "",
        maxTouchPoints: 0,
      };
      const fakeWinNav = {
        get userAgentData() { uadReads++; return { platform: "Windows" }; },
        platform: "Win32",
        userAgent: "",
        maxTouchPoints: 0,
      };
      Object.defineProperty(globalThis, "navigator", { value: fakeNav, configurable: true, writable: true });
      try {
        assert.equal(bridge.mb_web_keys_platform(), 0);
        assert.equal(uadReads, 1);
        for (let i = 0; i < 60; i++) assert.equal(bridge.mb_web_keys_platform(), 0);
        assert.equal(uadReads, 1, "mb_web_keys_platform must not re-read navigator.userAgentData when navigator is unchanged");

        Object.defineProperty(globalThis, "navigator", { value: fakeWinNav, configurable: true, writable: true });
        assert.equal(bridge.mb_web_keys_platform(), 3, "replacing navigator must invalidate cached keys_platform");
        assert.equal(uadReads, 2);
        for (let i = 0; i < 20; i++) assert.equal(bridge.mb_web_keys_platform(), 3);
        assert.equal(uadReads, 2, "new navigator instance is cached after first read");
      } finally {
        if (origNavDesc) Object.defineProperty(globalThis, "navigator", origNavDesc);
        else delete globalThis.navigator;
      }

      const metaPtr = mem.buffer.byteLength - 16;
      const meta = new Int32Array(mem.buffer, metaPtr, 2);
      meta[0] = 99;
      meta[1] = 99;
      assert.equal(bridge.invar_hostapi_call_native_pk_read(7, 0n, 16n, BigInt(metaPtr)), 0n, "web pk_read returns null ptr");
      assert.equal(meta[0], -1, "web pk_read reports fail-closed -1 status");
      assert.equal(meta[1], 0, "web pk_read zeroes length");

      assert.equal(bridge.invar_hostapi_call_native_pk_release(7), 1, "invar_hostapi_call_native_pk_release returns 1");
      assert.deepEqual(released, [7], "invar_hostapi_call_native_pk_release forwards to H.pickRelease()");
    } finally {
      globalThis.__mbhost.log = savedLog;
      globalThis.__mbhost.pickRelease = savedRelease;
    }
  }
  {
    peekBytesAnswer = 7;
    assert.equal(bridge.mb_web_post_peek_bytes(), 7, "mb_web_post_peek_bytes forwards H.postPeekBytes()");
    peekBytesAnswer = -1;
    assert.equal(bridge.mb_web_post_peek_bytes(), -1, "mb_web_post_peek_bytes forwards -1 when empty");
    const [chPtr, chLen] = put("core");
    assert.equal(bridge.mb_web_post_drop(chPtr, chLen), 1, "mb_web_post_drop returns 1 when H.postDrop is present");
    assert.deepEqual(droppedChannels, ["core"], "mb_web_post_drop decodes UTF-8 channel and forwards H.postDrop()");
    const savedDrop = globalThis.__mbhost.postDrop;
    delete globalThis.__mbhost.postDrop;
    try {
      assert.equal(bridge.mb_web_post_drop(chPtr, chLen), 0, "mb_web_post_drop returns 0 when H.postDrop is absent");
    } finally {
      globalThis.__mbhost.postDrop = savedDrop;
    }
  }
} finally {
  performance.now = origPerfNow;
}

console.log("test-host-bridge-telemetry: OK");
