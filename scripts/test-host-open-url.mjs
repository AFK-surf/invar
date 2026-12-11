#!/usr/bin/env node
// A URL handed to the browser, both ways the page has: web/host.js's own openUrl (H.openUrl, lifted out of the page's
// host) and the web bridge's mb_web_open_url without a host openUrl (web/pion_host_bridge.mjs), each run against a fake
// browser. A mail or phone link (`mailto:`, `tel:`, any case) is handed to its app from this page (location.assign),
// no tab opened, as a tab of its own would stay blank; a page opens in a tab of its own (noopener) and this page stays;
// any other scheme (`javascript:`, `data:`, one unknown), a link behind a leading U+FEFF, or a value that is no string
// (a `String` or `URL` object) never navigates this page. The bridge reads the URL from the app's memory as written
// (a real runtime over a `WebAssembly.Memory`): its leading U+FEFF kept.
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { attachHostBridge } from "../web/pion_host_bridge.mjs";
import { createPionRuntime } from "../web/pion_wasm_rt_web.mjs";

const cases = [
  // [url, through location.assign]
  ["mailto:help@example.com?subject=Hi%20there&body=A%20line", true],
  ["MAILTO:help@example.com", true],
  ["tel:+15551234567", true],
  ["TEL:+15551234567", true],
  ["https://example.com/a", false],
  ["http://example.com/mailto:x", false],
  ["javascript:alert(1)", false],
  ["JavaScript:alert(1)", false],
  ["data:text/html,<p>x</p>", false],
  ["x-unknown-scheme:thing", false],
  ["\uFEFFmailto:x", false],
  ["\uFEFFtel:+15551234567", false],
];

const fakeWindow = () => {
  const w = { opened: [], assigned: [] };
  w.open = (...a) => {
    w.opened.push(a);
    return null;
  };
  w.location = { assign: (u) => w.assigned.push(u) };
  return w;
};

// (each URL alone: how many times each way was taken)
const check = (label, openWith) => {
  for (const [url, inPlace] of cases) {
    const w = fakeWindow();
    const said = openWith(w, url);
    assert.equal(said, true, `${label} ${url}: handed over`);
    assert.equal(w.assigned.length, inPlace ? 1 : 0, `${label} ${url}: location.assign ${inPlace ? "once" : "never"}`);
    assert.equal(w.opened.length, inPlace ? 0 : 1, `${label} ${url}: window.open ${inPlace ? "never" : "once"}`);
    if (inPlace) assert.deepEqual(w.assigned, [url], `${label} ${url}: the link as it is`);
    else assert.deepEqual(w.opened, [[url, "_blank", "noopener"]], `${label} ${url}: a tab of its own, noopener`);
  }
};

// web/host.js's H.openUrl
const src = readFileSync(new URL("../web/host.js", import.meta.url), "utf8");
const start = src.indexOf("  H.openUrl = (u) => {");
assert.ok(start >= 0, "host.js defines H.openUrl");
const end = src.indexOf("\n  };\n", start);
assert.ok(end > start, "H.openUrl ends");
const makeOpenUrl = new Function("H", "window", src.slice(start, end + "\n  };\n".length) + "\nreturn H.openUrl;");
{
  check("host.js", (w, url) => makeOpenUrl({}, w)(url));
  const w = fakeWindow();
  const openUrl = makeOpenUrl({}, w);
  openUrl("tel:+15551234567");
  openUrl("https://example.com/a");
  assert.deepEqual(w.__opened, ["tel:+15551234567", "https://example.com/a"], "host.js: every URL told in __opened");
  // (no string: never this page, as before)
  for (const v of [new String("tel:1"), new URL("mailto:help@example.com")]) {
    const x = fakeWindow();
    assert.equal(makeOpenUrl({}, x)(v), true, `host.js ${v}: handed over`);
    assert.equal(x.assigned.length, 0, `host.js ${typeof v} ${v}: location.assign never`);
    assert.equal(x.opened.length, 1, `host.js ${typeof v} ${v}: window.open once`);
  }
}

// web/pion_host_bridge.mjs's mb_web_open_url over a real runtime: the URL read from the app's memory, handed to the
// page's host's H.openUrl (host.js's own) where it has one, else opened by the bridge itself
{
  const memory = new WebAssembly.Memory({ initial: 1 });
  const rt = createPionRuntime({ memory });
  rt.imports.pion_rt = rt.imports.pion_rt || {};
  const { bridge } = attachHostBridge(rt);
  const put = (s) => {
    const u8 = new TextEncoder().encode(s);
    new Uint8Array(memory.buffer, 64, u8.length).set(u8);
    return [64n, BigInt(u8.length)];
  };
  for (const [label, withHost] of [["bridge, no host", false], ["bridge, the host's H.openUrl", true]]) {
    check(label, (w, url) => {
      globalThis.window = w;
      globalThis.__mbhost = withHost ? { openUrl: makeOpenUrl({}, w) } : {};
      return bridge.mb_web_open_url(...put(url)) === 1;
    });
    // (a leading U+FEFF reaches the browser as written)
    const w = fakeWindow();
    globalThis.window = w;
    globalThis.__mbhost = withHost ? { openUrl: makeOpenUrl({}, w) } : {};
    bridge.mb_web_open_url(...put("\uFEFFmailto:x"));
    assert.deepEqual(w.opened, [["\uFEFFmailto:x", "_blank", "noopener"]], `${label}: the URL with its U+FEFF, a tab of its own`);
    assert.equal(w.assigned.length, 0, `${label}: U+FEFF before mailto: never this page`);
  }
  delete globalThis.window;
  delete globalThis.__mbhost;
}
console.log("test-host-open-url: ok");
