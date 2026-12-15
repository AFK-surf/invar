#!/usr/bin/env node
// Static checks of the built site (`website/src/main.pion`'s dist), no browser: every file the page names exists and is
// content-named, `_headers` keeps assets/ for a year and the page never, the loader asks for the app's .wasm before
// anything else, and nothing the site ships or is built from holds a middle dot or a name that must not be public.
//   node website/check_page.mjs <dist dir> [<website src dir>]
import crypto from 'node:crypto';
import fs from 'node:fs';
import path from 'node:path';

const [distArg, srcArg] = process.argv.slice(2);
if (!distArg) {
  console.error('usage: node website/check_page.mjs <site dist> [<website dir>]');
  process.exit(2);
}
const dist = path.resolve(distArg);
const src = path.resolve(srcArg || path.join(path.dirname(new URL(import.meta.url).pathname)));
const errors = [];
const fail = (m) => errors.push(m);

const html = fs.readFileSync(path.join(dist, 'index.html'), 'utf8');
const headers = fs.readFileSync(path.join(dist, '_headers'), 'utf8');

// 1. what the page names is there, content-named (name.<8 hex>.ext)
const refs = [...html.matchAll(/\.\/assets\/([^"'\s)]+)/g)].map((m) => m[1]);
if (refs.length < 7) fail(`index.html names only ${refs.length} assets`);
for (const r of new Set(refs)) {
  if (!fs.existsSync(path.join(dist, 'assets', r))) fail(`index.html names a missing asset: ${r}`);
  if (!/\.[0-9a-f]{8}\.[a-z0-9]+$/.test(r)) fail(`asset is not content-named: ${r}`);
}
const map = html.match(/A=(\{[^\n;]*\}),u=/);
if (!map) fail('index.html has no asset map');
else {
  const m = JSON.parse(map[1]);
  for (const [k, v] of Object.entries(m)) {
    if (k.startsWith('asset:') && !fs.existsSync(path.join(dist, 'assets', v))) fail(`asset map names a missing file: ${k} -> ${v}`);
  }
  if (!m['site:pion'] || !m['site:studio']) fail('asset map lacks the site links');
}
// (FNV-1a 32-bit of the bytes, as the bundler names them)
const fnv = (b) => { let h = 0x811c9dc5; for (const x of b) h = Math.imul(h ^ x, 16777619) >>> 0; return h.toString(16).padStart(8, '0'); };
for (const f of fs.readdirSync(path.join(dist, 'assets'))) {
  const m = f.match(/\.([0-9a-f]{8})\.[a-z0-9]+$/);
  if (!m) fail(`assets/ holds a file that is not content-named: ${f}`);
  else if (fnv(fs.readFileSync(path.join(dist, 'assets', f))) !== m[1]) fail(`assets/${f}: its name's hash is not its content's`);
}
// every picture and clip the app asks for by name is in the map (the list the bundler copies, read from its source)
const bundler = fs.readFileSync(path.join(src, 'src', 'main.pion'), 'utf8');
const mediaBlock = bundler.slice(bundler.indexOf('pub fn site_media_files'), bundler.indexOf('pub fn studio_bundle_files'));
const media = [...mediaBlock.matchAll(/"([a-z0-9-]+\.(?:webp|mp4))"/g)].map((m) => m[1]);
if (media.length < 10) fail(`the bundler's media list reads as only ${media.length} files`);
if (map) {
  const m = JSON.parse(map[1]);
  for (const name of media) if (!m[`asset:${name}`]) fail(`asset map lacks ${name}`);
}

// 2. caching: assets/ immutable for a year, the page revalidated, .wasm typed
const block = (pat) => { const i = headers.indexOf(`${pat}\n`); return i < 0 ? '' : headers.slice(i).split('\n\n')[0]; };
if (!/Cache-Control: public, max-age=31536000, immutable/.test(block('/assets/*'))) fail('_headers: /assets/* is not immutable for a year');
if (!/Cache-Control: no-cache/.test(block('/index.html'))) fail('_headers: /index.html is not no-cache');
if (!/Content-Type: application\/wasm/.test(block('/*.wasm'))) fail('_headers: /*.wasm is not application/wasm');
// (Cloudflare joins a header every matching rule sets into one list: `application/wasm, application/wasm` fails streaming)
if ((headers.match(/Content-Type:/g) || []).length !== 1) fail('_headers: Content-Type is set by more than one rule');

// 3. the loader: the .wasm fetched by the head's first script, the host script deferred, the fonts and modules preloaded
const wasm = refs.find((r) => r.endsWith('.wasm'));
const firstScript = html.indexOf('<script'), headEnd = html.indexOf('</head>');
const wasmFetch = wasm ? html.indexOf(`fetch("./assets/${wasm}")`) : -1, firstFetch = html.indexOf('fetch(', Math.max(firstScript, 0));
if (!wasm || firstScript < 0 || headEnd < 0 || wasmFetch < 0 || wasmFetch !== firstFetch || !(wasmFetch < headEnd)) {
  fail('the head does not fetch the app .wasm first');
}
// (the runtime modules imported inside the loader's try, so that a missing one fails into the page: no static import)
if (/^\s*import\s*\{/m.test(html) || !/import\("\.\/assets\/pion_host_bridge\.[0-9a-f]{8}\.mjs"\)/.test(html)) fail('the runtime modules are not imported dynamically inside the loader');
if (!/<script defer src="\.\/assets\/host\.[0-9a-f]{8}\.js"><\/script>/.test(html)) fail('host.js is not a deferred script');
if (!/rel="preload" href="\.\/assets\/inter\.[0-9a-f]{8}\.woff2" as="font"/.test(html)) fail('Inter is not preloaded');
if ((html.match(/rel="modulepreload"/g) || []).length !== 2) fail('the two runtime modules are not modulepreloaded');
if (/\.clone\(\)/.test(html)) fail('the loader clones the wasm response (it loses streaming compilation)');
if (!/<noscript>/.test(html)) fail('no <noscript>');
// (with no script the loader's opaque cover never leaves: the note must hide it and stand above it)
{
  const ns = (html.match(/<noscript>([\s\S]*?)<\/noscript>/) || [])[1] || '';
  if (!/#boot\{display:none!important\}/.test(ns)) fail('the <noscript> note does not hide #boot, which covers it');
  if (!/z-index:\s*[2-9]/.test(ns)) fail('the <noscript> note does not stand above #boot (z-index 2 or more)');
}

// 4. words: no middle dot, and none of the names that must not be public (kept here only as hashes: SHA-256, first 16
// hex digits, of each lower-cased word, or of a dotted word's parts) in what is shipped and what it is built from
const PRIVATE = new Set(['4583719be81647a2', 'eff3af6963c58a7a', '97ef1028df9f8dcc', '3eefa42d52064c48', 'd6bdb7c3e5a78981',
  'f36a4e5867056918', '5b1451fa18a514ba', 'f14f4748206da8f4', '49e26228a4337197', 'f613a45f80660aad', '360eb3cc71023b9f']);
const hash = (w) => crypto.createHash('sha256').update(w).digest('hex').slice(0, 16);
const textFiles = [path.join(dist, 'index.html'), path.join(dist, '_headers')];
const walk = (d) => { for (const e of fs.readdirSync(d, { withFileTypes: true })) { const p = path.join(d, e.name); if (e.isDirectory()) { if (e.name !== 'dist' && e.name !== 'node_modules') walk(p); } else if (/\.(pion|html|mjs|md|sh|toml)$/.test(e.name)) textFiles.push(p); } };
walk(src);
for (const f of textFiles) {
  const t = fs.readFileSync(f, 'utf8');
  if (t.includes('\u00b7')) fail(`${path.relative(process.cwd(), f)}: a middle dot`);
  for (const tok of t.toLowerCase().match(/[a-z0-9][a-z0-9.@-]*[a-z0-9]/g) || []) {
    for (const w of [tok, ...tok.split(/[.@]/)]) if (PRIVATE.has(hash(w))) fail(`${path.relative(process.cwd(), f)}: a name that must not be public`);
  }
}

if (errors.length) {
  for (const e of errors) console.error(`FAIL: ${e}`);
  process.exit(1);
}
console.log(`PASS: site page (${refs.length} content-named assets, immutable /assets/*, wasm fetched first, ${textFiles.length} files free of middle dots and private names)`);
