#!/usr/bin/env node
// Something in a window not saved (@hostapi.window_set_unsaved: mb_web_windows 20 through the web bridge, web/host.js's
// H.windows): the browser asks the person before that page or popup is closed, loaded again or gone from
// (`beforeunload`; the page for its popups too, which go with it), listened for only while it is so. The app is asked nothing: what it does as a desktop's window
// closes (@hostapi.set_window_close) is not done here.
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { attachHostBridge } from "../web/pion_host_bridge.mjs";

const src = readFileSync(new URL("../web/host.js", import.meta.url), "utf8");
const start = src.indexOf("  const keepUnsaved = (e) => {\n");
const last = src.indexOf("  H.windows = (op, wid, what) => {\n", start);
assert.ok(start >= 0 && last > start, "host.js has H.windows and what it listens with");
const lifted = src.slice(start, src.indexOf("\n  };\n", last) + "\n  };\n".length);
const gone = src.match(/ +(?:try \{ s\.win\.removeEventListener\('beforeunload'|unsavedSaid\().*\n/)[0];
const makeHost = new Function("window", "liveSlot", "queueMicrotask",
  `const H = {}; let stopped = false;\nconst slotGone = (s) => {\n${gone}};\n${lifted}H.stop = () => { stopped = true; };\nreturn H;`);

// A window of the browser's: `leaves()` is a person closing it or loading it again; whether the browser asks them.
const browserWindow = () => {
  const heard = new Set();
  const w = {
    heard,
    closed: false,
    addEventListener: (name, f) => { assert.equal(name, "beforeunload"); heard.add(f); },
    removeEventListener: (name, f) => { assert.equal(name, "beforeunload"); heard.delete(f); },
    leaves() {
      const e = { asked: false, returnValue: "", preventDefault() { e.asked = true; } };
      for (const f of heard) f(e);
      return e.asked && e.returnValue === true;
    },
    close() { w.askedAsClosed = w.leaves(); w.closed = true; },
  };
  return w;
};
const page = browserWindow();
const popup = browserWindow(), other = browserWindow();
const slots = { 1: { wid: 1, win: popup }, 2: { wid: 2, win: other } };
const H = makeHost(page, (wid) => slots[wid], (f) => f());

const said = { 1: "1" };
const rt = { imports: { pion_rt: {} }, readUtf8: (p, n) => (n > 0n ? said[p] : ""), getMemory: () => null,
  getExports: () => ({ web_window_close: () => assert.fail("the app is not asked") }) };
globalThis.__mbhost = H;
try {
  attachHostBridge(rt);
  const unsaved = (wid, on) => rt.imports.pion_rt.mb_web_windows(20, wid, on ? 1 : 0, on ? 1n : 0n);
  assert.equal(page.heard.size, 0, "an app that says nothing: nothing listened for");
  assert.equal(unsaved(0, false), 1);
  assert.equal(page.heard.size, 0, "nor one with all saved");

  unsaved(0, true);
  unsaved(0, true);
  assert.equal(page.heard.size, 1, "listened for once");
  assert.equal(page.leaves(), true, "the browser asks");
  assert.equal(popup.leaves(), false, "of that window alone");
  unsaved(0, false);
  assert.equal(page.heard.size, 0, "saved: listened for no more");

  assert.equal(unsaved(1, true), 1);
  assert.equal(popup.leaves(), true, "a popup's own");
  assert.equal(page.leaves(), true, "and the page's, which its popups go with");
  assert.equal(other.leaves(), false, "of no popup beside it");
  assert.equal(unsaved(2, true), 1);
  unsaved(1, false);
  assert.deepEqual([popup.leaves(), page.leaves()], [false, true], "the page's as long as one of them is not saved");
  unsaved(2, false);
  assert.equal(page.heard.size, 0, "all saved: listened for no more");
  unsaved(0, true);
  unsaved(1, true);
  unsaved(1, false);
  assert.equal(page.leaves(), true, "its own not saved, a popup's saved");
  unsaved(0, false);
  unsaved(1, true);
  H.windows(3, 1);
  assert.deepEqual([popup.closed, popup.askedAsClosed], [true, false], "closed by the app itself: not asked");
  assert.equal(page.heard.size, 0, "a popup gone: nothing of it to ask for");
  assert.equal(unsaved(3, true), 0, "no such window");

  unsaved(0, true);
  H.stop();
  assert.equal(page.leaves(), false, "a page whose app stopped has nothing left to keep");
} finally {
  delete globalThis.__mbhost;
}
console.log("OK: the browser asks before a page with something not saved is left, and only then");
