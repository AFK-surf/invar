#!/usr/bin/env node
// The browser's own Back (its button, a phone's back button or gesture) in a page whose app takes back
// (@hostapi.back_enabled): web/host.js's back and history, lifted out of the page's host, over a browser's session
// history played here (entries, `popstate` in a task of its own, pages before and after this one). While the app takes
// back, Back is the app's, press after press, and leaves the page once the app takes it no more; an app that keeps the
// history itself (@webpage.history_push) is told of its places alone.
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";

const src = readFileSync(new URL("../web/host.js", import.meta.url), "utf8");
const cut = (from, upto) => {
  const a = src.indexOf(from);
  assert.ok(a >= 0, `host.js has ${JSON.stringify(from)}`);
  const b = src.indexOf(upto, a);
  assert.ok(b > a, `host.js has ${JSON.stringify(upto)} after it`);
  return src.slice(a, b);
};
const lifted = "  let winActive = 0, stopped = false;\n" + cut("  // ---- back ----", "\n\n  // A context lost") + "\n" +
  cut("  const where = () => location.pathname", "\n  // The page's title and the colour") + "\n" +
  "  const setUp = () => {\n" +
  cut("    window.addEventListener('popstate'", "\n    barsSetUp = true;") + "\n  };\n  const inWin = (wid, f) => { winActive = wid; try { return f(); } finally { winActive = 0; } };\n" +
  "  return { setUp, goBack, inWin, stop: () => { stopped = true; } };";
const makeBack = new Function("H", "window", "history", "location", lifted);

// A tab: a page before the app's, the app's, and what is put on it. `press()` is a person's Back (`press(1)` Forward).
// As Safari's, it goes past an entry a page put on `untouched` (nobody having touched the page for ten seconds), and past
// the one that was put on from, however much the page is touched after.
const tab = ({ framed = false, state = null, refuses = false, config, navigates = true } = {}) => {
  const t = { entries: [{ page: "before", url: "/before", state: null }, { page: "app", url: "/a?b", state }], at: 1, asked: [], hears: [], shown: [], touched: [], untouched: false, writes: 0 };
  const now = () => t.entries[t.at];
  const write = (st, to) => {
    if (refuses) throw new Error("SecurityError");
    t.writes += 1;
    return { page: "app", url: to ? new URL(to, "http://x" + now().url).href.slice(8) : now().url, state: structuredClone(st) };
  };
  const history = {
    get state() { return now().state; },
    pushState(st, _title, to) { t.entries.splice(t.at + 1, Infinity, { ...write(st, to), past: t.untouched }); t.at += 1; },
    replaceState(st, _title, to) { t.entries[t.at] = { ...write(st, to), past: now().past }; },
    go(d) { t.asked.push(d); },
    back() { history.go(-1); },
    forward() { history.go(1); },
  };
  const part = (k) => () => { const u = new URL("http://x" + now().url); return u[k]; };
  const location = Object.defineProperties({}, Object.fromEntries(["pathname", "search", "hash"].map((k) => [k, { get: part(k) }])));
  location.toString = () => "http://x" + now().url;
  const window = { history, __invarBootConfig: config, addEventListener(name, f) { ({ popstate: t.hears, pageshow: t.shown, pointerdown: t.touched })[name].push(f); } };
  window.parent = framed ? {} : window;
  // (the Navigation API: a move is answered as it is over, or that it did not come about, `t.drop()`; `history` says nothing)
  const move = (d) => { t.asked.push(d); const over = new Promise((_ok, no) => { t.drop = () => { t.asked.length = 0; no(new Error("AbortError")); }; }); return { committed: over, finished: over.then(() => {}) }; };
  if (navigates) window.navigation = { back: () => move(-1), forward: () => move(1) };
  const step = (d) => {
    const to = t.at + d;
    if (to < 0 || to >= t.entries.length) return;
    t.at = to;
    if (now().page === "app") for (const f of t.hears) f({ state: now().state });
  };
  // (each traversal asked for a task of its own, in turn)
  t.settle = () => { while (t.asked.length) step(t.asked.shift()); };
  t.press = (d = -1) => {
    t.settle();
    if (d < 0 && now().past) {
      while (t.entries[t.at + d].past) d -= 1;
      d -= 1;
    }
    step(d);
  };
  t.load = () => {
    t.hears = [];
    t.shown = [];
    t.touched = [];
    const H = { post: (channel, said) => t.told.push([channel, said]) };
    t.told = [];
    t.H = H;
    t.host = makeBack(H, window, history, location);
    t.host.setUp();
  };
  t.now = now;
  t.load();
  return t;
};

// An app of pages: as many as it is deep, taking back while there is one to go back to, told the host as a frame says it.
const app = (t, deep = 0) => {
  const a = { deep, said: false, frame() { if (a.said !== a.deep > 0) { a.said = a.deep > 0; t.H.backEnabled(a.said); } } };
  t.H.setBack((kind) => { assert.equal(kind, 2, "a back with no gesture"); if (a.deep > 0) a.deep -= 1; });
  t.H.backEnabled(deep > 0);
  a.said = deep > 0;
  a.go = (n) => { a.deep = n; a.frame(); t.settle(); };
  a.back = () => { t.press(); t.settle(); a.frame(); t.settle(); };
  return a;
};

// Three pages in: three Backs go back through them, the fourth leaves
{
  const t = tab();
  const a = app(t);
  assert.deepEqual([t.entries.length, t.writes, t.asked.length], [2, 0, 0], "the history is not touched while the app takes no back");
  for (const n of [1, 2, 3]) a.go(n);
  for (const n of [2, 1, 0]) {
    a.back();
    assert.equal(a.deep, n, `Back comes to page ${n}`);
    assert.equal(t.now().page, "app", `still in the app on page ${n}`);
  }
  assert.deepEqual([t.at, t.now().state], [1, null], "at its first page nothing lies over the page's own entry, which is as it was");
  a.back();
  assert.equal(t.now().page, "before", "at its first page Back leaves");
  assert.deepEqual(t.told, [], "the app is told of no place it did not go to");
}

// Nobody having touched the page for a while (a page read for a minute, then Back, Back, Back): the same
{
  const t = tab();
  const a = app(t);
  for (const n of [1, 2, 3]) a.go(n);
  t.untouched = true;
  for (const n of [2, 1, 0]) {
    a.back();
    assert.deepEqual([a.deep, t.now().page], [n, "app"], `read for long, Back comes to page ${n}`);
  }
  assert.equal(t.entries.length, 3, "the one entry, gone back to each time");
  a.back();
  assert.equal(t.now().page, "before", "at its first page Back leaves");
  assert.deepEqual(t.told, []);
}
// (what opened by itself put one on that Safari goes past: closed, and a page opened by a touch, it is not used again)
{
  const t = tab();
  const a = app(t);
  t.untouched = true;
  a.go(1);
  t.untouched = false;
  a.go(0);
  a.go(1);
  a.back();
  assert.deepEqual([a.deep, t.now().page], [0, "app"]);
}

// Gone back in the app itself (its own back button): the entry is taken off, and Back leaves at once; Forward to that
// entry comes back to the page's own
{
  const t = tab();
  const a = app(t);
  a.go(1);
  a.go(0);
  assert.equal(t.at, 1, "taken off again");
  t.press(1);
  t.settle();
  assert.equal(t.at, 1, "Forward: nothing there");
  a.back();
  assert.equal(t.now().page, "before", "Back leaves");
  assert.deepEqual(t.told, [], "nothing told");
}

// Two Backs quicker than a frame: the second is the app's too, and does not leave it
{
  const t = tab();
  const a = app(t);
  a.go(1);
  t.press();
  t.press();
  t.settle();
  a.frame();
  t.settle();
  assert.equal(a.deep, 0);
  assert.equal(t.now().page, "app", "the second press, before the app's next frame, does not leave");
  a.back();
  assert.equal(t.now().page, "before");
}

// Loaded again (or come back to) with the host's entry lying over the page's: taken off as the app starts at its first page
{
  const t = tab();
  app(t).go(1);
  t.load();
  const a = app(t);
  t.settle();
  assert.equal(t.at, 1, "taken off");
  a.back();
  assert.equal(t.now().page, "before", "Back leaves");
}

// The address the app keeps (@webpage.history_replace) stays, whichever of the two entries it was put on
{
  const t = tab();
  const a = app(t);
  t.H.historyReplace("/list");
  a.go(1);
  t.H.historyReplace("/list/7#notes");
  assert.equal(t.H.historyLocation(), "/list/7#notes");
  a.back();
  assert.equal(t.H.historyLocation(), "/list/7#notes", "the app has not said another yet");
  t.H.historyReplace("/list");
  a.go(1);
  a.go(0);
  assert.equal(t.H.historyLocation(), "/list");
  assert.deepEqual(t.told, [], "nothing told");
}

// An app that puts its own entries on: the browser's Back goes between them, told on the history channel, and never the
// app's back; the first takes the place of the host's
{
  const t = tab();
  const a = app(t);
  a.go(1);
  t.H.historyPush("/b");
  assert.deepEqual(t.entries.map((e) => e.url), ["/before", "/a?b", "/b"], "in the place of the host's own");
  t.H.historyPush("/c");
  a.back();
  a.back();
  assert.equal(a.deep, 1, "the app's back untouched");
  assert.deepEqual(t.told, [["history", '{"location":"/b"}'], ["history", '{"location":"/a?b"}']]);
  a.back();
  assert.equal(t.now().page, "before");
}
// (put on in the same press as what took back is let go: after the host's own has gone)
{
  const t = tab();
  const a = app(t);
  a.go(1);
  a.deep = 0;
  a.frame();
  t.H.historyPush("/b");
  t.settle();
  assert.deepEqual(t.entries.map((e) => e.url), ["/before", "/a?b", "/b"]);
  assert.equal(t.at, 2);
}
// (put on as the host's own is gone back to: in its place)
{
  const t = tab();
  const a = app(t);
  a.go(2);
  t.press();
  t.H.historyPush("/b");
  t.H.historyPush("/c");
  t.settle();
  assert.equal(a.deep, 1);
  assert.deepEqual(t.entries.map((e) => e.url), ["/before", "/a?b", "/b", "/c"]);
  assert.equal(t.at, 3);
  assert.deepEqual(t.told, [], "the app is told of no place it went to itself");
}
// (put on by what goes back in the app: it is at that place from then on, and what it says next is said of it)
{
  const t = tab();
  const a = app(t);
  a.go(1);
  const at = [];
  t.H.setBack(() => {
    a.deep = 0;
    t.H.historyPush("/list?all");
    at.push(t.H.historyLocation());
    t.H.historyPush("#top");
    at.push(t.H.historyLocation());
    t.H.historyReplace("/list/7");
    at.push(t.H.historyLocation());
  });
  a.back();
  assert.deepEqual(at, ["/list?all", "/list?all#top", "/list/7"]);
  assert.deepEqual(t.entries.map((e) => e.url), ["/before", "/a?b", "/list?all", "/list/7"]);
  assert.deepEqual([t.at, t.H.historyLocation(), t.told], [3, "/list/7", []]);
  a.back();
  assert.deepEqual(t.told, [["history", '{"location":"/list?all"}']], "a place the browser goes to is told");
}
// (and where the way forward does not come about: over the page's own)
{
  const t = tab();
  const a = app(t);
  a.go(1);
  t.H.setBack(() => { a.deep = 0; t.H.historyPush("/list"); });
  t.press();
  t.drop();
  await null;
  await null;
  a.frame();
  assert.deepEqual([t.now().url, t.H.historyLocation(), t.told], ["/list", "/list", []]);
  a.back();
  assert.deepEqual([t.now().url, t.H.historyLocation()], ["/a?b", "/a?b"]);
}

// A window beside the page takes back by itself, by its own keys and its mouse: the page's entry is as the page says
{
  const t = tab();
  const a = app(t);
  a.go(1);
  t.host.inWin(1, () => t.H.backEnabled(false));
  t.settle();
  a.back();
  assert.deepEqual([a.deep, t.now().page], [0, "app"], "Back is the page's still, a window that takes none open");
  t.host.inWin(1, () => t.H.backEnabled(true));
  t.settle();
  assert.equal(t.at, 1, "nothing put on for the other window");
  const mouse = { preventDefault() {} };
  assert.equal(t.host.goBack(mouse), false, "a mouse's back button in the page: nothing to go back to");
  t.H.setBack(() => {});
  assert.equal(t.host.inWin(1, () => t.host.goBack(mouse)), true, "in the other window: its own");
}

// A place the browser goes to itself while the app takes back (a fragment typed in its address bar): told, no back
{
  const t = tab();
  const a = app(t);
  a.go(1);
  t.entries.splice(t.at + 1, Infinity, { page: "app", url: "/a?b#x", state: null });
  t.press(1);
  t.settle();
  assert.equal(a.deep, 1);
  assert.deepEqual(t.told, [["history", '{"location":"/a?b#x"}']]);
  a.back();
  assert.equal(a.deep, 0, "and Back is the app's there");
  assert.equal(t.now().url, "/a?b#x");
}

// Forward to the host's own once it is gone back from, the app at another address since: the address there is told, and
// Back is the app's still
{
  const t = tab();
  const a = app(t);
  a.go(1);
  t.H.historyReplace("/list/7");
  a.back();
  t.H.historyReplace("/list");
  t.press(1);
  t.settle();
  assert.equal(t.at, 1, "gone back from again");
  a.go(1);
  a.back();
  assert.equal(a.deep, 0);
  a.back();
  assert.equal(t.now().page, "before");
}

// A move of the host's that did not come about (Chrome drops one as Back is pressed again in the same moment): told, and
// the host puts its entry on again as the app takes back anew
{
  const t = tab();
  const a = app(t);
  a.go(3);
  t.press();
  t.drop();
  await null;
  await null;
  a.frame();
  a.go(0);
  a.go(1);
  a.back();
  assert.deepEqual([a.deep, t.now().page], [0, "app"], "Back is the app's again");
}
// (or dropped without a word: asked for again as the page is touched, and no further than the host's own)
for (const navigates of [true, false]) {
  const t = tab({ navigates });
  const a = app(t);
  a.go(3);
  t.press();
  t.asked.length = 0;
  a.frame();
  for (const f of t.touched) f();
  for (const f of t.touched) f();
  t.settle();
  assert.equal(t.at, 2, "forward to the host's own");
  a.back();
  assert.deepEqual([a.deep, t.now().page], [1, "app"], "Back is the app's again");
}
// (a browser with no Navigation API: by its history)
{
  const t = tab({ navigates: false });
  const a = app(t);
  a.go(2);
  for (const n of [1, 0]) {
    a.back();
    assert.deepEqual([a.deep, t.now().page], [n, "app"]);
  }
  a.back();
  assert.equal(t.now().page, "before");
}

// Left by a second Back quicker than the page was gone forward in, and come back to as it was left (the browser's
// back-forward cache: no popstate): Back is the app's again
{
  const t = tab();
  const a = app(t);
  a.go(2);
  t.press();
  t.asked.length = 0;
  t.at = 0;
  t.at = 1;
  for (const f of t.shown) f({ persisted: true });
  a.back();
  assert.deepEqual([a.deep, t.now().page], [0, "app"]);
}

// The app threw and stopped (H.stop) with something of it taking back: it answers no Back, so Back leaves the page
{
  const t = tab();
  const a = app(t);
  a.go(3);
  t.host.stop();
  t.press();
  t.settle();
  assert.deepEqual([a.deep, t.now().page], [3, "before"], "Back leaves a page whose app stopped");
}

// In a frame of another page, in a page that keeps its history to itself, and where the browser lets no page write its
// history: as before, nothing written
for (const kind of [{ framed: true }, { config: { history: false } }, { refuses: true }]) {
  const t = tab(kind);
  const a = app(t);
  a.go(1);
  assert.deepEqual([t.entries.length, t.writes], [2, 0]);
  a.back();
  assert.equal(t.now().page, "before");
}

// A state of the page's own (a router's beside the app) stays as it is on its entry, and is on the host's too; an entry
// that router puts over the host's is not gone back from
{
  const t = tab({ state: { mine: 1 } });
  const a = app(t);
  a.go(1);
  assert.deepEqual(t.entries.slice(1).map((e) => e.state), [{ mine: 1 }, { mine: 1, invarBack: "/a?b" }]);
  t.entries.splice(t.at + 1, Infinity, { page: "app", url: "/other", state: { mine: 2 } });
  t.at += 1;
  a.go(0);
  assert.equal(t.now().url, "/other");
}

console.log("OK: the browser's Back is the app's while it takes back, and leaves the page once it does not");
