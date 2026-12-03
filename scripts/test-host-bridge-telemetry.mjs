#!/usr/bin/env node
// Regression test for web/pion_host_bridge.mjs frame telemetry:
// - On-demand UI idle gaps (34..1000 ms between drawn frames) must NOT fabricate `frames_dropped > 0`
//   (which previously triggered false `HANG trigger=late_frame ... on gpu_dropped=...` logs on every frame).
// - `mb_web_cpu_ms()` must return `-1` (browsers do not expose process/thread CPU time; returning a
//   post-frame wall accumulator previously emitted fake `cpu 0ms` deltas).
// - `frameTimes` and `perfHooks` (`onFirstFrame`, `onFrame`) keep recording real per-frame durations.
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

let onFrameCb = null;
let gpuMsAnswer = null;
globalThis.__mbhost = {
  run(_title, onFrame) {
    onFrameCb = onFrame;
  },
  requestFrame() {},
  gpuMs: () => (gpuMsAnswer === null ? -1 : gpuMsAnswer),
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
} finally {
  performance.now = origPerfNow;
}

console.log("test-host-bridge-telemetry: OK");
