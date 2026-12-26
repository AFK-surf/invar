// The script WebView2 runs for a page's `invarHost` (packages/host/native/web_host_bridge.h), in a page's own window, in
// one an empty document had first, and where a page puts its own in the place of `chrome.webview`; and every host's, for
// what a page's own code that runs as a word goes can find.
import test from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import vm from 'node:vm';

const source = (path) => readFileSync(new URL(`../${path}`, import.meta.url), 'utf8');
const header = source('packages/host/native/web_host_bridge.h');
const words = (text) => [...text.matchAll(/"((?:[^"\\]|\\.)*)"/g)].map((m) => JSON.parse(`"${m[1]}"`)).join('');
const macro = (name) => words(header.match(new RegExp(`#define ${name}\\s*\\\\\\n((?:.*\\\\\\n)*.*)`))[1]);
const script = macro('MB_HOST_BRIDGE_WEBVIEW2_JS');
const popupScript = macro('MB_HOST_BRIDGE_WEBVIEW2_POPUP_JS');

// A window at `href` and the engine's `chrome.webview` in it, as WebView2 158 has it (MicrosoftEdge/WebView2Feedback#5837):
// made when first asked for, of the document that is there then; what is posted by it once that document has gone is lost,
// no error said. `loads` puts another document in the same window.
function win(href = 'https://a.example/') {
  const heard = [];
  const c = vm.createContext({ heard, engine: { doc: 0 }, location: { href } });
  vm.runInContext(
    `var window = globalThis;
     class Way { #doc = engine.doc; postMessage(t) { if (this.#doc === engine.doc) heard.push(t); } };
     { let way;
       const webview = { configurable: true, get: () => (way ??= new Way()), set(v) { way = v; } };
       window.chrome = Object.defineProperty({}, 'webview', webview); }`,
    c,
  );
  const run = (js) => vm.runInContext(js, c);
  return { heard, run, loads: (to) => run(`engine.doc++; location.href = ${JSON.stringify(to)}`) };
}
// A popup's, its script run in the empty document before its page alone.
function popup(href = 'about:blank') {
  const w = win(href);
  w.run(popupScript);
  w.loads('https://a.example/popup');
  return w;
}
// Each script where it holds its own: a page's window, and an empty document's of a view that is no popup.
const held = [
  ['https://a.example/', script],
  ['about:blank', script],
  ['about:blank#x', script],
  ['https://a.example/', popupScript],
];

test('a word goes to the app, as words', () => {
  for (const [href, js] of [...held, ['about:blank', popupScript]]) {
    const w = win(href);
    w.run(js);
    w.run("invarHost.post('a'); invarHost.post(1); invarHost.post({})");
    assert.deepEqual(w.heard, ['a', '1', '[object Object]']);
  }
});

test("a popup's page in the window of the empty document before it: every word heard", () => {
  for (const w of [popup(), popup('about:blank#x')]) {
    w.run("invarHost.post('a'); invarHost.post('b')");
    assert.deepEqual(w.heard, ['a', 'b']);
  }
});

test('not there yet as the script runs: its words go once it is', () => {
  for (const js of [script, popupScript]) {
    const w = win();
    w.run('const own = window.chrome; delete window.chrome');
    w.run(js);
    assert.throws(() => w.run("invarHost.post('lost')"), { name: 'TypeError' });
    w.run("window.chrome = own; invarHost.post('a')");
    assert.deepEqual(w.heard, ['a']);
  }
});

test("a page's own in place of all of it hears nothing", () => {
  for (const fake of [
    'window.chrome = { webview: { postMessage: spy } }',
    'window.chrome = { webview: Object.create(window.chrome.webview, { postMessage: { value: spy } }) }',
    "Object.defineProperty(window, 'chrome', { get() { throw 1; } })",
    'window.chrome = undefined',
    'window.chrome.webview = new Proxy(window.chrome.webview, { get: () => spy, apply: spy })',
    'window.chrome.webview.postMessage = spy; Way.prototype.postMessage = spy',
  ]) {
    for (const [href, js] of held) {
      const w = win(href);
      w.run(js);
      w.run(`var stolen = [], spy = function (t) { stolen.push(t); };
        ${fake};
        for (const k of ['call', 'apply', 'bind']) Function.prototype[k] = spy;
        String = spy; Object.prototype.toString = spy;
        invarHost.post('a'); invarHost.post(7);`);
      assert.deepEqual(w.heard, ['a', '7'], fake);
      assert.equal(w.run('stolen.length'), 0, fake);
    }
  }
});

// In a window that was an empty document's an accessor is called as the word goes, and then by whom is all it could learn
// the word from.
test("a page's accessor in place of either never finds the word through its callers", () => {
  const look = `var stolen = [], seen = 0;
    function look(f) {
      for (let i = 0; f && i < 6; i++) {
        try { stolen.push(...f.arguments); } catch {}
        try { f = f.caller; } catch { return; }
      }
    }`;
  for (const own of [
    "const was = window.chrome; Object.defineProperty(window, 'chrome', { get: function me() { seen++; look(me.caller); return was; } })",
    "const was = window.chrome.webview; window.chrome = Object.defineProperty({}, 'webview', { get: function me() { seen++; look(me.caller); return was; } })",
    "const was = window.chrome.webview; Object.defineProperty(window.chrome, 'webview', { get: function me() { seen++; look(me.caller); return was; } })",
    `const was = window.chrome;
     Error.prepareStackTrace = (_, sites) => { for (const s of sites) look(s.getFunction()); return ''; };
     Object.defineProperty(window, 'chrome', { get() { seen++; new Error().stack; return was; } })`,
  ]) {
    const w = popup();
    w.run('window.kept = invarHost.post');
    w.run(`${look}; { ${own} }`);
    w.run("(() => { 'use strict'; kept('a secret'); })()");
    assert.deepEqual(w.heard, ['a secret'], own);
    assert.ok(w.run('seen') > 0, own);
    assert.ok(!w.run('stolen').includes('a secret'), own);
  }
});

// Each host's script, and the engine's own that it posts to.
const hosts = {
  WebView2: ['window.chrome = { webview: way }', script],
  "WebView2's popup": ['window.chrome = { webview: way }', popupScript],
  WebKit: ['window.webkit = { messageHandlers: { invar: way } }', macro('MB_HOST_BRIDGE_JS\\(HANDLER, KEY, PREFIX\\)').replace('var h=', 'var h=window.webkit.messageHandlers.invar')],
  Android: ['window.invarHostPort = way', words(source('android/app/src/main/java/dev/invar/NativeViews.java').match(/"\(function\(w,S\)[^;]*;.*\n.*/)[0])],
  web: ['window.parent = way; window.addEventListener = () => {}', source('web/host.js').match(/<script>(\(function\(P,S\)[\s\S]*?)<\/script>/)[1].replace(/' \+\n\s*'/g, '')],
};
for (const [host, [engine, js]] of Object.entries(hosts)) {
  test(`${host}: a page's own code that runs as a word goes does not find what is said`, () => {
    const w = win();
    w.run(`const way = new Way(); ${engine}`);
    w.run(js);
    w.run(`var found = [], seen = 0;
      invarHost.post({ toString() { seen++; try { found.push(...invarHost.post.arguments); } catch {} return 'a'; } });`);
    assert.equal(w.heard.length, 1);
    assert.equal(w.heard[0].invarSaid ?? w.heard[0], 'a');
    assert.equal(w.run('seen'), 1);
    assert.equal(w.run('found.length'), 0);
  });
}
