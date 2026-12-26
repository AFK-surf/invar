# Invar Web Boot & Splash Screen Customization

`invar web build`, `invar web dev`, and `invar web check` ship with a zero-dependency, light/dark-adaptive boot shell (`web/index.html`) designed for fast cold starts first:

- **Zero-overhead t=0 parallel streaming startup**: an inline `<head>` pre-starter kicks off `fetch` + zero-clone `WebAssembly.compileStreaming` at t=0 in parallel with `<script defer src="./host.js">`, `<link rel="preload">` (`as="font" type="font/woff2"` for `inter.woff2`), and `<link rel="modulepreload">` for the JS modules (avoiding `crossorigin` preload/fetch mismatches and `Response.clone()` buffering, falling back cleanly to `arrayBuffer()` + `WebAssembly.compile` when `Content-Type` is not `application/wasm`). `inter.woff2` is pre-registered directly via `host.faceAddAsync(1, "./inter.woff2", 0)` so font-face priority is preserved; after WASM instantiation, boot waits at most `180ms` if the font is still pending and proceeds without cancelling it, allowing late font arrival to refresh automatically. Pass `--precompress` to `invar web build` to emit `.gz` and `.br` sidecars alongside compressible dist assets.
- **Zero-flash reveal threshold**: the loading indicator stays hidden for `--boot-delay-ms` (default `180ms`) and removes `#boot` immediately with zero fade delay if Frame 1 paints before the reveal threshold, so fast cold starts paint the first GPU frame directly with no loading screen flash or overlay latency.
- **Polished fallback & error state**: when startup exceeds the delay threshold (slow network / cold shader compile), it reveals an adaptive boot surface reflecting `--title`, reports real startup stages in the single status line (`Loading runtime…` → `Loading app…` → `Loading & compiling app…` → `Loading font…` if Inter is still loading → `Starting app…` → `Preparing graphics…` → `Preparing first frame…` → `Compiling shaders · N/M` on `KHR_parallel_shader_compile` or `Compiling shaders…` on WebGL2 `fenceSync` → `Drawing first frame…`) with a monotonic progress bar (65%→94% reserved for shader compilation, reaching 100% only on first rendered frame) and synchronized `aria-valuetext`, dissolves smoothly on the first rendered frame (`220ms`, `pointer-events: none`), respects `prefers-reduced-motion`, and presents a clean reloadable error state on failure. Fast stages are naturally skipped with zero artificial delays or timers.

Downstream applications can customize the boot screen at two levels without post-processing `dist/index.html`.

## Tier 1 — Declarative Brand & Theme (`web/boot.json` + CLI Flags)

Place `web/boot.json` inside your application package directory (next to `pion.toml`), or pass `--boot-config <path>`. CLI flags override `boot.json` fields.

```json
{
  "title": "My App",
  "subtitle": "Workspace",
  "icon": "./icon.svg",
  "accent": "#2563EB",
  "bgLight": "#FFFFFF",
  "bgDark": "#0B0D12",
  "loadingText": "Loading runtime…",
  "startingText": "Starting app…",
  "errorTitle": "Failed to load",
  "stoppedTitle": "This page stopped after an error.",
  "retryText": "Reload"
}
```

### Supported `boot.json` fields
| Field | CLI Override | Purpose |
|---|---|---|
| `title` | `--title` | `<title>`, `<meta name="description">`, and boot screen heading (`#boot-t`) |
| `bootTitle` | `--title` | Optional separate boot screen heading when `<title>` includes a tagline |
| `subtitle` | `--boot-subtitle` | Optional muted line below the heading (`#boot-sub`) |
| `icon` | `--boot-icon` | Relative path inside the package (or any path via CLI) to `.svg`, `.png`, `.webp`, `.ico`, `.jpg`, or `.jpeg`; copied into output as `boot-icon.<ext>` and wired into `#boot-m` + `<link rel="icon">` |
| `accent` / `accentLight` / `accentDark` | `--boot-accent` | Progress bar fill & focus outline CSS color |
| `bgLight` / `bgDark` | `--boot-bg-light` / `--boot-bg-dark` | Canvas & boot backdrop colors (match your app's first-frame background to avoid any flash on dissolve) |
| `showDelayMs` | `--boot-delay-ms` | Delay in ms (`0..5000`, default `180`) before revealing the loading indicator so fast loads never flash a loading screen |
| `fgLight` / `fgDark` | — | Primary text CSS color override |
| `loadingText` / `startingText` / `errorTitle` / `stoppedTitle` / `retryText` / `noscriptText` | — | Custom stage & error copy (e.g. localization); setting custom `loadingText` or `startingText` overrides the built-in English sub-stage copy for loading or startup phases so localized strings are never overwritten |

All text values are HTML-escaped and all CSS color values are validated against a strict safe color syntax.

## Tier 2 — Full Custom HTML Template & Lifecycle Hooks

For completely bespoke splash layouts, place a custom `web/index.html` inside your package directory or pass `--html <path>`.

`invar web build` performs a single-pass substitution of explicit placeholders only (leaving bespoke SEO `<meta>`, nested `#boot-t` markup, and custom `<noscript>` untouched):
- `{{TITLE}}` (or `<title>...</title>` once when `{{TITLE}}` is absent)
- `{{BOOT_TITLE}}`
- `{{BOOT_ICON}}`
- `{{WASM_URL}}` / `./lg_web.wasm` -> `./<pkg>.wasm`

### Runtime Lifecycle Contract (`window.__invarBoot` / `invar:boot`)
The default boot script emits structured progress events on `window` via both `window.__invarBoot?.(detail)` and `window.addEventListener("invar:boot", e => e.detail)`:

- `{ phase: "fetch", loaded: 0, total: 0, progress: null }` (WASM streaming fetch + `inter.woff2` prefetch started)
- `{ phase: "start", loaded, total, progress: 1 }` (WASM compiled & instantiated, emitted before the bounded `180ms` wait on `inter.woff2` and `main()`; `loaded`/`total` reflect the `Content-Length` header and may be `0` when omitted or compressed)
- `{ phase: "ready", firstFrameMs, navToFirstFrameMs }` (first GPU frame painted; `window.__invarReady === true`)
- `{ phase: "error", message, error }` (boot or pre-first-frame runtime error; `window.__bootError` populated)

Stage tracking and monotonic progress bar updates live in `web/host.js` (`window.__mbhost.bootTracker` / `window.__mbhost.setBootStage`), keeping the boot HTML shell compact (< 9 KB raw). Host stage callbacks report only from the main window prior to the first presented frame and stop automatically on `ready` or fatal error, leaving custom Tier 2 shells unaffected.

### The browser's Back (`window.__invarBootConfig.history`)
While the app takes back (a page to go back to, a sheet or a menu open: `View::takes_back`), the browser's own Back goes back in the app: one entry of the host's lies in the page's history then, its address and `history.state` the page's own, and is gone back from as the app takes back no more. A page in a frame of another gets none, nor an app that puts entries on itself (`webpage::history_push`).

A page with a router of its own beside the app, or one that leaves Back to the browser, keeps its history to itself by saying so before the app starts:

```html
<script>window.__invarBootConfig = { history: false };</script>
```

### When the app's instance throws (`invar:fatal`)
Whatever is thrown out of a call into the Wasm instance (a trap, a Pion panic or halt) ends it: `web/pion_host_bridge.mjs` routes every call into it (frames, input, messages, wakes, answers to what it asked of the browser, and the page's own `main` through `hb.enter`) through one guard. On the first throw it stops the host's frames and waits, makes every later call return without entering the instance, drops answers still on their way, and tells the page once:

- `console.error` with the error and its stack;
- `window.dispatchEvent(new CustomEvent("invar:fatal", { detail: { error }, cancelable: true }))`;
- before the first frame, the default boot script shows it as the boot error (`phase: "error"`);
- after it, the default boot script shows the same boot screen again over the last frame, in its error state (`role="alert"`), headed `stoppedTitle` ("This page stopped after an error.") with its Reload button. A page that says it its own way calls `preventDefault()` on `invar:fatal`, and nothing is shown.

Nothing reloads the page. A custom template calling `x.main(...)` itself rather than `hb.enter(x.main, 0, 0n)` keeps a throw out of `main` its own to handle.

## Optional WASM delta delivery

Run `node scripts/wasm-delta.mjs batch --dir dist --targets app.wasm --store releases`
after each build. The first run saves a base. Subsequent runs use up to ten
recent hashes from `app.wasm/bases.json`, keeping patches at most 80% of the
Brotli size. Publish `app.wasm/<oldSha256>-<newSha256>.delta` alongside the full
download. The history limit controls generation, not deletion of stored files.
For a single pair use `node scripts/wasm-delta.mjs make --old a --new b --out patch`.

Copy `web/wasm-delta.mjs` into your deployment and opt in from a custom boot
module or service worker. Use versioned cache keys and a trusted hex digest.

```js
import { fetchWasmWithDelta } from "./wasm-delta.mjs";
const { response } = await fetchWasmWithDelta({
  url, expectedSha256, cache: await caches.open("wasm"), baseUrl, deltaUrl,
});
await WebAssembly.instantiateStreaming(response, imports);
```

A cache miss tries the cached base (or supplied `baseBytes`) only with a trusted
`expectedSha256`. Supplying a digest requires 64 hex digits and Web Crypto
before any request. Without a digest, a cache miss fetches the full URL.
SFDELTA1 stores the base SHA-256 and inflates at most 1 MiB per block.
Both `applyWasmDelta(old, patch, { expectedSha256 })` and the Node equivalent
`applyDeltaSync` verify the target against this external digest before returning.
For CLI use, pass `--expected-sha256 <hex>` to `apply --old a --delta patch --out b`.

`makeDelta(old, next, { name })` and CLI `make --name app.wasm` include the
relative path of the base, as required by the native tree reader. Batch uses
the target file path. Omitting the name writes an empty file table for a
caller-supplied base. For multi-file patches concatenate the base files in
`parseDeltaHeader(patch).files` order. Both transformation counts must be zero.

Missing capabilities,
a missing base, a stalled patch (15 seconds by default), or an invalid patch
fall back to the full URL. The default output limit is 64 MiB. Caller cancellation
and failure to verify a requested digest on the full download propagate to the caller.
The default boot path is unchanged.
